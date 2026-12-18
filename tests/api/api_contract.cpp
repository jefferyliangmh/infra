#include <infra/core/error.hpp>
#include <infra/io/file.hpp>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <type_traits>

static_assert(std::same_as<infra::Result<int>, std::expected<int, infra::Error>>);
static_assert(std::same_as<infra::Status, std::expected<void, infra::Error>>);
static_assert(std::same_as<decltype(infra::Fail(infra::Errc::invalid_argument)), std::unexpected<infra::Error>>);
static_assert(std::is_aggregate_v<infra::Error>);
static_assert(std::is_abstract_v<infra::io::IReadableFile>);
static_assert(std::is_abstract_v<infra::io::IWritableFile>);
static_assert(std::has_virtual_destructor_v<infra::io::IReadableFile>);
static_assert(std::has_virtual_destructor_v<infra::io::IWritableFile>);
static_assert(std::same_as<decltype(&infra::io::IReadableFile::Size), std::uint64_t (infra::io::IReadableFile::*)() const noexcept>);
static_assert(std::same_as<decltype(&infra::io::IWritableFile::Size), std::uint64_t (infra::io::IWritableFile::*)() const>);
