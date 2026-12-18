#include <infra/concurrency/thread_pool.hpp>
#include <infra/core/buffer.hpp>
#include <infra/io/native_file_system.hpp>
#include <infra/memory/arena.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <utility>

int main() {
    infra::Buffer buffer(8);
    infra::Arena arena;
    auto allocation = arena.Allocate(32, 16);
    if (!allocation) return 1;

    std::atomic<int> value{0};
    infra::ThreadPoolOptions options;
    options.worker_count = 1;
    options.queue_capacity = 8;
    infra::ThreadPool pool(options);
    if (!pool.Submit([&value] { value.store(23, std::memory_order_relaxed); })) return 2;
    if (!pool.Shutdown()) return 3;
    if (value.load(std::memory_order_relaxed) != 23) return 4;

    infra::io::NativeFileSystem file_system;
    const auto path = std::filesystem::temp_directory_path() /
        ("infra-installed-consumer-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin");
    auto writer_result = file_system.OpenWrite(path, infra::io::WriteMode::truncate);
    if (!writer_result) return 5;
    auto writer = std::move(*writer_result);
    if (!writer->Append(infra::AsBytes("consumer"))) return 6;
    if (!writer->Sync()) return 7;
    auto reader_result = file_system.OpenRead(path);
    if (!reader_result || (*reader_result)->Size() != 8) return 8;
    writer.reset();
    reader_result->reset();
    if (!file_system.RemoveFile(path)) return 9;

    std::cout << "infra installed consumer: OK\n";
    return 0;
}
