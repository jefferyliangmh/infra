# ByteCodec 组件契约

## 1. 模块职责

`infra::codec` 中的 ByteCodec 提供基础二进制字段读写原语：

- `ByteReader`：从不可变 borrowed ByteView 顺序读取字段。
- `ByteWriter`：向调用方提供的 MutableByteView 顺序写入字段。
- 固定宽度整数统一采用 little-endian。
- Varint32/64 使用 canonical unsigned LEB128。
- 支持原始 bytes 与 canonical varint32 长度前缀的 bytes 字段。

它不定义数据库、WAL、SST、网络帧或应用消息的整体布局；上层协议负责字段顺序、版本、校验和与语义。

## 2. 所有权与生命周期

### ByteReader
- 构造时借用输入 ByteView，不复制数据，不拥有存储。
- 原始输入内存必须至少存活到 Reader 最后一次使用结束。
- `ReadBytes` 和 `ReadLengthPrefixedBytes` 返回借用原输入的子视图；返回视图不能超过原始存储生命周期。
- Reader 不可复制或移动，避免意外复制游标状态；单实例 Thread-confined。

### ByteWriter
- 构造时借用调用方提供的 MutableByteView，不扩容、不分配。
- 输出缓冲必须至少存活到 Writer 最后一次使用结束。
- `Written()` 返回已经提交写入的前缀视图；其生命周期受底层输出缓冲限制。
- Writer 不可复制或移动，单实例 Thread-confined。
- `Reset()` 只将游标设回 0，不清空或擦除原有内存。

Reader/Writer 都不负责同步；多个线程不得无外部同步地同时操作同一个实例或同一段底层可变内存。

## 3. 固定宽度整数

- `Read/WriteFixed16`：2 字节 little-endian。
- `Read/WriteFixed32`：4 字节 little-endian。
- `Read/WriteFixed64`：8 字节 little-endian。
- `Read/WriteU8`：单字节。
- 读取前先确认剩余输入足够；不足时返回 `Errc::out_of_range`，游标不前移。
- 写入前先确认剩余容量足够；不足时返回 `Errc::resource_exhausted`，输出和游标不变。

## 4. Varint32/Varint64

- 编码为无符号 LEB128，每个字节低 7 位携带数据，最高位表示续字节。
- Varint32 最多 5 字节；第 5 字节只允许低 4 位承载数据。
- Varint64 最多 10 字节；第 10 字节只允许最低 1 位承载数据。
- 拒绝数值溢出、超最大编码长度、截断和非最短编码。
- 截断返回 `Errc::out_of_range`；非法/溢出/非规范编码返回 `Errc::invalid_argument`。
- Reader 在完整编码验证成功前不修改游标；Writer 在容量检查成功前不修改输出。

合法的标准 LEB128 编码与 LSM 当前 Varint32 字节布局兼容。拒绝 overlong 表示可避免同一数值存在多种字节编码。

## 5. Raw bytes 与长度前缀

- `WriteBytes/ReadBytes(count)` 写入/读取精确字节，不自动带长度。
- `WriteLengthPrefixedBytes` 在 payload 前写 canonical Varint32 字节长度；输入长度大于 UINT32_MAX 时返回 `Errc::out_of_range`。
- `ReadLengthPrefixedBytes(maximum_length)` 读取长度后检查调用方上限，再验证完整 payload 可用；成功时一次性推进到 payload 末尾。
- 任何长度前缀或 payload 截断都返回 `Errc::out_of_range`，并保证 Reader 游标保持调用前位置。
- 长度超出 maximum_length 返回 `Errc::out_of_range`，游标保持不变。
- Writer 在写入 prefix/payload 前预检两者总容量；容量不足返回 `Errc::resource_exhausted`，不留下半个字段。
- `WriteBytes` 与 `WriteLengthPrefixedBytes` 支持输入视图和目标输出缓冲重叠；写入按 memmove 语义处理。

## 6. 事务性失败保证

| 操作 | 失败情形 | 失败后保证 |
|---|---|---|
| ReadFixed/ReadBytes/Skip | 输入剩余不足 | Reader 游标不变 |
| ReadVarint32/64 | 截断、溢出、过长、非 canonical | Reader 游标不变 |
| ReadLengthPrefixedBytes | 前缀非法、超过限制、payload 截断 | Reader 游标不变 |
| WriteFixed/WriteVarint/WriteBytes | 输出容量不足 | 输出字节与 Writer 游标不变 |
| WriteLengthPrefixedBytes | uint32 长度溢出或总容量不足 | 输出字节与 Writer 游标不变 |

这些保证不包含调用方在读写期间并发修改底层缓冲的情形；那属于调用方数据竞争。

## 7. 不在本批范围内

没有 zig-zag signed varint、浮点编码、UTF-8/string 语义、嵌套 message、自动分配的 owning reader/writer、零拷贝多段 iovec、压缩、校验和或版本化 envelope。需要这些能力时由上层明确需求后再单独设计。
