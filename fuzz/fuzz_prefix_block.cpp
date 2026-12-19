#include "infra/encoding/prefix_block.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <vector>

namespace {

std::array<std::byte, 4> MakeKey(std::uint32_t index) {
    return {
        static_cast<std::byte>((index >> 24) & 0xffu),
        static_cast<std::byte>((index >> 16) & 0xffu),
        static_cast<std::byte>((index >> 8) & 0xffu),
        static_cast<std::byte>(index & 0xffu)};
}

void CheckGeneratedBlock(
    const infra::encoding::PrefixBlockReader& reader,
    const std::byte* values, std::size_t count) {
    if (!reader.IsValid() || reader.EntryCount() != count) std::abort();
    std::vector<std::byte> found_key;
    std::span<const std::byte> found_value;
    for (std::size_t i = 0; i < count; ++i) {
        const auto key = MakeKey(static_cast<std::uint32_t>(i));
        if (!reader.Find(key, &found_key, &found_value)) std::abort();
        if (found_key.size() != key.size() ||
            !std::equal(found_key.begin(), found_key.end(), key.begin())) std::abort();
        if (found_value.size() != 1 || found_value.front() != values[i]) std::abort();
    }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const auto* bytes = reinterpret_cast<const std::byte*>(data);
    const std::span<const std::byte> input(bytes, size);

    const infra::encoding::PrefixBlockReader raw_reader(input);
    if (raw_reader.IsValid() && raw_reader.EntryCount() != 0) {
        std::vector<std::byte> found_key;
        std::span<const std::byte> found_value;
        (void)raw_reader.Find(input, &found_key, &found_value);
        if (!found_key.empty()) (void)raw_reader.Find(found_key, &found_key, &found_value);
    }

    // Exercise the validator and Find() with a block guaranteed to be valid,
    // then mutate several structured positions to explore malformed trailers,
    // varints, and restart boundaries.
    constexpr std::size_t kMaxEntries = 1024;
    const std::size_t count = (std::min)(size, kMaxEntries);
    infra::encoding::PrefixBlockBuilder builder(8);
    for (std::size_t i = 0; i < count; ++i) {
        const auto key = MakeKey(static_cast<std::uint32_t>(i));
        const std::span<const std::byte> value(bytes + i, 1);
        if (!builder.Add(key, value)) return 0;
    }

    const auto encoded = builder.Finish();
    const infra::encoding::PrefixBlockReader generated(encoded);
    CheckGeneratedBlock(generated, bytes, count);

    if (!encoded.empty() && size != 0) {
        const std::size_t mutation_count = (std::min)(std::size_t{4}, size);
        for (std::size_t i = 0; i < mutation_count; ++i) {
            auto mutated = encoded;
            const auto position = static_cast<std::size_t>(data[i]) % mutated.size();
            const auto bit = static_cast<unsigned>(data[(i + 1) % size] & 7u);
            mutated[position] ^= static_cast<std::byte>(1u << bit);
            const infra::encoding::PrefixBlockReader candidate(mutated);
            if (candidate.IsValid() && candidate.EntryCount() == count) {
                // A bit mutation can produce a different but still-valid block;
                // do not compare it with the original payload. Exercise lookup
                // without imposing the generated block's content oracle.
                std::vector<std::byte> found_key;
                std::span<const std::byte> found_value;
                (void)candidate.Find(input, &found_key, &found_value);
            }
        }
    }
    return 0;
}
