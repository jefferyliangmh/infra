#include <infra/concurrency/thread_pool.hpp>
#include <infra/core/buffer.hpp>
#include <infra/memory/arena.hpp>
#include <atomic>
#include <iostream>

int main() {
    infra::Buffer buffer(8);
    infra::Arena arena;
    auto allocation = arena.Allocate(32, 16);
    if (!allocation) return 1;
    std::atomic<int> value{0};
    infra::ThreadPoolOptions options;
    options.worker_count = 1;
    options.queue_capacity = 8;
    infra::ThreadPool pool(options);
    if (!pool.Submit([&value] { value.store(23, std::memory_order_relaxed); })) return 2;
    if (!pool.Shutdown()) return 3;
    if (value.load(std::memory_order_relaxed) != 23) return 4;
    std::cout << "infra installed consumer: OK\n";
    return 0;
}
