#pragma once

// ============================================================================
// 文件: include/infra/compression/registry.hpp
// 模块: 压缩组件：Codec 接口与注册表
// 职责: 通过稳定的 Codec 抽象隔离具体压缩算法，并提供并发安全的注册、查询、压缩和解压入口。
// 设计要点:
//   - 调用方通过 codec_id 选择算法，通用层不依赖具体压缩库。
//   - Registry 持有 shared_ptr<const Codec>，查找后复制共享所有权，算法调用期间不受并发注册表变更影响。
//   - 解压必须同时遵守调用方最大输出尺寸和 Codec 声明的预期尺寸，防止不受控内存增长。
// 线程安全与生命周期: 注册表读操作允许并发；注册修改互斥。Codec 的 const 方法可能被并发调用，具体实现必须自行保证线程安全。
// ============================================================================


#include "infra/core/error.hpp"

#include <cstddef>
#include <expected>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace infra::compression {

// 压缩操作的稳定错误分类；调用方应按枚举分支，不应解析诊断字符串。
enum class ErrorCode {
    invalid_argument,
    duplicate_codec,
    codec_not_found,
    codec_failure,
    output_limit_exceeded,
    size_mismatch,
};

struct Error {
    ErrorCode code;
    std::string message;

    // 投影到库级 Errc，便于和 I/O / 限速等 Result 使用同一套失败通道。
    // 压缩模块仍保留更细的 ErrorCode，不把尺寸不匹配和输出上限折叠成同一个字符串。
    [[nodiscard]] infra::Error AsInfraError() const {
        infra::Errc mapped = infra::Errc::internal_error;
        switch (code) {
            case ErrorCode::invalid_argument:
                mapped = infra::Errc::invalid_argument;
                break;
            case ErrorCode::duplicate_codec:
                mapped = infra::Errc::already_exists;
                break;
            case ErrorCode::codec_not_found:
                mapped = infra::Errc::not_found;
                break;
            case ErrorCode::codec_failure:
                mapped = infra::Errc::internal_error;
                break;
            case ErrorCode::output_limit_exceeded:
                mapped = infra::Errc::resource_exhausted;
                break;
            case ErrorCode::size_mismatch:
                mapped = infra::Errc::invalid_argument;
                break;
        }
        return infra::Error{mapped, message, {}};
    }
};

using Bytes = std::vector<std::byte>;
using CodecResult = std::expected<Bytes, Error>;

// 算法插件接口。ID 在注册表内唯一且注册后保持稳定；Compress/Decompress 可能被多个线程
// 并发调用，因此实现应提供 const 线程安全语义，且不得依赖调用方传入缓冲区的长期存活。
// 插件应通过 CodecResult 返回算法错误；若实现意外抛出标准或非标准异常，Registry 会捕获并转换为 codec_failure。
class Codec {
public:
    virtual ~Codec() = default;
    [[nodiscard]] virtual std::string_view Id() const noexcept = 0;
    // 将 input 压缩为独立拥有的字节序列；成功结果不得引用 input 的存储。
    [[nodiscard]] virtual CodecResult Compress(std::span<const std::byte> input) const = 0;
    // Codec 实现不得产生超过 max_output_size 的解压输出；Registry 还会在返回后检查实际输出长度。
    // 解压时同时提供可选的原始尺寸声明与硬性 max_output_size；实现不得越过输出上限。
    // expected_size 用于验证格式/调用方元数据，不等同于允许无限制预分配。
    [[nodiscard]] virtual CodecResult Decompress(
        std::span<const std::byte> input,
        std::optional<std::size_t> expected_size,
        std::size_t max_output_size) const = 0;
};

// 压缩结果与 Codec 标识绑定。持久化时应同时保存 codec_id，否则无法可靠选择解码器。
struct CompressedBlock {
    std::string codec_id;
    Bytes bytes;
    [[nodiscard]] bool compressed() const noexcept { return codec_id != "none"; }
};

// 并发安全的 Codec 注册表与策略层。它不定义持久化文件格式、数值 codec ID、数据 framing 或校验和，
// 也不强制内置具体压缩算法；这些格式决策由上层存储/协议模块负责。
// 注册表只管理 Codec 的共享所有权，不管理插件动态库卸载；外部 shared_ptr 仍持有 Codec 对象时，
// 插件代码所在动态库必须继续保持加载状态。
// 并发安全的 Codec 注册表。注册表只管理 Codec 的共享所有权，不管理插件的动态库卸载。
// 在注册表销毁前，外部仍持有的 Codec shared_ptr 可以继续使用对应对象。
class Registry final {
public:
    Registry();

    // 注册唯一 ID；空插件、空 ID、保留 ID 或重复 ID 会返回明确错误，不覆盖既有实现。
    [[nodiscard]] std::expected<void, Error> Register(std::shared_ptr<const Codec> codec);
    // 判断指定算法 ID 是否已注册；查询期间允许与其他查询并发。
    [[nodiscard]] bool Contains(std::string_view codec_id) const;

    // 若压缩结果没有比原始数据更小，则返回原始字节并标记 codec_id 为 "none"。
    // Codec 本身报错时直接传播错误，不静默回退，以免掩盖插件故障或数据格式问题。
    // 按 ID 压缩；压缩结果只有在确实比原文更小时才应采用压缩表示，避免小块膨胀。
    [[nodiscard]] std::expected<CompressedBlock, Error> Compress(
        std::string_view codec_id, std::span<const std::byte> input) const;

    // 按 CompressedBlock 的 codec_id 找到算法并解压；max_output_size 是必须遵守的内存上限。
    [[nodiscard]] std::expected<Bytes, Error> Decompress(
        std::string_view codec_id, std::span<const std::byte> input,
        std::optional<std::size_t> expected_size,
        std::size_t max_output_size) const;

private:
    // Codec 插件数量通常较少；线性比较避免为 string_view 查询构造临时 string，
    // 同时保留标准 unordered_map 成员类型，避免改变 Registry 对象布局。
    [[nodiscard]] std::shared_ptr<const Codec> FindCodec(std::string_view codec_id) const;

    mutable std::shared_mutex mutex_;
    std::unordered_map<std::string, std::shared_ptr<const Codec>> codecs_;
};

}  // namespace infra::compression
