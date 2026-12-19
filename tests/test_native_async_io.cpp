#include "infra/io/native_async_io_service.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

infra::Buffer MakeBuffer(std::initializer_list<unsigned> values) {
    infra::Buffer buffer(values.size());
    std::size_t offset = 0;
    for (const auto value : values)
        buffer.MutableView()[offset++] = static_cast<std::byte>(value);
    return buffer;
}

void TestInvalidOptions() {
    auto too_small = infra::io::NativeAsyncIoService::Create({1, 1});
    INFRA_CHECK(!too_small &&
                too_small.error().code == infra::Errc::invalid_argument);
    auto no_workers = infra::io::NativeAsyncIoService::Create({4, 0});
    INFRA_CHECK(!no_workers &&
                no_workers.error().code == infra::Errc::invalid_argument);
}

bool TestNativeBackend(bool require_native) {
    auto created = infra::io::NativeAsyncIoService::Create({64, 2});
    if (!created) {
#if defined(__linux__)
        if (created.error().code == infra::Errc::not_supported && !require_native) {
            std::cout << "infra_native_async_io_tests: SKIP (io_uring unavailable: "
                      << created.error().ToString() << ")\n";
            return false;
        }
#endif
        throw std::runtime_error(
            "native async backend creation failed: " +
            created.error().ToString());
    }
    auto service = std::move(*created);

    const auto path = std::filesystem::temp_directory_path() /
        ("infra-native-async-" +
         std::to_string(
             std::chrono::steady_clock::now().time_since_epoch().count()) +
         ".bin");

    auto opened_writer = service->OpenWrite(path, infra::io::WriteMode::truncate);
    INFRA_CHECK(opened_writer);
    auto writer = std::move(*opened_writer);

    auto write = service->WriteAt(writer, 0, MakeBuffer({1, 2, 3, 4}));
    INFRA_CHECK(write);
    auto write_result = write->Get();
    INFRA_CHECK(write_result && *write_result == 4);
    INFRA_CHECK(writer->Size() == 4);

    auto append = service->Append(writer, MakeBuffer({5, 6}));
    INFRA_CHECK(append);
    auto append_result = append->Get();
    INFRA_CHECK(append_result && *append_result == 2);
    INFRA_CHECK(writer->Size() == 6);

    // Multiple append submissions reserve disjoint consecutive file ranges
    // without waiting for earlier requests to complete.
    auto append_a = service->Append(writer, MakeBuffer({7, 8}));
    auto append_b = service->Append(writer, MakeBuffer({9, 10}));
    auto append_c = service->Append(writer, MakeBuffer({11, 12}));
    INFRA_CHECK(append_a && append_b && append_c);
    auto append_a_result = append_a->Get();
    auto append_b_result = append_b->Get();
    auto append_c_result = append_c->Get();
    INFRA_CHECK(append_a_result && *append_a_result == 2);
    INFRA_CHECK(append_b_result && *append_b_result == 2);
    INFRA_CHECK(append_c_result && *append_c_result == 2);
    INFRA_CHECK(writer->Size() == 12);

    auto flush = service->Flush(writer);
    INFRA_CHECK(flush && flush->Get());
    auto sync = service->Sync(writer);
    INFRA_CHECK(sync && sync->Get());

    auto cancellable_sync = service->Sync(writer);
    INFRA_CHECK(cancellable_sync);
    cancellable_sync->Cancel();
    auto cancelled_or_synced = cancellable_sync->Get();
    if (!cancelled_or_synced)
        INFRA_CHECK(cancelled_or_synced.error().code == infra::Errc::cancelled);

    auto opened_reader = service->OpenRead(path);
    INFRA_CHECK(opened_reader);
    auto reader = std::move(*opened_reader);
    auto read = service->ReadAt(reader, 0, 64);
    INFRA_CHECK(read);
    auto read_result = read->Get();
    INFRA_CHECK(read_result && read_result->Size() == 12);
    const auto bytes = read_result->View();
    for (std::size_t index = 0; index < 12; ++index)
        INFRA_CHECK(bytes[index] == static_cast<std::byte>(index + 1));

    auto empty_read = service->ReadAt(reader, 12, 8);
    INFRA_CHECK(empty_read);
    auto empty_result = empty_read->Get();
    INFRA_CHECK(empty_result && empty_result->Empty());

    // Concurrent append reservations on one file handle must allocate disjoint,
    // monotonic tail ranges; completion order may differ from reservation order.
    constexpr std::size_t append_producers = 4;
    constexpr std::size_t appends_per_producer = 16;
    constexpr std::size_t append_record_size = 8;
    constexpr std::size_t concurrent_append_count =
        append_producers * appends_per_producer;
    std::vector<infra::io::NativeAsyncIoRequest<std::size_t>> concurrent_appends;
    concurrent_appends.reserve(concurrent_append_count);
    std::mutex concurrent_appends_mutex;
    std::atomic<bool> concurrent_append_failed{false};
    std::vector<std::thread> append_workers;
    append_workers.reserve(append_producers);

    for (std::size_t producer = 0; producer < append_producers; ++producer) {
        append_workers.emplace_back([&, producer] {
            for (std::size_t index = 0; index < appends_per_producer; ++index) {
                infra::Buffer record(append_record_size);
                const auto marker = static_cast<std::byte>(producer + 1);
                std::fill(record.MutableView().begin(),
                          record.MutableView().end(), marker);
                auto request = service->Append(writer, std::move(record));
                if (!request) {
                    concurrent_append_failed.store(true, std::memory_order_release);
                    return;
                }
                std::lock_guard lock(concurrent_appends_mutex);
                concurrent_appends.emplace_back(std::move(*request));
            }
        });
    }
    for (auto& worker : append_workers) worker.join();
    INFRA_CHECK(!concurrent_append_failed.load(std::memory_order_acquire));
    INFRA_CHECK(concurrent_appends.size() == concurrent_append_count);
    for (auto& request : concurrent_appends) {
        auto result = request.Get();
        if (!result) {
            throw std::runtime_error(
                "concurrent append completion failed: " +
                result.error().ToString());
        }
        if (*result != append_record_size) {
            throw std::runtime_error(
                "concurrent append short completion: " +
                std::to_string(*result) + " of " +
                std::to_string(append_record_size) + " bytes");
        }
    }
    const auto concurrent_append_bytes =
        concurrent_append_count * append_record_size;
    INFRA_CHECK(writer->Size() == 12 + concurrent_append_bytes);

    auto concurrent_reader_result = service->OpenRead(path);
    INFRA_CHECK(concurrent_reader_result);
    auto concurrent_reader = std::move(*concurrent_reader_result);
    auto concurrent_read = service->ReadAt(
        concurrent_reader, 12, concurrent_append_bytes);
    INFRA_CHECK(concurrent_read);
    auto concurrent_read_result = concurrent_read->Get();
    INFRA_CHECK(concurrent_read_result &&
                concurrent_read_result->Size() == concurrent_append_bytes);
    std::array<std::size_t, append_producers> marker_counts{};
    const auto concurrent_data = concurrent_read_result->View();
    for (std::size_t record = 0; record < concurrent_append_count; ++record) {
        const auto marker = std::to_integer<unsigned>(
            concurrent_data[record * append_record_size]);
        INFRA_CHECK(marker >= 1 && marker <= append_producers);
        for (std::size_t byte = 1; byte < append_record_size; ++byte) {
            INFRA_CHECK(concurrent_data[record * append_record_size + byte] ==
                        static_cast<std::byte>(marker));
        }
        ++marker_counts[marker - 1];
    }
    for (const auto count : marker_counts)
        INFRA_CHECK(count == appends_per_producer);

    auto invalid_range = service->ReadAt(
        reader, (std::numeric_limits<std::uint64_t>::max)(), 8);
    INFRA_CHECK(!invalid_range &&
                invalid_range.error().code == infra::Errc::out_of_range);

    auto wrong_access = service->WriteAt(reader, 0, MakeBuffer({7}));
    INFRA_CHECK(!wrong_access &&
                wrong_access.error().code == infra::Errc::permission_denied);

    // Every opened file is bound to the completion backend that created it.
    auto second_service_result =
        infra::io::NativeAsyncIoService::Create({8, 1});
    INFRA_CHECK(second_service_result);
    auto second_service = std::move(*second_service_result);
    auto cross_service = second_service->ReadAt(reader, 0, 1);
    INFRA_CHECK(!cross_service &&
                cross_service.error().code == infra::Errc::invalid_argument);
    INFRA_CHECK(second_service->Shutdown());

    // Cancellation races with an actual kernel request. Either a completed read
    // or a cancellation result is valid; the request must still reach a terminal
    // completion and release its pinned buffer/file state.
    constexpr std::size_t large_size = 4u * 1024u * 1024u;
    infra::Buffer large(large_size);
    std::fill(large.MutableView().begin(), large.MutableView().end(),
              std::byte{0x5a});
    auto large_write = service->WriteAt(writer, 0, std::move(large));
    INFRA_CHECK(large_write);
    auto large_write_result = large_write->Get();
    INFRA_CHECK(large_write_result && *large_write_result == large_size);

    auto cancellable = service->ReadAt(reader, 0, large_size);
    INFRA_CHECK(cancellable);
    cancellable->Cancel();
    auto cancelled_or_completed = cancellable->Get();
    if (!cancelled_or_completed) {
        INFRA_CHECK(cancelled_or_completed.error().code ==
                    infra::Errc::cancelled);
    } else {
        INFRA_CHECK(cancelled_or_completed->Size() <= large_size);
    }

    INFRA_CHECK(service->InFlight() == 0);
    INFRA_CHECK(service->Capacity() == 64);

    auto drain_request = service->ReadAt(reader, 0, 1);
    INFRA_CHECK(drain_request);
    INFRA_CHECK(service->Shutdown());
    auto drained_result = drain_request->Get();
    INFRA_CHECK(drained_result && drained_result->Size() == 1);

    auto after_shutdown = service->ReadAt(reader, 0, 1);
    INFRA_CHECK(!after_shutdown &&
                after_shutdown.error().code == infra::Errc::closed);
    auto empty_after_shutdown = service->ReadAt(reader, 0, 0);
    INFRA_CHECK(!empty_after_shutdown &&
                empty_after_shutdown.error().code == infra::Errc::closed);
    auto empty_write_after_shutdown =
        service->WriteAt(writer, 0, infra::Buffer{});
    INFRA_CHECK(!empty_write_after_shutdown &&
                empty_write_after_shutdown.error().code == infra::Errc::closed);
    auto empty_append_after_shutdown =
        service->Append(writer, infra::Buffer{});
    INFRA_CHECK(!empty_append_after_shutdown &&
                empty_append_after_shutdown.error().code == infra::Errc::closed);
    auto flush_after_shutdown = service->Flush(writer);
    INFRA_CHECK(!flush_after_shutdown &&
                flush_after_shutdown.error().code == infra::Errc::closed);
    const auto file_size_before_rejected_open = std::filesystem::file_size(path);
    auto open_after_shutdown =
        service->OpenWrite(path, infra::io::WriteMode::truncate);
    INFRA_CHECK(!open_after_shutdown &&
                open_after_shutdown.error().code == infra::Errc::closed);
    INFRA_CHECK(std::filesystem::file_size(path) ==
                file_size_before_rejected_open);

    concurrent_reader.reset();
    reader.reset();
    writer.reset();
    INFRA_CHECK(std::filesystem::remove(path));
    return true;
}

} // namespace

int main(int argc, char** argv) {
    const bool require_native =
        argc == 2 && std::string_view(argv[1]) == "--require-native";
    if (argc > 2 || (argc == 2 && !require_native)) {
        std::cerr << "usage: infra_native_async_io_tests [--require-native]\n";
        return 2;
    }
    try {
        TestInvalidOptions();
        if (!TestNativeBackend(require_native)) return 77;
        std::cout << "infra_native_async_io_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_native_async_io_tests: FAIL: "
                  << exception.what() << '\n';
        return 1;
    }
}
