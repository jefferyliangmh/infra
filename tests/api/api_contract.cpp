#include <infra/cache/sharded_lru_cache.hpp>
#include <infra/codec/crc32c.hpp>
#include <infra/compression/registry.hpp>
#include <infra/concurrency/thread_pool.hpp>
#include <infra/concurrency/callback_pool.hpp>
#include <infra/concurrency/mpsc_queue.hpp>
#include <infra/concurrency/epoch_domain.hpp>
#include <infra/concurrency/snapshot_store.hpp>
#include <infra/io/async_io_service.hpp>
#include <infra/io/native_async_io_service.hpp>
#include <infra/containers/skip_list.hpp>
#include <infra/core/buffer.hpp>
#include <infra/core/byte_view.hpp>
#include <infra/core/error.hpp>
#include <infra/encoding/byte_codec.hpp>
#include <infra/encoding/prefix_block.hpp>
#include <infra/execution/rate_limiter.hpp>
#include <infra/filter/bloom_filter.hpp>
#include <infra/hash/xxh64.hpp>
#include <infra/io/directory_access.hpp>
#include <infra/io/file.hpp>
#include <infra/io/file_access.hpp>
#include <infra/io/file_lock.hpp>
#include <infra/io/file_operations.hpp>
#include <infra/io/native_file_system.hpp>
#include <infra/memory/arena.hpp>
#include <infra/observability/logger.hpp>
#include <infra/observability/metrics.hpp>
#include <infra/observability/trace_context.hpp>
#include <infra/observability/tracing.hpp>
#include <infra/time/timer_service.hpp>
#include <infra/time/timing_wheel.hpp>

#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

static_assert(std::same_as<infra::Result<int>, std::expected<int, infra::Error>>);
static_assert(std::same_as<infra::Status, std::expected<void, infra::Error>>);
static_assert(std::same_as<decltype(infra::Fail(infra::Errc::invalid_argument)), std::unexpected<infra::Error>>);
static_assert(std::is_aggregate_v<infra::Error>);
static_assert(std::same_as<infra::ByteView, std::span<const std::byte>>);
static_assert(std::same_as<infra::MutableByteView, std::span<std::byte>>);
static_assert(std::same_as<decltype(std::declval<const infra::Buffer&>().View()), infra::ByteView>);

using ApiMpscQueue = infra::concurrency::BoundedMpscQueue<std::uint64_t>;
using ApiSnapshotStore = infra::concurrency::SnapshotStore<std::uint64_t>;
using ApiAsyncIoService = infra::io::AsyncIoService;
using ApiAsyncReadRequest = infra::io::AsyncIoRequest<infra::Buffer>;
using ApiEpochDomain = infra::concurrency::EpochDomain;
using ApiEpochParticipant = infra::concurrency::EpochParticipant;
using ApiEpochGuard = infra::concurrency::EpochGuard;
using ApiNativeAsyncIoService = infra::io::NativeAsyncIoService;
using ApiNativeAsyncIoRequest = infra::io::NativeAsyncIoRequest<infra::Buffer>;
using ApiNativeAsyncFile = infra::io::NativeAsyncFile;
#if defined(__linux__)
using ApiNativeAsyncSocket = infra::io::NativeAsyncSocket;
using ApiNativeAsyncReadStream = infra::io::NativeAsyncReadStream;
#endif
static_assert(!std::copy_constructible<ApiMpscQueue> && !std::move_constructible<ApiMpscQueue>);
static_assert(std::same_as<decltype(std::declval<ApiMpscQueue&>().TryPop()),
                           std::optional<std::uint64_t>>);
static_assert(std::same_as<decltype(std::declval<ApiMpscQueue&>().TryPush(std::uint64_t{})),
                           infra::Status>);
static_assert(!std::copy_constructible<ApiSnapshotStore> && !std::move_constructible<ApiSnapshotStore>);
static_assert(std::same_as<decltype(std::declval<const ApiSnapshotStore&>().Read()),
                           infra::concurrency::Snapshot<std::uint64_t>>);
static_assert(std::same_as<decltype(std::declval<ApiSnapshotStore&>().Publish(std::uint64_t{})),
                           infra::Result<std::uint64_t>>);
static_assert(!std::copy_constructible<ApiAsyncIoService> && !std::move_constructible<ApiAsyncIoService>);
static_assert(!std::copy_constructible<ApiAsyncReadRequest> && std::move_constructible<ApiAsyncReadRequest>);
static_assert(std::same_as<decltype(&ApiAsyncIoService::Shutdown),
                           infra::Status (ApiAsyncIoService::*)()>);

static_assert(!std::copy_constructible<ApiEpochDomain> && !std::move_constructible<ApiEpochDomain>);
static_assert(!std::copy_constructible<ApiEpochParticipant> && std::move_constructible<ApiEpochParticipant>);
static_assert(!std::copy_constructible<ApiEpochGuard> && std::move_constructible<ApiEpochGuard>);
static_assert(std::same_as<decltype(std::declval<ApiEpochDomain&>().RegisterParticipant()),
                           infra::Result<ApiEpochParticipant>>);
static_assert(!std::copy_constructible<ApiNativeAsyncIoService> &&
              !std::move_constructible<ApiNativeAsyncIoService>);
static_assert(!std::copy_constructible<ApiNativeAsyncIoRequest> &&
              std::move_constructible<ApiNativeAsyncIoRequest>);
static_assert(!std::copy_constructible<ApiNativeAsyncFile> &&
              !std::move_constructible<ApiNativeAsyncFile>);
static_assert(std::same_as<
    decltype(std::declval<ApiNativeAsyncIoRequest&>().Cancel()), void>);
static_assert(std::same_as<
    decltype(std::declval<ApiNativeAsyncIoRequest&>().Get()),
    infra::Result<infra::Buffer>>);
static_assert(std::same_as<
    decltype(std::declval<ApiNativeAsyncIoService&>().Shutdown()),
    infra::Status>);
static_assert(std::same_as<
    decltype(std::declval<const ApiNativeAsyncIoService&>().InFlight()),
    std::size_t>);
static_assert(std::same_as<decltype(&ApiNativeAsyncFile::Size),
                           std::uint64_t (ApiNativeAsyncFile::*)() const noexcept>);
static_assert(std::same_as<
    decltype(std::declval<ApiNativeAsyncIoService&>().Capacity()),
    std::size_t>);
#if defined(__linux__)
static_assert(!std::copy_constructible<ApiNativeAsyncSocket>);
static_assert(!std::move_constructible<ApiNativeAsyncSocket>);
static_assert(!std::copy_constructible<ApiNativeAsyncReadStream>);
static_assert(std::move_constructible<ApiNativeAsyncReadStream>);
static_assert(std::same_as<
    decltype(std::declval<ApiNativeAsyncReadStream&>().Next()),
    infra::Result<std::optional<infra::Buffer>>>);
static_assert(std::same_as<
    decltype(std::declval<ApiNativeAsyncReadStream&>().Cancel()), void>);
static_assert(std::same_as<
    decltype(std::declval<ApiNativeAsyncIoService&>().AdoptSocket(
        std::uintptr_t{})),
    infra::Result<std::shared_ptr<ApiNativeAsyncSocket>>>);
static_assert(std::same_as<
    decltype(std::declval<ApiNativeAsyncIoService&>().ReceiveMultishot(
        std::declval<const std::shared_ptr<ApiNativeAsyncSocket>&>(),
        std::size_t{}, std::size_t{})),
    infra::Result<ApiNativeAsyncReadStream>>);
static_assert(std::same_as<
    decltype(std::declval<ApiNativeAsyncIoService&>().SendZeroCopy(
        std::declval<const std::shared_ptr<ApiNativeAsyncSocket>&>(),
        std::declval<infra::Buffer>())),
    infra::Result<infra::io::NativeAsyncIoRequest<std::size_t>>>);
#endif

static_assert(std::same_as<
    decltype(std::declval<ApiAsyncIoService&>().ReadAt(
        std::declval<std::shared_ptr<const infra::io::IReadableFile>>(),
        std::uint64_t{}, std::size_t{})),
    infra::Result<ApiAsyncReadRequest>>);
static_assert(std::same_as<
    decltype(std::declval<ApiAsyncIoService&>().WriteAt(
        std::declval<std::shared_ptr<infra::io::IWritableFile>>(),
        std::uint64_t{}, std::declval<infra::Buffer>())),
    infra::Result<infra::io::AsyncIoRequest<void>>>);
static_assert(std::same_as<
    decltype(std::declval<ApiAsyncIoService&>().Append(
        std::declval<std::shared_ptr<infra::io::IWritableFile>>(),
        std::declval<infra::Buffer>())),
    infra::Result<infra::io::AsyncIoRequest<void>>>);
static_assert(std::same_as<
    decltype(std::declval<ApiAsyncIoService&>().Sync(
        std::declval<std::shared_ptr<infra::io::IWritableFile>>())),
    infra::Result<infra::io::AsyncIoRequest<void>>>);

static_assert(!std::copy_constructible<infra::ThreadPool>);
static_assert(!std::move_constructible<infra::ThreadPool>);
static_assert(std::same_as<decltype(&infra::ThreadPool::TrySubmit), infra::Status (infra::ThreadPool::*)(infra::ThreadPool::Task)>);
static_assert(std::same_as<decltype(&infra::ThreadPool::Shutdown), infra::Status (infra::ThreadPool::*)(infra::ShutdownMode)>);
static_assert(std::same_as<decltype(&infra::ThreadPool::Completed), std::size_t (infra::ThreadPool::*)() const noexcept>);

using ApiCallbackPool = infra::concurrency::CallbackPool;
static_assert(!std::copy_constructible<ApiCallbackPool> && !std::move_constructible<ApiCallbackPool>);
static_assert(std::same_as<
    decltype(std::declval<ApiCallbackPool&>().Submit(
        std::shared_ptr<void>{}, std::uint64_t{},
        std::declval<ApiCallbackPool::Callback&>())),
    infra::Status>);
static_assert(std::same_as<
    decltype(std::declval<ApiCallbackPool&>().Poll(std::declval<ApiCallbackPool::TimePoint>())),
    void>);
static_assert(std::same_as<
    decltype(std::declval<ApiCallbackPool&>().NextWake(std::declval<ApiCallbackPool::TimePoint>())),
    std::optional<ApiCallbackPool::TimePoint>>);
static_assert(std::same_as<decltype(&ApiCallbackPool::Shutdown), void (ApiCallbackPool::*)()>);
static_assert(std::same_as<decltype(&ApiCallbackPool::InCallback), bool (ApiCallbackPool::*)() const noexcept>);
static_assert(std::same_as<decltype(&ApiCallbackPool::FailureCount), std::uint64_t (ApiCallbackPool::*)() const noexcept>);

static_assert(std::same_as<typename infra::execution::BasicTokenBucket<>::TimePoint, std::chrono::steady_clock::time_point>);
static_assert(std::same_as<decltype(&infra::execution::RateLimiter::Acquire), infra::Status (infra::execution::RateLimiter::*)(std::uint64_t, std::stop_token)>);
static_assert(std::same_as<decltype(&infra::execution::RateLimiter::Rate), std::uint64_t (infra::execution::RateLimiter::*)() const>);

using ApiCache = infra::cache::ShardedLRUCache<std::string, int>;
using ApiSkipList = infra::containers::SkipList<int, std::string>;
static_assert(!std::copy_constructible<ApiCache> && !std::move_constructible<ApiCache>);
static_assert(!std::copy_constructible<ApiSkipList> && !std::move_constructible<ApiSkipList>);
static_assert(std::same_as<decltype(std::declval<ApiCache&>().Lookup(std::declval<const std::string&>())), std::shared_ptr<const int>>);
static_assert(std::same_as<decltype(std::declval<const ApiSkipList&>().Snapshot()), std::vector<std::pair<int, std::string>>>);

static_assert(std::same_as<decltype(&infra::filter::BloomFilter::MightContain), bool (infra::filter::BloomFilter::*)(infra::ByteView) const noexcept>);
static_assert(std::same_as<decltype(&infra::filter::BloomFilterBuilder::Finish), infra::filter::BloomFilter (infra::filter::BloomFilterBuilder::*)() &&>);
static_assert(std::same_as<decltype(&infra::codec::CRC32C::Compute), infra::codec::CRC32C::Value (*)(infra::ByteView) noexcept>);
static_assert(std::same_as<decltype(&infra::hash::XXH64::Compute), infra::hash::XXH64::Value (*)(infra::ByteView, infra::hash::XXH64::Value) noexcept>);

static_assert(std::same_as<decltype(&infra::encoding::ByteReader::ReadVarint32), bool (infra::encoding::ByteReader::*)(std::uint32_t*) noexcept>);
static_assert(std::same_as<decltype(&infra::encoding::PrefixBlockReader::IsValid), bool (infra::encoding::PrefixBlockReader::*)() const noexcept>);

static_assert(std::is_abstract_v<infra::compression::Codec>);
static_assert(std::has_virtual_destructor_v<infra::compression::Codec>);
static_assert(std::same_as<infra::compression::CodecResult, std::expected<infra::compression::Bytes, infra::compression::Error>>);
static_assert(std::is_abstract_v<infra::io::IReadableFile>);
static_assert(std::is_abstract_v<infra::io::IWritableFile>);
static_assert(std::has_virtual_destructor_v<infra::io::IReadableFile>);
static_assert(std::has_virtual_destructor_v<infra::io::IWritableFile>);
static_assert(std::same_as<decltype(&infra::io::IReadableFile::Size), std::uint64_t (infra::io::IReadableFile::*)() const noexcept>);
static_assert(std::same_as<decltype(&infra::io::IWritableFile::Size), std::uint64_t (infra::io::IWritableFile::*)() const>);
static_assert(std::is_abstract_v<infra::io::IFileAccess>);
static_assert(std::is_abstract_v<infra::io::IFileOperations>);
static_assert(std::is_abstract_v<infra::io::IDirectoryAccess>);
static_assert(std::is_abstract_v<infra::io::IFileLockProvider>);
static_assert(!std::copy_constructible<infra::io::NativeFileSystem>);

static_assert(std::same_as<decltype(std::declval<infra::Arena&>().Allocate(1)), infra::Result<infra::MutableByteView>>);
static_assert(std::same_as<decltype(&infra::observability::Counter::Value), std::uint64_t (infra::observability::Counter::*)() const noexcept>);
static_assert(std::same_as<decltype(&infra::observability::Gauge::Value), std::int64_t (infra::observability::Gauge::*)() const noexcept>);
static_assert(!std::copy_constructible<infra::observability::Histogram>);
static_assert(std::is_abstract_v<infra::observability::ILogSink>);
static_assert(std::has_virtual_destructor_v<infra::observability::ILogSink>);
static_assert(!std::copy_constructible<infra::observability::Logger>);

static_assert(std::is_trivially_copyable_v<infra::observability::TraceId>);
static_assert(std::is_trivially_copyable_v<infra::observability::SpanId>);
static_assert(std::is_trivially_copyable_v<infra::observability::TraceContext>);
static_assert(std::same_as<infra::observability::TraceParent, std::array<char, 55>>);
static_assert(noexcept(std::declval<const infra::observability::TraceContext&>().IsValid()));

using ApiTimingWheel = infra::time::TimingWheel<>;
using ApiTimingWheelTimer = decltype(std::declval<ApiTimingWheel&>().CreateTimer());
static_assert(!std::copy_constructible<ApiTimingWheel> && !std::move_constructible<ApiTimingWheel>);
static_assert(!std::copy_constructible<ApiTimingWheelTimer> && std::move_constructible<ApiTimingWheelTimer>);
static_assert(std::same_as<
    decltype(std::declval<ApiTimingWheelTimer&>().ArmAfter(
        std::chrono::milliseconds(1), ApiTimingWheel::Callback{})),
    infra::Status>);
static_assert(std::same_as<
    decltype(std::declval<ApiTimingWheel&>().AdvanceTo(std::declval<ApiTimingWheel::TimePoint>())),
    void>);
static_assert(std::same_as<
    decltype(std::declval<const ApiTimingWheel&>().NextDeadline()),
    std::optional<ApiTimingWheel::TimePoint>>);

using ApiTimerService = infra::time::TimerService;
using ApiServiceTimer = decltype(std::declval<ApiTimerService&>().CreateTimer());
static_assert(!std::copy_constructible<ApiTimerService> && !std::move_constructible<ApiTimerService>);
static_assert(!std::copy_constructible<ApiServiceTimer> && std::move_constructible<ApiServiceTimer>);
static_assert(std::same_as<decltype(&ApiTimerService::Shutdown), infra::Status (ApiTimerService::*)()>);
static_assert(std::same_as<decltype(&ApiTimerService::OnDriverThread), bool (ApiTimerService::*)() const noexcept>);
static_assert(std::same_as<decltype(&ApiTimerService::FailureCount), std::uint64_t (ApiTimerService::*)() const noexcept>);
static_assert(noexcept(std::declval<const infra::observability::TraceContext&>().IsSampled()));
static_assert(std::is_abstract_v<infra::observability::ITraceSink>);
static_assert(std::has_virtual_destructor_v<infra::observability::ITraceSink>);
static_assert(!std::copy_constructible<infra::observability::ScopedSpan>);
static_assert(std::move_constructible<infra::observability::ScopedSpan>);
static_assert(std::same_as<
    decltype(std::declval<const infra::observability::Tracer&>().StartSpan(
        std::declval<std::string_view>(), std::declval<infra::observability::TraceContext>())),
    infra::Result<infra::observability::ScopedSpan>>);
