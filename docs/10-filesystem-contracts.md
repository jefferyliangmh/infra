# 文件系统组件契约

本模块把路径命名空间、打开的文件句柄、目录操作和进程间锁拆成独立能力面。调用方只依赖自己实际需要的接口，不通过一个巨大的 `IFileSystem` 抽象获得全部方法。

## 1. 模块边界

| 接口 | 职责 |
|---|---|
| `IFileAccess` | 创建只读句柄、创建/追加可写句柄 |
| `IReadableFile` | 按偏移读取与打开时的长度快照 |
| `IWritableFile` | 按偏移写入、追加、Flush、Sync |
| `IFileOperations` | 文件存在性、长度、删除、截断、原子替换、硬链接 |
| `IDirectoryAccess` | 创建目录、枚举直接子项、同步目录项 |
| `IFileLockProvider` | 非阻塞获取独占进程间锁 |
| `IFileLock` | RAII 锁所有权与显式 Release |

`NativeFileSystem` 仅是平台装配对象，同时实现这些能力接口。业务模块接收窄接口引用，不应依赖具体 NativeFileSystem 类型。

## 2. 路径和错误

- API 使用 `std::filesystem::path`，由调用方按目标平台的 native path 规则构造路径。NativeFileSystem 的 OpenRead/OpenWrite 只接受 regular file；特殊文件（如 FIFO）返回 `Errc::invalid_argument`。Linux OpenRead 在检查类型前以 nonblocking 方式打开，避免因 FIFO 缺少 writer 而阻塞。
- 文件不存在由 `Errc::not_found` 表示；存在性查询返回 `Result<bool>`，权限/I/O 错误不会被吞成 false。
- 权限拒绝、锁冲突、平台不支持、偏移越界分别使用独立错误码。
- Error 同时保留诊断文本和系统 `std::error_code`；上层不得只看文本做错误分支。
- ListChildren 返回直接子项名称，按字典序排序；失败不返回部分列表。

## 3. Reader 契约

- 打开时快照文件长度；`Size()` 返回该快照。
- `ReadAt(offset, destination)` 最多读取 destination.size() 字节，返回实际字节数；0 表示 EOF。
- 同一 reader 支持多个线程并发 `ReadAt`，读请求相互独立。
- 如果文件在 reader 打开后被其它句柄截断，读取仍可能提前短读；不得把短读直接解释为数据损坏。

## 4. Writer 契约

- 每个 writer 句柄内部串行化 WriteAt、Append、Flush、Sync 和 Size。
- Append 只保证同一句柄内的追加顺序；两个独立打开的 append writer 不承诺跨句柄原子追加。
- OpenWrite(truncate) 会截断现有文件；OpenWrite(append) 保留数据并将逻辑追加偏移初始化为打开时长度。未知 `WriteMode` 枚举值返回 `Errc::invalid_argument`，不会打开或修改目标文件。
- POSIX/Windows 同步 writer、Linux io_uring/Windows IOCP backend state 与公共异步文件 wrapper，均在文件创建/截断前准备所需的 C++ 所有权对象；这些对象分配失败不会创建新文件或清空旧文件。Linux fixed-file 容量也在 `O_CREAT` 前检查。
- 该保证只覆盖库自身的 wrapper/control-block/backend-state 分配失败，不把文件系统操作伪装成事务：打开后发生的设备/文件系统错误，或截断之后的耐久性同步错误，仍可能留下平台定义的文件系统状态；调用方应检查并按业务恢复策略处理。
- WriteAt/Append 会循环处理短写，直到全部写完或遇到错误。错误时可能已有前缀写入；接口不承诺回滚。
- Flush 只排空组件用户态缓冲到 OS，不承诺稳定存储；当前 NativeFileSystem 不做额外用户态缓冲，因此 Flush 是 no-op。
- Sync 请求同步文件数据和所需元数据（POSIX fsync / Windows FlushFileBuffers）。它是持久性请求，不承诺绕过设备固件不诚实的写缓存。
- Writer 析构只关闭句柄，不自动 Sync；调用者必须显式处理 Sync 错误。

## 5. 路径级操作

- AtomicReplace 对同一文件系统/卷内文件执行原子可见性替换；跨设备操作失败，不复制回退。
- 原子替换与掉电持久性是两件事。调用者需要在替换后显式 SyncDirectory；跨目录替换需要考虑源、目标两个父目录的持久化。
- `PublishFileAtomically` 把上述顺序固定下来，但依赖 `IFileAccess`、`IFileOperations`、`IDirectoryAccess` 三个窄接口，不把协议方法加进 `IWritableFile` 或 `NativeFileSystem`。它先同步暂存文件并关闭句柄，再原子替换；替换前失败不改写目标。替换成功后目录同步失败会返回错误，并说明内容已经可见。`DirectoryDurability::best_effort` 接受 `not_supported`；`required` 将其作为耐久性降级错误。
- TruncateFile 先执行平台截断，再请求 fsync/FlushFileBuffers。若截断成功而后续耐久性同步失败，函数会返回错误，但不会回滚已经改变的文件长度；错误返回不等于文件内容未变。
- CreateHardLink 只建立第二个目录项，要求同卷/文件系统支持；不支持或跨卷失败应由上层明确回退复制。
- RemoveFile 不递归，不接受目录。

## 6. 目录同步能力

`SyncDirectory` 返回 `DirectorySyncResult::synced` 或 `not_supported`：

- POSIX 后端打开目录句柄并 fsync；成功返回 synced。
- Windows 后端尝试用可写目录句柄调用 FlushFileBuffers。只有明确的 ERROR_INVALID_FUNCTION / ERROR_NOT_SUPPORTED 才返回 not_supported。
- 无法打开目录句柄、ACL 拒绝、其它 I/O 错误必须作为 Error 传播，不能当作“不支持”。
- not_supported 不等于成功持久化；上层必须按自己的 durability policy 决定是否接受降级。

## 7. 文件锁生命周期

- AcquireExclusive 先准备 RAII 锁对象，再创建/打开 lock file 并非阻塞地获取整个文件的独占锁；锁对象分配 OOM 不会创建新锁文件。
- 已被其它持有者锁定时返回 Errc::busy；不会无限等待。
- 锁对象拥有底层句柄。显式 Release 可观察解锁/关闭错误；析构提供 best-effort 兜底。FileLogSink 同样在打开日志文件前准备 Sink/shared ownership，避免 OOM 后留下新建日志文件。
- lock file 本身不会自动删除，避免删除路径与等待进程打开同一 lock file 时产生锁对象分裂。
- 锁对象的显式 Release/析构由单一所有者线程负责；不应并发释放同一个锁对象。

## 8. 线程安全等级

| 组件 | 等级 | 说明 |
|---|---|---|
| NativeFileSystem 的路径方法 | Thread-safe | 实例无可变共享状态；相同路径的并发操作仍由 OS 竞态规则决定 |
| IReadableFile | Concurrent-read | 同一句柄可并发按偏移读取 |
| IWritableFile | Thread-safe per handle | 同一句柄的操作内部串行；不同句柄无共享追加协调 |
| IFileLock | Thread-confined release | 一个所有者负责 Release/析构 |
| IDirectoryAccess | Thread-safe | 各请求独立；目录枚举不是跨时刻一致快照 |

## 9. 不在本批范围内

异步 I/O、内存映射、目录递归删除、符号链接策略、文件 watcher、权限/ACL 配置、预分配、直接 I/O、跨卷复制、目录树原子发布和硬实时持久性承诺暂不提供。它们必须按真实调用需求单独设计。


## 10. Crash consistency and durable replacement protocol

For a single-file replacement that must preserve the previous complete version
until the replacement is published, use a staging file in the destination
directory (and therefore on the same filesystem/volume):

1. Create/truncate the staging file and write the complete framed payload.
2. Call `Sync()` on the staging file and propagate any error. Close the staging
   writer before publishing when practical.
3. Call `AtomicReplace(stage, destination)`. Do not implement a cross-volume
   copy-and-delete fallback; the atomic contract is same-filesystem/volume only.
4. Call `SyncDirectory(destination.parent_path())`. If source and destination
   are in different directories on the same filesystem, also sync the source
   parent directory because the rename removes the source directory entry.
5. Treat `DirectorySyncResult::not_supported` as an explicit durability
   downgrade, not as success. The application must either reject the commit or
   apply a documented weaker durability policy.

The expected recovery states are:

- Before replacement: the destination remains the previous complete version;
  an unreferenced staging file may remain and can be removed during recovery.
- After replacement but before successful destination-directory sync: the new
  version is visible to live processes, but the post-power-loss namespace
  outcome is not guaranteed by this interface.
- After file Sync, AtomicReplace, and successful parent-directory Sync: the
  library has issued the platform durability requests in the required order.
  This is the strongest guarantee exposed here, not a promise against dishonest
  device caches, controller/firmware bugs, remote filesystem semantics,
  hypervisor behavior, or hardware failure.

Platform notes:

- Linux uses `fsync(file)`, same-filesystem `rename()`, and
  `fsync(parent-directory)`. A filesystem may reject directory fsync; the
  backend reports `not_supported` only for explicitly recognized unsupported
  errors and propagates other failures.
- Windows uses `FlushFileBuffers(file)` and
  `MoveFileExW(..., MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)`.
  Directory `FlushFileBuffers` is attempted; a documented unsupported result
  is returned as `not_supported`. A successful file flush and write-through
  rename are not a universal hardware power-loss guarantee.
- Network filesystems, container overlay filesystems, virtual disks, and
  storage devices with volatile write caches require deployment-specific
  validation. The library does not claim uniform crash durability across them.

A child-process termination/reopen test validates application-level transaction
ordering and resource cleanup after process exit. It is not a power-cut test:
only VM/device power interruption or an equivalent storage fault-injection
environment can establish post-power-loss behavior for a particular deployment.
