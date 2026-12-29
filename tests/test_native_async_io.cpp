#include "infra/io/native_async_io_service.hpp"
#include "test_support.hpp"
#include "open_failure_injection.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cerrno>
#include <cstring>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <latch>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <stdexcept>
#include <thread>
#include <vector>
#if defined(__linux__)
#include <arpa/inet.h>
#include <csignal>
#include <netinet/in.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

infra::Buffer MakeBuffer(std::initializer_list<unsigned> values) {
    infra::Buffer buffer(values.size());
    std::size_t offset = 0;
    for (const auto value : values)
        buffer.MutableView()[offset++] = static_cast<std::byte>(value);
    return buffer;
}

void TestNativeServiceFactoryAllocationFailure() {
    infra::io::NativeAsyncIoOptions options{};
    infra::io::detail::FailNextOpenAllocationForTesting(
        infra::io::detail::OpenAllocationPoint::native_async_service_wrapper);
    const auto failed = infra::io::NativeAsyncIoService::Create(options);
    INFRA_CHECK(!failed &&
                failed.error().code == infra::Errc::out_of_memory);
}

#if defined(_WIN32)
void TestIocpPartialWorkerStartupRollback() {
    infra::io::NativeAsyncIoOptions options{};
    options.queue_depth = 8;
    options.completion_threads = 2;
    infra::io::detail::FailNextOpenAllocationForTesting(
        infra::io::detail::OpenAllocationPoint::iocp_worker_start_after_first);
    const auto failed = infra::io::NativeAsyncIoService::Create(options);
    INFRA_CHECK(!failed &&
                failed.error().code == infra::Errc::construction_failed);
}
#endif

void TestDefaultOptions() {
    const infra::io::NativeAsyncIoOptions options{};
    INFRA_CHECK(options.queue_depth == 256);
    INFRA_CHECK(options.completion_threads == 2);
    INFRA_CHECK(options.registered_buffer_count == 0);
    INFRA_CHECK(options.registered_buffer_size == 0);
    INFRA_CHECK(options.registered_file_count == 0);
    INFRA_CHECK(!options.sqpoll);
    INFRA_CHECK(options.sqpoll_idle_ms == 2000);
    INFRA_CHECK(options.completion_batch_size == 32);
}

void TestInvalidOptions() {
    auto too_small = infra::io::NativeAsyncIoService::Create({1, 1});
    INFRA_CHECK(!too_small &&
                too_small.error().code == infra::Errc::invalid_argument);
    auto no_workers = infra::io::NativeAsyncIoService::Create({4, 0});
    INFRA_CHECK(!no_workers &&
                no_workers.error().code == infra::Errc::invalid_argument);

    infra::io::NativeAsyncIoOptions invalid_batch{};
    invalid_batch.queue_depth = 4;
    invalid_batch.completion_threads = 1;
    invalid_batch.completion_batch_size = 0;
    auto no_batch = infra::io::NativeAsyncIoService::Create(invalid_batch);
    INFRA_CHECK(!no_batch &&
                no_batch.error().code == infra::Errc::invalid_argument);

    infra::io::NativeAsyncIoOptions mismatched_buffers{};
    mismatched_buffers.queue_depth = 4;
    mismatched_buffers.completion_threads = 1;
    mismatched_buffers.registered_buffer_count = 2;
    auto incomplete_registration =
        infra::io::NativeAsyncIoService::Create(mismatched_buffers);
    INFRA_CHECK(!incomplete_registration &&
                incomplete_registration.error().code == infra::Errc::invalid_argument);

    infra::io::NativeAsyncIoOptions oversized_registration{};
    oversized_registration.queue_depth = 4;
    oversized_registration.completion_threads = 1;
    oversized_registration.registered_buffer_count = 4096;
    oversized_registration.registered_buffer_size = 16u * 1024u * 1024u;
    auto over_budget =
        infra::io::NativeAsyncIoService::Create(oversized_registration);
    INFRA_CHECK(!over_budget &&
                over_budget.error().code == infra::Errc::invalid_argument);
#if defined(_WIN32)
    infra::io::NativeAsyncIoOptions linux_only{};
    linux_only.queue_depth = 4;
    linux_only.completion_threads = 1;
    linux_only.registered_file_count = 4;
    auto unsupported_registration =
        infra::io::NativeAsyncIoService::Create(linux_only);
    INFRA_CHECK(!unsupported_registration &&
                unsupported_registration.error().code == infra::Errc::not_supported);
#endif
}

#if defined(__linux__)
bool IsOptionalKernelFeatureError(const infra::Error& error) {
    if (error.code == infra::Errc::not_supported ||
        error.code == infra::Errc::permission_denied)
        return true;
    const int native_error = error.system_error.value();
    return native_error == EPERM || native_error == EACCES ||
           native_error == ENOSYS || native_error == EOPNOTSUPP ||
           native_error == EINVAL;
}

void TestRegisteredResources(bool require_native) {
    infra::io::NativeAsyncIoOptions options{};
    options.queue_depth = 64;
    options.completion_threads = 2;
    options.registered_buffer_count = 4;
    options.registered_buffer_size = 4096;
    options.registered_file_count = 16;
    options.completion_batch_size = 16;

    auto created = infra::io::NativeAsyncIoService::Create(options);
    if (!created) {
        if (!require_native && IsOptionalKernelFeatureError(created.error())) {
            std::cout << "advanced feature SKIP: registered files/buffers: "
                      << created.error().ToString() << '\n';
            return;
        }
        throw std::runtime_error(
            "registered file/buffer service creation failed: " +
            created.error().ToString());
    }
    auto service = std::move(*created);
    const auto path = std::filesystem::temp_directory_path() /
        ("infra-native-registered-" +
         std::to_string(
             std::chrono::steady_clock::now().time_since_epoch().count()) +
         ".bin");
    auto writer_result = service->OpenWrite(path, infra::io::WriteMode::truncate);
    INFRA_CHECK(writer_result);
    auto writer = std::move(*writer_result);

    infra::Buffer payload(512);
    for (std::size_t index = 0; index < payload.Size(); ++index)
        payload.MutableView()[index] = static_cast<std::byte>((index * 37u) & 0xFFu);
    auto write = service->WriteAt(writer, 0, payload);
    INFRA_CHECK(write);
    auto written = write->Get();
    INFRA_CHECK(written && *written == payload.Size());
    auto sync = service->Sync(writer);
    INFRA_CHECK(sync);
    INFRA_CHECK(sync->Get());
    // A completed Sync must have released both its HANDLE reference and admission slot
    // before Get() makes the terminal result observable.
    INFRA_CHECK(service->InFlight() == 0);

    auto reader_result = service->OpenRead(path);
    INFRA_CHECK(reader_result);
    auto reader = std::move(*reader_result);
    auto read = service->ReadAt(reader, 0, payload.Size());
    INFRA_CHECK(read);
    auto read_result = read->Get();
    INFRA_CHECK(read_result && read_result->Size() == payload.Size());
    INFRA_CHECK(std::equal(
        payload.View().begin(), payload.View().end(),
        read_result->View().begin()));
    INFRA_CHECK(!read->Valid());
    const auto repeated_read = read->Get();
    INFRA_CHECK(!repeated_read &&
                repeated_read.error().code == infra::Errc::invalid_argument);

    INFRA_CHECK(service->Shutdown());
    reader.reset();
    writer.reset();
    INFRA_CHECK(std::filesystem::remove(path));

    // A one-slot fixed-file table must report backpressure while occupied,
    // then reuse the slot after the last file-state reference is released.
    infra::io::NativeAsyncIoOptions slot_options{};
    slot_options.queue_depth = 8;
    slot_options.completion_threads = 1;
    slot_options.registered_file_count = 1;
    auto slot_service_result =
        infra::io::NativeAsyncIoService::Create(slot_options);
    if (!slot_service_result) {
        if (!require_native && IsOptionalKernelFeatureError(
                slot_service_result.error())) {
            std::cout << "advanced feature SKIP: fixed-file slot lifecycle: "
                      << slot_service_result.error().ToString() << '\n';
            return;
        }
        throw std::runtime_error(
            "fixed-file slot lifecycle service creation failed: " +
            slot_service_result.error().ToString());
    }
    auto slot_service = std::move(*slot_service_result);
    const auto first_path = std::filesystem::temp_directory_path() /
        ("infra-native-fixed-slot-a-" +
         std::to_string(
             std::chrono::steady_clock::now().time_since_epoch().count()) +
         ".bin");
    const auto second_path = first_path.string() + ".second";
    auto first_file_result = slot_service->OpenWrite(
        first_path, infra::io::WriteMode::truncate);
    INFRA_CHECK(first_file_result);
    auto first_file = std::move(*first_file_result);
    auto table_full = slot_service->OpenWrite(
        second_path, infra::io::WriteMode::truncate);
    INFRA_CHECK(!table_full &&
                table_full.error().code == infra::Errc::queue_full);
    INFRA_CHECK(!std::filesystem::exists(second_path));
    first_file.reset();

    auto reused_slot_result = slot_service->OpenWrite(
        second_path, infra::io::WriteMode::truncate);
    INFRA_CHECK(reused_slot_result);
    auto reused_slot = std::move(*reused_slot_result);
    INFRA_CHECK(slot_service->Shutdown());
    reused_slot.reset();
    INFRA_CHECK(std::filesystem::remove(first_path));
    INFRA_CHECK(std::filesystem::remove(second_path));
}

void TestSqpoll(bool require_native) {
    infra::io::NativeAsyncIoOptions options{};
    options.queue_depth = 32;
    options.completion_threads = 1;
    options.registered_file_count = 8;
    options.sqpoll = true;
    options.sqpoll_idle_ms = 1000;

    auto created = infra::io::NativeAsyncIoService::Create(options);
    if (!created) {
        if (IsOptionalKernelFeatureError(created.error())) {
            std::cout << "advanced feature SKIP: SQPOLL: "
                      << created.error().ToString() << '\n';
            return;
        }
        throw std::runtime_error(
            "SQPOLL service creation failed: " + created.error().ToString());
    }
    auto service = std::move(*created);
    const auto path = std::filesystem::temp_directory_path() /
        ("infra-native-sqpoll-" +
         std::to_string(
             std::chrono::steady_clock::now().time_since_epoch().count()) +
         ".bin");
    auto writer_result = service->OpenWrite(path, infra::io::WriteMode::truncate);
    INFRA_CHECK(writer_result);
    auto writer = std::move(*writer_result);
    auto write = service->WriteAt(writer, 0, MakeBuffer({9, 8, 7, 6}));
    INFRA_CHECK(write);
    auto result = write->Get();
    INFRA_CHECK(result && *result == 4);
    INFRA_CHECK(service->Shutdown());
    writer.reset();
    INFRA_CHECK(std::filesystem::remove(path));
    (void)require_native;
}

void TestMultishotReceive(
    const std::shared_ptr<infra::io::NativeAsyncIoService>& service,
    bool require_native) {
    int sockets[2]{-1, -1};
    INFRA_CHECK(::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    auto adopted = service->AdoptSocket(
        static_cast<std::uintptr_t>(sockets[0]));
    INFRA_CHECK(adopted);
    (void)::close(sockets[0]);
    sockets[0] = -1;

    auto stream_result = service->ReceiveMultishot(*adopted, 4096, 8);
    if (!stream_result) {
        (void)::close(sockets[1]);
        if (!require_native && IsOptionalKernelFeatureError(stream_result.error())) {
            std::cout << "advanced feature SKIP: multishot receive: "
                      << stream_result.error().ToString() << '\n';
            return;
        }
        throw std::runtime_error(
            "multishot receive submission failed: " +
            stream_result.error().ToString());
    }
    auto stream = std::move(*stream_result);

    constexpr std::string_view first = "multishot-first";
    INFRA_CHECK(::send(sockets[1], first.data(), first.size(), MSG_NOSIGNAL) ==
                static_cast<ssize_t>(first.size()));
    auto first_result = stream.Next();
    INFRA_CHECK(first_result && first_result->has_value());
    INFRA_CHECK(std::string(
        reinterpret_cast<const char*>((*first_result)->View().data()),
        (*first_result)->Size()) == first);

    constexpr std::string_view second = "multishot-second";
    INFRA_CHECK(::send(sockets[1], second.data(), second.size(), MSG_NOSIGNAL) ==
                static_cast<ssize_t>(second.size()));
    auto second_result = stream.Next();
    INFRA_CHECK(second_result && second_result->has_value());
    INFRA_CHECK(std::string(
        reinterpret_cast<const char*>((*second_result)->View().data()),
        (*second_result)->Size()) == second);

    stream.Cancel();
    auto terminal = stream.Next();
    if (!terminal) {
        INFRA_CHECK(terminal.error().code == infra::Errc::cancelled ||
                    terminal.error().code == infra::Errc::closed);
    } else {
        INFRA_CHECK(!terminal->has_value());
    }
    // Next 观察到终态后，原始 multishot 已从 pending_ 移除，不能再占用 in-flight 容量。
    INFRA_CHECK(service->InFlight() == 0);
    (void)::close(sockets[1]);
}

void TestZeroCopySend(
    const std::shared_ptr<infra::io::NativeAsyncIoService>& service,
    bool require_native) {
    int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    INFRA_CHECK(listener >= 0);
    int reuse = 1;
    (void)::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    INFRA_CHECK(::bind(listener, reinterpret_cast<sockaddr*>(&address),
                       sizeof(address)) == 0);
    INFRA_CHECK(::listen(listener, 1) == 0);
    socklen_t address_size = sizeof(address);
    INFRA_CHECK(::getsockname(listener, reinterpret_cast<sockaddr*>(&address),
                              &address_size) == 0);

    const int client = ::socket(AF_INET, SOCK_STREAM, 0);
    INFRA_CHECK(client >= 0);
    INFRA_CHECK(::connect(client, reinterpret_cast<sockaddr*>(&address),
                          sizeof(address)) == 0);
    const int peer = ::accept(listener, nullptr, nullptr);
    INFRA_CHECK(peer >= 0);

    auto adopted = service->AdoptSocket(static_cast<std::uintptr_t>(client));
    INFRA_CHECK(adopted);
    infra::Buffer payload(64 * 1024);
    for (std::size_t index = 0; index < payload.Size(); ++index)
        payload.MutableView()[index] =
            static_cast<std::byte>((index * 19u + 7u) & 0xFFu);

    auto request = service->SendZeroCopy(*adopted, std::move(payload));
    if (!request) {
        (void)::close(peer);
        (void)::close(client);
        (void)::close(listener);
        if (!require_native && IsOptionalKernelFeatureError(request.error())) {
            std::cout << "advanced feature SKIP: SEND_ZC: "
                      << request.error().ToString() << '\n';
            return;
        }
        throw std::runtime_error(
            "SEND_ZC submission failed: " + request.error().ToString());
    }

    auto sent = request->Get();
    if (!sent) {
        (void)::close(peer);
        (void)::close(client);
        (void)::close(listener);
        if (!require_native && IsOptionalKernelFeatureError(sent.error())) {
            std::cout << "advanced feature SKIP: SEND_ZC completion: "
                      << sent.error().ToString() << '\n';
            return;
        }
        throw std::runtime_error(
            "SEND_ZC completion failed: " + sent.error().ToString());
    }
    INFRA_CHECK(*sent > 0 && *sent <= 64 * 1024);
    INFRA_CHECK(::shutdown(client, SHUT_WR) == 0);

    std::vector<std::byte> received(*sent);
    std::size_t total = 0;
    while (total < received.size()) {
        const auto count = ::recv(
            peer, received.data() + total, received.size() - total, 0);
        INFRA_CHECK(count > 0);
        total += static_cast<std::size_t>(count);
    }
    INFRA_CHECK(total == *sent);
    for (std::size_t index = 0; index < received.size(); ++index)
        INFRA_CHECK(received[index] ==
                    static_cast<std::byte>((index * 19u + 7u) & 0xFFu));

    (void)::close(peer);
    (void)::close(client);
    (void)::close(listener);
}

void TestFixedFileReleaseRacesShutdown(bool require_native) {
    constexpr std::size_t handles_per_round = 24;
    constexpr std::size_t rounds = 4;

    for (std::size_t round = 0; round < rounds; ++round) {
        infra::io::NativeAsyncIoOptions options{};
        options.queue_depth = 64;
        options.completion_threads = 2;
        options.registered_file_count = handles_per_round;

        auto created = infra::io::NativeAsyncIoService::Create(options);
        if (!created) {
            if (!require_native && IsOptionalKernelFeatureError(created.error())) {
                std::cout << "advanced feature SKIP: fixed-file release/shutdown race: "
                          << created.error().ToString() << '\n';
                return;
            }
            throw std::runtime_error(
                "fixed-file release/shutdown race service creation failed: " +
                created.error().ToString());
        }
        auto service = std::move(*created);

        std::vector<std::shared_ptr<infra::io::NativeAsyncFile>> files;
        std::vector<std::filesystem::path> paths;
        files.reserve(handles_per_round);
        paths.reserve(handles_per_round);
        const auto nonce =
            std::chrono::steady_clock::now().time_since_epoch().count();
        for (std::size_t index = 0; index < handles_per_round; ++index) {
            const auto path = std::filesystem::temp_directory_path() /
                ("infra-fixed-release-shutdown-" + std::to_string(nonce) + "-" +
                 std::to_string(round) + "-" + std::to_string(index) + ".bin");
            auto opened = service->OpenWrite(path, infra::io::WriteMode::append);
            INFRA_CHECK(opened);
            files.push_back(std::move(*opened));
            paths.push_back(path);
        }

        // 同时释放全部 fixed-file 句柄并关闭后端。句柄析构会进入 ReleaseFixedFile；
        // Shutdown 最终会 unregister fixed files 并销毁 ring。两条路径必须被同一把锁串行化。
        std::latch ready(static_cast<std::ptrdiff_t>(handles_per_round + 1));
        std::latch start(1);
        std::vector<std::jthread> releasers;
        releasers.reserve(handles_per_round);
        for (auto& file : files) {
            releasers.emplace_back(
                [handle = std::move(file), &ready, &start]() mutable {
                    ready.count_down();
                    start.wait();
                    handle.reset();
                });
        }

        std::atomic<bool> shutdown_succeeded{false};
        std::jthread shutdown_thread([&] {
            ready.count_down();
            start.wait();
            shutdown_succeeded.store(
                service->Shutdown().has_value(), std::memory_order_release);
        });

        ready.wait();
        start.count_down();
        for (auto& releaser : releasers) {
            if (releaser.joinable()) releaser.join();
        }
        if (shutdown_thread.joinable()) shutdown_thread.join();

        INFRA_CHECK(shutdown_succeeded.load(std::memory_order_acquire));
        for (const auto& path : paths)
            INFRA_CHECK(std::filesystem::remove(path));
    }
}

void TestAdvancedLinuxIo(bool require_native) {
    TestRegisteredResources(require_native);
    TestSqpoll(require_native);
    TestFixedFileReleaseRacesShutdown(require_native);

    infra::io::NativeAsyncIoOptions options{};
    options.queue_depth = 64;
    options.completion_threads = 2;
    options.registered_file_count = 16;
    options.completion_batch_size = 16;
    auto created = infra::io::NativeAsyncIoService::Create(options);
    if (!created) {
        if (!require_native && IsOptionalKernelFeatureError(created.error())) {
            std::cout << "advanced feature SKIP: socket backend: "
                      << created.error().ToString() << '\n';
            return;
        }
        throw std::runtime_error(
            "advanced socket service creation failed: " +
            created.error().ToString());
    }
    auto service = std::shared_ptr<infra::io::NativeAsyncIoService>(
        std::move(*created));
    TestMultishotReceive(service, require_native);
    TestZeroCopySend(service, require_native);
    INFRA_CHECK(service->Shutdown());
}
#endif

void TestNativeOpenWriteAllocationFailuresAreNonDestructive(
    infra::io::NativeAsyncIoService& service) {
    const auto nonce=std::chrono::steady_clock::now().time_since_epoch().count();
    const auto existing=std::filesystem::temp_directory_path()/("infra-native-open-oom-existing-"+std::to_string(nonce)+".bin");
    const auto missing_wrapper=std::filesystem::temp_directory_path()/("infra-native-open-oom-wrapper-"+std::to_string(nonce)+".bin");
    const auto missing_state=std::filesystem::temp_directory_path()/("infra-native-open-oom-state-"+std::to_string(nonce)+".bin");
    auto seed_result=service.OpenWrite(existing,infra::io::WriteMode::truncate);
    INFRA_CHECK(seed_result);
    auto seed=std::move(*seed_result);
    auto write=service.WriteAt(seed,0,MakeBuffer({0x4b,0x45,0x45,0x50}));
    INFRA_CHECK(write);
    auto written=write->Get();
    INFRA_CHECK(written&&*written==4);
    auto sync=service.Sync(seed);
    INFRA_CHECK(sync&&sync->Get());
    seed.reset();

    const auto verify=[&] {
        std::ifstream input(existing,std::ios::binary);
        INFRA_CHECK(input.good());
        const std::string bytes((std::istreambuf_iterator<char>(input)),std::istreambuf_iterator<char>());
        INFRA_CHECK(bytes=="KEEP");
    };
    infra::io::detail::FailNextOpenAllocationForTesting(
        infra::io::detail::OpenAllocationPoint::native_async_file_wrapper);
    const auto wrapper=service.OpenWrite(existing,infra::io::WriteMode::truncate);
    INFRA_CHECK(!wrapper&&wrapper.error().code==infra::Errc::out_of_memory);
    verify();

    infra::io::detail::FailNextOpenAllocationForTesting(
        infra::io::detail::OpenAllocationPoint::native_async_file_state);
    const auto state=service.OpenWrite(existing,infra::io::WriteMode::truncate);
    INFRA_CHECK(!state&&state.error().code==infra::Errc::out_of_memory);
    verify();

    infra::io::detail::FailNextOpenAllocationForTesting(
        infra::io::detail::OpenAllocationPoint::native_async_file_wrapper);
    const auto no_wrapper=service.OpenWrite(missing_wrapper,infra::io::WriteMode::append);
    INFRA_CHECK(!no_wrapper&&no_wrapper.error().code==infra::Errc::out_of_memory);
    INFRA_CHECK(!std::filesystem::exists(missing_wrapper));

    infra::io::detail::FailNextOpenAllocationForTesting(
        infra::io::detail::OpenAllocationPoint::native_async_file_state);
    const auto no_state=service.OpenWrite(missing_state,infra::io::WriteMode::append);
    INFRA_CHECK(!no_state&&no_state.error().code==infra::Errc::out_of_memory);
    INFRA_CHECK(!std::filesystem::exists(missing_state));
    INFRA_CHECK(std::filesystem::remove(existing));
}

bool TestNativeBackend(bool require_native) {
    infra::io::NativeAsyncIoOptions options{};
    options.queue_depth = 64;
    options.completion_threads = 2;
    options.completion_batch_size = 16;
    auto created = infra::io::NativeAsyncIoService::Create(options);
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
    TestNativeOpenWriteAllocationFailuresAreNonDestructive(*service);

#if defined(__linux__)
    // 固定文件表满时，OpenWrite(truncate) 必须在改动文件内容前失败。
    infra::io::NativeAsyncIoOptions fixed_options{};
    fixed_options.queue_depth = 8;
    fixed_options.completion_threads = 1;
    fixed_options.registered_file_count = 1;
    auto fixed_service_result =
        infra::io::NativeAsyncIoService::Create(fixed_options);
    INFRA_CHECK(fixed_service_result);
    auto fixed_service = std::move(*fixed_service_result);
    const auto fixed_path = std::filesystem::temp_directory_path() /
        ("infra-native-fixed-full-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
         ".bin");
    auto fixed_seed_result =
        fixed_service->OpenWrite(fixed_path, infra::io::WriteMode::truncate);
    INFRA_CHECK(fixed_seed_result);
    auto fixed_writer = std::move(*fixed_seed_result);
    auto fixed_write = fixed_service->WriteAt(
        fixed_writer, 0, MakeBuffer({0x46, 0x49, 0x58, 0x45}));
    INFRA_CHECK(fixed_write);
    auto fixed_written = fixed_write->Get();
    INFRA_CHECK(fixed_written && *fixed_written == 4);
    auto fixed_sync = fixed_service->Sync(fixed_writer);
    INFRA_CHECK(fixed_sync && fixed_sync->Get());
    fixed_writer.reset();

    // Get() 已观察到写入终态且 NativeAsyncFile 已释放后，唯一固定槽位必须立即可以重用。
    auto fixed_reader_result = fixed_service->OpenRead(fixed_path);
    INFRA_CHECK(fixed_reader_result);
    auto fixed_reader = std::move(*fixed_reader_result);

    // 用只读句柄占满唯一固定文件槽位；OpenWrite(truncate) 失败不能改变文件内容。
    const auto fixed_full_write =
        fixed_service->OpenWrite(fixed_path, infra::io::WriteMode::truncate);
    INFRA_CHECK(!fixed_full_write &&
                fixed_full_write.error().code == infra::Errc::queue_full);

    std::ifstream preserved(fixed_path, std::ios::binary);
    INFRA_CHECK(preserved.good());
    const std::string preserved_bytes(
        (std::istreambuf_iterator<char>(preserved)),
        std::istreambuf_iterator<char>());
    INFRA_CHECK(preserved_bytes == "FIXE");
    fixed_reader.reset();

    // 释放只读句柄后再次打开成功，验证 fixed-file slot 被正确归还而非永久泄漏。
    auto fixed_reopened_result =
        fixed_service->OpenWrite(fixed_path, infra::io::WriteMode::append);
    INFRA_CHECK(fixed_reopened_result);
    fixed_reopened_result->reset();
    INFRA_CHECK(fixed_service->Shutdown());
    INFRA_CHECK(std::filesystem::remove(fixed_path));

    // O_NONBLOCK 必须让 FIFO 在 fstat 拒绝前不会等待 reader/writer 对端。
    const auto fifo_path = std::filesystem::temp_directory_path() /
        ("infra-native-async-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
         ".fifo");
    INFRA_CHECK(::mkfifo(fifo_path.c_str(), 0600) == 0);
    const auto fifo_reader = service->OpenRead(fifo_path);
    INFRA_CHECK(!fifo_reader &&
                fifo_reader.error().code == infra::Errc::invalid_argument);
    const auto fifo_writer = service->OpenWrite(
        fifo_path, infra::io::WriteMode::truncate);
    INFRA_CHECK(!fifo_writer &&
                fifo_writer.error().code == infra::Errc::invalid_argument);
    INFRA_CHECK(std::filesystem::remove(fifo_path));
#elif defined(_WIN32)
    const std::filesystem::path null_device{L"\\\\.\\NUL"};
    const auto device_reader = service->OpenRead(null_device);
    INFRA_CHECK(!device_reader &&
                device_reader.error().code == infra::Errc::invalid_argument);
    const auto device_writer = service->OpenWrite(
        null_device, infra::io::WriteMode::truncate);
    INFRA_CHECK(!device_writer);
#endif

    const auto path = std::filesystem::temp_directory_path() /
        ("infra-native-async-" +
         std::to_string(
             std::chrono::steady_clock::now().time_since_epoch().count()) +
         ".bin");

    // 非法 WriteMode 必须在触碰目标路径之前拒绝，不能被后端默认为 append。
    auto seed_writer_result = service->OpenWrite(path, infra::io::WriteMode::truncate);
    INFRA_CHECK(seed_writer_result);
    auto seed_writer = std::move(*seed_writer_result);
    auto seed_write = service->WriteAt(seed_writer, 0, MakeBuffer({0x50, 0x52, 0x45, 0x53}));
    INFRA_CHECK(seed_write);
    auto seed_written = seed_write->Get();
    INFRA_CHECK(seed_written && *seed_written == 4);
    auto seed_sync = service->Sync(seed_writer);
    INFRA_CHECK(seed_sync && seed_sync->Get());
    seed_writer.reset();

    auto invalid_mode = service->OpenWrite(
        path, static_cast<infra::io::WriteMode>(99));
    INFRA_CHECK(!invalid_mode &&
                invalid_mode.error().code == infra::Errc::invalid_argument);
    auto seed_reader_result = service->OpenRead(path);
    INFRA_CHECK(seed_reader_result);
    auto seed_reader = std::move(*seed_reader_result);
    auto seed_read = service->ReadAt(seed_reader, 0, 4);
    INFRA_CHECK(seed_read);
    auto seed_bytes = seed_read->Get();
    INFRA_CHECK(seed_bytes && seed_bytes->Size() == 4);
    INFRA_CHECK(seed_bytes->View()[0] == std::byte{0x50} &&
                seed_bytes->View()[1] == std::byte{0x52} &&
                seed_bytes->View()[2] == std::byte{0x45} &&
                seed_bytes->View()[3] == std::byte{0x53});
    seed_reader.reset();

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
    auto sync_request = service->Sync(writer);
    INFRA_CHECK(sync_request);
    // Sync is non-cancellable after submission; Get() must return the actual
    // durability result instead of a synthetic cancellation completion.
    const auto sync_result = sync_request->Get();
    INFRA_CHECK(sync_result);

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
    auto zero_length_read = service->ReadAt(
        reader, (std::numeric_limits<std::uint64_t>::max)(), 0);
    INFRA_CHECK(zero_length_read);
    auto zero_length_read_result = zero_length_read->Get();
    INFRA_CHECK(zero_length_read_result && zero_length_read_result->Size() == 0);

    auto empty_write = service->WriteAt(
        writer, (std::numeric_limits<std::uint64_t>::max)(), infra::Buffer{});
    INFRA_CHECK(empty_write);
    auto empty_write_result = empty_write->Get();
    INFRA_CHECK(empty_write_result && *empty_write_result == 0);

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

    // A submitted Append permanently reserves its full tail range. Cancellation
    // may leave an unwritten suffix, but the next Append must never reuse or
    // overlap that range. The outcome is intentionally race-tolerant.
    const std::uint64_t reserved_append_offset = writer->Size();
    constexpr std::size_t reserved_append_size = 2u * 1024u * 1024u;
    infra::Buffer reserved_append_payload(reserved_append_size);
    std::fill(reserved_append_payload.MutableView().begin(),
              reserved_append_payload.MutableView().end(), std::byte{0xc3});
    auto reserved_append = service->Append(
        writer, std::move(reserved_append_payload));
    INFRA_CHECK(reserved_append);
    reserved_append->Cancel();
    const auto reserved_append_result = reserved_append->Get();
    if (reserved_append_result)
        INFRA_CHECK(*reserved_append_result == reserved_append_size);

    constexpr std::byte tail_marker{0xd7};
    auto tail_append = service->Append(writer, MakeBuffer({0xd7}));
    INFRA_CHECK(tail_append);
    const auto tail_append_result = tail_append->Get();
    INFRA_CHECK(tail_append_result && *tail_append_result == 1);
    const std::uint64_t expected_tail_offset =
        reserved_append_offset + reserved_append_size;
    INFRA_CHECK(writer->Size() == expected_tail_offset + 1);

    auto append_sync = service->Sync(writer);
    INFRA_CHECK(append_sync && append_sync->Get());
    auto tail_reader_result = service->OpenRead(path);
    INFRA_CHECK(tail_reader_result);
    auto tail_reader = std::move(*tail_reader_result);
    auto tail_read = service->ReadAt(tail_reader, expected_tail_offset, 1);
    INFRA_CHECK(tail_read);
    const auto tail_read_result = tail_read->Get();
    INFRA_CHECK(tail_read_result && tail_read_result->Size() == 1);
    INFRA_CHECK(tail_read_result->View()[0] == tail_marker);

    INFRA_CHECK(service->InFlight() == 0);
    INFRA_CHECK(service->Capacity() == 64);

    // Shutdown must drain already-accepted work before the completion
    // dispatcher/workers and their pinned request state are torn down.
    auto drain_request = service->ReadAt(tail_reader, 0, large_size);
    INFRA_CHECK(drain_request);
    INFRA_CHECK(service->Shutdown());
    auto drained_result = drain_request->Get();
    INFRA_CHECK(drained_result && drained_result->Size() == large_size);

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

    tail_reader.reset();
    concurrent_reader.reset();
    reader.reset();
    writer.reset();
    INFRA_CHECK(std::filesystem::remove(path));
#if defined(__linux__)
    TestAdvancedLinuxIo(require_native);
#endif
    return true;
}

#if defined(__linux__)
class FileSizeLimitGuard final {
public:
    explicit FileSizeLimitGuard(rlim_t bytes) {
        if (::getrlimit(RLIMIT_FSIZE, &original_limit_) != 0)
            throw std::runtime_error("getrlimit(RLIMIT_FSIZE) failed");
        struct sigaction ignored {};
        ignored.sa_handler = SIG_IGN;
        ::sigemptyset(&ignored.sa_mask);
        if (::sigaction(SIGXFSZ, &ignored, &original_action_) != 0)
            throw std::runtime_error("sigaction(SIGXFSZ) failed");
        signal_changed_ = true;
        rlimit restricted = original_limit_;
        restricted.rlim_cur = bytes;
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

void TestFailedPositionedWriteDoesNotMoveAppendCursor() {
    infra::io::NativeAsyncIoOptions options{};
    options.queue_depth = 8;
    options.completion_threads = 1;
    auto created = infra::io::NativeAsyncIoService::Create(options);
    if (!created) {
        if (IsOptionalKernelFeatureError(created.error())) return;
        throw std::runtime_error(created.error().ToString());
    }
    auto service = std::move(*created);
    const auto path = std::filesystem::temp_directory_path() /
        ("infra-positioned-fail-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
         ".bin");
    auto opened = service->OpenWrite(path, infra::io::WriteMode::truncate);
    INFRA_CHECK(opened);
    auto writer = std::move(*opened);
    {
        FileSizeLimitGuard limit(0);
        auto failed = service->WriteAt(writer, 4096, MakeBuffer({0x5a}));
        INFRA_CHECK(failed);
        auto result = failed->Get();
        INFRA_CHECK(!result && result.error().code == infra::Errc::io_error);
        INFRA_CHECK(result.error().system_error.value() == EFBIG);
        INFRA_CHECK(writer->Size() == 0);
    }
    auto appended = service->Append(writer, MakeBuffer({static_cast<unsigned>('A')}));
    INFRA_CHECK(appended);
    auto wrote = appended->Get();
    INFRA_CHECK(wrote && *wrote == 1);
    auto synced = service->Sync(writer);
    INFRA_CHECK(synced && synced->Get());
    INFRA_CHECK(writer->Size() == 1);
    INFRA_CHECK(std::filesystem::file_size(path) == 1);
    auto reader_result = service->OpenRead(path);
    INFRA_CHECK(reader_result);
    auto reader = std::move(*reader_result);
    auto read = service->ReadAt(reader, 0, 1);
    INFRA_CHECK(read);
    auto data = read->Get();
    INFRA_CHECK(data && data->Size() == 1);
    INFRA_CHECK(data->View()[0] == std::byte{'A'});
    writer.reset();
    reader.reset();
    INFRA_CHECK(service->Shutdown());
    INFRA_CHECK(std::filesystem::remove(path));
}
#endif

} // namespace

int main(int argc, char** argv) {
    const bool require_native =
        argc == 2 && std::string_view(argv[1]) == "--require-native";
    if (argc > 2 || (argc == 2 && !require_native)) {
        std::cerr << "usage: infra_native_async_io_tests [--require-native]\n";
        return 2;
    }
    try {
        TestDefaultOptions();
        TestInvalidOptions();
        TestNativeServiceFactoryAllocationFailure();
#if defined(_WIN32)
        TestIocpPartialWorkerStartupRollback();
#endif
        if (!TestNativeBackend(require_native)) return 77;
#if defined(__linux__)
        TestFailedPositionedWriteDoesNotMoveAppendCursor();
#endif
        std::cout << "infra_native_async_io_tests: PASS\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_native_async_io_tests: FAIL: "
                  << exception.what() << '\n';
        return 1;
    }
}
