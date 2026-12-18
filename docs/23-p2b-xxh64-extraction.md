# P2b XXH64 提取记录

## 源码审计

来源仓库 `jefferyliangmh/lsm-tree`，只读基线：
`correctness/integrity-gate-20261213b` @ `66880bc98b778c50e817f3a1df5c0e46675d42c0`。

相关文件：
- `include/lsm/hash_avx2.h`：XXH64 标量算法、NoFinalMix、AVX2 收尾、批量调度、运行时后端配置混合在同一头文件。
- `src/hash_avx2_msvc.cpp`：MSVC 专用 AVX2 编译单元。
- `tests/test_hash_avx2.cpp`：标量与 AVX2 一致性。
- `include/lsm/bloom.h`：Bloom 双哈希探测、位图布局和学习型前缀包装。

## 本批取舍

- 只提取通用 XXH64 算法，不抽取 Bloom filter 和 FilterPolicy。
- 不复制 LSM 源码；在 infra 中独立实现，并采用显式小端读取，避免原实现直接 memcpy 依赖主机字节序。
- 不提供可变全局 Configure、环境变量后端覆盖或运行时 CPU 全局状态。
- `ComputeBatch` 保持同步、无分配、无隐式线程调度；短输出安全地只写入可容纳的元素。
- 暂不纳入 AVX2。原实现只向量化收尾混淆，收益需要以独立 benchmark 证实后再决定。
- Bloom 的位图编码、FastMod、LRNB 学习型前缀和层级调优都属于 LSM 特定语义。

## 测试与验收

包含 XXH64 标准向量、seed、边界/非对齐输入、批量对单条一致、多线程调用。跨平台构建、sanitizer 和安装 consumer 由 CI 门禁验证。
