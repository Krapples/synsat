# Opt-in profile test: `synsat --inprocess --substitute <cnf>` produces a
# valid SAT model checked against every clause of a small fixture.
# Required -D args: EXE, CHECK_EXE, WORK_DIR

if(NOT DEFINED EXE OR NOT DEFINED CHECK_EXE OR NOT DEFINED WORK_DIR)
  message(FATAL_ERROR "test_cf_inprocess_substitute_profile: missing -D args")
endif()
file(MAKE_DIRECTORY "${WORK_DIR}")
set(CNF "${WORK_DIR}/profile.cnf")
file(WRITE "${CNF}" "p cnf 3 2\n1 2 0\n-1 3 0\n")

execute_process(COMMAND "${EXE}" --inprocess --substitute "${CNF}"
                RESULT_VARIABLE rc
                OUTPUT_FILE "${WORK_DIR}/profile.out"
                ERROR_FILE "${WORK_DIR}/profile.err")
if(NOT rc EQUAL 10)
  message(FATAL_ERROR "test_cf_inprocess_substitute_profile: exit ${rc} != 10")
endif()
file(READ "${WORK_DIR}/profile.out" out)
string(FIND "${out}" "s SATISFIABLE" pos)
if(pos EQUAL -1)
  message(FATAL_ERROR "test_cf_inprocess_substitute_profile: no s SATISFIABLE")
endif()
execute_process(COMMAND "${CHECK_EXE}" "${CNF}" "${WORK_DIR}/profile.out"
                RESULT_VARIABLE check_rc OUTPUT_VARIABLE check_out)
if(NOT check_rc EQUAL 0)
  message(FATAL_ERROR
    "test_cf_inprocess_substitute_profile: model check failed (${check_out})")
endif()
string(FIND "${check_out}" "CHECKED_OK" ok_pos)
if(ok_pos EQUAL -1)
  message(FATAL_ERROR "test_cf_inprocess_substitute_profile: no CHECKED_OK")
endif()
message(STATUS "test_cf_inprocess_substitute_profile: PASS")
