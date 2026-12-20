// ============================================================================
// 文件: src/compression/registry.cpp
// 模块: 压缩组件：Codec 注册表与默认 none Codec
// 职责: 管理 Codec 插件生命周期，并统一执行压缩选择、解压输出上限和尺寸后置验证。
// 设计要点:
//   - 注册表使用 shared_mutex：查找为共享锁，注册为独占锁；找到 Codec 后复制 shared_ptr 再释放锁。
//   - Codec 算法执行不在注册表互斥锁内，避免慢压缩操作阻塞其他读者/注册者。
//   - 压缩结果若不小于原始输入，统一退回 none，防止小数据块因压缩头部开销而膨胀。
//   - 解压前将 expected_size 与 max_output_size 比较，解压后再次检查实现是否违反输出约束。
// 安全边界: Codec 插件可能来自外部实现；Registry 不能只信任插件声明，必须对实际输出进行后置验证。
// ============================================================================

#include "infra/compression/registry.hpp"

#include <mutex>
#include <new>
#include <exception>
#include <utility>

namespace infra::compression {
namespace {

// 内置 none Codec：不改变数据内容，只复制输入为拥有型 Bytes。
// 即使不压缩也统一走 CodecResult，便于调用方使用同一块格式/注册流程。
class NoneCodec final : public Codec {
public:
    [[nodiscard]] std::string_view Id() const noexcept override { return "none"; }

    [[nodiscard]] CodecResult Compress(std::span<const std::byte> input) const override {
        return Bytes(input.begin(), input.end());
    }

    [[nodiscard]] CodecResult Decompress(
        std::span<const std::byte> input,
        std::optional<std::size_t> expected_size,
        std::size_t max_output_size) const override {
        if (input.size() > max_output_size)
            return std::unexpected(Error{ErrorCode::output_limit_exceeded,
                                         "uncompressed payload exceeds output limit"});
        if (expected_size && input.size() != *expected_size)
            return std::unexpected(Error{ErrorCode::size_mismatch,
                                         "uncompressed payload size mismatch"});
        return Bytes(input.begin(), input.end());
    }
};

}  // namespace

// 注册表始终提供 none 算法，确保“原样存储”是一个可持久化且可解码的显式格式。
Registry::Registry() {
    codecs_.emplace("none", std::make_shared<NoneCodec>());
}

// 注册 Codec。先在锁外读取/复制稳定 ID 并验证参数，再在独占锁内做唯一性检查和插入。
// Codec 以 shared_ptr<const Codec> 保存，查找者可在注册表锁释放后继续持有插件对象。
std::expected<void, Error> Registry::Register(std::shared_ptr<const Codec> codec) {
    if (!codec)
        return std::unexpected(Error{ErrorCode::invalid_argument,
                                     "codec and non-empty codec id are required"});

    std::string id;
    try {
        id.assign(codec->Id());
    } catch (const std::bad_alloc&) {
        return std::unexpected(Error{
            ErrorCode::codec_failure, "codec registration ID allocation failed"});
    } catch (const std::exception& exception) {
        return std::unexpected(Error{
            ErrorCode::codec_failure, exception.what()});
    } catch (...) {
        return std::unexpected(Error{
            ErrorCode::codec_failure, "codec registration ID construction failed"});
    }
    if (id.empty())
        return std::unexpected(Error{ErrorCode::invalid_argument,
                                     "codec and non-empty codec id are required"});
    if (id == "none")
        return std::unexpected(Error{ErrorCode::invalid_argument,
                                     "codec id 'none' is reserved"});

    try {
        std::unique_lock lock(mutex_);
        if (codecs_.contains(id))
            return std::unexpected(Error{ErrorCode::duplicate_codec,
                                         "codec id is already registered"});
        // 复制 shared_ptr 而不是 move：即使 map 节点分配失败，函数参数仍持有插件对象，
        // 直到 unique_lock 在函数返回时释放后才可能执行用户自定义 Codec 析构函数。
        codecs_.emplace(std::move(id), codec);
        return {};
    } catch (const std::bad_alloc&) {
        return std::unexpected(Error{
            ErrorCode::codec_failure, "codec registration allocation failed"});
    } catch (const std::exception& exception) {
        return std::unexpected(Error{
            ErrorCode::codec_failure, exception.what()});
    } catch (...) {
        return std::unexpected(Error{
            ErrorCode::codec_failure, "codec registration failed unexpectedly"});
    }
}

bool Registry::Contains(std::string_view codec_id) const {
    return static_cast<bool>(FindCodec(codec_id));
}

// 只在共享锁内完成索引查找并复制 shared_ptr；返回后调用方拥有 Codec 生命周期，
// 算法执行不需要继续持有注册表锁，避免慢插件阻塞其他注册表访问。
std::shared_ptr<const Codec> Registry::FindCodec(std::string_view codec_id) const {
    std::shared_lock lock(mutex_);
    // Registry 通常只包含少量算法；遍历避免临时 key 分配，并保持成员 map 的标准类型/布局不变。
    for (const auto& [registered_id, codec] : codecs_) {
        if (std::string_view(registered_id) == codec_id) return codec;
    }
    return nullptr;
}

// 压缩时先取得 Codec 的共享所有权，再在锁外调用插件。
// 若压缩输出不小于原文，选择 none 原样保存：压缩头部/元数据开销不应使存储体积扩大。
std::expected<CompressedBlock, Error> Registry::Compress(
    std::string_view codec_id, std::span<const std::byte> input) const {
    try {
        auto codec = FindCodec(codec_id);
        if (!codec)
            return std::unexpected(Error{ErrorCode::codec_not_found,
                                         "requested codec is not registered"});
        if (codec_id == "none")
            return CompressedBlock{"none", Bytes(input.begin(), input.end())};

        // 插件实现属于扩展边界；即使其签名返回 CodecResult，也不能假设第三方代码不会抛异常。
        // 将标准/非标准异常统一转成稳定 codec_failure，避免异常穿透 Registry 的 expected 错误通道。
        auto encoded = [&]() -> CodecResult {
            try {
                return codec->Compress(input);
            } catch (const std::exception& exception) {
                return std::unexpected(Error{ErrorCode::codec_failure, exception.what()});
            } catch (...) {
                return std::unexpected(Error{
                    ErrorCode::codec_failure, "codec compression raised a non-standard exception"});
            }
        }();
        if (!encoded) return std::unexpected(encoded.error());
        if (encoded->size() >= input.size())
            return CompressedBlock{"none", Bytes(input.begin(), input.end())};
        return CompressedBlock{std::string(codec_id), std::move(*encoded)};
    } catch (const std::bad_alloc&) {
        return std::unexpected(Error{
            ErrorCode::codec_failure, "compression result allocation failed"});
    } catch (const std::exception& exception) {
        return std::unexpected(Error{ErrorCode::codec_failure, exception.what()});
    } catch (...) {
        return std::unexpected(Error{
            ErrorCode::codec_failure, "compression failed unexpectedly"});
    }
}

// 解压防护分为三层：先验证 expected_size 不超过上限；把上限传给 Codec；
// 最后再检查实际返回 Bytes 的大小和 expected_size。后置检查用于防止插件实现违反接口契约。
std::expected<Bytes, Error> Registry::Decompress(
    std::string_view codec_id, std::span<const std::byte> input,
    std::optional<std::size_t> expected_size,
    std::size_t max_output_size) const {
    try {
        if (expected_size && *expected_size > max_output_size)
            return std::unexpected(Error{ErrorCode::output_limit_exceeded,
                                         "expected size exceeds configured output limit"});
        auto codec = FindCodec(codec_id);
        if (!codec)
            return std::unexpected(Error{ErrorCode::codec_not_found,
                                         "payload codec is not registered"});
        // 与压缩路径一样，隔离 Codec 插件异常；错误码保持在压缩模块自己的稳定枚举中。
        auto decoded = [&]() -> CodecResult {
            try {
                return codec->Decompress(input, expected_size, max_output_size);
            } catch (const std::exception& exception) {
                return std::unexpected(Error{ErrorCode::codec_failure, exception.what()});
            } catch (...) {
                return std::unexpected(Error{
                    ErrorCode::codec_failure, "codec decompression raised a non-standard exception"});
            }
        }();
        if (!decoded) return std::unexpected(decoded.error());
        if (decoded->size() > max_output_size)
            return std::unexpected(Error{ErrorCode::output_limit_exceeded,
                                         "codec output exceeds configured output limit"});
        if (expected_size && decoded->size() != *expected_size)
            return std::unexpected(Error{ErrorCode::size_mismatch,
                                         "decoded payload size mismatch"});
        return decoded;
    } catch (const std::bad_alloc&) {
        return std::unexpected(Error{
            ErrorCode::codec_failure, "decompression result allocation failed"});
    } catch (const std::exception& exception) {
        return std::unexpected(Error{ErrorCode::codec_failure, exception.what()});
    } catch (...) {
        return std::unexpected(Error{
            ErrorCode::codec_failure, "decompression failed unexpectedly"});
    }
}

}  // namespace infra::compression
