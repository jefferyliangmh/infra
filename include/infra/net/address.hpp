#pragma once

// ============================================================================
// File: include/infra/net/address.hpp
// Module: net: IPv4 endpoint address value type.
// Purpose: Hosts the small Ipv4Address type shared by the thread-affine async
//          engine (tcp_engine.hpp) and the blocking peer (peer_socket.hpp) so
//          the blocking peer does not have to include the engine header.
// Design notes: numeric IPv4 only; no IPv6 fields, so adding an address family
//   is a future API change. `port` is in host byte order.
// ============================================================================

#include <cstdint>

namespace infra::net {

struct Ipv4Address final {
    std::uint8_t octets[4]{};
    std::uint16_t port = 0;
};

} // namespace infra::net
