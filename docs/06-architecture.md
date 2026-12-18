# 模块架构与依赖边界

目标层级（未实现的模块不代表当前已交付）：

```text
Applications
  └─ optional domain adapters
      ├─ infra::io
      ├─ infra::execution
      ├─ infra::observability
      ├─ infra::cache / infra::codec
      └─ infra::concurrency
             └─ infra::memory
                    └─ infra::core
       private platform backends under infra::io
```

当前真实依赖：
- core：只依赖标准库，不依赖平台 backend。
- memory：依赖 core。
- concurrency：依赖 core 和 Threads。
- infra：组合首批组件。
- core 不依赖 concurrency；memory 不依赖 I/O；concurrency 不知道 LSM DB 或业务任务类型。

当前 Error/Result 是值类型；ByteView 是借用视图，Buffer 是拥有型对象；Arena 是具体类型，不提供猜测性 allocator 虚接口；ThreadPool 是具体执行组件，只有在出现多个真实调度后端时才考虑抽取 Executor。

防止领域泄漏：公共头文件不得出现 MemTable、SuperVersion、WAL sequence、SSTable、MANIFEST tag 等业务概念。
