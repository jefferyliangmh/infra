# P1a 文件系统批次验证记录

日期：2026-12-18。

## 被验证提交

- 仓库：`jefferyliangmh/infra`
- 分支：`extract/p1-filesystem`
- 验证提交：`145284b99f6f349493941fefa12930e1df5a822e`
- GitHub Actions run：<https://github.com/jefferyliangmh/infra/actions/runs/50234474015>
- Workflow：`infra-ci`
- Run conclusion：`success`

## Job 结果

| Job | 结果 | 验证范围 |
|---|---|---|
| Build (Linux GCC) | PASS | clean configure/build/CTest/install/installed consumer |
| Build (Linux Clang) | PASS | clean configure/build/CTest/install/installed consumer |
| Build (Windows MSVC) | PASS | clean configure/build/CTest/install/installed consumer |
| Sanitizers (asan_ubsan) | PASS | 独立 Debug 构建目录、编译和测试 |
| Sanitizers (tsan) | PASS | 独立 Debug 构建目录、编译和测试 |

## 文件系统测试覆盖

`infra_io_tests` 覆盖：

- CreateDirectoryIfMissing 幂等行为。
- OpenWrite truncate/append、Append、WriteAt、Flush、Sync、文件长度。
- Reader 长度快照、EOF 短读和同句柄并发位置读。
- 偏移越界拒绝、并发生产者对同一个 writer 句柄追加。
- Exists/FileSize/RemoveFile/TruncateFile。
- 对已有目标执行 AtomicReplace，确认内容替换。
- CreateHardLink、ListChildren 排序和 SyncDirectory 返回值。
- 缺失文件错误语义与注入的 Sync 失败传播。
- 独占锁冲突返回 busy、释放后可重新获取。

## 安装消费者

GCC、Clang、MSVC 三个平台均完成：
1. 安装 `infra`；
2. 从独立的 `tests/consumer` 工程调用 `find_package(infra CONFIG REQUIRED)`；
3. 链接 `infra::infra`，实际构造 NativeFileSystem；
4. 创建、写入、Sync、读取并删除临时文件；
5. consumer CTest 通过。

## 验证边界

- 本记录只证明上述 SHA 和 workflow 真正执行的任务通过，不构成形式化正确性证明。
- ASan/UBSan 与 TSan 在 Linux GCC runner 上运行；Windows 不在本轮 sanitizer 覆盖内。
- 未验证 macOS、ARM64、Fuzz、长稳 Soak、性能基准和断电物理持久性。
- Windows SyncDirectory 可能明确返回 `not_supported`；这不是等价于 POSIX 目录 fsync 的成功结果。
- Logger/Metrics、RateLimiter、Cache、MPSC、RCU、CRC/Hash 和 Async I/O 不在 P1a 文件系统通过范围。
- 当前仍是开发版；未承诺 ABI 稳定或生产发布。
