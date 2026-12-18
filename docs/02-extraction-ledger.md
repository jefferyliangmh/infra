# 提取台账

## 已实现

| 组件 | 来源 | infra 产物 | 状态 |
|---|---|---|---|
| Error / Result | include/lsm/status.h | include/infra/core/error.hpp | P0 CI 通过 |
| ByteView | include/lsm/slice.h | include/infra/core/byte_view.hpp | P0 CI 通过 |
| Buffer | Slice 借用语义配套 | include/infra/core/buffer.hpp | P0 CI 通过 |
| Arena | include/lsm/arena.h | include/infra/memory/arena.hpp | P0 CI 通过 |
| ThreadPool | include/lsm/util/thread_pool.h + src/util/thread_pool.cpp | include/infra/concurrency/thread_pool.hpp | P0 CI 通过 |
| File handles | include/lsm/env.h / env_posix.cpp / env_win.cpp | include/infra/io/file*.hpp | P1a CI 通过 |
| Directory operations | include/lsm/env.h / env_posix.cpp / env_win.cpp | include/infra/io/directory_access.hpp | P1a CI 通过 |
| Process lock | include/lsm/env.h / env_posix.cpp / env_win.cpp | include/infra/io/file_lock.hpp | P1a CI 通过 |
| Logger | include/lsm/logger.h / options.h / db.cpp | include/infra/observability/logger.hpp | P1b CI 通过 |
| Metrics primitives | include/lsm/metrics.h / src/metrics.cpp | include/infra/observability/metrics.hpp | P1b CI 通过 |
| RateLimiter | include/lsm/rate_limiter.h | include/infra/execution/rate_limiter.hpp | P1c CI 通过 |
| CRC32C | include/lsm/crc32c.h / src/crc32c_hw_sse42.cpp | include/infra/codec/crc32c.hpp / src/codec/crc32c.cpp | P2a CI 通过 |
| XXH64 | include/lsm/hash_avx2.h | include/infra/codec/xxh64.hpp / src/codec/xxh64.cpp | P2b CI 通过 |
| ByteCodec | include/lsm/block.h / src/block.cpp（Varint32） | include/infra/codec/byte_codec.hpp / src/codec/byte_codec.cpp | P2c CI 通过 |
| Sharded LRU Cache | include/lsm/block_cache.h / src/block_cache.cpp | include/infra/cache/sharded_lru_cache.hpp | P2d 实现候选，待 CI |

P1a 文件系统提交：`145284b99f6f349493941fefa12930e1df5a822e`，Actions run `50234474015` 通过。
P1b observability 最终代码提交：`0d5c2cd99cc354378702f2259c3f9c470a9014f2`，Actions run `50235474077` 通过。
P1c RateLimiter 最终代码提交：`c4e81374ad0a743b4165838d13a79b2898009e0d`，Actions run `50236999680` 通过；详见 [P1c 验证记录](18-p1c-validation-record.md)。
P2a CRC32C 最终代码提交：`02963b57a8c20662b634befd41a08976993f1690`，Actions run `50238371890` 通过；详见 [P2a 验证记录](21-p2a-validation-record.md)。
P2b XXH64 最终代码提交：`068ce97e418643d38d9571eee7847542f22fd738`，Actions run `50239522494` 通过；详见 [P2b 验证记录](24-p2b-validation-record.md)。
P2c ByteCodec 最终代码提交：`0b0405a039b6849c47e3972e746ea6745784105b`，Actions run `50241380701` 通过；详见 [P2c 验证记录](27-p2c-validation-record.md)。

## 接口隔离与平台差异

- 文件句柄、路径级操作、目录操作、进程锁独立为不同接口面。
- POSIX 与 Windows 的文件同步和目录同步不作等价保证；Windows 明确返回 `not_supported` 的目录同步降级状态。
- Logger sink 独立负责输出端并发；Metrics 只作 relaxed 原子观测，不承担业务正确性同步。
- RateLimiter 把纯令牌桶状态与线程安全等待门面分开；FIFO、取消、改速唤醒与部分令牌不退款均有契约。

## P2a CRC32C 的边界

- CRC32C 是错误检测码，不是密码学 MAC；不负责业务格式的字段布局。
- 软件路径与硬件路径使用同一初值/最终异或语义；硬件仅在 CPUID 确认 SSE4.2 后启用。
- 后端选择由函数局部 static 一次确定，不暴露运行期 Configure 或环境变量状态。
- CRC32C 不包含 xxHash/Bloom 专用逻辑，不依赖 LSM 的 WAL/SST 类型。

## P2b XXH64 的边界

- 只提取完整的 XXH64 scalar digest；不导出 BloomHash、NoFinalMix 中间状态或 Bloom 专用批量处理接口。
- seed 是显式 API 参数；word 按 little-endian 解码，结果不依赖主机本机字节序。
- ByteView 为借用视图；调用同步读取，不保留数据。
- XXH64 是非加密型哈希，不应用作密码认证或 MAC。
- SIMD batch adapter 如有实际性能需求，再独立设计、benchmark 并证明与标量结果逐位一致。

## P2c ByteCodec 的边界

- Reader/Writer 仅借用输入/输出 span，不拥有或扩容底层缓冲。
- 固定宽度整数统一 little-endian；Varint32/64 使用 canonical unsigned LEB128。
- Reader 遇到截断、溢出、超长或非最短 varint 时不推进游标；长度前缀连同完整 payload 一起预检。
- Writer 在写入前检查总容量；容量不足时不改输出字节和游标。
- 不承载 Block entry、restart array、SST trailer 等数据库专用布局。

## P2d Sharded LRU Cache 的边界

- Key/Value 类型均由消费项目提供；键的 Hash/Equal 必须稳定且 noexcept。
- Cache 持有 `shared_ptr<const Value>`；Lookup 返回 pin handle，erase/evict 后已返回句柄仍有效。
- charge 是调用方提供的字节记账值；分片独立容量，超出所在 shard 容量时返回未缓存的 handle，不驱逐已有条目。
- replacement 先考虑新 charge 与可用容量；无法容纳的替换保持原缓存项不变。
- value 析构在驱逐/删除/替换的 shard 锁外执行，避免回调重入造成死锁。
- Clear 逐 shard 清除，不保证跨 shard 原子快照；对象销毁不能与公开方法并发。

## 后续
- MPSC：参考模型、内存序、ABA 与节点回收。
- RCU：domain/TLS/线程退出/延迟回收。
- Async I/O：buffer ownership、cancel、wait-error 收割和 shutdown 矩阵。

## 提取流水线

固定 source SHA → 阅读源代码/历史设计/正确性文档 → 写领域无关契约 → 独立参考测试 → infra 重写 → clean build → 单测/并发/Sanitizer/平台 CI → 评审注释和契约 → 更新台账。未通过当前 HEAD 证据不得标记 PASS。
