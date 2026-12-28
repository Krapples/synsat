# Runs a csynth generator exe and compares its stdout SHA-256 against the
# recorded C++ oracle hash (-DEXPECTED_SHA256). Line endings are normalized
# (CRLF -> LF) on both the C and C++ outputs before hashing, and the pins
# are the LF hashes, so the same test passes on Windows (text-mode CRLF)
# and Linux (LF). When the C++ generator executable is available (explicit
# -DCPP_EXE=..., or auto-detected next to the C executable in a root build)
# the raw C and C++ stdout bytes are also compared on this platform.
if(NOT DEFINED EXE OR NOT DEFINED EXPECTED_SHA256)
  message(FATAL_ERROR "cs_generator_check: EXE and EXPECTED_SHA256 required")
endif()

# Unique output files per generator/test so parallel ctest runs cannot
# share or clobber another test's stdout capture.
get_filename_component(_exe_name "${EXE}" NAME_WE)
get_filename_component(_exe_dir "${EXE}" DIRECTORY)
get_filename_component(_exe_ext "${EXE}" EXT)
string(REGEX REPLACE "_c$" "" _cpp_name "${_exe_name}")
set(_out_file "${CMAKE_CURRENT_BINARY_DIR}/cs_generator_${_exe_name}.bin")

execute_process(
  COMMAND "${EXE}"
  OUTPUT_FILE "${_out_file}"
  RESULT_VARIABLE _rc)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "generator ${EXE} exited ${_rc}, expected 0")
endif()

# Hash one captured stdout file after CRLF -> LF normalization. The
# normalized string is hashed directly: on Windows file(WRITE) would
# translate LF back to CRLF on disk, whereas file(READ) already yields
# LF in the string (CRCRLF pairs are also replaced for other hosts).
function(cs_generator_lf_hash raw_file hash_var)
  file(READ "${raw_file}" _gen_content)
  string(REPLACE "\r\n" "\n" _gen_normalized "${_gen_content}")
  string(SHA256 _gen_hash "${_gen_normalized}")
  set(${hash_var} "${_gen_hash}" PARENT_SCOPE)
endfunction()

cs_generator_lf_hash("${_out_file}" _hash)
if(NOT _hash STREQUAL EXPECTED_SHA256)
  message(FATAL_ERROR
    "generator stdout SHA-256 mismatch:\n  got      ${_hash}\n  expected ${EXPECTED_SHA256}")
endif()

# Locate the C++ generator: explicit -DCPP_EXE wins; otherwise probe the
# usual root-build layouts (single-config sibling, multi-config Release
# sibling). Absence (standalone csynth build) skips the byte comparison.
set(_cpp_exe "")
if(DEFINED CPP_EXE AND NOT CPP_EXE STREQUAL "")
  set(_cpp_exe "${CPP_EXE}")
  if(NOT EXISTS "${_cpp_exe}")
    message(FATAL_ERROR "cs_generator_check: CPP_EXE not found: ${CPP_EXE}")
  endif()
else()
  get_filename_component(_exe_cfg "${_exe_dir}" NAME)
  get_filename_component(_exe_abs "${EXE}" ABSOLUTE)
  foreach(_cand
      "${_exe_dir}/../${_cpp_name}${_exe_ext}"
      "${_exe_dir}/../../${_exe_cfg}/${_cpp_name}${_exe_ext}"
      "${_exe_dir}/${_cpp_name}${_exe_ext}"
      "${_exe_dir}/../../${_cpp_name}${_exe_ext}")
    get_filename_component(_cand_abs "${_cand}" ABSOLUTE)
    if(EXISTS "${_cand_abs}" AND NOT _cand_abs STREQUAL _exe_abs)
      set(_cpp_exe "${_cand_abs}")
      break()
    endif()
  endforeach()
endif()

if(NOT _cpp_exe STREQUAL "")
  set(_cpp_file "${CMAKE_CURRENT_BINARY_DIR}/cs_generator_${_cpp_name}_cpp.bin")
  execute_process(
    COMMAND "${_cpp_exe}"
    OUTPUT_FILE "${_cpp_file}"
    RESULT_VARIABLE _cpp_rc)
  if(NOT _cpp_rc EQUAL 0)
    message(FATAL_ERROR "C++ generator ${_cpp_exe} exited ${_cpp_rc}, expected 0")
  endif()
  # Actual stdout bytes must match on this platform...
  execute_process(
    COMMAND "${CMAKE_COMMAND}" -E compare_files "${_out_file}" "${_cpp_file}"
    RESULT_VARIABLE _cmp_rc)
  if(NOT _cmp_rc EQUAL 0)
    message(FATAL_ERROR
      "generator stdout bytes differ between C (${EXE}) and C++ (${_cpp_exe}) on this platform")
  endif()
  # ...and the C++ output hashes (LF-normalized) to the same pin.
  cs_generator_lf_hash("${_cpp_file}" _cpp_hash)
  if(NOT _cpp_hash STREQUAL EXPECTED_SHA256)
    message(FATAL_ERROR
      "C++ generator stdout SHA-256 mismatch:\n  got      ${_cpp_hash}\n  expected ${EXPECTED_SHA256}")
  endif()
  message(STATUS "generator stdout SHA-256 matches C++ oracle (C and C++ bytes identical): ${_hash}")
else()
  message(STATUS "generator stdout SHA-256 matches C++ oracle (LF-normalized): ${_hash}")
endif()
