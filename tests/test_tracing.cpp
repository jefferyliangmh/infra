#include "infra/observability/tracing.hpp"
#include "test_support.hpp"

#include <atomic>
#include <atomic>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace infra;
using namespace infra::observability;

TraceContext MakeContext(std::uint8_t span_suffix = 1) {
    TraceContext context;
    context.trace_id.bytes[0] = 0x4b;
    context.trace_id.bytes[15] = 0x36;
    context.span_id.bytes[0] = 0xf0;
    context.span_id.bytes[7] = span_suffix;
    context.trace_flags = 1;
    return context;
}

struct CapturedSpan final {
    TraceContext context;
    SpanId parent;
    std::string name;
    std::uint64_t duration_ns;
};

class RecordingTraceSink final : public ITraceSink {
public:
    Status OnSpanEnd(const SpanRecord& span) override {
        std::lock_guard lock(mutex_);
        spans_.push_back({span.context, span.parent_span_id,
                          std::string(span.name), span.duration_ns});
        return {};
    }

    [[nodiscard]] std::vector<CapturedSpan> Snapshot() const {
        std::lock_guard lock(mutex_);
        return spans_;
    }

private:
    mutable std::mutex mutex_;
    std::vector<CapturedSpan> spans_;
};

class FailingTraceSink final : public ITraceSink {
public:
    Status OnSpanEnd(const SpanRecord&) override {
        return Fail(Errc::io_error, "injected trace sink failure");
    }
};

class ThrowingTraceSink final : public ITraceSink {
public:
    Status OnSpanEnd(const SpanRecord&) override {
        throw std::runtime_error("injected trace sink exception");
    }
};

void TestScopedSpanLifecycle() {
    auto recorder = std::make_shared<RecordingTraceSink>();
    Tracer tracer({recorder});
    SpanId parent;
    parent.bytes[7] = 0x7a;

    auto started = tracer.StartSpan("storage.read", MakeContext(), parent);
    INFRA_CHECK(started.has_value());
    {
        auto span = std::move(*started);
        INFRA_CHECK(!span.IsEnded());
        INFRA_CHECK(span.End());
        INFRA_CHECK(span.IsEnded());
        INFRA_CHECK(span.End()); // End is idempotent.
    }

    const auto records = recorder->Snapshot();
    INFRA_CHECK(records.size() == 1);
    INFRA_CHECK(records[0].name == "storage.read");
    INFRA_CHECK(records[0].context == MakeContext());
    INFRA_CHECK(records[0].parent == parent);
}

void TestDestructorAndMoveEndExactlyOnce() {
    auto recorder = std::make_shared<RecordingTraceSink>();
    Tracer tracer({recorder});
    {
        auto started = tracer.StartSpan("scope", MakeContext());
        INFRA_CHECK(started.has_value());
        auto moved = std::move(*started);
        INFRA_CHECK(!moved.IsEnded());
    }
    INFRA_CHECK(recorder->Snapshot().size() == 1);
}

void TestSinkFailureDoesNotStopFanout() {
    auto recorder = std::make_shared<RecordingTraceSink>();
    auto failing = std::make_shared<FailingTraceSink>();
    auto throwing = std::make_shared<ThrowingTraceSink>();
    Tracer tracer({failing, throwing, recorder});

    auto started = tracer.StartSpan("fanout", MakeContext());
    INFRA_CHECK(started.has_value());
    const auto status = started->End();
    INFRA_CHECK(!status);
    INFRA_CHECK(status.error().code == Errc::io_error);
    INFRA_CHECK(recorder->Snapshot().size() == 1);
}

void TestValidationAndConcurrentDispatch() {
    auto recorder = std::make_shared<RecordingTraceSink>();
    Tracer tracer({recorder});
    TraceContext invalid;
    INFRA_CHECK(!tracer.StartSpan("invalid", invalid));
    INFRA_CHECK(!tracer.StartSpan("", MakeContext()));

    constexpr int kThreads = 4;
    constexpr int kSpansPerThread = 50;
    std::atomic<int> failures{0};
    std::vector<std::jthread> workers;
    workers.reserve(kThreads);
    for (int thread = 0; thread < kThreads; ++thread) {
        workers.emplace_back([&tracer, &failures, thread] {
            for (int i = 0; i < kSpansPerThread; ++i) {
                auto context = MakeContext(static_cast<std::uint8_t>(i + 1));
                context.span_id.bytes[6] = static_cast<std::uint8_t>(thread);
                auto started = tracer.StartSpan("concurrent", context);
                if (!started || !started->End()) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    workers.clear();
    INFRA_CHECK(failures.load(std::memory_order_relaxed) == 0);
    INFRA_CHECK(recorder->Snapshot().size() ==
                static_cast<std::size_t>(kThreads * kSpansPerThread));
}
} // namespace

int main() {
    try {
        TestScopedSpanLifecycle();
        TestDestructorAndMoveEndExactlyOnce();
        TestSinkFailureDoesNotStopFanout();
        TestValidationAndConcurrentDispatch();
        std::cout << "infra_tracing_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_tracing_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
