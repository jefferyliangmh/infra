# infra.net：TCP 引擎需求

状态：已按外部审阅修订。本文只定义需求、契约和验收，不包含实现。
日期：2026-12-29。
读者：实现者。第 14 节记录审阅来源和未采纳项。

## 1. 背景

`infra` 是 C++23 基础库。公开目标平台是 Linux x86_64（GCC/Clang）和 Windows x64（MSVC）。设计原则要求接口隔离、不把领域协议放进库、热路径先测量再优化，并且不设置跨机器的绝对性能门槛。

`infra::io::NativeAsyncIoService` 已经是完成式后端：

- Linux：io_uring，注册缓冲、稀疏固定文件、可选 SQPOLL、stream socket 的 multishot receive、`SEND_ZC`。
- Windows：文件 OVERLAPPED I/O 与 `GetQueuedCompletionStatusEx` 批量收割。Windows 不模拟 multishot 或 `SEND_ZC`。
- Socket 的公开入口只有 Linux 的 `AdoptSocket`。调用方自己 listen、accept、connect。
- 每个操作返回 `NativeAsyncIoRequest`，完成通过 `std::future` 取出。
- multishot receive 把每条 CQE 拷进自有 `Buffer`，`Next()` 阻塞。

路线图写明数据库、网络协议和 Modbus 留在上层。库里因此没有连接的生命周期：监听、接入、连接、读写背压、以及「等原始完成再关闭描述符」。

## 2. 要解决的问题

调用方若直接使用现有服务来做高并发 TCP，会同时碰到四件事：

1. listen、accept、connect 不在库内，描述符所有权容易和完成队列错位。
2. 每个操作一个 future。连接数上来之后，这个同步和分配比系统调用更贵。
3. 读路径每条消息拷贝一次，并且 `Next()` 会阻塞完成线程之外的消费者。
4. 还有 SQE 或 OVERLAPPED 未完成时关闭描述符，是 io_uring 上稳定的释放后使用。现有文件后端已经单独处理这件事，socket 连接没有对应的公开对象。

## 3. 目标

做一个内核 TCP 上的连接运行时 `infra::net`。一个线程独占一个 io_uring 或一个 IOCP。它提供监听、接入、主动连接、接收、发送、背压、关闭和停止。

第一版要证明的是：

- 一个线程可以同时驱动一批连接，而不是一条连接一个线程。
- 预热之后，热路径不按消息分配内存。
- 关闭路径在 ASan 下不出现释放后使用。
- Linux 与 Windows 的公开行为和错误类别一致。零拷贝和 multishot receive 不是 Windows 的公开行为。

调用方、测试和基准还要用一个阻塞对端。这是 `PeerSocket`。它不进入引擎线程，也不提交 io_uring 或 IOCP。句柄是实现里的 `intptr_t`。半关闭、复位和轮询分别写在 `peer_socket_posix.cpp` 与 `peer_socket_windows.cpp`，构建系统只编译其中一个。描述符计数和时间采样是 `process_probe.hpp`，Winsock 初始化是 `network_runtime` 的平台翻译单元；这两处也被 UDP 使用，所以不放在 TCP 对端里。公开头、测试、浸泡和基准不写平台 `#ifdef`，也不出现 `SOCKET`、`closesocket`、`SHUT_WR` 或 `SD_SEND`。平台没有的能力用 `not_supported` 或 `permission_denied` 表示，调用方按 `Errc` 分支，不按操作系统分支。

## 4. 非目标

以下各项不在 `infra.net` 内，也不通过扩展 `NativeAsyncIoService` 曲线实现：

- HTTP、TLS、DNS、帧格式、Modbus 或其他应用协议。UDP 不放进 `TcpEngine`；大量对端的数据报引擎另见 [52-infra-udp-requirements.md](52-infra-udp-requirements.md)。
- 用户态 TCP、DPDK、AF_XDP。Seastar 自己的栈要维护拥塞窗口，那是另一项产品。
- `RECV_ZC` / ZCRX。它要求 `CAP_NET_ADMIN`、锁页和网卡队列，接口仍在变化。
- future、协程、工作窃取、连接在线程之间迁移。
- 库内的 shard 调度或「把新连接交给当前最空闲的引擎」。
- accept 互斥锁。nginx 从 1.11.3 起默认关闭，`SO_REUSEPORT` 或 `EPOLLEXCLUSIVE` 已经覆盖旧问题。
- 默认开启 SQPOLL、固定文件表、`SEND_ZC`。这些已存在于文件/套接字后端，网络默认路径不依赖它们。
- 跨机器的绝对吞吐或延迟门槛。

写半关闭、provided-buffer multishot receive、空闲超时、写超时、`SEND_ZC`、固定文件和 SQPOLL 已按 FR-9 加入。除写半关闭外都是显式选项，默认关闭。提交 `SEND_ZC` 不表示这次没有拷贝。固定文件注册或安装失败，以及 SQPOLL 失败时，返回 `not_supported` 或 `permission_denied`，不降级成另一套语义。固定文件打开时，接受的连接和主动连接都进同一张表。SQPOLL 在内核不接受非固定描述符时，改为把引擎自己的描述符装进这张表，而不是退回普通环。

## 5. 取舍

高并发网络栈的共同点是：连接、缓冲和完成队列属于同一个线程；提交批量完成；资源有界；描述符等到终态才关闭。性能不来自再包一层 future。

| 现成做法 | 采纳 | 不采纳 |
|---|---|---|
| Seastar shard、Glommio、Monoio：thread-per-core | 一个引擎不共享连接，热路径不加锁 | future/任务调度、Glommio 三环和份额调度、用户态 TCP |
| io_uring multishot accept（Linux 5.19+） | 一支 SQE 持续接入；检查 `IORING_CQE_F_MORE`；`-EINVAL` 时退回单次 accept 并重新提交 | 默认路径不把接受的描述符放进固定文件表。那是显式测量项 |
| nginx `SO_REUSEPORT` | 多核由调用方启动多个引擎，每个引擎自己监听；内核按四元组分配 | 库内负载均衡、accept mutex、连接移交 |
| nginx：一条连接一个读事件、一个写事件；事件带 instance 代际 | 每条连接最多一个在途接收和一个在途发送；句柄带槽位代际 | epoll 本身 |
| Seastar 有界输出流 | 写队列到达上限返回 `queue_full`，调用不睡觉 | 用户态拥塞窗口。内核 TCP 已经限制未确认字节 |
| Windows `AcceptEx` 预投递、`ConnectEx`、`WSARecv`、`WSASend` | 同一套公开行为的另一后端 | 在 Windows 上声明 multishot 或零拷贝 |
| provided buffer + multishot recv | 显式选项，默认关闭。槽在回调返回后归还；`-ENOBUFS` 重新武装，不能停收 | 默认路径改走缓冲环 |
| `SEND_ZC` | 不作为默认发送。通知 CQE 到达前不能复用缓冲 | 把「提交了 SEND_ZC」说成「这次没有拷贝」 |

## 6. 现有组件

### 6.1 直接使用，不修改

| 组件 | 用途 |
|---|---|
| `Error` / `Result` / `Errc` | `queue_full`、`closed`、`cancelled`、`busy`、`io_error`、`resource_exhausted`、`not_supported`、`invalid_argument` |
| `ByteView` | 读回调中的借用视图。回调返回后失效 |
| `Buffer` | 写路径的所有权。完成前由引擎持有。短写只移动偏移 |
| `TimingWheel` | 空闲或写超时。只用 `ArmAt(when, hook, arg)`，由引擎线程 `AdvanceTo` |
| `BasicTokenBucket` | 可选限速，由调用方在引擎线程使用。不用会等待的 `RateLimiter` |
| `Counter` / `Gauge` / `Histogram` | 连接数、字节、延迟。relaxed 原子，允许出现在热路径。不在每条消息上打日志 |
| `Arena` | 只放回调期间的平凡临时字节。`Reset` 使指针失效。不存放描述符、连接或在途发送缓冲 |
| `BoundedMpscQueue` | 第一版不使用。以后若增加跨线程写投递，现有队列已经有界，且 `Buffer` 可无异常移动 |

不使用 `ThreadPool`、`CallbackPool`、`TimerService`、`EpochDomain`。前三个会把回调带到别的线程。纪元回收解决的是跨线程读者，这里没有。上层可以把已经拷贝出来的字节再交给 `CallbackPool`，这一步发生在离开引擎之后。

### 6.2 不扩展 `NativeAsyncIoService`

不把它补成网络引擎。缺的 listen/accept/connect、仅 Linux 的 socket API、每操作一个 future、multishot 的拷贝加阻塞 `Next()`、以及 Windows 没有 socket，都是结构性的。补完会把文件服务变成万能 I/O，并改变已经发布的所有权契约。

新后端要自己遵守这些已经验证过的规则：

- 取消完成和原始 I/O 完成是两次事件。描述符等到原始终态才关闭。
- `SEND_ZC` 的数据 CQE 若带 `IORING_CQE_F_MORE`，必须等到 `IORING_CQE_F_NOTIF` 才能释放缓冲。不带 `F_MORE` 时数据 CQE 就是终态。
- provided buffer 必须等消费者取走才还槽；`-ENOBUFS` 表示 multishot 已停止。
- IOCP 批量数组在等待前分配，不在收割热路径上分配。
- 固定文件槽在仍可能被内核引用时不释放、不复用。

第二阶段的 multishot receive 也不调用现有 `ReceiveMultishot`。那个 API 的拷贝和阻塞取出正是要避免的。

`Buffer` 的 `std::vector` 地址不稳定，不能直接注册为 fixed buffer。第一版写路径继续使用 `Buffer`。以后的接收槽是引擎私有数组，不修改 `Buffer`。

## 7. 功能需求

优先级按交付顺序。FR-1 到 FR-8 是第一版。FR-9 以后不是第一版。

### FR-1 引擎

- 一个 `TcpEngine` 绑定一个线程，持有一个 io_uring 或一个 IOCP。
- `Listen`、`Connect`、`Write`、设置回调和 `Close` 只允许这个线程。其他线程调用返回 `busy`，不改变状态。
- `Stop` 是唯一的跨线程操作。它只负责叫醒正在等待的 `Run`。
- 析构若发现 `Run` 在另一个线程中，必须先 `Stop` 并等待 `Run` 返回。不允许在完成线程仍在跑时销毁环或套接字。
- 从回调里销毁引擎是契约违反。实现必须避免由此产生释放后使用；允许终止进程，但要在契约里写明。
- `Run` 在调用它的线程上执行，直到 `Stop` 把引擎排空，或某次提交发生无法恢复的平台错误。后一种情况也要先尽力取消并关闭已经提交的操作，再让 `Run` 返回。用户回调也在这个线程上，并且可以重入同一引擎上的 `Write`、`Close` 和 `Listen`。回调不得调用 `Run`。
- 所属线程在 `Run` 开始派发完成和用户回调之前切换。线程号的发布先于「正在运行」标志，其他线程因此不会在切换窗口里把操作送到旧线程。
- 在用户回调中销毁引擎是禁止的，实现必须 `std::terminate`。这条路径不作为 ASan 通过标准。泄漏到 `Run` 返回后再释放不可接受，因为收割栈上仍会碰到已经开始析构的对象。

### FR-2 监听与接入

- `Listen` 接受数值 IPv4 地址和端口。端口 0 由系统分配，调用方能在 `Run` 之前观察到实际端口。
- 不做 DNS。
- Linux：优先 multishot accept。第一笔完成若是 `-EINVAL`，该监听器改用单次 accept，完成后重新提交。这是同一操作的能力降级，不换成 epoll。
- Windows：预先投递固定数量的 `AcceptEx`。完成后更新 accept 上下文并补投递。对端在完成前已经复位或关闭时，这次握手仍按接入的连接交付，再由随后的接收结束关掉；不能直接丢掉套接字。取消（`Stop`）导致的失败不是连接，仍然只关闭预投递套接字。
- 连接槽满时不再补充 accept。已经排在内核监听队列里、尚未被本次 accept 取出的连接留在那里。
- 已经取出但没有空闲槽的新描述符必须立刻关闭，并且不调用用户的 accept 回调。Linux 上正常情况不应发生，因为槽满后不再提交 accept。Windows 上已经预投递的 `AcceptEx` 仍可能完成；这些描述符关闭，并且在有空闲槽之前不补投递。数量不超过预投递个数。测试只断言没有用户回调、没有新的用户可见连接，不断言内核队列长度。
- 多引擎监听同一地址时，调用方为每个引擎打开平台上的端口复用。Linux 是 `SO_REUSEPORT`。该选项被操作系统拒绝时返回 `io_error` 并带 `system_error`。平台没有对应选项时返回 `not_supported`。库不做选择引擎的算法。
- multishot 降级按监听器记，不按进程记。一个监听器收到一次 `-EINVAL` 后，只把该监听器改成单次 accept。

### FR-3 主动连接

- `Connect` 提交一次连接。结果由回调交付，不使用 future。
- 地址内存或 OVERLAPPED 活到完成。
- Windows 在 `ConnectEx` 之前绑定到 `INADDR_ANY`，成功后更新连接上下文。
- 失败回调不附带可用连接。该尝试占用过的描述符在回调之前关闭。成功回调收到的句柄只在引擎线程上有效，回调返回之后也可以继续使用，直到该连接关闭。
- accept、connect 和 read 回调抛出异常时规则相同：引擎接住异常；若这次回调已经有连接，就关闭它；监听器继续存在。异常不逃出 `Run`。
- 不实现为了 RSS 而挑选源端口。

### FR-4 接收

- 用户设置读回调之后才武装接收。未设置回调时不接收，数据留在内核缓冲区，连接仍占用槽位。
- 回调得到的 `ByteView` 只在该次调用期间有效，指向这块连接自己的接收缓冲。要保留字节必须在回调内拷贝。
- 回调返回后，若连接仍打开且仍有读回调，立刻武装下一次接收。
- 第一版是单次 recv / `WSARecv`。部分交付由调用方拼接。
- 对端关闭，包括 recv 返回 0：已经接到的字节先交给读回调，然后恰好一次关闭回调。0 字节不是一条空消息。
- 读回调、accept 回调和 connect 回调抛出异常时，引擎接住异常，关闭这次已经产生的连接，监听器继续存在。异常不逃出 `Run`。

### FR-5 发送与背压

- `Write` 接收 `Buffer` 的所有权。
- 每条连接最多一个在途发送。短写只增加偏移，不弹出缓冲，完成后继续剩余字节。正在发送的缓冲仍然算在个数和字节数里。
- 两个上限都要配置，任一到达即返回 `queue_full`：排队缓冲个数，以及这些缓冲里尚未发送的字节数。只用个数限制不住内存，只用字节数限制不住很小的缓冲把队列节点堆满。
- 空缓冲在连接仍打开时是成功的空操作，不占用名额。连接已经关闭时，空缓冲也返回 `closed`，不能报成功。
- `queue_full` 表示引擎没有取得所有权，调用方仍持有缓冲。成功接受之后，缓冲归引擎。
- 第一版没有写完成回调，也不把未发送完的 `Buffer` 归还调用方。关闭或失败时由引擎销毁这些缓冲。不归还，是因为 `Stop` 来自别的线程，而销毁必须发生在引擎线程；把缓冲交回用户会在两个线程之间交换所有权。调用方用 `queue_full` 感知背压。若以后需要「字节已经全部进入内核」的通知，单独加接口，不塞进关闭回调。
- Linux 发送使用 `MSG_NOSIGNAL`。
- 默认发送是普通 `send` / `WSASend`，不是 `SEND_ZC`。
- 不在库内再实现一套拥塞窗口。

### FR-6 关闭

- `Close` 可以在回调中调用，并且重复调用是安全的。
- 先标记关闭并取消在途接收和发送，再等待这些操作的原始完成，最后关闭描述符。测试钩子要能区分取消完成和原始读写完成；这不是公开 API。
- 关闭回调恰好调用一次，并且发生在该连接最后一次读回调返回之后。关闭回调里不再投递读回调。
- 回调顺序：

| 原因 | 顺序 |
|---|---|
| 对端 FIN，recv 返回 0 | 先读回调（若本次确实收到了字节），再关闭回调，错误类别 `closed` |
| 本地 `Close` | 不再开始新的读回调；在途操作排空后一次关闭回调，类别 `closed` |
| RST 或其他 I/O 错误 | 一次关闭回调，类别 `io_error` 并带 `system_error`；不再读 |
| `Stop` 排空 | 每条仍打开的连接一次关闭回调，类别 `cancelled` |

- 连接句柄是值，包含槽位和代际。槽位复用后，旧句柄上的操作返回 `closed`。
- 不提供读半关闭。写半关闭是 `ShutdownWrite`，见 FR-9。全关闭必须正确。
- `Write` 成功返回之后、内核完成之前，缓冲都算引擎持有。取消只取消内核操作，不把缓冲交还用户。

### FR-7 停止

- Linux 用挂在同一个环上的 eventfd 读操作叫醒等待。
- Windows 用 `PostQueuedCompletionStatus`。
- `Stop` 之后，引擎线程不再提交新的 accept、connect、recv 或 send。已经在栈上的回调可以 `Close`，以便释放这条连接；同一回调里新的 `Listen`、`Connect` 和 `Write` 返回 `closed`。
- 已经提交的操作排空，监听套接字和连接按 FR-6 关闭。未发送完的缓冲由引擎销毁。
- `Stop` 在 `Run` 之前调用也必须使随后的 `Run` 能够返回，而不是把唤醒丢掉。`Run` 被 `Stop` 叫醒之后先排空再返回。测试里的上界是 5 秒，只用于抓住挂起。

### FR-8 容量与配置

配置在创建时确定，之后不变。非法组合返回 `invalid_argument`，不创建半初始化引擎。公开地址类型只有数值 IPv4 和端口，没有 IPv6 字段。增加地址族是以后的 API 变更，不在运行时截断或猜测。

创建检查用除法和比较完成，避免 `max_connections * 2` 溢出：

- `max_connections` 属于 `[1, 100000]`。
- 每条连接的接收缓冲属于 `[1, 1048576]` 字节。总接收内存在创建时分配。
- 写队列个数不超过 `100000`，未发送字节数不超过 1 GiB。两者都至少为 1，任一达到即 `queue_full`。
- accept 预投递个数属于 `[1, 128]`，并且不超过 `max_connections`。
- `queue_depth` 不小于 `max_connections * 2 + accept_batch + 8`，并且不超过 `UINT32_MAX`。不足就拒绝创建。多出来的 8 覆盖唤醒、取消和少量 connect。
- `TCP_NODELAY` 默认开启。这是为小消息的延迟，不是为大块吞吐。必须可以关闭。
- 监听 backlog 不是配置项。实现使用不小于 `max(128, accept_batch)` 的固定值。
- 创建失败时，已经打开的环、IOCP、eventfd 和套接字全部释放。来自操作系统的 `io_error` 必须带 `system_error`。

### FR-9 以后

写半关闭、provided-buffer multishot receive、空闲超时、写超时、`SEND_ZC`、固定文件和 SQPOLL 已实现。除写半关闭外都是显式选项，默认关闭。空闲超时：`idle_timeout_ms` 为 0 时关闭。非 0 时，连接在这么多毫秒内没有收到字节就被关闭，类别是 `closed`；收到字节会重新计时。写超时：`write_timeout_ms` 为 0 时关闭。非 0 时，还有未送出字节、在途发送或未完成的写半关闭，并且这段时间没有新的发送进展，就关闭连接，类别是 `closed`；没有待写数据时不计时。两种超时都用同一只时间轮的 `ArmAt(when, hook, arg)`，`NextDeadline()` 传给 io_uring 的带超时 `enter` 或 `GetQueuedCompletionStatusEx`。时间轮本身不修改。`SEND_ZC` 由 `TcpEngineOptions::send_zero_copy` 打开，默认关闭。数据 CQE 带 `IORING_CQE_F_MORE` 时，缓冲留到 `IORING_CQE_F_NOTIF`。Windows 上 `Create` 返回 `not_supported`。固定文件由 `fixed_file_accept` 打开，SQPOLL 由 `sqpoll` 打开，二者默认关闭。失败返回 `not_supported` 或 `permission_denied`，不退回普通描述符或普通环。固定文件打开后，accept 直接装入表内，主动连接在提交前装入并关掉进程 fd；更新失败的槽不再交给下一条连接。SQPOLL 若不能和非固定描述符混用，eventfd、监听套接字和连接都装进同一张表。其余没有单独选项的能力仍不进入默认路径。

- 写半关闭：`ShutdownWrite` 只在所属线程调用。已经排队的字节发完后 `shutdown(SHUT_WR)` / `SD_SEND`，然后继续接收。成功不表示对端已经看到 FIN，也不触发关闭回调。之后的 `Write`（含空缓冲）返回 `closed` 且不取走缓冲。重复调用成功。句柄过期或全关闭进行中返回 `closed`。非所属线程返回 `busy`。全关闭仍是 `Close`。
- provided-buffer 的 multishot receive，由 `TcpEngineOptions::provided_multishot_recv` 打开，默认关闭。还槽时机是用户回调返回之后。`-ENOBUFS` 重新武装，不能静默停收。Windows 返回 `not_supported`。
- 显式 `SEND_ZC` 选项，由 `TcpEngineOptions::send_zero_copy` 打开，默认关闭。完成条件是数据 CQE 与通知 CQE 都到达；数据 CQE 没有 `IORING_CQE_F_MORE` 时不再等通知。Windows 返回 `not_supported`。
- 引擎线程把下一次时间轮到期传给 io_uring 等待或 `GetQueuedCompletionStatusEx` 的超时。空闲超时由 `TcpEngineOptions::idle_timeout_ms` 打开，写超时由 `write_timeout_ms` 打开，默认都是 0。Linux 内核不支持 `IORING_ENTER_EXT_ARG` 时 `Create` 返回 `not_supported`。两种超时都关闭连接，类别是 `closed`。没有单独的 `timed_out` 错误类别。
- 固定文件表。由 `fixed_file_accept` 打开，默认关闭。接受的描述符直接装进表，主动连接在 `connect` 提交前装进表并关闭进程 fd。槽在原始收发完成前不释放；更新失败的槽不再复用。`sqpoll` 创建 SQPOLL 环。内核不支持 SQPOLL 与非固定描述符混用时，eventfd、监听套接字和连接装进同一张表，而不是改用普通描述符。失败返回 `not_supported` 或 `permission_denied`。Windows 返回 `not_supported`。

## 8. 并发与生命周期

线程契约：

- 创建线程可以在 `Run` 之前调用 `Listen` 和 `Connect`。
- `Run` 开始后，所属线程改为运行 `Run` 的线程。创建线程若不是该线程，再调用除 `Stop` 以外的操作返回 `busy`。
- 回调与 `Run` 同线程，因此可以操作本次回调涉及的连接，也可以操作同一引擎上的其他连接。
- 不提供内部锁来把 `Write` 变成线程安全。那样会让完成线程和业务线程共享缓冲。

所有权：

- 引擎拥有环或 IOCP、监听套接字、连接槽、接收缓冲和在途操作对象。
- 用户拥有的只有句柄值，以及 `Write` 之前的 `Buffer`。`Write` 成功接受后，缓冲归引擎，直到发送完成、失败或连接关闭。
- `queue_full` 表示引擎没有取得所有权，调用方仍持有缓冲。
- 读视图不拥有字节。

操作对象池和接收缓冲不使用 `Arena`：它们要单独析构，也要在连接之间复用。

## 9. 错误

公开失败都是 `Result` / `Status`，不从引擎线程抛出。用户回调自己的异常按 FR-4 处理。

| 条件 | `Errc` |
|---|---|
| 配置越界、空地址语义不合法 | `invalid_argument` |
| 非所属线程 | `busy` |
| 写队列满 | `queue_full` |
| 句柄过期、重复使用已关闭连接、引擎已停止后的新操作 | `closed` |
| 用户或 `Stop` 取消了尚未完成的尝试 | `cancelled` |
| 连接槽或监听器数量用尽 | `resource_exhausted` |
| 内核拒绝当前平台不存在的能力 | `not_supported` |
| bind、connect、send、recv 的操作系统错误 | `io_error`，并带 `system_error` |

诊断字符串不作为分支依据。

## 10. 测试需求

功能测试在 Linux 与 Windows 上共用源码。ASan/UBSan 覆盖第一版全部测试。TSan 覆盖 `Stop` 与 `Run` 的跨线程关系；不把连接交给另一个线程再指望 TSan 保持安静。

| 编号 | 场景 | 通过标准 |
|---|---|---|
| T1 | 绑定端口 0 | 得到非 0 端口，并且能够连接 |
| T2 | 回环回显 | 含 `0x00` 的载荷逐字节相同 |
| T3 | 载荷大于接收缓冲 | 分片拼接后与原载荷相同，不丢、不重、不乱序 |
| T4 | 连接被拒绝 | 回调是 `io_error`，没有可用句柄；进程描述符数回到基线 |
| T5 | 对端关闭 | 已接收字节先交付，关闭回调恰好一次 |
| T6 | 本地关闭 | 关闭回调恰好一次；之后 `Write`，包括空缓冲，返回 `closed` |
| T7 | 在读回调中关闭 | ASan 无释放后使用；在途发送不再访问已释放缓冲。测试钩子能看到取消完成和原始完成是两次事件 |
| T8 | 槽位复用 | 旧句柄返回 `closed`；新连接可用 |
| T9a | 写个数上限为 1 且对端不读 | 第二笔非空 `Write` 返回 `queue_full`，调用本身不等待对端；原缓冲仍归调用方 |
| T9b | 写字节上限小于第二笔缓冲 | 同样返回 `queue_full`，并且不取得第二笔的所有权 |
| T10 | `max_connections = 1` | 第二条连接不进入 accept 回调，直到第一条关闭。Windows 上允许预投递完成被引擎关掉，不断言内核队列长度 |
| T11 | 其他线程调用 `Listen` 或 `Write` | 在 `Run` 已经开始派发之后返回 `busy`，连接状态不变 |
| T12 | 其他线程 `Stop` | `Run` 在 5 秒内返回。空闲引擎也必须返回。已在栈上的回调仍可 `Close` |
| T13 | 析构时另一个线程正在 `Run` | 5 秒内返回，ASan 干净 |
| T14 | 连续 1000 次连接并关闭 | 引擎连接数为 0；进程描述符或句柄数回到基线 |
| T15 | 读回调抛出异常 | `Run` 不结束；该连接关闭；监听器仍接受新连接 |
| T16 | `Stop` 发生在 `Run` 之前 | 随后的 `Run` 返回，不丢失这次唤醒 |
| T17 | 回调中销毁引擎 | 进程因 `std::terminate` 结束。不要求这条路径在 ASan 下「干净通过」 |
| T18 | `ShutdownWrite` 后对端再发数据 | 已排队字节到达后对端读到 EOF；引擎仍收到后续字节；关闭回调仍恰好一次。半关闭后的 `Write` 返回 `closed` 且不取走缓冲 |
| T19 | `idle_timeout_ms` 内持续收到字节，然后保持沉默 | 有字节期间不关闭；沉默之后恰好一次关闭回调，类别 `closed`；对端读到 EOF |
| T20 | `send_zero_copy` 回环回显 | 载荷逐字节相同；关闭回调恰好一次。Windows 上 `Create` 返回 `not_supported`。通知到达前不释放缓冲 |
| T21 | `fixed_file_accept` 回环回显两次 | 载荷逐字节相同；连接期间进程 fd 不增加被接受的套接字；两次都能关闭。内核不支持时 `Create` 返回 `not_supported` 或 `permission_denied`。Windows 返回 `not_supported` |
| T22 | `sqpoll` 回环回显 | 载荷逐字节相同；关闭回调恰好一次。内核不支持或没有权限时 `Create` 返回 `not_supported` 或 `permission_denied`，而不是一个普通环。不能混用非固定描述符时，引擎把自身描述符装进固定文件表后再创建 SQPOLL 环。Windows 返回 `not_supported` |
| T23 | `write_timeout_ms`：先不写，再让对端停读 | 没有待发送字节时不关闭；发送停住之后恰好一次关闭回调，类别 `closed`；对端观察到连接结束（EOF，或取消在途发送后的重置） |
| T24 | `fixed_file_accept` 主动连接两次 | 载荷逐字节相同；连接期间进程 fd 不增加引擎自己的套接字；`max_connections = 1` 时第二次仍能连上，说明槽已归还。失败时 `Create` 返回 `not_supported` 或 `permission_denied`。Windows 返回 `not_supported` |
| T25 | 稳定性：并发回显、复位、立即断开、读回调异常、`queue_full`、超过 `max_connections`、拒绝连接、负载中 `Stop`、沉默连接与活跃连接并存 | 回显逐字节相同；复位和立即断开与回显同时发生，这 32 条连接都有关闭回调；异常和拒绝连接之后引擎仍能回显；超限时连接数不超过上限；`Stop` 在 5 秒内返回；结束后连接数为 0，进程描述符回到基线 |
| T26 | 稳定性续：旁路复位时其他连接载荷不变、在途大发送被对端复位、`queue_full` 之后已接受字节按序排空、读回调关闭另一条连接、写半关闭后仍能接收且 `Write` 返回 `closed`、定时器已武装且有在途发送时 `Stop`、短连接反复复用槽位、八条连接在发送途中 `Stop` | 幸存连接逐字节相同；复位的关闭类别是 `io_error`；被拒绝的缓冲仍归调用方；半关闭后的 `Write` 不取走缓冲；`Stop` 在 5 秒内返回，关闭数等于接入数，类别是 `cancelled`；在途连接结束类别是 `io_error` 或 `cancelled`；结束后连接数为 0，进程描述符回到基线 |

空闲超时见 T19，写超时见 T23。`EMFILE` 和环分配失败要有确定的注入点之后再测，不把「耗尽整个进程的描述符」当作测试方法。

## 11. 性能

### 11.1 必须成立的结构不变量

这些检查放进功能测试，不依赖机器快慢：

- 预热之后，64 字节回显一万次，测试二进制里替换过的 `operator new` 计数增量为 0。接收使用创建时备好的缓冲；发送使用调用方在预热阶段已经备好的 `Buffer`。不使用公开的分配统计 API。
- 每条连接的在途操作不超过一个接收加一个发送。计数只在 `INFRA_ENABLE_TEST_HOOKS` 下可见，不是公开接口。
- 对端停读时，`queue_full` 的返回时间是一次函数调用，不是套接字超时。
- 空闲引擎从 `Stop` 到 `Run` 返回不超过 5 秒。这只用于抓住挂起，不是延迟指标。
- 稳态内存随连接槽和接收缓冲变化，不随已完成消息数增长。1000 次连接关闭之后，连接数和描述符数回到基线，用来代替不可移植的 RSS 门槛。

### 11.2 记录，但不作为跨机器门槛

单独基准，21 轮。输出中位数、最近秩 P95、P99、次/秒、MiB/秒、进程 CPU 时间除以墙钟，以及接收字节的 XXH64。XXH64 必须等于发送载荷的 XXH64。比对和哈希在计时之外。CI 只要求矩阵行存在、数值为正、哈希一致。这与现有 P9 基准约定相同。

同一进程内用 `PeerSocket` 的单线程阻塞收发做对照，载荷相同。64 KiB 那一行要记两遍：默认 `TCP_NODELAY` 开启，以及显式关闭。Nagle 和延迟 ACK 会改变大块吞吐，不能只用开启的一行去解释引擎比原始回环慢。

| 负载 | 记录 |
|---|---|
| 1 条连接，64 字节乒乓，Nagle 开 | 次/秒，RTT 的 p50 与 p99 |
| 1 条连接，64 KiB，Nagle 开和关各一行 | MiB/秒 |
| 64 条和 1024 条连接，各 64 字节，Nagle 开 | 聚合次/秒，以及 p99 随连接数的变化 |
| 上述全部 | 进程 CPU / 墙钟，XXH64 |

同一次运行中的诊断线，不是合并条件：64 字节 p50 慢于原始回环三倍以上，或 64 KiB 吞吐不到原始回环的一半。出现时要说明原因。一次超出不使 CI 失败。

不测多核扩展比。`SO_REUSEPORT` 只做功能覆盖。不把结果与 Seastar、DPDK 或某个托管运行器上的历史绝对数字比较。

## 12. 验收

第一版完成当且仅当：

1. FR-1 到 FR-8 的行为有对应测试，T1 到 T17 在 Linux 与 Windows 通过。T17 的通过标准是终止，不是 ASan 干净退出。
2. ASan/UBSan 下关闭、取消和另一线程析构没有释放后使用或越界。回调中销毁引擎除外。
3. TSan 下 `Stop` 与 `Run` 没有数据竞争。
4. 第 11.1 节的结构不变量有测试，分配计数和在途计数使用测试钩子。
5. 第 11.2 节的基准能产出规定列，包含 Nagle 开关的 64 KiB 两行，并且不引入绝对阈值。
6. 公开头文件进入 API 清单；公开头、测试、浸泡和基准不引用平台套接字类型，也不用 `#ifdef` 区分 Linux 与 Windows。引擎实现仍按平台翻译，能力不存在时返回 `not_supported` 或 `permission_denied`。
7. 没有修改 `NativeAsyncIoService` 的现有签名和所有权。

## 13. 审阅后的决定

这五个问题原来是开放的。两份外部审阅给出了同一方向的答案，本文据此改成决定：

1. 第一版不提供把接收字节所有权转交给调用方的 `Read`。不能在回调里拷贝的调用方，应自己把字节拷进回调外的队列。
2. 写上限同时限制缓冲个数和未发送字节数。
3. 槽满后不再补充 accept。Windows 上已经完成的预投递可以关闭多余描述符。测试不断言内核队列里还有多少连接。
4. 在回调中销毁引擎必须 `std::terminate`，不把对象留到 `Run` 返回之后再释放。
5. 64 KiB 基准同时记录 `TCP_NODELAY` 开启和关闭。默认仍然开启。

明确不采纳的建议：为每一次 `Write` 增加完成回调，并在 `Stop` 时把 `Buffer` 归还用户。缓冲在 `Write` 成功时已经转移，背压信号是 `queue_full`。归还缓冲会把所有权送回发出 `Stop` 的那个线程。

## 14. 审阅记录

- 2026-12-29：文档放在 [PR #34](https://github.com/jefferyliangmh/infra/pull/34)。GitHub Copilot review 无法指定，这个仓库没有可用的 Copilot reviewer，请求被接口忽略。
- 没有 OpenAI、Anthropic 或 Gemini 的凭证，那些产品没有送审。
- 已送审并采纳：xAI `grok-4.20-0309-reasoning` 与 `grok-4.5`。两者都要求写清关闭顺序、槽满时的 Windows 差异、双写上限、回调内销毁必须终止、分配不变量必须可测，以及 64 KiB 基准要有 Nagle 关闭的一行。
- `grok-4.6` 的请求超时，没有收到意见。
- `grok-4.20` 还要求写完成回调。本文件不采纳，理由见第 13 节。
