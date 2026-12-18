#include "infra/encoding/prefix_block.hpp"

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
    return 0;
}
