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

bool is_power_of_two(ByteCount n) noexcept {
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
    if (mapped_base_ != nullptr) {
        ::munmap(mapped_base_, mapped_virtual_bytes_);
        mapped_base_ = nullptr;
    }
    if (unlink_on_destroy_ && !name_.empty()) {
        ::shm_unlink(name_.c_str());
    }
    control_page_bytes_ = 0;
    ring_capacity_bytes_ = 0;
    mapped_virtual_bytes_ = 0;
    unlink_on_destroy_ = false;
    read_only_ = false;
    name_.clear();
}

ShmRegion::ShmRegion(std::string name, ByteCount ring_capacity_bytes, OpenMode mode, bool unlink_on_destroy)
    : name_(std::move(name))
    , control_page_bytes_(page_size())
    , ring_capacity_bytes_(ring_capacity_bytes)
    , unlink_on_destroy_(unlink_on_destroy && mode == OpenMode::CreateExclusive)
    , read_only_(mode == OpenMode::AttachReadOnly) {
    validate_name(name_);

    if (!is_power_of_two(ring_capacity_bytes_) || (ring_capacity_bytes_ % control_page_bytes_) != 0) {
        throw std::invalid_argument("ring_capacity_bytes must be a power of 2 and a multiple of system page size");
    }

    int open_flags = O_RDWR;
    int prot = PROT_READ | PROT_WRITE;
    if (mode == OpenMode::CreateExclusive) {
        open_flags = O_CREAT | O_EXCL | O_RDWR;
    } else if (mode == OpenMode::AttachReadOnly) {
        open_flags = O_RDONLY;
        prot = PROT_READ;
    }

    int shm_fd = ::shm_open(name_.c_str(), open_flags, 0600);
    if (shm_fd < 0) {
        throw make_sys_error("shm_open", name_, errno);
    }

    // Physical RAM is allocated once: 1 control page + 1x ring capacity.
    const ByteCount physical_backing_bytes = control_page_bytes_ + ring_capacity_bytes_;
    try {
        if (mode == OpenMode::CreateExclusive) {
            if (::ftruncate(shm_fd, static_cast<off_t>(physical_backing_bytes)) != 0) {
                throw make_sys_error("ftruncate", name_, errno);
            }
        } else {
            struct stat st{};
            if (::fstat(shm_fd, &st) != 0) {
                throw make_sys_error("fstat", name_, errno);
            }
            if (st.st_size < 0 || static_cast<ByteCount>(st.st_size) != physical_backing_bytes) {
                throw std::runtime_error("attached shm backing size does not match expected layout");
            }
        }

        // Virtual span is control page + 2x ring capacity so the mirror half sits immediately after half 1.
        mapped_virtual_bytes_ = control_page_bytes_ + 2 * ring_capacity_bytes_;
#if defined(MAP_ANONYMOUS)
        constexpr int k_map_anon = MAP_ANONYMOUS;
#else
        constexpr int k_map_anon = MAP_ANON;
#endif
        // Step 1: reserve one contiguous virtual address span (`PROT_NONE`, zero physical RAM).
        void* reserved_vmem = ::mmap(nullptr, mapped_virtual_bytes_, PROT_NONE, MAP_PRIVATE | k_map_anon, -1, 0);
        if (reserved_vmem == MAP_FAILED) {
            throw make_sys_error("mmap(reserve)", name_, errno);
        }
        mapped_base_ = static_cast<std::byte*>(reserved_vmem);

        // Step 2: map file offset 0 (control page) at `mapped_base_`.
        void* control_mapping = ::mmap(mapped_base_, control_page_bytes_, prot, MAP_SHARED | MAP_FIXED, shm_fd, 0);
        if (control_mapping == MAP_FAILED) {
            throw make_sys_error("mmap(control)", name_, errno);
        }

        // Step 3: map physical ring bytes into virtual `[0 .. N)`.
        void* ring_first_mapping = ::mmap(mapped_base_ + control_page_bytes_, ring_capacity_bytes_, prot,
                                          MAP_SHARED | MAP_FIXED, shm_fd, static_cast<off_t>(control_page_bytes_));
        if (ring_first_mapping == MAP_FAILED) {
            throw make_sys_error("mmap(data_first)", name_, errno);
        }

        // Step 4: map the exact same physical ring bytes again into virtual `[N .. 2N)` (mirror half).
        void* ring_mirror_mapping =
            ::mmap(mapped_base_ + control_page_bytes_ + ring_capacity_bytes_, ring_capacity_bytes_, prot,
                   MAP_SHARED | MAP_FIXED, shm_fd, static_cast<off_t>(control_page_bytes_));
        if (ring_mirror_mapping == MAP_FAILED) {
            throw make_sys_error("mmap(data_mirror)", name_, errno);
        }
    } catch (...) {
        // Roll back partial mappings and unlink if creation failed mid-constructor.
        ::close(shm_fd);
        if (mapped_base_ != nullptr) {
            ::munmap(mapped_base_, mapped_virtual_bytes_);
            mapped_base_ = nullptr;
        }
        if (mode == OpenMode::CreateExclusive) {
            ::shm_unlink(name_.c_str());
        }
        throw;
    }

    // Closing the file descriptor does not unmap memory; mappings stay alive until `::munmap`.
    ::close(shm_fd);
}

ShmRegion::ShmRegion(ShmRegion&& other) noexcept
    : name_(std::move(other.name_))
    , mapped_base_(std::exchange(other.mapped_base_, nullptr))
    , control_page_bytes_(std::exchange(other.control_page_bytes_, 0))
    , ring_capacity_bytes_(std::exchange(other.ring_capacity_bytes_, 0))
    , mapped_virtual_bytes_(std::exchange(other.mapped_virtual_bytes_, 0))
    , unlink_on_destroy_(std::exchange(other.unlink_on_destroy_, false))
    , read_only_(std::exchange(other.read_only_, false)) {}

ShmRegion& ShmRegion::operator=(ShmRegion&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    cleanup();
    name_ = std::move(other.name_);
    mapped_base_ = std::exchange(other.mapped_base_, nullptr);
    control_page_bytes_ = std::exchange(other.control_page_bytes_, 0);
    ring_capacity_bytes_ = std::exchange(other.ring_capacity_bytes_, 0);
    mapped_virtual_bytes_ = std::exchange(other.mapped_virtual_bytes_, 0);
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
