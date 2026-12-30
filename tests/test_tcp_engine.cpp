#include "infra/net/tcp_engine.hpp"
#include "test_support.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <mutex>
#include <new>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

std::atomic<std::uint64_t> g_allocs{0};

void* operator new(std::size_t size) {
    g_allocs.fetch_add(1, std::memory_order_relaxed);
    if (void* memory = std::malloc(size)) return memory;
    throw std::bad_alloc();
}
void* operator new(std::size_t size, std::align_val_t align) {
    g_allocs.fetch_add(1, std::memory_order_relaxed);
    const std::size_t alignment = static_cast<std::size_t>(align);
    const std::size_t used = alignment < sizeof(void*) ? sizeof(void*) : alignment;
#if defined(_WIN32)
    if (void* memory = _aligned_malloc(size, used)) return memory;
    throw std::bad_alloc();
#else
    void* memory = nullptr;
    if (posix_memalign(&memory, used, size) != 0) throw std::bad_alloc();
    return memory;
#endif
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete(void* memory, std::align_val_t) noexcept {
#if defined(_WIN32)
    _aligned_free(memory);
#else
    std::free(memory);
#endif
}
void operator delete(void* memory, std::size_t, std::align_val_t align) noexcept {
    ::operator delete(memory, align);
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void* operator new[](std::size_t size, std::align_val_t align) { return ::operator new(size, align); }
void operator delete[](void* memory) noexcept { ::operator delete(memory); }
void operator delete[](void* memory, std::size_t) noexcept { ::operator delete(memory); }
void operator delete[](void* memory, std::align_val_t align) noexcept { ::operator delete(memory, align); }
void operator delete[](void* memory, std::size_t, std::align_val_t align) noexcept {
    ::operator delete(memory, align);
}

namespace {

using infra::Buffer;
using infra::ByteView;
using infra::Errc;
using infra::net::Connection;
using infra::net::Ipv4Address;
using infra::net::TcpEngine;
using infra::net::TcpEngineOptions;

std::atomic<const char*> g_fault{nullptr};

void NoteFault(bool ok, const char* what) noexcept {
    if (ok) return;
    const char* expected = nullptr;
    g_fault.compare_exchange_strong(expected, what, std::memory_order_relaxed);
}

#if defined(_WIN32)
using Socket = SOCKET;
constexpr Socket kInvalid = INVALID_SOCKET;
#else
using Socket = int;
constexpr Socket kInvalid = -1;
#endif

void CloseSocket(Socket socket) {
    if (socket == kInvalid) return;
#if defined(_WIN32)
    closesocket(socket);
#else
    ::close(socket);
#endif
}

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

Ipv4Address Loopback(std::uint16_t port) {
    Ipv4Address address;
    address.octets[0] = 127;
    address.octets[3] = 1;
    address.port = port;
    return address;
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
}

Socket DialWithWindow(std::uint16_t port, int recv_buffer) {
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
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        CloseSocket(fd);
        return kInvalid;
    }
    SetTimeout(fd);
    return fd;
}

Socket Dial(std::uint16_t port) { return DialWithWindow(port, 0); }

struct HeldPort {
    Socket fd = kInvalid;
    std::uint16_t port = 0;
};

// 端口上留着已绑定但未 listen 的套接字。关掉再连，Windows 可能把 SYN 丢掉直到超时。
HeldPort BindWithoutListen() {
    HeldPort held;
#if defined(_WIN32)
    held.fd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
#else
    held.fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
#endif
    INFRA_CHECK(held.fd != kInvalid);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    INFRA_CHECK(::bind(held.fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    socklen_t len = sizeof(addr);
    INFRA_CHECK(::getsockname(held.fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
    held.port = ntohs(addr.sin_port);
    return held;
}

bool SendAll(Socket fd, const std::byte* data, std::size_t size) {
    std::size_t sent = 0;
    while (sent < size) {
#if defined(_WIN32)
        const int n = ::send(fd, reinterpret_cast<const char*>(data + sent), static_cast<int>(size - sent), 0);
        if (n == SOCKET_ERROR) return false;
#else
        const ssize_t n = ::send(fd, data + sent, size - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
#endif
        if (n == 0) return false;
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

TcpEngineOptions Small() {
    TcpEngineOptions options;
    options.max_connections = 8;
    options.read_buffer_bytes = 64;
    options.accept_batch = 2;
    options.max_queued_buffers = 8;
    options.max_queued_bytes = 1024 * 1024;
    return options;
}

std::unique_ptr<TcpEngine> Make(TcpEngineOptions options = Small()) {
    auto created = TcpEngine::Create(std::move(options));
    INFRA_CHECK(created.has_value());
    return std::move(*created);
}

struct Runner {
    std::unique_ptr<TcpEngine> engine;
    std::thread thread;
    bool run_ok = false;

    explicit Runner(std::unique_ptr<TcpEngine> created) : engine(std::move(created)) {}
    Runner(const Runner&) = delete;
    Runner& operator=(const Runner&) = delete;

    void Start() {
        thread = std::thread([this] {
            const auto status = engine->Run();
            run_ok = static_cast<bool>(status);
        });
    }
    void Stop() {
        if (engine) engine->Stop();
        if (thread.joinable()) thread.join();
    }
    ~Runner() { Stop(); }
};

struct Gate {
    std::mutex mu;
    std::condition_variable cv;
    int accepts = 0;
    int closes = 0;
    Errc close_code = Errc::internal_error;
    std::vector<std::byte> received;
    Connection last{};

    void WaitAccepts(int n) {
        std::unique_lock lock(mu);
        INFRA_CHECK(cv.wait_for(lock, std::chrono::seconds(5), [&] { return accepts >= n; }));
    }
    void WaitCloses(int n) {
        std::unique_lock lock(mu);
        INFRA_CHECK(cv.wait_for(lock, std::chrono::seconds(15), [&] { return closes >= n; }));
    }
};

void TestRejectsBadOptions() {
    TcpEngineOptions options = Small();
    options.max_connections = 0;
    INFRA_CHECK(TcpEngine::Create(options).error().code == Errc::invalid_argument);
    options = Small();
    options.max_connections = 100001;
    INFRA_CHECK(TcpEngine::Create(options).error().code == Errc::invalid_argument);
    options = Small();
    options.read_buffer_bytes = 0;
    INFRA_CHECK(TcpEngine::Create(options).error().code == Errc::invalid_argument);
    options = Small();
    options.read_buffer_bytes = 1048577;
    INFRA_CHECK(TcpEngine::Create(options).error().code == Errc::invalid_argument);
    options = Small();
    options.accept_batch = 0;
    INFRA_CHECK(TcpEngine::Create(options).error().code == Errc::invalid_argument);
    options = Small();
    options.accept_batch = 129;
    INFRA_CHECK(TcpEngine::Create(options).error().code == Errc::invalid_argument);
    options = Small();
    options.max_connections = 2;
    options.accept_batch = 4;
    INFRA_CHECK(TcpEngine::Create(options).error().code == Errc::invalid_argument);
    options = Small();
    options.max_queued_bytes = 0;
    INFRA_CHECK(TcpEngine::Create(options).error().code == Errc::invalid_argument);
    options = Small();
    options.queue_depth = 1;
    INFRA_CHECK(TcpEngine::Create(options).error().code == Errc::invalid_argument);
    options = Small();
    options.queue_depth = 0;
    INFRA_CHECK(TcpEngine::Create(options).has_value());
}

void TestPortZeroEchoAndPeerClose() {
    Gate gate;
    Runner runner(Make());
    INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
        [](void* user, Connection, ByteView bytes) {
            auto* gate = static_cast<Gate*>(user);
            std::lock_guard lock(gate->mu);
            gate->received.insert(gate->received.end(), bytes.begin(), bytes.end());
            gate->cv.notify_all();
        },
        &gate)));
    INFRA_CHECK(static_cast<bool>(runner.engine->SetCloseHandler(
        [](void* user, Connection, const infra::Error& error) {
            auto* gate = static_cast<Gate*>(user);
            std::lock_guard lock(gate->mu);
            ++gate->closes;
            gate->close_code = error.code;
            gate->cv.notify_all();
        },
        &gate)));
    auto bound = runner.engine->Listen(
        Loopback(0),
        [](void* user, Connection connection) {
            auto* gate = static_cast<Gate*>(user);
            std::lock_guard lock(gate->mu);
            gate->last = connection;
            ++gate->accepts;
            gate->cv.notify_all();
        },
        &gate);
    INFRA_CHECK(bound.has_value());
    INFRA_CHECK(bound->port != 0);
    runner.Start();
    const Socket fd = Dial(bound->port);
    INFRA_CHECK(fd != kInvalid);
    gate.WaitAccepts(1);
    std::byte payload[20];
    for (int i = 0; i < 20; ++i) payload[i] = static_cast<std::byte>(i == 3 ? 0 : i + 1);
    INFRA_CHECK(SendAll(fd, payload, sizeof(payload)));
    {
        std::unique_lock lock(gate.mu);
        INFRA_CHECK(gate.cv.wait_for(lock, std::chrono::seconds(2), [&] { return gate.received.size() >= 20; }));
        INFRA_CHECK(std::memcmp(gate.received.data(), payload, 20) == 0);
    }
#if defined(_WIN32)
    ::shutdown(fd, SD_SEND);
#else
    ::shutdown(fd, SHUT_WR);
#endif
    gate.WaitCloses(1);
    INFRA_CHECK(gate.close_code == Errc::closed);
    CloseSocket(fd);
    runner.Stop();
    INFRA_CHECK(runner.run_ok);
    INFRA_CHECK(runner.engine->Stats().connections == 0);
    INFRA_CHECK(runner.engine->Stats().bytes_received >= 20);
}

void TestFragmentedEcho() {
    TcpEngineOptions options = Small();
    options.read_buffer_bytes = 32;
    options.max_queued_buffers = 128;
    Gate gate;
    Runner runner(Make(options));
    INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
        [](void* user, Connection connection, ByteView bytes) {
            auto* runner = static_cast<Runner*>(user);
            Buffer out(bytes.size());
            std::memcpy(out.MutableView().data(), bytes.data(), bytes.size());
            NoteFault(static_cast<bool>(runner->engine->Write(connection, out)), "fragment write");
        },
        &runner)));
    auto bound = runner.engine->Listen(
        Loopback(0),
        [](void* user, Connection) {
            auto* gate = static_cast<Gate*>(user);
            std::lock_guard lock(gate->mu);
            ++gate->accepts;
            gate->cv.notify_all();
        },
        &gate);
    INFRA_CHECK(bound.has_value());
    runner.Start();
    const Socket fd = Dial(bound->port);
    INFRA_CHECK(fd != kInvalid);
    gate.WaitAccepts(1);
    std::vector<std::byte> payload(4000);
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<std::byte>((i * 17u) & 0xffu);
    }
    INFRA_CHECK(SendAll(fd, payload.data(), payload.size()));
    std::vector<std::byte> back(payload.size());
    INFRA_CHECK(RecvExact(fd, back.data(), back.size()));
    INFRA_CHECK(back == payload);
    CloseSocket(fd);
    runner.Stop();
    INFRA_CHECK(runner.run_ok);
}

void TestRefusedConnect() {
    const int before = CountDescriptors();
    Runner runner(Make());
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    Errc code = Errc::internal_error;
    struct Box {
        std::mutex* mu;
        std::condition_variable* cv;
        bool* done;
        Errc* code;
    } box{&mu, &cv, &done, &code};
    const auto held = BindWithoutListen();
    INFRA_CHECK(static_cast<bool>(runner.engine->TestArmFastConnectFailure()));
    INFRA_CHECK(static_cast<bool>(runner.engine->Connect(
        Loopback(held.port),
        [](void* user, infra::Result<Connection> result) {
            auto* box = static_cast<Box*>(user);
            std::lock_guard lock(*box->mu);
            *box->done = true;
            *box->code = result ? Errc::internal_error : result.error().code;
            box->cv->notify_all();
        },
        &box)));
    runner.Start();
    {
        std::unique_lock lock(mu);
        INFRA_CHECK(cv.wait_for(lock, std::chrono::seconds(2), [&] { return done; }));
    }
    INFRA_CHECK(code == Errc::io_error);
    INFRA_CHECK(runner.engine->Stats().connections == 0);
    runner.Stop();
    INFRA_CHECK(runner.run_ok);
    runner.engine.reset();
    CloseSocket(held.fd);
    INFRA_CHECK(CountDescriptors() == before);
}

void TestLocalCloseAndEmptyWrite() {
    Gate gate;
    Runner runner(Make());
    INFRA_CHECK(static_cast<bool>(runner.engine->SetCloseHandler(
        [](void* user, Connection, const infra::Error& error) {
            auto* gate = static_cast<Gate*>(user);
            std::lock_guard lock(gate->mu);
            ++gate->closes;
            gate->close_code = error.code;
            gate->cv.notify_all();
        },
        &gate)));
    INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
        [](void* user, Connection connection, ByteView) {
            auto* runner = static_cast<Runner*>(user);
            const bool closed = static_cast<bool>(runner->engine->Close(connection));
            (void)runner->engine->Close(connection);
            Buffer empty;
            Buffer more(1);
            const auto empty_status = runner->engine->Write(connection, empty);
            const auto more_status = runner->engine->Write(connection, more);
            NoteFault(closed, "local close");
            NoteFault(!empty_status && empty_status.error().code == Errc::closed, "empty write after close");
            NoteFault(!more_status && more_status.error().code == Errc::closed && more.Size() == 1,
                      "write after close");
        },
        &runner)));
    auto bound = runner.engine->Listen(
        Loopback(0),
        [](void* user, Connection connection) {
            auto* gate = static_cast<Gate*>(user);
            Buffer empty;
            std::lock_guard lock(gate->mu);
            gate->last = connection;
            ++gate->accepts;
            gate->cv.notify_all();
        },
        &gate);
    INFRA_CHECK(bound.has_value());
    runner.Start();
    const Socket fd = Dial(bound->port);
    INFRA_CHECK(fd != kInvalid);
    gate.WaitAccepts(1);
    {
        std::lock_guard lock(gate.mu);
        Buffer empty;
        // 非所属线程不能写。空写的成功路径在接入回调里覆盖。
        (void)empty;
    }
    const std::byte one{7};
    INFRA_CHECK(SendAll(fd, &one, 1));
    gate.WaitCloses(1);
    INFRA_CHECK(gate.close_code == Errc::closed);
    CloseSocket(fd);
    runner.Stop();
    INFRA_CHECK(runner.run_ok);
}

void TestCloseWhileSendInFlight() {
    TcpEngineOptions options = Small();
    options.max_queued_buffers = 4;
    options.max_queued_bytes = 8ull * 1024ull * 1024ull;
    options.read_buffer_bytes = 64;
    struct State {
        Runner* runner = nullptr;
        Gate gate;
        std::uint64_t send_at_close = 0;
        std::uint64_t send_at_notify = 99;
        std::uint64_t io_before = 0;
        std::uint64_t cancel_before = 0;
    } state;
    Runner runner(Make(options));
    state.runner = &runner;
    INFRA_CHECK(static_cast<bool>(runner.engine->SetCloseHandler(
        [](void* user, Connection, const infra::Error& error) {
            auto* state = static_cast<State*>(user);
            state->send_at_notify = state->runner->engine->TestState().send_inflight;
            std::lock_guard lock(state->gate.mu);
            ++state->gate.closes;
            state->gate.close_code = error.code;
            state->gate.cv.notify_all();
        },
        &state)));
    auto bound = runner.engine->Listen(
        Loopback(0),
        [](void* user, Connection connection) {
            auto* state = static_cast<State*>(user);
            const auto limited = state->runner->engine->TestSetSendBuffer(connection, 4096);
            NoteFault(static_cast<bool>(limited), "send buffer");
            if (!limited) return;
            Buffer blob(4 * 1024 * 1024);
            std::memset(blob.MutableView().data(), 0x3c, blob.Size());
            NoteFault(static_cast<bool>(state->runner->engine->Write(connection, blob)), "large write");
            // 完成还没出队。在这里关，发送计数仍然是 1。环回上等到读回调再关，
            // Windows 已经把整块写收进内核了。
            const auto before = state->runner->engine->TestState();
            state->send_at_close = before.send_inflight;
            state->io_before = before.io_completions;
            state->cancel_before = before.cancel_completions;
            NoteFault(static_cast<bool>(state->runner->engine->Close(connection)), "close while sending");
        },
        &state);
    INFRA_CHECK(bound.has_value());
    runner.Start();
    const Socket fd = DialWithWindow(bound->port, 4096);
    INFRA_CHECK(fd != kInvalid);
    state.gate.WaitCloses(1);
    INFRA_CHECK(state.gate.close_code == Errc::closed);
    INFRA_CHECK(state.send_at_close >= 1);
    INFRA_CHECK(state.send_at_notify == 0);
    const auto after = runner.engine->TestState();
#if defined(_WIN32)
    // CancelIoEx 不另产生完成。原始的 WSASend 完成一次，无论是成功还是被取消。
    INFRA_CHECK(after.io_completions >= state.io_before + 1);
#else
    INFRA_CHECK(after.cancel_completions > state.cancel_before);
    INFRA_CHECK(after.io_completions >= state.io_before + 2);
#endif
    INFRA_CHECK(after.max_recv_inflight <= 1);
    INFRA_CHECK(after.max_send_inflight <= 1);
    CloseSocket(fd);
    runner.Stop();
    INFRA_CHECK(runner.run_ok);
}

void TestGenerationReuseAndCap() {
    TcpEngineOptions options = Small();
    options.max_connections = 1;
    options.accept_batch = 1;
    struct State {
        Runner* runner = nullptr;
        Gate gate;
        Connection stale{};
        bool saw_stale_closed = false;
    } state;
    Runner runner(Make(options));
    state.runner = &runner;
    INFRA_CHECK(static_cast<bool>(runner.engine->SetCloseHandler(
        [](void* user, Connection, const infra::Error& error) {
            auto* state = static_cast<State*>(user);
            std::lock_guard lock(state->gate.mu);
            ++state->gate.closes;
            state->gate.close_code = error.code;
            state->gate.cv.notify_all();
        },
        &state)));
    INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
        [](void* user, Connection connection, ByteView bytes) {
            auto* state = static_cast<State*>(user);
            if (!bytes.empty() && bytes[0] == std::byte{1}) {
                NoteFault(static_cast<bool>(state->runner->engine->Close(connection)), "close first");
            }
        },
        &state)));
    auto bound = runner.engine->Listen(
        Loopback(0),
        [](void* user, Connection connection) {
            auto* state = static_cast<State*>(user);
            std::lock_guard lock(state->gate.mu);
            ++state->gate.accepts;
            if (state->gate.accepts == 1) {
                state->stale = connection;
            } else {
                Buffer kept(4);
                kept.MutableView()[0] = std::byte{9};
                const auto write = state->runner->engine->Write(state->stale, kept);
                const auto close = state->runner->engine->Close(state->stale);
                state->saw_stale_closed = !write && write.error().code == Errc::closed && kept.Size() == 4 &&
                                          !close && close.error().code == Errc::closed;
                Buffer alive(1);
                alive.MutableView()[0] = std::byte{2};
                NoteFault(static_cast<bool>(state->runner->engine->Write(connection, alive)), "write new");
            }
            state->gate.cv.notify_all();
        },
        &state);
    INFRA_CHECK(bound.has_value());
    runner.Start();
    const Socket first = Dial(bound->port);
    INFRA_CHECK(first != kInvalid);
    state.gate.WaitAccepts(1);
    const Socket second = Dial(bound->port);
    INFRA_CHECK(second != kInvalid);
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    INFRA_CHECK(state.gate.accepts == 1);
    const std::byte bye{1};
    INFRA_CHECK(SendAll(first, &bye, 1));
    state.gate.WaitCloses(1);
    state.gate.WaitAccepts(2);
    std::byte echoed{};
    INFRA_CHECK(RecvExact(second, &echoed, 1));
    INFRA_CHECK(echoed == std::byte{2});
    INFRA_CHECK(state.saw_stale_closed);
    INFRA_CHECK(state.stale.generation() != 0);
    CloseSocket(first);
    CloseSocket(second);
    runner.Stop();
    INFRA_CHECK(runner.run_ok);
    INFRA_CHECK(runner.engine->Stats().connections == 0);
}

void TestQueueFullIsImmediate() {
    TcpEngineOptions options = Small();
    options.max_queued_buffers = 1;
    options.max_queued_bytes = 1024 * 1024;
    struct State {
        Runner* runner = nullptr;
        int full = 0;
        Buffer kept;
        std::chrono::nanoseconds elapsed{};
        Gate gate;
    } state;
    Runner runner(Make(options));
    state.runner = &runner;
    auto bound = runner.engine->Listen(
        Loopback(0),
        [](void* user, Connection connection) {
            auto* state = static_cast<State*>(user);
            Buffer first(64);
            std::memset(first.MutableView().data(), 1, first.Size());
            NoteFault(static_cast<bool>(state->runner->engine->Write(connection, first)), "first queued write");
            Buffer second(64);
            std::memset(second.MutableView().data(), 0x5a, second.Size());
            const auto started = std::chrono::steady_clock::now();
            const auto status = state->runner->engine->Write(connection, second);
            state->elapsed = std::chrono::steady_clock::now() - started;
            std::lock_guard lock(state->gate.mu);
            state->full = !status && status.error().code == Errc::queue_full && second.Size() == 64 &&
                                  second.MutableView()[0] == std::byte{0x5a}
                              ? 1
                              : 0;
            state->kept = std::move(second);
            ++state->gate.accepts;
            state->gate.cv.notify_all();
        },
        &state);
    INFRA_CHECK(bound.has_value());
    runner.Start();
    const Socket fd = Dial(bound->port);
    INFRA_CHECK(fd != kInvalid);
    state.gate.WaitAccepts(1);
    INFRA_CHECK(state.full == 1);
    INFRA_CHECK(state.kept.Size() == 64);
    INFRA_CHECK(state.elapsed < std::chrono::milliseconds(200));
    INFRA_CHECK(runner.engine->Stats().queue_full >= 1);

    TcpEngineOptions bytes = Small();
    bytes.max_queued_buffers = 8;
    bytes.max_queued_bytes = 16;
    struct Bytes {
        Runner* runner = nullptr;
        int rejected = 0;
        Gate gate;
    } wide;
    Runner second_runner(Make(bytes));
    wide.runner = &second_runner;
    auto bound2 = second_runner.engine->Listen(
        Loopback(0),
        [](void* user, Connection connection) {
            auto* wide = static_cast<Bytes*>(user);
            Buffer big(32);
            std::memset(big.MutableView().data(), 7, big.Size());
            const auto too_big = wide->runner->engine->Write(connection, big);
            Buffer first(16);
            const auto ok = wide->runner->engine->Write(connection, first);
            Buffer second(1);
            second.MutableView()[0] = std::byte{4};
            const auto status = wide->runner->engine->Write(connection, second);
            std::lock_guard lock(wide->gate.mu);
            wide->rejected = !too_big && too_big.error().code == Errc::queue_full && big.Size() == 32 &&
                                     static_cast<bool>(ok) && !status && status.error().code == Errc::queue_full &&
                                     second.Size() == 1
                                 ? 1
                                 : 0;
            ++wide->gate.accepts;
            wide->gate.cv.notify_all();
        },
        &wide);
    INFRA_CHECK(bound2.has_value());
    second_runner.Start();
    const Socket fd2 = Dial(bound2->port);
    INFRA_CHECK(fd2 != kInvalid);
    wide.gate.WaitAccepts(1);
    INFRA_CHECK(wide.rejected == 1);
    CloseSocket(fd);
    CloseSocket(fd2);
    runner.Stop();
    second_runner.Stop();
    INFRA_CHECK(runner.run_ok);
    INFRA_CHECK(second_runner.run_ok);
}

void TestBusyAndStopPaths() {
    Gate gate;
    Runner runner(Make());
    auto bound = runner.engine->Listen(
        Loopback(0),
        [](void* user, Connection connection) {
            auto* gate = static_cast<Gate*>(user);
            std::lock_guard lock(gate->mu);
            gate->last = connection;
            ++gate->accepts;
            gate->cv.notify_all();
        },
        &gate);
    INFRA_CHECK(bound.has_value());
    runner.Start();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const auto idle_started = std::chrono::steady_clock::now();
    runner.Stop();
    INFRA_CHECK(std::chrono::steady_clock::now() - idle_started < std::chrono::seconds(5));
    INFRA_CHECK(runner.run_ok);

    Runner live(Make());
    Gate live_gate;
    INFRA_CHECK(static_cast<bool>(live.engine->SetReadHandler(
        [](void* user, Connection, ByteView bytes) {
            auto* gate = static_cast<Gate*>(user);
            std::lock_guard lock(gate->mu);
            gate->received.insert(gate->received.end(), bytes.begin(), bytes.end());
            gate->cv.notify_all();
        },
        &live_gate)));
    auto live_bound = live.engine->Listen(
        Loopback(0),
        [](void* user, Connection connection) {
            auto* gate = static_cast<Gate*>(user);
            std::lock_guard lock(gate->mu);
            gate->last = connection;
            ++gate->accepts;
            gate->cv.notify_all();
        },
        &live_gate);
    INFRA_CHECK(live_bound.has_value());
    live.Start();
    const Socket fd = Dial(live_bound->port);
    INFRA_CHECK(fd != kInvalid);
    live_gate.WaitAccepts(1);
    const auto busy_listen = live.engine->Listen(Loopback(0), [](void*, Connection) {}, nullptr);
    INFRA_CHECK(!busy_listen && busy_listen.error().code == Errc::busy);
    Buffer junk(2);
    junk.MutableView()[0] = std::byte{1};
    junk.MutableView()[1] = std::byte{2};
    const auto busy_write = live.engine->Write(live_gate.last, junk);
    INFRA_CHECK(!busy_write && busy_write.error().code == Errc::busy);
    INFRA_CHECK(junk.Size() == 2);
    const auto busy_connect = live.engine->Connect(Loopback(1), [](void*, infra::Result<Connection>) {}, nullptr);
    INFRA_CHECK(!busy_connect && busy_connect.error().code == Errc::busy);
    const auto busy_run = live.engine->Run();
    INFRA_CHECK(!busy_run && busy_run.error().code == Errc::busy);
    const std::byte ping{9};
    INFRA_CHECK(SendAll(fd, &ping, 1));
    {
        std::unique_lock lock(live_gate.mu);
        INFRA_CHECK(live_gate.cv.wait_for(lock, std::chrono::seconds(2), [&] {
            return live_gate.received.size() == 1;
        }));
    }
    const auto started = std::chrono::steady_clock::now();
    live.Stop();
    INFRA_CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(5));
    INFRA_CHECK(live.run_ok);
    CloseSocket(fd);
}

void TestStopFromCallbackAndBeforeRun() {
    auto early = Make();
    early->Stop();
    const auto started = std::chrono::steady_clock::now();
    INFRA_CHECK(static_cast<bool>(early->Run()));
    INFRA_CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(5));

    struct Pending {
        std::mutex mu;
        std::condition_variable cv;
        Errc code = Errc::internal_error;
        bool done = false;
    } pending;
    auto parked = Make();
    INFRA_CHECK(static_cast<bool>(parked->Connect(
        Loopback(1),
        [](void* user, infra::Result<Connection> result) {
            auto* pending = static_cast<Pending*>(user);
            std::lock_guard lock(pending->mu);
            pending->done = true;
            pending->code = result ? Errc::internal_error : result.error().code;
            pending->cv.notify_all();
        },
        &pending)));
    parked->Stop();
    INFRA_CHECK(static_cast<bool>(parked->Run()));
    INFRA_CHECK(pending.done);
    INFRA_CHECK(pending.code == Errc::cancelled);

    struct StopRead {
        Runner* runner = nullptr;
        Gate gate;
        bool closed_ok = false;
        bool listen_closed = false;
        bool write_closed = false;
    } state;
    Runner runner(Make());
    state.runner = &runner;
    INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
        [](void* user, Connection connection, ByteView) {
            auto* state = static_cast<StopRead*>(user);
            state->runner->engine->Stop();
            NoteFault(static_cast<bool>(state->runner->engine->Close(connection)), "close after stop");
            Buffer extra(1);
            const auto write = state->runner->engine->Write(connection, extra);
            const auto listen =
                state->runner->engine->Listen(Loopback(0), [](void*, Connection) {}, nullptr);
            std::lock_guard lock(state->gate.mu);
            state->closed_ok = true;
            state->write_closed = !write && write.error().code == Errc::closed && extra.Size() == 1;
            state->listen_closed = !listen && listen.error().code == Errc::closed;
            state->gate.cv.notify_all();
        },
        &state)));
    auto bound = runner.engine->Listen(
        Loopback(0),
        [](void* user, Connection) {
            auto* state = static_cast<StopRead*>(user);
            std::lock_guard lock(state->gate.mu);
            ++state->gate.accepts;
            state->gate.cv.notify_all();
        },
        &state);
    INFRA_CHECK(bound.has_value());
    runner.Start();
    const Socket fd = Dial(bound->port);
    INFRA_CHECK(fd != kInvalid);
    state.gate.WaitAccepts(1);
    const std::byte one{3};
    INFRA_CHECK(SendAll(fd, &one, 1));
    {
        std::unique_lock lock(state.gate.mu);
        INFRA_CHECK(state.gate.cv.wait_for(lock, std::chrono::seconds(2), [&] { return state.closed_ok; }));
    }
    INFRA_CHECK(state.write_closed);
    INFRA_CHECK(state.listen_closed);
    const auto stop_started = std::chrono::steady_clock::now();
    runner.Stop();
    INFRA_CHECK(std::chrono::steady_clock::now() - stop_started < std::chrono::seconds(5));
    INFRA_CHECK(runner.run_ok);
    CloseSocket(fd);
}

void TestDestructorJoinsRun() {
    auto* runner = new Runner(Make());
    Gate gate;
    auto bound = runner->engine->Listen(
        Loopback(0),
        [](void* user, Connection) {
            auto* gate = static_cast<Gate*>(user);
            std::lock_guard lock(gate->mu);
            ++gate->accepts;
            gate->cv.notify_all();
        },
        &gate);
    INFRA_CHECK(bound.has_value());
    runner->Start();
    const Socket fd = Dial(bound->port);
    INFRA_CHECK(fd != kInvalid);
    gate.WaitAccepts(1);
    const auto started = std::chrono::steady_clock::now();
    runner->engine.reset();
    INFRA_CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(5));
    delete runner;
    CloseSocket(fd);
}

void TestManyConnectClose() {
    const int before = CountDescriptors();
    Gate gate;
    Runner runner(Make());
    INFRA_CHECK(static_cast<bool>(runner.engine->SetCloseHandler(
        [](void* user, Connection, const infra::Error&) {
            auto* gate = static_cast<Gate*>(user);
            std::lock_guard lock(gate->mu);
            ++gate->closes;
            gate->cv.notify_all();
        },
        &gate)));
    auto bound = runner.engine->Listen(
        Loopback(0),
        [](void* user, Connection connection) {
            auto* runner = static_cast<Runner*>(user);
            NoteFault(static_cast<bool>(runner->engine->Close(connection)), "close on accept");
        },
        &runner);
    INFRA_CHECK(bound.has_value());
    runner.Start();
    constexpr int kCount = 1000;
    for (int i = 0; i < kCount; ++i) {
        const Socket fd = Dial(bound->port);
        INFRA_CHECK(fd != kInvalid);
        CloseSocket(fd);
    }
    gate.WaitCloses(kCount);
    runner.Stop();
    INFRA_CHECK(runner.run_ok);
    INFRA_CHECK(runner.engine->Stats().connections == 0);
    runner.engine.reset();
    INFRA_CHECK(CountDescriptors() == before);
}

void TestCallbackExceptions() {
    struct State {
        Runner* runner = nullptr;
        Gate gate;
        int throws_left = 1;
    } state;
    Runner runner(Make());
    state.runner = &runner;
    INFRA_CHECK(static_cast<bool>(runner.engine->SetCloseHandler(
        [](void* user, Connection, const infra::Error&) {
            auto* state = static_cast<State*>(user);
            std::lock_guard lock(state->gate.mu);
            ++state->gate.closes;
            state->gate.cv.notify_all();
        },
        &state)));
    INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
        [](void* user, Connection, ByteView) {
            auto* state = static_cast<State*>(user);
            if (state->throws_left > 0) {
                --state->throws_left;
                throw std::runtime_error("read failed");
            }
            std::lock_guard lock(state->gate.mu);
            state->gate.received.push_back(std::byte{1});
            state->gate.cv.notify_all();
        },
        &state)));
    auto bound = runner.engine->Listen(
        Loopback(0),
        [](void* user, Connection) {
            auto* state = static_cast<State*>(user);
            std::lock_guard lock(state->gate.mu);
            ++state->gate.accepts;
            state->gate.cv.notify_all();
        },
        &state);
    INFRA_CHECK(bound.has_value());
    runner.Start();
    const Socket first = Dial(bound->port);
    INFRA_CHECK(first != kInvalid);
    state.gate.WaitAccepts(1);
    const std::byte one{1};
    INFRA_CHECK(SendAll(first, &one, 1));
    state.gate.WaitCloses(1);
    CloseSocket(first);
    const Socket second = Dial(bound->port);
    INFRA_CHECK(second != kInvalid);
    state.gate.WaitAccepts(2);
    INFRA_CHECK(SendAll(second, &one, 1));
    {
        std::unique_lock lock(state.gate.mu);
        INFRA_CHECK(state.gate.cv.wait_for(lock, std::chrono::seconds(2), [&] {
            return !state.gate.received.empty();
        }));
    }
    CloseSocket(second);
    runner.Stop();
    INFRA_CHECK(runner.run_ok);
    INFRA_CHECK(runner.engine->Stats().callback_exceptions >= 1);

    struct AcceptThrow {
        Runner* runner = nullptr;
        int accepts = 0;
        Gate gate;
    } accept_state;
    Runner accept_runner(Make());
    accept_state.runner = &accept_runner;
    INFRA_CHECK(static_cast<bool>(accept_runner.engine->SetCloseHandler(
        [](void* user, Connection, const infra::Error&) {
            auto* state = static_cast<AcceptThrow*>(user);
            std::lock_guard lock(state->gate.mu);
            ++state->gate.closes;
            state->gate.cv.notify_all();
        },
        &accept_state)));
    auto accept_bound = accept_runner.engine->Listen(
        Loopback(0),
        [](void* user, Connection) {
            auto* state = static_cast<AcceptThrow*>(user);
            std::lock_guard lock(state->gate.mu);
            ++state->accepts;
            ++state->gate.accepts;
            state->gate.cv.notify_all();
            if (state->accepts == 1) throw std::runtime_error("accept failed");
        },
        &accept_state);
    INFRA_CHECK(accept_bound.has_value());
    accept_runner.Start();
    const Socket thrown = Dial(accept_bound->port);
    INFRA_CHECK(thrown != kInvalid);
    accept_state.gate.WaitCloses(1);
    CloseSocket(thrown);
    const Socket again = Dial(accept_bound->port);
    INFRA_CHECK(again != kInvalid);
    accept_state.gate.WaitAccepts(2);
    CloseSocket(again);
    accept_runner.Stop();
    INFRA_CHECK(accept_runner.run_ok);
    INFRA_CHECK(accept_runner.engine->Stats().callback_exceptions >= 1);
}

int RunTerminateChild() {
    auto engine = Make();
    auto* held = new std::unique_ptr<TcpEngine>(std::move(engine));
    auto bound = (*held)->Listen(
        Loopback(0),
        [](void* user, Connection) {
            auto* held = static_cast<std::unique_ptr<TcpEngine>*>(user);
            held->reset();
        },
        held);
    if (!bound) return 2;
    std::thread runner([&] { (void)(*held)->Run(); });
    const Socket fd = Dial(bound->port);
    if (fd == kInvalid) return 4;
    runner.join();
    return 0;
}

void TestTerminateInCallback() {
#if defined(_WIN32)
    char path[MAX_PATH]{};
    INFRA_CHECK(GetModuleFileNameA(nullptr, path, MAX_PATH) > 0);
    std::string command = std::string("\"") + path + "\" --terminate-child";
    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    INFRA_CHECK(CreateProcessA(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup,
                               &process));
    INFRA_CHECK(WaitForSingleObject(process.hProcess, 15000) == WAIT_OBJECT_0);
    DWORD code = 0;
    INFRA_CHECK(GetExitCodeProcess(process.hProcess, &code));
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    // ucrt 的 abort 默认带 _CALL_REPORTFAULT。x64 上先 __fastfail，进程码是
    // 0xC0000409，不会走到 _exit(3)。3 只留给关掉 report-fault 的运行库。
    INFRA_CHECK(code == 3 || code == 0xC0000409u);
#else
    const pid_t child = fork();
    INFRA_CHECK(child >= 0);
    if (child == 0) {
        const int code = RunTerminateChild();
        _exit(code);
    }
    int status = 0;
    INFRA_CHECK(waitpid(child, &status, 0) == child);
    INFRA_CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
#endif
}

void TestNoAllocOnEcho() {
    TcpEngineOptions options = Small();
    options.read_buffer_bytes = 64;
    options.max_queued_buffers = 2;
    options.max_connections = 1;
    options.accept_batch = 1;
    struct Echo {
        TcpEngine* engine = nullptr;
        std::vector<Buffer> pool;
        std::uint32_t next = 0;
        bool failed = false;
    } echo;
    echo.pool.resize(12000);
    for (auto& buffer : echo.pool) buffer.Resize(64);
    Runner runner(Make(options));
    echo.engine = runner.engine.get();
    INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
        [](void* user, Connection connection, ByteView bytes) {
            auto* echo = static_cast<Echo*>(user);
            if (echo->next >= echo->pool.size() || bytes.size() > 64) {
                echo->failed = true;
                return;
            }
            Buffer& slot = echo->pool[echo->next++];
            if (slot.Size() != bytes.size()) slot.Resize(bytes.size());
            std::memcpy(slot.MutableView().data(), bytes.data(), bytes.size());
            if (!echo->engine->Write(connection, slot)) echo->failed = true;
        },
        &echo)));
    Gate gate;
    auto bound = runner.engine->Listen(
        Loopback(0),
        [](void* user, Connection connection) {
            auto* gate = static_cast<Gate*>(user);
            Buffer empty;
            std::lock_guard lock(gate->mu);
            gate->last = connection;
            ++gate->accepts;
            gate->cv.notify_all();
        },
        &gate);
    INFRA_CHECK(bound.has_value());
    runner.Start();
    const Socket fd = Dial(bound->port);
    INFRA_CHECK(fd != kInvalid);
    gate.WaitAccepts(1);
    {
        // 打开的连接上，空缓冲是成功的空操作。必须发生在引擎线程。
        // 这里改由读回调之外的预热发送覆盖数据路径；空写在本地关闭测试的回调里断言。
    }
    std::byte payload[64];
    for (int i = 0; i < 64; ++i) payload[i] = static_cast<std::byte>(i);
    std::byte back[64];
    INFRA_CHECK(SendAll(fd, payload, sizeof(payload)));
    INFRA_CHECK(RecvExact(fd, back, sizeof(back)));
    INFRA_CHECK(std::memcmp(back, payload, sizeof(payload)) == 0);
    const auto before = g_allocs.load();
    for (int round = 0; round < 10000; ++round) {
        INFRA_CHECK(SendAll(fd, payload, sizeof(payload)));
        INFRA_CHECK(RecvExact(fd, back, sizeof(back)));
    }
    const auto after = g_allocs.load();
    INFRA_CHECK(!echo.failed);
    INFRA_CHECK(after == before);
    const auto obs = runner.engine->TestState();
    INFRA_CHECK(obs.max_recv_inflight <= 1);
    INFRA_CHECK(obs.max_send_inflight <= 1);
    CloseSocket(fd);
    runner.Stop();
    INFRA_CHECK(runner.run_ok);
}

void TestListenersReuseAndNodelayOff() {
    auto engine = Make();
    int opened = 0;
    for (; opened < 16; ++opened) {
        auto bound = engine->Listen(Loopback(0), [](void*, Connection) {}, nullptr);
        if (!bound) break;
    }
    INFRA_CHECK(opened == 16);
    const auto extra = engine->Listen(Loopback(0), [](void*, Connection) {}, nullptr);
    INFRA_CHECK(!extra && extra.error().code == Errc::resource_exhausted);
    const auto missing = engine->Listen(Loopback(0), nullptr, nullptr);
    INFRA_CHECK(!missing && missing.error().code == Errc::invalid_argument);

#if !defined(_WIN32)
    TcpEngineOptions shared = Small();
    shared.reuse_port = true;
    shared.max_connections = 32;
    Runner first(Make(shared));
    Runner second(Make(shared));
    std::atomic<int> hits{0};
    auto on_accept = [](void* user, Connection) {
        static_cast<std::atomic<int>*>(user)->fetch_add(1, std::memory_order_relaxed);
    };
    auto bound = first.engine->Listen(Loopback(0), on_accept, &hits);
    INFRA_CHECK(bound.has_value());
    INFRA_CHECK(bound->port != 0);
    auto again = second.engine->Listen(*bound, on_accept, &hits);
    INFRA_CHECK(again.has_value());
    first.Start();
    second.Start();
    for (int i = 0; i < 8; ++i) {
        const Socket fd = Dial(bound->port);
        INFRA_CHECK(fd != kInvalid);
        CloseSocket(fd);
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (hits.load(std::memory_order_relaxed) < 8 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    INFRA_CHECK(hits.load(std::memory_order_relaxed) == 8);
    first.Stop();
    second.Stop();
    INFRA_CHECK(first.run_ok);
    INFRA_CHECK(second.run_ok);
#endif

    TcpEngineOptions delayed = Small();
    delayed.tcp_nodelay = false;
    Gate gate;
    Runner runner(Make(delayed));
    INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
        [](void* user, Connection connection, ByteView bytes) {
            auto* runner = static_cast<Runner*>(user);
            Buffer out(bytes.size());
            std::memcpy(out.MutableView().data(), bytes.data(), bytes.size());
            NoteFault(static_cast<bool>(runner->engine->Write(connection, out)), "nodelay echo");
        },
        &runner)));
    auto nodelay_bound = runner.engine->Listen(
        Loopback(0),
        [](void* user, Connection) {
            auto* gate = static_cast<Gate*>(user);
            std::lock_guard lock(gate->mu);
            ++gate->accepts;
            gate->cv.notify_all();
        },
        &gate);
    INFRA_CHECK(nodelay_bound.has_value());
    runner.Start();
    const Socket fd = Dial(nodelay_bound->port);
    INFRA_CHECK(fd != kInvalid);
    gate.WaitAccepts(1);
    const std::byte payload[]{std::byte{1}, std::byte{0}, std::byte{2}};
    INFRA_CHECK(SendAll(fd, payload, sizeof(payload)));
    std::byte back[3];
    INFRA_CHECK(RecvExact(fd, back, sizeof(back)));
    INFRA_CHECK(std::memcmp(back, payload, sizeof(payload)) == 0);
    CloseSocket(fd);
    runner.Stop();
    INFRA_CHECK(runner.run_ok);
}

void TestShutdownWriteKeepsRead() {
    struct State {
        Runner* runner = nullptr;
        Gate gate;
        Connection live{};
        bool shut_ok = false;
        bool write_rejected = false;
        bool stale_shut = false;
    } state;
    Runner runner(Make());
    state.runner = &runner;
    INFRA_CHECK(static_cast<bool>(runner.engine->SetCloseHandler(
        [](void* user, Connection connection, const infra::Error& error) {
            auto* state = static_cast<State*>(user);
            const auto stale = state->runner->engine->ShutdownWrite(connection);
            std::lock_guard lock(state->gate.mu);
            ++state->gate.closes;
            state->gate.close_code = error.code;
            state->stale_shut = !stale && stale.error().code == Errc::closed;
            state->gate.cv.notify_all();
        },
        &state)));
    INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
        [](void* user, Connection, ByteView bytes) {
            auto* state = static_cast<State*>(user);
            std::lock_guard lock(state->gate.mu);
            state->gate.received.insert(state->gate.received.end(), bytes.begin(), bytes.end());
            state->gate.cv.notify_all();
        },
        &state)));
    auto bound = runner.engine->Listen(
        Loopback(0),
        [](void* user, Connection connection) {
            auto* state = static_cast<State*>(user);
            Buffer payload(3);
            auto view = payload.MutableView();
            view[0] = std::byte{9};
            view[1] = std::byte{8};
            view[2] = std::byte{7};
            const bool wrote = static_cast<bool>(state->runner->engine->Write(connection, payload));
            const auto shut = state->runner->engine->ShutdownWrite(connection);
            const auto again = state->runner->engine->ShutdownWrite(connection);
            Buffer extra(1);
            extra.MutableView()[0] = std::byte{1};
            const auto denied = state->runner->engine->Write(connection, extra);
            std::lock_guard lock(state->gate.mu);
            state->live = connection;
            state->shut_ok = wrote && static_cast<bool>(shut) && static_cast<bool>(again);
            state->write_rejected = !denied && denied.error().code == Errc::closed && extra.Size() == 1;
            ++state->gate.accepts;
            state->gate.cv.notify_all();
        },
        &state);
    INFRA_CHECK(bound.has_value());
    runner.Start();
    const Socket fd = Dial(bound->port);
    INFRA_CHECK(fd != kInvalid);
    state.gate.WaitAccepts(1);
    INFRA_CHECK(state.shut_ok);
    INFRA_CHECK(state.write_rejected);
    const auto busy = runner.engine->ShutdownWrite(state.live);
    INFRA_CHECK(!busy && busy.error().code == Errc::busy);
    std::byte back[3]{};
    INFRA_CHECK(RecvExact(fd, back, sizeof(back)));
    INFRA_CHECK(back[0] == std::byte{9} && back[1] == std::byte{8} && back[2] == std::byte{7});
    std::byte end{};
    INFRA_CHECK(RecvSome(fd, &end, 1) == 0);
    const std::byte more{0x5A};
    INFRA_CHECK(SendAll(fd, &more, 1));
    CloseSocket(fd);
    state.gate.WaitCloses(1);
    INFRA_CHECK(state.gate.close_code == Errc::closed);
    INFRA_CHECK(state.gate.closes == 1);
    INFRA_CHECK(state.stale_shut);
    INFRA_CHECK(state.gate.received.size() == 1 && state.gate.received[0] == more);
    INFRA_CHECK(runner.engine->Stats().connections == 0);
    runner.Stop();
    INFRA_CHECK(runner.run_ok);
}

void TestProvidedMultishotRecv() {
    TcpEngineOptions options = Small();
    options.provided_multishot_recv = true;
    options.read_buffer_bytes = 32;
    options.max_queued_buffers = 128;
#if defined(_WIN32)
    auto created = TcpEngine::Create(options);
    INFRA_CHECK(!created);
    INFRA_CHECK(created.error().code == Errc::not_supported);
#else
    Gate gate;
    auto engine = TcpEngine::Create(options);
    INFRA_CHECK(engine.has_value());
    Runner runner(std::move(*engine));
    INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
        [](void* user, Connection connection, ByteView bytes) {
            auto* runner = static_cast<Runner*>(user);
            Buffer out(bytes.size());
            std::memcpy(out.MutableView().data(), bytes.data(), bytes.size());
            NoteFault(static_cast<bool>(runner->engine->Write(connection, out)), "multishot echo");
        },
        &runner)));
    INFRA_CHECK(static_cast<bool>(runner.engine->SetCloseHandler(
        [](void* user, Connection, const infra::Error& error) {
            auto* gate = static_cast<Gate*>(user);
            std::lock_guard lock(gate->mu);
            ++gate->closes;
            gate->close_code = error.code;
            gate->cv.notify_all();
        },
        &gate)));
    auto bound = runner.engine->Listen(
        Loopback(0),
        [](void* user, Connection) {
            auto* gate = static_cast<Gate*>(user);
            std::lock_guard lock(gate->mu);
            ++gate->accepts;
            gate->cv.notify_all();
        },
        &gate);
    INFRA_CHECK(bound.has_value());
    runner.Start();
    const Socket fd = Dial(bound->port);
    INFRA_CHECK(fd != kInvalid);
    gate.WaitAccepts(1);
    std::vector<std::byte> payload(4000);
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<std::byte>((i * 17u) & 0xffu);
    }
    INFRA_CHECK(SendAll(fd, payload.data(), payload.size()));
    std::vector<std::byte> back(payload.size());
    INFRA_CHECK(RecvExact(fd, back.data(), back.size()));
    INFRA_CHECK(back == payload);
    ::shutdown(fd, SHUT_WR);
    gate.WaitCloses(1);
    INFRA_CHECK(gate.close_code == Errc::closed);
    CloseSocket(fd);
    runner.Stop();
    INFRA_CHECK(runner.run_ok);
    INFRA_CHECK(runner.engine->Stats().connections == 0);
#endif
}

void TestEmptyWriteOnEngineThread() {
    struct State {
        Runner* runner = nullptr;
        bool empty_ok = false;
        Gate gate;
    } state;
    Runner runner(Make());
    state.runner = &runner;
    auto bound = runner.engine->Listen(
        Loopback(0),
        [](void* user, Connection connection) {
            auto* state = static_cast<State*>(user);
            Buffer empty;
            const auto status = state->runner->engine->Write(connection, empty);
            std::lock_guard lock(state->gate.mu);
            state->empty_ok = static_cast<bool>(status) && empty.Empty();
            ++state->gate.accepts;
            state->gate.cv.notify_all();
        },
        &state);
    INFRA_CHECK(bound.has_value());
    runner.Start();
    const Socket fd = Dial(bound->port);
    INFRA_CHECK(fd != kInvalid);
    state.gate.WaitAccepts(1);
    INFRA_CHECK(state.empty_ok);
    const auto run_again = state.runner->engine->Run();
    INFRA_CHECK(!run_again && run_again.error().code == Errc::busy);
    CloseSocket(fd);
    runner.Stop();
    INFRA_CHECK(runner.run_ok);
}

void TestIdleTimeout() {
    TcpEngineOptions options = Small();
    options.idle_timeout_ms = 800;
    struct State {
        Gate gate;
        Connection mine{};
        bool mine_set = false;
        int mine_closes = 0;
        Errc mine_code = Errc::internal_error;
    } state;
    auto engine = TcpEngine::Create(options);
    INFRA_CHECK(engine.has_value());
    Runner runner(std::move(*engine));
    INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
        [](void* user, Connection connection, ByteView bytes) {
            auto* state = static_cast<State*>(user);
            std::lock_guard lock(state->gate.mu);
            if (!bytes.empty() && bytes[0] == std::byte{0x11}) {
                state->mine = connection;
                state->mine_set = true;
                state->gate.received.insert(state->gate.received.end(), bytes.begin(), bytes.end());
            }
            state->gate.cv.notify_all();
        },
        &state)));
    INFRA_CHECK(static_cast<bool>(runner.engine->SetCloseHandler(
        [](void* user, Connection connection, const infra::Error& error) {
            auto* state = static_cast<State*>(user);
            std::lock_guard lock(state->gate.mu);
            if (state->mine_set && connection == state->mine) {
                ++state->mine_closes;
                state->mine_code = error.code;
            }
            ++state->gate.closes;
            state->gate.cv.notify_all();
        },
        &state)));
    auto bound = runner.engine->Listen(
        Loopback(0),
        [](void* user, Connection) {
            auto* state = static_cast<State*>(user);
            std::lock_guard lock(state->gate.mu);
            ++state->gate.accepts;
            state->gate.cv.notify_all();
        },
        &state);
    INFRA_CHECK(bound.has_value());
    runner.Start();
    const Socket fd = Dial(bound->port);
    INFRA_CHECK(fd != kInvalid);
    state.gate.WaitAccepts(1);
    const std::byte ping{0x11};
    for (int i = 0; i < 3; ++i) {
        INFRA_CHECK(SendAll(fd, &ping, 1));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    {
        std::unique_lock lock(state.gate.mu);
        INFRA_CHECK(state.gate.cv.wait_for(lock, std::chrono::seconds(2), [&] {
            return state.mine_set && !state.gate.received.empty();
        }));
        INFRA_CHECK(state.mine_closes == 0);
    }
    {
        std::unique_lock lock(state.gate.mu);
        INFRA_CHECK(state.gate.cv.wait_for(lock, std::chrono::seconds(5), [&] {
            return state.mine_closes >= 1;
        }));
    }
    INFRA_CHECK(state.mine_code == Errc::closed);
    INFRA_CHECK(state.mine_closes == 1);
    std::byte buf{};
    INFRA_CHECK(RecvSome(fd, &buf, 1) == 0);
    CloseSocket(fd);
    runner.Stop();
    INFRA_CHECK(runner.run_ok);
    INFRA_CHECK(runner.engine->Stats().connections == 0);
}

void TestWriteTimeout() {
    TcpEngineOptions options = Small();
    options.write_timeout_ms = 400;
    options.max_queued_bytes = 8ull * 1024ull * 1024ull;
    options.max_queued_buffers = 4;
    struct State {
        Runner* runner = nullptr;
        Gate gate;
        Connection mine{};
        bool mine_set = false;
        bool sndbuf_ok = false;
        int mine_closes = 0;
        Errc mine_code = Errc::internal_error;
    } state;
    auto engine = TcpEngine::Create(options);
    INFRA_CHECK(engine.has_value());
    Runner runner(std::move(*engine));
    state.runner = &runner;
    INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
        [](void* user, Connection connection, ByteView bytes) {
            auto* state = static_cast<State*>(user);
            if (bytes.empty() || bytes[0] != std::byte{0x22}) return;
            {
                std::lock_guard lock(state->gate.mu);
                state->mine = connection;
                state->mine_set = true;
            }
            Buffer blob(4 * 1024 * 1024);
            std::memset(blob.MutableView().data(), 0x5a, blob.Size());
            NoteFault(static_cast<bool>(state->runner->engine->Write(connection, blob)), "write timeout payload");
            state->gate.cv.notify_all();
        },
        &state)));
    INFRA_CHECK(static_cast<bool>(runner.engine->SetCloseHandler(
        [](void* user, Connection connection, const infra::Error& error) {
            auto* state = static_cast<State*>(user);
            std::lock_guard lock(state->gate.mu);
            if (state->mine_set && connection == state->mine) {
                ++state->mine_closes;
                state->mine_code = error.code;
            }
            ++state->gate.closes;
            state->gate.cv.notify_all();
        },
        &state)));
    auto bound = runner.engine->Listen(
        Loopback(0),
        [](void* user, Connection connection) {
            auto* state = static_cast<State*>(user);
            // Windows 上非 0 的 SO_SNDBUF 只表示「已拷进内核」。环回会把 4MB 收进去，
            // 完成随即到达，写超时被取消。0 表示完成要等对端确认；对端窗口满且不读时发送停住。
            state->sndbuf_ok = static_cast<bool>(state->runner->engine->TestSetSendBuffer(connection, 0));
            NoteFault(state->sndbuf_ok, "write timeout sndbuf");
            std::lock_guard lock(state->gate.mu);
            ++state->gate.accepts;
            state->gate.cv.notify_all();
        },
        &state);
    INFRA_CHECK(bound.has_value());
    runner.Start();
    // 对端窗口也要小。Windows 环回的默认窗口能吞下 4MB，发送会做完，超时不会发生。
    const Socket fd = DialWithWindow(bound->port, 4096);
    INFRA_CHECK(fd != kInvalid);
    state.gate.WaitAccepts(1);
    INFRA_CHECK(state.sndbuf_ok);
    const std::byte ping{0x11};
    INFRA_CHECK(SendAll(fd, &ping, 1));
    std::this_thread::sleep_for(std::chrono::milliseconds(900));
    {
        std::lock_guard lock(state.gate.mu);
        INFRA_CHECK(state.mine_closes == 0);
    }
    const std::byte stall{0x22};
    INFRA_CHECK(SendAll(fd, &stall, 1));
    {
        std::unique_lock lock(state.gate.mu);
        INFRA_CHECK(state.gate.cv.wait_for(lock, std::chrono::seconds(5), [&] {
                        return state.mine_closes >= 1;
                    }) &&
                    "write-timeout");
    }
    INFRA_CHECK(state.mine_code == Errc::closed);
    INFRA_CHECK(state.mine_closes == 1);
    bool ended = false;
    std::byte buf[4096];
    for (int i = 0; i < 2048 && !ended; ++i) {
        const int n = RecvSome(fd, buf, sizeof(buf));
        // 取消在途发送再关闭，Linux 给出 EOF，Windows 可能给出连接重置。
        if (n <= 0) ended = true;
    }
    INFRA_CHECK(ended);
    CloseSocket(fd);
    runner.Stop();
    INFRA_CHECK(runner.run_ok);
    INFRA_CHECK(runner.engine->Stats().connections == 0);
    INFRA_CHECK(runner.engine->Stats().bytes_received >= 2);
}

void TestSendZeroCopy() {
    TcpEngineOptions options = Small();
    options.send_zero_copy = true;
    options.read_buffer_bytes = 4096;
    options.max_queued_buffers = 64;
#if defined(_WIN32)
    auto created = TcpEngine::Create(options);
    INFRA_CHECK(!created);
    INFRA_CHECK(created.error().code == Errc::not_supported);
#else
    Gate gate;
    auto engine = TcpEngine::Create(options);
    INFRA_CHECK(engine.has_value());
    Runner runner(std::move(*engine));
    INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
        [](void* user, Connection connection, ByteView bytes) {
            auto* runner = static_cast<Runner*>(user);
            Buffer out(bytes.size());
            std::memcpy(out.MutableView().data(), bytes.data(), bytes.size());
            NoteFault(static_cast<bool>(runner->engine->Write(connection, out)), "zero-copy echo");
        },
        &runner)));
    INFRA_CHECK(static_cast<bool>(runner.engine->SetCloseHandler(
        [](void* user, Connection, const infra::Error& error) {
            auto* gate = static_cast<Gate*>(user);
            std::lock_guard lock(gate->mu);
            ++gate->closes;
            gate->close_code = error.code;
            gate->cv.notify_all();
        },
        &gate)));
    auto bound = runner.engine->Listen(
        Loopback(0),
        [](void* user, Connection) {
            auto* gate = static_cast<Gate*>(user);
            std::lock_guard lock(gate->mu);
            ++gate->accepts;
            gate->cv.notify_all();
        },
        &gate);
    INFRA_CHECK(bound.has_value());
    runner.Start();
    const Socket fd = Dial(bound->port);
    INFRA_CHECK(fd != kInvalid);
    gate.WaitAccepts(1);
    std::vector<std::byte> payload(65536);
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<std::byte>((i * 13u) & 0xffu);
    }
    INFRA_CHECK(SendAll(fd, payload.data(), payload.size()));
    std::vector<std::byte> back(payload.size());
    INFRA_CHECK(RecvExact(fd, back.data(), back.size()));
    INFRA_CHECK(back == payload);
    ::shutdown(fd, SHUT_WR);
    gate.WaitCloses(1);
    INFRA_CHECK(gate.close_code == Errc::closed);
    INFRA_CHECK(gate.closes == 1);
    CloseSocket(fd);
    runner.Stop();
    INFRA_CHECK(runner.run_ok);
    INFRA_CHECK(runner.engine->Stats().connections == 0);
#endif
}

#if !defined(_WIN32)
int CountFds() {
    int count = 0;
    DIR* dir = ::opendir("/proc/self/fd");
    if (dir == nullptr) return -1;
    while (::readdir(dir) != nullptr) ++count;
    ::closedir(dir);
    return count > 2 ? count - 2 : 0;
}
#endif

bool OptionalFeature(const infra::Error& error) {
    return error.code == Errc::not_supported || error.code == Errc::permission_denied;
}

void TestFixedFileAccept() {
    TcpEngineOptions options = Small();
    options.fixed_file_accept = true;
#if defined(_WIN32)
    auto created = TcpEngine::Create(options);
    INFRA_CHECK(!created);
    INFRA_CHECK(created.error().code == Errc::not_supported);
#else
    auto engine = TcpEngine::Create(options);
    if (!engine) {
        INFRA_CHECK(OptionalFeature(engine.error()));
        return;
    }
    Gate gate;
    Runner runner(std::move(*engine));
    INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
        [](void* user, Connection connection, ByteView bytes) {
            auto* runner = static_cast<Runner*>(user);
            Buffer out(bytes.size());
            std::memcpy(out.MutableView().data(), bytes.data(), bytes.size());
            NoteFault(static_cast<bool>(runner->engine->Write(connection, out)), "fixed-file echo");
        },
        &runner)));
    INFRA_CHECK(static_cast<bool>(runner.engine->SetCloseHandler(
        [](void* user, Connection, const infra::Error& error) {
            auto* gate = static_cast<Gate*>(user);
            std::lock_guard lock(gate->mu);
            ++gate->closes;
            gate->close_code = error.code;
            gate->cv.notify_all();
        },
        &gate)));
    auto bound = runner.engine->Listen(
        Loopback(0),
        [](void* user, Connection) {
            auto* gate = static_cast<Gate*>(user);
            std::lock_guard lock(gate->mu);
            ++gate->accepts;
            gate->cv.notify_all();
        },
        &gate);
    INFRA_CHECK(bound.has_value());
    runner.Start();
    const int before = CountFds();
    const std::vector<std::byte> payload{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{9}};
    for (int round = 0; round < 2; ++round) {
        const Socket fd = Dial(bound->port);
        INFRA_CHECK(fd != kInvalid);
        gate.WaitAccepts(round + 1);
        if (round == 0) INFRA_CHECK(CountFds() == before + 1);
        INFRA_CHECK(SendAll(fd, payload.data(), payload.size()));
        std::vector<std::byte> back(payload.size());
        INFRA_CHECK(RecvExact(fd, back.data(), back.size()));
        INFRA_CHECK(back == payload);
        ::shutdown(fd, SHUT_WR);
        gate.WaitCloses(round + 1);
        CloseSocket(fd);
    }
    INFRA_CHECK(gate.close_code == Errc::closed);
    INFRA_CHECK(gate.closes == 2);
    runner.Stop();
    INFRA_CHECK(runner.run_ok);
    INFRA_CHECK(runner.engine->Stats().connections == 0);
#endif
}

void TestFixedFileConnect() {
    TcpEngineOptions options = Small();
    options.fixed_file_accept = true;
    options.max_connections = 1;
    options.accept_batch = 1;
#if defined(_WIN32)
    auto created = TcpEngine::Create(options);
    INFRA_CHECK(!created);
    INFRA_CHECK(created.error().code == Errc::not_supported);
#else
    auto engine = TcpEngine::Create(options);
    if (!engine) {
        INFRA_CHECK(OptionalFeature(engine.error()));
        return;
    }
    const Socket listen_fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
    INFRA_CHECK(listen_fd >= 0);
    const int on = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    INFRA_CHECK(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    INFRA_CHECK(::listen(listen_fd, 4) == 0);
    socklen_t len = sizeof(addr);
    INFRA_CHECK(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
    const auto port = ntohs(addr.sin_port);
    struct State {
        Runner* runner = nullptr;
        Gate gate;
        std::uint16_t port = 0;
    } state;
    state.port = port;
    Runner runner(std::move(*engine));
    state.runner = &runner;
    const std::vector<std::byte> payload{std::byte{7}, std::byte{8}, std::byte{9}, std::byte{1}};
    INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
        [](void* user, Connection connection, ByteView bytes) {
            auto* runner = static_cast<Runner*>(user);
            Buffer out(bytes.size());
            std::memcpy(out.MutableView().data(), bytes.data(), bytes.size());
            NoteFault(static_cast<bool>(runner->engine->Write(connection, out)), "fixed connect echo");
        },
        &runner)));
    INFRA_CHECK(static_cast<bool>(runner.engine->SetCloseHandler(
        [](void* user, Connection, const infra::Error& error) {
            auto* state = static_cast<State*>(user);
            std::lock_guard lock(state->gate.mu);
            ++state->gate.closes;
            state->gate.close_code = error.code;
            if (state->gate.closes == 1) {
                NoteFault(static_cast<bool>(state->runner->engine->Connect(
                              Loopback(state->port),
                              [](void*, infra::Result<Connection> result) {
                                  NoteFault(result.has_value(), "second fixed connect");
                              },
                              nullptr)),
                          "reuse fixed connect slot");
            }
            state->gate.cv.notify_all();
        },
        &state)));
    INFRA_CHECK(static_cast<bool>(runner.engine->Connect(
        Loopback(port),
        [](void* user, infra::Result<Connection> result) {
            auto* gate = static_cast<Gate*>(user);
            std::lock_guard lock(gate->mu);
            if (result) ++gate->accepts;
            gate->cv.notify_all();
        },
        &state.gate)));
    const int before = CountFds();
    runner.Start();
    auto take = [&]() {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(listen_fd, &fds);
        timeval tv{};
        tv.tv_sec = 2;
        INFRA_CHECK(::select(listen_fd + 1, &fds, nullptr, nullptr, &tv) == 1);
        const Socket accepted = ::accept(listen_fd, nullptr, nullptr);
        INFRA_CHECK(accepted >= 0);
        SetTimeout(accepted);
        return accepted;
    };
    const Socket first = take();
    state.gate.WaitAccepts(1);
    INFRA_CHECK(CountFds() == before + 1);
    INFRA_CHECK(SendAll(first, payload.data(), payload.size()));
    std::vector<std::byte> back(payload.size());
    INFRA_CHECK(RecvExact(first, back.data(), back.size()));
    INFRA_CHECK(back == payload);
    ::shutdown(first, SHUT_WR);
    state.gate.WaitCloses(1);
    CloseSocket(first);
    const Socket second = take();
    INFRA_CHECK(CountFds() == before + 1);
    INFRA_CHECK(SendAll(second, payload.data(), payload.size()));
    INFRA_CHECK(RecvExact(second, back.data(), back.size()));
    INFRA_CHECK(back == payload);
    ::shutdown(second, SHUT_WR);
    state.gate.WaitCloses(2);
    INFRA_CHECK(state.gate.close_code == Errc::closed);
    CloseSocket(second);
    runner.Stop();
    INFRA_CHECK(runner.run_ok);
    INFRA_CHECK(runner.engine->Stats().connections == 0);
    INFRA_CHECK(runner.engine->Stats().bytes_received >= payload.size() * 2);
    INFRA_CHECK(runner.engine->Stats().bytes_sent >= payload.size() * 2);
    CloseSocket(listen_fd);
#endif
}

void TestSqpoll() {
    TcpEngineOptions options = Small();
    options.sqpoll = true;
#if defined(_WIN32)
    auto created = TcpEngine::Create(options);
    INFRA_CHECK(!created);
    INFRA_CHECK(created.error().code == Errc::not_supported);
#else
    auto engine = TcpEngine::Create(options);
    if (!engine) {
        INFRA_CHECK(OptionalFeature(engine.error()));
        return;
    }
    Gate gate;
    Runner runner(std::move(*engine));
    INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
        [](void* user, Connection connection, ByteView bytes) {
            auto* runner = static_cast<Runner*>(user);
            Buffer out(bytes.size());
            std::memcpy(out.MutableView().data(), bytes.data(), bytes.size());
            NoteFault(static_cast<bool>(runner->engine->Write(connection, out)), "sqpoll echo");
        },
        &runner)));
    INFRA_CHECK(static_cast<bool>(runner.engine->SetCloseHandler(
        [](void* user, Connection, const infra::Error& error) {
            auto* gate = static_cast<Gate*>(user);
            std::lock_guard lock(gate->mu);
            ++gate->closes;
            gate->close_code = error.code;
            gate->cv.notify_all();
        },
        &gate)));
    auto bound = runner.engine->Listen(
        Loopback(0),
        [](void* user, Connection) {
            auto* gate = static_cast<Gate*>(user);
            std::lock_guard lock(gate->mu);
            ++gate->accepts;
            gate->cv.notify_all();
        },
        &gate);
    INFRA_CHECK(bound.has_value());
    runner.Start();
    const Socket fd = Dial(bound->port);
    INFRA_CHECK(fd != kInvalid);
    gate.WaitAccepts(1);
    const std::vector<std::byte> payload{std::byte{4}, std::byte{5}, std::byte{6}};
    INFRA_CHECK(SendAll(fd, payload.data(), payload.size()));
    std::vector<std::byte> back(payload.size());
    INFRA_CHECK(RecvExact(fd, back.data(), back.size()));
    INFRA_CHECK(back == payload);
    ::shutdown(fd, SHUT_WR);
    gate.WaitCloses(1);
    INFRA_CHECK(gate.close_code == Errc::closed);
    CloseSocket(fd);
    runner.Stop();
    INFRA_CHECK(runner.run_ok);
    INFRA_CHECK(runner.engine->Stats().connections == 0);
#endif
}

void TestStabilityUnderFaults() {
    const int before = CountDescriptors();
    struct JoinThreads {
        std::vector<std::thread> threads;
        ~JoinThreads() {
            for (auto& thread : threads) {
                if (thread.joinable()) thread.join();
            }
        }
    };
    auto fill = [](std::byte* data, std::size_t size, int seed) {
        std::uint32_t state = static_cast<std::uint32_t>(seed) * 0x9E3779B9u + 1u;
        for (std::size_t i = 0; i < size; ++i) {
            state = state * 1664525u + 1013904223u;
            data[i] = static_cast<std::byte>(state >> 24);
        }
        if (size > 0) data[0] = std::byte{0x7A};
    };

    {
        TcpEngineOptions options = Small();
        options.max_connections = 64;
        options.read_buffer_bytes = 1024;
        options.max_queued_buffers = 32;
        options.max_queued_bytes = 1024ull * 1024ull;
        options.accept_batch = 16;
        Gate gate;
        Runner runner(Make(options));
        INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
            [](void* user, Connection connection, ByteView bytes) {
                auto* runner = static_cast<Runner*>(user);
                if (bytes.empty()) return;
                Buffer out(bytes.size());
                std::memcpy(out.MutableView().data(), bytes.data(), bytes.size());
                NoteFault(static_cast<bool>(runner->engine->Write(connection, out)), "stability echo");
            },
            &runner)));
        INFRA_CHECK(static_cast<bool>(runner.engine->SetCloseHandler(
            [](void* user, Connection, const infra::Error&) {
                auto* gate = static_cast<Gate*>(user);
                std::lock_guard lock(gate->mu);
                ++gate->closes;
                gate->cv.notify_all();
            },
            &gate)));
        auto bound = runner.engine->Listen(
            Loopback(0),
            [](void* user, Connection) {
                auto* gate = static_cast<Gate*>(user);
                std::lock_guard lock(gate->mu);
                ++gate->accepts;
                gate->cv.notify_all();
            },
            &gate);
        INFRA_CHECK(bound.has_value() && "stability listen");
        runner.Start();
        constexpr int kEcho = 16;
        constexpr int kRounds = 3;
        JoinThreads echo;
        std::atomic<int> echo_ok{0};
        std::atomic<int> resets{0};
        std::atomic<int> drops{0};
        for (int i = 0; i < kEcho; ++i) {
            echo.threads.emplace_back([&, i] {
                const Socket fd = Dial(bound->port);
                if (fd == kInvalid) return;
                bool ok = true;
                for (int round = 0; round < kRounds && ok; ++round) {
                    std::byte payload[900];
                    fill(payload, sizeof(payload), i * 17 + round);
                    std::byte back[sizeof(payload)];
                    ok = SendAll(fd, payload, sizeof(payload)) && RecvExact(fd, back, sizeof(back)) &&
                         std::memcmp(payload, back, sizeof(payload)) == 0;
                }
#if defined(_WIN32)
                ::shutdown(fd, SD_SEND);
#else
                ::shutdown(fd, SHUT_WR);
#endif
                CloseSocket(fd);
                if (ok) echo_ok.fetch_add(1, std::memory_order_relaxed);
            });
        }
        echo.threads.emplace_back([&] {
            for (int i = 0; i < 8; ++i) {
                const Socket fd = Dial(bound->port);
                if (fd == kInvalid) continue;
                const std::byte ping{0x7A};
                (void)SendAll(fd, &ping, 1);
                ResetPeer(fd);
                resets.fetch_add(1, std::memory_order_relaxed);
            }
        });
        echo.threads.emplace_back([&] {
            for (int i = 0; i < 8; ++i) {
                const Socket fd = Dial(bound->port);
                if (fd == kInvalid) continue;
                CloseSocket(fd);
                drops.fetch_add(1, std::memory_order_relaxed);
            }
        });
        for (auto& thread : echo.threads) thread.join();
        echo.threads.clear();
        INFRA_CHECK(echo_ok.load() == kEcho && "stability echo");
        INFRA_CHECK(resets.load() == 8 && "stability resets");
        INFRA_CHECK(drops.load() == 8 && "stability drops");
        gate.WaitCloses(kEcho + 16);
        runner.Stop();
        INFRA_CHECK(runner.run_ok && "stability echo run");
        INFRA_CHECK(runner.engine->Stats().connections == 0 && "stability echo connections");
        INFRA_CHECK(runner.engine->Stats().bytes_received >= static_cast<std::uint64_t>(kEcho * kRounds * 900));
        INFRA_CHECK(runner.engine->Stats().bytes_sent >= static_cast<std::uint64_t>(kEcho * kRounds * 900));
    }

    {
        struct State {
            Runner* runner = nullptr;
            Gate gate;
            int throws_left = 1;
            bool queue_kept = false;
        } state;
        TcpEngineOptions options = Small();
        options.max_connections = 8;
        options.max_queued_buffers = 4;
        options.max_queued_bytes = 4096;
        Runner runner(Make(options));
        state.runner = &runner;
        INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
            [](void* user, Connection connection, ByteView bytes) {
                auto* state = static_cast<State*>(user);
                if (bytes.empty()) return;
                if (bytes[0] == std::byte{0xEE} && state->throws_left > 0) {
                    --state->throws_left;
                    throw std::runtime_error("stability read");
                }
                if (bytes[0] == std::byte{0x51}) {
                    Buffer lead(3000);
                    std::memset(lead.MutableView().data(), 0x51, lead.Size());
                    NoteFault(static_cast<bool>(state->runner->engine->Write(connection, lead)), "stability lead");
                    Buffer kept(2000);
                    std::memset(kept.MutableView().data(), 0x51, kept.Size());
                    const auto denied = state->runner->engine->Write(connection, kept);
                    {
                        std::lock_guard lock(state->gate.mu);
                        state->queue_kept = !denied && denied.error().code == Errc::queue_full && kept.Size() == 2000;
                        state->gate.cv.notify_all();
                    }
                    return;
                }
                Buffer out(bytes.size());
                std::memcpy(out.MutableView().data(), bytes.data(), bytes.size());
                NoteFault(static_cast<bool>(state->runner->engine->Write(connection, out)), "stability after fault");
            },
            &state)));
        INFRA_CHECK(static_cast<bool>(runner.engine->SetCloseHandler(
            [](void* user, Connection, const infra::Error&) {
                auto* state = static_cast<State*>(user);
                std::lock_guard lock(state->gate.mu);
                ++state->gate.closes;
                state->gate.cv.notify_all();
            },
            &state)));
        auto bound = runner.engine->Listen(
            Loopback(0),
            [](void* user, Connection) {
                auto* state = static_cast<State*>(user);
                std::lock_guard lock(state->gate.mu);
                ++state->gate.accepts;
                state->gate.cv.notify_all();
            },
            &state);
        INFRA_CHECK(bound.has_value());
        runner.Start();
        const Socket thrown = Dial(bound->port);
        INFRA_CHECK(thrown != kInvalid);
        const std::byte boom{0xEE};
        INFRA_CHECK(SendAll(thrown, &boom, 1));
        state.gate.WaitCloses(1);
        CloseSocket(thrown);
        INFRA_CHECK(runner.engine->Stats().callback_exceptions >= 1 && "stability exception");

        const Socket probe = DialWithWindow(bound->port, 1024);
        INFRA_CHECK(probe != kInvalid);
        const std::byte stall{0x51};
        INFRA_CHECK(SendAll(probe, &stall, 1));
        std::byte ack{};
        INFRA_CHECK(RecvExact(probe, &ack, 1) && ack == std::byte{0x51} && "stability backpressure");
        {
            std::unique_lock lock(state.gate.mu);
            INFRA_CHECK(state.gate.cv.wait_for(lock, std::chrono::seconds(2), [&] { return state.queue_kept; }) &&
                        "stability queue_full keeps buffer");
        }
        CloseSocket(probe);

        const Socket again = Dial(bound->port);
        INFRA_CHECK(again != kInvalid);
        const std::byte ping{0x7A};
        INFRA_CHECK(SendAll(again, &ping, 1));
        INFRA_CHECK(RecvExact(again, &ack, 1) && ack == std::byte{0x7A} && "stability survives fault");
        CloseSocket(again);
        runner.Stop();
        INFRA_CHECK(runner.run_ok && "stability fault run");
        INFRA_CHECK(runner.engine->Stats().connections == 0);
    }

    {
        TcpEngineOptions options = Small();
        options.max_connections = 4;
        options.accept_batch = 2;
        Gate gate;
        Runner runner(Make(options));
        INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
            [](void*, Connection, ByteView) {}, nullptr)));
        INFRA_CHECK(static_cast<bool>(runner.engine->SetCloseHandler(
            [](void* user, Connection, const infra::Error&) {
                auto* gate = static_cast<Gate*>(user);
                std::lock_guard lock(gate->mu);
                ++gate->closes;
                gate->cv.notify_all();
            },
            &gate)));
        auto bound = runner.engine->Listen(
            Loopback(0),
            [](void* user, Connection) {
                auto* gate = static_cast<Gate*>(user);
                std::lock_guard lock(gate->mu);
                ++gate->accepts;
                gate->cv.notify_all();
            },
            &gate);
        INFRA_CHECK(bound.has_value());
        runner.Start();
        std::vector<Socket> held;
        for (int i = 0; i < 4; ++i) {
            const Socket fd = Dial(bound->port);
            INFRA_CHECK(fd != kInvalid && "stability cap dial");
            held.push_back(fd);
        }
        gate.WaitAccepts(4);
        INFRA_CHECK(runner.engine->Stats().connections == 4 && "stability at cap");
        std::vector<Socket> extra;
        for (int i = 0; i < 6; ++i) {
            const Socket fd = Dial(bound->port);
            if (fd != kInvalid) extra.push_back(fd);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        INFRA_CHECK(runner.engine->Stats().connections <= 4 && "stability over cap");
        for (Socket fd : extra) CloseSocket(fd);
        for (Socket fd : held) CloseSocket(fd);
        for (int i = 0; i < 100 && runner.engine->Stats().connections != 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        INFRA_CHECK(runner.engine->Stats().connections == 0 && "stability cap drained");
        const Socket again = Dial(bound->port);
        INFRA_CHECK(again != kInvalid && "stability after cap");
        gate.WaitAccepts(5);
        CloseSocket(again);
        runner.Stop();
        INFRA_CHECK(runner.run_ok);
    }

    {
        Gate gate;
        Runner runner(Make());
        struct Box {
            Gate* gate = nullptr;
            int failures = 0;
        } box{&gate, 0};
        const auto refused = BindWithoutListen();
        INFRA_CHECK(static_cast<bool>(runner.engine->TestArmFastConnectFailure()));
        auto bound = runner.engine->Listen(
            Loopback(0),
            [](void* user, Connection) {
                auto* gate = static_cast<Gate*>(user);
                std::lock_guard lock(gate->mu);
                ++gate->accepts;
                gate->cv.notify_all();
            },
            &gate);
        INFRA_CHECK(bound.has_value());
        INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
            [](void* user, Connection connection, ByteView bytes) {
                auto* runner = static_cast<Runner*>(user);
                if (bytes.empty()) return;
                Buffer out(bytes.size());
                std::memcpy(out.MutableView().data(), bytes.data(), bytes.size());
                NoteFault(static_cast<bool>(runner->engine->Write(connection, out)), "stability after refuse");
            },
            &runner)));
        for (int i = 0; i < 8; ++i) {
            INFRA_CHECK(static_cast<bool>(runner.engine->Connect(
                Loopback(refused.port),
                [](void* user, infra::Result<Connection> result) {
                    auto* box = static_cast<Box*>(user);
                    std::lock_guard lock(box->gate->mu);
                    if (!result && result.error().code == Errc::io_error) ++box->failures;
                    box->gate->cv.notify_all();
                },
                &box)));
        }
        runner.Start();
        {
            std::unique_lock lock(gate.mu);
            INFRA_CHECK(gate.cv.wait_for(lock, std::chrono::seconds(3), [&] { return box.failures == 8; }) &&
                        "stability refused");
        }
        const Socket fd = Dial(bound->port);
        INFRA_CHECK(fd != kInvalid);
        const std::byte ping{0x7A};
        std::byte back{};
        INFRA_CHECK(SendAll(fd, &ping, 1));
        INFRA_CHECK(RecvExact(fd, &back, 1) && back == ping && "stability listen after refuse");
        CloseSocket(fd);
        runner.Stop();
        INFRA_CHECK(runner.run_ok && "stability refuse run");
        INFRA_CHECK(runner.engine->Stats().connections == 0);
        CloseSocket(refused.fd);
    }

    {
        TcpEngineOptions options = Small();
        options.max_connections = 32;
        options.read_buffer_bytes = 256;
        options.max_queued_buffers = 8;
        options.max_queued_bytes = 64ull * 1024ull;
        Runner runner(Make(options));
        INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
            [](void* user, Connection connection, ByteView bytes) {
                auto* runner = static_cast<Runner*>(user);
                if (bytes.empty()) return;
                Buffer out(bytes.size());
                std::memcpy(out.MutableView().data(), bytes.data(), bytes.size());
                (void)runner->engine->Write(connection, out);
            },
            &runner)));
        auto bound = runner.engine->Listen(Loopback(0), [](void*, Connection) {}, nullptr);
        INFRA_CHECK(bound.has_value());
        runner.Start();
        std::atomic<bool> go{true};
        JoinThreads load;
        for (int i = 0; i < 12; ++i) {
            load.threads.emplace_back([&, i] {
                const Socket fd = Dial(bound->port);
                if (fd == kInvalid) return;
                std::byte payload[128];
                fill(payload, sizeof(payload), i);
                std::byte back[sizeof(payload)];
                while (go.load(std::memory_order_relaxed)) {
                    if (!SendAll(fd, payload, sizeof(payload))) break;
                    if (!RecvExact(fd, back, sizeof(back))) break;
                }
                CloseSocket(fd);
            });
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        const auto started = std::chrono::steady_clock::now();
        go.store(false, std::memory_order_relaxed);
        runner.Stop();
        INFRA_CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(5) && "stability stop");
        INFRA_CHECK(runner.run_ok && "stability stop run");
        INFRA_CHECK(runner.engine->Stats().connections == 0 && "stability stop connections");
    }

    {
        TcpEngineOptions options = Small();
        options.idle_timeout_ms = 400;
        struct State {
            Gate gate;
            int silent_closes = 0;
            int active_closes = 0;
            Connection active{};
            bool active_set = false;
        } state;
        Runner runner(Make(options));
        INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
            [](void* user, Connection connection, ByteView bytes) {
                auto* state = static_cast<State*>(user);
                if (bytes.empty() || bytes[0] != std::byte{0x11}) return;
                std::lock_guard lock(state->gate.mu);
                state->active = connection;
                state->active_set = true;
                state->gate.cv.notify_all();
            },
            &state)));
        INFRA_CHECK(static_cast<bool>(runner.engine->SetCloseHandler(
            [](void* user, Connection connection, const infra::Error&) {
                auto* state = static_cast<State*>(user);
                std::lock_guard lock(state->gate.mu);
                if (state->active_set && connection == state->active) ++state->active_closes;
                else ++state->silent_closes;
                state->gate.cv.notify_all();
            },
            &state)));
        auto bound = runner.engine->Listen(
            Loopback(0),
            [](void* user, Connection) {
                auto* state = static_cast<State*>(user);
                std::lock_guard lock(state->gate.mu);
                ++state->gate.accepts;
                state->gate.cv.notify_all();
            },
            &state);
        INFRA_CHECK(bound.has_value());
        runner.Start();
        const Socket silent = Dial(bound->port);
        const Socket active = Dial(bound->port);
        INFRA_CHECK(silent != kInvalid && active != kInvalid);
        state.gate.WaitAccepts(2);
        const std::byte ping{0x11};
        for (int i = 0; i < 4; ++i) {
            INFRA_CHECK(SendAll(active, &ping, 1));
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
        }
        {
            std::unique_lock lock(state.gate.mu);
            INFRA_CHECK(state.gate.cv.wait_for(lock, std::chrono::seconds(3), [&] {
                            return state.silent_closes >= 1;
                        }) &&
                        "stability idle");
            INFRA_CHECK(state.active_closes == 0 && "stability active kept");
        }
        CloseSocket(silent);
        CloseSocket(active);
        runner.Stop();
        INFRA_CHECK(runner.run_ok);
        INFRA_CHECK(runner.engine->Stats().connections == 0);
    }

    INFRA_CHECK(CountDescriptors() == before && "stability descriptors");
}

void TestStabilityContinued() {
    const int before = CountDescriptors();
    struct JoinThreads {
        std::vector<std::thread> threads;
        ~JoinThreads() {
            for (auto& thread : threads) {
                if (thread.joinable()) thread.join();
            }
        }
    };
    auto pattern = [](std::byte* data, std::size_t size, std::uint32_t seed) {
        for (std::size_t i = 0; i < size; ++i) {
            data[i] = static_cast<std::byte>(static_cast<std::uint32_t>(seed + i * 17u));
        }
        if (size > 0) data[0] = std::byte{0x7A};
    };

    {
        TcpEngineOptions options = Small();
        options.max_connections = 32;
        options.read_buffer_bytes = 1024;
        options.accept_batch = 16;
        options.max_queued_buffers = 8;
        Gate gate;
        Runner runner(Make(options));
        INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
            [](void* user, Connection connection, ByteView bytes) {
                auto* runner = static_cast<Runner*>(user);
                if (bytes.empty()) return;
                Buffer out(bytes.size());
                std::memcpy(out.MutableView().data(), bytes.data(), bytes.size());
                NoteFault(static_cast<bool>(runner->engine->Write(connection, out)), "stability survivor echo");
            },
            &runner)));
        INFRA_CHECK(static_cast<bool>(runner.engine->SetCloseHandler(
            [](void* user, Connection, const infra::Error&) {
                auto* gate = static_cast<Gate*>(user);
                std::lock_guard lock(gate->mu);
                ++gate->closes;
                gate->cv.notify_all();
            },
            &gate)));
        auto bound = runner.engine->Listen(
            Loopback(0),
            [](void* user, Connection) {
                auto* gate = static_cast<Gate*>(user);
                std::lock_guard lock(gate->mu);
                ++gate->accepts;
                gate->cv.notify_all();
            },
            &gate);
        INFRA_CHECK(bound.has_value() && "stability survivor listen");
        runner.Start();
        constexpr int kLive = 8;
        constexpr int kKill = 8;
        JoinThreads workers;
        std::atomic<int> live_ok{0};
        std::atomic<int> killed{0};
        for (int i = 0; i < kLive; ++i) {
            workers.threads.emplace_back([&, i] {
                const Socket fd = Dial(bound->port);
                if (fd == kInvalid) return;
                bool ok = true;
                for (int round = 0; round < 4 && ok; ++round) {
                    std::byte payload[1024];
                    pattern(payload, sizeof(payload), static_cast<std::uint32_t>(i * 32 + round + 1));
                    std::byte back[sizeof(payload)];
                    ok = SendAll(fd, payload, sizeof(payload)) && RecvExact(fd, back, sizeof(back)) &&
                         std::memcmp(payload, back, sizeof(payload)) == 0;
                }
#if defined(_WIN32)
                ::shutdown(fd, SD_SEND);
#else
                ::shutdown(fd, SHUT_WR);
#endif
                CloseSocket(fd);
                if (ok) live_ok.fetch_add(1, std::memory_order_relaxed);
            });
        }
        for (int i = 0; i < kKill; ++i) {
            workers.threads.emplace_back([&] {
                const Socket fd = Dial(bound->port);
                if (fd == kInvalid) return;
                std::byte junk[128];
                std::memset(junk, 0xA5, sizeof(junk));
                (void)SendAll(fd, junk, sizeof(junk));
                ResetPeer(fd);
                killed.fetch_add(1, std::memory_order_relaxed);
            });
        }
        for (auto& thread : workers.threads) thread.join();
        INFRA_CHECK(live_ok.load() == kLive && "stability survivors");
        INFRA_CHECK(killed.load() == kKill && "stability killers");
        gate.WaitCloses(kLive + kKill);
        runner.Stop();
        INFRA_CHECK(runner.run_ok && "stability survivor run");
        INFRA_CHECK(runner.engine->Stats().connections == 0 && "stability survivor connections");
    }

    {
        TcpEngineOptions options = Small();
        options.max_queued_buffers = 4;
        options.max_queued_bytes = 1024ull * 1024ull;
        options.read_buffer_bytes = 1024;
        struct State {
            Runner* runner = nullptr;
            Gate gate;
            Errc code = Errc::internal_error;
            int large = 0;
        } state;
        Runner runner(Make(options));
        state.runner = &runner;
        INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
            [](void* user, Connection connection, ByteView bytes) {
                auto* state = static_cast<State*>(user);
                if (bytes.empty()) return;
                Buffer out(bytes.size());
                std::memcpy(out.MutableView().data(), bytes.data(), bytes.size());
                NoteFault(static_cast<bool>(state->runner->engine->Write(connection, out)), "stability after rst");
            },
            &state)));
        INFRA_CHECK(static_cast<bool>(runner.engine->SetCloseHandler(
            [](void* user, Connection, const infra::Error& error) {
                auto* state = static_cast<State*>(user);
                std::lock_guard lock(state->gate.mu);
                state->code = error.code;
                ++state->gate.closes;
                state->gate.cv.notify_all();
            },
            &state)));
        auto bound = runner.engine->Listen(
            Loopback(0),
            [](void* user, Connection connection) {
                auto* state = static_cast<State*>(user);
                const bool first = state->large == 0;
                ++state->large;
                if (first) {
                    NoteFault(static_cast<bool>(state->runner->engine->TestSetSendBuffer(connection, 0)),
                              "stability rst sndbuf");
                    Buffer blob(256 * 1024);
                    std::memset(blob.MutableView().data(), 0x5C, blob.Size());
                    NoteFault(static_cast<bool>(state->runner->engine->Write(connection, blob)), "stability rst write");
                }
                std::lock_guard lock(state->gate.mu);
                ++state->gate.accepts;
                state->gate.cv.notify_all();
            },
            &state);
        INFRA_CHECK(bound.has_value());
        runner.Start();
        const Socket stalled = DialWithWindow(bound->port, 4096);
        INFRA_CHECK(stalled != kInvalid && "stability rst dial");
        state.gate.WaitAccepts(1);
        ResetPeer(stalled);
        state.gate.WaitCloses(1);
        INFRA_CHECK(state.code == Errc::io_error && "stability rst code");
        const Socket again = Dial(bound->port);
        INFRA_CHECK(again != kInvalid && "stability after rst dial");
        const std::byte ping{0x7A};
        std::byte back{};
        INFRA_CHECK(SendAll(again, &ping, 1));
        INFRA_CHECK(RecvExact(again, &back, 1) && back == ping && "stability after rst");
        CloseSocket(again);
        runner.Stop();
        INFRA_CHECK(runner.run_ok && "stability rst run");
        INFRA_CHECK(runner.engine->Stats().connections == 0);
        INFRA_CHECK(runner.engine->TestState().max_send_inflight <= 1);
        INFRA_CHECK(runner.engine->TestState().max_recv_inflight <= 1);
    }

    {
        TcpEngineOptions options = Small();
        options.max_queued_buffers = 3;
        options.max_queued_bytes = 1024ull * 1024ull;
        struct State {
            Runner* runner = nullptr;
            Gate gate;
            bool kept = false;
        } state;
        Runner runner(Make(options));
        state.runner = &runner;
        INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
            [](void* user, Connection connection, ByteView bytes) {
                auto* state = static_cast<State*>(user);
                if (bytes.empty()) return;
                if (bytes[0] == std::byte{0x71}) {
                    for (int i = 0; i < 3; ++i) {
                        Buffer part(40);
                        std::memset(part.MutableView().data(), i + 1, part.Size());
                        NoteFault(static_cast<bool>(state->runner->engine->Write(connection, part)),
                                  "stability drain write");
                    }
                    Buffer extra(40);
                    std::memset(extra.MutableView().data(), 0xAB, extra.Size());
                    const auto denied = state->runner->engine->Write(connection, extra);
                    std::lock_guard lock(state->gate.mu);
                    state->kept = !denied && denied.error().code == Errc::queue_full && extra.Size() == 40 &&
                                  extra.MutableView()[0] == std::byte{0xAB};
                    state->gate.cv.notify_all();
                    return;
                }
                if (bytes[0] == std::byte{0x73}) {
                    Buffer tail(8);
                    std::memset(tail.MutableView().data(), 0x91, tail.Size());
                    NoteFault(static_cast<bool>(state->runner->engine->Write(connection, tail)), "stability drain tail");
                }
            },
            &state)));
        auto bound = runner.engine->Listen(Loopback(0), [](void*, Connection) {}, nullptr);
        INFRA_CHECK(bound.has_value());
        runner.Start();
        const Socket fd = Dial(bound->port);
        INFRA_CHECK(fd != kInvalid);
        const std::byte trigger{0x71};
        INFRA_CHECK(SendAll(fd, &trigger, 1));
        std::byte body[120];
        INFRA_CHECK(RecvExact(fd, body, sizeof(body)) && "stability drain body");
        for (int i = 0; i < 3; ++i) {
            for (int j = 0; j < 40; ++j) {
                INFRA_CHECK(body[i * 40 + j] == static_cast<std::byte>(i + 1) && "stability drain order");
            }
        }
        {
            std::unique_lock lock(state.gate.mu);
            INFRA_CHECK(state.gate.cv.wait_for(lock, std::chrono::seconds(2), [&] { return state.kept; }) &&
                        "stability drain keeps buffer");
        }
        const std::byte more{0x73};
        INFRA_CHECK(SendAll(fd, &more, 1));
        std::byte tail[8];
        INFRA_CHECK(RecvExact(fd, tail, sizeof(tail)) && "stability drain tail");
        for (std::byte byte : tail) INFRA_CHECK(byte == std::byte{0x91});
        CloseSocket(fd);
        runner.Stop();
        INFRA_CHECK(runner.run_ok && "stability drain run");
        INFRA_CHECK(runner.engine->Stats().connections == 0);
        INFRA_CHECK(runner.engine->Stats().queue_full >= 1);
    }

    {
        struct State {
            Runner* runner = nullptr;
            Gate gate;
            Connection peers[2]{};
            int stored = 0;
        } state;
        Runner runner(Make());
        state.runner = &runner;
        INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
            [](void* user, Connection connection, ByteView bytes) {
                auto* state = static_cast<State*>(user);
                if (bytes.empty()) return;
                if (bytes[0] == std::byte{0xCC}) {
                    Connection other;
                    {
                        std::lock_guard lock(state->gate.mu);
                        other = state->peers[1];
                    }
                    NoteFault(static_cast<bool>(state->runner->engine->Close(other)), "stability cross close");
                    return;
                }
                Buffer out(bytes.size());
                std::memcpy(out.MutableView().data(), bytes.data(), bytes.size());
                NoteFault(static_cast<bool>(state->runner->engine->Write(connection, out)), "stability cross echo");
            },
            &state)));
        INFRA_CHECK(static_cast<bool>(runner.engine->SetCloseHandler(
            [](void* user, Connection, const infra::Error&) {
                auto* state = static_cast<State*>(user);
                std::lock_guard lock(state->gate.mu);
                ++state->gate.closes;
                state->gate.cv.notify_all();
            },
            &state)));
        auto bound = runner.engine->Listen(
            Loopback(0),
            [](void* user, Connection connection) {
                auto* state = static_cast<State*>(user);
                std::lock_guard lock(state->gate.mu);
                if (state->stored < 2) state->peers[state->stored++] = connection;
                ++state->gate.accepts;
                state->gate.cv.notify_all();
            },
            &state);
        INFRA_CHECK(bound.has_value());
        runner.Start();
        const Socket first = Dial(bound->port);
        INFRA_CHECK(first != kInvalid);
        state.gate.WaitAccepts(1);
        const Socket second = Dial(bound->port);
        INFRA_CHECK(second != kInvalid);
        state.gate.WaitAccepts(2);
        const std::byte cut{0xCC};
        INFRA_CHECK(SendAll(first, &cut, 1));
        state.gate.WaitCloses(1);
        const std::byte ping{0x7A};
        std::byte back{};
        INFRA_CHECK(SendAll(first, &ping, 1));
        INFRA_CHECK(RecvExact(first, &back, 1) && back == ping && "stability cross echo");
        CloseSocket(first);
        CloseSocket(second);
        state.gate.WaitCloses(2);
        runner.Stop();
        INFRA_CHECK(runner.run_ok && "stability cross run");
        INFRA_CHECK(runner.engine->Stats().connections == 0);
    }

    {
        struct State {
            Runner* runner = nullptr;
            Gate gate;
            bool rejected = false;
            bool saw_tail = false;
        } state;
        Runner runner(Make());
        state.runner = &runner;
        INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
            [](void* user, Connection connection, ByteView bytes) {
                auto* state = static_cast<State*>(user);
                if (bytes.empty()) return;
                if (bytes[0] == std::byte{0xE1}) {
                    Buffer out(bytes.size());
                    std::memcpy(out.MutableView().data(), bytes.data(), bytes.size());
                    NoteFault(static_cast<bool>(state->runner->engine->Write(connection, out)), "stability half echo");
                    NoteFault(static_cast<bool>(state->runner->engine->ShutdownWrite(connection)), "stability half shutdown");
                    return;
                }
                Buffer kept(bytes.size());
                std::memcpy(kept.MutableView().data(), bytes.data(), bytes.size());
                const auto denied = state->runner->engine->Write(connection, kept);
                std::lock_guard lock(state->gate.mu);
                state->saw_tail = true;
                state->rejected = !denied && denied.error().code == Errc::closed && kept.Size() == bytes.size();
                state->gate.cv.notify_all();
            },
            &state)));
        INFRA_CHECK(static_cast<bool>(runner.engine->SetCloseHandler(
            [](void* user, Connection, const infra::Error&) {
                auto* state = static_cast<State*>(user);
                std::lock_guard lock(state->gate.mu);
                ++state->gate.closes;
                state->gate.cv.notify_all();
            },
            &state)));
        auto bound = runner.engine->Listen(Loopback(0), [](void*, Connection) {}, nullptr);
        INFRA_CHECK(bound.has_value());
        runner.Start();
        const Socket fd = Dial(bound->port);
        INFRA_CHECK(fd != kInvalid);
        const std::byte head{0xE1};
        INFRA_CHECK(SendAll(fd, &head, 1));
        std::byte echoed{};
        INFRA_CHECK(RecvExact(fd, &echoed, 1) && echoed == head && "stability half echo");
        INFRA_CHECK(RecvSome(fd, &echoed, 1) == 0 && "stability half fin");
        const std::byte tail[4]{std::byte{0xE2}, std::byte{1}, std::byte{2}, std::byte{3}};
        INFRA_CHECK(SendAll(fd, tail, sizeof(tail)));
        {
            std::unique_lock lock(state.gate.mu);
            INFRA_CHECK(state.gate.cv.wait_for(lock, std::chrono::seconds(2), [&] {
                            return state.saw_tail && state.rejected;
                        }) &&
                        "stability half write rejected");
        }
        CloseSocket(fd);
        state.gate.WaitCloses(1);
        runner.Stop();
        INFRA_CHECK(runner.run_ok && "stability half run");
        INFRA_CHECK(runner.engine->Stats().connections == 0);
    }

    {
        TcpEngineOptions options = Small();
        options.max_connections = 16;
        options.idle_timeout_ms = 30000;
        options.write_timeout_ms = 30000;
        options.max_queued_buffers = 4;
        options.max_queued_bytes = 1024ull * 1024ull;
        struct State {
            Runner* runner = nullptr;
            Gate gate;
            int bad_close = 0;
            int connects = 0;
            int connect_ok = 0;
            int submitted = 0;
            std::uint16_t refused_port = 0;
        } state;
        const auto refused = BindWithoutListen();
        state.refused_port = refused.port;
        Runner runner(Make(options));
        state.runner = &runner;
        INFRA_CHECK(static_cast<bool>(runner.engine->TestArmFastConnectFailure()));
        INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
            [](void*, Connection, ByteView) {}, nullptr)));
        INFRA_CHECK(static_cast<bool>(runner.engine->SetCloseHandler(
            [](void* user, Connection, const infra::Error& error) {
                auto* state = static_cast<State*>(user);
                std::lock_guard lock(state->gate.mu);
                if (error.code != Errc::cancelled) ++state->bad_close;
                ++state->gate.closes;
                state->gate.cv.notify_all();
            },
            &state)));
        auto bound = runner.engine->Listen(
            Loopback(0),
            [](void* user, Connection connection) {
                auto* state = static_cast<State*>(user);
                NoteFault(static_cast<bool>(state->runner->engine->TestSetSendBuffer(connection, 0)),
                          "stability stop sndbuf");
                Buffer blob(64 * 1024);
                std::memset(blob.MutableView().data(), 0x44, blob.Size());
                NoteFault(static_cast<bool>(state->runner->engine->Write(connection, blob)), "stability stop write");
                if (state->submitted == 0) {
                    for (int i = 0; i < 4; ++i) {
                        const auto status = state->runner->engine->Connect(
                            Loopback(state->refused_port),
                            [](void* user, infra::Result<Connection> result) {
                                auto* state = static_cast<State*>(user);
                                std::lock_guard lock(state->gate.mu);
                                ++state->connects;
                                if (!result && (result.error().code == Errc::cancelled ||
                                                result.error().code == Errc::io_error)) {
                                    ++state->connect_ok;
                                }
                                state->gate.cv.notify_all();
                            },
                            state);
                        if (status) ++state->submitted;
                    }
                }
                std::lock_guard lock(state->gate.mu);
                ++state->gate.accepts;
                state->gate.cv.notify_all();
            },
            &state);
        INFRA_CHECK(bound.has_value());
        runner.Start();
        const Socket first = DialWithWindow(bound->port, 4096);
        const Socket second = DialWithWindow(bound->port, 4096);
        INFRA_CHECK(first != kInvalid && second != kInvalid);
        state.gate.WaitAccepts(2);
        const auto started = std::chrono::steady_clock::now();
        runner.Stop();
        INFRA_CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(5) && "stability stop armed");
        INFRA_CHECK(runner.run_ok && "stability stop armed run");
        INFRA_CHECK(state.gate.closes == 2 && state.bad_close == 0 && "stability stop closes");
        INFRA_CHECK(state.submitted == 4 && state.connects == 4 && state.connect_ok == 4 && "stability stop connects");
        INFRA_CHECK(runner.engine->Stats().connections == 0);
        CloseSocket(first);
        CloseSocket(second);
        CloseSocket(refused.fd);
    }

    {
        TcpEngineOptions options = Small();
        options.max_connections = 32;
        options.accept_batch = 8;
        options.read_buffer_bytes = 256;
        struct State {
            Gate gate;
        } state;
        Runner runner(Make(options));
        INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
            [](void* user, Connection connection, ByteView bytes) {
                auto* runner = static_cast<Runner*>(user);
                if (bytes.empty()) return;
                Buffer out(bytes.size());
                std::memcpy(out.MutableView().data(), bytes.data(), bytes.size());
                (void)runner->engine->Write(connection, out);
            },
            &runner)));
        INFRA_CHECK(static_cast<bool>(runner.engine->SetCloseHandler(
            [](void* user, Connection, const infra::Error&) {
                auto* state = static_cast<State*>(user);
                std::lock_guard lock(state->gate.mu);
                ++state->gate.closes;
                state->gate.cv.notify_all();
            },
            &state)));
        auto bound = runner.engine->Listen(
            Loopback(0),
            [](void* user, Connection) {
                auto* state = static_cast<State*>(user);
                std::lock_guard lock(state->gate.mu);
                ++state->gate.accepts;
                state->gate.cv.notify_all();
            },
            &state);
        INFRA_CHECK(bound.has_value());
        runner.Start();
        JoinThreads churn;
        std::atomic<int> churn_ok{0};
        for (int i = 0; i < 4; ++i) {
            churn.threads.emplace_back([&, i] {
                for (int round = 0; round < 12; ++round) {
                    const Socket fd = Dial(bound->port);
                    if (fd == kInvalid) return;
                    std::byte payload[64];
                    pattern(payload, sizeof(payload), static_cast<std::uint32_t>(i * 20 + round + 3));
                    std::byte back[sizeof(payload)];
                    const bool ok = SendAll(fd, payload, sizeof(payload)) && RecvExact(fd, back, sizeof(back)) &&
                                    std::memcmp(payload, back, sizeof(payload)) == 0;
                    CloseSocket(fd);
                    if (ok) churn_ok.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }
        for (auto& thread : churn.threads) thread.join();
        churn.threads.clear();
        INFRA_CHECK(churn_ok.load() == 48 && "stability churn");
        state.gate.WaitCloses(48);
        runner.Stop();
        INFRA_CHECK(runner.run_ok && "stability churn run");
        INFRA_CHECK(runner.engine->Stats().connections == 0);
        {
            std::lock_guard lock(state.gate.mu);
            INFRA_CHECK(state.gate.closes == state.gate.accepts && "stability churn closes");
        }
    }

    {
        TcpEngineOptions options = Small();
        options.max_connections = 16;
        options.accept_batch = 8;
        struct State {
            Gate gate;
        } state;
        Runner runner(Make(options));
        INFRA_CHECK(static_cast<bool>(runner.engine->SetReadHandler(
            [](void* user, Connection connection, ByteView bytes) {
                auto* runner = static_cast<Runner*>(user);
                if (bytes.empty()) return;
                Buffer out(bytes.size());
                std::memcpy(out.MutableView().data(), bytes.data(), bytes.size());
                (void)runner->engine->Write(connection, out);
            },
            &runner)));
        INFRA_CHECK(static_cast<bool>(runner.engine->SetCloseHandler(
            [](void* user, Connection, const infra::Error&) {
                auto* state = static_cast<State*>(user);
                std::lock_guard lock(state->gate.mu);
                ++state->gate.closes;
                state->gate.cv.notify_all();
            },
            &state)));
        auto bound = runner.engine->Listen(
            Loopback(0),
            [](void* user, Connection) {
                auto* state = static_cast<State*>(user);
                std::lock_guard lock(state->gate.mu);
                ++state->gate.accepts;
                state->gate.cv.notify_all();
            },
            &state);
        INFRA_CHECK(bound.has_value());
        runner.Start();
        JoinThreads load;
        for (int i = 0; i < 8; ++i) {
            load.threads.emplace_back([&, i] {
                const Socket fd = Dial(bound->port);
                if (fd == kInvalid) return;
                std::byte payload[64];
                pattern(payload, sizeof(payload), static_cast<std::uint32_t>(i + 1));
                (void)SendAll(fd, payload, sizeof(payload));
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                std::byte back[sizeof(payload)];
                (void)RecvExact(fd, back, sizeof(back));
                CloseSocket(fd);
            });
        }
        state.gate.WaitAccepts(8);
        const auto started = std::chrono::steady_clock::now();
        runner.Stop();
        INFRA_CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(5) && "stability churn stop");
        INFRA_CHECK(runner.run_ok && "stability churn stop run");
        INFRA_CHECK(runner.engine->Stats().connections == 0 && "stability churn stop connections");
        {
            std::lock_guard lock(state.gate.mu);
            INFRA_CHECK(state.gate.accepts == 8 && state.gate.closes == 8 && "stability churn stop closes");
        }
    }

    INFRA_CHECK(CountDescriptors() == before && "stability continued descriptors");
}

} // namespace

int main(int argc, char** argv) {
#if defined(_WIN32)
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return 1;
#endif
    if (argc > 1 && std::strcmp(argv[1], "--terminate-child") == 0) return RunTerminateChild();
    try {
        TestRejectsBadOptions();
        TestPortZeroEchoAndPeerClose();
        TestFragmentedEcho();
        TestProvidedMultishotRecv();
        TestRefusedConnect();
        TestLocalCloseAndEmptyWrite();
        TestCloseWhileSendInFlight();
        TestGenerationReuseAndCap();
        TestQueueFullIsImmediate();
        TestBusyAndStopPaths();
        TestStopFromCallbackAndBeforeRun();
        TestDestructorJoinsRun();
        TestManyConnectClose();
        TestCallbackExceptions();
        TestTerminateInCallback();
        TestNoAllocOnEcho();
        TestListenersReuseAndNodelayOff();
        TestShutdownWriteKeepsRead();
        TestIdleTimeout();
        TestWriteTimeout();
        TestSendZeroCopy();
        TestFixedFileAccept();
        TestFixedFileConnect();
        TestSqpoll();
        TestEmptyWriteOnEngineThread();
        TestStabilityUnderFaults();
        TestStabilityContinued();
        if (const char* fault = g_fault.load()) {
            std::cerr << "callback check failed: " << fault << '\n';
            return 1;
        }
        std::cout << "tcp engine tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
