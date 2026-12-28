#include "shm_ipc/platform.hpp"

#include <cerrno>
#include <signal.h>
#include <stdexcept>
#include <unistd.h>

namespace shm_ipc {

ByteCount page_size() {
    long size = ::sysconf(_SC_PAGESIZE);
    if (size <= 0) {
        throw std::runtime_error("sysconf(_SC_PAGESIZE) failed");
    }
    return static_cast<ByteCount>(size);
}

bool pin_current_thread_to_core(int core_id) noexcept {
    (void)core_id;
    return false;
}

ProcessId current_pid() noexcept {
    return static_cast<ProcessId>(::getpid());
}

bool is_process_alive(ProcessId pid) noexcept {
    if (pid <= 0) {
        return false;
    }
    if (::kill(static_cast<pid_t>(pid), 0) == 0) {
        return true;
    }

    return errno != ESRCH;
}

} // namespace shm_ipc
