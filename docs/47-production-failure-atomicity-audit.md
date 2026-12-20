# 生产级失败原子性与资源获取审查记录

## 1. 审查基线

- 仓库：`jefferyliangmh/infra`
- 分支：`integration/p6-cross-platform-production`
- 审查起点：`7b26c0904094f7a786c326882d799ccd95e50c0d`
- 本记录对应的代码审查提交：`0656cf8c01ab00295b23c2e3ee87ebf3978323dd`
- 平台范围：Linux x86_64（GCC/Clang）、Windows x64（MSVC）；不包含 macOS/ARM。

本轮重点不是普通功能路径，而是检查“外部副作用发生后，函数是否还需要执行可能失败的 C++ 分配/构造”，以及失败时已获取的 fd/HANDLE、锁、注册槽、内核资源是否由 RAII 或明确回滚路径拥有。

## 2. 已确认并修复的问题

| 位置 | 原有危险顺序 | 修复 |
|---|---|---|
| POSIX `NativeFileSystem::OpenWrite` | 打开/创建或截断文件后再分配 Writer wrapper | 先分配 wrapper，再 open/fstat，最后执行 truncate |
| Windows `NativeFileSystem::OpenWrite` | 打开句柄后才分配 Writer wrapper，截断前仍有分配失败点 | 先分配 wrapper；用 OPEN_ALWAYS 打开，验证后才 SetEndOfFile |
| Linux io_uring `OpenWrite` | `O_CREAT`/ftruncate 后再分配 FileState/shared ownership | 先分配 FileState/control block；在创建前预检 fixed-file 表容量 |
| Windows IOCP `OpenFile` | CreateFileW/IOCP 关联/截断后再分配 WindowsFileState | 先分配状态对象，句柄立即交给 staged state RAII 管理，分配完成后才做截断 |
| `NativeAsyncIoService::Create` | ring/IOCP 初始化、注册资源和启动线程后才分配公共 Service wrapper | 公共 Service wrapper 在平台 backend 初始化前准备完成；后续只移动 shared_ptr |
| `NativeAsyncIoService::OpenWrite` | backend 截断完成后再分配公共 NativeAsyncFile wrapper/control block | 公共 wrapper/control block 在调用 backend 前准备完成 |
| `FileLogSink::Open` | fopen/_wfopen 创建/打开日志后再分配 Sink/shared control block | 先准备 Sink 和 shared ownership，再打开文件 |
| POSIX/Windows `AcquireExclusive` | 创建/打开锁文件并尝试 OS 锁后才分配 RAII 锁 wrapper | 先分配锁对象，再 open/CreateFileW 并获取锁 |
| Linux fixed-file 容量满 | O_CREAT 后才发现 fixed-file 表没有空槽 | 在 O_CREAT 前检查容量，避免 queue_full 失败留下新空文件 |

Windows IOCP 部分 worker 启动失败时，统一清理函数会停止/唤醒并 join 已启动 worker、清空已 join 的线程对象、关闭 port 并标记 backend 为已清理；新增启动首个 worker 后注入失败的 Windows 回归测试，确保 backend 析构再次调用 Shutdown 不会向失效 port 投递。
以上路径都保留了失败时的 fd/HANDLE RAII 关闭。Linux multishot provided-buffer pool 的初始化也经过检查：先 reserve 元数据容量，再分配/填充 buffer；pool/stream 注册失败会从表中摘除、释放 buf ring 与已分配 buffer。IOCP worker 与 io_uring dispatcher 部分初始化失败会停止并 join 已启动线程，再回收后端资源。

## 3. 新增故障注入/回归测试

测试专用 failpoint 位于 `src/platform/open_failure_injection.hpp`，只在 `INFRA_BUILD_TESTS` 构建中启用；正常生产构建中的检查恒为 false，不增加对外 API。

- 同步 POSIX/Windows OpenWrite：注入 Writer wrapper 分配失败；验证既有文件内容不变、缺失文件仍不存在。
- 原生异步服务创建：注入公共 Service wrapper 分配失败，验证失败发生在 ring/IOCP backend 初始化之前。
- Windows IOCP：在第一个 completion worker 启动后注入下一个 worker 启动失败，验证已启动 worker 被 join、port 被回收，backend 再次 Shutdown/析构安全。
- 原生异步 OpenWrite：分别注入公共 wrapper 与 backend FileState 分配失败；验证既有文件仍为原内容、缺失路径不被创建。
- FileLogSink::Open：注入 Sink/shared ownership 分配失败；验证既有日志内容不变、缺失日志不被创建。
- AcquireExclusive：注入 RAII lock wrapper 分配失败；验证缺失 lock path 不被创建。
- Linux io_uring：fixed-file 表占满时 OpenWrite 返回 queue_full，断言第二个目标路径仍不存在；释放首个句柄后可复用槽位。

## 4. 其他错误边界与残余限制

- `TruncateFile` 的 OS 截断和后续 fsync/FlushFileBuffers 不是事务。若截断已成功而耐久性同步失败，返回错误但不回滚文件长度；接口和文档已明确说明。
- `WriteAt`/Append/日志写入都可能在返回错误前产生部分输出；调用方不能把错误等价为零副作用，也不能盲目重试整个业务记录。需要 framing/checksum/recovery 的上层协议必须自行实现。
- `AtomicReplace` 的命名空间原子性与掉电耐久性分离；必须按文件 Sync、同卷替换、父目录 Sync 的顺序使用，且部署级 power-loss 测试不能由普通 CI 代替。
- 该轮消除了已识别的 C++ wrapper/backend-state/control-block OOM 后置分配窗口，并预检了确定性的 fixed-file 容量失败；它不承诺对磁盘故障、设备断连、只读重挂载、网络文件系统或系统调用已部分完成后的每种 OS 错误提供跨平台事务回滚。

## 5. 验证记录

只将本记录对应代码提交 SHA 的实际 CI 结果记为证据；不得使用旧提交 CI 代替。Linux GCC/Clang、required Linux io_uring、ASan/UBSan、TSan、Clang-Tidy、Soak、Fuzz、API compatibility、benchmark、release package 的状态以该 SHA 的 GitHub Actions jobs 为准。Windows MSVC/API compatibility/release package 未完成时，必须保留为未完成，不得标记为通过。
