#ifndef SHM_IPC_BUS_CHANNEL_HPP
#define SHM_IPC_BUS_CHANNEL_HPP

#include "shm_ipc/platform.hpp"
#include "shm_ipc/ring_layout.hpp"
#include "shm_ipc/shm_region.hpp"
#include "shm_ipc/types.hpp"

#include <atomic>
#include <cstring>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>

namespace shm_ipc {

/// @brief Zero-copy writable payload slice inside the ring returned by `BusProducer::try_reserve()`.
/// Valid until `commit()` or `abort()` is called.
struct WriteGrant {
    /// @brief Writable byte slice immediately following the 16-byte `FrameHeader`.
    std::span<std::byte> payload;
    /// @brief Sequence number assigned to this frame.
    FrameSeq seq;
};

/// @brief Zero-copy read-only payload slice inside the ring returned by `BusConsumer::try_peek()`.
/// Valid until `consume()` or `consume_deferred()` is called.
struct ReadView {
    /// @brief Read-only byte slice immediately following the 16-byte `FrameHeader`.
    std::span<const std::byte> payload;
    /// @brief Sequence number written by the producer.
    FrameSeq seq;
    /// @brief Caller-defined flags written by the producer.
    FrameFlags flags;
};

namespace detail {

/// @brief Spins until the producer publishes `BusState::Ready` (or throws on timeout) and validates header
/// layout.
inline const ControlBlock* wait_and_validate_header(const ShmRegion& region, TimestampNs timeout_ns) {
    if (region.control_page_ptr() == nullptr || region.control_page_bytes() < sizeof(ControlBlock)) {
        throw std::runtime_error("invalid shared memory control region");
    }
    const ControlBlock* control_block =
        std::launder(reinterpret_cast<const ControlBlock*>(region.control_page_ptr()));
    const TimestampNs deadline_ns = monotonic_time_ns() + timeout_ns;

    // Acquire load pairs with producer's release store of `BusState::Ready` so header fields are visible.
    while (control_block->state.load(std::memory_order_acquire) != BusState::Ready) {
        if (monotonic_time_ns() >= deadline_ns) {
            throw std::runtime_error("timed out waiting for shared memory bus initialization");
        }
        cpu_pause();
    }
    if (control_block->magic != k_bus_magic) {
        throw std::runtime_error("shared memory bus magic mismatch");
    }
    if (control_block->version != k_bus_version) {
        throw std::runtime_error("shared memory bus protocol version mismatch");
    }
    if (control_block->ring_capacity_bytes != region.ring_capacity_bytes() ||
        control_block->max_consumers != k_max_consumers) {
        throw std::runtime_error("shared memory bus layout mismatch");
    }
    return control_block;
}

} // namespace detail

/// @brief Single-producer handle for a 1-to-N shared-memory bus.
/// Initializes `ControlBlock` via placement new and publishes frames via `try_reserve()` -> `commit()` /
/// `abort()`.
class BusProducer {
private:
    /// @brief Writable pointer to `ControlBlock` at offset 0 of the shared control page.
    ControlBlock* control_block_{nullptr};
    /// @brief Writable pointer to the double-mapped data ring `[0..2N)`.
    std::byte* ring_buffer_{nullptr};

    /// @brief Physical ring capacity `N` in bytes.
    ByteOffset ring_capacity_bytes_{0};
    /// @brief Bitmask `N - 1` for fast wraparound (`write_byte_offset_ & ring_index_mask_`).
    ByteOffset ring_index_mask_{0};
    /// @brief Producer-local shadow of total published bytes (avoids re-reading shared atomic).
    ByteOffset write_byte_offset_{0};
    /// @brief Cached minimum `read_offset` across active consumers (stays hot in producer L1 cache).
    ByteOffset slowest_consumer_offset_{0};

    /// @brief Next message sequence number to stamp into `FrameHeader`.
    FrameSeq next_seq_{0};
    /// @brief Max allowed consumer heartbeat age before eviction (0 disables timeout eviction).
    TimestampNs lease_timeout_ns_{5'000'000'000ULL};
    /// @brief Last observed `consumer_epoch`; mismatch triggers immediate slow-consumer refresh.
    ConsumerEpoch last_consumer_epoch_{0};
    /// @brief Aligned byte length of the currently reserved frame (0 when no reservation is open).
    ByteCount reserved_frame_bytes_{0};

    /// @brief Scans all consumer slots, evicts dead/expired consumers via CAS, and updates
    /// `slowest_consumer_offset_`.
    void refresh_slowest_consumer(ConsumerEpoch epoch) noexcept {
        const TimestampNs now_ns = monotonic_time_ns();
        ByteOffset max_lag_bytes = 0;
        bool has_active = false;

        for (std::size_t i = 0; i < k_max_consumers; ++i) {
            ConsumerSlot& slot = control_block_->consumers[i];
            // Acquire ensures consumer's `pid`, `heartbeat_ns`, and initial `read_offset` are visible.
            if (slot.state.load(std::memory_order_acquire) != SlotState::Active) {
                continue;
            }
            const ProcessId pid = slot.pid.load(std::memory_order_relaxed);
            const TimestampNs heartbeat_ns = slot.heartbeat_ns.load(std::memory_order_relaxed);
            const bool dead_pid = !is_process_alive(pid);
            const bool expired =
                lease_timeout_ns_ > 0 && now_ns > heartbeat_ns && (now_ns - heartbeat_ns) > lease_timeout_ns_;

            if (dead_pid || expired) {
                SlotState expected = SlotState::Active;
                // CAS prevents double-counting if the consumer detaches concurrently.
                if (slot.state.compare_exchange_strong(expected, SlotState::Free, std::memory_order_acq_rel,
                                                       std::memory_order_relaxed)) {
                    slot.pid.store(0, std::memory_order_relaxed);
                    control_block_->evicted_consumers.fetch_add(1, std::memory_order_relaxed);
                }
                continue;
            }

            // Acquire pairs with consumer's release store in `consume()` so reads finish before overwrite.
            const ByteOffset consumer_offset = slot.read_offset.load(std::memory_order_acquire);
            const ByteOffset lag_bytes = write_byte_offset_ - consumer_offset;
            if (!has_active || lag_bytes > max_lag_bytes) {
                max_lag_bytes = lag_bytes;
                has_active = true;
            }
        }

        slowest_consumer_offset_ = has_active ? (write_byte_offset_ - max_lag_bytes) : write_byte_offset_;
        last_consumer_epoch_ = epoch;
    }

public:
    /// @brief Placement-constructs `ControlBlock` in `region` and publishes `BusState::Ready`.
    explicit BusProducer(ShmRegion& region, TimestampNs lease_timeout_ns = 5'000'000'000ULL)
        : ring_buffer_(region.ring_buffer_ptr())
        , ring_capacity_bytes_(region.ring_capacity_bytes())
        , ring_index_mask_(region.ring_capacity_bytes() - 1)
        , lease_timeout_ns_(lease_timeout_ns) {
        if (region.is_read_only() || region.control_page_ptr() == nullptr || ring_buffer_ == nullptr) {
            throw std::invalid_argument("BusProducer requires a writable ShmRegion");
        }
        if (region.control_page_bytes() < sizeof(ControlBlock)) {
            throw std::invalid_argument("control page smaller than ControlBlock");
        }

        control_block_ = ::new (static_cast<void*>(region.control_page_ptr())) ControlBlock{};
        control_block_->version = k_bus_version;
        control_block_->magic = k_bus_magic;
        control_block_->ring_capacity_bytes = ring_capacity_bytes_;
        control_block_->ring_index_mask = ring_index_mask_;
        control_block_->max_consumers = static_cast<std::uint32_t>(k_max_consumers);
        control_block_->producer_pid = current_pid();
        // Release publishes all header fields above before consumers can see `BusState::Ready`.
        control_block_->state.store(BusState::Ready, std::memory_order_release);
    }

    BusProducer(const BusProducer&) = delete;
    BusProducer& operator=(const BusProducer&) = delete;
    BusProducer(BusProducer&&) = delete;
    BusProducer& operator=(BusProducer&&) = delete;

    /// @brief Reserves a contiguous zero-copy slice of `payload_len` bytes in the ring.
    /// Returns `std::nullopt` if another reservation is open, `payload_len` is invalid, or the ring is full.
    std::optional<WriteGrant> try_reserve(ByteCount payload_len, FrameFlags flags = 0) noexcept {
        if (payload_len == 0 || payload_len > 0xffffffffULL || reserved_frame_bytes_ != 0) {
            return std::nullopt;
        }
        const ByteCount frame_bytes = aligned_frame_bytes(payload_len);
        if (frame_bytes > ring_capacity_bytes_) {
            return std::nullopt;
        }

        const ConsumerEpoch epoch = control_block_->consumer_epoch.load(std::memory_order_acquire);
#if defined(SHM_IPC_DISABLE_SHADOW_CACHE)
        refresh_slowest_consumer(epoch);
#else
        if (epoch != last_consumer_epoch_) {
            refresh_slowest_consumer(epoch);
        }
#endif

        if ((write_byte_offset_ - slowest_consumer_offset_) + frame_bytes > ring_capacity_bytes_) {
            refresh_slowest_consumer(control_block_->consumer_epoch.load(std::memory_order_acquire));
            if ((write_byte_offset_ - slowest_consumer_offset_) + frame_bytes > ring_capacity_bytes_) {
                control_block_->backpressure_stalls.fetch_add(1, std::memory_order_relaxed);
                return std::nullopt;
            }
        }

        std::byte* frame_ptr = ring_buffer_ + (write_byte_offset_ & ring_index_mask_);
        FrameHeader frame_header{static_cast<std::uint32_t>(payload_len), flags, next_seq_};
        std::memcpy(frame_ptr, &frame_header, sizeof(FrameHeader));
        reserved_frame_bytes_ = frame_bytes;

        return WriteGrant{std::span<std::byte>(frame_ptr + sizeof(FrameHeader), payload_len), next_seq_};
    }

    /// @brief Publishes the currently reserved frame to all consumers via a release store on `write_offset`.
    void commit() noexcept {
        if (reserved_frame_bytes_ == 0) {
            return;
        }
        write_byte_offset_ += reserved_frame_bytes_;
        reserved_frame_bytes_ = 0;
        ++next_seq_;
        control_block_->published_frames.store(next_seq_, std::memory_order_relaxed);
        // Release ensures FrameHeader + caller payload writes are visible before new `write_offset`.
        control_block_->write_offset.store(write_byte_offset_, std::memory_order_release);
    }

    /// @brief Cancels the open reservation without advancing `write_offset` or `next_seq_`.
    void abort() noexcept {
        reserved_frame_bytes_ = 0;
    }

    /// @brief Counts consumer slots currently in `SlotState::Active`.
    std::size_t active_consumers() const noexcept {
        std::size_t count = 0;
        for (std::size_t i = 0; i < k_max_consumers; ++i) {
            if (control_block_->consumers[i].state.load(std::memory_order_acquire) == SlotState::Active) {
                ++count;
            }
        }
        return count;
    }

    /// @brief Returns total committed frames published by this producer.
    FrameSeq published_frames() const noexcept {
        return next_seq_;
    }

    /// @brief Returns total consumers evicted for dead PID or expired heartbeat lease.
    std::uint64_t evicted_consumers() const noexcept {
        return control_block_->evicted_consumers.load(std::memory_order_relaxed);
    }

    /// @brief Returns total `try_reserve()` calls rejected due to slow-consumer backpressure.
    std::uint64_t backpressure_stalls() const noexcept {
        return control_block_->backpressure_stalls.load(std::memory_order_relaxed);
    }
};

/// @brief Independent consumer handle attached to one `ConsumerSlot` on the shared-memory bus.
/// Reads frames zero-copy via `try_peek()` -> `consume()` (or batched `consume_deferred()` + `flush()`).
class BusConsumer {
private:
    /// @brief Writable pointer to `ControlBlock` (needed to update our slot and `consumer_epoch`).
    ControlBlock* control_block_{nullptr};
    /// @brief Direct pointer to the single `ConsumerSlot` claimed by this consumer.
    ConsumerSlot* slot_{nullptr};
    /// @brief Read-only pointer to the double-mapped ring `[0..2N)` (consumers never mutate ring bytes).
    const std::byte* ring_buffer_{nullptr};

    /// @brief Bitmask `N - 1` for fast wraparound (`read_byte_offset_ & ring_index_mask_`).
    ByteOffset ring_index_mask_{0};
    /// @brief Next byte offset to read from the ring.
    ByteOffset read_byte_offset_{0};
    /// @brief Consumer-local shadow of producer `write_offset` (avoids cross-core reads during bursts).
    ByteOffset last_producer_offset_{0};

    /// @brief Local count of finished frames written to `slot_->consumed_frames`.
    FrameSeq consumed_count_{0};
    /// @brief Aligned byte length of the frame currently returned by `try_peek()` (0 when idle).
    ByteCount peeked_frame_bytes_{0};
    /// @brief Claimed index in `control_block_->consumers[0..7]`.
    std::size_t slot_index_{0};
    /// @brief Frames consumed since last heartbeat write (refreshes every 1024 frames).
    std::uint64_t ops_since_heartbeat_{0};
    /// @brief If true, destructor releases the slot back to `SlotState::Free` and bumps `consumer_epoch`.
    bool detach_on_destroy_{true};

    /// @brief Writes `monotonic_time_ns()` to `slot_->heartbeat_ns` and resets `ops_since_heartbeat_`.
    void update_heartbeat() noexcept {
        slot_->heartbeat_ns.store(monotonic_time_ns(), std::memory_order_relaxed);
        ops_since_heartbeat_ = 0;
    }

public:
    /// @brief Waits for `BusState::Ready`, claims one free slot via 3-state CAS, and joins at the stream
    /// tail.
    explicit BusConsumer(ShmRegion& region, TimestampNs init_timeout_ns = 2'000'000'000ULL)
        : ring_buffer_(region.ring_buffer_ptr())
        , ring_index_mask_{region.ring_capacity_bytes() - 1} {
        if (region.is_read_only() || region.control_page_ptr() == nullptr || ring_buffer_ == nullptr) {
            throw std::invalid_argument("BusConsumer requires a writable ShmRegion");
        }
        (void)detail::wait_and_validate_header(region, init_timeout_ns);
        control_block_ = std::launder(reinterpret_cast<ControlBlock*>(region.control_page_ptr()));

        bool claimed = false;
        for (std::size_t i{}; i < k_max_consumers; ++i) {
            SlotState expected = SlotState::Free;
            if (control_block_->consumers[i].state.compare_exchange_strong(
                    expected, SlotState::Claiming, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                slot_index_ = i;
                slot_ = &control_block_->consumers[i];
                claimed = true;
                break;
            }
        }
        if (!claimed) {
            throw std::runtime_error("no free consumer slots available");
        }

        const ByteOffset start_offset = control_block_->write_offset.load(std::memory_order_acquire);
        read_byte_offset_ = start_offset;
        last_producer_offset_ = start_offset;

        // Fill slot metadata while state is still `Claiming` (invisible to producer eviction).
        slot_->pid.store(current_pid(), std::memory_order_relaxed);
        slot_->consumed_frames.store(0, std::memory_order_relaxed);
        slot_->heartbeat_ns.store(monotonic_time_ns(), std::memory_order_relaxed);
        slot_->read_offset.store(start_offset, std::memory_order_relaxed);
        // Release publishes all 4 fields above before producer can observe `SlotState::Active`.
        slot_->state.store(SlotState::Active, std::memory_order_release);
        control_block_->consumer_epoch.fetch_add(1, std::memory_order_release);
    }

    BusConsumer(const BusConsumer&) = delete;
    BusConsumer& operator=(const BusConsumer&) = delete;
    BusConsumer(BusConsumer&&) = delete;
    BusConsumer& operator=(BusConsumer&&) = delete;

    /// @brief Releases the claimed slot back to `SlotState::Free` unless disabled for crash tests.
    ~BusConsumer() noexcept {
        if (slot_ != nullptr && detach_on_destroy_) {
            slot_->state.store(SlotState::Free, std::memory_order_release);
            slot_->pid.store(0, std::memory_order_relaxed);
            control_block_->consumer_epoch.fetch_add(1, std::memory_order_release);
        }
    }

    /// @brief Disables destructor cleanup so tests can simulate a crashed consumer without killing the
    /// process.
    void detach_without_cleanup_for_test() noexcept {
        detach_on_destroy_ = false;
    }

    /// @brief Returns true if this consumer's slot is still in `SlotState::Active` (not evicted).
    bool is_active() const noexcept {
        return slot_->state.load(std::memory_order_acquire) == SlotState::Active;
    }

    /// @brief Returns the claimed slot index (`0..k_max_consumers - 1`).
    std::size_t slot_index() const noexcept {
        return slot_index_;
    }

    /// @brief Returns a zero-copy `ReadView` of the next unread frame, or `std::nullopt` if empty/peeked.
    std::optional<ReadView> try_peek() noexcept {
        if (peeked_frame_bytes_ != 0) {
            return std::nullopt;
        }

#if defined(SHM_IPC_DISABLE_SHADOW_CACHE)
        last_producer_offset_ = control_block_->write_offset.load(std::memory_order_acquire);
        if (read_byte_offset_ == last_producer_offset_) {
            update_heartbeat();
            return std::nullopt;
        }
#else
        if (read_byte_offset_ == last_producer_offset_) {
            // Acquire pairs with producer's release store in `commit()` so frame bytes are visible.
            last_producer_offset_ = control_block_->write_offset.load(std::memory_order_acquire);
            if (read_byte_offset_ == last_producer_offset_) {
                update_heartbeat();
                return std::nullopt;
            }
        }
#endif

        const std::byte* frame_ptr = ring_buffer_ + (read_byte_offset_ & ring_index_mask_);
        FrameHeader frame_header{};
        std::memcpy(&frame_header, frame_ptr, sizeof(FrameHeader));
        peeked_frame_bytes_ = aligned_frame_bytes(frame_header.payload_len);

        return ReadView{std::span<const std::byte>(frame_ptr + sizeof(FrameHeader), frame_header.payload_len),
                        frame_header.seq, frame_header.flags};
    }

    /// @brief Advances `read_byte_offset_`, publishes it with release ordering, and refreshes heartbeat
    /// periodically.
    void consume() noexcept {
        if (peeked_frame_bytes_ == 0) {
            return;
        }
        read_byte_offset_ += peeked_frame_bytes_;
        peeked_frame_bytes_ = 0;
        ++consumed_count_;
        slot_->consumed_frames.store(consumed_count_, std::memory_order_relaxed);
        // Release ensures all payload reads finished before producer may overwrite these ring bytes.
        slot_->read_offset.store(read_byte_offset_, std::memory_order_release);
        if (++ops_since_heartbeat_ >= 1024) {
            update_heartbeat();
        }
    }

    /// @brief Advances local `read_byte_offset_` only (call `flush()` after a batch to publish to shared
    /// memory).
    void consume_deferred() noexcept {
        if (peeked_frame_bytes_ == 0) {
            return;
        }
        read_byte_offset_ += peeked_frame_bytes_;
        peeked_frame_bytes_ = 0;
        ++consumed_count_;
    }

    /// @brief Publishes deferred `consumed_count_`, `read_byte_offset_` (release), and heartbeat to shared
    /// memory.
    void flush() noexcept {
        slot_->consumed_frames.store(consumed_count_, std::memory_order_relaxed);
        // Release ensures all payload reads finished before producer may overwrite these ring bytes.
        slot_->read_offset.store(read_byte_offset_, std::memory_order_release);
        update_heartbeat();
    }
};

/// @brief Point-in-time read-only snapshot of one `ConsumerSlot` collected by `BusObserver`.
struct ConsumerSnapshot {
    /// @brief Slot index in `ControlBlock::consumers[0..7]`.
    std::size_t slot_index;
    /// @brief Observed slot lifecycle state (`Free`, `Claiming`, or `Active`).
    SlotState state;
    /// @brief OS PID stored in the slot (0 when free).
    ProcessId pid;
    /// @brief Observed consumer byte cursor.
    ByteOffset read_offset;
    /// @brief Unread bytes behind the producer (`write_offset - read_offset`, clamped to ring capacity).
    ByteOffset lag_bytes;
    /// @brief Total frames finished by this consumer.
    FrameSeq consumed_frames;
    /// @brief Elapsed nanoseconds since the consumer's last heartbeat update.
    TimestampNs heartbeat_age_ns;
};

/// @brief Point-in-time read-only telemetry snapshot of the entire bus and all consumer slots.
struct BusSnapshot {
    /// @brief OS PID of the producer that initialized the control block.
    ProcessId producer_pid;
    /// @brief Physical ring byte capacity `N`.
    ByteOffset ring_capacity_bytes;
    /// @brief Observed producer byte cursor.
    ByteOffset write_offset;
    /// @brief Total frames committed by the producer.
    FrameSeq published_frames;
    /// @brief Total `try_reserve()` backpressure stalls.
    std::uint64_t backpressure_stalls;
    /// @brief Total consumers evicted for dead PID or expired heartbeat lease.
    std::uint64_t evicted_consumers;
    /// @brief Per-slot telemetry for all `k_max_consumers` slots.
    ConsumerSnapshot consumers[k_max_consumers];
};

/// @brief Passive read-only telemetry reader safe for `OpenMode::AttachReadOnly` (`PROT_READ`) mappings.
/// Never writes to shared memory and never blocks or synchronizes with the producer hot path.
class BusObserver {
private:
    /// @brief Read-only pointer to `ControlBlock` at offset 0 of the shared control page.
    const ControlBlock* control_block_{nullptr};

public:
    /// @brief Waits for `BusState::Ready` and validates header layout without writing to `region`.
    explicit BusObserver(const ShmRegion& region, TimestampNs init_timeout_ns = 2'000'000'000ULL)
        : control_block_(detail::wait_and_validate_header(region, init_timeout_ns)) {}

    /// @brief Captures a non-blocking snapshot of producer counters and all consumer slots.
    BusSnapshot snapshot() const noexcept {
        BusSnapshot out{};
        const TimestampNs now_ns = monotonic_time_ns();
        out.producer_pid = control_block_->producer_pid;
        out.ring_capacity_bytes = control_block_->ring_capacity_bytes;
        out.published_frames = control_block_->published_frames.load(std::memory_order_relaxed);
        out.backpressure_stalls = control_block_->backpressure_stalls.load(std::memory_order_relaxed);
        out.evicted_consumers = control_block_->evicted_consumers.load(std::memory_order_relaxed);

        // Load every consumer's `read_offset` BEFORE loading `write_offset` so `write_offset >= read_offset`
        // holds and unsigned subtraction cannot underflow.
        ByteOffset read_offsets[k_max_consumers]{};
        for (std::size_t i{}; i < k_max_consumers; ++i) {
            const ConsumerSlot& slot = control_block_->consumers[i];
            ConsumerSnapshot& out_slot = out.consumers[i];
            out_slot.slot_index = i;
            out_slot.state = slot.state.load(std::memory_order_acquire);
            out_slot.pid = slot.pid.load(std::memory_order_relaxed);
            read_offsets[i] = slot.read_offset.load(std::memory_order_acquire);
            out_slot.read_offset = read_offsets[i];
            out_slot.consumed_frames = slot.consumed_frames.load(std::memory_order_relaxed);
            const TimestampNs heartbeat_ns = slot.heartbeat_ns.load(std::memory_order_relaxed);
            out_slot.heartbeat_age_ns =
                (heartbeat_ns > 0 && now_ns > heartbeat_ns) ? (now_ns - heartbeat_ns) : 0;
        }

        const ByteOffset write_offset = control_block_->write_offset.load(std::memory_order_acquire);
        out.write_offset = write_offset;
        for (std::size_t i{}; i < k_max_consumers; ++i) {
            if (ConsumerSnapshot& out_slot = out.consumers[i]; out_slot.state == SlotState::Active) {
                const ByteOffset diff = write_offset - read_offsets[i];
                out_slot.lag_bytes = diff > out.ring_capacity_bytes ? out.ring_capacity_bytes : diff;
            }
        }
        return out;
    }
};

} // namespace shm_ipc

#endif
