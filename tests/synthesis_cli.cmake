# CLI regression tests for synsat_synth: strict --table-file parsing and
# strict numeric option parsing. "${SYNTH}" is the synsat_synth executable.

set(work "${CMAKE_CURRENT_BINARY_DIR}/synthesis_cli")
file(MAKE_DIRECTORY "${work}")
set(table "${work}/table.txt")

function(expect_synth_failure label)
  execute_process(COMMAND "${SYNTH}" ${ARGN}
                  RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
  if(status STREQUAL "0")
    message(FATAL_ERROR "${label}: expected failure, got success\n${output}${error}")
  endif()
endfunction()

# Valid table (n=2 conjunction) in bound-only mode succeeds.
file(WRITE "${table}" "0 0\n1 0\n2 0\n3 1\n")
execute_process(COMMAND "${SYNTH}" --n 2 --table-file "${table}" --bound-only
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "lower_bound")
  message(FATAL_ERROR "valid --table-file rejected (status ${status})\n${output}${error}")
endif()

# Trailing garbage token must be rejected, not silently dropped.
file(WRITE "${table}" "0 0\n1 0\n2 0\n3 1\ngarbage\n")
expect_synth_failure("trailing garbage" --n 2 --table-file "${table}" --bound-only)

# Incomplete final pair must be rejected.
file(WRITE "${table}" "0 0\n1\n")
expect_synth_failure("incomplete pair" --n 2 --table-file "${table}" --bound-only)

# Partial row token must be rejected (previously "1x" parsed as row 1).
file(WRITE "${table}" "0 0\n1x 0\n2 0\n3 1\n")
expect_synth_failure("partial row token" --n 2 --table-file "${table}" --bound-only)

# Non-0/1 value must be rejected.
file(WRITE "${table}" "0 0\n1 0\n2 0\n3 7\n")
expect_synth_failure("bad value" --n 2 --table-file "${table}" --bound-only)

# Strict numeric options: wraparound and trailing junk must fail.
file(WRITE "${table}" "0 0\n1 0\n2 0\n3 1\n")
expect_synth_failure("negative seed" --n 2 --table-file "${table}" --bound-only --seed -1)
expect_synth_failure("junk time-limit" --n 2 --table-file "${table}" --bound-only
                     --time-limit 5x)
expect_synth_failure("negative time-limit" --n 2 --table-file "${table}" --bound-only
                     --time-limit -1)
expect_synth_failure("junk reduce-interval" --n 2 --table-file "${table}" --bound-only
                     --reduce-interval 10x)
expect_synth_failure("negative conflict-budget" --n 2 --table-file "${table}" --bound-only
                     --conflict-budget -1)
expect_synth_failure("junk conflict-budget" --n 2 --table-file "${table}" --bound-only
                     --conflict-budget 10x)
execute_process(COMMAND "${SYNTH}" --n 2 --table-file "${table}" --bound-only
                        --conflict-budget 100
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0")
  message(FATAL_ERROR "valid --conflict-budget rejected (status ${status})\n${output}${error}")
endif()

# --aiger-out: a SAT witness is written as ASCII AIGER (.aag) and reported
# in the final JSON line; runs without a witness write no file.
set(aiger_and "${work}/and2.aag")
file(REMOVE "${aiger_and}")
execute_process(COMMAND "${SYNTH}" --n 2 --tt 8 --start 1 --max 1
                        --no-cegar --cubes 0 --seed 0 --aiger-out "${aiger_and}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0")
  message(FATAL_ERROR "SAT --aiger-out run failed (status ${status})\n${output}${error}")
endif()
string(FIND "${output}" "\"final\":\"SAT\"" aiger_at)
if(aiger_at EQUAL -1 OR NOT EXISTS "${aiger_and}")
  message(FATAL_ERROR "--aiger-out SAT run did not report/write the witness\n${output}")
endif()
string(FIND "${output}" "\"aiger_out\"" aiger_at)
if(aiger_at EQUAL -1)
  message(FATAL_ERROR "--aiger-out SAT line lacks the aiger_out field\n${output}")
endif()
file(STRINGS "${aiger_and}" aiger_lines)
list(GET aiger_lines 0 aiger_header)
if(NOT aiger_header STREQUAL "aag 3 2 0 1 1")
  message(FATAL_ERROR "unexpected AND2 AAG header: '${aiger_header}'")
endif()

# Constant witness (tt 0): zero ANDs, output literal 0 (false).
set(aiger_const "${work}/const0.aag")
file(REMOVE "${aiger_const}")
execute_process(COMMAND "${SYNTH}" --n 2 --tt 0 --start 0 --max 0
                        --no-cegar --cubes 0 --seed 0 --aiger-out "${aiger_const}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT EXISTS "${aiger_const}")
  message(FATAL_ERROR "constant --aiger-out run failed (status ${status})\n${output}${error}")
endif()
file(STRINGS "${aiger_const}" aiger_lines)
list(GET aiger_lines 0 aiger_header)
list(GET aiger_lines 3 aiger_first_output)
if(NOT aiger_header STREQUAL "aag 2 2 0 1 0" OR NOT aiger_first_output STREQUAL "0")
  message(FATAL_ERROR "unexpected constant AAG header/output: '${aiger_header}' / '${aiger_first_output}'")
endif()

# No witness, no file: UNSAT at k=0 and bound-only runs succeed without
# creating the requested AAG path.
set(aiger_none "${work}/none.aag")
file(REMOVE "${aiger_none}")
execute_process(COMMAND "${SYNTH}" --n 2 --tt 8 --start 0 --max 0
                        --no-cegar --cubes 0 --seed 0 --aiger-out "${aiger_none}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0")
  message(FATAL_ERROR "UNSAT --aiger-out run failed (status ${status})\n${output}${error}")
endif()
string(FIND "${output}" "\"final\":\"UNSAT_WITHIN_RANGE\"" aiger_at)
if(aiger_at EQUAL -1 OR EXISTS "${aiger_none}")
  message(FATAL_ERROR "UNSAT run must report UNSAT_WITHIN_RANGE and write no AAG\n${output}")
endif()
execute_process(COMMAND "${SYNTH}" --n 2 --tt 8 --bound-only --aiger-out "${aiger_none}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "0" OR NOT output MATCHES "lower_bound" OR EXISTS "${aiger_none}")
  message(FATAL_ERROR "bound-only --aiger-out must succeed and write no AAG (status ${status})\n${output}${error}")
endif()

# A missing value and an unwritable SAT output path must fail.
expect_synth_failure("missing aiger-out value" --n 2 --tt 8 --bound-only --aiger-out)
expect_synth_failure("unwritable aiger-out path" --n 2 --tt 8 --start 1 --max 1
                     --no-cegar --cubes 0 --seed 0
                     --aiger-out "${work}/no_such_dir/out.aag")

# --- R9 (F8+F9): trust_tier + applied symmetry scope on every synth line ---
# Helper: run synsat_synth, require exit 0, capture stdout.
function(expect_synth_ok label out_var)
  execute_process(COMMAND "${SYNTH}" ${ARGN}
                  RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
  if(NOT status STREQUAL "0")
    message(FATAL_ERROR "${label}: expected success, got ${status}\n${output}${error}")
  endif()
  set(${out_var} "${output}" PARENT_SCOPE)
endfunction()

# Helper: extract the JSON line containing needle (fails if absent).
function(synth_line_with output needle out_var)
  string(REPLACE "\n" ";" synth_lines "${output}")
  set(synth_found "")
  foreach(synth_line IN LISTS synth_lines)
    if(synth_found STREQUAL "")
      string(FIND "${synth_line}" "${needle}" synth_at)
      if(NOT synth_at EQUAL -1)
        set(synth_found "${synth_line}")
      endif()
    endif()
  endforeach()
  if(synth_found STREQUAL "")
    message(FATAL_ERROR "line containing '${needle}' not found in:\n${output}")
  endif()
  set(${out_var} "${synth_found}" PARENT_SCOPE)
endfunction()

# Bound-only: plain structural bound is search-conditional with symmetry
# reported not applied; --trust-archived-bounds makes it bound-conditional.
file(WRITE "${table}" "0 0\n1 0\n2 0\n3 1\n")
expect_synth_ok("bound-only plain tier" bound_out
                --n 2 --table-file "${table}" --bound-only)
if(NOT bound_out MATCHES "\"trust_tier\":\"search-conditional\""
   OR NOT bound_out MATCHES "\"symmetry_scope\":\"off\""
   OR NOT bound_out MATCHES "\"symmetric_input_order_applied\":false")
  message(FATAL_ERROR "bound-only plain trust/symmetry fields wrong\n${bound_out}")
endif()
expect_synth_ok("bound-only archived tier" bound_out
                --n 2 --table-file "${table}" --bound-only --trust-archived-bounds)
if(NOT bound_out MATCHES "\"trust_tier\":\"bound-conditional\"")
  message(FATAL_ERROR "bound-only --trust-archived-bounds not bound-conditional\n${bound_out}")
endif()
# Bound-only with a checked math certificate is proof-backed.
expect_synth_ok("bound-only math certificate tier" bound_out
                --n 2 --table-file "${table}" --bound-only
                --math-certificate "${work}/and2.mathcert")
if(NOT bound_out MATCHES "\"trust_tier\":\"proof-backed\""
   OR NOT EXISTS "${work}/and2.mathcert")
  message(FATAL_ERROR "bound-only math certificate not proof-backed\n${bound_out}")
endif()

# Plain minimum search (AND2, optimum 1): final line search-conditional
# with the default (proved) symmetry orders applied; the SAT budget line
# itself is proof-backed (simulation-checked witness).
expect_synth_ok("plain minimum tier" plain_out
                --n 2 --tt 8 --start 1 --max 1 --no-cegar --cubes 0 --seed 0)
synth_line_with("${plain_out}" "\"final\":\"SAT\"" plain_final)
if(NOT plain_final MATCHES "\"trust_tier\":\"search-conditional\""
   OR NOT plain_final MATCHES "\"symmetry_scope\":\"proved-compatible\""
   OR NOT plain_final MATCHES "\"symmetry_options_proved_compatible\":true"
   OR NOT plain_final MATCHES "\"symmetric_input_order_applied\":true"
   OR NOT plain_final MATCHES "\"signed_symmetry_order_applied\":true")
  message(FATAL_ERROR "plain minimum final trust/symmetry fields wrong\n${plain_final}")
endif()
synth_line_with("${plain_out}" "\"k\":1,\"status\":\"SAT\"" plain_budget)
if(NOT plain_budget MATCHES "\"trust_tier\":\"proof-backed\""
   OR NOT plain_budget MATCHES "\"symmetric_input_order_applied\":true")
  message(FATAL_ERROR "SAT budget line trust/symmetry fields wrong\n${plain_budget}")
endif()

# Symmetry orders off: applied flags false, scope off.
expect_synth_ok("symmetry off" off_out
                --n 2 --tt 8 --start 1 --max 1 --no-cegar --cubes 0 --seed 0
                --no-symvar --no-symgroup)
synth_line_with("${off_out}" "\"final\":\"SAT\"" off_final)
if(NOT off_final MATCHES "\"symmetry_scope\":\"off\""
   OR NOT off_final MATCHES "\"symmetric_input_order_applied\":false"
   OR NOT off_final MATCHES "\"signed_symmetry_order_applied\":false")
  message(FATAL_ERROR "disabled symmetry not reported off\n${off_final}")
endif()

# An opt-in pruning rule outside the symvar proof turns the auto orders
# off (proved_compatible false); forcing --symvar there reports unproved.
expect_synth_ok("pruning outside scope" prune_out
                --n 2 --tt 8 --start 1 --max 1 --no-cegar --cubes 0 --seed 0
                --prune-output-canalization)
synth_line_with("${prune_out}" "\"final\":\"SAT\"" prune_final)
if(NOT prune_final MATCHES "\"symmetry_options_proved_compatible\":false"
   OR NOT prune_final MATCHES "\"symmetric_input_order_applied\":false"
   OR NOT prune_final MATCHES "\"symmetry_scope\":\"off\"")
  message(FATAL_ERROR "auto symmetry under outside-scope pruning not off\n${prune_final}")
endif()
expect_synth_ok("forced symmetry outside scope" forced_out
                --n 2 --tt 8 --start 1 --max 1 --no-cegar --cubes 0 --seed 0
                --symvar --prune-output-canalization)
synth_line_with("${forced_out}" "\"final\":\"SAT\"" forced_final)
if(NOT forced_final MATCHES "\"symmetry_scope\":\"unproved\""
   OR NOT forced_final MATCHES "\"symmetric_input_order_applied\":true")
  message(FATAL_ERROR "forced outside-scope symmetry not unproved\n${forced_final}")
endif()

# Archived floor without proofs: final line bound-conditional.
expect_synth_ok("archived minimum tier" arch_out
                --n 2 --tt 8 --start 1 --max 1 --no-cegar --cubes 0 --seed 0
                --trust-archived-bounds)
synth_line_with("${arch_out}" "\"final\":\"SAT\"" arch_final)
if(NOT arch_final MATCHES "\"trust_tier\":\"bound-conditional\"")
  message(FATAL_ERROR "archived-floor minimum not bound-conditional\n${arch_final}")
endif()

# Proof mode (XOR2: UNSAT at k=1,2, SAT at k=3): budget refutations and
# the final verdict are proof-backed, proofs checked in-CLI.
expect_synth_ok("proof-mode tier" proof_out
                --n 2 --tt 6 --start 1 --max 4 --no-cegar --cubes 0 --seed 0
                --proof-prefix "${work}/xor2proof" --check-proofs)
synth_line_with("${proof_out}" "\"k\":1,\"status\":\"UNSAT\"" proof_budget)
if(NOT proof_budget MATCHES "\"trust_tier\":\"proof-backed\""
   OR NOT proof_budget MATCHES "\"proof_checked\":true"
   OR NOT EXISTS "${work}/xor2proof.k1.drup"
   OR NOT EXISTS "${work}/xor2proof.k1.cnf")
  message(FATAL_ERROR "proof-mode UNSAT budget not proof-backed/checked\n${proof_budget}")
endif()
synth_line_with("${proof_out}" "\"final\":\"SAT\"" proof_final)
if(NOT proof_final MATCHES "\"trust_tier\":\"proof-backed\"")
  message(FATAL_ERROR "proof-mode final not proof-backed\n${proof_final}")
endif()

# Proof mode bypasses the archived floor (only the certified floor skips
# budgets), so archived bounds must not downgrade the tier there.
expect_synth_ok("proof mode bypasses archived floor" proof_arch_out
                --n 2 --tt 6 --start 1 --max 4 --no-cegar --cubes 0 --seed 0
                --proof-prefix "${work}/xor2proof_arch" --trust-archived-bounds)
synth_line_with("${proof_arch_out}" "\"final\":\"SAT\"" proof_arch_final)
if(NOT proof_arch_final MATCHES "\"trust_tier\":\"proof-backed\"")
  message(FATAL_ERROR "proof-mode archived run not proof-backed\n${proof_arch_final}")
endif()

# Undecided (conflict budget exhausted on parity3): tier unknown.
execute_process(COMMAND "${SYNTH}" --n 3 --tt 96 --start 4 --max 6
                        --no-cegar --cubes 0 --seed 0 --conflict-budget 1
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "1" OR NOT output MATCHES "\"final\":\"UNKNOWN\""
   OR NOT output MATCHES "\"trust_tier\":\"unknown\"")
  message(FATAL_ERROR "conflict-budget UNKNOWN tier wrong (status ${status})\n${output}${error}")
endif()
