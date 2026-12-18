# 后续提取路线图

| 阶段 | 组件 | 核心验收 |
|---|---|---|
| P0 已实现 | Error/Result、ByteView/Buffer、Arena、ThreadPool | C++23、多平台、生命周期/并发契约、clean build、sanitizers |
| P1a 已实现 | FileAccess、FileOperations、DirectoryAccess、FileLock | 接口隔离、POSIX/Windows 后端、故障传播、consumer |
| P1b 已实现 | Logger sinks、Counter、Gauge、Histogram | 多 sink 组合、并发回调、错误隔离、relaxed 观测、consumer |
| P1c 当前 | RateLimiter | 可控时钟、stop-token 取消、明确 burst/backpressure/fairness |
| P2 | CRC32C、Hash、ByteCodec、Sharded Cache | 独立 oracle、性能基准、句柄生命周期 |
| P3 | MPSC、Snapshot/RCU、Async I/O | 模型测试、内存序审查、buffer 生命周期与关闭矩阵 |
| P4 | 跨项目组合与迁移 | 独立 consumer、示例项目、安装和版本策略 |

RateLimiter 需避免简单 sleep polling；应把可取消等待、动态调速的唤醒延迟与公平性写入契约，并以可注入单调时钟进行确定性测试。MPSC/RCU/Async I/O 必须完成模型、确定性交错、错误路径和资源回收测试后才进入实现。跨项目以 database、network service、serial/Modbus 示例验证，infra 不依赖消费它的项目。
