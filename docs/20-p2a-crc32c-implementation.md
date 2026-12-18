# P2a CRC32C 提取记录

## 源码审计基线

- 来源：`jefferyliangmh/lsm-tree`
- 分支：`correctness/integrity-gate-20261213b`
- SHA：`66880bc98b778c50e817f3a1df5c0e46675d42c0`
- 检查文件：`include/lsm/crc32c.h`、`src/crc32c_hw_sse42.cpp`、`tests/test_crc32c.cpp`、`CMakeLists.txt`。
- 来源仓库无仓库级许可证声明；本批独立编写算法实现，不复制来源文件或第三方代码。

## 通用化改造

- 移除 `lsm::` 命名空间、WAL/SST 领域注释与 `LSM_CRC_BACKEND` 环境变量。
- 输入统一为借用的 `infra::ByteView`，避免裸指针/长度 API。
- 保留标准 Castagnoli 反射多项式、初值/最终异或和 Extend 分段续算语义。
- 用独立逐位 Reference Oracle 测试，不复用生产查表逻辑。
- x86/x64 使用运行时 CPUID SSE4.2 检测和硬件 CRC 指令；其它平台静默回退软件。
- 硬件路径不要求全库提高指令集基线。
- 函数局部 static 缓存选中的后端，无可变 Configure 状态，首调初始化线程安全。
- `infra::codec` 独立 CMake target，静态库导出并通过 `infra::infra` 聚合。

## 测试内容

- 标准向量、空输入、单零字节。
- 逐位 oracle 对照软件与当前自动选择后端。
- 8/16/32/64/128/256/512/1024/4096 等边界附近与偏移视图。
- 分段 Extend 等价于完整 Compute，含空 chunk。
- 并发 Compute/ComputeSoftware。
- 4MiB 非对齐子范围与分段续算。
- 独立安装 consumer 真正链接 `infra::codec` 并执行 CRC32C。

## 设计边界

XXH64/Bloom hash 与 CRC32C 分开提取；ByteCodec 的字节序、varint、边界/溢出检查随后单独设计。CRC32C 不是密码学认证机制，不负责持久化格式布局或物理持久性。
