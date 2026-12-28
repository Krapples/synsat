# cs_synthesis_cli.cmake - synsat_synth_c Phase 7 search CLI checks.
#
# Ports the non-proof sections of tests/synthesis_cli.cmake to the C
# executable (strict numerics, --aiger-out rules, trust-tier/symmetry JSON,
# conflict-budget UNKNOWN) and pins this slice's refusals. Not ported
# (Phase 5/12 proof sections of the C++ test): proof-mode trust tiers,
# --proof-prefix/--check-proofs output checking, and the archived-floor
# proof-mode bypass - here those flags must refuse with exit 2 instead.
# The prune-outside-scope symmetry sections of the C++ test are likewise
# refusal checks here (--prune-output-canalization is Phase 8 zoo).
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

# The C++ prune-outside-scope sections become Phase 8 refusal checks here.
expect_fail2("prune canalization refused"
  "synsat_synth_c: --prune-output-canalization is not implemented in this build (encoder zoo is Phase 8)\n"
  --n 2 --tt 8 --start 1 --max 1 --no-cegar --cubes 0 --seed 0 --prune-output-canalization)
expect_fail("forced symmetry with prune refused"
  --n 2 --tt 8 --start 1 --max 1 --no-cegar --cubes 0 --seed 0
  --symvar --prune-output-canalization)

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

# --- monotone smoke ---
expect_ok("monotone and2" mono_out --n 2 --tt 8 --start 1 --max 1 --no-cegar --cubes 0 --seed 0 --monotone)
line_with("${mono_out}" "\"final\":\"SAT\"" mono_final)
execute_process(COMMAND "${EXE}" --n 2 --tt 6 --start 1 --max 3 --no-cegar --cubes 0 --seed 0 --monotone
                RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 2 OR NOT _err MATCHES "monotone")
  message(FATAL_ERROR "monotone XOR2 must refuse (exit ${_rc})\n${_out}${_err}")
endif()
message(STATUS "monotone refusal: ok")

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

# --- refusal table (exact stderr, exit 2, no stdout) ---
expect_fail2("native cardinality refused"
  "synsat_synth_c: --cardinality native is not implemented in this build: cfull has no native at-most-one constraint (refusing rather than silently falling back to pairwise)\n"
  --n 2 --tt 8 --start 1 --max 1 --cardinality native)
expect_fail2("cubes refused"
  "synsat_synth_c: --cubes with a positive worker count is not implemented in this build (parallel search is Phase 11)\n"
  --n 2 --tt 8 --start 1 --max 1 --cubes 4)
expect_fail2("portfolio refused"
  "synsat_synth_c: --portfolio with more than one worker is not implemented in this build (parallel search is Phase 11)\n"
  --n 2 --tt 8 --start 1 --max 1 --portfolio 4 --cubes 0)
expect_fail2("auto refused"
  "synsat_synth_c: --auto is not implemented in this build (Levin auto mode is Phase 11/12)\n"
  --n 2 --tt 8 --start 1 --max 1 --auto)
expect_fail2("multi-output refused"
  "synsat_synth_c: --multi-output is not implemented in this build (multi-output search is Phase 8)\n"
  --multi-output --n 2 --target 6 --max 3)
expect_fail2("proof prefix refused"
  "synsat_synth_c: --proof-prefix is not implemented in this build (proof recording is Phase 5/12)\n"
  --n 2 --tt 8 --start 1 --max 1 --proof-prefix "${work}/p")
expect_fail2("check-proofs refused"
  "synsat_synth_c: --check-proofs is not implemented in this build (proof recording is Phase 5/12)\n"
  --n 2 --tt 8 --start 1 --max 1 --check-proofs)
expect_fail2("math certificate refused"
  "synsat_synth_c: --math-certificate is not implemented in this build (math-certificate wiring is Phase 12)\n"
  --n 2 --tt 8 --start 1 --max 1 --math-certificate "${work}/m.math")
expect_fail2("fence refused"
  "synsat_synth_c: --fence-topology is not implemented in this build (parallel search is Phase 11)\n"
  --n 2 --tt 8 --start 1 --max 1 --fence-topology)
expect_fail2("inprocess refused"
  "synsat_synth_c: --inprocess is not implemented in this build (inprocessing is Phase 9)\n"
  --n 2 --tt 8 --start 1 --max 1 --inprocess)
expect_fail2("clause-order refused"
  "synsat_synth_c: --clause-order is not implemented in this build (encoder zoo is Phase 8)\n"
  --n 2 --tt 8 --start 1 --max 1 --clause-order short-first)
expect_fail2("dynamic sim vars refused"
  "synsat_synth_c: --dynamic-simulation-vars is not implemented in this build (encoder zoo is Phase 8)\n"
  --n 2 --tt 8 --start 1 --max 1 --dynamic-simulation-vars)
expect_fail2("unknown option"
  "synsat_synth_c: unknown option: --frobnicate\n"
  --frobnicate)

message(STATUS "cs_synthesis_cli: all cases passed")
