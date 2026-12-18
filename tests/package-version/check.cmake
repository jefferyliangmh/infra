if(NOT DEFINED INFRA_CMAKE_COMMAND OR
   NOT DEFINED INFRA_SOURCE_DIR OR
   NOT DEFINED INFRA_BINARY_DIR OR
   NOT DEFINED INFRA_PREFIX_PATH)
    message(FATAL_ERROR "package version probe arguments are incomplete")
endif()

execute_process(
    COMMAND "${INFRA_CMAKE_COMMAND}" -S "${INFRA_SOURCE_DIR}" -B "${INFRA_BINARY_DIR}"
            "-DCMAKE_PREFIX_PATH=${INFRA_PREFIX_PATH}"
    RESULT_VARIABLE _result
    OUTPUT_VARIABLE _stdout
    ERROR_VARIABLE _stderr)
if(_result EQUAL 0)
    message(FATAL_ERROR "infra 0.1.0 package incorrectly accepted a 1.0 request")
endif()
set(_output "${_stdout}\n${_stderr}")
if(NOT _output MATCHES "compatible version")
    message(FATAL_ERROR "package lookup failed for an unexpected reason:\n${_output}")
endif()
