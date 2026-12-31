#include "infra/net/datagram_socket.hpp"
#include "infra/net/process_probe.hpp"
#include "infra/net/udp_engine.hpp"
#include "child_abort.hpp"
#include "datagram_plan.hpp"
#include "test_support.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <mutex>
#include <new>
#include <span>
#include <thread>
#include <utility>
#include <vector>

std::atomic<std::uint64_t> g_allocs{0};

void* operator new(std::size_t size) {
    g_allocs.fetch_add(1, std::memory_order_relaxed);
    if (void* memory = std::malloc(size)) return memory;
    throw std::bad_alloc();
}
void* operator new(std::size_t size, std::align_val_t align) {
    g_allocs.fetch_add(1, std::memory_order_relaxed);
    const auto alignment = static_cast<std::uintptr_t>(align);
    const auto used = alignment < sizeof(void*) ? sizeof(void*) : alignment;
    void* raw = std::malloc(size + used + sizeof(void*));
    if (raw == nullptr) throw std::bad_alloc();
    const auto start = reinterpret_cast<std::uintptr_t>(raw) + sizeof(void*);
    const auto aligned = (start + used - 1) & ~(used - 1);
    *reinterpret_cast<void**>(aligned - sizeof(void*)) = raw;
    return reinterpret_cast<void*>(aligned);
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete(void* memory, std::align_val_t) noexcept {
    if (memory == nullptr) return;
    std::free(*reinterpret_cast<void**>(reinterpret_cast<std::uintptr_t>(memory) - sizeof(void*)));
}
void operator delete(void* memory, std::size_t, std::align_val_t align) noexcept { ::operator delete(memory, align); }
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
using infra::MutableByteView;
using infra::net::BoundDatagram;
using infra::net::Datagram;
using infra::net::DatagramSocket;
using infra::net::Ipv4Address;
using infra::net::UdpEngine;
using infra::net::UdpEngineOptions;
using Clock = std::chrono::steady_clock;

int CountDescriptors() { return infra::net::ProcessHandleCount(); }

Ipv4Address Loopback(std::uint16_t port) {
    Ipv4Address address;
    address.octets[0] = 127;
    address.octets[3] = 1;
    address.port = port;
    return address;
}

std::unique_ptr<UdpEngine> Make(UdpEngineOptions options = {}) {
    auto created = UdpEngine::Create(std::move(options));
    INFRA_CHECK(created.has_value());
    return std::move(*created);
}

bool Unsupported(infra::Result<std::unique_ptr<UdpEngine>>& created) {
    if (created) return false;
    const Errc code = created.error().code;
    INFRA_CHECK(code == Errc::not_supported || code == Errc::permission_denied);
    return true;
}

struct Runner {
    std::unique_ptr<UdpEngine> engine;
    std::thread worker;
    infra::Status status{};

    explicit Runner(std::unique_ptr<UdpEngine> created) : engine(std::move(created)) {}
    Runner(const Runner&) = delete;
    Runner& operator=(const Runner&) = delete;

    void Start() {
        worker = std::thread([this] { status = engine->Run(); });
    }
    void Stop() {
        if (engine) engine->Stop();
        if (worker.joinable()) worker.join();
    }
    ~Runner() { Stop(); }
};

struct Box {
    std::mutex mu;
    std::condition_variable cv;
    std::vector<std::vector<std::byte>> payloads;
    std::vector<Ipv4Address> sources;
    std::vector<std::uint32_t> slots;
    std::uint64_t posted = 0;
    int exceptions_seen = 0;

    void Add(std::span<const Datagram> batch, std::uint64_t posted_now) {
        std::lock_guard lock(mu);
        posted = posted_now;
        for (const Datagram& datagram : batch) {
            payloads.emplace_back(datagram.payload.begin(), datagram.payload.end());
            sources.push_back(datagram.source);
            slots.push_back(datagram.slot);
        }
        cv.notify_all();
    }

    template <class Pred>
    void Wait(Pred pred) {
        std::unique_lock lock(mu);
        INFRA_CHECK(cv.wait_for(lock, std::chrono::seconds(5), pred));
    }
};

DatagramSocket Peer() {
    auto bound = DatagramSocket::Bind(Loopback(0));
    INFRA_CHECK(bound.has_value());
    return std::move(*bound);
}

void SendPeer(const DatagramSocket& peer, Ipv4Address dest, const std::byte* data, std::size_t size) {
    INFRA_CHECK(static_cast<bool>(peer.SendTo(dest, ByteView(data, size))));
}

template <class Pred>
void WaitUntil(Pred pred) {
    const auto deadline = Clock::now() + std::chrono::seconds(5);
    while (!pred()) {
        if (Clock::now() >= deadline) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    INFRA_CHECK(pred());
}

void TestCreateValidation() {
    UdpEngineOptions options;
    options.max_datagram_bytes = 0;
    INFRA_CHECK(UdpEngine::Create(options).error().code == Errc::invalid_argument);
    options = {};
    options.max_datagram_bytes = 65508;
    INFRA_CHECK(UdpEngine::Create(options).error().code == Errc::invalid_argument);
    options = {};
    options.receive_slots = 0;
    INFRA_CHECK(UdpEngine::Create(options).error().code == Errc::invalid_argument);
    options = {};
    options.batch_limit = 0;
    INFRA_CHECK(UdpEngine::Create(options).error().code == Errc::invalid_argument);
    options = {};
    options.max_queued_datagrams = 0;
    INFRA_CHECK(UdpEngine::Create(options).error().code == Errc::invalid_argument);
    options = {};
    options.max_queued_bytes = 0;
    INFRA_CHECK(UdpEngine::Create(options).error().code == Errc::invalid_argument);
    options = {};
    options.coalesce = true;
    options.max_datagram_bytes = 65507;
    options.max_coalesced_recv_bytes = 0;
    options.receive_slots = 1024;
    INFRA_CHECK(UdpEngine::Create(options).error().code == Errc::invalid_argument);
    options = {};
    options.coalesce = true;
    options.max_coalesced_recv_bytes = 10;
    options.max_datagram_bytes = 64;
    INFRA_CHECK(UdpEngine::Create(options).error().code == Errc::invalid_argument);
}

void TestBindPortZeroReceives() {
    Runner runner(Make());
    Box box;
    auto bound = runner.engine->Bind(Loopback(0));
    INFRA_CHECK(bound.has_value());
    INFRA_CHECK(bound->local.port != 0);
    INFRA_CHECK(static_cast<bool>(runner.engine->SetReceiveHandler(
        [](void* user, std::span<const Datagram> batch) {
            auto* box = static_cast<Box*>(user);
            box->Add(batch, 0);
        },
        &box)));
    runner.Start();
    DatagramSocket peer = Peer();
    const char text[] = "ping";
    SendPeer(peer, bound->local, reinterpret_cast<const std::byte*>(text), 4);
    box.Wait([&] { return box.payloads.size() >= 1; });
    INFRA_CHECK(box.payloads[0].size() == 4);
    INFRA_CHECK(std::memcmp(box.payloads[0].data(), text, 4) == 0);
    INFRA_CHECK(box.sources[0] == peer.LocalAddress());
    INFRA_CHECK(box.slots[0] == bound->slot);
    runner.Stop();
    INFRA_CHECK(static_cast<bool>(runner.status));
}

void TestEmptyAndZeroPayloads() {
    Runner runner(Make());
    Box box;
    auto bound = runner.engine->Bind(Loopback(0));
    INFRA_CHECK(bound.has_value());
    INFRA_CHECK(static_cast<bool>(runner.engine->SetReceiveHandler(
        [](void* user, std::span<const Datagram> batch) {
            static_cast<Box*>(user)->Add(batch, 0);
        },
        &box)));
    runner.Start();
    DatagramSocket peer = Peer();
    const std::byte zero{0};
    INFRA_CHECK(static_cast<bool>(peer.SendTo(bound->local, ByteView())));
    SendPeer(peer, bound->local, &zero, 1);
    box.Wait([&] { return box.payloads.size() >= 2; });
    INFRA_CHECK(box.payloads[0].empty());
    INFRA_CHECK(box.payloads[1].size() == 1 && box.payloads[1][0] == std::byte{0});
    INFRA_CHECK(box.sources[0] == peer.LocalAddress());
    INFRA_CHECK(box.sources[1] == peer.LocalAddress());
    const char again[] = "still";
    SendPeer(peer, bound->local, reinterpret_cast<const std::byte*>(again), 5);
    box.Wait([&] { return box.payloads.size() >= 3; });
    INFRA_CHECK(box.payloads[2].size() == 5);
    runner.Stop();
    INFRA_CHECK(static_cast<bool>(runner.status));
}

void TestManySourcesDoNotOpenSockets() {
    UdpEngineOptions options;
    options.receive_buffer_bytes = 4 * 1024 * 1024;
    Runner runner(Make(options));
    std::atomic<int> got{0};
    auto bound = runner.engine->Bind(Loopback(0));
    INFRA_CHECK(bound.has_value());
    INFRA_CHECK(static_cast<bool>(runner.engine->SetReceiveHandler(
        [](void* user, std::span<const Datagram> batch) {
            static_cast<std::atomic<int>*>(user)->fetch_add(static_cast<int>(batch.size()), std::memory_order_relaxed);
        },
        &got)));
    runner.Start();
    const int baseline = CountDescriptors();
    const std::byte one{1};
    constexpr int kPeers = 10000;
    for (int i = 0; i < kPeers; ++i) {
        DatagramSocket peer = Peer();
        SendPeer(peer, bound->local, &one, 1);
        peer.Close();
        if ((i + 1) % 1000 == 0) INFRA_CHECK(CountDescriptors() <= baseline + 8);
    }
    WaitUntil([&] { return got.load(std::memory_order_relaxed) >= kPeers; });
    INFRA_CHECK(CountDescriptors() <= baseline + 4);
    runner.Stop();
    INFRA_CHECK(static_cast<bool>(runner.status));
}

void TestQueueFullKeepsBuffer() {
    UdpEngineOptions options;
    options.max_queued_datagrams = 1;
    auto engine = Make(options);
    auto bound = engine->Bind(Loopback(0));
    INFRA_CHECK(bound.has_value());
    Buffer first(4);
    Buffer second(4);
    first.MutableView()[0] = std::byte{1};
    second.MutableView()[0] = std::byte{2};
    INFRA_CHECK(static_cast<bool>(engine->Send(bound->slot, Loopback(9), first, 1)));
    INFRA_CHECK(first.Empty());
    const auto rejected = engine->Send(bound->slot, Loopback(9), second, 2);
    INFRA_CHECK(!rejected && rejected.error().code == Errc::queue_full);
    INFRA_CHECK(second.Size() == 4 && second.MutableView()[0] == std::byte{2});
    INFRA_CHECK(engine->Stats().queue_full == 1);
}

void TestOversizedSendKeepsBuffer() {
    UdpEngineOptions options;
    options.max_datagram_bytes = 8;
    auto engine = Make(options);
    auto bound = engine->Bind(Loopback(0));
    INFRA_CHECK(bound.has_value());
    Buffer big(9);
    const auto rejected = engine->Send(bound->slot, Loopback(9), big, 3);
    INFRA_CHECK(!rejected && rejected.error().code == Errc::invalid_argument);
    INFRA_CHECK(big.Size() == 9);
    Buffer ok(8);
    INFRA_CHECK(static_cast<bool>(engine->Send(bound->slot, Loopback(9), ok, 4)));
    INFRA_CHECK(ok.Empty());
}

void TestTruncatedDatagramIsDropped() {
    UdpEngineOptions options;
    options.max_datagram_bytes = 8;
    options.receive_buffer_bytes = 1024 * 1024;
    Runner runner(Make(options));
    Box box;
    auto bound = runner.engine->Bind(Loopback(0));
    INFRA_CHECK(bound.has_value());
    INFRA_CHECK(static_cast<bool>(runner.engine->SetReceiveHandler(
        [](void* user, std::span<const Datagram> batch) { static_cast<Box*>(user)->Add(batch, 0); }, &box)));
    runner.Start();
    DatagramSocket peer = Peer();
    std::byte big[64];
    std::memset(big, 0xab, sizeof(big));
    SendPeer(peer, bound->local, big, sizeof(big));
    const std::byte small[4] = {std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
    SendPeer(peer, bound->local, small, sizeof(small));
    box.Wait([&] { return !box.payloads.empty(); });
    INFRA_CHECK(box.payloads.size() == 1);
    INFRA_CHECK(box.payloads[0].size() == 4);
    INFRA_CHECK(std::memcmp(box.payloads[0].data(), small, 4) == 0);
    WaitUntil([&] { return runner.engine->Stats().datagrams_truncated >= 1; });
    runner.Stop();
    INFRA_CHECK(static_cast<bool>(runner.status));
}

void TestStopAndDestroyWhileSending() {
    auto engine = Make();
    auto bound = engine->Bind(Loopback(0));
    INFRA_CHECK(bound.has_value());
    DatagramSocket peer = Peer();
    for (int i = 0; i < 32; ++i) {
        Buffer payload(32);
        INFRA_CHECK(static_cast<bool>(engine->Send(bound->slot, peer.LocalAddress(), payload, static_cast<std::uint64_t>(i))));
    }
    Runner runner(std::move(engine));
    runner.Start();
    const auto started = Clock::now();
    runner.Stop();
    INFRA_CHECK(Clock::now() - started < std::chrono::seconds(5));
    INFRA_CHECK(static_cast<bool>(runner.status));

    auto second = Make();
    std::atomic<int> entered{0};
    INFRA_CHECK(static_cast<bool>(second->SetWakeHandler(
        [](void* user) { static_cast<std::atomic<int>*>(user)->fetch_add(1, std::memory_order_relaxed); }, &entered)));
    INFRA_CHECK(static_cast<bool>(second->SetWakeAt(Clock::now())));
    INFRA_CHECK(second->Bind(Loopback(0)).has_value());
    UdpEngine* raw = second.get();
    std::thread worker([raw] { (void)raw->Run(); });
    WaitUntil([&] { return entered.load(std::memory_order_relaxed) >= 1; });
    const auto destroy_started = Clock::now();
    second.reset();
    worker.join();
    INFRA_CHECK(Clock::now() - destroy_started < std::chrono::seconds(5));
}

void TestOtherThreadIsBusy() {
    auto engine = Make();
    auto bound = engine->Bind(Loopback(0));
    INFRA_CHECK(bound.has_value());
    std::atomic<int> wakes{0};
    INFRA_CHECK(static_cast<bool>(engine->SetWakeHandler(
        [](void* user) { static_cast<std::atomic<int>*>(user)->fetch_add(1, std::memory_order_relaxed); }, &wakes)));
    INFRA_CHECK(static_cast<bool>(engine->SetWakeAt(Clock::now() + std::chrono::milliseconds(10))));
    Buffer queued(4);
    INFRA_CHECK(static_cast<bool>(engine->Send(bound->slot, Loopback(9), queued, 1)));
    Runner runner(std::move(engine));
    runner.Start();
    WaitUntil([&] { return wakes.load(std::memory_order_relaxed) >= 1; });
    Buffer extra(4);
    const auto send = runner.engine->Send(bound->slot, Loopback(9), extra, 2);
    INFRA_CHECK(!send && send.error().code == Errc::busy);
    INFRA_CHECK(extra.Size() == 4);
    const auto wake = runner.engine->SetWakeAt(Clock::now());
    INFRA_CHECK(!wake && wake.error().code == Errc::busy);
    const auto cleared = runner.engine->ClearWake();
    INFRA_CHECK(!cleared && cleared.error().code == Errc::busy);
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    INFRA_CHECK(wakes.load(std::memory_order_relaxed) == 1);
    runner.Stop();
    INFRA_CHECK(static_cast<bool>(runner.status));
}

int RunTerminateChild() {
    auto created = UdpEngine::Create();
    if (!created) return 2;
    auto* held = new std::unique_ptr<UdpEngine>(std::move(*created));
    auto bound = (*held)->Bind(Loopback(0));
    if (!bound) return 3;
    if (!(*held)->SetReceiveHandler(
            [](void* user, std::span<const Datagram>) {
                auto* held = static_cast<std::unique_ptr<UdpEngine>*>(user);
                held->reset();
            },
            held)) {
        return 4;
    }
    std::thread runner([&] { (void)(*held)->Run(); });
    auto peer = DatagramSocket::Bind(Loopback(0));
    if (!peer) return 5;
    const std::byte one{1};
    if (!peer->SendTo(bound->local, ByteView(&one, 1))) return 6;
    runner.join();
    return 0;
}

void TestTerminateInCallback(const char* executable) { INFRA_CHECK(infra::test::ChildAborted(executable)); }

void TestCoalesceRoundTrip() {
    UdpEngineOptions options;
    options.coalesce = true;
    auto created = UdpEngine::Create(options);
    if (Unsupported(created)) return;
    Runner live(std::move(*created));
    Box got;
    auto local = live.engine->Bind(Loopback(0));
    INFRA_CHECK(local.has_value());
    INFRA_CHECK(static_cast<bool>(live.engine->SetReceiveHandler(
        [](void* user, std::span<const Datagram> batch) { static_cast<Box*>(user)->Add(batch, 0); }, &got)));
    DatagramSocket peer = Peer();
    live.Start();
    constexpr int kCount = 8;
    for (int i = 0; i < kCount; ++i) {
        std::byte bytes[32];
        std::memset(bytes, i + 1, sizeof(bytes));
        SendPeer(peer, local->local, bytes, sizeof(bytes));
    }
    got.Wait([&] { return got.payloads.size() >= static_cast<std::size_t>(kCount); });
    INFRA_CHECK(got.payloads.size() == static_cast<std::size_t>(kCount));
    for (int i = 0; i < kCount; ++i) {
        INFRA_CHECK(got.payloads[static_cast<std::size_t>(i)].size() == 32);
        INFRA_CHECK(got.payloads[static_cast<std::size_t>(i)][0] == static_cast<std::byte>(i + 1));
    }
    live.Stop();
    INFRA_CHECK(static_cast<bool>(live.status));
}

void TestZeroCopyRoundTrip() {
    UdpEngineOptions options;
    options.send_zero_copy = true;
    auto created = UdpEngine::Create(options);
    if (Unsupported(created)) return;
    Runner runner(std::move(*created));
    auto bound = runner.engine->Bind(Loopback(0));
    INFRA_CHECK(bound.has_value());
    DatagramSocket peer = Peer();
    Buffer payload(16);
    for (std::size_t i = 0; i < payload.Size(); ++i) payload.MutableView()[i] = static_cast<std::byte>(i);
    std::byte expected[16];
    std::memcpy(expected, payload.View().data(), 16);
    INFRA_CHECK(static_cast<bool>(runner.engine->Send(bound->slot, peer.LocalAddress(), payload, 7)));
    INFRA_CHECK(payload.Empty());
    runner.Start();
    std::byte got[16];
    auto received = peer.Receive(MutableByteView(got, sizeof(got)));
    INFRA_CHECK(received.has_value());
    INFRA_CHECK(received->size == 16);
    INFRA_CHECK(std::memcmp(got, expected, 16) == 0);
    runner.Stop();
    INFRA_CHECK(static_cast<bool>(runner.status));
}

void TestNoAllocOnEcho() {
    UdpEngineOptions options;
    options.receive_slots = 4;
    options.batch_limit = 1;
    options.max_datagram_bytes = 64;
    struct Echo {
        UdpEngine* engine = nullptr;
        std::vector<Buffer> pool;
        std::uint32_t next = 0;
        bool failed = false;
    } echo;
    echo.pool.resize(12000);
    for (auto& buffer : echo.pool) buffer.Resize(64);
    Runner runner(Make(options));
    echo.engine = runner.engine.get();
    auto bound = runner.engine->Bind(Loopback(0));
    INFRA_CHECK(bound.has_value());
    INFRA_CHECK(static_cast<bool>(runner.engine->SetReceiveHandler(
        [](void* user, std::span<const Datagram> batch) {
            auto* echo = static_cast<Echo*>(user);
            for (const Datagram& datagram : batch) {
                if (echo->next >= echo->pool.size() || datagram.payload.size() != 64) {
                    echo->failed = true;
                    return;
                }
                Buffer& slot = echo->pool[echo->next++];
                std::memcpy(slot.MutableView().data(), datagram.payload.data(), datagram.payload.size());
                if (!echo->engine->Send(datagram.slot, datagram.source, slot, 0)) echo->failed = true;
            }
        },
        &echo)));
    runner.Start();
    DatagramSocket peer = Peer();
    std::byte payload[64];
    for (int i = 0; i < 64; ++i) payload[i] = static_cast<std::byte>(i);
    std::byte back[64];
    SendPeer(peer, bound->local, payload, sizeof(payload));
    auto warmed = peer.Receive(MutableByteView(back, sizeof(back)));
    INFRA_CHECK(warmed.has_value() && warmed->size == 64);
    const auto before = g_allocs.load(std::memory_order_relaxed);
    for (int round = 0; round < 10000; ++round) {
        INFRA_CHECK(static_cast<bool>(peer.SendTo(bound->local, ByteView(payload, sizeof(payload)))));
        auto got = peer.Receive(MutableByteView(back, sizeof(back)));
        INFRA_CHECK(got.has_value() && got->size == 64);
        INFRA_CHECK(std::memcmp(back, payload, sizeof(payload)) == 0);
    }
    const auto after = g_allocs.load(std::memory_order_relaxed);
    INFRA_CHECK(!echo.failed);
    INFRA_CHECK(after == before);
    runner.Stop();
    INFRA_CHECK(static_cast<bool>(runner.status));
}

void TestTwoSlotsAndCap() {
    Runner runner(Make());
    Box box;
    auto first = runner.engine->Bind(Loopback(0));
    auto second = runner.engine->Bind(Loopback(0));
    INFRA_CHECK(first.has_value() && second.has_value());
    INFRA_CHECK(first->slot != second->slot);
    INFRA_CHECK(first->local.port != second->local.port);
    INFRA_CHECK(static_cast<bool>(runner.engine->SetReceiveHandler(
        [](void* user, std::span<const Datagram> batch) { static_cast<Box*>(user)->Add(batch, 0); }, &box)));
    for (std::uint32_t i = 2; i < infra::net::kMaxSockets; ++i) {
        INFRA_CHECK(runner.engine->Bind(Loopback(0)).has_value());
    }
    const auto extra = runner.engine->Bind(Loopback(0));
    INFRA_CHECK(!extra && extra.error().code == Errc::resource_exhausted);
    runner.Start();
    DatagramSocket peer = Peer();
    const std::byte mark_a{0x11};
    const std::byte mark_b{0x22};
    SendPeer(peer, second->local, &mark_b, 1);
    SendPeer(peer, first->local, &mark_a, 1);
    box.Wait([&] { return box.payloads.size() >= 2; });
    bool saw_a = false;
    bool saw_b = false;
    for (std::size_t i = 0; i < box.payloads.size(); ++i) {
        if (box.slots[i] == second->slot && box.payloads[i].size() == 1 && box.payloads[i][0] == mark_b) saw_b = true;
        if (box.slots[i] == first->slot && box.payloads[i].size() == 1 && box.payloads[i][0] == mark_a) saw_a = true;
    }
    INFRA_CHECK(saw_a && saw_b);
    runner.Stop();
    INFRA_CHECK(static_cast<bool>(runner.status));
}

struct SendFault {
    std::mutex mu;
    std::condition_variable cv;
    bool saw = false;
    std::uint32_t slot = 99;
    Ipv4Address dest{};
    std::uint64_t tag = 0;
    Errc code = Errc::internal_error;
    bool has_system = false;
};

void TestInjectedSendError() {
    Runner runner(Make());
    SendFault fault;
    Box box;
    auto bound = runner.engine->Bind(Loopback(0));
    INFRA_CHECK(bound.has_value());
    const Ipv4Address dest = Loopback(4400);
    INFRA_CHECK(static_cast<bool>(runner.engine->SetSendErrorHandler(
        [](void* user, std::uint32_t slot, Ipv4Address destination, std::uint64_t tag, const infra::Error& error) {
            auto* fault = static_cast<SendFault*>(user);
            std::lock_guard lock(fault->mu);
            fault->saw = true;
            fault->slot = slot;
            fault->dest = destination;
            fault->tag = tag;
            fault->code = error.code;
            fault->has_system = static_cast<bool>(error.system_error);
            fault->cv.notify_all();
        },
        &fault)));
    INFRA_CHECK(static_cast<bool>(runner.engine->SetReceiveHandler(
        [](void* user, std::span<const Datagram> batch) { static_cast<Box*>(user)->Add(batch, 0); }, &box)));
    runner.engine->TestInjectAsyncSendError(EPERM);
    Buffer payload(8);
    INFRA_CHECK(static_cast<bool>(runner.engine->Send(bound->slot, dest, payload, 42)));
    runner.Start();
    {
        std::unique_lock lock(fault.mu);
        INFRA_CHECK(fault.cv.wait_for(lock, std::chrono::seconds(5), [&] { return fault.saw; }));
    }
    INFRA_CHECK(fault.slot == bound->slot);
    INFRA_CHECK(fault.dest == dest);
    INFRA_CHECK(fault.tag == 42);
    INFRA_CHECK(fault.code == Errc::permission_denied);
    INFRA_CHECK(fault.has_system);
    DatagramSocket peer = Peer();
    const std::byte mark{9};
    SendPeer(peer, bound->local, &mark, 1);
    box.Wait([&] { return !box.payloads.empty(); });
    INFRA_CHECK(box.payloads[0].size() == 1 && box.payloads[0][0] == mark);
    runner.Stop();
    INFRA_CHECK(static_cast<bool>(runner.status));
    INFRA_CHECK(runner.engine->Stats().send_errors >= 1);
}

void TestSendErrorWithoutHandler() {
    Runner runner(Make());
    Box box;
    auto bound = runner.engine->Bind(Loopback(0));
    INFRA_CHECK(bound.has_value());
    INFRA_CHECK(static_cast<bool>(runner.engine->SetReceiveHandler(
        [](void* user, std::span<const Datagram> batch) { static_cast<Box*>(user)->Add(batch, 0); }, &box)));
    runner.engine->TestInjectAsyncSendError(EIO);
    Buffer payload(4);
    INFRA_CHECK(static_cast<bool>(runner.engine->Send(bound->slot, Loopback(9), payload, 5)));
    runner.Start();
    WaitUntil([&] { return runner.engine->Stats().send_errors >= 1; });
    DatagramSocket peer = Peer();
    const std::byte mark{3};
    SendPeer(peer, bound->local, &mark, 1);
    box.Wait([&] { return !box.payloads.empty(); });
    runner.Stop();
    INFRA_CHECK(static_cast<bool>(runner.status));
}

void TestSplitInboundPure() {
    using infra::net::detail::SplitInbound;
    std::uint32_t segments[] = {4, 4, 2};
    // 段长按载荷计。CQE 总长度故意填成另一个数，不能被当成载荷。
    const auto ok = SplitInbound(16, 10, false, 99, 64, segments, 3);
    INFRA_CHECK(!ok.truncated && ok.count == 3);
    INFRA_CHECK(ok.pieces[0].length == 4 && ok.pieces[1].offset == 4 && ok.pieces[2].length == 2);
    std::uint32_t plus_header[] = {12};
    const auto wrong_header = SplitInbound(16, 4, false, 12, 64, plus_header, 1);
    INFRA_CHECK(wrong_header.truncated);
    std::uint32_t mismatch[] = {4, 4};
    INFRA_CHECK(SplitInbound(16, 10, false, 10, 64, mismatch, 2).truncated);
    std::uint32_t zero[] = {4, 0, 4};
    INFRA_CHECK(SplitInbound(16, 8, false, 8, 64, zero, 3).truncated);
    INFRA_CHECK(SplitInbound(16, 8, true, 8, 64, nullptr, 0).truncated);
    INFRA_CHECK(SplitInbound(8, 4, false, 4, 64, nullptr, 0).truncated);
    const auto one = SplitInbound(16, 0, false, 16, 64, nullptr, 0);
    INFRA_CHECK(!one.truncated && one.count == 1 && one.pieces[0].length == 0);
    std::uint32_t too_many[65];
    for (auto& length : too_many) length = 1;
    INFRA_CHECK(SplitInbound(16, 65, false, 65, 128, too_many, 65).truncated);
}

void TestZeroCopyHoldsQueue() {
    UdpEngineOptions options;
    options.send_zero_copy = true;
    options.max_datagram_bytes = 64;
    options.max_queued_bytes = 64;
    options.max_queued_datagrams = 4;
    auto created = UdpEngine::Create(options);
    if (Unsupported(created)) return;
    struct State {
        UdpEngine* engine = nullptr;
        std::uint32_t slot = 0;
        Ipv4Address dest{};
        int phase = 0;
        bool second_full = false;
        bool third_ok = false;
        bool failed = false;
    } state;
    Runner runner(std::move(*created));
    state.engine = runner.engine.get();
    auto bound = runner.engine->Bind(Loopback(0));
    INFRA_CHECK(bound.has_value());
    state.slot = bound->slot;
    DatagramSocket peer = Peer();
    state.dest = peer.LocalAddress();
    runner.engine->TestHoldZeroCopyNotifications(true);
    INFRA_CHECK(static_cast<bool>(runner.engine->SetWakeHandler(
        [](void* user) {
            auto* state = static_cast<State*>(user);
            if (state->phase == 0) {
                if (state->engine->TestZeroCopyHeld() == 0) {
                    (void)state->engine->SetWakeAt(Clock::now() + std::chrono::milliseconds(2));
                    return;
                }
                Buffer second(64);
                const auto status = state->engine->Send(state->slot, state->dest, second, 2);
                state->second_full = !status && status.error().code == Errc::queue_full;
                state->engine->TestReleaseZeroCopyNotifications();
                state->phase = 1;
                (void)state->engine->SetWakeAt(Clock::now() + std::chrono::milliseconds(5));
                return;
            }
            if (state->phase == 1) {
                Buffer third(64);
                state->third_ok = static_cast<bool>(state->engine->Send(state->slot, state->dest, third, 3));
                state->phase = 2;
            }
        },
        &state)));
    Buffer first(64);
    INFRA_CHECK(static_cast<bool>(runner.engine->Send(state.slot, state.dest, first, 1)));
    INFRA_CHECK(static_cast<bool>(runner.engine->SetWakeAt(Clock::now() + std::chrono::milliseconds(2))));
    runner.Start();
    WaitUntil([&] { return state.phase == 2 || state.failed; });
    INFRA_CHECK(state.second_full);
    INFRA_CHECK(state.third_ok);
    std::byte storage[64];
    auto first_packet = peer.Receive(MutableByteView(storage, sizeof(storage)));
    INFRA_CHECK(first_packet.has_value() && first_packet->size == 64);
    auto third_packet = peer.Receive(MutableByteView(storage, sizeof(storage)));
    INFRA_CHECK(third_packet.has_value() && third_packet->size == 64);
    runner.Stop();
    INFRA_CHECK(static_cast<bool>(runner.status));
}

void TestReusePortRejectsEphemeral() {
    const int before = CountDescriptors();
    UdpEngineOptions options;
    options.reuse_port = true;
    auto created = UdpEngine::Create(options);
    if (Unsupported(created)) {
        INFRA_CHECK(CountDescriptors() == before);
        return;
    }
    auto engine = std::move(*created);
    const int after_create = CountDescriptors();
    const auto bound = engine->Bind(Loopback(0));
    INFRA_CHECK(!bound && bound.error().code == Errc::invalid_argument);
    INFRA_CHECK(CountDescriptors() == after_create);
    engine.reset();
    INFRA_CHECK(CountDescriptors() == before);
}

void TestWakeFiresOnceAndStopWins() {
    auto engine = Make();
    const auto armed = engine->SetWakeAt(Clock::now() + std::chrono::milliseconds(20));
    if (!armed) {
        INFRA_CHECK(armed.error().code == Errc::not_supported);
        return;
    }
    struct State {
        UdpEngine* engine = nullptr;
        std::uint32_t slot = 0;
        Ipv4Address dest{};
        std::atomic<int> wakes{0};
        bool sent = false;
    } state;
    state.engine = engine.get();
    auto bound = engine->Bind(Loopback(0));
    INFRA_CHECK(bound.has_value());
    state.slot = bound->slot;
    DatagramSocket peer = Peer();
    state.dest = peer.LocalAddress();
    INFRA_CHECK(static_cast<bool>(engine->SetWakeHandler(
        [](void* user) {
            auto* state = static_cast<State*>(user);
            state->wakes.fetch_add(1, std::memory_order_relaxed);
            if (!state->sent) {
                Buffer payload(4);
                payload.MutableView()[0] = std::byte{7};
                state->sent = static_cast<bool>(state->engine->Send(state->slot, state->dest, payload, 1));
            }
        },
        &state)));
    Runner runner(std::move(engine));
    runner.Start();
    std::byte got[4];
    auto received = peer.Receive(MutableByteView(got, sizeof(got)));
    INFRA_CHECK(received.has_value() && received->size == 4 && got[0] == std::byte{7});
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    INFRA_CHECK(state.wakes.load(std::memory_order_relaxed) == 1);
    const auto started = Clock::now();
    runner.Stop();
    INFRA_CHECK(Clock::now() - started < std::chrono::seconds(5));
    INFRA_CHECK(static_cast<bool>(runner.status));

    std::atomic<int> late{0};
    auto quiet = Make();
    INFRA_CHECK(static_cast<bool>(quiet->SetWakeHandler(
        [](void* user) { static_cast<std::atomic<int>*>(user)->fetch_add(1, std::memory_order_relaxed); }, &late)));
    INFRA_CHECK(static_cast<bool>(quiet->SetWakeAt(Clock::now() + std::chrono::hours(1))));
    quiet->Stop();
    Runner stopped(std::move(quiet));
    stopped.Start();
    stopped.Stop();
    INFRA_CHECK(late.load(std::memory_order_relaxed) == 0);
    INFRA_CHECK(static_cast<bool>(stopped.status));
}

struct PostedBox {
    UdpEngine* engine = nullptr;
    std::mutex mu;
    std::condition_variable cv;
    std::uint64_t posted = 0;
    int count = 0;
};

void TestPostedDepth() {
    UdpEngineOptions options;
    options.receive_slots = 4;
    Runner runner(Make(options));
    PostedBox box;
    box.engine = runner.engine.get();
    auto bound = runner.engine->Bind(Loopback(0));
    INFRA_CHECK(bound.has_value());
    INFRA_CHECK(static_cast<bool>(runner.engine->SetReceiveHandler(
        [](void* user, std::span<const Datagram> batch) {
            auto* box = static_cast<PostedBox*>(user);
            std::lock_guard lock(box->mu);
            box->posted = box->engine->TestReceivePosted();
            box->count += static_cast<int>(batch.size());
            box->cv.notify_all();
        },
        &box)));
    runner.Start();
    DatagramSocket peer = Peer();
    const std::byte mark{1};
    SendPeer(peer, bound->local, &mark, 1);
    {
        std::unique_lock lock(box.mu);
        INFRA_CHECK(box.cv.wait_for(lock, std::chrono::seconds(5), [&] { return box.count >= 1; }));
    }
    INFRA_CHECK(box.posted == 4);
    runner.Stop();
    INFRA_CHECK(static_cast<bool>(runner.status));
}

void TestBothRateOptionsRejected() {
    const int before = CountDescriptors();
    UdpEngineOptions options;
    options.coalesce = true;
    options.send_zero_copy = true;
    const auto created = UdpEngine::Create(options);
    INFRA_CHECK(!created && created.error().code == Errc::invalid_argument);
    INFRA_CHECK(CountDescriptors() == before);
}

void TestUnequalCoalescePreservesOrder() {
    UdpEngineOptions options;
    options.coalesce = true;
    auto created = UdpEngine::Create(options);
    if (Unsupported(created)) return;
    Runner runner(std::move(*created));
    Box box;
    auto bound = runner.engine->Bind(Loopback(0));
    INFRA_CHECK(bound.has_value());
    INFRA_CHECK(static_cast<bool>(runner.engine->SetReceiveHandler(
        [](void* user, std::span<const Datagram> batch) { static_cast<Box*>(user)->Add(batch, 0); }, &box)));
    runner.Start();
    DatagramSocket peer = Peer();
    const int lengths[] = {8, 16, 24, 40};
    for (int length : lengths) {
        std::vector<std::byte> bytes(static_cast<std::size_t>(length), static_cast<std::byte>(length));
        SendPeer(peer, bound->local, bytes.data(), bytes.size());
    }
    box.Wait([&] { return box.payloads.size() >= 4; });
    INFRA_CHECK(box.payloads.size() == 4);
    for (int i = 0; i < 4; ++i) {
        INFRA_CHECK(box.payloads[static_cast<std::size_t>(i)].size() == static_cast<std::size_t>(lengths[i]));
        INFRA_CHECK(box.payloads[static_cast<std::size_t>(i)][0] == static_cast<std::byte>(lengths[i]));
    }
    INFRA_CHECK(runner.engine->Stats().coalesced_completions == 0);
    runner.Stop();
    INFRA_CHECK(static_cast<bool>(runner.status));
}

void TestPlanSendGroupPure() {
    using infra::net::detail::OutboundDatagram;
    using infra::net::detail::PlanSendGroup;
    OutboundDatagram items[65];
    for (std::uint32_t i = 0; i < 65; ++i) {
        items[i].destination = Loopback(9);
        items[i].length = 20;
        items[i].slot = 1;
    }
    const auto capped = PlanSendGroup(items, 65, true);
    INFRA_CHECK(capped.count == 64 && capped.segmented && capped.segment_size == 20);
    items[3].length = 10;
    const auto tail = PlanSendGroup(items, 6, true);
    INFRA_CHECK(tail.count == 4 && tail.segmented);
    items[2].length = 5;
    items[3].length = 20;
    const auto middle = PlanSendGroup(items, 6, true);
    INFRA_CHECK(middle.count == 3 && middle.segmented);
    items[2].length = 20;
    items[3].length = 20;
    items[4].destination = Loopback(10);
    const auto switched = PlanSendGroup(items, 6, true);
    INFRA_CHECK(switched.count == 4);
    items[0].length = 0;
    const auto empty = PlanSendGroup(items, 4, true);
    INFRA_CHECK(empty.count == 1 && !empty.segmented);
    items[0].length = 20;
    const auto plain = PlanSendGroup(items, 4, false);
    INFRA_CHECK(plain.count == 1 && !plain.segmented);
}

void TestReceiveCallbackThrowAbandonsRest() {
    UdpEngineOptions options;
    options.batch_limit = 1;
    options.receive_slots = 4;
    Runner runner(Make(options));
    struct State {
        UdpEngine* engine = nullptr;
        std::mutex mu;
        std::condition_variable cv;
        int delivered = 0;
        bool armed_throw = true;
        std::vector<std::byte> last;
    } state;
    state.engine = runner.engine.get();
    auto bound = runner.engine->Bind(Loopback(0));
    INFRA_CHECK(bound.has_value());
    INFRA_CHECK(static_cast<bool>(runner.engine->SetReceiveHandler(
        [](void* user, std::span<const Datagram> batch) {
            auto* state = static_cast<State*>(user);
            if (state->armed_throw) {
                state->armed_throw = false;
                throw std::runtime_error("receive failed");
            }
            std::lock_guard lock(state->mu);
            state->delivered += static_cast<int>(batch.size());
            if (!batch.empty()) state->last.assign(batch.back().payload.begin(), batch.back().payload.end());
            state->cv.notify_all();
        },
        &state)));
    runner.engine->TestPauseDelivery(true);
    runner.Start();
    DatagramSocket peer = Peer();
    for (int i = 0; i < 4; ++i) {
        const std::byte mark = static_cast<std::byte>(i + 1);
        SendPeer(peer, bound->local, &mark, 1);
    }
    WaitUntil([&] { return runner.engine->TestReadyDatagrams() >= 4; });
    runner.engine->TestPauseDelivery(false);
    WaitUntil([&] { return runner.engine->Stats().callback_exceptions >= 1; });
    WaitUntil([&] { return runner.engine->Stats().datagrams_abandoned >= 3; });
    const std::byte after{0x7e};
    SendPeer(peer, bound->local, &after, 1);
    {
        std::unique_lock lock(state.mu);
        INFRA_CHECK(state.cv.wait_for(lock, std::chrono::seconds(5), [&] { return state.delivered >= 1; }));
    }
    INFRA_CHECK(state.last.size() == 1 && state.last[0] == after);
    INFRA_CHECK(runner.engine->TestReceivePosted() <= options.receive_slots);
    runner.Stop();
    INFRA_CHECK(static_cast<bool>(runner.status));
    INFRA_CHECK(runner.engine->Stats().callback_exceptions >= 1);
}

} // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--terminate-child") == 0) return RunTerminateChild();
    try {
        TestCreateValidation();
        TestSplitInboundPure();
        TestPlanSendGroupPure();
        TestBindPortZeroReceives();
        TestEmptyAndZeroPayloads();
        TestQueueFullKeepsBuffer();
        TestOversizedSendKeepsBuffer();
        TestTruncatedDatagramIsDropped();
        TestTwoSlotsAndCap();
        TestOtherThreadIsBusy();
        TestStopAndDestroyWhileSending();
        TestInjectedSendError();
        TestSendErrorWithoutHandler();
        TestWakeFiresOnceAndStopWins();
        TestPostedDepth();
        TestReusePortRejectsEphemeral();
        TestBothRateOptionsRejected();
        TestReceiveCallbackThrowAbandonsRest();
        TestCoalesceRoundTrip();
        TestUnequalCoalescePreservesOrder();
        TestZeroCopyRoundTrip();
        TestZeroCopyHoldsQueue();
        TestNoAllocOnEcho();
        TestManySourcesDoNotOpenSockets();
        TestTerminateInCallback(argv[0]);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
