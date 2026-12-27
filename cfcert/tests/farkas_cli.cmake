# farkas_cli.cmake - CLI parity for farkas_check_cf against the C++
# farkas_check oracle (certificates/farkas_main.cpp): exact JSON
# stdout (modulo the seconds field), stderr prefixes and exit codes
# (0 verified / 1 abstain-or-reject / 2 usage-or-open error), plus
# cert-out byte equality with the frozen C++-producer goldens.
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

function(normalize_seconds var)
  string(REGEX REPLACE "\"seconds\":[^,]*" "\"seconds\":0" _n "${${var}}")
  set(${var} "${_n}" PARENT_SCOPE)
endfunction()

function(expect_json out expected what)
  set(_actual "${out}")
  normalize_seconds(_actual)
  string(STRIP "${_actual}" _actual)
  if(NOT "${_actual}" STREQUAL "${expected}")
    message(FATAL_ERROR "${what}: expected [${expected}] got [${_actual}]")
  endif()
endfunction()

function(expect_contains haystack needle what)
  string(FIND "${haystack}" "${needle}" _pos)
  if(_pos EQUAL -1)
    message(FATAL_ERROR "${what}: [${haystack}] lacks [${needle}]")
  endif()
endfunction()

set(_php32_cnf "${DATA_DIR}/farkas_php32.cnf")
set(_php32_cert "${DATA_DIR}/farkas_php32.farkas")
set(_gc_cnf "${DATA_DIR}/farkas_gc.cnf")
set(_gc_cert "${DATA_DIR}/farkas_gc.farkas")
set(_rphp_cnf "${DATA_DIR}/farkas_rphp32.cnf")
set(_rphp_cert "${DATA_DIR}/farkas_rphp32.farkas")
set(_contra "${DATA_DIR}/../../../tests/data/lrat_isa/contradictory.cnf")

# Detect (partition) on the PHP(3,2) golden: refutes.
run_case(out err rc "${_php32_cnf}")
expect_eq("${rc}" "0" "php32 detect exit code")
expect_json("${out}"
  "{\"mode\":\"detect\",\"verdict\":\"REFUTE\",\"farkas_verified\":true,\"rows\":5,\"D\":18,\"Z\":12,\"B\":1,\"W\":30,\"margin\":1,\"rhs_diff\":1,\"bk_truncated\":false,\"primary_groups\":3,\"formula_id_original\":\"41fe29efc26737e2ea8c0be9ace6b8003e66e11e2873e0b50f4c094898215d66\",\"seconds\":0,\"message\":\"partition Farkas refutation verified\"}"
  "php32 detect JSON")

# Detect (weighted) on the gc golden.
run_case(out err rc --weighted "${_gc_cnf}")
expect_eq("${rc}" "0" "gc weighted detect exit code")
expect_json("${out}"
  "{\"mode\":\"detect\",\"weighted\":true,\"verdict\":\"REFUTE\",\"farkas_verified\":true,\"rows\":7,\"D\":48,\"Z\":24,\"B\":1,\"W\":72,\"margin\":1,\"rhs_diff\":1,\"weighted_coordinates\":3,\"weighted_work\":64,\"primary_groups\":5,\"primary_literals\":15,\"formula_id_original\":\"dd5f37a5a615b8ab3eea6d4af34eda128da0bab4c8b8234da2456ab695560c38\",\"seconds\":0,\"reason\":\"weighted:position-transpose\",\"message\":\"partition Farkas refutation verified\"}"
  "gc weighted detect JSON")

# Detect (staged) on the rphp golden.
run_case(out err rc --staged "${_rphp_cnf}")
expect_eq("${rc}" "0" "rphp staged detect exit code")
expect_json("${out}"
  "{\"mode\":\"detect\",\"staged\":true,\"verdict\":\"REFUTE\",\"farkas_verified\":true,\"rows\":17,\"D\":78,\"Z\":42,\"Zeff\":57,\"B\":1,\"W\":135,\"margin\":1,\"pigeons\":3,\"holes\":3,\"slots\":2,\"formula_id_original\":\"4e4477883706e3659d3c4bc59228081b77faa82055bb420eb58aba918dd52fd5\",\"seconds\":0,\"message\":\"staged Farkas refutation verified\"}"
  "rphp staged detect JSON")

# Abstain on the contradictory golden in all three detect modes.
run_case(out err rc "${_contra}")
expect_eq("${rc}" "1" "contra detect exit code")
expect_json("${out}"
  "{\"mode\":\"detect\",\"verdict\":\"ABSTAIN\",\"farkas_verified\":false,\"rows\":0,\"D\":0,\"Z\":0,\"B\":0,\"W\":0,\"margin\":0,\"rhs_diff\":0,\"bk_truncated\":false,\"primary_groups\":1,\"formula_id_original\":\"5d7e0aba8a4e495e35646d0150c80d52749b217b38eaf44893e98cf7803840b3\",\"seconds\":0,\"message\":\"no_partition\"}"
  "contra detect JSON")
run_case(out err rc --staged "${_contra}")
expect_eq("${rc}" "1" "contra staged exit code")
expect_contains("${out}" "\"message\":\"staged_no_core\"" "contra staged message")
run_case(out err rc --weighted "${_contra}")
expect_eq("${rc}" "1" "contra weighted exit code")
expect_contains("${out}" "\"reason\":\"weighted_no_alignment\"" "contra weighted reason")

# Verify goldens (explicit flags and header sniffing).
run_case(out err rc --verify "${_php32_cnf}" "${_php32_cert}")
expect_eq("${rc}" "0" "php32 verify exit code")
expect_json("${out}"
  "{\"mode\":\"verify\",\"ok\":true,\"refuted\":true,\"rows\":5,\"D\":18,\"Z\":12,\"B\":1,\"W\":30,\"margin\":1,\"formula_id_original\":\"41fe29efc26737e2ea8c0be9ace6b8003e66e11e2873e0b50f4c094898215d66\",\"seconds\":0,\"message\":\"partition Farkas refutation verified\"}"
  "php32 verify JSON")
run_case(out err rc --weighted --verify "${_gc_cnf}" "${_gc_cert}")
expect_eq("${rc}" "0" "gc weighted verify exit code")
expect_contains("${out}" "\"weighted\":true" "gc weighted verify mode key")
run_case(out err rc --verify "${_gc_cnf}" "${_gc_cert}")
expect_eq("${rc}" "0" "gc plain sniff verify exit code")
expect_contains("${out}" "{\"mode\":\"verify\",\"ok\":true" "gc plain verify JSON head")
run_case(out err rc --staged --verify "${_rphp_cnf}" "${_rphp_cert}")
expect_eq("${rc}" "0" "rphp staged verify exit code")
expect_json("${out}"
  "{\"mode\":\"verify\",\"staged\":true,\"ok\":true,\"refuted\":true,\"rows\":17,\"D\":78,\"Z\":42,\"Zeff\":57,\"B\":1,\"W\":135,\"margin\":1,\"formula_id_original\":\"4e4477883706e3659d3c4bc59228081b77faa82055bb420eb58aba918dd52fd5\",\"seconds\":0,\"message\":\"staged Farkas refutation verified\"}"
  "rphp staged verify JSON")
run_case(out err rc --verify "${_rphp_cnf}" "${_rphp_cert}")
expect_eq("${rc}" "0" "rphp sniffed staged verify exit code")
expect_contains("${out}" "\"staged\":true" "rphp sniffed staged mode key")

# Wrong-CNF verify must reject.
run_case(out err rc --verify "${_gc_cnf}" "${_php32_cert}")
expect_eq("${rc}" "1" "wrong-cnf verify exit code")
expect_contains("${out}" "\"ok\":false" "wrong-cnf verify ok:false")

# cert-out byte equality with the frozen C++ producer goldens.
set(_tmp_cert "farkas_cli_tmp.farkas")
run_case(out err rc --cert-out "${_tmp_cert}" "${_php32_cnf}")
expect_eq("${rc}" "0" "php32 cert-out exit code")
file(READ "${_tmp_cert}" _got)
file(READ "${_php32_cert}" _want)
expect_eq("${_got}" "${_want}" "php32 cert-out bytes")
run_case(out err rc --weighted --cert-out "${_tmp_cert}" "${_gc_cnf}")
expect_eq("${rc}" "0" "gc cert-out exit code")
file(READ "${_tmp_cert}" _got)
file(READ "${_gc_cert}" _want)
expect_eq("${_got}" "${_want}" "gc cert-out bytes")
run_case(out err rc --staged --cert-out "${_tmp_cert}" "${_rphp_cnf}")
expect_eq("${rc}" "0" "rphp cert-out exit code")
file(READ "${_tmp_cert}" _got)
file(READ "${_rphp_cert}" _want)
expect_eq("${_got}" "${_want}" "rphp cert-out bytes")
file(REMOVE "${_tmp_cert}")

# Tampered certs reject with the upstream messages.
file(READ "${_php32_cert}" _cert_text)
string(REPLACE "mult 0 1" "mult 0 -1" _mutant "${_cert_text}")
file(WRITE "${_tmp_cert}" "${_mutant}")
run_case(out err rc --verify "${_php32_cnf}" "${_tmp_cert}")
expect_eq("${rc}" "1" "flipped-mult verify exit code")
expect_contains("${out}" "multiplier sign invalid for T1 (ge) row" "flipped-mult message")
string(REPLACE "mult 0 1" "mult 0 680564733841876926926749214863536422912" _mutant "${_cert_text}")
file(WRITE "${_tmp_cert}" "${_mutant}")
run_case(out err rc --verify "${_php32_cnf}" "${_tmp_cert}")
expect_eq("${rc}" "1" "oversized-mult verify exit code")
expect_contains("${out}" "parse error: malformed mult at line 5" "oversized-mult message")
file(REMOVE "${_tmp_cert}")

# Usage / open errors: exit 2 with the upstream strings.
run_case(out err rc)
expect_eq("${rc}" "2" "usage exit code")
expect_eq("${err}"
  "usage: farkas_check [--staged|--weighted] [--cert-out FILE] CNF | farkas_check [--staged|--weighted] --verify CNF CERT\n"
  "usage stderr")
run_case(out err rc --staged --weighted "${_php32_cnf}")
expect_eq("${rc}" "2" "staged+weighted usage exit code")
run_case(out err rc --verify --cert-out "${_tmp_cert}" "${_php32_cnf}" "${_php32_cert}")
expect_eq("${rc}" "2" "verify+cert-out usage exit code")
run_case(out err rc "${_DATA_DIR}/farkas_missing.cnf")
expect_eq("${rc}" "2" "missing CNF exit code")
expect_contains("${err}" "error: cannot open CNF: " "missing CNF stderr")
run_case(out err rc --verify "${_php32_cnf}" "${_DATA_DIR}/farkas_missing.farkas")
expect_eq("${rc}" "2" "missing CERT exit code")
expect_contains("${err}" "error: cannot open CERT: " "missing CERT stderr")

message(STATUS "farkas_cli: all cases passed")
