# differential_fuzz_cli.cmake - CTest wrapper for the rescoped differential
# fuzz gate (tools/differential_fuzz.py). Follows the proof_cli.cmake
# pattern: every input arrives as a -D variable, the Python gate does the
# work (binary LRUP mutations and JSON comparison do not fit CMake string
# handling), and this wrapper only forwards arguments and checks the exit
# code. Manual-oracle-only since 13A2 (no CTest registration in
# cfull/CMakeLists.txt; run manually against a legacy build where both
# the C and C++ checker targets exist:
#   MODE=checker  (test_cf_differential_fuzz)
#   MODE=solver   (test_cf_differential_fuzz_solver; requires CPP_EXE, the
#                  synsat_cpp oracle. Without it this wrapper prints a
#                  single SKIP line and CTest reports the test Skipped via
#                  SKIP_REGULAR_EXPRESSION, never Failed.)
if(NOT DEFINED MODE OR "${MODE}" STREQUAL "")
  set(MODE "checker")
endif()
if(NOT WORK_DIR)
  set(WORK_DIR "${CMAKE_CURRENT_BINARY_DIR}")
endif()

if("${MODE}" STREQUAL "solver")
  if(NOT CPP_EXE OR NOT EXISTS "${CPP_EXE}")
    message(STATUS "SKIP: synsat_cpp oracle exe absent (MODE=solver requires -DCPP_EXE from the SYNSAT_CPP_SOLVER build); solver differential mode not registered by cfull/CMakeLists.txt when the oracle target is absent")
    set(_diff_fuzz_skip TRUE)
  endif()
endif()

if(NOT _diff_fuzz_skip)
  if(NOT EXE)
    message(FATAL_ERROR "EXE (C solver, synsat_cfull target file) not set")
  endif()
  if(NOT SOURCE_DIR)
    message(FATAL_ERROR "SOURCE_DIR (repo root) not set")
  endif()
  if(NOT PYTHON_EXECUTABLE)
    find_program(_diff_fuzz_python NAMES python3 python)
    if(NOT _diff_fuzz_python)
      message(FATAL_ERROR "no Python interpreter found (PYTHON_EXECUTABLE unset and python3/python not on PATH)")
    endif()
    set(PYTHON_EXECUTABLE "${_diff_fuzz_python}")
  endif()

  set(_script "${SOURCE_DIR}/tools/differential_fuzz.py")
  if(NOT EXISTS "${_script}")
    message(FATAL_ERROR "differential fuzz script missing: ${_script}")
  endif()
  set(_artifact_dir "${WORK_DIR}/differential-fuzz-artifacts-${MODE}")
  set(_cmd "${PYTHON_EXECUTABLE}" "${_script}"
    --mode "${MODE}"
    --repo-root "${SOURCE_DIR}"
    --artifact-dir "${_artifact_dir}"
    --cf-solver "${EXE}")
  if("${MODE}" STREQUAL "checker" OR "${MODE}" STREQUAL "all")
    foreach(_req CF_LRUP_CHECK CPP_LRUP_CHECK CF_DRUP_CHECK CPP_DRUP_CHECK
                 CF_CUBE_CHECK CPP_CUBE_CHECK)
      if(NOT ${_req})
        message(FATAL_ERROR "${_req} not set (checker mode needs both the C and C++ checker exes)")
      endif()
    endforeach()
    list(APPEND _cmd
      --cf-lrup-check "${CF_LRUP_CHECK}"
      --cpp-lrup-check "${CPP_LRUP_CHECK}"
      --cf-drup-check "${CF_DRUP_CHECK}"
      --cpp-drup-check "${CPP_DRUP_CHECK}"
      --cf-cube-check "${CF_CUBE_CHECK}"
      --cpp-cube-check "${CPP_CUBE_CHECK}")
  endif()
  if("${MODE}" STREQUAL "solver" OR "${MODE}" STREQUAL "all")
    list(APPEND _cmd --cpp-exe "${CPP_EXE}")
  endif()
  if(DEFINED QUICK AND QUICK)
    list(APPEND _cmd --quick)
  endif()
  if(DEFINED SEED AND NOT "${SEED}" STREQUAL "")
    list(APPEND _cmd --seed "${SEED}")
  endif()

  message(STATUS "differential_fuzz[${MODE}]: ${_cmd}")
  execute_process(COMMAND ${_cmd} RESULT_VARIABLE _rc)
  if(NOT _rc EQUAL 0)
    if(_rc EQUAL 1)
      message(FATAL_ERROR "differential fuzz gate FAILED (exit 1); minimized reproducer(s) under ${_artifact_dir} (see output above for the exact path)")
    elseif(_rc EQUAL 2)
      message(FATAL_ERROR "differential fuzz gate SETUP error (exit 2); see output above")
    else()
      message(FATAL_ERROR "differential fuzz gate crashed/killed (exit ${_rc}); see output above")
    endif()
  endif()
  message(STATUS "differential_fuzz[${MODE}]: passed")
endif()
