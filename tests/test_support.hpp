#pragma once

#include <stdexcept>
#include <string>
#include <string_view>

namespace infra::test {
inline void Check(bool condition, std::string_view expression) {
    if (!condition) {
        throw std::runtime_error(std::string("check failed: ") + std::string(expression));
    }
}
} // namespace infra::test

#define INFRA_CHECK(expression) \
    ::infra::test::Check(static_cast<bool>(expression), #expression)
