#include "infra/io/native_async_io_service.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <charconv>
#include <chrono>
#include <ctime>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <arpa/inet.h>
#include <cerrno>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {

using Clock = std::chrono::steady_clock;
using Service = infra::io::NativeAsyncIoService;
using Options = infra::io::NativeAsyncIoOptions;

constexpr std::size_t kQueueDepth = 64;
constexpr std::array<std::size_t, 4> kQueueDepthSweep{32, 64, 128, 256};
constexpr std::size_t kRegisteredBufferSize = 64u * 1024u;
constexpr std::size_t kPayloadSizes[] = {4096, 64u * 1024u};

std::size_t g_rounds = 21;
std::size_t g_operations = 256;
std::ofstream g_raw_samples;

bool ParsePositive(std::string_view input, std::size_t* value) {
    if (value == nullptr || input.empty()) return false;
    std::size_t parsed = 0;
    const auto [end, error] =
        std::from_chars(input.data(), input.data() + input.size(), parsed);
    if (error != std::errc{} || end != input.data() + input.size() || parsed == 0)
        return false;
    *value = parsed;
    return true;
}

std::byte ExpectedByte(std::size_t operation, std::size_t offset,
                       std::size_t round) noexcept {
    const auto value = operation * 17u + offset * 131u + round * 29u + 7u;
    return static_cast<std::byte>(value & 0xffu);
}

infra::Buffer MakePayload(std::size_t size, std::size_t operation,
                          std::size_t round) {
    infra::Buffer buffer(size);
    auto bytes = buffer.MutableView();
    for (std::size_t i = 0; i < bytes.size(); ++i)
        bytes[i] = ExpectedByte(operation, i, round);
    return buffer;
}

void VerifyPayload(const infra::Buffer& buffer, std::size_t size,
                   std::size_t operation, std::size_t round,
                   std::uint64_t* checksum) {
    if (buffer.Size() != size)
        throw std::runtime_error("native async read returned an unexpected byte count");
    for (std::size_t i = 0; i < size; ++i) {
        const auto expected = ExpectedByte(operation, i, round);
        if (buffer.View()[i] != expected)
            throw std::runtime_error("native async read payload comparison failed");
        if (checksum != nullptr)
            *checksum += std::to_integer<std::uint8_t>(buffer.View()[i]);
    }
}

double Median(const std::vector<double>& sorted) {
    const auto middle = sorted.size() / 2;
    if (sorted.size() % 2 == 0)
        return (sorted[middle - 1] + sorted[middle]) / 2.0;
    return sorted[middle];
}

double P95(const std::vector<double>& sorted) {
    const auto rank = static_cast<std::size_t>(
        std::ceil(0.95 * static_cast<double>(sorted.size())));
    return sorted[std::max<std::size_t>(1, rank) - 1];
}

double MedianAvailable(const std::vector<double>& values) {
    std::vector<double> available;
    available.reserve(values.size());
    for (const double value : values)
        if (value >= 0.0) available.push_back(value);
    if (available.empty()) return -1.0;
    std::sort(available.begin(), available.end());
    return Median(available);
}

void PrintSummary(std::string_view workload, std::string_view mode,
                  std::size_t payload_bytes, std::size_t operations,
                  const std::vector<double>& samples,
                  const std::vector<double>& process_cpu_samples,
                  std::uint64_t checksum) {
    auto sorted = samples;
    std::sort(sorted.begin(), sorted.end());
    const double median = Median(sorted);
    const double p95 = P95(sorted);
    const double operations_per_second = median > 0.0 ? 1.0e9 / median : 0.0;
    const double mib_per_second = operations_per_second *
        static_cast<double>(payload_bytes) / (1024.0 * 1024.0);
    const double process_cpu_pct = MedianAvailable(process_cpu_samples);

    std::cout << workload << ',' << mode << ',' << payload_bytes << ','
              << operations << ',' << samples.size() << ','
              << std::fixed << std::setprecision(2) << median << ',' << p95 << ','
              << std::setprecision(0) << operations_per_second << ','
              << std::setprecision(2) << mib_per_second << ','
              << process_cpu_pct << ',' << checksum << '\n';

    if (g_raw_samples) {
        for (std::size_t round = 0; round < samples.size(); ++round) {
            const double cpu_pct = round < process_cpu_samples.size()
                ? process_cpu_samples[round] : -1.0;
            g_raw_samples << workload << ',' << mode << ',' << payload_bytes << ','
                          << round << ',' << std::fixed << std::setprecision(2)
                          << samples[round] << ',' << cpu_pct << '\n';
        }
    }
}

struct Sample final {
    double ns_per_operation{0.0};
    double process_cpu_pct{-1.0};
    std::uint64_t checksum{0};
};

double ProcessCpuPercent(
    std::clock_t cpu_begin, std::clock_t cpu_end, double wall_ns) noexcept {
    if (cpu_begin == static_cast<std::clock_t>(-1) ||
        cpu_end == static_cast<std::clock_t>(-1) ||
        cpu_end < cpu_begin || wall_ns <= 0.0)
        return -1.0;
    const double cpu_ns =
        static_cast<double>(cpu_end - cpu_begin) * 1.0e9 /
        static_cast<double>(CLOCKS_PER_SEC);
    return cpu_ns * 100.0 / wall_ns;
}

Sample RunWriteSample(Service& service,
                      const std::shared_ptr<infra::io::NativeAsyncFile>& file,
                      std::size_t payload_size, std::size_t round,
                      std::size_t queue_depth) {
    using Request = infra::io::NativeAsyncIoRequest<std::size_t>;
    const std::size_t depth = (std::min)(queue_depth, g_operations);
    std::vector<Request> requests;
    std::vector<infra::Buffer> payloads;
    requests.reserve(depth);
    payloads.reserve(depth);

    double elapsed_ns = 0.0;
    double cpu_elapsed_ns = 0.0;
    std::uint64_t checksum = 0;
    for (std::size_t base = 0; base < g_operations; base += depth) {
        const auto count = (std::min)(depth, g_operations - base);
        payloads.clear();
        requests.clear();
        for (std::size_t index = 0; index < count; ++index)
            payloads.push_back(MakePayload(payload_size, base + index, round));

        const auto cpu_begin = std::clock();
        const auto begin = Clock::now();
        for (std::size_t index = 0; index < count; ++index) {
            const auto offset = static_cast<std::uint64_t>(
                (base + index) * payload_size);
            auto submitted = service.WriteAt(
                file, offset, std::move(payloads[index]));
            if (!submitted)
                throw std::runtime_error(
                    "native async WriteAt submission failed: " +
                    submitted.error().ToString());
            requests.emplace_back(std::move(*submitted));
        }

        for (auto& request : requests) {
            auto result = request.Get();
            if (!result)
                throw std::runtime_error(
                    "native async WriteAt completion failed: " +
                    result.error().ToString());
            if (*result != payload_size)
                throw std::runtime_error("native async WriteAt completed short");
            checksum += *result;
        }
        const auto end = Clock::now();
        const double batch_ns =
            std::chrono::duration<double, std::nano>(end - begin).count();
        elapsed_ns += batch_ns;
        cpu_elapsed_ns += ProcessCpuPercent(
            cpu_begin, std::clock(), batch_ns) * batch_ns / 100.0;
    }

    return {
        elapsed_ns / static_cast<double>(g_operations),
        elapsed_ns > 0.0 ? cpu_elapsed_ns * 100.0 / elapsed_ns : -1.0,
        checksum};
}

Sample RunReadSample(Service& service,
                     const std::shared_ptr<infra::io::NativeAsyncFile>& file,
                     std::size_t payload_size, std::size_t round,
                     std::size_t queue_depth) {
    using Request = infra::io::NativeAsyncIoRequest<infra::Buffer>;
    const std::size_t depth = (std::min)(queue_depth, g_operations);
    std::vector<Request> requests;
    std::vector<infra::Buffer> buffers;
    requests.reserve(depth);
    buffers.reserve(depth);

    double elapsed_ns = 0.0;
    double cpu_elapsed_ns = 0.0;
    std::uint64_t checksum = 0;
    for (std::size_t base = 0; base < g_operations; base += depth) {
        const auto count = (std::min)(depth, g_operations - base);
        requests.clear();
        buffers.clear();

        const auto cpu_begin = std::clock();
        const auto begin = Clock::now();
        for (std::size_t index = 0; index < count; ++index) {
            const auto offset = static_cast<std::uint64_t>(
                (base + index) * payload_size);
            auto submitted = service.ReadAt(file, offset, payload_size);
            if (!submitted)
                throw std::runtime_error(
                    "native async ReadAt submission failed: " +
                    submitted.error().ToString());
            requests.emplace_back(std::move(*submitted));
        }

        for (auto& request : requests) {
            auto result = request.Get();
            if (!result)
                throw std::runtime_error(
                    "native async ReadAt completion failed: " +
                    result.error().ToString());
            buffers.emplace_back(std::move(*result));
        }
        const auto end = Clock::now();
        const double batch_ns =
            std::chrono::duration<double, std::nano>(end - begin).count();
        elapsed_ns += batch_ns;
        cpu_elapsed_ns += ProcessCpuPercent(
            cpu_begin, std::clock(), batch_ns) * batch_ns / 100.0;

        for (std::size_t index = 0; index < buffers.size(); ++index)
            VerifyPayload(buffers[index], payload_size, base + index, round, &checksum);
    }

    return {
        elapsed_ns / static_cast<double>(g_operations),
        elapsed_ns > 0.0 ? cpu_elapsed_ns * 100.0 / elapsed_ns : -1.0,
        checksum};
}

std::filesystem::path MakeTemporaryPath(std::string_view suffix) {
    const auto nonce = Clock::now().time_since_epoch().count();
    return std::filesystem::temp_directory_path() /
        ("infra-native-io-bench-" + std::to_string(nonce) + "-" +
         std::string(suffix) + ".bin");
}

bool IsOptionalFeatureError(const infra::Error& error) noexcept {
    return error.code == infra::Errc::not_supported ||
           error.code == infra::Errc::permission_denied;
}

bool RunFileMode(std::string_view mode, std::size_t queue_depth,
                 const Options& options, bool optional_feature) {
    auto created = Service::Create(options);
    if (!created) {
        if (optional_feature && IsOptionalFeatureError(created.error())) {
            std::cout << "# SKIP " << mode << ": "
                      << created.error().ToString() << '\n';
            return false;
        }
        throw std::runtime_error(
            "native async benchmark service creation failed for " +
            std::string(mode) + ": " + created.error().ToString());
    }

    auto service = std::move(*created);
    const auto path = MakeTemporaryPath(mode);
    auto opened = service->OpenWrite(path, infra::io::WriteMode::truncate);
    if (!opened)
        throw std::runtime_error(
            "native async benchmark file open failed: " +
            opened.error().ToString());
    auto file = std::move(*opened);

    for (const auto payload_size : kPayloadSizes) {
        std::vector<double> write_samples;
        std::vector<double> read_samples;
        std::vector<double> write_cpu_samples;
        std::vector<double> read_cpu_samples;
        write_samples.reserve(g_rounds);
        read_samples.reserve(g_rounds);
        write_cpu_samples.reserve(g_rounds);
        read_cpu_samples.reserve(g_rounds);
        std::uint64_t write_checksum = 0;
        std::uint64_t read_checksum = 0;

        for (std::size_t round = 0; round < g_rounds; ++round) {
            const auto write = RunWriteSample(
                *service, file, payload_size, round, queue_depth);
            write_samples.push_back(write.ns_per_operation);
            write_cpu_samples.push_back(write.process_cpu_pct);
            write_checksum += write.checksum;

            const auto read = RunReadSample(
                *service, file, payload_size, round, queue_depth);
            read_samples.push_back(read.ns_per_operation);
            read_cpu_samples.push_back(read.process_cpu_pct);
            read_checksum += read.checksum;
        }

        PrintSummary("file_write", mode, payload_size, g_operations,
                     write_samples, write_cpu_samples, write_checksum);
        PrintSummary("file_read", mode, payload_size, g_operations,
                     read_samples, read_cpu_samples, read_checksum);
    }

    const auto shutdown = service->Shutdown();
    if (!shutdown)
        throw std::runtime_error(
            "native async benchmark shutdown failed: " +
            shutdown.error().ToString());
    file.reset();
    service.reset();
    std::error_code remove_error;
    (void)std::filesystem::remove(path, remove_error);
    if (remove_error)
        throw std::runtime_error(
            "native async benchmark temporary file removal failed: " +
            remove_error.message());
    return true;
}

#if defined(__linux__)

bool SendAll(int descriptor, const std::byte* data, std::size_t size) noexcept {
    std::size_t sent = 0;
    while (sent < size) {
        const auto result = ::send(
            descriptor, data + sent, size - sent, MSG_NOSIGNAL);
        if (result < 0 && errno == EINTR) continue;
        if (result <= 0) return false;
        sent += static_cast<std::size_t>(result);
    }
    return true;
}

std::vector<std::byte> MakeSocketPayload(std::size_t size) {
    std::vector<std::byte> payload(size);
    for (std::size_t i = 0; i < size; ++i)
        payload[i] = static_cast<std::byte>((i * 43u + 19u) & 0xffu);
    return payload;
}

std::uint64_t CheckSocketPayload(std::span<const std::byte> received,
                                 std::span<const std::byte> expected) {
    if (received.size() != expected.size() ||
        !std::equal(received.begin(), received.end(), expected.begin()))
        throw std::runtime_error("native socket benchmark payload mismatch");
    std::uint64_t checksum = 0;
    for (const auto value : received)
        checksum += std::to_integer<std::uint8_t>(value);
    return checksum;
}

void WaitForIdle(Service& service) {
    const auto deadline = Clock::now() + std::chrono::seconds(5);
    while (service.InFlight() != 0 && Clock::now() < deadline)
        std::this_thread::yield();
    if (service.InFlight() != 0)
        throw std::runtime_error("native socket benchmark did not drain its request");
}

void RunRegularReceiveBenchmark() {
    const auto total_bytes = (std::min)(
        (std::max)(g_operations, std::size_t{64}) * std::size_t{8192},
        std::size_t{8u * 1024u * 1024u});
    const auto payload = MakeSocketPayload(total_bytes);
    std::vector<double> samples;
    samples.reserve(g_rounds);
    std::uint64_t checksum = 0;

    for (std::size_t round = 0; round < g_rounds; ++round) {
        int sockets[2]{-1, -1};
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) != 0)
            throw std::runtime_error("socketpair failed for regular receive benchmark");

        std::vector<std::byte> received(total_bytes);
        std::size_t received_bytes = 0;
        std::atomic<bool> sender_failed{false};
        std::atomic<int> receive_error{0};
        std::barrier gate(2);
        std::jthread sender([&] {
            gate.arrive_and_wait();
            if (!SendAll(sockets[1], payload.data(), payload.size()))
                sender_failed.store(true, std::memory_order_relaxed);
            (void)::shutdown(sockets[1], SHUT_WR);
        });

        const auto begin = Clock::now();
        gate.arrive_and_wait();
        while (received_bytes < total_bytes) {
            const auto count = ::recv(
                sockets[0], received.data() + received_bytes,
                total_bytes - received_bytes, 0);
            if (count < 0 && errno == EINTR) continue;
            if (count < 0) {
                receive_error.store(errno, std::memory_order_relaxed);
                break;
            }
            if (count == 0) break;
            received_bytes += static_cast<std::size_t>(count);
        }
        const auto end = Clock::now();

        if (received_bytes < total_bytes)
            (void)::shutdown(sockets[1], SHUT_RDWR);
        sender.join();
        (void)::close(sockets[0]);
        (void)::close(sockets[1]);

        if (receive_error.load(std::memory_order_relaxed) != 0 ||
            sender_failed.load(std::memory_order_relaxed) ||
            received_bytes != total_bytes)
            throw std::runtime_error("regular receive benchmark transferred an incomplete payload");

        checksum += CheckSocketPayload(
            std::span<const std::byte>(received),
            std::span<const std::byte>(payload));
        const auto elapsed =
            std::chrono::duration<double, std::nano>(end - begin).count();
        samples.push_back(elapsed);
    }

    PrintSummary("socket_receive", "recv", total_bytes, 1, samples, {}, checksum);
}

void RunMultishotBenchmark(Service& service) {
    const auto total_bytes = (std::min)(
        (std::max)(g_operations, std::size_t{64}) * std::size_t{8192},
        std::size_t{8u * 1024u * 1024u});
    const auto payload = MakeSocketPayload(total_bytes);
    std::vector<double> samples;
    samples.reserve(g_rounds);
    std::uint64_t checksum = 0;

    for (std::size_t round = 0; round < g_rounds; ++round) {
        int sockets[2]{-1, -1};
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) != 0)
            throw std::runtime_error("socketpair failed for multishot benchmark");

        auto adopted = service.AdoptSocket(
            static_cast<std::uintptr_t>(sockets[0]));
        (void)::close(sockets[0]);
        sockets[0] = -1;
        if (!adopted) {
            (void)::close(sockets[1]);
            if (IsOptionalFeatureError(adopted.error())) {
                std::cout << "# SKIP multishot_receive: "
                          << adopted.error().ToString() << '\n';
                return;
            }
            throw std::runtime_error(
                "multishot benchmark socket adoption failed: " +
                adopted.error().ToString());
        }

        auto stream_result = service.ReceiveMultishot(*adopted, 64u * 1024u, 64);
        if (!stream_result) {
            adopted->reset();
            (void)::close(sockets[1]);
            if (IsOptionalFeatureError(stream_result.error())) {
                std::cout << "# SKIP multishot_receive: "
                          << stream_result.error().ToString() << '\n';
                return;
            }
            throw std::runtime_error(
                "multishot benchmark setup failed: " +
                stream_result.error().ToString());
        }
        auto stream = std::move(*stream_result);

        std::barrier gate(2);
        std::atomic<bool> sender_failed{false};
        std::jthread sender([&] {
            gate.arrive_and_wait();
            if (!SendAll(sockets[1], payload.data(), payload.size()))
                sender_failed.store(true, std::memory_order_relaxed);
            (void)::shutdown(sockets[1], SHUT_WR);
        });

        std::vector<infra::Buffer> received;
        received.reserve(total_bytes / (64u * 1024u) + 8);
        std::size_t received_bytes = 0;
        std::exception_ptr stream_failure;
        const auto begin = Clock::now();
        gate.arrive_and_wait();
        while (received_bytes < total_bytes) {
            auto next = stream.Next();
            if (!next) {
                stream_failure = std::make_exception_ptr(std::runtime_error(
                    "multishot benchmark Next failed: " +
                    next.error().ToString()));
                break;
            }
            if (!next->has_value()) break;
            auto buffer = std::move(**next);
            received_bytes += buffer.Size();
            received.emplace_back(std::move(buffer));
        }
        const auto end = Clock::now();
        if (received_bytes < total_bytes)
            (void)::shutdown(sockets[1], SHUT_RDWR);
        stream.Cancel();
        sender.join();
        WaitForIdle(service);
        (void)::close(sockets[1]);
        adopted->reset();

        if (stream_failure) std::rethrow_exception(stream_failure);
        if (sender_failed.load(std::memory_order_relaxed) ||
            received_bytes != total_bytes)
            throw std::runtime_error("multishot benchmark transferred an incomplete payload");

        std::size_t position = 0;
        for (const auto& buffer : received) {
            if (position + buffer.Size() > payload.size())
                throw std::runtime_error("multishot benchmark returned excess bytes");
            if (!std::equal(buffer.View().begin(), buffer.View().end(),
                            payload.begin() + static_cast<std::ptrdiff_t>(position)))
                throw std::runtime_error("multishot benchmark payload verification failed");
            for (const auto value : buffer.View())
                checksum += std::to_integer<std::uint8_t>(value);
            position += buffer.Size();
        }
        if (position != total_bytes)
            throw std::runtime_error("multishot benchmark buffer accounting mismatch");
        const auto elapsed =
            std::chrono::duration<double, std::nano>(end - begin).count();
        samples.push_back(elapsed);
    }

    PrintSummary("socket_receive", "multishot", total_bytes, 1,
                 samples, {}, checksum);
}

struct TcpPair final {
    int sender{-1};
    int receiver{-1};
    int listener{-1};

    TcpPair() = default;
    TcpPair(const TcpPair&) = delete;
    TcpPair& operator=(const TcpPair&) = delete;
    TcpPair(TcpPair&& other) noexcept
        : sender(std::exchange(other.sender, -1)),
          receiver(std::exchange(other.receiver, -1)),
          listener(std::exchange(other.listener, -1)) {}
    TcpPair& operator=(TcpPair&& other) noexcept {
        if (this != &other) {
            Close();
            sender = std::exchange(other.sender, -1);
            receiver = std::exchange(other.receiver, -1);
            listener = std::exchange(other.listener, -1);
        }
        return *this;
    }
    ~TcpPair() { Close(); }

    void Close() noexcept {
        if (sender >= 0) (void)::close(std::exchange(sender, -1));
        if (receiver >= 0) (void)::close(std::exchange(receiver, -1));
        if (listener >= 0) (void)::close(std::exchange(listener, -1));
    }
};

TcpPair MakeTcpPair() {
    TcpPair pair;
    pair.listener = ::socket(AF_INET, SOCK_STREAM, 0);
    if (pair.listener < 0)
        throw std::runtime_error("TCP benchmark listener socket creation failed");

    int reuse = 1;
    (void)::setsockopt(pair.listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (::bind(pair.listener, reinterpret_cast<sockaddr*>(&address),
               sizeof(address)) != 0 ||
        ::listen(pair.listener, 1) != 0)
        throw std::runtime_error("TCP benchmark listener setup failed");

    socklen_t address_size = sizeof(address);
    if (::getsockname(pair.listener, reinterpret_cast<sockaddr*>(&address),
                      &address_size) != 0)
        throw std::runtime_error("TCP benchmark getsockname failed");

    pair.sender = ::socket(AF_INET, SOCK_STREAM, 0);
    if (pair.sender < 0 ||
        ::connect(pair.sender, reinterpret_cast<sockaddr*>(&address),
                  sizeof(address)) != 0)
        throw std::runtime_error("TCP benchmark client connect failed");

    pair.receiver = ::accept(pair.listener, nullptr, nullptr);
    if (pair.receiver < 0)
        throw std::runtime_error("TCP benchmark accept failed");
    (void)::close(std::exchange(pair.listener, -1));
    return pair;
}

bool RunTcpSendBenchmark(std::string_view mode, Service* service,
                         bool zero_copy) {
    const auto total_bytes = (std::min)(
        (std::max)(g_operations, std::size_t{64}) * std::size_t{8192},
        std::size_t{8u * 1024u * 1024u});
    const auto payload = MakeSocketPayload(total_bytes);
    std::vector<double> samples;
    samples.reserve(g_rounds);
    std::uint64_t checksum = 0;

    for (std::size_t round = 0; round < g_rounds; ++round) {
        infra::Buffer zero_copy_payload;
        if (zero_copy) {
            zero_copy_payload.Resize(total_bytes);
            std::copy(payload.begin(), payload.end(),
                      zero_copy_payload.MutableView().begin());
        }
        auto sockets = MakeTcpPair();
        std::shared_ptr<infra::io::NativeAsyncSocket> adopted;
        if (zero_copy) {
            auto result = service->AdoptSocket(
                static_cast<std::uintptr_t>(sockets.sender));
            if (!result) {
                if (IsOptionalFeatureError(result.error())) {
                    std::cout << "# SKIP send_zc: "
                              << result.error().ToString() << '\n';
                    return false;
                }
                throw std::runtime_error(
                    "SEND_ZC benchmark socket adoption failed: " +
                    result.error().ToString());
            }
            adopted = std::move(*result);
        }

        std::vector<std::byte> received(total_bytes);
        std::size_t received_bytes = 0;
        std::atomic<int> receive_error{0};
        std::barrier gate(2);
        std::jthread receiver([&] {
            gate.arrive_and_wait();
            while (received_bytes < total_bytes) {
                const auto count = ::recv(
                    sockets.receiver, received.data() + received_bytes,
                    total_bytes - received_bytes, 0);
                if (count < 0 && errno == EINTR) continue;
                if (count < 0) {
                    receive_error.store(errno, std::memory_order_relaxed);
                    break;
                }
                if (count == 0) break;
                received_bytes += static_cast<std::size_t>(count);
            }
        });

        bool skipped = false;
        std::string skip_reason;
        std::exception_ptr send_failure;
        const auto begin = Clock::now();
        gate.arrive_and_wait();

        try {
            if (!zero_copy) {
                if (!SendAll(sockets.sender, payload.data(), payload.size()))
                    throw std::runtime_error("TCP benchmark regular send failed");
            } else {
                auto submitted = service->SendZeroCopy(
                    adopted, std::move(zero_copy_payload));
                if (!submitted) {
                    if (IsOptionalFeatureError(submitted.error())) {
                        skipped = true;
                        skip_reason = submitted.error().ToString();
                    } else {
                        throw std::runtime_error(
                            "SEND_ZC benchmark submission failed: " +
                            submitted.error().ToString());
                    }
                } else {
                    auto sent = submitted->Get();
                    if (!sent) {
                        if (IsOptionalFeatureError(sent.error())) {
                            skipped = true;
                            skip_reason = sent.error().ToString();
                        } else {
                            throw std::runtime_error(
                                "SEND_ZC benchmark completion failed: " +
                                sent.error().ToString());
                        }
                    } else {
                        if (*sent > total_bytes)
                            throw std::runtime_error(
                                "SEND_ZC benchmark returned an invalid byte count");
                        if (*sent < total_bytes &&
                            !SendAll(sockets.sender, payload.data() + *sent,
                                     total_bytes - *sent))
                            throw std::runtime_error(
                                "SEND_ZC short-send tail fallback failed");
                    }
                }
            }
        } catch (...) {
            send_failure = std::current_exception();
        }

        (void)::shutdown(sockets.sender, SHUT_WR);
        receiver.join();
        const auto end = Clock::now();
        adopted.reset();

        if (send_failure) std::rethrow_exception(send_failure);
        if (skipped) {
            std::cout << "# SKIP send_zc: " << skip_reason << '\n';
            return false;
        }
        if (receive_error.load(std::memory_order_relaxed) != 0 ||
            received_bytes != total_bytes)
            throw std::runtime_error("TCP benchmark received an incomplete payload");

        checksum += CheckSocketPayload(
            std::span<const std::byte>(received),
            std::span<const std::byte>(payload));
        const auto elapsed =
            std::chrono::duration<double, std::nano>(end - begin).count();
        samples.push_back(elapsed);
    }

    PrintSummary("socket_send", mode, total_bytes, 1, samples, {}, checksum);
    return true;
}

void RunLinuxSocketBenchmarks() {
    RunRegularReceiveBenchmark();
    (void)RunTcpSendBenchmark("send", nullptr, false);

    Options options{};
    options.queue_depth = 128;
    options.completion_threads = 1;
    options.registered_file_count = 16;
    auto created = Service::Create(options);
    if (!created) {
        if (IsOptionalFeatureError(created.error())) {
            std::cout << "# SKIP multishot_receive and send_zc: "
                      << created.error().ToString() << '\n';
            return;
        }
        throw std::runtime_error(
            "native socket benchmark service creation failed: " +
            created.error().ToString());
    }
    auto service = std::move(*created);
    RunMultishotBenchmark(*service);
    (void)RunTcpSendBenchmark("send_zc", service.get(), true);
    const auto shutdown = service->Shutdown();
    if (!shutdown)
        throw std::runtime_error(
            "native socket benchmark shutdown failed: " +
            shutdown.error().ToString());
}

#endif

} // namespace

int main(int argc, char** argv) {
    static_assert(Clock::is_steady);

    std::string raw_samples_path;
    for (int i = 1; i < argc; ++i) {
        const std::string_view option(argv[i]);
        if (option == "--rounds" || option == "--operations" ||
            option == "--raw-samples") {
            if (++i >= argc) {
                std::cerr << "missing value for " << option << '\n';
                return 2;
            }
            const std::string_view value(argv[i]);
            if (option == "--raw-samples") {
                raw_samples_path.assign(value);
                if (raw_samples_path.empty()) {
                    std::cerr << "raw sample path must not be empty\n";
                    return 2;
                }
                continue;
            }

            std::size_t parsed = 0;
            if (!ParsePositive(value, &parsed) ||
                (option == "--rounds" && parsed > 21) ||
                (option == "--operations" && parsed > 4096)) {
                std::cerr << "invalid value for " << option << '\n';
                return 2;
            }
            if (option == "--rounds") g_rounds = parsed;
            else g_operations = parsed;
        } else {
            std::cerr << "usage: infra_native_async_io_benchmarks "
                         "[--rounds N] [--operations N] [--raw-samples FILE]\n";
            return 2;
        }
    }

    if (!raw_samples_path.empty()) {
        g_raw_samples.open(raw_samples_path);
        if (!g_raw_samples) {
            std::cerr << "failed to open raw sample file: " << raw_samples_path << '\n';
            return 2;
        }
        g_raw_samples << "workload,mode,payload_bytes,round,ns_op,process_cpu_pct\n";
    }

#if defined(__clang__)
    constexpr std::string_view compiler = "Clang " __clang_version__;
#elif defined(__GNUC__)
    constexpr std::string_view compiler = "GCC " __VERSION__;
#elif defined(_MSC_VER)
    constexpr std::string_view compiler = "MSVC";
#else
    constexpr std::string_view compiler = "unknown";
#endif

#if defined(_WIN64) || defined(__x86_64__)
    constexpr std::string_view architecture = "x86_64";
#elif defined(_M_ARM64) || defined(__aarch64__)
    constexpr std::string_view architecture = "arm64";
#else
    constexpr std::string_view architecture = "unknown";
#endif

    std::cout << "# compiler=" << compiler
              << ",cxx=23,architecture=" << architecture
              << ",hardware_threads=" << std::thread::hardware_concurrency()
              << ",clock=steady_clock,queue_depth_sweep=32/64/128/256"
              << ",rounds=" << g_rounds << ",operations=" << g_operations << '\n';
#if defined(__linux__)
    std::cout << "# socket_queue_depth=128,socket_path=loopback_or_socketpair"
              << ",cpu_metric=process_clock_excludes_io_uring_kernel_sqpoll_thread\n";
#else
    std::cout << "# completion_threads=2,IOCP_batch_sizes=1/8/32/128/256"
              << ",cpu_metric=process_clock\n";
#endif
    std::cout << "workload,mode,payload_bytes,operations,rounds,median_ns_op,"
                 "p95_ns_op,operations_per_second,mib_per_second,process_cpu_pct,checksum\n";

    try {
#if defined(__linux__)
        struct Mode final {
            std::string_view name;
            bool registered_buffers;
            bool fixed_files;
            bool sqpoll;
            bool optional;
        };
        constexpr std::array<Mode, 5> modes{{
            {"io_uring_plain", false, false, false, false},
            {"registered_buffers", true, false, false, true},
            {"fixed_files", false, true, false, true},
            {"registered_buffers_fixed_files", true, true, false, true},
            {"sqpoll_fixed_files", false, true, true, true},
        }};

        for (const std::size_t queue_depth : kQueueDepthSweep) {
            for (const auto& mode : modes) {
                Options options{};
                options.queue_depth = queue_depth;
                options.completion_threads = 1;
                if (mode.registered_buffers) {
                    options.registered_buffer_count = queue_depth;
                    options.registered_buffer_size = kRegisteredBufferSize;
                }
                if (mode.fixed_files) options.registered_file_count = 16;
                if (mode.sqpoll) {
                    options.sqpoll = true;
                    options.sqpoll_idle_ms = 1000;
                }
                const std::string mode_name =
                    std::string(mode.name) + "_q" + std::to_string(queue_depth);
                (void)RunFileMode(
                    mode_name, queue_depth, options, mode.optional);
            }
        }

        RunLinuxSocketBenchmarks();
#else
        for (const std::size_t queue_depth : kQueueDepthSweep) {
            for (const std::size_t batch_size : {1u, 8u, 32u, 128u, 256u}) {
                Options options{};
                options.queue_depth = queue_depth;
                options.completion_threads = 2;
                options.completion_batch_size = batch_size;
                const std::string mode_name =
                    "iocp_batch_" + std::to_string(batch_size) +
                    "_q" + std::to_string(queue_depth);
                (void)RunFileMode(mode_name, queue_depth, options, false);
            }
        }
#endif
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "infra_native_async_io_benchmarks: "
                  << exception.what() << '\n';
        return 1;
    }
}
