# XXH64 组件契约

## 范围

`infra::hash::XXH64` 是 XXH64 非密码学哈希算法的通用实现。它只负责把一段字节和可选 seed 映射为 64 位值；不负责 Bloom 位图、过滤器策略、持久化格式、key 编码或密钥管理。

## API

- `Compute(ByteView, seed=0)`：计算单段数据。
- `ComputeBatch(span<const ByteView>, span<uint64_t>, seed=0)`：对每个输入独立计算；输出长度不足时只写入两者较短长度，不越界。
- 输入是借用视图；调用期间必须保持底层字节存储有效且不被并发修改。
- 不保存输入、不分配内存、不抛异常；所有接口无状态，可并发调用。
- 输入按 XXH64 规范的小端字节序读取；在大端机器上结果仍与标准实现一致。

## 算法兼容性

- 标准 XXH64 64-bit 输出；seed 作为算法输入。
- 素数常量和 round / merge / avalanche 顺序属于算法定义，不得为局部优化而改变。
- 空输入、任意长度和非对齐输入均合法。
- XXH64 是非密码学哈希，不应用于密码、MAC、签名或恶意输入防护。

## 批量接口边界

批量接口保持最小职责：同一个 seed，对每个 ByteView 调用相同算法。它不负责线程调度、并行化、CPU 特性配置或隐式分配。调用者可在上层自行分块和并行。

## 后续 SIMD 决策

原 LSM 的 AVX2 路径只对 4 个 key 的最终 avalanche 阶段做并行；主体仍逐 key 标量计算。该路径不作为首版公共契约。只有在独立 benchmark 证明目标 workload 有稳定收益，并且 GCC/Clang/MSVC 的运行时探测、编译隔离、旧 CPU 回退和 sanitizer 覆盖齐全后，才考虑加入可选后端。

## 验收

- XXH64 官方已知向量。
- 0/1/4/8/31/32/33/64 字节等边界和非对齐输入。
- seed 行为、批量与单条一致性、输出 span 短于输入时的边界行为。
- 多线程并发调用。
- Linux GCC/Clang、Windows MSVC、ASan/UBSan、TSan 和安装 consumer。
