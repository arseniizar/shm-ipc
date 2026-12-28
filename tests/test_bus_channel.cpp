#include "shm_ipc/bus_channel.hpp"
#include "shm_ipc/platform.hpp"
#include "shm_ipc/shm_region.hpp"
#include "shm_ipc/types.hpp"
#include "test_check.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <signal.h>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

using shm_ipc::BusConsumer;
using shm_ipc::BusObserver;
using shm_ipc::BusProducer;
using shm_ipc::BusSnapshot;
using shm_ipc::ByteCount;
using shm_ipc::FrameFlags;
using shm_ipc::FrameSeq;
using shm_ipc::OpenMode;
using shm_ipc::ReadView;
using shm_ipc::ShmRegion;
using shm_ipc::SlotState;
using shm_ipc::WriteGrant;

constexpr std::uint64_t frame_tag(FrameSeq seq, ByteCount len) noexcept {
    return (seq * 0x9e3779b97f4a7c15ULL) ^ static_cast<std::uint64_t>(len);
}

void write_pattern(std::span<std::byte> dst, FrameSeq seq) noexcept {
    const std::uint64_t tag = frame_tag(seq, dst.size());
    if (dst.size() >= sizeof(tag)) {
        std::memcpy(dst.data(), &tag, sizeof(tag));
    }
    for (ByteCount i = sizeof(tag); i < dst.size(); ++i) {
        dst[i] = static_cast<std::byte>((seq + i) & 0xffU);
    }
}

void verify_pattern(std::span<const std::byte> src, FrameSeq seq) noexcept {
    const std::uint64_t expected_tag = frame_tag(seq, src.size());
    if (src.size() >= sizeof(expected_tag)) {
        std::uint64_t actual_tag = 0;
        std::memcpy(&actual_tag, src.data(), sizeof(actual_tag));
        SHM_CHECK(actual_tag == expected_tag);
    }
    for (ByteCount i = sizeof(expected_tag); i < src.size(); ++i) {
        SHM_CHECK(src[i] == static_cast<std::byte>((seq + i) & 0xffU));
    }
}

int main() {
    const ByteCount page = shm_ipc::page_size();
    const ByteCount capacity = page * 2;
    const std::string base_name = "/shm_bus_" + std::to_string(::getpid());

    {
        const std::string name = base_name + "_a";
        ShmRegion::unlink(name);
        ShmRegion prod_reg(name, capacity, OpenMode::CreateExclusive, true);
        ShmRegion cons_reg(name, capacity, OpenMode::AttachReadWrite);
        ShmRegion obs_reg(name, capacity, OpenMode::AttachReadOnly);

        BusProducer producer(prod_reg);
        BusConsumer consumer(cons_reg);
        BusObserver observer(obs_reg);

        SHM_CHECK(!producer.try_reserve(0).has_value());
        SHM_CHECK(!producer.try_reserve(capacity).has_value());
        SHM_CHECK(!consumer.try_peek().has_value());

        std::optional<WriteGrant> aborted = producer.try_reserve(32, 7);
        SHM_CHECK(aborted.has_value());
        producer.abort();
        SHM_CHECK(!consumer.try_peek().has_value());

        for (FrameSeq seq = 0; seq < 500; ++seq) {
            const ByteCount len = 13 + static_cast<ByteCount>((seq * 37) % 257);
            const FrameFlags flags = static_cast<FrameFlags>(seq & 7);
            std::optional<WriteGrant> grant = producer.try_reserve(len, flags);
            SHM_CHECK(grant.has_value());
            SHM_CHECK(grant->seq == seq);
            write_pattern(grant->payload, seq);
            producer.commit();

            std::optional<ReadView> view = consumer.try_peek();
            SHM_CHECK(view.has_value());
            SHM_CHECK(view->seq == seq);
            SHM_CHECK(view->flags == flags);
            SHM_CHECK(view->payload.size() == len);
            verify_pattern(view->payload, seq);
            consumer.consume();
        }

        BusSnapshot snap = observer.snapshot();
        SHM_CHECK(snap.producer_pid == shm_ipc::current_pid());
        SHM_CHECK(snap.ring_capacity_bytes == capacity);
        SHM_CHECK(snap.published_frames == 500);
        SHM_CHECK(snap.consumers[consumer.slot_index()].state == SlotState::Active);
        SHM_CHECK(snap.consumers[consumer.slot_index()].consumed_frames == 500);
        SHM_CHECK(snap.consumers[consumer.slot_index()].lag_bytes == 0);
    }

    {
        const std::string name = base_name + "_b";
        ShmRegion::unlink(name);
        ShmRegion prod_reg(name, capacity, OpenMode::CreateExclusive, true);
        ShmRegion cons_reg(name, capacity, OpenMode::AttachReadWrite);

        BusProducer producer(prod_reg);
        BusConsumer consumer(cons_reg);

        constexpr FrameSeq k_frames = 25'000;

        std::thread writer([&]() {
            for (FrameSeq seq = 0; seq < k_frames; ++seq) {
                const ByteCount len = 16 + static_cast<ByteCount>((seq * 19) % 113);
                std::optional<WriteGrant> grant;
                while (!(grant = producer.try_reserve(len)).has_value()) {
                    shm_ipc::cpu_pause();
                }
                write_pattern(grant->payload, seq);
                producer.commit();
            }
        });

        std::thread reader([&]() {
            for (FrameSeq expected = 0; expected < k_frames; ++expected) {
                std::optional<ReadView> view;
                while (!(view = consumer.try_peek()).has_value()) {
                    shm_ipc::cpu_pause();
                }
                SHM_CHECK(view->seq == expected);
                verify_pattern(view->payload, expected);
                consumer.consume_deferred();
                if ((expected & 15) == 15) {
                    consumer.flush();
                }
            }
            consumer.flush();
        });

        writer.join();
        reader.join();
        SHM_CHECK(producer.published_frames() == k_frames);
    }

    {
        const std::string name = base_name + "_c";
        ShmRegion::unlink(name);
        ShmRegion prod_reg(name, capacity, OpenMode::CreateExclusive, true);
        BusProducer producer(prod_reg);

        constexpr std::size_t k_subscribers = 3;
        constexpr FrameSeq k_frames = 2'000;
        std::vector<pid_t> children;

        for (std::size_t s = 0; s < k_subscribers; ++s) {
            pid_t pid = ::fork();
            SHM_CHECK(pid >= 0);
            if (pid == 0) {
                ShmRegion child_reg(name, capacity, OpenMode::AttachReadWrite);
                BusConsumer consumer(child_reg);
                for (FrameSeq expected = 0; expected < k_frames; ++expected) {
                    std::optional<ReadView> view;
                    while (!(view = consumer.try_peek()).has_value()) {
                        shm_ipc::cpu_pause();
                    }
                    SHM_CHECK(view->seq == expected);
                    verify_pattern(view->payload, expected);
                    consumer.consume();
                }
                ::_exit(0);
            }
            children.push_back(pid);
        }

        while (producer.active_consumers() < k_subscribers) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        for (FrameSeq seq = 0; seq < k_frames; ++seq) {
            const ByteCount len = 24 + static_cast<ByteCount>((seq * 13) % 97);
            std::optional<WriteGrant> grant;
            while (!(grant = producer.try_reserve(len)).has_value()) {
                std::this_thread::yield();
            }
            write_pattern(grant->payload, seq);
            producer.commit();
        }

        for (pid_t pid : children) {
            int status = 0;
            SHM_CHECK(::waitpid(pid, &status, 0) == pid);
            SHM_CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        }
        SHM_CHECK(producer.evicted_consumers() == 0);
    }

    {
        const std::string name = base_name + "_d";
        ShmRegion::unlink(name);
        ShmRegion prod_reg(name, capacity, OpenMode::CreateExclusive, true);
        BusProducer producer(prod_reg, 40'000'000ULL);

        pid_t doomed = ::fork();
        SHM_CHECK(doomed >= 0);
        if (doomed == 0) {
            ShmRegion child_reg(name, capacity, OpenMode::AttachReadWrite);
            BusConsumer stuck(child_reg);
            stuck.detach_without_cleanup_for_test();
            for (;;) {
                std::this_thread::sleep_for(std::chrono::seconds(10));
            }
        }

        while (producer.active_consumers() < 1) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        SHM_CHECK(::kill(doomed, SIGKILL) == 0);
        int status = 0;
        SHM_CHECK(::waitpid(doomed, &status, 0) == doomed);
        SHM_CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);

        FrameSeq pushed = 0;
        while (pushed < 2000) {
            std::optional<WriteGrant> grant = producer.try_reserve(256);
            if (grant.has_value()) {
                write_pattern(grant->payload, pushed);
                producer.commit();
                ++pushed;
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }

        SHM_CHECK(producer.evicted_consumers() == 1);
        SHM_CHECK(producer.active_consumers() == 0);
    }

    std::cout << "All BusChannel tests passed\n";
    return 0;
}
