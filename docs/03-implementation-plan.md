# 实施计划与依赖顺序

## Phase 0：只读审计

固定源分支与 SHA；核对源码、历史文档、测试、CI、平台差异和许可证。源仓库绝不写入。

## Phase 1：基础值类型、内存、执行

Error/Result、ByteView/Buffer、Arena、有界 ThreadPool。验收 C++23、GCC/Clang/MSVC、独立 consumer、单测、ASan/UBSan 和 TSan。

## Phase 2：文件系统

按真实调用场景定义 IReadableFile、IWritableFile、IFileSystem、IFileLock 等窄接口。区分 Write、Flush、Sync、SyncDirectory、AtomicReplace。Fake/FaultInjecting FS 覆盖短读写、错误和持久化顺序；POSIX/Windows 分别声明能力。

## Phase 3：观测与限速

Logger sink、Metrics counter/gauge/histogram、可取消和可控时钟的 RateLimiter。不泄漏 LSM 指标名称或后台任务优先级。

## Phase 4：队列、快照、缓存

先值语义 MPSC；无 profile 证据不自研 hazard pointer；缓存先定义 pin handle/eviction/deleter。Lock-free 组件必须有模型和确定性交错测试。

## Phase 5：编码与异步 I/O

CRC32C、Hash、CPU dispatch、ByteCodec。Async I/O 先定义 buffer ownership、取消、完成和关闭契约。

## Phase 6：跨项目集成

database、network、serial/Modbus 示例；验证 install/find_package、头文件依赖与版本策略。infra 不依赖消费它的项目。

当前分支仅为首批候选。CI 全绿、API 审查前不标记 Stable、不合并 main。
