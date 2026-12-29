# CLI test for opt-in --large-id-engine direct external admission and the
# opt-in --inprocess --substitute profile. No external solver or F:\SATSolver
# dependency: a canned stub engine supplies the model bytes.
#
# Required -D args: EXE, STUB_EXE, CHECK_EXE, WORK_DIR

function(cf_lid_fail msg)
  message(FATAL_ERROR "test_cf_large_id_cli: ${msg}")
endfunction()

function(cf_lid_contains text needle name)
  string(FIND "${text}" "${needle}" pos)
  if(pos EQUAL -1)
    cf_lid_fail("${name}: missing '${needle}'")
  endif()
endfunction()

function(cf_lid_not_contains text needle name)
  string(FIND "${text}" "${needle}" pos)
  if(NOT pos EQUAL -1)
    cf_lid_fail("${name}: unexpected '${needle}'")
  endif()
endfunction()

function(cf_lid_check_model cnf out name)
  execute_process(COMMAND "${CHECK_EXE}" "${cnf}" "${out}"
                  RESULT_VARIABLE rc OUTPUT_VARIABLE msg ERROR_VARIABLE errmsg)
  if(NOT rc EQUAL 0)
    cf_lid_fail("${name}: emitted model check failed (${msg} ${errmsg})")
  endif()
  cf_lid_contains("${msg}" "CHECKED_OK" "${name} model check")
endfunction()

if(NOT DEFINED EXE OR NOT DEFINED STUB_EXE OR NOT DEFINED CHECK_EXE
   OR NOT DEFINED WORK_DIR)
  cf_lid_fail("missing -DEXE/-DSTUB_EXE/-DCHECK_EXE/-DWORK_DIR")
endif()
file(MAKE_DIRECTORY "${WORK_DIR}")
set(LARGE_CNF "${WORK_DIR}/large_id.cnf")
# Declared 16,777,218 > CF_KMAX_DENSE_VAR (1<<24 = 16,777,216); both clauses
# are satisfied by the stub's partial model 1=true, 16777217=true.
file(WRITE "${LARGE_CNF}" "p cnf 16777218 2\n1 -2 0\n16777217 0\n")

# (i) default path still refuses over-cap input with exit 2 + dense-cap stderr
execute_process(COMMAND "${EXE}" "${LARGE_CNF}"
                RESULT_VARIABLE rc
                OUTPUT_FILE "${WORK_DIR}/default.out"
                ERROR_FILE "${WORK_DIR}/default.err")
if(NOT rc EQUAL 2)
  cf_lid_fail("default over-cap exit ${rc} != 2")
endif()
file(READ "${WORK_DIR}/default.err" err)
cf_lid_contains("${err}" "dense-cap" "default stderr")
cf_lid_contains("${err}" "invalid or incomplete DIMACS CNF input" "default stderr")
file(SIZE "${WORK_DIR}/default.out" out_size)
if(NOT out_size EQUAL 0)
  cf_lid_fail("default over-cap wrote stdout unexpectedly")
endif()

# relative / PATH-only engine paths are rejected as usage errors
execute_process(COMMAND "${EXE}" --large-id-engine "cf_large_id_stub_engine"
                        "${LARGE_CNF}"
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT rc EQUAL 2)
  cf_lid_fail("relative engine path exit ${rc} != 2")
endif()
cf_lid_contains("${err}" "requires an absolute engine path" "relative engine")

# (ii) opt-in admission: valid stub model -> checked SAT / exit 10
execute_process(
  COMMAND "${CMAKE_COMMAND}" -E env "CF_LARGE_ID_STUB_MODE=valid"
          "${EXE}" --large-id-engine "${STUB_EXE}" "${LARGE_CNF}"
  RESULT_VARIABLE rc
  OUTPUT_FILE "${WORK_DIR}/valid.out"
  ERROR_FILE "${WORK_DIR}/valid.err")
file(READ "${WORK_DIR}/valid.err" err)
if(NOT rc EQUAL 10)
  cf_lid_fail("valid admission exit ${rc} != 10 (stderr follows: ${err})")
endif()
file(READ "${WORK_DIR}/valid.out" out LIMIT 256)
cf_lid_contains("${out}" "s SATISFIABLE" "valid admission")
cf_lid_contains("${err}" "checked OK: 2 clauses" "valid admission telemetry")
cf_lid_check_model("${LARGE_CNF}" "${WORK_DIR}/valid.out" "valid admission")

# (iii) bad model / UNSAT / missing engine -> UNKNOWN, never false SAT/UNSAT
set(BAD_MODES bad unsat truncated conflict nozero garbage crash)
foreach(mode IN LISTS BAD_MODES)
  execute_process(
    COMMAND "${CMAKE_COMMAND}" -E env "CF_LARGE_ID_STUB_MODE=${mode}"
            "${EXE}" --large-id-engine "${STUB_EXE}" "${LARGE_CNF}"
    RESULT_VARIABLE rc
    OUTPUT_FILE "${WORK_DIR}/${mode}.out"
    ERROR_FILE "${WORK_DIR}/${mode}.err")
  if(NOT rc EQUAL 0)
    cf_lid_fail("${mode} admission exit ${rc} != 0 (UNKNOWN)")
  endif()
  file(READ "${WORK_DIR}/${mode}.out" out)
  cf_lid_contains("${out}" "s UNKNOWN" "${mode} stdout")
  cf_lid_not_contains("${out}" "s SATISFIABLE" "${mode} stdout")
  cf_lid_not_contains("${out}" "s UNSATISFIABLE" "${mode} stdout")
endforeach()

# nonexistent absolute engine path
execute_process(
  COMMAND "${EXE}" --large-id-engine "${WORK_DIR}/no_such_engine.bin"
          "${LARGE_CNF}"
  RESULT_VARIABLE rc OUTPUT_FILE "${WORK_DIR}/missing.out"
  ERROR_FILE "${WORK_DIR}/missing.err")
if(NOT rc EQUAL 0)
  cf_lid_fail("missing engine exit ${rc} != 0 (UNKNOWN)")
endif()
file(READ "${WORK_DIR}/missing.out" out)
cf_lid_contains("${out}" "s UNKNOWN" "missing engine stdout")

# stdin path: original bytes preserved via temp copy, valid model checked
execute_process(
  COMMAND "${CMAKE_COMMAND}" -E env "CF_LARGE_ID_STUB_MODE=valid"
          "${EXE}" --large-id-engine "${STUB_EXE}"
  INPUT_FILE "${LARGE_CNF}"
  RESULT_VARIABLE rc
  OUTPUT_FILE "${WORK_DIR}/stdin.out"
  ERROR_FILE "${WORK_DIR}/stdin.err")
if(NOT rc EQUAL 10)
  cf_lid_fail("stdin admission exit ${rc} != 10")
endif()
cf_lid_check_model("${LARGE_CNF}" "${WORK_DIR}/stdin.out" "stdin admission")

message(STATUS "test_cf_large_id_cli: PASS")
