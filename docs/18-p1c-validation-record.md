# P1c RateLimiter 批次验证记录

日期：2026-12-18。

## 被验证提交

- 仓库：`jefferyliangmh/infra`
- 分支：`extract/p1-execution`
- 验证提交：`c4e81374ad0a743b4165838d13a79b2898009e0d`
- GitHub Actions run：<https://github.com/jefferyliangmh/infra/actions/runs/50236999680>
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

## 专项测试覆盖

`infra_execution_tests` 覆盖：

- ManualClock 初始令牌为 0。
- 按时间线性补充及 burst capacity 上限。
- 手动改变速率后按新速率继续补充。
- rate=0 unlimited 模式。
- RateLimiter 的非阻塞 unlimited TryAcquire。
- 等待请求在 SetRate(0) 后被唤醒。
- 从低速提升速率后等待请求按新速率被唤醒。
- stop_token 取消会移除 waiter 并返回 cancelled。
- 队首大请求未完成时，后续小请求不能越队；取消队首后后续请求成功。
- TryAcquire 在 blocking waiter 存在时不能绕过队列。

## 安装消费者

GCC、Clang、MSVC 三个平台均完成安装后的独立 consumer：
- `find_package(infra CONFIG REQUIRED)`
- 链接 `infra::infra`（聚合 target 传递包含 `infra::execution`）
- 实际创建 unlimited RateLimiter，运行 Acquire/TryAcquire
- consumer 编译、链接和 CTest 运行通过

## 验证边界

- 本记录只证明上述 SHA 和 workflow 真正执行的任务通过，不构成形式化正确性证明。
- ASan/UBSan 和 TSan 在 Linux GCC runner 上运行；Windows 不在本轮 sanitizer 覆盖内。
- 未验证 macOS、ARM64、Fuzz、长稳 Soak、性能基准和高争用公平性压力。
- FIFO 保证以请求成功入队的顺序为准，不等于线程启动调用的时间顺序；它会引入队首阻塞。
- 部分令牌在取消后不退还。
- 当前仍是开发版；未承诺 ABI 稳定或生产发布。
