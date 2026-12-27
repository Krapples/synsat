# math_cli.cmake - CLI parity for math_certificate_cf against the C++
# math_certificate oracle (certificates/math_certificate_main.cpp):
# exact JSON stdout and exit codes (0 verified, 1 invalid, 2 usage/open).
if(NOT EXE)
  message(FATAL_ERROR "EXE not set")
endif()
if(NOT DATA_DIR)
  message(FATAL_ERROR "DATA_DIR not set")
endif()

function(run_case out_var err_var rc_var)
  execute_process(COMMAND ${EXE} ${ARGN}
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

function(expect_starts_with actual prefix what)
  string(FIND "${actual}" "${prefix}" _pos)
  if(NOT _pos EQUAL 0)
    message(FATAL_ERROR "${what}: expected prefix [${prefix}] got [${actual}]")
  endif()
endfunction()

# Parity4 bundle oracle (plan 3.4): rooted at n=4/truth 6996/care ffff/8.
run_case(out err rc "${DATA_DIR}/math_parity4.math")
expect_eq("${rc}" "0" "parity4 exit code")
string(STRIP "${out}" out_stripped)
expect_eq("${out_stripped}"
  "{\"verified\":true,\"n\":4,\"truth\":\"6996\",\"care\":\"ffff\",\"lower_bound\":8}"
  "parity4 JSON")

# ba3f fixtures: plain root lower 4, enum4 root lower 5.
run_case(out err rc "${DATA_DIR}/math_ba3f.math")
expect_eq("${rc}" "0" "ba3f exit code")
string(STRIP "${out}" out_stripped)
expect_eq("${out_stripped}"
  "{\"verified\":true,\"n\":4,\"truth\":\"ba3f\",\"care\":\"ffff\",\"lower_bound\":4}"
  "ba3f JSON")

run_case(out err rc "${DATA_DIR}/math_ba3f_enum4.math")
expect_eq("${rc}" "0" "ba3f_enum4 exit code")
string(STRIP "${out}" out_stripped)
expect_eq("${out_stripped}"
  "{\"verified\":true,\"n\":4,\"truth\":\"ba3f\",\"care\":\"ffff\",\"lower_bound\":5}"
  "ba3f_enum4 JSON")

# parity3 fixture.
run_case(out err rc "${DATA_DIR}/math_parity3.math")
expect_eq("${rc}" "0" "parity3 exit code")
string(STRIP "${out}" out_stripped)
expect_eq("${out_stripped}"
  "{\"verified\":true,\"n\":3,\"truth\":\"96\",\"care\":\"ff\",\"lower_bound\":6}"
  "parity3 JSON")

# Tampered bound (small 6 -> small 7 on the parity3 premise) must reject.
run_case(out err rc "${DATA_DIR}/math_parity4_tampered.math")
expect_eq("${rc}" "1" "tampered exit code")
expect_eq("${out}" "" "tampered stdout")
expect_starts_with("${err}" "invalid mathematical certificate: " "tampered stderr")

# Usage error: exit 2, exact usage line (upstream string says synsat_math_check).
run_case(out err rc)
expect_eq("${rc}" "2" "usage exit code")
string(STRIP "${err}" err_stripped)
expect_eq("${err_stripped}" "usage: synsat_math_check CERTIFICATE" "usage stderr")

# Open error: exit 2.
set(_missing "${DATA_DIR}/math_does_not_exist.math")
run_case(out err rc "${_missing}")
expect_eq("${rc}" "2" "missing-file exit code")
expect_starts_with("${err}" "cannot open certificate: " "missing-file stderr")

message(STATUS "math_cli: all cases passed")
