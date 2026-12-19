# P1 文件系统提取实施记录

## 源码审计基线

- 来源：`jefferyliangmh/lsm-tree`
- 分支：`correctness/integrity-gate-20261213b`
- SHA：`66880bc98b778c50e817f3a1df5c0e46675d42c0`
- 只读检查文件：`include/lsm/env.h`、`src/env_posix.cpp`、`src/env_win.cpp`、`include/lsm/buffered_writable_file.h`。
- 来源仓库无仓库级许可证声明；本批独立编写，不复制源文件或第三方代码。

## 本批新增

- `IFileAccess`：打开只读、截断写、追加写句柄。
- `IReadableFile`：快照长度与并发 positional read。
- `IWritableFile`：同句柄串行化 WriteAt/Append/Flush/Sync/Size。
- `IFileOperations`：Exists/FileSize/Remove/Truncate/AtomicReplace/HardLink。
- `IDirectoryAccess`：CreateDirectory/ListChildren/SyncDirectory。
- `IFileLockProvider` 和 RAII `IFileLock`。
- POSIX 与 Windows 独立平台源文件；公共头文件无平台宏或原生句柄。

## 设计决定

1. 不照搬一个大型 Env 接口；按文件句柄、路径级文件元数据、目录和锁拆分 ISP facets。
2. 采用 `std::filesystem::path` 作为路径参数，不把 LSM 路径编码转换函数带进 infra。
3. 文件句柄采用同步 positional I/O；异步 I/O 另批设计。
4. Writer 每句柄串行化，reader 可并发 positional read；不同 writer 句柄的追加不承诺原子协作。
5. Flush 与 Sync 明确分离；writer 析构不隐式 Sync。
6. AtomicReplace 保证同卷/同文件系统原子可见性，不暗示目录项已掉电持久化。
7. Windows 目录 Flush 不支持时返回显式 not_supported；权限错误必须失败关闭。
8. FileLock 通过 RAII 持有句柄，busy 是可识别的独立错误。

## 验收

- 独立目标 `infra_io_tests` 通过。
- 覆盖 EOF/短读、并发位置读、偏移写、溢出拒绝、并发追加、Flush/Sync、路径存在性/长度/删除/截断、替换已有目标、硬链接、目录枚举/同步、锁冲突与显式释放。
- 用注入的 writer 验证 Sync 错误会完整向上传播。
- GCC、Clang、MSVC C++23；ASan/UBSan、TSan；三个平台安装 consumer 均通过。

验证 commit：`145284b99f6f349493941fefa12930e1df5a822e`。
GitHub Actions：<https://github.com/jefferyliangmh/infra/actions/runs/50234474015>。
详细 job 和验证范围见 [P1 验证记录](12-p1-validation-record.md)。

## 集成回归加固

- Linux `OpenRead` 对 FIFO 使用 nonblocking open 后再检查 regular-file 类型，避免在 `open()` 阶段无限等待 writer。
- POSIX/Windows `OpenWrite` 都拒绝未知 `WriteMode` 值，且在触碰目标路径之前返回 `invalid_argument`。
- 集成测试补充 reader 长度快照、hard-link 同 inode 可见性、锁显式 Release 幂等性与 FIFO 非阻塞拒绝。
- 本轮合并验证范围以 Linux x86_64 GCC/Clang、Windows x86_64 MSVC 为准；不纳入 ARM 平台。
