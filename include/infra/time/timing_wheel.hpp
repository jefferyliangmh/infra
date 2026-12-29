#pragma once

// ============================================================================
// 文件: include/infra/time/timing_wheel.hpp
// 模块: 时间组件：分层时间轮
// 职责: 在单一线程内以近似 O(1) 登记、取消和批量到期大量定时器。
// 设计要点:
//   - 四层、每层 256 槽，对应 Varghese/Lauck 分层时间轮，也是 Linux 4.8+ timer wheel
//     与 folly HHWheelTimer 的结构。槽位由绝对 tick 决定，而不是每个定时器一把堆。
//   - 推进时用每层占用位图跳到下一只需要到期或下沉的槽，不逐 tick 空转。
//   - 超过 2^32 个 tick 的截止时间进入有序溢出表，临近视界时再落入轮内。
//   - 分辨率默认 100 微秒，最小 1 微秒。到期粒度是一个 tick，不承诺硬实时。
//   - 桶和到期链表的哨兵只有前后指针，不内嵌回调对象。
//   - 直接登记函数指针和上下文时，节点里不再为这次回调做类型擦除分配。
// 线程安全与生命周期: 时间轮及其 Timer 都是线程限定的。回调在 AdvanceTo 调用线程执行，
//   可以登记或取消定时器，但不得销毁时间轮，也不得并发调用同一个轮。
//   分配失败不丢定时器，也不把推进状态卡住：溢出表插入失败时改到当前 tick；
//   快照分配失败时结构不变，AdvanceTo 把异常传出之后仍然可以再推进。
//   Timer 可以比时间轮活得更久；轮销毁后操作返回 closed，不再触碰已释放的节点。
// ============================================================================

#include "infra/core/error.hpp"
#include "infra/observability/metrics.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace infra::time {

template <class Clock = std::chrono::steady_clock>
class TimingWheel final {
    struct State;

public:
    using TimePoint = typename Clock::time_point;
    using Duration = typename Clock::duration;
    using Callback = std::move_only_function<void()>;

    struct Options final {
        // 一个 tick 的逻辑长度。短于 1 微秒会被拒绝：空轮跳跃已经避免逐 tick 扫描，
        // 但过细的粒度仍会放大赶钟和级联次数。
        Duration tick{std::chrono::microseconds(100)};
        std::function<void(std::exception_ptr)> error_handler;
        // 生产环境保持为空。非空时，在可能抛 bad_alloc 的分配之前调用，用来注入分配失败。
        // 抛出的异常按分配失败处理，不得在这里做别的控制流。
        void (*on_allocate)() = nullptr;
    };

    explicit TimingWheel(Options options = {}, TimePoint start = Clock::now());

    TimingWheel(const TimingWheel&) = delete;
    TimingWheel& operator=(const TimingWheel&) = delete;
    TimingWheel(TimingWheel&&) = delete;
    TimingWheel& operator=(TimingWheel&&) = delete;
    ~TimingWheel();

    class Timer final {
    public:
        Timer() = default;
        Timer(const Timer&) = delete;
        Timer& operator=(const Timer&) = delete;
        Timer(Timer&& other) noexcept;
        Timer& operator=(Timer&& other) noexcept;
        ~Timer();

        // 相对时间轮逻辑时钟登记。delay == 0 会在下一次 AdvanceTo 到期，
        // 即使这次调用没有把逻辑时间向前推进。负数 delay 返回 invalid_argument。
        // 失败时回调被丢弃且不会运行。
        [[nodiscard]] Status ArmAfter(Duration delay, Callback callback);

        [[nodiscard]] Status ArmAt(TimePoint when, Callback callback);

        // 把 hook(arg) 直接记在节点上，登记路径不为回调分配堆内存。
        // hook 为空返回 invalid_argument。语义和回调版相同，包括取消和改期。
        [[nodiscard]] Status ArmAfter(Duration delay, void (*hook)(void*), void* arg);
        [[nodiscard]] Status ArmAt(TimePoint when, void (*hook)(void*), void* arg);

        void Cancel() noexcept;

        [[nodiscard]] bool Armed() const noexcept;

    private:
        friend class TimingWheel;
        enum class Where : std::uint8_t { none, bucket, due, overflow };

        struct Anchor {
            Anchor* next{nullptr};
            Anchor* prev{nullptr};
        };

        struct Node final : Anchor {
            Callback callback;
            void (*hook)(void*){nullptr};
            void* hook_arg{nullptr};
            std::uint64_t deadline_tick{0};
            std::uint64_t order{0};
            std::uint64_t wave{0};
            int level{0};
            int slot{0};
            Where where{Where::none};
        };

        Timer(std::shared_ptr<State> state, Node* node) noexcept;

        void Reset() noexcept;

        std::shared_ptr<State> state_;
        Node* node_{nullptr};
    };

    [[nodiscard]] Timer CreateTimer();

    // 把逻辑时间推进到 now。到期回调在这次调用里按 (deadline, 登记顺序) 同步执行。
    // 回调里可以再次 Arm/Cancel，也可以嵌套调用 AdvanceTo；嵌套请求会在当前回调批次之后继续推进。
    // 同一 tick 的零延迟再登记最多链式触发 1024 轮。达到上限后停在当前 tick，剩余到期项留给后续
    // AdvanceTo，已经请求过的目标会被记住。之后哪怕传入同一个或更早的时间，也会先跑完剩余到期项，
    // 再补走到该目标，不会提前触发更晚的定时器。溢出表分配失败时改在当前 tick 到期，不丢弃定时器。
    // 快照分配失败时本轮结构不变，异常传出，但时间轮仍可继续 AdvanceTo。
    void AdvanceTo(TimePoint now);

    [[nodiscard]] std::optional<TimePoint> NextDeadline() const;

    [[nodiscard]] std::size_t Size() const noexcept;

    [[nodiscard]] std::uint64_t FailureCount() const noexcept;

    [[nodiscard]] TimePoint LogicalNow() const;

private:
    using Node = typename Timer::Node;
    using Anchor = typename Timer::Anchor;
    using Where = typename Timer::Where;

    struct Bits final {
        std::array<std::uint64_t, 4> word{};

        void Set(unsigned slot) noexcept {
            word[slot >> 6] |= std::uint64_t{1} << (slot & 63);
        }
        void Clear(unsigned slot) noexcept {
            word[slot >> 6] &= ~(std::uint64_t{1} << (slot & 63));
        }
        [[nodiscard]] bool Test(unsigned slot) const noexcept {
            return ((word[slot >> 6] >> (slot & 63)) & 1ull) != 0;
        }
        [[nodiscard]] bool Any() const noexcept {
            return (word[0] | word[1] | word[2] | word[3]) != 0;
        }
        [[nodiscard]] int Next(unsigned start) const noexcept {
            if (start >= 256) return 256;
            const unsigned first = start >> 6;
            const unsigned offset = start & 63;
            const std::uint64_t head = word[first] >> offset;
            if (head != 0)
                return static_cast<int>(start + static_cast<unsigned>(std::countr_zero(head)));
            for (unsigned index = first + 1; index < 4; ++index) {
                if (word[index] != 0) {
                    return static_cast<int>((index << 6) +
                                            static_cast<unsigned>(std::countr_zero(word[index])));
                }
            }
            return 256;
        }
    };

    struct Bucket final {
        Anchor head;
        std::uint64_t earliest{0};
        std::uint32_t count{0};
        Bucket() {
            head.next = &head;
            head.prev = &head;
        }
    };

    struct State final {
        static constexpr int kBits = 8;
        static constexpr int kSize = 1 << kBits;
        static constexpr int kMask = kSize - 1;
        static constexpr int kLevels = 4;
        static constexpr std::uint64_t kHorizon = std::uint64_t{1} << (kBits * kLevels);
        static constexpr int kMaxDueRounds = 1024;
        static constexpr std::uint64_t kMaxSteps = 1000000;

        explicit State(Options options, TimePoint start)
            : tick(options.tick),
              origin(start),
              logical_now(start),
              error_handler(std::move(options.error_handler)),
              on_allocate(options.on_allocate) {
            due_head.next = &due_head;
            due_head.prev = &due_head;
            const auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(tick);
            if (nanos < std::chrono::microseconds(1)) {
                throw std::invalid_argument("timing wheel tick must be at least 1us");
            }
            tick_nanos = static_cast<std::uint64_t>(nanos.count());
        }

        Duration tick;
        std::uint64_t tick_nanos{0};
        TimePoint origin;
        TimePoint logical_now;
        std::function<void(std::exception_ptr)> error_handler;
        void (*on_allocate)() = nullptr;
        std::array<std::array<Bucket, kSize>, kLevels> levels{};
        std::array<Bits, kLevels> bits{};
        Anchor due_head;
        std::vector<Node*> overflow;
        std::deque<Node> nodes;
        Node* free_head{nullptr};
        std::uint64_t last_tick{0};
        std::uint64_t next_order{1};
        observability::Counter failures;
        std::size_t size{0};
        bool dead{false};
        bool in_advance{false};
        std::uint64_t pending_target{0};
        bool have_pending_target{false};
        std::uint64_t paused_target{0};
        bool have_paused{false};
        std::uint64_t due_wave{1};

        void OnAllocate() const {
            if (on_allocate != nullptr) on_allocate();
        }

        [[nodiscard]] Node* AcquireNode() {
            Node* node = free_head;
            if (node != nullptr) {
                free_head = static_cast<Node*>(node->next);
            } else {
                OnAllocate();
                nodes.emplace_back();
                node = &nodes.back();
            }
            node->callback = nullptr;
            node->hook = nullptr;
            node->hook_arg = nullptr;
            node->next = nullptr;
            node->prev = nullptr;
            node->deadline_tick = 0;
            node->order = 0;
            node->level = 0;
            node->slot = 0;
            node->where = Where::none;
            node->wave = 0;
            return node;
        }

        void Recycle(Node* node) noexcept {
            node->callback = nullptr;
            node->hook = nullptr;
            node->hook_arg = nullptr;
            node->where = Where::none;
            node->prev = nullptr;
            node->deadline_tick = 0;
            node->order = 0;
            node->wave = 0;
            node->next = free_head;
            free_head = node;
        }

        [[nodiscard]] std::uint64_t TickOf(TimePoint when) const noexcept {
            if (when <= origin) return 0;
            const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(when - origin);
            if (elapsed.count() <= 0) return 0;
            return static_cast<std::uint64_t>(elapsed.count()) / tick_nanos;
        }

        [[nodiscard]] TimePoint TimeOf(std::uint64_t tick_index) const {
            if (tick_nanos == 0 || tick_index == 0) return origin;
            const std::uint64_t limit = static_cast<std::uint64_t>(
                std::numeric_limits<std::int64_t>::max());
            const std::uint64_t nanos = tick_index > limit / tick_nanos
                                            ? limit
                                            : tick_index * tick_nanos;
            return origin + std::chrono::nanoseconds(static_cast<std::int64_t>(nanos));
        }

        void NoteLinked(Bucket& bucket, unsigned slot, int level, Node* node) noexcept {
            if (bucket.count == 0 || node->deadline_tick < bucket.earliest)
                bucket.earliest = node->deadline_tick;
            ++bucket.count;
            bits[static_cast<std::size_t>(level)].Set(slot);
        }

        void NoteUnlinked(Bucket& bucket, unsigned slot, int level,
                          std::uint64_t deadline) noexcept {
            if (bucket.count == 0) return;
            --bucket.count;
            if (bucket.count == 0 || bucket.head.next == &bucket.head) {
                bucket.count = 0;
                bucket.earliest = 0;
                bits[static_cast<std::size_t>(level)].Clear(slot);
                return;
            }
            if (deadline != bucket.earliest) return;
            std::uint64_t earliest = std::numeric_limits<std::uint64_t>::max();
            for (Anchor* cursor = bucket.head.next; cursor != &bucket.head; cursor = cursor->next)
                earliest = std::min(earliest, static_cast<Node*>(cursor)->deadline_tick);
            bucket.earliest = earliest;
        }

        void Detach(Node* node) noexcept {
            node->prev->next = node->next;
            node->next->prev = node->prev;
            node->next = nullptr;
            node->prev = nullptr;
        }

        void Unlink(Node* node) noexcept {
            if (node->where == Where::bucket) {
                const int level = node->level;
                const auto slot = static_cast<unsigned>(node->slot);
                const auto deadline = node->deadline_tick;
                Detach(node);
                NoteUnlinked(levels[static_cast<std::size_t>(level)][slot], slot, level, deadline);
            } else if (node->where == Where::due) {
                Detach(node);
            } else if (node->where == Where::overflow) {
                const auto found = std::find(overflow.begin(), overflow.end(), node);
                if (found != overflow.end()) overflow.erase(found);
            }
            node->where = Where::none;
        }

        void PushDue(Node* node) noexcept {
            Anchor* head = &due_head;
            Anchor* tail = head->prev;
            node->next = head;
            node->prev = tail;
            tail->next = node;
            head->prev = node;
            node->where = Where::due;
            node->level = -1;
            node->wave = due_wave;
        }

        // Link 只有溢出表插入可能抛 bad_alloc。失败时改记到当前 tick，保证定时器不会从结构里消失。
        void Schedule(Node* node) noexcept {
            try {
                Link(node);
            } catch (...) {
                if (node->where != Where::none) Unlink(node);
                if (node->where == Where::none) PushDue(node);
                failures.Increment();
                if (!error_handler) return;
                try {
                    error_handler(std::current_exception());
                } catch (...) {
                }
            }
        }

        void Link(Node* node) {
            const std::uint64_t deadline = node->deadline_tick;
            const std::uint64_t delay = deadline > last_tick ? deadline - last_tick : 0;
            if (delay == 0) {
                PushDue(node);
                return;
            }
            if (delay >= kHorizon) {
                const auto at = std::lower_bound(
                    overflow.begin(), overflow.end(), node,
                    [](const Node* left, const Node* right) {
                        if (left->deadline_tick != right->deadline_tick)
                            return left->deadline_tick < right->deadline_tick;
                        return left->order < right->order;
                    });
                OnAllocate();
                overflow.insert(at, node);
                node->where = Where::overflow;
                return;
            }

            int level = 0;
            std::uint64_t span = kSize;
            while (level < kLevels - 1 && delay >= span) {
                span <<= kBits;
                ++level;
            }
            const unsigned slot = static_cast<unsigned>(
                (deadline >> static_cast<unsigned>(level * kBits)) & kMask);
            Bucket& bucket = levels[static_cast<std::size_t>(level)][slot];
            Anchor* head = &bucket.head;
            Anchor* tail = head->prev;
            node->next = head;
            node->prev = tail;
            tail->next = node;
            head->prev = node;
            node->where = Where::bucket;
            node->level = level;
            node->slot = static_cast<int>(slot);
            NoteLinked(bucket, slot, level, node);
        }

        [[nodiscard]] Status Arm(Node* node, TimePoint when, Callback callback, void (*hook)(void*),
                                 void* hook_arg) {
            const bool was_armed = node->where != Where::none;
            Unlink(node);
            node->callback = std::move(callback);
            node->hook = hook;
            node->hook_arg = hook_arg;
            node->deadline_tick = TickOf(when);
            node->order = next_order++;
            // 先计入 Size，再 Schedule。溢出表分配失败时，错误回调里可以 Cancel 或
            // AdvanceTo 把这个节点当场清掉；那些路径会减计数。若等 Schedule 返回再加，
            // 回调已经按“还没加上”处理过，这里会留下一个消不掉的 1。
            if (!was_armed) ++size;
            Schedule(node);
            return {};
        }

        void Cancel(Node* node) noexcept {
            if (node->where == Where::none) {
                node->callback = nullptr;
                node->hook = nullptr;
                node->hook_arg = nullptr;
                return;
            }
            Unlink(node);
            node->callback = nullptr;
            node->hook = nullptr;
            node->hook_arg = nullptr;
            if (size > 0) --size;
        }

        void Clear() noexcept {
            for (auto& level : levels) {
                for (auto& bucket : level) {
                    for (Anchor* link = bucket.head.next; link != &bucket.head;) {
                        auto* node = static_cast<Node*>(link);
                        link = link->next;
                        node->next = nullptr;
                        node->prev = nullptr;
                        node->where = Where::none;
                        node->callback = nullptr;
                        node->hook = nullptr;
                        node->hook_arg = nullptr;
                    }
                    bucket.head.next = &bucket.head;
                    bucket.head.prev = &bucket.head;
                    bucket.count = 0;
                    bucket.earliest = 0;
                }
            }
            for (Anchor* link = due_head.next; link != &due_head;) {
                auto* node = static_cast<Node*>(link);
                link = link->next;
                node->next = nullptr;
                node->prev = nullptr;
                node->where = Where::none;
                node->callback = nullptr;
                node->hook = nullptr;
                node->hook_arg = nullptr;
            }
            due_head.next = &due_head;
            due_head.prev = &due_head;
            for (Node* node : overflow) {
                node->where = Where::none;
                node->callback = nullptr;
                node->hook = nullptr;
                node->hook_arg = nullptr;
                node->next = nullptr;
                node->prev = nullptr;
            }
            overflow.clear();
            for (auto& bit : bits) bit = Bits{};
            size = 0;
        }

        void SpliceOut(Anchor& sentinel, Anchor& scratch) noexcept {
            if (sentinel.next == &sentinel) {
                scratch.next = &scratch;
                scratch.prev = &scratch;
                return;
            }
            scratch.next = sentinel.next;
            scratch.prev = sentinel.prev;
            scratch.next->prev = &scratch;
            scratch.prev->next = &scratch;
            sentinel.next = &sentinel;
            sentinel.prev = &sentinel;
        }

        void ExpireSlot(std::uint64_t tick_index) {
            const unsigned slot = static_cast<unsigned>(tick_index & kMask);
            if (!bits[0].Test(slot)) return;
            Bucket& bucket = levels[0][slot];
            Anchor scratch;
            SpliceOut(bucket.head, scratch);
            bucket.count = 0;
            bucket.earliest = 0;
            bits[0].Clear(slot);
            while (scratch.next != &scratch) {
                auto* node = static_cast<Node*>(scratch.next);
                Detach(node);
                node->where = Where::none;
                if (node->deadline_tick <= last_tick) PushDue(node);
                else Schedule(node);
            }
        }

        void CascadeLevel(int level, std::uint64_t tick_index) {
            const unsigned shift = static_cast<unsigned>(level * kBits);
            const unsigned slot = static_cast<unsigned>((tick_index >> shift) & kMask);
            if (!bits[static_cast<std::size_t>(level)].Test(slot)) return;
            Bucket& bucket = levels[static_cast<std::size_t>(level)][slot];
            Anchor scratch;
            SpliceOut(bucket.head, scratch);
            bucket.count = 0;
            bucket.earliest = 0;
            bits[static_cast<std::size_t>(level)].Clear(slot);
            while (scratch.next != &scratch) {
                auto* node = static_cast<Node*>(scratch.next);
                Detach(node);
                node->where = Where::none;
                Schedule(node);
            }
        }

        void Cascade(std::uint64_t tick_index) {
            if (tick_index == 0) return;
            if ((tick_index & ((std::uint64_t{1} << 24) - 1)) == 0) CascadeLevel(3, tick_index);
            if ((tick_index & ((std::uint64_t{1} << 16) - 1)) == 0) CascadeLevel(2, tick_index);
            if ((tick_index & static_cast<std::uint64_t>(kMask)) == 0) CascadeLevel(1, tick_index);
        }

        void PromoteOverflow() {
            if (overflow.empty()) return;
            std::size_t ready_count = 0;
            while (ready_count < overflow.size()) {
                const Node* node = overflow[ready_count];
                const std::uint64_t delay = node->deadline_tick > last_tick
                                               ? node->deadline_tick - last_tick
                                               : 0;
                if (delay >= kHorizon) break;
                ++ready_count;
            }
            if (ready_count == 0) return;
            OnAllocate();
            std::vector<Node*> ready(
                overflow.begin(), overflow.begin() + static_cast<std::ptrdiff_t>(ready_count));
            overflow.erase(overflow.begin(),
                           overflow.begin() + static_cast<std::ptrdiff_t>(ready_count));
            for (Node* node : ready) node->where = Where::none;
            for (Node* node : ready) Schedule(node);
        }

        [[nodiscard]] std::vector<Node*> ExtractAll() {
            std::size_t count = overflow.size();
            for (const auto& level : levels)
                for (const auto& bucket : level) count += bucket.count;
            for (Anchor* link = due_head.next; link != &due_head; link = link->next) ++count;

            OnAllocate();
            std::vector<Node*> all;
            all.reserve(count);
            for (auto& level : levels) {
                for (auto& bucket : level) {
                    for (Anchor* link = bucket.head.next; link != &bucket.head; link = link->next)
                        all.push_back(static_cast<Node*>(link));
                }
            }
            for (Anchor* link = due_head.next; link != &due_head; link = link->next)
                all.push_back(static_cast<Node*>(link));
            for (Node* node : overflow) all.push_back(node);

            for (Node* node : all) {
                node->next = nullptr;
                node->prev = nullptr;
                node->where = Where::none;
            }
            for (auto& level : levels) {
                for (auto& bucket : level) {
                    bucket.head.next = &bucket.head;
                    bucket.head.prev = &bucket.head;
                    bucket.count = 0;
                    bucket.earliest = 0;
                }
            }
            for (auto& bit : bits) bit = Bits{};
            due_head.next = &due_head;
            due_head.prev = &due_head;
            overflow.clear();
            return all;
        }

        void Rebucket(std::uint64_t target) {
            auto all = ExtractAll();
            std::sort(all.begin(), all.end(), [](const Node* left, const Node* right) {
                if (left->deadline_tick != right->deadline_tick)
                    return left->deadline_tick < right->deadline_tick;
                return left->order < right->order;
            });
            last_tick = target;
            logical_now = std::max(logical_now, TimeOf(last_tick));
            for (Node* node : all) {
                if (node->deadline_tick <= target) PushDue(node);
                else Schedule(node);
            }
        }

        [[nodiscard]] std::optional<std::uint64_t> NextLevel0(
            std::uint64_t from, std::uint64_t limit) const {
            if (!bits[0].Any() || from >= limit) return std::nullopt;
            const std::uint64_t base_tick = from + 1;
            if (base_tick > limit) return std::nullopt;
            const auto search = [&](std::uint64_t revolution,
                                    unsigned start) -> std::optional<std::uint64_t> {
                const int found = bits[0].Next(start);
                if (found == 256) return std::nullopt;
                const auto tick_index = revolution + static_cast<std::uint64_t>(found);
                if (tick_index < base_tick || tick_index > limit) return std::nullopt;
                return tick_index;
            };
            const std::uint64_t revolution = base_tick & ~std::uint64_t{kMask};
            if (auto found = search(revolution, static_cast<unsigned>(base_tick & kMask)))
                return found;
            const std::uint64_t next_revolution = revolution + static_cast<std::uint64_t>(kSize);
            if (next_revolution < revolution) return std::nullopt;
            return search(next_revolution, 0);
        }

        [[nodiscard]] std::optional<std::uint64_t> NextCascadeTick(
            std::uint64_t from, int level, std::uint64_t limit) const {
            if (!bits[static_cast<std::size_t>(level)].Any()) return std::nullopt;
            const unsigned shift = static_cast<unsigned>(level * kBits);
            const std::uint64_t step = std::uint64_t{1} << shift;
            if (from >= limit || from > std::numeric_limits<std::uint64_t>::max() - step)
                return std::nullopt;
            std::uint64_t base = from + step - (from % step);
            if (base == from) base += step;
            if (base > limit) return std::nullopt;
            unsigned slot = static_cast<unsigned>((base >> shift) & kMask);
            for (int guard = 0; guard < 2; ++guard) {
                const int found = bits[static_cast<std::size_t>(level)].Next(slot);
                if (found == 256) {
                    const auto add = static_cast<std::uint64_t>(kSize - slot) * step;
                    if (add == 0 || base > limit || add > limit - base) return std::nullopt;
                    base += add;
                    slot = 0;
                    continue;
                }
                const auto delta = static_cast<unsigned>(found) - slot;
                const auto add = static_cast<std::uint64_t>(delta) * step;
                if (base > limit || add > limit - base) return std::nullopt;
                const std::uint64_t tick_index = base + add;
                if (tick_index <= from || tick_index > limit) return std::nullopt;
                return tick_index;
            }
            return std::nullopt;
        }

        [[nodiscard]] std::uint64_t NextStop(std::uint64_t target) const {
            std::uint64_t stop = target;
            if (auto level0 = NextLevel0(last_tick, target)) stop = std::min(stop, *level0);
            for (int level = 1; level < kLevels; ++level) {
                if (auto tick_index = NextCascadeTick(last_tick, level, target))
                    stop = std::min(stop, *tick_index);
            }
            if (!overflow.empty()) stop = std::min(stop, overflow.front()->deadline_tick);
            return stop;
        }

        // 返回 false 表示零延迟链达到上限，到期链表里还有本 tick 的定时器。
        // 每一轮只消耗链表头上的同一 wave。回调里新登记的零延迟定时器带下一 wave，
        // 不会插进本轮，也不会因为 wave 不匹配被永久跳过。
        [[nodiscard]] bool DrainDue() {
            for (int round = 0; round < kMaxDueRounds && due_head.next != &due_head; ++round) {
                auto* head = static_cast<Node*>(due_head.next);
                const auto wave = head->wave;
                if (due_wave <= wave) due_wave = wave + 1;
                while (due_head.next != &due_head && static_cast<Node*>(due_head.next)->wave == wave) {
                    auto* node = static_cast<Node*>(due_head.next);
                    Unlink(node);
                    if (size > 0) --size;
                    Callback callback = std::move(node->callback);
                    void (*hook)(void*) = node->hook;
                    void* arg = node->hook_arg;
                    node->hook = nullptr;
                    node->hook_arg = nullptr;
                    if (!callback && hook == nullptr) continue;
                    try {
                        if (hook != nullptr) hook(arg);
                        else callback();
                    } catch (...) {
                        failures.Increment();
                        if (error_handler) {
                            try {
                                error_handler(std::current_exception());
                            } catch (...) {
                            }
                        }
                    }
                }
            }
            return due_head.next == &due_head;
        }

        void DoAdvance(std::uint64_t target) {
            // 时间没有向前时也要先排空已经到期的链表。否则链式上限把 last_tick
            // 停住之后，下一次同一个时刻的 AdvanceTo 会直接返回，剩余定时器再也不触发。
            if (!DrainDue()) return;
            std::uint64_t steps = 0;
            while (last_tick < target) {
                if (!overflow.empty() && overflow.front()->deadline_tick <= last_tick)
                    PromoteOverflow();
                if (!DrainDue()) return;
                const std::uint64_t stop = NextStop(target);
                if (stop <= last_tick || stop > target) {
                    last_tick = target;
                    break;
                }
                if (++steps > kMaxSteps) {
                    Rebucket(target);
                    break;
                }
                const bool expire = bits[0].Test(static_cast<unsigned>(stop & kMask));
                const std::uint64_t previous_tick = last_tick;
                const TimePoint previous_now = logical_now;
                last_tick = stop;
                logical_now = std::max(logical_now, TimeOf(last_tick));
                try {
                    PromoteOverflow();
                } catch (...) {
                    // 快照还没改溢出表。退回这一步，下一次 AdvanceTo 仍会停在同一刻。
                    last_tick = previous_tick;
                    logical_now = previous_now;
                    throw;
                }
                if (expire) ExpireSlot(last_tick);
                Cascade(last_tick);
                if (!DrainDue()) return;
            }
            if (!DrainDue()) return;
            if (last_tick < target) last_tick = target;
            logical_now = std::max(logical_now, TimeOf(last_tick));
            PromoteOverflow();
            if (!DrainDue()) return;
        }

        void AdvanceTo(TimePoint now) {
            std::uint64_t target = TickOf(now);
            const bool resumed = have_paused;
            const std::uint64_t saved_pause = paused_target;
            if (have_paused) {
                target = std::max(target, paused_target);
                have_paused = false;
            }
            if (in_advance) {
                if (!have_pending_target || target > pending_target) {
                    pending_target = target;
                    have_pending_target = true;
                }
                return;
            }
            struct Guard {
                State* self;
                explicit Guard(State* state) noexcept : self(state) { self->in_advance = true; }
                ~Guard() { self->in_advance = false; }
                Guard(const Guard&) = delete;
                Guard& operator=(const Guard&) = delete;
            } guard{this};
            try {
                DoAdvance(target);
                while (have_pending_target && due_head.next == &due_head) {
                    const std::uint64_t nested = pending_target;
                    have_pending_target = false;
                    if (nested > last_tick) DoAdvance(nested);
                }
                if (due_head.next != &due_head) {
                    const std::uint64_t owed =
                        have_pending_target ? std::max(target, pending_target) : target;
                    paused_target = have_paused ? std::max(paused_target, owed) : owed;
                    have_paused = true;
                    have_pending_target = false;
                } else {
                    logical_now = std::max(logical_now, now);
                }
            } catch (...) {
                if (due_head.next != &due_head || resumed) {
                    const std::uint64_t owed = resumed ? std::max(saved_pause, target) : target;
                    paused_target = have_paused ? std::max(paused_target, owed) : owed;
                    have_paused = true;
                    have_pending_target = false;
                }
                throw;
            }
        }

        [[nodiscard]] std::optional<TimePoint> NextDeadline() const {
            std::optional<std::uint64_t> best;
            const auto consider = [&](std::uint64_t tick_index) {
                if (!best || tick_index < *best) best = tick_index;
            };
            for (Anchor* link = due_head.next; link != &due_head; link = link->next) {
                auto* node = static_cast<Node*>(link);
                if (node->where == Where::due) consider(node->deadline_tick);
            }
            for (int level = 0; level < kLevels; ++level) {
                if (!bits[static_cast<std::size_t>(level)].Any()) continue;
                for (unsigned slot = 0; slot < static_cast<unsigned>(kSize);) {
                    const int found = bits[static_cast<std::size_t>(level)].Next(slot);
                    if (found >= kSize) break;
                    const Bucket& bucket = levels[static_cast<std::size_t>(level)]
                                                 [static_cast<std::size_t>(found)];
                    if (bucket.count > 0) consider(bucket.earliest);
                    slot = static_cast<unsigned>(found) + 1;
                }
            }
            if (!overflow.empty()) consider(overflow.front()->deadline_tick);
            if (!best) return std::nullopt;
            return TimeOf(*best);
        }
    };

    std::shared_ptr<State> state_;
};

template <class Clock>
TimingWheel<Clock>::TimingWheel(Options options, TimePoint start)
    : state_(std::make_shared<State>(std::move(options), start)) {}

template <class Clock>
TimingWheel<Clock>::~TimingWheel() {
    if (!state_) return;
    state_->dead = true;
    state_->Clear();
}

template <class Clock>
TimingWheel<Clock>::Timer::Timer(std::shared_ptr<State> state, Node* node) noexcept
    : state_(std::move(state)), node_(node) {}

template <class Clock>
TimingWheel<Clock>::Timer::Timer(Timer&& other) noexcept
    : state_(std::move(other.state_)), node_(other.node_) {
    other.node_ = nullptr;
}

template <class Clock>
typename TimingWheel<Clock>::Timer&
TimingWheel<Clock>::Timer::operator=(Timer&& other) noexcept {
    if (this != &other) {
        Reset();
        state_ = std::move(other.state_);
        node_ = other.node_;
        other.node_ = nullptr;
    }
    return *this;
}

template <class Clock>
TimingWheel<Clock>::Timer::~Timer() {
    Reset();
}

template <class Clock>
void TimingWheel<Clock>::Timer::Reset() noexcept {
    if (state_ && !state_->dead && node_ != nullptr) {
        state_->Cancel(node_);
        state_->Recycle(node_);
    }
    state_.reset();
    node_ = nullptr;
}

template <class Clock>
Status TimingWheel<Clock>::Timer::ArmAfter(Duration delay, Callback callback) {
    if (!state_ || state_->dead || node_ == nullptr)
        return Fail(Errc::closed, "timing wheel is closed");
    if (!callback) return Fail(Errc::invalid_argument, "timer callback is empty");
    if (delay < Duration::zero())
        return Fail(Errc::invalid_argument, "timer delay must not be negative");
    return state_->Arm(node_, state_->logical_now + delay, std::move(callback), nullptr, nullptr);
}

template <class Clock>
Status TimingWheel<Clock>::Timer::ArmAt(TimePoint when, Callback callback) {
    if (!state_ || state_->dead || node_ == nullptr)
        return Fail(Errc::closed, "timing wheel is closed");
    if (!callback) return Fail(Errc::invalid_argument, "timer callback is empty");
    return state_->Arm(node_, when, std::move(callback), nullptr, nullptr);
}

template <class Clock>
Status TimingWheel<Clock>::Timer::ArmAfter(Duration delay, void (*hook)(void*), void* arg) {
    if (!state_ || state_->dead || node_ == nullptr)
        return Fail(Errc::closed, "timing wheel is closed");
    if (hook == nullptr) return Fail(Errc::invalid_argument, "timer callback is empty");
    if (delay < Duration::zero())
        return Fail(Errc::invalid_argument, "timer delay must not be negative");
    return state_->Arm(node_, state_->logical_now + delay, Callback{}, hook, arg);
}

template <class Clock>
Status TimingWheel<Clock>::Timer::ArmAt(TimePoint when, void (*hook)(void*), void* arg) {
    if (!state_ || state_->dead || node_ == nullptr)
        return Fail(Errc::closed, "timing wheel is closed");
    if (hook == nullptr) return Fail(Errc::invalid_argument, "timer callback is empty");
    return state_->Arm(node_, when, Callback{}, hook, arg);
}

template <class Clock>
void TimingWheel<Clock>::Timer::Cancel() noexcept {
    if (state_ && !state_->dead && node_ != nullptr) state_->Cancel(node_);
}

template <class Clock>
bool TimingWheel<Clock>::Timer::Armed() const noexcept {
    return state_ && !state_->dead && node_ != nullptr && node_->where != Where::none;
}

template <class Clock>
typename TimingWheel<Clock>::Timer TimingWheel<Clock>::CreateTimer() {
    if (!state_ || state_->dead) return {};
    return Timer(state_, state_->AcquireNode());
}

template <class Clock>
void TimingWheel<Clock>::AdvanceTo(TimePoint now) {
    if (!state_ || state_->dead) return;
    auto keep = state_;
    keep->AdvanceTo(now);
}

template <class Clock>
std::optional<typename TimingWheel<Clock>::TimePoint>
TimingWheel<Clock>::NextDeadline() const {
    if (!state_ || state_->dead) return std::nullopt;
    return state_->NextDeadline();
}

template <class Clock>
std::size_t TimingWheel<Clock>::Size() const noexcept {
    return state_ && !state_->dead ? state_->size : 0;
}

template <class Clock>
std::uint64_t TimingWheel<Clock>::FailureCount() const noexcept {
    return state_ ? state_->failures.Value() : 0;
}

template <class Clock>
typename TimingWheel<Clock>::TimePoint TimingWheel<Clock>::LogicalNow() const {
    if (!state_) return {};
    return state_->logical_now;
}

} // namespace infra::time
