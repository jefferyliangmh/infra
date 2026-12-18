# P2c ByteCodec 批次验证记录

日期：2026-12-18。

## 被验证提交

- 仓库：`jefferyliangmh/infra`
- 分支：`extract/p2-bytecodec`
- 验证提交：`0b0405a039b6849c47e3972e746ea6745784105b`
- GitHub Actions run：<https://github.com/jefferyliangmh/infra/actions/runs/50241380701>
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

## ByteCodec 专项测试覆盖

`infra_bytecodec_tests` 覆盖：

- U8/Fixed16/Fixed32/Fixed64 的 little-endian 字节顺序和读写 round-trip。
- Varint32/Varint64 边界值、最大整数与 round-trip。
- 含内嵌 NUL 字节的 length-prefixed payload。
- 固定字段、raw bytes 和 Skip 的输入截断。
- Varint32/64 的截断、超最大字节数、数值溢出和非最短编码。
- 长度前缀存在但 payload 截断，以及调用方 maximum_length 上限。
- Reader 失败时位置不变。
- Writer 容量不足时输出字节与位置都不变。
- WriteBytes 和 WriteLengthPrefixedBytes 的输入/输出缓冲区重叠。
- Reset 与 0 长度读写。

## 安装消费者

GCC、Clang、MSVC 三个平台均完成安装后的独立 consumer：
1. 安装 infra；
2. 独立 consumer 调用 `find_package(infra CONFIG REQUIRED)`；
3. 链接 `infra::infra`（聚合 target 传递包含 `infra::codec`）；
4. 使用 ByteWriter 编码 Varint32(300)，ByteReader 读回并检查 reader 到达末尾；
5. consumer 编译、链接和 CTest 运行通过。

## 验证边界

- 本记录只证明上述 SHA 和 workflow 真正执行的任务通过，不构成形式化正确性证明。
- ASan/UBSan 和 TSan 在 Linux GCC runner 上运行；Windows 不在本轮 sanitizer 覆盖内。
- 未验证 macOS、ARM64、Fuzz、长稳 Soak、性能基准和协议级跨版本互操作。
- Reader/Writer 借用底层 span，调用方必须保证存储生命周期并避免未同步的并发访问。
- 项目仍为开发版；未承诺 ABI 稳定或生产发布。
