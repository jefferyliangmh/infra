#pragma once
// ============================================================================
// 文件: include/infra/observability/tracing.hpp
// 模块: 可观测性组件：RAII Span 与 Sink 分发
// 职责: 将 TraceContext、父 Span 关系和耗时测量封装为显式 StartSpan + RAII End 生命周期。
// 设计要点:
//   - Tracer 在构造时冻结 Sink 列表；ScopedSpan 持有该列表的 shared_ptr，创建后不受 Tracer wrapper 销毁影响。
//   - Span ID 由调用方提供，库不隐式生成随机标识；时间测量使用 steady_clock，避免系统时钟回拨。
//   - End 幂等；显式 End 可观察 Sink 错误，析构自动 End 但不会抛出 Sink 异常。
// 注意事项: SpanRecord::name 仅在 OnSpanEnd 回调期间有效；Sink 可能并发接收多个 Span，必须自行同步。
// ============================================================================


#include "infra/core/error.hpp"
#include "infra/observability/trace_context.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace infra::observability {

// 一次 Span 结束事件。name 是借用视图，仅在 ITraceSink::OnSpanEnd 调用期间有效；Sink 不得保留该视图。
struct SpanRecord final {
    TraceContext context;
    SpanId parent_span_id; // All-zero for a root span.
    std::string_view name; // Borrowed only for the duration of OnSpanEnd.
    std::uint64_t duration_ns{0};
};

// 不同线程结束的 Span 可能并发调用同一个 Sink。实现必须保护自身可变状态，且不能保留 SpanRecord::name。
class ITraceSink {
public:
    virtual ~ITraceSink() = default;
    [[nodiscard]] virtual Status OnSpanEnd(const SpanRecord& span) = 0;
};

// 只移动的 RAII Span。End 幂等；显式调用者可收到 Sink 错误。未显式结束时析构自动调用 End，
// 但析构为 noexcept 路径，会抑制 Sink 错误，避免异常穿透析构函数。
class ScopedSpan final {
public:
    using Clock = std::chrono::steady_clock;

    ScopedSpan(const ScopedSpan&) = delete;
    ScopedSpan& operator=(const ScopedSpan&) = delete;
    ScopedSpan& operator=(ScopedSpan&&) = delete;

    ScopedSpan(ScopedSpan&& other) noexcept
        : sinks_(std::move(other.sinks_)),
          context_(other.context_),
          parent_span_id_(other.parent_span_id_),
          name_(std::move(other.name_)),
          started_(other.started_),
          ended_(other.ended_) {
        other.ended_ = true;
    }

    ~ScopedSpan() noexcept {
        try {
            (void)End();
        } catch (...) {
            // 析构函数不能传播用户 Sink 异常，避免在栈展开/对象销毁阶段触发二次异常。
        }
    }

    [[nodiscard]] Status End() {
        if (ended_) return {};
        ended_ = true;

        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
            Clock::now() - started_).count();
        const auto duration_ns = elapsed > 0
            ? static_cast<std::uint64_t>(elapsed) : std::uint64_t{0};
        const SpanRecord record{context_, parent_span_id_, name_, duration_ns};

        Error first_error;
        bool has_error = false;
        for (const auto& sink : *sinks_) {
            Status result;
            try {
                result = sink->OnSpanEnd(record);
            } catch (const std::exception& exception) {
                result = Fail(Errc::internal_error, exception.what());
            } catch (...) {
                result = Fail(Errc::internal_error,
                              "trace sink raised a non-standard exception");
            }
            if (!result && !has_error) {
                    first_error = std::move(result.error());
                has_error = true;
            }
        }
        if (has_error) return std::unexpected<Error>{std::move(first_error)};
        return {};
    }

    [[nodiscard]] bool IsEnded() const noexcept { return ended_; }

private:
    friend class Tracer;
    using SinkList = std::vector<std::shared_ptr<ITraceSink>>;

    ScopedSpan(
        std::shared_ptr<const SinkList> sinks,
        std::string name,
        TraceContext context,
        SpanId parent_span_id)
        : sinks_(std::move(sinks)),
          context_(context),
          parent_span_id_(parent_span_id),
          name_(std::move(name)),
          started_(Clock::now()) {}

    std::shared_ptr<const SinkList> sinks_;
    TraceContext context_;
    SpanId parent_span_id_;
    std::string name_;
    Clock::time_point started_;
    bool ended_{false};
};

// Tracer 持有不可变 Sink 集合。Span ID 由调用方提供，infra 不强制全局 RNG、熵源或 ID 生成算法。
// 多个 ScopedSpan 可共享同一 Sink 列表；Sink 自身必须支持并发调用。
class Tracer final {
public:
    using SinkList = std::vector<std::shared_ptr<ITraceSink>>;

    explicit Tracer(SinkList sinks)
        : sinks_(std::make_shared<const SinkList>(std::move(sinks))) {
        for (const auto& sink : *sinks_) {
            if (!sink) throw std::invalid_argument("Tracer sink list must not contain null");
        }
    }

    // 创建一个新的 RAII Span。name 必须非空，context 的 TraceId/SpanId 必须有效；
    // parent_span_id 为全零表示根 Span。名字会被复制到 ScopedSpan，避免调用方 string_view 悬空。
    [[nodiscard]] Result<ScopedSpan> StartSpan(
        std::string_view name,
        TraceContext context,
        SpanId parent_span_id = {}) const {
        if (name.empty()) return Fail(Errc::invalid_argument, "span name is empty");
        if (!context.IsValid()) {
            return Fail(Errc::invalid_argument, "span trace context is invalid");
        }
        try {
            return ScopedSpan(sinks_, std::string(name), context, parent_span_id);
        } catch (const std::bad_alloc&) {
            return Fail(Errc::out_of_memory, "failed to allocate span name");
        }
    }

private:
    std::shared_ptr<const SinkList> sinks_;
};

} // namespace infra::observability
