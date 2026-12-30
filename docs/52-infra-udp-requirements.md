# infra.net：UDP 引擎需求

状态：已实现。Linux x86_64 上 U1–U24 已通过 ASan/UBSan。Windows 的 IOCP 路径在同一份源码的平台分支里，此环境不能编译，不能把它说成已经在 Windows 上验证。
日期：2026-12-30。同日按审阅修订：补上所属线程唤醒、接收槽深度、分段失败、路径 MTU 和端口复用。实现按该契约落地。
读者：实现者。

[TCP 引擎需求](51-infra-net-requirements.md) 把 UDP 排除在 `TcpEngine` 之外。那条非目标继续有效：不把数据报塞进连接引擎，也不在库里做 DNS、QUIC 或 Modbus。本文单独立项的是另一件事：一个线程要面对大量对端，而「每个数据报一次完成」成为瓶颈。

## 结论

第一版做两个公开类型，都没有平台分支：

- `infra::net::UdpEngine`：一个线程、一个 io_uring 或一个 IOCP、最多 8 个未连接的 IPv4 套接字。对端只是地址。接收一次唤醒交付一批数据报，批里每个元素仍是一个数据报。`Send` 的异步失败带回调用方的 `uint64` 标记，不关闭套接字。所属线程可以登记一个 `steady_clock` 唤醒时刻，到点时不带数据报回调一次，用来跑调用方自己的定时器。
- `infra::net::DatagramSocket`：阻塞数据报套接字，给测试、基准和调用方用。职责对齐 `PeerSocket`，但是 UDP。

速率手段是显式选项，默认关闭：Linux 的 GSO/GRO 与 Windows 的分段卸载，以及 Linux 的发送零拷贝。二者不能同时打开。平台不接受就让 `Create` 返回 `not_supported` 或 `permission_denied`，不降级。发送当下分段被拒绝时，这一笔改成逐包提交，数据报序列不变，然后关掉发送分段。Windows 必须关掉 `SIO_UDP_CONNRESET`。路径 MTU 发现在 Linux 上显式关掉，使两个平台都不置不分片位。

下面三样曾经考虑过，第一版不做。它们都是看得到、却走不完的半成品：

- 接收侧的本机目的地址。多网卡回包需要它，但 `Send` 不能指定源地址，调用方拿到了也用不上。等发送能带源地址时一起做。第一版只保证单宿主回包正确；多宿主上源地址由内核选路，可能选错。
- 内核接收时间戳。时钟域和单位定不下来，Windows 又经常没有同等能力。调用方在回调里自己记时。
- 单个槽位关闭。槽位活到引擎析构。要换端口就新建引擎。不提供一个还没收齐在途发送的 `Close`。

游戏可靠层和采集规约都不进库。IPv6 是下一次契约，排在任何可靠层之前。公开头继续只用 `Ipv4Address`，不留 16 字节占位。固定文件和 SQPOLL 第一版没有选项，也不提交。

## 1. 背景

公开平台仍是 Linux x86_64（GCC/Clang）和 Windows x64（MSVC）。设计原则不变：接口按变化边界切开，协议留在上层，热路径先测量，不设跨机器的绝对门槛。要么没有这个功能，要么调用方可以在两个平台上走完同一套动作。

`TcpEngine` 已经证明同一线程模型可以成立：一个线程独占一个 io_uring 或一个 IOCP，热路径不按消息分配，完成未结束不释放描述符，`Stop` 是唯一的跨线程入口。它解决的是连接生命周期。UDP 没有连接、没有半关闭、没有有序字节流，也没有「对端关闭」。把连接槽搬过来，解决不了数据报速率。

`NativeAsyncIoService` 也不适合作为这个入口。它每个操作一个 future，socket 完成路径会再拷贝一次，而且公开的 socket API 只在 Linux 上存在。

## 2. 瓶颈在哪里

大量对端时，贵的不是「对端对象」，而是下面四件事在每个数据报上各发生一次：

1. 一次系统调用，或一次 SQE / OVERLAPPED 提交。
2. 一次完成事件。完成对象、唤醒和收割的成本与数据报个数成正比。
3. 一次缓冲分配，以及地址、控制信息的拷贝。
4. 若每个对端一个套接字，则文件描述符、连接跟踪和缓存失效一起上来。对端数远大于核数时，这比系统调用更早崩。

协议状态（连接号、重传、拥塞窗口）不在这个成本里。那些留在上层。库要拿掉的是「一个数据报，一次分配，一次完成」。

抄表主站是另一端的规模：上万个终端地址，包速率很低。引擎的内存只允许随套接字槽和在途数据报增长。默认路径必须能承载它。`coalesce` 对这种流量没有意义，因为目的地址和长度都不同。这种主站的重传要在没有新数据报时也能发出，所以引擎必须能在没有完成事件时把所属线程叫醒。见第 7 节的唤醒。

## 3. 现在的做法

### 3.1 一个未连接套接字，对端只是地址

Seastar 的 `udp_channel`、nginx 的 `SO_REUSEPORT`、MsQuic 的 datapath 都是同一选择：每个核一个未连接 UDP 套接字，对端是 `(地址, 端口)`，不是文件描述符。多核由调用方起多个引擎，内核用 `SO_REUSEPORT` 按元组分散。库内不做「把这个对端交给最空闲的线程」。

优点：描述符数不随对端增长，热路径不加锁。缺点：ICMP 不可达、路径 MTU 和 ECN 都以控制消息异步出现，不会变成一次 `recv` 的 EOF。连上的 UDP（`connect` 之后用 `send`/`recv`）省掉地址，但一个对端一个套接字，正好回到要避开的模型。热点对端的连接缓存是另一种产品，第一版不做。

`SO_REUSEPORT` 按流哈希。一万个低速终端能摊开；一个高速对端不会摊到多个引擎上。单流的上限是本引擎上的分段卸载，而且仍在一个核上。不要读成线性多核。

Windows 没有按元组分散的 `SO_REUSEPORT`。一个引擎吃一核。Windows 上要多核，就起多个引擎，各自绑定不同端口，由上层分流。不要读成「一个引擎能打满多核」。

### 3.2 分段卸载：把多个数据报合成一次提交

这是目前生产 UDP 栈真正用来提高每秒数据报数的办法，不是再包一层完成对象。

| 机制 | 平台 | 行为 | 限度 |
|---|---|---|---|
| `UDP_SEGMENT`（GSO） | Linux 4.18+ | 一次 `sendmsg` 送出多个等长数据报，最后一个可以短 | 同一目的地址；内核上限 64 段。段长是载荷，不含 8 字节 UDP 头。依赖校验和卸载。`setsockopt` 成功不等于这次真的分段。用每次发送的 cmsg，不用粘性套接字选项 |
| `UDP_GRO` | Linux 5.0+ | 一次 `recvmsg` 拿回同一流上合并的数据报，段长在控制消息里，类型是 `__u16` | 同上。回环不一定真的合并。控制消息在完成缓冲里，不在提交时那个 `msghdr` 的剩余空间里猜 |
| `UDP_SEND_MSG_SIZE` | Windows | `WSASendMsg` 的分段，对应 GSO | 这是套接字上的粘性选项。合并发送前设上，任何非合并发送前清回 0。系统和网卡可以不接受 |
| UDP RSC / URO（`UDP_RECV_MAX_COALESCED_SIZE`） | Windows | 一次接收交回多个数据报，段长在 `UDP_COALESCED_INFO`，类型是 `DWORD` | 安全软件、虚拟交换机、WFP 或 Hyper-V 可能悄悄关掉卸载。`setsockopt` 仍可能成功。很小的数据报经常根本不合并 |

Paolo Abeni 在 UDP GRO 的初始数据里，接收从大约 76.9 万次调用/秒降到约 2.5 万次，吞吐从 1079 MB/s 升到 1466 MB/s。调用次数掉了，字节数才是收益。当前内核里 `UDP_GRO_CNT_MAX` 仍是 64。MsQuic 的 Linux 与 Windows 用户态路径都走这组卸载；它也记录过 MTU 变小时 GRO 批量算错、吞吐反而下降的回归。MsQuic 在 2025-08 删掉了实验性 RIO，用户态留在 IOCP 加这组卸载。

优点：数据报边界还在，只是提交次数下降。缺点：只合并等长、同一目的地址的包；测试环境经常根本不合并；解析控制消息错一位就会把两包粘成一包。校验和卸载关闭时，失败发生在 `sendmsg` / `WSASendMsg`，而不是 `Create`。

非等长、多目的地址时，GSO 帮不上忙。默认路径要靠另一次批处理：一次 `io_uring_enter` 提交多条 `SENDMSG`，Windows 用 `GetQueuedCompletionStatusEx` 一次收割多条完成。这不是新的公开选项。合并不得打乱一个槽上的 FIFO。中间出现一个更短的包、换了目的地址、或已经够 64 段，就停。末尾允许一个更短的。不同槽不合并。

发送期分段被拒绝时，这一笔按原顺序逐包提交，数据报不变，`coalesce_fallbacks` 加一，本引擎之后不再尝试发送分段。接收侧合并保持打开。这不是 `Create` 失败，也不是悄悄换成另一种调用方可见的载荷。

### 3.3 io_uring：省掉重复提交，不负责粘包

Linux 6.0 起，`IORING_OP_RECVMSG` 可以 multishot，但必须使用 provided buffer，且不能带 `MSG_WAITALL`。内核在缓冲开头写入 `io_uring_recvmsg_out`（`namelen`、`controllen`、`payloadlen`、`flags`），后面才是地址、控制消息和载荷。CQE 的 `res` 是这块缓冲用掉的总字节，不是载荷长度。载荷长度只认 `payloadlen`。`flags` 里的 `MSG_TRUNC` 表示截断。一条 CQE 仍是一个数据报（或一个已经合并的 GRO 缓冲），不是「无边界的字节流」。`IORING_CQE_F_MORE` 没置位时，这次多射结束，必须重新提交，并计入 `multishot_resubmits`。

控制消息位于完成缓冲内部。段长不能从提交时摆在栈上的 `msghdr.msg_control` 里读。先用 `io_uring_recvmsg_validate` 再取载荷。`namelen` 不足以读出一个 IPv4 地址和端口时，整块按截断处理。

Linux 6.1 的 `IORING_OP_SENDMSG_ZC` 与 TCP 的 `SEND_ZC` 一样：数据完成若带 `IORING_CQE_F_MORE`，必须再等 `IORING_CQE_F_NOTIF` 才能复用缓冲。提交了零拷贝，不表示这次没有拷贝。等待通知期间，这批字节仍占着发送队列额度。第一版不把零拷贝和分段卸载叠在同一次提交上。

`IORING_RECVSEND_BUNDLE`（Linux 6.10 的发送/接收字节束）不能当作 UDP 接口。它按字节取 provided buffer，不保证数据报边界；liburing 因此关掉了 UDP bundle 测试。2026-10 的 `recvmsg` bundle 到 11 月仍在修改（UDP 没有 `inq`，incremental buffer ring 还没接上）。第一版不碰它。

优点：multishot 避免每个数据报重新提交 SQE；provided buffer 避免热路径分配。缺点：信封比流式 `recv` 贵；内核太旧时只能退回单次 `recvmsg`。退回之后，在途的单次 `recvmsg` 条数仍等于 `receive_slots`，不是全局只挂一条。调用方看见的数据报序列不变。探测按引擎记：第一次返回 `-EINVAL` 后，这个引擎的全部槽都改用单次提交。

provided buffer ring 沿用 TCP 引擎已经校正过的布局，不另写一套。内核按 C 布局读环。C++ 若把缓冲表放到错误偏移，内核看到的地址是 0，表现是 `ENOBUFS`。

### 3.4 Windows：IOCP，而不是 RIO

Registered I/O（RIO）是 2012 年专门为「注册缓冲 + 完成队列 + 批量取出」做的。它要求 `WSA_FLAG_REGISTERED_IO`，缓冲必须预先注册，不能和普通 `WSARecvFrom` 混用。MsQuic 在 2025-08 删掉了实验性 RIO 路径（`#5328`），用户态默认留在 IOCP，再用 URO 和发送分段减少每次完成里的数据报数。XDP for Windows 是另一条绕过协议栈的数据通路，延迟更低，但要单独的队列、包内存和驱动，而且不能当成 Winsock 套接字。

IOCP 没有 multishot。必须预先投下 `receive_slots` 个 `WSARecvMsg`。完成取出之后、进入用户回调之前，用另一组缓冲把投递补回这个数。回调仍持有上一组缓冲，所以接收缓冲是 `2 * receive_slots`，不是 `receive_slots`，也不能只多加 `batch_limit`。一轮等待里内核可以把已经投下的全部完成掉；只多留 `batch_limit` 个缓冲时，补回来的投递数会小于 `receive_slots`。慢回调期间若投递数为 0，内核只能丢，而 UDP 没有窗口把对端停住。一次回调最多交出 `batch_limit` 个数据报，凑满就先回调，其余完成留到这次回调返回之后。

优点（IOCP + URO）：和 `TcpEngine` 的完成端口、`GetQueuedCompletionStatusEx` 批量收割是同一模型；没有第二套缓冲注册生命周期。缺点：URO 是否真的合并，不能用「选项设置成功」来证明。64 字节经常不合并，大约 1200 字节才是这组卸载的设计点。

`SIO_UDP_CONNRESET` 必须关掉，而且在第一笔收发之前关掉。否则前面某个地址的 ICMP 端口不可达会完成一条已投下的 `WSARecvMsg`（`WSAECONNRESET`）。当时若没有在途接收，下一次投递直接失败，整个套接字的接收中断。这是实现义务，不是选项。Linux 没有对应开关，也不要模拟出「收到 ICMP 就重置套接字」。

### 3.5 内核旁路

DPDK、Linux AF_XDP、Windows XDP 把每秒包数再提一档，因为它们不走完整协议栈。代价是权限、网卡队列、独立包内存，以及和普通套接字不同的错误模型（路由、ICMP、防火墙都不在原处）。TCP 引擎已经把 DPDK 和 AF_XDP 列为非目标。UDP 更适合它们，但那是另一个产品，不是本文这个引擎的后端。套接字路径即使加上 GRO，小包的单核上限仍然在协议栈。到了那一步再单独立项，不在 `UdpEngine` 里加一个后端开关。

### 3.6 游戏服务端

专用游戏服务端的对端数通常是几十到几百，不是本文要打满的包速率。它们的套接字用法仍然一致，协议层则各自一套。

| 产品 | 套接字上做什么 | 留在协议里的 |
|---|---|---|
| Unreal `IpNetDriver` | 一个 UDP 套接字；循环 `RecvFrom` 直到排空；接收缓冲常设到 2MB。可选单独接收线程，用队列把包交给游戏线程 | 无状态握手、Bunch 可靠流、PacketHandler 加密和压缩 |
| Source `netchan` | 一个游戏套接字；查询协议常常是另一个 UDP 端口 | 可靠片段与不可靠数据打在同一个数据报里、挑战应答、每客户端 choke |
| Valve GameNetworkingSockets | 底层仍是共享 UDP。按地址发送时，库自己建连接 | 消息边界、分片、ACK 向量、lane、AES-GCM、ICE、丢包模拟。IPv6 是公开能力 |
| ENet | 一个 host 套接字，`enet_host_service` 泵送 | 最多 255 个通道、分片重组、带宽节流、每 peer 超时 |
| KCP | 不拥有套接字。调用方提供输出回调和时钟，内部不做系统调用 | 为低延迟调过的 ARQ |
| yojimbo / netcode.io | 百人以内，底层就是 `sendto`/`recvfrom` | connect token、加密、重放保护、分片、可靠与不可靠消息 |
| RakNet（含基岩版） | 一个或少数套接字 | 多种可靠类型、对象复制 |

KCP 把边界画得最清楚：可靠传输是算法，套接字是别人的。这些可靠层互相不兼容。把其中一种放进 `infra`，就是选定一种游戏协议。

从这些产品里留下的，只有调用方在两个平台上都能走完的套接字行为：接收和发送缓冲的字节数、一次唤醒一批数据报、发送失败带回标记、一个引擎上少数几个套接字。游戏端口和查询端口若要不同的套接字选项，就建两个引擎，不在一个引擎里做按槽配置。

ENet 把协议留在外面，靠的是 `service()` 会返回。本引擎的 `Run` 不返回，所以用第 7 节的那一个唤醒时刻代替泵。不在库内做每对端定时器。

### 3.7 分布式采集和电力抄表

用电信息采集的表计侧通常不是 UDP。DL/T 645 走 RS-485、载波或微功率无线，到集中器为止。UDP 出现在集中器到主站这一段。

Q/GDW 1376.1（代替 376.1）写明传输接口有两类：TCP/UDP，以及串行口。TCP 和 UDP 的登录、心跳都用规约里的链路测试服务，周期由规约参数决定，不是套接字保活。帧是 FT1.2。终端地址在地址域里。主站要回答的是这个数据报的源 IP 和端口：公网终端在 NAT 后面，映射会变，终端地址不变。DLMS/COSEM 的无连接传输（IEC 62056-4-7）更直接：wrapper 无状态，一个 UDP 数据报里一个 WPDU，常用端口 4059。DL/T 698.45 的链路和对象也在帧里，实现选 TCP 或 UDP。

| 系统 | UDP 上实际怎么做 | 对组件的含义 |
|---|---|---|
| 1376.1 / DLMS 主站 | 一个端口收全部终端。下行发到最近一次上报的源地址。重传、超时、FCB/序号都在规约里 | 已经是本文的模型。引擎不记录终端。最近一次重传时刻由调用方算好，经 `SetWakeAt` 交给引擎 |
| DNP3 | 现场绝大多数是 TCP/20000。UDP 只用于少量广播对时，丢了由应用层发现 | 不为 DNP3 做可靠 UDP。广播不进第一版 |
| BACnet/IP | UDP/47808。Who-Is 发子网广播，跨网段靠 BBMD | 广播和 BBMD 不进第一版 |
| IEC 61850 | 站内 GOOSE/SV 是二层组播。可路由的 R-GOOSE / R-SV 才是 UDP 组播 | 组播成员、IGMP 不进第一版 |
| CoAP / LwM2M | 可确认消息自己重传。消息号在载荷里 | 不进套接字 |

一个死终端的 ICMP 不可达不能打断其他终端，这和关掉 `SIO_UDP_CONNRESET` 是同一件事。应用层超时用调用方自己的时钟。一个数据报一条规约帧，所以回调里不能把两包粘成一包。

## 4. 选择

| 做法 | 决定 | 理由 |
|---|---|---|
| 每对端一个套接字，或连上的 UDP，或热点连接缓存 | 不做 | 描述符和对端一起增长 |
| 未连接套接字，对端只是地址 | 采纳 | 与 Seastar、nginx、MsQuic、Unreal、ENet、1376.1 主站一致。库内不建对端表 |
| 一个引擎最多 8 个套接字，活到析构 | 采纳 | 公开常量 `kMaxSockets = 8`。游戏端口和查询端口共用一条完成循环。第 9 次 `Bind` 返回 `resource_exhausted`。不提供单槽关闭 |
| 创建选项作用于全部槽 | 采纳 | 要不同的 `reuse_port` 或缓冲，就建两个引擎。不做按槽配置矩阵 |
| 一次唤醒一批数据报 | 采纳 | 对齐 Unreal 的排空循环和 GRO。批内每个元素仍是一个数据报，视图可以切自同一块缓冲 |
| 所属线程的一个唤醒时刻 | 采纳 | `Run` 不返回，调用方的重传又必须在没有包时发出。不把时间轮放进引擎 |
| 发送标记 | 采纳 | 异步失败带回 `uint64`。替代引擎里的 peer 表。成功不回调 |
| 本机目的地址、内核时间戳 | 不做 | 前者无法从同一地址回包，后者没有统一时钟域。都是半成品 |
| 接收/发送缓冲大小 | 采纳，0 表示不改系统默认 | Unreal 用大接收缓冲扛 tick 突发。不承诺内核存进的数值与传入值逐字相等 |
| 路径 MTU | 显式允许分片 | Linux 默认会返回 `EMSGSIZE`，Windows 默认不置 DF。第一版把两边都收成「不置 DF」 |
| Windows `SIO_UDP_CONNRESET` | 实现里关掉 | 不暴露成选项。`DatagramSocket` 同样关掉 |
| 多核 | 调用方起多个引擎。`reuse_port` 只在 Linux 上是显式选项，且不能和端口 0 一起用 | 按流哈希，不按包轮询。Windows 用不同端口的多个引擎，由上层分流 |
| Linux 提交 | io_uring `recvmsg` / `sendmsg`。能用 multishot + provided buffer 就用 | `MORE` 清掉后重新提交。内核不支持则该引擎改为 `receive_slots` 条单次提交。不用 bundle |
| 默认路径的批处理 | 采纳，无单独选项 | 一次 enter 多条 SQE；IOCP 批量收割。每个槽一次等待最多提交 64 个数据报，避免满队列挡住接收 |
| Linux 零拷贝发送 | 显式选项，默认关 | 通知完成前不复用缓冲，且继续占用队列额度。与 `coalesce` 同时打开则 `Create` 返回 `invalid_argument`。Windows 返回 `not_supported` |
| 分段卸载 | 显式选项，默认关 | 进回调前拆成视图，不再拷贝。选项被拒绝才让 `Create` 失败。发送当下被拒绝则这一笔逐包提交并关掉发送分段 |
| Windows 接收 | IOCP 上预投 `WSARecvMsg` | 回调前用另一组缓冲把投递补回 `receive_slots`。不用 RIO，不用 XDP |
| 内核旁路、固定文件、SQPOLL | 不做 | 第一版连选项都没有 |
| future、协程、跨线程 `Send` | 不做 | 与 `TcpEngine` 相同。第一版不用 `BoundedMpscQueue` |
| 阻塞数据报套接字 | 公开，不塞进 `PeerSocket` | 调用方不应自己写 `recvfrom` 的平台分支 |

默认路径必须在没有卸载、没有零拷贝的机器上正确。打开 `coalesce` 或 `send_zero_copy` 时，选项本身被拒绝就让 `Create` 失败，不偷偷改成另一套语义。卸载打开之后内核没有真的合并，功能测试仍然通过：调用方看见的仍是原来那些数据报。统计里的合并计数可以为 0。

## 5. 目标

第一版要证明：

- 对端数不增加描述符，也不增加引擎里的对象。一万个地址仍然只占用这几个套接字上的在途数据报。
- 预热之后，接收和排队发送不按数据报分配。
- 数据报边界保持。两个 64 字节的包不会变成一个 128 字节的包。空数据报是合法载荷，不是关闭，也不结束 multishot。同一次回调可以带多个数据报。同一批里的视图可以指向同一块缓冲。
- 超过接收缓冲的包不作为成功载荷交给回调。
- 进入接收回调时，在途接收已经补回 `receive_slots`。回调持有的缓冲不占这批名额。
- 发送队列满时返回 `queue_full`，调用方的 `Buffer` 原样留下。
- 异步发送失败带回标记和完整的 `Error`，并且不关闭套接字。没设失败回调时仍然计数。同步的 `EMSGSIZE` / `WSAEMSGSIZE` 不取走缓冲，也不走失败回调。
- 没有新数据报时，到期的唤醒仍会在所属线程发生，调用方可以从中 `Send`。
- 在途发送未完成时关闭引擎，ASan 不出现释放后使用。零拷贝在通知到达前不释放缓冲。
- Linux 与 Windows 的公开行为和错误类别一致。零拷贝和 `reuse_port` 不是 Windows 的公开行为。Windows 不因 ICMP 不可达中断后续接收。两个平台都不因默认路径 MTU 策略不同而一个分片、一个直接失败。
- 只用 UDP 的调用方通过 `DatagramSocket` 完成阻塞收发，公开头里不出现平台类型。

## 6. 非目标

- DNS、QUIC、RTP、Modbus、1376.1、DL/T 645、DL/T 698.45、DLMS/COSEM、DNP3、BACnet、IEC 61850、游戏可靠层。没有重传、拥塞控制、通道、分片重组、加密、connect token、NAT 穿透、peer 表、丢包模拟或每终端超时。引擎不认证、不限速。调用方在 `Send` 之前自己限速，并且不要把未校验的载荷原样回给源地址。
- IPv6、组播、广播、连上的 UDP、按槽关闭、接收侧本机目的地址、内核时间戳、热点对端的连接缓存。IPv6 是下一次契约，不在公开头里留半截地址。不打开 `SO_BROADCAST`。
- 把 ICMP 不可达或 ECN 交给调用方。发往没有监听者的地址，本地 `Send` 仍然可以成功。`Send` 成功也不表示路径 MTU 装得下。第一版不设置不分片；打开 DF 要等两个平台能一起做、并且调用方看得见 `EMSGSIZE` 的那一次契约。
- 两种交付方式并存。不提供「带段长的合并缓冲」这第二种回调。
- DPDK、AF_XDP、Windows XDP、RIO、`IORING_RECVSEND_BUNDLE`、固定文件、SQPOLL。
- 零拷贝与分段卸载同时打开。
- future、协程、跨线程 `Send`。跨线程命令队列是以后的事，第一版不留一个不能用的入口。
- 扩展 `TcpEngine` 或 `NativeAsyncIoService`，或把 `TcpEngine::Impl` 抽成公共基类。
- 引擎持有 `TimingWheel` 或按对端登记超时。调用方的轮子留在引擎外面，只把最近一个时刻交进来。
- 跨机器的绝对包速率门槛，以及「内核丢包数等于某个计数」这种引擎看不见的承诺。

## 7. 公开契约

公开头不出现 `SOCKET`、`WSAMSG`、`msghdr` 或平台 `#ifdef`。Linux 与 Windows 各一个翻译单元，由构建系统选择。队列、统计、拆包之后的视图和回调分发可以共用；提交和完成解析不共用。

回调与 `TcpEngine` 一样，是函数指针加 `void* user`，不用 `std::function`。热路径不因类型擦除分配。

```text
kMaxSockets      8
Datagram         源地址、ByteView 载荷、槽号
ReceiveHandler   void(void* user, span<const Datagram> batch)
SendErrorHandler void(void* user, uint32_t slot, Ipv4Address destination,
                      uint64_t tag, const Error& error)
WakeHandler      void(void* user)
```

`Datagram` 里的视图在回调返回后全部失效。要留下字节，调用方自己拷贝。同一批的视图可以指向同一块缓冲。批的个数至少为 1，不超过 `batch_limit`。载荷长度 0 是一个数据报：不关闭套接字，不结束 multishot，也不当成 TCP 那种对端关闭。

`Ipv4Address` 定义在 `include/infra/net/ipv4_address.hpp`。`tcp_engine.hpp` 包含它并继续导出原名，已有调用方不用改包含路径。UDP 公开头只包含这个小头，不包含 `tcp_engine.hpp`。不复制地址类型。

线程模型与 `TcpEngine` 相同：

- `Bind`、`Send`、`SetWakeAt`、`ClearWake`、设置回调只允许所属线程。其他线程调用返回 `busy`，不改变状态。
- `Stop` 是唯一的跨线程操作，只叫醒 `Run`。回调里可以 `Stop`：所属线程上只置位，不等待。别的线程上的 `Stop` 也不碰套接字。
- 析构发现 `Run` 在别的线程时，先 `Stop` 并等待返回。回调栈上销毁引擎是 `std::terminate`。
- 回调不嵌套。接收回调里的 `Send` 只入队，不会在同一次调用栈里再进接收回调、失败回调或唤醒回调。唤醒回调里的 `Send` 同样只入队。
- 回调里可以 `Send`、`Bind`、`SetWakeAt` 和 `ClearWake`，不可以 `Run`。

`Bind` 返回槽号和实际地址。端口 0 由系统分配，除非该引擎打开了 `reuse_port`：`reuse_port` 且请求端口为 0 时返回 `invalid_argument`，不创建套接字。这是为了避开「临时端口加入已有 reuseport 组、两头各丢一半数据报」。第 9 次返回 `resource_exhausted`，不替换已有套接字。槽位不能单独关闭，也不能改绑。每个槽独立计数发送队列。

`reuse_port` 只在 Linux 上表示 `SO_REUSEPORT`，必须在 `bind` 之前设置，并且对该引擎随后每一次显式端口的 `Bind` 生效。Windows 的 `Create` 返回 `not_supported`，不用 `SO_REUSEADDR` 假装做成了。

未设置接收回调时不提交接收，与 `TcpEngine` 未设置读回调时不接收相同。数据报堆在内核缓冲里，溢出由内核丢弃。这种丢弃引擎看不到，接收丢弃计数不增加。

唤醒：

- 一个引擎只有一个下一次唤醒时刻，类型是 `std::chrono::steady_clock::time_point`。引擎不读墙钟，不提供每对端定时器。下一次阻塞等待的超时就是这个时刻：Linux 用带超时的 `io_uring_enter`，Windows 用 `GetQueuedCompletionStatusEx` 的毫秒超时。没有这个时刻时，等待不另设应用超时。
- `Run` 开始前，创建线程就是所属线程，可以 `SetWakeAt`。第一次等待就使用已经记下的时刻。
- 等待不能带超时（Linux 上没有 `IORING_ENTER_EXT_ARG`）时，`SetWakeAt` 返回 `not_supported`，不修改时刻。引擎仍能收发。Windows 的完成端口等待总能带超时，不走这条。
- 未调用 `SetWakeAt`，或已经 `ClearWake`：`Run` 等到完成或 `Stop`，不空转。
- `SetWakeAt` 替换上一个时刻。时刻已经到期时，在当前回调返回之后、下一次阻塞等待之前调用 `WakeHandler` 一次，不带数据报。不在接收回调里面嵌套。
- 唤醒回调返回后，若时刻没有被改到将来，引擎解除这次唤醒。忘记改时刻不会变成忙等。
- 不早于 `SetWakeAt` 的时刻调用唤醒回调。允许晚到。晚到由调度和等待 API 的分辨率决定（Windows 的完成端口超时是毫秒）。第一版不把晚到上限写成产品指标。
- 没有 `WakeHandler` 时，到期只解除等待并按上一条解除唤醒，不调用空函数。
- `Stop` 已经生效时不再调用唤醒回调。`Stop` 先于到期。

`Send(槽号, 地址, Buffer, 标记)`：

- 槽号无效，或载荷长度大于 `max_datagram_bytes`：返回 `invalid_argument`，不取走 `Buffer`。
- 该槽的排队个数或未完成字节达到上限：返回 `queue_full`，不取走 `Buffer`。未完成包含已提交、尚未收到零拷贝通知的字节。
- 成功则取走 `Buffer`。完成时释放，不提供逐包成功回调。空载荷允许，并占用一个排队名额。
- 同步失败（参数已被上面两条接住之后，`sendmsg` / `WSASendMsg` 立刻失败，包括 `EMSGSIZE` / `WSAEMSGSIZE`）：返回 `io_error`，能拿到系统码时填入 `system_error`，不取走 `Buffer`，不调用失败回调。
- 异步失败：套接字保持打开。`Error::code` 只使用已有的 `io_error`、`resource_exhausted` 或 `permission_denied`。操作系统提供了错误码时填入 `Error::system_error`，不新造子码。ICMP 不可达不是这种失败。
- 已设置失败回调时，回调得到槽号、目的地址、标记和这份 `Error`。没设置时，发送失败计数加一，标记不再投递，套接字继续接收。
- 广播地址不特殊处理。没开 `SO_BROADCAST`，内核拒绝就按同步 `io_error` 返回。

接收回调或唤醒回调抛出异常时，异常不逃出 `Run`。引擎的槽、队列和预投递保持完整。接收回调抛出时，这一批里还没交给调用方的数据报放弃并计入放弃计数。两种回调都使异常计数加一，`Run` 继续。不把进程杀掉，也不关掉套接字。异常路径仍然先把接收投递补回 `receive_slots`，再继续。

`DatagramSocket` 是阻塞的、可移动的套接字。句柄在实现里是 `intptr_t`。它提供绑定、按地址发送、带来源地址的接收、关闭、非阻塞，以及和 `PeerSocket::WaitReadable` 同一形状的等待。它不提供监听、接入、半关闭、`RST` 或 `TCP_NODELAY`。`Bind` 失败时不留下套接字。Winsock 初始化走已有的 `EnsureNetworkRuntime`。它和引擎一样关掉 `SIO_UDP_CONNRESET`，并使用同一套「不置 DF」的路径 MTU 设置。它不进入引擎的完成环。

## 8. 创建选项

非法组合在 `Create` 时返回，不留下环、端口或套接字。检查顺序固定，免得两个平台为同一种错误返回不同的 `Errc`：

1. 越界、乘法溢出、`send_zero_copy` 与 `coalesce` 同时为真：`invalid_argument`。
2. Windows 上的 `reuse_port` 或 `send_zero_copy`：`not_supported`。
3. `coalesce` 打开但分段或合并选项被系统拒绝：`not_supported`。
4. 其余系统调用失败：`io_error`，并带 `system_error`。

| 选项 | 默认 | 失败时 |
|---|---|---|
| `max_datagram_bytes` | 2048，合法范围 1 到 65507 | `invalid_argument`。65507 是 IPv4 头 20 字节、UDP 头 8 字节时的载荷上限。带 IP 选项时内核仍可能拒绝，那是同步 `io_error` |
| `max_coalesced_recv_bytes` | 0。`coalesce` 关闭时忽略；打开且为 0 时取 `64 * max_datagram_bytes` | 非 0 且小于 `max_datagram_bytes` 时 `invalid_argument`。64 是分段卸载的段数上限 |
| `receive_slots` | 64，合法范围 1 到 1024。这是停在内核里的接收个数 | 越界为 `invalid_argument` |
| `batch_limit` | 64，合法范围 1 到 1024。这是一次回调的数据报个数，不是缓冲个数 | 越界为 `invalid_argument` |
| 接收缓冲 | `2 * receive_slots` 块，创建时一次分配。一块在回调里时，另一块仍能停在内核里 | 见下一行 |
| 接收缓冲总字节 | `2 * receive_slots` 乘单块字节数，上限 256 MiB | 超过或乘法溢出为 `invalid_argument`。单块字节数在 `coalesce` 关闭时是 `max_datagram_bytes`，打开时是 `max_coalesced_recv_bytes`。默认 64 槽、2048 字节时约 256 KiB；打开合并、单块取 `64 * 2048` 时约 16 MiB。把槽和 `max_datagram_bytes` 都拉到上限再打开合并，会超过 256 MiB 而被拒绝 |
| `max_queued_datagrams` | 每个槽 1024，合法范围 1 到 100000 | 越界为 `invalid_argument`。运行中达到则 `queue_full` |
| `max_queued_bytes` | 每个槽 1 MiB，合法范围 1 到 1 GiB | 同上。零拷贝未收到通知前，字节仍算在里面 |
| `receive_buffer_bytes`、`send_buffer_bytes` | 0，表示不改系统默认 | 系统拒绝时 `io_error`。Linux 会把 `SO_RCVBUF` 加倍并有最小值，不要求读回的数值与传入值相等 |
| `coalesce` | 关 | 选项被拒绝时 `not_supported`。与 `send_zero_copy` 同开为 `invalid_argument` |
| `send_zero_copy` | 关 | Windows，或内核不支持时 `not_supported`。与 `coalesce` 同开时先返回 `invalid_argument` |
| `reuse_port` | 关 | Windows `not_supported`。打开后 `Bind` 到端口 0 返回 `invalid_argument` |

`coalesce` 打开时：Linux 接收侧使用 `UDP_GRO`；Windows 使用 URO。发送侧只把同一槽、同一目的地址、FIFO 前缀上等长的连续发送并成一次提交，最后一段可以更短，段数不超过 64。段长按载荷计，不加 8。中间一个更短的包、不同的目的地址或不同的槽都截断这次合并，余下的留在队列里，顺序不变。

Linux 的段长用这一次 `sendmsg` 的 cmsg 传递，不把 `UDP_SEGMENT` 设成粘性选项。Windows 在这次 `WSASendMsg` 之前把该槽的 `UDP_SEND_MSG_SIZE` 设为段长，任何非合并发送之前设回 0。清不掉按发送期失败处理。

发送期分段被内核拒绝时：这一笔改为逐包提交，`coalesce_fallbacks` 加一，本引擎的发送分段关掉。接收合并保持。逐包提交本身再失败，按普通的同步或异步发送失败处理。功能正确不依赖内核真的合并过。

`coalesce` 关闭时，接收缓冲的容量就是 `max_datagram_bytes`。打开时，容量是 `max_coalesced_recv_bytes`，免得合并缓冲放不下而被截断。内核若给出段长，引擎在同一块缓冲上切出多个 `ByteView`，不为每段再分配。没有段长的普通接收就按一个数据报交付。截断的数据报不进回调。段长为 0、段长之和超出缓冲、或段长之和与载荷不符时，整块按截断处理，不把剩余字节猜成一个数据报。

路径 MTU：每个套接字创建时走同一处调用。Linux 分支把 `IP_MTU_DISCOVER` 设为 `IP_PMTUDISC_DONT`，Windows 分支不设置 `IP_DONTFRAGMENT`。`udp(7)` 不建议关掉发现；这里仍然关掉，是因为第一版没有 ICMP 通道，Linux 默认的 `EMSGSIZE` 和 Windows 默认的分片不是同一种公开行为。以后若要 DF，作为两个平台一起出现的显式选项，不恢复 Linux 的默认值就算完成。`setsockopt` 失败则 `Create` 返回 `io_error`。

## 9. 统计

`Stats()` 与 `TcpStats` 一样，字段来自 `Counter` 或 `Gauge`，任意线程可读，不作为同步手段。热路径只做 relaxed 原子加。

| 字段 | 含义 |
|---|---|
| `datagrams_received`、`bytes_received` | 进入接收回调的数据报和字节。空数据报计 1 个、0 字节 |
| `datagrams_sent`、`bytes_sent` | 内核已经接受的发送。不含还在队列里的字节 |
| `queue_full` | 同步拒绝发送的次数 |
| `datagrams_truncated` | 引擎看见的截断，没有进入回调 |
| `datagrams_abandoned` | 回调异常导致本批剩余数据报被放弃 |
| `send_errors` | 异步发送失败，不论有没有失败回调。不含同步 `Send` 的返回 |
| `callback_exceptions` | 接收回调和唤醒回调抛出的次数 |
| `coalesced_completions` | 一次内核完成里拆出了多个数据报的次数。不为 0 才表示卸载这次真的合并了。功能正确时它可以为 0 |
| `coalesced_datagrams` | 上一种完成里拆出的数据报数。一次完成拆出 4 个则加 4。平均批大小是它除以 `coalesced_completions` |
| `coalesce_fallbacks` | 发送期分段被拒绝、因而改成逐包提交的次数 |
| `multishot_resubmits` | `IORING_CQE_F_MORE` 没置位之后重新提交接收的次数 |

内核在套接字缓冲里丢掉的包，引擎看不到，不承诺出现在上述任一字段里。

回调入口的在途接收数不是公开统计。它只在 `INFRA_ENABLE_TEST_HOOKS` 下可读，进入接收回调时等于 `receive_slots`。数的是停在内核里的接收缓冲：IOCP 上是已投下的 `WSARecvMsg`，单次 io_uring 上是在途 `recvmsg`，multishot 上是已经放进环、且不属于本次回调的缓冲。不是 SQE 条数。multishot 只有一条 SQE 时，这个数仍然是 `receive_slots`。本线程要等下一次等待才看见新的完成，所以回调执行期间这个本地计数不变。

## 10. 引擎必须内聚的实现

这些事若留给调用方，两个平台会各写一遍，并且会串包、泄漏或把端口卡死。

- `Create` 先调 `EnsureNetworkRuntime`。失败时不留下环、端口或套接字。
- Windows 每个引擎套接字和每个 `DatagramSocket` 都关掉 `SIO_UDP_CONNRESET`，并且在第一笔收发之前。
- 路径 MTU、缓冲大小、运行时初始化和「关掉 UDP 连接重置」只有一份实现，引擎与 `DatagramSocket` 都走它。Linux 与 Windows 的差异留在这一份实现的平台分支里。
- 截断包不交给回调，只增加 `datagrams_truncated`。`MSG_TRUNC` 以 `io_uring_recvmsg_out.flags` 或 `WSARecvMsg` 的标志为准，不看「返回字节小于缓冲」。
- 合并结果拆成同一块缓冲上的视图。段长是载荷长度。Linux 读 `SOL_UDP` / `UDP_GRO` 的 `__u16`，Windows 读 `UDP_COALESCED_INFO` 的 `DWORD`，multishot 从完成缓冲里的控制消息读，不从提交用的 `msghdr` 读。CQE `res` 不是载荷长度。
- 拆包和发送侧的合并规划是纯函数。不进入公开头。测试直接喂构造好的段长、错一个 UDP 头的段长、中间短包和 65 段，不经过套接字。
- multishot 的 `IORING_CQE_F_MORE` 没置位时重新提交。第一次 `-EINVAL` 后，这个引擎改为 `receive_slots` 条在途单次 `recvmsg`。调用方看见的数据报序列不变。
- 接收缓冲一共 `2 * receive_slots` 块。进入用户回调之前，用尚未被回调持有的那一组把在途接收补回 `receive_slots`。一次回调最多交出 `batch_limit` 个数据报；凑满就先回调，已经取到但还没交出去的完成留在引擎里。一个合并缓冲拆成多个视图仍只占一块。异常抛出后仍然补回，并放弃本批剩余数据报。
- 零拷贝缓冲等到通知完成才释放，并且在那之前占用 `max_queued_bytes`。取消完成和原始完成是两次事件。第一版不与分段卸载组合。
- IOCP 批量完成数组在等待前分配。一次等待提交多条发送、收割多条完成。每个槽这一轮最多提交 64 个数据报，余下留在队列，接收不被推迟到队列清空。
- provided buffer 不用 `Buffer` 内部的 `std::vector`。接收槽是创建时分配的定长数组。ring 布局与 TCP 引擎的那份相同。不用 `Arena`：`Reset` 会让还在回调里的视图失效。环上只发布当前在途的那 `receive_slots` 块，不能把回调正持有的块也放进去。
- `Stop` 用 eventfd 或向完成端口投递来叫醒 `Run`。在途发送收齐后再销毁。
- 不提交固定文件，不创建 SQPOLL 环。公开选项里没有这两项。

`TcpEngine::Impl` 不抽成公共基类。0 字节完成的处理不能复用 TCP：那里的 0 是对端关闭，这里的 0 是一个数据报。

## 11. 现有组件

引擎本体只接下面这些，不改它们的契约。唯一的头文件搬移是 `Ipv4Address`，`tcp_engine.hpp` 继续导出原名。

| 已有物 | 怎么用 |
|---|---|
| `Errc`、`Error`、`Result`、`Status`、`Fail` | 全部失败通道。异步失败只使用 `io_error`、`resource_exhausted`、`permission_denied`，并尽量填 `system_error`。同步的系统拒绝也是 `io_error` |
| `ByteView`、`MutableByteView` | 接收回调和 `DatagramSocket` 的载荷 |
| `Buffer` | 只用于 `Send` 的所有权。接收槽不用它 |
| `Ipv4Address` | 挪到 `ipv4_address.hpp`。不复制，也不放进 UDP 头里的 16 字节占位。新头进入现有公开头清单和安装列表，不新增第二份地址类型 |
| `Counter`、`Gauge` | 第 9 节的统计。不用 `Histogram` |
| `EnsureNetworkRuntime` | `Create` 和 `DatagramSocket::Bind` 都先调它。实现在 `network_runtime` 的平台翻译单元，不在 `PeerSocket` 里 |

测试和基准使用下沉后的 `ProcessHandleCount`、`SampleProcess`（`process_probe.hpp`）以及 `XXH64`。前两个不属于 `TcpEngine` 或 `PeerSocket`。`XXH64` 不放进收发路径。分配不变量沿用 TCP 的测试办法：测试二进制在预热之后替换 `operator new`，不增加公开的分配统计 API。

调用方在引擎外面使用，热路径不调用：

- `BasicTokenBucket`：限速放在 `Send` 之前。引擎不调用它。
- `TimingWheel`、`TimerService`：应用层超时。调用方算出最近的时刻，用 `SetWakeAt` 交进来。引擎不持有时间轮，也不包含它们的头。

不参与搭建：`NativeAsyncIoService`、`AsyncIoService`、`ThreadPool`、`CallbackPool`、`BoundedMpscQueue`、`EpochDomain`、`SnapshotStore`、`SkipList`、`ShardedLruCache`、`BloomFilter`、`Crc32c`、压缩、`ByteCodec`、文件 IO、`Logger`、`Tracing`。日志和追踪放进热路径会分配。

## 12. 验收

功能测试用 `DatagramSocket`，不写平台 `#ifdef`。能力不足时只允许在 `Create` 得到 `not_supported` 或 `permission_denied` 后跳过，不允许改断言去迁就引擎。`invalid_argument` 不跳过。ASan/UBSan 覆盖功能测试。TSan 覆盖 `Stop` 与 `Run`。

| 编号 | 场景 | 通过标准 |
|---|---|---|
| U1 | 绑定端口 0，且 `reuse_port` 关闭 | 得到非 0 端口，并且能收到数据 |
| U2 | 两个不同载荷，含空载荷和 `0x00` | 都交付，顺序和字节相同，地址是发送方。空载荷计一个数据报，套接字保持接收。允许在同一次批里 |
| U3 | 一万个来源地址 | 进程描述符不随来源增加；套接字数等于 `Bind` 次数 |
| U4 | 队列上限为 1，且不收割 | 第二笔 `Send` 返回 `queue_full`，原缓冲仍归调用方 |
| U5 | 载荷大于 `max_datagram_bytes` | `invalid_argument`，不取走缓冲 |
| U6 | 大于接收缓冲的入站数据报 | 不进回调；`datagrams_truncated` 增加；随后的小包仍能收到 |
| U7 | 在途发送时 `Stop` 或析构 | 5 秒内返回；ASan 无释放后使用 |
| U8 | 其他线程 `Send` 或 `SetWakeAt` | `busy`，队列和唤醒时刻不变 |
| U9 | 回调中销毁引擎 | 进程因 `std::terminate` 结束 |
| U10 | `coalesce` 打开后来回 N 个等长数据报 | N 个数据报都交付，逐字节相同，允许分批。平台拒绝则跳过。没真合并时 `coalesced_completions` 为 0 也通过 |
| U11 | `send_zero_copy` 回环，且 `coalesce` 关闭 | 逐字节相同。Windows 为 `not_supported`。通知完成前不释放缓冲 |
| U12 | 预热后一万个 64 字节来回 | 测试二进制里替换过的 `operator new` 增量为 0。不使用公开的分配统计 API |
| U13 | 两个槽，发往各自端口 | 回调里的槽号与端口对应。第 9 次 `Bind` 返回 `resource_exhausted`。没有单槽关闭接口 |
| U14 | 注入一次异步发送失败 | 回调里的标记、槽号、目的地址与那次 `Send` 一致；`system_error` 在操作系统提供了错误码时非空；套接字仍能接收 |
| U15 | 没设失败回调时注入发送失败 | `send_errors` 增加，套接字仍能接收，不终止 |
| U16 | 构造段长：正常切分、段长按载荷而不是载荷加 8、段长之和不符、段长为 0、截断、名字长度不够一个 IPv4 地址 | 只交付切分正确的视图；其余增加 `datagrams_truncated`。不依赖回环是否真的合并。CQE 总长度不被当成载荷长度 |
| U17 | 零拷贝通知尚未到达 | 缓冲仍占 `max_queued_bytes`，因此可以触发 `queue_full`；通知前不复用。Windows 跳过 |
| U18 | `reuse_port` 打开后绑定端口 0 | `invalid_argument`，进程描述符不增加。Windows 在 `Create` 即 `not_supported`，不到 `Bind` |
| U19 | 唤醒，且这次等待没有数据报到达 | 到期时所属线程进入 `WakeHandler`；其中的 `Send` 能被对端收到。回调返回后不重新武装则 100 毫秒内只有一次回调，并且另一个线程的 `Stop` 在 5 秒内返回。`Stop` 已生效时不再进入唤醒回调。等待不能带超时则 `SetWakeAt` 返回 `not_supported`，测试跳过 |
| U20 | 接收回调里读测试钩子 | `receive_slots` 设为 4 时，回调入口的在途接收数等于 4，而不是 0 或 4 减去本批占用 |
| U21 | `coalesce` 与 `send_zero_copy` 同时打开 | 两个平台都在 `Create` 返回 `invalid_argument`，不留下套接字 |
| U22 | `coalesce` 打开后来回一组不等长数据报 | 全部交付，顺序和字节相同。`coalesced_completions` 为 0 |
| U23 | 构造发送合并：等长前缀、末尾更短、中间更短、换目的地址、第 65 段 | 只合并规则允许的前缀；其余保持原顺序留在后面。不经过套接字 |
| U24 | 接收回调抛出 | `Run` 不结束；本批剩余计入 `datagrams_abandoned`；投递仍在；随后的小包仍能收到 |

不在回环上要求复现 `EMSGSIZE`。那条映射写在第 7 节。有确定的注入点之后再测，不把「改小网卡 MTU」当作测试方法。

基准单独记录，每种载荷 21 轮：数据报/秒、MiB/秒、p50、p99、CPU/墙钟、丢弃和截断计数、`coalesced_completions`、`coalesced_datagrams`，以及载荷 XXH64。XXH64 必须与发送一致。对照是同一进程里的 `DatagramSocket`。CI 只要求规定的行存在、数值为正、哈希一致。不把「必须比阻塞路径快」或某条 p99 上限写成失败条件。同一次运行里，64 字节 p50 慢于阻塞对照三倍以上只写进备注，不使 CI 失败。

| 载荷 | `coalesce` | CI |
|---|---|---|
| 64 字节 | 关 | 必须有。这一行测包速率 |
| 64 字节 | 开 | 选项被拒绝则跳过。合并计数可以为 0。Windows 上小包经常不合并，不能用这一行判断卸载坏了 |
| 1200 字节 | 关 | 必须有 |
| 1200 字节 | 开 | 选项被拒绝则跳过。卸载是否值得开，只看这一行和 64 字节那一行的差，不设门槛 |
| 混合长度 | 开 | 选项被拒绝则跳过。合并计数必须为 0，字节仍逐个相同 |
| 1200 字节，高突发 | 关 | 必须有。只记录 p99、截断和丢弃计数 |

回环上卸载可能不起作用。`coalesced_completions` 写进备注，不作为失败。

## 13. 实现顺序

1. 拆包和发送合并的纯函数，以及 U16、U23。这一步不打开套接字。
2. 公开契约、`Ipv4Address` 的小头、`DatagramSocket`，以及默认路径：单数据报 `recvmsg` / `WSARecvMsg` 与 `sendmsg` / `WSASendMsg`，在途接收等于 `receive_slots`，回调前用另一组缓冲补回投递，一次等待多发多收且每槽最多 64 笔，Windows 关掉 `SIO_UDP_CONNRESET`，Linux 设 `IP_PMTUDISC_DONT`，加上第 7 节的唤醒。先让 U1 到 U9、U12 到 U15、U18 到 U20、U24 在两个平台通过。
3. Linux 在探测通过后改用 multishot recvmsg 和 provided buffer。`MORE` 清掉后重新提交。第一次 `-EINVAL` 后保持 `receive_slots` 条单次提交。这一步不增加公开选项。
4. `coalesce` 与 `send_zero_copy`，即 U10、U11、U17、U21、U22。二者同开直接拒绝。拆包用构造好的段长测试，不能只靠回环碰巧合并。
5. 第 12 节的基准，包括 1200 字节和混合长度。没有 1200 字节那一行，不能声称卸载值得打开。

任何一步若只能在一个平台上做对，就不要合并。公开行为缺一块时，返回明确的 `Errc`，而不是用 `#ifdef` 让测试改期望。

## 14. 审阅后的决定

这些条目来自 2026-12-30 的审阅。已经写进上面的契约，这里只保留取舍，避免和正文各说一遍：

1. `Run` 不改成会返回的泵。补一个 `steady_clock` 时刻，到点在所属线程回调。不把 `TimingWheel` 放进引擎，也不做跨线程 `Send`。
2. 接收缓冲按 `2 * receive_slots` 分配。`batch_limit` 只限制一次回调里的数据报个数。回调前把在途接收补回 `receive_slots`。multishot 不可用时仍保持这么多条单次提交，不是只挂一条。只多分配 `batch_limit` 块不够：一轮里已经投下的可以全部完成。
3. `Create` 只在分段选项被拒绝时失败。发送当下被拒绝则这一笔逐包提交，并关掉发送分段。Linux 用 cmsg，Windows 用完即清粘性选项。段长不含 UDP 头，不重排，最多 64 段。零拷贝和分段卸载同开是 `invalid_argument`，两个平台一样，而且先于 Windows 的 `not_supported`。
4. Linux 显式关掉路径 MTU 发现，Windows 不置 DF。这和 `udp(7)` 的建议相反，换的是两个平台同一种公开行为。回环上不要求复现 `EMSGSIZE`。
5. `reuse_port` 禁止端口 0。多核不承诺单流扩展。
6. `Ipv4Address` 挪到独立小头，TCP 头再导出。这是源码兼容的搬移，不是新地址类型。
7. 分配不变量继续用测试二进制里的 `operator new`，与 TCP 第 11.1 节相同。不增加公开的分配计数。在途接收深度放在已有的测试钩子里，不放进 `Stats`。
8. 固定文件和 SQPOLL 第一版不出现。`recvmsg` bundle、RIO、XDP、连上的 UDP 仍不做。

明确不采纳的建议：把 `Run` 改成 `Poll` 返回；把每对端超时放进引擎；为了可测而公开 `receive_posted`；用另一套分配钩子替换 TCP 已经规定的 `operator new` 办法。
