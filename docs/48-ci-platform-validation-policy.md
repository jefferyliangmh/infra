# CI 平台验证策略

## 日常分支与 PR 验证

日常开发和 PR 验证只运行 Linux。主构建保留 GCC 与 Clang 两个编译器；
ASan/UBSan、TSan、Clang-Tidy、io_uring、fuzz、benchmark 和 RocksDB 专项也均在
Linux runner 上运行。常规 PR 不启动 Windows runner。

当前库的正式平台支持为 Linux 和 Windows。macOS 不在当前支持矩阵内，
因此不把 macOS 作为本次延迟验证的平台。

## 合并 main 前的跨平台验证

在 PR 准备合并前，为 PR 添加标签：

`pre-merge-platform-validation`

该标签会触发 `.github/workflows/pre-merge-platform-validation.yml`，统一执行：

- Windows MSVC x64 全量构建、测试、安装及已安装消费者验证；
- Windows IOCP 基准目标构建和完整 batch-size 指标/原始样本校验。

也可以在 GitHub Actions 中手动运行 **Pre-merge cross-platform validation**，
并将运行 ref 选择为待合并 PR 的最新分支。

## 发布工作流

发布包工作流不再因 `integration/**` 分支的普通 push 启动。它只由版本标签
或显式的 workflow_dispatch 启动；发布阶段仍构建 Linux 和 Windows 包。
