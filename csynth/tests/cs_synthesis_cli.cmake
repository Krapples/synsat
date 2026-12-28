# cs_synthesis_cli.cmake - synsat_synth_c Phase 7 search CLI checks.
#
# Ports the sections of tests/synthesis_cli.cmake to the C executable
# (strict numerics, --aiger-out rules, trust-tier/symmetry JSON,
# conflict-budget UNKNOWN, and - since SYN-3 - the proof-mode sections:
# proof-mode trust tiers, --proof-prefix/--check-proofs output checking,
# and the archived-floor proof-mode bypass). The prune-outside-scope
# symmetry sections of the C++ test are refusal checks in proof mode
# (Phase 8 batch-2a canalization is implemented; forced symmetry in
# proof mode outside the proved scope is refused, as in C++).
if(NOT DEFINED EXE OR NOT DEFINED SOURCE_DIR)
  message(FATAL_ERROR "cs_synthesis_cli: EXE and SOURCE_DIR required")
endif()

set(work "${CMAKE_CURRENT_BINARY_DIR}/cs_synthesis_cli")
file(MAKE_DIRECTORY "${work}")
set(table "${work}/table.txt")

function(expect_fail label)
  execute_process(COMMAND "${EXE}" ${ARGN}
                  RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
  if(_rc EQUAL 0)
    message(FATAL_ERROR "${label}: expected failure, got success\n${_out}${_err}")
  endif()
  message(STATUS "${label}: ok (exit ${_rc})")
endfunction()

function(expect_fail2 label expected_err)
  execute_process(COMMAND "${EXE}" ${ARGN}
                  RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
  if(NOT _rc EQUAL 2)
    message(FATAL_ERROR "${label}: exit ${_rc}, expected 2\nstdout: ${_out}\nstderr: ${_err}")
  endif()
  if(NOT _out STREQUAL "")
    message(FATAL_ERROR "${label}: stdout not empty: [${_out}]")
  endif()
  if(NOT _err STREQUAL expected_err)
    message(FATAL_ERROR "${label}: stderr mismatch:\n  got:      [${_err}]\n  expected: [${expected_err}]")
  endif()
  message(STATUS "${label}: ok")
endfunction()

function(expect_ok label out_var)
  execute_process(COMMAND "${EXE}" ${ARGN}
                  RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "${label}: expected success, got ${_rc}\n${_out}${_err}")
  endif()
  set(${out_var} "${_out}" PARENT_SCOPE)
endfunction()

function(line_with output needle out_var)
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
    message(FATAL_ERROR "line containing '${needle}' not found in:\n${output}")
  endif()
  set(${out_var} "${_found}" PARENT_SCOPE)
endfunction()

# --- strict --table-file + strict numerics (C++ test sections 1-2) ---
file(WRITE "${table}" "0 0\n1 0\n2 0\n3 1\n")
expect_ok("valid table bound" _o --n 2 --table-file "${table}" --bound-only)
file(WRITE "${table}" "0 0\n1 0\n2 0\n3 1\ngarbage\n")
expect_fail("trailing garbage" --n 2 --table-file "${table}" --bound-only)
file(WRITE "${table}" "0 0\n1\n")
expect_fail("incomplete pair" --n 2 --table-file "${table}" --bound-only)
file(WRITE "${table}" "0 0\n1x 0\n2 0\n3 1\n")
expect_fail("partial row token" --n 2 --table-file "${table}" --bound-only)
file(WRITE "${table}" "0 0\n1 0\n2 0\n3 7\n")
expect_fail("bad value" --n 2 --table-file "${table}" --bound-only)
file(WRITE "${table}" "0 0\n1 0\n2 0\n3 1\n")
expect_fail2("negative seed" "synsat_synth_c: invalid nonnegative integer: -1\n"
  --n 2 --table-file "${table}" --bound-only --seed -1)
expect_fail("junk time-limit" --n 2 --table-file "${table}" --bound-only --time-limit 5x)
expect_fail2("negative time-limit"
  "synsat_synth_c: --time-limit needs a nonnegative number of seconds\n"
  --n 2 --table-file "${table}" --bound-only --time-limit -1)
expect_fail("junk reduce-interval" --n 2 --table-file "${table}" --bound-only --reduce-interval 10x)
expect_fail("negative conflict-budget" --n 2 --table-file "${table}" --bound-only --conflict-budget -1)
expect_fail("junk conflict-budget" --n 2 --table-file "${table}" --bound-only --conflict-budget 10x)
expect_ok("valid conflict-budget" _o --n 2 --table-file "${table}" --bound-only --conflict-budget 100)

# --- --aiger-out rules (C++ test section 3) ---
set(aiger_and "${work}/and2.aag")
file(REMOVE "${aiger_and}")
expect_ok("aiger SAT" _o --n 2 --tt 8 --start 1 --max 1 --no-cegar --cubes 0 --seed 0 --aiger-out "${aiger_and}")
string(FIND "${_o}" "\"final\":\"SAT\"" _at)
if(_at EQUAL -1 OR NOT EXISTS "${aiger_and}")
  message(FATAL_ERROR "aiger SAT: missing final/aiger file\n${_o}")
endif()
string(FIND "${_o}" "\"aiger_out\"" _at)
if(_at EQUAL -1)
  message(FATAL_ERROR "aiger SAT: final lacks aiger_out\n${_o}")
endif()
file(STRINGS "${aiger_and}" aiger_lines)
list(GET aiger_lines 0 aiger_header)
if(NOT aiger_header STREQUAL "aag 3 2 0 1 1")
  message(FATAL_ERROR "unexpected AND2 AAG header: '${aiger_header}'")
endif()
message(STATUS "aiger SAT header: ok")

set(aiger_const "${work}/const0.aag")
file(REMOVE "${aiger_const}")
expect_ok("aiger constant" _o --n 2 --tt 0 --start 0 --max 0 --no-cegar --cubes 0 --seed 0 --aiger-out "${aiger_const}")
if(NOT EXISTS "${aiger_const}")
  message(FATAL_ERROR "constant aiger not written\n${_o}")
endif()
file(STRINGS "${aiger_const}" aiger_lines)
list(GET aiger_lines 0 aiger_header)
list(GET aiger_lines 3 aiger_first_output)
if(NOT aiger_header STREQUAL "aag 2 2 0 1 0" OR NOT aiger_first_output STREQUAL "0")
  message(FATAL_ERROR "unexpected constant AAG header/output: '${aiger_header}' / '${aiger_first_output}'")
endif()
message(STATUS "aiger constant: ok")

set(aiger_none "${work}/none.aag")
file(REMOVE "${aiger_none}")
expect_ok("aiger none on UNSAT" _o --n 2 --tt 8 --start 0 --max 0 --no-cegar --cubes 0 --seed 0 --aiger-out "${aiger_none}")
string(FIND "${_o}" "\"final\":\"UNSAT_WITHIN_RANGE\"" _at)
if(_at EQUAL -1 OR EXISTS "${aiger_none}")
  message(FATAL_ERROR "UNSAT must report UNSAT_WITHIN_RANGE and write no AAG\n${_o}")
endif()
expect_ok("aiger none on bound-only" _o --n 2 --tt 8 --bound-only --aiger-out "${aiger_none}")
if(EXISTS "${aiger_none}")
  message(FATAL_ERROR "bound-only must write no AAG")
endif()
message(STATUS "aiger no-file cases: ok")

expect_fail("missing aiger-out value" --n 2 --tt 8 --bound-only --aiger-out)
expect_fail("unwritable aiger-out path" --n 2 --tt 8 --start 1 --max 1
  --no-cegar --cubes 0 --seed 0 --aiger-out "${work}/no_such_dir/out.aag")

# --- trust tier + symmetry scope (C++ test section 4, non-proof) ---
file(WRITE "${table}" "0 0\n1 0\n2 0\n3 1\n")
expect_ok("bound-only plain tier" bound_out --n 2 --table-file "${table}" --bound-only)
if(NOT bound_out MATCHES "\"trust_tier\":\"search-conditional\""
   OR NOT bound_out MATCHES "\"symmetry_scope\":\"off\""
   OR NOT bound_out MATCHES "\"symmetric_input_order_applied\":false")
  message(FATAL_ERROR "bound-only plain trust/symmetry fields wrong\n${bound_out}")
endif()
expect_ok("bound-only archived tier" bound_out --n 2 --tt 8 --bound-only --trust-archived-bounds)
if(NOT bound_out MATCHES "\"trust_tier\":\"bound-conditional\"")
  message(FATAL_ERROR "bound-only --trust-archived-bounds not bound-conditional\n${bound_out}")
endif()
message(STATUS "bound tiers: ok")

expect_ok("plain minimum tier" plain_out
  --n 2 --tt 8 --start 1 --max 1 --no-cegar --cubes 0 --seed 0)
line_with("${plain_out}" "\"final\":\"SAT\"" plain_final)
if(NOT plain_final MATCHES "\"trust_tier\":\"search-conditional\""
   OR NOT plain_final MATCHES "\"symmetry_scope\":\"proved-compatible\""
   OR NOT plain_final MATCHES "\"symmetry_options_proved_compatible\":true"
   OR NOT plain_final MATCHES "\"symmetric_input_order_applied\":true"
   OR NOT plain_final MATCHES "\"signed_symmetry_order_applied\":true")
  message(FATAL_ERROR "plain minimum final trust/symmetry fields wrong\n${plain_final}")
endif()
line_with("${plain_out}" "\"k\":1,\"status\":\"SAT\"" plain_budget)
if(NOT plain_budget MATCHES "\"trust_tier\":\"proof-backed\""
   OR NOT plain_budget MATCHES "\"symmetric_input_order_applied\":true")
  message(FATAL_ERROR "SAT budget line trust/symmetry fields wrong\n${plain_budget}")
endif()
message(STATUS "plain minimum tiers: ok")

expect_ok("symmetry off" off_out
  --n 2 --tt 8 --start 1 --max 1 --no-cegar --cubes 0 --seed 0 --no-symvar --no-symgroup)
line_with("${off_out}" "\"final\":\"SAT\"" off_final)
if(NOT off_final MATCHES "\"symmetry_scope\":\"off\""
   OR NOT off_final MATCHES "\"symmetric_input_order_applied\":false"
   OR NOT off_final MATCHES "\"signed_symmetry_order_applied\":false")
  message(FATAL_ERROR "disabled symmetry not reported off\n${off_final}")
endif()
message(STATUS "symmetry off: ok")

# Canalization pruning is implemented (Phase 8 batch 2a): AND2 k=1
# is a no-op encoding-wise, and the scope reports outside-proved.
expect_ok("prune canalization and2" prune_out
  --n 2 --tt 8 --start 1 --max 1 --no-cegar --cubes 0 --seed 0 --prune-output-canalization)
line_with("${prune_out}" "\"final\":\"SAT\"" prune_final)
if(NOT prune_final MATCHES "\"symmetry_options_proved_compatible\":false")
  message(FATAL_ERROR "canalization final scope wrong\n${prune_final}")
endif()
# Forced symmetry with canalization in proof mode is refused (the
# certified-scope gate fires before the search, as in C++).
expect_fail2("forced symmetry with prune in proof mode refused"
  "synsat_synth_c: proofs with --symvar/--symgroup need the symvar proof scope: native operator order, no monotone basis and no opt-in pruning rule outside that proof\n"
  --n 2 --tt 8 --start 1 --max 1 --no-cegar --cubes 0 --seed 0
  --symvar --prune-output-canalization --proof-prefix "${work}/prune_proof")

expect_ok("archived minimum tier" arch_out
  --n 2 --tt 8 --start 1 --max 1 --no-cegar --cubes 0 --seed 0 --trust-archived-bounds)
line_with("${arch_out}" "\"final\":\"SAT\"" arch_final)
if(NOT arch_final MATCHES "\"trust_tier\":\"bound-conditional\"")
  message(FATAL_ERROR "archived-floor minimum not bound-conditional\n${arch_final}")
endif()
message(STATUS "archived minimum tier: ok")

# Undecided (conflict budget exhausted on parity3): exit 1, tier unknown.
execute_process(COMMAND "${EXE}" --n 3 --tt 96 --start 4 --max 6
                        --no-cegar --cubes 0 --seed 0 --conflict-budget 1
                RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 1 OR NOT _out MATCHES "\"final\":\"UNKNOWN\""
   OR NOT _out MATCHES "\"trust_tier\":\"unknown\"")
  message(FATAL_ERROR "conflict-budget UNKNOWN tier wrong (exit ${_rc})\n${_out}${_err}")
endif()
message(STATUS "conflict-budget UNKNOWN: ok")

# --- CEGAR smoke: XOR2 optimum through refinement ---
expect_ok("cegar xor2" cegar_out --n 2 --tt 6 --start 1 --max 3 --cubes 0 --seed 0)
line_with("${cegar_out}" "\"final\":\"SAT\",\"steps\":3" cegar_final)
message(STATUS "cegar xor2: ok")

# --- proof modes (SYN-3; C++ test proof sections) ---
# DRUP prefix + in-CLI check (XOR2: UNSAT at k=1,2, SAT at k=3): budget
# refutations and the final verdict are proof-backed.
expect_ok("proof-mode tier" proof_out
  --n 2 --tt 6 --start 1 --max 4 --no-cegar --cubes 0 --seed 0
  --proof-prefix "${work}/xor2proof" --check-proofs)
line_with("${proof_out}" "\"k\":1,\"status\":\"UNSAT\"" proof_budget)
if(NOT proof_budget MATCHES "\"trust_tier\":\"proof-backed\""
   OR NOT proof_budget MATCHES "\"proof_checked\":true"
   OR NOT proof_budget MATCHES "\"proof_check_seconds\":"
   OR NOT proof_budget MATCHES "\"proof_output_seconds\":"
   OR NOT EXISTS "${work}/xor2proof.k1.drup"
   OR NOT EXISTS "${work}/xor2proof.k1.cnf"
   OR NOT EXISTS "${work}/xor2proof.k2.drup")
  message(FATAL_ERROR "proof-mode UNSAT budget not proof-backed/checked\n${proof_budget}")
endif()
line_with("${proof_out}" "\"final\":\"SAT\"" proof_final)
if(NOT proof_final MATCHES "\"trust_tier\":\"proof-backed\"")
  message(FATAL_ERROR "proof-mode final not proof-backed\n${proof_final}")
endif()
message(STATUS "proof-mode DRUP tier/files: ok")

# LRUP text and binary prefixes: same verdicts, .lrat/.lratb artifacts.
expect_ok("lrup text" lrup_out
  --n 2 --tt 6 --start 1 --max 4 --no-cegar --cubes 0 --seed 0
  --lrup-prefix "${work}/xor2lrup" --check-proofs)
line_with("${lrup_out}" "\"k\":1,\"status\":\"UNSAT\"" lrup_budget)
if(NOT lrup_budget MATCHES "\"proof_lrat\":\""
   OR NOT EXISTS "${work}/xor2lrup.k1.lrat"
   OR NOT EXISTS "${work}/xor2lrup.k2.lrat")
  message(FATAL_ERROR "LRUP budget line/files wrong\n${lrup_budget}")
endif()
expect_ok("lrup binary" lratb_out
  --n 2 --tt 6 --start 1 --max 4 --no-cegar --cubes 0 --seed 0
  --lrup-binary-prefix "${work}/xor2lratb" --check-proofs)
line_with("${lratb_out}" "\"k\":1,\"status\":\"UNSAT\"" lratb_budget)
if(NOT lratb_budget MATCHES "\"proof_lrat_binary\":\""
   OR NOT EXISTS "${work}/xor2lratb.k1.lratb"
   OR NOT EXISTS "${work}/xor2lratb.k2.lratb")
  message(FATAL_ERROR "binary LRUP budget line/files wrong\n${lratb_budget}")
endif()
message(STATUS "proof-mode LRUP text/binary files: ok")

# --check-proofs alone: DRUP checked in memory, no proof paths emitted.
expect_ok("check-proofs only" checkonly_out
  --n 2 --tt 6 --start 1 --max 4 --no-cegar --cubes 0 --seed 0 --check-proofs)
line_with("${checkonly_out}" "\"k\":1,\"status\":\"UNSAT\"" checkonly_budget)
if(NOT checkonly_budget MATCHES "\"proof_checked\":true"
   OR checkonly_budget MATCHES "\"proof_cnf\""
   OR checkonly_budget MATCHES "\"proof_output_seconds\"")
  message(FATAL_ERROR "check-only budget fields wrong\n${checkonly_budget}")
endif()
message(STATUS "check-proofs only: ok")

# --proof-timing alone: timing fields present, tier stays
# search-conditional (no proof recording), format time 0.
expect_ok("proof-timing only" pt_out
  --n 2 --tt 6 --start 1 --max 1 --no-cegar --cubes 0 --seed 0 --proof-timing)
line_with("${pt_out}" "\"k\":1,\"status\":\"UNSAT\"" pt_budget)
if(NOT pt_budget MATCHES "\"solver_search_sum_seconds\":"
   OR NOT pt_budget MATCHES "\"proof_record_sum_seconds\":"
   OR NOT pt_budget MATCHES "\"proof_format_seconds\":0"
   OR NOT pt_budget MATCHES "\"trust_tier\":\"search-conditional\"")
  message(FATAL_ERROR "proof-timing-only budget fields wrong\n${pt_budget}")
endif()
# With a proof prefix the timing block sits between proof_output_seconds
# and the proof paths (synthesis_cli.cpp field order).
line_with("${lrup_out}" "\"k\":1,\"status\":\"UNSAT\"" lrup_budget2)
expect_ok("proof-timing with prefix" pt2_out
  --n 2 --tt 6 --start 1 --max 1 --no-cegar --cubes 0 --seed 0
  --lrup-prefix "${work}/xor2pt" --check-proofs --proof-timing)
line_with("${pt2_out}" "\"k\":1,\"status\":\"UNSAT\"" pt2_budget)
string(FIND "${pt2_budget}" "\"proof_output_seconds\"" _po_at)
string(FIND "${pt2_budget}" "\"solver_search_sum_seconds\"" _ss_at)
string(FIND "${pt2_budget}" "\"proof_cnf\"" _pc_at)
if(NOT _po_at LESS _ss_at OR NOT _ss_at LESS _pc_at)
  message(FATAL_ERROR "proof-timing field order wrong\n${pt2_budget}")
endif()
message(STATUS "proof-timing fields/order: ok")

# Proof mode bypasses the archived floor (only the certified floor skips
# budgets), so archived bounds must not downgrade the tier there.
expect_ok("proof mode bypasses archived floor" proof_arch_out
  --n 2 --tt 6 --start 1 --max 4 --no-cegar --cubes 0 --seed 0
  --proof-prefix "${work}/xor2proof_arch" --trust-archived-bounds)
line_with("${proof_arch_out}" "\"final\":\"SAT\"" proof_arch_final)
if(NOT proof_arch_final MATCHES "\"trust_tier\":\"proof-backed\"")
  message(FATAL_ERROR "proof-mode archived run not proof-backed\n${proof_arch_final}")
endif()
line_with("${proof_arch_out}" "\"mathematical_lower_bound\"" proof_arch_floor)
if(NOT proof_arch_floor MATCHES "\"first_budget\":1")
  message(FATAL_ERROR "proof-mode archived first_budget must ignore archived floor\n${proof_arch_floor}")
endif()
message(STATUS "proof-mode archived bypass: ok")

# UNKNOWN budget with a proof prefix: no proof files, no proof fields.
execute_process(COMMAND "${EXE}" --n 3 --tt 96 --start 4 --max 6
                        --no-cegar --cubes 0 --seed 0 --conflict-budget 1
                        --lrup-prefix "${work}/unkproof" --check-proofs
                        --proof-timing
                RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 1 OR NOT _out MATCHES "\"final\":\"UNKNOWN\""
   OR NOT _out MATCHES "\"proof_format_seconds\":0"
   OR _out MATCHES "\"proof_checked\""
   OR EXISTS "${work}/unkproof.k4.cnf")
  message(FATAL_ERROR "UNKNOWN proof-mode fields/files wrong (exit ${_rc})\n${_out}${_err}")
endif()
message(STATUS "proof-mode UNKNOWN: ok")

# Proof-mode validation errors (exit 2, C++ messages).
expect_fail2("choose DRUP or LRUP"
  "synsat_synth_c: choose DRUP or LRUP output\n"
  --n 2 --tt 6 --start 1 --max 1 --no-cegar --cubes 0
  --proof-prefix "${work}/a" --lrup-prefix "${work}/b")
expect_fail2("choose ASCII or binary LRUP"
  "synsat_synth_c: choose ASCII or binary LRUP output\n"
  --n 2 --tt 6 --start 1 --max 1 --no-cegar --cubes 0
  --lrup-prefix "${work}/b" --lrup-binary-prefix "${work}/c")
expect_fail2("cube-lrup needs cubes"
  "synsat_synth_c: --cube-lrup requires --cubes with a positive worker count\n"
  --n 2 --tt 6 --start 1 --max 1 --no-cegar --cubes 0 --cube-lrup)
expect_fail2("check-joined-drup needs cube splitting"
  "synsat_synth_c: --check-joined-drup requires fixed DRUP cube splitting\n"
  --n 2 --tt 6 --start 1 --max 1 --no-cegar --cubes 0 --check-joined-drup)
expect_fail2("construct-only with proof prefix"
  "synsat_synth_c: construct-only cannot generate fence or UNSAT proofs\n"
  --n 2 --tt 8 --construct-only --max 2 --proof-prefix "${work}/z")
# (CMake cannot pass an empty argv element through execute_process, so
# the exact "--lrup-prefix needs an output path" message for an empty
# value is pinned by direct invocation in the SYN-3 report instead.)
expect_fail("empty lrup-prefix"
  --n 2 --tt 6 --start 1 --max 1 --no-cegar --cubes 0 --lrup-prefix "")
expect_fail("unwritable proof path"
  --n 2 --tt 6 --start 1 --max 1 --no-cegar --cubes 0
  --proof-prefix "${work}/no_such_dir/p" --check-proofs)
expect_fail2("proof scope symvar monotone"
  "synsat_synth_c: proofs with --symvar/--symgroup need the symvar proof scope: native operator order, no monotone basis and no opt-in pruning rule outside that proof\n"
  --n 2 --tt 8 --start 1 --max 1 --no-cegar --cubes 0 --symvar --monotone
  --proof-prefix "${work}/m")
expect_fail2("first-gate bounds with proof"
  "synsat_synth_c: first-gate bounds require a live-gate free-complement search with at most six inputs; portable proof export for its selector exclusions is still unavailable\n"
  --n 2 --tt 8 --start 1 --max 1 --no-cegar --cubes 0 --first-gate-bounds
  --proof-prefix "${work}/f")
message(STATUS "proof-mode validation: ok")

# --- monotone smoke ---
expect_ok("monotone and2" mono_out --n 2 --tt 8 --start 1 --max 1 --no-cegar --cubes 0 --seed 0 --monotone)
line_with("${mono_out}" "\"final\":\"SAT\"" mono_final)
execute_process(COMMAND "${EXE}" --n 2 --tt 6 --start 1 --max 3 --no-cegar --cubes 0 --seed 0 --monotone
                RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 2 OR NOT _err MATCHES "monotone")
  message(FATAL_ERROR "monotone XOR2 must refuse (exit ${_rc})\n${_out}${_err}")
endif()
message(STATUS "monotone refusal: ok")

# --- Phase 8 batch-1 encoder zoo (CLI) ---
# Per-flag XOR3 k=6 SAT runs: verdict, exact encoding counts (derived
# from the C++ oracle trace battery), and symmetry-scope JSON (zoo
# flags are outside the proved scope, so auto symvar/symgroup stay
# off and the scope reports off/proved=false).
foreach(_zoo IN ITEMS
    "cofactor-reader-caps 238 3581"
    "residual-frontier 238 3623"
    "recursive-gate-elimination 220 3479"
    "single-reader-constraints 238 3614"
    "essential-input-coverage 220 3482"
    "signed-paths 424 4263")
  string(REPLACE " " ";" _zoo_parts "${_zoo}")
  list(GET _zoo_parts 0 _zoo_flag)
  list(GET _zoo_parts 1 _zoo_vars)
  list(GET _zoo_parts 2 _zoo_clauses)
  expect_ok("zoo ${_zoo_flag}" _zoo_out
    --n 3 --tt 96 --start 6 --max 6 --no-cegar --cubes 0 --seed 0 --${_zoo_flag})
  line_with("${_zoo_out}" "\"k\":6,\"status\":\"SAT\"" _zoo_budget)
  if(NOT _zoo_budget MATCHES "\"variables\":${_zoo_vars},\"clauses\":${_zoo_clauses}"
     OR NOT _zoo_budget MATCHES "\"symmetry_options_proved_compatible\":false"
     OR NOT _zoo_budget MATCHES "\"symmetric_input_order_applied\":false")
    message(FATAL_ERROR "zoo ${_zoo_flag} budget pin wrong\n${_zoo_budget}")
  endif()
  line_with("${_zoo_out}" "\"final\":\"SAT\",\"steps\":6" _zoo_final)
  if(NOT _zoo_final MATCHES "\"symmetry_scope\":\"off\"")
    message(FATAL_ERROR "zoo ${_zoo_flag} final scope wrong\n${_zoo_final}")
  endif()
  message(STATUS "zoo ${_zoo_flag}: ok")
endforeach()

# Recursive elimination also enables --complexity-bounds in the C++
# CLI parser (mathematical_lower_bound line present, unlike the
# other zoo flags at the same call).
expect_ok("zoo recursive complexity line" _zoo_rec_out
  --n 3 --tt 96 --start 6 --max 6 --no-cegar --cubes 0 --seed 0
  --recursive-gate-elimination)
if(NOT _zoo_rec_out MATCHES "\"mathematical_lower_bound\":")
  message(FATAL_ERROR "recursive-gate-elimination must enable complexity bounds\n${_zoo_rec_out}")
endif()
expect_ok("zoo cofactor no complexity line" _zoo_cof_out
  --n 3 --tt 96 --start 6 --max 6 --no-cegar --cubes 0 --seed 0
  --cofactor-reader-caps)
if(_zoo_cof_out MATCHES "\"mathematical_lower_bound\":")
  message(FATAL_ERROR "cofactor-reader-caps must not enable complexity bounds\n${_zoo_cof_out}")
endif()
message(STATUS "zoo recursive complexity side effect: ok")

# Tuning variants (oracle pins).
expect_ok("zoo recursive slack5" _zoo_s5_out
  --n 3 --tt 96 --start 6 --max 6 --no-cegar --cubes 0 --seed 0
  --recursive-gate-elimination --elimination-max-slack 5)
line_with("${_zoo_s5_out}" "\"k\":6,\"status\":\"SAT\"" _zoo_s5_budget)
if(NOT _zoo_s5_budget MATCHES "\"variables\":478,\"clauses\":5801")
  message(FATAL_ERROR "recursive slack5 pin wrong\n${_zoo_s5_budget}")
endif()
expect_ok("zoo cofactor subsets3 and4" _zoo_cs_out
  --n 4 --tt 8000 --start 3 --max 3 --no-cegar --cubes 0 --seed 0
  --cofactor-reader-caps --reader-subsets 3)
line_with("${_zoo_cs_out}" "\"k\":3,\"status\":\"SAT\"" _zoo_cs_budget)
if(NOT _zoo_cs_budget MATCHES "\"variables\":143,\"clauses\":1766")
  message(FATAL_ERROR "cofactor subsets3 pin wrong\n${_zoo_cs_budget}")
endif()
expect_fail2("negative elimination slack"
  "synsat_synth_c: negative elimination slack\n"
  --n 3 --tt 96 --start 6 --max 6 --elimination-max-slack -1)
expect_fail2("monotone with recursive elimination"
  "synsat_synth_c: --monotone combines only with the default breaks: no constructive witnesses, witness cache, truth-table operators, symmetry orders or opt-in pruning rules\n"
  --n 2 --tt 8 --start 1 --max 1 --no-cegar --cubes 0 --seed 0
  --monotone --recursive-gate-elimination)
message(STATUS "zoo tuning/refusals: ok")

# --- Phase 8 batch-2a encoder zoo (CLI) ---
# Per-flag XOR3 k=6 SAT runs: verdict, exact encoding counts (derived
# from the C++ oracle trace battery, 69 --no-cegar cases), and
# symmetry-scope JSON. Canalization/full/signed are outside the
# proved scope (auto symvar/symgroup off); first-gate bounds,
# prefix-colex and factored mux are inside it.
foreach(_zoo2 IN ITEMS
    "prune-output-canalization 220 3497 false"
    "full-noreapply 220 3499 false"
    "signed-reconvergence-noreapply 220 23975 false"
    "first-gate-bounds 315 4078 true"
    "prefix-colex 315 3750 true"
    "factored-mux 399 3790 true")
  string(REPLACE " " ";" _zoo2_parts "${_zoo2}")
  list(GET _zoo2_parts 0 _zoo2_flag)
  list(GET _zoo2_parts 1 _zoo2_vars)
  list(GET _zoo2_parts 2 _zoo2_clauses)
  list(GET _zoo2_parts 3 _zoo2_proved)
  expect_ok("zoo2 ${_zoo2_flag}" _zoo2_out
    --n 3 --tt 96 --start 6 --max 6 --no-cegar --cubes 0 --seed 0 --${_zoo2_flag})
  line_with("${_zoo2_out}" "\"k\":6,\"status\":\"SAT\"" _zoo2_budget)
  if(NOT _zoo2_budget MATCHES "\"variables\":${_zoo2_vars},\"clauses\":${_zoo2_clauses}"
     OR NOT _zoo2_budget MATCHES "\"symmetry_options_proved_compatible\":${_zoo2_proved}"
     OR NOT _zoo2_budget MATCHES "\"symmetric_input_order_applied\":${_zoo2_proved}")
    message(FATAL_ERROR "zoo2 ${_zoo2_flag} budget pin wrong\n${_zoo2_budget}")
  endif()
  line_with("${_zoo2_out}" "\"final\":\"SAT\",\"steps\":6" _zoo2_final)
  if(_zoo2_proved AND NOT _zoo2_final MATCHES "\"symmetry_scope\":\"proved-compatible\""
     OR NOT _zoo2_proved AND NOT _zoo2_final MATCHES "\"symmetry_scope\":\"off\"")
    message(FATAL_ERROR "zoo2 ${_zoo2_flag} final scope wrong\n${_zoo2_final}")
  endif()
  message(STATUS "zoo2 ${_zoo2_flag}: ok")
endforeach()

# First-gate bounds JSON echo: certified floors exclude choices at
# small budgets (XOR3 k=2: 12 exclusions, 55/314).
expect_ok("zoo2 first-gate xor3 k2" _fg_out
  --n 3 --tt 96 --start 2 --max 2 --no-cegar --cubes 0 --seed 0 --first-gate-bounds)
line_with("${_fg_out}" "\"k\":2,\"status\":\"UNSAT\"" _fg_budget)
if(NOT _fg_budget MATCHES "\"variables\":55,\"clauses\":314"
   OR NOT _fg_budget MATCHES "\"first_gate_choices_excluded\":12"
   OR NOT _fg_budget MATCHES "\"first_gate_bounds_seconds\":")
  message(FATAL_ERROR "zoo2 first-gate XOR3 k2 pin wrong\n${_fg_budget}")
endif()
message(STATUS "zoo2 first-gate JSON: ok")

# Batch-2a variants (oracle pins).
expect_ok("zoo2 prefix pairwise" _px_out
  --n 3 --tt 96 --start 6 --max 6 --no-cegar --cubes 0 --seed 0
  --prefix-colex --cardinality pairwise)
line_with("${_px_out}" "\"k\":6,\"status\":\"SAT\"" _px_budget)
if(NOT _px_budget MATCHES "\"variables\":315,\"clauses\":3750")
  message(FATAL_ERROR "zoo2 prefix pairwise pin wrong\n${_px_budget}")
endif()
expect_ok("zoo2 prefix no-colex after" _pn_out
  --n 3 --tt 96 --start 6 --max 6 --no-cegar --cubes 0 --seed 0
  --prefix-colex --no-colex-fanins)
line_with("${_pn_out}" "\"k\":6,\"status\":\"SAT\"" _pn_budget)
if(NOT _pn_budget MATCHES "\"variables\":315,\"clauses\":3700")
  message(FATAL_ERROR "zoo2 prefix no-colex-after pin wrong\n${_pn_budget}")
endif()
expect_ok("zoo2 prefix no-colex before" _pn2_out
  --n 3 --tt 96 --start 6 --max 6 --no-cegar --cubes 0 --seed 0
  --no-colex-fanins --prefix-colex)
line_with("${_pn2_out}" "\"k\":6,\"status\":\"SAT\"" _pn2_budget)
if(NOT _pn2_budget MATCHES "\"variables\":315,\"clauses\":3700")
  message(FATAL_ERROR "zoo2 prefix no-colex-before pin wrong\n${_pn2_budget}")
endif()
expect_ok("zoo2 factored one-hot" _fo_out
  --n 3 --tt 96 --start 6 --max 6 --no-cegar --cubes 0 --seed 0
  --factored-mux --no-truth-table-ops)
line_with("${_fo_out}" "\"k\":6,\"status\":\"SAT\"" _fo_budget)
if(NOT _fo_budget MATCHES "\"variables\":423,\"clauses\":4347")
  message(FATAL_ERROR "zoo2 factored one-hot pin wrong\n${_fo_budget}")
endif()
expect_ok("zoo2 signed one-hot" _so_out
  --n 3 --tt 96 --start 6 --max 6 --no-cegar --cubes 0 --seed 0
  --signed-reconvergence-noreapply --no-truth-table-ops)
line_with("${_so_out}" "\"k\":6,\"status\":\"SAT\"" _so_budget)
if(NOT _so_budget MATCHES "\"variables\":244,\"clauses\":33158")
  message(FATAL_ERROR "zoo2 signed one-hot pin wrong\n${_so_budget}")
endif()
expect_fail2("zoo2 monotone canalization refused"
  "synsat_synth_c: --monotone combines only with the default breaks: no constructive witnesses, witness cache, truth-table operators, symmetry orders or opt-in pruning rules\n"
  --n 2 --tt 8 --start 1 --max 1 --no-cegar --cubes 0 --seed 0
  --monotone --prune-output-canalization)
expect_fail2("zoo2 first-gate monotone refused"
  "synsat_synth_c: first-gate bounds require a live-gate free-complement search with at most six inputs; portable proof export for its selector exclusions is still unavailable\n"
  --n 2 --tt 8 --start 1 --max 1 --no-cegar --cubes 0 --seed 0
  --monotone --first-gate-bounds)
expect_fail2("zoo2 signed proof scope refused"
  "synsat_synth_c: proofs with --symvar/--symgroup need the symvar proof scope: native operator order, no monotone basis and no opt-in pruning rule outside that proof\n"
  --n 2 --tt 8 --start 1 --max 1 --no-cegar --cubes 0 --seed 0
  --signed-reconvergence-noreapply --symgroup --proof-prefix "${work}/signed_proof")
message(STATUS "zoo2 variants/refusals: ok")

# --- Phase 8 batch-2b encoder zoo (CLI) ---
# Clause-order variants: identical counts (315/4078), encoding order
# only; the proved scope stays true (inside-scope pin).
foreach(_order IN ITEMS short-first long-first lexicographic)
  expect_ok("zoo2b clause-order ${_order}" _co_out
    --n 3 --tt 96 --start 6 --max 6 --no-cegar --cubes 0 --seed 0
    --clause-order ${_order})
  line_with("${_co_out}" "\"k\":6,\"status\":\"SAT\"" _co_budget)
  if(NOT _co_budget MATCHES "\"variables\":315,\"clauses\":4078"
     OR NOT _co_budget MATCHES "\"symmetry_options_proved_compatible\":true")
    message(FATAL_ERROR "clause-order ${_order} pin wrong\n${_co_budget}")
  endif()
  message(STATUS "zoo2b clause-order ${_order}: ok")
endforeach()
expect_fail2("zoo2b clause-order bogus"
  "synsat_synth_c: unknown clause order: bogus\n"
  --n 3 --tt 96 --start 6 --max 6 --no-cegar --cubes 0 --clause-order bogus)

# Dynamic simulation variables (oracle pins; totals match the
# preallocated encoding when every row is activated).
expect_ok("zoo2b dynamic xor3 k6" _dyn_out
  --n 3 --tt 96 --start 6 --max 6 --no-cegar --cubes 0 --seed 0
  --dynamic-simulation-vars)
line_with("${_dyn_out}" "\"k\":6,\"status\":\"SAT\"" _dyn_budget)
if(NOT _dyn_budget MATCHES "\"variables\":315,\"clauses\":4078")
  message(FATAL_ERROR "dynamic xor3 k6 pin wrong\n${_dyn_budget}")
endif()
expect_ok("zoo2b dynamic factored lex xor3 k5" _dynf_out
  --n 3 --tt 96 --start 5 --max 5 --no-cegar --cubes 0 --seed 0
  --dynamic-simulation-vars --factored-mux --clause-order lexicographic)
line_with("${_dynf_out}" "\"k\":5,\"status\":\"UNSAT\"" _dynf_budget)
if(NOT _dynf_budget MATCHES "\"variables\":301,\"clauses\":2456")
  message(FATAL_ERROR "dynamic factored lex pin wrong\n${_dynf_budget}")
endif()
message(STATUS "zoo2b dynamic: ok")

# CEGAR replay: deterministic first-order run pins the row order;
# duplicate/uncared/no-CEGAR refusals carry the C++ messages.
expect_ok("zoo2b replay xor3" _rp_out
  --n 3 --tt 96 --start 1 --max 6 --cubes 0 --seed 0
  --cegar-order first --initial-rows 2 --cegar-replay 5,3,7)
line_with("${_rp_out}" "\"k\":6,\"status\":\"SAT\"" _rp_budget)
if(NOT _rp_budget MATCHES "\"cegar_rows\":\\[5,3,7,1,2,4,6\\]")
  message(FATAL_ERROR "replay row order pin wrong\n${_rp_budget}")
endif()
line_with("${_rp_out}" "\"final\":\"SAT\",\"steps\":6" _rp_final)
expect_fail2("zoo2b replay duplicate"
  "synsat_synth_c: CEGAR replay sequence contains a duplicate row\n"
  --n 3 --tt 96 --start 1 --max 6 --cubes 0 --cegar-replay 5,5)
expect_fail2("zoo2b replay uncared"
  "synsat_synth_c: CEGAR replay rows must be cared, nonredundant assignments\n"
  --n 2 --tt 6 --care 7 --start 1 --max 3 --cubes 0 --cegar-replay 3)
expect_fail2("zoo2b replay without cegar"
  "synsat_synth_c: CEGAR row replay requires CEGAR to be enabled\n"
  --n 3 --tt 96 --start 6 --max 6 --no-cegar --cubes 0 --cegar-replay 5)
if(WIN32)
  expect_fail2("zoo2b replay junk list"
    "synsat_synth_c: invalid stoi argument\n"
    --n 3 --tt 96 --start 1 --max 6 --cubes 0 --cegar-replay 1,x)
else()
  expect_fail2("zoo2b replay junk list"
    "synsat_synth_c: stoi\n"
    --n 3 --tt 96 --start 1 --max 6 --cubes 0 --cegar-replay 1,x)
endif()
message(STATUS "zoo2b replay: ok")

# Reuse CEGAR rows across budgets (rows_reused pin, first-order run).
expect_ok("zoo2b reuse xor3" _ru_out
  --n 3 --tt 96 --start 1 --max 6 --cubes 0 --seed 0
  --cegar-order first --initial-rows 2 --reuse-cegar-rows)
line_with("${_ru_out}" "\"k\":3,\"status\":\"UNSAT\"" _ru_budget)
if(NOT _ru_budget MATCHES "\"rows_reused\":6")
  message(FATAL_ERROR "reuse rows_reused pin wrong\n${_ru_budget}")
endif()
line_with("${_ru_out}" "\"final\":\"SAT\",\"steps\":6" _ru_final)
message(STATUS "zoo2b reuse: ok")

# Light/adaptive profiles: method + light_* JSON fields, stripped
# encoding under light, fallback under a tiny conflict cap.
expect_ok("zoo2b light xor3" _li_out
  --n 3 --tt 96 --start 6 --max 6 --no-cegar --cubes 0 --seed 0
  --search-profile light --cofactor-reader-caps)
line_with("${_li_out}" "\"k\":6,\"status\":\"SAT\"" _li_budget)
if(NOT _li_budget MATCHES "\"variables\":315,\"clauses\":4078"
   OR NOT _li_budget MATCHES "\"method\":\"light-sat\""
   OR _li_budget MATCHES "\"light_attempted\"")
  message(FATAL_ERROR "light pin wrong\n${_li_budget}")
endif()
expect_ok("zoo2b adaptive xor3" _ad_out
  --n 3 --tt 96 --start 6 --max 6 --no-cegar --cubes 0 --seed 0
  --search-profile adaptive)
line_with("${_ad_out}" "\"k\":6,\"status\":\"SAT\"" _ad_budget)
if(NOT _ad_budget MATCHES "\"method\":\"light-sat\""
   OR NOT _ad_budget MATCHES "\"light_attempted\":true,\"light_fallback\":false,\"light_seconds\":"
   OR NOT _ad_budget MATCHES "\"light_conflicts\":[0-9]+")
  message(FATAL_ERROR "adaptive pin wrong\n${_ad_budget}")
endif()
expect_ok("zoo2b adaptive fallback" _adf_out
  --n 3 --tt 96 --start 6 --max 6 --no-cegar --cubes 0 --seed 0
  --search-profile adaptive --light-conflicts 1)
line_with("${_adf_out}" "\"k\":6,\"status\":\"SAT\"" _adf_budget)
if(NOT _adf_budget MATCHES "\"method\":\"strong-fallback\""
   OR NOT _adf_budget MATCHES "\"light_attempted\":true,\"light_fallback\":true"
   OR NOT _adf_budget MATCHES "\"light_conflicts\":1[^0-9]")
  message(FATAL_ERROR "adaptive fallback pin wrong\n${_adf_budget}")
endif()
execute_process(COMMAND "${EXE}" --n 3 --tt 96 --start 6 --max 6
                        --no-cegar --cubes 0 --seed 0
                        --search-profile adaptive --conflict-budget 10
                RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 1 OR NOT _out MATCHES "\"final\":\"UNKNOWN\""
   OR NOT _out MATCHES "\"method\":\"light-sat\""
   OR NOT _out MATCHES "\"light_fallback\":false"
   OR NOT _out MATCHES "\"light_conflicts\":10[^0-9]")
  message(FATAL_ERROR "adaptive exhaustion pin wrong (exit ${_rc})\n${_out}${_err}")
endif()
expect_fail2("zoo2b light-conflicts zero"
  "synsat_synth_c: light conflicts must be positive\n"
  --n 3 --tt 96 --start 6 --max 6 --no-cegar --cubes 0
  --search-profile adaptive --light-conflicts 0)
expect_fail2("zoo2b search-profile bogus"
  "synsat_synth_c: unknown search profile: bogus\n"
  --n 3 --tt 96 --start 6 --max 6 --no-cegar --cubes 0 --search-profile bogus)
message(STATUS "zoo2b profiles: ok")

# Monotone with batch-2b encodings (scope reports off; gates are
# AND/OR-only per the unit pin), and the truth-table-ops scope refusal.
expect_ok("zoo2b monotone dyn lex and4" _md_out
  --n 4 --tt 8000 --start 3 --max 3 --no-cegar --cubes 0 --seed 0
  --monotone --dynamic-simulation-vars --clause-order lexicographic)
line_with("${_md_out}" "\"final\":\"SAT\",\"steps\":3" _md_final)
if(NOT _md_final MATCHES "\"symmetry_options_proved_compatible\":false")
  message(FATAL_ERROR "zoo2b monotone final scope wrong\n${_md_final}")
endif()
expect_fail2("zoo2b monotone truth-table ops refused"
  "synsat_synth_c: --monotone combines only with the default breaks: no constructive witnesses, witness cache, truth-table operators, symmetry orders or opt-in pruning rules\n"
  --n 2 --tt 8 --start 1 --max 1 --no-cegar --cubes 0 --seed 0
  --monotone --truth-table-ops)
message(STATUS "zoo2b monotone: ok")

# --- trace-cnf smoke ---
set(trace_prefix "${work}/trace_and2")
expect_ok("trace and2" trace_out --n 2 --tt 8 --start 1 --max 1 --no-cegar --cubes 0 --seed 0 --trace-cnf "${trace_prefix}")
string(FIND "${trace_out}" "\"cnf_trace_prefix\"" _at)
if(_at EQUAL -1)
  message(FATAL_ERROR "trace run lacks cnf_trace_prefix\n${trace_out}")
endif()
if(NOT EXISTS "${trace_prefix}.k1.round0000.cnf")
  message(FATAL_ERROR "trace round0000 file missing")
endif()
file(GLOB _trace_rounds "${trace_prefix}.k1.round*.cnf")
list(LENGTH _trace_rounds _trace_count)
if(_trace_count LESS 2)
  message(FATAL_ERROR "trace round files missing (found ${_trace_count})")
endif()
message(STATUS "trace-cnf smoke: ok")

# --- SYN-12A math-certificate wiring ---
# Bound-only direct file (C++ test section: checked math certificate
# is proof-backed): AND2 lower bound 1, header line, no timing fields
# without --proof-timing.
set(math_and "${work}/and2.mathcert")
file(REMOVE "${math_and}")
expect_ok("math bound and2" math_out
  --n 2 --tt 8 --bound-only --math-certificate "${math_and}")
if(NOT math_out MATCHES "\"lower_bound\":1"
   OR NOT math_out MATCHES "\"trust_tier\":\"proof-backed\""
   OR NOT math_out MATCHES "\"math_certificate\":\""
   OR math_out MATCHES "generation_seconds"
   OR NOT EXISTS "${math_and}")
  message(FATAL_ERROR "math bound-only AND2 wrong\n${math_out}")
endif()
file(STRINGS "${math_and}" math_and_lines)
list(GET math_and_lines 0 math_and_header)
if(NOT math_and_header STREQUAL "SYNSAT-AIG-BOUND-1")
  message(FATAL_ERROR "math AND2 header wrong: ${math_and_header}")
endif()
message(STATUS "math bound-only direct: ok")

# Parity4 direct certificates are byte-identical across runs.
set(math_p4 "${work}/parity4.mathcert")
expect_ok("math bound parity4" math_out
  --n 4 --tt 6996 --bound-only --math-certificate "${math_p4}")
if(NOT math_out MATCHES "\"lower_bound\":8"
   OR NOT math_out MATCHES "\"math_certificate\":\"[^\"]*parity4.mathcert\"")
  message(FATAL_ERROR "math bound-only parity4 lower/path wrong\n${math_out}")
endif()
file(SHA256 "${math_p4}" math_p4_sha1)
expect_ok("math bound parity4 rerun" math_out
  --n 4 --tt 6996 --bound-only --math-certificate "${math_p4}")
file(SHA256 "${math_p4}" math_p4_sha2)
if(NOT math_p4_sha1 STREQUAL math_p4_sha2)
  message(FATAL_ERROR "math direct rerun bytes differ")
endif()
message(STATUS "math direct rerun identity: ok")

# DB populate -> reuse -> corrupt/wrong-target regeneration (silent,
# check-on-hit in the store): hit flags flip false/true/false/false
# and the published bytes are restored exactly.
set(math_db "${work}/mathdb")
file(REMOVE_RECURSE "${math_db}")
expect_ok("math db populate" math_out
  --n 4 --tt 6996 --bound-only --math-certificate-db "${math_db}")
if(NOT math_out MATCHES "\"math_certificate_db_hit\":false"
   OR NOT math_out MATCHES "\"lower_bound\":8"
   OR NOT math_out MATCHES "\"math_certificate\":\"[^\"]*aig-bound-1-n4-6996-ffff.math\"")
  message(FATAL_ERROR "math db populate wrong\n${math_out}")
endif()
set(math_db_file "${math_db}/aig-bound-1-n4-6996-ffff.math")
if(NOT EXISTS "${math_db_file}")
  message(FATAL_ERROR "math db file missing: ${math_db_file}")
endif()
file(SHA256 "${math_db_file}" math_db_sha)
expect_ok("math db reuse" math_out
  --n 4 --tt 6996 --bound-only --math-certificate-db "${math_db}")
if(NOT math_out MATCHES "\"math_certificate_db_hit\":true")
  message(FATAL_ERROR "math db reuse must hit\n${math_out}")
endif()
file(SHA256 "${math_db_file}" math_db_sha2)
if(NOT math_db_sha STREQUAL math_db_sha2)
  message(FATAL_ERROR "math db reuse changed bytes")
endif()
file(WRITE "${math_db_file}" "garbage\n")
expect_ok("math db corrupt" math_out
  --n 4 --tt 6996 --bound-only --math-certificate-db "${math_db}")
file(SHA256 "${math_db_file}" math_db_sha3)
if(NOT math_out MATCHES "\"math_certificate_db_hit\":false"
   OR NOT math_db_sha STREQUAL math_db_sha3)
  message(FATAL_ERROR "math db corrupt entry not regenerated\n${math_out}")
endif()
file(WRITE "${math_db_file}" "SYNSAT-AIG-BOUND-1\n3 150 255 small 6\nroot 0\n")
expect_ok("math db wrong target" math_out
  --n 4 --tt 6996 --bound-only --math-certificate-db "${math_db}")
file(SHA256 "${math_db_file}" math_db_sha4)
if(NOT math_out MATCHES "\"math_certificate_db_hit\":false"
   OR NOT math_db_sha STREQUAL math_db_sha4)
  message(FATAL_ERROR "math db wrong-target entry not regenerated\n${math_out}")
endif()
file(GLOB math_db_entries "${math_db}/*.math")
list(LENGTH math_db_entries math_db_entry_count)
if(NOT math_db_entry_count EQUAL 1)
  message(FATAL_ERROR "math db must hold exactly one published file, got: ${math_db_entries}")
endif()
message(STATUS "math db populate/reuse/regen: ok")

# --certified-enum4: ba3f strengthens 4 -> 5 via a small4 node; the DB
# key gains the four- infix (store semantics, math-report pins).
set(math_ba3f4 "${work}/ba3f4.mathcert")
expect_ok("math enum4 direct" math_out
  --n 4 --tt ba3f --bound-only --certified-enum4 --math-certificate "${math_ba3f4}")
if(NOT math_out MATCHES "\"lower_bound\":5")
  message(FATAL_ERROR "math enum4 lower wrong\n${math_out}")
endif()
file(READ "${math_ba3f4}" math_ba3f4_text)
string(FIND "${math_ba3f4_text}" "small4 5" math_ba3f4_at)
if(math_ba3f4_at EQUAL -1)
  message(FATAL_ERROR "math enum4 file lacks small4 5 node\n${math_ba3f4_text}")
endif()
expect_ok("math no enum4" math_out
  --n 4 --tt ba3f --bound-only --math-certificate "${work}/ba3f.mathcert")
if(NOT math_out MATCHES "\"lower_bound\":4")
  message(FATAL_ERROR "math no-enum4 lower wrong\n${math_out}")
endif()
set(math_db4 "${work}/mathdb4")
file(REMOVE_RECURSE "${math_db4}")
expect_ok("math enum4 db" math_out
  --n 4 --tt ba3f --bound-only --certified-enum4 --math-certificate-db "${math_db4}")
if(NOT math_out MATCHES "\"lower_bound\":5"
   OR NOT EXISTS "${math_db4}/aig-bound-1-four-n4-ba3f-ffff.math")
  message(FATAL_ERROR "math enum4 db wrong\n${math_out}")
endif()
message(STATUS "math certified-enum4: ok")

# --proof-timing: direct mode reports generation+verification seconds;
# DB mode reports only the hit flag (synthesis_cli.cpp report lambda).
expect_ok("math timing direct" math_out
  --n 4 --tt 6996 --bound-only --proof-timing --math-certificate "${work}/pt.mathcert")
if(NOT math_out MATCHES "\"math_certificate_generation_seconds\":"
   OR NOT math_out MATCHES "\"math_certificate_verification_seconds\":")
  message(FATAL_ERROR "math timing direct fields missing\n${math_out}")
endif()
expect_ok("math timing db" math_out
  --n 4 --tt 6996 --bound-only --proof-timing --math-certificate-db "${math_db}")
if(NOT math_out MATCHES "\"math_certificate_db_hit\":true"
   OR math_out MATCHES "generation_seconds")
  message(FATAL_ERROR "math timing db fields wrong\n${math_out}")
endif()
message(STATUS "math proof-timing fields: ok")

# Search: math-only cover (parity3 floor 6 over range 0..5: prelude,
# no budget lines, proof-backed UNSAT - CLI mirror of
# test_math_certificate.cpp:201-203).
expect_ok("math cover search" math_out
  --n 3 --tt 96 --start 0 --max 5 --no-cegar --cubes 0 --seed 0
  --math-certificate "${work}/cover.mathcert")
line_with("${math_out}" "\"certified_math_lower_bound\":6" math_prelude)
if(NOT math_prelude MATCHES "\"proved_through\":5"
   OR NOT math_prelude MATCHES "\"trust_tier\":\"proof-backed\"")
  message(FATAL_ERROR "math cover prelude wrong\n${math_prelude}")
endif()
if(math_out MATCHES "\"k\":")
  message(FATAL_ERROR "math cover must search no budgets\n${math_out}")
endif()
line_with("${math_out}" "\"final\":\"UNSAT_WITHIN_RANGE\"" math_final)
if(NOT math_final MATCHES "\"trust_tier\":\"proof-backed\"")
  message(FATAL_ERROR "math cover final tier wrong\n${math_final}")
endif()
message(STATUS "math cover search: ok")

# Search through the DB: the store-owned strings flow through
# cs_minimum_aig and the search exits (UNSAT-final cover, then a
# SAT-final XOR2) on both populate and reuse runs.
set(math_dbsearch "${work}/mathdbsearch")
file(REMOVE_RECURSE "${math_dbsearch}")
expect_ok("math db search populate" math_out
  --n 3 --tt 96 --start 0 --max 5 --no-cegar --cubes 0 --seed 0
  --math-certificate-db "${math_dbsearch}")
line_with("${math_out}" "\"certified_math_lower_bound\":6" math_db_prelude)
if(NOT math_db_prelude MATCHES "\"math_certificate_db_hit\":false"
   OR NOT math_db_prelude MATCHES "\"proved_through\":5")
  message(FATAL_ERROR "math db search populate prelude wrong\n${math_db_prelude}")
endif()
line_with("${math_out}" "\"final\":\"UNSAT_WITHIN_RANGE\"" math_db_final)
if(NOT math_db_final MATCHES "\"trust_tier\":\"proof-backed\"")
  message(FATAL_ERROR "math db search final tier wrong\n${math_db_final}")
endif()
expect_ok("math db search reuse" math_out
  --n 3 --tt 96 --start 0 --max 5 --no-cegar --cubes 0 --seed 0
  --math-certificate-db "${math_dbsearch}")
line_with("${math_out}" "\"certified_math_lower_bound\":6" math_db_prelude2)
if(NOT math_db_prelude2 MATCHES "\"math_certificate_db_hit\":true")
  message(FATAL_ERROR "math db search reuse prelude wrong\n${math_db_prelude2}")
endif()
expect_ok("math db search xor2 sat" math_out
  --n 2 --tt 6 --start 1 --max 3 --no-cegar --cubes 0 --seed 0
  --math-certificate-db "${math_dbsearch}")
line_with("${math_out}" "\"final\":\"SAT\",\"steps\":3" math_db_x2_final)
if(NOT math_db_x2_final MATCHES "\"trust_tier\":\"proof-backed\"")
  message(FATAL_ERROR "math db search xor2 final tier wrong\n${math_db_x2_final}")
endif()
message(STATUS "math db search modes: ok")

# Search: certified floor meets the constructive witness at k=6 with
# no solver call (steps 6, method != sat, final proof-backed).
expect_ok("math constructive meet" math_out
  --n 3 --tt 96 --start 0 --max 6 --no-cegar --cubes 0 --seed 0
  --constructive --math-certificate "${work}/meet.mathcert")
line_with("${math_out}" "\"k\":6,\"status\":\"SAT\"" math_meet_budget)
if(NOT math_meet_budget MATCHES "\"method\":\""
   OR math_meet_budget MATCHES "\"method\":\"sat\"")
  message(FATAL_ERROR "math constructive budget method wrong\n${math_meet_budget}")
endif()
if(math_out MATCHES "\"k\":[1-5],")
  message(FATAL_ERROR "math constructive must skip budgets below 6\n${math_out}")
endif()
line_with("${math_out}" "\"final\":\"SAT\",\"steps\":6" math_meet_final)
if(NOT math_meet_final MATCHES "\"trust_tier\":\"proof-backed\"")
  message(FATAL_ERROR "math constructive final tier wrong\n${math_meet_final}")
endif()
message(STATUS "math constructive meet: ok")

# Search: parity4 floor 8 skips k<8; k8 UNSAT is proof-checked in-CLI
# (math flags set check_proofs), k9 encoding identity is unchanged.
expect_ok("math parity4 search" math_out
  --n 4 --tt 6996 --start 1 --max 9 --no-cegar --cubes 0 --seed 0
  --math-certificate "${work}/p4search.mathcert")
line_with("${math_out}" "\"certified_math_lower_bound\":8" math_p4_prelude)
if(NOT math_p4_prelude MATCHES "\"proved_through\":7")
  message(FATAL_ERROR "math parity4 prelude wrong\n${math_prelude}")
endif()
if(math_out MATCHES "\"k\":[1-7],")
  message(FATAL_ERROR "math parity4 searched below the certified floor\n${math_out}")
endif()
line_with("${math_out}" "\"k\":8,\"status\":\"UNSAT\"" math_p4_k8)
if(NOT math_p4_k8 MATCHES "\"variables\":995,\"clauses\":21559"
   OR NOT math_p4_k8 MATCHES "\"proof_checked\":true"
   OR NOT math_p4_k8 MATCHES "\"trust_tier\":\"proof-backed\"")
  message(FATAL_ERROR "math parity4 k8 line wrong\n${math_p4_k8}")
endif()
line_with("${math_out}" "\"k\":9,\"status\":\"SAT\"" math_p4_k9)
if(NOT math_p4_k9 MATCHES "\"variables\":1205,\"clauses\":29398")
  message(FATAL_ERROR "math parity4 k9 encoding pin wrong\n${math_p4_k9}")
endif()
line_with("${math_out}" "\"final\":\"SAT\",\"steps\":9" math_p4_final)
if(NOT math_p4_final MATCHES "\"trust_tier\":\"proof-backed\"")
  message(FATAL_ERROR "math parity4 final tier wrong\n${math_p4_final}")
endif()
message(STATUS "math parity4 search: ok")

# Math refusals (exact C++ messages, exit 2, no stdout, no file).
expect_fail2("math choose either"
  "synsat_synth_c: choose either --math-certificate or --math-certificate-db\n"
  --n 2 --tt 8 --start 1 --max 1 --math-certificate "${work}/x.mathcert"
  --math-certificate-db "${work}/mathdbx")
expect_fail2("math enum4 needs output"
  "synsat_synth_c: --certified-enum4 requires mathematical certificate output\n"
  --n 2 --tt 8 --bound-only --certified-enum4)
set(math_co "${work}/construct.mathcert")
file(REMOVE "${math_co}")
expect_fail2("math construct-only refused"
  "synsat_synth_c: --construct-only does not run certified minimum search\n"
  --n 2 --tt 8 --construct-only --max 2 --math-certificate "${math_co}")
if(EXISTS "${math_co}")
  message(FATAL_ERROR "math construct-only refusal must not create the certificate")
endif()
expect_fail2("math unwritable path"
  "synsat_synth_c: cannot open mathematical certificate: ${work}/no_such_dir/x.mathcert\n"
  --n 2 --tt 8 --bound-only --math-certificate "${work}/no_such_dir/x.mathcert")
# (CMake drops the empty argv element, so the exact empty-value
# messages are pinned by direct invocation instead - see the SYN-12A
# report oracle battery, where both exes match byte-for-byte.)
expect_fail("math empty path" --n 2 --tt 8 --bound-only --math-certificate "")
expect_fail("math empty db" --n 2 --tt 8 --bound-only --math-certificate-db "")
# n > 6 (table-file only): pack dimension refusal before any output.
set(math_t7 "${work}/math7.table")
set(_t7_text "")
foreach(_r RANGE 0 127)
  string(APPEND _t7_text "${_r} 0\n")
endforeach()
file(WRITE "${math_t7}" "${_t7_text}")
expect_fail2("math n7 dimension"
  "synsat_synth_c: mathematical certificates need 0 to 6 inputs and complete table dimensions\n"
  --n 7 --table-file "${math_t7}" --bound-only --math-certificate "${work}/t7.mathcert")
expect_fail2("math n7 dimension db"
  "synsat_synth_c: mathematical certificates need 0 to 6 inputs and complete table dimensions\n"
  --n 7 --table-file "${math_t7}" --bound-only --math-certificate-db "${work}/mathdb7")
# DB path that is a regular file: store cannot create the directory.
set(math_dbfile "${work}/mathdbfile")
file(WRITE "${math_dbfile}" "x\n")
expect_fail2("math db is a file"
  "synsat_synth_c: cannot create mathematical certificate directory\n"
  --n 2 --tt 8 --bound-only --math-certificate-db "${math_dbfile}")
message(STATUS "math refusals: ok")

# --- refusal table (exact stderr, exit 2, no stdout) ---
expect_fail2("native cardinality refused"
  "synsat_synth_c: --cardinality native is not implemented in this build: cfull has no native at-most-one constraint (refusing rather than silently falling back to pairwise)\n"
  --n 2 --tt 8 --start 1 --max 1 --cardinality native)
# Phase 11 explicit cube split (static partition, non-proof): accepted
# with verdict/optimality pinned; SAT witness identity and solver
# stats are schedule-dependent, UNSAT cubes_solved is the exact cube
# product (parity4 k5: depth2 28*21=588, depth1 28).
expect_ok("cubes and2 sat" _cubes_sat
  --n 2 --tt 8 --start 1 --max 1 --cubes 4 --no-cegar --seed 0)
if(NOT _cubes_sat MATCHES "\"cubes_solved\":[0-9]+,\"cube_solve_sum_seconds\":"
   OR NOT _cubes_sat MATCHES "\"cube_splits\":0,\"cube_sub_exclusions\":0,\"cube_core_skips\":0,\"cube_shared_clauses\":0")
  message(FATAL_ERROR "cubes and2 JSON cube block wrong\n${_cubes_sat}")
endif()
line_with("${_cubes_sat}" "\"final\":\"SAT\",\"steps\":1" _cubes_final)
expect_ok("cubes parity4 k5 unsat" _cubes_unsat
  --n 4 --tt 6996 --start 5 --max 5 --cubes 4 --no-cegar --seed 0)
line_with("${_cubes_unsat}" "\"k\":5,\"status\":\"UNSAT\"" _cubes_k5)
if(NOT _cubes_k5 MATCHES "\"cubes_solved\":588,")
  message(FATAL_ERROR "cubes parity4 k5 depth2 count must be exact 588\n${_cubes_k5}")
endif()
expect_ok("cubes parity4 k5 depth1" _cubes_unsat_d1
  --n 4 --tt 6996 --start 5 --max 5 --cubes 4 --cube-depth 1 --no-cegar --seed 0)
line_with("${_cubes_unsat_d1}" "\"k\":5,\"status\":\"UNSAT\"" _cubes_k5_d1)
if(NOT _cubes_k5_d1 MATCHES "\"cubes_solved\":28,")
  message(FATAL_ERROR "cubes parity4 k5 depth1 count must be exact 28\n${_cubes_k5_d1}")
endif()
message(STATUS "cubes accepted: ok")
expect_fail2("cubes proof refused"
  "synsat_synth_c: --cubes with a positive worker count is not implemented with proof output in this build (cube proof packages are Phase 11b)\n"
  --n 2 --tt 8 --start 1 --max 1 --cubes 4 --proof-prefix "${work}/cp")
expect_fail2("cube-lrup with cubes refused"
  "synsat_synth_c: --cubes with a positive worker count is not implemented with proof output in this build (cube proof packages are Phase 11b)\n"
  --n 2 --tt 8 --start 1 --max 1 --cubes 4 --cube-lrup)
expect_fail2("cubes trace refused"
  "synsat_synth_c: the cube split does not record the CEGAR CNF trace\n"
  --n 2 --tt 8 --start 1 --max 1 --cubes 4 --trace-cnf "${work}/ct")
expect_fail2("portfolio refused"
  "synsat_synth_c: --portfolio with more than one worker is not implemented in this build (parallel search is Phase 11)\n"
  --n 2 --tt 8 --start 1 --max 1 --portfolio 4 --cubes 0)
expect_fail2("auto refused"
  "synsat_synth_c: --auto is not implemented in this build (Levin auto mode is Phase 11/12)\n"
  --n 2 --tt 8 --start 1 --max 1 --auto)
expect_fail2("auto-conflicts refused"
  "synsat_synth_c: --auto-conflicts is not implemented in this build (Levin auto mode is Phase 11/12)\n"
  --n 2 --tt 8 --start 1 --max 1 --auto-conflicts 100)
expect_fail2("multi-output late refused"
  "synsat_synth_c: unknown option: --multi-output\n"
  --n 2 --multi-output --target 6 --max 3)
expect_fail2("fence refused"
  "synsat_synth_c: --fence-topology is not implemented in this build (parallel search is Phase 11)\n"
  --n 2 --tt 8 --start 1 --max 1 --fence-topology)
expect_fail2("inprocess refused"
  "synsat_synth_c: --inprocess is not implemented in this build (inprocessing is Phase 9)\n"
  --n 2 --tt 8 --start 1 --max 1 --inprocess)
expect_fail2("unknown option"
  "synsat_synth_c: unknown option: --frobnicate\n"
  --frobnicate)

# --- Phase 12 census slice: SD0 decision census + SOB env knobs ---
# parity3 (n=3 tt=96) k=4 --no-cegar pins are the synsat_synth (C++)
# oracle values: census on -> sd0 block + SYNSAT_CENSUS stderr per
# solve; SOB arms change the trajectory (arm1/2 conflicts 123, arm3
# 387, control 87); disabled values omit both blocks entirely.
set(_census_args --n 3 --tt 96 --start 4 --max 4 --no-cegar --cubes 0 --seed 0)
function(census_run label)
  execute_process(COMMAND "${CMAKE_COMMAND}" -E env ${ARGN} "${EXE}" ${_census_args}
                  RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "${label}: exit ${_rc}\n${_out}${_err}")
  endif()
  set(_census_out "${_out}" PARENT_SCOPE)
  set(_census_err "${_err}" PARENT_SCOPE)
endfunction()
function(census_expect label needle)
  string(FIND "${_census_out}" "${needle}" _at_out)
  string(FIND "${_census_err}" "${needle}" _at_err)
  if(_at_out EQUAL -1 AND _at_err EQUAL -1)
    message(FATAL_ERROR "${label}: '${needle}' missing\nstdout: ${_census_out}\nstderr: ${_census_err}")
  endif()
endfunction()
function(census_expect_absent label needle)
  string(FIND "${_census_out}" "${needle}" _at_out)
  string(FIND "${_census_err}" "${needle}" _at_err)
  if(NOT _at_out EQUAL -1 OR NOT _at_err EQUAL -1)
    message(FATAL_ERROR "${label}: '${needle}' must be absent\nstdout: ${_census_out}\nstderr: ${_census_err}")
  endif()
endfunction()

census_run("census on" SYNSAT_DECISION_CENSUS=1)
census_expect("census on sd0 block"
  "\"sd0_learned_n_struct\":63,\"sd0_learned_n_sim\":23,\"sd0_learned_n_other\":0")
census_expect("census on margin" "\"sd0_margin_n\":57,\"sd0_margin_hist0\":0,\"sd0_margin_hist1\":28")
census_expect("census on latch" "\"sd0_census_enabled\":1,\"cegar_rows\"")
census_expect("census on stderr" "SYNSAT_CENSUS total=154")
census_expect("census on stderr sim" "sim_total=57 sim_i=0 sim_ii_forced=22")
census_expect_absent("census on no ge block" "\"ge_rows_touched\"")
message(STATUS "census on: ok")

census_run("census limit 0" SYNSAT_DECISION_CENSUS=1 SYNSAT_CENSUS_EVAL_LIMIT=0)
census_expect("limit0 skipped" "sim_eval_skipped=57 sim_eval_done=0")
census_expect("limit0 margin kept" "\"sd0_margin_n\":57")
message(STATUS "census eval limit: ok")

census_run("census stride 2" SYNSAT_DECISION_CENSUS=1 SYNSAT_CENSUS_EVAL_STRIDE=2)
census_expect("stride2 margin" "\"sd0_margin_n\":28,\"sd0_margin_hist0\":0,\"sd0_margin_hist1\":15")
census_expect("stride2 eval split" "sim_eval_skipped=29 sim_eval_done=28")
message(STATUS "census stride: ok")

census_run("census garbage knobs swallowed" SYNSAT_DECISION_CENSUS=on
  SYNSAT_CENSUS_EVAL_LIMIT=abc SYNSAT_CENSUS_EVAL_STRIDE=xyz)
census_expect("garbage knobs keep defaults" "\"sd0_margin_n\":57")
message(STATUS "census garbage-env: ok")

census_run("census off value" SYNSAT_DECISION_CENSUS=0)
census_expect_absent("off value no sd0" "\"sd0_learned_n_struct\"")
census_expect_absent("off value no stderr" "SYNSAT_CENSUS")
census_expect("off value control trajectory" "\"conflicts\":87")
message(STATUS "census off: ok")

foreach(_arm 1 2)
  census_run("sob arm ${_arm}" SYNSAT_SOB_ARM=${_arm})
  census_expect("sob stderr" "SYNSAT_SOB arm=${_arm} fallback_invocations=0 fallback_forced=0 fallback_both_conflict=0 stat_decisions=227 stat_conflicts=123")
  census_expect("sob trajectory" "\"conflicts\":123,\"decisions\":227")
  census_expect_absent("sob no sd0" "\"sd0_learned_n_struct\"")
endforeach()
message(STATUS "sob arms 1-2: ok")

census_run("sob arm 3" SYNSAT_SOB_ARM=3)
census_expect("arm3 stderr" "SYNSAT_SOB arm=3 fallback_invocations=0")
census_expect("arm3 trajectory" "\"conflicts\":387,\"decisions\":526")
message(STATUS "sob arm 3: ok")

census_run("sob arm 0 control" SYNSAT_SOB_ARM=0)
census_expect_absent("arm0 no sob line" "SYNSAT_SOB")
census_expect("arm0 control trajectory" "\"conflicts\":87,\"decisions\":154")
census_run("sob prefix parse" SYNSAT_SOB_ARM=2abc)
census_expect("stoi prefix accepted" "SYNSAT_SOB arm=2")
message(STATUS "sob arm 0/prefix: ok")

execute_process(COMMAND "${CMAKE_COMMAND}" -E env SYNSAT_SOB_ARM=5 "${EXE}" ${_census_args}
                RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 2 OR NOT _out STREQUAL ""
   OR NOT _err STREQUAL "synsat_synth_c: SOB arm must be in [0,3]\n")
  message(FATAL_ERROR "sob arm 5 refusal wrong: rc=${_rc} out=[${_out}] err=[${_err}]")
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" -E env SYNSAT_SOB_ARM=abc "${EXE}" ${_census_args}
                RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 2 OR NOT _out STREQUAL ""
   OR NOT _err STREQUAL "synsat_synth_c: SYNSAT_SOB_ARM must be an integer in [0,3]\n")
  message(FATAL_ERROR "sob arm abc refusal wrong: rc=${_rc} out=[${_out}] err=[${_err}]")
endif()
message(STATUS "sob refusals: ok")

# --- Circuit-guided assumptions (Astra B3, Level B) ---
# Engaged: parity4 k9 exact encoding (1205/29398) with a zero-conflict
# guided trial; the witness identity may differ from sequential (the
# bundle k9 test simulates it independently). Declines keep the
# sequential verdicts/stats: budget-mismatch UNSAT, cap UNKNOWN.
expect_ok("guide parity4 k9" guide_out
  --n 4 --tt 6996 --start 9 --max 9 --no-cegar --cubes 0 --seed 0)
line_with("${guide_out}" "\"k\":9,\"status\":\"SAT\"" guide_budget)
if(NOT guide_budget MATCHES "\"variables\":1205,\"clauses\":29398"
   OR NOT guide_budget MATCHES "\"conflicts\":0[^0-9]")
  message(FATAL_ERROR "guide parity4 k9 pin wrong (engagement/identity)\n${guide_budget}")
endif()
line_with("${guide_out}" "\"final\":\"SAT\",\"steps\":9" guide_final)
string(JSON guide_gate_count LENGTH "${guide_final}" gates)
if(NOT guide_gate_count EQUAL 9)
  message(FATAL_ERROR "guide parity4 k9 gate count ${guide_gate_count}, expected 9\n${guide_final}")
endif()
message(STATUS "guide parity4 k9: ok")

expect_ok("guide complement parity4 k9" guide_c_out
  --n 4 --tt 9669 --start 9 --max 9 --no-cegar --cubes 0 --seed 0)
line_with("${guide_c_out}" "\"k\":9,\"status\":\"SAT\"" guide_c_budget)
if(NOT guide_c_budget MATCHES "\"conflicts\":0[^0-9]")
  message(FATAL_ERROR "guide complement parity4 k9 must engage (zero conflicts)\n${guide_c_budget}")
endif()
line_with("${guide_c_out}" "\"final\":\"SAT\",\"steps\":9" guide_c_final)
message(STATUS "guide complement parity4 k9: ok")

expect_ok("guide decline mismatch xor3 k5" guide_d_out
  --n 3 --tt 96 --start 5 --max 5 --no-cegar --cubes 0 --seed 0)
line_with("${guide_d_out}" "\"k\":5,\"status\":\"UNSAT\"" guide_d_budget)
if(NOT guide_d_budget MATCHES "\"conflicts\":[1-9][0-9]*")
  message(FATAL_ERROR "guide decline xor3 k5 must run the ordinary search\n${guide_d_budget}")
endif()
line_with("${guide_d_out}" "\"final\":\"UNSAT_WITHIN_RANGE\"" guide_d_final)
message(STATUS "guide decline budget mismatch: ok")

execute_process(COMMAND "${EXE}" --n 4 --tt 6996 --start 9 --max 9
                        --no-cegar --cubes 0 --seed 0 --conflict-budget 1
                RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 1 OR NOT _out MATCHES "\"final\":\"UNKNOWN\"")
  message(FATAL_ERROR "guide decline conflict cap must stay UNKNOWN (exit ${_rc})\n${_out}${_err}")
endif()
message(STATUS "guide decline conflict cap: ok")

message(STATUS "cs_synthesis_cli: all cases passed")
