#include "shm_ipc/bus_channel.hpp"
#include "shm_ipc/platform.hpp"
#include "shm_ipc/shm_region.hpp"
#include "shm_ipc/types.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <signal.h>
#include <stdexcept>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

static_assert(std::atomic<bool>::is_always_lock_free);
std::atomic<bool> g_stop{false};

void handle_signal(int) noexcept {
    g_stop.store(true, std::memory_order_relaxed);
}

/// @brief Consumer profiles for live `monitor_tui` demonstration.
enum class ConsumerProfile {
    Fast,
    Bursty,
    Slow,
    StuckThenKilled,
};

/// @brief Runs one forked consumer process according to `profile`.
[[noreturn]] void run_consumer_child(const std::string& shm_name, shm_ipc::ByteCount capacity,
                                     ConsumerProfile profile) {
    try {
        shm_ipc::ShmRegion region(shm_name, capacity, shm_ipc::OpenMode::AttachReadWrite);
        shm_ipc::BusConsumer consumer(region);

        if (profile == ConsumerProfile::StuckThenKilled) {
            // Skip destructor cleanup so parent's SIGKILL leaves a stale Active slot for live eviction.
            consumer.detach_without_cleanup_for_test();
        }

        shm_ipc::FrameSeq seen = 0;
        while (!g_stop.load(std::memory_order_relaxed)) {
            if (auto view = consumer.try_peek()) {
                (void)view->seq;
                consumer.consume();
                ++seen;
                if (profile == ConsumerProfile::Bursty && (seen % 10000) == 0) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(15));
                } else if (profile == ConsumerProfile::Slow && (seen % 14000) == 0) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(45));
                }
            } else {
                shm_ipc::cpu_pause();
            }
        }
    } catch (...) {
        ::_exit(1);
    }
    ::_exit(0);
}

} // namespace

int main(int argc, char** argv) {
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    try {
        const std::string shm_name = argc > 1 ? std::string(argv[1]) : "/shm_demo";
        const std::uint64_t duration_sec = argc > 2 ? std::stoull(argv[2]) : 45ULL;
        const std::uint64_t target_rate = argc > 3 ? std::stoull(argv[3]) : 200'000ULL;
        const shm_ipc::ByteCount capacity = shm_ipc::page_size() * 64;

        shm_ipc::ShmRegion::unlink(shm_name);
        shm_ipc::ShmRegion prod_reg(shm_name, capacity, shm_ipc::OpenMode::CreateExclusive, true);
        // 2-second lease timeout so slow/killed consumer behavior is visible quickly in monitor_tui.
        shm_ipc::BusProducer producer(prod_reg, 2'000'000'000ULL);

        const std::vector<ConsumerProfile> profiles = {
            ConsumerProfile::Fast,
            ConsumerProfile::Fast,
            ConsumerProfile::Bursty,
            ConsumerProfile::Slow,
            ConsumerProfile::StuckThenKilled,
        };

        std::vector<pid_t> children;
        pid_t doomed_pid = -1;
        for (ConsumerProfile profile : profiles) {
            const pid_t pid = ::fork();
            if (pid < 0) {
                throw std::runtime_error("fork failed");
            }
            if (pid == 0) {
                run_consumer_child(shm_name, capacity, profile);
            }
            children.push_back(pid);
            if (profile == ConsumerProfile::StuckThenKilled) {
                doomed_pid = pid;
            }
        }

        while (producer.active_consumers() < profiles.size() && !g_stop.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        std::cout << "Live demo running for " << duration_sec << "s on " << shm_name
                  << " (ring_capacity_bytes=" << capacity << ", consumers=" << profiles.size() << ")\n"
                  << "Attach monitor in Terminal 2:\n"
                  << "  ./build-rel/monitor_tui " << shm_name << " " << capacity << " 50\n"
                  << "Press Ctrl+C to stop early.\n"
                  << std::flush;

        constexpr shm_ipc::ByteCount k_msg_bytes = 64;
        std::byte payload[k_msg_bytes]{};
        const shm_ipc::TimestampNs start_ns = shm_ipc::monotonic_time_ns();
        const shm_ipc::TimestampNs end_ns = start_ns + duration_sec * 1'000'000'000ULL;
        const shm_ipc::TimestampNs kill_at_ns = start_ns + 10'000'000'000ULL;
        const shm_ipc::TimestampNs interval_ns = target_rate > 0 ? (1'000'000'000ULL / target_rate) : 0;

        bool killed_doomed = false;
        shm_ipc::FrameSeq seq = 0;

        while (!g_stop.load(std::memory_order_relaxed)) {
            const shm_ipc::TimestampNs now_ns = shm_ipc::monotonic_time_ns();
            if (now_ns >= end_ns) {
                break;
            }

            if (!killed_doomed && doomed_pid > 0 && now_ns >= kill_at_ns) {
                ::kill(doomed_pid, SIGKILL);
                int status = 0;
                ::waitpid(doomed_pid, &status, 0);
                killed_doomed = true;
                std::cout << "Sent SIGKILL to consumer PID " << doomed_pid
                          << " (producer will evict slot automatically)\n"
                          << std::flush;
            }

            if (interval_ns > 0) {
                const shm_ipc::TimestampNs next_ns = start_ns + seq * interval_ns;
                if (now_ns < next_ns) {
                    shm_ipc::cpu_pause();
                    continue;
                }
            }

            if (auto grant = producer.try_reserve(k_msg_bytes)) {
                std::memcpy(grant->payload.data(), payload, k_msg_bytes);
                producer.commit();
                ++seq;
            } else {
                shm_ipc::cpu_pause();
            }
        }

        for (pid_t pid : children) {
            if (pid == doomed_pid && killed_doomed) {
                continue;
            }
            ::kill(pid, SIGTERM);
            int status = 0;
            ::waitpid(pid, &status, 0);
        }

        std::cout << "Demo finished: published=" << producer.published_frames()
                  << ", stalls=" << producer.backpressure_stalls()
                  << ", evicted=" << producer.evicted_consumers() << "\n";
    } catch (const std::exception& ex) {
        std::cerr << "demo_bus error: " << ex.what() << "\n";
        return 1;
    }
    return 0;
}
