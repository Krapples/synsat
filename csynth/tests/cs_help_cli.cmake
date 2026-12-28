# cs_help_cli.cmake - synsat_synth --help byte-parity (SYN-12B).
#
# Golden: tests/help_golden.txt is the stderr text of a fresh C++
# synsat_synth --help oracle (synthesis_help_text() assembled from the
# 118-entry kSynthesisHelpTable), LF endings, program name
# "synsat_synth".
#
# Normalization applied here (and ONLY this):
#   Line endings: CRLF is folded to LF on both sides. Both tools
#      write help with '\n' through the platform stderr text mode
#      (CRLF on Windows, LF on Linux); the golden is stored LF.
#
# Oracle-verified stream/exit contract (fresh C++ oracle, SYN-12B):
#   --help / -h anywhere in the main parser (including with extra
#   arguments before or after it) -> help on stderr, empty stdout,
#   exit 0. Missing required arguments -> same help text on stderr,
#   empty stdout, exit 2. --multi-output --help is NOT help: the
#   sub-parser consumes it as an option name (exit 2, unchanged).
#   --version prints "synsat_synth version 0.10.0" (exit 0), pinned
#   below (13A3: progname token unified; no normalization needed).
if(NOT DEFINED EXE OR NOT DEFINED HELP_GOLDEN)
  message(FATAL_ERROR "cs_help_cli: EXE and HELP_GOLDEN required")
endif()

file(READ "${HELP_GOLDEN}" _golden)
string(REPLACE "\r\n" "\n" _golden "${_golden}")
string(REPLACE "\r" "\n" _golden "${_golden}")

function(normalize_help text out_var)
  string(REPLACE "\r\n" "\n" _t "${text}")
  string(REPLACE "\r" "\n" _t "${_t}")
  set(${out_var} "${_t}" PARENT_SCOPE)
endfunction()

# Help-text cases: normalized stderr must byte-equal the golden,
# stdout must be empty, exit code must match the oracle contract.
function(check_help label expected_rc)
  execute_process(COMMAND "${EXE}" ${ARGN}
                  RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
  normalize_help("${_err}" _err_norm)
  if(NOT _rc EQUAL expected_rc)
    message(FATAL_ERROR "${label}: exit ${_rc}, expected ${expected_rc}\nstdout: ${_out}\nstderr: ${_err}")
  endif()
  if(NOT _out STREQUAL "")
    message(FATAL_ERROR "${label}: stdout not empty: [${_out}]")
  endif()
  if(NOT _err_norm STREQUAL _golden)
    message(FATAL_ERROR "${label}: stderr != help_golden.txt (modulo CRLF->LF):\n--- got ---\n${_err_norm}\n--- golden ---\n${_golden}")
  endif()
  message(STATUS "${label}: ok (exit ${_rc}, stderr byte-parity modulo progname)")
endfunction()

check_help(help_long 0 --help)
check_help(help_short 0 -h)
check_help(help_extra_after 0 --help --n 2)
check_help(help_extra_before 0 --n 2 --tt 8 --help)
check_help(no_args_usage 2)
check_help(missing_start_usage 2 --n 2 --tt 6 --max 3)
check_help(construct_missing_max_usage 2 --n 2 --tt 6 --construct-only)

# --multi-output sub-parser: --help there stays an option name and is
# rejected with exit 2 (exact C stderr, C++ messages modulo progname).
function(check_exact label expected_rc expected_out expected_err)
  execute_process(COMMAND "${EXE}" ${ARGN}
                  RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
  if(NOT _rc EQUAL expected_rc)
    message(FATAL_ERROR "${label}: exit ${_rc}, expected ${expected_rc}\nstdout: ${_out}\nstderr: ${_err}")
  endif()
  if(NOT _out STREQUAL expected_out)
    message(FATAL_ERROR "${label}: stdout mismatch:\n  got:      [${_out}]\n  expected: [${expected_out}]")
  endif()
  # Fold CRLF (Windows stderr text mode) so the pin is platform-stable;
  # the progname is the C name by design here.
  string(REPLACE "\r\n" "\n" _err_norm "${_err}")
  string(REPLACE "\r\n" "\n" _exp_norm "${expected_err}")
  if(NOT _err_norm STREQUAL _exp_norm)
    message(FATAL_ERROR "${label}: stderr mismatch:\n  got:      [${_err}]\n  expected: [${expected_err}]")
  endif()
  message(STATUS "${label}: ok (exit ${_rc})")
endfunction()

check_exact(multi_help_missing_value 2 ""
  "synsat_synth: missing value for --help\n"
  --multi-output --help)
check_exact(multi_help_with_value 2 ""
  "synsat_synth: unsupported multi-output option: --help x\n"
  --multi-output --help x)

# --version (13A3): prints "synsat_synth version 0.10.0", exit 0.
check_exact(version_c_only 0 "synsat_synth version 0.10.0\n" ""
  --version)

message(STATUS "cs_help_cli: all cases passed")
