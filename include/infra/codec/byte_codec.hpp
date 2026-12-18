#pragma once

#include "infra/core/byte_view.hpp"
#include "infra/core/error.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>

namespace infra::codec {

// Reads bounded binary fields from borrowed immutable storage.
// The ByteView must outlive the reader. Each reader owns its own cursor and is
// thread-confined; copies/moves are disabled to avoid accidental cursor aliasing.
class ByteReader final {
public:
    explicit ByteReader(ByteView input) noexcept : input_(input) {}

    ByteReader(const ByteReader&) = delete;
    ByteReader& operator=(const ByteReader&) = delete;
    ByteReader(ByteReader&&) = delete;
    ByteReader& operator=(ByteReader&&) = delete;

    [[nodiscard]] std::size_t Position() const noexcept { return position_; }
    [[nodiscard]] std::size_t Remaining() const noexcept {
        return input_.size() - position_;
    }
    [[nodiscard]] bool AtEnd() const noexcept { return position_ == input_.size(); }
    void Reset() noexcept { position_ = 0; }

    [[nodiscard]] Result<std::uint8_t> ReadU8();
    [[nodiscard]] Result<std::uint16_t> ReadFixed16();
    [[nodiscard]] Result<std::uint32_t> ReadFixed32();
    [[nodiscard]] Result<std::uint64_t> ReadFixed64();

    [[nodiscard]] Result<std::uint32_t> ReadVarint32();
    [[nodiscard]] Result<std::uint64_t> ReadVarint64();

    // Returns a borrowed view into the original input. The view is valid only
    // while the input storage remains alive and unmodified.
    [[nodiscard]] Result<ByteView> ReadBytes(std::size_t count);

    // Reads a canonical varint32 length followed by that many bytes. Both the
    // prefix and payload are validated before the cursor is advanced.
    [[nodiscard]] Result<ByteView> ReadLengthPrefixedBytes(
        std::size_t maximum_length = (std::numeric_limits<std::uint32_t>::max)());

    [[nodiscard]] Status Skip(std::size_t count);

private:
    ByteView input_;
    std::size_t position_{0};
};

// Writes bounded binary fields into caller-owned mutable storage.
// The MutableByteView must outlive the writer. Each writer owns its own cursor
// and is thread-confined. Failed writes leave both cursor and output bytes intact.
class ByteWriter final {
public:
    explicit ByteWriter(MutableByteView output) noexcept : output_(output) {}

    ByteWriter(const ByteWriter&) = delete;
    ByteWriter& operator=(const ByteWriter&) = delete;
    ByteWriter(ByteWriter&&) = delete;
    ByteWriter& operator=(ByteWriter&&) = delete;

    [[nodiscard]] std::size_t Position() const noexcept { return position_; }
    [[nodiscard]] std::size_t Remaining() const noexcept {
        return output_.size() - position_;
    }

    // Borrowed view of the bytes successfully written so far.
    [[nodiscard]] ByteView Written() const noexcept {
        return ByteView{output_.data(), position_};
    }

    // Rewinds the cursor without clearing the underlying storage.
    void Reset() noexcept { position_ = 0; }

    [[nodiscard]] Status WriteU8(std::uint8_t value);
    [[nodiscard]] Status WriteFixed16(std::uint16_t value);
    [[nodiscard]] Status WriteFixed32(std::uint32_t value);
    [[nodiscard]] Status WriteFixed64(std::uint64_t value);

    [[nodiscard]] Status WriteVarint32(std::uint32_t value);
    [[nodiscard]] Status WriteVarint64(std::uint64_t value);

    // Copies raw bytes. Overlapping source/destination regions are supported.
    [[nodiscard]] Status WriteBytes(ByteView bytes);

    // Writes canonical varint32 byte length followed by payload. Payloads larger
    // than UINT32_MAX are rejected. Overlapping input/output is supported.
    [[nodiscard]] Status WriteLengthPrefixedBytes(ByteView bytes);

private:
    MutableByteView output_;
    std::size_t position_{0};
};

} // namespace infra::codec
