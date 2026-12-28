# Solver CLI end-to-end script test (tiny CNF/CNF-feature probes run
# against the synsat binary plus the standalone lrup_check).
#
# Split registration: the ctest entries pass -DSUBTEST=<name> to run a
# single section under its own TIMEOUT, so an ASan Debug timeout is
# attributable to one workload instead of the whole 2000-line script
# (the former single test_solver_cli timed out variably at its 120 s cap
# on GitHub ASan+UBSan). This follows the tests/synthesis_bundle.cmake
# pattern: with SUBTEST unset every section runs below in the original
# order, exactly as the former single test did; an unknown SUBTEST is
# rejected. Section bodies are unchanged either way; the only new lines
# are this header, the SUBTEST/work-dir setup, the common single-section
# setup after the two helper functions, and the guarding if()/endif()
# pairs. Artifact paths run through ${cli_work}: the all-sections form
# keeps the original ${CMAKE_CURRENT_BINARY_DIR} root, while a named
# subtest uses ${CMAKE_CURRENT_BINARY_DIR}/solver_cli_<name>, so split
# entries are parallel-safe (ctest --parallel on CI) and cannot clobber
# each other's proof/input files.
#
# Variables: SOLVER, LRUP_CHECK, optional SYNSAT_WITH_XZ, optional
# SUBTEST (basic|fence|verdict|lanes|conflicts|phases|kwrapper|diagnose|
# retain|gf2|dense).

set(cli_section "")
if(DEFINED SUBTEST AND NOT "${SUBTEST}" STREQUAL "")
  set(cli_section "${SUBTEST}")
  if(NOT cli_section MATCHES "^(basic|fence|verdict|lanes|conflicts|phases|kwrapper|diagnose|retain|gf2|dense)$")
    message(FATAL_ERROR "solver_cli: unknown SUBTEST '${SUBTEST}' (expected basic, fence, verdict, lanes, conflicts, phases, kwrapper, diagnose, retain, gf2, or dense)")
  endif()
endif()
if(cli_section STREQUAL "")
  set(cli_work "${CMAKE_CURRENT_BINARY_DIR}")
else()
  set(cli_work "${CMAKE_CURRENT_BINARY_DIR}/solver_cli_${cli_section}")
endif()
file(MAKE_DIRECTORY "${cli_work}")

set(input "${cli_work}/solver_cli_input.cnf")
set(cnf "p cnf 1 2\n1 0\n-1 0\n")
file(WRITE "${input}" "${cnf}")

function(expect_usage_error)
  execute_process(COMMAND "${SOLVER}" ${ARGN} "${input}"
                  RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
  if(NOT status STREQUAL "2")
    message(FATAL_ERROR "Expected usage error for ${ARGN}, got ${status}\n${output}${error}")
  endif()
endfunction()

# Race-winner normalization for kill-switch stdout identity checks:
# at --competitive-threads 1 the winner on tiny formulas is still
# timing-dependent (seqbest-cdcl vs the 2-sat specialist both solve
# instantly; observed flipping on Linux), and stdout embeds the winner
# name ("competitive search method <name> recorded...") and, for SAT,
# the winner's model line. Normalize both tokens before comparing.
function(normalize_race_stdout out_var text)
  string(REGEX REPLACE "competitive search method [A-Za-z0-9_-]+"
         "competitive search method <WINNER>" normalized "${text}")
  string(REGEX REPLACE "(^|\n)v [^\n]*" "\\1v <MODEL>" normalized "${normalized}")
  set(${out_var} "${normalized}" PARENT_SCOPE)
endfunction()

# Common single-section setup: inputs/paths that more than one section
# uses but that the original script created inside an early section
# (sat_input in the basic section, verdict_xor_input in the verdict
# section, phases_ok in the phases section, bogus_kissat/beside_kissat
# in the lanes section). Defining them here with the same paths and
# bytes makes every named subtest self-contained; in the all-sections
# run the original in-section definitions below simply rewrite the same
# files, so observable behavior is unchanged.
set(sat_input "${cli_work}/solver_cli_sat.cnf")
file(WRITE "${sat_input}" "p cnf 2 2\n1 2 0\n-1 0\n")
set(verdict_xor_input "${cli_work}/solver_cli_verdict_xor.cnf")
file(WRITE "${verdict_xor_input}" "p cnf 2 4\n1 -2 0\n-1 2 0\n1 2 0\n-1 -2 0\n")
set(phases_ok "${cli_work}/solver_cli_phases_ok.txt")
file(WRITE "${phases_ok}" "c seeded\nv -1 -2 3 4 0\n")
set(bogus_kissat "${cli_work}/no-kissat-here/kissat.exe")
get_filename_component(cli_solver_dir "${SOLVER}" DIRECTORY)
set(beside_kissat "")
foreach(cli_kissat_name kissat.exe kissat)
  if(EXISTS "${cli_solver_dir}/${cli_kissat_name}")
    set(beside_kissat "${cli_solver_dir}/${cli_kissat_name}")
  endif()
endforeach()

if(cli_section STREQUAL "" OR cli_section STREQUAL "basic")
foreach(option --reduce-interval --reduce-increment --inprocess-interval)
  expect_usage_error("${option}" -1)
  expect_usage_error("${option}" 12junk)
  expect_usage_error("${option}" 18446744073709551616)
endforeach()
foreach(option --proof --lrup --lrup-binary)
  expect_usage_error("${option}" "${input}")
  file(READ "${input}" after)
  if(NOT after STREQUAL cnf)
    message(FATAL_ERROR "${option} overwrote its input")
  endif()
endforeach()

set(proof "${cli_work}/solver_cli_competitive.lrup")
file(REMOVE "${proof}")
execute_process(COMMAND "${SOLVER}" --competitive --lrup "${proof}" "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT output MATCHES "s UNSATISFIABLE")
  message(FATAL_ERROR "Competitive search failed to certify the contradictory CNF\n${output}${error}")
endif()
execute_process(COMMAND "${LRUP_CHECK}" "${input}" "${proof}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0")
  message(FATAL_ERROR "Competitive LRUP proof failed against the original CNF\n${output}${error}")
endif()

# A2 verdict provenance: --stats-json carries trust_tier on every verdict.
# Plain sequential UNSAT with no proof recording (no proof flag, no
# --certified) is unverified and prints c UNVERIFIED on stdout; with
# --proof it is proof-backed with proof_emitted, and with --certified it
# stays proof-backed (internal recording: proof_recorded, not emitted).
# SAT with a complete model is proof-backed; --no-model SAT is unverified
# (no witness emitted). A competitive UNSAT accepted as-is (race records
# no proof) is unverified with a stdout marker, while --certified discards
# it and re-solves with proof recording, so the emitted tier is
# proof-backed even with no proof file. --strategy auto --certified
# behaves the same.
execute_process(COMMAND "${SOLVER}" --stats-json "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT error MATCHES "\"trust_tier\":\"unverified\""
   OR NOT error MATCHES "\"proof_recorded\":false"
   OR NOT error MATCHES "\"proof_emitted\":false"
   OR NOT output MATCHES "c UNVERIFIED:")
  message(FATAL_ERROR "plain UNSAT without recording not unverified\n${output}${error}")
endif()
set(plain_proof "${cli_work}/solver_cli_plain.drup")
file(REMOVE "${plain_proof}")
execute_process(COMMAND "${SOLVER}" --proof "${plain_proof}" --stats-json "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
   OR NOT error MATCHES "\"proof_recorded\":true"
   OR NOT error MATCHES "\"proof_emitted\":true"
   OR output MATCHES "c UNVERIFIED:"
   OR NOT EXISTS "${plain_proof}")
  message(FATAL_ERROR "plain UNSAT with --proof not proof-backed/emitted\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --certified --stats-json "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
   OR NOT error MATCHES "\"proof_recorded\":true"
   OR NOT error MATCHES "\"proof_emitted\":false")
  message(FATAL_ERROR "certified plain UNSAT not proof-backed\n${output}${error}")
endif()
# Proof timing wiring: a plain (non-competitive) UNSAT --lrup run with a
# non-trivial proof must report proof_record_ns > 0 in stats-json
# (Solver::set_proof_timing is enabled on the CLI proof paths; before
# that wiring the counter was a structural 0 on every CLI arm). PHP(6,5)
# generated here: 30 vars, 6 at-least-one clauses + 75 pairwise-binary
# clauses = 81 clauses; plain CDCL learns enough clauses that recorded
# time is reliably non-zero, and the LRUP proof must check.
set(php_timing_clauses "")
foreach(pigeon RANGE 1 6)
  set(php_clause "")
  foreach(hole RANGE 1 5)
    math(EXPR php_var "(${pigeon} - 1) * 5 + ${hole}")
    string(APPEND php_clause "${php_var} ")
  endforeach()
  string(APPEND php_timing_clauses "${php_clause}0\n")
endforeach()
foreach(hole RANGE 1 5)
  foreach(pigeon_a RANGE 1 6)
    foreach(pigeon_b RANGE 1 6)
      if(pigeon_b GREATER pigeon_a)
        math(EXPR php_var_a "(${pigeon_a} - 1) * 5 + ${hole}")
        math(EXPR php_var_b "(${pigeon_b} - 1) * 5 + ${hole}")
        string(APPEND php_timing_clauses "-${php_var_a} -${php_var_b} 0\n")
      endif()
    endforeach()
  endforeach()
endforeach()
set(php_timing_input "${cli_work}/solver_cli_php65.cnf")
file(WRITE "${php_timing_input}" "p cnf 30 81\n${php_timing_clauses}")
set(php_timing_proof "${cli_work}/solver_cli_php65.lrup")
file(REMOVE "${php_timing_proof}")
execute_process(COMMAND "${SOLVER}" --lrup "${php_timing_proof}" --stats-json "${php_timing_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT output MATCHES "s UNSATISFIABLE"
   OR NOT error MATCHES "\"proof_recorded\":true"
   OR NOT error MATCHES "\"proof_record_ns\":[1-9][0-9]*"
   OR NOT EXISTS "${php_timing_proof}")
  message(FATAL_ERROR "plain UNSAT --lrup proof_record_ns not >0\n${output}${error}")
endif()
execute_process(COMMAND "${LRUP_CHECK}" "${php_timing_input}" "${php_timing_proof}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0")
  message(FATAL_ERROR "PHP(6,5) LRUP proof failed to check\n${output}${error}")
endif()
set(sat_input "${cli_work}/solver_cli_sat.cnf")
file(WRITE "${sat_input}" "p cnf 2 2\n1 2 0\n-1 0\n")
execute_process(COMMAND "${SOLVER}" --stats-json "${sat_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "10" OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
   OR NOT error MATCHES "\"model_emitted\":true")
  message(FATAL_ERROR "tiny SAT trust_tier not proof-backed\n${output}${error}")
endif()
# Encoding summary (enc_*): the plain tiny SAT above (one binary + one
# unit clause over 2 declared vars) must carry the full enc_* key set.
execute_process(COMMAND "${SOLVER}" --stats-json "${sat_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "10"
   OR NOT error MATCHES "\"enc_vars\":2"
   OR NOT error MATCHES "\"enc_clauses\":2"
   OR NOT error MATCHES "\"enc_lits\":3"
   OR NOT error MATCHES "\"enc_len1\":1"
   OR NOT error MATCHES "\"enc_len2\":1"
   OR NOT error MATCHES "\"enc_len3\":0"
   OR NOT error MATCHES "\"enc_len4_7\":0"
   OR NOT error MATCHES "\"enc_len8plus\":0"
   OR NOT error MATCHES "\"enc_maxlen\":2"
   OR NOT error MATCHES "\"enc_frac_binary\":0.5")
  message(FATAL_ERROR "tiny SAT enc_* encoding summary missing/wrong\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --no-model --stats-json "${sat_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "10" OR NOT error MATCHES "\"trust_tier\":\"unverified\""
   OR NOT error MATCHES "\"model_emitted\":false"
   OR NOT output MATCHES "c UNVERIFIED:")
  message(FATAL_ERROR "--no-model SAT trust_tier not unverified\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --competitive --stats-json "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT error MATCHES "\"trust_tier\":\"unverified\""
   OR NOT output MATCHES "c UNVERIFIED:")
  message(FATAL_ERROR "uncertified competitive UNSAT trust_tier not unverified\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --cubes 2 --stats-json "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT error MATCHES "\"trust_tier\":\"unverified\""
   OR NOT output MATCHES "c UNVERIFIED:")
  message(FATAL_ERROR "cubes without --cube-lrup not unverified\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --competitive --certified --stats-json "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT error MATCHES "\"trust_tier\":\"proof-backed\"")
  message(FATAL_ERROR "certified competitive UNSAT trust_tier not proof-backed\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --strategy auto --certified --stats-json "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT error MATCHES "\"trust_tier\":\"proof-backed\"")
  message(FATAL_ERROR "certified strategy-auto UNSAT trust_tier not proof-backed\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --feature-transform --certified --stats-json "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT error MATCHES "\"trust_tier\":\"proof-backed\"")
  message(FATAL_ERROR "certified feature-transform (fenced) trust_tier not proof-backed\n${output}${error}")
endif()

# R4a --require-proof alias (exact alias of --certified, same internal
# bool, plus reporting-only require_proof key): UNSAT-only guarantee.
# Exit 20 under the alias implies trust_tier proof-backed (demote guard
# at verdict assembly: an UNSAT without a proof-backed tier would be
# reported UNKNOWN/exit 0 with require_proof_demoted:true); SAT stays
# exit 10, proof-backed iff a complete model is emitted (--no-model SAT
# deliberately stays unverified). No new exit codes. Cases pin
# certified:true + require_proof:true and the ABSENCE of the demoted key
# (guard dormant on these paths) on every solved case below.
execute_process(COMMAND "${SOLVER}" --require-proof --stats-json "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT output MATCHES "s UNSATISFIABLE"
   OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
   OR NOT error MATCHES "\"certified\":true"
   OR NOT error MATCHES "\"require_proof\":true"
   OR NOT error MATCHES "\"proof_recorded\":true"
   OR NOT error MATCHES "\"proof_emitted\":false"
   OR NOT error MATCHES "\"transform_applied\":false"
   OR error MATCHES "\"require_proof_demoted\":true"
   OR output MATCHES "c UNVERIFIED:")
  message(FATAL_ERROR "R4a tiny UNSAT --require-proof not proof-backed/undemoted\n${output}${error}")
endif()
# Alias is idempotent and order-free with --certified (either spelling
# sets certified; require_proof records the alias spelling was given).
foreach(r4a_both_order "certified_first" "require_first")
  if(r4a_both_order STREQUAL "certified_first")
    set(r4a_both_args --certified --require-proof)
  else()
    set(r4a_both_args --require-proof --certified)
  endif()
  execute_process(COMMAND "${SOLVER}" ${r4a_both_args} --stats-json "${input}"
                  RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
  if(NOT status STREQUAL "20" OR NOT error MATCHES "\"certified\":true"
     OR NOT error MATCHES "\"require_proof\":true")
    message(FATAL_ERROR "R4a both-spellings order ${r4a_both_order} not certified+require_proof\n${output}${error}")
  endif()
endforeach()
execute_process(COMMAND "${SOLVER}" --require-proof --require-proof --stats-json "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT error MATCHES "\"require_proof\":true")
  message(FATAL_ERROR "R4a repeated --require-proof not idempotent\n${output}${error}")
endif()
# Proof-file pairings: recording + emission as today; emitted proof
# round-trips through --check-proof against the original CNF.
set(r4a_proof_idx 0)
foreach(r4a_proof_flag --lrup --proof --lrup-binary)
  math(EXPR r4a_proof_idx "${r4a_proof_idx} + 1")
  set(r4a_proof "${cli_work}/solver_cli_r4a_${r4a_proof_idx}.proof")
  file(REMOVE "${r4a_proof}")
  execute_process(COMMAND "${SOLVER}" --require-proof "${r4a_proof_flag}" "${r4a_proof}" --stats-json "${input}"
                  RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
  if(NOT status STREQUAL "20" OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
     OR NOT error MATCHES "\"require_proof\":true"
     OR NOT error MATCHES "\"proof_emitted\":true"
     OR error MATCHES "\"require_proof_demoted\":true"
     OR output MATCHES "c UNVERIFIED:" OR NOT EXISTS "${r4a_proof}")
    message(FATAL_ERROR "R4a --require-proof ${r4a_proof_flag} not proof-backed/emitted\n${output}${error}")
  endif()
  file(SIZE "${r4a_proof}" r4a_proof_size)
  if(r4a_proof_size EQUAL 0)
    message(FATAL_ERROR "R4a --require-proof ${r4a_proof_flag} emitted an empty proof\n${output}${error}")
  endif()
  execute_process(COMMAND "${SOLVER}" --check-proof "${input}" "${r4a_proof}"
                  RESULT_VARIABLE check_status OUTPUT_VARIABLE check_output ERROR_VARIABLE check_error)
  if(NOT check_status STREQUAL "0")
    message(FATAL_ERROR "R4a --require-proof ${r4a_proof_flag} proof rejected by --check-proof\n${check_output}${check_error}")
  endif()
endforeach()
# --check-proof mode ignores the alias (parsed, no effect; D5).
execute_process(COMMAND "${SOLVER}" --require-proof --check-proof "${input}" "${r4a_proof}"
                RESULT_VARIABLE check_status OUTPUT_VARIABLE check_output ERROR_VARIABLE check_error)
if(NOT check_status STREQUAL "0")
  message(FATAL_ERROR "R4a --require-proof must be ignored by --check-proof mode\n${check_output}${check_error}")
endif()
# SAT: complete model -> proof-backed exit 10; --no-model -> unverified
# exit 10 by design (UNSAT-only guarantee; model_emitted is the witness
# signal consumers must check).
execute_process(COMMAND "${SOLVER}" --require-proof --stats-json "${sat_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "10" OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
   OR NOT error MATCHES "\"require_proof\":true"
   OR NOT error MATCHES "\"model_emitted\":true"
   OR error MATCHES "\"require_proof_demoted\":true")
  message(FATAL_ERROR "R4a tiny SAT --require-proof not proof-backed/model_emitted\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --require-proof --no-model --stats-json "${sat_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "10" OR NOT error MATCHES "\"trust_tier\":\"unverified\""
   OR NOT error MATCHES "\"require_proof\":true"
   OR NOT error MATCHES "\"certified\":true"
   OR NOT error MATCHES "\"model_emitted\":false"
   OR error MATCHES "\"require_proof_demoted\":true"
   OR NOT output MATCHES "c UNVERIFIED:")
  message(FATAL_ERROR "R4a SAT --require-proof --no-model must stay unverified exit 10\n${output}${error}")
endif()
# Competitive discard+re-solve under the alias (no demotion).
execute_process(COMMAND "${SOLVER}" --competitive --require-proof --stats-json "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
   OR NOT error MATCHES "\"require_proof\":true"
   OR error MATCHES "\"require_proof_demoted\":true")
  message(FATAL_ERROR "R4a competitive --require-proof UNSAT not proof-backed\n${output}${error}")
endif()
# Sequential transforms fence off under the alias (stderr notice, equal
# formula ids, proof-backed original-CNF solve).
foreach(r4a_transform --symmetry --feature-transform --binary-factor)
  execute_process(COMMAND "${SOLVER}" "${r4a_transform}" --require-proof --stats-json "${input}"
                  RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
  if(NOT status STREQUAL "20" OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
     OR NOT error MATCHES "\"transform_applied\":false"
     OR NOT error MATCHES "fenced off" OR output MATCHES "c UNVERIFIED:")
    message(FATAL_ERROR "R4a ${r4a_transform} --require-proof not fenced/proof-backed\n${output}${error}")
  endif()
  string(REGEX MATCH "\"formula_id_original\":\"([0-9a-f]*)\"" _matched "${error}")
  set(r4a_original "${CMAKE_MATCH_1}")
  string(REGEX MATCH "\"formula_id_solved\":\"([0-9a-f]*)\"" _matched "${error}")
  if(NOT r4a_original STREQUAL "${CMAKE_MATCH_1}")
    message(FATAL_ERROR "R4a ${r4a_transform} --require-proof solved a different formula\n${output}${error}")
  endif()
endforeach()
# Cubes: fenced to plain recording without --cube-lrup; cube path kept
# (proof-backed) with it.
execute_process(COMMAND "${SOLVER}" --cubes 2 --require-proof --stats-json "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
   OR error MATCHES "\"require_proof_demoted\":true")
  message(FATAL_ERROR "R4a --cubes 2 --require-proof not proof-backed (fenced)\n${output}${error}")
endif()
set(r4a_cube_proof "${cli_work}/solver_cli_r4a_cube.bin")
file(REMOVE "${r4a_cube_proof}")
execute_process(COMMAND "${SOLVER}" --cubes 2 --cube-lrup "${r4a_cube_proof}" --require-proof --stats-json "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
   OR NOT EXISTS "${r4a_cube_proof}")
  message(FATAL_ERROR "R4a --cubes 2 --cube-lrup --require-proof not proof-backed\n${output}${error}")
endif()
# --xor-gauss allowed under the alias: prim builder proves (emitted).
set(r4a_xor_input "${cli_work}/solver_cli_r4a_xor.cnf")
file(WRITE "${r4a_xor_input}" "p cnf 2 4\n1 -2 0\n-1 2 0\n1 2 0\n-1 -2 0\n")
set(r4a_xor_proof "${cli_work}/solver_cli_r4a_xor.lrup")
file(REMOVE "${r4a_xor_proof}")
execute_process(COMMAND "${SOLVER}" --xor-gauss --require-proof --lrup "${r4a_xor_proof}" --stats-json "${r4a_xor_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
   OR NOT error MATCHES "\"proof_emitted\":true" OR NOT EXISTS "${r4a_xor_proof}")
  message(FATAL_ERROR "R4a --xor-gauss --require-proof --lrup not proved/emitted\n${output}${error}")
endif()
# Equivalence: --require-proof vs --certified give identical stdout and
# identical exit/pinned JSON fields on tiny UNSAT and SAT (timing/search
# counters and the require_proof key itself excluded).
foreach(r4a_eq_input IN ITEMS "${input}" "${sat_input}")
  execute_process(COMMAND "${SOLVER}" --certified --stats-json "${r4a_eq_input}"
                  RESULT_VARIABLE r4a_cert_status OUTPUT_VARIABLE r4a_cert_output ERROR_VARIABLE r4a_cert_error)
  execute_process(COMMAND "${SOLVER}" --require-proof --stats-json "${r4a_eq_input}"
                  RESULT_VARIABLE r4a_req_status OUTPUT_VARIABLE r4a_req_output ERROR_VARIABLE r4a_req_error)
  if(NOT r4a_req_status STREQUAL r4a_cert_status OR NOT r4a_req_output STREQUAL r4a_cert_output
     OR NOT r4a_cert_error MATCHES "\"trust_tier\":\"proof-backed\""
     OR NOT r4a_req_error MATCHES "\"trust_tier\":\"proof-backed\""
     OR NOT r4a_req_error MATCHES "\"certified\":true"
     OR NOT r4a_cert_error MATCHES "\"certified\":true"
     OR NOT r4a_req_error MATCHES "\"require_proof\":true"
     OR NOT r4a_cert_error MATCHES "\"require_proof\":false")
    message(FATAL_ERROR "R4a --require-proof/--certified equivalence broken on ${r4a_eq_input}\n${r4a_cert_output}${r4a_cert_error}\nvs\n${r4a_req_output}${r4a_req_error}")
  endif()
endforeach()
# --print-config keys: alias spelling reported; --certified alone reports
# require_proof=false; default both false / trust_tier_required=any.
execute_process(COMMAND "${SOLVER}" --require-proof --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "(^|\n)certified=true($|\n)"
   OR NOT output MATCHES "(^|\n)require_proof=true($|\n)"
   OR NOT output MATCHES "trust_tier_required=proof-backed")
  message(FATAL_ERROR "R4a print-config alias keys wrong\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --certified --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "(^|\n)certified=true($|\n)"
   OR NOT output MATCHES "(^|\n)require_proof=false($|\n)")
  message(FATAL_ERROR "R4a print-config --certified-only require_proof must be false\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "(^|\n)certified=false($|\n)"
   OR NOT output MATCHES "(^|\n)require_proof=false($|\n)"
   OR NOT output MATCHES "trust_tier_required=any")
  message(FATAL_ERROR "R4a print-config defaults must be certified/require_proof=false, any\n${output}${error}")
endif()
# Neutral modes ignore the alias; cap-UNKNOWN stays compliant (no
# UNVERIFIED stdout line, no demoted key).
execute_process(COMMAND "${SOLVER}" --require-proof --diagnose "${sat_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "c diagnose input="
   OR output MATCHES "s SATISFIABLE" OR output MATCHES "s UNSATISFIABLE")
  message(FATAL_ERROR "R4a --diagnose must ignore --require-proof\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --conflicts 1 --require-proof --stats-json "${php_timing_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "s UNKNOWN"
   OR NOT error MATCHES "\"trust_tier\":\"unknown\""
   OR NOT error MATCHES "\"require_proof\":true"
   OR error MATCHES "\"require_proof_demoted\":true"
   OR output MATCHES "c UNVERIFIED:")
  message(FATAL_ERROR "R4a cap-UNKNOWN under --require-proof not compliant\n${output}${error}")
endif()
# Refusals that stay exit 2 under the alias.
expect_usage_error(--xor-gauss --require-proof --proof "${cli_work}/solver_cli_r4a_neg.drup")
expect_usage_error(--feature-transform --require-proof --cube-lrup "${cli_work}/solver_cli_r4a_neg_cube.bin")
expect_usage_error(--feature-transform --binary-factor --require-proof)
expect_usage_error(--require-proof=1)
endif()

if(cli_section STREQUAL "" OR cli_section STREQUAL "fence")
# R1 fence-don't-refuse: a sequential --symmetry/--feature-transform/
# --binary-factor combined with an explicit proof file
# (--proof/--lrup/--lrup-binary) or --certified is fenced off (stderr
# notice) and the original CNF is proof-solved, instead of exiting 2.
# On tiny UNSAT every transform x proof-flag combination must exit 20,
# be proof-backed with transform_applied=false and equal formula ids,
# carry no c UNVERIFIED stdout line, and emit a non-empty proof that
# --check-proof accepts against the original CNF. --cube-lrup stays
# refused, as do the pre-existing conflicts (transform+transform,
# transform+--cubes, --xor-gauss+--proof, --kissat-wrapper+transform,
# competitive-explicit transform); --dump-transformed-cnf on a fenced
# transform takes the skipped path and writes no file.
set(fence_idx 0)
foreach(transform_flag --symmetry --feature-transform --binary-factor)
  foreach(proof_flag --proof --lrup --lrup-binary)
    math(EXPR fence_idx "${fence_idx} + 1")
    set(fence_proof "${cli_work}/solver_cli_fence_${fence_idx}.proof")
    file(REMOVE "${fence_proof}")
    execute_process(COMMAND "${SOLVER}" "${transform_flag}" "${proof_flag}" "${fence_proof}" --stats-json "${input}"
                    RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
    if(NOT status STREQUAL "20" OR NOT output MATCHES "s UNSATISFIABLE"
       OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
       OR NOT error MATCHES "\"transform_applied\":false"
       OR NOT error MATCHES "fenced off"
       OR output MATCHES "c UNVERIFIED:" OR NOT EXISTS "${fence_proof}")
      message(FATAL_ERROR "R1 fence ${transform_flag} ${proof_flag} not proof-backed on tiny UNSAT\n${output}${error}")
    endif()
    string(REGEX MATCH "\"formula_id_original\":\"([0-9a-f]*)\"" _matched "${error}")
    set(fence_original "${CMAKE_MATCH_1}")
    string(REGEX MATCH "\"formula_id_solved\":\"([0-9a-f]*)\"" _matched "${error}")
    set(fence_solved "${CMAKE_MATCH_1}")
    if(NOT fence_original STREQUAL fence_solved)
      message(FATAL_ERROR "R1 fence ${transform_flag} ${proof_flag} solved a different formula\n${output}${error}")
    endif()
    file(SIZE "${fence_proof}" fence_proof_size)
    if(fence_proof_size EQUAL 0)
      message(FATAL_ERROR "R1 fence ${transform_flag} ${proof_flag} emitted an empty proof\n${output}${error}")
    endif()
    execute_process(COMMAND "${SOLVER}" --check-proof "${input}" "${fence_proof}"
                    RESULT_VARIABLE check_status OUTPUT_VARIABLE check_output ERROR_VARIABLE check_error)
    if(NOT check_status STREQUAL "0")
      message(FATAL_ERROR "R1 fence ${transform_flag} ${proof_flag} proof rejected by --check-proof\n${check_output}${check_error}")
    endif()
  endforeach()
endforeach()
# SAT side: the same combinations solve the original CNF (exit 10) with
# no transform applied.
foreach(transform_flag --symmetry --feature-transform --binary-factor)
  math(EXPR fence_idx "${fence_idx} + 1")
  execute_process(COMMAND "${SOLVER}" "${transform_flag}" --lrup "${cli_work}/solver_cli_fence_sat_${fence_idx}.proof" --stats-json "${sat_input}"
                  RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
  if(NOT status STREQUAL "10" OR NOT output MATCHES "s SATISFIABLE"
     OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
     OR NOT error MATCHES "\"transform_applied\":false"
     OR NOT error MATCHES "fenced off")
    message(FATAL_ERROR "R1 fence ${transform_flag} --lrup not proof-backed on tiny SAT\n${output}${error}")
  endif()
endforeach()
# --certified combined with an explicit proof file fences too (the
# pre-R1 binary refused this combination with exit 2).
set(fence_certified_proof "${cli_work}/solver_cli_fence_certified.lrup")
file(REMOVE "${fence_certified_proof}")
execute_process(COMMAND "${SOLVER}" --feature-transform --certified --lrup "${fence_certified_proof}" --stats-json "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
   OR NOT error MATCHES "\"transform_applied\":false"
   OR NOT error MATCHES "c certified: --feature-transform fenced off"
   OR NOT EXISTS "${fence_certified_proof}")
  message(FATAL_ERROR "R1 fence --certified --lrup not proof-backed\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --check-proof "${input}" "${fence_certified_proof}"
                RESULT_VARIABLE check_status OUTPUT_VARIABLE check_output ERROR_VARIABLE check_error)
if(NOT check_status STREQUAL "0")
  message(FATAL_ERROR "R1 fence --certified --lrup proof rejected by --check-proof\n${check_output}${check_error}")
endif()
# Fencing on inputs where the unfenced transform would apply (the
# verdict-matrix feature/binary inputs below): the fenced run must
# report transform_applied=false with a checker-accepted proof.
set(fence_feature_input "${cli_work}/solver_cli_fence_feature.cnf")
file(WRITE "${fence_feature_input}"
  "p cnf 6 14\n-1 2 -3 4 -5 6 0\n1 -2 -3 4 -5 6 0\n-1 2 3 -4 -5 6 0\n1 -2 3 -4 -5 6 0\n-1 2 -3 4 5 -6 0\n1 -2 -3 4 5 -6 0\n-1 2 3 -4 5 -6 0\n1 -2 3 -4 5 -6 0\n1 0\n-2 0\n3 0\n-4 0\n5 0\n-6 0\n")
set(fence_feature_proof "${cli_work}/solver_cli_fence_feature.lrup")
file(REMOVE "${fence_feature_proof}")
execute_process(COMMAND "${SOLVER}" --feature-transform --lrup "${fence_feature_proof}" --stats-json "${fence_feature_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
   OR NOT error MATCHES "\"transform_applied\":false"
   OR NOT EXISTS "${fence_feature_proof}")
  message(FATAL_ERROR "R1 fence feature-transform on factoring input applied or unverified\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --check-proof "${fence_feature_input}" "${fence_feature_proof}"
                RESULT_VARIABLE check_status OUTPUT_VARIABLE check_output ERROR_VARIABLE check_error)
if(NOT check_status STREQUAL "0")
  message(FATAL_ERROR "R1 fence feature-transform proof rejected by --check-proof\n${check_output}${check_error}")
endif()
execute_process(COMMAND "${SOLVER}" --strategy binary-factor --lrup-binary "${cli_work}/solver_cli_fence_strategy.lrup" --stats-json "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
   OR NOT error MATCHES "\"transform_applied\":false"
   OR NOT error MATCHES "--binary-factor fenced off")
  message(FATAL_ERROR "R1 fence --strategy binary-factor --lrup-binary not fenced/proof-backed\n${output}${error}")
endif()
# --dump-transformed-cnf with a fenced transform: skipped reporting, no file.
set(fence_dump "${cli_work}/solver_cli_fence_dump.cnf")
file(REMOVE "${fence_dump}")
execute_process(COMMAND "${SOLVER}" --feature-transform --lrup "${cli_work}/solver_cli_fence_dump.lrup" --dump-transformed-cnf "${fence_dump}" --stats-json "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT error MATCHES "dump_transformed_cnf skipped"
   OR EXISTS "${fence_dump}")
  message(FATAL_ERROR "R1 fence --dump-transformed-cnf did not take the skipped path\n${output}${error}")
endif()
# Negative matrix: refusals that must stay exit 2.
expect_usage_error(--xor-gauss --proof "${cli_work}/solver_cli_fence_neg.drup")
expect_usage_error(--feature-transform --cubes 2)
expect_usage_error(--binary-factor --cubes 2)
expect_usage_error(--feature-transform --symmetry --lrup "${cli_work}/solver_cli_fence_neg.lrup")
expect_usage_error(--binary-factor --feature-transform --proof "${cli_work}/solver_cli_fence_neg2.drup")
expect_usage_error(--kissat-wrapper --feature-transform --lrup "${cli_work}/solver_cli_fence_neg.lrup")
expect_usage_error(--competitive --feature-transform --lrup "${cli_work}/solver_cli_fence_neg.lrup")
expect_usage_error(--feature-transform --cube-lrup "${cli_work}/solver_cli_fence_neg_cube.bin")
expect_usage_error(--feature-transform --cubes 2 --cube-lrup "${cli_work}/solver_cli_fence_neg_cube.bin")
expect_usage_error(--binary-factor --cubes 2 --cube-lrup "${cli_work}/solver_cli_fence_neg_cube.bin")
expect_usage_error(--symmetry --cubes 2 --cube-lrup "${cli_work}/solver_cli_fence_neg_cube.bin")
# --print-config preview of a fenced combo must not claim the transform
# lane (strategy falls back to cdcl) for proof-file and --certified alike.
execute_process(COMMAND "${SOLVER}" --feature-transform --lrup "${cli_work}/solver_cli_fence_preview.lrup" --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "(^|\n)feature_transform=false($|\n)"
   OR NOT output MATCHES "(^|\n)strategy=cdcl($|\n)"
   OR NOT output MATCHES "trust_tier_required=proof-backed")
  message(FATAL_ERROR "R1 print-config preview claims fenced feature-transform lane\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --symmetry --lrup-binary "${cli_work}/solver_cli_fence_preview.bin" --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "(^|\n)symmetry=false($|\n)"
   OR NOT output MATCHES "(^|\n)strategy=cdcl($|\n)")
  message(FATAL_ERROR "R1 print-config preview claims fenced symmetry lane\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --binary-factor --proof "${cli_work}/solver_cli_fence_preview.drup" --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "(^|\n)binary_factor=false($|\n)"
   OR NOT output MATCHES "(^|\n)strategy=cdcl($|\n)")
  message(FATAL_ERROR "R1 print-config preview claims fenced binary-factor lane\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --feature-transform --certified --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "(^|\n)feature_transform=false($|\n)"
   OR NOT output MATCHES "(^|\n)strategy=cdcl($|\n)")
  message(FATAL_ERROR "R1 print-config preview claims certified-fenced feature-transform lane\n${output}${error}")
endif()
endif()
if(cli_section STREQUAL "" OR cli_section STREQUAL "verdict")
# Typed-verdict provenance matrix (the former C++ main.cpp Verdict +
# derive_trust_tier): for every flag combination below the verdict must
# be solved (exit 10/20), --stats-json must carry trust_tier plus the
# formula_id_original/formula_id_solved/transform_applied keys, and the
# core invariant must hold:
#   trust_tier == "unverified"  <=>  stdout carries a "c UNVERIFIED:" line
# Expected tiers are asserted where the winning path is deterministic on
# these tiny instances; transform_applied must be true exactly for the
# sequential feature/binary cases (and, when satsuma is present beside
# the solver, the --symmetry case checked separately below). The two
# golden ids pin the canonical serialization (the former formula_id.hpp)
# (computed independently with Python hashlib): the plain streaming
# route, the competitive/cube materialized-vector routes, and the
# transform routes must all agree on ids for the same formula.
set(verdict_tiny_unsat_id "5d7e0aba8a4e495e35646d0150c80d52749b217b38eaf44893e98cf7803840b3")
set(verdict_tiny_sat_id "6d70b1ddf7ca14792f89fecf1311518399b7867b3d3dbe4835cb195bea3baa33")
set(verdict_xor_input "${cli_work}/solver_cli_verdict_xor.cnf")
file(WRITE "${verdict_xor_input}" "p cnf 2 4\n1 -2 0\n-1 2 0\n1 2 0\n-1 -2 0\n")
set(verdict_feature_input "${cli_work}/solver_cli_verdict_feature.cnf")
file(WRITE "${verdict_feature_input}"
  "p cnf 6 14\n-1 2 -3 4 -5 6 0\n1 -2 -3 4 -5 6 0\n-1 2 3 -4 -5 6 0\n1 -2 3 -4 -5 6 0\n-1 2 -3 4 5 -6 0\n1 -2 -3 4 5 -6 0\n-1 2 3 -4 5 -6 0\n1 -2 3 -4 5 -6 0\n1 0\n-2 0\n3 0\n-4 0\n5 0\n-6 0\n")
set(verdict_k23_input "${cli_work}/solver_cli_verdict_k23.cnf")
file(WRITE "${verdict_k23_input}" "p cnf 5 6\n1 3 0\n1 4 0\n1 5 0\n2 3 0\n2 4 0\n2 5 0\n")
set(verdict_bogus_kissat "${cli_work}/no-kissat-here/kissat.exe")
function(check_verdict_case label expected_tier expected_transform input_file)
  execute_process(COMMAND "${SOLVER}" ${ARGN} --stats-json "${input_file}"
                  RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
  if(NOT (status STREQUAL "10" OR status STREQUAL "20"))
    message(FATAL_ERROR "verdict case ${label}: not solved (exit ${status})\n${output}${error}")
  endif()
  if(NOT error MATCHES "\"trust_tier\":\"([a-z-]+)\"")
    message(FATAL_ERROR "verdict case ${label}: no trust_tier in stats-json\n${output}${error}")
  endif()
  set(tier "${CMAKE_MATCH_1}")
  set(has_marker FALSE)
  if(output MATCHES "c UNVERIFIED:")
    set(has_marker TRUE)
  endif()
  if(tier STREQUAL "unverified" AND NOT has_marker)
    message(FATAL_ERROR "verdict case ${label}: tier unverified but no UNVERIFIED stdout line\n${output}${error}")
  endif()
  if(NOT tier STREQUAL "unverified" AND has_marker)
    message(FATAL_ERROR "verdict case ${label}: tier ${tier} but UNVERIFIED stdout line present\n${output}${error}")
  endif()
  if(NOT expected_tier STREQUAL "any" AND NOT tier STREQUAL expected_tier)
    message(FATAL_ERROR "verdict case ${label}: tier ${tier}, expected ${expected_tier}\n${output}${error}")
  endif()
  string(REGEX MATCH "\"formula_id_original\":\"([0-9a-f]*)\"" _matched "${error}")
  set(fid_original "${CMAKE_MATCH_1}")
  string(REGEX MATCH "\"formula_id_solved\":\"([0-9a-f]*)\"" _matched "${error}")
  set(fid_solved "${CMAKE_MATCH_1}")
  string(LENGTH "${fid_original}" fid_original_len)
  string(LENGTH "${fid_solved}" fid_solved_len)
  if(NOT fid_original_len EQUAL 64 OR NOT fid_solved_len EQUAL 64)
    message(FATAL_ERROR "verdict case ${label}: formula ids not 64-hex (${fid_original_len}/${fid_solved_len})\n${output}${error}")
  endif()
  set(transform_applied FALSE)
  if(error MATCHES "\"transform_applied\":true")
    set(transform_applied TRUE)
  elseif(NOT error MATCHES "\"transform_applied\":false")
    message(FATAL_ERROR "verdict case ${label}: no transform_applied key\n${output}${error}")
  endif()
  if(fid_original STREQUAL fid_solved AND transform_applied)
    message(FATAL_ERROR "verdict case ${label}: transform_applied with equal ids\n${output}${error}")
  endif()
  if(NOT fid_original STREQUAL fid_solved AND NOT transform_applied)
    message(FATAL_ERROR "verdict case ${label}: differing ids without transform_applied\n${output}${error}")
  endif()
  if(expected_transform STREQUAL "true" AND NOT transform_applied)
    message(FATAL_ERROR "verdict case ${label}: expected transform_applied=true\n${output}${error}")
  endif()
  if(expected_transform STREQUAL "false" AND transform_applied)
    message(FATAL_ERROR "verdict case ${label}: expected transform_applied=false\n${output}${error}")
  endif()
  set_property(GLOBAL PROPERTY verdict_${label}_tier "${tier}")
  set_property(GLOBAL PROPERTY verdict_${label}_formula_id_original "${fid_original}")
  set_property(GLOBAL PROPERTY verdict_${label}_formula_id_solved "${fid_solved}")
  set_property(GLOBAL PROPERTY verdict_${label}_transform_applied "${transform_applied}")
  set_property(GLOBAL PROPERTY verdict_${label}_error "${error}")
  set_property(GLOBAL PROPERTY verdict_${label}_output "${output}")
endfunction()
check_verdict_case(plain_unsat unverified false "${input}")
check_verdict_case(plain_proof proof-backed false "${input}" --proof "${cli_work}/solver_cli_verdict.drup")
check_verdict_case(plain_certified proof-backed false "${input}" --certified)
check_verdict_case(plain_sat proof-backed false "${sat_input}")
check_verdict_case(nomodel_sat unverified false "${sat_input}" --no-model)
check_verdict_case(competitive_unsat unverified false "${input}" --competitive --competitive-threads 1)
check_verdict_case(competitive_certified proof-backed false "${input}" --competitive --certified)
check_verdict_case(competitive_sat proof-backed false "${sat_input}" --competitive --competitive-threads 1)
check_verdict_case(cubes_unsat unverified false "${input}" --cubes 2)
file(REMOVE "${cli_work}/solver_cli_verdict_cube.lrup")
check_verdict_case(cubes_lrup proof-backed false "${input}" --cubes 2 --cube-lrup "${cli_work}/solver_cli_verdict_cube.lrup")
check_verdict_case(xor_unsat unverified false "${verdict_xor_input}" --xor-gauss)
file(REMOVE "${cli_work}/solver_cli_verdict_xor.lrup")
check_verdict_case(xor_proved proof-backed false "${verdict_xor_input}" --xor-gauss --lrup "${cli_work}/solver_cli_verdict_xor.lrup")
check_verdict_case(feature_unsat unverified true "${verdict_feature_input}" --feature-transform)
check_verdict_case(binary_sat proof-backed true "${verdict_k23_input}" --binary-factor)
check_verdict_case(kwrap_unsat unverified any "${input}" --kissat-wrapper --kissat "${verdict_bogus_kissat}")
check_verdict_case(kwrap_prim_proved proof-backed false "${verdict_xor_input}" --kissat-wrapper)
check_verdict_case(symmetry_unsat unverified any "${input}" --symmetry)
# Golden ids: every route must bind the same id to the same formula.
foreach(golden_label plain_unsat competitive_unsat cubes_lrup)
  get_property(golden_id GLOBAL PROPERTY verdict_${golden_label}_formula_id_original)
  get_property(golden_solved GLOBAL PROPERTY verdict_${golden_label}_formula_id_solved)
  if(NOT golden_id STREQUAL verdict_tiny_unsat_id OR NOT golden_solved STREQUAL verdict_tiny_unsat_id)
    message(FATAL_ERROR "verdict golden id mismatch for ${golden_label}: ${golden_id} / ${golden_solved}, expected ${verdict_tiny_unsat_id}")
  endif()
endforeach()
foreach(golden_label plain_sat competitive_sat)
  get_property(golden_id GLOBAL PROPERTY verdict_${golden_label}_formula_id_original)
  if(NOT golden_id STREQUAL verdict_tiny_sat_id)
    message(FATAL_ERROR "verdict golden SAT id mismatch for ${golden_label}: ${golden_id}, expected ${verdict_tiny_sat_id}")
  endif()
endforeach()
# When satsuma is beside the solver and the rewrite was applied, the
# solved id must differ from the original (the Wave-100 regression
# shape); without satsuma the run is a plain unverified solve and only
# the invariant above applies.
get_property(symmetry_error GLOBAL PROPERTY verdict_symmetry_unsat_error)
get_property(symmetry_transform GLOBAL PROPERTY verdict_symmetry_unsat_transform_applied)
get_property(symmetry_original GLOBAL PROPERTY verdict_symmetry_unsat_formula_id_original)
get_property(symmetry_solved GLOBAL PROPERTY verdict_symmetry_unsat_formula_id_solved)
if(symmetry_error MATCHES "c symmetry satsuma" AND NOT symmetry_error MATCHES "not applied")
  if(NOT symmetry_transform OR symmetry_original STREQUAL symmetry_solved)
    message(FATAL_ERROR "applied --symmetry must bind differing formula ids\n${symmetry_error}")
  endif()
endif()
execute_process(COMMAND "${SOLVER}" --certified --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "certified=true"
   OR NOT output MATCHES "trust_tier_required=proof-backed")
  message(FATAL_ERROR "print-config missing certified/trust_tier_required keys\n${output}${error}")
endif()
endif()

if(cli_section STREQUAL "" OR cli_section STREQUAL "lanes")
# Elimsub race lane experiment gate: default OFF (print-config false,
# no lane log); SYNSAT_EXPERIMENT_ELIMSUB_LANE=1 turns it on. With the
# lane enabled a competitive UNSAT is still unverified as-is (the lane
# records no proof), and a proof-requested competitive UNSAT is still
# discarded by main.cpp's method-agnostic fallback and re-solved with
# proof recording -- the emitted LRUP must check against the original
# CNF and the tier must be proof-backed/proof_recorded/proof_emitted.
set(ENV{SYNSAT_EXPERIMENT_ELIMSUB_LANE} "")
execute_process(COMMAND "${SOLVER}" --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "competitive_elimsub_lane=false"
   OR error MATCHES "elimsub-cdcl lane enabled")
  message(FATAL_ERROR "elimsub lane must default off\n${output}${error}")
endif()
set(ENV{SYNSAT_EXPERIMENT_ELIMSUB_LANE} "1")
execute_process(COMMAND "${SOLVER}" --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "competitive_elimsub_lane=true"
   OR NOT error MATCHES "elimsub-cdcl lane enabled")
  message(FATAL_ERROR "elimsub lane env gate not wired\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --competitive --stats-json "${sat_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "10" OR NOT output MATCHES "s SATISFIABLE")
  message(FATAL_ERROR "elimsub-lane competitive tiny SAT verdict wrong\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --competitive --stats-json "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT error MATCHES "\"trust_tier\":\"unverified\""
   OR NOT output MATCHES "c UNVERIFIED:")
  message(FATAL_ERROR "elimsub-lane competitive UNSAT without proof must be unverified\n${output}${error}")
endif()
set(elimsub_proof "${cli_work}/solver_cli_elimsub.lrup")
file(REMOVE "${elimsub_proof}")
execute_process(COMMAND "${SOLVER}" --competitive --lrup "${elimsub_proof}" --stats-json "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT output MATCHES "s UNSATISFIABLE"
   OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
   OR NOT error MATCHES "\"proof_recorded\":true"
   OR NOT error MATCHES "\"proof_emitted\":true"
   OR output MATCHES "c UNVERIFIED:" OR NOT EXISTS "${elimsub_proof}")
  message(FATAL_ERROR "elimsub-lane proof-requested UNSAT not discarded/re-solved with proof\n${output}${error}")
endif()
execute_process(COMMAND "${LRUP_CHECK}" "${input}" "${elimsub_proof}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0")
  message(FATAL_ERROR "elimsub-lane re-solved LRUP proof failed against the original CNF\n${output}${error}")
endif()
set(ENV{SYNSAT_EXPERIMENT_ELIMSUB_LANE} "")

# Kissat-lane gate (v1): default ON for a competitive race (print-config
# preview; actual resolution -- explicit --kissat, beside-exe,
# $SYNSAT_KISSAT, PATH -- runs at wiring time and needs the binary to
# admit the lane), killed by SYNSAT_NO_KISSAT_LANE=1 (alias
# SYNSAT_EXPERIMENT_NO_KISSAT_LANE=1). With the kill switch set the
# verdicts are bit-identical to the lane-on runs on the same binary
# (stdout only: stderr carries the lane resolution log lines). A bogus
# explicit --kissat path (directory component, missing file) is logged
# deterministically at wiring time and never changes a verdict; under
# --lrup a competitive UNSAT (kissat lane or any other) is still
# discarded and re-solved with a checkable proof.
set(ENV{SYNSAT_NO_KISSAT_LANE} "")
set(ENV{SYNSAT_EXPERIMENT_NO_KISSAT_LANE} "")
execute_process(COMMAND "${SOLVER}" --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "competitive_kissat_lane=false"
   OR NOT output MATCHES "competitive_kissat_path=")
  message(FATAL_ERROR "kissat lane must default off without a race\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --competitive --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "competitive_kissat_lane=true")
  message(FATAL_ERROR "kissat lane must preview on for a competitive race\n${output}${error}")
endif()
set(ENV{SYNSAT_NO_KISSAT_LANE} "1")
execute_process(COMMAND "${SOLVER}" --competitive --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "competitive_kissat_lane=false")
  message(FATAL_ERROR "SYNSAT_NO_KISSAT_LANE=1 must kill the kissat lane\n${output}${error}")
endif()
# --competitive-threads 1 keeps the race tiny (the kissat lane queues
# behind seqbest and aborts cleanly on stop); the winner token and model
# line are normalized (see normalize_race_stdout), so the killed-vs-on
# stdout comparison below is deterministic even in a tree where a real
# kissat.exe is packed beside synsat.
execute_process(COMMAND "${SOLVER}" --competitive --competitive-threads 1 --stats-json "${sat_input}"
                RESULT_VARIABLE killed_sat_status OUTPUT_VARIABLE killed_sat_output ERROR_VARIABLE killed_sat_error)
execute_process(COMMAND "${SOLVER}" --competitive --competitive-threads 1 --stats-json "${input}"
                RESULT_VARIABLE killed_unsat_status OUTPUT_VARIABLE killed_unsat_output ERROR_VARIABLE killed_unsat_error)
set(ENV{SYNSAT_NO_KISSAT_LANE} "")
set(ENV{SYNSAT_EXPERIMENT_NO_KISSAT_LANE} "1")
execute_process(COMMAND "${SOLVER}" --competitive --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "competitive_kissat_lane=false")
  message(FATAL_ERROR "SYNSAT_EXPERIMENT_NO_KISSAT_LANE=1 must kill the kissat lane\n${output}${error}")
endif()
set(ENV{SYNSAT_EXPERIMENT_NO_KISSAT_LANE} "")
execute_process(COMMAND "${SOLVER}" --competitive --competitive-threads 1 --stats-json "${sat_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
normalize_race_stdout(output_norm "${output}")
normalize_race_stdout(killed_sat_norm "${killed_sat_output}")
if(NOT status STREQUAL "10" OR NOT output_norm STREQUAL killed_sat_norm)
  message(FATAL_ERROR "kissat kill-switch changed tiny competitive SAT stdout\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --competitive --competitive-threads 1 --stats-json "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
normalize_race_stdout(output_norm "${output}")
normalize_race_stdout(killed_unsat_norm "${killed_unsat_output}")
if(NOT status STREQUAL "20" OR NOT output_norm STREQUAL killed_unsat_norm)
  message(FATAL_ERROR "kissat kill-switch changed tiny competitive UNSAT stdout\n${output}${error}")
endif()
set(bogus_kissat "${cli_work}/no-kissat-here/kissat.exe")
execute_process(COMMAND "${SOLVER}" --competitive --kissat "${bogus_kissat}" --stats-json "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT output MATCHES "s UNSATISFIABLE"
   OR NOT error MATCHES "kissat-lane error: kissat path does not exist")
  message(FATAL_ERROR "bogus --kissat path not diagnosed or verdict changed\n${output}${error}")
endif()
set(kissat_lane_proof "${cli_work}/solver_cli_kissat_lane.lrup")
file(REMOVE "${kissat_lane_proof}")
execute_process(COMMAND "${SOLVER}" --competitive --kissat "${bogus_kissat}" --lrup "${kissat_lane_proof}" --stats-json "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT output MATCHES "s UNSATISFIABLE"
   OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
   OR NOT error MATCHES "\"proof_recorded\":true"
   OR output MATCHES "c UNVERIFIED:" OR NOT EXISTS "${kissat_lane_proof}")
  message(FATAL_ERROR "proof-requested competitive UNSAT with kissat lane not discarded/re-solved\n${output}${error}")
endif()
execute_process(COMMAND "${LRUP_CHECK}" "${input}" "${kissat_lane_proof}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0")
  message(FATAL_ERROR "kissat-lane re-solved LRUP proof failed against the original CNF\n${output}${error}")
endif()
set(ENV{SYNSAT_NO_KISSAT_LANE} "")

# Kissat-proof-lane gate (v2): appended after the factored kissat lane,
# same resolved binary. Default ON for a competitive race (print-config
# preview), killed independently by SYNSAT_NO_KISSAT_PROOF_LANE=1 (alias
# SYNSAT_EXPERIMENT_NO_KISSAT_PROOF_LANE=1); with the proof-lane kill
# set the behavior is the Wave 86 behavior (factored lane only). The
# deterministic comparisons pin --competitive-threads 1 (the proof lane
# queues behind seqbest and aborts cleanly on stop, exactly like v1),
# so no real kissat binary is needed for these blocks. The transcoder
# + in-core check wiring is covered deterministically by the
# kissat_binary_proof_transcoder unit test (test_solver_options); a
# race-winner assertion is deliberately not made here because on
# php87/php109 the synsat binary-factor/seqbest lanes win the race
# before any kissat lane can finish (measured on the scratch build).
set(ENV{SYNSAT_NO_KISSAT_PROOF_LANE} "")
set(ENV{SYNSAT_EXPERIMENT_NO_KISSAT_PROOF_LANE} "")
execute_process(COMMAND "${SOLVER}" --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "competitive_kissat_proof_lane=false"
   OR NOT output MATCHES "competitive_kissat_proof_path=")
  message(FATAL_ERROR "kissat proof lane must default off without a race\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --competitive --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "competitive_kissat_proof_lane=true")
  message(FATAL_ERROR "kissat proof lane must preview on for a competitive race\n${output}${error}")
endif()
set(ENV{SYNSAT_NO_KISSAT_PROOF_LANE} "1")
execute_process(COMMAND "${SOLVER}" --competitive --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "competitive_kissat_proof_lane=false")
  message(FATAL_ERROR "SYNSAT_NO_KISSAT_PROOF_LANE=1 must kill the kissat proof lane\n${output}${error}")
endif()
# Kill-switch stdout identity (winner token + model normalized; see
# normalize_race_stdout).
execute_process(COMMAND "${SOLVER}" --competitive --competitive-threads 1 --stats-json "${sat_input}"
                RESULT_VARIABLE proof_killed_sat_status OUTPUT_VARIABLE proof_killed_sat_output ERROR_VARIABLE error)
execute_process(COMMAND "${SOLVER}" --competitive --competitive-threads 1 --stats-json "${input}"
                RESULT_VARIABLE proof_killed_unsat_status OUTPUT_VARIABLE proof_killed_unsat_output ERROR_VARIABLE error)
set(ENV{SYNSAT_NO_KISSAT_PROOF_LANE} "")
set(ENV{SYNSAT_EXPERIMENT_NO_KISSAT_PROOF_LANE} "1")
execute_process(COMMAND "${SOLVER}" --competitive --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "competitive_kissat_proof_lane=false")
  message(FATAL_ERROR "SYNSAT_EXPERIMENT_NO_KISSAT_PROOF_LANE=1 must kill the kissat proof lane\n${output}${error}")
endif()
set(ENV{SYNSAT_EXPERIMENT_NO_KISSAT_PROOF_LANE} "")
execute_process(COMMAND "${SOLVER}" --competitive --competitive-threads 1 --stats-json "${sat_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
normalize_race_stdout(output_norm "${output}")
normalize_race_stdout(proof_killed_sat_norm "${proof_killed_sat_output}")
if(NOT status STREQUAL "10" OR NOT output_norm STREQUAL proof_killed_sat_norm)
  message(FATAL_ERROR "kissat-proof kill-switch changed tiny competitive SAT stdout\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --competitive --competitive-threads 1 --stats-json "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
normalize_race_stdout(output_norm "${output}")
normalize_race_stdout(proof_killed_unsat_norm "${proof_killed_unsat_output}")
if(NOT status STREQUAL "20" OR NOT output_norm STREQUAL proof_killed_unsat_norm)
  message(FATAL_ERROR "kissat-proof kill-switch changed tiny competitive UNSAT stdout\n${output}${error}")
endif()
# Kissat proof-lane preference gate: preview on for a both-kissat-lanes
# race, off without a race, off under SYNSAT_NO_KISSAT_PROOF_PREFERENCE=1
# (alias SYNSAT_EXPERIMENT_NO_KISSAT_PROOF_PREFERENCE=1); with the kill
# switch set the tiny competitive verdicts are stdout-identical to the
# preference-on runs at --competitive-threads 1 (admission pinned to
# seqbest, so no kissat lane starts either way), and no preference
# stats fields appear in either env on these runs (the preference can
# only fire on a factored kissat-lane win, with a finite deadline and
# the proof lane still solving; a race-winner assertion at that scale
# is flaky-by-design here, exactly as for the proof lane above -- the
# factorize-scale conversion evidence lives in the scratch report).
set(ENV{SYNSAT_NO_KISSAT_PROOF_PREFERENCE} "")
set(ENV{SYNSAT_EXPERIMENT_NO_KISSAT_PROOF_PREFERENCE} "")
execute_process(COMMAND "${SOLVER}" --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "competitive_kissat_proof_preference=false")
  message(FATAL_ERROR "kissat proof preference must preview off without a race\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --competitive --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "competitive_kissat_proof_preference=true")
  message(FATAL_ERROR "kissat proof preference must preview on for a competitive race\n${output}${error}")
endif()
set(ENV{SYNSAT_NO_KISSAT_PROOF_PREFERENCE} "1")
execute_process(COMMAND "${SOLVER}" --competitive --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "competitive_kissat_proof_preference=false")
  message(FATAL_ERROR "SYNSAT_NO_KISSAT_PROOF_PREFERENCE=1 must kill the proof preference preview\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --competitive --competitive-threads 1 --stats-json "${sat_input}"
                RESULT_VARIABLE pref_killed_sat_status OUTPUT_VARIABLE pref_killed_sat_output ERROR_VARIABLE pref_killed_sat_error)
execute_process(COMMAND "${SOLVER}" --competitive --competitive-threads 1 --stats-json "${input}"
                RESULT_VARIABLE pref_killed_unsat_status OUTPUT_VARIABLE pref_killed_unsat_output ERROR_VARIABLE pref_killed_unsat_error)
set(ENV{SYNSAT_NO_KISSAT_PROOF_PREFERENCE} "")
set(ENV{SYNSAT_EXPERIMENT_NO_KISSAT_PROOF_PREFERENCE} "1")
execute_process(COMMAND "${SOLVER}" --competitive --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "competitive_kissat_proof_preference=false")
  message(FATAL_ERROR "SYNSAT_EXPERIMENT_NO_KISSAT_PROOF_PREFERENCE=1 must kill the proof preference preview\n${output}${error}")
endif()
set(ENV{SYNSAT_EXPERIMENT_NO_KISSAT_PROOF_PREFERENCE} "")
execute_process(COMMAND "${SOLVER}" --competitive --competitive-threads 1 --stats-json "${sat_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
normalize_race_stdout(output_norm "${output}")
normalize_race_stdout(pref_killed_sat_norm "${pref_killed_sat_output}")
if(NOT status STREQUAL "10" OR NOT output_norm STREQUAL pref_killed_sat_norm
   OR error MATCHES "kissat_proof_preference_waited" OR pref_killed_sat_error MATCHES "kissat_proof_preference_waited")
  message(FATAL_ERROR "kissat proof-preference kill-switch changed tiny competitive SAT stdout\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --competitive --competitive-threads 1 --stats-json "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
normalize_race_stdout(output_norm "${output}")
normalize_race_stdout(pref_killed_unsat_norm "${pref_killed_unsat_output}")
if(NOT status STREQUAL "20" OR NOT output_norm STREQUAL pref_killed_unsat_norm
   OR error MATCHES "kissat_proof_preference_waited" OR pref_killed_unsat_error MATCHES "kissat_proof_preference_waited")
  message(FATAL_ERROR "kissat proof-preference kill-switch changed tiny competitive UNSAT stdout\n${output}${error}")
endif()

# Kissat-seed-lane gate: appended after the kissat proof lane, same
# resolved binary, factored configuration plus --seed=N. Default ON
# for a competitive race (print-config preview), killed independently
# by SYNSAT_NO_KISSAT_SEED_LANE=1 (alias
# SYNSAT_EXPERIMENT_NO_KISSAT_SEED_LANE=1); with the seed-lane kill
# set the behavior is the pre-seed-lane behavior. N comes from
# SYNSAT_KISSAT_SEED (default 1); an invalid value previews the lane
# off and disables it at wiring time instead of aborting the race.
# The deterministic comparisons pin --competitive-threads 1 (the
# seed lane queues behind seqbest and aborts cleanly on stop, exactly
# like the lanes above), so no real kissat binary is needed here.
set(ENV{SYNSAT_NO_KISSAT_SEED_LANE} "")
set(ENV{SYNSAT_EXPERIMENT_NO_KISSAT_SEED_LANE} "")
set(ENV{SYNSAT_KISSAT_SEED} "")
execute_process(COMMAND "${SOLVER}" --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "competitive_kissat_seed_lane=false"
   OR NOT output MATCHES "competitive_kissat_seed=1"
   OR NOT output MATCHES "competitive_kissat_seed_path=")
  message(FATAL_ERROR "kissat seed lane must default off (seed 1) without a race\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --competitive --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "competitive_kissat_seed_lane=true"
   OR NOT output MATCHES "competitive_kissat_seed=1")
  message(FATAL_ERROR "kissat seed lane must preview on (seed 1) for a competitive race\n${output}${error}")
endif()
set(ENV{SYNSAT_KISSAT_SEED} "7")
execute_process(COMMAND "${SOLVER}" --competitive --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "competitive_kissat_seed=7")
  message(FATAL_ERROR "SYNSAT_KISSAT_SEED=7 must preview as the seed-lane seed\n${output}${error}")
endif()
set(ENV{SYNSAT_NO_KISSAT_SEED_LANE} "1")
execute_process(COMMAND "${SOLVER}" --competitive --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "competitive_kissat_seed_lane=false")
  message(FATAL_ERROR "SYNSAT_NO_KISSAT_SEED_LANE=1 must kill the kissat seed lane\n${output}${error}")
endif()
# Kill-switch stdout identity (winner token + model normalized; see
# normalize_race_stdout; no kissat_seed stats field may appear).
execute_process(COMMAND "${SOLVER}" --competitive --competitive-threads 1 --stats-json "${sat_input}"
                RESULT_VARIABLE seed_killed_sat_status OUTPUT_VARIABLE seed_killed_sat_output ERROR_VARIABLE seed_killed_sat_error)
execute_process(COMMAND "${SOLVER}" --competitive --competitive-threads 1 --stats-json "${input}"
                RESULT_VARIABLE seed_killed_unsat_status OUTPUT_VARIABLE seed_killed_unsat_output ERROR_VARIABLE seed_killed_unsat_error)
set(ENV{SYNSAT_NO_KISSAT_SEED_LANE} "")
set(ENV{SYNSAT_EXPERIMENT_NO_KISSAT_SEED_LANE} "1")
execute_process(COMMAND "${SOLVER}" --competitive --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "competitive_kissat_seed_lane=false")
  message(FATAL_ERROR "SYNSAT_EXPERIMENT_NO_KISSAT_SEED_LANE=1 must kill the kissat seed lane\n${output}${error}")
endif()
set(ENV{SYNSAT_EXPERIMENT_NO_KISSAT_SEED_LANE} "")
set(ENV{SYNSAT_KISSAT_SEED} "")
execute_process(COMMAND "${SOLVER}" --competitive --competitive-threads 1 --stats-json "${sat_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
normalize_race_stdout(output_norm "${output}")
normalize_race_stdout(seed_killed_sat_norm "${seed_killed_sat_output}")
if(NOT status STREQUAL "10" OR NOT output_norm STREQUAL seed_killed_sat_norm
   OR error MATCHES "\"kissat_seed\":" OR seed_killed_sat_error MATCHES "\"kissat_seed\":")
  message(FATAL_ERROR "kissat-seed kill-switch changed tiny competitive SAT stdout\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --competitive --competitive-threads 1 --stats-json "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
normalize_race_stdout(output_norm "${output}")
normalize_race_stdout(seed_killed_unsat_norm "${seed_killed_unsat_output}")
if(NOT status STREQUAL "20" OR NOT output_norm STREQUAL seed_killed_unsat_norm
   OR error MATCHES "\"kissat_seed\":" OR seed_killed_unsat_error MATCHES "\"kissat_seed\":")
  message(FATAL_ERROR "kissat-seed kill-switch changed tiny competitive UNSAT stdout\n${output}${error}")
endif()
# Invalid seed: lane disabled with a wiring log line, race still solves.
set(ENV{SYNSAT_KISSAT_SEED} "bogus")
execute_process(COMMAND "${SOLVER}" --competitive --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "competitive_kissat_seed_lane=false")
  message(FATAL_ERROR "invalid SYNSAT_KISSAT_SEED must preview the seed lane off\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --competitive --competitive-threads 1 --stats-json "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT output MATCHES "s UNSATISFIABLE"
   OR NOT error MATCHES "invalid SYNSAT_KISSAT_SEED 'bogus'")
  message(FATAL_ERROR "invalid SYNSAT_KISSAT_SEED must disable only the seed lane\n${output}${error}")
endif()
set(ENV{SYNSAT_KISSAT_SEED} "")

# Guarded real-binary smoke: only when a kissat binary sits beside the
# solver (scratch packaging via SYNSAT_KISSAT_EXE). Generates php10/9
# (10 pigeons, 9 holes) and runs a cascade race with the factored lane
# killed, so the proof lane is the only kissat lane; assert the wiring
# log + verdict (the race winner is not asserted -- synsat lanes may
# legitimately win; the verified-tier path is smoke-tested out-of-tree
# on factorize/gus, see the lane report).
get_filename_component(solver_dir "${SOLVER}" DIRECTORY)
set(beside_kissat "")
foreach(kissat_name kissat.exe kissat)
  if(EXISTS "${solver_dir}/${kissat_name}")
    set(beside_kissat "${solver_dir}/${kissat_name}")
  endif()
endforeach()
if(beside_kissat)
  set(php_input "${cli_work}/solver_cli_php109.cnf")
  set(php_cnf "p cnf 90 415\n")
  foreach(pigeon RANGE 0 9)
    set(clause "")
    foreach(hole RANGE 0 8)
      math(EXPR lit "${pigeon} * 9 + ${hole} + 1")
      string(APPEND clause "${lit} ")
    endforeach()
    string(APPEND php_cnf "${clause}0\n")
  endforeach()
  foreach(hole RANGE 0 8)
    foreach(p1 RANGE 0 9)
      foreach(p2 RANGE 0 9)
        if(p1 LESS p2)
          math(EXPR lit1 "${p1} * 9 + ${hole} + 1")
          math(EXPR lit2 "${p2} * 9 + ${hole} + 1")
          string(APPEND php_cnf "-${lit1} -${lit2} 0\n")
        endif()
      endforeach()
    endforeach()
  endforeach()
  file(WRITE "${php_input}" "${php_cnf}")
  set(ENV{SYNSAT_NO_KISSAT_LANE} "1")
  set(ENV{SYNSAT_NO_SATSUMA_LANE} "1")
  execute_process(COMMAND "${SOLVER}" --preprocess-race --competitive-threads 16 --stats-json "${php_input}"
                  RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
  set(ENV{SYNSAT_NO_KISSAT_LANE} "")
  set(ENV{SYNSAT_NO_SATSUMA_LANE} "")
  if(NOT status STREQUAL "20" OR NOT output MATCHES "s UNSATISFIABLE"
     OR NOT error MATCHES "kissat-proof-lane requested")
    message(FATAL_ERROR "kissat-proof lane guarded smoke failed\n${output}${error}")
  endif()
  # Under --lrup the proof lane's UNSAT (verified or not) is still
  # discarded and re-solved with a checkable synsat proof (existing
  # semantics preserved; the lane emits no proof file).
  set(proof_lane_proof "${cli_work}/solver_cli_kissat_proof_lane.lrup")
  file(REMOVE "${proof_lane_proof}")
  execute_process(COMMAND "${SOLVER}" --competitive --kissat "${beside_kissat}" --lrup "${proof_lane_proof}" --stats-json "${input}"
                  RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
  if(NOT status STREQUAL "20" OR NOT output MATCHES "s UNSATISFIABLE"
     OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
     OR NOT error MATCHES "\"proof_recorded\":true"
     OR output MATCHES "c UNVERIFIED:" OR NOT EXISTS "${proof_lane_proof}")
    message(FATAL_ERROR "proof-requested competitive UNSAT with kissat proof lane not discarded/re-solved\n${output}${error}")
  endif()
  execute_process(COMMAND "${LRUP_CHECK}" "${input}" "${proof_lane_proof}"
                  RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
  if(NOT status STREQUAL "0")
    message(FATAL_ERROR "kissat-proof-lane re-solved LRUP proof failed against the original CNF\n${output}${error}")
  endif()
  # Seed-lane guarded smoke: factored + proof lanes killed, so the
  # seeded lane is the only kissat lane; assert the wiring log +
  # verdict (winner again not asserted). Under --lrup a seed-lane
  # UNSAT win is likewise discarded and re-solved with a checkable
  # proof by the method-agnostic fallback.
  set(ENV{SYNSAT_NO_KISSAT_LANE} "1")
  set(ENV{SYNSAT_NO_KISSAT_PROOF_LANE} "1")
  set(ENV{SYNSAT_NO_SATSUMA_LANE} "1")
  set(ENV{SYNSAT_KISSAT_SEED} "")
  execute_process(COMMAND "${SOLVER}" --preprocess-race --competitive-threads 16 --stats-json "${php_input}"
                  RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
  set(ENV{SYNSAT_NO_KISSAT_LANE} "")
  set(ENV{SYNSAT_NO_KISSAT_PROOF_LANE} "")
  set(ENV{SYNSAT_NO_SATSUMA_LANE} "")
  if(NOT status STREQUAL "20" OR NOT output MATCHES "s UNSATISFIABLE"
     OR NOT error MATCHES "kissat-seed-lane requested")
    message(FATAL_ERROR "kissat-seed lane guarded smoke failed\n${output}${error}")
  endif()
  set(seed_lane_proof "${cli_work}/solver_cli_kissat_seed_lane.lrup")
  file(REMOVE "${seed_lane_proof}")
  execute_process(COMMAND "${SOLVER}" --competitive --kissat "${beside_kissat}" --lrup "${seed_lane_proof}" --stats-json "${input}"
                  RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
  if(NOT status STREQUAL "20" OR NOT output MATCHES "s UNSATISFIABLE"
     OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
     OR NOT error MATCHES "\"proof_recorded\":true"
     OR output MATCHES "c UNVERIFIED:" OR NOT EXISTS "${seed_lane_proof}")
    message(FATAL_ERROR "proof-requested competitive UNSAT with kissat seed lane not discarded/re-solved\n${output}${error}")
  endif()
  execute_process(COMMAND "${LRUP_CHECK}" "${input}" "${seed_lane_proof}"
                  RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
  if(NOT status STREQUAL "0")
    message(FATAL_ERROR "kissat-seed-lane re-solved LRUP proof failed against the original CNF\n${output}${error}")
  endif()
endif()
endif()

if(cli_section STREQUAL "" OR cli_section STREQUAL "conflicts")
# The common DIMACS "%" trailer terminates the clause list; anything after
# it is ignored. A "%" inside an unterminated clause is still invalid.
set(percent_input "${cli_work}/solver_cli_percent.cnf")
file(WRITE "${percent_input}" "p cnf 2 2\n1 2 0\n-1 0\n%\n0\n")
execute_process(COMMAND "${SOLVER}" "${percent_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "10")
  message(FATAL_ERROR "DIMACS %-trailer file rejected (status ${status})\n${output}${error}")
endif()
file(WRITE "${percent_input}" "p cnf 1 1\n1 %\n")
execute_process(COMMAND "${SOLVER}" "${percent_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "2")
  message(FATAL_ERROR "unterminated clause before % accepted (status ${status})\n${output}${error}")
endif()

# --conflicts: exact plain-search conflict cap, refusal with portfolio and
# cube modes, and print-config defaults. PHP(8,7) is UNSAT at 3513 conflicts
# under the default trajectory, which anchors the identity checks.
set(php "${cli_work}/solver_cli_php87.cnf")
set(php_text "p cnf 56 204\n")
foreach(pigeon RANGE 0 7)
  set(clause "")
  foreach(hole RANGE 0 6)
    math(EXPR var "(${pigeon} * 7) + (${hole} + 1)")
    string(APPEND clause "${var} ")
  endforeach()
  string(APPEND php_text "${clause}0\n")
endforeach()
foreach(hole RANGE 0 6)
  foreach(pigeon RANGE 0 7)
    foreach(other RANGE 0 7)
      if(other GREATER pigeon)
        math(EXPR a "(${pigeon} * 7) + (${hole} + 1)")
        math(EXPR b "(${other} * 7) + (${hole} + 1)")
        string(APPEND php_text "-${a} -${b} 0\n")
      endif()
    endforeach()
  endforeach()
endforeach()
file(WRITE "${php}" "${php_text}")

execute_process(COMMAND "${SOLVER}" --conflicts 1000 --stats "${php}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "s UNKNOWN"
   OR NOT error MATCHES "c conflicts 1000 ")
  message(FATAL_ERROR "--conflicts 1000 not exact (status ${status})\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --conflicts 0 --stats "${php}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT error MATCHES "c conflicts 3513 ")
  message(FATAL_ERROR "--conflicts 0 changed the legacy trajectory\n${output}${error}")
endif()
expect_usage_error(--conflicts 1000 --cubes 4)
expect_usage_error(--cubes 4 --conflicts 1000)
expect_usage_error(--conflicts 1000 --competitive)
expect_usage_error(--conflicts abc)
execute_process(COMMAND "${SOLVER}" --print-config "${php}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "conflict_limit=0"
   OR NOT output MATCHES "seed=0")
  message(FATAL_ERROR "print-config defaults missing conflict_limit/seed keys\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --seed 42 --cold-restart-interval 1000 --stats "${php}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
string(REGEX MATCH "c conflicts ([0-9]+) " _matched "${error}")
set(cold42 "${CMAKE_MATCH_1}")
execute_process(COMMAND "${SOLVER}" --seed 42 --cold-restart-interval 1000 --stats "${php}"
                RESULT_VARIABLE status2 OUTPUT_VARIABLE output2 ERROR_VARIABLE error2)
string(REGEX MATCH "c conflicts ([0-9]+) " _matched2 "${error2}")
if(NOT status STREQUAL "20" OR NOT status2 STREQUAL "20"
   OR NOT cold42 OR NOT cold42 STREQUAL "${CMAKE_MATCH_1}")
  message(FATAL_ERROR "seeded cold restart not deterministic\n${output}${error}\n${output2}${error2}")
endif()
execute_process(COMMAND "${SOLVER}" --seed 43 --cold-restart-interval 1000 --stats "${php}"
                RESULT_VARIABLE status3 OUTPUT_VARIABLE output3 ERROR_VARIABLE error3)
string(REGEX MATCH "c conflicts ([0-9]+) " _matched3 "${error3}")
if(NOT status3 STREQUAL "20" OR NOT CMAKE_MATCH_1 OR CMAKE_MATCH_1 STREQUAL cold42)
  message(FATAL_ERROR "seed 43 cold-restart trajectory matches seed 42\n${output3}${error3}")
endif()
endif()

if(cli_section STREQUAL "" OR cli_section STREQUAL "phases")
# --initial-phases: strict Kissat-model seeding (saved_phase_ only).
# Tiny SAT CNF: clause pairs {1,3}/{-1,3} and {2,4}/{-2,4} force 3/4 true
# and leave 1/2 free, so the seeded signs show on 1/2 (uniform positive
# would print "v 1 2 3 4 0"); --no-modes isolates saved_phase_ from
# target-phase snapshots (spec stage 1). Run twice for determinism, and
# with --strategy cdcl (explicit plain) once.
set(phases_cnf "${cli_work}/solver_cli_phases.cnf")
file(WRITE "${phases_cnf}" "p cnf 4 4\n1 3 0\n-1 3 0\n2 4 0\n-2 4 0\n")
set(phases_ok "${cli_work}/solver_cli_phases_ok.txt")
file(WRITE "${phases_ok}" "c seeded\nv -1 -2 3 4 0\n")
execute_process(COMMAND "${SOLVER}" --no-modes --initial-phases "${phases_ok}" "${phases_cnf}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "10" OR NOT output MATCHES "s SATISFIABLE"
   OR NOT output MATCHES "v -1 -2 3 4 0"
   OR NOT error MATCHES "c initial-phases=" OR NOT error MATCHES "vars=4")
  message(FATAL_ERROR "seeded phases not honored (status ${status})\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --no-modes --initial-phases "${phases_ok}" "${phases_cnf}"
                RESULT_VARIABLE status2 OUTPUT_VARIABLE output2 ERROR_VARIABLE error2)
if(NOT status2 STREQUAL "10" OR NOT output STREQUAL output2)
  message(FATAL_ERROR "seeded phases run not deterministic\n${output}${error}\n${output2}${error2}")
endif()
execute_process(COMMAND "${SOLVER}" --strategy cdcl --no-modes --initial-phases "${phases_ok}" "${phases_cnf}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "10" OR NOT output MATCHES "v -1 -2 3 4 0")
  message(FATAL_ERROR "--strategy cdcl with phases refused or wrong model (status ${status})\n${output}${error}")
endif()
# Short coverage is not an error: vars past the model fall back to polarity.
set(phases_short "${cli_work}/solver_cli_phases_short.txt")
file(WRITE "${phases_short}" "v -1 -2 0\n")
execute_process(COMMAND "${SOLVER}" --no-modes --initial-phases "${phases_short}" "${phases_cnf}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "10" OR NOT output MATCHES "v -1 -2 3 4 0"
   OR NOT error MATCHES "vars=2" OR NOT error MATCHES "declared=4")
  message(FATAL_ERROR "short phases coverage mishandled (status ${status})\n${output}${error}")
endif()
# Phases are search guidance only: an UNSAT instance stays UNSAT (exit 20).
set(phases_unsat "${cli_work}/solver_cli_phases_unsat.cnf")
file(WRITE "${phases_unsat}" "p cnf 1 2\n1 0\n-1 0\n")
set(phases_one "${cli_work}/solver_cli_phases_one.txt")
file(WRITE "${phases_one}" "v 1 0\n")
execute_process(COMMAND "${SOLVER}" --no-modes --initial-phases "${phases_one}" "${phases_unsat}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT output MATCHES "s UNSATISFIABLE")
  message(FATAL_ERROR "phases changed an UNSAT verdict (status ${status})\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --print-config --initial-phases "${phases_ok}" "${phases_cnf}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "initial_phases=")
  message(FATAL_ERROR "print-config missing initial_phases key (status ${status})\n${output}${error}")
endif()

# Malformed model files: each must exit 2 with no SAT verdict.
function(expect_phases_error phases_path)
  execute_process(COMMAND "${SOLVER}" --no-modes --initial-phases "${phases_path}" "${phases_cnf}"
                  RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
  if(NOT status STREQUAL "2" OR output MATCHES "s SATISFIABLE")
    message(FATAL_ERROR "malformed phases ${phases_path} not refused (status ${status})\n${output}${error}")
  endif()
endfunction()
set(phases_bad "${cli_work}/solver_cli_phases_bad.txt")
expect_phases_error("${cli_work}/solver_cli_phases_missing.txt")
file(WRITE "${phases_bad}" "v 1 2 2 0\n")
expect_phases_error("${phases_bad}")
file(WRITE "${phases_bad}" "v 1 3 0\n")
expect_phases_error("${phases_bad}")
file(WRITE "${phases_bad}" "v 1 2 99999999999999999999 0\n")
expect_phases_error("${phases_bad}")
file(WRITE "${phases_bad}" "v 1 2 3\n")
expect_phases_error("${phases_bad}")
file(WRITE "${phases_bad}" "v 1 2 3 4 5 0\n")
expect_phases_error("${phases_bad}")
file(WRITE "${phases_bad}" "v 1 2 3 0 1\n")
expect_phases_error("${phases_bad}")
file(WRITE "${phases_bad}" "v 0\n")
expect_phases_error("${phases_bad}")
file(WRITE "${phases_bad}" "v 1 -0 2 3 0\n")
expect_phases_error("${phases_bad}")

# Fenced modes refuse --initial-phases (plain CDCL only).
expect_usage_error(--initial-phases "${phases_ok}" --xor-gauss)
expect_usage_error(--initial-phases "${phases_ok}" --feature-transform)
expect_usage_error(--initial-phases "${phases_ok}" --binary-factor)
expect_usage_error(--initial-phases "${phases_ok}" --competitive)
expect_usage_error(--initial-phases "${phases_ok}" --cubes 2)
expect_usage_error(--initial-phases "${phases_ok}" --strategy competitive)
expect_usage_error(--initial-phases "${phases_ok}" --strategy cubes)
endif()

if(cli_section STREQUAL "" OR cli_section STREQUAL "kwrapper")
# Kissat-wrapper gate (sequential one-core wrapper): opt-in flag only,
# slice budgets from SYNSAT_KWRAP_*_S env (defaults 1.0/0.5/2.0, only
# consulted in wrapper mode), competing modes refused, tiny SAT/UNSAT
# verdicts with wrapper stats/JSON fields, and --lrup discard+resolve.
execute_process(COMMAND "${SOLVER}" --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "kissat_wrapper=false"
   OR NOT output MATCHES "kwrap_gf2_slice_seconds=1"
   OR NOT output MATCHES "kwrap_satsuma_slice_seconds=0.5")
  message(FATAL_ERROR "kissat wrapper must default off in print-config\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --kissat-wrapper --print-config "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "kissat_wrapper=true"
   OR NOT output MATCHES "strategy=kissat-wrapper")
  message(FATAL_ERROR "kissat wrapper print-config preview wrong\n${output}${error}")
endif()
expect_usage_error(--kissat-wrapper --competitive)
expect_usage_error(--kissat-wrapper --cubes 2)
expect_usage_error(--kissat-wrapper --symmetry)
expect_usage_error(--kissat-wrapper --xor-gauss)
expect_usage_error(--kissat-wrapper --feature-transform)
expect_usage_error(--kissat-wrapper --binary-factor)
expect_usage_error(--kissat-wrapper --strategy cdcl)
expect_usage_error(--kissat-wrapper --conflicts 10)
expect_usage_error(--kissat-wrapper --initial-phases "${phases_ok}")
expect_usage_error(--kissat-wrapper --proof "${cli_work}/kwrap.drup")
# Tiny SAT/UNSAT wrapper verdicts (winner slice depends on which
# external binaries are packaged beside the solver; verdicts and trust
# tiers do not).
execute_process(COMMAND "${SOLVER}" --kissat-wrapper --stats-json "${sat_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "10" OR NOT output MATCHES "s SATISFIABLE"
   OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
   OR NOT error MATCHES "\"wrapper_mode\":\"kissat-wrapper\""
   OR NOT error MATCHES "c kissat-wrapper slice=")
  message(FATAL_ERROR "tiny SAT wrapper verdict/trust wrong\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --kissat-wrapper --stats-json "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT output MATCHES "s UNSATISFIABLE"
   OR NOT error MATCHES "\"trust_tier\":\"unverified\""
   OR NOT error MATCHES "\"wrapper_mode\":\"kissat-wrapper\""
   OR NOT output MATCHES "c UNVERIFIED:")
  message(FATAL_ERROR "tiny UNSAT wrapper verdict/trust wrong\n${output}${error}")
endif()
# Zero slice budgets + bogus kissat path: every slice skips/fails and
# the plain sequential fallback decides (winning_slice=plain).
set(ENV{SYNSAT_KWRAP_GF2_S} "0")
set(ENV{SYNSAT_KWRAP_SATSUMA_S} "0")
set(ENV{SYNSAT_KWRAP_FEATURE_S} "0")
execute_process(COMMAND "${SOLVER}" --kissat-wrapper --kissat "${bogus_kissat}" --stats-json "${sat_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "10" OR NOT output MATCHES "s SATISFIABLE"
   OR NOT error MATCHES "slice=kissat outcome=could-not-start"
   OR NOT error MATCHES "\"kwrap_winning_slice\":\"plain\"")
  message(FATAL_ERROR "wrapper plain fallback (kissat unavailable) wrong\n${output}${error}")
endif()
set(ENV{SYNSAT_KWRAP_GF2_S} "")
set(ENV{SYNSAT_KWRAP_SATSUMA_S} "")
set(ENV{SYNSAT_KWRAP_FEATURE_S} "")
# Malformed slice env: usage error with the wrapper on, ignored with
# the wrapper off (wrapper-off runs stay bit-identical).
set(ENV{SYNSAT_KWRAP_GF2_S} "banana")
execute_process(COMMAND "${SOLVER}" --kissat-wrapper "${sat_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "2")
  message(FATAL_ERROR "malformed SYNSAT_KWRAP_GF2_S not refused\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" "${sat_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "10" OR NOT output MATCHES "s SATISFIABLE")
  message(FATAL_ERROR "wrapper-off run changed by kwrap env\n${output}${error}")
endif()
set(ENV{SYNSAT_KWRAP_GF2_S} "")
# --lrup with the wrapper: an unverified slice UNSAT is discarded and
# re-solved with proof recording (or slice A proves it directly), so
# the emitted proof is proof-backed and emitted.
set(kwrap_proof "${cli_work}/solver_cli_kwrap.lrup")
file(REMOVE "${kwrap_proof}")
execute_process(COMMAND "${SOLVER}" --kissat-wrapper --kissat "${bogus_kissat}" --lrup "${kwrap_proof}" --stats-json "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT output MATCHES "s UNSATISFIABLE"
   OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
   OR NOT error MATCHES "\"proof_emitted\":true"
   OR output MATCHES "c UNVERIFIED:" OR NOT EXISTS "${kwrap_proof}")
  message(FATAL_ERROR "wrapper --lrup UNSAT not proof-backed/emitted\n${output}${error}")
endif()
execute_process(COMMAND "${LRUP_CHECK}" "${input}" "${kwrap_proof}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0")
  message(FATAL_ERROR "wrapper --lrup proof failed against the original CNF\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --kissat-wrapper --certified --stats-json "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT error MATCHES "\"trust_tier\":\"proof-backed\"")
  message(FATAL_ERROR "wrapper --certified UNSAT not proof-backed\n${output}${error}")
endif()
# Guarded real-kissat wrapper smoke: only when a kissat binary sits
# beside the solver (scratch packaging via SYNSAT_KISSAT_EXE).
if(beside_kissat)
  execute_process(COMMAND "${SOLVER}" --kissat-wrapper --kissat "${beside_kissat}" --stats-json "${sat_input}"
                  RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
  if(NOT status STREQUAL "10" OR NOT output MATCHES "s SATISFIABLE"
     OR NOT error MATCHES "\"trust_tier\":\"proof-backed\"")
    message(FATAL_ERROR "wrapper real-kissat tiny SAT wrong\n${output}${error}")
  endif()
  execute_process(COMMAND "${SOLVER}" --kissat-wrapper --kissat "${beside_kissat}" --stats-json "${input}"
                  RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
  if(NOT status STREQUAL "20" OR NOT output MATCHES "s UNSATISFIABLE")
    message(FATAL_ERROR "wrapper real-kissat tiny UNSAT wrong\n${output}${error}")
  endif()
endif()

# GF(2) slice proof-by-default (gf2proof wave): with no proof requested, a
# slice-A refutation whose builder+self-check fit the remaining GF(2)
# slice budget is proof-backed (prim LRUP here); SYNSAT_KWRAP_GF2_PROOF=0
# restores the Wave-92 unverified fast accept in the same binary.
set(kwrap_prim_input "${cli_work}/solver_cli_kwrap_prim.cnf")
file(WRITE "${kwrap_prim_input}" "p cnf 2 4\n1 -2 0\n-1 2 0\n1 2 0\n-1 -2 0\n")
execute_process(COMMAND "${SOLVER}" --kissat-wrapper --print-config "${kwrap_prim_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "kwrap_gf2_proof=true")
  message(FATAL_ERROR "kwrap_gf2_proof must default on in print-config\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --kissat-wrapper --stats-json "${kwrap_prim_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT output MATCHES "s UNSATISFIABLE"
   OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
   OR NOT error MATCHES "\"kwrap_gf2_outcome\":\"proved-prim\""
   OR NOT error MATCHES "\"kwrap_winning_slice\":\"gf2\""
   OR output MATCHES "c UNVERIFIED:")
  message(FATAL_ERROR "wrapper gf2 proof-by-default (prim) wrong\n${output}${error}")
endif()
set(ENV{SYNSAT_KWRAP_GF2_PROOF} "0")
execute_process(COMMAND "${SOLVER}" --kissat-wrapper --stats-json "${kwrap_prim_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT output MATCHES "s UNSATISFIABLE"
   OR NOT error MATCHES "\"trust_tier\":\"unverified\""
   OR NOT error MATCHES "\"kwrap_gf2_outcome\":\"refuted\""
   OR NOT output MATCHES "c UNVERIFIED:")
  message(FATAL_ERROR "wrapper gf2 proof kill-switch (Wave-92 accept) wrong\n${output}${error}")
endif()
set(ENV{SYNSAT_KWRAP_GF2_PROOF} "banana")
execute_process(COMMAND "${SOLVER}" --kissat-wrapper "${kwrap_prim_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "2")
  message(FATAL_ERROR "malformed SYNSAT_KWRAP_GF2_PROOF not refused\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" "${kwrap_prim_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT output MATCHES "s UNSATISFIABLE")
  message(FATAL_ERROR "wrapper-off run changed by gf2_proof env\n${output}${error}")
endif()
set(ENV{SYNSAT_KWRAP_GF2_PROOF} "")
# Super-only tiny instance (four OR-window blocks; see
# test_xor_gauss_proof.cpp): default wrapper proves via DEFINE+GAUSS.
set(kwrap_super_input "${cli_work}/solver_cli_kwrap_super.cnf")
file(WRITE "${kwrap_super_input}" "p cnf 12 55
-1 3 4 5 6 0
-2 3 4 5 6 0
1 2 -3 5 6 0
1 2 -4 5 6 0
1 2 3 4 -5 0
1 2 3 4 -6 0
-1 -3 -5 0
-1 -3 -6 0
-1 -4 -5 0
-1 -4 -6 0
-2 -3 -5 0
-2 -3 -6 0
-2 -4 -5 0
-2 -4 -6 0
-1 7 8 9 10 0
-2 7 8 9 10 0
1 2 -7 9 10 0
1 2 -8 9 10 0
1 2 7 8 -9 0
1 2 7 8 -10 0
-1 -7 -9 0
-1 -7 -10 0
-1 -8 -9 0
-1 -8 -10 0
-2 -7 -9 0
-2 -7 -10 0
-2 -8 -9 0
-2 -8 -10 0
-3 7 8 11 12 0
-4 7 8 11 12 0
3 4 -7 11 12 0
3 4 -8 11 12 0
3 4 7 8 -11 0
3 4 7 8 -12 0
-3 -7 -11 0
-3 -7 -12 0
-3 -8 -11 0
-3 -8 -12 0
-4 -7 -11 0
-4 -7 -12 0
-4 -8 -11 0
-4 -8 -12 0
5 6 9 10 11 12 0
5 6 -9 -11 0
5 6 -9 -12 0
5 6 -10 -11 0
5 6 -10 -12 0
-5 9 10 -11 0
-5 9 10 -12 0
-6 9 10 -11 0
-6 9 10 -12 0
-5 -9 11 12 0
-5 -10 11 12 0
-6 -9 11 12 0
-6 -10 11 12 0
")
execute_process(COMMAND "${SOLVER}" --kissat-wrapper --stats-json "${kwrap_super_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT output MATCHES "s UNSATISFIABLE"
   OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
   OR NOT error MATCHES "\"kwrap_gf2_outcome\":\"proved-super\""
   OR NOT error MATCHES "\"kwrap_winning_slice\":\"gf2\""
   OR output MATCHES "c UNVERIFIED:")
  message(FATAL_ERROR "wrapper gf2 proof-by-default (super) wrong\n${output}${error}")
endif()
endif()

if(cli_section STREQUAL "" OR cli_section STREQUAL "diagnose")
# --diagnose: load + scout only, exit 0, no verdict; deterministic stdout
# report (enc_* histogram, replicated router fingerprint + tier label,
# AMO greedy clique-cover scout, XOR detector scout, Farkas detector
# scout, symmetry not probed). --stats-json is ignored in this mode.
execute_process(COMMAND "${SOLVER}" --diagnose "${sat_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0"
   OR NOT output MATCHES "c diagnose input="
   OR NOT output MATCHES "stats_json=absent"
   OR NOT output MATCHES "solving=none verdict=none"
   OR NOT output MATCHES "enc_vars=2"
   OR NOT output MATCHES "enc_clauses=2"
   OR NOT output MATCHES "enc_lits=3"
   OR NOT output MATCHES "enc_len1=1"
   OR NOT output MATCHES "enc_len2=1"
   OR NOT output MATCHES "enc_frac_binary=0.500000"
   OR NOT output MATCHES "fp_vars=2"
   OR NOT output MATCHES "fp_clauses=2"
   OR NOT output MATCHES "method=router_fingerprint_replicated"
   OR NOT output MATCHES "router_strategy rule="
   OR NOT output MATCHES "amo_scout method=greedy_binary_clique_cover"
   OR NOT output MATCHES "xor_scout prim_blocks="
   OR NOT output MATCHES "label=detector_only_no_verdict"
   OR NOT output MATCHES "farkas_scout outcome="
   OR NOT output MATCHES "label=scout_detector_only_no_verdict_claim"
   OR NOT output MATCHES "symmetry: not probed \\(use --competitive satsuma lane\\)"
   OR NOT output MATCHES "c diagnose end exit=0"
   OR output MATCHES "s SATISFIABLE"
   OR output MATCHES "s UNSATISFIABLE")
  message(FATAL_ERROR "diagnose tiny SAT report wrong (status ${status})\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --diagnose "${sat_input}"
                RESULT_VARIABLE status2 OUTPUT_VARIABLE output2 ERROR_VARIABLE error2)
if(NOT status2 STREQUAL "0" OR NOT output2 STREQUAL output)
  message(FATAL_ERROR "diagnose output not deterministic\n${output2}${error2}")
endif()
# Stdin diagnose (no positional path).
execute_process(COMMAND "${SOLVER}" --diagnose
                INPUT_FILE "${sat_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "input=stdin"
   OR NOT output MATCHES "enc_vars=2" OR NOT output MATCHES "enc_len2=1")
  message(FATAL_ERROR "stdin diagnose failed (status ${status})\n${output}${error}")
endif()
# --stats-json combined: diagnose ignores it (no JSON on stderr).
execute_process(COMMAND "${SOLVER}" --diagnose --stats-json "${sat_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "stats_json=ignored"
   OR error MATCHES "trust_tier" OR error MATCHES "\"enc_vars\"")
  message(FATAL_ERROR "diagnose must ignore --stats-json\n${output}${error}")
endif()
# XOR scout on the verdict XOR instance (prim system inconsistent).
execute_process(COMMAND "${SOLVER}" --diagnose "${verdict_xor_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0"
   OR NOT output MATCHES "xor_scout prim_blocks=[0-9]+ prim_vars="
   OR NOT output MATCHES "prim_inconsistent=1")
  message(FATAL_ERROR "diagnose XOR scout missing prim inconsistency\n${output}${error}")
endif()
# AMO greedy scout: one size-3 clique from the three pairwise binaries;
# Farkas detector abstains (rhs 0), labelled scout-only.
set(diag_amo_input "${cli_work}/solver_cli_diag_amo.cnf")
file(WRITE "${diag_amo_input}" "p cnf 3 4\n1 2 3 0\n-1 -2 0\n-1 -3 0\n-2 -3 0\n")
execute_process(COMMAND "${SOLVER}" --diagnose "${diag_amo_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0"
   OR NOT output MATCHES "amo_scout method=greedy_binary_clique_cover groups_ge3=1 groups_ge2=1 max_size=3"
   OR NOT output MATCHES "farkas_scout outcome=abstain reason=rhs_nonpositive")
  message(FATAL_ERROR "diagnose AMO/Farkas scout wrong\n${output}${error}")
endif()
# --diagnose refuses --check-proof; print-config defaults diagnose=false.
expect_usage_error(--diagnose --check-proof)
execute_process(COMMAND "${SOLVER}" --print-config "${sat_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "diagnose=false")
  message(FATAL_ERROR "print-config must default diagnose=false\n${output}${error}")
endif()
endif()

if(cli_section STREQUAL "" OR cli_section STREQUAL "retain")
# Step-1 retain matrix (D1 Farkas cert-text + D2 GF(2) builder retain):
# --specialists is the deterministic sequential competitive path (the
# detector stages run synchronously; no race winner timing involved).
# Farkas: php32 -> v1 channel; rphp(3,2) mini -> staged channel;
# gc(5,3) mini -> weighted channel (serialized as a v1 cert). A text
# --proof/--lrup request receives the certificate text, re-checked on
# the written bytes caller-side: proof-backed tier via the Farkas
# predicate with proof_recorded=false and proof_emitted=false (D1b),
# a loud stderr format line, and --check-proof farkas round-trip.
# --lrup-binary keeps the discard (proof_recorded re-solve).
set(ENV{SYNSAT_NO_FARKAS_CERT_RETAIN} "")
set(ENV{SYNSAT_NO_GF2_PROOF_RETAIN} "")
# PHP(3,2): vars x(p,h)=p*2+h+1, 3 ALO rows + 2 AMO groups (9 clauses).
set(retain_php "${cli_work}/solver_cli_retain_php32.cnf")
set(retain_php_text "p cnf 6 9\n")
foreach(p 0 1 2)
  math(EXPR a "${p} * 2 + 1")
  math(EXPR b "${p} * 2 + 2")
  string(APPEND retain_php_text "${a} ${b} 0\n")
endforeach()
foreach(h 0 1)
  foreach(pa 0 1 2)
    foreach(pb 0 1 2)
      if(pb GREATER pa)
        math(EXPR a "${pa} * 2 + ${h} + 1")
        math(EXPR b "${pb} * 2 + ${h} + 1")
        string(APPEND retain_php_text "-${a} -${b} 0\n")
      endif()
    endforeach()
  endforeach()
endforeach()
file(WRITE "${retain_php}" "${retain_php_text}")
set(retain_farkas_proof "${cli_work}/solver_cli_retain_farkas.lrup")
file(REMOVE "${retain_farkas_proof}")
execute_process(COMMAND "${SOLVER}" --specialists --lrup "${retain_farkas_proof}" --stats-json "${retain_php}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT output MATCHES "s UNSATISFIABLE"
   OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
   OR NOT error MATCHES "\"proof_recorded\":false"
   OR NOT error MATCHES "\"proof_emitted\":false"
   OR NOT error MATCHES "farkas-lane cert emitted"
   OR NOT error MATCHES "format=farkas-v1"
   OR output MATCHES "c UNVERIFIED:" OR NOT EXISTS "${retain_farkas_proof}")
  message(FATAL_ERROR "step1 Farkas v1 cert retain (--lrup) wrong\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --check-proof "${retain_php}" "${retain_farkas_proof}"
                RESULT_VARIABLE check_status OUTPUT_VARIABLE check_output ERROR_VARIABLE check_error)
if(NOT check_status STREQUAL "0"
   OR NOT check_output MATCHES "\"format\":\"farkas\""
   OR NOT check_output MATCHES "\"ok\":true")
  message(FATAL_ERROR "step1 Farkas v1 --check-proof round-trip rejected\n${check_output}${check_error}")
endif()
# Same retain through --proof (the file is a Farkas cert there too).
set(retain_farkas_drup "${cli_work}/solver_cli_retain_farkas.drup")
file(REMOVE "${retain_farkas_drup}")
execute_process(COMMAND "${SOLVER}" --specialists --proof "${retain_farkas_drup}" --stats-json "${retain_php}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
   OR NOT error MATCHES "\"proof_recorded\":false"
   OR NOT error MATCHES "\"proof_emitted\":false"
   OR NOT error MATCHES "farkas-lane cert emitted"
   OR NOT EXISTS "${retain_farkas_drup}")
  message(FATAL_ERROR "step1 Farkas v1 cert retain (--proof) wrong\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --check-proof "${retain_php}" "${retain_farkas_drup}"
                RESULT_VARIABLE check_status OUTPUT_VARIABLE check_output ERROR_VARIABLE check_error)
if(NOT check_status STREQUAL "0" OR NOT check_output MATCHES "\"format\":\"farkas\"")
  message(FATAL_ERROR "step1 Farkas --proof --check-proof round-trip rejected\n${check_output}${check_error}")
endif()
# --lrup-binary keeps the discard: white-box stderr + recorded re-solve.
set(retain_farkas_bin "${cli_work}/solver_cli_retain_farkas.lrupbin")
file(REMOVE "${retain_farkas_bin}")
execute_process(COMMAND "${SOLVER}" --specialists --lrup-binary "${retain_farkas_bin}" --stats-json "${retain_php}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
   OR NOT error MATCHES "\"proof_recorded\":true"
   OR NOT error MATCHES "\"proof_emitted\":true"
   OR NOT error MATCHES "farkas-lane UNSAT discarded"
   OR error MATCHES "farkas-lane cert emitted"
   OR NOT EXISTS "${retain_farkas_bin}")
  message(FATAL_ERROR "step1 Farkas --lrup-binary must keep discard+re-solve\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --check-proof "${retain_php}" "${retain_farkas_bin}"
                RESULT_VARIABLE check_status OUTPUT_VARIABLE check_output ERROR_VARIABLE check_error)
if(NOT check_status STREQUAL "0")
  message(FATAL_ERROR "step1 Farkas --lrup-binary re-solved proof rejected\n${check_output}${check_error}")
endif()
# Staged mini rphp(3,2) (test_farkas.cpp shape): v1 abstains, staged fires.
set(retain_rphp "${cli_work}/solver_cli_retain_rphp32.cnf")
file(WRITE "${retain_rphp}" "p cnf 18 30
1 2 3 0
4 5 6 0
7 8 9 0
-1 -4 0
-1 -7 0
-4 -7 0
-2 -5 0
-2 -8 0
-5 -8 0
-3 -6 0
-3 -9 0
-6 -9 0
-1 16 0
-4 16 0
-7 16 0
-2 17 0
-5 17 0
-8 17 0
-3 18 0
-6 18 0
-9 18 0
-16 10 11 0
-17 12 13 0
-18 14 15 0
-16 -17 -10 -12 0
-16 -17 -11 -13 0
-16 -18 -10 -14 0
-16 -18 -11 -15 0
-17 -18 -12 -14 0
-17 -18 -13 -15 0
")
set(retain_staged_proof "${cli_work}/solver_cli_retain_staged.lrup")
file(REMOVE "${retain_staged_proof}")
execute_process(COMMAND "${SOLVER}" --specialists --lrup "${retain_staged_proof}" --stats-json "${retain_rphp}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
   OR NOT error MATCHES "\"proof_recorded\":false"
   OR NOT error MATCHES "\"proof_emitted\":false"
   OR NOT error MATCHES "farkas-lane cert emitted"
   OR NOT error MATCHES "format=farkas-staged"
   OR NOT EXISTS "${retain_staged_proof}")
  message(FATAL_ERROR "step1 Farkas staged cert retain wrong\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --check-proof "${retain_rphp}" "${retain_staged_proof}"
                RESULT_VARIABLE check_status OUTPUT_VARIABLE check_output ERROR_VARIABLE check_error)
if(NOT check_status STREQUAL "0"
   OR NOT check_output MATCHES "\"format\":\"farkas-staged\"")
  message(FATAL_ERROR "step1 Farkas staged --check-proof round-trip rejected\n${check_output}${check_error}")
endif()
# farkas_check --verify format dispatch: with neither --staged nor
# --weighted the cert header ("c farkas-cert v2-staged" vs v1) selects
# the checker, matching synsat --check-proof above; an explicit flag
# still wins. The sibling binary is derived from SOLVER's directory
# (same pattern as the beside-solver kissat smoke below); guarded on
# existence because this script is also run against lone synsat builds.
get_filename_component(dispatch_bindir "${SOLVER}" DIRECTORY)
if(WIN32)
  set(dispatch_farkas_check "${dispatch_bindir}/farkas_check.exe")
else()
  set(dispatch_farkas_check "${dispatch_bindir}/farkas_check")
endif()
if(EXISTS "${dispatch_farkas_check}")
  function(expect_staged_verify_rejected dispatch_cnf dispatch_cert dispatch_label)
    execute_process(COMMAND "${dispatch_farkas_check}" --verify "${dispatch_cnf}" "${dispatch_cert}"
                    RESULT_VARIABLE dispatch_status OUTPUT_VARIABLE dispatch_output ERROR_VARIABLE dispatch_error)
    if(NOT dispatch_status STREQUAL "1")
      message(FATAL_ERROR "farkas_check auto-dispatch accepted ${dispatch_label} (status ${dispatch_status})\n${dispatch_output}${dispatch_error}")
    endif()
    execute_process(COMMAND "${dispatch_farkas_check}" --staged --verify "${dispatch_cnf}" "${dispatch_cert}"
                    RESULT_VARIABLE dispatch_status OUTPUT_VARIABLE dispatch_output ERROR_VARIABLE dispatch_error)
    if(NOT dispatch_status STREQUAL "1")
      message(FATAL_ERROR "farkas_check --staged accepted ${dispatch_label} (status ${dispatch_status})\n${dispatch_output}${dispatch_error}")
    endif()
  endfunction()
  # Valid staged cert verifies WITHOUT --staged (auto-dispatch) and
  # with it; the JSON carries staged:true either way.
  execute_process(COMMAND "${dispatch_farkas_check}" --verify "${retain_rphp}" "${retain_staged_proof}"
                  RESULT_VARIABLE dispatch_status OUTPUT_VARIABLE dispatch_output ERROR_VARIABLE dispatch_error)
  if(NOT dispatch_status STREQUAL "0" OR NOT dispatch_output MATCHES "\"staged\":true"
     OR NOT dispatch_output MATCHES "\"ok\":true" OR NOT dispatch_output MATCHES "\"rows\":17")
    message(FATAL_ERROR "farkas_check --verify did not auto-dispatch staged cert\n${dispatch_output}${dispatch_error}")
  endif()
  execute_process(COMMAND "${dispatch_farkas_check}" --staged --verify "${retain_rphp}" "${retain_staged_proof}"
                  RESULT_VARIABLE dispatch_status OUTPUT_VARIABLE dispatch_output ERROR_VARIABLE dispatch_error)
  if(NOT dispatch_status STREQUAL "0" OR NOT dispatch_output MATCHES "\"staged\":true")
    message(FATAL_ERROR "farkas_check --staged --verify rejected valid staged cert\n${dispatch_output}${dispatch_error}")
  endif()
  # Leading comment lines before the magic still dispatch (parsers
  # accept them; the sniff skips non-magic comment lines).
  file(READ "${retain_staged_proof}" dispatch_staged_text)
  file(WRITE "${cli_work}/solver_cli_dispatch_leading.cert"
    "c leading comment\n${dispatch_staged_text}")
  execute_process(COMMAND "${dispatch_farkas_check}" --verify "${retain_rphp}" "${cli_work}/solver_cli_dispatch_leading.cert"
                  RESULT_VARIABLE dispatch_status OUTPUT_VARIABLE dispatch_output ERROR_VARIABLE dispatch_error)
  if(NOT dispatch_status STREQUAL "0" OR NOT dispatch_output MATCHES "\"staged\":true")
    message(FATAL_ERROR "farkas_check auto-dispatch failed with leading comment\n${dispatch_output}${dispatch_error}")
  endif()
  # Valid v1 cert verifies WITHOUT any flag on the plain v1 path and
  # with --weighted (v1 checker); no staged:true key either way.
  execute_process(COMMAND "${dispatch_farkas_check}" --verify "${retain_php}" "${retain_farkas_proof}"
                  RESULT_VARIABLE dispatch_status OUTPUT_VARIABLE dispatch_output ERROR_VARIABLE dispatch_error)
  if(NOT dispatch_status STREQUAL "0" OR NOT dispatch_output MATCHES "\"ok\":true"
     OR dispatch_output MATCHES "\"staged\":true")
    message(FATAL_ERROR "farkas_check --verify broke plain v1 cert\n${dispatch_output}${dispatch_error}")
  endif()
  execute_process(COMMAND "${dispatch_farkas_check}" --weighted --verify "${retain_php}" "${retain_farkas_proof}"
                  RESULT_VARIABLE dispatch_status OUTPUT_VARIABLE dispatch_output ERROR_VARIABLE dispatch_error)
  if(NOT dispatch_status STREQUAL "0" OR NOT dispatch_output MATCHES "\"weighted\":true")
    message(FATAL_ERROR "farkas_check --weighted broke v1 cert\n${dispatch_output}${dispatch_error}")
  endif()
  # Explicit flags win over the header: --staged rejects a v1 cert and
  # --weighted rejects a staged cert (both were accepted above via
  # auto-dispatch / their matching flag).
  execute_process(COMMAND "${dispatch_farkas_check}" --staged --verify "${retain_php}" "${retain_farkas_proof}"
                  RESULT_VARIABLE dispatch_status OUTPUT_VARIABLE dispatch_output ERROR_VARIABLE dispatch_error)
  if(NOT dispatch_status STREQUAL "1")
    message(FATAL_ERROR "explicit --staged must win over v1 header (status ${dispatch_status})\n${dispatch_output}${dispatch_error}")
  endif()
  execute_process(COMMAND "${dispatch_farkas_check}" --weighted --verify "${retain_rphp}" "${retain_staged_proof}"
                  RESULT_VARIABLE dispatch_status OUTPUT_VARIABLE dispatch_output ERROR_VARIABLE dispatch_error)
  if(NOT dispatch_status STREQUAL "1")
    message(FATAL_ERROR "explicit --weighted must win over staged header (status ${dispatch_status})\n${dispatch_output}${dispatch_error}")
  endif()
  # Negative mutants of the staged cert must reject in BOTH modes.
  string(REPLACE "row 0 T1 ge 1 1 2 3" "row 0 T1 ge 1 9 2 3" dispatch_bad_text "${dispatch_staged_text}")
  if(dispatch_bad_text STREQUAL dispatch_staged_text)
    message(FATAL_ERROR "dispatch row-literal mutation did not apply")
  endif()
  file(WRITE "${cli_work}/solver_cli_dispatch_bad_row.cert" "${dispatch_bad_text}")
  expect_staged_verify_rejected("${retain_rphp}" "${cli_work}/solver_cli_dispatch_bad_row.cert" "row-literal mutant")
  string(REPLACE "term 0 1" "term 0 -1" dispatch_bad_text "${dispatch_staged_text}")
  if(dispatch_bad_text STREQUAL dispatch_staged_text)
    message(FATAL_ERROR "dispatch term-flip mutation did not apply")
  endif()
  file(WRITE "${cli_work}/solver_cli_dispatch_bad_term.cert" "${dispatch_bad_text}")
  expect_staged_verify_rejected("${retain_rphp}" "${cli_work}/solver_cli_dispatch_bad_term.cert" "term-flip mutant")
  string(REGEX MATCH "c formula_id_original ([0-9a-f]+)" _dispatch_id_match "${dispatch_staged_text}")
  if(NOT CMAKE_MATCH_1)
    message(FATAL_ERROR "dispatch staged cert carries no formula_id_original")
  endif()
  string(REPLACE "${CMAKE_MATCH_1}" "0000000000000000000000000000000000000000000000000000000000000000" dispatch_bad_text "${dispatch_staged_text}")
  file(WRITE "${cli_work}/solver_cli_dispatch_bad_id.cert" "${dispatch_bad_text}")
  expect_staged_verify_rejected("${retain_rphp}" "${cli_work}/solver_cli_dispatch_bad_id.cert" "wrong-formula-id mutant")
  expect_staged_verify_rejected("${retain_php}" "${retain_staged_proof}" "staged cert against wrong CNF")
  string(SUBSTRING "${dispatch_staged_text}" 0 100 dispatch_bad_text)
  file(WRITE "${cli_work}/solver_cli_dispatch_truncated.cert" "${dispatch_bad_text}")
  expect_staged_verify_rejected("${retain_rphp}" "${cli_work}/solver_cli_dispatch_truncated.cert" "truncated staged cert")
  string(REPLACE "c farkas-cert v2-staged" "c farkas-cert v1" dispatch_bad_text "${dispatch_staged_text}")
  if(dispatch_bad_text STREQUAL dispatch_staged_text)
    message(FATAL_ERROR "dispatch header mutation did not apply")
  endif()
  file(WRITE "${cli_work}/solver_cli_dispatch_bad_header.cert" "${dispatch_bad_text}")
  expect_staged_verify_rejected("${retain_rphp}" "${cli_work}/solver_cli_dispatch_bad_header.cert" "header-version mutant")
else()
  message(STATUS "farkas_check dispatch cases skipped (no farkas_check beside SOLVER)")
endif()
# Weighted mini gc(5,3) (test_farkas.cpp shape): v1+staged abstain,
# weighted fires and serializes as a v1 cert.
set(retain_gc "${cli_work}/solver_cli_retain_gc53.cnf")
set(retain_gc_text "p cnf 15 29\n")
foreach(v 0 1 2 3 4)
  math(EXPR a "${v} * 3 + 1")
  math(EXPR b "${v} * 3 + 2")
  math(EXPR c "${v} * 3 + 3")
  string(APPEND retain_gc_text "${a} ${b} ${c} 0\n")
endforeach()
foreach(edge "0 1" "0 2" "0 3" "1 2" "1 3" "2 3" "0 4" "1 4")
  string(REPLACE " " ";" edge_pair "${edge}")
  list(GET edge_pair 0 ea)
  list(GET edge_pair 1 eb)
  foreach(col 0 1 2)
    math(EXPR a "${ea} * 3 + ${col} + 1")
    math(EXPR b "${eb} * 3 + ${col} + 1")
    string(APPEND retain_gc_text "-${a} -${b} 0\n")
  endforeach()
endforeach()
file(WRITE "${retain_gc}" "${retain_gc_text}")
set(retain_weighted_proof "${cli_work}/solver_cli_retain_weighted.lrup")
file(REMOVE "${retain_weighted_proof}")
execute_process(COMMAND "${SOLVER}" --specialists --lrup "${retain_weighted_proof}" --stats-json "${retain_gc}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
   OR NOT error MATCHES "\"proof_emitted\":false"
   OR NOT error MATCHES "farkas-lane cert emitted"
   OR NOT error MATCHES "format=farkas-v1"
   OR NOT error MATCHES "weighted=1"
   OR NOT EXISTS "${retain_weighted_proof}")
  message(FATAL_ERROR "step1 Farkas weighted cert retain wrong\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --check-proof "${retain_gc}" "${retain_weighted_proof}"
                RESULT_VARIABLE check_status OUTPUT_VARIABLE check_output ERROR_VARIABLE check_error)
if(NOT check_status STREQUAL "0" OR NOT check_output MATCHES "\"format\":\"farkas\"")
  message(FATAL_ERROR "step1 Farkas weighted --check-proof round-trip rejected\n${check_output}${check_error}")
endif()
# Emit-failure fallback: an unwritable --lrup path fails the cert emit,
# falls back to discard+re-solve, and the final emission errors (exit 2).
execute_process(COMMAND "${SOLVER}" --specialists --lrup "${cli_work}/solver_cli_retain_nodir/proof.lrup" --stats-json "${retain_php}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "2"
   OR NOT error MATCHES "farkas-lane cert emit failed"
   OR NOT error MATCHES "cannot open proof output")
  message(FATAL_ERROR "step1 Farkas emit-failure fallback wrong (status ${status})\n${output}${error}")
endif()
# Kill switch: no cert retain -> discard + recorded re-solve as before.
set(ENV{SYNSAT_NO_FARKAS_CERT_RETAIN} "1")
set(retain_killed_proof "${cli_work}/solver_cli_retain_killed.lrup")
file(REMOVE "${retain_killed_proof}")
execute_process(COMMAND "${SOLVER}" --specialists --lrup "${retain_killed_proof}" --stats-json "${retain_php}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT error MATCHES "\"proof_recorded\":true"
   OR NOT error MATCHES "\"proof_emitted\":true"
   OR NOT error MATCHES "farkas-lane UNSAT discarded"
   OR error MATCHES "farkas-lane cert emitted")
  message(FATAL_ERROR "step1 SYNSAT_NO_FARKAS_CERT_RETAIN=1 must restore discard\n${output}${error}")
endif()
set(ENV{SYNSAT_NO_FARKAS_CERT_RETAIN} "")
endif()
if(cli_section STREQUAL "" OR cli_section STREQUAL "gf2")
# GF(2) builder retain (D2): prim text+binary and super text retain are
# exercised in race mode on the frozen30 lightsout/or_randxor instances
# (there the CDCL lanes need >>60s while the builders take <0.3s, so the
# synchronous specialist stage wins deterministically in practice; on
# tiny instances a CDCL-lane win is indistinguishable from a builder
# abstain at CLI level, so tiny-instance cases below assert only the
# fence/discard semantics). The deterministic abstain/fence matrix is
# unit-tested at library level in test_xor_gauss_proof.cpp (sequential
# competitive_search). Extraction needs a python3/python on PATH for
# lzma; without one these race cases are skipped (guarded smoke).
find_program(retain_python NAMES python3 python)
if(retain_python)
  get_filename_component(retain_test_dir "${CMAKE_CURRENT_LIST_FILE}" DIRECTORY)
  get_filename_component(retain_src_root "${retain_test_dir}" DIRECTORY)
  set(retain_lightsout "${cli_work}/solver_cli_retain_lightsout.cnf")
  set(retain_randxor "${cli_work}/solver_cli_retain_randxor.cnf")
  # Decompress via a script file (not -c): on Windows the resolved
  # python is often a .bat shim, which CreateProcess cannot launch
  # directly -- cmd /c dispatches it (verified), and a script file
  # avoids all -c quoting through the shim.
  file(WRITE "${cli_work}/solver_cli_extract_xz.py"
    "import lzma,sys\nopen(sys.argv[2],'wb').write(lzma.decompress(open(sys.argv[1],'rb').read()))\n")
  if(WIN32)
    set(retain_python_cmd cmd /c "${retain_python}")
  else()
    set(retain_python_cmd "${retain_python}")
  endif()
  foreach(retain_pair
      "${retain_src_root}/tools/frozen30/0efcbd10294eb001b16b4d126923372f-lightsout_sat_23_unbounded_direct_random50_2_unsat.sanitized.cnf.xz|${retain_lightsout}"
      "${retain_src_root}/tools/frozen30/0be1e12a8e7282d1a4e389bb90f6dbc7-or_randxor_k3_n600_m600.cnf.xz|${retain_randxor}")
    string(REPLACE "|" ";" retain_pair_list "${retain_pair}")
    list(GET retain_pair_list 0 retain_xz_in)
    list(GET retain_pair_list 1 retain_cnf_out)
    execute_process(COMMAND ${retain_python_cmd} "${cli_work}/solver_cli_extract_xz.py" "${retain_xz_in}" "${retain_cnf_out}"
                    RESULT_VARIABLE retain_status ERROR_VARIABLE retain_error)
    if(NOT retain_status STREQUAL "0" OR NOT EXISTS "${retain_cnf_out}")
      message(FATAL_ERROR "step1 frozen GF2 extraction failed: ${retain_error}")
    endif()
  endforeach()
  # Prim text retain (lightsout).
  set(retain_prim_proof "${cli_work}/solver_cli_retain_prim.lrup")
  file(REMOVE "${retain_prim_proof}")
  execute_process(COMMAND "${SOLVER}" --competitive --lrup "${retain_prim_proof}" --stats-json "${retain_lightsout}"
                  RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
  if(NOT status STREQUAL "20" OR NOT output MATCHES "s UNSATISFIABLE"
     OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
     OR NOT error MATCHES "\"proof_recorded\":true"
     OR NOT error MATCHES "\"proof_emitted\":true"
     OR NOT error MATCHES "xor-gauss competitive proof emitted"
     OR NOT error MATCHES "kind=prim"
     OR output MATCHES "c UNVERIFIED:" OR NOT EXISTS "${retain_prim_proof}")
    message(FATAL_ERROR "step1 GF2 prim text retain wrong\n${output}${error}")
  endif()
  execute_process(COMMAND "${SOLVER}" --check-proof "${retain_lightsout}" "${retain_prim_proof}"
                  RESULT_VARIABLE check_status OUTPUT_VARIABLE check_output ERROR_VARIABLE check_error)
  if(NOT check_status STREQUAL "0" OR NOT check_output MATCHES "\"format\":\"lrup\"")
    message(FATAL_ERROR "step1 GF2 prim text proof rejected by --check-proof\n${check_output}${check_error}")
  endif()
  # Prim binary retain (lightsout).
  set(retain_prim_bin "${cli_work}/solver_cli_retain_prim.lrupbin")
  file(REMOVE "${retain_prim_bin}")
  execute_process(COMMAND "${SOLVER}" --competitive --lrup-binary "${retain_prim_bin}" --stats-json "${retain_lightsout}"
                  RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
  if(NOT status STREQUAL "20" OR NOT error MATCHES "\"proof_recorded\":true"
     OR NOT error MATCHES "\"proof_emitted\":true"
     OR NOT error MATCHES "xor-gauss competitive proof emitted"
     OR NOT error MATCHES "kind=prim" OR NOT EXISTS "${retain_prim_bin}")
    message(FATAL_ERROR "step1 GF2 prim binary retain wrong\n${output}${error}")
  endif()
  execute_process(COMMAND "${SOLVER}" --check-proof "${retain_lightsout}" "${retain_prim_bin}"
                  RESULT_VARIABLE check_status OUTPUT_VARIABLE check_output ERROR_VARIABLE check_error)
  if(NOT check_status STREQUAL "0" OR NOT check_output MATCHES "\"format\":\"lrup-binary\"")
    message(FATAL_ERROR "step1 GF2 prim binary proof rejected by --check-proof\n${check_output}${check_error}")
  endif()
  # Super text retain (or_randxor).
  set(retain_super_proof "${cli_work}/solver_cli_retain_super.lrup")
  file(REMOVE "${retain_super_proof}")
  execute_process(COMMAND "${SOLVER}" --competitive --lrup "${retain_super_proof}" --stats-json "${retain_randxor}"
                  RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
  if(NOT status STREQUAL "20" OR NOT error MATCHES "\"trust_tier\":\"proof-backed\""
     OR NOT error MATCHES "\"proof_recorded\":true"
     OR NOT error MATCHES "\"proof_emitted\":true"
     OR NOT error MATCHES "xor-gauss competitive proof emitted"
     OR NOT error MATCHES "kind=super"
     OR output MATCHES "c UNVERIFIED:" OR NOT EXISTS "${retain_super_proof}")
    message(FATAL_ERROR "step1 GF2 super text retain wrong\n${output}${error}")
  endif()
  execute_process(COMMAND "${SOLVER}" --check-proof "${retain_randxor}" "${retain_super_proof}"
                  RESULT_VARIABLE check_status OUTPUT_VARIABLE check_output ERROR_VARIABLE check_error)
  if(NOT check_status STREQUAL "0" OR NOT check_output MATCHES "\"ok\":true")
    message(FATAL_ERROR "step1 GF2 super text proof rejected by --check-proof\n${check_output}${check_error}")
  endif()
  # Super with --lrup-binary: the builder abstains (binary cannot express
  # DEFINE+GAUSS) and the CDCL lanes cannot solve randxor in 5s, so the
  # verdict is UNKNOWN with no GF(2) emission.
  set(retain_super_bin "${cli_work}/solver_cli_retain_super.lrupbin")
  file(REMOVE "${retain_super_bin}")
  execute_process(COMMAND "${SOLVER}" --competitive --lrup-binary "${retain_super_bin}" --time-limit 5 --stats-json "${retain_randxor}"
                  RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
  if(NOT status STREQUAL "0" OR NOT output MATCHES "s UNKNOWN"
     OR error MATCHES "xor-gauss competitive proof emitted")
    message(FATAL_ERROR "step1 GF2 super binary must abstain (UNKNOWN@5)\n${output}${error}")
  endif()
  # GF(2) kill switch restores fencing: lightsout cannot solve in 5s
  # without the builder, and no GF(2) proof is emitted.
  set(ENV{SYNSAT_NO_GF2_PROOF_RETAIN} "1")
  execute_process(COMMAND "${SOLVER}" --competitive --lrup "${cli_work}/solver_cli_retain_gf2_killed.lrup" --time-limit 5 --stats-json "${retain_lightsout}"
                  RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
  if(NOT status STREQUAL "0" OR NOT output MATCHES "s UNKNOWN"
     OR error MATCHES "xor-gauss competitive proof emitted"
     OR error MATCHES "gf2-proof retain enabled")
    message(FATAL_ERROR "step1 SYNSAT_NO_GF2_PROOF_RETAIN=1 must restore fencing\n${output}${error}")
  endif()
  set(ENV{SYNSAT_NO_GF2_PROOF_RETAIN} "")
else()
  message(STATUS "step1 GF2 frozen race cases skipped (no python3/python for xz extraction)")
endif()
# GF(2) under --proof (DRUP): specialist stays fenced, discard+re-solve
# (tiny prim instance under --competitive; outcome semantics only).
set(retain_gf2_drup "${cli_work}/solver_cli_retain_gf2.drup")
file(REMOVE "${retain_gf2_drup}")
execute_process(COMMAND "${SOLVER}" --competitive --proof "${retain_gf2_drup}" --stats-json "${verdict_xor_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT error MATCHES "\"proof_recorded\":true"
   OR NOT error MATCHES "specialist lanes fenced off"
   OR error MATCHES "xor-gauss competitive proof emitted"
   OR NOT EXISTS "${retain_gf2_drup}")
  message(FATAL_ERROR "step1 GF2 --proof must stay fenced + discard\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --check-proof "${verdict_xor_input}" "${retain_gf2_drup}"
                RESULT_VARIABLE check_status OUTPUT_VARIABLE check_output ERROR_VARIABLE check_error)
if(NOT check_status STREQUAL "0")
  message(FATAL_ERROR "step1 GF2 --proof re-solved proof rejected\n${check_output}${check_error}")
endif()
endif()

if(cli_section STREQUAL "" OR cli_section STREQUAL "dense")
# R12 dense-cap parse-time diagnostic (F13): a header declaring more
# than kMaxDenseVariable (1<<24) variables must emit an explicit
# diagnostic naming the declared count and the cap at parse time
# (stderr "c dense-cap:" line), instead of only a post-solve tier
# downgrade. Diagnostic only: verdict/exit semantics are preserved --
# plain UNSAT/SAT keep exit 20/10, at-cap (16777216) and under-cap
# inputs emit no diagnostic, and the competitive path keeps its
# pre-existing refusal of over-cap scopes (exit 2 from
# Solver::ensure_variable, whose message now also names the cap; the
# parse diagnostic precedes it). The synthetic files are tiny (the
# huge count is header-only), and SAT uses --no-model so no
# 16M-variable model line is printed. The diagnostic fires once per
# process even though stats-json re-reads the input for enc_*.
set(dense_cap_over_unsat "${cli_work}/solver_cli_densecap_over_unsat.cnf")
file(WRITE "${dense_cap_over_unsat}" "p cnf 16777217 2\n1 0\n-1 0\n")
set(dense_cap_over_sat "${cli_work}/solver_cli_densecap_over_sat.cnf")
file(WRITE "${dense_cap_over_sat}" "p cnf 16777217 1\n1 0\n")
set(dense_cap_at_unsat "${cli_work}/solver_cli_densecap_at_unsat.cnf")
file(WRITE "${dense_cap_at_unsat}" "p cnf 16777216 2\n1 0\n-1 0\n")
execute_process(COMMAND "${SOLVER}" --stats-json "${dense_cap_over_unsat}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
string(REGEX MATCHALL "dense-cap:" dense_cap_hits "${error}")
list(LENGTH dense_cap_hits dense_cap_hit_count)
if(NOT status STREQUAL "20" OR NOT output MATCHES "s UNSATISFIABLE"
   OR NOT error MATCHES "dense-cap: declared variables 16777217 exceeds the dense-variable cap 16777216"
   OR NOT dense_cap_hit_count EQUAL 1)
  message(FATAL_ERROR "R12 over-cap plain UNSAT parse diagnostic wrong\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --no-model "${dense_cap_over_sat}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "10" OR NOT output MATCHES "s SATISFIABLE"
   OR NOT error MATCHES "dense-cap: declared variables 16777217 exceeds the dense-variable cap 16777216")
  message(FATAL_ERROR "R12 over-cap plain SAT parse diagnostic wrong\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --diagnose "${dense_cap_over_unsat}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "enc_vars=16777217"
   OR NOT error MATCHES "dense-cap: declared variables 16777217 exceeds the dense-variable cap 16777216"
   OR output MATCHES "s SATISFIABLE" OR output MATCHES "s UNSATISFIABLE")
  message(FATAL_ERROR "R12 over-cap diagnose parse diagnostic wrong\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --competitive --competitive-threads 1 "${dense_cap_over_unsat}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "2"
   OR NOT error MATCHES "dense-cap: declared variables 16777217 exceeds the dense-variable cap 16777216"
   OR NOT error MATCHES "dense storage budget \\(cap 16777216\\)")
  message(FATAL_ERROR "R12 over-cap competitive semantics changed\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" "${dense_cap_at_unsat}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT output MATCHES "s UNSATISFIABLE"
   OR error MATCHES "dense-cap:")
  message(FATAL_ERROR "R12 at-cap input must emit no dense-cap diagnostic\n${output}${error}")
endif()
execute_process(COMMAND "${SOLVER}" --no-model "${sat_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "10" OR NOT output MATCHES "s SATISFIABLE"
   OR error MATCHES "dense-cap:")
  message(FATAL_ERROR "R12 under-cap input must emit no dense-cap diagnostic\n${output}${error}")
endif()

# R6 .xz input: the checked-in tiny .cnf.xz (payload "p cnf 3 3..." SAT)
# must give the identical verdict/exit as its decompressed plain twin in
# a SYNSAT_WITH_XZ build, and the historic exit-2 remedy rejection in
# the default build.
get_filename_component(_solver_cli_src_dir "${CMAKE_CURRENT_LIST_FILE}" DIRECTORY)
set(r6_xz_fixture "${_solver_cli_src_dir}/data/xz_tiny.cnf.xz")
set(r6_plain_twin "${cli_work}/solver_cli_r6_twin.cnf")
file(WRITE "${r6_plain_twin}" "p cnf 3 3\n1 2 0\n-1 3 0\n2 -3 0\n")
execute_process(COMMAND "${SOLVER}" --no-model "${r6_plain_twin}"
                RESULT_VARIABLE r6_plain_status OUTPUT_VARIABLE r6_plain_output ERROR_VARIABLE r6_plain_error)
if(SYNSAT_WITH_XZ)
  execute_process(COMMAND "${SOLVER}" --no-model "${r6_xz_fixture}"
                  RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
  if(NOT status STREQUAL r6_plain_status OR NOT output STREQUAL r6_plain_output
     OR NOT status STREQUAL "10" OR NOT output MATCHES "s SATISFIABLE")
    message(FATAL_ERROR "R6 .xz verdict/exit differs from decompressed twin (${status} vs ${r6_plain_status})\n${output}${error}\nvs plain:\n${r6_plain_output}${r6_plain_error}")
  endif()
else()
  execute_process(COMMAND "${SOLVER}" --no-model "${r6_xz_fixture}"
                  RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
  if(NOT status STREQUAL "2" OR NOT error MATCHES "xz input not supported in this build"
     OR output MATCHES "s SATISFIABLE")
    message(FATAL_ERROR "R6 default build must reject .xz with remedy exit 2 (${status})\n${output}${error}")
  endif()
endif()
endif()

if(cli_section STREQUAL "")
  message(STATUS "solver_cli: PASS (all sections)")
else()
  message(STATUS "solver_cli[${cli_section}]: PASS (single-section run; unset SUBTEST runs all sections)")
endif()
