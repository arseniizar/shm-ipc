#include "shm_ipc/platform.hpp"

#include <cerrno>
#include <pthread.h>
#include <sched.h>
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
    if (core_id < 0) {
        return false;
    }
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(core_id, &cpuset);
    return ::pthread_setaffinity_np(::pthread_self(), sizeof(cpu_set_t), &cpuset) == 0;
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
