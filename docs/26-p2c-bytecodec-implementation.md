# P2c ByteCodec 提取实施记录

## 源码审计基线

- 来源：`jefferyliangmh/lsm-tree`
- 分支：`correctness/integrity-gate-20261213b`
- SHA：`66880bc98b778c50e817f3a1df5c0e46675d42c0`
- 检查文件：`include/lsm/block.h`、`src/block.cpp`。
- 来源仓库无仓库级许可证声明；本批独立编写通用实现，不复制来源文件或第三方代码。

## 来源行为观察

- 当前 LSM Block 使用 LevelDB 风格 Varint32：每字节低 7 位数据与最高续位，最多 5 字节。
- 同一 Block entry 连续存 shared_len、non_shared_len、value_len 三个 Varint32，再接 key 后缀和值。
- 原 GetVarint32 会拦截截断和超过 5 字节，但未充分校验第 5 字节超出 uint32 位宽，也没有拒绝非最短编码。
- Block restart offset / entry 结构是 SST 专用格式，不属于通用字节编解码器。

## infra 设计

- `ByteReader` 借用 ByteView，按游标顺序解析。
- `ByteWriter` 借用 MutableByteView，只写入给定容量，不拥有、不扩展缓冲。
- 固定宽度整数统一 little-endian；Varint32/64 采用 canonical unsigned LEB128。
- 支持原始 bytes 和 varint32 长度前缀 bytes。
- Reader 先用局部游标完整验证字段，再提交新游标；失败时不消费输入。
- Writer 每次先完整预检容量；失败时输出与游标均不变化。
- 两个类均不可复制/移动，明确为单线程游标；底层 span 生命周期由调用方保证。
- 写入 raw/length-prefixed bytes 使用 memmove 语义支持缓冲区重叠。
- 不引入 BlockBuilder、Restart、InternalKey、SST trailer 等 LSM 领域类型。

## 测试内容

- Fixed16/32/64/U8 little-endian 字节序和 round-trip。
- Varint32/64 边界值、最大 uint32/uint64 与 round-trip。
- Length-prefixed bytes，包括含内嵌 NUL 的 payload。
- 短固定字段、短 raw bytes、Skip 越界。
- Varint 截断、过长、非最短、uint32 第五字节溢出、uint64 第十字节溢出。
- Length prefix 完整但 payload 截断、maximum_length 超限；检查失败后游标不变。
- Writer 固定/长度前缀容量不足；检查缓冲和游标不变。
- Raw bytes 与 length-prefixed bytes 的重叠输入输出场景。
- 安装 consumer 实际写入并读回 Varint32。

## 与既有组件关系

- ByteCodec 与 CRC32C/XXH64 同属 `infra::codec`，互不耦合。
- 它不负责校验和、哈希、业务字段名、版本、压缩或消息整体 framing。
- 本组件以 caller-owned span 为容量边界，不做自动增长和 heap allocation。
