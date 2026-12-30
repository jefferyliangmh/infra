// ============================================================================
// 文件: src/platform/net/process_probe_posix.cpp
// 职责: Linux 上的进程描述符计数和时间采样。这个文件不包含 Windows 分支。
// ============================================================================

#include "infra/net/process_probe.hpp"

#include <dirent.h>
#include <sys/resource.h>
#include <time.h>

namespace infra::net {

int ProcessHandleCount() noexcept {
    DIR* dir = ::opendir("/proc/self/fd");
    if (dir == nullptr) return -1;
    int count = 0;
    while (::readdir(dir) != nullptr) ++count;
    ::closedir(dir);
    return count - 2;
}

ProcessSample SampleProcess() noexcept {
    ProcessSample sample;
    timespec wall{};
    ::clock_gettime(CLOCK_MONOTONIC, &wall);
    sample.wall_ns = static_cast<double>(wall.tv_sec) * 1e9 + static_cast<double>(wall.tv_nsec);
    rusage usage{};
    ::getrusage(RUSAGE_SELF, &usage);
    sample.cpu_ns = (static_cast<double>(usage.ru_utime.tv_sec) + static_cast<double>(usage.ru_stime.tv_sec)) * 1e9 +
                    (static_cast<double>(usage.ru_utime.tv_usec) + static_cast<double>(usage.ru_stime.tv_usec)) * 1e3;
    return sample;
}

} // namespace infra::net
