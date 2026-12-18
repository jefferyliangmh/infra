# infra

面向多项目复用的 **C++23 基础设施组件库**。当前工作分支从 `lsm-tree` 中识别通用机制，在本仓库独立重写、解耦和测试。源仓库是只读参考。

## 当前实现

| 模块 | 内容 | 状态 |
|---|---|---|
| `infra::core` | Error / Result、ByteView、Buffer | 首版实现，跨平台 CI 通过 |
| `infra::memory` | Arena | 首版实现，跨平台 CI 通过 |
| `infra::concurrency` | 有界 ThreadPool | 首版实现，跨平台 CI 通过 |
| `infra::io` | 文件系统与平台后端 | 设计中 |
| `infra::observability` | Logger / Metrics | 计划中 |
| `infra::cache` | 泛型分片缓存 | 计划中 |
| `infra::codec` | CRC32C / Hash / ByteCodec | 计划中 |
| `infra::execution` | RateLimiter 等执行原语 | 计划中 |

首批实现已通过 Linux GCC、Linux Clang、Windows MSVC、ASan/UBSan、TSan，以及三平台安装包 consumer 验收。具体 SHA 和 job 记录见 [验证记录](docs/09-validation-record.md)。当前仍是开发版，不是稳定 ABI。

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

可单独运行模块测试：

```bash
ctest --test-dir build -R infra_core_tests --output-on-failure
ctest --test-dir build -R infra_memory_tests --output-on-failure
ctest --test-dir build -R infra_concurrency_tests --output-on-failure
```

ASan/UBSan 与 TSan 必须使用独立的干净目录，参见 [事务规则](docs/07-transaction-rules.md)。

## 下游集成

```cmake
find_package(infra CONFIG REQUIRED)
target_link_libraries(app PRIVATE infra::infra)
```

也可以按需只链接 `infra::core`、`infra::memory` 或 `infra::concurrency`。

## 设计规范与提取记录

设计遵循高内聚低耦合、接口隔离、依赖倒置和显式生命周期契约，但不为形式上的模式增加空洞抽象。详见 [设计原则](docs/05-design-principles.md)、[模块架构](docs/06-architecture.md)、[源码审计](docs/00-source-audit.md)、[组件契约](docs/01-component-contracts.md)、[提取台账](docs/02-extraction-ledger.md)、[实施计划](docs/03-implementation-plan.md) 和 [C++23 策略](docs/04-cpp23-support.md)。

源项目构建标准为 C++20；infra 统一采用 C++23。来源仓库无仓库级许可证声明，因此首批只独立重写，不复制源文件或第三方实现。

版本状态：`0.1.0-dev`，不得作为生产稳定依赖。
