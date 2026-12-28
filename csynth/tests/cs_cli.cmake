# cs_cli.cmake - synsat_synth_c solver-free subset checks against the
# recorded C++ synsat_synth oracle output (exact stdout/stderr/exit codes).
if(NOT DEFINED EXE OR NOT DEFINED SOURCE_DIR)
  message(FATAL_ERROR "cs_cli: EXE and SOURCE_DIR required")
endif()

set(_trust_off
  [=[,"trust_tier":"search-conditional","symmetry_scope":"off","symmetry_options_proved_compatible":true,"symmetric_input_order_applied":false,"signed_symmetry_order_applied":false}
]=])
set(_bound8
  [=[{"lower_bound":8,"archived_bounds_enabled":false]=])
set(_expected_bound "${_bound8}${_trust_off}")

function(check_case name expected_rc expected_out expected_err)
  execute_process(
    COMMAND "${EXE}" ${ARGN}
    OUTPUT_VARIABLE _out
    ERROR_VARIABLE _err
    RESULT_VARIABLE _rc)
  if(NOT _rc EQUAL expected_rc)
    message(FATAL_ERROR "${name}: exit ${_rc}, expected ${expected_rc}\nstdout: ${_out}\nstderr: ${_err}")
  endif()
  if(NOT _out STREQUAL expected_out)
    message(FATAL_ERROR "${name}: stdout mismatch:\n  got:      [${_out}]\n  expected: [${expected_out}]")
  endif()
  if(NOT _err STREQUAL expected_err)
    message(FATAL_ERROR "${name}: stderr mismatch:\n  got:      [${_err}]\n  expected: [${expected_err}]")
  endif()
  message(STATUS "${name}: ok")
endfunction()

set(_bundle "${SOURCE_DIR}/examples/synthesis_bundle/parity4.table")

# 1. Bundle bound section (plan 3.4 parity gate).
check_case(bound_bundle 0 "${_expected_bound}" ""
  --n 4 --table-file "${_bundle}" --bound-only)

# 2. Same via --tt.
check_case(bound_tt 0 "${_expected_bound}" ""
  --n 4 --tt 6996 --bound-only)

# 3. Trusted archived bounds: warning text + bound-conditional tier.
set(_expected_bound_trust
  [=[{"lower_bound":8,"archived_bounds_enabled":true,"trust_tier":"bound-conditional","symmetry_scope":"off","symmetry_options_proved_compatible":true,"symmetric_input_order_applied":false,"signed_symmetry_order_applied":false}
]=])
check_case(bound_trust 0 "${_expected_bound_trust}"
  [=[WARNING: archived four-input bounds are conditional on historical solver verdicts, not checked proofs.
]=]
  --n 4 --tt 6996 --bound-only --trust-archived-bounds)

# 4. Fanout bound flag reaches the bound-only computation.
check_case(bound_fanout 0 "${_expected_bound}" ""
  --n 4 --tt 6996 --bound-only --fanout-elimination-bound)

# 5. Construct-only XOR2 (enumerated library, attempts 0).
set(_expected_xor2
  [=[{"final":"WITNESS","steps":3,"lower_bound":3,"attempts":0,"method":"enumerated-library","out":[4,0],"gates":[[2,0,1],[4,0,1],[14,2,3]],"trust_tier":"search-conditional","symmetry_scope":"off","symmetry_options_proved_compatible":true,"symmetric_input_order_applied":false,"signed_symmetry_order_applied":false}
]=])
check_case(construct_xor2 0 "${_expected_xor2}" ""
  --n 2 --tt 6 --construct-only --max 3)

# 6. Construct-only PARITY4 via supplemental library (oracle attempts 50000).
set(_expected_parity4
  [=[{"final":"WITNESS","steps":9,"lower_bound":8,"attempts":50000,"method":"supplemental-library","out":[12,0],"gates":[[2,1,3],[4,1,3],[14,4,5],[4,2,6],[2,2,6],[14,7,8],[4,0,9],[2,0,9],[14,10,11]],"trust_tier":"search-conditional","symmetry_scope":"off","symmetry_options_proved_compatible":true,"symmetric_input_order_applied":false,"signed_symmetry_order_applied":false}
]=])
check_case(construct_parity4 0 "${_expected_parity4}" ""
  --n 4 --table-file "${_bundle}" --construct-only --max 12)

# 7. Recursive constructive reaches the same gates (oracle method/attempts).
set(_expected_parity4_rec
  [=[{"final":"WITNESS","steps":9,"lower_bound":8,"attempts":50000,"method":"recursive-cofactor-shannon","out":[12,0],"gates":[[2,1,3],[4,1,3],[14,4,5],[4,2,6],[2,2,6],[14,7,8],[4,0,9],[2,0,9],[14,10,11]],"trust_tier":"search-conditional","symmetry_scope":"off","symmetry_options_proved_compatible":true,"symmetric_input_order_applied":false,"signed_symmetry_order_applied":false}
]=])
check_case(construct_parity4_recursive 0 "${_expected_parity4_rec}" ""
  --n 4 --tt 6996 --construct-only --max 12 --recursive-constructive)

# 8. NO_WITNESS below the optimum: exit 1, oracle attempts 24, unknown tier.
set(_expected_nowitness
  [=[{"final":"NO_WITNESS","attempts":24,"trust_tier":"unknown","symmetry_scope":"off","symmetry_options_proved_compatible":true,"symmetric_input_order_applied":false,"signed_symmetry_order_applied":false}
]=])
check_case(construct_nowitness 1 "${_expected_nowitness}" ""
  --n 4 --tt 6996 --construct-only --max 3)

# 9. --help: stderr usage for the subset, exit 0, no stdout.
execute_process(COMMAND "${EXE}" --help
  OUTPUT_VARIABLE _out ERROR_VARIABLE _err RESULT_VARIABLE _rc)
if(NOT _rc EQUAL 0 OR NOT _out STREQUAL "")
  message(FATAL_ERROR "help: exit ${_rc} stdout [${_out}]")
endif()
foreach(_needle "usage: synsat_synth_c" "--bound-only" "--construct-only" "--aiger-out" "--witness-cache" "--trust-archived-bounds")
  string(FIND "${_err}" "${_needle}" _pos)
  if(_pos EQUAL -1)
    message(FATAL_ERROR "help: stderr missing '${_needle}': ${_err}")
  endif()
endforeach()
message(STATUS "help: ok")

# 10. --version (new in the C subset; the C++ tool rejects it).
check_case(version 0
  [=[synsat_synth_c version 0.10.0
]=]
  ""
  --version)

# 11. Refused flags fail cleanly (exit 2), never faked. (--start search is
# implemented in Phase 7 and covered by cs_synthesis_cli.cmake;
# --multi-output is implemented in Phase 8 as argv[1] mode, exact line
# pinned below, and is an unknown option in the main parser.)
check_case(multi_xor2 0
  [=[{"final":"SAT","n":2,"basis":"free-complement","lower_bound":3,"initial_lower_bound":1,"sat_calls":2,"conflicts":9,"component_support_bound":false,"quadratic_profile_bound":false,"trust_tier":"search-conditional","steps":3,"gates":[[-2,3],[-3,2],[-5,-4]],"outputs":[-6],"targets":[["6","f"]]}
]=]
  ""
  --multi-output --n 2 --target 6 --max 3)
check_case(late_multi_unknown 2 ""
  [=[synsat_synth_c: unknown option: --multi-output
]=]
  --n 2 --multi-output --target 6 --max 3)
check_case(unsupported_unknown 2 ""
  [=[synsat_synth_c: unknown option: --frobnicate
]=]
  --frobnicate)
execute_process(COMMAND "${EXE}" --n 2 --tt 6 --max 3
  OUTPUT_VARIABLE _out ERROR_VARIABLE _err RESULT_VARIABLE _rc)
if(NOT _rc EQUAL 2 OR NOT _out STREQUAL "")
  message(FATAL_ERROR "search_missing_start: exit ${_rc} stdout [${_out}]")
endif()
string(FIND "${_err}" "usage: synsat_synth_c" _pos)
if(_pos EQUAL -1)
  message(FATAL_ERROR "search_missing_start: expected usage on stderr, got [${_err}]")
endif()
message(STATUS "search_missing_start: ok")

# 12. Missing --max in construct-only prints usage to stderr, exit 2
# (mirrors the C++ missing-required-args path).
execute_process(COMMAND "${EXE}" --n 2 --tt 6 --construct-only
  OUTPUT_VARIABLE _out ERROR_VARIABLE _err RESULT_VARIABLE _rc)
if(NOT _rc EQUAL 2 OR NOT _out STREQUAL "")
  message(FATAL_ERROR "construct_missing_max: exit ${_rc} stdout [${_out}]")
endif()
string(FIND "${_err}" "usage: synsat_synth_c" _pos)
if(_pos EQUAL -1)
  message(FATAL_ERROR "construct_missing_max: expected usage on stderr, got [${_err}]")
endif()
message(STATUS "construct_missing_max: ok")

# 13. Out-of-range truth bits rejected like the C++ CLI.
check_case(bad_tt_bits 2 ""
  [=[synsat_synth_c: truth table has bits outside its 2^n rows
]=]
  --n 2 --tt ff --bound-only)

# 14. Strict --table-file: a dangling row token fails loudly.
set(_bad_table "${CMAKE_CURRENT_BINARY_DIR}/cs_bad.table")
file(WRITE "${_bad_table}" "0 0\n1\n")
check_case(bad_table_dangling 2 ""
  "synsat_synth_c: malformed --table-file ${_bad_table}: row 1 has no value\n"
  --n 2 --table-file "${_bad_table}" --bound-only)

# 15. --aiger-out on construct-only: binary-mode file, parsed content
# equal to the C++ writer's lines (LF bytes; no CR on Windows).
file(REMOVE "${CMAKE_CURRENT_BINARY_DIR}/cs_cli_xor2.aag")
set(_expected_aiger_out
  [=[{"final":"WITNESS","steps":3,"lower_bound":3,"attempts":0,"method":"enumerated-library","out":[4,0],"gates":[[2,0,1],[4,0,1],[14,2,3]],"aiger_out":"cs_cli_xor2.aag","trust_tier":"search-conditional","symmetry_scope":"off","symmetry_options_proved_compatible":true,"symmetric_input_order_applied":false,"signed_symmetry_order_applied":false}
]=])
check_case(construct_aiger 0 "${_expected_aiger_out}" ""
  --n 2 --tt 6 --construct-only --max 3 --aiger-out cs_cli_xor2.aag)
file(READ "${CMAKE_CURRENT_BINARY_DIR}/cs_cli_xor2.aag" _aag)
set(_expected_aag
  [=[aag 5 2 0 1 3
2
4
11
6 2 5
8 3 4
10 7 9
i0 in0
i1 in1
o0 out
c
synsat_aiger_export
]=])
if(NOT _aag STREQUAL _expected_aag)
  message(FATAL_ERROR "construct_aiger: .aag content mismatch:\n[${_aag}]")
endif()
string(FIND "${_aag}" "\r" _pos)
if(NOT _pos EQUAL -1)
  message(FATAL_ERROR "construct_aiger: .aag contains CR bytes (binary-mode write expected)")
endif()
message(STATUS "construct_aiger_file: ok")

# 16. No .aag on NO_WITNESS or --bound-only (matches C++ file rules).
file(REMOVE "${CMAKE_CURRENT_BINARY_DIR}/cs_cli_none.aag")
check_case(construct_nowitness_aiger 1 "${_expected_nowitness}" ""
  --n 4 --tt 6996 --construct-only --max 3 --aiger-out cs_cli_none.aag)
if(EXISTS "${CMAKE_CURRENT_BINARY_DIR}/cs_cli_none.aag")
  message(FATAL_ERROR "construct_nowitness_aiger: unexpected .aag file written")
endif()
check_case(bound_aiger_no_file 0 "${_expected_bound}" ""
  --n 4 --tt 6996 --bound-only --aiger-out cs_cli_none.aag)
if(EXISTS "${CMAKE_CURRENT_BINARY_DIR}/cs_cli_none.aag")
  message(FATAL_ERROR "bound_aiger_no_file: unexpected .aag file written")
endif()
message(STATUS "aiger_no_file_cases: ok")

# 17. --witness-cache: a valid SW1 line is used (method witness-cache).
set(_cache "${CMAKE_CURRENT_BINARY_DIR}/cs_cli_cache.txt")
file(WRITE "${_cache}" "SW1 2 6 3 4 0 2 0 1 4 0 1 14 2 3\n")
set(_expected_xor2_cache
  [=[{"final":"WITNESS","steps":3,"lower_bound":3,"attempts":0,"method":"witness-cache","out":[4,0],"gates":[[2,0,1],[4,0,1],[14,2,3]],"trust_tier":"search-conditional","symmetry_scope":"off","symmetry_options_proved_compatible":true,"symmetric_input_order_applied":false,"signed_symmetry_order_applied":false}
]=])
check_case(construct_cache_good 0 "${_expected_xor2_cache}" ""
  --n 2 --tt 6 --construct-only --max 3 --witness-cache "${_cache}")

# 18. --witness-cache: a poisoned line is skipped with the aggregated
# warning and the enumerated library supplies the witness instead.
file(WRITE "${_cache}" "SW1 2 6 3 4 0 2 0 1 4 0 1 2 2 3\n")
check_case(construct_cache_poison 0 "${_expected_xor2}"
  [=[warning: ignored 1 invalid witness-cache line(s)
]=]
  --n 2 --tt 6 --construct-only --max 3 --witness-cache "${_cache}")

message(STATUS "cs_cli: all cases passed")
