#include "infra/io/native_file_system.hpp"
#include "infra/core/byte_view.hpp"
#include "test_support.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#define NOMINMAX
#include <Windows.h>
#else
#include <cerrno>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

enum class CrashPhase { staged, renamed, synced };

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        static std::atomic<unsigned long long> sequence{0};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
            ("infra-crash-recovery-" + std::to_string(stamp) + "-" +
             std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)));
        std::error_code error;
        if (!std::filesystem::create_directory(path_, error) || error)
            throw std::runtime_error(
                "could not create crash-recovery directory: " + error.message());
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    [[nodiscard]] const std::filesystem::path& Path() const noexcept {
        return path_;
    }

private:
    std::filesystem::path path_;
};

int ChildTransaction(const std::filesystem::path& directory, CrashPhase phase) {
    infra::io::NativeFileSystem fs;
    const auto destination = directory / "current.bin";
    const auto staging = directory / "staging.bin";

    auto opened = fs.OpenWrite(staging, infra::io::WriteMode::truncate);
    if (!opened) return 10;
    if (!(*opened)->Append(infra::AsBytes("new-generation"))) return 11;
    if (!(*opened)->Sync()) return 12;

    // Keep the writer alive. std::_Exit bypasses C++ destructors; process exit
    // closes the native file handle in the operating system.
    if (phase == CrashPhase::staged) std::_Exit(0);

    if (!fs.AtomicReplace(staging, destination)) return 13;
    if (phase == CrashPhase::renamed) std::_Exit(0);

    const auto directory_sync = fs.SyncDirectory(directory);
    if (!directory_sync) return 14;
    // not_supported is an explicit durability downgrade. Parent reopen checks
    // live-process consistency only, not post-power-loss durability.
    std::_Exit(0);
}

#if defined(_WIN32)

std::wstring QuoteWindowsArgument(std::wstring_view argument) {
    std::wstring quoted{L"\""};
    std::size_t backslashes = 0;
    for (const wchar_t character : argument) {
        if (character == L'\\') {
            ++backslashes;
        } else if (character == L'"') {
            quoted.append(backslashes * 2 + 1, L'\\');
            quoted.push_back(L'"');
            backslashes = 0;
        } else {
            quoted.append(backslashes, L'\\');
            quoted.push_back(character);
            backslashes = 0;
        }
    }
    quoted.append(backslashes * 2, L'\\');
    quoted.push_back(L'"');
    return quoted;
}

void RunChild(
    const std::filesystem::path& executable,
    const std::filesystem::path& directory,
    std::wstring_view phase) {
    const std::wstring executable_text = executable.wstring();
    std::wstring command =
        QuoteWindowsArgument(executable_text) + L" --child " +
        QuoteWindowsArgument(directory.wstring()) + L" " +
        QuoteWindowsArgument(phase);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!::CreateProcessW(executable_text.c_str(), command.data(), nullptr,
                          nullptr, FALSE, 0, nullptr, nullptr,
                          &startup, &process))
        throw std::runtime_error("CreateProcessW failed in crash-recovery test");

    const DWORD wait_result = ::WaitForSingleObject(process.hProcess, INFINITE);
    DWORD exit_code = 1;
    const BOOL got_exit_code =
        wait_result == WAIT_OBJECT_0 &&
        ::GetExitCodeProcess(process.hProcess, &exit_code);
    (void)::CloseHandle(process.hThread);
    (void)::CloseHandle(process.hProcess);
    if (!got_exit_code || exit_code != 0)
        throw std::runtime_error("crash-recovery child transaction failed");
}

#else

void RunChild(
    const std::filesystem::path& executable,
    const std::filesystem::path& directory,
    std::string_view phase) {
    const std::string executable_text = executable.string();
    const std::string directory_text = directory.string();
    const std::string phase_text(phase);
    const pid_t child = ::fork();
    if (child < 0)
        throw std::runtime_error("fork failed in crash-recovery test");
    if (child == 0) {
        ::execl(executable_text.c_str(), executable_text.c_str(),
                "--child", directory_text.c_str(), phase_text.c_str(),
                static_cast<char*>(nullptr));
        ::_exit(127);
    }

    int status = 0;
    pid_t waited = -1;
    do {
        waited = ::waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        throw std::runtime_error("crash-recovery child transaction failed");
}

#endif

void WriteAndSync(
    infra::io::NativeFileSystem& fs,
    const std::filesystem::path& path,
    std::string_view value) {
    auto opened = fs.OpenWrite(path, infra::io::WriteMode::truncate);
    INFRA_CHECK(opened);
    INFRA_CHECK((*opened)->Append(infra::AsBytes(value)));
    INFRA_CHECK((*opened)->Sync());
}

std::string ReadFile(
    infra::io::NativeFileSystem& fs,
    const std::filesystem::path& path) {
    auto opened = fs.OpenRead(path);
    INFRA_CHECK(opened);
    const auto size = (*opened)->Size();
    INFRA_CHECK(size <= 1024);
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    auto count = (*opened)->ReadAt(0, bytes);
    INFRA_CHECK(count && *count == bytes.size());
    return std::string(
        reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

void CheckDirectorySyncCapability(
    infra::io::NativeFileSystem& fs,
    const std::filesystem::path& directory) {
    const auto result = fs.SyncDirectory(directory);
    INFRA_CHECK(result);
    INFRA_CHECK(*result == infra::io::DirectorySyncResult::synced ||
                *result == infra::io::DirectorySyncResult::not_supported);
}

void TestProcessTerminationRecovery(const std::filesystem::path& executable) {
    TemporaryDirectory temporary;
    infra::io::NativeFileSystem fs;
    const auto directory = temporary.Path();
    const auto destination = directory / "current.bin";
    const auto staging = directory / "staging.bin";

    WriteAndSync(fs, destination, "old-generation");
    CheckDirectorySyncCapability(fs, directory);

#if defined(_WIN32)
    RunChild(executable, directory, L"staged");
#else
    RunChild(executable, directory, "staged");
#endif
    // Before publication the old complete target remains authoritative.
    INFRA_CHECK(ReadFile(fs, destination) == "old-generation");
    INFRA_CHECK(fs.RemoveFile(staging));

#if defined(_WIN32)
    RunChild(executable, directory, L"renamed");
#else
    RunChild(executable, directory, "renamed");
#endif
    // Atomic replacement is visible after process exit. This is not a power-cut
    // test; only the live filesystem state after a new process is checked.
    INFRA_CHECK(ReadFile(fs, destination) == "new-generation");

    WriteAndSync(fs, destination, "old-generation");
    CheckDirectorySyncCapability(fs, directory);
#if defined(_WIN32)
    RunChild(executable, directory, L"synced");
#else
    RunChild(executable, directory, "synced");
#endif
    INFRA_CHECK(ReadFile(fs, destination) == "new-generation");
}

CrashPhase ParsePhase(
#if defined(_WIN32)
    std::wstring_view value
#else
    std::string_view value
#endif
) {
#if defined(_WIN32)
    if (value == L"staged") return CrashPhase::staged;
    if (value == L"renamed") return CrashPhase::renamed;
    if (value == L"synced") return CrashPhase::synced;
#else
    if (value == "staged") return CrashPhase::staged;
    if (value == "renamed") return CrashPhase::renamed;
    if (value == "synced") return CrashPhase::synced;
#endif
    throw std::invalid_argument("unknown crash-recovery phase");
}

} // namespace

#if defined(_WIN32)
int wmain(int argc, wchar_t** argv) {
    try {
        if (argc == 4 && std::wstring_view(argv[1]) == L"--child")
            return ChildTransaction(
                std::filesystem::path(argv[2]), ParsePhase(argv[3]));
        if (argc != 1) return 2;
        TestProcessTerminationRecovery(std::filesystem::absolute(argv[0]));
        return 0;
    } catch (const std::exception& exception) {
        (void)::OutputDebugStringA(exception.what());
        return 1;
    }
}
#else
int main(int argc, char** argv) {
    try {
        if (argc == 4 && std::string_view(argv[1]) == "--child")
            return ChildTransaction(
                std::filesystem::path(argv[2]), ParsePhase(argv[3]));
        if (argc != 1) return 2;
        TestProcessTerminationRecovery(std::filesystem::absolute(argv[0]));
        return 0;
    } catch (const std::exception& exception) {
        std::fprintf(stderr, "infra_crash_recovery_tests: FAIL: %s\n",
                     exception.what());
        return 1;
    }
}
#endif
