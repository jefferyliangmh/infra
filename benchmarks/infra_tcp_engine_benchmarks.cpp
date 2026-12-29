// 记录 infra.net 的回环矩阵。21 轮，只要求列存在、数值为正、收发 XXH64 一致。
// 不设跨机器的绝对吞吐门槛。慢于同进程阻塞回环时只打印说明，不作为失败。

#include "infra/hash/xxh64.hpp"
#include "infra/net/tcp_engine.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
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
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#endif

namespace {

using infra::Buffer;
using infra::ByteView;
using infra::net::Connection;
using infra::net::Ipv4Address;
using infra::net::TcpEngine;
using infra::net::TcpEngineOptions;
using Clock = std::chrono::steady_clock;

#if defined(_WIN32)
using Socket = SOCKET;
constexpr Socket kInvalid = INVALID_SOCKET;
#else
using Socket = int;
constexpr Socket kInvalid = -1;
#endif

struct Usage {
    double wall_ns = 0;
    double cpu_ns = 0;
};

Usage Sample() {
    Usage usage;
#if defined(_WIN32)
    LARGE_INTEGER counter{};
    LARGE_INTEGER freq{};
    QueryPerformanceCounter(&counter);
    QueryPerformanceFrequency(&freq);
    usage.wall_ns = static_cast<double>(counter.QuadPart) * 1e9 / static_cast<double>(freq.QuadPart);
    FILETIME create{};
    FILETIME exit_time{};
    FILETIME kernel{};
    FILETIME user{};
    GetProcessTimes(GetCurrentProcess(), &create, &exit_time, &kernel, &user);
    ULARGE_INTEGER k{};
    ULARGE_INTEGER u{};
    k.LowPart = kernel.dwLowDateTime;
    k.HighPart = kernel.dwHighDateTime;
    u.LowPart = user.dwLowDateTime;
    u.HighPart = user.dwHighDateTime;
    usage.cpu_ns = static_cast<double>(k.QuadPart + u.QuadPart) * 100.0;
#else
    timespec wall{};
    clock_gettime(CLOCK_MONOTONIC, &wall);
    usage.wall_ns = static_cast<double>(wall.tv_sec) * 1e9 + static_cast<double>(wall.tv_nsec);
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    usage.cpu_ns = (static_cast<double>(ru.ru_utime.tv_sec) + static_cast<double>(ru.ru_stime.tv_sec)) * 1e9 +
                   (static_cast<double>(ru.ru_utime.tv_usec) + static_cast<double>(ru.ru_stime.tv_usec)) * 1e3;
#endif
    return usage;
}

void CloseSocket(Socket socket) {
    if (socket == kInvalid) return;
#if defined(_WIN32)
    closesocket(socket);
#else
    ::close(socket);
#endif
}

void SetNodelay(Socket socket, bool on) {
    const int value = on ? 1 : 0;
#if defined(_WIN32)
    setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&value), sizeof(value));
#else
    setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, &value, sizeof(value));
#endif
}

void SetNonblock(Socket socket) {
#if defined(_WIN32)
    u_long mode = 1;
    ioctlsocket(socket, FIONBIO, &mode);
#else
    const int flags = fcntl(socket, F_GETFL, 0);
    fcntl(socket, F_SETFL, flags | O_NONBLOCK);
#endif
}

bool SendAll(Socket fd, const std::byte* data, std::size_t size) {
    std::size_t sent = 0;
    while (sent < size) {
#if defined(_WIN32)
        const int n = ::send(fd, reinterpret_cast<const char*>(data + sent), static_cast<int>(size - sent), 0);
        if (n == SOCKET_ERROR) {
            if (WSAGetLastError() == WSAEWOULDBLOCK) {
                WSAPOLLFD wait{};
                wait.fd = fd;
                wait.events = POLLOUT;
                if (WSAPoll(&wait, 1, 1000) <= 0) return false;
                continue;
            }
            return false;
        }
        if (n == 0) return false;
#else
        const ssize_t n = ::send(fd, data + sent, size - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                pollfd wait{};
                wait.fd = fd;
                wait.events = POLLOUT;
                if (::poll(&wait, 1, 1000) <= 0) return false;
                continue;
            }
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

Socket Dial(std::uint16_t port, bool nodelay) {
#if defined(_WIN32)
    const Socket fd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
#else
    const Socket fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
#endif
    if (fd == kInvalid) throw std::runtime_error("dial socket");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        CloseSocket(fd);
        throw std::runtime_error("connect");
    }
    SetNodelay(fd, nodelay);
    return fd;
}

Ipv4Address Loopback(std::uint16_t port) {
    Ipv4Address address;
    address.octets[0] = 127;
    address.octets[3] = 1;
    address.port = port;
    return address;
}

double NearestRank(std::vector<double> values, double fraction) {
    if (values.empty()) return 0;
    std::sort(values.begin(), values.end());
    std::size_t rank = static_cast<std::size_t>(std::ceil(fraction * static_cast<double>(values.size())));
    if (rank == 0) rank = 1;
    if (rank > values.size()) rank = values.size();
    return values[rank - 1];
}

double Median(std::vector<double> values) { return NearestRank(std::move(values), 0.5); }

struct Measured {
    double median_ns = 0;
    double p95_ns = 0;
    double p99_ns = 0;
    double ops_s = 0;
    double mib_s = 0;
    double rtt_p50_ns = 0;
    double rtt_p99_ns = 0;
    double cpu_per_wall = 0;
    std::uint64_t xxh_sent = 0;
    std::uint64_t xxh_recv = 0;
};

struct EchoPool {
    TcpEngine* engine = nullptr;
    std::vector<Buffer> pool;
    std::uint32_t next = 0;
    bool failed = false;
};

void OnEcho(void* user, Connection connection, ByteView bytes) {
    auto* echo = static_cast<EchoPool*>(user);
    if (echo->next >= echo->pool.size()) {
        echo->failed = true;
        return;
    }
    Buffer& slot = echo->pool[echo->next++];
    if (slot.Size() != bytes.size()) slot.Resize(bytes.size());
    std::memcpy(slot.MutableView().data(), bytes.data(), bytes.size());
    if (!echo->engine->Write(connection, slot)) echo->failed = true;
}

struct Workload {
    const char* name;
    int connections;
    std::size_t payload;
    bool nodelay;
    int ops;
    bool nagle_on;
};

std::vector<std::byte> MakePayload(std::size_t size) {
    std::vector<std::byte> payload(size);
    for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<std::byte>(i * 13u + 1u);
    return payload;
}

bool Generation(const std::vector<Socket>& fds, const std::vector<std::byte>& payload, std::vector<double>* rtts,
                std::vector<std::byte>* capture) {
    std::vector<Clock::time_point> started(fds.size());
    for (std::size_t i = 0; i < fds.size(); ++i) {
        started[i] = Clock::now();
        if (!SendAll(fds[i], payload.data(), payload.size())) return false;
    }
    std::vector<std::byte> got(payload.size());
    for (std::size_t i = 0; i < fds.size(); ++i) {
        if (!RecvExact(fds[i], got.data(), got.size())) return false;
        if (std::memcmp(got.data(), payload.data(), payload.size()) != 0) return false;
        if (rtts != nullptr) {
            rtts->push_back(static_cast<double>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - started[i]).count()));
        }
        if (capture != nullptr) capture->insert(capture->end(), got.begin(), got.end());
    }
    return true;
}

Measured Measure(const std::vector<Socket>& fds, const std::vector<std::byte>& payload, int ops, int rounds) {
    for (int i = 0; i < ops; ++i) {
        if (!Generation(fds, payload, nullptr, nullptr)) throw std::runtime_error("warmup failed");
    }
    std::vector<double> op_ns;
    std::vector<double> rtt_p50;
    std::vector<double> rtt_p99;
    const Usage before = Sample();
    std::vector<std::byte> captured;
    for (int round = 0; round < rounds; ++round) {
        std::vector<double> rtts;
        std::vector<std::byte>* sink = round + 1 == rounds ? &captured : nullptr;
        const auto started = Clock::now();
        for (int i = 0; i < ops; ++i) {
            if (!Generation(fds, payload, &rtts, sink)) throw std::runtime_error("ping failed");
        }
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - started).count();
        const double operations = static_cast<double>(ops) * static_cast<double>(fds.size());
        op_ns.push_back(static_cast<double>(elapsed) / operations);
        rtt_p50.push_back(Median(rtts));
        rtt_p99.push_back(NearestRank(std::move(rtts), 0.99));
    }
    const Usage after = Sample();
    const double wall = after.wall_ns - before.wall_ns;
    Measured out;
    out.median_ns = Median(op_ns);
    out.p95_ns = NearestRank(op_ns, 0.95);
    out.p99_ns = NearestRank(std::move(op_ns), 0.99);
    out.ops_s = out.median_ns > 0 ? 1e9 / out.median_ns : 0;
    out.mib_s = out.ops_s * static_cast<double>(payload.size()) / (1024.0 * 1024.0);
    out.rtt_p50_ns = Median(rtt_p50);
    out.rtt_p99_ns = Median(std::move(rtt_p99));
    out.cpu_per_wall = wall > 0 ? (after.cpu_ns - before.cpu_ns) / wall : 0;
    out.xxh_sent = infra::hash::XXH64::Compute(payload, 0);
    out.xxh_recv = captured.size() >= payload.size()
                       ? infra::hash::XXH64::Compute(ByteView(captured.data(), payload.size()), 0)
                       : 0;
    return out;
}

void BlockingEcho(Socket fd, std::size_t payload) {
    std::vector<std::byte> buffer(payload);
    for (;;) {
        if (!RecvExact(fd, buffer.data(), buffer.size())) return;
        if (!SendAll(fd, buffer.data(), buffer.size())) return;
    }
}

void PollEcho(std::vector<Socket> fds, std::size_t payload) {
    for (Socket fd : fds) SetNonblock(fd);
    std::vector<std::vector<std::byte>> buffers(fds.size(), std::vector<std::byte>(payload));
    std::vector<std::size_t> filled(fds.size(), 0);
    std::vector<char> alive(fds.size(), 1);
    int live = static_cast<int>(fds.size());
    while (live > 0) {
#if defined(_WIN32)
        std::vector<WSAPOLLFD> pfds(fds.size());
#else
        std::vector<pollfd> pfds(fds.size());
#endif
        for (std::size_t i = 0; i < fds.size(); ++i) {
            pfds[i].fd = alive[i] ? fds[i] : kInvalid;
            pfds[i].events = POLLIN;
            pfds[i].revents = 0;
        }
#if defined(_WIN32)
        const int ready = WSAPoll(pfds.data(), static_cast<ULONG>(pfds.size()), 1000);
#else
        const int ready = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 1000);
#endif
        if (ready < 0) continue;
        for (std::size_t i = 0; i < fds.size(); ++i) {
            if (!alive[i] || (pfds[i].revents & POLLIN) == 0) continue;
#if defined(_WIN32)
            const int n = ::recv(fds[i], reinterpret_cast<char*>(buffers[i].data() + filled[i]),
                                 static_cast<int>(payload - filled[i]), 0);
            if (n == SOCKET_ERROR || n == 0) {
#else
            const ssize_t n = ::recv(fds[i], buffers[i].data() + filled[i], payload - filled[i], 0);
            if (n <= 0) {
#endif
                alive[i] = 0;
                --live;
                continue;
            }
            filled[i] += static_cast<std::size_t>(n);
            if (filled[i] == payload) {
                if (!SendAll(fds[i], buffers[i].data(), payload)) {
                    alive[i] = 0;
                    --live;
                    continue;
                }
                filled[i] = 0;
            }
        }
    }
}

Measured RunEngine(const Workload& work) {
    constexpr int kRounds = 21;
    TcpEngineOptions options;
    options.max_connections = static_cast<std::uint32_t>(work.connections);
    options.read_buffer_bytes = static_cast<std::uint32_t>(work.payload);
    options.accept_batch = static_cast<std::uint32_t>(std::min(work.connections, 32));
    options.max_queued_buffers = 8;
    options.max_queued_bytes = std::min<std::uint64_t>(
        std::max<std::uint64_t>(static_cast<std::uint64_t>(work.payload) * 4ull, 1024ull * 1024ull),
        1024ull * 1024ull * 1024ull);
    options.tcp_nodelay = work.nodelay;
    auto created = TcpEngine::Create(options);
    if (!created) throw std::runtime_error(created.error().ToString());
    EchoPool echo;
    echo.pool.resize(static_cast<std::size_t>(work.connections) * static_cast<std::size_t>(work.ops) *
                     static_cast<std::size_t>(kRounds + 1) * 2u);
    for (auto& buffer : echo.pool) buffer.Resize(work.payload);
    auto engine = std::move(*created);
    echo.engine = engine.get();
    if (!engine->SetReadHandler(&OnEcho, &echo)) throw std::runtime_error("set read handler");
    std::atomic<int> accepts{0};
    auto bound = engine->Listen(
        Loopback(0),
        [](void* user, Connection) { static_cast<std::atomic<int>*>(user)->fetch_add(1, std::memory_order_relaxed); },
        &accepts);
    if (!bound) throw std::runtime_error(bound.error().ToString());
    std::thread runner([&] {
        if (!engine->Run()) echo.failed = true;
    });
    std::vector<Socket> clients;
    clients.reserve(static_cast<std::size_t>(work.connections));
    for (int i = 0; i < work.connections; ++i) clients.push_back(Dial(bound->port, work.nodelay));
    const auto deadline = Clock::now() + std::chrono::seconds(10);
    while (accepts.load(std::memory_order_relaxed) < work.connections) {
        if (Clock::now() > deadline) throw std::runtime_error("accept timed out");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto payload = MakePayload(work.payload);
    const Measured measured = Measure(clients, payload, work.ops, kRounds);
    for (Socket fd : clients) CloseSocket(fd);
    engine->Stop();
    runner.join();
    if (echo.failed) throw std::runtime_error("engine echo failed");
    return measured;
}

Measured RunBaseline(const Workload& work) {
    constexpr int kRounds = 21;
#if defined(_WIN32)
    const Socket listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
#else
    const Socket listener = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
#endif
    if (listener == kInvalid) throw std::runtime_error("socket");
    const int on = 1;
#if defined(_WIN32)
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&on), sizeof(on));
#else
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || listen(listener, 1024) != 0) {
        CloseSocket(listener);
        throw std::runtime_error("listen");
    }
    socklen_t len = sizeof(addr);
    getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len);
    const auto port = ntohs(addr.sin_port);
    std::vector<Socket> clients;
    std::thread dialer([&] {
        try {
            for (int i = 0; i < work.connections; ++i) clients.push_back(Dial(port, work.nodelay));
        } catch (...) {
            clients.clear();
        }
    });
    std::vector<Socket> servers;
    servers.reserve(static_cast<std::size_t>(work.connections));
    for (int i = 0; i < work.connections; ++i) {
        const Socket fd = ::accept(listener, nullptr, nullptr);
        if (fd == kInvalid) throw std::runtime_error("accept");
        SetNodelay(fd, work.nodelay);
        servers.push_back(fd);
    }
    dialer.join();
    CloseSocket(listener);
    if (static_cast<int>(clients.size()) != work.connections) throw std::runtime_error("baseline dial");
    std::thread echo;
    if (work.connections == 1) echo = std::thread([fd = servers[0], payload = work.payload] { BlockingEcho(fd, payload); });
    else echo = std::thread([servers, payload = work.payload] { PollEcho(servers, payload); });
    const auto payload = MakePayload(work.payload);
    const Measured measured = Measure(clients, payload, work.ops, kRounds);
    for (Socket fd : clients) CloseSocket(fd);
    echo.join();
    for (Socket fd : servers) CloseSocket(fd);
    return measured;
}

void PrintRow(const Workload& work, const Measured& engine, const Measured& baseline, const std::string& note) {
    std::cout << work.name << ',' << (work.nagle_on ? "on" : "off") << ',' << work.connections << ','
              << work.payload << ",21," << engine.median_ns << ',' << engine.p95_ns << ',' << engine.p99_ns << ','
              << engine.ops_s << ',' << engine.mib_s << ',' << engine.cpu_per_wall << ',' << engine.xxh_sent << ','
              << engine.xxh_recv << ',' << baseline.ops_s << ',' << baseline.mib_s << ',' << baseline.rtt_p50_ns
              << ',' << baseline.rtt_p99_ns << ',' << engine.rtt_p50_ns << ',' << engine.rtt_p99_ns << ',' << note
              << '\n';
    if (!(engine.ops_s > 0 && engine.mib_s > 0 && engine.median_ns > 0 && baseline.ops_s > 0 &&
          engine.xxh_sent == engine.xxh_recv && baseline.xxh_sent == baseline.xxh_recv)) {
        throw std::runtime_error(std::string("invalid measurement for ") + work.name);
    }
}

} // namespace

int main() {
#if defined(_WIN32)
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return 1;
#endif
    try {
        const Workload rows[] = {
            {"ping64", 1, 64, false, 2000, true},
            {"bulk64k", 1, 64 * 1024, true, 32, false},
            {"bulk64k", 1, 64 * 1024, false, 32, true},
            {"ping64", 64, 64, false, 100, true},
            {"ping64", 1024, 64, false, 20, true},
        };
        std::cout << "workload,nagle,connections,payload,rounds,median_ns,p95_ns,p99_ns,ops_s,mib_s,"
                     "cpu_per_wall,xxh64_sent,xxh64_recv,baseline_ops_s,baseline_mib_s,baseline_rtt_p50_ns,"
                     "baseline_rtt_p99_ns,rtt_p50_ns,rtt_p99_ns,note\n";
        for (const Workload& work : rows) {
            const Measured engine = RunEngine(work);
            const Measured baseline = RunBaseline(work);
            std::string note = work.connections == 1 ? "baseline=blocking" : "baseline=single-thread-poll";
            if (work.payload == 64 && work.connections == 1 && engine.rtt_p50_ns > baseline.rtt_p50_ns * 3.0) {
                note += "; 64B p50 above 3x blocking loopback";
            }
            if (work.payload == 64 * 1024 && engine.mib_s < baseline.mib_s * 0.5) {
                note += "; 64KiB throughput below half of blocking loopback";
            }
            PrintRow(work, engine, baseline, note);
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
