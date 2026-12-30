#include "child_abort.hpp"

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

namespace infra::test {

bool ChildAborted(const char* executable) {
    const pid_t child = ::fork();
    if (child < 0) return false;
    if (child == 0) {
        ::execl(executable, executable, "--terminate-child", nullptr);
        _exit(127);
    }
    int status = 0;
    if (::waitpid(child, &status, 0) != child) return false;
    return WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
}

} // namespace infra::test
