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
    std::size_t control_size_{0};
    std::size_t data_capacity_{0};
    std::size_t total_vmem_{0};
    bool unlink_on_destroy_{false};
    bool read_only_{false};

    void cleanup() noexcept;

public:
    ShmRegion() noexcept = default;
    ShmRegion(std::string name, std::size_t data_capacity, 
        OpenMode mode, bool unlink_on_destroy = false);
    
    ShmRegion(const ShmRegion&) = delete;
    ShmRegion operator=(const ShmRegion&) = delete;
    
    ShmRegion(ShmRegion&& other) noexcept;
    ShmRegion& operator=(ShmRegion&& other) noexcept;

    ~ShmRegion() noexcept;

    static void unlink(const std::string& name) noexcept;

    std::byte* control_bytes() noexcept {
        return read_only_ ? nullptr : base_;
    }

    const std::byte* control_bytes() const noexcept {
        return base_;
    }

    std::byte* data_bytes() noexcept {
        return (read_only_ || base_ == nullptr) ? nullptr : base_ + control_size_;
    }

    const std::byte* data_bytes() const noexcept {
        return base_ == nullptr ? nullptr : base_ + control_size_;
    }

    std::size_t control_size() const noexcept {
        return control_size_;
    }

    std::size_t data_capacity() const noexcept {
        return data_capacity_;
    }

    bool is_read_only() const noexcept {
        return read_only_;
    }

    const std::string& name() const noexcept {
        return name_;
    }
};


}

#endif