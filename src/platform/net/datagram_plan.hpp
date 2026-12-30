#pragma once

// ============================================================================
// 文件: src/platform/net/datagram_plan.hpp
// 模块: UDP 内部：拆包与发送合并
// 职责: 纯函数。决定一块接收缓冲切成哪些视图，以及队列前缀里哪些数据报可以一次提交。
// 设计要点:
//   - 不进入公开头，不打开套接字，不分配。
//   - 段长按载荷计，不加 8 字节 UDP 头。CQE 的总长度不参与载荷计算。
//   - 发送合并不重排。同一槽、同一目的地址、等长前缀，末尾可以更短，最多 64 段。
// ============================================================================

#include "infra/net/ipv4_address.hpp"

#include <cstddef>
#include <cstdint>

namespace infra::net::detail {

inline constexpr std::uint32_t kMaxSegments = 64;
// sockaddr_in 在 Linux 与 Windows 上都是 16 字节。纯函数不包含平台头。
inline constexpr std::uint32_t kIpv4NameBytes = 16;

struct Piece final {
    std::uint32_t offset = 0;
    std::uint32_t length = 0;
};

struct SplitResult final {
    bool truncated = false;
    std::uint32_t count = 0;
    Piece pieces[kMaxSegments]{};
};

// segments 为空表示没有合并段长，整段载荷是一个数据报，长度 0 也算一个。
// 给出的段长里出现 0、段数超过 64、总和与 payload_len 不一致，或装不进 capacity，整块作废。
// cqe_total 故意不使用。调用方传入它，是为了让测试能抓住「把完成字节数当成载荷」的错误。
[[nodiscard]] inline SplitResult SplitInbound(std::uint32_t namelen, std::uint32_t payload_len, bool truncated,
                                               std::uint32_t cqe_total, std::uint32_t capacity,
                                               const std::uint32_t* segments, std::uint32_t segment_count) noexcept {
    (void)cqe_total;
    SplitResult out;
    if (truncated || namelen < kIpv4NameBytes || payload_len > capacity) {
        out.truncated = true;
        return out;
    }
    if (segment_count == 0) {
        out.count = 1;
        out.pieces[0] = Piece{0, payload_len};
        return out;
    }
    if (segment_count > kMaxSegments) {
        out.truncated = true;
        return out;
    }
    std::uint64_t sum = 0;
    std::uint32_t offset = 0;
    for (std::uint32_t i = 0; i < segment_count; ++i) {
        const std::uint32_t length = segments[i];
        if (length == 0) {
            out.truncated = true;
            out.count = 0;
            return out;
        }
        sum += length;
        if (sum > payload_len || sum > capacity) {
            out.truncated = true;
            out.count = 0;
            return out;
        }
        out.pieces[i] = Piece{offset, length};
        offset += length;
    }
    if (sum != payload_len) {
        out.truncated = true;
        out.count = 0;
        return out;
    }
    out.count = segment_count;
    return out;
}

// 由一个 GRO/URO 段长展开成等长段，最后一段可以更短。段长 0 作废。
// 展开结果再交给 SplitInbound，因此总和不符的情况不会从这里产生。
[[nodiscard]] inline bool ExpandGro(std::uint32_t payload_len, std::uint32_t segment_size,
                                    std::uint32_t* out, std::uint32_t& count) noexcept {
    count = 0;
    if (segment_size == 0 || segment_size > payload_len) return false;
    if (payload_len == 0) return false;
    const std::uint32_t full = payload_len / segment_size;
    const std::uint32_t tail = payload_len % segment_size;
    const std::uint32_t total = full + (tail > 0 ? 1u : 0u);
    if (total == 0 || total > kMaxSegments) return false;
    for (std::uint32_t i = 0; i < full; ++i) out[i] = segment_size;
    if (tail > 0) out[full] = tail;
    count = total;
    return true;
}

struct OutboundDatagram final {
    Ipv4Address destination{};
    std::uint32_t length = 0;
    std::uint32_t slot = 0;
};

struct SendGroup final {
    std::uint32_t count = 0;
    std::uint32_t segment_size = 0;
    bool segmented = false;
};

// 只取 FIFO 前缀。换槽、换地址、比段长更长、或已经到 64 段就停。
// 比段长短的包可以作为这一组的最后一段。长度为 0 的包单独发送，因为段长 0 不是合法的分段卸载。
[[nodiscard]] inline SendGroup PlanSendGroup(const OutboundDatagram* items, std::uint32_t available,
                                              bool coalesce) noexcept {
    SendGroup group;
    if (items == nullptr || available == 0) return group;
    group.count = 1;
    if (!coalesce || items[0].length == 0) return group;
    const std::uint32_t segment = items[0].length;
    std::uint32_t count = 1;
    while (count < available && count < kMaxSegments) {
        const OutboundDatagram& next = items[count];
        if (next.slot != items[0].slot || !(next.destination == items[0].destination)) break;
        if (next.length == segment) {
            ++count;
            continue;
        }
        if (next.length < segment) {
            ++count;
        }
        break;
    }
    group.count = count;
    group.segment_size = segment;
    group.segmented = count > 1;
    return group;
}

} // namespace infra::net::detail
