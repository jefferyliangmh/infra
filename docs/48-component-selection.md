# 组件选择

这一页只回答“该用哪一个”。预 1.0 允许源码不兼容；这里描述的是当前行为，不是长期 ABI 承诺。

## ThreadPool offload 还是 native I/O

| | `infra::async_io` | `infra::native_async_io` |
|---|---|---|
| 实现 | 阻塞 `pread/pwrite` 丢进有界线程池 | Linux io_uring，Windows IOCP |
| 依赖 | 只要 C++23 和 Threads | Linux 构建还要 liburing >= 2.5 |
| 适合 | 跨平台、低并发、调用次数不多 | 需要管线化提交、注册缓冲、固定文件或批量读 |
| 不要用 | 把线程池当完成队列；队列深度就是阻塞线程数 | 只为了少写一个 target。`infra::infra` 不再链接它 |

`NativeAsyncIoService::ReadAt` 仍然是每个请求一个 `std::future`。要一次 `io_uring_submit` 提交多条读，用 `ReadAtBatch`，再用 `WaitAll` 收结果。Windows 上批量接口只是一组 IOCP 操作，没有合并成一次系统调用。中途失败时，已经提交的前缀不会被取消。

## SnapshotStore 还是 Epoch

- **SnapshotStore**：发布一份不可变值，读者用 `shared_ptr` 把某个版本钉住。多个写者用 `atomic<shared_ptr>` CAS，没有写锁；旧值在发布线程、且不持有锁时析构，析构函数可以再次 `Publish`。适合配置、索引根、路由表这种“整份替换”。不要拿它做细粒度对象回收，版本值会按每次发布复制或移动。
- **Epoch / QSBR**：指针已经从共享结构摘掉之后，延迟运行析构。读者必须 `Enter`，并最终离开或 `Quiescent`。`Collect` 只扫还活着的 participant。回收回调优先放进 4 个指针大小的内联缓冲。注册、退休和回收仍然有互斥锁，不是 lock-free。调用线程自己拿着 `EpochGuard` 时，`Synchronize` 返回 `would_deadlock`。

两者不要叠成“快照里面再藏裸指针再靠 Epoch 回收”，除非读者在解引用那个裸指针期间一直持有 Guard。

## SkipList 还是 `std::map`

用 SkipList 的理由：键有序、要并发 `Find`/`Insert`/`Erase`，并且比较器或值析构可能重入容器。读路径只做原子计数和指针遍历，不拿 mutex。写者在改链前暂停新读者，但节点分配和析构都在这个窗口外面，所以值析构里调用 `Size()` 不会把自己锁死。

改用 `std::map` 加外面一把锁的理由：数据只在单线程建好、之后只读；或者键比较很重，而你本来就打算把整次操作放在一个临界区里。SkipList 的写者仍然是互斥的，不是 wait-free，层高也只是期望 O(log n) 的查找。

比较器可以抛异常，抛出时结构保持原样。不要在比较器里面再调用这张表。PMR 的 `allocate`/`deallocate` 被串行化，构造和析构不在这把锁里。

## 什么时候不要用这个 Cache

`ShardedLRUCache` 是固定分片容量的进程内 LRU：

- 容量按分片切开，**不会**互相借用。一个热点分片打满时，别的分片空着也没用。
- 值是 `shared_ptr<const T>`。需要原地修改、或者值比指针大得多又不想再分配一次时，不合适。
- 淘汰和析构发生在分片锁外面。这是为了让值析构可以重入缓存；代价是 `Lookup` 拿到的指针可以比缓存条目活得更久。
- 它不是磁盘缓存，没有校验和、没有 pin 配额以外的第二种容量，也没有跨进程共享。

键的哈希和唯一一次拷贝在锁外完成；相等比较在锁内、修改之前完成。相等比较抛异常时分片内容不变。

## 令牌桶

`BasicTokenBucket` 用整数令牌加纳秒余数，不再用 `double` 累加字节。速率 0 表示不限制。`RateLimiter` 外面的 FIFO 等待队列仍由 mutex 保护；取消不会退还已经扣掉的令牌。
