/* test_cs_synthesis.c - Phase 7 single-thread search library tests:
 * minimum_aig verdicts against independently simulated witnesses,
 * zero-gate shortcuts, CEGAR row/refinement policies, cardinality modes,
 * monotone basis, first-gate bounds, trace-CNF retention, symmetry scope
 * fields, conflict-budget UNKNOWN, and the native-cardinality refusal.
 * SYN-3 adds the proof-mode sections: DRUP/LRUP (retained and formatted)
 * artifacts checked with the cfcert checkers, trust tiers, the
 * archived-floor proof bypass, and proof-option refusals.
 * Verdicts and witness semantics are pinned; solver trajectories are not. */
#include "cs_synthesis.h"

/* cfcert checker APIs for the SYN-3 proof sections. The CfCnf input
 * database is built in memory from the stored budget CNF (cf_cnf.o is
 * not linked into this test - see csynth/CMakeLists.txt). */
#include "cf_cnf.h"
#include "cf_drup.h"
#include "cf_lrup.h"
#include "cf_lrup_log.h"

#include <stdio.h>
#include <stdlib.h>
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

/* Phase 8 batch-1 zoo switches by index: 0 cofactor-reader-caps,
 * 1 residual-frontier, 2 recursive-gate-elimination (the CLI also
 * sets complexity_bounds for this flag, synthesis_cli.cpp:405-407),
 * 3 single-reader-constraints, 4 essential-input-coverage,
 * 5 signed-paths. */
static void set_zoo_flag(CsSearchOptions *opts, int idx) {
  switch (idx) {
    case 0: opts->base.cofactor_reader_caps = 1; break;
    case 1: opts->base.residual_frontier = 1; break;
    case 2:
      opts->base.recursive_gate_elimination = 1;
      opts->base.complexity_bounds = 1;
      break;
    case 3: opts->base.single_reader_constraints = 1; break;
    case 4: opts->base.essential_input_coverage = 1; break;
    default: opts->base.signed_path_constraints = 1; break;
  }
}

/* --- SYN-3 proof helpers ------------------------------------------- */

/* Build a CfCnf (checker input) from a stored budget CNF. */
static int budget_to_cf_cnf(const CsBudgetResult *budget, CfCnf *cnf) {
  size_t i;
  uint64_t total = 0, off = 0;
  memset(cnf, 0, sizeof(*cnf));
  cnf->nclauses = budget->cnf_count;
  cnf->declared_vars = budget->variables;
  for (i = 0; i < budget->cnf_count; ++i) total += budget->cnf[i].count;
  cnf->offsets =
      (uint64_t *)malloc(sizeof(uint64_t) * (budget->cnf_count + 1));
  cnf->lits = (int32_t *)malloc(sizeof(int32_t) * (total ? total : 1));
  if (!cnf->offsets || !cnf->lits) {
    free(cnf->offsets);
    free(cnf->lits);
    memset(cnf, 0, sizeof(*cnf));
    return -1;
  }
  cnf->nlits = (size_t)total;
  for (i = 0; i < budget->cnf_count; ++i) {
    cnf->offsets[i] = off;
    if (budget->cnf[i].count > 0)
      memcpy(cnf->lits + (size_t)off, budget->cnf[i].lits,
             budget->cnf[i].count * sizeof(int32_t));
    off += budget->cnf[i].count;
  }
  cnf->offsets[budget->cnf_count] = off;
  return 0;
}

static void cf_cnf_manual_free(CfCnf *cnf) {
  free(cnf->lits);
  free(cnf->offsets);
  memset(cnf, 0, sizeof(*cnf));
}

/* Scratch-file proof stream (wb+ then rewind; removed by the caller).
 * Avoids tmpfile(), which MSVC deprecates under /WX. */
static FILE *test_fopen_rw(const char *path) {
#if defined(_WIN32)
  FILE *f = NULL;
  if (fopen_s(&f, path, "wb+") != 0) return NULL;
  return f;
#else
  return fopen(path, "wb+");
#endif
}

static FILE *scratch_proof(const char *path, const char *data, size_t len) {
  FILE *f = test_fopen_rw(path);
  if (!f) return NULL;
  if (len > 0 && fwrite(data, 1, len, f) != len) {
    fclose(f);
    return NULL;
  }
  rewind(f);
  return f;
}

static int check_drup_buffer(const CsBudgetResult *budget) {
  CfCnf cnf;
  CfDrupResult r;
  FILE *f;
  int ok;
  if (budget_to_cf_cnf(budget, &cnf) != 0) return 0;
  f = scratch_proof("cs_test_drup.scratch",
                    budget->drup ? budget->drup : "", budget->drup_len);
  if (!f) {
    cf_cnf_manual_free(&cnf);
    return 0;
  }
  r = cf_check_drup(&cnf, f, CF_NO_DEADLINE);
  fclose(f);
  remove("cs_test_drup.scratch");
  ok = r.ok && r.refuted;
  cf_cnf_manual_free(&cnf);
  return ok;
}

static int check_lrup_buffer(const CsBudgetResult *budget, int binary) {
  CfCnf cnf;
  CfLrupResult r;
  FILE *f;
  int ok;
  if (budget_to_cf_cnf(budget, &cnf) != 0) return 0;
  f = scratch_proof("cs_test_lrup.scratch",
                    binary ? budget->lrup_binary : budget->lrup,
                    binary ? budget->lrup_binary_len : budget->lrup_len);
  if (!f) {
    cf_cnf_manual_free(&cnf);
    return 0;
  }
  r = binary ? cf_check_lrup_binary(&cnf, f, NULL, 0)
             : cf_check_lrup(&cnf, f, NULL, 0, CF_NO_DEADLINE);
  fclose(f);
  remove("cs_test_lrup.scratch");
  ok = r.ok && r.refuted;
  cf_cnf_manual_free(&cnf);
  return ok;
}

typedef struct {
  CfLrupLogIter iter;
} LrupSourceCtx;

static bool lrup_source_next(void *ctx, CfLrupStep *out) {
  LrupSourceCtx *c = (LrupSourceCtx *)ctx;
  return cf_lrup_log_iter_next(&c->iter, out);
}

/* Check a retained LRUP refutation in memory (steps-source checker). */
static int check_lrup_retained(const CsBudgetResult *budget) {
  CfCnf cnf;
  LrupSourceCtx ctx;
  CfLrupStepSource source;
  CfLrupResult r;
  int ok;
  if (!budget->lrup_steps) return 0;
  if (budget_to_cf_cnf(budget, &cnf) != 0) return 0;
  cf_lrup_log_iter_init(&ctx.iter, (const CfLrupLog *)budget->lrup_steps);
  source.ctx = &ctx;
  source.next = lrup_source_next;
  r = cf_check_lrup_steps_source(&cnf, source, NULL, 0, NULL, 0,
                                 CF_NO_DEADLINE);
  cf_lrup_log_iter_free(&ctx.iter);
  ok = r.ok && r.refuted;
  cf_cnf_manual_free(&cnf);
  return ok;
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

  /* --- SYN-3 proof modes: DRUP/LRUP artifacts checked by cfcert --- */
  make_tables(2, 0x6, 0, truth, care); /* XOR2: UNSAT at k=1,2 */

  /* DRUP formatted proof at an UNSAT budget checks forward. */
  base_options(&opts);
  opts.produce_proof = 1;
  rc = cs_solve_aig_minimum_budget(2, truth, care, 4, 1, &opts, NULL, 0,
                                   &budget, err, sizeof(err));
  CHECK(rc == 0 && budget.status == CS_AIG_UNSAT, "DRUP budget UNSAT");
  if (rc == 0) {
    CHECK(budget.cnf_count == (size_t)budget.clauses && budget.clauses > 0,
          "DRUP budget CNF retained");
    CHECK(budget.drup != NULL && budget.drup_len > 0, "DRUP text present");
    CHECK(check_drup_buffer(&budget), "DRUP proof checks (forward)");
    CHECK(!budget.lrup_steps, "DRUP mode retains no LRUP steps");
    CHECK(budget.proof_format_seconds == 0.0,
          "format seconds zero without proof-timing");
    CHECK(cs_search_budget_trust_tier(budget.status, 1) ==
              CS_TRUST_PROOF_BACKED,
          "UNSAT proof budget tier proof-backed");
  }
  cs_budget_result_clear(&budget);

  /* DRUP on a SAT budget: no proof text. */
  base_options(&opts);
  opts.produce_proof = 1;
  rc = cs_solve_aig_minimum_budget(2, truth, care, 4, 3, &opts, NULL, 0,
                                   &budget, err, sizeof(err));
  CHECK(rc == 0 && budget.status == CS_AIG_SAT, "DRUP SAT budget");
  if (rc == 0) CHECK(budget.drup_len == 0, "SAT budget has empty DRUP");
  cs_budget_result_clear(&budget);

  /* LRUP retained steps: in-memory steps-source check + binary stream
   * checked by the binary checker. */
  base_options(&opts);
  opts.produce_proof = 1;
  opts.lrup_proof = 1;
  opts.lrup_retain_steps = 1;
  rc = cs_solve_aig_minimum_budget(2, truth, care, 4, 2, &opts, NULL, 0,
                                   &budget, err, sizeof(err));
  CHECK(rc == 0 && budget.status == CS_AIG_UNSAT, "LRUP retained UNSAT");
  if (rc == 0) {
    FILE *f;
    CfCnf cnf;
    CfLrupResult lr;
    CHECK(budget.lrup_steps != NULL, "retained LRUP steps present");
    CHECK(check_lrup_retained(&budget), "retained LRUP steps check");
    f = test_fopen_rw("cs_test_lratb.scratch");
    CHECK(f != NULL, "binary scratch opens");
    if (f) {
      char werr[256];
      werr[0] = '\0';
      CHECK(cs_budget_lrup_write_binary(&budget, f, werr, sizeof(werr)) == 0,
            "retained LRUP binary write");
      rewind(f);
      CHECK(budget_to_cf_cnf(&budget, &cnf) == 0, "binary check CNF build");
      lr = cf_check_lrup_binary(&cnf, f, NULL, 0);
      CHECK(lr.ok && lr.refuted, "retained LRUP binary checks");
      cf_cnf_manual_free(&cnf);
      fclose(f);
      remove("cs_test_lratb.scratch");
    }
    f = test_fopen_rw("cs_test_lrat.scratch");
    CHECK(f != NULL, "text scratch opens");
    if (f) {
      char werr[256];
      werr[0] = '\0';
      CHECK(cs_budget_lrup_write_text(&budget, f, werr, sizeof(werr)) == 0,
            "retained LRUP text write");
      rewind(f);
      CHECK(budget_to_cf_cnf(&budget, &cnf) == 0, "text check CNF build");
      lr = cf_check_lrup(&cnf, f, NULL, 0, CF_NO_DEADLINE);
      CHECK(lr.ok && lr.refuted, "retained LRUP text checks");
      cf_cnf_manual_free(&cnf);
      fclose(f);
      remove("cs_test_lrat.scratch");
    }
  }
  cs_budget_result_clear(&budget);

  /* LRUP formatted (non-retained) text and binary buffers check. */
  base_options(&opts);
  opts.produce_proof = 1;
  opts.lrup_proof = 1;
  rc = cs_solve_aig_minimum_budget(2, truth, care, 4, 1, &opts, NULL, 0,
                                   &budget, err, sizeof(err));
  CHECK(rc == 0 && budget.status == CS_AIG_UNSAT && budget.lrup_len > 0 &&
            !budget.lrup_steps,
        "LRUP text formatted");
  if (rc == 0) CHECK(check_lrup_buffer(&budget, 0), "LRUP text checks");
  cs_budget_result_clear(&budget);

  base_options(&opts);
  opts.produce_proof = 1;
  opts.lrup_proof = 1;
  opts.lrup_binary_proof = 1;
  rc = cs_solve_aig_minimum_budget(2, truth, care, 4, 1, &opts, NULL, 0,
                                   &budget, err, sizeof(err));
  CHECK(rc == 0 && budget.status == CS_AIG_UNSAT &&
            budget.lrup_binary_len > 0 && !budget.lrup_steps,
        "LRUP binary formatted");
  if (rc == 0) CHECK(check_lrup_buffer(&budget, 1), "LRUP binary checks");
  cs_budget_result_clear(&budget);

  /* Trust tiers with proof recording (synth_*_trust_tier mirrors). */
  CHECK(cs_search_budget_trust_tier(CS_AIG_UNSAT, 0) ==
            CS_TRUST_SEARCH_CONDITIONAL,
        "UNSAT budget tier search-conditional without proof");
  CHECK(cs_search_budget_trust_tier(CS_AIG_SAT, 0) == CS_TRUST_PROOF_BACKED,
        "SAT budget tier proof-backed");
  CHECK(cs_search_minimum_trust_tier(CS_AIG_UNSAT, 1, 1) ==
            CS_TRUST_PROOF_BACKED,
        "minimum proof tier ignores archived downgrade");
  CHECK(cs_search_minimum_trust_tier(CS_AIG_UNSAT, 0, 1) ==
            CS_TRUST_BOUND_CONDITIONAL,
        "minimum archived tier bound-conditional without proof");

  /* Proof mode bypasses the archived/heuristic floor: XOR2 budgets
   * 1..3 are all searched even though the mathematical floor is 3. */
  base_options(&opts);
  opts.base.trust_archived_bounds = 1;
  opts.produce_proof = 1;
  callback_count = 0;
  rc = cs_minimum_aig(2, truth, care, 4, 1, 3, &opts, counting_callback,
                      &callback_count, &result, err, sizeof(err));
  CHECK(rc == 0 && result.status == CS_AIG_SAT && result.steps == 3,
        "proof archived bypass SAT");
  CHECK(callback_count == 3, "proof mode searches every budget from start");
  cs_minimum_result_clear(&result);

  /* Proof-option refusals (never silently accepted/or faked). */
  base_options(&opts);
  opts.produce_proof = 1;
  opts.lrup_binary_proof = 1; /* binary without LRUP logging */
  rc = cs_minimum_aig(2, truth, care, 4, 1, 1, &opts, NULL, NULL, &result,
                      err, sizeof(err));
  CHECK(rc == -1 && strstr(err, "binary LRUP") != NULL,
        "binary without LRUP refused");
  cs_minimum_result_clear(&result);

  base_options(&opts);
  opts.lrup_proof = 1; /* LRUP without proof generation */
  rc = cs_minimum_aig(2, truth, care, 4, 1, 1, &opts, NULL, NULL, &result,
                      err, sizeof(err));
  CHECK(rc == -1 && strstr(err, "LRUP requires proof") != NULL,
        "LRUP without produce refused");
  cs_minimum_result_clear(&result);

  base_options(&opts);
  opts.produce_proof = 1;
  opts.first_gate_bounds = 1;
  rc = cs_minimum_aig(2, truth, care, 4, 1, 1, &opts, NULL, NULL, &result,
                      err, sizeof(err));
  CHECK(rc == -1 && strstr(err, "first-gate bounds") != NULL,
        "first-gate bounds with proof refused");
  cs_minimum_result_clear(&result);

  make_tables(2, 0x8, 0, truth, care);
  base_options(&opts);
  opts.produce_proof = 1;
  opts.base.monotone = 1;
  opts.base.symmetric_input_order = 1; /* forced outside proved scope */
  rc = cs_minimum_aig(2, truth, care, 4, 1, 1, &opts, NULL, NULL, &result,
                      err, sizeof(err));
  CHECK(rc == -1 && strstr(err, "symvar proof scope") != NULL,
        "proof scope symvar+monotone refused");
  cs_minimum_result_clear(&result);

  /* --- Phase 8 batch-1 encoder zoo -----------------------------------
   * Ports: test_solver_options.cpp monotone+recursive rejection
   * (lines 277-279, generalized to every batch-1 flag here);
   * test_synthesis_options.cpp symmetry-scope pins (lines 460-471,
   * 537-541, 553-564). Per-flag verdict/witness pins and exact
   * trace-CNF variable/clause counts for XOR3 at k=6 were derived
   * from the C++ synsat_synth oracle (zoo1 oracle battery; the C
   * trace files are byte-identical there). */
  {
    static const char *const zoo_names[6] = {
        "cofactor-reader-caps", "residual-frontier",
        "recursive-gate-elimination", "single-reader-constraints",
        "essential-input-coverage", "signed-paths"};
    /* XOR3 k=6 oracle variable/clause counts per flag. */
    static const int zoo_vars[6] = {238, 238, 220, 238, 220, 424};
    static const int zoo_clauses[6] = {3581, 3623, 3479, 3614, 3482, 4263};
    int zi;
    for (zi = 0; zi < 6; ++zi) {
      char msg[160];
      /* Minimum verdict + simulated witness (XOR3 optimum is 6). */
      make_tables(3, 0x96, 0, truth, care);
      base_options(&opts);
      set_zoo_flag(&opts, zi);
      snprintf(msg, sizeof(msg), "zoo %s XOR3 minimum", zoo_names[zi]);
      rc = cs_minimum_aig(3, truth, care, 8, 1, 6, &opts, NULL, NULL,
                          &result, err, sizeof(err));
      CHECK(rc == 0 && result.status == CS_AIG_SAT && result.steps == 6, msg);
      if (rc == 0) CHECK(satisfies_result(3, truth, care, &result), msg);
      cs_minimum_result_clear(&result);
      /* Exact encoding identity at the SAT budget (trace retention). */
      base_options(&opts);
      set_zoo_flag(&opts, zi);
      opts.trace_cegar_cnf = 1;
      snprintf(msg, sizeof(msg), "zoo %s XOR3 k6 encoding pin", zoo_names[zi]);
      rc = cs_solve_aig_minimum_budget(3, truth, care, 8, 6, &opts, NULL, 0,
                                       &budget, err, sizeof(err));
      CHECK(rc == 0 && budget.status == CS_AIG_SAT, msg);
      if (rc == 0) {
        CHECK(budget.variables == zoo_vars[zi], msg);
        CHECK(budget.clauses == zoo_clauses[zi], msg);
        CHECK(budget.cnf_count == (size_t)budget.clauses, msg);
        CHECK(!budget.symmetric_input_order_applied &&
                  !budget.signed_symmetry_order_applied &&
                  !budget.symmetry_options_proved_compatible,
              msg);
        CHECK(cs_satisfies_aig(3, truth, care, 8, budget.gates,
                               budget.gate_count, budget.output_node,
                               budget.output_inverted, 0, 0) == 1,
              msg);
      }
      cs_budget_result_clear(&budget);
      /* Scope predicate (test_synthesis_options outside pins). */
      base_options(&opts);
      set_zoo_flag(&opts, zi);
      snprintf(msg, sizeof(msg), "zoo %s outside proved scope", zoo_names[zi]);
      CHECK(!cs_symmetry_options_proved_compatible(&opts.base), msg);
      /* Monotone combination refused (test_solver_options pin). */
      make_tables(2, 0x8, 0, truth, care);
      base_options(&opts);
      opts.base.monotone = 1;
      set_zoo_flag(&opts, zi);
      snprintf(msg, sizeof(msg), "zoo %s with monotone refused", zoo_names[zi]);
      rc = cs_minimum_aig(2, truth, care, 4, 1, 1, &opts, NULL, NULL, &result,
                          err, sizeof(err));
      CHECK(rc == -1 && strstr(err, "monotone combines") != NULL, msg);
      cs_minimum_result_clear(&result);
      /* Forced symvar in proof mode with a zoo flag refused. */
      base_options(&opts);
      set_zoo_flag(&opts, zi);
      opts.produce_proof = 1;
      opts.base.symmetric_input_order = 1;
      snprintf(msg, sizeof(msg), "zoo %s proof scope refused", zoo_names[zi]);
      rc = cs_minimum_aig(2, truth, care, 4, 1, 1, &opts, NULL, NULL, &result,
                          err, sizeof(err));
      CHECK(rc == -1 && strstr(err, "symvar proof scope") != NULL, msg);
      cs_minimum_result_clear(&result);
    }

    /* Tuning parameters alone enable no restriction
     * (test_synthesis_options "inside" pin): scope stays proved and
     * the defaults are slack 2 / reader subsets 1. */
    base_options(&opts);
    CHECK(opts.elimination_max_slack == 2 && opts.max_reader_subset_size == 1,
          "zoo tuning defaults");
    opts.elimination_max_slack = 5;
    opts.max_reader_subset_size = 3;
    CHECK(cs_symmetry_options_proved_compatible(&opts.base),
          "zoo tuning parameters alone inside proved scope");

    /* Forced-residual scope reporting (test_synthesis_options
     * lines 553-564): symgroup forced on, residual on. */
    base_options(&opts);
    opts.base.signed_symmetry_order = 1;
    opts.base.residual_frontier = 1;
    {
      const CsSymmetryScope scope = cs_synth_symmetry_scope(&opts.base, 0);
      CHECK(!scope.symmetric_input_order_applied &&
                scope.signed_symmetry_order_applied &&
                !scope.options_proved_compatible,
            "forced symgroup+residual scope applied flags");
      CHECK(strcmp(cs_synth_symmetry_scope_name(&scope), "unproved") == 0,
            "forced symgroup+residual scope name");
    }

    /* Signed-reconvergence scope pin (test_solver_options.cpp
     * lines 287-295): forced symgroup in proof mode is refused when
     * signed-reconvergence no-reapplication is on (still a refused
     * flag here; the certified-scope gate fires first, as in C++),
     * and clearing it restores the proved-compatible predicate. */
    make_tables(2, 0x8, 0, truth, care);
    base_options(&opts);
    opts.produce_proof = 1;
    opts.base.signed_symmetry_order = 1;
    opts.base.signed_reconvergence_no_reapplication = 1;
    rc = cs_minimum_aig(2, truth, care, 4, 1, 1, &opts, NULL, NULL, &result,
                        err, sizeof(err));
    CHECK(rc == -1 && strstr(err, "symvar proof scope") != NULL,
          "signed-reconvergence proof scope refused");
    cs_minimum_result_clear(&result);
    CHECK(!cs_symmetry_options_proved_compatible(&opts.base),
          "signed-reconvergence outside proved scope");
    opts.base.signed_reconvergence_no_reapplication = 0;
    CHECK(cs_symmetry_options_proved_compatible(&opts.base),
          "signed-reconvergence cleared inside proved scope");

    /* Slack variants: slack 5 widens recursive elimination on XOR3
     * k=6 (oracle pin 478/5801); slack 0 matches the default-slack
     * recursive encoding (220/3479). */
    make_tables(3, 0x96, 0, truth, care);
    base_options(&opts);
    set_zoo_flag(&opts, 2);
    opts.elimination_max_slack = 5;
    opts.trace_cegar_cnf = 1;
    rc = cs_solve_aig_minimum_budget(3, truth, care, 8, 6, &opts, NULL, 0,
                                     &budget, err, sizeof(err));
    CHECK(rc == 0 && budget.variables == 478 && budget.clauses == 5801,
          "recursive slack5 XOR3 k6 pin");
    cs_budget_result_clear(&budget);

    base_options(&opts);
    set_zoo_flag(&opts, 2);
    opts.elimination_max_slack = 0;
    opts.trace_cegar_cnf = 1;
    rc = cs_solve_aig_minimum_budget(3, truth, care, 8, 6, &opts, NULL, 0,
                                     &budget, err, sizeof(err));
    CHECK(rc == 0 && budget.variables == 220 && budget.clauses == 3479,
          "recursive slack0 XOR3 k6 pin");
    cs_budget_result_clear(&budget);

    /* Reader-subset variants on AND4 k=3 (oracle pins 143/1766). */
    make_tables(4, 0x8000, 0, truth, care);
    base_options(&opts);
    set_zoo_flag(&opts, 0);
    opts.max_reader_subset_size = 3;
    opts.trace_cegar_cnf = 1;
    rc = cs_solve_aig_minimum_budget(4, truth, care, 16, 3, &opts, NULL, 0,
                                     &budget, err, sizeof(err));
    CHECK(rc == 0 && budget.status == CS_AIG_SAT && budget.variables == 143 &&
              budget.clauses == 1766,
          "cofactor subsets3 AND4 k3 pin");
    if (rc == 0)
      CHECK(cs_satisfies_aig(4, truth, care, 16, budget.gates,
                             budget.gate_count, budget.output_node,
                             budget.output_inverted, 0, 0) == 1,
            "cofactor subsets3 AND4 witness");
    cs_budget_result_clear(&budget);

    base_options(&opts);
    set_zoo_flag(&opts, 1);
    opts.max_reader_subset_size = 2;
    opts.trace_cegar_cnf = 1;
    rc = cs_solve_aig_minimum_budget(4, truth, care, 16, 3, &opts, NULL, 0,
                                     &budget, err, sizeof(err));
    CHECK(rc == 0 && budget.status == CS_AIG_SAT && budget.variables == 143 &&
              budget.clauses == 1766,
          "residual subsets2 AND4 k3 pin");
    cs_budget_result_clear(&budget);

    /* All six flags together on AND4 k=3 (oracle pin 375/3200). */
    base_options(&opts);
    for (zi = 0; zi < 6; ++zi) set_zoo_flag(&opts, zi);
    opts.max_reader_subset_size = 2;
    opts.trace_cegar_cnf = 1;
    rc = cs_solve_aig_minimum_budget(4, truth, care, 16, 3, &opts, NULL, 0,
                                     &budget, err, sizeof(err));
    CHECK(rc == 0 && budget.status == CS_AIG_SAT && budget.variables == 375 &&
              budget.clauses == 3200,
          "zoo combo AND4 k3 pin");
    if (rc == 0)
      CHECK(cs_satisfies_aig(4, truth, care, 16, budget.gates,
                             budget.gate_count, budget.output_node,
                             budget.output_inverted, 0, 0) == 1,
            "zoo combo AND4 witness");
    cs_budget_result_clear(&budget);

    /* Signed-paths with no binate input adds no clauses: AND3 k=2
     * encoding is the default encoding (oracle pin 36/220). */
    make_tables(3, 0x80, 0, truth, care);
    base_options(&opts);
    set_zoo_flag(&opts, 5);
    opts.trace_cegar_cnf = 1;
    rc = cs_solve_aig_minimum_budget(3, truth, care, 8, 2, &opts, NULL, 0,
                                     &budget, err, sizeof(err));
    CHECK(rc == 0 && budget.status == CS_AIG_SAT && budget.variables == 36 &&
              budget.clauses == 220,
          "signed-paths no-binate AND3 pin");
    cs_budget_result_clear(&budget);
  }

  if (failures) {
    printf("test_cs_synthesis: %d failure(s)\n", failures);
    return 1;
  }
  printf("test_cs_synthesis: all cases passed\n");
  return 0;
}
