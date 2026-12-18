#pragma once
#include "infra/core/error.hpp"
#include "infra/core/byte_view.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace infra {

// A monotonic arena. It is thread-confined: callers must externally serialize
// Allocate/Create/Reset. Reset and destruction invalidate every returned view/pointer.
// The arena does not run object destructors; Create is restricted to trivially
// destructible types so that bulk release cannot skip required destruction.
class Arena final {
public:
    explicit Arena(std::size_t block_size = 4096) : block_size_(block_size) {
        if (block_size_ == 0) {
            throw std::invalid_argument("Arena block_size must be greater than zero");
        }
    }

    ~Arena() { Reset(); }
    Arena(const Arena&) = delete;
    Arena& operator=(const Arena&) = delete;
    Arena(Arena&&) = delete;
    Arena& operator=(Arena&&) = delete;

    [[nodiscard]] Result<MutableByteView> Allocate(
        std::size_t bytes,
        std::size_t alignment = alignof(std::max_align_t)) {
        if (bytes == 0) return MutableByteView{};
        if (!std::has_single_bit(alignment)) {
            return Fail(Errc::invalid_alignment, "alignment must be a non-zero power of two");
        }
        if (bytes > std::numeric_limits<std::size_t>::max() - (alignment - 1)) {
            return Fail(Errc::resource_exhausted, "allocation size overflow");
        }

        if (!blocks_.empty()) {
            Block& block = blocks_.back();
            void* candidate = block.data + block.used;
            std::size_t space = block.size - block.used;
            if (void* aligned = std::align(alignment, bytes, candidate, space)) {
                auto* begin = static_cast<std::byte*>(aligned);
                block.used = static_cast<std::size_t>(begin - block.data) + bytes;
                return MutableByteView{begin, bytes};
            }
        }

        const std::size_t allocation_alignment =
            std::max(alignment, alignof(std::max_align_t));
        const std::size_t capacity = std::max(block_size_, bytes);
        void* raw = ::operator new(
            capacity, std::align_val_t{allocation_alignment}, std::nothrow);
        if (raw == nullptr) return Fail(Errc::out_of_memory, "Arena block allocation failed");

        auto* data = static_cast<std::byte*>(raw);
        try {
            blocks_.push_back(Block{data, capacity, bytes, allocation_alignment});
        } catch (...) {
            ::operator delete(raw, std::align_val_t{allocation_alignment});
            return Fail(Errc::out_of_memory, "Arena bookkeeping allocation failed");
        }
        return MutableByteView{data, bytes};
    }

    template <class T, class... Args>
    [[nodiscard]] Result<T*> Create(Args&&... args) {
        static_assert(std::is_trivially_destructible_v<T>,
            "Arena::Create requires a trivially destructible type");
        auto memory = Allocate(sizeof(T), alignof(T));
        if (!memory) return std::unexpected(memory.error());
        try {
            return std::construct_at(
                reinterpret_cast<T*>(memory->data()), std::forward<Args>(args)...);
        } catch (const std::exception& exception) {
            return Fail(Errc::construction_failed, exception.what());
        } catch (...) {
            return Fail(Errc::construction_failed, "Arena object construction failed");
        }
    }

    // Reset invalidates all pointers and views previously returned by this arena.
    void Reset() noexcept {
        for (const Block& block : blocks_) {
            ::operator delete(block.data, std::align_val_t{block.alignment});
        }
        blocks_.clear();
    }

    [[nodiscard]] std::size_t BytesReserved() const noexcept {
        std::size_t total = 0;
        for (const Block& block : blocks_) total += block.size;
        return total;
    }
    [[nodiscard]] std::size_t BlockCount() const noexcept { return blocks_.size(); }

private:
    struct Block final {
        std::byte* data{};
        std::size_t size{};
        std::size_t used{};
        std::size_t alignment{};
    };

    std::size_t block_size_;
    std::vector<Block> blocks_;
};

} // namespace infra
