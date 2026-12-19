#pragma once

#include "infra/encoding/byte_codec.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

namespace infra::encoding {

namespace detail {
inline bool ByteLess(std::span<const std::byte> a,
                     std::span<const std::byte> b) noexcept {
    return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end());
}
inline bool ByteEqual(std::span<const std::byte> a,
                      std::span<const std::byte> b) noexcept {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin());
}
inline void AppendU32LE(std::vector<std::byte>& out, std::uint32_t value) {
    for (unsigned i = 0; i < 4; ++i)
        out.push_back(static_cast<std::byte>((value >> (8 * i)) & 0xffu));
}
inline void AppendVarint32(std::vector<std::byte>& out, std::uint32_t value) {
    while (value >= 0x80u) {
        out.push_back(static_cast<std::byte>((value & 0x7fu) | 0x80u));
        value >>= 7;
    }
    out.push_back(static_cast<std::byte>(value));
}
inline std::uint32_t LoadU32LE(std::span<const std::byte> bytes,
                               std::size_t offset) noexcept {
    std::uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i)
        value |= static_cast<std::uint32_t>(
            std::to_integer<std::uint8_t>(bytes[offset + i])) << (8 * i);
    return value;
}
} // namespace detail

// Builder for a sorted byte-key/value block with prefix compression and
// periodic restart points. Keys use unsigned-byte lexicographic ordering.
class PrefixBlockBuilder final {
public:
    explicit PrefixBlockBuilder(std::size_t restart_interval = 16) noexcept
        : restart_interval_(restart_interval == 0 ? 1 : restart_interval) {}

    bool Add(std::span<const std::byte> key,
             std::span<const std::byte> value) {
        constexpr auto kMax = (std::numeric_limits<std::uint32_t>::max)();
        if (key.size() > kMax || value.size() > kMax ||
            entries_.size() > kMax) return false;
        if (has_previous_ && !detail::ByteLess(previous_key_, key)) return false;

        const bool restart = !has_entries_ ||
            entries_since_restart_ >= restart_interval_;
        const auto shared = restart ? 0u : CommonPrefix(previous_key_, key);
        const auto suffix = static_cast<std::uint32_t>(key.size() - shared);
        const auto value_size = static_cast<std::uint32_t>(value.size());
        const std::uint64_t entry_bytes =
            static_cast<std::uint64_t>(VarintSize(shared)) + VarintSize(suffix) +
            VarintSize(value_size) + suffix + value_size;
        if (static_cast<std::uint64_t>(entries_.size()) + entry_bytes > kMax)
            return false;

        const auto additional_bytes = static_cast<std::size_t>(entry_bytes);
        if (additional_bytes > entries_.max_size() - entries_.size() ||
            key.size() > previous_key_.max_size() ||
            (restart && restart_offsets_.size() == restart_offsets_.max_size())) {
            return false;
        }

        // Reserve every buffer before changing the logical block. Once these
        // reservations succeed, the following byte/uint32 insertions cannot
        // allocate, so an allocation failure leaves the builder unchanged.
        entries_.reserve(entries_.size() + additional_bytes);
        if (restart) restart_offsets_.reserve(restart_offsets_.size() + 1);
        previous_key_.reserve(key.size());

        if (restart) restart_offsets_.push_back(static_cast<std::uint32_t>(entries_.size()));
        detail::AppendVarint32(entries_, shared);
        detail::AppendVarint32(entries_, suffix);
        detail::AppendVarint32(entries_, value_size);
        entries_.insert(entries_.end(), key.begin() + shared, key.end());
        entries_.insert(entries_.end(), value.begin(), value.end());

        previous_key_.assign(key.begin(), key.end());
        has_previous_ = true;
        has_entries_ = true;
        if (restart) entries_since_restart_ = 1;
        else ++entries_since_restart_;
        return true;
    }

    [[nodiscard]] std::vector<std::byte> Finish() const {
        auto result = entries_;
        for (const auto offset : restart_offsets_)
            detail::AppendU32LE(result, offset);
        detail::AppendU32LE(result, static_cast<std::uint32_t>(restart_offsets_.size()));
        return result;
    }

    [[nodiscard]] std::size_t Size() const noexcept {
        return entries_.size() + restart_offsets_.size() * 4 + 4;
    }
    [[nodiscard]] bool Empty() const noexcept { return !has_entries_; }
    void Clear() noexcept {
        entries_.clear();
        restart_offsets_.clear();
        previous_key_.clear();
        has_previous_ = false;
        has_entries_ = false;
        entries_since_restart_ = 0;
    }

private:
    static std::uint32_t VarintSize(std::uint32_t value) noexcept {
        std::uint32_t size = 1;
        while (value >= 0x80u) { value >>= 7; ++size; }
        return size;
    }

    static std::uint32_t CommonPrefix(std::span<const std::byte> a,
                                      std::span<const std::byte> b) noexcept {
        std::size_t n = 0;
        while (n < a.size() && n < b.size() && a[n] == b[n]) ++n;
        return static_cast<std::uint32_t>(n);
    }

    std::size_t restart_interval_;
    std::size_t entries_since_restart_ = 0;
    std::vector<std::byte> entries_;
    std::vector<std::uint32_t> restart_offsets_;
    std::vector<std::byte> previous_key_;
    bool has_previous_ = false;
    bool has_entries_ = false;
};

// Validates a complete block at construction. Find uses restart keys to select
// a bounded scan window, then returns a copied key and a borrowed value span.
class PrefixBlockReader final {
public:
    explicit PrefixBlockReader(std::span<const std::byte> block)
        : block_(block) {
        Validate();
    }

    [[nodiscard]] bool IsValid() const noexcept { return valid_; }
    [[nodiscard]] std::size_t EntryCount() const noexcept { return entry_count_; }

    bool Find(std::span<const std::byte> target,
              std::vector<std::byte>* found_key,
              std::span<const std::byte>* found_value) const {
        if (!valid_ || found_key == nullptr || found_value == nullptr ||
            entry_count_ == 0) return false;

        std::size_t restart_index = 0;
        std::size_t lo = 0, hi = restart_keys_.size();
        while (lo < hi) {
            const auto mid = lo + (hi - lo) / 2;
            if (!detail::ByteLess(target, restart_keys_[mid])) lo = mid + 1;
            else hi = mid;
        }
        if (lo > 0) restart_index = lo - 1;

        std::size_t offset = restart_offsets_[restart_index];
        std::vector<std::byte> previous;
        std::vector<std::byte> key;
        while (offset < entries_end_) {
            std::span<const std::byte> value;
            std::size_t next = 0;
            if (!DecodeEntry(offset, previous, &key, &value, &next)) return false;
            if (!detail::ByteLess(key, target)) {
                if (!detail::ByteEqual(key, target)) return false;
                *found_key = std::move(key);
                *found_value = value;
                return true;
            }
            previous.swap(key);
            if (key.capacity() < previous.capacity())
                key.reserve(previous.capacity());
            offset = next;
        }
        return false;
    }

private:
    bool DecodeEntry(std::size_t offset,
                     std::span<const std::byte> previous,
                     std::vector<std::byte>* key,
                     std::span<const std::byte>* value,
                     std::size_t* next,
                     std::uint32_t* shared_out = nullptr,
                     std::span<const std::byte>* restart_key_out = nullptr) const {
        ByteReader reader(block_.subspan(offset, entries_end_ - offset));
        std::uint32_t shared = 0, suffix = 0, value_size = 0;
        if (!reader.ReadVarint32(&shared) || !reader.ReadVarint32(&suffix) ||
            !reader.ReadVarint32(&value_size) || shared > previous.size() ||
            static_cast<std::size_t>(suffix) > reader.Remaining() ||
            static_cast<std::size_t>(value_size) >
                reader.Remaining() - static_cast<std::size_t>(suffix)) return false;
        std::span<const std::byte> suffix_bytes, value_bytes;
        if (!reader.ReadBytes(suffix, &suffix_bytes) ||
            !reader.ReadBytes(value_size, &value_bytes)) return false;
        key->assign(previous.begin(), previous.begin() + shared);
        if (shared_out != nullptr) *shared_out = shared;
        key->insert(key->end(), suffix_bytes.begin(), suffix_bytes.end());
        if (restart_key_out != nullptr) {
            *restart_key_out = shared == 0 ? suffix_bytes : std::span<const std::byte>{};
        }
        *value = value_bytes;
        *next = offset + reader.Position();
        return true;
    }

    void Validate() {
        if (block_.size() < 4) return;
        const auto count = detail::LoadU32LE(block_, block_.size() - 4);
        if (count > (block_.size() - 4) / 4) return;
        entries_end_ = block_.size() - 4 - static_cast<std::size_t>(count) * 4;
        if (count == 0) {
            valid_ = entries_end_ == 0;
            return;
        }

        restart_offsets_.reserve(count);
        // Keep initial restart-key allocation bounded for untrusted trailers.
        restart_keys_.reserve((std::min)(static_cast<std::size_t>(count),
                                         std::size_t{64}));
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto offset = detail::LoadU32LE(block_, entries_end_ +
                static_cast<std::size_t>(i) * 4);
            if (offset >= entries_end_ ||
                (i == 0 ? offset != 0 : offset <= restart_offsets_.back())) return;
            restart_offsets_.push_back(offset);
        }

        std::size_t offset = 0, restart_index = 0;
        std::vector<std::byte> previous;
        std::vector<std::byte> key;
        bool has_previous = false;
        while (offset < entries_end_) {
            const bool is_restart = restart_index < restart_offsets_.size() &&
                offset == restart_offsets_[restart_index];
            if (restart_index < restart_offsets_.size() &&
                restart_offsets_[restart_index] < offset) return;

            std::span<const std::byte> value;
            std::span<const std::byte> restart_key;
            std::size_t next = 0;
            std::uint32_t shared = 0;
            if (!DecodeEntry(offset, previous, &key, &value, &next, &shared,
                             is_restart ? &restart_key : nullptr) ||
                next <= offset || (is_restart && shared != 0)) return;

            if (is_restart) {
                // Restart entries have shared==0, so their uncompressed key is
                // a contiguous borrowed span into the source block.
                restart_keys_.push_back(restart_key);
                ++restart_index;
            }
            if (has_previous && !detail::ByteLess(previous, key)) return;
            previous.swap(key);
            if (key.capacity() < previous.capacity())
                key.reserve(previous.capacity());
            has_previous = true;
            offset = next;
            ++entry_count_;
        }
        valid_ = offset == entries_end_ && restart_index == restart_offsets_.size();
    }

    std::span<const std::byte> block_;
    std::size_t entries_end_ = 0;
    std::size_t entry_count_ = 0;
    std::vector<std::uint32_t> restart_offsets_;
    // Each restart key is stored uncompressed in the borrowed source block.
    std::vector<std::span<const std::byte>> restart_keys_;
    bool valid_ = false;
};

} // namespace infra::encoding
