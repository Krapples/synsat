# lrat_cli.cmake - CLI parity for the lrat_isa C glue (cfcert/
# cf_lrat_glue.c) against the C++ wrapper oracle
# (the former C++ lrat_isa main.cpp): exact stdout/stderr shapes and
# exit codes (0 verified, 1 rejected/open/parse error, 2 usage).
# Goldens come from tests/data/lrat_isa; the truncated/corrupt proof
# fixtures in tests/data are derived from valid.lratb (first two
# bytes; hint bytes flipped to 0xFF) - note *.lratb is gitignored,
# so they were force-added like the tests/data/lrat_isa fixtures.
if(NOT EXE)
  message(FATAL_ERROR "EXE not set")
endif()
if(NOT DATA_DIR)
  message(FATAL_ERROR "DATA_DIR not set")
endif()
if(NOT FIXTURE_DIR)
  message(FATAL_ERROR "FIXTURE_DIR not set")
endif()
if(NOT WORK_DIR)
  message(FATAL_ERROR "WORK_DIR not set")
endif()
foreach(_need IN ITEMS
    "${DATA_DIR}/contradictory.cnf" "${DATA_DIR}/valid.lratb"
    "${DATA_DIR}/invalid-hint.lratb" "${DATA_DIR}/valid.lrup"
    "${DATA_DIR}/cubes-valid.cube-lrup"
    "${DATA_DIR}/cubes-invalid-hint.cube-lrup"
    "${FIXTURE_DIR}/lrat_trunc.lratb" "${FIXTURE_DIR}/lrat_corrupt.lratb")
  if(NOT EXISTS "${_need}")
    message(FATAL_ERROR "lrat_cli fixture missing: ${_need}")
  endif()
endforeach()
file(MAKE_DIRECTORY "${WORK_DIR}")
file(WRITE "${WORK_DIR}/empty.cnf" "")
file(WRITE "${WORK_DIR}/empty.lratb" "")

function(run_case out_var err_var rc_var)
  execute_process(COMMAND ${EXE} ${ARGN}
    OUTPUT_VARIABLE _out ERROR_VARIABLE _err RESULT_VARIABLE _rc)
  string(REPLACE "\r\n" "\n" _out "${_out}")
  string(REPLACE "\r\n" "\n" _err "${_err}")
  set(${out_var} "${_out}" PARENT_SCOPE)
  set(${err_var} "${_err}" PARENT_SCOPE)
  set(${rc_var} "${_rc}" PARENT_SCOPE)
endfunction()

function(run_stdin_case out_var err_var rc_var cnf proof_file)
  execute_process(COMMAND ${EXE} "${cnf}"
    INPUT_FILE "${proof_file}"
    OUTPUT_VARIABLE _out ERROR_VARIABLE _err RESULT_VARIABLE _rc)
  string(REPLACE "\r\n" "\n" _out "${_out}")
  string(REPLACE "\r\n" "\n" _err "${_err}")
  set(${out_var} "${_out}" PARENT_SCOPE)
  set(${err_var} "${_err}" PARENT_SCOPE)
  set(${rc_var} "${_rc}" PARENT_SCOPE)
endfunction()

function(expect_eq actual expected what)
  if(NOT "${actual}" STREQUAL "${expected}")
    message(FATAL_ERROR "${what}: expected [${expected}] got [${actual}]")
  endif()
endfunction()

function(expect_starts_with actual prefix what)
  string(FIND "${actual}" "${prefix}" _pos)
  if(NOT _pos EQUAL 0)
    message(FATAL_ERROR "${what}: expected prefix [${prefix}] got [${actual}]")
  endif()
endfunction()

function(stripped var value)
  string(STRIP "${value}" _stripped)
  set(${var} "${_stripped}" PARENT_SCOPE)
endfunction()

set(_cnf "${DATA_DIR}/contradictory.cnf")

# Valid binary proof.
run_case(out err rc "${_cnf}" "${DATA_DIR}/valid.lratb")
expect_eq("${rc}" "0" "valid exit code")
stripped(_o "${out}")
expect_eq("${_o}" "s VERIFIED UNSAT" "valid stdout")
expect_eq("${err}" "" "valid stderr")

# Bad propagation hint: checker rejection on stdout, exit 1.
run_case(out err rc "${_cnf}" "${DATA_DIR}/invalid-hint.lratb")
expect_eq("${rc}" "1" "invalid-hint exit code")
stripped(_o "${out}")
expect_eq("${_o}" "c ERROR" "invalid-hint stdout")
expect_eq("${err}" "" "invalid-hint stderr")

# Truncated proof (first 2 bytes of the golden).
run_case(out err rc "${_cnf}" "${FIXTURE_DIR}/lrat_trunc.lratb")
expect_eq("${rc}" "1" "truncated exit code")
stripped(_o "${out}")
expect_eq("${_o}" "c ERROR" "truncated stdout")
expect_eq("${err}" "" "truncated stderr")

# Corrupted hint bytes.
run_case(out err rc "${_cnf}" "${FIXTURE_DIR}/lrat_corrupt.lratb")
expect_eq("${rc}" "1" "corrupt exit code")
stripped(_o "${out}")
expect_eq("${_o}" "c ERROR" "corrupt stdout")
expect_eq("${err}" "" "corrupt stderr")

# ASCII proof where binary is required, and an empty proof file.
run_case(out err rc "${_cnf}" "${DATA_DIR}/valid.lrup")
expect_eq("${rc}" "1" "text-proof exit code")
stripped(_o "${out}")
expect_eq("${_o}" "c ERROR" "text-proof stdout")
run_case(out err rc "${_cnf}" "${WORK_DIR}/empty.lratb")
expect_eq("${rc}" "1" "empty-proof exit code")
stripped(_o "${out}")
expect_eq("${_o}" "c ERROR" "empty-proof stdout")

# Proof from stdin.
run_stdin_case(out err rc "${_cnf}" "${DATA_DIR}/valid.lratb")
expect_eq("${rc}" "0" "stdin exit code")
stripped(_o "${out}")
expect_eq("${_o}" "s VERIFIED UNSAT" "stdin stdout")
expect_eq("${err}" "" "stdin stderr")

# Cube package (ASCII format 1): covering line + verdict.
run_case(out err rc --cube-lrup "${DATA_DIR}/cubes-valid.cube-lrup")
expect_eq("${rc}" "0" "cube-valid exit code")
stripped(_o "${out}")
expect_eq("${_o}" "c verified SynSat cube-LRUP package covering 4 cubes
s VERIFIED UNSAT" "cube-valid stdout")
expect_eq("${err}" "" "cube-valid stderr")

# Corrupt cube package: flatten error on stderr, no stdout, exit 1.
run_case(out err rc --cube-lrup "${DATA_DIR}/cubes-invalid-hint.cube-lrup")
expect_eq("${rc}" "1" "cube-invalid exit code")
expect_eq("${out}" "" "cube-invalid stdout")
stripped(_e "${err}")
expect_eq("${_e}" "synsat_lrat_isa: LRUP reference precedes its clause addition" "cube-invalid stderr")

# Usage errors: no arguments, and too many arguments.
set(_usage "usage: synsat_lrat_isa <cnf-file> [<binary-lrup-proof>]
       synsat_lrat_isa --cube-lrup <cube-package>
  if no proof file is specified, binary LRUP is read from stdin")
run_case(out err rc)
expect_eq("${rc}" "2" "usage exit code")
expect_eq("${out}" "" "usage stdout")
stripped(_e "${err}")
expect_eq("${_e}" "${_usage}" "usage stderr")
run_case(out err rc "${_cnf}" "${DATA_DIR}/valid.lratb" "extra")
expect_eq("${rc}" "2" "too-many-args exit code")
stripped(_e "${err}")
expect_eq("${_e}" "${_usage}" "too-many-args stderr")

# A lone --cube-lrup falls through to plain mode (CNF path taken
# literally), matching the C++ wrapper's argc==3 cube test.
run_case(out err rc --cube-lrup)
expect_eq("${rc}" "1" "lone-cube-flag exit code")
expect_eq("${out}" "" "lone-cube-flag stdout")
expect_starts_with("${err}" "synsat_lrat_isa: cannot open CNF file:" "lone-cube-flag stderr")

# Open errors: messages carry a platform strerror/system suffix, so
# assert the stable prefix (and exit/stdout) only.
run_case(out err rc "${DATA_DIR}/does-not-exist.cnf" "${DATA_DIR}/valid.lratb")
expect_eq("${rc}" "1" "missing-cnf exit code")
expect_eq("${out}" "" "missing-cnf stdout")
expect_starts_with("${err}" "synsat_lrat_isa: cannot open CNF file:" "missing-cnf stderr")
run_case(out err rc "${_cnf}" "${DATA_DIR}/does-not-exist.lratb")
expect_eq("${rc}" "1" "missing-proof exit code")
expect_eq("${out}" "" "missing-proof stdout")
expect_starts_with("${err}" "synsat_lrat_isa: cannot open binary LRUP proof:" "missing-proof stderr")
run_case(out err rc --cube-lrup "${DATA_DIR}/does-not-exist.cube-lrup")
expect_eq("${rc}" "1" "missing-cube exit code")
expect_eq("${out}" "" "missing-cube stdout")
expect_starts_with("${err}" "synsat_lrat_isa: cannot open SynSat cube-LRUP package:" "missing-cube stderr")

# Empty CNF is rejected by the mapping layer before checking.
run_case(out err rc "${WORK_DIR}/empty.cnf" "${DATA_DIR}/valid.lratb")
expect_eq("${rc}" "1" "empty-cnf exit code")
expect_eq("${out}" "" "empty-cnf stdout")
stripped(_e "${err}")
expect_eq("${_e}" "synsat_lrat_isa: CNF file is empty" "empty-cnf stderr")

message(STATUS "lrat_cli: all cases passed")
