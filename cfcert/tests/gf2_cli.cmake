# gf2_cli.cmake - CLI parity for gf2_dep_check_cf against the C++
# gf2_dep_check oracle (certificates/gf2_dep_check_main.cpp): exact
# JSON stdout (the GF2 JSON has no seconds field), exit codes keyed
# on `ok` (0 ok / 1 fail / 2 usage).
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

function(expect_contains haystack needle what)
  string(FIND "${haystack}" "${needle}" _pos)
  if(_pos EQUAL -1)
    message(FATAL_ERROR "${what}: [${haystack}] lacks [${needle}]")
  endif()
endfunction()

set(_prim_cnf "${DATA_DIR}/gf2_prim.cnf")
set(_prim_cert "${DATA_DIR}/gf2_prim.cert")
set(_super_cnf "${DATA_DIR}/gf2_super.cnf")
set(_super_cert "${DATA_DIR}/gf2_super.cert")

run_case(out err rc "${_prim_cnf}" "${_prim_cert}")
expect_eq("${rc}" "0" "prim exit code")
expect_eq("${out}"
  "{\"ok\":true,\"refuted\":true,\"system\":\"prim\",\"equations\":2,\"dep\":2,\"rank\":1,\"D_used\":8,\"D_clauses\":4,\"W_elim\":8,\"W_exh\":0,\"exh_assignments\":0,\"combo_visits\":4,\"W\":16,\"reason\":\"ok\"}\n"
  "prim JSON")

run_case(out err rc "${_super_cnf}" "${_super_cert}")
expect_eq("${rc}" "0" "super exit code")
expect_eq("${out}"
  "{\"ok\":true,\"refuted\":true,\"system\":\"super\",\"equations\":2,\"dep\":2,\"rank\":1,\"D_used\":7,\"D_clauses\":7,\"W_elim\":11,\"W_exh\":232,\"exh_assignments\":128,\"combo_visits\":6,\"W\":250,\"reason\":\"ok\"}\n"
  "super JSON")

# Wrong CNF pairing rejects (exit 1, ok:false).
run_case(out err rc "${_super_cnf}" "${_prim_cert}")
expect_eq("${rc}" "1" "wrong-cnf exit code")
expect_contains("${out}" "\"ok\":false" "wrong-cnf ok:false")

# Tampered certs reject.
set(_tmp_cert "gf2_cli_tmp.cert")
file(READ "${_prim_cert}" _cert_text)
string(REPLACE "eq 0 prim 1" "eq 0 prim 0" _mutant "${_cert_text}")
file(WRITE "${_tmp_cert}" "${_mutant}")
run_case(out err rc "${_prim_cnf}" "${_tmp_cert}")
expect_eq("${rc}" "1" "flipped-rhs exit code")
expect_contains("${out}" "\"reason\":\"rhs mismatch vs forbidden parity\""
                "flipped-rhs reason")
string(SUBSTRING "${_cert_text}" 0 40 _truncated)
file(WRITE "${_tmp_cert}" "${_truncated}")
run_case(out err rc "${_prim_cnf}" "${_tmp_cert}")
expect_eq("${rc}" "1" "truncated exit code")
expect_contains("${out}" "\"ok\":false" "truncated ok:false")

# Empty cert file: cannot-read reason, exit 1 (CLI keys on ok).
file(WRITE "${_tmp_cert}" "")
run_case(out err rc "${_prim_cnf}" "${_tmp_cert}")
expect_eq("${rc}" "1" "empty-cert exit code")
expect_eq("${out}"
  "{\"ok\":false,\"refuted\":false,\"system\":\"\",\"equations\":0,\"dep\":0,\"rank\":0,\"D_used\":0,\"D_clauses\":0,\"W_elim\":0,\"W_exh\":0,\"exh_assignments\":0,\"combo_visits\":0,\"W\":0,\"reason\":\"cannot read cert file\"}\n"
  "empty-cert JSON")
file(REMOVE "${_tmp_cert}")

# Missing CNF file: cannot-read reason, exit 1.
run_case(out err rc "${DATA_DIR}/gf2_missing.cnf" "${_prim_cert}")
expect_eq("${rc}" "1" "missing-cnf exit code")
expect_contains("${out}" "\"reason\":\"cannot read CNF file\"" "missing-cnf reason")

# Usage: exit 2, exact usage line.
run_case(out err rc)
expect_eq("${rc}" "2" "usage exit code")
expect_eq("${err}" "usage: gf2_dep_check <cnf> <gf2dep-cert>\n" "usage stderr")

message(STATUS "gf2_cli: all cases passed")
