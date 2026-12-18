#pragma once
#include <cstddef>
#include <span>
#include <string_view>

namespace infra {

// ByteView and MutableByteView are borrowed views. They never own storage.
using ByteView = std::span<const std::byte>;
using MutableByteView = std::span<std::byte>;

[[nodiscard]] inline ByteView AsBytes(std::string_view text) noexcept {
    return std::as_bytes(std::span<const char>{text.data(), text.size()});
}

[[nodiscard]] inline std::string_view AsStringView(ByteView bytes) noexcept {
    if (bytes.empty()) return {};
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

} // namespace infra
