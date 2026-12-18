#pragma once
#include <expected>
#include <string>
#include <system_error>
#include <utility>

namespace infra {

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

template <class T>
using Result = std::expected<T, Error>;
using Status = Result<void>;

[[nodiscard]] inline std::unexpected<Error> Fail(
    Errc code, std::string message = {}, std::error_code system_error = {}) {
    return std::unexpected<Error>(Error{code, std::move(message), system_error});
}

} // namespace infra
