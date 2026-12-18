# 首批提取验证记录

日期：2026-12-18。

## 被验证的实现提交

- 仓库：`jefferyliangmh/infra`
- 分支：`extract/p0-core-memory-concurrency`
- 实现提交：`a65ddcda4627768ae789f78b648eea5a31267c3f`
- GitHub Actions run：<https://github.com/jefferyliangmh/infra/actions/runs/50224209624>
- Workflow：`infra-ci`
- Run conclusion：`success`

## Job 结果

| Job | 结果 | 验证内容 |
|---|---|---|
| Build (Linux GCC) | PASS | 干净构建、CTest、安装包、独立 consumer configure/build/test |
| Build (Linux Clang) | PASS | 干净构建、CTest、安装包、独立 consumer configure/build/test |
| Build (Windows MSVC) | PASS | 干净构建、CTest、安装包、独立 consumer configure/build/test |
| Sanitizers (asan_ubsan) | PASS | 独立 Debug 构建目录，ASan/UBSan 编译和 CTest |
| Sanitizers (tsan) | PASS | 独立 Debug 构建目录，TSan 编译和 CTest |

## 测试目标

- `infra_core_tests`：Error/Result、ByteView、Buffer。
- `infra_memory_tests`：Arena 分配、对齐、溢出、Reset。
- `infra_concurrency_tests`：线程池 drain、异常回调、有界队列、stop_token 提交取消、自我死锁防护、cancel_pending、多生产者并发提交。
- `infra_basic_smoke`：本地基础组合示例。
- `infra_consumer_smoke`：安装后由独立 CMake 工程 `find_package(infra CONFIG REQUIRED)`、链接 `infra::infra` 并运行。

## 验证边界

- 本记录只证明以上 SHA 与 workflow 实际执行的步骤通过，不构成形式化正确性证明。
- 本轮未做性能基准、长稳 Soak、Fuzz、macOS 或 ARM64 验证。
- ASan/UBSan 与 TSan 仅在 Linux GCC runner 上运行；Windows 是 MSVC 构建/测试，不代表 Windows sanitizer 覆盖。
- FileSystem、RateLimiter、MPSC、RCU、Cache、Async I/O 尚未实现，不在本轮通过范围。
- 通过 CI 不代表 ABI 已稳定，也不代表已达到生产发布状态。

后续仅文档发生变化时，仍以最新 branch commit 对应的 Actions run 作为仓库 HEAD 的验收记录；这里保留本批初始实现 SHA 的可复核证据。
