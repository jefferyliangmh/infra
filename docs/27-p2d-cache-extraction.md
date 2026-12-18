# P2d 通用 Sharded LRU Cache 提取记录

## 源码审计基线
只读来源 `jefferyliangmh/lsm-tree`，branch `correctness/integrity-gate-20261213b`，commit `66880bc98b778c50e817f3a1df5c0e46675d42c0`。审计 `include/lsm/block_cache.h` 与 `src/block_cache.cpp`。

## 抽取决策
复用分片锁、LRU 顺序、哈希索引、charge 记账、容量驱逐和 shared_ptr 句柄生命周期。新组件模板化 Key/Value，不依赖 LSM Block。

不抽取 `(file_number, block_offset)` 专用 CacheKey、Block 惰性构造、eager 读路径分支、EvictFile、SST 生命周期和固定 charge 规则。

## 实现
Header-only `infra::cache::ShardedLRUCache<Key, Value>`；每片独立容量；以 `shared_ptr<const Value>` 暴露只读句柄；组件不负责 value 构建、大小估算或数据库文件淘汰策略。
