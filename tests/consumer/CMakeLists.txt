cmake_minimum_required(VERSION 3.25)
project(infra_consumer_smoke LANGUAGES CXX)
find_package(infra 0.1 CONFIG REQUIRED)

add_executable(infra_consumer main.cpp)
target_link_libraries(infra_consumer PRIVATE infra::infra)
target_compile_features(infra_consumer PRIVATE cxx_std_23)
set_target_properties(infra_consumer PROPERTIES
    CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)

set(_infra_component_headers
    "core|infra/core/error.hpp"
    "memory|infra/memory/arena.hpp"
    "concurrency|infra/concurrency/thread_pool.hpp"
    "io|infra/io/native_file_system.hpp"
    "observability|infra/observability/tracing.hpp"
    "execution|infra/execution/rate_limiter.hpp"
    "codec|infra/codec/crc32c.hpp"
    "hash|infra/hash/xxh64.hpp"
    "filter|infra/filter/bloom_filter.hpp"
    "cache|infra/cache/sharded_lru_cache.hpp"
    "containers|infra/containers/skip_list.hpp"
    "compression|infra/compression/registry.hpp"
    "encoding|infra/encoding/byte_codec.hpp"
)

set(_infra_exported_components)
foreach(_entry IN LISTS _infra_component_headers)
    string(REPLACE "|" ";" _parts "${_entry}")
    list(GET _parts 0 _component)
    list(GET _parts 1 _header)
    list(APPEND _infra_exported_components "${_component}")

    set(_source "${CMAKE_CURRENT_BINARY_DIR}/component_${_component}.cpp")
    file(WRITE "${_source}" "#include <${_header}>\nint main() { return 0; }\n")
    set(_target "infra_consumer_${_component}")
    add_executable(${_target} "${_source}")
    target_link_libraries(${_target} PRIVATE infra::${_component})
    target_compile_features(${_target} PRIVATE cxx_std_23)
    set_target_properties(${_target} PROPERTIES
        CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
endforeach()

add_executable(infra_consumer_service_integration ../../examples/service_integration.cpp)
target_link_libraries(infra_consumer_service_integration PRIVATE infra::infra)
target_compile_features(infra_consumer_service_integration PRIVATE cxx_std_23)
set_target_properties(infra_consumer_service_integration PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)

enable_testing()
add_test(NAME infra_consumer_smoke COMMAND infra_consumer)
add_test(NAME infra_consumer_service_integration COMMAND infra_consumer_service_integration)
foreach(_component IN LISTS _infra_exported_components)
    add_test(NAME infra_consumer_${_component}
        COMMAND infra_consumer_${_component})
endforeach()
add_test(NAME infra_consumer_rejects_incompatible_major
    COMMAND "${CMAKE_COMMAND}"
        "-DINFRA_CMAKE_COMMAND=${CMAKE_COMMAND}"
        "-DINFRA_SOURCE_DIR=${CMAKE_CURRENT_LIST_DIR}/../package-version/incompatible"
        "-DINFRA_BINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}/incompatible-major"
        "-DINFRA_PREFIX_PATH=${CMAKE_PREFIX_PATH}"
        -P "${CMAKE_CURRENT_LIST_DIR}/../package-version/check.cmake")
