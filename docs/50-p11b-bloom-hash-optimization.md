# P11-B：Bloom / Hash 性能与兼容性联合优化计划

## 1. 目标与边界

本阶段继续 P11 上游替换实验，以 RocksDB 11.14.0 为存储组件基线，并将 Boost.Beast/Asio、oneTBB 保留为后续独立评估域。目标不是复制上游 API，而是通过同一语义边界运行上游测试与基准，判断 infra 组件是否可替代、差距来自算法还是集成层。

本阶段范围：Bloom Filter、XXH64、CRC32C，以及其测试、序列化和性能测量。不得修改 lsm-tree；不得把 RocksDB 私有类型泄漏到 infra 公共 API；不得为了性能牺牲无假阴性、跨端序或线程安全保证。

## 2. 已有证据与当前判断

P11 RocksDB v11.14.0 Linux x64 工作流已完成一轮替换验证。此前记录的结果：上游 Bloom/DB Bloom/CRC32C/Hash 测试共 162 项通过；infra adapter 测试及 Release 基准成功。基准显示 infra Bloom 空间接近 RocksDB，假阳性率较低，但独立负查询和正查询慢于 RocksDB；数据库工作负载接近但读取略慢。

这些结果是特定 runner、编译器、参数和工作负载下的观察，不构成跨机器性能结论。必须以原始 artifact、完整日志、commit SHA 和环境元数据为证据。

## 3. Bloom 算法审查与决策

当前序列化格式 v2 / hash id 1 表示 XXH64 + 现有双重哈希映射。构建和查询共享 BloomProbeDelta，位数向上对齐到 64 的倍数，查询/构建使用 % bit_count。

### 3.1 探测周期问题

旧版 hash id 1 使用非零双重哈希步长，但非零步长不保证探测位置不重复。完整周期长度为 `bit_count / gcd(delta, bit_count)`。例如 `bit_count=64, delta=64` 时周期只有 1；仅依赖非零条件是不够的。

本库当前位数始终向上对齐到 64 的倍数，且 `probe_count` 最大为 30。新算法 hash id 2 将旧步长最低位置 1（`delta | 1`），使步长成为奇数。设 `bit_count=64*m`，对任意奇数步长有 `gcd(delta, 64*m)=gcd(delta, m) <= m`，因此周期至少为 64，严格大于最大探测次数 30。由此可保证同一 key 的所有探测位互不重复，而不必执行成本更高的完整互质步长搜索。

奇数步长不一定与整个 bit_count 互质。例如 `bit_count=192, delta=3` 的周期是 64，而非 192；这仍足以容纳最多 30 次探测。测试必须同时验证这一边界，避免把“前 probe_count 个位置不重复”错误扩大成“遍历完整 bitset”。

实现约束：

- hash id 1 永久保持旧版非零 delta 语义，用于读取、查询和重新序列化历史过滤器。
- 新 builder 使用 hash id 2，构建与查询均采用 `BloomProbeDeltaOdd(hash) = BloomProbeDelta(hash) | 1`。
- 新旧映射共用现有 v2 header；通过 header 中的 hash id 区分算法，不改变 header 长度或旧数据布局。
- 为保持公开 `BloomFilter` 类型的对象尺寸、成员布局和旧头文件内联访问兼容，反序列化的 legacy filter 只在私有 `words_` 向量末尾附加内部哨兵；查询与序列化识别该哨兵，但不会将其写入位图 payload。
- 性质测试覆盖偶数步长退化、奇数但不互质的案例、64 对齐的不同 bit_count，以及最多 30 次实际位置的唯一性。

### 3.2 格式兼容

任何改变探测映射、块布局、hash 算法或范围映射的实现必须使用新的 hash/algorithm id 或格式版本。v2/hash id 1 的读取语义永久保持；本批新映射使用同一 v2 header 的 hash id 2，读取端按 id 选择旧/新探测步长。新格式必须明确记录参数、校验和及边界。不得以当前算法读取旧过滤器，也不得在损坏或未知格式时返回确定不存在。

### 3.3 测试矩阵

至少覆盖 key 数量 1e4/1e5/1e6（资源允许时 1e7）、bits/key 6/8/10/12/14、key 长度 8/16/32/64/128/变长、命中/未命中、顺序/随机查询、单线程/多线程、构建/查询/序列化/反序列化。记录实际 bytes、bits/key、probe count、假阳性数/率、假阴性数、吞吐和延迟分位数。每组固定 seed 并保留原始 CSV。

## 4. XXH64 优化

XXH64 输出必须与 xxHash 官方向量逐字节兼容。短输入、32-byte 主循环、尾部 8/4/1-byte、非对齐输入和不同 seed 均需覆盖。允许使用 memcpy 读取本机整数，并在大端主机执行 byteswap；禁止未对齐指针强转解引用和违反严格别名规则。

批量 SIMD 是独立优化：先测 scalar Compute 与 ComputeBatch，再考虑 ISA 专用实现及运行时分派。不得提高全库最低 ISA。所有向量实现与 scalar oracle 差分测试。

## 5. CRC32C 优化

保留标准 Castagnoli 语义、Extend 分段续算、独立逐位 oracle、SSE4.2 运行时分派和软件回退。ARM CRC32 指令路径仅在工具链、运行时 feature 检测、跨编译及实际 ARM runner 均具备验证条件时实施；不能在 x86 runner 上把 ARM 路径标记为通过。记录后端实际选择。

## 6. Benchmark 口径

基准必须：

- 在计时区间外生成输入和查询 key；明确是否包含哈希、分配、序列化和适配器调用。

- 预热双方实现，交替/随机化执行顺序。

- 至少 21 轮，报告 median、p95、min/max 与原始样本；正式比较建议 101 轮。

- 分离 build、positive lookup、negative lookup、serialize、deserialize。

- 固定并输出 compiler/version、build type、CPU、OS、commit、参数、seed。

- 报告 bytes/key、FP 数和 FP rate；零假阴性必须作为硬性断言。

- 不将单一 runner 的时延绝对值泛化为产品结论。允许使用 perf counters，但缺失时明确标注。

## 7. 本批集中实施顺序

1. 完成并验证 XXH64 endian-safe memcpy 读取；空 ByteView 明确返回标准空输入向量。

2. 增加 Bloom 探测周期性质测试，证明奇数步长与最多 30 次探测之间的关系。

3. 引入 hash id 2 奇数步长；保留 hash id 1 的历史解码、查询和重新序列化测试。

4. 将 Bloom primitive 与 DB workload 对照基准提高到至少 21 轮，保留每轮原始 CSV、环境元数据及 median/p95/min/max 汇总。

5. 保存通用 Release benchmark workflow 的原始 CSV artifact，便于跨提交复核。

6. 审查 CRC32C 后端矩阵；有 ARM runner 才实施并验收 ARM 硬件后端。

7. 一次性运行 Linux Release/Debug、ASan/UBSan、TSan、Fuzz、上游 RocksDB 测试和 benchmark。文档/脚本变更不触发完整编译；仅在代码变更后运行相关测试。

8. Windows/MSVC 在合并前执行完整平台验证；Linux 结果不得代替 Windows 结果。

## 8. 验收门槛

- correctness：官方向量与 oracle 全通过；Bloom 零假阴性；损坏/未知格式拒绝或按明确安全策略处理。

- compatibility：旧格式可读，格式变更有版本/id，旧数据回归测试。

- performance：在同一机器、同一构建和同一输入下对照 RocksDB；报告中位数、p95、原始样本及空间/FP。

- portability：Linux GCC/Clang；Windows MSVC 合并前验证；ARM 仅在真实 ARM 环境验证。

- maintainability：公共 API 不暴露上游私有类型；依赖可选；注释、契约、示例和错误语义一致。

## 9. 本次实施记录

- 已实施：XXH64 的 32/64-bit little-endian 读取改为 memcpy + 大端 byteswap。此改动避免未对齐解引用，保持输入字节序语义；性能收益尚待基准验证。

- 本批实施：Bloom 新建过滤器使用 v2/hash id 2 奇数步长；v2/hash id 1 保留原始查询语义并可原样重新序列化。新增周期性质和旧格式兼容测试；legacy 映射使用私有 words 向量末尾的内部哨兵，不增加对象成员、不改变探测次数和序列化 payload。

- 本批实施：XXH64 空 ByteView 显式走标准空输入结果路径，避免 Clang 静态分析将空 span 路径传播到 memcpy。

- 尚未实施：cache-local 新格式、SIMD XXH64、ARM CRC32。它们分别需要独立的持久化版本、运行时 ISA 分派或真实 ARM 硬件验证。

- 验证状态：新提交由 CI 执行；未完成的任务不计为通过。
