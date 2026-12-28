# external_modes_cli.cmake - Phase 10b CLI spec for the sequential
# external modes of the C solver: --symmetry (satsuma fix), the shared
# --dump-transformed-cnf, and --kissat-wrapper slices A-C + main kissat.
# Behavior/messages are ported from tests/solver_cli.cmake (fence,
# verdict and kwrapper sections); the helpers are the portable fake
# child (cf_fake_helper_child.c, mode via CF_FAKE_*_MODE env), so no
# real satsuma/kissat binary is required. The --certified sub-cases of
# the upstream kwrapper section are NOT ported: --certified stays
# deferred in cfull (Phase 12+), a documented divergence.
#
# Variables: EXE, FAKE_HELPER, optional LRUP_CHECK (empty skips the
# guarded proof-check sub-cases), optional WORK_DIR.
if(NOT EXE)
  message(FATAL_ERROR "EXE not set")
endif()
if(NOT FAKE_HELPER)
  message(FATAL_ERROR "FAKE_HELPER not set")
endif()
if(NOT WORK_DIR)
  set(WORK_DIR "${CMAKE_CURRENT_BINARY_DIR}")
endif()
set(work "${WORK_DIR}/external_modes_cli")
file(MAKE_DIRECTORY "${work}")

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
    message(FATAL_ERROR "${what}: [${needle}] missing in\n${haystack}")
  endif()
endfunction()

function(expect_not_contains haystack needle what)
  string(FIND "${haystack}" "${needle}" _pos)
  if(NOT _pos EQUAL -1)
    message(FATAL_ERROR "${what}: unexpected [${needle}] in\n${haystack}")
  endif()
endfunction()

set(unsat_input "${work}/tiny_unsat.cnf")
file(WRITE "${unsat_input}" "p cnf 1 2\n1 0\n-1 0\n")
set(sat_input "${work}/tiny_sat.cnf")
file(WRITE "${sat_input}" "p cnf 2 2\n1 2 0\n-1 0\n")
set(prim_input "${work}/kwrap_prim.cnf")
file(WRITE "${prim_input}" "p cnf 2 4\n1 -2 0\n-1 2 0\n1 2 0\n-1 -2 0\n")
set(feature_input "${work}/feature.cnf")
file(WRITE "${feature_input}"
  "p cnf 6 14\n-1 2 -3 4 -5 6 0\n1 -2 -3 4 -5 6 0\n-1 2 3 -4 -5 6 0\n1 -2 3 -4 -5 6 0\n-1 2 -3 4 5 -6 0\n1 -2 -3 4 5 -6 0\n-1 2 3 -4 5 -6 0\n1 -2 3 -4 5 -6 0\n1 0\n-2 0\n3 0\n-4 0\n5 0\n-6 0\n")
set(k23_input "${work}/k23.cnf")
file(WRITE "${k23_input}" "p cnf 5 6\n1 3 0\n1 4 0\n1 5 0\n2 3 0\n2 4 0\n2 5 0\n")
set(phases_ok "${work}/phases_ok.txt")
file(WRITE "${phases_ok}" "c seeded\nv -1 -2 3 4 0\n")
set(bogus_kissat "${work}/no-kissat-here/kissat.exe")
set(bogus_satsuma "${work}/no-satsuma-here/satsuma.exe")

# ---------------- --symmetry ----------------
# print-config preview (unfenced + fenced + limit + dump echo)
run_case(out err rc ${EXE} --symmetry --satsuma "${FAKE_HELPER}" --symmetry-limit 2.5 --dump-transformed-cnf "${work}/pc_dump.cnf" --print-config "${sat_input}")
expect_eq("${rc}" "0" "symmetry print-config exit")
expect_contains("${out}" "symmetry=true" "symmetry print-config on")
expect_contains("${out}" "strategy=symmetry" "symmetry strategy preview")
expect_contains("${out}" "satsuma=${FAKE_HELPER}" "satsuma explicit preview")
expect_contains("${out}" "symmetry_limit=2.5" "symmetry_limit preview")
expect_contains("${out}" "dump_transformed_cnf=${work}/pc_dump.cnf" "dump preview")

run_case(out err rc ${EXE} --symmetry --lrup "${work}/pc_fence.lrup" --print-config "${sat_input}")
expect_eq("${rc}" "0" "symmetry fenced print-config exit")
expect_contains("${out}" "symmetry=false" "symmetry fenced preview off")
expect_contains("${out}" "strategy=cdcl" "symmetry fenced strategy cdcl")

# helper missing (explicit bogus path): not applied, plain verdict
run_case(out err rc ${EXE} --symmetry --satsuma "${bogus_satsuma}" --stats-json "${unsat_input}")
expect_eq("${rc}" "20" "symmetry missing exit")
expect_contains("${err}" "c symmetry satsuma ${bogus_satsuma}" "symmetry missing log")
expect_contains("${err}" "not applied: could not start satsuma" "symmetry missing why")
expect_contains("${out}" "c UNVERIFIED: UNSAT without proof recording" "symmetry missing generic unverified line")
expect_contains("${err}" "\"trust_tier\":\"unverified\"" "symmetry missing tier")

# fake apply_sat: transformed SAT with exact projected model
set(ENV{CF_FAKE_SATSUMA_MODE} "apply_sat")
run_case(out err rc ${EXE} --symmetry --satsuma "${FAKE_HELPER}" --stats-json "${sat_input}")
set(ENV{CF_FAKE_SATSUMA_MODE} "")
expect_eq("${rc}" "10" "symmetry apply_sat exit")
expect_contains("${out}" "s SATISFIABLE" "symmetry apply_sat verdict")
expect_contains("${out}" "v -1 2 0" "symmetry apply_sat model")
expect_contains("${err}" "c symmetry satsuma" "symmetry apply_sat log")
expect_not_contains("${err}" "not applied" "symmetry apply_sat applied")
expect_contains("${err}" "\"transform_applied\":true" "symmetry apply_sat transform")
expect_contains("${err}" "\"satsuma_vars_before\":2" "satsuma telemetry vars before")
expect_contains("${err}" "\"satsuma_clauses_before\":2" "satsuma telemetry clauses before")
expect_contains("${err}" "\"satsuma_clauses_after\":3" "satsuma telemetry clauses after")

# --strategy symmetry == --symmetry
set(ENV{CF_FAKE_SATSUMA_MODE} "apply_sat")
run_case(out err rc ${EXE} --strategy symmetry --satsuma "${FAKE_HELPER}" --stats-json "${sat_input}")
set(ENV{CF_FAKE_SATSUMA_MODE} "")
expect_eq("${rc}" "10" "strategy symmetry exit")
expect_contains("${err}" "\"transform_applied\":true" "strategy symmetry transform")

# fake refute: satsuma self-refutation presets UNSAT unverified
set(ENV{CF_FAKE_SATSUMA_MODE} "refute")
run_case(out err rc ${EXE} --symmetry --satsuma "${FAKE_HELPER}" --stats-json "${unsat_input}")
set(ENV{CF_FAKE_SATSUMA_MODE} "")
expect_eq("${rc}" "20" "symmetry refute exit")
expect_contains("${err}" "applied refuted" "symmetry refute log")
expect_contains("${out}" "c UNVERIFIED: symmetry breaking (satsuma)" "symmetry refute line")
expect_contains("${err}" "\"transform_applied\":true" "symmetry refute transform")

# fake identity: applied but identical ids
set(ENV{CF_FAKE_SATSUMA_MODE} "identity")
run_case(out err rc ${EXE} --symmetry --satsuma "${FAKE_HELPER}" --stats-json "${unsat_input}")
set(ENV{CF_FAKE_SATSUMA_MODE} "")
expect_eq("${rc}" "20" "symmetry identity exit")
expect_contains("${err}" "\"transform_applied\":false" "symmetry identity ids equal")
expect_contains("${out}" "c UNVERIFIED: symmetry breaking (satsuma)" "symmetry identity line")

# fake fail / empty_ok: not applied with upstream why strings
set(ENV{CF_FAKE_SATSUMA_MODE} "fail")
run_case(out err rc ${EXE} --symmetry --satsuma "${FAKE_HELPER}" "${sat_input}")
set(ENV{CF_FAKE_SATSUMA_MODE} "")
expect_eq("${rc}" "10" "symmetry fail exit")
expect_contains("${err}" "not applied: satsuma failed" "symmetry fail why")

set(ENV{CF_FAKE_SATSUMA_MODE} "empty_ok")
run_case(out err rc ${EXE} --symmetry --satsuma "${FAKE_HELPER}" "${sat_input}")
set(ENV{CF_FAKE_SATSUMA_MODE} "")
expect_eq("${rc}" "10" "symmetry empty exit")
expect_contains("${err}" "not applied: satsuma wrote no formula" "symmetry empty why")

# fake sleep + explicit limit: killed at the limit, plain verdict
set(ENV{CF_FAKE_SATSUMA_MODE} "sleep")
run_case(out err rc ${EXE} --symmetry --symmetry-limit 0.5 --satsuma "${FAKE_HELPER}" "${sat_input}")
set(ENV{CF_FAKE_SATSUMA_MODE} "")
expect_eq("${rc}" "10" "symmetry sleep exit")
expect_contains("${err}" "not applied: satsuma hit its time limit" "symmetry sleep why")

# stdin is refused before any helper run
execute_process(COMMAND "${EXE}" --symmetry --satsuma "${FAKE_HELPER}"
                INPUT_FILE "${sat_input}"
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
expect_eq("${rc}" "2" "symmetry stdin exit")
expect_contains("${err}" "--symmetry needs an input file" "symmetry stdin message")

# fence: --symmetry + --lrup proof-solves the original
set(fence_proof "${work}/symmetry_fence.lrup")
file(REMOVE "${fence_proof}")
run_case(out err rc ${EXE} --symmetry --lrup "${fence_proof}" --stats-json "${unsat_input}")
expect_eq("${rc}" "20" "symmetry fence exit")
expect_contains("${err}" "c proof-backed: --symmetry (sequential) fenced off" "symmetry fence notice")
expect_contains("${err}" "\"trust_tier\":\"proof-backed\"" "symmetry fence tier")
expect_contains("${err}" "\"transform_applied\":false" "symmetry fence transform")
if(NOT EXISTS "${fence_proof}")
  message(FATAL_ERROR "symmetry fence proof not emitted")
endif()
if(LRUP_CHECK)
  run_case(out err rc ${LRUP_CHECK} "${unsat_input}" "${fence_proof}")
  expect_eq("${rc}" "0" "symmetry fence proof checks")
endif()

# refusals (exact upstream texts where the C surface reaches them)
run_case(out err rc ${EXE} --symmetry --feature-transform "${unsat_input}")
expect_eq("${rc}" "2" "symmetry+feature exit")
expect_contains("${err}" "--feature-transform and --symmetry both rewrite the formula; choose one" "symmetry+feature text")
run_case(out err rc ${EXE} --symmetry --binary-factor "${unsat_input}")
expect_eq("${rc}" "2" "symmetry+binary exit")
expect_contains("${err}" "--binary-factor and --symmetry both rewrite the formula; choose one" "symmetry+binary text")
run_case(out err rc ${EXE} --symmetry --conflicts 10 "${unsat_input}")
expect_eq("${rc}" "2" "symmetry+conflicts exit")
expect_contains("${err}" "synsat: --conflicts requires plain CDCL search" "symmetry+conflicts text")
run_case(out err rc ${EXE} --symmetry --initial-phases "${phases_ok}" "${unsat_input}")
expect_eq("${rc}" "2" "symmetry+phases exit")
expect_contains("${err}" "synsat: --initial-phases requires plain CDCL search" "symmetry+phases text")
run_case(out err rc ${EXE} --symmetry-limit abc "${unsat_input}")
expect_eq("${rc}" "2" "symmetry-limit abc exit")
expect_contains("${err}" "synsat: --symmetry-limit needs a positive number of seconds" "symmetry-limit text")
run_case(out err rc ${EXE} --symmetry-limit 0 "${unsat_input}")
expect_eq("${rc}" "2" "symmetry-limit 0 exit")
# (direct execute_process: an unquoted ${ARGN} expansion would drop
# the empty argument and test a different command line)
execute_process(COMMAND "${EXE}" --satsuma "" "${unsat_input}"
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
expect_eq("${rc}" "2" "satsuma empty exit")
expect_contains("${err}" "synsat: --satsuma needs a path" "satsuma empty text")

# ---------------- --dump-transformed-cnf ----------------
# binary-factor K23: byte-exact transformed CNF
set(dump_k23 "${work}/dump_k23.cnf")
file(REMOVE "${dump_k23}")
run_case(out err rc ${EXE} --binary-factor --dump-transformed-cnf "${dump_k23}" "${k23_input}")
expect_eq("${rc}" "10" "dump k23 exit")
file(READ "${dump_k23}" dump_bytes)
if(NOT dump_bytes STREQUAL "p cnf 6 5\n6 1 0\n6 2 0\n-6 3 0\n-6 4 0\n-6 5 0\n")
  message(FATAL_ERROR "dump k23 bytes wrong: [${dump_bytes}]")
endif()

# feature-transform: byte-exact transformed CNF (12 XOR definitions
# over supers 7/8/9, the induced clause, then the untouched units)
set(dump_feature "${work}/dump_feature.cnf")
file(REMOVE "${dump_feature}")
run_case(out err rc ${EXE} --feature-transform --dump-transformed-cnf "${dump_feature}" "${feature_input}")
expect_eq("${rc}" "20" "dump feature exit")
file(READ "${dump_feature}" dump_bytes)
set(expected_feature_dump "p cnf 9 19\n1 2 -7 0\n1 -2 7 0\n-1 2 7 0\n-1 -2 -7 0\n3 4 -8 0\n3 -4 8 0\n-3 4 8 0\n-3 -4 -8 0\n5 6 -9 0\n5 -6 9 0\n-5 6 9 0\n-5 -6 -9 0\n-7 -8 -9 0\n1 0\n-2 0\n3 0\n-4 0\n5 0\n-6 0\n")
if(NOT dump_bytes STREQUAL expected_feature_dump)
  message(FATAL_ERROR "dump feature bytes wrong:\n[${dump_bytes}]\nexpected:\n[${expected_feature_dump}]")
endif()

# symmetry: dump is satsuma's output file verbatim
set(dump_sym "${work}/dump_sym.cnf")
file(REMOVE "${dump_sym}")
set(ENV{CF_FAKE_SATSUMA_MODE} "apply_sat")
run_case(out err rc ${EXE} --symmetry --satsuma "${FAKE_HELPER}" --dump-transformed-cnf "${dump_sym}" "${sat_input}")
set(ENV{CF_FAKE_SATSUMA_MODE} "")
expect_eq("${rc}" "10" "dump symmetry exit")
file(READ "${dump_sym}" dump_bytes)
if(NOT dump_bytes STREQUAL "p cnf 2 3\n1 2 0\n-1 0\n2 0\n")
  message(FATAL_ERROR "dump symmetry bytes wrong: [${dump_bytes}]")
endif()

# plain run + dump: skipped reporting, no file
set(dump_plain "${work}/dump_plain.cnf")
file(REMOVE "${dump_plain}")
run_case(out err rc ${EXE} --dump-transformed-cnf "${dump_plain}" "${sat_input}")
expect_eq("${rc}" "10" "dump plain exit")
expect_contains("${err}" "c dump_transformed_cnf skipped (no transform)" "dump plain skipped")
if(EXISTS "${dump_plain}")
  message(FATAL_ERROR "dump plain created a file")
endif()

# fenced transform + dump: skipped path, no file (ported fence case)
set(dump_fenced "${work}/dump_fenced.cnf")
file(REMOVE "${dump_fenced}")
run_case(out err rc ${EXE} --feature-transform --lrup "${work}/dump_fenced.lrup" --dump-transformed-cnf "${dump_fenced}" "${unsat_input}")
expect_eq("${rc}" "20" "dump fenced exit")
expect_contains("${err}" "dump_transformed_cnf skipped" "dump fenced skipped")
if(EXISTS "${dump_fenced}")
  message(FATAL_ERROR "dump fenced created a file")
endif()

# no-transform feature run + dump: skipped, no file
set(dump_notrans "${work}/dump_notrans.cnf")
file(REMOVE "${dump_notrans}")
run_case(out err rc ${EXE} --feature-transform --dump-transformed-cnf "${dump_notrans}" "${unsat_input}")
expect_eq("${rc}" "20" "dump no-transform exit")
expect_contains("${err}" "c dump_transformed_cnf skipped (no transform)" "dump no-transform skipped")
if(EXISTS "${dump_notrans}")
  message(FATAL_ERROR "dump no-transform created a file")
endif()

# overwrite-the-input guard + unwritable destination (exit 2, synsat: text)
run_case(out err rc ${EXE} --binary-factor --dump-transformed-cnf "${k23_input}" "${k23_input}")
expect_eq("${rc}" "2" "dump overwrite exit")
expect_contains("${err}" "synsat: dump_transformed_cnf would overwrite the input CNF" "dump overwrite text")
file(READ "${k23_input}" after_bytes)
if(NOT after_bytes STREQUAL "p cnf 5 6\n1 3 0\n1 4 0\n1 5 0\n2 3 0\n2 4 0\n2 5 0\n")
  message(FATAL_ERROR "dump overwrite modified the input")
endif()
run_case(out err rc ${EXE} --binary-factor --dump-transformed-cnf "${work}/no_such_dir_xyz/out.cnf" "${k23_input}")
expect_eq("${rc}" "2" "dump unwritable exit")
expect_contains("${err}" "synsat: cannot open dump_transformed_cnf output:" "dump unwritable text")

# ---------------- --kissat-wrapper ----------------
# print-config defaults + preview (ported kwrapper section)
run_case(out err rc ${EXE} --print-config "${unsat_input}")
expect_eq("${rc}" "0" "kwrap print-config exit")
expect_contains("${out}" "kissat_wrapper=false" "kwrap default off")
expect_contains("${out}" "kwrap_gf2_slice_seconds=1" "kwrap gf2 default")
expect_contains("${out}" "kwrap_satsuma_slice_seconds=0.5" "kwrap satsuma default")
expect_contains("${out}" "kwrap_feature_slice_seconds=2" "kwrap feature default")
expect_contains("${out}" "kwrap_gf2_proof=true" "kwrap gf2_proof default")
run_case(out err rc ${EXE} --kissat-wrapper --print-config "${unsat_input}")
expect_contains("${out}" "kissat_wrapper=true" "kwrap preview on")
expect_contains("${out}" "strategy=kissat-wrapper" "kwrap strategy preview")
set(ENV{SYNSAT_KWRAP_GF2_S} "2.5")
run_case(out err rc ${EXE} --kissat-wrapper --print-config "${unsat_input}")
expect_contains("${out}" "kwrap_gf2_slice_seconds=2.5" "kwrap gf2 env reflected")
set(ENV{SYNSAT_KWRAP_GF2_S} "")

# refusals (upstream texts; competitive/cubes stay deferred exit-2 at
# parse in cfull, so only the exit code is pinned for those two)
foreach(bad_args
    "--kissat-wrapper --symmetry"
    "--kissat-wrapper --xor-gauss"
    "--kissat-wrapper --feature-transform"
    "--kissat-wrapper --binary-factor"
    "--kissat-wrapper --strategy cdcl"
    "--kissat-wrapper --conflicts 10"
    "--kissat-wrapper --initial-phases ${phases_ok}"
    "--kissat-wrapper --proof ${work}/kwrap_neg.drup"
    "--kissat-wrapper --competitive"
    "--kissat-wrapper --cubes 2")
  string(REPLACE " " ";" bad_list "${bad_args}")
  run_case(out err rc ${EXE} ${bad_list} "${unsat_input}")
  expect_eq("${rc}" "2" "kwrap refusal: ${bad_args}")
endforeach()
run_case(out err rc ${EXE} --kissat-wrapper --symmetry "${unsat_input}")
expect_contains("${err}" "--kissat-wrapper runs its slices internally; drop the explicit --symmetry/--xor-gauss/--feature-transform/--binary-factor flag(s)" "kwrap+symmetry text")
run_case(out err rc ${EXE} --kissat-wrapper --proof "${work}/kwrap_neg2.drup" "${unsat_input}")
expect_contains("${err}" "--kissat-wrapper supports only LRUP proofs (slice-A prim/super builders, as for --xor-gauss); drop --proof (use --lrup/--lrup-binary/--certified)" "kwrap+proof text")
run_case(out err rc ${EXE} --kissat-wrapper --strategy cdcl "${unsat_input}")
expect_contains("${err}" "--kissat-wrapper is a sequential one-core mode; drop --competitive/--specialists/--preprocess-race/--sharing-portfolio/--iterative-symmetry/--strategy" "kwrap+strategy text")
run_case(out err rc ${EXE} --kissat-wrapper --conflicts 10 "${unsat_input}")
expect_contains("${err}" "synsat: --conflicts requires plain CDCL search" "kwrap+conflicts text")

# tiny SAT/UNSAT wrapper verdicts with no helpers available
run_case(out err rc ${EXE} --kissat-wrapper --stats-json "${sat_input}")
expect_eq("${rc}" "10" "kwrap tiny sat exit")
expect_contains("${out}" "s SATISFIABLE" "kwrap tiny sat verdict")
expect_contains("${err}" "\"trust_tier\":\"proof-backed\"" "kwrap tiny sat tier")
expect_contains("${err}" "\"wrapper_mode\":\"kissat-wrapper\"" "kwrap tiny sat json")
expect_contains("${err}" "c kissat-wrapper slice=" "kwrap tiny sat slice lines")
expect_contains("${err}" "c search_method kissat-wrapper" "kwrap search_method line")
run_case(out err rc ${EXE} --kissat-wrapper --stats-json "${unsat_input}")
expect_eq("${rc}" "20" "kwrap tiny unsat exit")
expect_contains("${err}" "\"trust_tier\":\"unverified\"" "kwrap tiny unsat tier")
expect_contains("${out}" "c UNVERIFIED:" "kwrap tiny unsat marker")

# zero slice budgets + bogus kissat: plain fallback decides (ported)
set(ENV{SYNSAT_KWRAP_GF2_S} "0")
set(ENV{SYNSAT_KWRAP_SATSUMA_S} "0")
set(ENV{SYNSAT_KWRAP_FEATURE_S} "0")
run_case(out err rc ${EXE} --kissat-wrapper --kissat "${bogus_kissat}" --stats-json "${sat_input}")
expect_eq("${rc}" "10" "kwrap plain fallback exit")
expect_contains("${err}" "slice=kissat outcome=could-not-start" "kwrap plain fallback kissat outcome")
expect_contains("${err}" "\"kwrap_winning_slice\":\"plain\"" "kwrap plain fallback winner")

# fake kissat SAT (main slice wins, model verified)
set(ENV{CF_FAKE_KISSAT_MODE} "sat")
run_case(out err rc ${EXE} --kissat-wrapper --kissat "${FAKE_HELPER}" --stats-json "${sat_input}")
set(ENV{CF_FAKE_KISSAT_MODE} "")
expect_eq("${rc}" "10" "kwrap fake kissat sat exit")
expect_contains("${out}" "v -1 2 0" "kwrap fake kissat sat model")
expect_contains("${err}" "\"kwrap_winning_slice\":\"kissat\"" "kwrap fake kissat winner")
expect_contains("${err}" "\"kwrap_kissat_outcome\":\"sat-verified\"" "kwrap fake kissat outcome")
expect_contains("${err}" "\"trust_tier\":\"proof-backed\"" "kwrap fake kissat tier")

# fake kissat bad model / garbage: discarded, plain fallback decides
set(ENV{CF_FAKE_KISSAT_MODE} "sat_badmodel")
run_case(out err rc ${EXE} --kissat-wrapper --kissat "${FAKE_HELPER}" --stats-json "${sat_input}")
set(ENV{CF_FAKE_KISSAT_MODE} "")
expect_eq("${rc}" "10" "kwrap badmodel exit")
expect_contains("${err}" "\"kwrap_kissat_outcome\":\"sat-invalid-discarded\"" "kwrap badmodel outcome")
expect_contains("${err}" "\"kwrap_winning_slice\":\"plain\"" "kwrap badmodel plain wins")

set(ENV{CF_FAKE_KISSAT_MODE} "garbage")
run_case(out err rc ${EXE} --kissat-wrapper --kissat "${FAKE_HELPER}" --stats-json "${sat_input}")
set(ENV{CF_FAKE_KISSAT_MODE} "")
expect_eq("${rc}" "10" "kwrap garbage exit")
expect_contains("${err}" "\"kwrap_kissat_outcome\":\"parse-failed\"" "kwrap garbage outcome")

# fake kissat UNSAT (main slice refutation, unverified)
set(ENV{CF_FAKE_KISSAT_MODE} "unsat")
run_case(out err rc ${EXE} --kissat-wrapper --kissat "${FAKE_HELPER}" --stats-json "${unsat_input}")
set(ENV{CF_FAKE_KISSAT_MODE} "")
expect_eq("${rc}" "20" "kwrap fake kissat unsat exit")
expect_contains("${err}" "\"kwrap_kissat_outcome\":\"refuted\"" "kwrap fake kissat unsat outcome")
expect_contains("${out}" "c UNVERIFIED: kissat subprocess verdict (kissat-wrapper main slice)" "kwrap kissat unsat line")
set(ENV{SYNSAT_KWRAP_GF2_S} "")
set(ENV{SYNSAT_KWRAP_SATSUMA_S} "")
set(ENV{SYNSAT_KWRAP_FEATURE_S} "")

# slice B satsuma refutation (fake refute; gf2/feature slices off)
set(ENV{SYNSAT_KWRAP_GF2_S} "0")
set(ENV{SYNSAT_KWRAP_FEATURE_S} "0")
set(ENV{CF_FAKE_SATSUMA_MODE} "refute")
run_case(out err rc ${EXE} --kissat-wrapper --satsuma "${FAKE_HELPER}" --stats-json "${unsat_input}")
set(ENV{CF_FAKE_SATSUMA_MODE} "")
expect_eq("${rc}" "20" "kwrap slice B exit")
expect_contains("${err}" "\"kwrap_winning_slice\":\"satsuma\"" "kwrap slice B winner")
expect_contains("${err}" "\"kwrap_satsuma_outcome\":\"refuted\"" "kwrap slice B outcome")
expect_contains("${out}" "c UNVERIFIED: satsuma fix refutation (kissat-wrapper slice)" "kwrap slice B line")
set(ENV{SYNSAT_KWRAP_GF2_S} "")
set(ENV{SYNSAT_KWRAP_FEATURE_S} "")

# slice C feature refutation (+ dump from inside the wrapper)
set(ENV{SYNSAT_KWRAP_GF2_S} "0")
set(ENV{SYNSAT_KWRAP_SATSUMA_S} "0")
run_case(out err rc ${EXE} --kissat-wrapper --stats-json "${feature_input}")
expect_eq("${rc}" "20" "kwrap slice C exit")
expect_contains("${err}" "\"kwrap_winning_slice\":\"feature\"" "kwrap slice C winner")
expect_contains("${err}" "\"kwrap_feature_outcome\":\"refuted\"" "kwrap slice C outcome")
expect_contains("${out}" "c UNVERIFIED: feature-transform (pair features)" "kwrap slice C line")
set(dump_kwrap_feature "${work}/dump_kwrap_feature.cnf")
file(REMOVE "${dump_kwrap_feature}")
run_case(out err rc ${EXE} --kissat-wrapper --dump-transformed-cnf "${dump_kwrap_feature}" "${feature_input}")
expect_eq("${rc}" "20" "kwrap slice C dump exit")
file(READ "${dump_kwrap_feature}" dump_bytes)
string(FIND "${dump_bytes}" "p cnf 9 19\n" _pos)
if(_pos EQUAL -1)
  message(FATAL_ERROR "kwrap slice C dump header wrong: [${dump_bytes}]")
endif()
set(ENV{SYNSAT_KWRAP_GF2_S} "")
set(ENV{SYNSAT_KWRAP_SATSUMA_S} "")

# slice A GF(2) proof-by-default (ported): prim proved, kill switch,
# super proved
run_case(out err rc ${EXE} --kissat-wrapper --stats-json "${prim_input}")
expect_eq("${rc}" "20" "kwrap prim exit")
expect_contains("${err}" "\"trust_tier\":\"proof-backed\"" "kwrap prim tier")
expect_contains("${err}" "\"kwrap_gf2_outcome\":\"proved-prim\"" "kwrap prim outcome")
expect_contains("${err}" "\"kwrap_winning_slice\":\"gf2\"" "kwrap prim winner")
expect_not_contains("${out}" "c UNVERIFIED:" "kwrap prim no unverified line")
set(ENV{SYNSAT_KWRAP_GF2_PROOF} "0")
run_case(out err rc ${EXE} --kissat-wrapper --stats-json "${prim_input}")
expect_eq("${rc}" "20" "kwrap prim kill-switch exit")
expect_contains("${err}" "\"trust_tier\":\"unverified\"" "kwrap prim kill tier")
expect_contains("${err}" "\"kwrap_gf2_outcome\":\"refuted\"" "kwrap prim kill outcome")
expect_contains("${out}" "c UNVERIFIED:" "kwrap prim kill marker")
set(ENV{SYNSAT_KWRAP_GF2_PROOF} "")

set(super_input "${work}/kwrap_super.cnf")
file(WRITE "${super_input}" "p cnf 12 55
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
run_case(out err rc ${EXE} --kissat-wrapper --stats-json "${super_input}")
expect_eq("${rc}" "20" "kwrap super exit")
expect_contains("${err}" "\"kwrap_gf2_outcome\":\"proved-super\"" "kwrap super outcome")
expect_contains("${err}" "\"trust_tier\":\"proof-backed\"" "kwrap super tier")

# malformed slice env: usage error with the wrapper on, ignored off
set(ENV{SYNSAT_KWRAP_GF2_S} "banana")
run_case(out err rc ${EXE} --kissat-wrapper "${sat_input}")
expect_eq("${rc}" "2" "kwrap malformed gf2 slice exit")
expect_contains("${err}" "synsat: SYNSAT_KWRAP_GF2_S requires a nonnegative number of seconds" "kwrap malformed gf2 slice text")
run_case(out err rc ${EXE} "${sat_input}")
expect_eq("${rc}" "10" "kwrap-off ignores malformed env")
set(ENV{SYNSAT_KWRAP_GF2_S} "")
set(ENV{SYNSAT_KWRAP_GF2_PROOF} "banana")
run_case(out err rc ${EXE} --kissat-wrapper "${prim_input}")
expect_eq("${rc}" "2" "kwrap malformed gf2_proof exit")
expect_contains("${err}" "synsat: SYNSAT_KWRAP_GF2_PROOF requires 0 or 1" "kwrap malformed gf2_proof text")
run_case(out err rc ${EXE} "${prim_input}")
expect_eq("${rc}" "20" "kwrap-off ignores malformed gf2_proof")
set(ENV{SYNSAT_KWRAP_GF2_PROOF} "")

# --lrup discard + re-solve (slices off, bogus kissat): plain fallback
# proof is proof-backed/emitted (ported kwrapper --lrup case)
set(ENV{SYNSAT_KWRAP_GF2_S} "0")
set(ENV{SYNSAT_KWRAP_SATSUMA_S} "0")
set(ENV{SYNSAT_KWRAP_FEATURE_S} "0")
set(kwrap_proof "${work}/kwrap.lrup")
file(REMOVE "${kwrap_proof}")
run_case(out err rc ${EXE} --kissat-wrapper --kissat "${bogus_kissat}" --lrup "${kwrap_proof}" --stats-json "${unsat_input}")
expect_eq("${rc}" "20" "kwrap lrup exit")
expect_contains("${err}" "\"trust_tier\":\"proof-backed\"" "kwrap lrup tier")
expect_contains("${err}" "\"proof_emitted\":true" "kwrap lrup emitted")
expect_not_contains("${out}" "c UNVERIFIED:" "kwrap lrup no unverified")
if(NOT EXISTS "${kwrap_proof}")
  message(FATAL_ERROR "kwrap lrup proof not emitted")
endif()
if(LRUP_CHECK)
  run_case(out err rc ${LRUP_CHECK} "${unsat_input}" "${kwrap_proof}")
  expect_eq("${rc}" "0" "kwrap lrup proof checks")
endif()

# fake kissat UNSAT under --lrup: discarded, re-solved with recording
set(ENV{CF_FAKE_KISSAT_MODE} "unsat")
set(kwrap_proof2 "${work}/kwrap2.lrup")
file(REMOVE "${kwrap_proof2}")
run_case(out err rc ${EXE} --kissat-wrapper --kissat "${FAKE_HELPER}" --lrup "${kwrap_proof2}" --stats-json "${unsat_input}")
set(ENV{CF_FAKE_KISSAT_MODE} "")
expect_eq("${rc}" "20" "kwrap kissat discard exit")
expect_contains("${err}" "c kissat-wrapper kissat UNSAT discarded (proof required)" "kwrap kissat discard line")
expect_contains("${err}" "\"kwrap_kissat_outcome\":\"refuted-discarded-proof\"" "kwrap kissat discard outcome")
expect_contains("${err}" "\"trust_tier\":\"proof-backed\"" "kwrap kissat discard tier")
set(ENV{SYNSAT_KWRAP_GF2_S} "")
set(ENV{SYNSAT_KWRAP_SATSUMA_S} "")
set(ENV{SYNSAT_KWRAP_FEATURE_S} "")

# stdin wrapper: parsed clauses are written to the temp CNF for the
# external slices (fake kissat sat wins from stdin)
set(ENV{SYNSAT_KWRAP_SATSUMA_S} "0")
set(ENV{SYNSAT_KWRAP_FEATURE_S} "0")
set(ENV{CF_FAKE_KISSAT_MODE} "sat")
execute_process(COMMAND "${EXE}" --kissat-wrapper --kissat "${FAKE_HELPER}" --stats-json
                INPUT_FILE "${sat_input}"
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
set(ENV{CF_FAKE_KISSAT_MODE} "")
expect_eq("${rc}" "10" "kwrap stdin exit")
expect_contains("${err}" "\"kwrap_kissat_outcome\":\"sat-verified\"" "kwrap stdin kissat outcome")
set(ENV{SYNSAT_KWRAP_SATSUMA_S} "")
set(ENV{SYNSAT_KWRAP_FEATURE_S} "")

message(STATUS "external_modes_cli: all cases passed")
