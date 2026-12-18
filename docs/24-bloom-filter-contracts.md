# Bloom Filter 组件契约

## 范围

`infra::filter::BloomFilter` 提供通用、内存态的 Bloom filter 构建和查询。它不定义持久化编码，不解析 LSM SST block，不实现学习型前缀集合，也不包含过滤器策略或遥测调优。

## 生命周期与线程安全

- `BloomFilterBuilder` 是单写者构建器；调用者不得并发修改同一个 builder。
- `Finish() &&` 消费 builder，产出不可变 `BloomFilter`。
- 完成后的 filter 只读，可由多个线程并发调用 `MightContain`。
- 空 filter 保守返回 true，绝不因缺少过滤器数据而误判 key 不存在。

## 参数与算法

- bits_per_key 被限制在 [1,30]；默认 10。
- 探测数按 `floor(bits_per_key * 0.69)` 计算，并限制在 [1,30]。
- 每个 key 使用 XXH64 和显式 seed；将 64 位结果拆为两个 32 位分量，以双哈希序列生成探测位置。
- 最终 bit 数至少 64，并按 64 位 word 对齐；大小运算在分配前检查溢出。
- `AddHash` 允许调用者复用已计算哈希；传入的哈希必须与 builder 的 seed/算法约定一致。

## API

- `Add(ByteView)`：添加单个 key。
- `AddHash(uint64_t)`：添加预计算的 64 位哈希。
- `AddBatch(span<const ByteView>)`：同步批量添加，不创建线程、不保留输入视图。
- `Finish() &&`：生成只读 filter。
- `MightContain(ByteView)`：false 表示确定不存在，true 表示可能存在。

## 明确不纳入的 LSM 机制

- Bloom 字节尾部存储 probe count 的 legacy SST 格式。
- LRNB 魔数、前缀集合和前缀包装格式。
- FastMod 的 2^31 位数上界及乘法倒数实现。
- LSM FilterPolicy、FilterTelemetry、自适应 bits_per_key 调优。
- SST 构建、块读取、预取宏及数据库读路径。

未来如需持久化能力，应另行定义带版本、字节序和校验规则的独立编码契约，不得隐式复用旧 SST 格式。

## 验收

- 空 filter 保守行为和插入项零假阴性。
- 单条、批量、预计算哈希结果一致。
- 确定性假阳性率上界测试。
- 多线程只读查询。
- GCC、Clang、MSVC、ASan/UBSan、TSan 和安装 consumer。
