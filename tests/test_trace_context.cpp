#include "infra/observability/trace_context.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <iostream>
#include <string_view>

namespace {
using namespace infra::observability;

void TestTraceParentRoundTrip() {
    const auto parsed = ParseTraceParent(
        "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01");
    INFRA_CHECK(parsed.has_value());
    INFRA_CHECK(parsed->IsValid());
    INFRA_CHECK(parsed->IsSampled());

    const auto formatted = FormatTraceParent(*parsed);
    INFRA_CHECK(formatted.has_value());
    INFRA_CHECK(std::string_view(formatted->data(), formatted->size()) ==
        "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01");

    const auto upper = ParseTraceParent(
        "00-4BF92F3577B34DA6A3CE929D0E0E4736-00F067AA0BA902B7-00");
    INFRA_CHECK(upper.has_value());
    INFRA_CHECK(!upper->IsSampled());
}

void TestTraceParentRejectsMalformedInput() {
    constexpr std::array<std::string_view, 7> invalid{
        "",
        "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7",
        "01-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
        "ff-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
        "00-00000000000000000000000000000000-00f067aa0ba902b7-01",
        "00-4bf92f3577b34da6a3ce929d0e0e4736-0000000000000000-01",
        "00-4bf92f3577b34da6a3ce929d0e0e473g-00f067aa0ba902b7-01"
    };
    for (const auto value : invalid) {
        INFRA_CHECK(!ParseTraceParent(value));
    }

    TraceContext empty;
    INFRA_CHECK(!FormatTraceParent(empty));
}
} // namespace

int main() {
    try {
        TestTraceParentRoundTrip();
        TestTraceParentRejectsMalformedInput();
        std::cout << "infra_trace_context_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_trace_context_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
