# Production Readiness Hardening（生产可靠性加固）

## 1. 目标与基线

本计划针对 `jefferyliangmh/infra` 的生产试点和 1.0 发布准备，覆盖 C++23、Linux x86_64（GCC/Clang）与 Windows x86_64（MSVC）。ARM 与 macOS 不属于支持范围。源仓库 `lsm-tree` 始终只读，不在本计划中修改。

本批固定分支 `integration/p6-cross-platform-production`，审计基线为 P9 当前提交。实施必须遵守 [事务规则](07-transaction-rules.md)：固定 source/base SHA → 审计 → 设计 → 实现 → clean build → tests → CI → 复核；所有 P0 代码和文档在一个逻辑提交中完成，再执行统一验证。不得以旧提交 CI 结果证明新提交。

本计划区分三个结论：

- **代码/文档可完成项**：通过一个原子提交实现，并由本轮最终提交的 CI 验证。
- **部署环境验证项**：必须在目标文件系统、内核、设备和业务负载上验证；通用 CI 不足以替代。
- **GitHub 仓库设置项**：需要仓库管理员权限，不能通过普通代码提交或当前只读分支保护接口冒充完成。

## 2. P0 范围和验收标准

### P0-1：native Async Append 失败/取消语义

**问题**：native Async Append 在成功提交时先预留完整尾部区间。若请求之后被取消或仅写入部分数据，当前实现保留预留区间，以确保后续请求不会复用/覆盖仍可能被内核写入的范围。后续 Append 会从整个预留区间之后开始，因此可能留下空洞。之前公共接口文字没有明确写出这一点。

**实施**：

- 在公共 API 注释和 P8 契约中明确“成功提交即永久预留完整区间”；取消/失败不回滚 reservation。
- 明确错误时前缀可能已经写入；后续追加不会与其重叠，但日志可能有空洞。
- 添加跨平台取消竞争测试：取消一个大 Append 后再追加 marker，验证 marker 位于完整 reservation 之后；测试允许第一个请求成功完成或以错误结束，不依赖竞态获胜方。
- 等待相关 Append 完成后再 Sync；验证重开后 marker 可从预期偏移读取。

**验收**：Linux io_uring 和 Windows IOCP 测试都覆盖该语义；下游不能把 native Async Append 当成无空洞的紧凑日志。需要紧凑日志的业务必须使用 framing/checksum，并在恢复时验证、截断不完整尾部。

### P0-2：文件耐久性边界和进程退出恢复验证

**实施**：

- 文档规定 staging-file → file Sync → same-volume AtomicReplace → destination-parent Sync 的发布顺序。
- 跨目录 rename 时，明确需要分别考虑源目录和目标目录的目录项耐久性。
- 明确 `not_supported` 是耐久性降级，不等同于成功；由业务策略决定拒绝提交还是接受降级。
- 明确 Linux `fsync/rename/fsync(directory)` 与 Windows `FlushFileBuffers/MoveFileExW(WRITE_THROUGH)/directory flush attempt` 的边界；不宣称跨文件系统、设备缓存、虚拟化或网络存储均有统一掉电保证。
- 新增独立跨平台 child-process test：子进程完成 staging+file Sync 后、AtomicReplace 后、目录 Sync 后分别通过 `std::_Exit` 终止；父进程重新打开文件验证旧版本/新版本的事务可见性。

**验收边界**：该测试验证进程终止、句柄由操作系统回收以及重开一致性，**不是掉电测试**。真实 power-loss 恢复必须针对目标文件系统/设备使用 VM 断电或等价存储故障注入。CI 不能声称已证明硬件掉电耐久性。

### P0-3：Native Async 生命周期、取消和 Shutdown drain

**实施**：

- 保留“取消请求不等于原始内核 I/O 终态”的 ownership 规则。
- 测试取消竞争：结果允许成功或取消错误，但必须最终终结、释放 pending state。
- 测试已接受的大型 Read 在调用 Shutdown 后仍能获得完整终态结果；Shutdown 必须排空原请求后才停止 dispatcher/worker。
- 测试 append reservation 后续写入、Sync 和重新打开读取；保持 Sync 不可取消语义。

**验收**：Windows 与 Linux 的主构建/Release CTest 均通过；Linux 原生 io_uring 专项测试保持 required 模式，不把关键功能的环境跳过当成 PASS。

### P0-4：0.x 与 1.0 API/ABI 决策

**决策**：

- 当前 `0.1.x` 继续保持预 1.0：允许源码契约变更，但每个破坏性变更必须明确记录在 Changelog、API compatibility review 和迁移说明中。不得暗示跨 0.x 小版本源码兼容。
- 进入 `1.x` 后承诺公共源码 API 和语义兼容；移除/改变公共声明前必须先 deprecate、给出替代 API 和迁移周期。破坏性 API/语义变更进入下一个 major。
- **不承诺跨编译器、标准库、操作系统或构建配置的二进制 ABI 稳定性**。当前项目以 Static Library、模板和 inline header 实现为主，消费者应使用匹配的工具链/平台包并重新编译。若未来确需稳定共享库 ABI，必须另立 PIMPL/符号可见性/ABI 基线方案并启用 ABI checker，不把它隐含进当前承诺。
- 1.0 发布前冻结 public-header manifest、审核所有公开 ownership/thread-safety/error/ordering/durability contract、完善迁移文档，并通过 API/consumer 矩阵。

**验收**：当前版本号保持 0.1.0，不为了表示“生产级”提前发布 1.0。此决策进入 README/Changelog/release 文档。

### P0-5：GitHub 分支保护和必需检查

**期望仓库设置**（针对 `main` 和正式 release 分支）：

1. 禁止直接 push；必须通过 Pull Request。
2. 要求 PR 合并前通过 `infra-ci`：Linux GCC x64、Linux Clang x64、Windows MSVC x64、ASan/UBSan、TSan、Clang-Tidy、required Linux io_uring job。
3. 要求 PR 合并前通过 `API Compatibility Gate` 的三个 x64 矩阵及 installed consumer 检查。
4. 要求解决 review conversations；禁止 force-push 和删除受保护分支。
5. 有独立维护者时要求至少一名非 PR 作者批准；若只有单一维护者，则先不设置会令仓库无法合并的自我审批条件，建立第二名维护者后再启用。
6. 为减少 CI 重复，不强制要求分支在合并前与 base 完全同步；采用 merge queue 时另行评估其额外 CI 成本。紧急绕过需限制到管理员并记录原因。

注意：Fuzz、Soak、Benchmarks 和 Release package 工作流在 integration 分支 push 时运行，不是 PR 事件必需检查；可作为发布候选 SHA 的额外门禁，但不要把不会在 PR 事件触发的检查设为 PR required status。

**当前状态**：仓库 Ruleset `禁止删除或强制推送` 已处于 Active。已保存禁止删除、禁止 force-push、必须 PR、解决 review conversations，以及 10 个独立必需检查（3 个 x64 Build、ASan/UBSan、TSan、Clang-Tidy、Linux io_uring、3 个 x64 API Compatibility）。`strict_required_status_checks_policy=false`，不强制 PR 分支始终与 base 同步。规则页面：https://github.com/jefferyliangmh/infra/rules/29976854。

## 3. P0 之后的生产验证（不属于本轮 P0 代码提交）

- 在目标文件系统上执行长时间写入/同步/重命名/重启测试；对真实 power-loss 做独立验证。
- 把 Soak 从秒级 CI 冒烟扩展到小时级 nightly/预发布环境，覆盖 native I/O、Epoch 回收和多生产者 Append。
- 增加可控 ENOSPC/EIO、短写、文件系统只读、设备断连和资源耗尽故障注入。
- 扩展 Fuzz 语料和持续运行时长，加入更广泛的压缩 Codec 恶意/超限输出实现测试。
- 为 release tag 启用签名/来源证明、SBOM、依赖 Action SHA 固定和产物来源审计。
- 用真实业务指标建立吞吐、P50/P95/P99 延迟、CPU、RSS、排队深度、失败率与恢复时间基线；不使用跨机器绝对吞吐作为门槛。

## 4. CI 调度策略

一个 P0 逻辑批次只生成一个 commit。该提交由以下事件触发必要的工作流：

- PR 事件：主 CI、API compatibility gate。
- integration 分支 push：Fuzz、Soak、Benchmarks、Release package。

不为每个文档或代码文件单独提交，不在每个小修复后重复触发 CI。先完成全部 P0 变更，再集中验证最终 SHA。工作流失败时先分类原因，修复必须形成新 commit，新 SHA 必须重新跑受影响的矩阵。

## 5. 最终验收记录模板

- 基线 branch/SHA：记录实际读取值。
- 最终 commit SHA：记录 GitHub 返回值。
- 代码与文档 P0：逐项列出已完成/未完成。
- 本地 clean build/CTest/install/consumer：记录实际执行情况；无法在本地执行时不得伪报。
- CI：仅列出最终 SHA 对应的实际 workflow/run/job 结果。
- GitHub branch protection：提供规则页面/状态查询证据；若未设置，保留为阻塞项。
- power-loss：明确目标部署文件系统/设备是否经过真实断电测试；进程退出测试不能替代。
