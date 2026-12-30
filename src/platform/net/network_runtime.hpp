#pragma once

// 平台网络运行时。公开头不包含它。Linux 是空操作，Windows 初始化 Winsock。

#include "infra/core/error.hpp"

namespace infra::net {

[[nodiscard]] Status EnsureNetworkRuntime();

} // namespace infra::net
