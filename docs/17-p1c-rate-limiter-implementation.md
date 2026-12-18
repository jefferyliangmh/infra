# P1c RateLimiter 提取实施记录

## 源码审计基线

- 来源：`jefferyliangmh/lsm-tree`
- 分支：`correctness/integrity-gate-20261213b`
- SHA：`66880bc98b778c50e817f3a1df5c0e46675d42c0`
- 只读检查文件：`include/lsm/rate_limiter.h`
- 来源仓库无仓库级许可证声明；本批独立编写，不复制源文件或第三方实现。

## 来源行为观察

来源组件是字节令牌桶：速率为 bytes/s，0 表示不限速；burst capacity 是 100ms 配额并设 4KiB 下限；令牌由 steady_clock 流逝时间线性补充；大请求分段扣减。原实现用最多 10ms 的短睡眠片轮询，以感知 SetRate 变化；多个请求依赖 mutex 串行化，但没有明确 FIFO waiter 契约。

## infra 设计

- `BasicTokenBucket<Clock>` 提供不加锁的令牌桶状态和显式时间点；ManualClock 可确定性测试补充、突发上限和改速。
- `RateLimiter` 在外层使用 mutex + FIFO waiter list + stop-aware condition_variable_any。
- 取消会移除 waiter；已扣减的部分令牌不退还。
- `SetRate` 更新速率、generation 并通知所有等待者，不需要周期性轮询。
- `TryAcquire` 不允许绕过已排队的 blocking waiter。
- 大请求会按 burst capacity 分段消耗；FIFO 对队首大请求提供防饥饿，但会让后续小请求发生 head-of-line blocking。
- rate=0 时排队请求按 FIFO 放行。
- `infra::execution` 是独立 CMake interface target，只依赖 core 和 Threads，不需要平台后端。

## 测试与验收

- ManualClock：初始空桶、线性补充、burst cap、重新设速与 unlimited。
- unlimited Acquire/TryAcquire。
- SetRate(0) 唤醒等待请求；从低速上调后等待请求按新速率完成。
- stop_token 取消和 waiter 移除。
- FIFO 队首阻塞：后续小请求不得使用部分补充的令牌越队；取消队首后后续请求能继续。
- TryAcquire 不越过 pending waiter。
- 安装 consumer 实际构造 RateLimiter 并调用 Acquire/TryAcquire。

最终代码提交：`c4e81374ad0a743b4165838d13a79b2898009e0d`。
GitHub Actions：<https://github.com/jefferyliangmh/infra/actions/runs/50236999680>。
