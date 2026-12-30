# infra.net：UDP 引擎需求

状态：立项规划，未实现。本文只定义问题、取舍、契约和验收，不包含实现。
日期：2026-12-30。
读者：实现者。

[TCP 引擎需求](51-infra-net-requirements.md) 把 UDP 排除在 `TcpEngine` 之外。那条非目标继续有效：不把数据报塞进连接引擎，也不在库里做 DNS、QUIC 或 Modbus。本文单独立项的是另一件事：一个线程要面对大量对端，而「每个数据报一次完成」成为瓶颈。

## 结论

第一版做 `infra::net::UdpEngine`：一个线程、一个 io_uring 或一个 IOCP、最多 8 个未连接的 IPv4 套接字。对端只是地址，引擎不为终端或玩家留对象。接收一次唤醒交付一批数据报，批里每个元素仍是一个数据报。`Send` 失败时带回调用方的 `uint64` 标记，不关闭套接字。

速率手段是显式选项，默认关闭：Linux 的 GSO/GRO 与 Windows 的分段卸载，以及 Linux 的发送零拷贝。平台不接受就让 `Create` 返回 `not_supported`，不降级成另一套语义。Windows 必须关掉 `SIO_UDP_CONNRESET`，否则一个地址的 ICMP 会打断后续所有接收。

三类外部实现把边界画在同一处，所以协议不进库：

- 高性能数据通路（Seastar、nginx、MsQuic）用每核一个未连接套接字，再用分段卸载减少完成次数。RIO、XDP、字节束都不进默认契约。
- 游戏服务端（Unreal、Source、ENet、GameNetworkingSockets、KCP、yojimbo）共用套接字，可靠层各自一套。KCP 甚至不拥有套接字。通道、分片、加密、NAT 和丢包模拟留在上层。
- 采集系统（Q/GDW 1376.1、DLMS/COSEM 的 UDP wrapper、DL/T 698.45）把终端地址、心跳、重传放在帧里。主站回复的是数据报源地址，因为 NAT 映射会变。抄表是上万终端、很低的包速率，`coalesce` 对它没有意义，但默认路径必须能承载它。DNP3 现场多用 TCP。BACnet 的广播和 IEC 61850 的组播另立项。

已有组件只接错误、字节、`Ipv4Address`、`Counter`/`Gauge` 和 `EnsureNetworkRuntime`。`TcpEngine` 的完成环不抽成基类。`PeerSocket` 保持 TCP，测试对端另写。限速和时间轮由调用方在引擎外使用。

IPv6 是下一次契约，排在任何可靠层之前。本文不包含实现。

## 1. 背景

公开平台仍是 Linux x86_64（GCC/Clang）和 Windows x64（MSVC）。设计原则不变：接口按变化边界切开，协议留在上层，热路径先测量，不设跨机器的绝对门槛。

`TcpEngine` 已经证明同一线程模型可以成立：一个线程独占一个 io_uring 或一个 IOCP，热路径不按消息分配，完成未结束不释放描述符，`Stop` 是唯一的跨线程入口。它解决的是连接生命周期。UDP 没有连接、没有半关闭、没有有序字节流，也没有「对端关闭」。把连接槽搬过来，解决不了数据报速率。

`NativeAsyncIoService` 也不适合作为这个入口。它每个操作一个 future，socket 完成路径会再拷贝一次，而且公开的 socket API 只在 Linux 上存在。

## 2. 瓶颈在哪里

大量对端时，贵的不是「对端对象」，而是下面四件事在每个数据报上各发生一次：

1. 一次系统调用，或一次 SQE / OVERLAPPED 提交。
2. 一次完成事件。完成对象、唤醒和收割的成本与数据报个数成正比。
3. 一次缓冲分配，以及地址、控制信息的拷贝。
4. 若每个对端一个套接字，则文件描述符、连接跟踪和缓存失效一起上来。对端数远大于核数时，这比系统调用更早崩。

协议状态（连接号、重传、拥塞窗口）不在这个成本里。那些留在上层。库要拿掉的是「一个数据报，一次分配，一次完成」。

## 3. 现在的做法

### 3.1 一个未连接套接字，对端只是地址

Seastar 的 `udp_channel`、nginx 的 `SO_REUSEPORT`、MsQuic 的 datapath 都是同一选择：每个核一个未连接 UDP 套接字，对端是 `(地址, 端口)`，不是文件描述符。多核由调用方起多个引擎，内核用 `SO_REUSEPORT` 按元组分散。库内不做「把这个对端交给最空闲的线程」。

优点：描述符数不随对端增长，热路径不加锁。缺点：ICMP 不可达、路径 MTU 和 ECN 都以控制消息异步出现，不会变成一次 `recv` 的 EOF。连上的 UDP（`connect` 之后用 `send`/`recv`）省掉地址，但一个对端一个套接字，正好回到要避开的模型。

### 3.2 分段卸载：把多个数据报合成一次提交

这是目前生产 UDP 栈真正用来提高每秒数据报数的办法，不是再包一层完成对象。

| 机制 | 平台 | 行为 | 限度 |
|---|---|---|---|
| `UDP_SEGMENT`（GSO） | Linux 4.18+ | 一次 `sendmsg` 送出多个等长数据报，最后一个可以短 | 同一目的地址；内核上限 64 段 |
| `UDP_GRO` | Linux 5.0+ | 一次 `recvmsg` 拿回同一流上合并的数据报，段长在控制消息里 | 同上。回环不一定真的合并 |
| `UDP_SEND_MSG_SIZE` | Windows | `WSASendMsg` 的分段，对应 GSO | 要看系统和网卡是否接受 |
| UDP RSC / URO（`UDP_RECV_MAX_COALESCED_SIZE`） | Windows | 一次接收交回多个数据报 | 虚拟交换机等配置可能悄悄关掉卸载，`setsockopt` 仍可能成功 |

Paolo Abeni 在 UDP GRO 的初始数据里，接收从大约 76.9 万次调用/秒降到约 2.5 万次，吞吐从 1079 MB/s 升到 1466 MB/s。调用次数掉了，字节数才是收益。MsQuic 的 Linux 与 Windows 用户态路径都走这组卸载；它也记录过 MTU 变小时 GRO 批量算错、吞吐反而下降的回归。

优点：数据报边界还在，只是提交次数下降。失败时退回逐包发送，线上的每个数据报不变。缺点：只合并等长、同一目的地址的包；测试环境经常根本不合并；解析控制消息错一位就会把两包粘成一包。

### 3.3 io_uring：省掉重复提交，不负责粘包

Linux 6.0 起，`IORING_OP_RECVMSG` 可以 multishot，但必须使用 provided buffer。内核在缓冲开头写入 `io_uring_recvmsg_out`（名字长度、控制长度、载荷长度、标志），后面才是地址、控制消息和载荷。一条 CQE 仍是一个数据报（或一个已经合并的 GRO 缓冲），不是「无边界的字节流」。

Linux 6.1 的 `IORING_OP_SENDMSG_ZC` 与 TCP 的 `SEND_ZC` 一样：数据完成若带 `IORING_CQE_F_MORE`，必须再等 `IORING_CQE_F_NOTIF` 才能复用缓冲。提交了零拷贝，不表示这次没有拷贝。

`IORING_RECVSEND_BUNDLE`（Linux 6.10 的发送/接收字节束）不能当作 UDP 接口。它按字节取 provided buffer，不保证数据报边界；liburing 因此关掉了 UDP bundle 测试。2026 年仍在审查的 `recvmsg` bundle 会把信封和载荷摊进多个缓冲，UDP 上的长度语义作者自己还在改。第一版不碰它。

优点：multishot 避免每个数据报重新提交 SQE；provided buffer 避免热路径分配。缺点：信封比流式 `recv` 贵；内核太旧时只能退回单次 `recvmsg` 再提交。这次退回不改变调用方看见的数据报序列，和 TCP 里 multishot accept 退回单次 accept 是同一类。

### 3.4 Windows：IOCP，而不是 RIO

Registered I/O（RIO）是 2012 年专门为「注册缓冲 + 完成队列 + 批量取出」做的。当时它比传统 IOCP 更快。它要求 `WSA_FLAG_REGISTERED_IO`，缓冲必须预先注册，不能和普通 `WSARecvFrom` 混用。MsQuic 在 2025-08 删掉了实验性 RIO 路径，用户态默认留在 IOCP，再用 URO 和发送分段减少每次完成里的数据报数。XDP for Windows 是另一条绕过协议栈的数据通路，延迟更低，但要单独的队列、包内存和驱动，而且不能当成 Winsock 套接字。

优点（IOCP + URO）：和 `TcpEngine` 的完成端口、`GetQueuedCompletionStatusEx` 批量收割是同一模型；没有第二套缓冲注册生命周期。缺点：没有 Linux 那种 multishot，预投递个数要自己保持；URO 是否真的合并，不能用「选项设置成功」来证明。

### 3.5 内核旁路

DPDK、Linux AF_XDP、Windows XDP 把每秒包数再提一档，因为它们不走完整协议栈。代价是权限、网卡队列、独立包内存，以及和普通套接字不同的错误模型（路由、ICMP、防火墙都不在原处）。TCP 引擎已经把 DPDK 和 AF_XDP 列为非目标。UDP 更适合它们，但那是另一个产品，不是本文这个引擎的后端。

### 3.6 游戏服务端和其他成熟产品

专用游戏服务端的对端数通常是几十到几百，不是本文要打满的包速率。它们的套接字用法仍然一致，协议层则各自一套，不能收成一个库组件。

| 产品 | 套接字上做什么 | 留在协议里的 |
|---|---|---|
| Unreal `IpNetDriver` | 一个 UDP 套接字；循环 `RecvFrom` 直到排空；接收缓冲常设到 2MB。可选单独接收线程，用队列把包交给游戏线程 | 无状态握手、Bunch 可靠流、PacketHandler 加密和压缩 |
| Source `netchan` | 一个游戏套接字；查询协议常常是另一个 UDP 端口。同一线程上抽干接收再限速发送 | 可靠片段与不可靠数据打在同一个数据报里、挑战应答、每客户端 choke |
| Valve GameNetworkingSockets | 底层仍是共享 UDP。`ISteamNetworkingMessages` 按地址发送时，库自己建连接 | 消息边界、分片、ACK 向量、lane、AES-GCM、ICE、丢包模拟。IPv6 是公开能力 |
| ENet | 一个 host 套接字，`enet_host_service` 泵送 | 最多 255 个通道、分片重组、静态带宽和动态节流、每 peer 超时 |
| KCP | 不拥有套接字。调用方提供 `udp_output` 和时钟，内部不做系统调用 | 为低延迟调过的 ARQ。两个源文件，叠在任何 UDP 上面 |
| yojimbo / netcode.io | 假设 100 人以内的客户端/服务器，底层就是 `sendto`/`recvfrom` | connect token、加密、重放保护、分片、可靠与不可靠消息 |
| RakNet（含基岩版） | 一个或少数套接字 | 多种可靠类型、对象复制。这是游戏框架，不是套接字 |

KCP 把边界画得最清楚：可靠传输是算法，套接字是别人的。ENet、GNS、Source、Unreal 的可靠层互相不兼容（滑动窗口、ACK 向量、快速重传、lane 权重都不同）。把其中一种放进 `infra`，就是选定一种游戏协议。

这些产品在套接字层反复自己写、并且两个平台行为还必须一致的，只有下面几件。本文因此把它们补进契约：

- Windows 上关掉 `SIO_UDP_CONNRESET`。否则前面某个地址的 ICMP 不可达会让后面的 `WSARecvMsg` 以连接重置失败，整个服务端收包中断。这是实现义务，不是选项。
- 接收和发送缓冲的字节数。Unreal 的构建器把接收缓冲设成 2MB，是为了扛一个 tick 里的突发，不是协议。
- 一次唤醒交付一批数据报，而不是每个包一次回调。Unreal 的 `while (HasPendingData) RecvFrom` 和 GRO 是同一件事。批里的每个元素仍是一个数据报。
- 发送时带一个调用方的 `uint64` 标记。异步失败时错误回调带回这个标记。上层的 KCP 或重传表自己认领，引擎不建 peer。
- 可选的本机目的地址。多网卡的专用服务器和中继必须从收到包的那块网卡回包。Linux `IP_PKTINFO`，Windows 的 `WSARecvMsg` 控制信息。默认关。
- 一个引擎上少数几个套接字，而不是一个。游戏端口和查询端口要在同一条完成循环里。上限 8。对端仍然不是套接字。
- 可选的内核接收时间戳，给射击游戏做延迟补偿。选项打开但平台不提供时，`Create` 返回 `not_supported`，不用「一边是真实时间、一边是 0」冒充同一行为。默认关。

IPv6 是 GNS 已经公开的能力，也是公网客户端会碰到的。它要换地址类型，不是加一个标志。第一版仍只做 IPv4，和 `TcpEngine` 的地址一致。下一次契约改动是 IPv6，排在任何可靠层之前。

明确不进库：可靠与不可靠通道、分片重组、加密和 connect token、NAT/ICE/中继、拥塞和每 peer 节流、peer 表和空闲超时、丢包延迟模拟、压缩、把多条业务消息拼进一个数据报。节流用已有的 `BasicTokenBucket`，放在引擎外面。模拟丢包放在测试替身里，不放进发送路径。

### 3.7 分布式采集和电力抄表

用电信息采集的表计侧通常不是 UDP。DL/T 645 走 RS-485、载波或微功率无线，到集中器为止。UDP 出现在集中器到主站这一段。

Q/GDW 1376.1（代替 376.1）写明传输接口有两类：TCP/UDP，以及串行口。TCP 和 UDP 的登录、心跳都用规约里的链路测试服务，周期由规约参数决定，不是套接字保活。帧是 FT1.2。终端地址、组地址和系统广播地址都在地址域里，用来做主从问答和终端主动上报。主站要回答的是这个数据报的源 IP 和端口：公网终端在 NAT 后面，映射会变，终端地址不变。DLMS/COSEM 的无连接传输（IEC 62056-4-7）更直接：wrapper 无状态，一个 UDP 数据报里一个 WPDU，标准 UDP 即可，常用端口 4059。DL/T 698.45 的链路和对象也在帧里，实现选 TCP 或 UDP，不把对象模型交给套接字。

相邻系统不要当成同一种套接字需求：

| 系统 | UDP 上实际怎么做 | 对组件的含义 |
|---|---|---|
| 1376.1 / DLMS 主站 | 一个端口收全部终端。下行 `Send` 到该终端最近一次上报的源地址。重传、超时、FCB/序号都在规约里 | 已经是本文的模型。引擎不记录终端 |
| DNP3 | 现场绝大多数是 TCP/20000。UDP 只用于少量广播对时或单向遥测，丢了由应用层发现 | 不为 DNP3 做可靠 UDP |
| BACnet/IP | UDP/47808。Who-Is 发子网广播，跨网段靠 BBMD 转发 | 广播和 BBMD 是楼宇规约。第一版不打开 `SO_BROADCAST` |
| IEC 61850 GOOSE / SV | 站内是二层组播，没有 IP。可路由的 R-GOOSE / R-SV 才是 UDP 组播，端口 102，安全在 IEC 62351 | 组播成员、IGMP 不进第一版 |
| CoAP / LwM2M | 可确认消息自己重传。消息号在 UDP 载荷里 | 同上，不进套接字 |

抄表主站的规模是上万个终端地址、很低的包速率，不是每秒百万数据报。`coalesce` 对这种流量没有意义：目的地址不同，长度也不同，默认必须保持关闭。引擎的内存只允许随套接字槽和在途数据报增长，不允许为每个终端地址留对象。一个死终端的 ICMP 不可达不能打断其他终端的接收，这和已经要求关掉的 `SIO_UDP_CONNRESET` 是同一件事。应用层超时用调用方自己的时钟，不用套接字替规约保存「这个终端多久没回」。

因此采集系统不增加套接字功能。它只确认三件已经写下的事：回包地址来自数据报本身，一个数据报一条规约帧，规约状态不进库。`SO_BROADCAST`、组播组和 BBMD 留到有明确的楼宇或站间采集需求时再单独立项。

## 4. 选择

| 做法 | 决定 | 理由 |
|---|---|---|
| 每对端一个套接字，或连上的 UDP | 不做 | 描述符和对端一起增长，不是「大量对端」 |
| 未连接套接字，对端只是地址 | 采纳 | 与 Seastar、nginx、MsQuic、Unreal、ENet、1376.1 主站一致。库内不建对端表。个数见下一行 |
| 一个引擎最多 8 个套接字 | 采纳 | Source 的游戏端口和查询端口要在同一条完成循环里。第 9 个 `Bind` 返回 `resource_exhausted` |
| 一次唤醒一批数据报 | 采纳 | 对齐 Unreal 的排空循环和 GRO。批内边界保持，不把两包粘成一包 |
| 发送标记 | 采纳 | 异步失败带回 `uint64` 标记。替代「引擎里的 peer 表」 |
| 本机目的地址、内核时间戳 | 显式选项，默认关 | 多网卡回包和延迟补偿。平台做不到则 `not_supported` |
| 接收/发送缓冲大小 | 采纳，0 表示不改系统默认 | Unreal 用大接收缓冲扛 tick 突发 |
| Windows `SIO_UDP_CONNRESET` | 实现里关掉 | 不暴露成选项。不关就会让无关 ICMP 打断后续接收 |
| 多核 | 调用方起多个引擎。`reuse_port` 是显式选项 | 库不做负载均衡，也不把套接字交给别的线程 |
| Linux 提交 | io_uring `recvmsg` / `sendmsg`。multishot + provided buffer 能用就用，`-EINVAL` 时退回单次再提交 | 退回不改变数据报序列。不使用 bundle |
| Linux 零拷贝发送 | 显式选项，默认关。通知完成前不复用缓冲 | 与 TCP `SEND_ZC` 同一契约。Windows 返回 `not_supported` |
| 分段卸载 | 显式选项，默认关。引擎在进入回调前拆成单个数据报，再装进这一批 | 这是速率手段。批里每个元素仍是一个数据报 |
| Windows | IOCP 上的 `WSARecvMsg` / `WSASendMsg`，批量收割 | 与 TCP 引擎同一完成模型。不用 RIO，不用 XDP |
| 内核旁路 | 不做 | 权限、队列和错误模型都不同，不能伪装成这个套接字 |
| future、协程、每数据报一个完成回调 | 不做 | TCP 评审已否决把缓冲在 `Stop` 时退回调用方。UDP 同样不把所有权送回别的线程 |

默认路径必须在没有卸载、没有零拷贝的机器上正确。打开 `coalesce` 或 `send_zero_copy` 时，平台不接受就让 `Create` 返回 `not_supported` 或 `permission_denied`，不偷偷改成另一套性能语义。卸载打开之后，内核没有真的合并，功能测试仍然通过：调用方看见的仍是原来那些数据报。

## 5. 目标

组件名 `infra::net::UdpEngine`。一个线程独占一个 io_uring 或一个 IOCP，以及最多 8 个未连接的 IPv4 UDP 套接字。

第一版要证明：

- 对端数不增加描述符，也不增加引擎里的对象。一万个终端地址仍然只占用这几个套接字上的在途数据报。
- 预热之后，接收和排队发送不按数据报分配。
- 数据报边界保持。两个 64 字节的包不会变成一个 128 字节的包，也不会拆成别的长度。空数据报是合法载荷。同一次接收回调可以带多个数据报。
- 超过接收槽的包不作为成功载荷交给回调。
- 发送队列满时返回 `queue_full`，调用方的 `Buffer` 原样留下。
- 异步发送失败带回提交时的标记，并且不关闭套接字。
- 在途发送未完成时关闭套接字，ASan 不出现释放后使用。
- Linux 与 Windows 的公开行为和错误类别一致。零拷贝不是 Windows 的公开行为。Windows 不因 ICMP 不可达中断后续接收。

## 6. 非目标

- DNS、QUIC、RTP、Modbus、1376.1、DL/T 645、DL/T 698.45、DLMS/COSEM、DNP3、BACnet、IEC 61850、游戏可靠层或其他协议。没有重传、拥塞控制、通道、分片重组、加密、connect token、NAT 穿透、peer 表或丢包模拟。广播和组播也不在第一版。
- IPv6、组播、广播、连上的 UDP。IPv6 是下一次契约，不在第一版里加一个半截地址。
- 把 ICMP 不可达或 ECN 交给调用方。发往没有监听者的地址，本地 `Send` 仍然可以成功。Windows 上这些 ICMP 只用来避免打断接收，不变成错误回调。
- DPDK、AF_XDP、Windows XDP、RIO。
- `IORING_RECVSEND_BUNDLE`，以及任何不保留数据报边界的批量接收。
- future、协程、跨线程 `Send`。第一版不使用 `BoundedMpscQueue`。
- 扩展 `TcpEngine` 或 `NativeAsyncIoService`。
- 跨机器的绝对包速率门槛。

## 7. 公开契约

公开头不出现 `SOCKET`、`WSAMSG`、`msghdr` 或平台 `#ifdef`。Linux 与 Windows 各一个翻译单元，由构建系统选择。队列、统计和回调分发可以共用；提交和完成解析不共用，也不用 `#ifdef` 缠在一起。

阻塞测试对端单独叫数据报对端，不塞进 `PeerSocket`。`PeerSocket` 保持 TCP。句柄仍是实现里的 `intptr_t`。Winsock 初始化继续走已有的内部运行时初始化。

线程模型与 `TcpEngine` 相同：

- `Bind`、`Send`、设置回调只允许所属线程。其他线程调用返回 `busy`，不改变状态。
- `Stop` 是唯一的跨线程操作，只叫醒 `Run`。
- 析构发现 `Run` 在别的线程时，先 `Stop` 并等待返回。
- 回调里可以 `Send`，不可以 `Run`，不可以销毁引擎。销毁引擎是 `std::terminate`。
- 回调里的 `ByteView` 在回调返回后失效。要留下字节，调用方自己拷贝。

一个引擎最多绑定 8 个套接字。`Bind` 返回套接字槽号和实际地址。端口 0 由系统分配。第 9 次 `Bind` 返回 `resource_exhausted`，不替换已有套接字。每个槽独立计数发送队列。

`Send(槽号, 地址, Buffer, 标记)`：

- 槽号无效：返回 `invalid_argument`，不取走 `Buffer`。
- 载荷长度大于 `max_datagram_bytes`：返回 `invalid_argument`，不取走 `Buffer`。
- 该槽的排队个数或未完成字节达到上限：返回 `queue_full`，不取走 `Buffer`。
- 成功则取走 `Buffer`。完成时释放，不提供逐包成功回调。
- 异步发送失败：套接字保持打开，错误回调得到 `io_error`、槽号、目的地址和提交时的标记。载荷已经释放，标记是调用方找回自己那一笔的唯一办法。
- 空载荷允许，并占用一个排队名额。

接收回调拿到这一次唤醒里的一批数据报。每个元素有来源地址、载荷、所属槽号；打开了对应选项时还有本机目的地址或内核时间戳。批的个数至少为 1，不超过创建时的接收批量上限。引擎若从 GRO/URO 拿到合并缓冲，必须先拆开再放进这批。截断的数据报不进批，只增加截断计数。批里的视图在回调返回后全部失效。

`reuse_port` 只在 Linux 上表示 `SO_REUSEPORT`。Windows 没有同等的按元组分散，`Create` 返回 `not_supported`，不用 `SO_REUSEADDR` 假装做成了。

Windows 实现在每个套接字上关闭 `SIO_UDP_CONNRESET`。Linux 没有对应的开关，也不要模拟出「收到 ICMP 就重置套接字」。

## 8. 创建选项

| 选项 | 默认 | 失败时 |
|---|---|---|
| `max_datagram_bytes` | 2048，合法范围 1 到 65507 | `invalid_argument` |
| 接收槽个数、一次回调的批量上限 | 有上界，创建时一次分配 | `invalid_argument` 或 `resource_exhausted` |
| `max_queued_datagrams`、`max_queued_bytes` | 每个套接字槽各自一份上界 | 运行中返回 `queue_full` |
| `receive_buffer_bytes`、`send_buffer_bytes` | 0，表示不改系统默认 | 系统拒绝时 `io_error` |
| `receive_destination`、`receive_timestamp` | 关 | 打开但系统拒绝时 `not_supported` |
| `coalesce` | 关 | 打开但系统拒绝时 `not_supported` |
| `send_zero_copy` | 关 | Windows，或内核不支持时 `not_supported` |
| `reuse_port` | 关 | Windows `not_supported` |

`coalesce` 打开时：Linux 使用 `UDP_SEGMENT` 与 `UDP_GRO`；Windows 使用发送分段与 URO。只把同一目的地址、等长的连续发送并成一次提交，最后一段可以更短。接收侧按控制消息里的段长拆开。没有控制消息的普通接收就按一个数据报交付。

## 9. 现有组件

引擎本体只接下面这些，不改它们的契约。

| 已有物 | 怎么用 |
|---|---|
| `Errc`、`Error`、`Result`、`Status`、`Fail` | 全部失败通道。`queue_full`、`busy`、`not_supported`、`io_error` 的含义与 TCP 相同 |
| `ByteView`、`MutableByteView` | 接收回调里的载荷。回调返回后失效 |
| `Buffer` | 只用于 `Send` 的所有权。`queue_full` 和参数错误不取走。接收槽不用它 |
| `Ipv4Address` | 定义在 `tcp_engine.hpp`。`PeerSocket` 已经为了这个类型包含该头。UDP 公开头同样包含，不复制一份地址，也不把地址类型搬出去 |
| `Counter`、`Gauge` | 统计字段。热路径只做 relaxed 原子加。不使用 `Histogram`，那是基准自己的事 |
| `EnsureNetworkRuntime` | 内部头。Windows 上进程内一次 `WSAStartup`，Linux 空操作。`Create` 先调它 |

`TcpEngine::Impl` 不抽成公共基类。环、完成端口、固定文件和零拷贝通知留在各自的翻译单元里。UDP 要照抄的是已经验证过的规则，不是把 TCP 的连接槽改成数据报槽：

- 一个线程独占一个 io_uring 或一个 IOCP。`Stop` 只通过 eventfd 或向完成端口投递来叫醒 `Run`。
- `Create` 失败时不留下环、端口或套接字。
- 固定文件、multishot provided buffer、`SEND_ZC` 的通知完成、SQPOLL，探测失败就返回 `not_supported` 或 `permission_denied`，不降级成另一套语义。
- 取消完成和原始完成是两次事件。零拷贝在通知到达前不释放缓冲。provided buffer 的槽在回调返回后才归还。IOCP 的批量数组在等待前分配。
- 回调抛出的异常留在 `Run` 里，记入异常计数，不逃出引擎。
- 平台错误收成 `Error`，公开头不出现 `SOCKET`、`msghdr`、`WSAMSG`。

接收槽是引擎私有的定长数组，创建时一次分配。`Buffer` 内部是 `std::vector`，地址不稳定，不能注册为 provided buffer。`Arena` 也不用：`Reset` 会让还在回调里的视图失效。

测试和基准复用，但不进引擎：

- `ProcessHandleCount`、`SampleProcess`：描述符差值和 CPU/墙钟，用法与 TCP 测试相同。
- `XXH64`：基准里核对载荷，不放进收发路径。
- 平台翻译单元的拆法：POSIX 一份、Windows 一份，由构建系统选择。
- 阻塞对端新建数据报类型，不扩展 `PeerSocket`。`PeerSocket` 是 TCP，带监听、半关闭、`RST` 和 `TCP_NODELAY`。

调用方在引擎外面使用，引擎热路径不调用：

- `BasicTokenBucket`：抄表或游戏要限速时，在 `Send` 之前自己扣。引擎不内置节流。
- `TimingWheel`、`TimerService`：应用层超时。UDP 没有每终端的空闲超时，所以引擎不持有时间轮。

这些不参与搭建：`NativeAsyncIoService` 和 `AsyncIoService`（每个操作一个 future，socket 完成还会再拷贝，而且公开的 socket API 只在 Linux 上存在）、`ThreadPool`、`CallbackPool`、`BoundedMpscQueue`、`EpochDomain`、`SnapshotStore`、`SkipList`、`ShardedLruCache`、`BloomFilter`、`Crc32c`、压缩、`ByteCodec`、文件和目录 IO、`Logger`、`Tracing`。第一版 `Send` 不跨线程，所以上不了 MPSC。日志和追踪放进热路径会分配。

## 10. 验收

功能测试用阻塞数据报对端，不写平台 `#ifdef`。

| 编号 | 场景 | 通过标准 |
|---|---|---|
| U1 | 绑定端口 0 | 得到非 0 端口，并且能收到数据 |
| U2 | 两个不同载荷，含空载荷和 `0x00` | 都交付，顺序和字节相同，地址是发送方。允许出现在同一次批量回调里 |
| U3 | 一万个来源地址 | 进程描述符不随来源增加；套接字数等于 `Bind` 次数 |
| U4 | 队列上限为 1，且不收割 | 第二笔 `Send` 返回 `queue_full`，原缓冲仍归调用方 |
| U5 | 载荷大于 `max_datagram_bytes` | `invalid_argument`，不取走缓冲 |
| U6 | 大于接收槽的入站数据报 | 不进入接收回调；套接字仍可接收后续小包 |
| U7 | 在途发送时 `Stop` 或析构 | 5 秒内返回；ASan 无释放后使用 |
| U8 | 其他线程 `Send` | `busy`，队列不变 |
| U9 | 回调中销毁引擎 | 进程因 `std::terminate` 结束 |
| U10 | `coalesce` 打开后来回 N 个等长数据报 | N 个数据报都交付，逐字节相同，允许分批。平台拒绝则 `Create` 为 `not_supported`，测试跳过 |
| U11 | `send_zero_copy` 回环 | 逐字节相同。Windows 为 `not_supported`。通知完成前不释放缓冲 |
| U12 | 预热后一万个 64 字节来回 | 测试里替换过的 `operator new` 增量为 0 |
| U13 | 两个槽，发往各自端口 | 回调里的槽号与端口对应。第 9 次 `Bind` 返回 `resource_exhausted` |
| U14 | 注入一次异步发送失败 | 错误回调的标记、槽号和目的地址与那次 `Send` 一致，套接字仍能接收 |
| U15 | `receive_destination` 打开 | 回调里的本机地址端口等于绑定端口。平台拒绝则跳过 |

基准单独记录，21 轮：数据报/秒、MiB/秒、p50、p99、CPU/墙钟，以及载荷 XXH64。XXH64 必须与发送一致。对照是同一进程里的阻塞 `sendto`/`recvfrom`。`coalesce` 关和开各一行。CI 只要求行存在、数值为正、哈希一致。不把「必须比阻塞路径快」写成失败条件。回环上卸载可能不起作用，这时说明写进备注，不作为失败。

## 11. 实现顺序

1. 平台无关的公开契约、阻塞数据报对端，以及默认路径：单数据报 `recvmsg` / `WSARecvMsg` 与 `sendmsg` / `WSASendMsg`。先让 U1 到 U9、U12 到 U15 在两个平台通过。U15 被平台拒绝时跳过。
2. Linux 在探测通过后改用 multishot recvmsg 和 provided buffer。探测失败保持单次提交。这一步不增加公开选项。
3. `coalesce` 与 `send_zero_copy`，即 U10 和 U11。解析和拆包要有单独测试，不能只靠回环碰巧合并。
4. 基准。没有这一步，不能声称卸载值得打开。

任何一步若只能在一个平台上做对，就不要合并。公开行为缺一块时，返回明确的 `Errc`，而不是用 `#ifdef` 让测试改期望。
