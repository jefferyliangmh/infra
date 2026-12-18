cmake_minimum_required(VERSION 3.25)
project(infra_consumer_smoke LANGUAGES CXX)
find_package(infra CONFIG REQUIRED)

add_executable(infra_consumer main.cpp)
target_link_libraries(infra_consumer PRIVATE infra::infra)
target_compile_features(infra_consumer PRIVATE cxx_std_23)
set_target_properties(infra_consumer PROPERTIES
    CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)

# Each exported component is consumed in isolation. This verifies that its
# imported target carries the include paths and transitive dependencies needed
# by a downstream project, rather than relying on infra::infra or sibling
# component targets to supply them accidentally.
set(_infra_exported_components
    core
    memory
    concurrency
    io
    observability
    execution
    codec
    hash
    filter
    cache
    containers
    compression
    encoding
)

foreach(_component IN LISTS _infra_exported_components)
    set(_target "infra_consumer_${_component}")
    add_executable(${_target} component_targets.cpp)
    target_link_libraries(${_target} PRIVATE infra::${_component})
    target_compile_features(${_target} PRIVATE cxx_std_23)
    set_target_properties(${_target} PROPERTIES
        CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
endforeach()

enable_testing()
add_test(NAME infra_consumer_smoke COMMAND infra_consumer)
foreach(_component IN LISTS _infra_exported_components)
    add_test(NAME infra_consumer_${_component}
        COMMAND infra_consumer_${_component})
endforeach()
