# P11-B：Bloom / Hash 性能与兼容性联合优化计划

## 1. 目标与边界

本阶段继续 P11 上游替换实验，以 RocksDB 11.14.0 为存储组件基线，并将 Boost.Beast/Asio、oneTBB 保留为后续独立评估域。目标不是复制上游 API，而是通过同一语义边界运行上游测试与基准，判断 infra 组件是否可替代、差距来自算法还是集成层。

本阶段范围：Bloom Filter、XXH64、CRC32C，以及其测试、序列化和性能测量。不得修改 lsm-tree；不得把 RocksDB 私有类型泄漏到 infra 公共 API；不得为了性能牺牲无假阴性、跨端序或线程安全保证。

## 2. 已有证据与当前判断

### 2.1 21 轮正式对照（当前实现）

P11 RocksDB v11.14.0 当前实现对照已在 Linux x64 完整运行。PR head 为 `d33aca870ba229c13fcd30747a8742f4d4756adf`，GitHub Actions 使用的 PR merge snapshot 为 `a292949aff171335c39e2b0b261cd647274e9a64`。对应 workflow run 为 `51511676577`，原始 artifact 为 `17737503997`。

测试与样本完整性：

- 未修改的 RocksDB 上游 Bloom 26/26、DB Bloom 112/112、CRC32C 8/8、Hash 16/16，合计 162/162。
- infra 本地 hash/filter/RocksDB adapter 测试 3/3 通过；Release adapter、性能工具及未修改的 RocksDB `db_bench` 构建成功。
- Bloom primitive 与 DB workload 各有 42 行数据，RocksDB 与 infra 各 21 轮，轮号均完整覆盖 0–20。
- 21 轮中所有正查询均命中，false negative 均为 0。
- 环境：Ubuntu 24.04、GCC 13.3.0、Intel Xeon 6973P-C（Linux x86-64 runner）。Bloom 100k keys / 100k negative queries；DB workload 50k keys / 50k queries。

Bloom primitive 汇总（耗时 ms；空间/误判为计数）。每格为 median / p95：

| 指标 | RocksDB | infra adapter |
|---|---:|---:|
| 构建 | 1.369 / 1.413 | 2.718 / 2.882 |
| 负查询 | 0.450 / 0.472 | 2.436 / 2.613 |
| 正查询 | 0.488 / 0.503 | 1.709 / 1.817 |
| filter 大小（B） | 123,781 | 123,792 |
| 假阳性数 / 率 | 1,044 / 1.044% | 821 / 0.821% |
| 假阴性数 | 0 | 0 |

DB workload 汇总（耗时 ms；每格为 median / p95）：

| 指标 | RocksDB | infra adapter |
|---|---:|---:|
| 写入 + Flush | 91.901 / 100.508 | 91.035 / 109.605 |
| 命中读取 | 86.550 / 88.769 | 87.073 / 87.656 |
| 未命中读取 | 13.317 / 13.666 | 14.455 / 14.813 |
| SST 大小（B） | 7,224,074 | 7,224,124 |
| 假阳性数 / 率 | 522 / 1.044% | 406 / 0.812% |

**测量口径警示（本轮数据不可作为延迟验收基线）：** 后续复核发现，本轮 Bloom primitive 每轮在建过滤器后固定先测负查询、再测正查询；构建刚访问过的正样本 key 更热，负样本 key 未得到同等预热。DB workload 还存在四项偏差：未命中 key 的拼接/分配位于计时区间；hit 循环每次创建新的 `std::string actual`，读取 128 字节 value 时反复分配，而 miss 结果通常为空字符串；每次成功的 `DB::Put/Get` 都通过 `Require(condition, "..." + status.ToString())` 构造诊断字符串（C++ 在 condition 为真时仍先求值函数实参）；命中与未命中固定按同一顺序测量。故本表中的 DB 写入、命中和未命中时延，以及 Bloom 正/负查询时延，均不可作为性能验收结论。FP/FN 计数、filter/SST 大小仍可用于正确性/空间观察；Bloom build 时间不受上述查询阶段偏差直接影响，但仍应随修正后的整轮基准重测。

修正候选已覆盖这些问题：Bloom 与 DB 查询 key 均在计时前准备；miss key 与 hit key 使用等长前缀；DB 复用预留容量的结果字符串；成功路径不构造诊断字符串，错误文本只在失败分支生成；预热对按 key 交替 last-touch；四轮平衡矩阵独立交叉 policy 执行顺序与 query 顺序，并将 `query_order` 写入 CSV。P11 校验脚本逐轮断言两个矩阵。新 artifact 成功前，历史表格只保留为原始观测记录，不用于比较优劣。

上述数据只代表该 runner、编译器和 workload，不外推为跨机器结论。所有原始轮次、环境及分布数据保存在 artifact `17737503997`。

### 2.2 早期参考基线

较早提交 `6c1cb0d8abd1ee35e8b528a1ad5c95cc0105aab1`（run `51508601983`，artifact `17736154464`）只运行了 5 轮 Bloom primitive、3 轮 DB workload；上游四组测试同样通过 162/162。该数据仅作为早期参考，正式比较以本节 21 轮结果为准，不能将两个轮数不同、实现版本不同的结果混为同一基线。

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


### 3.4 探测循环热路径

当前查询和构建循环在每次 probe 都计算 `position % bit_count`。P11 的平衡 21 轮对照（100k positive / 100k negative）显示，在该 Linux x86-64 runner 上 infra Bloom 负查询中位数为 2.720 ms，而 RocksDB 为 0.497 ms；正查询分别为 1.844 ms 和 0.524 ms。该差距需要优先排查整数除法与探测数据访问，而不是直接改 cache layout。

本轮候选优化将每个 bit position 拆为 `word_index` 与 `bit_offset`。起点和 delta 的 word 归约在进入 probe loop 前完成；循环内通过 bit-offset 进位、word-step 加法和至多一次 word-count 回绕，精确实现原有的模 `bit_count` 递推。此变换不改变任何 probe bit、hash id、Bloom payload 或持久化兼容语义。

验收要求：

- 对多个 64 对齐的 bit_count、legacy/current delta、边界起点和最多 30 个 probe，逐 probe 对照旧 `(position + delta) % bit_count` 参考实现。
- 同一 P11 平衡策略、相同 key 数和固定输入，比较修改前后的 21 轮中位数、p95、原始样本和 CPU 环境。
- 若负查询改善而正查询无回归，再检查 builder 构建耗时；不能只以查询吞吐判断整体得失。
- 如果整数除法移出循环仍无法解释剩余差距，再用采样 profile 区分 XXH64、adapter 虚调用、随机位图访问和 Bloom probe 本身。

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

- 热路径优化候选：用 word-index/bit-offset cursor 将每 probe 的运行时 `% bit_count` 移出循环；数学上保持完全相同的 probe 序列。候选提交后须通过逐位等价性质测试和同机 21 轮 P11 对照，当前不提前宣称性能收益。

- 验证状态：新提交由 CI 执行；未完成的任务不计为通过。
