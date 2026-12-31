// 记录 UdpEngine 的回环矩阵。每种载荷 21 轮。
// 只要求行存在、速率为正、收发 XXH64 一致。64 字节 p50 慢于阻塞对照三倍以上只写备注。

#include "infra/hash/xxh64.hpp"
#include "infra/net/datagram_socket.hpp"
#include "infra/net/process_probe.hpp"
#include "infra/net/udp_engine.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using infra::Buffer;
using infra::ByteView;
using infra::MutableByteView;
using infra::hash::XXH64;
using infra::net::Datagram;
using infra::net::DatagramSocket;
using infra::net::Ipv4Address;
using infra::net::UdpEngine;
using infra::net::UdpEngineOptions;
using Clock = std::chrono::steady_clock;

constexpr int kRounds = 21;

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

struct Echo {
    UdpEngine* engine = nullptr;
    std::vector<Buffer> pool;
    std::uint32_t next = 0;
    bool failed = false;
};

void OnEcho(void* user, std::span<const Datagram> batch) {
    auto* echo = static_cast<Echo*>(user);
    for (const Datagram& datagram : batch) {
        if (echo->next >= echo->pool.size() || datagram.payload.size() > echo->pool[echo->next].Size()) {
            echo->failed = true;
            return;
        }
        Buffer& slot = echo->pool[echo->next++];
        if (slot.Size() != datagram.payload.size()) slot.Resize(datagram.payload.size());
        std::memcpy(slot.MutableView().data(), datagram.payload.data(), datagram.payload.size());
        if (!echo->engine->Send(datagram.slot, datagram.source, slot, 0)) echo->failed = true;
    }
}

struct Row {
    std::string name;
    bool coalesce = false;
    int payload = 0;
    int ops = 0;
    bool mixed = false;
    bool burst = false;
    bool required = true;
};

struct Result {
    double p50_ns = 0;
    double p99_ns = 0;
    double datagrams_s = 0;
    double mib_s = 0;
    double cpu_per_wall = 0;
    std::uint64_t truncated = 0;
    std::uint64_t abandoned = 0;
    std::uint64_t drops = 0;
    std::uint64_t coalesced_completions = 0;
    std::uint64_t coalesced_datagrams = 0;
    std::uint64_t xxh_sent = 0;
    std::uint64_t xxh_recv = 0;
    bool skipped = false;
};

std::vector<std::byte> Payload(int length, int salt) {
    std::vector<std::byte> bytes(static_cast<std::size_t>(length));
    for (int i = 0; i < length; ++i) bytes[static_cast<std::size_t>(i)] = static_cast<std::byte>((i + salt) & 0xff);
    return bytes;
}

int MixedLength(int index) {
    const int lengths[] = {8, 16, 24, 40, 64};
    return lengths[index % 5];
}

Result RunEngine(const Row& row) {
    UdpEngineOptions options;
    options.coalesce = row.coalesce;
    options.max_datagram_bytes = 1200;
    options.receive_slots = 64;
    options.batch_limit = 64;
    options.max_queued_datagrams = 4096;
    options.max_queued_bytes = 8 * 1024 * 1024;
    options.receive_buffer_bytes = 4 * 1024 * 1024;
    options.send_buffer_bytes = 4 * 1024 * 1024;
    auto created = UdpEngine::Create(options);
    if (!created) {
        const auto code = created.error().code;
        if (code == infra::Errc::not_supported || code == infra::Errc::permission_denied) {
            Result skipped;
            skipped.skipped = true;
            return skipped;
        }
        throw std::runtime_error(created.error().ToString());
    }
    Echo echo;
    const int pool_count = row.ops * kRounds + 64;
    echo.pool.resize(static_cast<std::size_t>(pool_count));
    const int pool_bytes = row.mixed ? 64 : row.payload;
    for (auto& buffer : echo.pool) buffer.Resize(static_cast<std::size_t>(pool_bytes));
    auto engine = std::move(*created);
    echo.engine = engine.get();
    auto bound = engine->Bind(Loopback(0));
    if (!bound) throw std::runtime_error(bound.error().ToString());
    if (!engine->SetReceiveHandler(&OnEcho, &echo)) throw std::runtime_error("handler");
    infra::net::DatagramOptions socket_options;
    socket_options.receive_buffer_bytes = 4 * 1024 * 1024;
    socket_options.send_buffer_bytes = 4 * 1024 * 1024;
    socket_options.io_timeout = std::chrono::milliseconds(5000);
    auto peer_created = DatagramSocket::Bind(Loopback(0), socket_options);
    if (!peer_created) throw std::runtime_error(peer_created.error().ToString());
    DatagramSocket peer = std::move(*peer_created);
    struct Joined {
        UdpEngine* engine = nullptr;
        std::thread worker;
        ~Joined() {
            if (engine != nullptr) engine->Stop();
            if (worker.joinable()) worker.join();
        }
    } joined;
    joined.engine = engine.get();
    joined.worker = std::thread([&] {
        const auto status = engine->Run();
        if (!status) echo.failed = true;
    });
    std::vector<double> samples;
    samples.reserve(static_cast<std::size_t>(kRounds));
    XXH64::Value sent_hash = 0;
    XXH64::Value recv_hash = 0;
    std::uint64_t sent_count = 0;
    std::uint64_t recv_count = 0;
    std::uint64_t bytes = 0;
    const auto before = infra::net::SampleProcess();
    for (int round = 0; round < kRounds; ++round) {
        const auto started = Clock::now();
        for (int i = 0; i < row.ops; ++i) {
            const int length = row.mixed ? MixedLength(i) : row.payload;
            const auto payload = Payload(length, i + round);
            const auto piece = XXH64::Compute(ByteView(payload.data(), payload.size()),
                                             static_cast<XXH64::Value>(sent_count + 1));
            sent_hash = sent_hash * 1315423911ull + piece;
            if (!peer.SendTo(bound->local, ByteView(payload.data(), payload.size()))) {
                throw std::runtime_error("benchmark send");
            }
            ++sent_count;
            bytes += static_cast<std::uint64_t>(length);
            if (!row.burst) {
                std::vector<std::byte> back(static_cast<std::size_t>(length));
                auto got = peer.Receive(MutableByteView(back.data(), back.size()));
                if (!got || got->size != back.size()) throw std::runtime_error("benchmark receive");
                const auto piece =
                    XXH64::Compute(ByteView(back.data(), got->size), static_cast<XXH64::Value>(recv_count + 1));
                recv_hash = recv_hash * 1315423911ull + piece;
                ++recv_count;
            }
        }
        if (row.burst) {
            for (int i = 0; i < row.ops; ++i) {
                const int length = row.payload;
                std::vector<std::byte> back(static_cast<std::size_t>(length));
                auto got = peer.Receive(MutableByteView(back.data(), back.size()));
                if (!got || got->size != back.size()) throw std::runtime_error("benchmark burst receive");
                const auto piece =
                    XXH64::Compute(ByteView(back.data(), got->size), static_cast<XXH64::Value>(recv_count + 1));
                recv_hash = recv_hash * 1315423911ull + piece;
                ++recv_count;
            }
        }
        samples.push_back(static_cast<double>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - started).count()));
    }
    const auto after = infra::net::SampleProcess();
    engine->Stop();
    joined.worker.join();
    if (echo.failed) throw std::runtime_error("benchmark echo failed");
    const auto stats = engine->Stats();
    Result result;
    double total_ns = 0;
    for (double sample : samples) total_ns += sample;
    result.p50_ns = NearestRank(samples, 0.50) / static_cast<double>(row.ops);
    result.p99_ns = NearestRank(samples, 0.99) / static_cast<double>(row.ops);
    result.datagrams_s = total_ns > 0 ? static_cast<double>(sent_count) * 1e9 / total_ns : 0;
    result.mib_s = total_ns > 0 ? static_cast<double>(bytes) / (1024.0 * 1024.0) * 1e9 / total_ns : 0;
    const double wall = std::max(1.0, after.wall_ns - before.wall_ns);
    const double cpu = std::max(0.0, after.cpu_ns - before.cpu_ns);
    result.cpu_per_wall = cpu / wall;
    result.truncated = stats.datagrams_truncated;
    result.abandoned = stats.datagrams_abandoned;
    result.drops = sent_count > recv_count ? sent_count - recv_count : 0;
    result.coalesced_completions = stats.coalesced_completions;
    result.coalesced_datagrams = stats.coalesced_datagrams;
    result.xxh_sent = sent_hash;
    result.xxh_recv = recv_hash;
    return result;
}

Result RunBlocking(int payload, int ops) {
    infra::net::DatagramOptions socket_options;
    socket_options.receive_buffer_bytes = 4 * 1024 * 1024;
    socket_options.send_buffer_bytes = 4 * 1024 * 1024;
    socket_options.io_timeout = std::chrono::milliseconds(5000);
    auto server_created = DatagramSocket::Bind(Loopback(0), socket_options);
    auto client_created = DatagramSocket::Bind(Loopback(0), socket_options);
    if (!server_created || !client_created) throw std::runtime_error("blocking sockets");
    DatagramSocket server = std::move(*server_created);
    DatagramSocket client = std::move(*client_created);
    std::atomic<bool> stop{false};
    struct Joined {
        std::atomic<bool>* stop = nullptr;
        DatagramSocket* client = nullptr;
        DatagramSocket* server = nullptr;
        std::thread worker;
        ~Joined() {
            if (stop != nullptr) stop->store(true, std::memory_order_relaxed);
            if (client != nullptr && server != nullptr) {
                const std::byte poke{0};
                (void)client->SendTo(server->LocalAddress(), ByteView(&poke, 1));
            }
            if (worker.joinable()) worker.join();
        }
    } joined;
    joined.stop = &stop;
    joined.client = &client;
    joined.server = &server;
    joined.worker = std::thread([&] {
        std::vector<std::byte> buffer(static_cast<std::size_t>(payload));
        while (!stop.load(std::memory_order_relaxed)) {
            auto got = server.Receive(MutableByteView(buffer.data(), buffer.size()));
            if (!got) continue;
            if (!server.SendTo(got->source, ByteView(buffer.data(), got->size))) continue;
        }
    });
    std::vector<double> samples;
    XXH64::Value sent_hash = 0;
    XXH64::Value recv_hash = 0;
    std::uint64_t bytes = 0;
    for (int round = 0; round < kRounds; ++round) {
        const auto started = Clock::now();
        for (int i = 0; i < ops; ++i) {
            const auto payload_bytes = Payload(payload, i + round);
            const auto sent_piece = XXH64::Compute(ByteView(payload_bytes.data(), payload_bytes.size()),
                                                  static_cast<XXH64::Value>(static_cast<std::uint64_t>(round) * ops + i + 1));
            sent_hash = sent_hash * 1315423911ull + sent_piece;
            if (!client.SendTo(server.LocalAddress(), ByteView(payload_bytes.data(), payload_bytes.size()))) {
                throw std::runtime_error("blocking send");
            }
            std::vector<std::byte> back(static_cast<std::size_t>(payload));
            auto got = client.Receive(MutableByteView(back.data(), back.size()));
            if (!got || got->size != back.size()) throw std::runtime_error("blocking receive");
            const auto recv_piece = XXH64::Compute(ByteView(back.data(), got->size),
                                                  static_cast<XXH64::Value>(static_cast<std::uint64_t>(round) * ops + i + 1));
            recv_hash = recv_hash * 1315423911ull + recv_piece;
            bytes += static_cast<std::uint64_t>(payload);
        }
        samples.push_back(static_cast<double>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - started).count()));
    }
    stop.store(true, std::memory_order_relaxed);
    const std::byte poke{0};
    (void)client.SendTo(server.LocalAddress(), ByteView(&poke, 1));
    joined.worker.join();
    Result result;
    double total_ns = 0;
    for (double sample : samples) total_ns += sample;
    result.p50_ns = NearestRank(samples, 0.50) / static_cast<double>(ops);
    result.p99_ns = NearestRank(samples, 0.99) / static_cast<double>(ops);
    result.datagrams_s = total_ns > 0 ? static_cast<double>(ops * kRounds) * 1e9 / total_ns : 0;
    result.mib_s = total_ns > 0 ? static_cast<double>(bytes) / (1024.0 * 1024.0) * 1e9 / total_ns : 0;
    result.xxh_sent = sent_hash;
    result.xxh_recv = recv_hash;
    return result;
}

void Print(const Row& row, const Result& result, const Result* baseline, const std::string& note) {
    std::cout << row.name << ',' << (row.coalesce ? "on" : "off") << ',' << row.payload << ',' << kRounds << ','
              << result.datagrams_s << ',' << result.mib_s << ',' << result.p50_ns << ',' << result.p99_ns << ','
              << result.cpu_per_wall << ',' << result.truncated << ',' << result.abandoned << ',' << result.drops
              << ',' << result.coalesced_completions << ',' << result.coalesced_datagrams << ',' << result.xxh_sent
              << ',' << result.xxh_recv << ',' << (baseline != nullptr ? baseline->p50_ns : 0) << ',' << note << '\n';
}

} // namespace

int main() {
    try {
        const Row rows[] = {
            {"udp64", false, 64, 1000, false, false, true},
            {"udp64", true, 64, 1000, false, false, false},
            {"udp1200", false, 1200, 400, false, false, true},
            {"udp1200", true, 1200, 400, false, false, false},
            {"udpmixed", true, 64, 400, true, false, false},
            {"udp1200burst", false, 1200, 64, false, true, true},
        };
        std::cout << "workload,coalesce,payload,rounds,datagrams_per_s,mib_s,p50_ns,p99_ns,cpu_per_wall,"
                     "truncated,abandoned,drops,coalesced_completions,coalesced_datagrams,xxh64_sent,xxh64_recv,"
                     "baseline_p50_ns,note\n";
        Result baseline64;
        bool have_baseline = false;
        for (const Row& row : rows) {
            Result result = RunEngine(row);
            if (result.skipped) {
                if (row.required) throw std::runtime_error(row.name + " is required and was skipped");
                Print(row, result, nullptr, "skipped");
                continue;
            }
            if (!(result.datagrams_s > 0 && result.mib_s > 0 && result.p50_ns > 0 && result.xxh_sent == result.xxh_recv &&
                  result.drops == 0)) {
                throw std::runtime_error(row.name + " measurement failed");
            }
            if (row.mixed && result.coalesced_completions != 0) {
                throw std::runtime_error("mixed lengths reported coalesced completions");
            }
            const Result* baseline = nullptr;
            std::string note = "recorded";
            if (row.burst) note = "burst";
            if (row.mixed) note = "mixed lengths are not coalesced";
            if (row.payload == 64 && !row.coalesce && !row.mixed && !row.burst) {
                baseline64 = RunBlocking(64, row.ops);
                have_baseline = baseline64.datagrams_s > 0 && baseline64.xxh_sent == baseline64.xxh_recv;
                if (!have_baseline) throw std::runtime_error("blocking baseline failed");
                baseline = &baseline64;
                if (result.p50_ns > baseline64.p50_ns * 3.0) note += "; 64B p50 above 3x blocking loopback";
            }
            Print(row, result, baseline, note);
        }
        if (!have_baseline) throw std::runtime_error("missing 64-byte baseline");
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
