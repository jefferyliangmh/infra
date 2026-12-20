# 源码基线与提取边界

审计日期：2026-12-18。

## 只读来源

来源仓库：<https://github.com/jefferyliangmh/lsm-tree>

- 审计分支：`correctness/integrity-gate-20261213b`
- HEAD：`66880bc98b778c50e817f3a1df5c0e46675d42c0`
- 对照分支 master：`fd14bc012359b157b5461a36977422b2d6923af7`
- compare：正确性分支 ahead 681、behind 0（审计时）。

本仓库只读取源仓库。提取、重写、测试和提交只发生在 infra。不得在 lsm-tree 创建/移动分支、提交、推送、PR 或修改内容。

## 标准与许可证

源项目 CMake 固定 C++20；infra 唯一目标为 C++23。

GitHub 仓库元数据未声明 lsm-tree 仓库级许可证（license 为 null），infra 已有 Apache-2.0 许可证。首批代码由本仓库独立编写，只记录来源文件、行为和设计问题，不逐字复制源代码或第三方实现。以后若需搬迁源文件，必须逐文件确认版权、许可证、NOTICE 与再许可权限。

## 首批来源映射

| 来源 | 观察到的语义或风险 | infra 处理 |
|---|---|---|
| `include/lsm/status.h` | 轻量状态码与消息 | 重写为 Error / C++23 expected Result |
| `include/lsm/slice.h` | 非拥有字节视图，外部控制生命周期 | 重写为 span ByteView |
| `include/lsm/arena.h` | bump allocator，thread-confined，OOM abort，不析构对象 | 加入对齐/溢出检查，OOM 返回，Create 限定平凡析构 |
| `include/lsm/util/thread_pool.h`、`src/util/thread_pool.cpp` | 固定线程数、FIFO、任务异常兜底、优雅排空、无界队列 | 独立重写为有界队列、取消与显式 shutdown |
| `include/lsm/rate_limiter.h` | 令牌桶、睡眠轮询、运行期调速 | 延后，先定义公平性/取消/时钟契约 |
| `include/lsm/env.h`、平台 env 实现 | 文件操作、文件锁、目录同步 | 延后，先完成 POSIX/Windows 持久性能力矩阵 |
| `include/lsm/mpsc_queue.h`、`port/atomic128.h` | 128 位 CAS、节点回收、发布间隙 | 延后，先做独立模型和内存序审查 |
| `include/lsm/util/rcu.h` | hazard domain、引用计数、TLS 生命周期 | 延后，验证线程退出/domain 销毁/资源回收 |
| `include/lsm/block_cache.h` | 分片 LRU、shared_ptr 句柄 | 延后，先定义 pin/eviction 语义 |
| `include/lsm/async_io.h`、平台实现 | io_uring 与 OVERLAPPED 的完成/取消差异 | 延后，先定义 buffer ownership、wait-error 收割与 shutdown |

## 历史材料与事实边界

本轮检查 README、CMake、并发模型、API/磁盘格式兼容矩阵、P0 进度、生产化计划、首批实施/验收、崩溃根因记录、正确性报告与审查台账、WAL 代际/Reset 协议和 CI 配置。

来源材料明确指出：历史报告和单次 CI 通过不能替代当前 HEAD 源码证据；TSan 不能证明 hazard-pointer 协议正确；进程级 crash 不代表掉电级持久性。

当前审查材料记录：
- DB/WAL 仍有序列连续性、MANIFEST 迁移与 Reset 组合风险需独立跟踪。
- Linux io_uring Wait 错误路径的在飞 buffer 生命周期疑似 P0 风险。
- POSIX 文件 fsync/目录 fsync 与 Windows FlushFileBuffers/目录持久化不天然等价。

因此首批不提取 DB/WAL/MANIFEST/SSTable/Compaction，不声称异步 I/O、RCU 或 MPSC 已交付。本文不是对源引擎正确性的形式化证明。
