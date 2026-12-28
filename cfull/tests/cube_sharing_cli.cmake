# cube_sharing_cli.cmake - Phase 11b port of tests/sharing_audit.py:
# PHP(holes+1, holes) cube runs with and without --no-cube-root,
# verified by the C cube_certificate_cf checker (and by lrat_isa when
# its path is passed in an LRAT-ISA build). Registered only in the
# root build (cube_certificate_cf lives in cfcert/).
if(NOT EXE)
  message(FATAL_ERROR "EXE not set")
endif()
if(NOT CUBE_CHECK)
  message(FATAL_ERROR "CUBE_CHECK not set")
endif()
if(NOT WORK_DIR)
  set(WORK_DIR "${CMAKE_CURRENT_BINARY_DIR}")
endif()

function(run_case out_var err_var rc_var)
  execute_process(COMMAND ${ARGN}
    OUTPUT_VARIABLE _out ERROR_VARIABLE _err RESULT_VARIABLE _rc)
  set(${out_var} "${_out}" PARENT_SCOPE)
  set(${err_var} "${_err}" PARENT_SCOPE)
  set(${rc_var} "${_rc}" PARENT_SCOPE)
endfunction()

function(expect_eq actual expected what)
  if(NOT "${actual}" STREQUAL "${expected}")
    message(FATAL_ERROR "${what}: expected [${expected}] got [${actual}]")
  endif()
endfunction()

# Generate PHP(9, 8) exactly as sharing_audit.py (holes=8 default).
set(_holes 8)
math(EXPR _pigeons "${_holes} + 1")
math(EXPR _vars "${_pigeons} * ${_holes}")
set(_cnf "${WORK_DIR}/cube_sharing_php.cnf")
set(_proof "${WORK_DIR}/cube_sharing_php.cube-lrupb")
set(_clauses "")
math(EXPR _hmax "${_holes} - 1")
foreach(_p RANGE 0 ${_holes})
  # row clause: lits 1+p*holes .. 1+p*holes+holes-1
  set(_row "")
  math(EXPR _base "1 + ${_p} * ${_holes}")
  foreach(_h RANGE 0 ${_hmax})
    math(EXPR _lit "${_base} + ${_h}")
    string(APPEND _row "${_lit} ")
  endforeach()
  string(APPEND _clauses "${_row}0\n")
endforeach()
foreach(_h RANGE 0 ${_hmax})
  foreach(_a RANGE 0 ${_holes})
    math(EXPR _bmax "${_pigeons} - 1")
    foreach(_b RANGE ${_a} ${_bmax})
      if(_b GREATER _a)
        math(EXPR _la "-(1 + ${_a} * ${_holes} + ${_h})")
        math(EXPR _lb "-(1 + ${_b} * ${_holes} + ${_h})")
        string(APPEND _clauses "${_la} ${_lb} 0\n")
      endif()
    endforeach()
  endforeach()
endforeach()
# Clause count: rows + holes*C(pigeons,2) (arithmetic, not list
# counting: trailing-element LENGTH semantics differ across CMake
# versions and produced an off-by-one header on Linux).
math(EXPR _pairs "${_pigeons} * (${_pigeons} - 1) / 2")
math(EXPR _nclauses "${_pigeons} + ${_holes} * ${_pairs}")
file(WRITE "${_cnf}" "p cnf ${_vars} ${_nclauses}\n${_clauses}")

foreach(_mode "" "--no-cube-root")
  set(EXTRA_ARGS "")
  if(_mode)
    set(EXTRA_ARGS ${_mode})
  endif()
  run_case(out err rc ${EXE} --cubes 4 --cube-split-seconds 0
           --cube-depth 10 --cube-lrup "${_proof}" --stats ${EXTRA_ARGS}
           "${_cnf}")
  expect_eq("${rc}" "20" "cube sharing mode '${_mode}' exit code")
  if(NOT "${out}" MATCHES "s UNSATISFIABLE")
    message(FATAL_ERROR "cube sharing mode '${_mode}': verdict missing in [${out}]")
  endif()
  message(STATUS "cube sharing mode '${_mode}': ${err}")
  run_case(out err rc ${CUBE_CHECK} --cnf "${_cnf}" "${_proof}")
  expect_eq("${rc}" "0" "cube_certificate_cf mode '${_mode}' exit code")
  message(STATUS "cube_certificate_cf: ${out}")
  if(LRAT_ISA AND EXISTS "${LRAT_ISA}")
    run_case(out err rc ${LRAT_ISA} --cube-lrup "${_proof}")
    expect_eq("${rc}" "0" "lrat_isa mode '${_mode}' exit code")
    message(STATUS "lrat_isa: ${out}")
  endif()
endforeach()

file(REMOVE "${_cnf}" "${_proof}")
message(STATUS "cube_sharing_cli: all cases passed")
