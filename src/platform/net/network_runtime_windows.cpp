// ============================================================================
// 文件: src/platform/net/network_runtime_windows.cpp
// 职责: Windows 上初始化 Winsock。TCP 与 UDP 都先走这里，不放进对端套接字。
// ============================================================================

#include "network_runtime.hpp"

#include <mutex>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>

namespace infra::net {

Status EnsureNetworkRuntime() {
    static std::once_flag once;
    static int error = 0;
    std::call_once(once, [] {
        WSADATA data{};
        error = WSAStartup(MAKEWORD(2, 2), &data);
    });
    if (error != 0) return Fail(Errc::io_error, "WSAStartup", std::error_code(error, std::system_category()));
    return {};
}

} // namespace infra::net
