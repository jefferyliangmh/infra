# RateLimiter 组件契约

## 职责与单位

`infra::execution` 提供字节速率限制能力，不了解 flush、compaction、WAL、SST 或任何特定业务任务。RateLimiter 只管理配额，不管理 I/O，也不创建后台线程。速率单位是 bytes per second，0 表示不限速。

## BasicTokenBucket

`BasicTokenBucket<Clock>` 是不加锁的令牌桶状态机；调用者提供单调递增时间点，可用 ManualClock 做确定性测试。

- 初始令牌数为 0，不预充满 burst。
- burst capacity = `max(4096, rate / 10)`，即 100ms 配额并设 4KiB 下限。
- 令牌按流逝时间 × rate 线性补充，并限制在 burst capacity 内。补充按整数纳秒累计，不足 1 字节的余数留到下一次；`uint64` 全范围内都不会因为浮点舍入超过 burst。
- `TryAcquire` 是全量预留；令牌不足时不扣减。
- `ConsumeAvailable` 消耗当前可用的整数令牌，最多不超过请求数。
- `TimeUntilAvailable` 返回估算等待时间，至少 50µs；它不是精确调度 SLA。
- BasicTokenBucket 不加锁，不可多线程并发访问；它不是同步原语。

## Acquire 与 FIFO

- 多线程可并发调用；请求按成功进入内部等待队列的顺序 FIFO 服务。该顺序是 mutex 保护下的 enqueue 顺序，不承诺反映线程开始调用的墙钟顺序。
- 等待通过 stop-aware `condition_variable_any` 和计算出的补充时间完成；没有周期性轮询线程。
- 大请求按 burst capacity 分段消耗令牌，避免请求量超过 burst 时永久等待。
- FIFO 会造成 head-of-line blocking：队首大请求未完成前，后续小请求不允许插队。这是避免小请求持续抢占导致大请求饥饿的有意取舍。
- `Acquire(0)` 立即成功；rate=0 时排队请求按 FIFO 依次放行。

## 取消与 TryAcquire

- `Acquire` 支持 stop_token；等待期间收到 stop request 时，Acquire 从等待队列移除并返回 `Errc::cancelled`。
- 已经消耗的部分令牌不退还，避免并发取消时配额被错误地重复发放。
- 取消首位请求后，会通知后续请求重新竞争；队列中不会残留被取消的 waiter。
- `TryAcquire` 不等待；如果队列中已有 blocking waiter，返回 false，不越过排队请求。
- 没有等待者时，只有可用配额足够覆盖全部请求才扣减并返回 true；rate=0 时立即成功。`TryAcquire(0)` 恒为 true。

## SetRate

- 与 Acquire/TryAcquire 并发安全。
- 先按旧速率补充至 SetRate 调用时间点，再设置新速率并将现有令牌裁剪到新 burst capacity。
- 增加内部 generation 并唤醒所有等待者，让他们用新速率重新评估。
- SetRate(0) 会按 FIFO 释放等待请求；从较低速率上调会让等待者按新速率重新计算时间。
- 不承诺具体微秒级唤醒延迟；调度由 OS/runtime 决定。

## 并发与生命周期

| 类型/方法 | 并发等级 | 约束 |
|---|---|---|
| BasicTokenBucket | Thread-confined | 不加锁；调用方提供单调时间 |
| RateLimiter::Acquire | Thread-safe | FIFO 等待；stop_token 可取消 |
| RateLimiter::TryAcquire | Thread-safe | 不绕过等待队列 |
| RateLimiter::SetRate | Thread-safe | 更新速率并通知等待者 |
| RateLimiter::Rate/PendingRequests | Thread-safe | 返回调用时观测值 |

RateLimiter 不拥有工作线程。拥有者必须保证所有 Acquire 调用都在对象析构前结束；不能在仍有调用者时销毁对象。

## 不在本批范围内

没有优先级队列、多个独立 token bucket、读写不同配额、按租户配额、加权公平队列、精确定时或硬实时保证。没有承诺调用线程启动时间顺序等于 FIFO enqueue 顺序。消费者按自身业务粒度显式调用 Acquire。

## 集成回归补充

- 除取消队首 waiter 外，还验证取消任意非队首 waiter 会从 FIFO 队列移除，不阻塞其前后请求；之后的 rate update 可唤醒剩余队列并完成 drain。
