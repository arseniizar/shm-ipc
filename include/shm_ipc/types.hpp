#ifndef SHM_IPC_TYPES_HPP
#define SHM_IPC_TYPES_HPP

#include <cstddef>
#include <cstdint>

namespace shm_ipc {

/// @brief Monotonically increasing byte cursor in the ring (wraps via `& ring_index_mask`).
using ByteOffset = std::uint64_t;
/// @brief In-process byte size or length (page size, frame bytes, payload length).
using ByteCount = std::size_t;
/// @brief Raw monotonic hardware nanoseconds from `monotonic_time_ns()`.
using TimestampNs = std::uint64_t;
/// @brief Monotonically increasing message sequence number or frame count.
using FrameSeq = std::uint64_t;
/// @brief Caller-defined 32-bit metadata flags stored in `FrameHeader`.
using FrameFlags = std::uint32_t;
/// @brief Generation counter incremented whenever any consumer attaches or detaches.
using ConsumerEpoch = std::uint32_t;
/// @brief OS process ID (signed 32-bit integer matching POSIX `pid_t`).
using ProcessId = std::int32_t;

/// @brief Producer startup handshake (`Initializing` until control header is written, then `Ready`).
enum class BusState : std::uint32_t {
    Initializing = 0,
    Ready = 1,
};

/// @brief 3-state consumer slot lifecycle (`Free` -> `Claiming` while writing pid/heartbeat -> `Active`).
enum class SlotState : std::uint32_t {
    Free = 0,
    Claiming = 1,
    Active = 2,
};

} // namespace shm_ipc

#endif
