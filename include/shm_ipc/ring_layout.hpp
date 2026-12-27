#ifndef SHM_IPC_RING_LAYOUT_HPP
#define SHM_IPC_RING_LAYOUT_HPP

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace shm_ipc {

inline constexpr std::uint64_t k_bus_magic = 0x53484D4950433031ULL;
inline constexpr std::uint32_t k_bus_version = 1;
#if defined(__APPLE__) && defined(__aarch64__)
inline constexpr std::size_t k_cache_line_size = 128;
#else
inline constexpr std::size_t k_cache_line_size = 64;
#endif
inline constexpr std::size_t k_frame_align = 8;
inline constexpr std::size_t k_max_consumers = 8;

inline constexpr std::uint32_t k_bus_state_initializing = 0;
inline constexpr std::uint32_t k_bus_state_ready = 1;

inline constexpr std::uint32_t k_slot_free = 0;
inline constexpr std::uint32_t k_slot_claiming = 1;
inline constexpr std::uint32_t k_slot_active = 2;

struct alignas(k_frame_align) FrameHeader {
    std::uint32_t payload_len;
    std::uint32_t flags;
    std::uint64_t seq;
};

static_assert(sizeof(FrameHeader) == 16);
static_assert(alignof(FrameHeader) == k_frame_align);
static_assert(std::is_trivially_copyable_v<FrameHeader>);

constexpr std::size_t align_up(std::size_t value, std::size_t alignment) noexcept {
    return (value + alignment - 1) & ~(alignment - 1);
}

constexpr std::size_t frame_stride(std::size_t payload_len) noexcept {
    return align_up(sizeof(FrameHeader) + payload_len, k_frame_align);
}

struct alignas(k_cache_line_size) ConsumerSlot {
    std::atomic<std::uint64_t> read_pos{0};
    std::atomic<std::uint64_t> consumed_frames{0};
    std::atomic<std::uint64_t> heartbeat_ns{0};
    std::atomic<std::int32_t> pid{0};
    std::atomic<std::uint32_t> state{k_slot_free};
};

struct alignas(k_cache_line_size) ControlBlock {
    std::atomic<std::uint32_t> state{k_bus_state_initializing};
    std::uint32_t version{0};
    std::uint64_t magic{0};
    std::uint64_t data_capacity{0};
    std::uint64_t mask{0};
    std::uint32_t max_consumers{0};
    std::int32_t producer_pid{0};
    std::atomic<std::uint32_t> consumer_epoch{0};

    alignas(k_cache_line_size) std::atomic<std::uint64_t> write_pos{0};
    std::atomic<std::uint64_t> published_frames{0};
    std::atomic<std::uint64_t> backpressure_stalls{0};
    std::atomic<std::uint64_t> evicted_consumers{0};

    ConsumerSlot consumers[k_max_consumers]{};
};

static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
static_assert(std::atomic<std::uint32_t>::is_always_lock_free);
static_assert(std::atomic<std::int32_t>::is_always_lock_free);
static_assert(sizeof(ConsumerSlot) == k_cache_line_size);
static_assert(alignof(ControlBlock) == k_cache_line_size);
static_assert(sizeof(ControlBlock) <= 4096);
static_assert(sizeof(ControlBlock) == (2 + k_max_consumers) * k_cache_line_size);

} // namespace shm_ipc

#endif
