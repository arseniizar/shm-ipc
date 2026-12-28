#ifndef SHM_IPC_HDR_HISTOGRAM_HPP
#define SHM_IPC_HDR_HISTOGRAM_HPP

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace shm_ipc {

/// @brief Fixed-memory (~21 KiB, L1-resident) logarithmic latency histogram with <1.6% relative error.
/// Records O(1) samples from 0 ns up to ~70 seconds without storing raw sample arrays.
class HdrHistogram {
private:
    /// @brief Precision bits per sub-bucket range (7 bits = 128 sub-buckets, 64 active per power-of-2 tier).
    static constexpr std::uint32_t k_sub_bucket_bits = 7;
    /// @brief Exact 1-unit resolution cutoff (`0 .. 127` map 1-to-1 to indices `0 .. 127`).
    static constexpr std::size_t k_sub_bucket_count = std::size_t{1} << k_sub_bucket_bits;
    /// @brief Number of sub-buckets inside each doubling tier (`64`, bounding worst-case error to <1/64 = 1.56%).
    static constexpr std::size_t k_sub_bucket_half = k_sub_bucket_count >> 1;
    /// @brief Number of power-of-2 tiers above `127` (covers up to `~2^46` ns ~= 70 seconds).
    static constexpr std::size_t k_bucket_count = 40;
    /// @brief Total counter slots (`41 * 64 = 2624` uint64_t entries = ~21 KiB).
    static constexpr std::size_t k_total_counts = (k_bucket_count + 1) * k_sub_bucket_half;

    /// @brief Frequency counter per logarithmic bucket.
    std::vector<std::uint64_t> counts_;
    /// @brief Total number of samples recorded.
    std::uint64_t total_count_{0};
    /// @brief Exact minimum sample recorded.
    std::uint64_t min_value_{std::numeric_limits<std::uint64_t>::max()};
    /// @brief Exact maximum sample recorded.
    std::uint64_t max_value_{0};

    /// @brief Maps a sample value to its bucket index in O(1) using `std::countl_zero`.
    static std::size_t index_for(std::uint64_t value) noexcept {
        if (value < k_sub_bucket_count) {
            return static_cast<std::size_t>(value);
        }
        // Highest set bit gives the power-of-2 tier; keep the top `k_sub_bucket_bits` bits as sub-bucket.
        const std::uint32_t msb = 63U - static_cast<std::uint32_t>(std::countl_zero(value));
        const std::uint32_t shift = msb - (k_sub_bucket_bits - 1);
        const std::size_t bucket = shift;
        if (bucket >= k_bucket_count) {
            return k_total_counts - 1;
        }
        const std::size_t sub = static_cast<std::size_t>(value >> shift);
        return (bucket + 1) * k_sub_bucket_half + (sub - k_sub_bucket_half);
    }

    /// @brief Reconstructs the lower-bound value represented by bucket index `idx`.
    static std::uint64_t value_for(std::size_t idx) noexcept {
        if (idx < k_sub_bucket_count) {
            return static_cast<std::uint64_t>(idx);
        }
        const std::size_t shifted = idx - k_sub_bucket_half;
        const std::size_t bucket = shifted / k_sub_bucket_half;
        const std::size_t sub = (shifted % k_sub_bucket_half) + k_sub_bucket_half;
        return static_cast<std::uint64_t>(sub) << bucket;
    }

public:
    /// @brief Allocates the fixed 2624-entry bucket table upfront (zero allocations during `record()`).
    HdrHistogram()
        : counts_(k_total_counts, 0) {}

    /// @brief Records one latency sample in O(1) with zero heap allocations.
    void record(std::uint64_t value) noexcept {
        ++counts_[index_for(value)];
        ++total_count_;
        if (value < min_value_) {
            min_value_ = value;
        }
        if (value > max_value_) {
            max_value_ = value;
        }
    }

    /// @brief Returns the value at percentile `p` in `[0.0, 100.0]` (for example `50.0`, `99.0`, `99.9`).
    std::uint64_t percentile(long double p) const noexcept {
        if (total_count_ == 0) {
            return 0;
        }
        const long double clamped = std::clamp(p, 0.0L, 100.0L);
        const std::uint64_t target =
            static_cast<std::uint64_t>((clamped / 100.0L) * static_cast<long double>(total_count_));
        std::uint64_t seen = 0;
        for (std::size_t i = 0; i < counts_.size(); ++i) {
            seen += counts_[i];
            if (seen >= target && seen > 0) {
                return std::min(value_for(i), max_value_);
            }
        }
        return max_value_;
    }

    /// @brief Returns total samples recorded.
    std::uint64_t total_count() const noexcept {
        return total_count_;
    }

    /// @brief Returns the minimum sample recorded (0 if empty).
    std::uint64_t min_value() const noexcept {
        return total_count_ == 0 ? 0 : min_value_;
    }

    /// @brief Returns the maximum sample recorded (0 if empty).
    std::uint64_t max_value() const noexcept {
        return max_value_;
    }
};

} // namespace shm_ipc

#endif
