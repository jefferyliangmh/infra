// ============================================================================
// 文件: src/platform/net/process_probe_windows.cpp
// 职责: Windows 上的进程句柄计数和时间采样。这个文件不包含 POSIX 分支。
// ============================================================================

#include "infra/net/process_probe.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace infra::net {

int ProcessHandleCount() noexcept {
    DWORD count = 0;
    if (!GetProcessHandleCount(GetCurrentProcess(), &count)) return -1;
    return static_cast<int>(count);
}

ProcessSample SampleProcess() noexcept {
    ProcessSample sample;
    LARGE_INTEGER counter{};
    LARGE_INTEGER frequency{};
    QueryPerformanceCounter(&counter);
    QueryPerformanceFrequency(&frequency);
    sample.wall_ns = static_cast<double>(counter.QuadPart) * 1e9 / static_cast<double>(frequency.QuadPart);
    FILETIME created{};
    FILETIME exited{};
    FILETIME kernel{};
    FILETIME user{};
    GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
    ULARGE_INTEGER kernel_ticks{};
    ULARGE_INTEGER user_ticks{};
    kernel_ticks.LowPart = kernel.dwLowDateTime;
    kernel_ticks.HighPart = kernel.dwHighDateTime;
    user_ticks.LowPart = user.dwLowDateTime;
    user_ticks.HighPart = user.dwHighDateTime;
    sample.cpu_ns = static_cast<double>(kernel_ticks.QuadPart + user_ticks.QuadPart) * 100.0;
    return sample;
}

} // namespace infra::net
