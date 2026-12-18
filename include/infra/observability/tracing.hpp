#pragma once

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

struct SpanRecord final {
    TraceContext context;
    SpanId parent_span_id; // All-zero for a root span.
    std::string_view name; // Borrowed only for the duration of OnSpanEnd.
    std::uint64_t duration_ns{0};
};

// A sink can be called concurrently by independent spans. Implementations
// must synchronize their own state and must not retain SpanRecord::name.
class ITraceSink {
public:
    virtual ~ITraceSink() = default;
    [[nodiscard]] virtual Status OnSpanEnd(const SpanRecord& span) = 0;
};

// Move-only RAII span. End() is idempotent; explicit callers can observe sink
// failures. The destructor ends an unfinished span and suppresses sink errors.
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
            // Destructors never propagate user sink failures.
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
                first_error = result.error();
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

// Tracer owns an immutable sink set. Span IDs are supplied by the caller so
// infra does not impose a global RNG, entropy, or ID-generation policy.
class Tracer final {
public:
    using SinkList = std::vector<std::shared_ptr<ITraceSink>>;

    explicit Tracer(SinkList sinks)
        : sinks_(std::make_shared<const SinkList>(std::move(sinks))) {
        for (const auto& sink : *sinks_) {
            if (!sink) throw std::invalid_argument("Tracer sink list must not contain null");
        }
    }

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
