#include "infra/io/async_io_service.hpp"
#include "infra/io/native_file_system.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <filesystem>
#include <string>
#include <initializer_list>
#include <latch>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <chrono>
#include <vector>

namespace {
class MemoryFile final : public infra::io::IReadableFile,
                         public infra::io::IWritableFile {
public:
    infra::Result<std::size_t> ReadAt(
        std::uint64_t offset, infra::MutableByteView destination) const override {
        std::lock_guard lock(mutex_);
        if (offset >= bytes_.size()) return std::size_t{0};
        const auto start = static_cast<std::size_t>(offset);
        const auto count = std::min(destination.size(), bytes_.size() - start);
        std::copy_n(bytes_.begin() + static_cast<std::ptrdiff_t>(start),
                    count, destination.begin());
        return count;
    }

    infra::Status WriteAt(std::uint64_t offset, infra::ByteView source) override {
        std::lock_guard lock(mutex_);
        if (offset > std::numeric_limits<std::size_t>::max())
            return infra::Fail(infra::Errc::out_of_range, "offset too large");
        const auto start = static_cast<std::size_t>(offset);
        if (source.size() > std::numeric_limits<std::size_t>::max() - start)
            return infra::Fail(infra::Errc::out_of_range, "write range overflow");
        try {
            const auto end = start + source.size();
            if (end > bytes_.size()) bytes_.resize(end);
            std::copy(source.begin(), source.end(),
                      bytes_.begin() + static_cast<std::ptrdiff_t>(start));
            return {};
        } catch (const std::bad_alloc&) {
            return infra::Fail(infra::Errc::out_of_memory, "memory file allocation failed");
        }
    }

    infra::Status Append(infra::ByteView source) override {
        std::lock_guard lock(mutex_);
        try {
            bytes_.insert(bytes_.end(), source.begin(), source.end());
            return {};
        } catch (const std::bad_alloc&) {
            return infra::Fail(infra::Errc::out_of_memory, "memory file append failed");
        }
    }

    infra::Status Flush() override {
        flushes_.fetch_add(1, std::memory_order_relaxed);
        return {};
    }

    infra::Status Sync() override {
        syncs_.fetch_add(1, std::memory_order_relaxed);
        return {};
    }

    std::uint64_t Size() const noexcept override {
        std::lock_guard lock(mutex_);
        return bytes_.size();
    }

    [[nodiscard]] std::size_t Flushes() const noexcept {
        return flushes_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::size_t Syncs() const noexcept {
        return syncs_.load(std::memory_order_relaxed);
    }

private:
    mutable std::mutex mutex_;
    std::vector<std::byte> bytes_;
    std::atomic<std::size_t> flushes_{0};
    std::atomic<std::size_t> syncs_{0};
};

class FailingReadableFile final : public infra::io::IReadableFile {
public:
    infra::Result<std::size_t> ReadAt(
        std::uint64_t, infra::MutableByteView) const override {
        return infra::Fail(infra::Errc::io_error, "injected read failure");
    }
    std::uint64_t Size() const noexcept override { return 0; }
};

class BlockingReadableFile final : public infra::io::IReadableFile {
public:
    BlockingReadableFile(std::latch& started, std::latch& release)
        : started_(started), release_(release) {}

    infra::Result<std::size_t> ReadAt(
        std::uint64_t, infra::MutableByteView destination) const override {
        started_.count_down();
        release_.wait();
        if (destination.empty()) return std::size_t{0};
        destination[0] = std::byte{42};
        return std::size_t{1};
    }
    std::uint64_t Size() const noexcept override { return 1; }

private:
    std::latch& started_;
    std::latch& release_;
};

infra::Buffer MakeBuffer(std::initializer_list<unsigned> values) {
    infra::Buffer buffer(values.size());
    std::size_t index = 0;
    for (const auto value : values)
        buffer.MutableView()[index++] = static_cast<std::byte>(value);
    return buffer;
}

void TestOwnedReadWriteAppendFlushAndSync() {
    infra::io::AsyncIoService service({2, 16});
    auto file = std::make_shared<MemoryFile>();

    auto write = service.WriteAt(file, 3, MakeBuffer({1, 2, 3}));
    INFRA_CHECK(write);
    auto write_result = write->Get();
    INFRA_CHECK(write_result);

    auto append = service.Append(file, MakeBuffer({4, 5}));
    INFRA_CHECK(append);
    INFRA_CHECK(append->Get());

    auto read = service.ReadAt(file, 0, 5);
    INFRA_CHECK(read);
    auto read_result = read->Get();
    INFRA_CHECK(read_result);
    INFRA_CHECK(read_result->Size() == 5);
    const auto bytes = read_result->View();
    INFRA_CHECK(bytes[0] == std::byte{0});
    INFRA_CHECK(bytes[1] == std::byte{0});
    INFRA_CHECK(bytes[2] == std::byte{0});
    INFRA_CHECK(bytes[3] == std::byte{1});
    INFRA_CHECK(bytes[4] == std::byte{2});

    auto appended = service.ReadAt(file, 6, 4);
    INFRA_CHECK(appended);
    auto appended_result = appended->Get();
    INFRA_CHECK(appended_result && appended_result->Size() == 2);
    INFRA_CHECK(appended_result->View()[0] == std::byte{4});
    INFRA_CHECK(appended_result->View()[1] == std::byte{5});

    auto flush = service.Flush(file);
    auto sync = service.Sync(file);
    INFRA_CHECK(flush && sync);
    INFRA_CHECK(flush->Get());
    INFRA_CHECK(sync->Get());
    INFRA_CHECK(file->Flushes() == 1);
    INFRA_CHECK(file->Syncs() == 1);
    INFRA_CHECK(service.Shutdown());
    INFRA_CHECK(service.Completed() == 6);
}

void TestErrorsAreReturnedToRequest() {
    infra::io::AsyncIoService service({1, 4});
    auto file = std::make_shared<FailingReadableFile>();
    auto read = service.ReadAt(file, 0, 32);
    INFRA_CHECK(read);
    auto result = read->Get();
    INFRA_CHECK(!result);
    INFRA_CHECK(result.error().code == infra::Errc::io_error);
    INFRA_CHECK(result.error().message == "injected read failure");
    INFRA_CHECK(service.Shutdown());
}

void TestCancellationQueueFullAndDrainShutdown() {
    std::latch started{1};
    std::latch release{1};
    auto file = std::make_shared<BlockingReadableFile>(started, release);
    infra::io::AsyncIoService service({1, 1});

    auto first = service.ReadAt(file, 0, 1);
    INFRA_CHECK(first);
    started.wait();
    first->Cancel(); // Once the operation has started, cancellation is advisory only.

    auto second = service.ReadAt(file, 0, 1);
    INFRA_CHECK(second);
    auto full = service.ReadAt(file, 0, 1);
    INFRA_CHECK(!full && full.error().code == infra::Errc::queue_full);
    second->Cancel();

    release.count_down();
    auto first_result = first->Get();
    INFRA_CHECK(first_result && first_result->Size() == 1);
    INFRA_CHECK(first_result->View()[0] == std::byte{42});

    auto second_result = second->Get();
    INFRA_CHECK(!second_result);
    INFRA_CHECK(second_result.error().code == infra::Errc::cancelled);

    INFRA_CHECK(service.Shutdown());
    auto after_shutdown = service.ReadAt(file, 0, 1);
    INFRA_CHECK(!after_shutdown);
    INFRA_CHECK(after_shutdown.error().code == infra::Errc::closed);
}

void TestRequestKeepsFileHandleAlive() {
    infra::io::AsyncIoService service({1, 2});
    std::latch started{1};
    std::latch release{1};
    auto file = std::make_shared<BlockingReadableFile>(started, release);
    std::weak_ptr<BlockingReadableFile> weak_file = file;

    auto request = service.ReadAt(file, 0, 1);
    INFRA_CHECK(request);
    started.wait();
    file.reset();
    INFRA_CHECK(!weak_file.expired());

    release.count_down();
    auto result = request->Get();
    INFRA_CHECK(result && result->View()[0] == std::byte{42});

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(2);
    while (!weak_file.expired() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    INFRA_CHECK(weak_file.expired());
    INFRA_CHECK(service.Shutdown());
}


void TestNativeFileSystemIntegration() {
    infra::io::NativeFileSystem file_system;
    const auto path = std::filesystem::temp_directory_path() /
        ("infra-async-io-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
         ".bin");

    auto opened_writer = file_system.OpenWrite(path, infra::io::WriteMode::truncate);
    INFRA_CHECK(opened_writer);
    std::shared_ptr<infra::io::IWritableFile> writer(std::move(*opened_writer));

    infra::io::AsyncIoService service({2, 8});
    auto write = service.WriteAt(writer, 0, MakeBuffer({10, 11, 12}));
    INFRA_CHECK(write);
    INFRA_CHECK(write->Get());

    auto append = service.Append(writer, MakeBuffer({13, 14}));
    INFRA_CHECK(append);
    INFRA_CHECK(append->Get());

    auto flush = service.Flush(writer);
    INFRA_CHECK(flush);
    INFRA_CHECK(flush->Get());
    auto sync = service.Sync(writer);
    INFRA_CHECK(sync);
    INFRA_CHECK(sync->Get());

    std::weak_ptr<infra::io::IWritableFile> weak_writer = writer;
    writer.reset();
    const auto writer_deadline = std::chrono::steady_clock::now() +
                                 std::chrono::seconds(2);
    while (!weak_writer.expired() &&
           std::chrono::steady_clock::now() < writer_deadline)
        std::this_thread::yield();
    INFRA_CHECK(weak_writer.expired());

    auto opened_reader = file_system.OpenRead(path);
    INFRA_CHECK(opened_reader);
    std::shared_ptr<const infra::io::IReadableFile> reader(
        std::move(*opened_reader));
    std::weak_ptr<const infra::io::IReadableFile> weak_reader = reader;
    auto read = service.ReadAt(reader, 0, 8);
    INFRA_CHECK(read);
    auto result = read->Get();
    INFRA_CHECK(result && result->Size() == 5);
    const auto bytes = result->View();
    INFRA_CHECK(bytes[0] == std::byte{10});
    INFRA_CHECK(bytes[1] == std::byte{11});
    INFRA_CHECK(bytes[2] == std::byte{12});
    INFRA_CHECK(bytes[3] == std::byte{13});
    INFRA_CHECK(bytes[4] == std::byte{14});

    reader.reset();
    const auto reader_deadline = std::chrono::steady_clock::now() +
                                 std::chrono::seconds(2);
    while (!weak_reader.expired() &&
           std::chrono::steady_clock::now() < reader_deadline)
        std::this_thread::yield();
    INFRA_CHECK(weak_reader.expired());

    INFRA_CHECK(service.Shutdown());
    INFRA_CHECK(file_system.RemoveFile(path));
}

void TestNullHandlesRejected() {
    infra::io::AsyncIoService service({1, 2});
    std::shared_ptr<const infra::io::IReadableFile> reader;
    std::shared_ptr<infra::io::IWritableFile> writer;
    auto read = service.ReadAt(reader, 0, 1);
    auto write = service.WriteAt(writer, 0, {});
    INFRA_CHECK(!read && read.error().code == infra::Errc::invalid_argument);
    INFRA_CHECK(!write && write.error().code == infra::Errc::invalid_argument);
    INFRA_CHECK(service.Shutdown());
}
} // namespace

int main() {
    try {
        TestOwnedReadWriteAppendFlushAndSync();
        TestErrorsAreReturnedToRequest();
        TestCancellationQueueFullAndDrainShutdown();
        TestRequestKeepsFileHandleAlive();
        TestNativeFileSystemIntegration();
        TestNullHandlesRejected();
        std::cout << "infra_async_io_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_async_io_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
