#include "hdr_histogram.hpp"
#include "shm_ipc/bus_channel.hpp"
#include "shm_ipc/platform.hpp"
#include "shm_ipc/shm_region.hpp"
#include "shm_ipc/types.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {

/// @brief Fixed 64-byte benchmark message size (matches one x86-64 cache line).
constexpr shm_ipc::ByteCount k_payload_bytes = 64;

/// @brief 64-byte payload carrying the producer's scheduled send timestamp and sequence number.
struct BenchPayload {
    /// @brief Intended open-loop send time in nanoseconds (or immediate send time when unpaced).
    shm_ipc::TimestampNs scheduled_ns;
    /// @brief Monotonic sequence number of this benchmark message.
    shm_ipc::FrameSeq seq;
    /// @brief Padding to bring total struct size to exactly 64 bytes.
    std::byte padding[k_payload_bytes - 16];
};

static_assert(sizeof(BenchPayload) == k_payload_bytes);

/// @brief Loops on `::write` until all `len` bytes are written to a `SOCK_STREAM` descriptor.
void write_all(int fd, const void* buf, shm_ipc::ByteCount len) {
    const std::byte* p = static_cast<const std::byte*>(buf);
    shm_ipc::ByteCount done = 0;
    while (done < len) {
        const ssize_t n = ::write(fd, p + done, len - done);
        if (n <= 0) {
            throw std::runtime_error("socket write failed");
        }
        done += static_cast<shm_ipc::ByteCount>(n);
    }
}

/// @brief Loops on `::read` until all `len` bytes are received from a `SOCK_STREAM` descriptor.
void read_all(int fd, void* buf, shm_ipc::ByteCount len) {
    std::byte* p = static_cast<std::byte*>(buf);
    shm_ipc::ByteCount done = 0;
    while (done < len) {
        const ssize_t n = ::read(fd, p + done, len - done);
        if (n <= 0) {
            throw std::runtime_error("socket read failed");
        }
        done += static_cast<shm_ipc::ByteCount>(n);
    }
}

/// @brief Prints latency percentiles (p50, p99, p99.9, max), throughput, and core-pinning status.
void print_summary(const char* label, const shm_ipc::HdrHistogram& hist, long double elapsed_sec,
                   bool pinned) {
    const long double throughput = static_cast<long double>(hist.total_count()) / elapsed_sec;
    std::cout << std::left << std::setw(20) << label << " | p50=" << std::setw(7) << hist.percentile(50.0L)
              << " ns"
              << " | p99=" << std::setw(7) << hist.percentile(99.0L) << " ns"
              << " | p99.9=" << std::setw(8) << hist.percentile(99.9L) << " ns"
              << " | max=" << std::setw(9) << hist.max_value() << " ns"
              << " | rate=" << std::fixed << std::setprecision(0) << throughput << " msg/s"
              << " | pinned=" << (pinned ? "yes" : "no") << "\n";
}

/// @brief Appends percentile curve rows for `transport` to `csv_path` if non-empty.
void append_csv_rows(const std::string& csv_path, const char* transport, const shm_ipc::HdrHistogram& hist,
                     long double elapsed_sec, bool pinned) {
    if (csv_path.empty()) {
        return;
    }
    std::ofstream out(csv_path, std::ios::app);
    if (!out) {
        throw std::runtime_error("failed to open CSV output: " + csv_path);
    }
    constexpr std::array<long double, 14> k_percentiles = {
        0.0L, 10.0L, 25.0L, 50.0L, 75.0L, 90.0L, 95.0L, 98.0L, 99.0L, 99.5L, 99.9L, 99.95L, 99.99L, 100.0L,
    };
    const long double throughput = static_cast<long double>(hist.total_count()) / elapsed_sec;
    for (long double p : k_percentiles) {
        std::uint64_t val = 0;
        if (p <= 0.0L) {
            val = hist.min_value();
        } else if (p >= 100.0L) {
            val = hist.max_value();
        } else {
            val = hist.percentile(p);
        }
        out << transport << "," << std::fixed << std::setprecision(2) << p << "," << val << ","
            << std::setprecision(0) << throughput << "," << (pinned ? "yes" : "no") << "\n";
    }
}

/// @brief Benchmarks cross-process `shm-ipc` messaging across a `fork()` boundary with open-loop pacing.
void run_shm_bench(shm_ipc::FrameSeq messages, shm_ipc::FrameSeq warmup, shm_ipc::TimestampNs interval_ns,
                   int prod_core, int cons_core, const std::string& shm_name, const std::string& csv_path) {
    const shm_ipc::ByteCount capacity = shm_ipc::page_size() * 64;
    shm_ipc::ShmRegion::unlink(shm_name);

    std::cout << "shm-ipc segment: " << shm_name << " (ring_capacity_bytes=" << capacity << ")\n"
              << std::flush;

    shm_ipc::ShmRegion prod_reg(shm_name, capacity, shm_ipc::OpenMode::CreateExclusive, true);
    shm_ipc::BusProducer producer(prod_reg);

    const shm_ipc::FrameSeq total_frames = warmup + messages;

    std::cout.flush();
    const pid_t child = ::fork();
    if (child < 0) {
        throw std::runtime_error("fork failed");
    }
    if (child == 0) {
        const bool cons_pinned = shm_ipc::pin_current_thread_to_core(cons_core);
        shm_ipc::HdrHistogram hist;
        shm_ipc::TimestampNs measure_t0 = 0;
        shm_ipc::TimestampNs measure_t1 = 0;
        {
            shm_ipc::ShmRegion cons_reg(shm_name, capacity, shm_ipc::OpenMode::AttachReadWrite);
            shm_ipc::BusConsumer consumer(cons_reg);

            for (shm_ipc::FrameSeq i = 0; i < total_frames; ++i) {
                std::optional<shm_ipc::ReadView> view;
                while (!(view = consumer.try_peek()).has_value()) {
                    shm_ipc::cpu_pause();
                }
                BenchPayload msg{};
                std::memcpy(&msg, view->payload.data(), sizeof(msg));
                const shm_ipc::TimestampNs now_ns = shm_ipc::monotonic_time_ns();
                consumer.consume();

                // Skip warmup samples so first-touch OS page faults do not distort steady-state tail latency.
                if (i == warmup) {
                    measure_t0 = now_ns;
                }
                if (i >= warmup && now_ns >= msg.scheduled_ns) {
                    hist.record(now_ns - msg.scheduled_ns);
                }
            }
            measure_t1 = shm_ipc::monotonic_time_ns();
        }
        const long double sec =
            static_cast<long double>(measure_t1 > measure_t0 ? (measure_t1 - measure_t0) : 1) / 1e9L;
        print_summary("shm-ipc (open-loop)", hist, sec, cons_pinned);
        append_csv_rows(csv_path, "shm_ipc", hist, sec, cons_pinned);
        std::cout.flush();
        ::_exit(0);
    }

    (void)shm_ipc::pin_current_thread_to_core(prod_core);
    while (producer.active_consumers() < 1) {
        shm_ipc::cpu_pause();
    }

    const shm_ipc::TimestampNs start_ns = shm_ipc::monotonic_time_ns();
    for (shm_ipc::FrameSeq seq = 0; seq < total_frames; ++seq) {
        shm_ipc::TimestampNs send_stamp_ns = 0;
        if (interval_ns > 0) {
            // Open-loop schedule: stamp intended send time so receiver stalls record true queuing delay.
            send_stamp_ns = start_ns + seq * interval_ns;
            while (shm_ipc::monotonic_time_ns() < send_stamp_ns) {
                shm_ipc::cpu_pause();
            }
        } else {
            // Unpaced max-throughput mode (`target_rate == 0`): stamp actual send time right before write.
            send_stamp_ns = shm_ipc::monotonic_time_ns();
        }
        std::optional<shm_ipc::WriteGrant> grant;
        while (!(grant = producer.try_reserve(sizeof(BenchPayload))).has_value()) {
            shm_ipc::cpu_pause();
        }
        BenchPayload msg{};
        msg.scheduled_ns = send_stamp_ns;
        msg.seq = seq;
        std::memcpy(grant->payload.data(), &msg, sizeof(msg));
        producer.commit();
    }

    int status = 0;
    if (::waitpid(child, &status, 0) != child) {
        throw std::runtime_error("waitpid failed");
    }
}

/// @brief Benchmarks baseline cross-process `AF_UNIX` `SOCK_STREAM` messaging using the exact same schedule.
void run_unix_socket_bench(shm_ipc::FrameSeq messages, shm_ipc::FrameSeq warmup,
                           shm_ipc::TimestampNs interval_ns, int prod_core, int cons_core,
                           const std::string& csv_path) {
    int fds[2]{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
        throw std::runtime_error("socketpair failed");
    }

    const shm_ipc::FrameSeq total_frames = warmup + messages;

    std::cout.flush();
    const pid_t child = ::fork();
    if (child < 0) {
        ::close(fds[0]);
        ::close(fds[1]);
        throw std::runtime_error("fork failed");
    }
    if (child == 0) {
        ::close(fds[0]);
        const bool cons_pinned = shm_ipc::pin_current_thread_to_core(cons_core);
        shm_ipc::HdrHistogram hist;

        shm_ipc::TimestampNs measure_t0 = 0;
        for (shm_ipc::FrameSeq i = 0; i < total_frames; ++i) {
            BenchPayload msg{};
            read_all(fds[1], &msg, sizeof(msg));
            const shm_ipc::TimestampNs now_ns = shm_ipc::monotonic_time_ns();
            // Skip warmup samples so first-touch OS page faults do not distort steady-state tail latency.
            if (i == warmup) {
                measure_t0 = now_ns;
            }
            if (i >= warmup && now_ns >= msg.scheduled_ns) {
                hist.record(now_ns - msg.scheduled_ns);
            }
        }
        const shm_ipc::TimestampNs measure_t1 = shm_ipc::monotonic_time_ns();
        const long double sec =
            static_cast<long double>(measure_t1 > measure_t0 ? (measure_t1 - measure_t0) : 1) / 1e9L;
        print_summary("AF_UNIX (open-loop)", hist, sec, cons_pinned);
        append_csv_rows(csv_path, "af_unix", hist, sec, cons_pinned);
        std::cout.flush();
        ::close(fds[1]);
        ::_exit(0);
    }

    ::close(fds[1]);
    (void)shm_ipc::pin_current_thread_to_core(prod_core);

    const shm_ipc::TimestampNs start_ns = shm_ipc::monotonic_time_ns();
    for (shm_ipc::FrameSeq seq = 0; seq < total_frames; ++seq) {
        shm_ipc::TimestampNs send_stamp_ns = 0;
        if (interval_ns > 0) {
            // Open-loop schedule: stamp intended send time so receiver stalls record true queuing delay.
            send_stamp_ns = start_ns + seq * interval_ns;
            while (shm_ipc::monotonic_time_ns() < send_stamp_ns) {
                shm_ipc::cpu_pause();
            }
        } else {
            // Unpaced max-throughput mode (`target_rate == 0`): stamp actual send time right before write.
            send_stamp_ns = shm_ipc::monotonic_time_ns();
        }
        BenchPayload msg{};
        msg.scheduled_ns = send_stamp_ns;
        msg.seq = seq;
        write_all(fds[0], &msg, sizeof(msg));
    }

    ::close(fds[0]);
    int status = 0;
    if (::waitpid(child, &status, 0) != child) {
        throw std::runtime_error("waitpid failed");
    }
}

} // namespace

int main(int argc, char** argv) {
    try {
        std::vector<std::string> positional;
        std::string csv_path;
        std::string mode = "both";
        for (int i = 1; i < argc; ++i) {
            const std::string_view arg(argv[i]);
            if (arg == "--csv") {
                if (i + 1 >= argc) {
                    throw std::invalid_argument("--csv requires an output file path");
                }
                csv_path = argv[++i];
            } else if (arg == "--only") {
                if (i + 1 >= argc) {
                    throw std::invalid_argument("--only requires 'shm', 'unix', or 'both'");
                }
                mode = argv[++i];
                if (mode != "shm" && mode != "unix" && mode != "both") {
                    throw std::invalid_argument("--only must be 'shm', 'unix', or 'both'");
                }
            } else {
                positional.emplace_back(arg);
            }
        }

        const shm_ipc::FrameSeq messages = positional.size() > 0 ? std::stoull(positional[0]) : 100'000ULL;
        const std::uint64_t target_rate = positional.size() > 1 ? std::stoull(positional[1]) : 100'000ULL;
        const int prod_core = positional.size() > 2 ? std::stoi(positional[2]) : 0;
        const int cons_core = positional.size() > 3 ? std::stoi(positional[3]) : 1;
        const std::string shm_name =
            positional.size() > 4 ? positional[4] : ("/shm_b_" + std::to_string(::getpid()));

        if (!csv_path.empty()) {
            std::ofstream header_out(csv_path, std::ios::trunc);
            if (!header_out) {
                throw std::runtime_error("failed to create CSV output: " + csv_path);
            }
            header_out << "transport,percentile,latency_ns,throughput_msg_s,pinned\n";
        }

        const shm_ipc::FrameSeq warmup = std::min<shm_ipc::FrameSeq>(messages / 10, 10'000ULL);
        const shm_ipc::TimestampNs interval_ns = target_rate > 0 ? (1'000'000'000ULL / target_rate) : 0;

        std::cout << "Running open-loop 64B benchmark: messages=" << messages << ", warmup=" << warmup
                  << ", target_rate=" << target_rate << " msg/s, mode=" << mode << "\n"
                  << std::flush;
        if (mode == "both" || mode == "unix") {
            run_unix_socket_bench(messages, warmup, interval_ns, prod_core, cons_core, csv_path);
        }
        if (mode == "both" || mode == "shm") {
            run_shm_bench(messages, warmup, interval_ns, prod_core, cons_core, shm_name, csv_path);
        }
        if (!csv_path.empty()) {
            std::cout << "Wrote CSV percentiles to " << csv_path << "\n";
        }
    } catch (const std::exception& ex) {
        std::cerr << "bench_ipc error: " << ex.what() << "\n";
        return 1;
    }
    return 0;
}
