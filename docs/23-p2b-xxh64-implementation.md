# P2b XXH64 提取记录

## 源码审计基线

- 来源：`jefferyliangmh/lsm-tree`
- 分支：`correctness/integrity-gate-20261213b`
- SHA：`66880bc98b778c50e817f3a1df5c0e46675d42c0`
- 检查文件：`include/lsm/hash_avx2.h`、`src/hash_avx2_msvc.cpp`、`tests/test_hash_avx2.cpp`。
- 来源仓库无仓库级许可证声明；本批独立编写算法实现，不复制来源文件或第三方实现。

## 提取边界

- 来源 `XXH64_Scalar` 是通用完整 XXH64 算法，可用于其它项目。
- `XXH64_Scalar_NoFinalMix` 是内部中间状态，不是完整 digest，不对外导出。
- `BloomHash::HashBatch` 和 AVX2 四路 avalanche 是 Bloom 优化，不是本批稳定 API。
- 本批只提供 `XXH64::Compute(ByteView, seed)`，用更窄的接口明确完整哈希语义。

## 通用化改造

- 输入统一为 `infra::ByteView`，消除裸指针/长度参数。
- 对所有 32/64 位 word 显式按 little-endian 解码，避免原实现依赖本机字节序。
- 用 offset/length 逻辑处理输入，空视图不会触发 null pointer arithmetic。
- seed 是显式 API 参数；缺省 seed 为 0。
- 算法使用 std::rotl，纯函数无共享状态、无分配、无平台后端。
- 作为 `infra::codec` 的第二个独立编译单元，仍由现有 codec target 导出。

## 测试

- 上游 xxHash 官方 sanity vector，使用相同确定性输入缓冲生成规则。
- seed=0 与 seed=0x9E3779B1 的公开向量。
- 长度边界覆盖至 4096 字节，包括 32-byte stripe 分界、255/256 和长输入。
- 非对齐 ByteView，确认地址对齐不影响 digest。
- 不同 seed 产生各自指定向量。
- 多线程并发计算。
- 独立安装 consumer 实际调用 XXH64 空输入标准向量。

## 后续

SIMD 批量 hash 需单独定义通用 batch 输入/输出接口和 benchmark，不把 Bloom filter 逻辑带入 codec。ByteCodec 与 Cache 继续分开提取。
