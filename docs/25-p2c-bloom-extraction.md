# P2c Bloom Filter 提取记录

## 源码审计基线

只读来源：`jefferyliangmh/lsm-tree`，branch
`correctness/integrity-gate-20261213b`，commit
`66880bc98b778c50e817f3a1df5c0e46675d42c0`。

审计文件：
- `include/lsm/bloom.h`
- `include/lsm/filter_policy.h`

## 抽取决策

可复用的通用机制是 Bloom 的构建、双哈希探测和只读查询。新模块依赖 `infra::hash`，只提供内存态 API，不复制 LSM 源码。

不抽取 SST 持久化字节布局、LRNB 前缀包装、FilterPolicy、自适应遥测和数据库读路径预取。原格式有逐字节兼容要求，必须留在 LSM 层，避免把历史格式固化为通用库 ABI。

原实现的 AVX2 批量哈希不是 Bloom 算法必需部分；新 builder 先提供无隐式并行的 AddBatch。后续 SIMD 仍由 hash 模块独立 benchmark 决策。

## 实现内容

- `infra::filter::BloomFilterBuilder`：单写者，可添加 key、预计算 hash 或批量 key。
- `infra::filter::BloomFilter`：Finish 后不可变、可并发查询。
- 空 filter 保守放行；bits_per_key 和 probe count 有界；分配大小检查溢出。
