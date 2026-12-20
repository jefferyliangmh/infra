#pragma once
// OOM fault injection for file-open preallocation contracts. Enabled only in test builds.
#include <atomic>
#include <cstdint>
namespace infra::io::detail {
enum class OpenAllocationPoint : std::uint32_t {
    writable_file_wrapper = 1u << 0, native_async_file_wrapper = 1u << 1,
    native_async_file_state = 1u << 2, file_log_sink = 1u << 3,
    file_lock_wrapper = 1u << 4,
    native_async_service_wrapper = 1u << 5,
    iocp_worker_start_after_first = 1u << 6
};
#if defined(INFRA_ENABLE_TEST_HOOKS)
inline std::atomic<std::uint32_t> open_allocation_failures{0};
inline void FailNextOpenAllocationForTesting(OpenAllocationPoint p) noexcept {
    open_allocation_failures.fetch_or(static_cast<std::uint32_t>(p),std::memory_order_release);
}
inline bool ConsumeOpenAllocationFailure(OpenAllocationPoint p) noexcept {
    const auto bit=static_cast<std::uint32_t>(p);
    auto v=open_allocation_failures.load(std::memory_order_acquire);
    while(v&bit) if(open_allocation_failures.compare_exchange_weak(v,v&~bit,
      std::memory_order_acq_rel,std::memory_order_acquire)) return true;
    return false;
}
#else
inline void FailNextOpenAllocationForTesting(OpenAllocationPoint) noexcept {}
inline bool ConsumeOpenAllocationFailure(OpenAllocationPoint) noexcept { return false; }
#endif
} // namespace infra::io::detail
