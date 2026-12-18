# 后续提取路线图

| 阶段 | 组件 | 核心验收 |
|---|---|---|
| P0 已实现 | Error/Result、ByteView/Buffer、Arena、ThreadPool | C++23、多平台、生命周期/并发契约、clean build、sanitizers |
| P1a 已实现 | FileAccess、FileOperations、DirectoryAccess、FileLock | 接口隔离、POSIX/Windows 后端、故障传播、consumer |
| P1b 已实现 | Logger sinks、Counter、Gauge、Histogram | 多 sink 组合、并发回调、错误隔离、relaxed 观测、consumer |
| P1c 已实现 | FIFO Token Bucket RateLimiter | 可控时钟、stop-token 取消、改速唤醒、背压与公平性契约 |
| P2a 已实现 | CRC32C（软件查表 + SSE4.2 runtime dispatch） | 独立逐位 oracle、流式 Extend、边界/并发、三平台 consumer |
| P2b 已实现 | XXH64 | 上游 sanity vectors、seed、little-endian、边界/并发、consumer |
| P2c 当前 | ByteCodec | 有界 ByteReader/Writer、固定/变长整数、溢出和非法输入 |
| P2d 后续 | Sharded Cache | handle pin 生命周期、eviction 模型、竞争测试和基准 |
| P2c 后续 | Sharded Cache | handle pin 生命周期、eviction 模型、竞争测试和基准 |
| P3 | MPSC、Snapshot/RCU、Async I/O | 模型测试、内存序审查、buffer 生命周期与关闭矩阵 |
| P4 | 跨项目组合与迁移 | 独立 consumer、示例项目、安装和版本策略 |

RateLimiter 使用 FIFO 排队和 condition_variable 的 stop-aware timed wait，避免短周期 sleep polling。FIFO 会带来队首大请求阻塞小请求的取舍，契约与测试已明确。P2a CRC32C 和 P2b XXH64 均已独立通过；P2c 将设计有界 ByteReader/Writer，明确 little-endian、varint、缓冲区生命周期与溢出/非法输入；P2d 再评估缓存的句柄 pin/eviction 模型。MPSC/RCU/Async I/O 必须完成模型、确定性交错、错误路径和资源回收测试后才进入实现。跨项目以 database、network service、serial/Modbus 示例验证，infra 不依赖消费它的项目。
