#include <infra/concurrency/thread_pool.hpp>
#include <infra/cache/sharded_lru_cache.hpp>
#include <infra/codec/byte_codec.hpp>
#include <infra/codec/crc32c.hpp>
#include <infra/codec/xxh64.hpp>
#include <infra/execution/rate_limiter.hpp>
#include <infra/core/buffer.hpp>
#include <infra/io/native_file_system.hpp>
#include <infra/memory/arena.hpp>
#include <infra/observability/logger.hpp>
#include <infra/observability/metrics.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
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

    const auto checksum = infra::codec::CRC32C::Compute(infra::AsBytes("123456789"));
    if (checksum != 0xE3069283u) return 15;
    if (infra::codec::XXH64::Compute({}) != 0xEF46DB3751D8E999ULL) return 16;

    std::array<std::byte, 8> codec_buffer{};
    infra::codec::ByteWriter codec_writer{infra::MutableByteView{codec_buffer}};
    if (!codec_writer.WriteVarint32(300u)) return 17;
    infra::codec::ByteReader codec_reader{codec_writer.Written()};
    const auto decoded_varint = codec_reader.ReadVarint32();
    if (!decoded_varint || *decoded_varint != 300u || !codec_reader.AtEnd()) return 18;

    infra::cache::ShardedLRUCache<int, std::string> cache(1024, 0);
    auto cache_insert = cache.Insert(7, std::string("installed cache"), 128);
    if (!cache_insert || !cache_insert->Cached()) return 19;
    auto cache_hit = cache.Lookup(7);
    if (!cache_hit || **cache_hit != "installed cache") return 20;
    if (cache.TotalCharge() != 128) return 21;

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
