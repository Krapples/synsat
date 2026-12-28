# cs_multi_cli.cmake - synsat_synth_c --multi-output CLI checks
# (Phase 8): pair-consuming sub-parser quirks, JSON field shapes and
# order, exit-code contract (any status -> exit 0), trust tier, and
# refusal messages mirrored from synthesis_cli.cpp run_multi_output.
# Exact-stdout oracle cases live in cs_cli.cmake (case 11) and were
# byte-compared against the C++ synsat_synth during development.
if(NOT DEFINED EXE)
  message(FATAL_ERROR "cs_multi_cli: EXE required")
endif()

function(expect_ok label out_var)
  execute_process(COMMAND "${EXE}" ${ARGN}
                  RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "${label}: expected exit 0, got ${_rc}\n${_out}${_err}")
  endif()
  if(NOT _err STREQUAL "")
    message(FATAL_ERROR "${label}: stderr not empty: [${_err}]")
  endif()
  set(${out_var} "${_out}" PARENT_SCOPE)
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

function(expect_contains label haystack needle)
  string(FIND "${haystack}" "${needle}" _at)
  if(_at EQUAL -1)
    message(FATAL_ERROR "${label}: missing '${needle}' in:\n${haystack}")
  endif()
  message(STATUS "${label}: ok")
endfunction()

# --- SAT, exact field shape (XOR2; byte-compared vs C++ oracle) ---
expect_ok("multi xor2 sat" _o --multi-output --n 2 --target 6 --max 3)
expect_contains("multi xor2 sat fields" "${_o}"
  "{\"final\":\"SAT\",\"n\":2,\"basis\":\"free-complement\",\"lower_bound\":3,\"initial_lower_bound\":1,\"sat_calls\":2,\"conflicts\":9,\"component_support_bound\":false,\"quadratic_profile_bound\":false,\"trust_tier\":\"search-conditional\",\"steps\":3,\"gates\":[[-2,3],[-3,2],[-5,-4]],\"outputs\":[-6],\"targets\":[[\"6\",\"f\"]]}")
if(_o MATCHES "symmetry_scope")
  message(FATAL_ERROR "multi line must not carry symmetry fields\n${_o}")
endif()

# Two outputs sharing one AIG (XOR2 + AND2 at 3 gates).
expect_ok("multi two targets" _o --multi-output --n 2 --target 6 --target 8 --max 3)
expect_contains("multi two targets fields" "${_o}"
  "\"final\":\"SAT\",\"n\":2,\"basis\":\"free-complement\",\"lower_bound\":3,\"initial_lower_bound\":2,\"sat_calls\":2,\"conflicts\":10")
expect_contains("multi two targets targets" "${_o}"
  "\"targets\":[[\"6\",\"f\"],[\"8\",\"f\"]]")

# Joint builder shortcut: AND3 outputs at budget 1 need no SAT call.
expect_ok("multi constructive shortcut" _o --multi-output --n 3 --target 88 --target aa --max 2)
expect_contains("multi shortcut fields" "${_o}"
  "\"final\":\"SAT\",\"n\":3,\"basis\":\"free-complement\",\"lower_bound\":1,\"initial_lower_bound\":1,\"sat_calls\":0,\"conflicts\":0,\"component_support_bound\":false,\"quadratic_profile_bound\":false,\"trust_tier\":\"search-conditional\",\"steps\":1,\"gates\":[[2,3]],\"outputs\":[5,2],\"targets\":[[\"88\",\"ff\"],[\"aa\",\"ff\"]]")

# Partial care: SAT at budget 0 through the encoding (output = input).
expect_ok("multi partial care" _o --multi-output --n 2 --target 6/3 --max 2)
expect_contains("multi partial care fields" "${_o}"
  "\"steps\":0,\"gates\":[],\"outputs\":[2],\"targets\":[[\"6\",\"3\"]]")

# Five outputs incl. partial care and a constant, shared gates.
expect_ok("multi sharing" _o --multi-output --n 3 --target 88 --target 80 --target aa --target 8/0f --target 0 --max 2)
expect_contains("multi sharing fields" "${_o}"
  "\"final\":\"SAT\",\"n\":3,\"basis\":\"free-complement\",\"lower_bound\":2,\"initial_lower_bound\":2,\"sat_calls\":1,\"conflicts\":4,\"component_support_bound\":false,\"quadratic_profile_bound\":false,\"trust_tier\":\"search-conditional\",\"steps\":2")

# Zero inputs: constants need no gates.
expect_ok("multi zero inputs" _o --multi-output --n 0 --target 0 --target 1 --max 0)
expect_contains("multi zero inputs fields" "${_o}"
  "\"steps\":0,\"gates\":[],\"outputs\":[1,-1],\"targets\":[[\"0\",\"1\"],[\"1\",\"1\"]]")

# Counted-NOT basis SAT (AND2 in one gate; XOR2 needs more in this
# basis and is UNSAT at max 3 - see the UNKNOWN case below).
expect_ok("multi counted-not" _o --multi-output --n 2 --target 8 --max 1 --basis counted-not)
expect_contains("multi counted-not fields" "${_o}"
  "\"final\":\"SAT\",\"n\":2,\"basis\":\"counted-not\",\"lower_bound\":1,\"initial_lower_bound\":1,\"sat_calls\":0,\"conflicts\":0,\"component_support_bound\":false,\"quadratic_profile_bound\":false,\"trust_tier\":\"search-conditional\",\"steps\":1,\"gates\":[[2,3]],\"outputs\":[4],\"targets\":[[\"8\",\"f\"]]")

# --- UNSAT within range: exit 0, verdict in JSON ---
expect_ok("multi unsat" _o --multi-output --n 2 --target 6 --max 1)
expect_contains("multi unsat fields" "${_o}"
  "{\"final\":\"UNSAT_WITHIN_RANGE\",\"n\":2,\"basis\":\"free-complement\",\"lower_bound\":2,\"initial_lower_bound\":1,\"sat_calls\":1,\"conflicts\":2,\"component_support_bound\":false,\"quadratic_profile_bound\":false,\"trust_tier\":\"search-conditional\"}")

# --- UNKNOWN (conflict limit): still exit 0 ---
expect_ok("multi unknown" _o --multi-output --n 2 --target 6 --max 3 --conflict-limit 1 --basis counted-not)
expect_contains("multi unknown fields" "${_o}"
  "{\"final\":\"UNKNOWN\",\"n\":2,\"basis\":\"counted-not\",\"lower_bound\":2,\"initial_lower_bound\":1,\"sat_calls\":2,\"conflicts\":1,\"component_support_bound\":false,\"quadratic_profile_bound\":false,\"trust_tier\":\"unknown\"}")

# --- Component-support bound excludes budgets 2 and 3 on disjoint
# 3-input conjunctions over n=6 (truth masks 0x8080... / 0xff00...). ---
expect_ok("multi component bound" _o --multi-output --n 6 --target 8080808080808080 --target ff00000000000000 --max 4 --component-support-bound true)
expect_contains("multi component fields" "${_o}"
  "\"initial_lower_bound\":4,\"sat_calls\":0")
expect_contains("multi component flag" "${_o}"
  "\"component_support_bound\":true")
expect_contains("multi component steps" "${_o}" "\"steps\":4")
expect_ok("multi no component bound" _o2 --multi-output --n 6 --target 8080808080808080 --target ff00000000000000 --max 4)
expect_contains("multi baseline fields" "${_o2}"
  "\"initial_lower_bound\":2,\"sat_calls\":2")

# Quadratic-profile flag is accepted and echoed (bound effect is
# pinned at library level in test_cs_multi).
expect_ok("multi quadratic flag" _o --multi-output --n 2 --target 6 --max 3 --quadratic-profile-bound true)
expect_contains("multi quadratic flag fields" "${_o}"
  "\"quadratic_profile_bound\":true")

# --- Sub-parser quirks: --help is an option name there, exit 2 ---
expect_fail2("multi help missing value"
  "synsat_synth_c: missing value for --help\n"
  --multi-output --help)
expect_fail2("multi help unsupported"
  "synsat_synth_c: unsupported multi-output option: --help x\n"
  --multi-output --help x)
expect_fail2("multi bare"
  "synsat_synth_c: --n must be between 0 and 6\n"
  --multi-output)
expect_fail2("multi missing value at end"
  "synsat_synth_c: missing value for --n\n"
  --multi-output --n)
expect_fail2("multi n out of range"
  "synsat_synth_c: --n must be between 0 and 6\n"
  --multi-output --n 7 --target 0 --max 1)

# --- Proof/other-mode flags are unsupported multi-output options ---
expect_fail2("multi proof refused"
  "synsat_synth_c: unsupported multi-output option: --proof-prefix x\n"
  --multi-output --n 2 --target 6 --max 3 --proof-prefix x)
expect_fail2("multi aiger refused"
  "synsat_synth_c: unsupported multi-output option: --aiger-out x\n"
  --multi-output --n 2 --target 6 --max 3 --aiger-out x)
expect_fail2("multi component false refused"
  "synsat_synth_c: unsupported multi-output option: --component-support-bound false\n"
  --multi-output --n 2 --target 6 --max 1 --component-support-bound false)
expect_fail2("multi basis bogus refused"
  "synsat_synth_c: unsupported multi-output option: --basis bogus\n"
  --multi-output --n 2 --target 6 --max 3 --basis bogus)
expect_fail2("multi conflict-limit negative refused"
  "synsat_synth_c: unsupported multi-output option: --conflict-limit -1\n"
  --multi-output --n 2 --target 6 --max 1 --conflict-limit -1)
# Cube splitting is single-output search only (synthesis_cli.cpp
# run_multi_output accepts no --cubes option, Phase 11 synth slice).
expect_fail2("multi cubes refused"
  "synsat_synth_c: unsupported multi-output option: --cubes 4\n"
  --multi-output --n 2 --target 6 --max 1 --cubes 4)

# --- Invalid targets/budget: exit 2 (en-dash message, ASCII-checked) ---
function(expect_invalid label)
  execute_process(COMMAND "${EXE}" ${ARGN}
                  RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
  if(NOT _rc EQUAL 2 OR NOT _out STREQUAL "" OR NOT _err MATCHES "multi-output synthesis needs 0")
    message(FATAL_ERROR "${label}: exit ${_rc}\n${_out}${_err}")
  endif()
  message(STATUS "${label}: ok")
endfunction()
expect_invalid("multi no targets" --multi-output --n 2 --max 1)
expect_invalid("multi no max" --multi-output --n 2 --target 6)
expect_invalid("multi target bits out of range" --multi-output --n 2 --target ff --max 1)
expect_invalid("multi negative max" --multi-output --n 2 --target 6 --max -1)

# Hex parsing mirrors stoull (trailing garbage / overflow / no digits).
expect_fail2("multi hex trailing garbage"
  "synsat_synth_c: invalid hex integer: 6x\n"
  --multi-output --n 2 --target 6x --max 1)
# std::stoull/stoi what() strings are platform-specific (MSVC long
# forms; libstdc++ just "stoull"/"stoi") - pin per platform.
if(WIN32)
  set(_stoull_invalid "synsat_synth_c: invalid stoull argument\n")
  set(_stoull_range "synsat_synth_c: stoull argument out of range\n")
  set(_stoi_invalid "synsat_synth_c: invalid stoi argument\n")
else()
  set(_stoull_invalid "synsat_synth_c: stoull\n")
  set(_stoull_range "synsat_synth_c: stoull\n")
  set(_stoi_invalid "synsat_synth_c: stoi\n")
endif()
expect_fail2("multi hex no conversion" "${_stoull_invalid}"
  --multi-output --n 2 --target GG --max 1)
expect_fail2("multi hex overflow" "${_stoull_range}"
  --multi-output --n 2 --target 18446744073709551616 --max 1)
expect_fail2("multi int no conversion" "${_stoi_invalid}"
  --multi-output --n x --target 6 --max 1)
expect_fail2("multi hex care garbage"
  "synsat_synth_c: invalid hex integer: 3/2\n"
  --multi-output --n 2 --target 6/3/2 --max 1)
expect_fail2("multi int trailing garbage"
  "synsat_synth_c: invalid integer: 2x\n"
  --multi-output --n 2x --target 6 --max 1)

# --- Main-parser positions: multi spellings are unknown options ---
expect_fail2("late multi-output unknown"
  "synsat_synth_c: unknown option: --multi-output\n"
  --n 2 --multi-output --target 6 --max 3)
expect_fail2("main target unknown"
  "synsat_synth_c: unknown option: --target\n"
  --n 2 --target 6 --max 3)
expect_fail2("main basis unknown"
  "synsat_synth_c: unknown option: --basis\n"
  --basis counted-not)

message(STATUS "cs_multi_cli: all cases passed")
