#pragma once

// ============================================================================
// File: src/platform/append_cursor.hpp
// Module: io platform layer: shared append-cursor state-machine primitives.
// Purpose: Single copy of the monotonic append-cursor CAS logic reused by both
//          native async backends (Linux io_uring and Windows IOCP) so their
//          logical-size / append-offset advance and positioned-write tail
//          reclamation cannot drift apart.
// ============================================================================

#include <atomic>
#include <cstdint>

namespace infra::io::detail {

// Advance an atomic maximum. Concurrent completions can arrive out of order,
// so both the logical size and the append cursor only move forward; an older
// completion must never roll the value back. The release CAS pairs with the
// acquire loads in Size()/AppendOffset().
inline void AdvanceMaximum(std::atomic<std::uint64_t>& target,
                           std::uint64_t candidate) noexcept {
    auto current = target.load(std::memory_order_relaxed);
    while (current < candidate &&
           !target.compare_exchange_weak(current, candidate,
               std::memory_order_release, std::memory_order_relaxed)) {}
}

// Reclaim the uncommitted tail of a positioned write. Only when the cursor
// still sits at this reservation's end is the tail rolled back; a later
// reservation that moved the cursor forward is never undone.
inline void ReclaimTail(std::atomic<std::uint64_t>& append_offset,
                        std::uint64_t reserved_end,
                        std::uint64_t committed_end) noexcept {
    if (committed_end > reserved_end) return;
    auto current = append_offset.load(std::memory_order_relaxed);
    while (current == reserved_end && committed_end < current) {
        if (append_offset.compare_exchange_weak(
                current, committed_end, std::memory_order_release,
                std::memory_order_relaxed))
            return;
    }
}

} // namespace infra::io::detail
