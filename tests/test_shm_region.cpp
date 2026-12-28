#include "shm_ipc/platform.hpp"
#include "shm_ipc/shm_region.hpp"
#include "test_check.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>

using shm_ipc::OpenMode;
using shm_ipc::ShmRegion;

int main() {
    const std::size_t page = shm_ipc::page_size();
    const std::size_t capacity = page * 4;
    const std::string shm_name = "/shm_ipc_r_" + std::to_string(::getpid());

    ShmRegion::unlink(shm_name);

    {
        bool bad_cap_threw = false;
        try {
            ShmRegion bad(shm_name, page * 3, OpenMode::CreateExclusive, true);
        } catch (const std::invalid_argument&) {
            bad_cap_threw = true;
        }
        SHM_CHECK(bad_cap_threw);

        bool bad_name_threw = false;
        try {
            ShmRegion bad("NO_SLASH", page, OpenMode::CreateExclusive, true);
        } catch (const std::invalid_argument&) {
            bad_name_threw = true;
        }
        SHM_CHECK(bad_name_threw);
    }

    {
        ShmRegion creator(shm_name, capacity, OpenMode::CreateExclusive, true);
        SHM_CHECK(creator.control_page_bytes() == page);
        SHM_CHECK(creator.ring_capacity_bytes() == capacity);
        SHM_CHECK(creator.mapped_virtual_bytes() == page + 2 * capacity);
        SHM_CHECK(!creator.is_read_only());
        SHM_CHECK(creator.control_page_ptr() != nullptr);
        SHM_CHECK(creator.ring_buffer_ptr() != nullptr);

        bool dup_threw = false;
        try {
            ShmRegion dup(shm_name, capacity, OpenMode::CreateExclusive, false);
        } catch (const std::runtime_error&) {
            dup_threw = true;
        }
        SHM_CHECK(dup_threw);

        const char payload[] = "WRAP_BOUNDARY_OK";
        constexpr std::size_t k_len = sizeof(payload);
        std::byte* ring = creator.ring_buffer_ptr();
        const std::size_t start_offset = capacity - 6;

        std::memcpy(ring + start_offset, payload, k_len);

        char read_contiguous[k_len]{};
        std::memcpy(read_contiguous, ring + start_offset, k_len);
        SHM_CHECK(std::memcmp(read_contiguous, payload, k_len) == 0);
        SHM_CHECK(std::memcmp(ring, payload + 6, k_len - 6) == 0);

        ShmRegion reader(shm_name, capacity, OpenMode::AttachReadOnly);
        SHM_CHECK(reader.is_read_only());
        SHM_CHECK(reader.control_page_ptr() == nullptr);
        SHM_CHECK(reader.ring_buffer_ptr() == nullptr);

        const ShmRegion& creader = reader;
        SHM_CHECK(creader.control_page_ptr() != nullptr);
        SHM_CHECK(creader.ring_buffer_ptr() != nullptr);
        SHM_CHECK(std::memcmp(creader.ring_buffer_ptr() + start_offset, payload, k_len) == 0);
        SHM_CHECK(std::memcmp(creader.ring_buffer_ptr(), payload + 6, k_len - 6) == 0);

        pid_t child = ::fork();
        SHM_CHECK(child >= 0);
        if (child == 0) {
            ShmRegion child_rw(shm_name, capacity, OpenMode::AttachReadWrite);
            const char reply[] = "FROM_CHILD_PROC!";
            std::memcpy(child_rw.ring_buffer_ptr() + (capacity - 4), reply, sizeof(reply));
            ::_exit(0);
        }

        int status = 0;
        SHM_CHECK(::waitpid(child, &status, 0) == child);
        SHM_CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);

        const char expected_reply[] = "FROM_CHILD_PROC!";
        SHM_CHECK(std::memcmp(ring + (capacity - 4), expected_reply, sizeof(expected_reply)) == 0);
        SHM_CHECK(std::memcmp(ring, expected_reply + 4, sizeof(expected_reply) - 4) == 0);

        ShmRegion moved = std::move(creator);
        SHM_CHECK(creator.ring_buffer_ptr() == nullptr);
        SHM_CHECK(moved.ring_buffer_ptr() != nullptr);
        SHM_CHECK(std::memcmp(moved.ring_buffer_ptr() + (capacity - 4), expected_reply, sizeof(expected_reply)) ==
                  0);
    }

    bool gone_after_destroy = false;
    try {
        ShmRegion attach_gone(shm_name, capacity, OpenMode::AttachReadOnly);
    } catch (const std::runtime_error&) {
        gone_after_destroy = true;
    }
    SHM_CHECK(gone_after_destroy);

    const std::uint64_t t1 = shm_ipc::monotonic_time_ns();
    const std::uint64_t t2 = shm_ipc::monotonic_time_ns();
    SHM_CHECK(t2 >= t1);

    std::cout << "All ShmRegion tests passed (page=" << page << ", capacity=" << capacity << ")\n";
    return 0;
}
