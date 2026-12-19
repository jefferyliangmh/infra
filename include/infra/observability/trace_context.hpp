#pragma once
// ============================================================================
// 文件: include/infra/observability/trace_context.hpp
// 模块: 可观测性组件：W3C Trace Context 标识与 traceparent 编解码
// 职责: 提供跨模块/跨服务传播的 TraceId、SpanId、采样标记及 version 00 traceparent 格式化。
// 设计要点:
//   - TraceId 固定 16 字节，SpanId 固定 8 字节；全零标识按 W3C 规则视为无效。
//   - 标识生成策略交由应用/runtime 提供，不引入全局随机数发生器、熵源或平台策略。
//   - ParseTraceParent 严格检查长度、分隔符、版本、十六进制字符及非零标识；Format 输出小写规范形式。
// 注意事项: Trace Context 是关联上下文，不是认证凭据；trace_flags 不应作为安全授权条件。
// ============================================================================


#include "infra/core/error.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace infra::observability {

// W3C Trace Context 标识。生成逻辑交由应用/runtime 负责，避免通用头文件强制引入 RNG、熵源或平台策略。
// 128 位 Trace ID；全零值保留为无效标识。字节数组按协议顺序保存，不直接依赖整数端序。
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

// 64 位 Span ID；全零值保留为无效标识。一个 Trace 内每个 Span 应由调用方生成不同 ID。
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

// 当前 Span 的传播上下文。trace_flags 按 W3C Trace Context 字节保留，最低位表示 sampled 标志。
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

// W3C Trace Context version 00 的 traceparent 固定为 55 个 ASCII 字节：
// 00-<32 位 TraceId 十六进制>-<16 位 SpanId 十六进制>-<2 位 flags 十六进制>。
// Parse 接受大小写十六进制输入；Format 始终输出小写规范形式。
using TraceParent = std::array<char, 55>;

[[nodiscard]] inline constexpr int HexValue(char value) noexcept {
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
}

// 解析 version 00 traceparent。长度/分隔符/版本错误、非法十六进制或全零 ID 均返回 invalid_argument。
// 输入仅在调用期间借用；成功结果完全拥有 TraceId/SpanId/flags，不保存原字符串视图。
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

// 将有效 TraceContext 编码成固定长度 traceparent，输出小写十六进制；无效上下文拒绝格式化。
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
