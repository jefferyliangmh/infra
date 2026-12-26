#include "infra/observability/logger.hpp"
#include "infra/observability/metrics.hpp"
#include "test_support.hpp"
#include "open_failure_injection.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
class TemporaryFile final {
public:
    TemporaryFile() {
        static std::atomic<unsigned long long> sequence{0};
        const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
            ("infra-log-test-" + std::to_string(ticks) + "-" +
             std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)) + ".log");
    }
    ~TemporaryFile() {
        std::error_code ignored;
        std::filesystem::remove(path_, ignored);
    }
    const std::filesystem::path& Path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

class FailingSink final : public infra::observability::ILogSink {
public:
    infra::Status Write(
        infra::observability::LogLevel,
        std::string_view) override {
        return infra::Fail(infra::Errc::io_error, "injected sink failure");
    }
};

void TestLoggerLevelAndCallbackFanout() {
    using namespace infra::observability;
    std::atomic<int> info_count{0};
    std::atomic<int> warning_count{0};
    auto callback = std::make_shared<CallbackLogSink>(
        [&info_count, &warning_count](LogLevel level, std::string_view message) {
            if (message.empty()) throw std::runtime_error("empty log record");
            if (level == LogLevel::info) info_count.fetch_add(1, std::memory_order_relaxed);
            if (level == LogLevel::warning) warning_count.fetch_add(1, std::memory_order_relaxed);
        });
    Logger logger({callback}, LogLevel::warning);

    INFRA_CHECK(logger.Log(LogLevel::info, "filtered"));
    INFRA_CHECK(logger.Log(LogLevel::warning, "warning event"));
    INFRA_CHECK(info_count.load() == 0);
    INFRA_CHECK(warning_count.load() == 1);

    logger.SetMinimumLevel(LogLevel::info);
    INFRA_CHECK(logger.Log(LogLevel::info, "visible"));
    INFRA_CHECK(info_count.load() == 1);
    INFRA_CHECK(logger.Flush());
}

void TestLoggerConcurrentCallsAndExceptionContainment() {
    using namespace infra::observability;
    std::atomic<std::uint64_t> count{0};
    auto callback = std::make_shared<CallbackLogSink>(
        [&count](LogLevel, std::string_view) {
            count.fetch_add(1, std::memory_order_relaxed);
        });
    Logger logger({callback});
    constexpr int producer_count = 4;
    constexpr int messages_per_producer = 500;
    std::atomic<int> failures{0};
    std::vector<std::thread> producers;
    for (int i = 0; i < producer_count; ++i) {
        producers.emplace_back([&logger, &failures] {
            for (int j = 0; j < messages_per_producer; ++j) {
                if (!logger.Log(LogLevel::info, "concurrent")) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& producer : producers) producer.join();
    INFRA_CHECK(failures.load(std::memory_order_relaxed) == 0);
    INFRA_CHECK(count.load() == producer_count * messages_per_producer);

    auto throwing = std::make_shared<CallbackLogSink>(
        [](LogLevel, std::string_view) { throw std::runtime_error("callback error"); });
    Logger resilient({throwing, callback});
    const auto status = resilient.Log(LogLevel::error, "fanout");
    INFRA_CHECK(!status);
    INFRA_CHECK(status.error().code == infra::Errc::internal_error);
    // A failed sink does not prevent later sinks from receiving the record.
    INFRA_CHECK(count.load() == producer_count * messages_per_producer + 1);

    auto failing = std::make_shared<FailingSink>();
    Logger io_resilient({failing, callback});
    const auto before_io_failure = count.load(std::memory_order_relaxed);
    const auto io_status = io_resilient.Log(LogLevel::warning, "io failure fanout");
    INFRA_CHECK(!io_status);
    INFRA_CHECK(io_status.error().code == infra::Errc::io_error);
    INFRA_CHECK(count.load(std::memory_order_relaxed) == before_io_failure + 1);
}

void TestFileLogSink() {
    using namespace infra::observability;
    TemporaryFile temporary;
    auto opened = FileLogSink::Open(temporary.Path());
    INFRA_CHECK(opened.has_value());

    {
        Logger logger({*opened}, LogLevel::info);
        INFRA_CHECK(logger.Log(LogLevel::info, "hello"));
        INFRA_CHECK(logger.Log(LogLevel::warning, "careful"));

        constexpr int producer_count = 4;
        constexpr int records_per_producer = 64;
        std::atomic<int> failures{0};
        std::vector<std::thread> writers;
        for (int producer = 0; producer < producer_count; ++producer) {
            writers.emplace_back([&logger, &failures] {
                for (int index = 0; index < records_per_producer; ++index) {
                    if (!logger.Log(LogLevel::info, "parallel file record")) {
                        failures.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            });
        }
        for (auto& writer : writers) writer.join();
        INFRA_CHECK(failures.load(std::memory_order_relaxed) == 0);
        INFRA_CHECK(logger.Flush());
    } // Release Logger's shared sink owner before reading/removing the file.

    opened->reset();
    std::ifstream input(temporary.Path(), std::ios::binary);
    INFRA_CHECK(input.good());
    const std::string contents(
        (std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    INFRA_CHECK(contents.find("[infra][INFO] hello\n") != std::string::npos);
    INFRA_CHECK(contents.find("[infra][WARN] careful\n") != std::string::npos);
    INFRA_CHECK(static_cast<int>(std::count(contents.begin(), contents.end(), '\n')) ==
                2 + 4 * 64);
    INFRA_CHECK(!FileLogSink::Open(temporary.Path() / "missing" / "out.log"));
}

void TestFileLogSinkAllocationFailureDoesNotCreateOrModifyFiles() {
    using namespace infra::observability;
    TemporaryFile temporary;
    infra::io::detail::FailNextOpenAllocationForTesting(
        infra::io::detail::OpenAllocationPoint::file_log_sink);
    const auto failed_new=FileLogSink::Open(temporary.Path());
    INFRA_CHECK(!failed_new&&failed_new.error().code==infra::Errc::out_of_memory);
    INFRA_CHECK(!std::filesystem::exists(temporary.Path()));

    auto opened=FileLogSink::Open(temporary.Path());
    INFRA_CHECK(opened);
    INFRA_CHECK((*opened)->Write(LogLevel::info,"existing-data"));
    INFRA_CHECK((*opened)->Flush());
    opened->reset();
    std::ifstream before_file(temporary.Path(),std::ios::binary);
    const std::string before((std::istreambuf_iterator<char>(before_file)),std::istreambuf_iterator<char>());
    before_file.close();

    infra::io::detail::FailNextOpenAllocationForTesting(
        infra::io::detail::OpenAllocationPoint::file_log_sink);
    const auto failed_existing=FileLogSink::Open(temporary.Path());
    INFRA_CHECK(!failed_existing&&failed_existing.error().code==infra::Errc::out_of_memory);
    std::ifstream after_file(temporary.Path(),std::ios::binary);
    const std::string after((std::istreambuf_iterator<char>(after_file)),std::istreambuf_iterator<char>());
    INFRA_CHECK(after==before);
}

void TestCounterAndGauge() {
    using namespace infra::observability;
    Counter counter;
    Gauge gauge;

    constexpr int producer_count = 4;
    constexpr int iterations = 10000;
    std::vector<std::thread> producers;
    for (int i = 0; i < producer_count; ++i) {
        producers.emplace_back([&counter] {
            for (int j = 0; j < iterations; ++j) counter.Increment();
        });
    }
    for (auto& producer : producers) producer.join();
    INFRA_CHECK(counter.Value() == producer_count * iterations);

    counter.Reset();
    INFRA_CHECK(counter.Value() == 0);
    gauge.Set(10);
    gauge.Add(-3);
    INFRA_CHECK(gauge.Value() == 7);
}

void TestHistogramConcurrentObserve() {
    using namespace infra::observability;
    Histogram histogram({10, 100, 1000});
    constexpr int producer_count = 4;
    constexpr int samples_per_producer = 5000;
    std::vector<std::thread> producers;
    for (int producer = 0; producer < producer_count; ++producer) {
        producers.emplace_back([&histogram] {
            for (int index = 0; index < samples_per_producer; ++index) {
                histogram.Observe(42);
            }
        });
    }
    for (auto& producer : producers) producer.join();
    const auto snapshot = histogram.Snapshot();
    INFRA_CHECK(snapshot.count == producer_count * samples_per_producer);
    INFRA_CHECK(snapshot.sum == static_cast<std::uint64_t>(42) * producer_count * samples_per_producer);
    INFRA_CHECK(snapshot.bucket_counts == std::vector<std::uint64_t>({0, 20000, 0, 0}));
}

void TestHistogramBuckets() {
    using namespace infra::observability;
    Histogram histogram({10, 100, 1000});
    histogram.Observe(0);
    histogram.Observe(10);
    histogram.Observe(11);
    histogram.Observe(100);
    histogram.Observe(101);
    histogram.Observe(1000);
    histogram.Observe(1001);

    const auto snapshot = histogram.Snapshot();
    INFRA_CHECK(snapshot.count == 7);
    INFRA_CHECK(snapshot.sum == 2223);
    INFRA_CHECK(snapshot.upper_bounds == std::vector<std::uint64_t>({10, 100, 1000}));
    INFRA_CHECK(snapshot.bucket_counts == std::vector<std::uint64_t>({2, 2, 2, 1}));

    histogram.Reset();
    const auto empty = histogram.Snapshot();
    INFRA_CHECK(empty.count == 0);
    INFRA_CHECK(empty.sum == 0);
    INFRA_CHECK(empty.bucket_counts == std::vector<std::uint64_t>({0, 0, 0, 0}));
    INFRA_CHECK(!empty.UpperBoundAtQuantile(0.95).has_value());
}

void TestHistogramQuantileUpperBound() {
    using namespace infra::observability;
    Histogram histogram({10, 100, 1000});
    histogram.Observe(1);
    histogram.Observe(2);
    histogram.Observe(50);
    histogram.Observe(60);
    histogram.Observe(200);
    histogram.Observe(300);
    histogram.Observe(5000);
    const auto snapshot = histogram.Snapshot();
    const auto median = snapshot.UpperBoundAtQuantile(0.50);
    INFRA_CHECK(median && *median == 100);
    const auto sixth = snapshot.UpperBoundAtQuantile(0.80);
    INFRA_CHECK(sixth && *sixth == 1000);
    INFRA_CHECK(!snapshot.UpperBoundAtQuantile(1.0).has_value());
    INFRA_CHECK(!snapshot.UpperBoundAtQuantile(0.0).has_value());
    INFRA_CHECK(!snapshot.UpperBoundAtQuantile(1.1).has_value());

    Histogram low({10, 100});
    low.Observe(1);
    low.Observe(2);
    low.Observe(3);
    const auto high = low.Snapshot().UpperBoundAtQuantile(0.99);
    INFRA_CHECK(high && *high == 10);
}
} // namespace

int main() {
    try {
        TestLoggerLevelAndCallbackFanout();
        TestLoggerConcurrentCallsAndExceptionContainment();
        TestFileLogSink();
        TestFileLogSinkAllocationFailureDoesNotCreateOrModifyFiles();
        TestCounterAndGauge();
        TestHistogramBuckets();
        TestHistogramQuantileUpperBound();
        TestHistogramConcurrentObserve();
        std::cout << "infra_observability_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_observability_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
