# Runs a csynth generator exe and compares its stdout SHA-256 against the
# recorded C++ oracle hash (-DEXPECTED_SHA256).
if(NOT DEFINED EXE OR NOT DEFINED EXPECTED_SHA256)
  message(FATAL_ERROR "cs_generator_check: EXE and EXPECTED_SHA256 required")
endif()
set(_out_file "${CMAKE_CURRENT_BINARY_DIR}/cs_generator_stdout.bin")
execute_process(
  COMMAND "${EXE}"
  OUTPUT_FILE "${_out_file}"
  RESULT_VARIABLE _rc)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "generator ${EXE} exited ${_rc}, expected 0")
endif()
file(SHA256 "${_out_file}" _hash)
if(NOT _hash STREQUAL EXPECTED_SHA256)
  message(FATAL_ERROR
    "generator stdout SHA-256 mismatch:\n  got      ${_hash}\n  expected ${EXPECTED_SHA256}")
endif()
message(STATUS "generator stdout SHA-256 matches C++ oracle: ${_hash}")
