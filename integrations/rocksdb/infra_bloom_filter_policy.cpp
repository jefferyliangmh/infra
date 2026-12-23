#include "infra_bloom_filter_policy.hpp"
#include "infra/filter/bloom_filter.hpp"
#include <table/block_based/filter_policy_internal.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <memory>

namespace ROCKSDB_NAMESPACE {
namespace {
constexpr std::size_t kHeaderBytes = 36;
constexpr double kLn2 = 0.6931471805599453094;
infra::ByteView AsBytes(const Slice& s) noexcept {
    return {reinterpret_cast<const std::byte*>(s.data()), s.size()};
}
class InfraBuilder final : public FilterBitsBuilder {
public:
    InfraBuilder(double bpk, std::uint64_t seed) : bpk_(bpk), builder_(bpk, seed) {}
    void AddKey(const Slice& key) override {
        builder_.Add(AsBytes(key));
        if (count_ != std::numeric_limits<std::size_t>::max()) ++count_;
    }
    void AddKeyAndAlt(const Slice& key, const Slice& alt) override {
        AddKey(key); AddKey(alt);
    }
    std::size_t EstimateEntriesAdded() override { return count_; }
    Slice Finish(std::unique_ptr<const char[]>* storage) override {
        auto bytes = std::move(builder_).Finish().Serialize();
        auto writable = std::make_unique<char[]>(bytes.size());
        if (!bytes.empty()) std::memcpy(writable.get(), bytes.data(), bytes.size());
        const auto n = bytes.size();
        *storage = std::move(writable);
        return Slice(storage->get(), n);
    }
    std::size_t ApproximateNumEntries(std::size_t bytes) override {
        if (bytes <= kHeaderBytes) return 0;
        const long double n = static_cast<long double>(bytes-kHeaderBytes)*8.0L/bpk_;
        return n >= std::numeric_limits<std::size_t>::max()
            ? std::numeric_limits<std::size_t>::max() : static_cast<std::size_t>(n);
    }
    std::size_t CalculateSpace(std::size_t n) override {
        if (n == 0) return kHeaderBytes;
        const long double bits = std::ceil(static_cast<long double>(n)*bpk_);
        const long double bytes = kHeaderBytes + std::max(64.0L,std::ceil(bits/64.0L)*64.0L)/8.0L;
        return bytes >= std::numeric_limits<std::size_t>::max()
            ? std::numeric_limits<std::size_t>::max() : static_cast<std::size_t>(bytes);
    }
    double EstimatedFpRate(std::size_t n, std::size_t bytes) override {
        if (n == 0 || bytes <= kHeaderBytes) return 1.0;
        const double bits = static_cast<double>(bytes-kHeaderBytes)*8.0;
        const double k = std::clamp(std::round(bpk_*kLn2),1.0,30.0);
        return std::pow(std::clamp(1.0-std::exp(-k*static_cast<double>(n)/bits),0.0,1.0),k);
    }
private:
    double bpk_;
    infra::filter::BloomFilterBuilder builder_;
    std::size_t count_{0};
};
class InfraReader final : public FilterBitsReader {
public:
    explicit InfraReader(const Slice& s) {
        auto decoded = infra::filter::BloomFilter::Deserialize(AsBytes(s));
        if (decoded) { filter_ = std::move(*decoded); valid_ = true; }
        // Fail open for corrupt/newer formats: corruption must not hide a DB key.
    }
    bool MayMatch(const Slice& s) override { return !valid_ || filter_.MightContain(AsBytes(s)); }
private:
    infra::filter::BloomFilter filter_;
    bool valid_{false};
};
} // namespace

InfraBloomFilterPolicy::InfraBloomFilterPolicy(double bpk, std::uint64_t seed) noexcept
    : bits_per_key_(std::isfinite(bpk) ? std::clamp(bpk,1.0,30.0) : 9.9), seed_(seed) {}
const char* InfraBloomFilterPolicy::Name() const { return "infra.P11.BloomFilterPolicy.v1"; }
const char* InfraBloomFilterPolicy::CompatibilityName() const { return Name(); }
FilterBitsBuilder* InfraBloomFilterPolicy::GetBuilderWithContext(const FilterBuildingContext&) const {
    return new InfraBuilder(bits_per_key_,seed_);
}
FilterBitsReader* InfraBloomFilterPolicy::GetFilterBitsReader(const Slice& s) const {
    return new InfraReader(s);
}
} // namespace ROCKSDB_NAMESPACE
