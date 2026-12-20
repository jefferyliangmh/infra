#include "infra/io/native_file_system.hpp"
#include "infra/core/byte_view.hpp"
#include "test_support.hpp"
#include "open_failure_injection.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <csignal>
#include <sys/resource.h>
#endif

namespace {
class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        static std::atomic<unsigned long long> sequence{0};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
            ("infra-io-test-" + std::to_string(stamp) + "-" +
             std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)));
        std::error_code error;
        if (!std::filesystem::create_directory(path_, error) || error) {
            throw std::runtime_error("could not create temporary test directory: " + error.message());
        }
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    const std::filesystem::path& Path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

std::string ReadAll(infra::io::IReadableFile& file) {
    std::array<std::byte, 4096> buffer{};
    const auto count = file.ReadAt(0, buffer);
    INFRA_CHECK(count.has_value());
    return std::string(
        reinterpret_cast<const char*>(buffer.data()), *count);
}

class FaultInjectingWritableFile final : public infra::io::IWritableFile {
public:
    enum class Failure { none, write_at, append, flush, sync };

    explicit FaultInjectingWritableFile(std::unique_ptr<infra::io::IWritableFile> target)
        : target_(std::move(target)) {}

    void SetFailure(Failure failure) noexcept { failure_ = failure; }

    infra::Status WriteAt(std::uint64_t offset, infra::ByteView source) override {
        if (failure_ == Failure::write_at)
            return infra::Fail(infra::Errc::io_error, "injected WriteAt failure");
        return target_->WriteAt(offset, source);
    }
    infra::Status Append(infra::ByteView source) override {
        if (failure_ == Failure::append)
            return infra::Fail(infra::Errc::io_error, "injected Append failure");
        return target_->Append(source);
    }
    infra::Status Flush() override {
        if (failure_ == Failure::flush)
            return infra::Fail(infra::Errc::io_error, "injected Flush failure");
        return target_->Flush();
    }
    infra::Status Sync() override {
        if (failure_ == Failure::sync)
            return infra::Fail(infra::Errc::io_error, "injected Sync failure");
        return target_->Sync();
    }
    std::uint64_t Size() const override { return target_->Size(); }

private:
    std::unique_ptr<infra::io::IWritableFile> target_;
    Failure failure_{Failure::none};
};

void TestFileHandlesAndRandomAccess() {
    TemporaryDirectory temporary;
    infra::io::NativeFileSystem file_system;
    const auto root = temporary.Path();
    const auto nested = root / "data";
    INFRA_CHECK(file_system.CreateDirectoryIfMissing(nested));
    INFRA_CHECK(file_system.CreateDirectoryIfMissing(nested));

    const auto path = nested / "records.bin";
    auto opened = file_system.OpenWrite(path, infra::io::WriteMode::truncate);
    INFRA_CHECK(opened.has_value());
    auto writer = std::move(*opened);
    std::array<std::byte, 1> out_of_range_byte{std::byte{0x01}};
    const auto invalid_offset = writer->WriteAt(
        (std::numeric_limits<std::uint64_t>::max)(), out_of_range_byte);
    INFRA_CHECK(!invalid_offset);
    INFRA_CHECK(invalid_offset.error().code == infra::Errc::out_of_range);

    INFRA_CHECK(writer->Append(infra::AsBytes("abcdef")));
    INFRA_CHECK(writer->WriteAt(2, infra::AsBytes("XY")));
    INFRA_CHECK(writer->Size() == 6);
    INFRA_CHECK(writer->Flush());
    INFRA_CHECK(writer->Sync());

    auto reader_result = file_system.OpenRead(path);
    INFRA_CHECK(reader_result.has_value());
    auto reader = std::move(*reader_result);
    INFRA_CHECK(reader->Size() == 6);
    INFRA_CHECK(ReadAll(*reader) == "abXYef");

    std::array<std::byte, 1> invalid_read_buffer{};
    const auto invalid_read = reader->ReadAt(
        (std::numeric_limits<std::uint64_t>::max)(), invalid_read_buffer);
    INFRA_CHECK(!invalid_read &&
                invalid_read.error().code == infra::Errc::out_of_range);
    const auto empty_read = reader->ReadAt(
        (std::numeric_limits<std::uint64_t>::max)(), infra::MutableByteView{});
    INFRA_CHECK(empty_read && *empty_read == 0);

    std::array<std::byte, 8> eof_buffer{};
    auto eof_count = reader->ReadAt(6, eof_buffer);
    INFRA_CHECK(eof_count && *eof_count == 0);

    // Independent positional reads on the same handle can overlap safely.
    std::atomic<int> read_successes{0};
    std::thread first([&] {
        std::array<std::byte, 3> buffer{};
        auto result = reader->ReadAt(0, buffer);
        if (result && *result == 3 &&
            std::string(reinterpret_cast<const char*>(buffer.data()), 3) == "abX") {
            read_successes.fetch_add(1, std::memory_order_relaxed);
        }
    });
    std::thread second([&] {
        std::array<std::byte, 3> buffer{};
        auto result = reader->ReadAt(3, buffer);
        if (result && *result == 3 &&
            std::string(reinterpret_cast<const char*>(buffer.data()), 3) == "Yef") {
            read_successes.fetch_add(1, std::memory_order_relaxed);
        }
    });
    first.join();
    second.join();
    INFRA_CHECK(read_successes.load(std::memory_order_relaxed) == 2);

    auto append_result = file_system.OpenWrite(path, infra::io::WriteMode::append);
    INFRA_CHECK(append_result.has_value());
    auto appender = std::move(*append_result);
    INFRA_CHECK(appender->Append(infra::AsBytes("!")));
    INFRA_CHECK(appender->Sync());
    INFRA_CHECK(appender->Size() == 7);

    // Reader length is a snapshot from OpenRead, even after another handle appends.
    INFRA_CHECK(reader->Size() == 6);
    INFRA_CHECK(ReadAll(*reader) == "abXYef");
}

void TestPathOperationsAndDirectoryDurability() {
    TemporaryDirectory temporary;
    infra::io::NativeFileSystem file_system;
    const auto root = temporary.Path();
    const auto source_dir = root / "source";
    INFRA_CHECK(file_system.CreateDirectoryIfMissing(source_dir));

    const auto source = source_dir / "source.bin";
    const auto destination = source_dir / "published.bin";

    // AtomicReplace must replace an existing target, not merely rename to a free name.
    auto old_target_result = file_system.OpenWrite(destination, infra::io::WriteMode::truncate);
    INFRA_CHECK(old_target_result);
    auto old_target = std::move(*old_target_result);
    INFRA_CHECK(old_target->Append(infra::AsBytes("old target")));
    INFRA_CHECK(old_target->Sync());
    old_target.reset();

    auto writer_result = file_system.OpenWrite(source, infra::io::WriteMode::truncate);
    INFRA_CHECK(writer_result);
    auto writer = std::move(*writer_result);
    INFRA_CHECK(writer->Append(infra::AsBytes("payload")));
    INFRA_CHECK(writer->Sync());

    auto exists = file_system.Exists(source);
    INFRA_CHECK(exists && *exists);
    auto missing = file_system.Exists(source_dir / "missing.bin");
    INFRA_CHECK(missing && !*missing);
    auto size = file_system.FileSize(source);
    INFRA_CHECK(size && *size == 7);

    INFRA_CHECK(file_system.AtomicReplace(source, destination));
    auto replaced_reader = file_system.OpenRead(destination);
    INFRA_CHECK(replaced_reader);
    INFRA_CHECK(ReadAll(**replaced_reader) == "payload");
    auto source_exists = file_system.Exists(source);
    auto destination_exists = file_system.Exists(destination);
    INFRA_CHECK(source_exists && !*source_exists);
    INFRA_CHECK(destination_exists && *destination_exists);

    auto directory_sync = file_system.SyncDirectory(source_dir);
    INFRA_CHECK(directory_sync.has_value());
    INFRA_CHECK(*directory_sync == infra::io::DirectorySyncResult::synced ||
                *directory_sync == infra::io::DirectorySyncResult::not_supported);

    const auto link_path = source_dir / "published.link";
    const auto link_status = file_system.CreateHardLink(destination, link_path);
    INFRA_CHECK(link_status);
    auto link_exists = file_system.Exists(link_path);
    INFRA_CHECK(link_exists && *link_exists);
    auto link_size = file_system.FileSize(link_path);
    INFRA_CHECK(link_size && *link_size == 7);
    auto link_reader = file_system.OpenRead(link_path);
    INFRA_CHECK(link_reader);
    INFRA_CHECK(ReadAll(**link_reader) == "payload");

    INFRA_CHECK(file_system.TruncateFile(destination, 3));
    auto linked_size_after_truncate = file_system.FileSize(link_path);
    INFRA_CHECK(linked_size_after_truncate && *linked_size_after_truncate == 3);
    auto truncated_size = file_system.FileSize(destination);
    INFRA_CHECK(truncated_size && *truncated_size == 3);

    auto children = file_system.ListChildren(source_dir);
    INFRA_CHECK(children.has_value());
    INFRA_CHECK(std::is_sorted(children->begin(), children->end()));
    bool found_destination = false;
    bool found_link = false;
    for (const auto& child : *children) {
        if (child == destination.filename()) found_destination = true;
        if (child == link_path.filename()) found_link = true;
    }
    INFRA_CHECK(found_destination && found_link);

    INFRA_CHECK(file_system.RemoveFile(destination));
    auto deleted = file_system.Exists(destination);
    INFRA_CHECK(deleted && !*deleted);
}

void TestMissingFilesAndErrorPropagation() {
    TemporaryDirectory temporary;
    infra::io::NativeFileSystem file_system;
    const auto missing = temporary.Path() / "not-present.bin";

    auto reader = file_system.OpenRead(missing);
    INFRA_CHECK(!reader);
    INFRA_CHECK(reader.error().code == infra::Errc::not_found);

    auto remove = file_system.RemoveFile(missing);
    INFRA_CHECK(!remove);
    INFRA_CHECK(remove.error().code == infra::Errc::not_found);

    const auto path = temporary.Path() / "sync-fault.bin";
    auto writer_result = file_system.OpenWrite(path, infra::io::WriteMode::truncate);
    INFRA_CHECK(writer_result);
    FaultInjectingWritableFile faulty(std::move(*writer_result));
    const auto payload = infra::AsBytes("fault");
    faulty.SetFailure(FaultInjectingWritableFile::Failure::write_at);
    const auto write = faulty.WriteAt(0, payload);
    INFRA_CHECK(!write && write.error().code == infra::Errc::io_error);
    INFRA_CHECK(write.error().message == "injected WriteAt failure");
    faulty.SetFailure(FaultInjectingWritableFile::Failure::append);
    const auto append = faulty.Append(payload);
    INFRA_CHECK(!append && append.error().message == "injected Append failure");
    faulty.SetFailure(FaultInjectingWritableFile::Failure::flush);
    const auto flush = faulty.Flush();
    INFRA_CHECK(!flush && flush.error().message == "injected Flush failure");
    faulty.SetFailure(FaultInjectingWritableFile::Failure::sync);
    const auto sync = faulty.Sync();
    INFRA_CHECK(!sync && sync.error().code == infra::Errc::io_error);
    INFRA_CHECK(sync.error().message == "injected Sync failure");
    faulty.SetFailure(FaultInjectingWritableFile::Failure::none);
    INFRA_CHECK(faulty.Append(payload));
    INFRA_CHECK(faulty.Size() == payload.size());
}

 
void TestConcurrentAppendPerHandle() {
    TemporaryDirectory temporary;
    infra::io::NativeFileSystem file_system;
    const auto path = temporary.Path() / "concurrent-append.bin";

    auto writer_result = file_system.OpenWrite(path, infra::io::WriteMode::truncate);
    INFRA_CHECK(writer_result);
    auto writer = std::move(*writer_result);

    constexpr int producer_count = 4;
    constexpr int appends_per_producer = 128;
    std::atomic<int> failed_appends{0};
    std::vector<std::thread> producers;
    for (int producer = 0; producer < producer_count; ++producer) {
        producers.emplace_back([&] {
            for (int index = 0; index < appends_per_producer; ++index) {
                if (!writer->Append(infra::AsBytes("x"))) {
                    failed_appends.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& producer : producers) producer.join();

    INFRA_CHECK(failed_appends.load(std::memory_order_relaxed) == 0);
    INFRA_CHECK(writer->Size() == producer_count * appends_per_producer);
    INFRA_CHECK(writer->Sync());

    auto reader_result = file_system.OpenRead(path);
    INFRA_CHECK(reader_result);
    auto reader = std::move(*reader_result);
    INFRA_CHECK(reader->Size() == producer_count * appends_per_producer);
    const auto data = ReadAll(*reader);
    INFRA_CHECK(data.size() == producer_count * appends_per_producer);
    INFRA_CHECK(std::all_of(data.begin(), data.end(), [](char value) { return value == 'x'; }));
}

#if defined(_WIN32)
void TestWindowsCharacterDeviceIsRejected() {
    infra::io::NativeFileSystem file_system;
    const std::filesystem::path null_device{L"\\\\.\\NUL"};

    const auto reader = file_system.OpenRead(null_device);
    INFRA_CHECK(!reader &&
                reader.error().code == infra::Errc::invalid_argument);
    const auto writer = file_system.OpenWrite(
        null_device, infra::io::WriteMode::truncate);
    INFRA_CHECK(!writer &&
                writer.error().code == infra::Errc::invalid_argument);
    const auto truncate = file_system.TruncateFile(null_device, 0);
    INFRA_CHECK(!truncate &&
                truncate.error().code == infra::Errc::invalid_argument);
}
#endif

void TestOpenWriteAllocationFailuresAreNonDestructive() {
    TemporaryDirectory temporary;
    infra::io::NativeFileSystem fs;
    const auto existing=temporary.Path()/"existing-preserve.bin";
    const auto missing=temporary.Path()/"must-not-be-created.bin";
    auto seed_result=fs.OpenWrite(existing,infra::io::WriteMode::truncate);
    INFRA_CHECK(seed_result);
    auto seed=std::move(*seed_result);
    INFRA_CHECK(seed->Append(infra::AsBytes("preserve-existing-data")));
    INFRA_CHECK(seed->Sync());
    seed.reset();

    infra::io::detail::FailNextOpenAllocationForTesting(
        infra::io::detail::OpenAllocationPoint::writable_file_wrapper);
    const auto failed=fs.OpenWrite(existing,infra::io::WriteMode::truncate);
    INFRA_CHECK(!failed&&failed.error().code==infra::Errc::out_of_memory);
    auto reader=fs.OpenRead(existing);
    INFRA_CHECK(reader);
    INFRA_CHECK(ReadAll(**reader)=="preserve-existing-data");
    reader->reset();

    infra::io::detail::FailNextOpenAllocationForTesting(
        infra::io::detail::OpenAllocationPoint::writable_file_wrapper);
    const auto failed_create=fs.OpenWrite(missing,infra::io::WriteMode::append);
    INFRA_CHECK(!failed_create&&failed_create.error().code==infra::Errc::out_of_memory);
    const auto exists=fs.Exists(missing);
    INFRA_CHECK(exists&&!*exists);
}

void TestInvalidWriteModeIsRejectedWithoutMutation() {
    TemporaryDirectory temporary;
    infra::io::NativeFileSystem file_system;
    const auto path = temporary.Path() / "mode-validation.bin";
    auto writer_result = file_system.OpenWrite(path, infra::io::WriteMode::truncate);
    INFRA_CHECK(writer_result);
    auto writer = std::move(*writer_result);
    INFRA_CHECK(writer->Append(infra::AsBytes("preserve")));
    INFRA_CHECK(writer->Sync());
    writer.reset();
    const auto invalid = file_system.OpenWrite(path, static_cast<infra::io::WriteMode>(99));
    INFRA_CHECK(!invalid);
    INFRA_CHECK(invalid.error().code == infra::Errc::invalid_argument);
    auto reader = file_system.OpenRead(path);
    INFRA_CHECK(reader);
    INFRA_CHECK(ReadAll(**reader) == "preserve");
}

#if defined(__linux__)
class FileSizeLimitGuard final {
public:
    FileSizeLimitGuard() {
        if (::getrlimit(RLIMIT_FSIZE, &original_limit_) != 0)
            throw std::runtime_error("getrlimit(RLIMIT_FSIZE) failed");

        struct sigaction ignored {};
        ignored.sa_handler = SIG_IGN;
        ::sigemptyset(&ignored.sa_mask);
        if (::sigaction(SIGXFSZ, &ignored, &original_action_) != 0)
            throw std::runtime_error("sigaction(SIGXFSZ) failed");
        signal_changed_ = true;

        rlimit restricted = original_limit_;
        restricted.rlim_cur = 0;
        if (::setrlimit(RLIMIT_FSIZE, &restricted) != 0) {
            (void)::sigaction(SIGXFSZ, &original_action_, nullptr);
            signal_changed_ = false;
            throw std::runtime_error("setrlimit(RLIMIT_FSIZE) failed");
        }
        limit_changed_ = true;
    }

    ~FileSizeLimitGuard() noexcept {
        if (limit_changed_) (void)::setrlimit(RLIMIT_FSIZE, &original_limit_);
        if (signal_changed_) (void)::sigaction(SIGXFSZ, &original_action_, nullptr);
    }

    FileSizeLimitGuard(const FileSizeLimitGuard&) = delete;
    FileSizeLimitGuard& operator=(const FileSizeLimitGuard&) = delete;

private:
    rlimit original_limit_{};
    struct sigaction original_action_{};
    bool signal_changed_{false};
    bool limit_changed_{false};
};

void TestFailedInitialWriteDoesNotAdvanceLogicalSize() {
    TemporaryDirectory temporary;
    infra::io::NativeFileSystem file_system;
    const auto path = temporary.Path() / "zero-byte-write-failure.bin";
    auto opened = file_system.OpenWrite(path, infra::io::WriteMode::truncate);
    INFRA_CHECK(opened);
    auto writer = std::move(*opened);
    INFRA_CHECK(writer->Size() == 0);

    const std::array<std::byte, 1> payload{std::byte{0x5a}};
    {
        // Linux rejects every positive-length write under RLIMIT_FSIZE=0 with EFBIG.
        // Ignore SIGXFSZ so the test process survives and can inspect the failed write result.
        FileSizeLimitGuard limit;
        const auto failed = writer->WriteAt(4096, payload);
        INFRA_CHECK(!failed && failed.error().code == infra::Errc::io_error);
        INFRA_CHECK(failed.error().system_error.value() == EFBIG);
        INFRA_CHECK(writer->Size() == 0);
    }

    const auto actual_size = file_system.FileSize(path);
    INFRA_CHECK(actual_size && *actual_size == 0);
}

void TestFifoOpenDoesNotBlockAndIsRejected() {
    TemporaryDirectory temporary;
    infra::io::NativeFileSystem file_system;
    const auto fifo = temporary.Path() / "input.fifo";
    INFRA_CHECK(::mkfifo(fifo.c_str(), 0600) == 0);
    const auto result = file_system.OpenRead(fifo);
    INFRA_CHECK(!result);
    INFRA_CHECK(result.error().code == infra::Errc::invalid_argument);

    const auto write_result = file_system.OpenWrite(fifo, infra::io::WriteMode::truncate);
    INFRA_CHECK(!write_result);
    INFRA_CHECK(write_result.error().code == infra::Errc::invalid_argument);

    // 没有 reader 时 O_WRONLY|O_NONBLOCK 必须立即失败，不能像普通阻塞 open 一样等待对端。
    const auto truncate_without_reader = file_system.TruncateFile(fifo, 0);
    INFRA_CHECK(!truncate_without_reader);

    // 保持一个非阻塞 reader 打开，使 write-only open 成功抵达 fstat 类型检查路径。
    const int fifo_reader = ::open(
        fifo.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    INFRA_CHECK(fifo_reader >= 0);
    const auto truncate_fifo = file_system.TruncateFile(fifo, 0);
    INFRA_CHECK(!truncate_fifo &&
                truncate_fifo.error().code == infra::Errc::invalid_argument);
    (void)::close(fifo_reader);
}
#endif

void TestFileLockAllocationFailureDoesNotCreateLockFile() {
    TemporaryDirectory temporary;
    infra::io::NativeFileSystem fs;
    const auto lock_path = temporary.Path() / "LOCK-oom";

    infra::io::detail::FailNextOpenAllocationForTesting(
        infra::io::detail::OpenAllocationPoint::file_lock_wrapper);
    const auto failed = fs.AcquireExclusive(lock_path);
    INFRA_CHECK(!failed && failed.error().code == infra::Errc::out_of_memory);
    const auto exists = fs.Exists(lock_path);
    INFRA_CHECK(exists && !*exists);
}

void TestInterprocessLockContract() {
    TemporaryDirectory temporary;
    infra::io::NativeFileSystem file_system;
    const auto lock_path = temporary.Path() / "LOCK";

    auto first_result = file_system.AcquireExclusive(lock_path);
    INFRA_CHECK(first_result);
    auto first = std::move(*first_result);

    auto second = file_system.AcquireExclusive(lock_path);
    INFRA_CHECK(!second);
    INFRA_CHECK(second.error().code == infra::Errc::busy);

    INFRA_CHECK(first->Release());
    INFRA_CHECK(first->Release()); // Release is idempotent.
    auto third = file_system.AcquireExclusive(lock_path);
    INFRA_CHECK(third);
    INFRA_CHECK((*third)->Release());
    INFRA_CHECK((*third)->Release());
}
} // namespace

int main() {
    try {
        TestFileHandlesAndRandomAccess();
        TestPathOperationsAndDirectoryDurability();
        TestMissingFilesAndErrorPropagation();
        TestInvalidWriteModeIsRejectedWithoutMutation();
        TestOpenWriteAllocationFailuresAreNonDestructive();
#if defined(_WIN32)
        TestWindowsCharacterDeviceIsRejected();
#endif
#if defined(__linux__)
        TestFailedInitialWriteDoesNotAdvanceLogicalSize();
        TestFifoOpenDoesNotBlockAndIsRejected();
#endif
        TestConcurrentAppendPerHandle();
        TestFileLockAllocationFailureDoesNotCreateLockFile();
        TestInterprocessLockContract();
        std::cout << "infra_io_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_io_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
