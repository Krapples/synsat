# cs_bundle_k8.cmake - SYN-3 bundle k8 parity gate (plan 3.12):
# synsat_synth_c --start 8 --max 8 --no-cegar --cubes 0 --seed 0
# --lrup-prefix unsat8 --check-proofs -> UNSAT, proof_checked:true,
# variables 995 / clauses 21559, encoding CNF SHA-256 pin (Release),
# standalone CF lrup_check_cf on unsat8.k8.cnf + unsat8.k8.lrat exit 0
# with clauses:21559, corrupt-proof control rejected. Also the DRUP
# prefix variant checked by the CF drup_check_cf. Port of section 3 of
# tests/synthesis_bundle.cmake to the C executables.
#
# Variables: EXE, LRUP_CHECK, optional DRUP_CHECK, SOURCE_DIR,
# optional BUILD_TYPE (hash pin enforced when unset or Release).

if(NOT DEFINED EXE OR NOT DEFINED SOURCE_DIR OR NOT DEFINED LRUP_CHECK)
  message(FATAL_ERROR "cs_bundle_k8: EXE, SOURCE_DIR and LRUP_CHECK required")
endif()
set(work "${CMAKE_CURRENT_BINARY_DIR}/cs_bundle_k8")
file(REMOVE_RECURSE "${work}")
file(MAKE_DIRECTORY "${work}")
set(instance "${SOURCE_DIR}/examples/synthesis_bundle/parity4.table")
if(NOT EXISTS "${instance}")
  message(FATAL_ERROR "cs_bundle_k8: instance not found: ${instance}")
endif()

set(k8_vars 995)
set(k8_clauses 21559)
set(k8_cnf_sha256 "3d1aa3273f478a783422b516a474978d7716bf95545a54d1a1b62769593119cc")
set(encoding_args --no-cegar --cubes 0 --seed 0)

function(k8_run_ok label out_var)
  execute_process(COMMAND ${ARGN}
                  RESULT_VARIABLE _rc
                  OUTPUT_VARIABLE _out
                  ERROR_VARIABLE _err)
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "${label}: exit ${_rc}\n${_out}${_err}")
  endif()
  set(${out_var} "${_out}" PARENT_SCOPE)
endfunction()

function(k8_line_with output needle out_var)
  string(REPLACE "\n" ";" _lines "${output}")
  set(_found "")
  foreach(_line IN LISTS _lines)
    if(_found STREQUAL "")
      string(FIND "${_line}" "${needle}" _at)
      if(NOT _at EQUAL -1)
        set(_found "${_line}")
      endif()
    endif()
  endforeach()
  if(_found STREQUAL "")
    message(FATAL_ERROR "cs_bundle_k8: line containing ${needle} not found in:\n${output}")
  endif()
  set(${out_var} "${_found}" PARENT_SCOPE)
endfunction()

function(k8_require_eq label actual expected)
  if(NOT "${actual}" STREQUAL "${expected}")
    message(FATAL_ERROR "cs_bundle_k8: ${label}: expected '${expected}', got '${actual}'")
  endif()
endfunction()

# --- k8 UNSAT with LRUP, checked in-CLI and standalone ---
set(unsat_prefix "${work}/unsat8")
set(unsat_cnf "${unsat_prefix}.k8.cnf")
set(unsat_lrat "${unsat_prefix}.k8.lrat")
k8_run_ok("k8 lrup search" unsat_out
  "${EXE}" --n 4 --table-file "${instance}"
  --start 8 --max 8 ${encoding_args}
  --lrup-prefix "${unsat_prefix}" --check-proofs)
k8_line_with("${unsat_out}" "\"k\":8," unsat_budget)
string(JSON unsat_status GET "${unsat_budget}" status)
k8_require_eq("k8 status" "${unsat_status}" "UNSAT")
string(JSON unsat_vars GET "${unsat_budget}" variables)
k8_require_eq("k8 variables" "${unsat_vars}" "${k8_vars}")
string(JSON unsat_clauses GET "${unsat_budget}" clauses)
k8_require_eq("k8 clauses" "${unsat_clauses}" "${k8_clauses}")
string(JSON unsat_checked GET "${unsat_budget}" proof_checked)
if(NOT unsat_checked)
  message(FATAL_ERROR "cs_bundle_k8: k8 run did not report proof_checked:true")
endif()
string(FIND "${unsat_budget}" "\"proof_lrat\":\"" _at)
if(_at EQUAL -1 OR NOT EXISTS "${unsat_cnf}" OR NOT EXISTS "${unsat_lrat}")
  message(FATAL_ERROR "cs_bundle_k8: missing k8 proof artifacts\n${unsat_budget}")
endif()
k8_line_with("${unsat_out}" "\"final\":\"UNSAT_WITHIN_RANGE\"" unsat_final)
string(JSON unsat_tier GET "${unsat_final}" trust_tier)
k8_require_eq("k8 final trust_tier" "${unsat_tier}" "proof-backed")

# Encoding-identity hash pin (Release/non-sanitizer builds only, as in
# the C++ bundle script).
if(NOT DEFINED BUILD_TYPE OR BUILD_TYPE STREQUAL "" OR BUILD_TYPE STREQUAL "Release")
  file(SHA256 "${unsat_cnf}" cnf_sha256)
  k8_require_eq("k8 CNF SHA-256 (encoding identity)" "${cnf_sha256}" "${k8_cnf_sha256}")
else()
  message(STATUS "cs_bundle_k8: CNF hash pin skipped for ${BUILD_TYPE} build")
endif()

k8_run_ok("lrup_check_cf k8 proof" lrup_out "${LRUP_CHECK}" "${unsat_cnf}" "${unsat_lrat}")
k8_line_with("${lrup_out}" "\"ok\"" lrup_line)
string(JSON lrup_ok GET "${lrup_line}" ok)
if(NOT lrup_ok)
  message(FATAL_ERROR "cs_bundle_k8: lrup_check_cf did not accept the k8 proof")
endif()
string(JSON lrup_refuted GET "${lrup_line}" refuted)
if(NOT lrup_refuted)
  message(FATAL_ERROR "cs_bundle_k8: lrup_check_cf did not refute from the k8 proof")
endif()
string(JSON lrup_clauses GET "${lrup_line}" clauses)
k8_require_eq("lrup_check_cf clauses" "${lrup_clauses}" "${k8_clauses}")
message(STATUS "cs_bundle_k8: standalone lrup_check_cf accepts k8 LRUP (clauses ${lrup_clauses})")

# Corrupt control: flip the first proof byte; the checker must reject.
file(READ "${unsat_lrat}" proof_first LIMIT 1)
if(proof_first STREQUAL "9")
  set(corrupt_first "8")
else()
  set(corrupt_first "9")
endif()
file(READ "${unsat_lrat}" proof_rest OFFSET 1)
set(corrupt_lrat "${work}/unsat8-corrupt.k8.lrat")
file(WRITE "${corrupt_lrat}" "${corrupt_first}${proof_rest}")
execute_process(COMMAND "${LRUP_CHECK}" "${unsat_cnf}" "${corrupt_lrat}"
                RESULT_VARIABLE corrupt_rc
                OUTPUT_VARIABLE corrupt_out
                ERROR_VARIABLE corrupt_err)
if(corrupt_rc EQUAL 0)
  message(FATAL_ERROR "cs_bundle_k8: lrup_check_cf accepted a corrupted proof\n${corrupt_out}${corrupt_err}")
endif()
string(FIND "${corrupt_out}" "\"ok\":false" corrupt_at)
if(corrupt_at EQUAL -1)
  message(FATAL_ERROR "cs_bundle_k8: corrupted-proof check did not report ok:false\n${corrupt_out}${corrupt_err}")
endif()
message(STATUS "cs_bundle_k8: corrupted proof rejected")

# --- DRUP variant: same CNF identity, CF drup checker accepts ---
if(DEFINED DRUP_CHECK AND NOT "${DRUP_CHECK}" STREQUAL "")
  set(drup_prefix "${work}/unsat8d")
  k8_run_ok("k8 drup search" drup_out
    "${EXE}" --n 4 --table-file "${instance}"
    --start 8 --max 8 ${encoding_args}
    --proof-prefix "${drup_prefix}" --check-proofs)
  k8_line_with("${drup_out}" "\"k\":8," drup_budget)
  string(JSON drup_checked GET "${drup_budget}" proof_checked)
  if(NOT drup_checked)
    message(FATAL_ERROR "cs_bundle_k8: DRUP k8 run did not report proof_checked:true")
  endif()
  if(NOT EXISTS "${drup_prefix}.k8.cnf" OR NOT EXISTS "${drup_prefix}.k8.drup")
    message(FATAL_ERROR "cs_bundle_k8: missing DRUP k8 artifacts\n${drup_budget}")
  endif()
  if(NOT DEFINED BUILD_TYPE OR BUILD_TYPE STREQUAL "" OR BUILD_TYPE STREQUAL "Release")
    file(SHA256 "${drup_prefix}.k8.cnf" drup_cnf_sha256)
    k8_require_eq("k8 DRUP CNF SHA-256" "${drup_cnf_sha256}" "${k8_cnf_sha256}")
  endif()
  k8_run_ok("drup_check_cf k8 proof" drup_check_out
    "${DRUP_CHECK}" "${drup_prefix}.k8.cnf" "${drup_prefix}.k8.drup")
  string(FIND "${drup_check_out}" "\"ok\":true" _at)
  if(_at EQUAL -1)
    message(FATAL_ERROR "cs_bundle_k8: drup_check_cf did not accept the k8 DRUP proof\n${drup_check_out}")
  endif()
  message(STATUS "cs_bundle_k8: standalone drup_check_cf accepts k8 DRUP")
endif()

message(STATUS "cs_bundle_k8: PASS (k8 UNSAT proof_checked, 995/21559, hash pin, standalone CF checkers, corrupt rejected)")
