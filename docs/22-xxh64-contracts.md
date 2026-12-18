# XXH64 组件契约

## 1. 算法与返回值

`infra::codec::XXH64` 实现标准 XXH64（非加密型 64 位哈希），输出为数值意义上的 `uint64_t` digest。

- 算法常量使用 XXH64 定义的五个 64 位素数。
- 输入 word 按 little-endian 解码，与宿主 CPU 字节序无关。
- seed 是算法参数；同一输入和同一 seed 在所有支持平台上返回相同 digest。
- seed 默认值为 0，以保持常见 XXH64 用法。
- 空输入是合法输入；seed=0 时结果为 `0xEF46DB3751D8E999`。

输出是整数，不隐式序列化为主机字节序。需要持久化时，调用方必须自行选择固定字节序格式，例如 little-endian，并为外层记录定义版本。

## 2. 输入与生命周期

- 输入类型为 `infra::ByteView`（借用的 `std::span<const std::byte>`）。
- 计算是同步且只读的；算法不会保存 ByteView，也不会访问调用返回后的输入存储。
- 空 ByteView 不要求非空 data 指针；实现不会对空 span 的 data 做指针算术或解引用。
- 支持任意地址对齐；读取由显式 little-endian byte assembly 完成。
- 长度来自 span.size()；没有单独的指针/长度参数组合。

## 3. API 与线程安全

`XXH64::Compute(ByteView input, uint64_t seed=0)` 是无状态纯函数：

- 所有调用之间没有共享可变状态。
- 可由多个线程并发计算相同或不同输入。
- 不分配内存，不抛异常。
- 算术在 unsigned 64-bit 中按模 (2^{64}) 回绕，这是算法定义的一部分。
- 结果不是密码学认证码；不能用于密码校验、消息认证或防恶意碰撞。

## 4. 与 LSM Bloom 专用优化的边界

来源 LSM 中的 `XXH64_Scalar` 是完整 XXH64；`XXH64_Scalar_NoFinalMix` 只是 Bloom AVX2 批量收尾路径的中间状态，不能作为外部哈希结果。本组件只提取完整、独立的标量 XXH64，不导出 NoFinalMix，也不导出依赖 Bloom 的 `HashBatch(keys, lengths, count, output)`。

后续如需 SIMD 批量 API，必须作为独立层设计，保证任意输入长度、seed、对齐和尾批结果与本组件逐位一致；不改变此组件的 digest 语义。

## 5. 验收

- 使用上游 xxHash 的确定性 sanity 缓冲生成规则和公开 XXH64 test vectors。
- 覆盖 seed=0 与非零 seed。
- 覆盖 0/1/2/3/4/7/8/15/16/31/32/33/63/64/255/4096 等长度边界。
- 覆盖非对齐 ByteView、seed 差异、并发调用与 4 KiB 长输入。
- 独立安装 consumer 真正链接 `infra::codec` 并运行已知向量。
