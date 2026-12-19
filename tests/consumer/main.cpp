#include <infra/concurrency/thread_pool.hpp>
#include <infra/concurrency/mpsc_queue.hpp>
#include <infra/concurrency/epoch_domain.hpp>
#include <infra/concurrency/snapshot_store.hpp>
#include <infra/io/async_io_service.hpp>
#include <infra/io/native_async_io_service.hpp>
#include <infra/codec/crc32c.hpp>
#include <infra/hash/xxh64.hpp>
#include <infra/filter/bloom_filter.hpp>
#include <infra/cache/sharded_lru_cache.hpp>
#include <infra/execution/rate_limiter.hpp>
#include <infra/core/buffer.hpp>
#include <infra/io/native_file_system.hpp>
#include <infra/memory/arena.hpp>
#include <infra/observability/logger.hpp>
#include <infra/observability/metrics.hpp>

#include <atomic>
#include <cstdint>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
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

    infra::concurrency::BoundedMpscQueue<std::uint64_t> mpsc(8);
    if (!mpsc.TryPush(std::uint64_t{23})) return 20;
    const auto item = mpsc.TryPop();
    if (!item || *item != 23) return 21;

    infra::concurrency::SnapshotStore<std::uint64_t> snapshots(23);
    if (!snapshots.Publish(24)) return 22;
    if (snapshots.Read().Value() != 24) return 23;

    infra::io::AsyncIoService async_io({1, 8});
    if (!async_io.Shutdown()) return 24;

    infra::concurrency::EpochDomain epochs;
    auto participant = epochs.RegisterParticipant();
    if (!participant) return 25;
    {
        auto guard = participant->Enter();
        if (!guard) return 26;
    }
    if (!epochs.Synchronize()) return 27;

    auto native_async = infra::io::NativeAsyncIoService::Create({16, 1});
    if (native_async) {
        if (!(*native_async)->Shutdown()) return 28;
    } else if (native_async.error().code != infra::Errc::not_supported) {
        return 29;
    }

    const auto checksum = infra::codec::CRC32C::Compute(infra::AsBytes("123456789"));
    if (checksum != 0xE3069283u) return 15;

    const auto hash = infra::hash::XXH64::Compute(infra::AsBytes("abc"));
    if (hash != 0x44BC2CF5AD770999ULL) return 16;

    infra::filter::BloomFilterBuilder bloom_builder(10, 7);
    bloom_builder.Add(infra::AsBytes("installed-consumer-key"));
    auto bloom = std::move(bloom_builder).Finish();
    if (!bloom.MightContain(infra::AsBytes("installed-consumer-key"))) return 17;

    infra::cache::ShardedLRUCache<std::string, std::string> cache(4096, 4);
    if (!cache.Insert("consumer-key", std::make_shared<const std::string>("consumer-value"), 64)) return 18;
    const auto cached = cache.Lookup("consumer-key");
    if (!cached || *cached != "consumer-value") return 19;

    infra::execution::RateLimiter unlimited_limiter(0);
    if (!unlimited_limiter.Acquire(128)) return 13;
    if (!unlimited_limiter.TryAcquire(64)) return 14;

    infra::observability::Counter request_counter;
    request_counter.Increment(23);
    infra::observability::Histogram latency({10, 100, 1000});
    latency.Observe(42);
    if (request_counter.Value() != 23 || latency.Snapshot().count != 1) return 10;

    std::atomic<int> log_calls{0};
    auto callback = std::make_shared<infra::observability::CallbackLogSink>(
        [&log_calls](infra::observability::LogLevel, std::string_view) {
            log_calls.fetch_add(1, std::memory_order_relaxed);
        });
    infra::observability::Logger logger({callback});
    if (!logger.Log(infra::observability::LogLevel::info, "consumer smoke")) return 11;
    if (log_calls.load(std::memory_order_relaxed) != 1) return 12;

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
