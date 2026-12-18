# P2a CRC32C 批次验证记录

日期：2026-12-18。

## 被验证提交

- 仓库：`jefferyliangmh/infra`
- 分支：`extract/p2-crc32c`
- 验证提交：`02963b57a8c20662b634befd41a08976993f1690`
- GitHub Actions run：<https://github.com/jefferyliangmh/infra/actions/runs/50238371890>
- Workflow：`infra-ci`
- Run conclusion：`success`

## Job 结果

| Job | 结果 | 验证范围 |
|---|---|---|
| Build (Linux GCC) | PASS | clean configure/build/CTest/install/installed consumer |
| Build (Linux Clang) | PASS | clean configure/build/CTest/install/installed consumer |
| Build (Windows MSVC) | PASS | clean configure/build/CTest/install/installed consumer |
| Sanitizers (asan_ubsan) | PASS | 独立 Debug 构建目录、编译和测试 |
| Sanitizers (tsan) | PASS | 独立 Debug 构建目录、编译和测试 |

## CRC32C 专项测试覆盖

`infra_codec_tests` 覆盖：

- 标准向量：空输入、ASCII `123456789`、单零字节。
- 与独立逐位参考 oracle 对照；oracle 不复用生产查表代码。
- 软件实现与自动分派实现逐位一致。
- 对齐与偏移视图：0/1/2/3/4/5/7/8/9、15/16/17、31/32/33、63/64/65、127/128、255/256、511/512、1023/1024、4095/4096。
- Extend 分段续算等价于完整 Compute，含空 chunk。
- 8 线程并发计算。
- 4MiB 非对齐子范围及二段续算。
- 查询真实有效后端；CPU 支持 SSE4.2 时使用硬件路径，否则回退软件。

## 安装消费者

GCC、Clang、MSVC 三个平台均完成安装后的独立 consumer：
1. 安装 infra；
2. 独立 consumer 调用 `find_package(infra CONFIG REQUIRED)`；
3. 链接 `infra::infra`（聚合 target 传递包含 `infra::codec`）；
4. 实际计算 `123456789` 的 CRC32C 并检查标准值 `0xE3069283`；
5. consumer 编译、链接和 CTest 运行通过。

## 验证边界

- 本记录只证明上述 SHA 和 workflow 真正执行的任务通过，不构成形式化正确性证明。
- ASan/UBSan 和 TSan 在 Linux GCC runner 上运行；Windows 不在本轮 sanitizer 覆盖内。
- 未验证 macOS、ARM64、Fuzz、长稳 Soak、性能基准和非 x86 硬件后端。
- 当前自动后端只针对 x86/x64 SSE4.2；其它架构使用软件路径。
- CRC32C 是错误检测码，不是密码学认证机制。
- 项目仍为开发版；未承诺 ABI 稳定或生产发布。
