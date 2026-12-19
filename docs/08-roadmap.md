# 后续提取路线图

| 阶段 | 组件 | 核心验收 |
|---|---|---|
| P0 已实现 | Error/Result、ByteView/Buffer、Arena、ThreadPool | C++23、多平台、生命周期/并发契约、clean build、sanitizers |
| P1a 已实现 | FileAccess、FileOperations、DirectoryAccess、FileLock | 接口隔离、POSIX/Windows 后端、故障传播、consumer |
| P1b 已实现 | Logger sinks、Counter、Gauge、Histogram | 多 sink 组合、并发回调、错误隔离、relaxed 观测、consumer |
| P1c 已实现 | FIFO Token Bucket RateLimiter | 可控时钟、stop-token 取消、改速唤醒、背压与公平性契约 |
| P2a 已实现 | CRC32C、XXH64、ByteCodec | 参考 oracle、固定字节序、边界/溢出和非法输入 |
| P2b 已实现 | Bloom Filter、Sharded LRU Cache、SkipList | 不可变并发查询、pin 生命周期、eviction、竞争测试和基准 |
| P2c 已实现 | Compression Registry、PrefixBlock | codec 注册/失败隔离、解压输出限制、有界块解析 |
| P3 已实现 | 跨模块集成、Benchmark、Fuzz、Soak、API Compatibility Gate | 组合验证、原始样本、内存/并发错误检测 |
| P4 已实现 | 构建治理、Fault Injection、Static Analysis、Release Automation | presets、依赖策略、clang-tidy、tag release gate |
| P5 已实现 | Trace Context/ScopedSpan、兼容性策略、组合工作负载基准 | 追踪契约、包版本检查、Bloom+SkipList workload |
| P6 已实现 | 下游服务集成、durable file publication、operational lifecycle | 独立安装 consumer、并发编码、压缩/校验、原子发布、恢复读取、错误/取消与资源关闭 |

后续阶段必须基于真实消费需求增加能力。MPSC、RCU、Async I/O、网络/串口/Modbus adapter 不因为路线图出现就自动加入核心库；它们需要独立的所有权模型、错误契约、平台可行性和下游场景验证。
