#include "infra/filter/bloom_filter.hpp"
#include "infra/hash/xxh64.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(
    const std::uint8_t* data, std::size_t size) {
    const infra::ByteView fuzz_input = size == 0
        ? infra::ByteView{}
        : infra::ByteView{reinterpret_cast<const std::byte*>(data), size};
    const auto decoded_input =
        infra::filter::BloomFilter::Deserialize(fuzz_input);
    if (decoded_input) {
        const auto canonical = decoded_input->Serialize();
        const auto round_trip =
            infra::filter::BloomFilter::Deserialize(canonical);
        if (!round_trip ||
            round_trip->BitCount() != decoded_input->BitCount() ||
            round_trip->ProbeCount() != decoded_input->ProbeCount() ||
            round_trip->MightContain(fuzz_input) !=
                decoded_input->MightContain(fuzz_input)) {
            std::abort();
        }
    }

    const auto bits_per_key = size == 0
        ? 10u
        : static_cast<std::uint32_t>(data[0] % 30u) + 1u;
    std::uint64_t seed = 0;
    for (std::size_t i = 0; i < (std::min)(size, sizeof(seed)); ++i)
        seed |= static_cast<std::uint64_t>(data[i]) << (8 * i);

    std::vector<std::string> keys;
    const std::size_t key_count = (size + 1) / 2;
    keys.reserve(key_count);
    for (std::size_t i = 0; i < size; i += 2) {
        const auto length = (std::min)(std::size_t{2}, size - i);
        keys.emplace_back(reinterpret_cast<const char*>(data + i), length);
    }

    std::vector<infra::ByteView> views;
    views.reserve(keys.size());
    for (const auto& key : keys) views.push_back(infra::AsBytes(key));

    infra::filter::BloomFilterBuilder batch(bits_per_key, seed);
    batch.AddBatch(views);
    if (batch.NumKeys() != keys.size()) std::abort();
    const auto filter = std::move(batch).Finish();
    for (const auto view : views) {
        if (!filter.MightContain(view)) std::abort();
    }

    infra::filter::BloomFilterBuilder singles(bits_per_key, seed);
    for (const auto view : views) singles.Add(view);
    const auto single_filter = std::move(singles).Finish();
    for (const auto view : views) {
        if (single_filter.MightContain(view) != filter.MightContain(view))
            std::abort();
    }

    // Exercise raw hashes that hit the zero-delta and low-diversity cases.
    infra::filter::BloomFilterBuilder raw(bits_per_key, seed);
    raw.AddHash(0);
    raw.AddHash(0xffffffffULL);
    for (const auto view : views)
        raw.AddHash(infra::hash::XXH64::Compute(view, seed));
    const auto raw_filter = std::move(raw).Finish();
    if (raw_filter.Empty() || raw_filter.BitCount() == 0 ||
        raw_filter.ProbeCount() == 0) std::abort();
    for (const auto view : views) {
        if (!raw_filter.MightContain(view)) std::abort();
    }
    return 0;
}
