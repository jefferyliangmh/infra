#pragma once

// 子进程在回调里销毁引擎。平台差异在 child_abort_*.cpp，测试只看契约结果。

namespace infra::test {

[[nodiscard]] bool ChildAborted(const char* executable);

} // namespace infra::test
