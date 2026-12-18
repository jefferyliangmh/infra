#pragma once

#include "infra/core/error.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace infra::observability {

// W3C Trace Context identifiers. Generation is deliberately left to the
// application/runtime so this header does not impose an RNG or platform policy.
struct TraceId final {
    std::array<std::uint8_t, 16> bytes{};

    [[nodiscard]] constexpr bool IsValid() const noexcept {
        for (const auto byte : bytes) {
            if (byte != 0) return true;
        }
        return false;
    }

    friend constexpr bool operator==(const TraceId&, const TraceId&) = default;
};

struct SpanId final {
    std::array<std::uint8_t, 8> bytes{};

    [[nodiscard]] constexpr bool IsValid() const noexcept {
        for (const auto byte : bytes) {
            if (byte != 0) return true;
        }
        return false;
    }

    friend constexpr bool operator==(const SpanId&, const SpanId&) = default;
};

struct TraceContext final {
    TraceId trace_id;
    SpanId span_id;
    std::uint8_t trace_flags{0};

    [[nodiscard]] constexpr bool IsValid() const noexcept {
        return trace_id.IsValid() && span_id.IsValid();
    }

    [[nodiscard]] constexpr bool IsSampled() const noexcept {
        return (trace_flags & 0x01u) != 0;
    }

    friend constexpr bool operator==(const TraceContext&, const TraceContext&) = default;
};

// Version 00 traceparent is exactly 55 ASCII bytes:
// 00-<32 lowercase hex>-<16 lowercase hex>-<2 lowercase hex>.
using TraceParent = std::array<char, 55>;

[[nodiscard]] inline constexpr int HexValue(char value) noexcept {
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
}

[[nodiscard]] inline Result<TraceContext> ParseTraceParent(std::string_view value) {
    if (value.size() != 55 || value.substr(0, 3) != "00-" ||
        value[35] != '-' || value[52] != '-') {
        return Fail(Errc::invalid_argument, "invalid traceparent shape or version");
    }

    TraceContext context;
    auto decode = [value](std::size_t offset, auto& output) -> bool {
        for (std::size_t i = 0; i < output.size(); ++i) {
            const int high = HexValue(value[offset + i * 2]);
            const int low = HexValue(value[offset + i * 2 + 1]);
            if (high < 0 || low < 0) return false;
            output[i] = static_cast<std::uint8_t>((high << 4) | low);
        }
        return true;
    };

    if (!decode(3, context.trace_id.bytes) ||
        !decode(36, context.span_id.bytes)) {
        return Fail(Errc::invalid_argument, "traceparent contains non-hex identifier");
    }

    const int flags_high = HexValue(value[53]);
    const int flags_low = HexValue(value[54]);
    if (flags_high < 0 || flags_low < 0) {
        return Fail(Errc::invalid_argument, "traceparent contains invalid flags");
    }
    context.trace_flags = static_cast<std::uint8_t>((flags_high << 4) | flags_low);
    if (!context.IsValid()) {
        return Fail(Errc::invalid_argument, "traceparent identifiers must be non-zero");
    }
    return context;
}

[[nodiscard]] inline Result<TraceParent> FormatTraceParent(
    const TraceContext& context) {
    if (!context.IsValid()) {
        return Fail(Errc::invalid_argument, "cannot format an invalid trace context");
    }

    constexpr char digits[] = "0123456789abcdef";
    TraceParent result{};
    result[0] = '0';
    result[1] = '0';
    result[2] = '-';
    auto encode = [&result, &digits](std::size_t offset, const auto& input) {
        for (std::size_t i = 0; i < input.size(); ++i) {
            result[offset + i * 2] = digits[input[i] >> 4];
            result[offset + i * 2 + 1] = digits[input[i] & 0x0fu];
        }
    };
    encode(3, context.trace_id.bytes);
    result[35] = '-';
    encode(36, context.span_id.bytes);
    result[52] = '-';
    result[53] = digits[context.trace_flags >> 4];
    result[54] = digits[context.trace_flags & 0x0fu];
    return result;
}

} // namespace infra::observability
