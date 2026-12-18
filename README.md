# infra

面向多项目复用的 **C++23 基础设施组件库**。当前工作分支从 `lsm-tree` 中识别通用机制，在本仓库独立重写、解耦和测试。源仓库是只读参考。

## 当前实现

| 模块 | 内容 | 状态 |
|---|---|---|
| `infra::core` | Error / Result、ByteView、Buffer | 首批验证通过 |
| `infra::memory` | Arena | P0 验证通过 |
| `infra::concurrency` | 有界 ThreadPool | P0 验证通过 |
| `infra::io` | 文件句柄、路径级文件操作、目录操作、进程锁 | P1a 验证通过 |
| `infra::observability` | Logger sinks、Counter、Gauge、Histogram | P1b 验证通过 |
| `infra::execution` | FIFO Token Bucket RateLimiter | P1c 验证通过 |
| `infra::codec` | CRC32C（软件表驱动 + SSE4.2 自动分派） | P2a 验证通过 |
| `infra::hash` | XXH64 单条与批量哈希 | P2b 全矩阵验证通过 |
| `infra::filter` | 内存态 Bloom Filter 构建与并发查询 | P2c 全矩阵验证通过 |
| `infra::cache` | 泛型分片 LRU 缓存 | P2d 全矩阵验证通过 |
| `infra::containers` | PMR 支持的泛型有序 SkipList | P2e 全矩阵与安装 consumer 验证通过 |
| `infra::compression` | 可插拔压缩 Codec Registry 与输出大小策略 | P2f 全矩阵与 GCC/MSVC 安装 consumer 验证通过 |
| `infra::encoding` | 有界字节读写、LE 定宽整数、varint、长度前缀与重启式前缀压缩块 | P2i 全矩阵与 GCC/MSVC 安装 consumer 验证通过 |

P0、P1a、P1b、P1c 已通过 Linux GCC、Linux Clang、Windows MSVC、ASan/UBSan、TSan 和三平台安装 consumer 验收。P2a CRC32C 已通过 Linux GCC、Linux Clang、Windows MSVC、ASan/UBSan、TSan 和三平台安装 consumer 验收，记录见 [P2a 验证报告](docs/21-p2a-validation-record.md)。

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

可单独运行模块测试：`infra_core_tests`、`infra_memory_tests`、`infra_concurrency_tests`、`infra_io_tests`、`infra_observability_tests`、`infra_execution_tests`、`infra_codec_tests`、`infra_hash_tests`、`infra_filter_tests`、`infra_cache_tests`、`infra_containers_tests`、`infra_compression_tests`、`infra_encoding_tests`。

ASan/UBSan 与 TSan 必须使用独立的干净目录，参见 [事务规则](docs/07-transaction-rules.md)。

## 下游集成

```cmake
find_package(infra CONFIG REQUIRED)
target_link_libraries(app PRIVATE infra::infra)
```

也可以按需只链接具体模块 target：`infra::core`、`infra::memory`、`infra::concurrency`、`infra::io`、`infra::observability`、`infra::execution` 、`infra::codec`、`infra::hash`、`infra::filter`、`infra::cache` 、`infra::containers`、`infra::compression` 或 `infra::encoding`。

## 设计规范与提取记录

设计遵循高内聚低耦合、接口隔离、依赖倒置和显式生命周期契约，但不为形式上的模式增加空洞抽象。详见 [设计原则](docs/05-design-principles.md)、[模块架构](docs/06-architecture.md)、[文件系统契约](docs/10-filesystem-contracts.md)、[Observability 契约](docs/13-observability-contracts.md)、[RateLimiter 契约](docs/16-rate-limiter-contracts.md)、[CRC32C 契约](docs/19-crc32c-contracts.md)、[XXH64 契约](docs/22-xxh64-contracts.md)、[Bloom Filter 契约](docs/24-bloom-filter-contracts.md)、[Sharded LRU Cache 契约](docs/26-sharded-lru-cache-contracts.md)、[SkipList 契约](docs/28-skip-list-contracts.md)、[Compression Registry 契约](docs/29-compression-registry-contracts.md)、[Byte Encoding 契约](docs/30-byte-encoding-contracts.md)、[长度前缀字段契约](docs/31-length-delimited-byte-fields.md)、[重启式前缀压缩块契约](docs/32-prefix-compressed-byte-blocks.md)。

源项目构建标准为 C++20；infra 统一采用 C++23。来源仓库无仓库级许可证声明，因此各批次独立重写，不复制源文件或第三方实现。

版本状态：`0.1.0-dev`，不得作为生产稳定依赖。


## P3：跨模块集成、API 稳定性与性能基准

- 跨模块集成测试覆盖 PrefixBlock 编码、Bloom Filter、SkipList、Compression Registry、CRC32C 和 XXH64 的完整数据流。
- API 稳定性审查记录所有权、借用生命周期、异常和并发契约；修正 SkipList 在获取 shared_mutex 时错误声明 noexcept 的接口。
- 可选 Release microbenchmark：配置 `-DINFRA_BUILD_BENCHMARKS=ON`；CI 输出 CSV 风格的 ns/op 与 ops/s 诊断结果，不设置跨机器性能门槛。
- 全矩阵 CI（GCC、Clang、MSVC、ASan/UBSan、TSan）及 GCC/Clang/MSVC 安装 consumer 验证通过。详见 `docs/33-p3-api-stability-and-benchmarks.md`。


## P4：工程治理与发布准备

- 构建配置：使用 `CMakePresets.json` 统一 GCC、Clang、ASan/UBSan、TSan、Benchmark 和静态分析配置。
- 依赖策略：运行时仅依赖 C++23 标准库、CMake Threads 和平台原生 API；不在配置阶段下载依赖。
- 故障注入：通过 PMR 失败资源和 I/O 接口故障替身验证分配失败、写入/刷新/同步失败时的异常传播与状态一致性。
- 静态分析：`cmake --preset analysis` 启用项目维护的 Clang-Tidy 检查集。
- 发布：`v*` 标签触发 Linux/Windows Release 构建、安装 consumer 验证、归档与 SHA-256 校验和，并创建 GitHub Release。发布前按 `release/RELEASE_CHECKLIST.md` 审核。
- 发布策略与复现边界见 [P4 工程治理](docs/35-p4-engineering-governance.md) 和 [CHANGELOG](CHANGELOG.md)。
