# P1b Observability 批次验证记录

日期：2026-12-18。

## 被验证提交

- 仓库：`jefferyliangmh/infra`
- 分支：`extract/p1-observability`
- 验证提交：`0d5c2cd99cc354378702f2259c3f9c470a9014f2`
- GitHub Actions run：<https://github.com/jefferyliangmh/infra/actions/runs/50235474077>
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

## Observability 测试覆盖

`infra_observability_tests` 覆盖：

- Logger 最低日志级别过滤与运行期调整。
- Callback sink 多线程调用。
- 一个 sink 失败/抛异常时仍继续调用后续 sink，并把首个错误返回调用方。
- FileLogSink 追加记录、Flush、打开失败错误传播与关闭生命周期。
- Counter 多生产者并发累加、quiescent Reset。
- Gauge Set/Add/Value。
- Histogram 桶边界、overflow 桶、snapshot 与 Reset。

## 安装消费者

GCC、Clang、MSVC 三个平台均完成安装后的独立 consumer：
- `find_package(infra CONFIG REQUIRED)`
- 链接 `infra::infra`（包含独立 `infra::observability` target）
- 实际构造 CallbackLogSink/Logger，写一条日志
- 实际使用 Counter 与 Histogram
- consumer 编译、链接和 CTest 运行通过

## 验证边界

- 本记录只证明上述 SHA 和 workflow 真正执行的任务通过，不构成形式化正确性证明。
- ASan/UBSan 与 TSan 在 Linux GCC runner 上运行；Windows 不在本轮 sanitizer 覆盖内。
- 未验证 macOS、ARM64、Fuzz、长稳 Soak、性能基准和 exporter/网络上报。
- Logger 文件 Flush 是 C stdio flush，不承诺稳定存储；没有提供 fsync 日志语义。
- Histogram Snapshot 字段间允许瞬时不一致；Reset 要求 quiescent boundary。
- RateLimiter、Cache、MPSC、RCU、CRC/Hash 和 Async I/O 不在本批通过范围。
- 当前仍是开发版；未承诺 ABI 稳定或生产发布。
