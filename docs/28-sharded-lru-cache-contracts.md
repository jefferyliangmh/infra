# Sharded LRU Cache 组件契约

## 1. 模块职责

`infra::cache::ShardedLRUCache<Key, Value, Hash, KeyEqual>` 是通用的按字节记账分片 LRU 缓存。它只负责键到不可变值句柄的缓存与驱逐，不依赖 Block、SST、文件号、Bloom 或任何数据库领域类型。

## 2. Key、Value 与 Handle

- Key 由调用方提供，必须可复制且析构不抛异常。
- Hash 与 KeyEqual 必须确定、线程安全且 `noexcept`；相同 Key 在缓存生命周期内的哈希/相等关系必须稳定。
- Value 析构必须 noexcept。
- Cache 对 Value 使用 `std::shared_ptr<const Value>` 持有；值进入缓存后不可变。
- `Lookup` 返回一个共享 Handle。只要调用方持有该 Handle，即使条目后来被替换、Erase、Clear 或 LRU 驱逐，Value 仍然有效。
- Handle 不拥有 Cache；它只拥有 Value。调用方必须确保 Lookup/Insert/Erase 等成员调用期间 Cache 对象仍存活。
- 不能在 Cache 析构期间与其公开方法并发访问。

## 3. 分片与容量

- shard 数由 `shard_bits` 指定为不超过 `2^shard_bits` 的二次幂；bits 最大为 16。
- 为避免小容量缓存产生零容量分片，实际 shard 数会降低到不大于总 capacity 的最大二次幂；capacity=0 时退化为单片。
- 总 capacity 平均分配到各片，余数字节依次分配到前面的 shard，因此各 shard 容量之和等于总容量。
- 每个 shard 独立维护 mutex、LRU 链表、哈希索引和 charge。一个 shard 满时只驱逐本片数据，其它 shard 的空闲容量不会跨片借用。
- `charge` 由调用方提供，必须为非零，并应包含 payload 与想计入预算的元数据开销。Cache 不自行估算 Value 大小。
- 如果某条目的 charge 大于其所在 shard 的容量，直接返回该 Value handle 但不缓存；不会为此驱逐已有条目。
- 因哈希分布造成 shard 局部容量拒收，即使其它 shard 尚有空闲预算，仍可能发生。这是分片降锁争用的容量/命中率取舍。

## 4. Insert 与 replacement

`Insert(key, value, charge)` 返回 `Result<InsertOutcome>`：

- `InsertOutcome.value` 在成功构造 Value 后始终有效；调用方可以在未缓存时直接使用。
- `disposition=cached` 表示该 Value 已成为该 key 的缓存值。
- `capacity_exceeded` 表示单条 charge 大于所在 shard 的预算；原缓存内容保持不变。
- `storage_unavailable` 表示 LRU/索引节点分配失败；值句柄仍返回给调用方，缓存内容保持完整。
- Value 构造失败返回 Error；不会修改缓存。
- 同一 key 被替换时，Cache 更新条目和 charge；此前返回的旧 Handle 继续持有旧 Value。
- replacement 会按新 charge 重新执行容量约束，必要时驱逐其它 LRU 条目。若新 charge 超过 shard capacity，旧条目保持不变。
- 插入/替换成功时新条目提升到 LRU 头部。

## 5. Lookup 与 LRU

- Lookup 命中时返回 Handle，并把节点移动到 LRU 头部。
- 未命中返回空 Handle。
- 命中需要修改 LRU 顺序，所以同一 shard 使用独占 mutex；不是无锁或共享读快路径。
- 不同 shard 可并发执行，不同 shard 的锁互不影响。

## 6. Erase、Clear 与驱逐生命周期

- `Erase(key)` 删除该 key 的 cache owner；若调用方仍持有 Handle，Value 继续有效。
- `Clear()` 逐 shard 清除索引、LRU 与 charge；操作对单个 shard 加锁，不是跨 shard 原子快照。
- LRU 驱逐、Erase、Clear 和 replacement 会把移除节点暂存到锁外释放队列；用户 Value 的最后一次析构不会在 shard mutex 持有期间发生。
- 已发出的 Handle 与 cache index/lru 独立；驱逐不会使读取中的 Value 失效。
- Cache 不提供弱引用句柄、显式 pin/unpin、TTL、异步加载、lazy factory 或多层缓存。

## 7. 并发与观察

| API | 线程安全等级 | 说明 |
|---|---|---|
| Lookup | Thread-safe | shard 内独占锁；返回 pin handle |
| Insert | Thread-safe | shard 内独占锁；Value 构造在锁外 |
| Erase | Thread-safe | 删除索引并锁外释放 Value |
| Clear | Thread-safe | 逐 shard 清除；不保证全局原子快照 |
| TotalCharge | Thread-safe, weakly consistent | 逐 shard 读取的汇总值 |
| Capacity/ShardCount | Immutable concurrent read | 构造后不变 |

任何 Value Handle 都可以由多个线程并发只读。Cache 不允许通过 Handle 修改 Value，因此共享读取不需要外部锁。

## 8. 不在本批范围内

没有异步 load coalescing、LRU-K、CLOCK、TTL、priority/protected pool、tenant quota、adaptive shard resizing、cache stats/exporter、lazy construction、文件级批量 Evict 或跨 shard 的全局 LRU。以后按真实消费者需求另行设计。
