# CLI test for opt-in --exploratory-symmetry ABS_PATH. No external solver
# or F:\SATSolver dependency: a canned Satsuma-compatible stub supplies the
# rewrite file according to CF_EXPLORATORY_STUB_MODE.
#
# Required -D args: EXE, STUB_EXE, WORK_DIR

function(cf_exp_fail msg)
  message(FATAL_ERROR "test_cf_exploratory_symmetry: ${msg}")
endfunction()

function(cf_exp_contains text needle name)
  string(FIND "${text}" "${needle}" pos)
  if(pos EQUAL -1)
    cf_exp_fail("${name}: missing '${needle}'")
  endif()
endfunction()

function(cf_exp_not_contains text needle name)
  string(FIND "${text}" "${needle}" pos)
  if(NOT pos EQUAL -1)
    cf_exp_fail("${name}: unexpected '${needle}'")
  endif()
endfunction()

if(NOT DEFINED EXE OR NOT DEFINED STUB_EXE OR NOT DEFINED WORK_DIR)
  cf_exp_fail("missing -DEXE/-DSTUB_EXE/-DWORK_DIR")
endif()
file(MAKE_DIRECTORY "${WORK_DIR}")
set(SAT_CNF "${WORK_DIR}/synthetic_sat.cnf")
# SAT: x1 = false, x2 = true satisfies all three clauses.
file(WRITE "${SAT_CNF}" "p cnf 2 3\n1 2 0\n-1 0\n2 0\n")

# (i) default path unchanged (no new flag) -> normal SAT / exit 10
execute_process(COMMAND "${EXE}" "${SAT_CNF}"
                RESULT_VARIABLE rc
                OUTPUT_FILE "${WORK_DIR}/default.out"
                ERROR_FILE "${WORK_DIR}/default.err")
if(NOT rc EQUAL 10)
  cf_exp_fail("default path exit ${rc} != 10")
endif()
file(READ "${WORK_DIR}/default.out" out)
file(READ "${WORK_DIR}/default.err" err)
cf_exp_contains("${out}" "s SATISFIABLE" "default stdout")
cf_exp_not_contains("${err}" "exploratory-symmetry" "default stderr")
cf_exp_not_contains("${out}" "s UNSATISFIABLE" "default stdout")

# (ii) flag + refuting stub -> s UNKNOWN / exit 0 + UNVERIFIED REFUTATION
set(REPORT "${WORK_DIR}/refute.json")
execute_process(
  COMMAND "${CMAKE_COMMAND}" -E env "CF_EXPLORATORY_STUB_MODE=refute"
          "${EXE}" --exploratory-symmetry "${STUB_EXE}"
          --exploratory-report "${REPORT}"
          --stats-json --certified --proof "${WORK_DIR}/must_not_exist.drup"
          "${SAT_CNF}"
  RESULT_VARIABLE rc
  OUTPUT_FILE "${WORK_DIR}/refute.out"
  ERROR_FILE "${WORK_DIR}/refute.err")
if(NOT rc EQUAL 0)
  cf_exp_fail("refuting stub exit ${rc} != 0 (UNKNOWN)")
endif()
file(READ "${WORK_DIR}/refute.out" out)
file(READ "${WORK_DIR}/refute.err" err)
cf_exp_contains("${out}" "s UNKNOWN" "refute stdout")
cf_exp_not_contains("${out}" "s UNSATISFIABLE" "refute stdout")
cf_exp_not_contains("${out}" "s SATISFIABLE" "refute stdout")
cf_exp_not_contains("${out}" "c UNVERIFIED:" "refute stdout (no UNSAT explanation)")
cf_exp_contains("${err}" "c exploratory-symmetry:" "refute stderr")
cf_exp_contains("${err}" "UNVERIFIED REFUTATION (SR/VeriPB proof, no contracted DRUP/LRUP replay)" "refute diagnostic")
cf_exp_contains("${err}" "\"trust_tier\":\"unknown\"" "refute trust tier")
cf_exp_contains("${err}" "\"proof_recorded\":false" "refute proof_recorded")
cf_exp_contains("${err}" "\"proof_emitted\":false" "refute proof_emitted")
if(EXISTS "${WORK_DIR}/must_not_exist.drup")
  cf_exp_fail("refuting stub emitted a proof artifact")
endif()
if(NOT EXISTS "${REPORT}")
  cf_exp_fail("exploratory report was not written")
endif()
file(READ "${REPORT}" rep)
cf_exp_contains("${rep}" "\"outcome\":\"unverified_refutation\"" "report outcome")
cf_exp_contains("${rep}" "\"empty_clause_rewrite\":true" "report empty clause")
cf_exp_contains("${rep}" "\"proof_file\":null" "report proof file")
cf_exp_contains("${rep}" "\"certified\":false" "report certified flag")

# stdin path: same unverified-refutation contract with stream-copied input
execute_process(
  COMMAND "${CMAKE_COMMAND}" -E env "CF_EXPLORATORY_STUB_MODE=refute"
          "${EXE}" --exploratory-symmetry "${STUB_EXE}"
  INPUT_FILE "${SAT_CNF}"
  RESULT_VARIABLE rc
  OUTPUT_FILE "${WORK_DIR}/stdin.out"
  ERROR_FILE "${WORK_DIR}/stdin.err")
if(NOT rc EQUAL 0)
  cf_exp_fail("stdin refute exit ${rc} != 0")
endif()
file(READ "${WORK_DIR}/stdin.out" out)
file(READ "${WORK_DIR}/stdin.err" err)
cf_exp_contains("${out}" "s UNKNOWN" "stdin refute stdout")
cf_exp_contains("${err}" "UNVERIFIED REFUTATION" "stdin refute stderr")

# (iii) non-refuting stubs / missing engine fall through to normal SAT solve
foreach(mode IN ITEMS sat nonempty garbage error)
  execute_process(
    COMMAND "${CMAKE_COMMAND}" -E env "CF_EXPLORATORY_STUB_MODE=${mode}"
            "${EXE}" --exploratory-symmetry "${STUB_EXE}" "${SAT_CNF}"
    RESULT_VARIABLE rc
    OUTPUT_FILE "${WORK_DIR}/${mode}.out"
    ERROR_FILE "${WORK_DIR}/${mode}.err")
  if(NOT rc EQUAL 10)
    cf_exp_fail("${mode} fallthrough exit ${rc} != 10")
  endif()
  file(READ "${WORK_DIR}/${mode}.out" out)
  file(READ "${WORK_DIR}/${mode}.err" err)
  cf_exp_contains("${out}" "s SATISFIABLE" "${mode} fallthrough stdout")
  cf_exp_not_contains("${err}" "UNVERIFIED REFUTATION" "${mode} fallthrough stderr")
endforeach()
execute_process(
  COMMAND "${EXE}" --exploratory-symmetry "${WORK_DIR}/no_such_helper.bin"
          "${SAT_CNF}"
  RESULT_VARIABLE rc
  OUTPUT_FILE "${WORK_DIR}/missing.out"
  ERROR_FILE "${WORK_DIR}/missing.err")
if(NOT rc EQUAL 10)
  cf_exp_fail("missing helper fallthrough exit ${rc} != 10")
endif()
file(READ "${WORK_DIR}/missing.out" out)
cf_exp_contains("${out}" "s SATISFIABLE" "missing helper fallthrough stdout")

# (iv) relative/PATH-only helper paths and report-without-flag rejected cleanly
execute_process(
  COMMAND "${EXE}" --exploratory-symmetry "cf_exploratory_stub_helper" "${SAT_CNF}"
  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT rc EQUAL 2)
  cf_exp_fail("relative helper path exit ${rc} != 2")
endif()
cf_exp_contains("${err}" "requires an absolute helper path" "relative helper stderr")
execute_process(
  COMMAND "${EXE}" --exploratory-symmetry "" "${SAT_CNF}"
  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT rc EQUAL 2)
  cf_exp_fail("empty helper path exit ${rc} != 2")
endif()
execute_process(
  COMMAND "${EXE}" --exploratory-report "${WORK_DIR}/orphan.json" "${SAT_CNF}"
  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT rc EQUAL 2)
  cf_exp_fail("orphan report exit ${rc} != 2")
endif()
cf_exp_contains("${err}" "--exploratory-report requires --exploratory-symmetry" "orphan report stderr")

message(STATUS "test_cf_exploratory_symmetry: PASS")
