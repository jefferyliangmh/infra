#pragma once

// ============================================================================
// 文件: include/infra/net/process_probe.hpp
// 模块: 网络组件：进程级探测
// 职责: 给测试和基准比较描述符数量和进程时间。
// 设计要点:
//   - 这是下沉后的基础工具，不是 TCP 对端或 UDP 引擎的一部分。
//   - 公开接口不出现文件描述符或 Winsock 类型。
// 线程安全与生命周期: 没有资源所有权。只比较同一进程里的前后差值。
// ============================================================================

namespace infra::net {

// wall 是单调时钟，cpu 是本进程用户态加内核态。给基准比较用，不是引擎统计。
struct ProcessSample final {
    double wall_ns = 0;
    double cpu_ns = 0;
};

// 当前进程打开的描述符或句柄数。失败返回 -1。
// Linux 上这次探测自己打开的目录也算在内，所以基线要在同一次调用方式下取得。
[[nodiscard]] int ProcessHandleCount() noexcept;

[[nodiscard]] ProcessSample SampleProcess() noexcept;

} // namespace infra::net
