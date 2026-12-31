// ============================================================================
// 文件: src/platform/net/network_runtime_posix.cpp
// 职责: Linux 上的网络运行时初始化。这里没有 Winsock，函数是空操作。
// ============================================================================

#include "network_runtime.hpp"

namespace infra::net {

Status EnsureNetworkRuntime() { return {}; }

} // namespace infra::net
