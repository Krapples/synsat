# check_proof_cli.cmake - Phase 12 CLI gate: synsat --check-proof
# standalone JSON verdicts (DRUP/LRUP text/LRUP binary valid +
# tampered, usage/io exits, --diagnose refusal, alias inertness)
# and --certified/--require-proof recording + fence + print-config
# behavior reachable in the sequential cfull branches (subset of
# tests/solver_cli.cmake R4a/R1 sections; competitive/cubes
# certified paths stay deferred exit-2 here, Phase 11). Registered
# in both build modes (the dispatch TUs compile into the exe).
if(NOT EXE)
  message(FATAL_ERROR "EXE not set")
endif()
if(NOT PHP_CNF)
  message(FATAL_ERROR "PHP_CNF not set")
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

function(expect_contains haystack needle what)
  string(FIND "${haystack}" "${needle}" _pos)
  if(_pos EQUAL -1)
    message(FATAL_ERROR "${what}: [${haystack}] lacks [${needle}]")
  endif()
endfunction()

function(expect_not_contains haystack needle what)
  string(FIND "${haystack}" "${needle}" _pos)
  if(NOT _pos EQUAL -1)
    message(FATAL_ERROR "${what}: [${haystack}] unexpectedly contains [${needle}]")
  endif()
endfunction()

set(_tiny "${WORK_DIR}/check_proof_cli_tiny.cnf")
file(WRITE "${_tiny}" "p cnf 2 4\n1 2 0\n1 -2 0\n-1 2 0\n-1 -2 0\n")
set(_sat "${WORK_DIR}/check_proof_cli_sat.cnf")
file(WRITE "${_sat}" "p cnf 2 2\n1 2 0\n-1 0\n")

# --- generate proofs with the C solver, verify via --check-proof ---
foreach(fmt proof lrup lrup-binary)
  if(fmt STREQUAL "proof")
    set(_pfile "${WORK_DIR}/check_proof_cli.drup")
    set(_want_format "drup")
  elseif(fmt STREQUAL "lrup")
    set(_pfile "${WORK_DIR}/check_proof_cli.lrup")
    set(_want_format "lrup")
  else()
    set(_pfile "${WORK_DIR}/check_proof_cli.lratb")
    set(_want_format "lrup-binary")
  endif()
  if(EXISTS "${_pfile}")
    file(REMOVE "${_pfile}")
  endif()
  run_case(out err rc ${EXE} --${fmt} "${_pfile}" "${PHP_CNF}")
  expect_eq("${rc}" "20" "generate ${fmt} exit code")
  run_case(out err rc ${EXE} --check-proof "${PHP_CNF}" "${_pfile}")
  expect_eq("${rc}" "0" "check-proof ${fmt} exit code")
  expect_contains("${out}" "\"verified\":true" "check-proof ${fmt} verified")
  expect_contains("${out}" "\"format\":\"${_want_format}\"" "check-proof ${fmt} format")
  expect_contains("${out}" "\"ok\":true" "check-proof ${fmt} ok")
  expect_contains("${out}" "\"refuted\":true" "check-proof ${fmt} refuted")

  # Tampered copy rejects with exit 1 and verified:false.
  set(_tamper "${WORK_DIR}/check_proof_cli_tampered.${fmt}")
  file(READ "${_pfile}" _bytes)
  file(WRITE "${_tamper}" "${_bytes}999999 0\n")
  run_case(out err rc ${EXE} --check-proof "${PHP_CNF}" "${_tamper}")
  expect_eq("${rc}" "1" "check-proof tampered ${fmt} exit code")
  expect_contains("${out}" "\"verified\":false" "check-proof tampered ${fmt} verdict")
endforeach()

# Empty proof rejects (exit 1).
set(_empty "${WORK_DIR}/check_proof_cli_empty.proof")
file(WRITE "${_empty}" "")
run_case(out err rc ${EXE} --check-proof "${PHP_CNF}" "${_empty}")
expect_eq("${rc}" "1" "check-proof empty exit code")
expect_contains("${out}" "\"verified\":false" "check-proof empty verdict")

# Usage / io errors exit 2 with upstream lines.
run_case(out err rc ${EXE} --check-proof "${PHP_CNF}")
expect_eq("${rc}" "2" "check-proof missing proof arg exit code")
expect_contains("${err}" "usage: synsat --check-proof" "check-proof usage line")
run_case(out err rc ${EXE} --check-proof "${PHP_CNF}" "${WORK_DIR}/no_such_proof")
expect_eq("${rc}" "2" "check-proof missing proof exit code")
expect_contains("${err}" "cannot open proof:" "check-proof missing proof line")
run_case(out err rc ${EXE} --check-proof "${WORK_DIR}/no_such_cnf" "${_empty}")
expect_eq("${rc}" "2" "check-proof missing cnf exit code")
expect_contains("${err}" "cannot open CNF:" "check-proof missing cnf line")
run_case(out err rc ${EXE} --diagnose --check-proof "${PHP_CNF}" "${_empty}")
expect_eq("${rc}" "2" "diagnose+check-proof exit code")
expect_contains("${err}" "--diagnose cannot be combined with --check-proof"
              "diagnose+check-proof line")

# --require-proof is inert in --check-proof mode (parsed, no effect).
run_case(out err rc ${EXE} --require-proof --check-proof "${PHP_CNF}"
         "${WORK_DIR}/check_proof_cli.drup")
expect_eq("${rc}" "0" "check-proof alias-inert exit code")
expect_contains("${out}" "\"verified\":true" "check-proof alias-inert verdict")

# --proof paired with --check-proof is parsed but inert upstream:
# the check runs, the named output is NOT written.
set(_ignored_out "${WORK_DIR}/check_proof_cli_ignored.drup")
if(EXISTS "${_ignored_out}")
  file(REMOVE "${_ignored_out}")
endif()
run_case(out err rc ${EXE} --proof "${_ignored_out}" --check-proof "${PHP_CNF}"
         "${WORK_DIR}/check_proof_cli.drup")
expect_eq("${rc}" "0" "check-proof+proof exit code")
if(EXISTS "${_ignored_out}")
  message(FATAL_ERROR "check-proof mode wrote the --proof output (upstream inert)")
endif()

# Positional order: files before the flag also dispatch.
run_case(out err rc ${EXE} "${PHP_CNF}" "${WORK_DIR}/check_proof_cli.lrup"
         --check-proof)
expect_eq("${rc}" "0" "check-proof trailing-flag exit code")
expect_contains("${out}" "\"verified\":true" "check-proof trailing-flag verdict")

# --- --certified / --require-proof on tiny UNSAT (file-less DRUP) ---
run_case(out err rc ${EXE} --require-proof --stats-json "${_tiny}")
expect_eq("${rc}" "20" "require-proof tiny exit code")
expect_contains("${out}" "s UNSATISFIABLE" "require-proof tiny verdict")
expect_contains("${err}" "\"certified\":true" "require-proof certified key")
expect_contains("${err}" "\"require_proof\":true" "require-proof key")
expect_contains("${err}" "\"trust_tier\":\"proof-backed\"" "require-proof tier")
expect_contains("${err}" "\"proof_recorded\":true" "require-proof recorded")
expect_contains("${err}" "\"proof_emitted\":false" "require-proof emitted")
expect_not_contains("${err}" "\"require_proof_demoted\":true" "require-proof demoted")
expect_not_contains("${out}" "c UNVERIFIED:" "require-proof unverified line")

run_case(out err rc ${EXE} --certified --stats-json "${_tiny}")
expect_eq("${rc}" "20" "certified tiny exit code")
expect_contains("${err}" "\"certified\":true" "certified key")
expect_contains("${err}" "\"require_proof\":false" "certified-only require_proof key")
expect_contains("${err}" "\"proof_recorded\":true" "certified recorded")

# Repeated / order-free spellings are idempotent.
run_case(out err rc ${EXE} --require-proof --require-proof --certified
         --stats-json "${_tiny}")
expect_eq("${rc}" "20" "both-spellings exit code")
expect_contains("${err}" "\"certified\":true" "both-spellings certified")
expect_contains("${err}" "\"require_proof\":true" "both-spellings require_proof")

# --certified with an explicit LRUP file emits + round-trips.
set(_cert_lrup "${WORK_DIR}/check_proof_cli_cert.lrup")
if(EXISTS "${_cert_lrup}")
  file(REMOVE "${_cert_lrup}")
endif()
run_case(out err rc ${EXE} --certified --lrup "${_cert_lrup}" --stats-json "${_tiny}")
expect_eq("${rc}" "20" "certified+lrup exit code")
expect_contains("${err}" "\"proof_emitted\":true" "certified+lrup emitted")
if(NOT EXISTS "${_cert_lrup}")
  message(FATAL_ERROR "certified+lrup wrote no proof file")
endif()
run_case(out err rc ${EXE} --check-proof "${_tiny}" "${_cert_lrup}")
expect_eq("${rc}" "0" "certified+lrup check-proof exit code")

# SAT: complete model proof-backed; --no-model stays unverified
# exit 10 by design (no demotion on SAT).
run_case(out err rc ${EXE} --require-proof --stats-json "${_sat}")
expect_eq("${rc}" "10" "require-proof SAT exit code")
expect_contains("${err}" "\"trust_tier\":\"proof-backed\"" "require-proof SAT tier")
expect_contains("${err}" "\"model_emitted\":true" "require-proof SAT model")
run_case(out err rc ${EXE} --require-proof --no-model --stats-json "${_sat}")
expect_eq("${rc}" "10" "require-proof SAT --no-model exit code")
expect_contains("${err}" "\"trust_tier\":\"unverified\"" "require-proof SAT --no-model tier")
expect_contains("${err}" "\"model_emitted\":false" "require-proof SAT --no-model model")
expect_not_contains("${err}" "\"require_proof_demoted\":true" "SAT --no-model demoted")
expect_contains("${out}" "c UNVERIFIED:" "SAT --no-model unverified line")

# Cap UNKNOWN stays compliant (no demoted key, no UNVERIFIED line).
run_case(out err rc ${EXE} --conflicts 1 --require-proof --stats-json "${PHP_CNF}")
expect_eq("${rc}" "0" "require-proof cap exit code")
expect_contains("${out}" "s UNKNOWN" "require-proof cap verdict")
expect_contains("${err}" "\"trust_tier\":\"unknown\"" "require-proof cap tier")
expect_not_contains("${err}" "\"require_proof_demoted\":true" "cap demoted")
expect_not_contains("${out}" "c UNVERIFIED:" "cap unverified line")

# --- fences under --certified (stderr prefix + transform_applied) ---
foreach(transform_flag --feature-transform --binary-factor --symmetry)
  run_case(out err rc ${EXE} ${transform_flag} --certified --stats-json "${_tiny}")
  expect_eq("${rc}" "20" "certified fence ${transform_flag} exit code")
  expect_contains("${err}" "c certified: ${transform_flag}" "certified fence line")
  expect_contains("${err}" "\"transform_applied\":false" "certified fence applied")
  expect_contains("${err}" "\"trust_tier\":\"proof-backed\"" "certified fence tier")
  expect_not_contains("${out}" "c UNVERIFIED:" "certified fence unverified")
endforeach()
# Proof-file-only fence keeps the proof-backed prefix.
run_case(out err rc ${EXE} --feature-transform --lrup
         "${WORK_DIR}/check_proof_cli_fence.lrup" "${_tiny}")
expect_eq("${rc}" "20" "proof fence exit code")
expect_contains("${err}" "c proof-backed: --feature-transform fenced off"
              "proof fence line")

# --- --print-config keys ---
run_case(out err rc ${EXE} --require-proof --print-config "${_tiny}")
expect_eq("${rc}" "0" "print-config require-proof exit code")
expect_contains("${out}" "certified=true" "print-config certified")
expect_contains("${out}" "require_proof=true" "print-config require_proof")
expect_contains("${out}" "trust_tier_required=proof-backed" "print-config tier req")
run_case(out err rc ${EXE} --print-config "${_tiny}")
expect_eq("${rc}" "0" "print-config default exit code")
expect_contains("${out}" "certified=false" "print-config default certified")
expect_contains("${out}" "require_proof=false" "print-config default require_proof")
expect_contains("${out}" "trust_tier_required=any" "print-config default tier req")

# --- xor-gauss prim builder under the alias (solver_cli R4a shape) ---
set(_xor_cnf "${WORK_DIR}/check_proof_cli_xor.cnf")
file(WRITE "${_xor_cnf}" "p cnf 2 4\n1 -2 0\n-1 2 0\n1 2 0\n-1 -2 0\n")
set(_xor_proof "${WORK_DIR}/check_proof_cli_xor.lrup")
if(EXISTS "${_xor_proof}")
  file(REMOVE "${_xor_proof}")
endif()
run_case(out err rc ${EXE} --xor-gauss --require-proof --lrup "${_xor_proof}"
         --stats-json "${_xor_cnf}")
expect_eq("${rc}" "20" "xor-gauss require-proof exit code")
expect_contains("${err}" "\"trust_tier\":\"proof-backed\"" "xor-gauss tier")
expect_contains("${err}" "\"proof_emitted\":true" "xor-gauss emitted")
if(NOT EXISTS "${_xor_proof}")
  message(FATAL_ERROR "xor-gauss require-proof wrote no proof file")
endif()
run_case(out err rc ${EXE} --check-proof "${_xor_cnf}" "${_xor_proof}")
expect_eq("${rc}" "0" "xor-gauss proof check-proof exit code")

# Competitive+certified (Phase 11A): the race UNSAT is discarded and
# re-solved sequentially with proof recording (method-agnostic
# discard), so the verdict is proof-backed exit 20. Cubes+certified
# (Phase 11b): --cubes without --cube-lrup is fenced off and the
# sequential proof-recording solve answers proof-backed exit 20.
run_case(out err rc ${EXE} --competitive --certified "${_tiny}" --stats-json)
expect_eq("${rc}" "20" "competitive+certified exit code")
expect_contains("${err}" "\"trust_tier\":\"proof-backed\""
                "competitive+certified tier")
run_case(out err rc ${EXE} --cubes 2 --certified "${_tiny}" --stats-json)
expect_eq("${rc}" "20" "cubes+certified fenced exit code")
expect_contains("${err}"
                "c certified: --cubes without --cube-lrup fenced off"
                "cubes+certified fence text")
expect_contains("${err}" "\"trust_tier\":\"proof-backed\""
                "cubes+certified tier")

file(REMOVE "${_tiny}" "${_sat}" "${_empty}" "${_xor_cnf}" "${_xor_proof}"
             "${_cert_lrup}")
message(STATUS "check_proof_cli: all cases passed")
