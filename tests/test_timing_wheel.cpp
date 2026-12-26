#include "infra/time/timing_wheel.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {
struct ManualClock {
    using duration = std::chrono::nanoseconds;
    using rep = duration::rep;
    using period = duration::period;
    using time_point = std::chrono::time_point<ManualClock, duration>;
    static constexpr bool is_steady = true;
    static time_point now() noexcept { return time_point{}; }
};

using Wheel = infra::time::TimingWheel<ManualClock>;

Wheel::TimePoint At(std::uint64_t tick) {
    return Wheel::TimePoint{std::chrono::microseconds(tick)};
}

Wheel::Options WheelOptions() {
    Wheel::Options options;
    options.tick = std::chrono::microseconds(1);
    return options;
}

void Require(infra::Status status) {
    if (!status) throw std::runtime_error(status.error().ToString());
}

void TestRejectsFineTickAndEmptyCallback() {
    bool rejected = false;
    try {
        Wheel::Options options;
        options.tick = std::chrono::nanoseconds(500);
        Wheel wheel(std::move(options), At(0));
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    INFRA_CHECK(rejected);

    Wheel wheel(WheelOptions(), At(0));
    auto timer = wheel.CreateTimer();
    auto negative = timer.ArmAfter(std::chrono::microseconds(-1), [] {});
    INFRA_CHECK(!negative && negative.error().code == infra::Errc::invalid_argument);
    auto empty = timer.ArmAfter(std::chrono::microseconds(1), {});
    INFRA_CHECK(!empty && empty.error().code == infra::Errc::invalid_argument);
    INFRA_CHECK(!timer.Armed());
    INFRA_CHECK(wheel.Size() == 0);
}

void TestOrderCancelRescheduleAndDeadline() {
    Wheel wheel(WheelOptions(), At(0));
    std::vector<int> fired;
    std::vector<Wheel::Timer> timers;
    timers.reserve(5);
    for (int id = 0; id < 5; ++id) {
        timers.push_back(wheel.CreateTimer());
        Require(timers.back().ArmAt(At(10), [&, id] { fired.push_back(id); }));
    }
    INFRA_CHECK(wheel.Size() == 5);
    INFRA_CHECK(wheel.NextDeadline() == At(10));
    timers[2].Cancel();
    INFRA_CHECK(!timers[2].Armed());
    INFRA_CHECK(wheel.Size() == 4);
    Require(timers[4].ArmAt(At(12), [&] { fired.push_back(40); }));
    wheel.AdvanceTo(At(10));
    INFRA_CHECK((fired == std::vector<int>{0, 1, 3}));
    INFRA_CHECK(wheel.Size() == 1);
    wheel.AdvanceTo(At(12));
    INFRA_CHECK((fired == std::vector<int>{0, 1, 3, 40}));
    INFRA_CHECK(wheel.Size() == 0);
    INFRA_CHECK(!wheel.NextDeadline().has_value());
}

void TestCascadeBoundariesAndFarJump() {
    Wheel wheel(WheelOptions(), At(0));
    const std::uint64_t deadlines[] = {
        1, 255, 256, 257, 300, 1000, 65535, 65536, 65537, 16777216, 16777217};
    std::vector<std::uint64_t> fired;
    std::vector<Wheel::Timer> timers;
    timers.reserve(std::size(deadlines));
    for (const auto deadline : deadlines) {
        timers.push_back(wheel.CreateTimer());
        Require(timers.back().ArmAt(At(deadline), [&, deadline] { fired.push_back(deadline); }));
    }
    const auto begin = std::chrono::steady_clock::now();
    wheel.AdvanceTo(At(16777217));
    const auto elapsed = std::chrono::steady_clock::now() - begin;
    INFRA_CHECK(elapsed < std::chrono::seconds(30));
    INFRA_CHECK(fired.size() == std::size(deadlines));
    INFRA_CHECK(std::is_sorted(fired.begin(), fired.end()));
    for (std::size_t i = 0; i < fired.size(); ++i) INFRA_CHECK(fired[i] == deadlines[i]);
    INFRA_CHECK(wheel.Size() == 0);
}

void TestOverflowHorizonAndEmptyJump() {
    Wheel wheel(WheelOptions(), At(0));
    constexpr std::uint64_t kHorizon = std::uint64_t{1} << 32;
    std::vector<std::uint64_t> fired;
    auto near = wheel.CreateTimer();
    auto far = wheel.CreateTimer();
    auto overflow = wheel.CreateTimer();
    Require(near.ArmAt(At(3), [&] { fired.push_back(3); }));
    Require(far.ArmAt(At(std::uint64_t{1} << 31), [&] { fired.push_back(std::uint64_t{1} << 31); }));
    Require(overflow.ArmAt(At(kHorizon + 100), [&] { fired.push_back(kHorizon + 100); }));

    const auto begin = std::chrono::steady_clock::now();
    wheel.AdvanceTo(At((std::uint64_t{1} << 31)));
    INFRA_CHECK(std::chrono::steady_clock::now() - begin < std::chrono::seconds(30));
    INFRA_CHECK((fired == std::vector<std::uint64_t>{3, std::uint64_t{1} << 31}));
    INFRA_CHECK(overflow.Armed());
    wheel.AdvanceTo(At(kHorizon - 1));
    INFRA_CHECK(fired.size() == 2);
    INFRA_CHECK(overflow.Armed());
    wheel.AdvanceTo(At(kHorizon + 100));
    INFRA_CHECK((fired == std::vector<std::uint64_t>{3, std::uint64_t{1} << 31, kHorizon + 100}));
}

void TestStepMatchesJump() {
    constexpr int kTimers = 800;
    constexpr std::uint64_t kLimit = 4000;
    std::vector<std::uint64_t> deadlines;
    deadlines.reserve(kTimers);
    std::uint64_t state = 0x123456789abcdefu;
    for (int i = 0; i < kTimers; ++i) {
        state = state * 6364136223846793005ull + 1;
        deadlines.push_back(state % kLimit);
    }
    deadlines.insert(deadlines.end(), {0, 1, 255, 256, 257, 511, 512, 1024, 3999});

    auto expected = deadlines;
    std::sort(expected.begin(), expected.end());

    auto collect = [&](bool step) {
        Wheel wheel(WheelOptions(), At(0));
        std::vector<Wheel::Timer> timers;
        std::vector<std::uint64_t> fired;
        timers.reserve(deadlines.size());
        for (std::size_t i = 0; i < deadlines.size(); ++i) {
            timers.push_back(wheel.CreateTimer());
            const auto deadline = deadlines[i];
            Require(timers.back().ArmAt(At(deadline), [&, deadline] { fired.push_back(deadline); }));
        }
        if (step) {
            for (std::uint64_t tick = 0; tick <= kLimit; ++tick) wheel.AdvanceTo(At(tick));
        } else {
            wheel.AdvanceTo(At(kLimit));
        }
        return fired;
    };

    const auto stepped = collect(true);
    const auto jumped = collect(false);
    INFRA_CHECK(stepped == expected);
    INFRA_CHECK(jumped == expected);
}

void TestCallbackRearmExceptionAndNestedAdvance() {
    std::vector<int> fired;
    int failures = 0;
    Wheel::Options options;
    options.tick = std::chrono::microseconds(1);
    options.error_handler = [&](std::exception_ptr) { ++failures; };
    Wheel watched(std::move(options), At(0));

    auto zero = watched.CreateTimer();
    auto later = watched.CreateTimer();
    auto boom = watched.CreateTimer();
    auto nested = watched.CreateTimer();
    Require(zero.ArmAt(At(5), [&] {
        fired.push_back(5);
        Require(zero.ArmAfter(std::chrono::microseconds(0), [&] { fired.push_back(50); }));
    }));
    Require(boom.ArmAt(At(5), [&] {
        fired.push_back(51);
        throw std::runtime_error("timer failed");
    }));
    Require(later.ArmAt(At(6), [&] { fired.push_back(6); }));
    Require(nested.ArmAt(At(7), [&] {
        fired.push_back(7);
        watched.AdvanceTo(At(9));
    }));
    auto after = watched.CreateTimer();
    Require(after.ArmAt(At(9), [&] { fired.push_back(9); }));

    watched.AdvanceTo(At(7));
    INFRA_CHECK((fired == std::vector<int>{5, 51, 50, 6, 7, 9}));
    INFRA_CHECK(watched.FailureCount() == 1);
    INFRA_CHECK(failures == 1);
    INFRA_CHECK(watched.LogicalNow() >= At(9));
}

void TestMoveHandleAndClosedWheel() {
    auto wheel = std::make_unique<Wheel>(WheelOptions(), At(0));
    auto timer = wheel->CreateTimer();
    auto moved = std::move(timer);
    std::vector<int> fired;
    Require(moved.ArmAt(At(4), [&] { fired.push_back(4); }));
    INFRA_CHECK(!timer.Armed());
    INFRA_CHECK(moved.Armed());
    auto replacement = wheel->CreateTimer();
    timer = std::move(replacement);
    INFRA_CHECK(!timer.Armed());
    wheel->AdvanceTo(At(4));
    INFRA_CHECK((fired == std::vector<int>{4}));

    auto survivor = wheel->CreateTimer();
    Require(survivor.ArmAt(At(8), [] {}));
    wheel.reset();
    INFRA_CHECK(!survivor.Armed());
    auto closed = survivor.ArmAt(At(9), [] {});
    INFRA_CHECK(!closed && closed.error().code == infra::Errc::closed);
    survivor.Cancel();
}

void TestMoveOnlyCallbackAndSameTickFifoAfterCascade() {
    Wheel wheel(WheelOptions(), At(0));
    auto token = std::make_unique<int>(7);
    auto timer = wheel.CreateTimer();
    int seen = 0;
    Require(timer.ArmAt(At(256), [&, holder = std::move(token)] { seen = *holder; }));
    std::vector<int> order;
    std::vector<Wheel::Timer> same;
    for (int id = 0; id < 4; ++id) {
        same.push_back(wheel.CreateTimer());
        Require(same.back().ArmAt(At(256), [&, id] { order.push_back(id); }));
    }
    wheel.AdvanceTo(At(256));
    INFRA_CHECK(seen == 7);
    INFRA_CHECK((order == std::vector<int>{0, 1, 2, 3}));
}

void TestManyTimersAgainstSortedOracle() {
    constexpr int kTimers = 20000;
    Wheel wheel(WheelOptions(), At(0));
    std::vector<std::uint64_t> deadlines(static_cast<std::size_t>(kTimers));
    std::uint64_t state = 42;
    for (int i = 0; i < kTimers; ++i) {
        state = state * 6364136223846793005ull + 1;
        deadlines[static_cast<std::size_t>(i)] = state % 100000u;
    }
    std::vector<Wheel::Timer> timers;
    timers.reserve(deadlines.size());
    std::vector<std::uint64_t> fired;
    fired.reserve(deadlines.size());
    for (auto deadline : deadlines) {
        timers.push_back(wheel.CreateTimer());
        Require(timers.back().ArmAt(At(deadline), [&, deadline] { fired.push_back(deadline); }));
    }
    for (std::size_t i = 0; i < deadlines.size(); i += 3) timers[i].Cancel();
    std::vector<std::uint64_t> expected;
    for (std::size_t i = 0; i < deadlines.size(); ++i) {
        if (i % 3 == 0) continue;
        expected.push_back(deadlines[i]);
    }
    std::sort(expected.begin(), expected.end());
    wheel.AdvanceTo(At(100000));
    INFRA_CHECK(fired == expected);
    INFRA_CHECK(wheel.Size() == 0);
}
} // namespace

int main() {
    try {
        TestRejectsFineTickAndEmptyCallback();
        TestOrderCancelRescheduleAndDeadline();
        TestCascadeBoundariesAndFarJump();
        TestOverflowHorizonAndEmptyJump();
        TestStepMatchesJump();
        TestCallbackRearmExceptionAndNestedAdvance();
        TestMoveHandleAndClosedWheel();
        TestMoveOnlyCallbackAndSameTickFifoAfterCascade();
        TestManyTimersAgainstSortedOracle();
        std::cout << "infra_timing_wheel_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_timing_wheel_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
