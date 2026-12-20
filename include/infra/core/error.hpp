#pragma once

// ============================================================================
// 文件: include/infra/core/error.hpp
// 模块: 基础组件：统一错误与 Result 类型
// 职责: 定义跨模块统一的错误分类、系统错误载体以及基于 std::expected 的值/状态返回约定。
// 设计要点:
//   - Errc 表示稳定的机器可判断类别；message 只供诊断，不应用于程序分支。
//   - system_error 保留平台错误类别和值，便于日志和上层策略使用。
//   - Result<T>/Status 统一成功与失败通道，避免跨平台公共接口抛出平台异常。
// 线程安全与生命周期: Error 持有自有字符串和 error_code，可安全按值传递；错误码枚举扩展属于公共 API 变更。
// ============================================================================

#include <expected>
#include <string>
#include <system_error>
#include <utility>

namespace infra {

// 跨模块稳定错误类别。新增/重排枚举值会影响公共 API；调用方应按名称分支而不是解析 message。
enum class Errc {
    invalid_argument,
    invalid_alignment,
    out_of_memory,
    resource_exhausted,
    queue_full,
    closed,
    cancelled,
    would_deadlock,
    construction_failed,
    not_found,
    already_exists,
    permission_denied,
    busy,
    not_supported,
    out_of_range,
    io_error,
    internal_error
};

// 单个失败结果：code 用于机器判断，message 用于人类诊断，system_error 保留 OS 错误域和值。
// 不要把 message 当成协议或错误分支依据；平台适配层应尽可能填充 system_error。
struct Error final {
    Errc code{Errc::internal_error};
    std::string message;
    std::error_code system_error{};

    [[nodiscard]] std::string ToString() const {
        std::string result = message;
        if (system_error) {
            if (!result.empty()) result += ": ";
            result += system_error.message();
        }
        if (result.empty()) result = "infra error";
        return result;
    }
};

// 通用值返回：成功保存 T，失败保存 Error；没有值的操作使用 Status，语义与 Result<void> 相同。
template <class T>
using Result = std::expected<T, Error>;
using Status = Result<void>;

// 统一构造失败分支，避免各模块在错误对象的字段顺序、系统错误域处理上出现差异。
[[nodiscard]] inline std::unexpected<Error> Fail(
    Errc code, std::string message = {}, std::error_code system_error = {}) {
    return std::unexpected<Error>(Error{code, std::move(message), system_error});
}

} // namespace infra
