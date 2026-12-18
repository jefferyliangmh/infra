#include "infra/encoding/prefix_block.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const auto* bytes = reinterpret_cast<const std::byte*>(data);
    const std::span<const std::byte> input(bytes, size);

    const infra::encoding::PrefixBlockReader reader(input);
    if (reader.IsValid() && reader.EntryCount() != 0) {
        std::vector<std::byte> found_key;
        std::span<const std::byte> found_value;
        (void)reader.Find(input, &found_key, &found_value);
        if (!found_key.empty()) {
            (void)reader.Find(found_key, &found_key, &found_value);
        }
    }
    // Also build a structurally valid block from fuzz bytes. This ensures
    // Find() is exercised on valid blocks instead of relying only on random
    // bytes accidentally passing the on-disk validator.
    infra::encoding::PrefixBlockBuilder builder(8);
    for (std::size_t i = 0; i < size; ++i) {
        const auto index = static_cast<std::uint32_t>(i);
        const std::array<std::byte, 4> key{
            static_cast<std::byte>((index >> 24) & 0xffu),
            static_cast<std::byte>((index >> 16) & 0xffu),
            static_cast<std::byte>((index >> 8) & 0xffu),
            static_cast<std::byte>(index & 0xffu)};
        const std::span<const std::byte> value(bytes + i, 1);
        if (!builder.Add(key, value)) return 0;
    }

    const auto encoded = builder.Finish();
    const infra::encoding::PrefixBlockReader generated(encoded);
    if (generated.IsValid()) {
        for (std::size_t i = 0; i < size; ++i) {
            const auto index = static_cast<std::uint32_t>(i);
            const std::array<std::byte, 4> key{
                static_cast<std::byte>((index >> 24) & 0xffu),
                static_cast<std::byte>((index >> 16) & 0xffu),
                static_cast<std::byte>((index >> 8) & 0xffu),
                static_cast<std::byte>(index & 0xffu)};
            std::vector<std::byte> found_key;
            std::span<const std::byte> found_value;
            (void)generated.Find(key, &found_key, &found_value);
        }
    }
    return 0;
}
