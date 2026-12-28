#ifndef SHM_IPC_TYPES_HPP
#define SHM_IPC_TYPES_HPP

#include <cstddef>
#include <cstdint>

namespace shm_ipc {

/// @brief monotonically increasing byte cursor in the ring
using ByteOffset = std::uint64_t;
/// @brief in-process byte size or length (page size, frame bytes, payload length)
using ByteCount = std::size_t;
/// @brief raw monotonic hardware nanoseconds from monotonic_time_ns()
using TimestampNs = std::uint64_t;
/// @brief monotonically increasing message sequence number or frame count
using FrameSeq = std::uint64_t;
/// @brief caller-defined 32-bit metadata flags stored in FrameHeader
using FrameFlags = std::uint32_t;
/// @brief incremented whenever any consumer attaches or deataches
using ConsumerEpoch = std::uint32_t;
/// @brief OS process ID (signed 32-bit int to match pid_t in POSIX)
using ProcessId = std::int32_t;

/// @brief producer startup handshake (Initializing until fields are written, then ready)
enum class BusState : std::uint32_t {
    Initializing = 0,
    Ready = 1,
};

/// @brief 3-state consumer registration (Free -> Claiming while filling pid/heartbeat -> Active)
enum class SlotState : std::uint32_t {
    Free = 0,
    Claiming = 1,
    Active = 2,
};

} // namespace shm_ipc

#endif
