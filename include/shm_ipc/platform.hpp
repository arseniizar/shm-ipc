#ifndef SHM_IPC_PLATFORM_HPP
#define SHM_IPC_PLATFORM_HPP

#include <cstdint>
#include <cstddef>
#include <ctime>

namespace shm_ipc {

std::size_t page_size();

bool pin_current_thread_to_core(int core_id) noexcept;

inline std::uint64_t monotonic_time_ns() noexcept {
    struct timespec ts{};
#if defined(CLOCK_MONOTONIC_RAW)
    ::clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
#else
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
        static_cast<std::uint64_t>(ts.tv_nsec);
}

}

#endif