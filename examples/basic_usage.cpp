#include "infra/concurrency/thread_pool.hpp"
#include "infra/core/buffer.hpp"
#include "infra/memory/arena.hpp"

#include <atomic>
#include <iostream>
#include <string_view>

int main() {
    infra::Buffer buffer;
    buffer.Resize(4);
    buffer.mutable_view()[0] = std::byte{0x49};
    buffer.mutable_view()[1] = std::byte{0x4E};
    buffer.mutable_view()[2] = std::byte{0x46};
    buffer.mutable_view()[3] = std::byte{0x52};

    infra::Arena arena;
    auto allocation = arena.Allocate(64, 16);
    if (!allocation) {
        std::cerr << allocation.error().ToString() << '\n';
        return 1;
    }

    std::atomic<int> completed{0};
    infra::ThreadPoolOptions options;
    options.worker_count = 2;
    options.queue_capacity = 128;
    infra::ThreadPool pool(options);
    const auto submitted = pool.Submit([&completed] {
        completed.fetch_add(1, std::memory_order_relaxed);
    });
    if (!submitted) {
        std::cerr << submitted.error().ToString() << '\n';
        return 1;
    }
    const auto stopped = pool.Shutdown();
    if (!stopped) {
        std::cerr << stopped.error().ToString() << '\n';
        return 1;
    }

    std::cout << "infra: "
              << std::string_view{"core + memory + concurrency"}
              << ", tasks=" << completed.load(std::memory_order_relaxed)
              << ", buffer=" << buffer.size()
              << ", arena=" << allocation->size()
              << '\n';
    return completed == 1 ? 0 : 1;
}
