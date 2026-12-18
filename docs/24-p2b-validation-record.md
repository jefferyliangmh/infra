# P2b XXH64 批次验证记录

日期：2026-12-18。

## 被验证提交

- 仓库：`jefferyliangmh/infra`
- 分支：`extract/p2-xxh64`
- 验证提交：`068ce97e418643d38d9571eee7847542f22fd738`
- GitHub Actions run：<https://github.com/jefferyliangmh/infra/actions/runs/50239522494>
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

## XXH64 专项测试覆盖

`infra_xxh64_tests` 覆盖：

- 上游 xxHash sanity test vectors，使用一致的确定性 sanity buffer 生成规则。
- seed=0 与 seed=0x9E3779B1 的公开测试向量。
- 长度 0/1/2/3/4/7/8/15/16/31/32/33/63/64/255/4096。
- 32-byte stripe 主循环与 8/4/1-byte 尾部处理的关键边界。
- 非对齐 ByteView 与对齐副本得到相同 digest。
- seed 参数按标准参与计算。
- 8 线程并发计算同一视图。
- 安装 consumer 实际计算空输入的 XXH64 标准向量。

测试向量来源：<https://github.com/Cyan4973/xxHash/blob/dev/tests/sanity_test_vectors.h>；输入填充规则来源：<https://github.com/Cyan4973/xxHash/blob/dev/tests/sanity_test.c>。本仓库只固化选定公开结果值并独立编写算法与测试，不复制第三方实现代码。

## 安装消费者

GCC、Clang、MSVC 三个平台均完成安装后的独立 consumer：
1. 安装 infra；
2. 独立 consumer 调用 `find_package(infra CONFIG REQUIRED)`；
3. 链接 `infra::infra`（聚合 target 传递包含 `infra::codec`）；
4. 实际计算空输入 XXH64，校验标准结果 `0xEF46DB3751D8E999`；
5. consumer 编译、链接和 CTest 运行通过。

## 验证边界

- 本记录只证明上述 SHA 和 workflow 真正执行的任务通过，不构成形式化正确性证明。
- ASan/UBSan 和 TSan 在 Linux GCC runner 上运行；Windows 不在本轮 sanitizer 覆盖内。
- 未验证 macOS、ARM64、Fuzz、长稳 Soak、性能基准和 SIMD 批量后端。
- 算法按 little-endian 读取 32/64 位输入 word，使 digest 不依赖 host endian；未提供跨版本 ABI 稳定性承诺。
- XXH64 是非加密型哈希，不应作为身份认证、密码哈希或 MAC。
- 项目仍为开发版；未承诺 ABI 稳定或生产发布。
