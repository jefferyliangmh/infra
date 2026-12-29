#pragma once

// ============================================================================
// 文件: include/infra/containers/skip_list.hpp
// 模块: 容器组件：锁无关 PMR 跳表
// 职责: 提供按 Compare 排序的内存有序表，Find/Contains/Insert/Erase 的链式结构操作均为 lock-free（CAS + 标记位），
//       节点内存经 Epoch/QSBR 延迟回收。
// 设计要点:
//   - 多层前向链表以随机层高降低平均查找步数，预期查找/插入/删除复杂度 O(log N)。
//   - 逻辑删除采用 Harris/Fraser 式"标记指针"：节点 X 的 next[0] 低位是标记位，置位即表示 X 已被逻辑删除。
//     把标记位放在 next[0] 上（而非独立字段）保证：并发删除把前驱标记后，插入到该前驱之后的 level-0 CAS
//     会因 expected 值与实际（已带标记）不匹配而失败，从而避免把新节点挂到已删除节点之后被孤立。
//   - 插入自底向上链接，level 0 的 CAS 是插入线性化点。最后一次可能把节点挂进跳表的
//     CAS 完成之后，插入线程用 seq_cst 存储置位 links_frozen，再 seq_cst 读取删除标记。
//     删除线程用 seq_cst CAS 置标记，再 seq_cst 读取 links_frozen。四个操作都在同一
//     seq_cst 全序里，因此不可能两边都看不见对方：看见标记的插入线程，或看见
//     links_frozen 的删除线程，会在此之后把节点摘干净并争夺唯一的退休权。seq_cst
//     存储同时把此前的挂接同步给读到该标志的删除线程。节点不会在仍可能被重新挂接时
//     进入退休队列。帮助摘链若失败则从 head 重走，避免沿着已脱离主链的标记节点把
//     仍可达的目标误判为不存在后提前退休。
//   - 读侧用 EpochGuard 保护节点解引用；写侧在发布节点后、自我检查前也持 Guard，使并发删除的延迟回收
//     不会在写入者仍访问节点时提前释放。
// 线程安全与生命周期: 结构操作 lock-free；节点回收基于 Epoch/QSBR（Retire/Collect 内部有互斥量，不承诺 lock-free 回收）。
//   memory_resource 必须可被并发 allocate/deallocate（默认 new_delete_resource 与 synchronized_pool_resource 满足），
//   且必须比 SkipList 活得更久。Compare、Key/Value 构造/析构不得重入本表；Key/Value 析构必须 noexcept。
//   析构要求调用方已确保没有其它线程继续访问容器。
// ============================================================================


#include "infra/concurrency/epoch_domain.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <memory_resource>
#include <optional>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace infra::containers {
namespace detail {

// 通过可复现的 xorshift32 生成几何分布层高：最低层必有节点，更高层概率逐级下降（约 1/4 进入下一层）。
// 状态是 thread_local，因此并发插入无共享随机状态、无需同步，也保证每个线程的高度序列独立。
[[nodiscard]] inline std::size_t RandomHeight(std::size_t max_height) noexcept {
    thread_local std::uint32_t state =
        0x9e3779b9u ^ static_cast<std::uint32_t>(
            std::hash<std::thread::id>{}(std::this_thread::get_id()));
    std::uint32_t x = state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    state = x ? x : 0x9e3779b9u;
    std::size_t height = 1;
    while (height < max_height && (x & 3u) == 0u) {
        ++height;
        x >>= 2;
    }
    return height;
}

} // namespace detail

// 锁无关有序跳表。Find/Contains/Snapshot 为无锁读；Insert/Erase/Clear 通过 CAS 与标记位完成无锁结构修改，
// 节点内存经 Epoch/QSBR 延迟回收。Compare 必须满足严格弱序，且 const 调用可并发；比较器、Key/Value 构造/复制
// 以及 memory_resource 回调均不得重入本表。Key/Value 析构必须 noexcept。
// memory_resource 必须可被并发 allocate/deallocate 且比本表更长寿；默认 new_delete_resource 与
// synchronized_pool_resource 均满足并发要求，unsynchronized/monotonic 资源须由调用方保证并发安全。
// 回收由写路径的 Retire 驱动，也可用 CollectGarbage 显式推进；长读线程应定期让 Guard 退出以免延迟回收。
template <class Key, class Value, class Compare = std::less<Key>,
          std::size_t MaxHeight = 16>
class SkipList final {
    static_assert(MaxHeight > 0);
    static_assert(std::is_nothrow_destructible_v<Key>,
                  "SkipList keys must be nothrow destructible");
    static_assert(std::is_nothrow_destructible_v<Value>,
                  "SkipList values must be nothrow destructible");

    // 标记位占用指针最低位（bit 0）。Node 至少按 uintptr_t 对齐，故该位恒为 0，可安全用于标记。
    static constexpr std::uintptr_t kMarkBit = 1u;

    struct Node {
        template <class K, class V>
        Node(std::size_t node_height, K&& node_key, V&& node_value)
            : height(node_height),
              key(std::forward<K>(node_key)),
              value(std::forward<V>(node_value)) {
            for (auto& link : next) link.store(0, std::memory_order_relaxed);
        }

        std::size_t height;
        Key key;
        Value value;
        // 各层前向指针；bit 0 是"本节点已逻辑删除"标记（仅对 next[0] 有意义，上层恒为 0）。
        // level 0 构成完整有序链表，高层只是加速索引。
        std::array<std::atomic<std::uintptr_t>, MaxHeight> next{};
        // 插入线程不会再把本节点挂进任何层。与删除侧的 seq_cst 栅栏配对，见类注释。
        std::atomic<bool> links_frozen{false};
        // 保证 Insert 自救路径和 Erase 里只有一方调用 Retire。
        std::atomic<bool> retirement_claimed{false};
    };

    using Allocator = std::pmr::polymorphic_allocator<Node>;
    using Domain = infra::concurrency::EpochDomain;
    using Participant = infra::concurrency::EpochParticipant;
    using Guard = infra::concurrency::EpochGuard;

public:
    explicit SkipList(std::pmr::memory_resource* resource =
                          std::pmr::get_default_resource(),
                      Compare compare = Compare{})
        : allocator_(CheckedResource(resource)), compare_(std::move(compare)) {
        static_assert(alignof(Node) >= 2,
                      "SkipList nodes must be at least 2-byte aligned for pointer tagging");
    }

    // 析构要求调用方已确保没有线程继续访问容器。先销毁 level 0 上仍存活的节点，再回收延迟队列中的已删除节点。
    ~SkipList() {
        Node* node = DecodePtr(head_[0].load(std::memory_order_acquire));
        while (node != nullptr) {
            Node* next = DecodePtr(node->next[0].load(std::memory_order_acquire));
            if (!IsNodeMarked(node)) DestroyNode(node);
            node = next;
        }
        (void)domain_.Synchronize();
        (void)domain_.Collect();
    }

    SkipList(const SkipList&) = delete;
    SkipList& operator=(const SkipList&) = delete;
    SkipList(SkipList&&) = delete;
    SkipList& operator=(SkipList&&) = delete;

    // 插入一个 Key/Value；若存在等价未删除 Key，返回 false。异常安全：节点构造失败时不发布任何节点。
    // 并发：level 0 的 CAS 是插入线性化点；上层链接是尽力而为，失败仅影响检索加速。
    bool Insert(Key key, Value value) {
        auto guard = EnterGuard();
        const std::size_t height = detail::RandomHeight(MaxHeight);
        Node* node = AllocateNode();
        try {
            std::allocator_traits<Allocator>::construct(
                allocator_, node, height, std::move(key), std::move(value));
        } catch (...) {
            DeallocateNode(node);
            throw;
        }

        std::array<Node*, MaxHeight> preds{};
        std::array<Node*, MaxHeight> succs{};
        bool published = false;
        try {
            for (;;) {
                if (FindNode(node->key, preds, succs)) {
                    DestroyNode(node);
                    return false;
                }
                for (std::size_t level = 0; level < height; ++level)
                    node->next[level].store(EncodePtr(succs[level]),
                                            std::memory_order_relaxed);

                // level 0 链接是插入的线性化点；若前驱已被并发删除（其 next[0] 带标记位），该 CAS 会失败并重试，
                // 避免把新节点挂到已删除节点之后被孤立。
                std::atomic<std::uintptr_t>& link0 = preds[0] ? preds[0]->next[0]
                                                              : head_[0];
                std::uintptr_t expected0 = EncodePtr(succs[0]);
                if (!link0.compare_exchange_strong(expected0, EncodePtr(node),
                                                   std::memory_order_release,
                                                   std::memory_order_acquire)) {
                    continue;
                }
                published = true;

                // level 0 已链接，节点对其它线程可见；尽力链接上层（失败仅损失加速，不影响正确性）。
                // 这些 CAS 是本线程最后一次可能把 node 挂进跳表的写。
                for (std::size_t level = 1; level < height; ++level) {
                    std::atomic<std::uintptr_t>& link =
                        preds[level] ? preds[level]->next[level] : head_[level];
                    std::uintptr_t expected = EncodePtr(succs[level]);
                    link.compare_exchange_strong(expected, EncodePtr(node),
                                                 std::memory_order_release,
                                                 std::memory_order_acquire);
                }

                node->links_frozen.store(true, std::memory_order_seq_cst);
                // 与 Erase 的 seq_cst 标记 CAS / links_frozen 加载组成 Dekker：
                // 不可能“插入线程看不见标记”且“删除线程看不见 links_frozen”。
                // seq_cst 存储与删除侧的 seq_cst 加载同步，因此删除线程能看见前面的全部挂接。
                if ((node->next[0].load(std::memory_order_seq_cst) & kMarkBit) != 0) {
                    UnlinkNode(node);
                    RetireIfOwner(guard, node);
                }
                size_.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
        } catch (...) {
            // 比较器/构造异常：若节点尚未发布（未完成 level 0 链接），立即归还；已发布节点交由后续回收处理。
            if (!published) DestroyNode(node);
            throw;
        }
    }

    // 查找等价 Key 并返回 Value 副本；不存在返回 nullopt。无锁读：遍历只做 acquire load，节点由 EpochGuard 保护。
    [[nodiscard]] std::optional<Value> Find(const Key& key) const {
        auto guard = EnterGuard();
        Node* node = Locate(key);
        if (node == nullptr || IsNodeMarked(node) || !Equivalent(node->key, key))
            return std::nullopt;
        return node->value;
    }

    // 仅判断是否存在等价 Key，不复制 Value（满足只需成员性判断的调用方，接口隔离）。
    [[nodiscard]] bool Contains(const Key& key) const {
        auto guard = EnterGuard();
        Node* node = Locate(key);
        return node != nullptr && !IsNodeMarked(node) && Equivalent(node->key, key);
    }

    // 删除等价 Key。先把节点标记为已删除（线性化点），再完整摘链，最后延迟回收；不存在或已被并发删除返回 false。
    // 异常安全：线性化点（标记）之前只有 FindNode 可能抛异常（比较器），此时结构未变；标记之后所有步骤均 noexcept。
    bool Erase(const Key& key) {
        auto guard = EnterGuard();
        std::array<Node*, MaxHeight> preds{};
        std::array<Node*, MaxHeight> succs{};
        if (!FindNode(key, preds, succs)) return false;

        Node* target = succs[0];
        if (!TryMark(target)) return false;  // 已被并发删除
        size_.fetch_sub(1, std::memory_order_relaxed);  // 在线性化点（标记）递减

        // 与 Insert 在最后一次挂接之后的 seq_cst 存储配对。看不见 links_frozen 时，插入线程
        // 一定能看见本标记，并在自己的挂接全部完成之后摘链、退休。看见 links_frozen
        // 则插入线程已经不会再挂接，这里摘链后退休是安全的。
        if (target->links_frozen.load(std::memory_order_seq_cst)) {
            for (std::size_t level = 0; level < target->height; ++level) {
                if (TryUnlink(preds[level], target, level)) continue;
                UnlinkAtLevel(target, level);
            }
            RetireIfOwner(guard, target);
        }
        return true;
    }

    // 原子地清空全部元素。Clear 是低频的批量重置：先置 clearing_ 封禁新操作，再用 Epoch 宽限期等待所有
    // 在途操作退出并完成延迟回收，此时无并发访问，可直接销毁 level 0 上的全部存活节点并复位计数，最后解除封禁。
    // 因此与并发 Insert/Erase/Find 均线性化：在 Clear 前完成的操作其数据被清除，在 Clear 后开始的操作作用于空表，
    // 不存在被并发 Clear "静默丢失"的已接收数据。
    void Clear() {
        clearing_.store(true, std::memory_order_release);
        // 等待所有在途操作（含自身参与者历史）退出临界区，并回收全部已退休节点。
        for (;;) {
            const auto synced = domain_.Synchronize();
            if (synced) break;
            if (synced.error().code == infra::Errc::would_deadlock) {
                clearing_.store(false, std::memory_order_release);
                throw std::logic_error(
                    "SkipList::Clear must not be called while holding a guard (re-entrant)");
            }
            std::this_thread::yield();  // 屏障分配失败，重试
        }

        // 原子地摘除整条底层链并复位计数：此刻无并发访问、无在途操作。
        Node* retired = DecodePtr(head_[0].load(std::memory_order_acquire));
        for (auto& link : head_) link.store(0, std::memory_order_relaxed);
        size_.store(0, std::memory_order_relaxed);

        // 解除封禁：之后的新操作作用于空表。
        clearing_.store(false, std::memory_order_release);

        // 在解除封禁后销毁旧链，使 Key/Value 析构若重入本表（如 Size/Find）可安全地作用于空表。
        Node* node = retired;
        while (node != nullptr) {
            Node* next = DecodePtr(node->next[0].load(std::memory_order_acquire));
            DestroyNode(node);
            node = next;
        }
    }

    // 当前存活节点数。原子计数器在插入/删除线性化点更新，返回一次并发观测值。
    [[nodiscard]] std::size_t Size() const noexcept {
        return size_.load(std::memory_order_relaxed);
    }

    [[nodiscard]] bool Empty() const noexcept { return Size() == 0; }

    // 返回按 Compare 顺序排列的独立副本（跳过已标记删除的节点）。复制期间持 EpochGuard，节点不会被并发回收。
    [[nodiscard]] std::vector<std::pair<Key, Value>> Snapshot() const {
        auto guard = EnterGuard();
        std::vector<std::pair<Key, Value>> result;
        result.reserve(size_.load(std::memory_order_relaxed));
        for (Node* node = DecodePtr(head_[0].load(std::memory_order_acquire));
             node != nullptr;
             node = DecodePtr(node->next[0].load(std::memory_order_acquire))) {
            if (!IsNodeMarked(node)) result.emplace_back(node->key, node->value);
        }
        return result;
    }

    // 显式推进延迟回收并返回本次回收的节点数。
    [[nodiscard]] std::size_t CollectGarbage() noexcept { return domain_.Collect(); }

    // 当前等待回收的已删除节点数。
    [[nodiscard]] std::size_t PendingRetirements() const noexcept {
        return domain_.PendingRetirements();
    }

private:
    [[nodiscard]] static Node* DecodePtr(std::uintptr_t value) noexcept {
        return reinterpret_cast<Node*>(value & ~kMarkBit);
    }

    [[nodiscard]] static std::uintptr_t EncodePtr(Node* node) noexcept {
        return reinterpret_cast<std::uintptr_t>(node);
    }

    [[nodiscard]] static bool IsNodeMarked(Node* node) noexcept {
        return (node->next[0].load(std::memory_order_acquire) & kMarkBit) != 0;
    }

    static std::pmr::memory_resource* CheckedResource(
        std::pmr::memory_resource* resource) {
        if (resource == nullptr)
            throw std::invalid_argument("SkipList memory_resource must not be null");
        return resource;
    }

    Node* AllocateNode() { return allocator_.allocate(1); }

    void DeallocateNode(Node* node) noexcept { allocator_.deallocate(node, 1); }

    void DestroyNode(Node* node) noexcept {
        std::allocator_traits<Allocator>::destroy(allocator_, node);
        allocator_.deallocate(node, 1);
    }

    // 调用方已经把 node 从所有层摘掉，并且仍持有 guard（因此 node 不可能已被回收）。
    // 插入自救与 Erase 都会走到这里，CAS 保证只有一方退休。胜者先退出临界区再退休，
    // 避免自己的公告挡住 Collect；败者不再触碰 node。
    void RetireIfOwner(Guard& guard, Node* node) noexcept {
        bool expected = false;
        if (!node->retirement_claimed.compare_exchange_strong(
                expected, true, std::memory_order_acq_rel,
                std::memory_order_relaxed)) {
            return;
        }
        guard = {};
        RetireNode(node);
    }

    // 节点已完整摘链后登记延迟回收；回收回调销毁并归还内存。Retire 可能因分配失败返回错误，此处阻塞重试，
    // 因为已摘链节点不能立即释放（可能有读者持旧指针），也不能泄漏。回调内重建本地 allocator 以免 const 捕获。
    void RetireNode(Node* node) noexcept {
        std::pmr::memory_resource* resource = allocator_.resource();
        for (;;) {
            auto status = domain_.Retire([resource, node]() noexcept {
                Allocator allocator(resource);
                std::allocator_traits<Allocator>::destroy(allocator, node);
                allocator.deallocate(node, 1);
            });
            if (status) return;
            std::this_thread::yield();
        }
    }

    [[nodiscard]] bool Equivalent(const Key& lhs, const Key& rhs) const {
        return !compare_(lhs, rhs) && !compare_(rhs, lhs);
    }

    [[nodiscard]] Node* NextOf(Node* pred, std::size_t level) const {
        return DecodePtr((pred ? pred->next[level] : head_[level])
                             .load(std::memory_order_acquire));
    }

    // 尽力摘除某层上的节点（把 pred.next[level] 从 curr CAS 为 curr.next[level]）；失败时保持原状。
    [[nodiscard]] bool TryUnlink(Node* pred, Node* curr, std::size_t level) noexcept {
        std::uintptr_t succ =
            curr->next[level].load(std::memory_order_acquire) & ~kMarkBit;
        std::atomic<std::uintptr_t>& link = pred ? pred->next[level] : head_[level];
        std::uintptr_t expected = EncodePtr(curr);
        return link.compare_exchange_strong(expected, succ,
                                            std::memory_order_acq_rel,
                                            std::memory_order_acquire);
    }

    // 逻辑删除：先把节点 next[0] 的标记位由 0 CAS 为 1（删除的线性化点），成功后再把各上层 next 也标记。
    // 上层标记使摘链快路径能通过标记位检测到"前驱已被并发删除"，从而回退到完整重遍历；必须在摘链前完成。
    // 成功返回 true，已被并发标记则返回 false。
    [[nodiscard]] bool TryMark(Node* node) noexcept {
        std::uintptr_t value = node->next[0].load(std::memory_order_acquire);
        for (;;) {
            if (value & kMarkBit) return false;  // 已被并发标记
            if (node->next[0].compare_exchange_weak(value, value | kMarkBit,
                                                    std::memory_order_seq_cst,
                                                    std::memory_order_seq_cst))
                break;
        }
        // 标记上层：仅用于快路径检测陈旧前驱，顺序在 unlink 之前即可。
        for (std::size_t level = 1; level < node->height; ++level) {
            std::uintptr_t upper = node->next[level].load(std::memory_order_acquire);
            while ((upper & kMarkBit) == 0) {
                if (node->next[level].compare_exchange_weak(
                        upper, upper | kMarkBit, std::memory_order_acq_rel,
                        std::memory_order_acquire))
                    break;
            }
        }
        return true;
    }

    // 无锁读定位：从最高层向下，跳过已标记节点，返回 level 0 上第一个未删除且键不小于 key 的节点（或空）。
    [[nodiscard]] Node* Locate(const Key& key) const {
        Node* pred = nullptr;
        Node* curr = nullptr;
        for (std::size_t level = MaxHeight; level-- > 0;) {
            curr = NextOf(pred, level);
            while (curr != nullptr) {
                if (IsNodeMarked(curr)) {
                    curr = NextOf(curr, level);
                    continue;
                }
                if (compare_(curr->key, key)) {
                    pred = curr;
                    curr = NextOf(curr, level);
                    continue;
                }
                break;
            }
        }
        return curr;
    }

    // 写路径定位：在 Locate 基础上"帮助"摘除沿途遇到的已标记节点，并填充各层前驱/后继。
    // 返回 true 表示 level 0 上存在未删除的等价键。
    // 帮助摘链失败时整次查找从头重走。此时前驱已经失效：若改沿被标记节点自己的后继往下走，
    // 会离开仍从 head 可达的主链，既可能把主链上的目标看成“不存在”，也可能在前驱 next 带标记位时
    // 原地打转。失败后重走才能继续沿主链前进。
    [[nodiscard]] bool FindNode(const Key& key,
                                std::array<Node*, MaxHeight>& preds,
                                std::array<Node*, MaxHeight>& succs) {
        for (;;) {
            Node* pred = nullptr;
            bool restart = false;
            for (std::size_t level = MaxHeight; level-- > 0;) {
                Node* curr = NextOf(pred, level);
                while (curr != nullptr) {
                    if (IsNodeMarked(curr)) {
                        if (!TryUnlink(pred, curr, level)) {
                            restart = true;
                            break;
                        }
                        curr = NextOf(pred, level);
                        continue;
                    }
                    if (compare_(curr->key, key)) {
                        pred = curr;
                        curr = NextOf(curr, level);
                        continue;
                    }
                    break;
                }
                if (restart) break;
                preds[level] = pred;
                succs[level] = curr;
            }
            if (restart) continue;
            return succs[0] != nullptr && Equivalent(succs[0]->key, key);
        }
    }

    // 在指定层完整摘除节点 target（已标记）。沿该层前向指针按"指针身份"线性遍历到 target 并 CAS 摘链，
    // 直到从 head 出发的一次完整行走看不到 target。不调用用户提供的 Compare，因此 noexcept。
    // 帮助摘链失败必须从 head 重走：沿被标记节点的旧后继继续走，可能走进已经脱离主链的片段，
    // 然后误判 target 不在本层。Erase 随后会退休一个仍被 head 指到的节点，后进入 epoch 的
    // FindNode 读到它时 Collect 已经把它释放了（ASan: heap-use-after-free）。
    void UnlinkAtLevel(Node* target, std::size_t level) noexcept {
        for (;;) {
            Node* pred = nullptr;
            Node* curr = NextOf(pred, level);
            bool restart = false;
            while (curr != target && curr != nullptr) {
                if (IsNodeMarked(curr)) {
                    if (!TryUnlink(pred, curr, level)) {
                        restart = true;
                        break;
                    }
                    curr = NextOf(pred, level);
                    continue;
                }
                pred = curr;
                curr = NextOf(curr, level);
            }
            if (restart) continue;
            if (curr == nullptr) return;  // 从 head 走完，target 已不在该层
            if (TryUnlink(pred, target, level)) return;
        }
    }

    void UnlinkNode(Node* target) noexcept {
        for (std::size_t level = 0; level < target->height; ++level)
            UnlinkAtLevel(target, level);
    }

    // 每个线程按 Epoch 域各缓存一个参与者。不能全类型只留一个：比较器进入另一张
    // 同类型表时会在外层 Guard 仍有效时移动那个参与者，而持有 Guard 的参与者禁止被移动。
    struct ThreadLocalSlot final {
        const void* state_id = nullptr;
        std::unique_ptr<Participant> participant;
    };

    [[nodiscard]] static std::vector<ThreadLocalSlot>& LocalSlots() {
        static thread_local std::vector<ThreadLocalSlot> slots;
        return slots;
    }

    [[nodiscard]] Participant& GetParticipant() const {
        auto& slots = LocalSlots();
        const void* const state_id = domain_.StateId();
        for (const auto& slot : slots) {
            if (slot.state_id == state_id && slot.participant)
                return *slot.participant;
        }
        auto registered = domain_.RegisterParticipant();
        if (!registered) throw std::bad_alloc{};
        // 只丢掉已经离开临界区的其它域。嵌套调用时外层参与者仍 Active，不能析构。
        std::erase_if(slots, [](const ThreadLocalSlot& slot) {
            return slot.participant && !slot.participant->Active();
        });
        slots.push_back(ThreadLocalSlot{
            state_id, std::make_unique<Participant>(std::move(*registered))});
        return *slots.back().participant;
    }

    [[nodiscard]] Guard EnterGuard() const {
        for (;;) {
            // 若 Clear 正在进行，则等待其结束；Clear 是低频操作，热路径只多一次原子读。
            if (clearing_.load(std::memory_order_acquire)) {
                std::this_thread::yield();
                continue;
            }
            auto entered = GetParticipant().Enter();
            if (!entered) throw std::runtime_error("SkipList failed to enter epoch guard");
            // 进入临界区后再查一次：若 Clear 在我们进入后开始，则放弃本次（entered 析构释放 epoch）并重试，
            // 避免本操作在 Clear 的静默期之后继续访问已销毁的节点。
            if (clearing_.load(std::memory_order_acquire)) continue;
            return std::move(*entered);
        }
    }

    mutable Domain domain_;
    Allocator allocator_;
    Compare compare_;
    std::array<std::atomic<std::uintptr_t>, MaxHeight> head_{};
    std::atomic<std::size_t> size_{0};
    // 置位表示 Clear 正在执行；其它操作进入临界区前会检查并等待其结束。
    std::atomic<bool> clearing_{false};
};

}  // namespace infra::containers
