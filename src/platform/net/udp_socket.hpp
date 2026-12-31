#pragma once

// UDP 组件内部。引擎和阻塞套接字共用这一份套接字准备，避免两个平台各写一遍路径 MTU 和连接重置。
// 不给 TCP 用，也不出现在公开头里。

#include "infra/core/error.hpp"

#include <cstdint>

namespace infra::net {

struct UdpSocketKnobs final {
    int receive_buffer_bytes = 0;
    int send_buffer_bytes = 0;
    bool receive_coalesce = false;
    std::uint32_t coalesced_receive_bytes = 0;
    bool reuse_port = false;
};

// fd 是已经创建、尚未绑定的数据报套接字。失败时调用方负责关闭它。
[[nodiscard]] Status PrepareDatagramSocket(std::intptr_t fd, const UdpSocketKnobs& knobs);

// 临时套接字上探测分段卸载选项。调用方不得留下这个套接字。
[[nodiscard]] Status ProbeCoalesceSupport(std::uint32_t coalesced_receive_bytes);

} // namespace infra::net
