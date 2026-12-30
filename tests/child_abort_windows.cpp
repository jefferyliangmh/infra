#include "child_abort.hpp"

#include <string>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace infra::test {

bool ChildAborted(const char* executable) {
    std::string command = std::string("\"") + executable + "\" --terminate-child";
    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessA(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process)) {
        return false;
    }
    const DWORD waited = WaitForSingleObject(process.hProcess, 15000);
    DWORD code = 0;
    const BOOL got = GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    // ucrt 的 abort 默认带 _CALL_REPORTFAULT。x64 上先 __fastfail，进程码是 0xC0000409。
    return waited == WAIT_OBJECT_0 && got && (code == 3 || code == 0xC0000409u);
}

} // namespace infra::test
