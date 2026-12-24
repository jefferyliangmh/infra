#pragma once
// P11-only adapter: uses private RocksDB FilterBitsBuilder interfaces.
#include <cstdint>
#include <rocksdb/filter_policy.h>
namespace ROCKSDB_NAMESPACE {
class InfraBloomFilterPolicy final : public FilterPolicy {
public:
    explicit InfraBloomFilterPolicy(double bits_per_key = 9.9,
                                    std::uint64_t seed = 0) noexcept;
    const char* Name() const override;
    const char* CompatibilityName() const override;
    FilterBitsBuilder* GetBuilderWithContext(const FilterBuildingContext&) const override;
    FilterBitsReader* GetFilterBitsReader(const Slice&) const override;
private:
    double bits_per_key_;
    std::uint64_t seed_;
};
} // namespace ROCKSDB_NAMESPACE
