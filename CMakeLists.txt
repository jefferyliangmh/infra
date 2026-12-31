cmake_minimum_required(VERSION 3.25)
project(infra VERSION 0.1.0 LANGUAGES CXX)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
find_package(Threads REQUIRED)
message(STATUS "infra external dependencies: C++23 standard library, CMake Threads; no fetched or vendored runtime dependencies")

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(INFRA_BUILD_TESTS "Build infra tests" ON)
option(INFRA_BUILD_EXAMPLES "Build infra examples" ON)
option(INFRA_BUILD_BENCHMARKS "Build infra microbenchmarks and workload benchmarks" OFF)
option(INFRA_ENABLE_CLANG_TIDY "Run curated clang-tidy checks during compilation" OFF)
option(INFRA_ENABLE_STRICT_WARNINGS "Enable the compiler strict warning set" OFF)
if(INFRA_ENABLE_CLANG_TIDY)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "INFRA_ENABLE_CLANG_TIDY requires a Clang compiler")
    endif()
    find_program(INFRA_CLANG_TIDY_EXECUTABLE NAMES clang-tidy REQUIRED)
    set(CMAKE_CXX_CLANG_TIDY
        "${INFRA_CLANG_TIDY_EXECUTABLE};--config-file=${CMAKE_CURRENT_SOURCE_DIR}/.clang-tidy")
endif()
if(INFRA_ENABLE_STRICT_WARNINGS)
    if(MSVC)
        add_compile_options(/W4 /permissive-)
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        add_compile_options(-Wall -Wextra -Wpedantic)
    endif()
endif()
option(INFRA_ENABLE_ASAN_UBSAN "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(INFRA_ENABLE_TSAN "Enable ThreadSanitizer" OFF)
if(INFRA_ENABLE_ASAN_UBSAN AND INFRA_ENABLE_TSAN)
    message(FATAL_ERROR "ASan/UBSan and TSan require separate clean build directories")
endif()
if((INFRA_ENABLE_ASAN_UBSAN OR INFRA_ENABLE_TSAN)
   AND NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    message(FATAL_ERROR "Sanitizer configurations currently support GCC and Clang")
endif()

if(INFRA_ENABLE_ASAN_UBSAN)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
elseif(INFRA_ENABLE_TSAN)
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
    add_link_options(-fsanitize=thread)
endif()

add_library(infra_core INTERFACE)
add_library(infra::core ALIAS infra_core)
set_target_properties(infra_core PROPERTIES EXPORT_NAME core)
target_include_directories(infra_core INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_compile_features(infra_core INTERFACE cxx_std_23)

add_library(infra_memory INTERFACE)
add_library(infra::memory ALIAS infra_memory)
set_target_properties(infra_memory PROPERTIES EXPORT_NAME memory)
target_link_libraries(infra_memory INTERFACE infra::core)
target_compile_features(infra_memory INTERFACE cxx_std_23)

add_library(infra_concurrency INTERFACE)
add_library(infra::concurrency ALIAS infra_concurrency)
set_target_properties(infra_concurrency PROPERTIES EXPORT_NAME concurrency)
target_link_libraries(infra_concurrency INTERFACE infra::core Threads::Threads)
target_compile_features(infra_concurrency INTERFACE cxx_std_23)

if(WIN32)
    set(INFRA_NATIVE_IO_SOURCE src/platform/windows/native_file_system.cpp)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(INFRA_NATIVE_IO_SOURCE src/platform/posix/native_file_system.cpp)
else()
    message(FATAL_ERROR "infra currently supports only Linux and Windows")
endif()

if(WIN32)
    set(INFRA_NATIVE_ASYNC_IO_SOURCE src/platform/windows/iocp_async_io.cpp)
    set(INFRA_NATIVE_ASYNC_USES_LIBURING OFF)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(LIBURING REQUIRED IMPORTED_TARGET liburing>=2.5)
    set(INFRA_NATIVE_ASYNC_IO_SOURCE src/platform/linux/io_uring_async_io.cpp)
    set(INFRA_NATIVE_ASYNC_USES_LIBURING ON)
else()
    message(FATAL_ERROR "infra currently supports only Linux and Windows")
endif()

add_library(infra_io STATIC ${INFRA_NATIVE_IO_SOURCE})
if(INFRA_BUILD_TESTS)
    target_compile_definitions(infra_io PRIVATE INFRA_ENABLE_TEST_HOOKS)
endif()
add_library(infra::io ALIAS infra_io)
set_target_properties(infra_io PROPERTIES EXPORT_NAME io)
target_include_directories(infra_io PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_include_directories(infra_io PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/platform)
target_link_libraries(infra_io PUBLIC infra::core Threads::Threads)
target_compile_features(infra_io PUBLIC cxx_std_23)
set_target_properties(infra_io PROPERTIES
    CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)

add_library(infra_async_io INTERFACE)
add_library(infra::async_io ALIAS infra_async_io)
set_target_properties(infra_async_io PROPERTIES EXPORT_NAME async_io)
target_link_libraries(infra_async_io INTERFACE infra::io infra::concurrency)
target_compile_features(infra_async_io INTERFACE cxx_std_23)

add_library(infra_native_async_io STATIC
    src/platform/native_async_io.cpp
    ${INFRA_NATIVE_ASYNC_IO_SOURCE})
if(INFRA_BUILD_TESTS)
    target_compile_definitions(infra_native_async_io PRIVATE INFRA_ENABLE_TEST_HOOKS)
endif()
add_library(infra::native_async_io ALIAS infra_native_async_io)
set_target_properties(infra_native_async_io PROPERTIES EXPORT_NAME native_async_io)
target_include_directories(infra_native_async_io PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_include_directories(infra_native_async_io PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/platform)
target_link_libraries(infra_native_async_io PUBLIC infra::core Threads::Threads)
if(INFRA_NATIVE_ASYNC_USES_LIBURING)
    target_link_libraries(infra_native_async_io PUBLIC PkgConfig::LIBURING)
endif()
target_compile_features(infra_native_async_io PUBLIC cxx_std_23)
set_target_properties(infra_native_async_io PROPERTIES
    CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)

if(WIN32)
    set(INFRA_NET_SOURCE
        src/platform/net/tcp_engine.cpp
        src/platform/net/peer_socket_windows.cpp
        src/platform/net/network_runtime_windows.cpp
        src/platform/net/process_probe_windows.cpp
        src/platform/net/udp_engine.cpp
        src/platform/net/udp_socket.cpp
        src/platform/net/datagram_socket_windows.cpp)
else()
    set(INFRA_NET_SOURCE
        src/platform/net/tcp_engine.cpp
        src/platform/net/peer_socket_posix.cpp
        src/platform/net/network_runtime_posix.cpp
        src/platform/net/process_probe_posix.cpp
        src/platform/net/udp_engine.cpp
        src/platform/net/udp_socket.cpp
        src/platform/net/datagram_socket_posix.cpp)
endif()
add_library(infra_net STATIC ${INFRA_NET_SOURCE})
if(INFRA_BUILD_TESTS)
    target_compile_definitions(infra_net PRIVATE INFRA_ENABLE_TEST_HOOKS)
endif()
add_library(infra::net ALIAS infra_net)
set_target_properties(infra_net PROPERTIES EXPORT_NAME net)
target_include_directories(infra_net PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(infra_net PUBLIC infra::core Threads::Threads
    PRIVATE infra::time infra::observability)
if(WIN32)
    target_link_libraries(infra_net PUBLIC ws2_32 mswsock)
endif()
target_compile_features(infra_net PUBLIC cxx_std_23)
set_target_properties(infra_net PROPERTIES
    CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)

add_library(infra_observability STATIC src/observability/logger.cpp)
if(INFRA_BUILD_TESTS)
    target_compile_definitions(infra_observability PRIVATE INFRA_ENABLE_TEST_HOOKS)
endif()
add_library(infra::observability ALIAS infra_observability)
set_target_properties(infra_observability PROPERTIES EXPORT_NAME observability)
target_include_directories(infra_observability PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(infra_observability PUBLIC infra::core Threads::Threads)
target_compile_features(infra_observability PUBLIC cxx_std_23)
set_target_properties(infra_observability PROPERTIES
    CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)

add_library(infra_execution INTERFACE)
add_library(infra::execution ALIAS infra_execution)
set_target_properties(infra_execution PROPERTIES EXPORT_NAME execution)
target_link_libraries(infra_execution INTERFACE infra::core Threads::Threads)
target_compile_features(infra_execution INTERFACE cxx_std_23)

add_library(infra_codec STATIC src/codec/crc32c.cpp)
add_library(infra::codec ALIAS infra_codec)
set_target_properties(infra_codec PROPERTIES EXPORT_NAME codec)
target_include_directories(infra_codec PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(infra_codec PUBLIC infra::core)
target_compile_features(infra_codec PUBLIC cxx_std_23)
set_target_properties(infra_codec PROPERTIES
    CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)

add_library(infra_hash STATIC src/hash/xxh64.cpp)
add_library(infra::hash ALIAS infra_hash)
set_target_properties(infra_hash PROPERTIES EXPORT_NAME hash)
target_include_directories(infra_hash PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(infra_hash PUBLIC infra::core)
target_compile_features(infra_hash PUBLIC cxx_std_23)
set_target_properties(infra_hash PROPERTIES
    CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)

add_library(infra_filter STATIC src/filter/bloom_filter.cpp)
add_library(infra::filter ALIAS infra_filter)
set_target_properties(infra_filter PROPERTIES EXPORT_NAME filter)
target_include_directories(infra_filter PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(infra_filter PUBLIC infra::core PRIVATE infra::hash)
target_compile_features(infra_filter PUBLIC cxx_std_23)
set_target_properties(infra_filter PROPERTIES
    CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)

add_library(infra_cache INTERFACE)
add_library(infra::cache ALIAS infra_cache)
set_target_properties(infra_cache PROPERTIES EXPORT_NAME cache)
target_include_directories(infra_cache INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(infra_cache INTERFACE Threads::Threads)
target_compile_features(infra_cache INTERFACE cxx_std_23)

add_library(infra_containers INTERFACE)
add_library(infra::containers ALIAS infra_containers)
set_target_properties(infra_containers PROPERTIES EXPORT_NAME containers)
target_include_directories(infra_containers INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
# SkipList 依赖 Epoch/QSBR 延迟回收（infra::concurrency）。
target_link_libraries(infra_containers INTERFACE infra::concurrency)
target_compile_features(infra_containers INTERFACE cxx_std_23)

add_library(infra_encoding INTERFACE)
add_library(infra::encoding ALIAS infra_encoding)
set_target_properties(infra_encoding PROPERTIES EXPORT_NAME encoding)
target_include_directories(infra_encoding INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(infra_encoding INTERFACE infra::core)
target_compile_features(infra_encoding INTERFACE cxx_std_23)

add_library(infra_compression STATIC src/compression/registry.cpp)
add_library(infra::compression ALIAS infra_compression)
set_target_properties(infra_compression PROPERTIES EXPORT_NAME compression)
target_include_directories(infra_compression PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(infra_compression PUBLIC Threads::Threads)
target_compile_features(infra_compression PUBLIC cxx_std_23)
set_target_properties(infra_compression PROPERTIES
    CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)

add_library(infra_time INTERFACE)
add_library(infra::time ALIAS infra_time)
set_target_properties(infra_time PROPERTIES EXPORT_NAME time)
target_include_directories(infra_time INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(infra_time INTERFACE infra::core infra::observability)
target_compile_features(infra_time INTERFACE cxx_std_23)

add_library(infra_timer_service INTERFACE)
add_library(infra::timer_service ALIAS infra_timer_service)
set_target_properties(infra_timer_service PROPERTIES EXPORT_NAME timer_service)
target_include_directories(infra_timer_service INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(infra_timer_service INTERFACE infra::time infra::concurrency infra::observability)
target_compile_features(infra_timer_service INTERFACE cxx_std_23)

add_library(infra_all INTERFACE)
add_library(infra::infra ALIAS infra_all)
set_target_properties(infra_all PROPERTIES EXPORT_NAME infra)
target_link_libraries(infra_all INTERFACE
    infra::core infra::memory infra::concurrency infra::io infra::async_io infra::native_async_io infra::net infra::observability infra::execution infra::codec infra::hash infra::filter infra::cache infra::containers infra::compression infra::encoding infra::time infra::timer_service)
target_compile_features(infra_all INTERFACE cxx_std_23)

if(INFRA_BUILD_TESTS)
    enable_testing()

    function(infra_add_component_test target component_target source)
        add_executable(${target} ${source})
        target_link_libraries(${target} PRIVATE ${component_target})
        target_compile_features(${target} PRIVATE cxx_std_23)
        set_target_properties(${target} PROPERTIES
            CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
        add_test(NAME ${target} COMMAND ${target})
    endfunction()

    infra_add_component_test(infra_core_tests infra::core tests/test_core.cpp)
    infra_add_component_test(infra_memory_tests infra::memory tests/test_arena.cpp)
    infra_add_component_test(infra_concurrency_tests infra::concurrency tests/test_thread_pool.cpp)
    infra_add_component_test(infra_mpsc_tests infra::concurrency tests/test_mpsc.cpp)
    infra_add_component_test(infra_snapshot_tests infra::concurrency tests/test_snapshot_store.cpp)
    infra_add_component_test(infra_epoch_domain_tests infra::concurrency tests/test_epoch_domain.cpp)
    infra_add_component_test(infra_callback_pool_tests infra::concurrency tests/test_callback_pool.cpp)
    infra_add_component_test(infra_io_tests infra::io tests/test_io.cpp)
    target_include_directories(infra_io_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/platform)
    target_compile_definitions(infra_io_tests PRIVATE INFRA_ENABLE_TEST_HOOKS)
    infra_add_component_test(infra_crash_recovery_tests infra::io tests/test_crash_recovery.cpp)
    infra_add_component_test(infra_async_io_tests infra::async_io tests/test_async_io.cpp)
    infra_add_component_test(infra_native_async_io_tests infra::native_async_io tests/test_native_async_io.cpp)
    target_include_directories(infra_native_async_io_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/platform)
    target_compile_definitions(infra_native_async_io_tests PRIVATE INFRA_ENABLE_TEST_HOOKS)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        set_tests_properties(infra_native_async_io_tests PROPERTIES SKIP_RETURN_CODE 77)
    endif()
    infra_add_component_test(infra_net_tests infra::net tests/test_tcp_engine.cpp)
    if(WIN32)
        target_sources(infra_net_tests PRIVATE tests/child_abort_windows.cpp)
    else()
        target_sources(infra_net_tests PRIVATE tests/child_abort_posix.cpp)
    endif()
    target_compile_definitions(infra_net_tests PRIVATE INFRA_ENABLE_TEST_HOOKS)
    infra_add_component_test(infra_udp_tests infra::net tests/test_udp_engine.cpp)
    if(WIN32)
        target_sources(infra_udp_tests PRIVATE tests/child_abort_windows.cpp)
    else()
        target_sources(infra_udp_tests PRIVATE tests/child_abort_posix.cpp)
    endif()
    target_compile_definitions(infra_udp_tests PRIVATE INFRA_ENABLE_TEST_HOOKS)
    target_include_directories(infra_udp_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/net)
    infra_add_component_test(infra_observability_tests infra::observability tests/test_observability.cpp)
    target_include_directories(infra_observability_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/platform)
    target_compile_definitions(infra_observability_tests PRIVATE INFRA_ENABLE_TEST_HOOKS)
    infra_add_component_test(infra_trace_context_tests infra::observability tests/test_trace_context.cpp)
    infra_add_component_test(infra_tracing_tests infra::observability tests/test_tracing.cpp)
    infra_add_component_test(infra_execution_tests infra::execution tests/test_rate_limiter.cpp)
    infra_add_component_test(infra_codec_tests infra::codec tests/test_crc32c.cpp)
    infra_add_component_test(infra_hash_tests infra::hash tests/test_xxh64.cpp)
    infra_add_component_test(infra_filter_tests infra::filter tests/test_bloom_filter.cpp)
    infra_add_component_test(infra_cache_tests infra::cache tests/test_sharded_lru_cache.cpp)
    infra_add_component_test(infra_containers_tests infra::containers tests/test_skip_list.cpp)
    infra_add_component_test(infra_tsan_stress infra::containers tests/tsan_stress.cpp)
    infra_add_component_test(infra_compression_tests infra::compression tests/test_compression_registry.cpp)
    infra_add_component_test(infra_encoding_tests infra::encoding tests/test_byte_codec.cpp)
    infra_add_component_test(infra_timing_wheel_tests infra::time tests/test_timing_wheel.cpp)
    infra_add_component_test(infra_timer_service_tests infra::timer_service tests/test_timer_service.cpp)
    infra_add_component_test(infra_timer_fault_tests infra::timer_service tests/test_timer_faults.cpp)
    infra_add_component_test(infra_integration_tests infra::infra tests/test_integration.cpp)
    infra_add_component_test(infra_production_workload_tests infra::infra tests/test_production_workload.cpp)

    add_subdirectory(tests/api)
endif()

if(INFRA_BUILD_EXAMPLES)
    add_executable(infra_basic examples/basic_usage.cpp)
    target_link_libraries(infra_basic PRIVATE infra::infra)
    target_compile_features(infra_basic PRIVATE cxx_std_23)
    set_target_properties(infra_basic PROPERTIES
        CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
    if(INFRA_BUILD_TESTS)
        add_test(NAME infra_basic_smoke COMMAND infra_basic)
    endif()
endif()

install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(TARGETS infra_core infra_memory infra_concurrency infra_io infra_async_io infra_native_async_io infra_net infra_observability infra_execution infra_codec infra_hash infra_filter infra_cache infra_containers infra_compression infra_encoding infra_time infra_timer_service infra_all
    EXPORT infraTargets)
install(EXPORT infraTargets FILE infraTargets.cmake NAMESPACE infra::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/infra)
configure_package_config_file(cmake/infraConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/infraConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/infra)
write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/infraConfigVersion.cmake
    VERSION ${PROJECT_VERSION} COMPATIBILITY SameMajorVersion)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/infraConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/infraConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/infra)

if(INFRA_BUILD_BENCHMARKS)
    add_executable(infra_benchmarks benchmarks/infra_benchmarks.cpp)
    target_link_libraries(infra_benchmarks PRIVATE infra::infra)
    target_compile_features(infra_benchmarks PRIVATE cxx_std_23)
    set_target_properties(infra_benchmarks PROPERTIES
        CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)

    add_executable(infra_workload_benchmarks benchmarks/infra_workload_benchmarks.cpp)
    target_link_libraries(infra_workload_benchmarks PRIVATE infra::infra)
    target_compile_features(infra_workload_benchmarks PRIVATE cxx_std_23)
    set_target_properties(infra_workload_benchmarks PROPERTIES
        CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)

    add_executable(infra_business_workload_benchmarks benchmarks/infra_business_workload_benchmarks.cpp)
    target_link_libraries(infra_business_workload_benchmarks PRIVATE infra::infra)
    target_compile_features(infra_business_workload_benchmarks PRIVATE cxx_std_23)
    set_target_properties(infra_business_workload_benchmarks PROPERTIES
        CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)

    add_executable(infra_concurrency_benchmarks benchmarks/infra_concurrency_benchmarks.cpp)
    target_link_libraries(infra_concurrency_benchmarks PRIVATE infra::infra)
    target_compile_features(infra_concurrency_benchmarks PRIVATE cxx_std_23)
    set_target_properties(infra_concurrency_benchmarks PROPERTIES
        CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)

    add_executable(infra_core_contention_benchmarks
        benchmarks/infra_core_contention_benchmarks.cpp)
    target_link_libraries(infra_core_contention_benchmarks PRIVATE infra::infra)
    target_compile_features(infra_core_contention_benchmarks PRIVATE cxx_std_23)
    set_target_properties(infra_core_contention_benchmarks PROPERTIES
        CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)

    add_executable(infra_native_async_io_benchmarks
        benchmarks/infra_native_async_io_benchmarks.cpp)
    target_link_libraries(infra_native_async_io_benchmarks PRIVATE infra::native_async_io)
    target_compile_features(infra_native_async_io_benchmarks PRIVATE cxx_std_23)
    set_target_properties(infra_native_async_io_benchmarks PROPERTIES
        CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)

    add_executable(infra_timing_wheel_benchmarks
        benchmarks/infra_timing_wheel_benchmarks.cpp)
    target_link_libraries(infra_timing_wheel_benchmarks PRIVATE infra::timer_service)
    target_compile_features(infra_timing_wheel_benchmarks PRIVATE cxx_std_23)
    set_target_properties(infra_timing_wheel_benchmarks PROPERTIES
        CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)

    add_executable(infra_tcp_engine_benchmarks
        benchmarks/infra_tcp_engine_benchmarks.cpp)
    target_link_libraries(infra_tcp_engine_benchmarks PRIVATE infra::net infra::hash)
    target_compile_features(infra_tcp_engine_benchmarks PRIVATE cxx_std_23)
    set_target_properties(infra_tcp_engine_benchmarks PROPERTIES
        CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)

    add_executable(infra_udp_engine_benchmarks
        benchmarks/infra_udp_engine_benchmarks.cpp)
    target_link_libraries(infra_udp_engine_benchmarks PRIVATE infra::net infra::hash)
    target_compile_features(infra_udp_engine_benchmarks PRIVATE cxx_std_23)
    set_target_properties(infra_udp_engine_benchmarks PROPERTIES
        CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
endif()

option(INFRA_BUILD_FUZZERS "Build Clang libFuzzer targets" OFF)
if(INFRA_BUILD_FUZZERS)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "INFRA_BUILD_FUZZERS requires Clang with libFuzzer support")
    endif()
    if(INFRA_ENABLE_ASAN_UBSAN OR INFRA_ENABLE_TSAN)
        message(FATAL_ERROR "Fuzzers provide their own ASan/UBSan instrumentation; use a clean build directory")
    endif()

    function(infra_add_fuzzer target source)
        add_executable(${target} ${source} ${ARGN})
        target_link_libraries(${target} PRIVATE infra::infra)
        target_compile_features(${target} PRIVATE cxx_std_23)
        target_compile_options(${target} PRIVATE
            -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer)
        target_link_options(${target} PRIVATE
            -fsanitize=fuzzer,address,undefined)
        set_target_properties(${target} PROPERTIES
            CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
    endfunction()

    infra_add_fuzzer(infra_fuzz_byte_codec fuzz/fuzz_byte_codec.cpp)
    infra_add_fuzzer(infra_fuzz_prefix_block fuzz/fuzz_prefix_block.cpp)
    infra_add_fuzzer(infra_fuzz_compression_registry
        fuzz/fuzz_compression_registry.cpp
        src/compression/registry.cpp)
    infra_add_fuzzer(infra_fuzz_skip_list fuzz/fuzz_skip_list.cpp)
    infra_add_fuzzer(infra_fuzz_sharded_lru_cache fuzz/fuzz_sharded_lru_cache.cpp)
    infra_add_fuzzer(infra_fuzz_bloom_filter fuzz/fuzz_bloom_filter.cpp)
endif()

option(INFRA_BUILD_SOAK_TESTS "Build bounded concurrency soak tests" OFF)
if(INFRA_BUILD_SOAK_TESTS)
    add_executable(infra_soak_tests tests/soak/infra_soak_tests.cpp)
    target_link_libraries(infra_soak_tests PRIVATE infra::infra)
    target_compile_features(infra_soak_tests PRIVATE cxx_std_23)
    set_target_properties(infra_soak_tests PROPERTIES
        CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
endif()
