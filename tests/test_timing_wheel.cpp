#include "infra/time/timing_wheel.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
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
    INFRA_CHECK(!timer.Armed()); // NOLINT(bugprone-use-after-move)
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

void TestExceptionIsolationAcrossSameTick() {
    int handler_calls = 0;
    auto options = WheelOptions();
    options.error_handler = [&](std::exception_ptr) {
        ++handler_calls;
        throw std::runtime_error("handler");
    };
    Wheel wheel(std::move(options), At(0));
    std::vector<Wheel::Timer> timers;
    std::vector<int> fired;
    for (int id = 0; id < 50; ++id) {
        timers.push_back(wheel.CreateTimer());
        Require(timers.back().ArmAt(At(2), [&, id] {
            if (id == 7) throw std::runtime_error("timer");
            fired.push_back(id);
        }));
    }
    wheel.AdvanceTo(At(2));
    INFRA_CHECK(fired.size() == 49);
    INFRA_CHECK(fired.front() == 0);
    INFRA_CHECK(fired.back() == 49);
    INFRA_CHECK(std::find(fired.begin(), fired.end(), 7) == fired.end());
    INFRA_CHECK(wheel.FailureCount() == 1);
    INFRA_CHECK(handler_calls == 1);
    INFRA_CHECK(wheel.Size() == 0);
}

void TestCancelNeighborFromSameTickCallback() {
    Wheel wheel(WheelOptions(), At(0));
    std::vector<Wheel::Timer> timers;
    std::vector<int> fired;
    for (int id = 0; id < 5; ++id) timers.push_back(wheel.CreateTimer());
    for (int id = 0; id < 5; ++id) {
        Require(timers[static_cast<std::size_t>(id)].ArmAt(At(3), [&, id] {
            fired.push_back(id);
            if (id == 1) timers[3].Cancel();
        }));
    }
    wheel.AdvanceTo(At(3));
    INFRA_CHECK((fired == std::vector<int>{0, 1, 2, 4}));
    INFRA_CHECK(wheel.Size() == 0);
}

void ArmZeroDelayChain(const std::shared_ptr<Wheel::Timer>& timer, int* remaining, int* fires) {
    Require(timer->ArmAfter(std::chrono::microseconds(0), [timer, remaining, fires] {
        ++*fires;
        if (--*remaining <= 0) return;
        ArmZeroDelayChain(timer, remaining, fires);
    }));
}

void TestShortRearmChainRunsBeforeLaterTimer() {
    Wheel wheel(WheelOptions(), At(0));
    auto chain = std::make_shared<Wheel::Timer>(wheel.CreateTimer());
    auto later = wheel.CreateTimer();
    int remaining = 200;
    int fires = 0;
    bool later_fired = false;
    ArmZeroDelayChain(chain, &remaining, &fires);
    Require(later.ArmAt(At(1), [&] { later_fired = true; }));
    wheel.AdvanceTo(At(1));
    INFRA_CHECK(fires == 200);
    INFRA_CHECK(later_fired);
    INFRA_CHECK(wheel.Size() == 0);
    INFRA_CHECK(wheel.LogicalNow() >= At(1));
}

void TestLongRearmChainResumesWithoutSkipping() {
    Wheel wheel(WheelOptions(), At(0));
    auto chain = std::make_shared<Wheel::Timer>(wheel.CreateTimer());
    auto later = wheel.CreateTimer();
    int remaining = 2000;
    int fires = 0;
    int later_fires = 0;
    ArmZeroDelayChain(chain, &remaining, &fires);
    Require(later.ArmAt(At(1), [&] { ++later_fires; }));

    wheel.AdvanceTo(At(1));
    INFRA_CHECK(fires == 1024);
    INFRA_CHECK(later_fires == 0);
    INFRA_CHECK(later.Armed());
    INFRA_CHECK(wheel.LogicalNow() < At(1));

    // 同一个甚至更早的时间也必须把链跑完，并补上第一次已经请求过的目标。
    wheel.AdvanceTo(At(0));
    INFRA_CHECK(fires == 2000);
    INFRA_CHECK(later_fires == 1);
    INFRA_CHECK(wheel.Size() == 0);
    INFRA_CHECK(wheel.LogicalNow() >= At(1));
}

void TestEveryTickMatchesOneShot() {
    constexpr std::uint64_t kLast = 2000;
    std::vector<std::uint64_t> stepped;
    std::vector<std::uint64_t> jumped;
    {
        Wheel wheel(WheelOptions(), At(0));
        std::vector<Wheel::Timer> timers;
        timers.reserve(static_cast<std::size_t>(kLast) + 1);
        for (std::uint64_t tick = 0; tick <= kLast; ++tick) {
            timers.push_back(wheel.CreateTimer());
            Require(timers.back().ArmAt(At(tick), [&, tick] { stepped.push_back(tick); }));
        }
        for (std::uint64_t tick = 0; tick <= kLast; ++tick) wheel.AdvanceTo(At(tick));
    }
    {
        Wheel wheel(WheelOptions(), At(0));
        std::vector<Wheel::Timer> timers;
        timers.reserve(static_cast<std::size_t>(kLast) + 1);
        for (std::uint64_t tick = 0; tick <= kLast; ++tick) {
            timers.push_back(wheel.CreateTimer());
            Require(timers.back().ArmAt(At(tick), [&, tick] { jumped.push_back(tick); }));
        }
        wheel.AdvanceTo(At(kLast));
    }
    INFRA_CHECK(stepped.size() == static_cast<std::size_t>(kLast) + 1);
    INFRA_CHECK(stepped == jumped);
}

void TestSeededArmCancelOracle() {
    Wheel wheel(WheelOptions(), At(0));
    std::mt19937 rng(123456u);
    std::uniform_int_distribution<int> deadline_dist(0, 2000);
    std::uniform_int_distribution<int> action_dist(0, 9);
    struct Item {
        std::uint64_t deadline;
        std::uint64_t order;
        int id;
        bool live;
    };
    std::vector<Item> items;
    std::vector<Wheel::Timer> timers;
    std::vector<int> fired;
    int next_id = 0;
    for (int step = 0; step < 3000; ++step) {
        const bool arm = timers.empty() || action_dist(rng) < 7;
        if (arm) {
            const auto deadline = static_cast<std::uint64_t>(deadline_dist(rng));
            const int id = next_id++;
            timers.push_back(wheel.CreateTimer());
            items.push_back(Item{deadline, static_cast<std::uint64_t>(id), id, true});
            Require(timers.back().ArmAt(At(deadline), [&, id] { fired.push_back(id); }));
        } else {
            std::uniform_int_distribution<std::size_t> pick(0, timers.size() - 1);
            const auto index = pick(rng);
            timers[index].Cancel();
            items[index].live = false;
        }
    }
    std::vector<Item> expected;
    for (const auto& item : items) {
        if (item.live) expected.push_back(item);
    }
    std::stable_sort(expected.begin(), expected.end(), [](const Item& left, const Item& right) {
        if (left.deadline != right.deadline) return left.deadline < right.deadline;
        return left.order < right.order;
    });
    wheel.AdvanceTo(At(2000));
    INFRA_CHECK(fired.size() == expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) INFRA_CHECK(fired[i] == expected[i].id);
    INFRA_CHECK(wheel.Size() == 0);
}

std::size_t ResidentKb() {
#if defined(__linux__)
    std::ifstream input("/proc/self/status");
    std::string key;
    while (input >> key) {
        if (key == "VmRSS:") {
            std::size_t kb = 0;
            input >> kb;
            return kb;
        }
        input.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
    }
#else
    (void)0;
#endif
    return 0;
}

void OnHook(void* arg) {
    ++*static_cast<std::size_t*>(arg);
}

void OnHookThrow(void* arg) {
    ++*static_cast<std::size_t*>(arg);
    throw std::runtime_error("hook");
}

void TestFunctionPointerHook() {
    Wheel wheel(WheelOptions(), At(0));
    auto timer = wheel.CreateTimer();
    INFRA_CHECK(!timer.ArmAt(At(1), static_cast<void (*)(void*)>(nullptr), nullptr));
    std::size_t hits = 0;
    Require(timer.ArmAt(At(2), &OnHook, &hits));
    INFRA_CHECK(timer.Armed());
    timer.Cancel();
    wheel.AdvanceTo(At(2));
    INFRA_CHECK(hits == 0);
    Require(timer.ArmAt(At(3), &OnHookThrow, &hits));
    auto neighbor = wheel.CreateTimer();
    std::size_t neighbor_hits = 0;
    Require(neighbor.ArmAt(At(3), &OnHook, &neighbor_hits));
    wheel.AdvanceTo(At(3));
    INFRA_CHECK(hits == 1);
    INFRA_CHECK(neighbor_hits == 1);
    INFRA_CHECK(wheel.FailureCount() == 1);
    std::size_t callbacks = 0;
    Require(timer.ArmAt(At(4), [&] { ++callbacks; }));
    wheel.AdvanceTo(At(4));
    INFRA_CHECK(callbacks == 1);
    INFRA_CHECK(hits == 1);
}

// 同一批定时器反复打满再到期。第二轮之后节点来自空闲链，常驻内存不应跟着轮次涨。
void TestFullLoadReusesNodes() {
    constexpr int kCount = 100000;
    Wheel wheel(WheelOptions(), At(0));
    std::vector<Wheel::Timer> timers;
    timers.reserve(static_cast<std::size_t>(kCount));
    for (int i = 0; i < kCount; ++i) timers.push_back(wheel.CreateTimer());
    std::size_t hits = 0;
    std::size_t baseline = 0;
    for (int round = 0; round < 3; ++round) {
        hits = 0;
        for (int i = 0; i < kCount; ++i) {
            Require(timers[static_cast<std::size_t>(i)].ArmAt(
                At(static_cast<std::uint64_t>(i % 4096)), &OnHook, &hits));
        }
        INFRA_CHECK(wheel.Size() == static_cast<std::size_t>(kCount));
        const auto begin = std::chrono::steady_clock::now();
        wheel.AdvanceTo(At(4096));
        const auto elapsed = std::chrono::steady_clock::now() - begin;
        INFRA_CHECK(elapsed < std::chrono::seconds(15));
        INFRA_CHECK(hits == static_cast<std::size_t>(kCount));
        INFRA_CHECK(wheel.Size() == 0);
        const auto rss = ResidentKb();
        if (round == 0) baseline = rss;
        else if (baseline > 0 && rss > baseline) {
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
            INFRA_CHECK(rss - baseline < 16384);
#endif
        }
        std::cout << "wheel_full_load," << kCount << ',' << round << ',' << rss << '\n';
    }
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
        TestExceptionIsolationAcrossSameTick();
        TestCancelNeighborFromSameTickCallback();
        TestShortRearmChainRunsBeforeLaterTimer();
        TestLongRearmChainResumesWithoutSkipping();
        TestEveryTickMatchesOneShot();
        TestSeededArmCancelOracle();
        TestFunctionPointerHook();
        TestFullLoadReusesNodes();
        std::cout << "infra_timing_wheel_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_timing_wheel_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
