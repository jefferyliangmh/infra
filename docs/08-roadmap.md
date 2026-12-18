# 后续提取路线图

| 阶段 | 组件 | 核心验收 |
|---|---|---|
| P0 当前 | Error/Result、ByteView/Buffer、Arena、ThreadPool | C++23、多平台、生命周期/并发契约、clean build、sanitizers |
| P1 | FileSystem、FileLock、Logger、Metrics、RateLimiter | 接口隔离、平台能力矩阵、故障注入 |
| P2 | CRC32C、Hash、ByteCodec、Sharded Cache | 独立 oracle、性能基准、句柄生命周期 |
| P3 | MPSC、Snapshot/RCU、Async I/O | 模型测试、内存序审查、buffer 生命周期与关闭矩阵 |
| P4 | 跨项目组合与迁移 | 独立 consumer、示例项目、安装和版本策略 |

FileSystem 先拆读、写、锁、目录同步、原子替换等能力，不建万能 Env。纯算法与 CPU dispatch 分离。Cache 对外暴露可持有句柄，淘汰不能使已发出的 value 失效。MPSC/RCU/Async I/O 必须完成模型、确定性交错、错误路径和资源回收测试后才进入实现。跨项目以 database、network service、serial/Modbus 示例验证，infra 不依赖消费它的项目。
