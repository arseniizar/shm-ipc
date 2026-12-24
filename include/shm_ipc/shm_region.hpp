#ifndef SHM_IPC_SHM_REGION_HPP
#define SHM_IPC_SHM_REGION_HPP

#include <cstddef>
#include <string>

namespace shm_ipc {

enum class OpenMode {
    CreateExclusive,
    AttachReadWrite,
    AttachReadOnly
};

class ShmRegion {
private:
    std::string name_;
    std::byte* base_{nullptr};
};


}

#endif