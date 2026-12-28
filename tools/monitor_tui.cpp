#include "shm_ipc/bus_channel.hpp"
#include "shm_ipc/platform.hpp"
#include "shm_ipc/ring_layout.hpp"
#include "shm_ipc/shm_region.hpp"
#include "shm_ipc/types.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>

namespace {

static_assert(std::atomic<bool>::is_always_lock_free);
std::atomic<bool> g_stop{false};

void handle_signal(int) noexcept {
    g_stop.store(true, std::memory_order_relaxed);
}

constexpr const char* k_reset = "\033[0m";
constexpr const char* k_bold = "\033[1m";
constexpr const char* k_dim = "\033[2m";
constexpr const char* k_green = "\033[32m";
constexpr const char* k_yellow = "\033[33m";
constexpr const char* k_red = "\033[31m";
constexpr const char* k_cyan = "\033[36m";

struct CursorGuard {
    CursorGuard() {
        std::cout << "\033[2J\033[?25l" << std::flush;
    }

    ~CursorGuard() {
        std::cout << k_reset << "\033[?25h\n" << std::flush;
    }

    CursorGuard(const CursorGuard&) = delete;
    CursorGuard& operator=(const CursorGuard&) = delete;
};

const char* slot_state_color(shm_ipc::SlotState state) noexcept {
    switch (state) {
    case shm_ipc::SlotState::Active:
        return k_green;
    case shm_ipc::SlotState::Claiming:
        return k_yellow;
    case shm_ipc::SlotState::Free:
        return k_dim;
    }
    return k_reset;
}

const char* slot_state_label(shm_ipc::SlotState state) noexcept {
    switch (state) {
    case shm_ipc::SlotState::Active:
        return "ACTIVE  ";
    case shm_ipc::SlotState::Claiming:
        return "CLAIMING";
    case shm_ipc::SlotState::Free:
        return "FREE    ";
    }
    return "UNKNOWN ";
}

const char* lag_color(long double pct) noexcept {
    if (pct >= 80.0L) {
        return k_red;
    }
    if (pct >= 50.0L) {
        return k_yellow;
    }
    return k_green;
}

const char* heartbeat_color(long double hb_ms) noexcept {
    if (hb_ms >= 3000.0L) {
        return k_red;
    }
    if (hb_ms >= 1000.0L) {
        return k_yellow;
    }
    return k_green;
}

std::string format_rate(long double msg_per_sec) {
    std::ostringstream oss;
    oss << std::fixed;
    if (msg_per_sec >= 1e6L) {
        oss << std::setprecision(2) << (msg_per_sec / 1e6L) << " M msg/s";
    } else if (msg_per_sec >= 1e3L) {
        oss << std::setprecision(1) << (msg_per_sec / 1e3L) << " K msg/s";
    } else {
        oss << std::setprecision(0) << msg_per_sec << " msg/s";
    }
    return oss.str();
}

std::string format_bandwidth(long double bytes_per_sec) {
    std::ostringstream oss;
    oss << std::fixed;
    if (bytes_per_sec >= 1024.0L * 1024.0L * 1024.0L) {
        oss << std::setprecision(2) << (bytes_per_sec / (1024.0L * 1024.0L * 1024.0L)) << " GB/s";
    } else if (bytes_per_sec >= 1024.0L * 1024.0L) {
        oss << std::setprecision(1) << (bytes_per_sec / (1024.0L * 1024.0L)) << " MB/s";
    } else if (bytes_per_sec >= 1024.0L) {
        oss << std::setprecision(1) << (bytes_per_sec / 1024.0L) << " KB/s";
    } else {
        oss << std::setprecision(0) << bytes_per_sec << " B/s";
    }
    return oss.str();
}

std::string format_capacity(shm_ipc::ByteOffset bytes) {
    std::ostringstream oss;
    if (bytes >= 1024ULL * 1024ULL && (bytes % (1024ULL * 1024ULL)) == 0) {
        oss << (bytes / (1024ULL * 1024ULL)) << " MiB";
    } else if (bytes >= 1024ULL && (bytes % 1024ULL) == 0) {
        oss << (bytes / 1024ULL) << " KiB";
    } else {
        oss << bytes << " B";
    }
    return oss.str();
}

std::string make_bar(long double pct, std::size_t width) {
    const long double clamped = std::clamp(pct, 0.0L, 100.0L);
    const std::size_t filled =
        static_cast<std::size_t>((clamped / 100.0L) * static_cast<long double>(width) + 0.5L);
    std::string bar;
    bar.reserve(width + 2);
    bar.push_back('[');
    bar.append(filled, '#');
    bar.append(width - filled, '.');
    bar.push_back(']');
    return bar;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::cerr << "Usage: " << argv[0] << " <shm_name> <ring_capacity_bytes> [refresh_ms]\n";
        return 1;
    }

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    try {
        const std::string shm_name = argv[1];
        const shm_ipc::ByteCount capacity = static_cast<shm_ipc::ByteCount>(std::stoull(argv[2]));
        const std::uint64_t refresh_ms =
            argc >= 4 ? std::max<std::uint64_t>(10ULL, std::stoull(argv[3])) : 100ULL;

        shm_ipc::ShmRegion region(shm_name, capacity, shm_ipc::OpenMode::AttachReadOnly);
        shm_ipc::BusObserver observer(region);

        CursorGuard cursor_guard;

        shm_ipc::BusSnapshot initial = observer.snapshot();
        shm_ipc::FrameSeq prev_frames = initial.published_frames;
        shm_ipc::ByteOffset prev_write_offset = initial.write_offset;
        shm_ipc::TimestampNs prev_time_ns = shm_ipc::monotonic_time_ns();

        while (!g_stop.load(std::memory_order_relaxed)) {
            const shm_ipc::BusSnapshot snap = observer.snapshot();
            const shm_ipc::TimestampNs now_ns = shm_ipc::monotonic_time_ns();
            const shm_ipc::TimestampNs dt_ns = now_ns > prev_time_ns ? (now_ns - prev_time_ns) : 1;
            const shm_ipc::FrameSeq d_frames =
                snap.published_frames >= prev_frames ? (snap.published_frames - prev_frames) : 0;
            const shm_ipc::ByteOffset d_bytes =
                snap.write_offset >= prev_write_offset ? (snap.write_offset - prev_write_offset) : 0;

            const long double dt_sec = static_cast<long double>(dt_ns) / 1e9L;
            const long double msg_rate = static_cast<long double>(d_frames) / dt_sec;
            const long double byte_rate = static_cast<long double>(d_bytes) / dt_sec;

            prev_frames = snap.published_frames;
            prev_write_offset = snap.write_offset;
            prev_time_ns = now_ns;

            std::size_t active_count = 0;
            for (std::size_t i = 0; i < shm_ipc::k_max_consumers; ++i) {
                if (snap.consumers[i].state == shm_ipc::SlotState::Active) {
                    ++active_count;
                }
            }

            std::ostringstream frame;
            frame << "\033[H\033[J";
            frame << k_bold << k_cyan << "=== shm-ipc Read-Only Monitor (O_RDONLY + PROT_READ) ===" << k_reset
                  << "\n";
            frame << "Segment: " << k_bold << shm_name << k_reset << " | Producer PID: " << k_bold
                  << snap.producer_pid << k_reset << " | Ring: " << k_bold
                  << format_capacity(snap.ring_capacity_bytes) << k_reset << " | Active: " << k_bold
                  << active_count << "/" << shm_ipc::k_max_consumers << k_reset << "\n";
            frame << "Published: " << k_bold << snap.published_frames << k_reset << " | Rate: " << k_bold
                  << k_green << format_rate(msg_rate) << k_reset << " (" << format_bandwidth(byte_rate) << ")"
                  << " | Stalls: " << (snap.backpressure_stalls > 0 ? k_yellow : k_reset)
                  << snap.backpressure_stalls << k_reset
                  << " | Evicted: " << (snap.evicted_consumers > 0 ? k_red : k_reset)
                  << snap.evicted_consumers << k_reset << "\n\n";

            frame << k_bold
                  << "Slot | State    | PID      | Consumed     | Lag (B)    | Ring Fill                  | "
                     "HB (ms)\n"
                  << k_reset;
            frame << "-----+----------+----------+--------------+------------+-----------------------------+---"
                     "------\n";

            for (std::size_t i = 0; i < shm_ipc::k_max_consumers; ++i) {
                const shm_ipc::ConsumerSnapshot& c = snap.consumers[i];
                const bool is_active = c.state == shm_ipc::SlotState::Active;
                const long double lag_pct = (is_active && snap.ring_capacity_bytes > 0)
                                                ? (100.0L * static_cast<long double>(c.lag_bytes) /
                                                   static_cast<long double>(snap.ring_capacity_bytes))
                                                : 0.0L;
                const long double hb_ms = static_cast<long double>(c.heartbeat_age_ns) / 1e6L;

                frame << std::setw(4) << c.slot_index << " | " << slot_state_color(c.state)
                      << slot_state_label(c.state) << k_reset << " | ";

                if (!is_active && c.state == shm_ipc::SlotState::Free) {
                    frame << k_dim << std::setw(8) << "-" << " | " << std::setw(12) << "-" << " | "
                          << std::setw(10) << "-" << " | " << make_bar(0.0L, 18) << "   0.0% | "
                          << std::setw(7) << "-" << k_reset << "\n";
                } else {
                    frame << std::setw(8) << c.pid << " | " << std::setw(12) << c.consumed_frames << " | "
                          << std::setw(10) << c.lag_bytes << " | " << lag_color(lag_pct)
                          << make_bar(lag_pct, 18) << " " << std::setw(5) << std::fixed
                          << std::setprecision(1) << lag_pct << "%" << k_reset << " | "
                          << heartbeat_color(hb_ms) << std::setw(7) << std::fixed << std::setprecision(1)
                          << hb_ms << k_reset << "\n";
                }
            }

            frame << "\n" << k_dim << "Refresh: " << refresh_ms << " ms | Press Ctrl+C to exit" << k_reset;
            std::cout << frame.str() << std::flush;

            std::this_thread::sleep_for(std::chrono::milliseconds(refresh_ms));
        }
    } catch (const std::exception& ex) {
        std::cerr << "monitor_tui error: " << ex.what() << "\n";
        return 1;
    }

    return 0;
}
