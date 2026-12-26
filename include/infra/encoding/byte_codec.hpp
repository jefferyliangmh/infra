#pragma once

// ============================================================================
// 文件: include/infra/encoding/byte_codec.hpp
// 模块: 编码组件：定宽整数、Varint 与长度前缀字段
// 职责: 提供与宿主机布局无关的字节序列化/反序列化原语，供文件格式、协议和通用记录编码复用。
// 设计要点:
//   - 定宽整数显式采用小端；Varint 使用无符号 Base-128 表示，不序列化 C++ 对象内存布局。
//   - ByteReader 采用事务式读取：先在局部游标解析并验证，完全成功后才推进正式游标和写出结果。
//   - ByteWriter 支持输入视图别名自身存储：扩容前先暂存自引用数据，避免 vector 扩容使源 span 悬空。
// 线程安全与生命周期: Writer/Reader 各自持有或借用独立状态，不提供内部线程同步；Reader 的返回 span 借用原始输入，必须保证输入生命周期。
// ============================================================================


#include "infra/core/error.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace infra::encoding {

// 只追加式字节编码器，面向与领域无关的整数和字节字段。
// 格式明确：定宽整数采用 little-endian，变长整数采用无符号 Base-128；禁止直接序列化宿主机对象布局。
class ByteWriter final {
public:
    using Storage = std::vector<std::byte>;

    // 支持追加指向本 Writer 自身存储的 span（包括 View() 返回的视图）。
    // 先完成自引用数据暂存与容量预留，再修改逻辑长度，避免扩容使源 span 失效或分配失败造成半写入。
    // 追加原始字节。若 bytes 指向本 Writer 已有存储，先复制到临时缓冲，再 reserve/append，
    // 防止 vector 扩容使输入 span 失效；容量检查成功后才改变逻辑字节序列。
    void WriteBytes(std::span<const std::byte> bytes) {
        if (bytes.empty()) return;
        Storage staged;
        if (AliasesStorage(bytes)) {
            staged.assign(bytes.begin(), bytes.end());
            bytes = staged;
        }
        EnsureAdditionalCapacity(bytes.size());
        AppendBytesUnchecked(bytes);
    }

    // 写入规范 Varint32 长度前缀及其数据。若数据长度无法用 uint32_t 表示，返回 false 且 Writer 保持不变。
    // 在写入长度前缀或 payload 之前一次性预留完整字段空间；输入 span 可以引用 Writer 自身存储。
    // 编码“Varint32 长度 + 数据”。长度超出 uint32_t 时返回 false 且不修改 Writer；
    // 容量溢出会抛 length_error。先验证总长度并一次 Reserve，避免只写入前缀或半段 payload。
    // 输入允许引用本 Writer 自身存储，使用前会暂存以规避扩容后悬空。
    bool WriteLengthPrefixedBytes(std::span<const std::byte> bytes) {
        if (bytes.size() > (std::numeric_limits<std::uint32_t>::max)()) return false;
        Storage staged;
        if (AliasesStorage(bytes)) {
            staged.assign(bytes.begin(), bytes.end());
            bytes = staged;
        }

        const auto prefix_size = Varint32Size(static_cast<std::uint32_t>(bytes.size()));
        const auto remaining = bytes_.max_size() - bytes_.size();
        if (prefix_size > remaining || bytes.size() > remaining - prefix_size)
            throw std::length_error("length-prefixed byte field exceeds writer max_size");
        bytes_.reserve(bytes_.size() + prefix_size + bytes.size());
        AppendVarint32Unchecked(static_cast<std::uint32_t>(bytes.size()));
        AppendBytesUnchecked(bytes);
        return true;
    }

    // 与 WriteLengthPrefixedBytes 相同的事务语义，但把可预期失败映射为 infra::Status。
    // 长度超出 uint32 返回 invalid_argument；容量溢出返回 resource_exhausted，都不会留下半条字段。
    [[nodiscard]] Status WriteLengthPrefixedField(std::span<const std::byte> bytes) {
        try {
            if (!WriteLengthPrefixedBytes(bytes)) {
                return Fail(Errc::invalid_argument,
                            "length-prefixed field does not fit in uint32");
            }
            return {};
        } catch (const std::length_error& exception) {
            return Fail(Errc::resource_exhausted, exception.what());
        }
    }

    // 按最低有效字节优先写入固定 2 字节；输出结果不依赖 CPU 本身的端序。
    void WriteU16LE(std::uint16_t value) {
        EnsureAdditionalCapacity(2);
        for (unsigned i = 0; i < 2; ++i)
            bytes_.push_back(static_cast<std::byte>((value >> (8 * i)) & 0xffu));
    }

    // 按最低有效字节优先写入固定 4 字节；不写入编译器填充字节。
    void WriteU32LE(std::uint32_t value) {
        EnsureAdditionalCapacity(4);
        for (unsigned i = 0; i < 4; ++i)
            bytes_.push_back(static_cast<std::byte>((value >> (8 * i)) & 0xffu));
    }

    // 按最低有效字节优先写入固定 8 字节。
    void WriteU64LE(std::uint64_t value) {
        EnsureAdditionalCapacity(8);
        for (unsigned i = 0; i < 8; ++i)
            bytes_.push_back(static_cast<std::byte>((value >> (8 * i)) & 0xffu));
    }

    // 使用 7 bit/字节编码；最高位为 1 表示后续还有字节，最后一个字节最高位为 0。
    // 输出采用最短编码，因此同一个整数只有一种规范表示。
    void WriteVarint32(std::uint32_t value) {
        EnsureAdditionalCapacity(Varint32Size(value));
        AppendVarint32Unchecked(value);
    }

    // uint64_t 的无符号 Base-128 最多占 10 字节。
    void WriteVarint64(std::uint64_t value) {
        EnsureAdditionalCapacity(Varint64Size(value));
        AppendVarint64Unchecked(value);
    }

    [[nodiscard]] std::span<const std::byte> View() const noexcept { return bytes_; }
    [[nodiscard]] const Storage& Data() const noexcept { return bytes_; }
    [[nodiscard]] std::size_t Size() const noexcept { return bytes_.size(); }
    [[nodiscard]] bool Empty() const noexcept { return bytes_.empty(); }
    void Clear() noexcept { bytes_.clear(); }
    [[nodiscard]] Storage Release() && noexcept { return std::move(bytes_); }

private:
    void EnsureAdditionalCapacity(std::size_t additional) {
        if (additional > bytes_.max_size() - bytes_.size())
            throw std::length_error("byte writer exceeds max_size");
        bytes_.reserve(bytes_.size() + additional);
    }

    [[nodiscard]] bool AliasesStorage(std::span<const std::byte> input) const noexcept {
        if (input.empty() || bytes_.empty()) return false;
        const auto input_begin = reinterpret_cast<std::uintptr_t>(input.data());
        const auto storage_begin = reinterpret_cast<std::uintptr_t>(bytes_.data());
        const auto storage_end = storage_begin + bytes_.size();
        return input_begin >= storage_begin && input_begin < storage_end;
    }

    void AppendBytesUnchecked(std::span<const std::byte> bytes) {
        bytes_.insert(bytes_.end(), bytes.begin(), bytes.end());
    }

    static std::size_t Varint32Size(std::uint32_t value) noexcept {
        std::size_t size = 1;
        while (value >= 0x80u) { value >>= 7; ++size; }
        return size;
    }

    static std::size_t Varint64Size(std::uint64_t value) noexcept {
        std::size_t size = 1;
        while (value >= 0x80u) { value >>= 7; ++size; }
        return size;
    }

    void AppendVarint32Unchecked(std::uint32_t value) {
        while (value >= 0x80u) {
            bytes_.push_back(static_cast<std::byte>((value & 0x7fu) | 0x80u));
            value >>= 7;
        }
        bytes_.push_back(static_cast<std::byte>(value));
    }

    void AppendVarint64Unchecked(std::uint64_t value) {
        while (value >= 0x80u) {
            bytes_.push_back(static_cast<std::byte>((value & 0x7fu) | 0x80u));
            value >>= 7;
        }
        bytes_.push_back(static_cast<std::byte>(value));
    }

    Storage bytes_;
};

// 带边界检查的解码器。任一读取失败都保持游标和输出参数不变（事务式读取）；
// 成功返回的字节 span 借用原始 input，不能超过 input 的生命周期。
class ByteReader final {
public:
    explicit ByteReader(std::span<const std::byte> input) noexcept : input_(input) {}

    [[nodiscard]] std::size_t Position() const noexcept { return position_; }
    [[nodiscard]] std::size_t Remaining() const noexcept { return input_.size() - position_; }
    [[nodiscard]] bool Empty() const noexcept { return Remaining() == 0; }

    bool ReadBytes(std::size_t count, std::span<const std::byte>* value) noexcept {
        if (value == nullptr || count > Remaining()) return false;
        const auto result = input_.subspan(position_, count);
        *value = result;
        position_ += count;
        return true;
    }

    // 原子式读取 Varint32 长度和对应字节字段。长度超限、输入截断、编码畸形或非最短编码都会使
    // 正式游标和输出参数保持不变；成功返回的 span 借用 Reader 原始输入，不能超出输入生命周期。
    // 先用局部 probe 解码长度并验证 max_size/剩余输入，再一次提交游标和输出 span。
    // 因此截断、超限或 Varint 非规范编码均不会让正式 Reader 前进一部分。
    bool ReadLengthPrefixedBytes(std::size_t max_size,
                                 std::span<const std::byte>* value) noexcept {
        if (value == nullptr) return false;
        ByteReader probe(input_.subspan(position_));
        std::uint32_t length = 0;
        if (!probe.ReadVarint32(&length) ||
            static_cast<std::size_t>(length) > max_size ||
            static_cast<std::size_t>(length) > probe.Remaining()) {
            return false;
        }
        const auto payload_offset = probe.Position();
        const auto result = input_.subspan(position_ + payload_offset, length);
        *value = result;
        position_ += payload_offset + length;
        return true;
    }

    bool ReadU16LE(std::uint16_t* value) noexcept {
        if (value == nullptr || Remaining() < 2) return false;
        std::uint16_t result = 0;
        for (unsigned i = 0; i < 2; ++i)
            result |= static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(input_[position_ + i])) << (8 * i);
        *value = result;
        position_ += 2;
        return true;
    }

    bool ReadU32LE(std::uint32_t* value) noexcept {
        if (value == nullptr || Remaining() < 4) return false;
        std::uint32_t result = 0;
        for (unsigned i = 0; i < 4; ++i)
            result |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(input_[position_ + i])) << (8 * i);
        *value = result;
        position_ += 4;
        return true;
    }

    bool ReadU64LE(std::uint64_t* value) noexcept {
        if (value == nullptr || Remaining() < 8) return false;
        std::uint64_t result = 0;
        for (unsigned i = 0; i < 8; ++i)
            result |= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(input_[position_ + i])) << (8 * i);
        *value = result;
        position_ += 8;
        return true;
    }

    // 最多读取 5 字节，并拒绝溢出、截断和非最短编码；使用局部 cursor 保证失败不消费输入。
    bool ReadVarint32(std::uint32_t* value) noexcept {
        if (value == nullptr) return false;
        std::uint32_t result = 0;
        std::size_t cursor = position_;
        for (unsigned i = 0; i < 5; ++i) {
            if (cursor >= input_.size()) return false;
            const auto byte = std::to_integer<std::uint8_t>(input_[cursor++]);
            if (i == 4 && (byte & 0xf0u) != 0) return false;
            result |= static_cast<std::uint32_t>(byte & 0x7fu) << (7 * i);
            if ((byte & 0x80u) == 0) {
                if (i > 0 && (byte == 0)) return false; // reject non-canonical overlong forms
                *value = result;
                position_ = cursor;
                return true;
            }
        }
        return false;
    }

    // 最多读取 10 字节；第 10 字节仅允许最低位有效，拒绝 uint64_t 溢出和 overlong 编码。
    bool ReadVarint64(std::uint64_t* value) noexcept {
        if (value == nullptr) return false;
        std::uint64_t result = 0;
        std::size_t cursor = position_;
        for (unsigned i = 0; i < 10; ++i) {
            if (cursor >= input_.size()) return false;
            const auto byte = std::to_integer<std::uint8_t>(input_[cursor++]);
            if (i == 9 && (byte & 0xfeu) != 0) return false;
            result |= static_cast<std::uint64_t>(byte & 0x7fu) << (7 * i);
            if ((byte & 0x80u) == 0) {
                if (i > 0 && byte == 0) return false;
                *value = result;
                position_ = cursor;
                return true;
            }
        }
        return false;
    }

private:
    std::span<const std::byte> input_;
    std::size_t position_ = 0;
};

} // namespace infra::encoding
