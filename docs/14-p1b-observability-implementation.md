# P1b Observability 提取记录

## 源码审计基线

- 来源：`jefferyliangmh/lsm-tree`
- 分支：`correctness/integrity-gate-20261213b`
- SHA：`66880bc98b778c50e817f3a1df5c0e46675d42c0`
- 只读检查：`include/lsm/logger.h`、`include/lsm/metrics.h`、`src/metrics.cpp`、`include/lsm/options.h`、`src/db.cpp`。
- 来源仓库无仓库级许可证声明；本批独立编写，不复制源文件或第三方实现。

## 抽取内容

- LogLevel：info/warning/error。
- ILogSink：窄的输出目的地接口。
- StderrLogSink、FileLogSink、CallbackLogSink。
- Logger：阈值过滤、不可变 sink fan-out、失败收集。
- Counter、Gauge、Histogram：低开销观测基础类型。
- `infra::observability` header-only 模块，独立测试 target。

## 与来源实现的有意差异

- 文件日志打开失败会返回错误；不在公共 sink 中静默回退 stderr。stderr 是显式 sink。
- 回调失败会转换 Error；多个 sink 的调用继续执行，不因单个 sink 失败中断 fan-out。
- 消息用借用 string_view 表示，sink 不得保留；异步 sink 必须自行复制。
- FileLogSink 的 fflush 不声称 durable sync。
- Metrics 分为 Counter/Gauge/Histogram，不暴露 EngineCounters 或 FilterTelemetry 的 LSM 专用字段名。
- Histogram bucket bounds 在构造时固定；没有动态分配热路径。
- 本批不包括 exporter、注册表、标签系统或后台上报。

## 验收

- Logger 级别过滤、回调 fan-out、多线程调用、异常隔离。
- FileLogSink 追加、Flush 和错误路径。
- Counter 并发增量；Gauge set/add。
- Histogram 边界桶、overflow 桶、snapshot 和 quiescent reset。
- GCC/Clang/MSVC C++23、ASan/UBSan、TSan、独立安装 consumer。
