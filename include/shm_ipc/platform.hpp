#ifndef SHM_IPC_PLATFORM_HPP
#define SHM_IPC_PLATFORM_HPP

#include <cstddef>
#include <cstdint>
#include <ctime>

namespace shm_ipc {

std::size_t page_size();

bool pin_current_thread_to_core(int core_id) noexcept;

std::int32_t current_pid() noexcept;

bool is_process_alive(std::int32_t pid) noexcept;

inline std::uint64_t monotonic_time_ns() noexcept {
    struct timespec ts{};
#if defined(CLOCK_MONOTONIC_RAW)
    ::clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
#else
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ULL + static_cast<std::uint64_t>(ts.tv_nsec);
}

inline void cpu_pause() noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    asm volatile("pause" ::: "memory");
#elif defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#endif
}

} // namespace shm_ipc

#endif
