#ifndef SHM_IPC_SHM_REGION_HPP
#define SHM_IPC_SHM_REGION_HPP

#include "shm_ipc/types.hpp"

#include <cstddef>
#include <string>

namespace shm_ipc {

/// @brief Access mode used when creating or attaching to a POSIX shared-memory segment.
enum class OpenMode {
    /// @brief Creates a brand-new segment; fails if the name already exists.
    CreateExclusive,
    /// @brief Attaches to an existing segment with read and write permissions.
    AttachReadWrite,
    /// @brief Attaches to an existing segment with hardware-enforced read-only (`PROT_READ`) permissions.
    AttachReadOnly,
};

/// @brief Move-only RAII wrapper owning 1 OS control page plus 1 double-mapped circular data buffer
/// (`1x` physical RAM mapped to `2x` contiguous virtual addresses so wraparound slices stay contiguous).
class ShmRegion {
private:
    /// @brief POSIX shared-memory name (starts with `/`, at most 31 chars on macOS).
    std::string name_;
    /// @brief Base virtual address returned by `::mmap` (`nullptr` when empty or moved-from).
    std::byte* mapped_base_{nullptr};
    /// @brief Size of the leading control page in bytes (equals `page_size()`).
    ByteCount control_page_bytes_{0};
    /// @brief Logical byte capacity `N` of the ring buffer (power of 2 and multiple of `control_page_bytes_`).
    ByteCount ring_capacity_bytes_{0};
    /// @brief Total virtual address span (`control_page_bytes_ + 2 * ring_capacity_bytes_`), passed to `::munmap`.
    ByteCount mapped_virtual_bytes_{0};
    /// @brief If true, destructor calls `::shm_unlink(name_)` (only enabled for `CreateExclusive`).
    bool unlink_on_destroy_{false};
    /// @brief True when opened with `OpenMode::AttachReadOnly`.
    bool read_only_{false};

    void cleanup() noexcept;

public:
    ShmRegion() noexcept = default;

    /// @brief Creates or opens `name` and maps 1 control page followed by 2 back-to-back views of `ring_capacity_bytes`.
    ShmRegion(std::string name, ByteCount ring_capacity_bytes, OpenMode mode, bool unlink_on_destroy = false);

    ShmRegion(const ShmRegion&) = delete;
    ShmRegion& operator=(const ShmRegion&) = delete;

    ShmRegion(ShmRegion&& other) noexcept;
    ShmRegion& operator=(ShmRegion&& other) noexcept;

    ~ShmRegion() noexcept;

    /// @brief Removes the named POSIX shared-memory entry from the OS (existing mappings stay valid until unmapped).
    static void unlink(const std::string& name) noexcept;

    /// @brief Returns a writable pointer to the control page, or `nullptr` if read-only or unmapped.
    std::byte* control_page_ptr() noexcept {
        return read_only_ ? nullptr : mapped_base_;
    }

    /// @brief Returns a read-only pointer to the control page, or `nullptr` if unmapped.
    const std::byte* control_page_ptr() const noexcept {
        return mapped_base_;
    }

    /// @brief Returns a writable pointer to the start of the double-mapped ring (`[0..2N)`), or `nullptr` if read-only/unmapped.
    std::byte* ring_buffer_ptr() noexcept {
        return (read_only_ || mapped_base_ == nullptr) ? nullptr : mapped_base_ + control_page_bytes_;
    }

    /// @brief Returns a read-only pointer to the start of the double-mapped ring (`[0..2N)`), or `nullptr` if unmapped.
    const std::byte* ring_buffer_ptr() const noexcept {
        return mapped_base_ == nullptr ? nullptr : mapped_base_ + control_page_bytes_;
    }

    /// @brief Returns the size of the control page in bytes.
    ByteCount control_page_bytes() const noexcept {
        return control_page_bytes_;
    }

    /// @brief Returns the physical byte capacity `N` of the ring buffer.
    ByteCount ring_capacity_bytes() const noexcept {
        return ring_capacity_bytes_;
    }

    /// @brief Returns the total mapped virtual span (`control_page_bytes_ + 2 * ring_capacity_bytes_`).
    ByteCount mapped_virtual_bytes() const noexcept {
        return mapped_virtual_bytes_;
    }

    /// @brief Returns true if this handle was opened in `OpenMode::AttachReadOnly`.
    bool is_read_only() const noexcept {
        return read_only_;
    }

    /// @brief Returns the POSIX shared-memory name.
    const std::string& name() const noexcept {
        return name_;
    }
};

} // namespace shm_ipc

#endif
