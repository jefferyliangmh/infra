# P2d Sharded LRU Cache 提取记录

## 源码审计基线

- 来源：`jefferyliangmh/lsm-tree`
- 分支：`correctness/integrity-gate-20261213b`
- SHA：`66880bc98b778c50e817f3a1df5c0e46675d42c0`
- 检查文件：`include/lsm/block_cache.h`、`src/block_cache.cpp`。
- 来源仓库无仓库级许可证声明；本批独立编写通用模板实现，不复制来源文件或第三方代码。

## 来源行为观察

- 原实现按 `(file_number, block_offset)` 做 16-byte 键，hash 高位分片，每片独立 LRU/hash table/mutex。
- Lookup 命中需要移动 LRU，因此实际使用独占锁。
- 返回 `shared_ptr<Block>`，条目被驱逐后句柄仍有效。
- 支持 eager/lazy Block 构造，服务于 ReadBlock 与预取路径。
- EvictFile 按 file_number 扫描全部 shard。
- charge 采用 data.size()+64 的估算值。

## 需要从领域实现中剥离的风险点

- shard_bits 参与移位和 `1ULL << bits`，公共接口需要明确上限，避免越界/未定义移位。
- 原 Insert 对超大条目可能先反复驱逐已有条目，再发现单条大于容量并拒收，造成缓存无谓清空。
- 覆盖同 key 条目更新 charge 后，没有重新执行容量上限驱逐流程。
- eager=false 用 nullptr 同时代表“已缓存但未构造”和“未返回句柄”，API 结果不够清晰。
- shared_ptr 的生命周期虽然保护 Block，却未明确保证用户 Value 析构不在 shard mutex 下执行。

## infra 设计

- 提供模板化 `ShardedLRUCache<Key, Value, Hash, KeyEqual>`，不引入 LSM CacheKey 或 Block。
- Handle 为 `shared_ptr<const Value>`，给持有者稳定 pin 与不可变读取。
- Insert 返回 `InsertOutcome{value, disposition}`；容量拒收/索引内存不足时仍把值句柄交还调用方，便于直通 fallback。
- charge 由调用方提供，严格执行分片容量；超大新项先拒收，不驱逐旧项。
- replacement 对新 charge 再次执行容量约束；无法容纳时旧缓存值保持不变。
- 每片独立 LRU + unordered_map + mutex；命中提升 LRU 需要独占锁。
- 遗弃的 LRU Node 通过 list::splice 暂存，Value handle 在锁退出后释放；防止 Value destructor 回调在缓存锁内重入死锁。
- shard_bits 限制为 0..16；小容量时自动降低实际 shard 数，并将容量余数分配给前面的 shard。
- 未引入 lazy factory、Block eager flag、文件号批量驱逐或 Bloom/LSM 领域逻辑。

## 测试内容

- LRU promotion 决定实际 victim。
- 驱逐后旧 handle 继续有效。
- 超大条目不驱逐原缓存项且返回有效 fallback handle。
- 超大 replacement 保持旧缓存值。
- replacement 后旧 handle 仍保留旧 immutable value，新 Lookup 返回新值。
- Erase/Clear 后 pin handle 继续有效，最后一个 handle 释放才析构 Value。
- reentrant Value destructor 在驱逐锁外调用同 Cache 的 Lookup，验证没有锁内析构死锁。
- shard_bits 上限、capacity=0、小容量 shard 数降低。
- 多线程 Lookup/Insert/Erase 压力，TSan 验证。
- 安装 consumer 实际 Insert/Lookup 泛型字符串 Value。

## 范围边界

没有异步加载、lazy construction、LRU-K、CLOCK、TTL、跨 shard 全局 LRU、File EvictIf、缓存统计导出、自动容量估算或 benchmark。若未来需要与 LSM 同样的惰性 raw bytes 构造，可作为单独 factory/payload policy adapter 设计，不进入基础缓存默认接口。
