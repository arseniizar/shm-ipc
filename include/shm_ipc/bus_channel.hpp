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
};

} // namespace shm_ipc

#endif
