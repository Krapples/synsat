# Solve CNF with the CDCL solver's binary LRUP output, then check it with lrat_isa.
# cmake -DSOLVER=... -DCHECKER=... -DCNF=... -DPROOF=... [-DSOLVER_ARGS=a;b] -P lrat_isa_roundtrip.cmake
file(REMOVE "${PROOF}")
execute_process(COMMAND "${SOLVER}" ${SOLVER_ARGS} --lrup-binary "${PROOF}" "${CNF}"
                RESULT_VARIABLE solve_result OUTPUT_VARIABLE solve_output)
if(NOT solve_result EQUAL 20)
  message(FATAL_ERROR "solver exit ${solve_result}, expected 20 (UNSAT):\n${solve_output}")
endif()
execute_process(COMMAND "${CHECKER}" "${CNF}" "${PROOF}"
                RESULT_VARIABLE check_result OUTPUT_VARIABLE check_output ERROR_VARIABLE check_error)
if(NOT check_result EQUAL 0 OR NOT check_output MATCHES "s VERIFIED UNSAT")
  message(FATAL_ERROR "lrat_isa rejected the proof (exit ${check_result}):\n${check_output}${check_error}")
endif()
