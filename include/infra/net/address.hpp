#pragma once

// ============================================================================
// File: include/infra/net/address.hpp
// Module: net: IPv4 endpoint address value type.
// Purpose: Hosts the small Ipv4Address type shared by the TCP engine, the UDP
//          engine, and the blocking sockets. None of them includes a sibling
//          engine header for the address.
// Design notes: numeric IPv4 only; no IPv6 fields, so adding an address family
//   is a future API change. `port` is in host byte order. Equality compares
//   the four octets and the host-order port.
// ============================================================================

#include <cstdint>

namespace infra::net {

struct Ipv4Address final {
    std::uint8_t octets[4]{};
    std::uint16_t port = 0;

    [[nodiscard]] friend bool operator==(Ipv4Address a, Ipv4Address b) noexcept {
        return a.port == b.port && a.octets[0] == b.octets[0] && a.octets[1] == b.octets[1] &&
               a.octets[2] == b.octets[2] && a.octets[3] == b.octets[3];
    }
};

} // namespace infra::net
