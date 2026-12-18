#include "infra/cache/sharded_lru_cache.hpp"
#include "infra/codec/crc32c.hpp"
#include "infra/compression/registry.hpp"
#include "infra/containers/skip_list.hpp"
#include "infra/encoding/byte_codec.hpp"
#include "infra/encoding/prefix_block.hpp"
#include "infra/filter/bloom_filter.hpp"
#include "infra/hash/xxh64.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

std::uint64_t g_sink = 0;

infra::ByteView Bytes(std::string_view value) {
    return {reinterpret_cast<const std::byte*>(value.data()), value.size()};
}

template <class Function>
void Run(std::string_view name, std::size_t iterations, Function&& function) {
    for (std::size_t i = 0; i < iterations / 10 + 1; ++i)
        g_sink += static_cast<std::uint64_t>(function(i));

    const auto start = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < iterations; ++i)
        g_sink += static_cast<std::uint64_t>(function(i));
    const auto stop = std::chrono::steady_clock::now();

    const auto elapsed = std::chrono::duration<double, std::nano>(stop - start).count();
    const double ns_per_op = elapsed / static_cast<double>(iterations);
    const double ops_per_second = 1.0e9 / ns_per_op;
    std::cout << name << ',' << iterations << ','
              << std::fixed << std::setprecision(2) << ns_per_op << ','
              << std::setprecision(0) << ops_per_second << '\n';
}

std::string Key(std::size_t i) {
    auto number = std::to_string(i);
    return "key-" + std::string(6 - number.size(), '0') + number;
}

} // namespace

int main() {
    using Clock = std::chrono::steady_clock;
    static_assert(Clock::is_steady);

    std::array<std::byte, 4096> input{};
    for (std::size_t i = 0; i < input.size(); ++i)
        input[i] = static_cast<std::byte>((i * 131u + 17u) & 0xffu);

    infra::encoding::PrefixBlockBuilder prefix_builder(16);
    infra::filter::BloomFilterBuilder bloom_builder(10, 0x51u);
    infra::containers::SkipList<std::string, std::uint64_t> skip_list;
    infra::cache::ShardedLRUCache<std::string, std::uint64_t> cache(1u << 20, 16);

    constexpr std::size_t kItems = 4096;
    for (std::size_t i = 0; i < kItems; ++i) {
        const auto key = Key(i);
        const auto value = "value-" + std::to_string(i);
        prefix_builder.Add(Bytes(key), Bytes(value));
        bloom_builder.Add(Bytes(key));
        skip_list.Insert(key, i);
        if (!cache.Insert(key, std::make_shared<const std::uint64_t>(i), sizeof(i))) {
            std::cerr << "cache setup failed\\n";
            return 2;
        }
    }
    const auto prefix_bytes = prefix_builder.Finish();
    const infra::encoding::PrefixBlockReader prefix_reader(prefix_bytes);
    const auto bloom = std::move(bloom_builder).Finish();

    std::cout << "# compiler=" << __VERSION__ << ",cxx=23,clock=steady_clock\n";
    std::cout << "benchmark,iterations,ns_per_op,ops_per_second\n";

    Run("crc32c_4k", 30000, [&](std::size_t i) {
        return infra::codec::CRC32C::Compute(input) + static_cast<std::uint32_t>(i & 1u);
    });
    Run("xxh64_4k", 30000, [&](std::size_t i) {
        return infra::hash::XXH64::Compute(input, i & 7u);
    });

    Run("varint32_encode_decode", 50000, [&](std::size_t i) {
        infra::encoding::ByteWriter writer;
        writer.WriteVarint32(static_cast<std::uint32_t>(i * 7919u));
        infra::encoding::ByteReader reader(writer.View());
        std::uint32_t value = 0;
        reader.ReadVarint32(&value);
        return value;
    });

    Run("prefix_block_find_4096", 30000, [&](std::size_t i) {
        std::vector<std::byte> found_key;
        std::span<const std::byte> found_value;
        const auto key = Key(i % kItems);
        if (!prefix_reader.Find(Bytes(key), &found_key, &found_value)) return 0u;
        return static_cast<unsigned>(found_value.size() + found_key.size());
    });

    Run("bloom_might_contain_4096", 50000, [&](std::size_t i) {
        const auto key = Key(i % kItems);
        return bloom.MightContain(Bytes(key)) ? 1u : 0u;
    });

    Run("skip_list_find_4096", 30000, [&](std::size_t i) {
        const auto found = skip_list.Find(Key(i % kItems));
        return found.value_or(0);
    });

    Run("sharded_lru_lookup_4096", 30000, [&](std::size_t i) {
        const auto found = cache.Lookup(Key(i % kItems));
        return found ? *found : 0u;
    });

    std::cout << "# prefix_block_bytes=" << prefix_bytes.size()
              << ",bloom_bits=" << bloom.BitCount()
              << ",cache_items=" << cache.Size()
              << ",sink=" << g_sink << '\n';
    return 0;
}
