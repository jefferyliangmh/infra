#pragma once

// ============================================================================
// 文件: include/infra/net/ipv4_address.hpp
// 模块: 网络组件：IPv4 地址
// 职责: 提供不含平台类型的数值 IPv4 地址，供 TCP 与 UDP 共用。
// 设计要点:
//   - 这是下沉后的基础类型，不是 TCP 或 UDP 的内部结构。
//   - 没有 IPv6 字段。增加地址族是以后的 API 变更。port 是主机序。
// 线程安全与生命周期: 平凡可复制，没有资源所有权。
// ============================================================================

#include <cstdint>

namespace infra::net {

// 数值 IPv4。没有 IPv6 字段；增加地址族是以后的 API 变更。port 是主机序。
struct Ipv4Address final {
    std::uint8_t octets[4]{};
    std::uint16_t port = 0;

    [[nodiscard]] friend bool operator==(Ipv4Address a, Ipv4Address b) noexcept {
        return a.port == b.port && a.octets[0] == b.octets[0] && a.octets[1] == b.octets[1] &&
               a.octets[2] == b.octets[2] && a.octets[3] == b.octets[3];
    }
};

} // namespace infra::net
