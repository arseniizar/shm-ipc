#ifndef SHM_IPC_RING_LAYOUT_HPP
#define SHM_IPC_RING_LAYOUT_HPP

#include "shm_ipc/types.hpp"

#include <atomic>
#include <type_traits>

namespace shm_ipc {

/// @brief ASCII tag "SHMIPC01" verifying consumers attached to a valid shm-ipc control page.
inline constexpr std::uint64_t k_bus_magic = 0x53484D4950433031ULL;
/// @brief Binary layout version; bump if `ControlBlock` or `FrameHeader` layout changes.
inline constexpr std::uint32_t k_bus_version = 1;
#if defined(__APPLE__) && defined(__aarch64__)
/// @brief Hardware cache-line size in bytes (128B on Apple Silicon, 64B on x86-64).
inline constexpr ByteCount k_cache_line_size = 128;
#else
/// @brief Hardware cache-line size in bytes (128B on Apple Silicon, 64B on x86-64).
inline constexpr ByteCount k_cache_line_size = 64;
#endif
#if defined(SHM_IPC_DISABLE_CACHE_ALIGN)
/// @brief Ablation override: disables cache-line padding to measure false sharing.
inline constexpr ByteCount k_slot_align = alignof(std::uint64_t);
#else
/// @brief Active alignment for `ConsumerSlot` and `ControlBlock` hot lines.
inline constexpr ByteCount k_slot_align = k_cache_line_size;
#endif
/// @brief Every frame in the data ring starts on an 8-byte boundary for aligned `FrameHeader` reads.
inline constexpr ByteCount k_frame_align = 8;
/// @brief Fixed number of concurrent consumer slots stored inline inside `ControlBlock`.
inline constexpr std::size_t k_max_consumers = 8;

/// @brief 16-byte header written inside the data ring immediately before each message payload.
struct alignas(k_frame_align) FrameHeader {
    /// @brief Payload length in bytes (does not include this 16-byte header or trailing alignment padding).
    std::uint32_t payload_len;
    /// @brief Caller-defined metadata flags.
    FrameFlags flags;
    /// @brief Strictly increasing message sequence number (`0, 1, 2, ...`).
    FrameSeq seq;
};

static_assert(sizeof(FrameHeader) == 16);
static_assert(alignof(FrameHeader) == k_frame_align);
static_assert(std::is_trivially_copyable_v<FrameHeader>);

/// @brief Rounds `value` up to the next multiple of power-of-2 `alignment`.
constexpr ByteCount align_up(ByteCount value, ByteCount alignment) noexcept {
    return (value + alignment - 1) & ~(alignment - 1);
}

/// @brief Total ring bytes occupied by one frame (`sizeof(FrameHeader) + payload_len` rounded up to 8 bytes).
constexpr ByteCount aligned_frame_bytes(ByteCount payload_len) noexcept {
    return align_up(sizeof(FrameHeader) + payload_len, k_frame_align);
}

/// @brief Per-consumer progress and liveness state, padded to 1 full cache line to prevent false sharing.
struct alignas(k_slot_align) ConsumerSlot {
    /// @brief Next byte offset this consumer has not yet finished reading.
    std::atomic<ByteOffset> read_offset{0};
    /// @brief Total frames finished by this consumer (telemetry counter).
    std::atomic<FrameSeq> consumed_frames{0};
    /// @brief Last monotonic timestamp recorded by this consumer for hung-consumer eviction.
    std::atomic<TimestampNs> heartbeat_ns{0};
    /// @brief OS PID of this consumer for `SIGKILL` detection via `is_process_alive()`.
    std::atomic<ProcessId> pid{0};
    /// @brief 3-state slot ownership (`Free` -> `Claiming` -> `Active`).
    std::atomic<SlotState> state{SlotState::Free};
};

/// @brief Shared control structure placed at offset 0 of `control_page_ptr()`.
/// Cache Line 0: immutable header and `consumer_epoch`.
/// Cache Line 1: producer-owned hot counters (`write_offset`).
/// Cache Lines 2..9: one isolated `ConsumerSlot` per consumer.
struct alignas(k_slot_align) ControlBlock {
    /// @brief Startup handshake flag (`Ready` published with release once header fields are initialized).
    std::atomic<BusState> state{BusState::Initializing};
    /// @brief Protocol version checked against `k_bus_version`.
    std::uint32_t version{0};
    /// @brief Magic tag checked against `k_bus_magic`.
    std::uint64_t magic{0};
    /// @brief Ring byte capacity `N` checked against `ShmRegion::ring_capacity_bytes()`.
    ByteOffset ring_capacity_bytes{0};
    /// @brief Bitmask `N - 1` used for fast wraparound (`offset & ring_index_mask`).
    ByteOffset ring_index_mask{0};
    /// @brief Slot array length checked against `k_max_consumers`.
    std::uint32_t max_consumers{0};
    /// @brief OS PID of the producer that initialized this control block.
    ProcessId producer_pid{0};
    /// @brief Incremented on consumer attach/detach so producer refreshes `slowest_consumer_offset_`.
    std::atomic<ConsumerEpoch> consumer_epoch{0};

    /// @brief Total published bytes (monotonically increasing; release-stored by producer in `commit()`).
    alignas(k_slot_align) std::atomic<ByteOffset> write_offset{0};
    /// @brief Total committed frames (relaxed telemetry counter).
    std::atomic<FrameSeq> published_frames{0};
    /// @brief Number of `try_reserve()` calls rejected because the slowest consumer filled the ring.
    std::atomic<std::uint64_t> backpressure_stalls{0};
    /// @brief Total dead or lease-expired consumers evicted by the producer.
    std::atomic<std::uint64_t> evicted_consumers{0};

    /// @brief Cache-line-isolated consumer slots.
    ConsumerSlot consumers[k_max_consumers]{};
};

static_assert(std::atomic<ByteOffset>::is_always_lock_free);
static_assert(std::atomic<ConsumerEpoch>::is_always_lock_free);
static_assert(std::atomic<ProcessId>::is_always_lock_free);
static_assert(std::atomic<BusState>::is_always_lock_free);
static_assert(std::atomic<SlotState>::is_always_lock_free);
#if !defined(SHM_IPC_DISABLE_CACHE_ALIGN)
static_assert(sizeof(ConsumerSlot) == k_cache_line_size);
static_assert(alignof(ControlBlock) == k_cache_line_size);
static_assert(sizeof(ControlBlock) == (2 + k_max_consumers) * k_cache_line_size);
#endif
static_assert(sizeof(ControlBlock) <= 4096);

} // namespace shm_ipc

#endif
