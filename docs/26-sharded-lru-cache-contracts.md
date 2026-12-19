# Sharded LRU Cache 组件契约

## 范围
`infra::cache::ShardedLRUCache<Key, Value, Hash, KeyEqual>` 是通用、按字节 charge 记账的分片 LRU 缓存，不理解文件号、块偏移、SST、Block 或 compaction 生命周期。

## 并发模型
- 每个 shard 有独立 mutex、LRU 链表和哈希表。
- Lookup 会更新 LRU 顺序，因此持对应 shard 的 mutex。
- Insert、Erase、Clear 同样按 shard 加锁。
- TotalCharge 和 Size 逐 shard 汇总，返回跨 shard 弱一致快照。
- 返回值为 `shared_ptr<const Value>`；替换、逐出、Erase 或 Clear 不会使已返回句柄失效。
- 缓存释放条目时会把 `Value` 的最后一个 `shared_ptr` 引用延迟到 shard 锁释放后销毁，避免析构函数重入缓存造成自锁。
- 缓存结构线程安全；Value 本身通过只读句柄暴露。

## 容量模型
- 总容量按 shard 均分，余数分配给前面的 shard。
- 每片独立驱逐，不能跨 shard 借用容量；哈希分布不均时可能局部拒收。
- charge 必须大于 0，且不能超过目标 shard 容量，否则拒绝。
- charge 由调用者提供，建议包含对象字节数及估算元数据开销。

## API
- `Lookup(key)`：命中返回 shared_ptr<const Value> 并提升为 MRU。
- `Insert(key, value, charge)`：插入或替换，必要时逐出 LRU 条目。
- `Erase(key)`、`Clear()`：删除单项或清空。
- `TotalCharge()`、`Size()`：逐片统计。
- `ShardCount()`：分片数。

## 约束
- Hash 必须可默认构造且对 key 稳定；Hash/KeyEqual 应为无状态、可并发调用的函数对象，并保持相等键同哈希的约束。
- 分片选择时 Hash 在获取 shard 锁之前调用；哈希表查找/插入中的 Hash/KeyEqual、部分 Key 复制及 Key 析构可能在 shard 锁内执行。上述用户函数和 Key 操作不得重入同一个缓存。
- Hash/KeyEqual 异常会传播；在插入提交前抛出的异常不得改变已有条目、charge 或 LRU 顺序。Value 析构延迟到锁外执行.
- Key 必须可复制；Value 不要求可复制。
- 缓存对象不可复制或移动；析构时不得与其他线程并发访问。

## 验收
LRU 顺序、重复键替换、超大条目拒绝、Erase 后句柄生命周期、Clear、并发插入查询；GCC/Clang/MSVC、ASan/UBSan、TSan 和安装 consumer。


## Exception-safety and eviction commit

- Insert prepares the pending LRU node and entry before changing the shard. For a
  new key, the map node is successfully inserted before capacity eviction begins.
  A key-copy/allocation failure during staging leaves existing entries, charge,
  and LRU order unchanged.
- The LRU node keeps a pointer to its stable heap-allocated entry, and the entry
  retains its map iterator. Eviction removes the exact map node without invoking
  Hash/KeyEqual again after the eviction mutation has started.
- Clear locks shards in increasing index order, computes the complete retirement
  count and reserves its Value handle list before clearing any shard. If that
  allocation fails, no shard has yet been cleared. Value destructors run after
  all shard locks are released.
- Hash/KeyEqual and Key operations used by map lookup/insertion still execute
  under the relevant shard lock and must not re-enter the same cache.
