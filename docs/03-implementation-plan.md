# 实施计划与依赖顺序

## 已完成阶段（P0–P7）

| 阶段 | 交付内容 | 主要验收 |
|---|---|---|
| P0–P2 | 基础类型、内存、执行、文件系统、观测、限速、Hash/Codec/Filter/Cache/Containers | GCC/Clang/MSVC、生命周期、oracle、sanitizers |
| P3–P4 | 编码块、公共 API、工程治理 | API manifest、fault injection、静态分析、依赖策略 |
| P5–P6 | Tracing、生产集成、Linux/Windows x64/ARM64 | consumer、业务 workload、Fuzz/Soak/Release |
| P7 | MPSC、SnapshotStore、ThreadPool AsyncIoService | 确定性交错、共享快照 pin、请求 ownership、drain |

## P8：Native Async I/O 与 Epoch/QSBR

### Native Async I/O

1. 以单独 infra::native_async_io target 和 NativeAsyncIoService API 增加原生后端，不改变 P7 portable AsyncIoService。
2. Linux 使用 liburing/io_uring；Windows 使用 overlapped file handles + IOCP。
3. 每个请求持有 buffer/file-state/OVERLAPPED，直到原始 I/O completion；取消确认不能替代终态 completion。
4. 队列深度有界、提交错误可见、shutdown drain、跨 service handle 误用拒绝。
5. 完整测试覆盖真实 backend；Linux host 若禁止 io_uring，普通矩阵显式 SKIP，但专门 required job 必须证明 runner 真正支持 io_uring。

### Epoch/QSBR

1. 每条 reader thread 显式注册 participant，按 thread-affinity 使用。
2. Enter/Guard 嵌套，最外层退出报告 quiescent。
3. Retire 将对象放入待回收队列并推进 epoch；Collect 只在所有旧 epoch 读者 quiescent 后回调。
4. Synchronize 建立 grace-period 屏障；超时和本线程自等待检测。
5. callback 要求 noexcept，且在内部 mutex 外执行；reader 注册/退出、跨线程误用和长时间 reader 造成的回收延迟均测试。

### Build / CI matrix

- Linux x86_64 GCC/Clang，Linux ARM64 GCC：安装 liburing-dev + pkg-config，并运行 native io_uring tests。
- Windows x86_64/ARM64 MSVC：编译与执行 IOCP tests。
- ASan/UBSan、TSan、Clang-Tidy、installed package consumers、API gate、Fuzz、Soak、benchmark、四架构 packages。
- Linux required native job 不可将 io_uring 不可用误判成功。

### 明确边界

当前 io_uring/IOCP 实现覆盖常用 regular-file read/write/append/fsync、取消请求、完成分派和 drain；未实现 fixed buffers/files、SQPOLL、multishot、zero-copy、direct I/O 与 IOCP batching。上述扩展需要另行 profile/benchmark 论证。

EpochDomain 是 mutex-backed retire/collect 的 epoch/QSBR 风格回收域；reader fast path 使用 per-participant atomic epoch announce，但全套 API 不声称 lock-free。Participant thread-affinity、RAII guard 和显式 quiescent 是调用契约。

项目仍为 0.x，不承诺稳定 ABI。PR 保持 Draft，不自动合并默认分支。
