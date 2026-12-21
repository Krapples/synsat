# Detector-prologue fix (P1 debate #1): in race mode the baseline lanes
# (seqbest/default-clone) launch BEFORE the synchronous detector stages,
# so detector latency can never tax the baseline trajectory. Both log
# lines below are emitted by the calling thread in program order
# (baseline_lanes_started at launch, detector_seconds after the stages),
# so their relative order in stderr is deterministic regardless of
# worker timing -- no wall-clock assertion needed.
set(input "${CMAKE_CURRENT_BINARY_DIR}/detector_prologue_input.cnf")
# SAT, not 2-SAT (size-3 clauses), not Horn (clause 1 has 3 positives),
# no binary clauses for the binary-factor detector to chew on.
file(WRITE "${input}" "p cnf 4 4\n1 2 3 0\n-1 -2 -3 0\n1 -2 4 0\n-1 2 -4 0\n")

execute_process(COMMAND "${SOLVER}" --competitive --stats "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "10" OR NOT output MATCHES "s SATISFIABLE")
  message(FATAL_ERROR "competitive tiny SAT verdict wrong\n${output}${error}")
endif()
string(FIND "${error}" "c baseline_lanes_started" pos_base)
string(FIND "${error}" "c detector_seconds" pos_det)
if(pos_base EQUAL -1 OR pos_det EQUAL -1 OR pos_base GREATER pos_det)
  message(FATAL_ERROR
    "baseline lanes must start before the detector stages "
    "(pos_base=${pos_base} pos_det=${pos_det})\n${output}${error}")
endif()

# Sequential mode (no race) is unchanged: no early baseline launch, the
# plain solve runs after the detectors exactly as before.
execute_process(COMMAND "${SOLVER}" --specialists "${input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "10" OR NOT output MATCHES "s SATISFIABLE")
  message(FATAL_ERROR "sequential tiny SAT verdict wrong\n${output}${error}")
endif()
if(error MATCHES "c baseline_lanes_started")
  message(FATAL_ERROR "sequential mode must not launch baseline lanes early\n${error}")
endif()
if(NOT error MATCHES "c detector_seconds")
  message(FATAL_ERROR "sequential mode must still record detector_seconds\n${error}")
endif()

# Tiny UNSAT through the 2-SAT detector early return, now with baseline
# workers live: they must be stopped and joined cleanly (no hang) and
# the verdict must be the detector's UNSAT.
set(unsat_input "${CMAKE_CURRENT_BINARY_DIR}/detector_prologue_unsat.cnf")
file(WRITE "${unsat_input}" "p cnf 1 2\n1 0\n-1 0\n")
execute_process(COMMAND "${SOLVER}" --competitive "${unsat_input}"
                RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT status STREQUAL "20" OR NOT output MATCHES "s UNSATISFIABLE")
  message(FATAL_ERROR "competitive tiny UNSAT verdict wrong\n${output}${error}")
endif()
