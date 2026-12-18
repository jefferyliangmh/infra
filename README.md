# infra

面向多项目复用的 **C++23 基础设施组件库**。当前工作分支从 `lsm-tree` 中识别通用机制，在本仓库独立重写、解耦和测试。源仓库是只读参考。

## 当前实现

| 模块 | 内容 | 状态 |
|---|---|---|
| `infra::core` | Error / Result、ByteView、Buffer | 首批验证通过 |
| `infra::memory` | Arena | P0 验证通过 |
| `infra::concurrency` | 有界 ThreadPool | P0 验证通过 |
| `infra::io` | 文件句柄、路径级文件操作、目录操作、进程锁 | P1a 验证通过 |
| `infra::observability` | Logger sinks、Counter、Gauge、Histogram、W3C traceparent context | P1b/P5 验证中 |
| `infra::execution` | FIFO Token Bucket RateLimiter | P1c 验证通过 |
| `infra::codec` | CRC32C（软件表驱动 + SSE4.2 自动分派） | P2a 验证通过 |
| `infra::hash` | XXH64 单条与批量哈希 | P2b 全矩阵验证通过 |
| `infra::filter` | 内存态 Bloom Filter 构建与并发查询 | P2c 全矩阵验证通过 |
| `infra::cache` | 泛型分片 LRU 缓存 | P2d 全矩阵验证通过 |
| `infra::containers` | PMR 支持的泛型有序 SkipList | P2e 全矩阵与安装 consumer 验证通过 |
| `infra::compression` | 可插拔压缩 Codec Registry 与输出大小策略 | P2f 全矩阵与 GCC/MSVC 安装 consumer 验证通过 |
| `infra::encoding` | 有界字节读写、LE 定宽整数、varint、长度前缀与重启式前缀压缩块 | P2i 全矩阵与 GCC/MSVC 安装 consumer 验证通过 |

## 技术要求

- 唯一标准：C++23；CMake 3.25+。
- 使用 `std::expected`、`std::move_only_function`、`std::jthread`、`std::stop_token`、`std::span`。
- 不承诺跨编译器 ABI；先保证源码兼容策略。
- 不引入 LSM DB / WAL / MANIFEST / SSTable 领域依赖。

## 构建与测试

```bash
cmake -E rm -rf build
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

可单独运行模块测试：`infra_core_tests`、`infra_memory_tests`、`infra_concurrency_tests`、`infra_io_tests`、`infra_observability_tests`、`infra_trace_context_tests`、`infra_execution_tests`、`infra_codec_tests`、`infra_hash_tests`、`infra_filter_tests`、`infra_cache_tests`、`infra_containers_tests`、`infra_compression_tests`、`infra_encoding_tests`。

ASan/UBSan 与 TSan 必须使用独立的干净目录，参见 [事务规则](docs/07-transaction-rules.md)。

## 下游集成

```cmake
find_package(infra 0.1 CONFIG REQUIRED)
target_link_libraries(app PRIVATE infra::infra)
```

也可以按需只链接具体模块 target：`infra::core`、`infra::memory`、`infra::concurrency`、`infra::io`、`infra::observability`、`infra::execution` 、`infra::codec`、`infra::hash`、`infra::filter`、`infra::cache` 、`infra::containers`、`infra::compression` 或 `infra::encoding`。

## 设计规范与提取记录

设计遵循高内聚低耦合、接口隔离、依赖倒置和显式生命周期契约，但不为形式上的模式增加空洞抽象。详见 [设计原则](docs/05-design-principles.md)、[模块架构](docs/06-architecture.md)、[Observability 契约](docs/13-observability-contracts.md)、[P5 可观测性](docs/36-p5-observability-and-trace-context.md)、[P5 兼容性与工作负载基准](docs/37-p5-compatibility-and-workload-benchmarks.md)。

## P3：跨模块集成、API 稳定性与性能基准

跨模块集成测试覆盖编码、Bloom Filter、SkipList、Compression Registry、CRC32C 和 XXH64 数据流。API 稳定性审查记录所有权、借用生命周期、异常和并发契约。

## P4：工程治理与发布准备

构建 presets、依赖策略、故障注入、Clang-Tidy 和 tag-only release automation 见 `docs/35-p4-engineering-governance.md`。

## P5：生产可观测性、兼容性与真实工作负载

- 增加无分配的 W3C traceparent v00 解析/格式化值类型，不引入随机数策略或 telemetry SDK 依赖。
- 安装 consumer 验证 CMake SameMajorVersion 兼容规则，确保 0.x 包拒绝 1.0 请求。
- 增加 Bloom Filter + SkipList 组合读路径基准，覆盖多数据规模和命中率，支持原始样本 CSV。
- 不宣称跨机器绝对性能可比，也不把合成读路径描述成完整生产数据库工作负载。
