// ============================================================================
// 文件: tests/soak/tcp_engine_soak.cpp
// 职责: TcpEngine 长时稳定性。持续回显，不定时复位、立即断开、背压、半关闭、
//       回调异常和 queue_full，并记录吞吐、延迟、连接数和描述符。
// 不进入默认 ctest。示例:
//   g++ -std=c++23 -O2 -g -I include tests/soak/tcp_engine_soak.cpp
//       src/platform/net/tcp_engine.cpp -pthread -o tcp_engine_soak
//   ./tcp_engine_soak 3600 /tmp/tcp_engine_soak.log
// ============================================================================

#include "infra/net/tcp_engine.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {

using Clock = std::chrono::steady_clock;
using Socket =
#if defined(_WIN32)
    SOCKET;
constexpr Socket kInvalid = INVALID_SOCKET;
#else
    int;
constexpr Socket kInvalid = -1;
#endif

constexpr int kMaxConnections = 64;
constexpr int kPersistent = 12;
constexpr int kFaultThreads = 4;
constexpr std::uint64_t kLatencyEdgesUs[] = {50, 100, 250, 500, 1000, 2000, 5000, 10000, 50000, 100000, 500000};
constexpr int kLatencyBuckets = 12;

struct Shared {
    infra::net::TcpEngine* engine = nullptr;
    std::atomic<bool> stop{false};
    std::atomic<bool> failed{false};
    std::atomic<const char*> why{nullptr};
    std::atomic<std::uint64_t> echo_ok{0};
    std::atomic<std::uint64_t> echo_bytes{0};
    std::atomic<std::uint64_t> echo_fail{0};
    std::atomic<std::uint64_t> mismatch{0};
    std::atomic<std::uint64_t> rst{0};
    std::atomic<std::uint64_t> abort_close{0};
    std::atomic<std::uint64_t> pressure{0};
    std::atomic<std::uint64_t> half_ok{0};
    std::atomic<std::uint64_t> half_bad{0};
    std::atomic<std::uint64_t> half_transport{0};
    std::atomic<std::uint64_t> throws_sent{0};
    std::atomic<std::uint64_t> qfull_ok{0};
    std::atomic<std::uint64_t> qfull_bad{0};
    std::atomic<std::uint64_t> refused_ok{0};
    std::atomic<std::uint64_t> refused_bad{0};
    std::atomic<std::uint64_t> dial_fail{0};
    std::atomic<std::uint64_t> latency_sum_us{0};
    std::atomic<std::uint64_t> latency_max_us{0};
    std::atomic<std::uint64_t> hist[kLatencyBuckets]{};
    std::atomic<int> max_conns{0};
    std::atomic<int> max_fds{0};
    std::atomic<int> want_refused{0};
    std::uint16_t port = 0;
    std::uint16_t refused_port = 0;
};

struct Sample {
    double seconds = 0;
    bool storm = false;
    std::uint64_t echo_ok = 0;
    std::uint64_t echo_fail = 0;
    std::uint64_t echo_bytes = 0;
    std::uint64_t mismatch = 0;
    std::uint64_t faults = 0;
    std::uint64_t latency_sum_us = 0;
    std::uint64_t latency_n = 0;
    std::uint64_t latency_max_us = 0;
    int conns = 0;
    int fds = 0;
    std::uint64_t queue_full = 0;
    std::uint64_t exceptions = 0;
    std::uint64_t dropped = 0;
};

struct Rng {
    std::uint32_t state;
    explicit Rng(std::uint32_t seed) : state(seed * 0x9E3779B9u + 1u) {}
    std::uint32_t Next() {
        state = state * 1664525u + 1013904223u;
        return state;
    }
};

void Fail(Shared& shared, const char* why) {
    const char* expected = nullptr;
    shared.why.compare_exchange_strong(expected, why, std::memory_order_relaxed);
    shared.failed.store(true, std::memory_order_relaxed);
    shared.stop.store(true, std::memory_order_relaxed);
}

void CloseSocket(Socket socket) {
    if (socket == kInvalid) return;
#if defined(_WIN32)
    closesocket(socket);
#else
    ::close(socket);
#endif
}

struct Closer {
    Socket fd = kInvalid;
    ~Closer() { CloseSocket(fd); }
    void Release() { fd = kInvalid; }
};

void ResetPeer(Socket socket) {
    if (socket == kInvalid) return;
    linger lin{};
    lin.l_onoff = 1;
    lin.l_linger = 0;
#if defined(_WIN32)
    setsockopt(socket, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&lin), sizeof(lin));
#else
    setsockopt(socket, SOL_SOCKET, SO_LINGER, &lin, sizeof(lin));
#endif
    CloseSocket(socket);
}

int CountDescriptors() {
#if defined(_WIN32)
    DWORD count = 0;
    if (!GetProcessHandleCount(GetCurrentProcess(), &count)) return -1;
    return static_cast<int>(count);
#else
    DIR* dir = opendir("/proc/self/fd");
    if (dir == nullptr) return -1;
    int count = 0;
    while (readdir(dir) != nullptr) ++count;
    closedir(dir);
    return count - 2;
#endif
}

infra::net::Ipv4Address Loopback(std::uint16_t port) {
    infra::net::Ipv4Address address;
    address.octets[0] = 127;
    address.octets[3] = 1;
    address.port = port;
    return address;
}

void SetBlocking(Socket socket, bool blocking) {
#if defined(_WIN32)
    u_long mode = blocking ? 0UL : 1UL;
    ioctlsocket(socket, FIONBIO, &mode);
#else
    int flags = fcntl(socket, F_GETFL, 0);
    if (flags < 0) return;
    if (blocking) flags &= ~O_NONBLOCK;
    else flags |= O_NONBLOCK;
    fcntl(socket, F_SETFL, flags);
#endif
}

void SetTimeout(Socket socket) {
#if defined(_WIN32)
    const DWORD ms = 2000;
    setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&ms), sizeof(ms));
    setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&ms), sizeof(ms));
#else
    timeval tv{};
    tv.tv_sec = 2;
    setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
    const int on = 1;
#if defined(_WIN32)
    setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&on), sizeof(on));
#else
    setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
#endif
}

Socket Dial(std::uint16_t port, int recv_buffer) {
#if defined(_WIN32)
    const Socket fd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
#else
    const Socket fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
#endif
    if (fd == kInvalid) return kInvalid;
    if (recv_buffer > 0) {
#if defined(_WIN32)
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&recv_buffer), sizeof(recv_buffer));
#else
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &recv_buffer, sizeof(recv_buffer));
#endif
    }
    SetBlocking(fd, false);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const int rc = ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
#if defined(_WIN32)
    const bool pending = rc != 0 && WSAGetLastError() == WSAEWOULDBLOCK;
#else
    const bool pending = rc != 0 && errno == EINPROGRESS;
#endif
    if (rc != 0 && !pending) {
        CloseSocket(fd);
        return kInvalid;
    }
    if (pending) {
        fd_set write_set;
        FD_ZERO(&write_set);
        FD_SET(fd, &write_set);
        timeval tv{};
        tv.tv_sec = 1;
        const int selected =
#if defined(_WIN32)
            select(0, nullptr, &write_set, nullptr, &tv);
#else
            select(static_cast<int>(fd) + 1, nullptr, &write_set, nullptr, &tv);
#endif
        int err = 0;
        socklen_t len = sizeof(err);
        if (selected <= 0 ||
            getsockopt(fd, SOL_SOCKET, SO_ERROR,
#if defined(_WIN32)
                       reinterpret_cast<char*>(&err),
#else
                       &err,
#endif
                       &len) != 0 ||
            err != 0) {
            CloseSocket(fd);
            return kInvalid;
        }
    }
    SetBlocking(fd, true);
    SetTimeout(fd);
    return fd;
}

bool SendAll(Socket fd, const std::byte* data, std::size_t size) {
    std::size_t sent = 0;
    while (sent < size) {
#if defined(_WIN32)
        const int n = ::send(fd, reinterpret_cast<const char*>(data + sent), static_cast<int>(size - sent), 0);
        if (n == SOCKET_ERROR || n == 0) return false;
#else
        const ssize_t n = ::send(fd, data + sent, size - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
#endif
        sent += static_cast<std::size_t>(n);
    }
    return true;
}

bool RecvExact(Socket fd, std::byte* data, std::size_t size) {
    std::size_t got = 0;
    while (got < size) {
#if defined(_WIN32)
        const int n = ::recv(fd, reinterpret_cast<char*>(data + got), static_cast<int>(size - got), 0);
        if (n == SOCKET_ERROR || n == 0) return false;
#else
        const ssize_t n = ::recv(fd, data + got, size - got, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
#endif
        got += static_cast<std::size_t>(n);
    }
    return true;
}

int RecvSome(Socket fd, std::byte* data, std::size_t size) {
#if defined(_WIN32)
    return ::recv(fd, reinterpret_cast<char*>(data), static_cast<int>(size), 0);
#else
    for (;;) {
        const ssize_t n = ::recv(fd, data, size, 0);
        if (n < 0 && errno == EINTR) continue;
        return static_cast<int>(n);
    }
#endif
}

Socket BindWithoutListen() {
#if defined(_WIN32)
    const Socket fd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
#else
    const Socket fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
#endif
    if (fd == kInvalid) return kInvalid;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        CloseSocket(fd);
        return kInvalid;
    }
    return fd;
}

std::uint16_t SocketPort(Socket fd) {
    sockaddr_in addr{};
    socklen_t len = sizeof(addr);
    if (getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) return 0;
    return ntohs(addr.sin_port);
}

void FillPayload(std::byte* data, std::size_t size, std::uint32_t seed) {
    std::uint32_t state = seed * 0x9E3779B9u + 1u;
    if (size > 0) data[0] = std::byte{0x7A};
    for (std::size_t i = 1; i < size; ++i) {
        state = state * 1664525u + 1013904223u;
        data[i] = static_cast<std::byte>(state >> 24);
    }
}

void NoteLatency(Shared& shared, std::uint64_t us) {
    shared.latency_sum_us.fetch_add(us, std::memory_order_relaxed);
    std::uint64_t prev = shared.latency_max_us.load(std::memory_order_relaxed);
    while (us > prev &&
           !shared.latency_max_us.compare_exchange_weak(prev, us, std::memory_order_relaxed)) {
    }
    int bucket = 0;
    while (bucket < kLatencyBuckets - 1 && us >= kLatencyEdgesUs[bucket]) ++bucket;
    shared.hist[bucket].fetch_add(1, std::memory_order_relaxed);
}

bool EchoOnce(Shared& shared, Socket fd, std::uint32_t seed, std::size_t size) {
    std::vector<std::byte> payload(size);
    std::vector<std::byte> back(size);
    FillPayload(payload.data(), size, seed);
    const auto started = Clock::now();
    if (!SendAll(fd, payload.data(), size) || !RecvExact(fd, back.data(), size)) return false;
    if (std::memcmp(payload.data(), back.data(), size) != 0) {
        shared.mismatch.fetch_add(1, std::memory_order_relaxed);
        Fail(shared, "echo mismatch");
        return false;
    }
    const auto us = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - started).count());
    NoteLatency(shared, us);
    shared.echo_ok.fetch_add(1, std::memory_order_relaxed);
    shared.echo_bytes.fetch_add(size, std::memory_order_relaxed);
    return true;
}

void MaybeRefuse(Shared& shared) {
    if (shared.want_refused.exchange(0, std::memory_order_relaxed) != 1) return;
    const auto status = shared.engine->Connect(
        Loopback(shared.refused_port),
        [](void* user, infra::Result<infra::net::Connection> result) {
            auto* shared = static_cast<Shared*>(user);
            if (!result && (result.error().code == infra::Errc::io_error ||
                            result.error().code == infra::Errc::cancelled)) {
                shared->refused_ok.fetch_add(1, std::memory_order_relaxed);
            } else {
                shared->refused_bad.fetch_add(1, std::memory_order_relaxed);
                Fail(*shared, "refused connect was not io_error");
            }
        },
        &shared);
    if (!status) {
        shared.refused_bad.fetch_add(1, std::memory_order_relaxed);
        Fail(shared, "refused connect was not submitted");
    }
}

void OnRead(void* user, infra::net::Connection connection, infra::ByteView bytes) {
    auto* shared = static_cast<Shared*>(user);
    if (bytes.empty()) return;
    MaybeRefuse(*shared);
    if (bytes[0] == std::byte{0xEE}) throw std::runtime_error("soak read");
    if (bytes[0] == std::byte{0x51}) {
        bool ok = true;
        for (int i = 0; i < 4; ++i) {
            infra::Buffer part(64);
            std::memset(part.MutableView().data(), i + 1, part.Size());
            const auto status = shared->engine->Write(connection, part);
            if (!status) {
                if (status.error().code == infra::Errc::closed) return;
                ok = false;
            }
        }
        infra::Buffer extra(64);
        std::memset(extra.MutableView().data(), 0xAB, extra.Size());
        const auto denied = shared->engine->Write(connection, extra);
        ok = ok && !denied && denied.error().code == infra::Errc::queue_full && extra.Size() == 64 &&
             extra.MutableView()[0] == std::byte{0xAB};
        if (ok) shared->qfull_ok.fetch_add(1, std::memory_order_relaxed);
        else {
            shared->qfull_bad.fetch_add(1, std::memory_order_relaxed);
            Fail(*shared, "queue_full changed the caller buffer");
        }
        return;
    }
    if (bytes[0] == std::byte{0xE1}) {
        infra::Buffer out(bytes.size());
        std::memcpy(out.MutableView().data(), bytes.data(), bytes.size());
        (void)shared->engine->Write(connection, out);
        (void)shared->engine->ShutdownWrite(connection);
        return;
    }
    if (bytes[0] == std::byte{0xE2}) {
        infra::Buffer kept(bytes.size());
        std::memcpy(kept.MutableView().data(), bytes.data(), bytes.size());
        const auto denied = shared->engine->Write(connection, kept);
        if (!denied && denied.error().code == infra::Errc::closed && kept.Size() == bytes.size()) {
            shared->half_ok.fetch_add(1, std::memory_order_relaxed);
        } else {
            shared->half_bad.fetch_add(1, std::memory_order_relaxed);
            Fail(*shared, "write after shutdown took the buffer or stayed open");
        }
        return;
    }
    infra::Buffer out(bytes.size());
    std::memcpy(out.MutableView().data(), bytes.data(), bytes.size());
    (void)shared->engine->Write(connection, out);
}

void PersistentLoop(Shared& shared, int id) {
    Rng rng(static_cast<std::uint32_t>(id * 97 + 11));
    std::uint32_t seed = static_cast<std::uint32_t>(id * 1000 + 1);
    while (!shared.stop.load(std::memory_order_relaxed)) {
        Closer held;
        held.fd = Dial(shared.port, 0);
        if (held.fd == kInvalid) {
            shared.dial_fail.fetch_add(1, std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }
        int messages = 0;
        while (!shared.stop.load(std::memory_order_relaxed)) {
            if (++messages > 64 && (rng.Next() % 32u) == 0u) {
                ResetPeer(held.fd);
                held.fd = kInvalid;
                shared.rst.fetch_add(1, std::memory_order_relaxed);
                break;
            }
            const std::size_t size = 128u + static_cast<std::size_t>(rng.Next() % 8u) * 128u;
            if (!EchoOnce(shared, held.fd, seed++, size)) {
                if (!shared.failed.load(std::memory_order_relaxed)) {
                    shared.echo_fail.fetch_add(1, std::memory_order_relaxed);
                }
                break;
            }
        }
    }
}

void FaultLoop(Shared& shared, int id) {
    Rng rng(static_cast<std::uint32_t>(id * 193 + 17));
    const auto origin = Clock::now();
    while (!shared.stop.load(std::memory_order_relaxed)) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - origin).count();
        const bool storm = elapsed % 60 < 10;
        const std::uint32_t roll = rng.Next() % 100u;
        const std::uint32_t kind = storm ? (roll % 5u) : (roll < 15u ? roll % 5u : 5u);
        Closer held;
        held.fd = Dial(shared.port, kind == 2u ? 4096 : 0);
        if (held.fd == kInvalid) {
            shared.dial_fail.fetch_add(1, std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }
        if (!storm && kind == 5u) {
            if (!EchoOnce(shared, held.fd, rng.Next(), 256) &&
                !shared.failed.load(std::memory_order_relaxed)) {
                shared.echo_fail.fetch_add(1, std::memory_order_relaxed);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }
        if (kind == 0u) {
            const std::byte junk[128]{};
            (void)SendAll(held.fd, junk, sizeof(junk));
            ResetPeer(held.fd);
            held.fd = kInvalid;
            shared.rst.fetch_add(1, std::memory_order_relaxed);
        } else if (kind == 1u) {
            shared.abort_close.fetch_add(1, std::memory_order_relaxed);
        } else if (kind == 2u) {
            std::vector<std::byte> blob(32 * 1024, std::byte{0x5C});
            (void)SendAll(held.fd, blob.data(), blob.size());
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            ResetPeer(held.fd);
            held.fd = kInvalid;
            shared.pressure.fetch_add(1, std::memory_order_relaxed);
        } else if (kind == 3u) {
            const std::byte head{0xE1};
            std::byte echoed{};
            if (SendAll(held.fd, &head, 1) && RecvExact(held.fd, &echoed, 1) && echoed == head &&
                RecvSome(held.fd, &echoed, 1) == 0) {
                const std::byte tail[4]{std::byte{0xE2}, std::byte{1}, std::byte{2}, std::byte{3}};
                (void)SendAll(held.fd, tail, sizeof(tail));
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
            } else {
                shared.half_transport.fetch_add(1, std::memory_order_relaxed);
            }
        } else if (kind == 4u) {
            if ((rng.Next() % 2u) == 0u) {
                const std::byte boom{0xEE};
                (void)SendAll(held.fd, &boom, 1);
                shared.throws_sent.fetch_add(1, std::memory_order_relaxed);
                std::byte back{};
                if (RecvExact(held.fd, &back, 1)) Fail(shared, "exception payload was echoed");
            } else {
                const std::byte marker{0x51};
                (void)SendAll(held.fd, &marker, 1);
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
            }
        }
        if (!storm) std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
}

std::string Percentile(const Shared& shared, int pct) {
    std::uint64_t total = 0;
    std::uint64_t counts[kLatencyBuckets];
    for (int i = 0; i < kLatencyBuckets; ++i) {
        counts[i] = shared.hist[i].load(std::memory_order_relaxed);
        total += counts[i];
    }
    if (total == 0) return "n/a";
    const std::uint64_t target = std::max<std::uint64_t>(1, total * static_cast<std::uint64_t>(pct) / 100u);
    std::uint64_t seen = 0;
    for (int i = 0; i < kLatencyBuckets; ++i) {
        seen += counts[i];
        if (seen >= target) {
            const std::uint64_t upper = i == 0 ? kLatencyEdgesUs[0] : (i == kLatencyBuckets - 1 ? 0 : kLatencyEdgesUs[i]);
            if (i == kLatencyBuckets - 1) return ">" + std::to_string(kLatencyEdgesUs[kLatencyBuckets - 2]) + "us";
            const std::uint64_t lower = i == 0 ? 0 : kLatencyEdgesUs[i - 1];
            return std::to_string(lower) + "-" + std::to_string(upper) + "us";
        }
    }
    return "n/a";
}

double MeanUs(std::uint64_t sum, std::uint64_t n) {
    if (n == 0) return 0;
    return static_cast<double>(sum) / static_cast<double>(n);
}

void LogLine(std::ostream& log, const std::string& line) {
    std::cout << line << '\n' << std::flush;
    log << line << '\n' << std::flush;
}

int Run(unsigned seconds, const std::string& log_path) {
#if defined(_WIN32)
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return 1;
#endif
    const int baseline = CountDescriptors();
    const Socket refused = BindWithoutListen();
    if (refused == kInvalid || baseline < 0) {
        std::cerr << "soak setup failed\n";
        return 1;
    }
    Shared shared;
    shared.refused_port = SocketPort(refused);

    infra::net::TcpEngineOptions options;
    options.max_connections = kMaxConnections;
    options.read_buffer_bytes = 4096;
    options.accept_batch = 16;
    options.max_queued_buffers = 4;
    options.max_queued_bytes = 1024ull * 1024ull;
    options.write_timeout_ms = 5000;
    options.idle_timeout_ms = 15000;
    auto created = infra::net::TcpEngine::Create(options);
    if (!created) {
        std::cerr << "create failed\n";
        CloseSocket(refused);
        return 1;
    }
    auto engine = std::move(*created);
    shared.engine = engine.get();
    if (!engine->SetReadHandler(&OnRead, &shared) ||
        !engine->SetCloseHandler([](void*, infra::net::Connection, const infra::Error&) {}, nullptr)) {
        std::cerr << "handler setup failed\n";
        return 1;
    }
    const auto bound = engine->Listen(Loopback(0), [](void*, infra::net::Connection) {}, nullptr);
    if (!bound) {
        std::cerr << "listen failed\n";
        return 1;
    }
    shared.port = bound->port;

    std::atomic<bool> run_ok{false};
    std::thread runner([&] {
        const auto status = engine->Run();
        run_ok.store(static_cast<bool>(status), std::memory_order_relaxed);
    });

    std::vector<std::thread> workers;
    workers.reserve(static_cast<std::size_t>(kPersistent + kFaultThreads));
    for (int i = 0; i < kPersistent; ++i) workers.emplace_back([&shared, i] { PersistentLoop(shared, i); });
    for (int i = 0; i < kFaultThreads; ++i) workers.emplace_back([&shared, i] { FaultLoop(shared, i); });

    std::ofstream log(log_path);
    const auto started = Clock::now();
    LogLine(log, "start seconds=" + std::to_string(seconds) + " port=" + std::to_string(shared.port) +
                     " max_connections=" + std::to_string(kMaxConnections) +
                     " persistent=" + std::to_string(kPersistent) + " fault_threads=" + std::to_string(kFaultThreads) +
                     " fds=" + std::to_string(baseline));

    std::vector<Sample> samples;
    Sample previous;
    auto next_log = started + std::chrono::seconds(10);
    while (!shared.failed.load(std::memory_order_relaxed)) {
        const auto now = Clock::now();
        if (now >= started + std::chrono::seconds(seconds)) break;
        std::this_thread::sleep_for(std::chrono::seconds(1));
        const auto stats = engine->Stats();
        const int fds = CountDescriptors();
        const int conns = static_cast<int>(stats.connections);
        int prev_conns = shared.max_conns.load(std::memory_order_relaxed);
        while (conns > prev_conns &&
               !shared.max_conns.compare_exchange_weak(prev_conns, conns, std::memory_order_relaxed)) {
        }
        int prev_fds = shared.max_fds.load(std::memory_order_relaxed);
        while (fds > prev_fds && !shared.max_fds.compare_exchange_weak(prev_fds, fds, std::memory_order_relaxed)) {
        }
        if (conns > kMaxConnections) Fail(shared, "connections exceeded max_connections");
        if (fds < 0 || fds > baseline + 400) Fail(shared, "descriptor count left the ceiling");
        if (Clock::now() < next_log) continue;
        next_log += std::chrono::seconds(10);
        shared.want_refused.store(1, std::memory_order_relaxed);
        const double t = std::chrono::duration<double>(Clock::now() - started).count();
        const auto mark = static_cast<long long>(t >= 10.0 ? t - 10.0 : 0.0);
        const bool storm = mark % 60 < 10;
        Sample sample;
        sample.seconds = t;
        sample.storm = storm;
        sample.echo_ok = shared.echo_ok.load(std::memory_order_relaxed);
        sample.echo_fail = shared.echo_fail.load(std::memory_order_relaxed);
        sample.echo_bytes = shared.echo_bytes.load(std::memory_order_relaxed);
        sample.mismatch = shared.mismatch.load(std::memory_order_relaxed);
        sample.faults = shared.rst.load(std::memory_order_relaxed) + shared.abort_close.load(std::memory_order_relaxed) +
                        shared.pressure.load(std::memory_order_relaxed);
        sample.latency_sum_us = shared.latency_sum_us.load(std::memory_order_relaxed);
        sample.latency_n = sample.echo_ok;
        sample.latency_max_us = shared.latency_max_us.load(std::memory_order_relaxed);
        sample.conns = conns;
        sample.fds = fds;
        sample.queue_full = stats.queue_full;
        sample.exceptions = stats.callback_exceptions;
        sample.dropped = stats.dropped_accepts;
        const std::uint64_t d_ok = sample.echo_ok - previous.echo_ok;
        const std::uint64_t d_bytes = sample.echo_bytes - previous.echo_bytes;
        const std::uint64_t d_sum = sample.latency_sum_us - previous.latency_sum_us;
        const std::uint64_t d_fail = sample.echo_fail - previous.echo_fail;
        const std::uint64_t d_faults = sample.faults - previous.faults;
        LogLine(log, "t=" + std::to_string(static_cast<int>(t)) + " storm=" + std::to_string(storm ? 1 : 0) +
                         " echo_d=" + std::to_string(d_ok) + " fail_d=" + std::to_string(d_fail) +
                         " bytes_d=" + std::to_string(d_bytes) + " mean_us=" + std::to_string(static_cast<int>(MeanUs(d_sum, d_ok))) +
                         " faults_d=" + std::to_string(d_faults) + " conns=" + std::to_string(conns) +
                         " fds=" + std::to_string(fds) + " qfull=" + std::to_string(sample.queue_full) +
                         " ex=" + std::to_string(sample.exceptions) + " dropped=" + std::to_string(sample.dropped) +
                         " mismatch=" + std::to_string(sample.mismatch));
        samples.push_back(sample);
        previous = sample;
    }

    shared.stop.store(true, std::memory_order_relaxed);
    for (auto& worker : workers) worker.join();
    engine->Stop();
    runner.join();

    const auto stats = engine->Stats();
    const bool run_clean = run_ok.load(std::memory_order_relaxed);
    const auto connections = stats.connections;
    engine.reset();
    CloseSocket(refused);
    log.close();
    const int end_fds = CountDescriptors();
    log.open(log_path, std::ios::app);

    const bool fd_ok = end_fds == baseline;
    const bool conn_ok = connections == 0;
    const bool mismatch_ok = shared.mismatch.load(std::memory_order_relaxed) == 0;
    const bool contract_ok = shared.qfull_bad.load(std::memory_order_relaxed) == 0 &&
                             shared.half_bad.load(std::memory_order_relaxed) == 0 &&
                             shared.refused_bad.load(std::memory_order_relaxed) == 0;
    const bool alive_ok = run_clean && !shared.failed.load(std::memory_order_relaxed);
    const bool pass = fd_ok && conn_ok && mismatch_ok && contract_ok && alive_ok;

    auto mean_of = [](auto begin, auto end, auto pick) {
        double sum = 0;
        int n = 0;
        for (auto it = begin; it != end; ++it) {
            const double value = pick(*it);
            if (value < 0) continue;
            sum += value;
            ++n;
        }
        return n == 0 ? 0.0 : sum / n;
    };
    auto interval_mean = [](const Sample& now, const Sample& prev) {
        const auto n = now.echo_ok - prev.echo_ok;
        if (n == 0) return -1.0;
        return static_cast<double>(now.latency_sum_us - prev.latency_sum_us) / static_cast<double>(n);
    };
    auto interval_bytes = [](const Sample& now, const Sample& prev) {
        return static_cast<double>(now.echo_bytes - prev.echo_bytes);
    };

    double steady_us = 0;
    double storm_us = 0;
    double steady_bytes = 0;
    double storm_bytes = 0;
    int steady_n = 0;
    int storm_n = 0;
    Sample zero;
    for (std::size_t i = 0; i < samples.size(); ++i) {
        const Sample& prev = i == 0 ? zero : samples[i - 1];
        const double us = interval_mean(samples[i], prev);
        const double bytes = interval_bytes(samples[i], prev);
        if (us < 0) continue;
        if (samples[i].storm) {
            storm_us += us;
            storm_bytes += bytes;
            ++storm_n;
        } else {
            steady_us += us;
            steady_bytes += bytes;
            ++steady_n;
        }
    }
    const int quarter = static_cast<int>(samples.size() / 4);
    double early_us = 0;
    double late_us = 0;
    double early_bytes = 0;
    double late_bytes = 0;
    if (quarter > 1) {
        early_us = mean_of(samples.begin() + 1, samples.begin() + quarter,
                           [&](const Sample& sample) {
                               const auto index = static_cast<std::size_t>(&sample - samples.data());
                               return interval_mean(sample, samples[index - 1]);
                           });
        early_bytes = mean_of(samples.begin() + 1, samples.begin() + quarter, [&](const Sample& sample) {
            const auto index = static_cast<std::size_t>(&sample - samples.data());
            return interval_bytes(sample, samples[index - 1]);
        });
        late_us = mean_of(samples.end() - quarter, samples.end(), [&](const Sample& sample) {
            const auto index = static_cast<std::size_t>(&sample - samples.data());
            return interval_mean(sample, samples[index - 1]);
        });
        late_bytes = mean_of(samples.end() - quarter, samples.end(), [&](const Sample& sample) {
            const auto index = static_cast<std::size_t>(&sample - samples.data());
            return interval_bytes(sample, samples[index - 1]);
        });
    }

    const std::uint64_t ok = shared.echo_ok.load(std::memory_order_relaxed);
    LogLine(log, std::string("result ") + (pass ? "PASS" : "FAIL") +
                     (shared.why.load(std::memory_order_relaxed) != nullptr
                          ? std::string(" why=") + shared.why.load(std::memory_order_relaxed)
                          : std::string()));
    LogLine(log, "echo_ok=" + std::to_string(ok) + " echo_fail=" + std::to_string(shared.echo_fail.load()) +
                     " mismatch=" + std::to_string(shared.mismatch.load()) +
                     " bytes=" + std::to_string(shared.echo_bytes.load()) +
                     " mean_us=" + std::to_string(static_cast<int>(MeanUs(shared.latency_sum_us.load(), ok))) +
                     " max_us=" + std::to_string(shared.latency_max_us.load()) + " p50=" + Percentile(shared, 50) +
                     " p99=" + Percentile(shared, 99));
    LogLine(log, "rst=" + std::to_string(shared.rst.load()) + " abort=" + std::to_string(shared.abort_close.load()) +
                     " pressure=" + std::to_string(shared.pressure.load()) +
                     " half_ok=" + std::to_string(shared.half_ok.load()) +
                     " half_bad=" + std::to_string(shared.half_bad.load()) +
                     " half_transport=" + std::to_string(shared.half_transport.load()) +
                     " throws=" + std::to_string(shared.throws_sent.load()) +
                     " exceptions=" + std::to_string(stats.callback_exceptions) +
                     " qfull_ok=" + std::to_string(shared.qfull_ok.load()) +
                     " qfull_bad=" + std::to_string(shared.qfull_bad.load()) +
                     " qfull_stat=" + std::to_string(stats.queue_full) +
                     " refused_ok=" + std::to_string(shared.refused_ok.load()) +
                     " refused_bad=" + std::to_string(shared.refused_bad.load()) +
                     " dial_fail=" + std::to_string(shared.dial_fail.load()) +
                     " dropped=" + std::to_string(stats.dropped_accepts));
    LogLine(log, "fds_base=" + std::to_string(baseline) + " fds_end=" + std::to_string(end_fds) +
                     " fds_max=" + std::to_string(shared.max_fds.load()) +
                     " conns_end=" + std::to_string(connections) +
                     " conns_max=" + std::to_string(shared.max_conns.load()) +
                     " run_ok=" + std::to_string(run_clean ? 1 : 0));
    LogLine(log, "steady_mean_us=" + std::to_string(steady_n == 0 ? 0 : static_cast<int>(steady_us / steady_n)) +
                     " storm_mean_us=" + std::to_string(storm_n == 0 ? 0 : static_cast<int>(storm_us / storm_n)) +
                     " steady_bytes_per_10s=" +
                     std::to_string(steady_n == 0 ? 0 : static_cast<int>(steady_bytes / steady_n)) +
                     " storm_bytes_per_10s=" +
                     std::to_string(storm_n == 0 ? 0 : static_cast<int>(storm_bytes / storm_n)) +
                     " early_mean_us=" + std::to_string(static_cast<int>(early_us)) +
                     " late_mean_us=" + std::to_string(static_cast<int>(late_us)) +
                     " early_bytes_per_10s=" + std::to_string(static_cast<int>(early_bytes)) +
                     " late_bytes_per_10s=" + std::to_string(static_cast<int>(late_bytes)));
    for (int i = 0; i < kLatencyBuckets; ++i) {
        LogLine(log, "hist" + std::to_string(i) + "=" + std::to_string(shared.hist[i].load()));
    }
    return pass ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
    unsigned seconds = 3600;
    std::string log_path = "/workspace/artifacts/tcp_engine_soak.log";
    if (argc > 1) {
        try {
            seconds = static_cast<unsigned>(std::stoul(argv[1]));
        } catch (...) {
            std::cerr << "usage: tcp_engine_soak [seconds] [log]\n";
            return 2;
        }
    }
    if (argc > 2) log_path = argv[2];
    if (seconds == 0 || seconds > 24u * 60u * 60u) return 2;
    try {
        return Run(seconds, log_path);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
