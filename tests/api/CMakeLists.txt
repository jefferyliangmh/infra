get_filename_component(INFRA_ROOT_DIR "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(INFRA_PUBLIC_HEADER_MANIFEST "${INFRA_ROOT_DIR}/api/public_headers.txt")
file(STRINGS "${INFRA_PUBLIC_HEADER_MANIFEST}" _infra_manifest_lines)
set(_infra_manifest_headers)
foreach(_line IN LISTS _infra_manifest_lines)
    string(STRIP "${_line}" _line)
    if(_line STREQUAL "" OR _line MATCHES "^#")
        continue()
    endif()
    list(APPEND _infra_manifest_headers "${_line}")
endforeach()

file(GLOB_RECURSE _infra_actual_headers CONFIGURE_DEPENDS LIST_DIRECTORIES false
    RELATIVE "${INFRA_ROOT_DIR}/include"
    "${PROJECT_SOURCE_DIR}/include/infra/*.hpp")
list(SORT _infra_manifest_headers)
list(SORT _infra_actual_headers)
if(NOT _infra_manifest_headers STREQUAL _infra_actual_headers)
    message(FATAL_ERROR
        "Public header manifest is stale. Update api/public_headers.txt.\n"
        "Manifest: ${_infra_manifest_headers}\n"
        "Actual:   ${_infra_actual_headers}")
endif()

set(_infra_header_check_sources)
foreach(_header IN LISTS _infra_manifest_headers)
    string(REPLACE "/" "_" _stem "${_header}")
    set(_source "${CMAKE_CURRENT_BINARY_DIR}/public_header_${_stem}.cpp")
    file(WRITE "${_source}" "#include <${_header}>\n")
    list(APPEND _infra_header_check_sources "${_source}")
endforeach()
add_library(infra_public_header_checks OBJECT ${_infra_header_check_sources})
target_include_directories(infra_public_header_checks PRIVATE "${INFRA_ROOT_DIR}/include")
target_compile_features(infra_public_header_checks PRIVATE cxx_std_23)
set_target_properties(infra_public_header_checks PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)

add_library(infra_api_contract_checks OBJECT api_contract.cpp)
target_link_libraries(infra_api_contract_checks PRIVATE infra::infra)
target_compile_features(infra_api_contract_checks PRIVATE cxx_std_23)
set_target_properties(infra_api_contract_checks PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
