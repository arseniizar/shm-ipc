#ifndef SHM_IPC_PLATFORM_HPP
#define SHM_IPC_PLATFORM_HPP

#include "shm_ipc/types.hpp"

#include <time.h>

namespace shm_ipc {

/// @brief Returns the OS virtual memory page size in bytes (4096 on Linux x86-64, 16384 on Apple Silicon).
ByteCount page_size();

/// @brief Pins the calling thread to one physical CPU core (Linux only; returns false on macOS).
bool pin_current_thread_to_core(int core_id) noexcept;

/// @brief Returns the current OS process ID.
ProcessId current_pid() noexcept;

/// @brief Checks whether an OS process with `pid` still exists via `kill(pid, 0)`.
bool is_process_alive(ProcessId pid) noexcept;

/// @brief Reads raw monotonic hardware time in nanoseconds (immune to NTP wall-clock jumps).
inline TimestampNs monotonic_time_ns() noexcept {
    struct timespec ts{};
#if defined(CLOCK_MONOTONIC_RAW)
    ::clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
#else
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    return static_cast<TimestampNs>(ts.tv_sec) * 1'000'000'000ULL + static_cast<TimestampNs>(ts.tv_nsec);
}

/// @brief Emits a hardware spin-wait hint (`pause` on x86-64, `yield` on ARM64) inside tight polling loops.
inline void cpu_pause() noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    asm volatile("pause" ::: "memory");
#elif defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#endif
}

} // namespace shm_ipc

#endif
