#include "shm_ipc/bus_channel.hpp"
#include "shm_ipc/platform.hpp"
#include "shm_ipc/shm_region.hpp"
#include "shm_ipc/types.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string>
#include <sys/wait.h>
#include <type_traits>
#include <unistd.h>

namespace {

/// @brief Fixed-point price ladder bounds (1 tick = 0.01; avoids floating-point rounding on prices).
constexpr std::int64_t k_base_tick = 10'000;
constexpr std::size_t k_ladder_levels = 256;

enum class Side : std::uint8_t {
    Bid = 0,
    Ask = 1,
};

/// @brief Stored inside `FrameHeader::flags` to tag variable-sized market-data structs on the wire.
enum class EventType : shm_ipc::FrameFlags {
    AddOrder = 1,
    CancelOrder = 2,
    Trade = 3,
    EndOfStream = 4,
};

struct OrderBookEvent {
    std::int64_t price_ticks;
    std::int64_t qty;
    Side side;
    std::uint8_t pad[7]{};
};

struct TradeEvent {
    std::int64_t price_ticks;
    std::int64_t qty;
};

static_assert(std::is_trivially_copyable_v<OrderBookEvent>);
static_assert(std::is_trivially_copyable_v<TradeEvent>);

/// @brief Zero-allocation flat-array L2 order book indexed directly by `(price_ticks - k_base_tick)`.
class FlatOrderBook {
private:
    std::array<std::int64_t, k_ladder_levels> bid_qty_{};
    std::array<std::int64_t, k_ladder_levels> ask_qty_{};

    static std::size_t to_index(std::int64_t price_ticks) noexcept {
        if (price_ticks < k_base_tick) {
            return 0;
        }
        const std::size_t offset = static_cast<std::size_t>(price_ticks - k_base_tick);
        return std::min(offset, k_ladder_levels - 1);
    }

public:
    void on_add(const OrderBookEvent& ev) noexcept {
        const std::size_t idx = to_index(ev.price_ticks);
        if (ev.side == Side::Bid) {
            bid_qty_[idx] += ev.qty;
        } else {
            ask_qty_[idx] += ev.qty;
        }
    }

    void on_cancel(const OrderBookEvent& ev) noexcept {
        const std::size_t idx = to_index(ev.price_ticks);
        std::int64_t& level = (ev.side == Side::Bid) ? bid_qty_[idx] : ask_qty_[idx];
        level = std::max<std::int64_t>(0, level - ev.qty);
    }

    void on_trade(const TradeEvent& ev) noexcept {
        const std::size_t idx = to_index(ev.price_ticks);
        if (ask_qty_[idx] > 0) {
            ask_qty_[idx] = std::max<std::int64_t>(0, ask_qty_[idx] - ev.qty);
        } else if (bid_qty_[idx] > 0) {
            bid_qty_[idx] = std::max<std::int64_t>(0, bid_qty_[idx] - ev.qty);
        }
    }

    std::int64_t best_bid_tick() const noexcept {
        for (std::ptrdiff_t i = static_cast<std::ptrdiff_t>(k_ladder_levels) - 1; i >= 0; --i) {
            if (bid_qty_[static_cast<std::size_t>(i)] > 0) {
                return k_base_tick + static_cast<std::int64_t>(i);
            }
        }
        return 0;
    }

    std::int64_t best_ask_tick() const noexcept {
        for (std::size_t i = 0; i < k_ladder_levels; ++i) {
            if (ask_qty_[i] > 0) {
                return k_base_tick + static_cast<std::int64_t>(i);
            }
        }
        return 0;
    }

    std::int64_t total_resting_qty() const noexcept {
        std::int64_t total = 0;
        for (std::size_t i = 0; i < k_ladder_levels; ++i) {
            total += bid_qty_[i] + ask_qty_[i];
        }
        return total;
    }
};

template <typename T>
void send_event(shm_ipc::BusProducer& producer, EventType type, const T& ev) noexcept {
    std::optional<shm_ipc::WriteGrant> grant;
    while (!(grant = producer.try_reserve(sizeof(T), static_cast<shm_ipc::FrameFlags>(type))).has_value()) {
        shm_ipc::cpu_pause();
    }
    std::memcpy(grant->payload.data(), &ev, sizeof(T));
    producer.commit();
}

/// @brief Consumer process 1: maintains the flat L2 order book from the shared feed.
[[noreturn]] void run_order_book_process(const std::string& shm_name, shm_ipc::ByteCount capacity) {
    try {
        {
            shm_ipc::ShmRegion reg(shm_name, capacity, shm_ipc::OpenMode::AttachReadWrite);
            shm_ipc::BusConsumer consumer(reg);
            FlatOrderBook book;
            shm_ipc::FrameSeq processed = 0;

            for (;;) {
                std::optional<shm_ipc::ReadView> view;
                while (!(view = consumer.try_peek()).has_value()) {
                    shm_ipc::cpu_pause();
                }
                const auto type = static_cast<EventType>(view->flags);
                if (type == EventType::AddOrder) {
                    OrderBookEvent ev{};
                    std::memcpy(&ev, view->payload.data(), sizeof(ev));
                    book.on_add(ev);
                } else if (type == EventType::CancelOrder) {
                    OrderBookEvent ev{};
                    std::memcpy(&ev, view->payload.data(), sizeof(ev));
                    book.on_cancel(ev);
                } else if (type == EventType::Trade) {
                    TradeEvent ev{};
                    std::memcpy(&ev, view->payload.data(), sizeof(ev));
                    book.on_trade(ev);
                }
                consumer.consume();
                if (type == EventType::EndOfStream) {
                    break;
                }
                ++processed;
            }

            const std::int64_t bid = book.best_bid_tick();
            const std::int64_t ask = book.best_ask_tick();
            std::cout << "[order_book slot=" << consumer.slot_index() << "] events=" << processed
                      << " best_bid=" << std::fixed << std::setprecision(2)
                      << (static_cast<long double>(bid) / 100.0L)
                      << " best_ask=" << (static_cast<long double>(ask) / 100.0L)
                      << " spread_ticks=" << (ask - bid) << " resting_qty=" << book.total_resting_qty()
                      << "\n"
                      << std::flush;
        }
        ::_exit(0);
    } catch (...) {
        ::_exit(1);
    }
}

/// @brief Consumer process 2: independent audit/risk subscriber reading the exact same shared RAM stream.
[[noreturn]] void run_audit_process(const std::string& shm_name, shm_ipc::ByteCount capacity) {
    try {
        {
            shm_ipc::ShmRegion reg(shm_name, capacity, shm_ipc::OpenMode::AttachReadWrite);
            shm_ipc::BusConsumer consumer(reg);
            std::uint64_t trades = 0;
            std::int64_t total_shares = 0;
            std::int64_t notional_ticks = 0;

            for (;;) {
                std::optional<shm_ipc::ReadView> view;
                while (!(view = consumer.try_peek()).has_value()) {
                    shm_ipc::cpu_pause();
                }
                const auto type = static_cast<EventType>(view->flags);
                if (type == EventType::Trade) {
                    TradeEvent ev{};
                    std::memcpy(&ev, view->payload.data(), sizeof(ev));
                    ++trades;
                    total_shares += ev.qty;
                    notional_ticks += ev.price_ticks * ev.qty;
                }
                consumer.consume();
                if (type == EventType::EndOfStream) {
                    break;
                }
            }

            std::cout << "[audit_risk slot=" << consumer.slot_index() << "] trades=" << trades
                      << " shares=" << total_shares << " notional=" << std::fixed << std::setprecision(2)
                      << (static_cast<long double>(notional_ticks) / 100.0L) << "\n"
                      << std::flush;
        }
        ::_exit(0);
    } catch (...) {
        ::_exit(1);
    }
}

} // namespace

int main() {
    try {
        const shm_ipc::ByteCount capacity = shm_ipc::page_size() * 16;
        const std::string shm_name = "/shm_ex_lob_" + std::to_string(::getpid());

        shm_ipc::ShmRegion::unlink(shm_name);
        shm_ipc::ShmRegion prod_reg(shm_name, capacity, shm_ipc::OpenMode::CreateExclusive, true);
        shm_ipc::BusProducer producer(prod_reg);

        shm_ipc::ShmRegion obs_reg(shm_name, capacity, shm_ipc::OpenMode::AttachReadOnly);
        shm_ipc::BusObserver observer(obs_reg);

        const pid_t book_pid = ::fork();
        if (book_pid < 0) {
            throw std::runtime_error("fork(order_book) failed");
        }
        if (book_pid == 0) {
            run_order_book_process(shm_name, capacity);
        }

        const pid_t audit_pid = ::fork();
        if (audit_pid < 0) {
            throw std::runtime_error("fork(audit_risk) failed");
        }
        if (audit_pid == 0) {
            run_audit_process(shm_name, capacity);
        }

        while (producer.active_consumers() < 2) {
            shm_ipc::cpu_pause();
        }

        constexpr std::uint64_t k_events = 10'000;
        for (std::uint64_t i = 0; i < k_events; ++i) {
            const std::uint64_t mod = i % 10;
            if (mod < 6) {
                const bool is_bid = (i % 2) == 0;
                const std::int64_t tick = is_bid ? (k_base_tick + 100 - static_cast<std::int64_t>(i % 15))
                                                 : (k_base_tick + 102 + static_cast<std::int64_t>(i % 15));
                send_event(producer, EventType::AddOrder,
                           OrderBookEvent{tick, 10 + static_cast<std::int64_t>(i % 50),
                                          is_bid ? Side::Bid : Side::Ask});
            } else if (mod < 8) {
                const bool is_bid = (i % 2) == 0;
                const std::int64_t tick = is_bid ? (k_base_tick + 100 - static_cast<std::int64_t>(i % 15))
                                                 : (k_base_tick + 102 + static_cast<std::int64_t>(i % 15));
                send_event(producer, EventType::CancelOrder, OrderBookEvent{tick, 5, is_bid ? Side::Bid : Side::Ask});
            } else {
                const std::int64_t tick = k_base_tick + 102 + static_cast<std::int64_t>(i % 5);
                send_event(producer, EventType::Trade, TradeEvent{tick, 10});
            }
        }

        const std::uint8_t eos = 1;
        send_event(producer, EventType::EndOfStream, eos);

        int status = 0;
        if (::waitpid(book_pid, &status, 0) != book_pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            throw std::runtime_error("order_book process failed");
        }
        if (::waitpid(audit_pid, &status, 0) != audit_pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            throw std::runtime_error("audit_risk process failed");
        }

        const shm_ipc::BusSnapshot snap = observer.snapshot();
        std::cout << "[observer PROT_READ] published=" << snap.published_frames
                  << " stalls=" << snap.backpressure_stalls << " evicted=" << snap.evicted_consumers << "\n";
    } catch (const std::exception& ex) {
        std::cerr << "order_book_feed error: " << ex.what() << "\n";
        return 1;
    }
    return 0;
}
