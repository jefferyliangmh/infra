#include "infra/core/buffer.hpp"
#include "infra/core/error.hpp"
#include "test_support.hpp"

#include <cstddef>
#include <iostream>
#include <string>

namespace {
void TestResult() {
    infra::Result<int> successful{42};
    INFRA_CHECK(successful.has_value());
    INFRA_CHECK(*successful == 42);

    infra::Result<int> failed{infra::Fail(infra::Errc::invalid_argument, "bad input")};
    INFRA_CHECK(!failed.has_value());
    INFRA_CHECK(failed.error().code == infra::Errc::invalid_argument);
    INFRA_CHECK(failed.error().ToString() == "bad input");
}

void TestByteViewsAndBuffer() {
    const std::string text = "infra";
    const auto bytes = infra::AsBytes(text);
    INFRA_CHECK(bytes.size() == text.size());
    INFRA_CHECK(infra::AsStringView(bytes) == text);
    INFRA_CHECK(infra::AsStringView({}).empty());

    infra::Buffer buffer;
    buffer.Resize(3);
    buffer.MutableView()[0] = std::byte{0x11};
    buffer.MutableView()[1] = std::byte{0x22};
    buffer.MutableView()[2] = std::byte{0x33};
    INFRA_CHECK(buffer.Size() == 3);
    INFRA_CHECK(buffer.View()[1] == std::byte{0x22});
    buffer.Clear();
    INFRA_CHECK(buffer.Empty());
}
} // namespace

int main() {
    try {
        TestResult();
        TestByteViewsAndBuffer();
        std::cout << "infra_core_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_core_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
