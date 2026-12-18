#pragma once
#include "infra/core/byte_view.hpp"
#include <cstddef>
#include <vector>

namespace infra {

// Buffer owns its bytes. Any resize/reserve/clear operation may invalidate views.
// Buffer itself is not thread-safe; share immutable views only while storage is stable.
class Buffer final {
public:
    Buffer() = default;
    explicit Buffer(std::size_t size) : bytes_(size) {}

    [[nodiscard]] std::size_t Size() const noexcept { return bytes_.size(); }
    [[nodiscard]] bool Empty() const noexcept { return bytes_.empty(); }
    [[nodiscard]] std::size_t Capacity() const noexcept { return bytes_.capacity(); }

    void Resize(std::size_t size) { bytes_.resize(size); }
    void Reserve(std::size_t capacity) { bytes_.reserve(capacity); }
    void Clear() noexcept { bytes_.clear(); }

    [[nodiscard]] ByteView View() const noexcept { return bytes_; }
    [[nodiscard]] MutableByteView MutableView() noexcept { return bytes_; }

private:
    std::vector<std::byte> bytes_;
};

} // namespace infra
