#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <vector>
#include <utility>

namespace infra::observability {

// Relaxed atomic count. It is an observation primitive, not a synchronization
// mechanism. Reset is only valid at a quiescent measurement boundary.
class Counter final {
public:
    explicit Counter(std::uint64_t initial = 0) noexcept : value_(initial) {}

    void Increment(std::uint64_t amount = 1) noexcept {
        value_.fetch_add(amount, std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t Value() const noexcept {
        return value_.load(std::memory_order_relaxed);
    }
    void Reset() noexcept {
        value_.store(0, std::memory_order_relaxed);
    }

private:
    std::atomic<std::uint64_t> value_;
};

// Relaxed atomic signed gauge. The caller defines the meaning and unit.
class Gauge final {
public:
    explicit Gauge(std::int64_t initial = 0) noexcept : value_(initial) {}

    void Set(std::int64_t value) noexcept {
        value_.store(value, std::memory_order_relaxed);
    }
    void Add(std::int64_t delta) noexcept {
        value_.fetch_add(delta, std::memory_order_relaxed);
    }
    [[nodiscard]] std::int64_t Value() const noexcept {
        return value_.load(std::memory_order_relaxed);
    }

private:
    std::atomic<std::int64_t> value_;
};

struct HistogramSnapshot final {
    // upper_bounds[i] is the inclusive upper bound for bucket_counts[i].
    // The final bucket has no upper bound and represents values above the last bound.
    // Buckets are non-cumulative: (previous_bound, upper_bound], plus overflow bucket.
    std::vector<std::uint64_t> upper_bounds;
    std::vector<std::uint64_t> bucket_counts;
    std::uint64_t count{0};
    std::uint64_t sum{0};
};

// Fixed-bound histogram. Observe is thread-safe and allocation-free after construction.
// Snapshot is an observational copy: fields can reflect slightly different instants.
// Reset, like Counter::Reset, requires no concurrent Observe calls.
class Histogram final {
public:
    explicit Histogram(std::vector<std::uint64_t> upper_bounds)
        : upper_bounds_(std::move(upper_bounds)),
          bucket_counts_(std::make_unique<std::atomic<std::uint64_t>[]>(
              upper_bounds_.size() + 1)),
          bucket_count_(upper_bounds_.size() + 1) {
        if (!std::is_sorted(upper_bounds_.begin(), upper_bounds_.end()) ||
            std::adjacent_find(upper_bounds_.begin(), upper_bounds_.end()) != upper_bounds_.end()) {
            throw std::invalid_argument("histogram upper bounds must be strictly increasing");
        }
        for (std::size_t i = 0; i < bucket_count_; ++i) {
            bucket_counts_[i].store(0, std::memory_order_relaxed);
        }
    }

    Histogram(const Histogram&) = delete;
    Histogram& operator=(const Histogram&) = delete;
    Histogram(Histogram&&) = delete;
    Histogram& operator=(Histogram&&) = delete;

    void Observe(std::uint64_t sample) noexcept {
        const auto iterator = std::lower_bound(
            upper_bounds_.begin(), upper_bounds_.end(), sample);
        const auto bucket = static_cast<std::size_t>(
            iterator - upper_bounds_.begin());
        bucket_counts_[bucket].fetch_add(1, std::memory_order_relaxed);
        count_.fetch_add(1, std::memory_order_relaxed);
        sum_.fetch_add(sample, std::memory_order_relaxed);
    }

    [[nodiscard]] HistogramSnapshot Snapshot() const {
        HistogramSnapshot result;
        result.upper_bounds = upper_bounds_;
        result.bucket_counts.resize(bucket_count_);
        for (std::size_t i = 0; i < bucket_count_; ++i) {
            result.bucket_counts[i] =
                bucket_counts_[i].load(std::memory_order_relaxed);
        }
        result.count = count_.load(std::memory_order_relaxed);
        result.sum = sum_.load(std::memory_order_relaxed);
        return result;
    }

    void Reset() noexcept {
        for (std::size_t i = 0; i < bucket_count_; ++i) {
            bucket_counts_[i].store(0, std::memory_order_relaxed);
        }
        count_.store(0, std::memory_order_relaxed);
        sum_.store(0, std::memory_order_relaxed);
    }

private:
    const std::vector<std::uint64_t> upper_bounds_;
    std::unique_ptr<std::atomic<std::uint64_t>[]> bucket_counts_;
    const std::size_t bucket_count_;
    std::atomic<std::uint64_t> count_{0};
    std::atomic<std::uint64_t> sum_{0};
};

} // namespace infra::observability
