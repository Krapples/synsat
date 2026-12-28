/* test_cs_synthesis.c - Phase 7 single-thread search library tests:
 * minimum_aig verdicts against independently simulated witnesses,
 * zero-gate shortcuts, CEGAR row/refinement policies, cardinality modes,
 * monotone basis, first-gate bounds, trace-CNF retention, symmetry scope
 * fields, conflict-budget UNKNOWN, and the native-cardinality refusal.
 * Verdicts and witness semantics are pinned; solver trajectories are not. */
#include "cs_synthesis.h"

#include <stdio.h>
#include <string.h>

static int failures = 0;

#define CHECK(cond, msg)                                        \
  do {                                                          \
    if (!(cond)) {                                              \
      printf("FAIL: %s (%s:%d)\n", (msg), __FILE__, __LINE__); \
      ++failures;                                               \
    }                                                           \
  } while (0)

static void make_tables(int n, uint64_t tt, uint64_t care, uint8_t *truth,
                        uint8_t *care_out) {
  const int rows = 1 << n;
  int row;
  if (care == 0) care = rows == 64 ? UINT64_MAX : ((1ULL << rows) - 1);
  for (row = 0; row < rows; ++row) {
    truth[row] = (uint8_t)((tt >> row) & 1u);
    care_out[row] = (uint8_t)((care >> row) & 1u);
  }
}

static void base_options(CsSearchOptions *opts) {
  cs_search_options_init(opts);
  opts->cube_workers = 0; /* explicit single-thread path */
  opts->cegar = 0;        /* deterministic full-table encoding */
}

static int satisfies_result(int n, const uint8_t *truth, const uint8_t *care,
                            const CsMinimumResult *result) {
  return cs_satisfies_aig(n, truth, care, (size_t)(1u << n), result->gates,
                          result->gate_count, result->output_node,
                          result->output_inverted, result->output_is_constant,
                          result->constant_value) == 1;
}

static int counting_callback(const CsBudgetResult *budget, double seconds,
                             void *ctx) {
  int *count = (int *)ctx;
  (void)budget;
  (void)seconds;
  *count += 1;
  return 0;
}

static int abort_callback(const CsBudgetResult *budget, double seconds,
                          void *ctx) {
  int *count = (int *)ctx;
  (void)budget;
  (void)seconds;
  *count += 1;
  return 1;
}

int main(void) {
  uint8_t truth[16];
  uint8_t care[16];
  char err[512];
  CsSearchOptions opts;
  CsMinimumResult result;
  CsBudgetResult budget;
  int rc;
  int callback_count;

  /* AND2: optimum 1 (single budget, full-table encoding). */
  make_tables(2, 0x8, 0, truth, care);
  base_options(&opts);
  rc = cs_minimum_aig(2, truth, care, 4, 1, 1, &opts, NULL, NULL, &result,
                      err, sizeof(err));
  CHECK(rc == 0, "AND2 minimum rc");
  CHECK(result.status == CS_AIG_SAT && result.steps == 1, "AND2 steps 1");
  CHECK(satisfies_result(2, truth, care, &result), "AND2 witness satisfies");
  CHECK(result.budget_count == 1, "AND2 one budget summary");
  cs_minimum_result_clear(&result);

  /* XOR2: UNSAT at 1 and 2, SAT at 3. */
  make_tables(2, 0x6, 0, truth, care);
  base_options(&opts);
  callback_count = 0;
  rc = cs_minimum_aig(2, truth, care, 4, 1, 3, &opts, counting_callback,
                      &callback_count, &result, err, sizeof(err));
  CHECK(rc == 0, "XOR2 minimum rc");
  CHECK(result.status == CS_AIG_SAT && result.steps == 3, "XOR2 steps 3");
  CHECK(satisfies_result(2, truth, care, &result), "XOR2 witness satisfies");
  CHECK(callback_count == 3, "XOR2 callback per budget");
  cs_minimum_result_clear(&result);

  /* XOR2 UNSAT within range. */
  base_options(&opts);
  rc = cs_minimum_aig(2, truth, care, 4, 1, 2, &opts, NULL, NULL, &result,
                      err, sizeof(err));
  CHECK(rc == 0 && result.status == CS_AIG_UNSAT, "XOR2 unsat range");
  CHECK(result.budget_count == 2, "XOR2 unsat budget summaries");
  cs_minimum_result_clear(&result);

  /* XOR2 through CEGAR (random rows, all-failing refinement). */
  base_options(&opts);
  opts.cegar = 1;
  opts.seed = 12345;
  rc = cs_minimum_aig(2, truth, care, 4, 1, 3, &opts, NULL, NULL, &result,
                      err, sizeof(err));
  CHECK(rc == 0 && result.status == CS_AIG_SAT && result.steps == 3,
        "XOR2 CEGAR random steps 3");
  CHECK(satisfies_result(2, truth, care, &result),
        "XOR2 CEGAR witness satisfies");
  cs_minimum_result_clear(&result);

  /* CEGAR row/refinement policy combinations all reach the same verdict. */
  {
    static const int row_policies[4] = {CS_CEGAR_ROW_RANDOM, CS_CEGAR_ROW_FIRST,
                                        CS_CEGAR_ROW_DIVERSE,
                                        CS_CEGAR_ROW_INFORMATION_GAIN};
    static const int refinements[4] = {CS_CEGAR_REFINE_SINGLE,
                                       CS_CEGAR_REFINE_BATCH,
                                       CS_CEGAR_REFINE_ALL,
                                       CS_CEGAR_REFINE_ADAPTIVE};
    int pi, ri;
    for (pi = 0; pi < 4; ++pi) {
      for (ri = 0; ri < 4; ++ri) {
        char msg[128];
        base_options(&opts);
        opts.cegar = 1;
        opts.seed = 7;
        opts.cegar_row_policy = row_policies[pi];
        opts.cegar_refinement = refinements[ri];
        opts.cegar_batch_size = 2;
        rc = cs_minimum_aig(2, truth, care, 4, 3, 3, &opts, NULL, NULL,
                            &result, err, sizeof(err));
        snprintf(msg, sizeof(msg), "XOR2 CEGAR policy row=%d refine=%d", pi,
                 ri);
        CHECK(rc == 0 && result.status == CS_AIG_SAT && result.steps == 3,
              msg);
        if (rc == 0)
          CHECK(satisfies_result(2, truth, care, &result), msg);
        cs_minimum_result_clear(&result);
      }
    }
  }

  /* Callback abort stops the search as UNKNOWN after one budget. */
  base_options(&opts);
  callback_count = 0;
  rc = cs_minimum_aig(2, truth, care, 4, 1, 3, &opts, abort_callback,
                      &callback_count, &result, err, sizeof(err));
  CHECK(rc == 0 && result.status == CS_AIG_UNKNOWN && callback_count == 1,
        "callback abort yields UNKNOWN");
  cs_minimum_result_clear(&result);

  /* Zero-gate shortcuts: constants and literals. */
  make_tables(2, 0x0, 0, truth, care); /* constant 0 */
  base_options(&opts);
  rc = cs_minimum_aig(2, truth, care, 4, 0, 0, &opts, NULL, NULL, &result,
                      err, sizeof(err));
  CHECK(rc == 0 && result.status == CS_AIG_SAT && result.steps == 0 &&
            result.output_is_constant && result.constant_value == 0,
        "zero-gate constant 0");
  CHECK(satisfies_result(2, truth, care, &result), "constant satisfies");
  cs_minimum_result_clear(&result);

  make_tables(2, 0xa, 0, truth, care); /* input 0: rows 1 and 3 */
  rc = cs_minimum_aig(2, truth, care, 4, 0, 0, &opts, NULL, NULL, &result,
                      err, sizeof(err));
  CHECK(rc == 0 && result.status == CS_AIG_SAT && result.steps == 0 &&
            !result.output_is_constant && result.output_node == 0 &&
            result.output_inverted == 0,
        "zero-gate literal in0");
  CHECK(satisfies_result(2, truth, care, &result), "literal satisfies");
  cs_minimum_result_clear(&result);

  make_tables(2, 0x5, 0, truth, care); /* inverted input 0: rows 0 and 2 */
  rc = cs_minimum_aig(2, truth, care, 4, 0, 0, &opts, NULL, NULL, &result,
                      err, sizeof(err));
  CHECK(rc == 0 && result.status == CS_AIG_SAT && result.output_node == 0 &&
            result.output_inverted == 1,
        "zero-gate inverted literal");
  cs_minimum_result_clear(&result);

  /* Conflict budget exhausts to UNKNOWN (parity3 shape from the C++ CLI
   * test): budget 4 cannot be decided with a single conflict. */
  make_tables(3, 0x96, 0, truth, care);
  base_options(&opts);
  opts.conflict_budget = 1;
  rc = cs_minimum_aig(3, truth, care, 8, 4, 6, &opts, NULL, NULL, &result,
                      err, sizeof(err));
  CHECK(rc == 0 && result.status == CS_AIG_UNKNOWN,
        "conflict budget UNKNOWN");
  cs_minimum_result_clear(&result);

  /* Cardinality modes: pairwise and hybrid reach the XOR2 witness. */
  make_tables(2, 0x6, 0, truth, care);
  base_options(&opts);
  opts.exactly_one = CS_EXACTLY_ONE_PAIRWISE;
  rc = cs_minimum_aig(2, truth, care, 4, 3, 3, &opts, NULL, NULL, &result,
                      err, sizeof(err));
  CHECK(rc == 0 && result.status == CS_AIG_SAT, "pairwise XOR2 SAT");
  CHECK(satisfies_result(2, truth, care, &result), "pairwise satisfies");
  cs_minimum_result_clear(&result);

  base_options(&opts);
  opts.exactly_one = CS_EXACTLY_ONE_HYBRID;
  opts.pairwise_threshold = 2;
  rc = cs_minimum_aig(2, truth, care, 4, 3, 3, &opts, NULL, NULL, &result,
                      err, sizeof(err));
  CHECK(rc == 0 && result.status == CS_AIG_SAT, "hybrid XOR2 SAT");
  CHECK(satisfies_result(2, truth, care, &result), "hybrid satisfies");
  cs_minimum_result_clear(&result);

  /* Native cardinality is refused, never silently replaced. */
  base_options(&opts);
  opts.exactly_one = CS_EXACTLY_ONE_NATIVE;
  rc = cs_minimum_aig(2, truth, care, 4, 3, 3, &opts, NULL, NULL, &result,
                      err, sizeof(err));
  CHECK(rc == -1, "native cardinality refused");
  CHECK(strstr(err, "native") != NULL, "native refusal message");
  cs_minimum_result_clear(&result);

  /* Operator-order / truth-table-op toggles preserve the verdict. */
  base_options(&opts);
  opts.base.operator_order_policy = 1; /* PercyAig */
  opts.truth_table_operators = 0;
  rc = cs_minimum_aig(2, truth, care, 4, 3, 3, &opts, NULL, NULL, &result,
                      err, sizeof(err));
  CHECK(rc == 0 && result.status == CS_AIG_SAT, "percy one-hot XOR2 SAT");
  CHECK(satisfies_result(2, truth, care, &result), "percy satisfies");
  cs_minimum_result_clear(&result);

  /* Monotone basis: AND2 synthesizes with AND/OR gates only; XOR2 has no
   * monotone extension and is refused. */
  make_tables(2, 0x8, 0, truth, care);
  base_options(&opts);
  opts.base.monotone = 1;
  rc = cs_minimum_aig(2, truth, care, 4, 1, 1, &opts, NULL, NULL, &result,
                      err, sizeof(err));
  CHECK(rc == 0 && result.status == CS_AIG_SAT, "monotone AND2 SAT");
  if (rc == 0 && result.gate_count == 1) {
    CHECK(result.gates[0].truth_table == 8 || result.gates[0].truth_table == 14,
          "monotone gate is AND/OR");
  }
  cs_minimum_result_clear(&result);

  make_tables(2, 0x6, 0, truth, care);
  rc = cs_minimum_aig(2, truth, care, 4, 1, 3, &opts, NULL, NULL, &result,
                      err, sizeof(err));
  CHECK(rc == -1, "monotone XOR2 refused");
  CHECK(strstr(err, "monotone") != NULL, "monotone refusal message");
  cs_minimum_result_clear(&result);

  /* First-gate bounds: verdict preserved, exclusions recorded. */
  base_options(&opts);
  opts.first_gate_bounds = 1;
  rc = cs_solve_aig_minimum_budget(2, truth, care, 4, 3, &opts, NULL, 0,
                                   &budget, err, sizeof(err));
  CHECK(rc == 0 && budget.status == CS_AIG_SAT, "first-gate XOR2 SAT");
  CHECK(budget.first_gate_bounds_seconds >= 0.0,
        "first-gate timing recorded");
  if (rc == 0) {
    CHECK(cs_satisfies_aig(2, truth, care, 4, budget.gates, budget.gate_count,
                           budget.output_node, budget.output_inverted, 0, 0) == 1,
          "first-gate witness satisfies");
  }
  cs_budget_result_clear(&budget);

  /* Trace retention: stored clauses match the reported counts and the
   * per-row offsets end at the total. */
  make_tables(2, 0x8, 0, truth, care);
  base_options(&opts);
  opts.trace_cegar_cnf = 1;
  rc = cs_solve_aig_minimum_budget(2, truth, care, 4, 1, &opts, NULL, 0,
                                   &budget, err, sizeof(err));
  CHECK(rc == 0 && budget.status == CS_AIG_SAT, "trace AND2 SAT");
  if (rc == 0) {
    CHECK(budget.cnf_count == (size_t)budget.clauses, "trace clause count");
    CHECK(budget.cegar_row_count == 3, "trace eligible rows (row 0 fixed)");
    CHECK(budget.cegar_clause_offsets[budget.cegar_row_count - 1] ==
              (size_t)budget.clauses,
          "trace final offset equals clause total");
    CHECK(budget.cegar_base_clause_count > 0 &&
              budget.cegar_base_clause_count <= budget.clauses,
          "trace base count in range");
  }
  cs_budget_result_clear(&budget);

  /* Symmetry scope ground truth on a symmetric spec. */
  base_options(&opts);
  rc = cs_solve_aig_minimum_budget(2, truth, care, 4, 1, &opts, NULL, 0,
                                   &budget, err, sizeof(err));
  CHECK(rc == 0 && budget.symmetric_input_order_applied &&
            budget.signed_symmetry_order_applied &&
            budget.symmetry_options_proved_compatible,
        "auto symmetry applied in proved scope");
  cs_budget_result_clear(&budget);

  base_options(&opts);
  opts.base.symmetric_input_order = 0;
  opts.base.signed_symmetry_order = 0;
  rc = cs_solve_aig_minimum_budget(2, truth, care, 4, 1, &opts, NULL, 0,
                                   &budget, err, sizeof(err));
  CHECK(rc == 0 && !budget.symmetric_input_order_applied &&
            !budget.signed_symmetry_order_applied,
        "symmetry orders off stays off");
  cs_budget_result_clear(&budget);

  /* Tamper control: flipping a witness gate truth bit breaks satisfaction
   * for the XOR2 witness (at least one flip must be detected). */
  make_tables(2, 0x6, 0, truth, care);
  base_options(&opts);
  rc = cs_minimum_aig(2, truth, care, 4, 3, 3, &opts, NULL, NULL, &result,
                      err, sizeof(err));
  CHECK(rc == 0 && result.status == CS_AIG_SAT, "tamper setup SAT");
  if (rc == 0 && result.gate_count > 0) {
    int detected = 0;
    size_t gi;
    for (gi = 0; gi < result.gate_count && !detected; ++gi) {
      int bit;
      for (bit = 0; bit < 4; ++bit) {
        CsGate saved = result.gates[gi];
        result.gates[gi].truth_table ^= (1 << bit);
        if (!satisfies_result(2, truth, care, &result)) detected = 1;
        result.gates[gi] = saved;
        if (detected) break;
      }
    }
    CHECK(detected, "witness tamper detected");
  }
  cs_minimum_result_clear(&result);

  if (failures) {
    printf("test_cs_synthesis: %d failure(s)\n", failures);
    return 1;
  }
  printf("test_cs_synthesis: all cases passed\n");
  return 0;
}
