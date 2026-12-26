#include "infra/io/durable_publish.hpp"
#include "infra/io/native_file_system.hpp"
#include "test_support.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {
class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        static std::atomic<unsigned long long> sequence{0};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
            ("infra-publish-test-" + std::to_string(stamp) + "-" +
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

class MemoryWritableFile final : public infra::io::IWritableFile {
public:
    MemoryWritableFile(std::vector<std::string>* calls, std::string* bytes)
        : calls_(calls), bytes_(bytes) {}

    infra::Status WriteAt(std::uint64_t offset, infra::ByteView source) override {
        calls_->push_back("write");
        if (fail_write_) return infra::Fail(infra::Errc::io_error, "injected write failure");
        if (offset != 0) return infra::Fail(infra::Errc::out_of_range, "unexpected offset");
        bytes_->assign(reinterpret_cast<const char*>(source.data()), source.size());
        return {};
    }
    infra::Status Append(infra::ByteView) override {
        return infra::Fail(infra::Errc::not_supported, "append is not used");
    }
    infra::Status Flush() override {
        calls_->push_back("flush");
        if (fail_flush_) return infra::Fail(infra::Errc::io_error, "injected flush failure");
        return {};
    }
    infra::Status Sync() override {
        calls_->push_back("sync");
        if (fail_sync_) return infra::Fail(infra::Errc::io_error, "injected sync failure");
        return {};
    }
    std::uint64_t Size() const override { return bytes_->size(); }

    bool fail_write_{false};
    bool fail_flush_{false};
    bool fail_sync_{false};

private:
    std::vector<std::string>* calls_;
    std::string* bytes_;
};

class MemoryFileSystem final : public infra::io::IFileAccess,
                               public infra::io::IFileOperations,
                               public infra::io::IDirectoryAccess {
public:
    infra::Result<std::unique_ptr<infra::io::IReadableFile>> OpenRead(
        const std::filesystem::path&) override {
        return infra::Fail(infra::Errc::not_supported, "read is not used");
    }

    infra::Result<std::unique_ptr<infra::io::IWritableFile>> OpenWrite(
        const std::filesystem::path& path, infra::io::WriteMode mode) override {
        calls.push_back("open");
        if (mode != infra::io::WriteMode::truncate) {
            return infra::Fail(infra::Errc::invalid_argument, "expected truncate");
        }
        staged_path = path;
        staged_bytes.clear();
        auto writer = std::make_unique<MemoryWritableFile>(&calls, &staged_bytes);
        writer->fail_write_ = fail_write;
        writer->fail_flush_ = fail_flush;
        writer->fail_sync_ = fail_sync;
        ++open_count;
        return writer;
    }

    infra::Result<bool> Exists(const std::filesystem::path& path) const override {
        return files.find(path.generic_string()) != files.end();
    }
    infra::Result<std::uint64_t> FileSize(const std::filesystem::path&) const override {
        return infra::Fail(infra::Errc::not_supported, "unused");
    }
    infra::Status RemoveFile(const std::filesystem::path& path) override {
        calls.push_back("remove");
        removed.push_back(path);
        files.erase(path.generic_string());
        if (path == staged_path) staged_bytes.clear();
        return {};
    }
    infra::Status TruncateFile(const std::filesystem::path&, std::uint64_t) override {
        return infra::Fail(infra::Errc::not_supported, "unused");
    }
    infra::Status AtomicReplace(const std::filesystem::path& source,
                                const std::filesystem::path& destination) override {
        calls.push_back("replace");
        if (fail_replace) return infra::Fail(infra::Errc::io_error, "injected replace failure");
        if (source != staged_path) {
            return infra::Fail(infra::Errc::invalid_argument, "unexpected staging path");
        }
        files[destination.generic_string()] = staged_bytes;
        staged_bytes.clear();
        replaced = true;
        return {};
    }
    infra::Status CreateHardLink(const std::filesystem::path&,
                                 const std::filesystem::path&) override {
        return infra::Fail(infra::Errc::not_supported, "unused");
    }
    infra::Status CreateDirectoryIfMissing(const std::filesystem::path&) override {
        return {};
    }
    infra::Result<std::vector<std::filesystem::path>> ListChildren(
        const std::filesystem::path&) const override {
        return std::vector<std::filesystem::path>{};
    }
    infra::Result<infra::io::DirectorySyncResult> SyncDirectory(
        const std::filesystem::path& directory) override {
        calls.push_back("sync-dir:" + directory.generic_string());
        synced.push_back(directory);
        if (directory_error) {
            return infra::Fail(infra::Errc::io_error, "injected directory sync failure");
        }
        return directory_result;
    }

    std::map<std::string, std::string> files;
    std::vector<std::string> calls;
    std::vector<std::filesystem::path> removed;
    std::vector<std::filesystem::path> synced;
    std::filesystem::path staged_path;
    std::string staged_bytes;
    bool replaced{false};
    bool fail_write{false};
    bool fail_flush{false};
    bool fail_sync{false};
    bool fail_replace{false};
    bool directory_error{false};
    infra::io::DirectorySyncResult directory_result{infra::io::DirectorySyncResult::synced};
    int open_count{0};
};

void TestProtocolOrderAndReplacement() {
    MemoryFileSystem files;
    const auto published = infra::io::PublishFileAtomically(
        files, files, files,
        "/data/current.bin",
        infra::AsBytes("payload"),
        "/data/current.bin.staging");
    INFRA_CHECK(published);
    INFRA_CHECK(published->destination_directory == infra::io::DirectorySyncResult::synced);
    INFRA_CHECK(!published->staging_directory.has_value());
    INFRA_CHECK(files.files["/data/current.bin"] == "payload");
    INFRA_CHECK(files.calls == std::vector<std::string>({
        "open", "write", "flush", "sync", "replace", "sync-dir:/data"}));

    const auto replaced = infra::io::PublishFileAtomically(
        files, files, files,
        "/data/current.bin",
        infra::AsBytes("next"),
        "/data/current.bin.staging");
    INFRA_CHECK(replaced);
    INFRA_CHECK(files.files["/data/current.bin"] == "next");
}

void TestDistinctParentsSyncBothDirectories() {
    MemoryFileSystem files;
    const auto published = infra::io::PublishFileAtomically(
        files, files, files,
        "/dest/current.bin",
        infra::AsBytes("x"),
        "/stage/current.bin.tmp");
    INFRA_CHECK(published);
    INFRA_CHECK(published->staging_directory.has_value());
    INFRA_CHECK(*published->staging_directory == infra::io::DirectorySyncResult::synced);
    INFRA_CHECK(files.synced.size() == 2);
    INFRA_CHECK(files.synced[0] == "/dest");
    INFRA_CHECK(files.synced[1] == "/stage");
}

void TestRejectedInputsDoNotOpen() {
    MemoryFileSystem files;
    files.files["/data/current.bin"] = "old";
    const auto same = infra::io::PublishFileAtomically(
        files, files, files, "/data/current.bin", infra::AsBytes("new"), "/data/current.bin");
    INFRA_CHECK(!same && same.error().code == infra::Errc::invalid_argument);
    const auto empty = infra::io::PublishFileAtomically(
        files, files, files, {}, infra::AsBytes("new"), "/data/stage");
    INFRA_CHECK(!empty && empty.error().code == infra::Errc::invalid_argument);
    const auto relative = infra::io::PublishFileAtomically(
        files, files, files, "current.bin", infra::AsBytes("new"), "stage.bin");
    INFRA_CHECK(!relative && relative.error().code == infra::Errc::invalid_argument);
    INFRA_CHECK(files.open_count == 0);
    INFRA_CHECK(files.files["/data/current.bin"] == "old");
}

void TestFailureBeforeReplaceLeavesDestinationUntouched() {
    MemoryFileSystem files;
    files.files["/data/current.bin"] = "old";
    files.fail_sync = true;
    const auto failed = infra::io::PublishFileAtomically(
        files, files, files,
        "/data/current.bin",
        infra::AsBytes("new"),
        "/data/current.bin.staging");
    INFRA_CHECK(!failed && failed.error().code == infra::Errc::io_error);
    INFRA_CHECK(!files.replaced);
    INFRA_CHECK(files.files["/data/current.bin"] == "old");
    INFRA_CHECK(!files.removed.empty());

    MemoryFileSystem replace_failure;
    replace_failure.files["/data/current.bin"] = "old";
    replace_failure.fail_replace = true;
    const auto replaced = infra::io::PublishFileAtomically(
        replace_failure, replace_failure, replace_failure,
        "/data/current.bin",
        infra::AsBytes("new"),
        "/data/current.bin.staging");
    INFRA_CHECK(!replaced && replaced.error().code == infra::Errc::io_error);
    INFRA_CHECK(replace_failure.files["/data/current.bin"] == "old");
    INFRA_CHECK(replace_failure.staged_bytes == "new");
}

void TestDirectoryDurabilityPolicies() {
    MemoryFileSystem best_effort;
    best_effort.directory_result = infra::io::DirectorySyncResult::not_supported;
    const auto accepted = infra::io::PublishFileAtomically(
        best_effort, best_effort, best_effort,
        "/data/current.bin",
        infra::AsBytes("visible"),
        "/data/current.bin.staging",
        infra::io::DirectoryDurability::best_effort);
    INFRA_CHECK(accepted);
    INFRA_CHECK(accepted->destination_directory == infra::io::DirectorySyncResult::not_supported);
    INFRA_CHECK(best_effort.files["/data/current.bin"] == "visible");

    MemoryFileSystem required;
    required.directory_result = infra::io::DirectorySyncResult::not_supported;
    const auto rejected = infra::io::PublishFileAtomically(
        required, required, required,
        "/data/current.bin",
        infra::AsBytes("visible"),
        "/data/current.bin.staging",
        infra::io::DirectoryDurability::required);
    INFRA_CHECK(!rejected && rejected.error().code == infra::Errc::not_supported);
    INFRA_CHECK(required.files["/data/current.bin"] == "visible");

    MemoryFileSystem directory_io;
    directory_io.directory_error = true;
    const auto errored = infra::io::PublishFileAtomically(
        directory_io, directory_io, directory_io,
        "/data/current.bin",
        infra::AsBytes("visible"),
        "/data/current.bin.staging");
    INFRA_CHECK(!errored && errored.error().code == infra::Errc::io_error);
    INFRA_CHECK(errored.error().message.find("already committed") != std::string::npos);
    INFRA_CHECK(directory_io.files["/data/current.bin"] == "visible");
}

void TestNativePublishAndReopen() {
    TemporaryDirectory directory;
    infra::io::NativeFileSystem files;
    const auto destination = directory.Path() / "current.bin";
    const auto staging = directory.Path() / "current.bin.staging";
    const auto first = infra::io::PublishFileAtomically(
        files, files, files, destination, infra::AsBytes("alpha"), staging,
        infra::io::DirectoryDurability::required);
    INFRA_CHECK(first);
    INFRA_CHECK(first->destination_directory == infra::io::DirectorySyncResult::synced);
    INFRA_CHECK(!std::filesystem::exists(staging));

    auto reader = files.OpenRead(destination);
    INFRA_CHECK(reader);
    std::vector<std::byte> buffer(16);
    const auto read = (*reader)->ReadAt(0, buffer);
    INFRA_CHECK(read && *read == 5);
    INFRA_CHECK(std::string(reinterpret_cast<const char*>(buffer.data()), *read) == "alpha");

    const auto second = infra::io::PublishFileAtomically(
        files, files, files, destination, infra::ByteView{}, staging);
    INFRA_CHECK(second);
    auto reread = files.OpenRead(destination);
    INFRA_CHECK(reread && (*reread)->Size() == 0);
}
} // namespace

int main() {
    try {
        TestProtocolOrderAndReplacement();
        TestDistinctParentsSyncBothDirectories();
        TestRejectedInputsDoNotOpen();
        TestFailureBeforeReplaceLeavesDestinationUntouched();
        TestDirectoryDurabilityPolicies();
        TestNativePublishAndReopen();
        std::cout << "infra_durable_publish_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_durable_publish_tests: FAIL: " << exception.what() << '\n';
        return 1;
    }
}
