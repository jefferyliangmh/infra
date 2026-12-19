#include "infra/cache/sharded_lru_cache.hpp"
#include "infra/codec/crc32c.hpp"
#include "infra/compression/registry.hpp"
#include "infra/concurrency/thread_pool.hpp"
#include "infra/containers/skip_list.hpp"
#include "infra/core/byte_view.hpp"
#include "infra/encoding/byte_codec.hpp"
#include "infra/execution/rate_limiter.hpp"
#include "infra/filter/bloom_filter.hpp"
#include "infra/hash/xxh64.hpp"
#include "infra/io/native_file_system.hpp"
#include "infra/observability/logger.hpp"
#include "infra/observability/metrics.hpp"
#include "infra/observability/tracing.hpp"
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace infra;
using namespace infra::observability;
using ByteView = infra::ByteView;

ByteView Bytes(std::string_view value) {
    return {reinterpret_cast<const std::byte*>(value.data()), value.size()};
}
ByteView Bytes(const std::vector<std::byte>& value) {
    return {value.data(), value.size()};
}

class RleCodec final : public compression::Codec {
public:
    std::string_view Id() const noexcept override { return "p6-rle"; }
    compression::CodecResult Compress(std::span<const std::byte> input) const override {
        compression::Bytes output;
        output.reserve(input.size());
        for (std::size_t offset = 0; offset < input.size();) {
            std::size_t run = 1;
            while (offset + run < input.size() && input[offset + run] == input[offset] && run < 255) ++run;
            output.push_back(static_cast<std::byte>(run));
            output.push_back(input[offset]);
            offset += run;
        }
        return output;
    }
    compression::CodecResult Decompress(std::span<const std::byte> input,
        std::optional<std::size_t> expected_size, std::size_t max_output_size) const override {
        if (input.size() % 2 != 0) return std::unexpected(compression::Error{
            compression::ErrorCode::codec_failure, "truncated RLE pair"});
        compression::Bytes output;
        for (std::size_t offset = 0; offset < input.size(); offset += 2) {
            const auto run = std::to_integer<std::size_t>(input[offset]);
            if (run == 0 || output.size() > max_output_size || run > max_output_size - output.size())
                return std::unexpected(compression::Error{
                    compression::ErrorCode::output_limit_exceeded, "RLE output exceeds configured limit"});
            output.insert(output.end(), run, input[offset + 1]);
        }
        if (expected_size && output.size() != *expected_size)
            return std::unexpected(compression::Error{
                compression::ErrorCode::size_mismatch, "RLE size mismatch"});
        return output;
    }
};

class CountingTraceSink final : public ITraceSink {
public:
    Status OnSpanEnd(const SpanRecord&) override {
        count_.fetch_add(1, std::memory_order_relaxed);
        return {};
    }
    std::uint64_t Count() const noexcept { return count_.load(std::memory_order_relaxed); }
private:
    std::atomic<std::uint64_t> count_{0};
};

TraceContext MakeContext(std::uint64_t number) {
    TraceContext context;
    context.trace_id.bytes[0] = 0x61;
    context.trace_id.bytes[15] = 0x2a;
    for (std::size_t i = 0; i < sizeof(number); ++i)
        context.span_id.bytes[7 - i] = static_cast<std::uint8_t>((number >> (i * 8)) & 0xffu);
    context.trace_flags = 1;
    return context;
}

Result<std::vector<std::byte>> ReadWholeFile(io::IReadableFile& file, std::size_t maximum) {
    if (file.Size() > maximum) return Fail(Errc::out_of_range, "file exceeds integration limit");
    std::vector<std::byte> result(static_cast<std::size_t>(file.Size()));
    std::size_t offset = 0;
    while (offset < result.size()) {
        auto read = file.ReadAt(offset, std::span<std::byte>(result).subspan(offset));
        if (!read) return std::unexpected<Error>{read.error()};
        if (*read == 0) return Fail(Errc::io_error, "unexpected EOF");
        offset += *read;
    }
    return result;
}

Result<std::vector<std::byte>> DecodeEnvelope(const compression::Registry& registry, ByteView envelope) {
    encoding::ByteReader reader(envelope);
    std::span<const std::byte> codec_bytes, compressed;
    std::uint64_t expected_size = 0;
    std::uint32_t expected_crc = 0;
    if (!reader.ReadLengthPrefixedBytes(64, &codec_bytes) ||
        !reader.ReadU64LE(&expected_size) || !reader.ReadU32LE(&expected_crc) ||
        !reader.ReadLengthPrefixedBytes(1024 * 1024, &compressed) ||
        !reader.Empty() || expected_size > 1024 * 1024)
        return Fail(Errc::io_error, "invalid or oversized storage envelope");
    const std::string codec_id(reinterpret_cast<const char*>(codec_bytes.data()), codec_bytes.size());
    auto decoded = registry.Decompress(codec_id, compressed,
        static_cast<std::size_t>(expected_size), 1024 * 1024);
    if (!decoded) return Fail(Errc::io_error, "decompression failed: " + decoded.error().message);
    if (decoded->size() != expected_size || codec::CRC32C::Compute(*decoded) != expected_crc)
        return Fail(Errc::io_error, "storage checksum mismatch");
    return std::move(*decoded);
}

void Require(bool condition, std::string_view message) {
    if (!condition) throw std::runtime_error(std::string(message));
}

void RunServiceIntegration() {
    namespace fs = std::filesystem;
    constexpr std::size_t kRecordCount = 32;
    const auto root = fs::temp_directory_path() / ("infra-p6-service-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(root);
    struct Cleanup {
        fs::path path;
        ~Cleanup() { std::error_code ignored; fs::remove_all(path, ignored); }
    } cleanup{root};

    io::NativeFileSystem file_system;
    auto lock_result = file_system.AcquireExclusive(root / "SERVICE.lock");
    Require(lock_result.has_value(), "exclusive service lock acquisition failed");
    auto service_lock = std::move(*lock_result);
    auto competing_lock = file_system.AcquireExclusive(root / "SERVICE.lock");
    Require(!competing_lock && competing_lock.error().code == Errc::busy,
        "second service lock owner was not rejected");

    std::atomic<std::uint64_t> log_records{0};
    auto log_sink = std::make_shared<CallbackLogSink>([&](LogLevel, std::string_view) {
        log_records.fetch_add(1, std::memory_order_relaxed);
    });
    Logger logger({log_sink});
    auto trace_sink = std::make_shared<CountingTraceSink>();
    Tracer tracer({trace_sink});
    Counter processed, failures;
    Gauge in_flight;
    Histogram operation_latency({1000, 10000, 100000, 1000000});
    execution::RateLimiter bandwidth_limiter(0);
    std::vector<std::vector<std::byte>> frames(kRecordCount);

    ThreadPoolOptions options;
    options.worker_count = 4;
    options.queue_capacity = kRecordCount;
    options.error_handler = [&](std::exception_ptr) { failures.Increment(); };
    ThreadPool pool(options);
    for (std::size_t i = 0; i < kRecordCount; ++i) {
        auto submitted = pool.TrySubmit([&, i] {
            in_flight.Add(1);
            struct Guard { Gauge& value; ~Guard() { value.Add(-1); } } guard{in_flight};
            auto span_result = tracer.StartSpan("storage.encode", MakeContext(i + 1));
            if (!span_result) throw std::runtime_error(span_result.error().ToString());
            auto span = std::move(*span_result);
            const auto key = "record/" + std::to_string(i);
            const std::string value(192 + (i % 5), static_cast<char>('A' + (i % 4)));
            auto acquired = bandwidth_limiter.Acquire(value.size());
            if (!acquired) throw std::runtime_error(acquired.error().ToString());

            encoding::ByteWriter payload;
            Require(payload.WriteLengthPrefixedBytes(Bytes(key)), "key encoding failed");
            Require(payload.WriteLengthPrefixedBytes(Bytes(value)), "value encoding failed");
            payload.WriteU64LE(hash::XXH64::Compute(payload.View(), 0x5046u));
            encoding::ByteWriter frame;
            frame.WriteU32LE(codec::CRC32C::Compute(payload.View()));
            Require(frame.WriteLengthPrefixedBytes(payload.View()), "frame encoding failed");
            frames[i] = std::move(frame).Release();
            processed.Increment();
            operation_latency.Observe(static_cast<std::uint64_t>(value.size()));
            auto logged = logger.Log(LogLevel::info, "record encoded");
            if (!logged) throw std::runtime_error(logged.error().ToString());
            auto ended = span.End();
            if (!ended) throw std::runtime_error(ended.error().ToString());
        });
        Require(submitted.has_value(), "bounded worker queue rejected an integration task");
    }
    Require(pool.Shutdown(ShutdownMode::drain).has_value(), "worker pool drain failed");
    Require(failures.Value() == 0 && processed.Value() == kRecordCount, "worker task accounting failed");
    Require(in_flight.Value() == 0, "in-flight gauge did not return to zero");
    Require(trace_sink->Count() == kRecordCount, "trace sink count mismatch");
    Require(log_records.load(std::memory_order_relaxed) == kRecordCount, "log sink count mismatch");

    encoding::ByteWriter plain_writer;
    plain_writer.WriteVarint32(static_cast<std::uint32_t>(frames.size()));
    for (const auto& frame : frames)
        Require(plain_writer.WriteLengthPrefixedBytes(frame), "record framing failed");
    const auto plain = std::move(plain_writer).Release();

    compression::Registry registry;
    Require(registry.Register(std::make_shared<RleCodec>()).has_value(), "codec registration failed");
    auto compressed = registry.Compress("p6-rle", plain);
    Require(compressed.has_value(), "compression failed");
    encoding::ByteWriter envelope_writer;
    Require(envelope_writer.WriteLengthPrefixedBytes(Bytes(compressed->codec_id)), "codec id encoding failed");
    envelope_writer.WriteU64LE(static_cast<std::uint64_t>(plain.size()));
    envelope_writer.WriteU32LE(codec::CRC32C::Compute(plain));
    Require(envelope_writer.WriteLengthPrefixedBytes(compressed->bytes), "compressed payload encoding failed");
    const auto envelope = std::move(envelope_writer).Release();

    const auto staging = root / "records.tmp";
    const auto published = root / "records.dat";
    auto writer_result = file_system.OpenWrite(staging, io::WriteMode::truncate);
    Require(writer_result.has_value(), "staging file open failed");
    auto writer = std::move(*writer_result);
    Require(writer->Append(Bytes(envelope)).has_value(), "staging write failed");
    Require(writer->Sync().has_value(), "staging file sync failed");
    writer.reset();
    Require(file_system.AtomicReplace(staging, published).has_value(), "atomic publication failed");
    auto directory_sync = file_system.SyncDirectory(root);
    Require(directory_sync.has_value(), "directory sync failed");

    auto exists = file_system.Exists(published);
    Require(exists && *exists, "published file missing");
    auto reader_result = file_system.OpenRead(published);
    Require(reader_result.has_value(), "published file open failed");
    auto reader = std::move(*reader_result);
    auto stored = ReadWholeFile(*reader, 1024 * 1024);
    Require(stored.has_value(), "published file read failed");
    auto decoded = DecodeEnvelope(registry, Bytes(*stored));
    Require(decoded.has_value() && *decoded == plain, "published envelope round-trip failed");

    auto corrupted = envelope;
    Require(corrupted.size() > 16, "test envelope unexpectedly short");
    corrupted[corrupted.size() / 2] ^= std::byte{0x01};
    Require(!DecodeEnvelope(registry, Bytes(corrupted)), "corrupted envelope was accepted");
    Require(!DecodeEnvelope(registry, ByteView{envelope.data(), envelope.size() - 1}),
        "truncated envelope was accepted");

    encoding::ByteReader records(*decoded);
    std::uint32_t count = 0;
    Require(records.ReadVarint32(&count) && count == kRecordCount, "record count invalid");
    filter::BloomFilterBuilder bloom_builder(12, 0x5046u);
    containers::SkipList<std::string, std::uint64_t> index;
    cache::ShardedLRUCache<std::string, std::uint64_t> cache(16 * 1024, 4);
    for (std::size_t i = 0; i < count; ++i) {
        std::span<const std::byte> frame;
        Require(records.ReadLengthPrefixedBytes(4096, &frame), "record frame malformed");
        encoding::ByteReader frame_reader(frame);
        std::uint32_t expected_crc = 0;
        std::span<const std::byte> payload;
        Require(frame_reader.ReadU32LE(&expected_crc) &&
            frame_reader.ReadLengthPrefixedBytes(4096, &payload) && frame_reader.Empty(),
            "record frame header invalid");
        Require(codec::CRC32C::Compute(payload) == expected_crc, "record checksum mismatch");
        encoding::ByteReader payload_reader(payload);
        std::span<const std::byte> key_bytes, value_bytes;
        std::uint64_t expected_hash = 0;
        Require(payload_reader.ReadLengthPrefixedBytes(128, &key_bytes) &&
            payload_reader.ReadLengthPrefixedBytes(512, &value_bytes) &&
            payload_reader.ReadU64LE(&expected_hash) && payload_reader.Empty(),
            "record payload malformed");
        encoding::ByteWriter hash_input;
        Require(hash_input.WriteLengthPrefixedBytes(key_bytes), "hash key encoding failed");
        Require(hash_input.WriteLengthPrefixedBytes(value_bytes), "hash value encoding failed");
        Require(hash::XXH64::Compute(hash_input.View(), 0x5046u) == expected_hash,
            "record hash mismatch");
        const std::string key(reinterpret_cast<const char*>(key_bytes.data()), key_bytes.size());
        bloom_builder.Add(key_bytes);
        Require(index.Insert(key, expected_hash), "duplicate key in ordered index");
        Require(cache.Insert(key, std::make_shared<const std::uint64_t>(expected_hash), 64),
            "cache insertion failed");
    }
    Require(records.Empty(), "trailing bytes after final record");
    auto bloom = std::move(bloom_builder).Finish();
    for (std::size_t i = 0; i < kRecordCount; ++i) {
        const auto key = "record/" + std::to_string(i);
        Require(bloom.MightContain(Bytes(key)), "Bloom filter false negative");
        const auto indexed = index.Find(key);
        const auto cached = cache.Lookup(key);
        Require(indexed && cached && *indexed == *cached, "index/cache lookup mismatch");
    }
    Require(!index.Find("record/missing") && index.Size() == kRecordCount,
        "ordered index negative lookup/size mismatch");

    std::stop_source cancelled;
    cancelled.request_stop();
    auto cancelled_acquire = bandwidth_limiter.Acquire(1, cancelled.get_token());
    Require(!cancelled_acquire && cancelled_acquire.error().code == Errc::cancelled,
        "pre-cancelled rate-limit request was not rejected");
    Require(logger.Flush().has_value(), "logger flush failed");
    Require(service_lock->Release().has_value(), "service lock release failed");

    const auto histogram = operation_latency.Snapshot();
    Require(histogram.count == kRecordCount, "latency histogram count mismatch");
    std::cout << "P6 service integration: records=" << processed.Value()
        << ", spans=" << trace_sink->Count()
        << ", logs=" << log_records.load(std::memory_order_relaxed)
        << ", bytes=" << envelope.size()
        << ", directory_sync="
        << (*directory_sync == io::DirectorySyncResult::synced ? "synced" : "not-supported")
        << '\n';
}
} // namespace

int main() {
    try { RunServiceIntegration(); return 0; }
    catch (const std::exception& exception) {
        std::cerr << "P6 service integration failed: " << exception.what() << '\n';
        return 1;
    }
}
