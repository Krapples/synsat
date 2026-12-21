# Synthesis replay bundle (PARITY4): optimum 9, starting bound 8.
#
# Runs synsat_synth end-to-end from a clean working directory:
#   1. --bound-only (no --trust-archived-bounds) must report lower bound 8;
#      the same 8 as a math certificate must pass the standalone
#      math_certificate checker against the 0x6996 / 0xffff target.
#   2. Fixed-budget search at k=9 (optimum) must produce a witness whose
#      gates evaluate to the PARITY4 truth table on every row. The same run
#      also writes the witness as ASCII AIGER (--aiger-out); the .aag text is
#      parsed and evaluated here, independently of the writer, on all rows.
#   3. Fixed-budget search at k=8 (optimum-1) must be UNSAT with an LRUP
#      proof that passes --check-proofs in the CLI and the standalone
#      lrup_check binary over the written CNF.
# Negative controls: a one-bit tamper of a witness gate must make the
# evaluator mismatch, and flipping the first byte of the LRUP proof must
# make lrup_check reject it.
#
# Encoding identity is pinned (single worker, --no-cegar --cubes 0 --seed 0):
# k=9 variables/clauses 1205/29398; k=8 variables/clauses 995/21559 and CNF
# SHA-256 below. An encoding change must fail here loudly, by design.
# See examples/synthesis_bundle/README.md for provenance and manual replay.
#
# Split registration (rec4): the ctest entry points pass -DSUBTEST=bound|k9|k8
# to run a single numbered section group (1+1b, 2+2b, or 3) under its own
# TIMEOUT, so an ASan Debug timeout is attributable to one workload. With
# SUBTEST unset every section runs in order, exactly as the former single
# test_synthesis_bundle did. Section bodies are unchanged either way; only
# the guarding if()/endif() pairs and the per-subtest work directory differ.
#
# Variables: SYNTH, LRUP_CHECK, MATH_CHECK, INSTANCE (PARITY4 table file),
# optional SUBTEST (bound|k9|k8).

foreach(required SYNTH LRUP_CHECK MATH_CHECK)
  if(NOT DEFINED ${required} OR "${${required}}" STREQUAL "")
    message(FATAL_ERROR "synthesis_bundle: -D${required}=<executable> is required")
  endif()
endforeach()
if(NOT DEFINED INSTANCE OR "${INSTANCE}" STREQUAL "")
  get_filename_component(INSTANCE
    "${CMAKE_CURRENT_LIST_DIR}/../examples/synthesis_bundle/parity4.table" ABSOLUTE)
endif()
if(NOT EXISTS "${INSTANCE}")
  message(FATAL_ERROR "synthesis_bundle: instance table not found: ${INSTANCE}")
endif()

# Optional single-section selection (see header). Empty = run all sections.
set(bundle_section "")
if(DEFINED SUBTEST AND NOT "${SUBTEST}" STREQUAL "")
  set(bundle_section "${SUBTEST}")
  if(NOT bundle_section MATCHES "^(bound|k9|k8)$")
    message(FATAL_ERROR "synthesis_bundle: unknown SUBTEST '${SUBTEST}' (expected bound, k9, or k8)")
  endif()
endif()

# Per-subtest work directory so parallel ctest runs of the split entries
# cannot clobber each other's artifacts; the all-sections form keeps the
# original path for manual replay.
if(bundle_section STREQUAL "")
  set(work "${CMAKE_CURRENT_BINARY_DIR}/synthesis_bundle")
else()
  set(work "${CMAKE_CURRENT_BINARY_DIR}/synthesis_bundle_${bundle_section}")
endif()
file(REMOVE_RECURSE "${work}")
file(MAKE_DIRECTORY "${work}")

# Pinned bundle constants (see examples/synthesis_bundle/README.md).
set(bundle_n_in 4)
set(bundle_start_bound 8)
set(bundle_optimum 9)
set(bundle_expected "0;1;1;0;1;0;0;1;1;0;0;1;0;1;1;0")
set(bundle_k9_variables 1205)
set(bundle_k9_clauses 29398)
set(bundle_k8_variables 995)
set(bundle_k8_clauses 21559)
# LF-normalized hash: write_cnf opens files in binary mode, so the CNF
# bytes are platform-identical (the earlier pin was the Windows CRLF hash).
set(bundle_k8_cnf_sha256 "3d1aa3273f478a783422b516a474978d7716bf95545a54d1a1b62769593119cc")
# Single-worker structural encoding shared by both fixed-budget searches.
set(bundle_encoding_args --no-cegar --cubes 0 --seed 0)

function(bundle_run_ok label out_var)
  execute_process(COMMAND ${ARGN}
                  RESULT_VARIABLE bundle_rc
                  OUTPUT_VARIABLE bundle_out
                  ERROR_VARIABLE bundle_err)
  if(NOT bundle_rc EQUAL 0)
    message(FATAL_ERROR "${label}: exit ${bundle_rc}\n${bundle_out}${bundle_err}")
  endif()
  set(${out_var} "${bundle_out}" PARENT_SCOPE)
endfunction()

function(bundle_find_line output needle out_var)
  string(REPLACE "\n" ";" bundle_lines "${output}")
  set(bundle_found "")
  foreach(bundle_line IN LISTS bundle_lines)
    if(bundle_found STREQUAL "")
      string(FIND "${bundle_line}" "${needle}" bundle_at)
      if(NOT bundle_at EQUAL -1)
        set(bundle_found "${bundle_line}")
      endif()
    endif()
  endforeach()
  if(bundle_found STREQUAL "")
    message(FATAL_ERROR "synthesis_bundle: line containing ${needle} not found in:\n${output}")
  endif()
  set(${out_var} "${bundle_found}" PARENT_SCOPE)
endfunction()

function(bundle_json_get out_var json)
  string(JSON bundle_value GET "${json}" ${ARGN})
  set(${out_var} "${bundle_value}" PARENT_SCOPE)
endfunction()

function(bundle_require_eq label actual expected)
  if(NOT "${actual}" STREQUAL "${expected}")
    message(FATAL_ERROR "synthesis_bundle: ${label}: expected '${expected}', got '${actual}'")
  endif()
endfunction()

# Evaluate a witness ([tt, fanin0, fanin1] lists, output node + inversion)
# against the full PARITY4 truth table. Sets out_var to TRUE/FALSE.
function(bundle_witness_matches gate_tt gate_f0 gate_f1 out_node out_inv out_var)
  list(LENGTH gate_tt bundle_gates)
  set(bundle_matches TRUE)
  foreach(bundle_row RANGE 0 15)
    set(bundle_values "")
    foreach(bundle_i RANGE 0 3)
      math(EXPR bundle_bit "((${bundle_row}) >> ${bundle_i}) & 1")
      list(APPEND bundle_values ${bundle_bit})
    endforeach()
    if(bundle_gates GREATER 0)
      math(EXPR bundle_last "${bundle_gates} - 1")
      foreach(bundle_gi RANGE 0 ${bundle_last})
        list(GET gate_tt ${bundle_gi} bundle_tt)
        list(GET gate_f0 ${bundle_gi} bundle_f0)
        list(GET gate_f1 ${bundle_gi} bundle_f1)
        list(GET bundle_values ${bundle_f0} bundle_a)
        list(GET bundle_values ${bundle_f1} bundle_b)
        math(EXPR bundle_asn "(${bundle_a}) | (${bundle_b} << 1)")
        math(EXPR bundle_v "((${bundle_tt}) >> ${bundle_asn}) & 1")
        list(APPEND bundle_values ${bundle_v})
      endforeach()
    endif()
    list(GET bundle_values ${out_node} bundle_out)
    if(out_inv EQUAL 1)
      math(EXPR bundle_out "1 - ${bundle_out}")
    endif()
    list(GET bundle_expected ${bundle_row} bundle_want)
    if(NOT bundle_out EQUAL bundle_want)
      set(bundle_matches FALSE)
    endif()
  endforeach()
  set(${out_var} "${bundle_matches}" PARENT_SCOPE)
endfunction()

# --- Independent .aag evaluation (written for this test; no writer code) ---
# AAG literals: 0 is false, 1 is true, even 2*v is variable v, odd 2*v+1 is
# its negation. Values lists are indexed by variable (index 0 = false).
function(bundle_aag_lit_value values_list literal out_var)
  math(EXPR bundle_var "(${literal}) / 2")
  math(EXPR bundle_odd "(${literal}) % 2")
  list(GET values_list ${bundle_var} bundle_v)
  if(bundle_odd)
    math(EXPR bundle_v "1 - ${bundle_v}")
  endif()
  set(${out_var} "${bundle_v}" PARENT_SCOPE)
endfunction()

function(bundle_aag_set_value values_list var bit out_var)
  set(bundle_new "")
  list(LENGTH values_list bundle_len)
  math(EXPR bundle_last "${bundle_len} - 1")
  foreach(bundle_i RANGE 0 ${bundle_last})
    if(bundle_i EQUAL var)
      list(APPEND bundle_new ${bit})
    else()
      list(GET values_list ${bundle_i} bundle_old)
      list(APPEND bundle_new ${bundle_old})
    endif()
  endforeach()
  set(${out_var} "${bundle_new}" PARENT_SCOPE)
endfunction()

# Evaluate parsed AAG parts (input literals, output literal, AND lhs/rhs
# literal lists, maximum variable) against the full PARITY4 truth table.
function(bundle_aag_matches input_lits output_lit and_lhs and_rhs0 and_rhs1 max_var out_var)
  list(LENGTH input_lits bundle_n_in)
  list(LENGTH and_lhs bundle_and_count)
  set(bundle_matches TRUE)
  foreach(bundle_row RANGE 0 15)
    set(bundle_values "0")
    if(max_var GREATER 0)
      foreach(bundle_v RANGE 1 ${max_var})
        list(APPEND bundle_values 0)
      endforeach()
    endif()
    math(EXPR bundle_last_in "${bundle_n_in} - 1")
    foreach(bundle_i RANGE 0 ${bundle_last_in})
      list(GET input_lits ${bundle_i} bundle_lit)
      math(EXPR bundle_var "(${bundle_lit}) / 2")
      math(EXPR bundle_bit "((${bundle_row}) >> ${bundle_i}) & 1")
      bundle_aag_set_value("${bundle_values}" ${bundle_var} ${bundle_bit} bundle_values)
    endforeach()
    if(bundle_and_count GREATER 0)
      math(EXPR bundle_last_and "${bundle_and_count} - 1")
      foreach(bundle_gi RANGE 0 ${bundle_last_and})
        list(GET and_lhs ${bundle_gi} bundle_lhs)
        list(GET and_rhs0 ${bundle_gi} bundle_r0)
        list(GET and_rhs1 ${bundle_gi} bundle_r1)
        bundle_aag_lit_value("${bundle_values}" ${bundle_r0} bundle_a)
        bundle_aag_lit_value("${bundle_values}" ${bundle_r1} bundle_b)
        math(EXPR bundle_v "(${bundle_a}) & (${bundle_b})")
        math(EXPR bundle_var "(${bundle_lhs}) / 2")
        bundle_aag_set_value("${bundle_values}" ${bundle_var} ${bundle_v} bundle_values)
      endforeach()
    endif()
    bundle_aag_lit_value("${bundle_values}" ${output_lit} bundle_out)
    list(GET bundle_expected ${bundle_row} bundle_want)
    if(NOT bundle_out EQUAL bundle_want)
      set(bundle_matches FALSE)
    endif()
  endforeach()
  set(${out_var} "${bundle_matches}" PARENT_SCOPE)
endfunction()

if(bundle_section STREQUAL "" OR bundle_section STREQUAL "bound")
# --- 1. Starting bound 8, without trusting archived bounds -----------------
bundle_run_ok("bound-only" bound_out
  "${SYNTH}" --n ${bundle_n_in} --table-file "${INSTANCE}" --bound-only)
bundle_find_line("${bound_out}" "\"lower_bound\"" bound_line)
bundle_json_get(bound_value "${bound_line}" lower_bound)
bundle_require_eq("bound-only lower_bound" "${bound_value}" "${bundle_start_bound}")
bundle_json_get(archived_value "${bound_line}" archived_bounds_enabled)
if(archived_value)
  message(FATAL_ERROR "synthesis_bundle: archived bounds must stay disabled (no --trust-archived-bounds)")
endif()

# --- 1b. The same bound as a standalone-checked math certificate -----------
set(mathcert_path "${work}/parity4.mathcert")
bundle_run_ok("math-certificate bound" mathcert_synth_out
  "${SYNTH}" --n ${bundle_n_in} --table-file "${INSTANCE}" --bound-only
  --math-certificate "${mathcert_path}")
bundle_run_ok("math_certificate checker" mathcert_check_out
  "${MATH_CHECK}" "${mathcert_path}")
bundle_find_line("${mathcert_check_out}" "\"verified\"" mathcert_line)
bundle_json_get(mathcert_lower "${mathcert_line}" lower_bound)
bundle_require_eq("math certificate lower_bound" "${mathcert_lower}" "${bundle_start_bound}")
bundle_json_get(mathcert_truth "${mathcert_line}" truth)
bundle_require_eq("math certificate truth" "${mathcert_truth}" "6996")
bundle_json_get(mathcert_care "${mathcert_line}" care)
bundle_require_eq("math certificate care" "${mathcert_care}" "ffff")
endif()

if(bundle_section STREQUAL "" OR bundle_section STREQUAL "k9")
# --- 2. Optimum k=9: SAT witness, independently evaluated ------------------
set(aiger_path "${work}/parity4.aag")
bundle_run_ok("optimum search k=9" sat_out
  "${SYNTH}" --n ${bundle_n_in} --table-file "${INSTANCE}"
  --start ${bundle_optimum} --max ${bundle_optimum} ${bundle_encoding_args}
  --aiger-out "${aiger_path}")
bundle_find_line("${sat_out}" "\"final\":\"SAT\"" sat_final)
bundle_json_get(sat_steps "${sat_final}" steps)
bundle_require_eq("k=9 steps" "${sat_steps}" "${bundle_optimum}")
bundle_find_line("${sat_out}" "\"k\":${bundle_optimum}," sat_budget)
bundle_json_get(sat_vars "${sat_budget}" variables)
bundle_require_eq("k=9 encoding variables" "${sat_vars}" "${bundle_k9_variables}")
bundle_json_get(sat_clauses "${sat_budget}" clauses)
bundle_require_eq("k=9 encoding clauses" "${sat_clauses}" "${bundle_k9_clauses}")

string(JSON gate_count LENGTH "${sat_final}" gates)
set(gate_tt "")
set(gate_f0 "")
set(gate_f1 "")
if(gate_count GREATER 0)
  math(EXPR gate_last "${gate_count} - 1")
  foreach(gi RANGE 0 ${gate_last})
    string(JSON gate_tt_i GET "${sat_final}" gates ${gi} 0)
    string(JSON gate_f0_i GET "${sat_final}" gates ${gi} 1)
    string(JSON gate_f1_i GET "${sat_final}" gates ${gi} 2)
    list(APPEND gate_tt ${gate_tt_i})
    list(APPEND gate_f0 ${gate_f0_i})
    list(APPEND gate_f1 ${gate_f1_i})
  endforeach()
endif()
bundle_json_get(out_node "${sat_final}" out 0)
bundle_json_get(out_inv "${sat_final}" out 1)
bundle_witness_matches("${gate_tt}" "${gate_f0}" "${gate_f1}" "${out_node}" "${out_inv}" witness_ok)
if(NOT witness_ok)
  message(FATAL_ERROR "synthesis_bundle: k=9 witness does not evaluate to PARITY4 on all 16 rows")
endif()

# Negative control: flip one truth-table bit of one witness gate. A flip on
# a gate outside the output cone (or masked downstream) legitimately leaves
# the function unchanged, so take the first flip that changes it and require
# the evaluator to reject that tampered witness.
set(tamper_rejected FALSE)
if(gate_count GREATER 0)
  math(EXPR gate_last "${gate_count} - 1")
  foreach(gi RANGE 0 ${gate_last})
    if(NOT tamper_rejected)
      list(GET gate_tt ${gi} orig_tt)
      foreach(flip 1 2 4 8)
        if(NOT tamper_rejected)
          math(EXPR flip_bit "((${orig_tt}) / ${flip}) % 2")
          if(flip_bit EQUAL 0)
            math(EXPR tampered_tt "${orig_tt} + ${flip}")
          else()
            math(EXPR tampered_tt "${orig_tt} - ${flip}")
          endif()
          set(tampered_gate_tt "")
          foreach(bundle_ti RANGE 0 ${gate_last})
            list(GET gate_tt ${bundle_ti} bundle_orig)
            if(bundle_ti EQUAL gi)
              list(APPEND tampered_gate_tt ${tampered_tt})
            else()
              list(APPEND tampered_gate_tt ${bundle_orig})
            endif()
          endforeach()
          bundle_witness_matches("${tampered_gate_tt}" "${gate_f0}" "${gate_f1}"
                                 "${out_node}" "${out_inv}" tampered_ok)
          if(NOT tampered_ok)
            set(tamper_rejected TRUE)
            set(tamper_gate ${gi})
          endif()
        endif()
      endforeach()
    endif()
  endforeach()
endif()
if(NOT tamper_rejected)
  message(FATAL_ERROR "synthesis_bundle: no single-bit witness-gate tamper was rejected")
endif()
message(STATUS "synthesis_bundle: witness tamper (gate ${tamper_gate}) rejected")

# --- 2b. The same k=9 witness as ASCII AIGER, independently evaluated -------
# Parsed here from the .aag text only (header, input/output literals, AND
# lines); symbol/comment tail lines are ignored. The expected function is
# the same PARITY4 table used for the JSON witness above.
if(NOT EXISTS "${aiger_path}")
  message(FATAL_ERROR "synthesis_bundle: --aiger-out did not write ${aiger_path}")
endif()
string(FIND "${sat_final}" "\"aiger_out\"" aiger_json_at)
if(aiger_json_at EQUAL -1)
  message(FATAL_ERROR "synthesis_bundle: k=9 final line does not report aiger_out")
endif()
file(STRINGS "${aiger_path}" aiger_lines)
list(GET aiger_lines 0 aiger_header)
string(REPLACE " " ";" aiger_header_parts "${aiger_header}")
list(GET aiger_header_parts 0 aiger_tag)
bundle_require_eq("aag header tag" "${aiger_tag}" "aag")
list(GET aiger_header_parts 1 aiger_m)
list(GET aiger_header_parts 2 aiger_i)
list(GET aiger_header_parts 3 aiger_l)
list(GET aiger_header_parts 4 aiger_o)
list(GET aiger_header_parts 5 aiger_a)
bundle_require_eq("aag header I" "${aiger_i}" "${bundle_n_in}")
bundle_require_eq("aag header L" "${aiger_l}" "0")
bundle_require_eq("aag header O" "${aiger_o}" "1")
math(EXPR aiger_expected_m "${aiger_i} + ${aiger_a}")
bundle_require_eq("aag header M == I + A" "${aiger_m}" "${aiger_expected_m}")
set(aiger_inputs "")
foreach(aiger_idx RANGE 0 3)
  math(EXPR aiger_line_idx "${aiger_idx} + 1")
  list(GET aiger_lines ${aiger_line_idx} aiger_line)
  list(APPEND aiger_inputs "${aiger_line}")
endforeach()
math(EXPR aiger_out_idx "${aiger_i} + 1")
list(GET aiger_lines ${aiger_out_idx} aiger_output_lit)
set(aiger_lhs "")
set(aiger_rhs0 "")
set(aiger_rhs1 "")
if(aiger_a GREATER 0)
  math(EXPR aiger_last_and "${aiger_a} - 1")
  foreach(aiger_gi RANGE 0 ${aiger_last_and})
    math(EXPR aiger_line_idx "${aiger_i} + 2 + ${aiger_gi}")
    list(GET aiger_lines ${aiger_line_idx} aiger_line)
    string(REPLACE " " ";" aiger_parts "${aiger_line}")
    list(GET aiger_parts 0 aiger_lhs_i)
    list(GET aiger_parts 1 aiger_rhs0_i)
    list(GET aiger_parts 2 aiger_rhs1_i)
    list(APPEND aiger_lhs "${aiger_lhs_i}")
    list(APPEND aiger_rhs0 "${aiger_rhs0_i}")
    list(APPEND aiger_rhs1 "${aiger_rhs1_i}")
  endforeach()
endif()
bundle_aag_matches("${aiger_inputs}" "${aiger_output_lit}" "${aiger_lhs}"
                   "${aiger_rhs0}" "${aiger_rhs1}" "${aiger_m}" aiger_ok)
if(NOT aiger_ok)
  message(FATAL_ERROR "synthesis_bundle: AAG witness does not evaluate to PARITY4 on all 16 rows")
endif()
message(STATUS "synthesis_bundle: AAG witness matches PARITY4 on all 16 rows (M=${aiger_m} I=${aiger_i} A=${aiger_a})")
# Negative control: flip the low bit of one AND right-hand literal (the
# first flip, in file order, that changes the computed function) and
# require the independent evaluator to reject the tampered circuit.
set(aiger_tamper_rejected FALSE)
if(aiger_a GREATER 0)
  math(EXPR aiger_last_and "${aiger_a} - 1")
  foreach(aiger_gi RANGE 0 ${aiger_last_and})
    if(NOT aiger_tamper_rejected)
      list(GET aiger_rhs0 ${aiger_gi} aiger_orig_rhs0)
      math(EXPR aiger_rhs0_odd "(${aiger_orig_rhs0}) % 2")
      if(aiger_rhs0_odd)
        math(EXPR aiger_tampered_rhs0 "${aiger_orig_rhs0} - 1")
      else()
        math(EXPR aiger_tampered_rhs0 "${aiger_orig_rhs0} + 1")
      endif()
      set(aiger_tampered_rhs0s "")
      foreach(aiger_ti RANGE 0 ${aiger_last_and})
        list(GET aiger_rhs0 ${aiger_ti} aiger_orig_i)
        if(aiger_ti EQUAL aiger_gi)
          list(APPEND aiger_tampered_rhs0s ${aiger_tampered_rhs0})
        else()
          list(APPEND aiger_tampered_rhs0s ${aiger_orig_i})
        endif()
      endforeach()
      bundle_aag_matches("${aiger_inputs}" "${aiger_output_lit}" "${aiger_lhs}"
                         "${aiger_tampered_rhs0s}" "${aiger_rhs1}" "${aiger_m}"
                         aiger_tampered_ok)
      if(NOT aiger_tampered_ok)
        set(aiger_tamper_rejected TRUE)
        set(aiger_tamper_gate ${aiger_gi})
      endif()
    endif()
  endforeach()
endif()
if(NOT aiger_tamper_rejected)
  message(FATAL_ERROR "synthesis_bundle: no single-literal AAG tamper was rejected")
endif()
message(STATUS "synthesis_bundle: AAG tamper (AND ${aiger_tamper_gate}) rejected")
endif()

if(bundle_section STREQUAL "" OR bundle_section STREQUAL "k8")
# --- 3. Optimum-1 k=8: UNSAT with LRUP proof, checked twice ----------------
set(unsat_prefix "${work}/unsat8")
set(unsat_cnf "${unsat_prefix}.k${bundle_start_bound}.cnf")
set(unsat_lrat "${unsat_prefix}.k${bundle_start_bound}.lrat")
bundle_run_ok("optimum-1 search k=8" unsat_out
  "${SYNTH}" --n ${bundle_n_in} --table-file "${INSTANCE}"
  --start ${bundle_start_bound} --max ${bundle_start_bound} ${bundle_encoding_args}
  --lrup-prefix "${unsat_prefix}" --check-proofs)
bundle_find_line("${unsat_out}" "\"final\":\"UNSAT_WITHIN_RANGE\"" unsat_final)
bundle_find_line("${unsat_out}" "\"k\":${bundle_start_bound}," unsat_budget)
bundle_json_get(unsat_status "${unsat_budget}" status)
bundle_require_eq("k=8 status" "${unsat_status}" "UNSAT")
bundle_json_get(unsat_vars "${unsat_budget}" variables)
bundle_require_eq("k=8 encoding variables" "${unsat_vars}" "${bundle_k8_variables}")
bundle_json_get(unsat_clauses "${unsat_budget}" clauses)
bundle_require_eq("k=8 encoding clauses" "${unsat_clauses}" "${bundle_k8_clauses}")
bundle_json_get(unsat_checked "${unsat_budget}" proof_checked)
if(NOT unsat_checked)
  message(FATAL_ERROR "synthesis_bundle: k=8 run did not report proof_checked:true")
endif()
if(NOT EXISTS "${unsat_cnf}" OR NOT EXISTS "${unsat_lrat}")
  message(FATAL_ERROR "synthesis_bundle: missing k=8 proof artifacts (${unsat_cnf}, ${unsat_lrat})")
endif()
# Encoding-identity hash pin is enforced for Release builds only: Debug and
# sanitizer builds legitimately generate a different (still checked) CNF
# encoding on this toolchain (tsan/asan WSL investigations, Wave 81), so a
# hard pin there would false-fail correct builds. The variables/clauses
# counts and both proof checks above/below still apply in every build type.
if(NOT CMAKE_BUILD_TYPE OR CMAKE_BUILD_TYPE STREQUAL "Release")
  file(SHA256 "${unsat_cnf}" cnf_sha256)
  bundle_require_eq("k=8 CNF SHA-256 (encoding identity)" "${cnf_sha256}" "${bundle_k8_cnf_sha256}")
else()
  message(STATUS "synthesis_bundle: CNF hash pin skipped for ${CMAKE_BUILD_TYPE} build")
endif()

bundle_run_ok("lrup_check k=8 proof" lrup_check_out
  "${LRUP_CHECK}" "${unsat_cnf}" "${unsat_lrat}")
bundle_find_line("${lrup_check_out}" "\"ok\"" lrup_line)
bundle_json_get(lrup_ok "${lrup_line}" ok)
if(NOT lrup_ok)
  message(FATAL_ERROR "synthesis_bundle: lrup_check did not accept the k=8 proof")
endif()
bundle_json_get(lrup_refuted "${lrup_line}" refuted)
if(NOT lrup_refuted)
  message(FATAL_ERROR "synthesis_bundle: lrup_check did not refute from the k=8 proof")
endif()
bundle_json_get(lrup_clauses "${lrup_line}" clauses)
bundle_require_eq("lrup_check clauses" "${lrup_clauses}" "${bundle_k8_clauses}")

# Negative control: flip the first byte of the proof (first digit of the
# first lemma ID: 2 -> 9 on the pinned encoding). The checker must reject.
file(READ "${unsat_lrat}" proof_first LIMIT 1)
if(proof_first STREQUAL "9")
  set(corrupt_first "8")
else()
  set(corrupt_first "9")
endif()
file(READ "${unsat_lrat}" proof_rest OFFSET 1)
set(corrupt_lrat "${work}/unsat8-corrupt.k${bundle_start_bound}.lrat")
file(WRITE "${corrupt_lrat}" "${corrupt_first}${proof_rest}")
execute_process(COMMAND "${LRUP_CHECK}" "${unsat_cnf}" "${corrupt_lrat}"
                RESULT_VARIABLE corrupt_rc
                OUTPUT_VARIABLE corrupt_out
                ERROR_VARIABLE corrupt_err)
if(corrupt_rc EQUAL 0)
  message(FATAL_ERROR "synthesis_bundle: lrup_check accepted a proof with a corrupted first byte\n${corrupt_out}${corrupt_err}")
endif()
string(FIND "${corrupt_out}" "\"ok\":false" corrupt_at)
if(corrupt_at EQUAL -1)
  message(FATAL_ERROR "synthesis_bundle: corrupted-proof check did not report ok:false\n${corrupt_out}${corrupt_err}")
endif()
message(STATUS "synthesis_bundle: corrupted proof rejected")
endif()

if(bundle_section STREQUAL "")
  message(STATUS "synthesis_bundle: PASS (bound ${bundle_start_bound} < optimum ${bundle_optimum}, witness and AAG checked, k=${bundle_start_bound} LRUP UNSAT checked, tamper controls rejected)")
else()
  message(STATUS "synthesis_bundle[${bundle_section}]: PASS (single-section run; unset SUBTEST runs all sections)")
endif()
