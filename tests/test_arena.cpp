#include "infra/memory/arena.hpp"
#include "test_support.hpp"

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <type_traits>

namespace {
struct SmallObject final {
    explicit SmallObject(int initial) : value(initial) {}
    int value{};
};
static_assert(std::is_trivially_destructible_v<SmallObject>);

void TestArenaAllocationAndAlignment() {
    infra::Arena arena(128);
    auto first = arena.Allocate(24, 64);
    INFRA_CHECK(first && reinterpret_cast<std::uintptr_t>(first->data()) % 64 == 0);

    auto second = arena.Allocate(512, 128);
    INFRA_CHECK(second && reinterpret_cast<std::uintptr_t>(second->data()) % 128 == 0);
    INFRA_CHECK(arena.BlockCount() >= 2);
    INFRA_CHECK(arena.BytesReserved() >= 536);

    auto invalid = arena.Allocate(8, 3);
    INFRA_CHECK(!invalid && invalid.error().code == infra::Errc::invalid_alignment);

    auto overflow = arena.Allocate(std::numeric_limits<std::size_t>::max(), 64);
    INFRA_CHECK(!overflow && overflow.error().code == infra::Errc::resource_exhausted);

    auto object = arena.Create<SmallObject>(17);
    INFRA_CHECK(object && (*object)->value == 17);
}

void TestArenaReset() {
    infra::Arena arena(256);
    INFRA_CHECK(arena.Allocate(32));
    INFRA_CHECK(arena.BlockCount() == 1);
    arena.Reset();
    INFRA_CHECK(arena.BlockCount() == 0);
    INFRA_CHECK(arena.BytesReserved() == 0);
    INFRA_CHECK(arena.BytesUsed() == 0);

    auto empty = arena.Allocate(0);
    INFRA_CHECK(empty && empty->empty());

    auto empty_invalid_alignment = arena.Allocate(0, 0);
    INFRA_CHECK(!empty_invalid_alignment &&
                empty_invalid_alignment.error().code == infra::Errc::invalid_alignment);
}

void TestArenaRewindReusesCapacity() {
    infra::Arena arena(128);
    auto first = arena.Allocate(32, 16);
    INFRA_CHECK(first);
    const auto* address = first->data();
    first->data()[0] = std::byte{0x11};
    INFRA_CHECK(arena.BlockCount() == 1);
    INFRA_CHECK(arena.BytesUsed() >= 32);
    const auto reserved = arena.BytesReserved();

    arena.Rewind();
    INFRA_CHECK(arena.BlockCount() == 1);
    INFRA_CHECK(arena.BytesReserved() == reserved);
    INFRA_CHECK(arena.BytesUsed() == 0);

    auto second = arena.Allocate(32, 16);
    INFRA_CHECK(second && second->data() == address);
    second->data()[0] = std::byte{0x22};
    INFRA_CHECK(arena.BytesUsed() >= 32);

    auto large = arena.Allocate(128, 16);
    INFRA_CHECK(large);
    INFRA_CHECK(arena.BlockCount() == 2);
    const auto reserved_after_large = arena.BytesReserved();
    auto reused = arena.Allocate(16, 8);
    INFRA_CHECK(reused);
    INFRA_CHECK(arena.BlockCount() == 2);
    INFRA_CHECK(arena.BytesReserved() == reserved_after_large);

    arena.Rewind();
    INFRA_CHECK(arena.BytesUsed() == 0);
    INFRA_CHECK(arena.BlockCount() == 2);
    auto again = arena.Allocate(8, 8);
    INFRA_CHECK(again && again->data() == address);
}
} // namespace

int main() {
    try {
        TestArenaAllocationAndAlignment();
        TestArenaReset();
        TestArenaRewindReusesCapacity();
        std::cout << "infra_memory_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_memory_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
