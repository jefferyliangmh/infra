# infra

面向多项目复用的 **C++23 基础设施组件库**。当前工作分支从 `lsm-tree` 中识别通用机制，在本仓库独立重写、解耦和测试。源仓库是只读参考。

## 当前实现

| 模块 | 内容 | 状态 |
|---|---|---|
| `infra::core` | Error / Result、ByteView、Buffer | 首批验证通过 |
| `infra::memory` | Arena | P0 验证通过 |
| `infra::concurrency` | 有界 ThreadPool | P0 验证通过 |
| `infra::io` | 文件句柄、路径级文件操作、目录操作、进程锁 | P1a 验证通过 |
| `infra::observability` | Logger sinks、Counter、Gauge、Histogram、W3C trace context、RAII spans | P1b/P5 验证通过 |
| `infra::execution` | FIFO Token Bucket RateLimiter | P1c 验证通过 |
| `infra::codec` | CRC32C（软件表驱动 + SSE4.2 自动分派） | P2a 验证通过 |
| `infra::hash` | XXH64 单条与批量哈希 | P2a 验证通过 |
| `infra::filter` | 内存态 Bloom Filter 构建与并发查询 | P2b 验证通过 |
| `infra::cache` | 泛型分片 LRU 缓存 | P2b 验证通过 |
| `infra::containers` | PMR 支持的泛型有序 SkipList | P2b 验证通过 |
| `infra::compression` | 可插拔压缩 Codec Registry 与输出大小策略 | P2c 验证通过 |
| `infra::encoding` | 有界字节读写、LE 定宽整数、varint、长度前缀与前缀压缩块 | P2c 验证通过 |

## 技术要求

- 唯一标准：C++23；CMake 3.25+。
- 不承诺跨编译器 ABI；当前预 1.0 源码兼容边界见 API compatibility policy。
- 不引入 LSM DB / WAL / MANIFEST / SSTable 领域依赖。

## 构建与测试

```bash
cmake -E rm -rf build
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

新增集成目标：`infra_service_integration`。完整模块测试目标仍可单独执行。

## 下游集成

```cmake
find_package(infra 0.1 CONFIG REQUIRED)
target_link_libraries(app PRIVATE infra::infra)
```

`examples/service_integration.cpp` 是完整的下游服务组合示例，覆盖并发任务、速率控制、追踪/日志/指标、编码、压缩、校验、原子文件发布、恢复读取及索引重建。P6 installed consumer 会从安装包构建并运行同一示例。

## P5/P6：生产与跨项目集成

- TraceContext 和 ScopedSpan 提供显式 span 上下文、RAII 生命周期和同步 sink fan-out。
- CMake SameMajorVersion 包版本规则由安装 consumer 验证。
- Bloom Filter + SkipList 组合基准覆盖多规模和命中率。
- P6 service integration 演示应用侧协议封装、durable file publication 和组件生命周期；应用协议与服务策略不进入 infra 核心库。
