#ifndef SHM_IPC_BUS_CHANNEL_HPP
#define SHM_IPC_BUS_CHANNEL_HPP

#include "shm_ipc/platform.hpp"
#include "shm_ipc/ring_layout.hpp"
#include "shm_ipc/shm_region.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>

namespace shm_ipc {

struct WriteGrant {
    std::span<std::byte> payload;
    std::uint64_t seq;
};

struct ReadView {
    std::span<const std::byte> payload;
    std::uint64_t seq;
    std::uint32_t flags;
};

namespace detail {

inline const ControlBlock* wait_and_validate_header(const ShmRegion& region, std::uint64_t timeout_ns) {
    if (region.control_bytes() == nullptr || region.control_size() < sizeof(ControlBlock)) {
        throw std::runtime_error("invalid shared memory control region");
    }
    const ControlBlock* ctrl = std::launder(reinterpret_cast<const ControlBlock*>(region.control_bytes()));
    const std::uint64_t deadline = monotonic_time_ns() + timeout_ns;
    while (ctrl->state.load(std::memory_order_acquire) != k_bus_state_ready) {
        if (monotonic_time_ns() >= deadline) {
            throw std::runtime_error("timed out waiting for shared memory bus initialization");
        }
        cpu_pause();
    }
    if (ctrl->magic != k_bus_magic) {
        throw std::runtime_error("shared memory bus magic mismatch");
    }
    if (ctrl->version != k_bus_version) {
        throw std::runtime_error("shared memory bus protocol version mismatch");
    }
    if (ctrl->data_capacity != region.data_capacity() || ctrl->max_consumers != k_max_consumers) {
        throw std::runtime_error("shared memory bus layout mismatch");
    }
    return ctrl;
}

} // namespace detail

class BusProducer {
private:
    ControlBlock* ctrl_{nullptr};
    std::byte* data_{nullptr};
    std::uint64_t capacity_{0};
    std::uint64_t mask_{0};
    std::uint64_t write_pos_{0};
    std::uint64_t cached_min_read_pos_{0};
    std::uint64_t next_seq_{0};
    std::uint64_t lease_timeout_ns_{5'000'000'000ULL};
    std::uint32_t seen_epoch_{0};
    std::size_t pending_stride_{0};

    void refresh_min_read_pos(std::uint32_t epoch) noexcept {
        const std::uint64_t now = monotonic_time_ns();
        std::uint64_t max_lag = 0;
        bool has_active = false;

        for (std::size_t i = 0; i < k_max_consumers; ++i) {
            ConsumerSlot& slot = ctrl_->consumers[i];
            if (slot.state.load(std::memory_order_acquire) != k_slot_active) {
                continue;
            }
            const std::int32_t pid = slot.pid.load(std::memory_order_relaxed);
            const std::uint64_t hb = slot.heartbeat_ns.load(std::memory_order_relaxed);
            const bool dead_pid = !is_process_alive(pid);
            const bool expired = lease_timeout_ns_ > 0 && now > hb && (now - hb) > lease_timeout_ns_;

            if (dead_pid || expired) {
                std::uint32_t expected = k_slot_active;
                if (slot.state.compare_exchange_strong(expected, k_slot_free, std::memory_order_acq_rel,
                                                       std::memory_order_relaxed)) {
                    slot.pid.store(0, std::memory_order_relaxed);
                    ctrl_->evicted_consumers.fetch_add(1, std::memory_order_relaxed);
                }
                continue;
            }

            const std::uint64_t r = slot.read_pos.load(std::memory_order_acquire);
            const std::uint64_t lag = write_pos_ - r;
            if (!has_active || lag > max_lag) {
                max_lag = lag;
                has_active = true;
            }
        }

        cached_min_read_pos_ = has_active ? (write_pos_ - max_lag) : write_pos_;
        seen_epoch_ = epoch;
    }

public:
    explicit BusProducer(ShmRegion& region, std::uint64_t lease_timeout_ns = 5'000'000'000ULL)
        : data_(region.data_bytes())
        , capacity_(region.data_capacity())
        , mask_(region.data_capacity() - 1)
        , lease_timeout_ns_(lease_timeout_ns) {
        if (region.is_read_only() || region.control_bytes() == nullptr || data_ == nullptr) {
            throw std::invalid_argument("BusProducer requires a writable ShmRegion");
        }
        if (region.control_size() < sizeof(ControlBlock)) {
            throw std::invalid_argument("control page smaller than ControlBlock");
        }

        ctrl_ = ::new (static_cast<void*>(region.control_bytes())) ControlBlock{};
        ctrl_->version = k_bus_version;
        ctrl_->magic = k_bus_magic;
        ctrl_->data_capacity = capacity_;
        ctrl_->mask = mask_;
        ctrl_->max_consumers = static_cast<std::uint32_t>(k_max_consumers);
        ctrl_->producer_pid = current_pid();
        ctrl_->state.store(k_bus_state_ready, std::memory_order_release);
    }

    BusProducer(const BusProducer&) = delete;
    BusProducer& operator=(const BusProducer&) = delete;
    BusProducer(BusProducer&&) = delete;
    BusProducer& operator=(BusProducer&&) = delete;

    std::optional<WriteGrant> try_reserve(std::size_t payload_len, std::uint32_t flags = 0) noexcept {
        if (payload_len == 0 || payload_len > 0xffffffffULL || pending_stride_ != 0) {
            return std::nullopt;
        }
        const std::size_t stride = frame_stride(payload_len);
        if (stride > capacity_) {
            return std::nullopt;
        }

        const std::uint32_t epoch = ctrl_->consumer_epoch.load(std::memory_order_acquire);
        if (epoch != seen_epoch_) {
            refresh_min_read_pos(epoch);
        }

        if ((write_pos_ - cached_min_read_pos_) + stride > capacity_) {
            refresh_min_read_pos(ctrl_->consumer_epoch.load(std::memory_order_acquire));
            if ((write_pos_ - cached_min_read_pos_) + stride > capacity_) {
                ctrl_->backpressure_stalls.fetch_add(1, std::memory_order_relaxed);
                return std::nullopt;
            }
        }

        std::byte* slot_ptr = data_ + (write_pos_ & mask_);
        FrameHeader hdr{static_cast<std::uint32_t>(payload_len), flags, next_seq_};
        std::memcpy(slot_ptr, &hdr, sizeof(FrameHeader));
        pending_stride_ = stride;

        return WriteGrant{std::span<std::byte>(slot_ptr + sizeof(FrameHeader), payload_len), next_seq_};
    }

    void commit() noexcept {
        if (pending_stride_ == 0) {
            return;
        }
        write_pos_ += pending_stride_;
        pending_stride_ = 0;
        ++next_seq_;
        ctrl_->published_frames.store(next_seq_, std::memory_order_relaxed);
        ctrl_->write_pos.store(write_pos_, std::memory_order_release);
    }

    void abort() noexcept {
        pending_stride_ = 0;
    }

    std::size_t active_consumers() const noexcept {
        std::size_t count = 0;
        for (std::size_t i{}; i < k_max_consumers; ++i) {
            if (ctrl_->consumers[i].state.load(std::memory_order_acquire) == k_slot_active) {
                ++count;
            }
        }
        return count;
    }

    std::uint64_t published_frames() const noexcept {
        return next_seq_;
    }

    std::uint64_t evicted_consumers() const noexcept {
        return ctrl_->evicted_consumers.load(std::memory_order_relaxed);
    }

    std::uint64_t backpressure_stalls() const noexcept {
        return ctrl_->backpressure_stalls.load(std::memory_order_relaxed);
    }
};

class BusConsumer {
private:
    ControlBlock* ctrl_{nullptr};
    ConsumerSlot* slot_{nullptr};
    const std::byte* data_{nullptr};
    std::uint64_t mask_{0};
    std::uint64_t read_pos_{0};
    std::uint64_t capacity_{0};

public:
    explicit BusConsumer(ShmRegion& region, std::uint64_t init_timeout_ns = 2'000'000'000ULL)
        : data_(region.data_bytes())
        , capacity_(region.data_capacity()) {}

    BusConsumer(const BusConsumer&) = delete;
    BusConsumer& operator=(const BusConsumer&) = delete;
    BusConsumer(BusConsumer&&) = delete;
    BusConsumer& operator=(BusConsumer&&) = delete;

    ~BusConsumer() noexcept {}

    void detach_without_cleanup_for_test() noexcept;
    bool is_active() const noexcept;
    std::size_t slot_index() const noexcept;
    std::optional<ReadView> try_peek() noexcept;
    void consume() noexcept;
    void consume_deferred() noexcept;
    void flush() noexcept;
};

} // namespace shm_ipc

#endif
