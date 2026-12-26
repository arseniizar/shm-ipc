#include "shm_ipc/shm_region.hpp"

#include "shm_ipc/platform.hpp"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <stdexcept>
#include <string_view>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace shm_ipc {

namespace {

std::runtime_error make_sys_error(std::string_view op, std::string_view name, int err) {
    constexpr std::string_view k_mid = " failed for '";
    constexpr std::string_view k_sep = "': ";
    const std::string_view err_msg = std::strerror(err);

    std::string msg;
    msg.reserve(op.size() + k_mid.size() + name.size() + k_sep.size() + err_msg.size());

    msg.append(op).append(k_mid).append(name).append(k_sep).append(err_msg);
    return std::runtime_error(msg);
}

bool is_power_of_two(std::size_t n) noexcept {
    return n >= 1 && (n & (n - 1)) == 0;
}

void validate_name(std::string_view name) {
    if (name.size() < 2 || name[0] != '/') {
        throw std::invalid_argument("POSIX shm name must start with '/' and be non-empty");
    }
    if (name.find('/', 1) != std::string_view::npos) {
        throw std::invalid_argument("POSIX shm name must not contain additional '/' characters");
    }
#if defined(__APPLE__)
    if (name.size() > 31) {
        throw std::invalid_argument("macOS POSIX shm name must be at most 31 characters");
    }
#endif
}

} // namespace

void ShmRegion::cleanup() noexcept {
    if (base_ != nullptr) {
        ::munmap(base_, total_vmem_);
        base_ = nullptr;
    }
    if (unlink_on_destroy_ && !name_.empty()) {
        ::shm_unlink(name_.c_str());
    }
    control_size_ = 0;
    data_capacity_ = 0;
    total_vmem_ = 0;
    unlink_on_destroy_ = false;
    read_only_ = false;
    name_.clear();
}

ShmRegion::ShmRegion(std::string name, std::size_t data_capacity, OpenMode mode, bool unlink_on_destroy)
    : name_(std::move(name))
    , control_size_(page_size())
    , data_capacity_(data_capacity)
    , unlink_on_destroy_(unlink_on_destroy && mode == OpenMode::CreateExclusive)
    , read_only_(mode == OpenMode::AttachReadOnly) {
    validate_name(name_);

    if (!is_power_of_two(data_capacity_) || (data_capacity_ % control_size_) != 0) {
        throw std::invalid_argument("data_capacity must be a power of 2 and a multiple of system page size");
    }

    int open_flags = O_RDWR;
    int prot = PROT_READ | PROT_WRITE;
    if (mode == OpenMode::CreateExclusive) {
        open_flags = O_CREAT | O_EXCL | O_RDWR;
    } else if (mode == OpenMode::AttachReadOnly) {
        open_flags = O_RDONLY;
        prot = PROT_READ;
    }

    int fd = ::shm_open(name_.c_str(), open_flags, 0600);
    if (fd < 0) {
        throw make_sys_error("shm_open", name_, errno);
    }

    std::size_t backing_size = control_size_ + data_capacity_;
    try {
        if (mode == OpenMode::CreateExclusive) {
            if (::ftruncate(fd, static_cast<off_t>(backing_size)) != 0) {
                throw make_sys_error("ftruncate", name_, errno);
            }
        } else {
            struct stat st{};
            if (::fstat(fd, &st) != 0) {
                throw make_sys_error("fstat", name_, errno);
            }
            if (st.st_size < 0 || static_cast<std::size_t>(st.st_size) != backing_size) {
                throw std::runtime_error("attached shm backing size does not match expected layout");
            }
        }

        total_vmem_ = control_size_ + 2 * data_capacity_;
#if defined(MAP_ANONYMOUS)
        constexpr int k_map_anon = MAP_ANONYMOUS;
#else
        constexpr int k_map_anon = MAP_ANON;
#endif
        void* reserved = ::mmap(nullptr, total_vmem_, PROT_NONE, MAP_PRIVATE | k_map_anon, -1, 0);
        if (reserved == MAP_FAILED) {
            throw make_sys_error("mmap(reserve)", name_, errno);
        }
        base_ = static_cast<std::byte*>(reserved);

        void* ctrl_map = ::mmap(base_, control_size_, prot, MAP_SHARED | MAP_FIXED, fd, 0);
        if (ctrl_map == MAP_FAILED) {
            throw make_sys_error("mmap(control)", name_, errno);
        }

        void* first_half = ::mmap(base_ + control_size_, data_capacity_, prot, MAP_SHARED | MAP_FIXED, fd,
                                  static_cast<off_t>(control_size_));
        if (first_half == MAP_FAILED) {
            throw make_sys_error("mmap(data_first)", name_, errno);
        }

        void* second_half = ::mmap(base_ + control_size_ + data_capacity_, data_capacity_, prot,
                                   MAP_SHARED | MAP_FIXED, fd, static_cast<off_t>(control_size_));
        if (second_half == MAP_FAILED) {
            throw make_sys_error("mmap(data_second)", name_, errno);
        }
    } catch (...) {
        ::close(fd);
        if (base_ != nullptr) {
            ::munmap(base_, total_vmem_);
            base_ = nullptr;
        }
        if (mode == OpenMode::CreateExclusive) {
            ::shm_unlink(name_.c_str());
        }
        throw;
    }

    ::close(fd);
}

ShmRegion::ShmRegion(ShmRegion&& other) noexcept
    : name_(std::move(other.name_))
    , base_(std::exchange(other.base_, nullptr))
    , control_size_(std::exchange(other.control_size_, 0))
    , data_capacity_(std::exchange(other.data_capacity_, 0))
    , total_vmem_(std::exchange(other.total_vmem_, 0))
    , unlink_on_destroy_(std::exchange(other.unlink_on_destroy_, false))
    , read_only_(std::exchange(other.read_only_, false)) {}

ShmRegion& ShmRegion::operator=(ShmRegion&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    cleanup();
    name_ = std::move(other.name_);
    base_ = std::exchange(other.base_, nullptr);
    control_size_ = std::exchange(other.control_size_, 0);
    data_capacity_ = std::exchange(other.data_capacity_, 0);
    total_vmem_ = std::exchange(other.total_vmem_, 0);
    unlink_on_destroy_ = std::exchange(other.unlink_on_destroy_, false);
    read_only_ = std::exchange(other.read_only_, false);
    return *this;
}

ShmRegion::~ShmRegion() noexcept {
    cleanup();
}

void ShmRegion::unlink(const std::string& name) noexcept {
    ::shm_unlink(name.c_str());
}

} // namespace shm_ipc
