#include "shm_ipc/bus_channel.hpp"
#include "shm_ipc/platform.hpp"
#include "shm_ipc/shm_region.hpp"
#include "shm_ipc/types.hpp"

#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

int main() {
    try {
        const shm_ipc::ByteCount capacity = shm_ipc::page_size() * 4;
        const std::string shm_name = "/shm_ex_spsc_" + std::to_string(::getpid());
        constexpr shm_ipc::FrameSeq k_messages = 10;

        shm_ipc::ShmRegion::unlink(shm_name);
        shm_ipc::ShmRegion prod_reg(shm_name, capacity, shm_ipc::OpenMode::CreateExclusive, true);
        shm_ipc::BusProducer producer(prod_reg);

        const pid_t child = ::fork();
        if (child < 0) {
            throw std::runtime_error("fork failed");
        }
        if (child == 0) {
            {
                shm_ipc::ShmRegion cons_reg(shm_name, capacity, shm_ipc::OpenMode::AttachReadWrite);
                shm_ipc::BusConsumer consumer(cons_reg);
                for (shm_ipc::FrameSeq expected = 0; expected < k_messages; ++expected) {
                    std::optional<shm_ipc::ReadView> view;
                    while (!(view = consumer.try_peek()).has_value()) {
                        shm_ipc::cpu_pause();
                    }
                    std::uint64_t value = 0;
                    std::memcpy(&value, view->payload.data(), sizeof(value));
                    std::cout << "[consumer] seq=" << view->seq << " value=" << value << "\n";
                    consumer.consume();
                }
            }
            ::_exit(0);
        }

        while (producer.active_consumers() < 1) {
            shm_ipc::cpu_pause();
        }

        for (shm_ipc::FrameSeq seq = 0; seq < k_messages; ++seq) {
            const std::uint64_t value = 100 + seq;
            std::optional<shm_ipc::WriteGrant> grant;
            while (!(grant = producer.try_reserve(sizeof(value))).has_value()) {
                shm_ipc::cpu_pause();
            }
            std::memcpy(grant->payload.data(), &value, sizeof(value));
            producer.commit();
        }

        int status = 0;
        if (::waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            throw std::runtime_error("consumer process failed");
        }
        std::cout << "[producer] published=" << producer.published_frames() << "\n";
    } catch (const std::exception& ex) {
        std::cerr << "minimal_spsc error: " << ex.what() << "\n";
        return 1;
    }
    return 0;
}
