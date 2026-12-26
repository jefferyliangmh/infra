#pragma once

// ============================================================================
// 文件: include/infra/filter/bloom_filter.hpp
// 模块: 过滤组件：不可变 Bloom Filter
// 职责: 提供低内存的概率型集合成员预筛查，用于减少后续精确索引/磁盘查询次数。
// 设计要点:
//   - Add 阶段把每个键的哈希映射到多个位；查询时任一位为 0 即可确定不存在。
//   - Bloom Filter 允许假阳性，不允许假阴性（前提是构建与查询采用同样的哈希、seed 和编码）。
//   - 构造完成后数据只读，多个线程可并发查询；空过滤器保守返回 true。
// 线程安全与生命周期: BloomFilter 可并发只读；Builder 只供构建线程使用，Finish() 右值化转移内部位数组，避免发布后继续写入。
// ============================================================================


#include "infra/core/byte_view.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace infra::filter {

// 不可变内存 Bloom Filter。它允许假阳性、不允许假阴性；空过滤器保守返回 true，避免误报“不存在”。
// 构建完成后查询只读，可由多个线程并发调用。构建与查询必须使用一致的哈希算法和 seed。
class BloomFilter final {
public:
    BloomFilter() = default;

    // 若任一探测位为 0，则确定不在集合中；所有位均为 1 只表示“可能存在”。
    [[nodiscard]] bool MightContain(ByteView key) const noexcept;
    // 使用与构建相同的 64 位哈希探测。热路径可以先批量算哈希，再避免重复读 key。
    [[nodiscard]] bool MightContainHash(std::uint64_t hash) const noexcept;
    [[nodiscard]] bool Empty() const noexcept { return bit_count_ == 0; }
    [[nodiscard]] std::size_t BitCount() const noexcept { return bit_count_; }
    [[nodiscard]] std::size_t ProbeCount() const noexcept { return probe_count_; }

private:
    friend class BloomFilterBuilder;
    BloomFilter(std::vector<std::uint64_t> words,
                std::size_t bit_count,
                std::size_t probe_count,
                std::uint64_t seed) noexcept;

    std::vector<std::uint64_t> words_;
    std::size_t bit_count_ = 0;
    std::size_t bit_mask_ = 0;
    std::size_t probe_count_ = 0;
    std::uint64_t seed_ = 0;
};

// 单写者构建器。先缓存各输入的哈希值，等 Finish() 确定最终位数组大小后统一置位；
// 生成的 BloomFilter 不可变，可由多个读线程并发查询。
// 单线程构建器。Add/AddHash 收集哈希值；Finish() 生成不可变 Filter 并转移构建结果。
// Builder 不保证并发安全；成功 Finish 后 NumKeys() 为 0，对象仅保证可析构，不应继续调用 Add。
class BloomFilterBuilder final {
public:
    explicit BloomFilterBuilder(std::uint32_t bits_per_key = 10,
                                std::uint64_t seed = 0) noexcept;

    void Add(ByteView key);
    void AddHash(std::uint64_t hash);
    // 批量添加。先检查总容量算术并一次扩展哈希缓冲，再追加各键哈希，防止整数溢出或半批提交。
    void AddBatch(std::span<const ByteView> keys);

    [[nodiscard]] std::size_t NumKeys() const noexcept { return hashes_.size(); }
    // 右值限定的最终构建：计算位数/探测次数并填充位数组，返回不可变 Filter。
    // 哈希值相同的 Key 在相同 seed 下会产生相同探测位；不同 Key 仍可能发生可接受的假阳性。
    [[nodiscard]] BloomFilter Finish() &&;

private:
    std::uint32_t bits_per_key_;
    std::size_t probe_count_;
    std::uint64_t seed_;
    std::vector<std::uint64_t> hashes_;
};

} // namespace infra::filter
