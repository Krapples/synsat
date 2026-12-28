/* test_cf_lp_guide.c - Phase 9 LP-guide unit tests. Upstream has
 * no dedicated C++ test_lp_guide target (lp_guide.hpp is only
 * listed by the consumer-header test), so the intent is pinned
 * from the implementation contract in cdcl/lp_guide.{hpp,cpp} +
 * certificates/farkas.cpp extract_lp_template_rows:
 *  - hand optima: the pair-triangle LP with unique optimum
 *    x* = 1/2 everywhere (fractional_count == vars, phases all
 *    +1), a single ALO row reaching the sum==1 optimum, and
 *    PHP(3,2)'s template LP as an infeasible_float instance;
 *  - infeasible_float and every abstain reason reachable from the
 *    extraction/simplex caps used here;
 *  - determinism (same pivots/values on recompute);
 *  - solver integration: random small CNFs solve to the brute
 *    force verdict with LP phases applied (and unguided), SAT
 *    models verified clause by clause;
 *  - SYNSAT_LP_GUIDE env-value parse (exactly "1" enables). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cf_binary_factor.h"
#include "cf_lp_guide.h"
#include "cf_solver.h"

static int checks = 0;
static int fails = 0;
#define CHECK(cond, ...)                                                     \
  do {                                                                       \
    ++checks;                                                                \
    if (!(cond)) {                                                           \
      ++fails;                                                               \
      printf("  FAIL line %d: ", __LINE__);                                  \
      printf(__VA_ARGS__);                                                   \
      putchar('\n');                                                         \
    }                                                                        \
  } while (0)

static bool approx(double a, double b, double eps) {
  double d = a > b ? a - b : b - a;
  return d <= eps;
}

static void push(CfCnfFormula* f, const int32_t* lits, size_t n) {
  CHECK(cf_cnf_formula_push(f, lits, n), "formula push");
}
#define PUSH2(f, a, b) \
  do { \
    const int32_t l_[2] = {(a), (b)}; \
    push((f), l_, 2); \
  } while (0)
#define PUSH3(f, a, b, c) \
  do { \
    const int32_t l_[3] = {(a), (b), (c)}; \
    push((f), l_, 3); \
  } while (0)

static int32_t max_var_of(const CfCnfFormula* f) {
  return cf_cnf_max_variable(f);
}

static bool brute_sat(const CfCnfFormula* f) {
  int32_t vars = max_var_of(f);
  uint64_t total, mask;
  size_t i, j;
  if (vars > 20) return false;
  total = 1ULL << (unsigned)vars;
  for (mask = 0; mask < total; mask++) {
    bool all = true;
    for (i = 0; i < f->len; i++) {
      bool hit = false;
      for (j = 0; j < f->clauses[i].len; j++) {
        int32_t lit = f->clauses[i].data[j];
        int32_t var = lit < 0 ? -lit : lit;
        bool value = ((mask >> (unsigned)(var - 1)) & 1ULL) != 0;
        if (value == (lit > 0)) {
          hit = true;
          break;
        }
      }
      if (!hit) {
        all = false;
        break;
      }
    }
    if (all) return true;
  }
  return false;
}

/* PHP(pigeons, holes): x(p,h) = p*holes + h + 1. */
static void build_php(CfCnfFormula* f, int pigeons, int holes) {
  int p, h, p2;
  for (p = 0; p < pigeons; p++) {
    int32_t buf[64];
    int k;
    for (k = 0; k < holes; k++) buf[k] = p * holes + k + 1;
    CHECK(cf_cnf_formula_push(f, buf, (size_t)holes), "php alo");
  }
  for (h = 0; h < holes; h++) {
    for (p = 0; p < pigeons; p++) {
      for (p2 = p + 1; p2 < pigeons; p2++) {
        PUSH2(f, -(p * holes + h + 1), -(p2 * holes + h + 1));
      }
    }
  }
}

static int solve_with_phases(const CfCnfFormula* f, const CfLpGuideResult* lp,
                             int32_t declared, bool* model_ok) {
  CfSolver* s = cf_new();
  CfOptions o = cf_options_library_default();
  int result = CF_RESULT_UNKNOWN;
  size_t i, mlen = 0;
  const int32_t* model;
  int32_t top = declared > max_var_of(f) ? declared : max_var_of(f);
  *model_ok = false;
  CHECK(s != NULL, "cf_new");
  if (s == NULL) return result;
  CHECK(cf_configure(s, &o) == CF_OK, "cf_configure");
  if (top > 0) CHECK(cf_ensure_variable(s, top, true) == CF_OK, "ensure");
  for (i = 0; i < f->len; i++) {
    int r = cf_add_clause(s, f->clauses[i].data, f->clauses[i].len);
    CHECK(r >= 0, "add_clause r=%d", r);
  }
  if (lp != NULL && lp->engaged) {
    CHECK(cf_set_initial_phases(s, lp->phases.data, lp->phases.len) == CF_OK,
          "set_initial_phases from LP");
  }
  result = cf_solve(s);
  if (result == CF_RESULT_SAT) {
    bool ok = true;
    size_t ci, cj;
    model = cf_model(s, &mlen);
    for (ci = 0; ci < f->len && ok; ci++) {
      bool hit = false;
      for (cj = 0; cj < f->clauses[ci].len; cj++) {
        int32_t lit = f->clauses[ci].data[cj];
        int32_t var = lit < 0 ? -lit : lit;
        int32_t assigned = (var >= 1 && (size_t)(var - 1) < mlen)
                               ? model[var - 1]
                               : 0;
        if ((lit > 0 && assigned > 0) || (lit < 0 && assigned < 0)) {
          hit = true;
          break;
        }
      }
      if (!hit) ok = false;
    }
    *model_ok = ok;
  }
  cf_free(s);
  return result;
}

static void test_env_parse(void) {
  printf("test_env_parse\n");
  CHECK(cf_lp_guide_env_enabled("1"), "\"1\" enables");
  CHECK(!cf_lp_guide_env_enabled("0"), "\"0\" disables");
  CHECK(!cf_lp_guide_env_enabled(""), "empty disables");
  CHECK(!cf_lp_guide_env_enabled(NULL), "unset (NULL) disables");
  CHECK(!cf_lp_guide_env_enabled("true"), "\"true\" disables");
  CHECK(!cf_lp_guide_env_enabled("01"), "\"01\" disables");
  CHECK(!cf_lp_guide_env_enabled(" 1"), "\" 1\" disables");
  CHECK(!cf_lp_guide_env_enabled("1 "), "\"1 \" disables");
  CHECK(!cf_lp_guide_env_enabled("yes"), "\"yes\" disables");
  CHECK(!cf_lp_guide_env_enabled("-1"), "\"-1\" disables");
}

static void test_php32_feasible(void) {
  /* The pair-triangle LP: pair sums >= 1 (three ALO rows over
   * {1,2},{1,3},{2,3}; no AMO rows), phase II minimizes sum x.
   * The unique optimum is x* = (1/2,1/2,1/2) (sum 3/2), so every
   * phase rounds to +1 and fractional_count == vars. (PHP(3,2)'s
   * template LP is by contrast infeasible_float -- see
   * test_solver_php32.) */
  CfCnfFormula f;
  CfLpGuideResult lp;
  size_t i;
  printf("test_triangle_fractional\n");
  cf_cnf_formula_init(&f);
  PUSH2(&f, 1, 2);
  PUSH2(&f, 1, 3);
  PUSH2(&f, 2, 3);
  cf_lp_guide_result_init(&lp);
  CHECK(cf_compute_lp_guidance(&f, NULL, &lp), "compute triangle");
  CHECK(lp.attempted, "attempted");
  CHECK(lp.feasible && lp.engaged, "triangle engaged");
  CHECK(strcmp(lp.status, "feasible") == 0, "status feasible (%s)", lp.status);
  CHECK(strcmp(lp.reason, "ok") == 0, "reason ok (%s)", lp.reason);
  CHECK(lp.vars == 3, "vars=3 (%zu)", lp.vars);
  CHECK(lp.template_rows == 3, "template_rows=3 (%zu)", lp.template_rows);
  CHECK(lp.total_rows == 6, "total_rows=6 (%zu)", lp.total_rows);
  CHECK(lp.alo_rows == 3 && lp.amo_rows == 0, "alo/amo rows (%zu/%zu)",
        lp.alo_rows, lp.amo_rows);
  CHECK(lp.phases_applied == 3, "phases_applied=3 (%zu)", lp.phases_applied);
  CHECK(lp.fractional_count == 3, "fractional=3 (%zu)", lp.fractional_count);
  CHECK(lp.values.len == 3 && lp.lp_vars.len == 3 && lp.phases.len == 3,
        "output widths");
  if (lp.values.len == 3 && lp.phases.len == 3) {
    for (i = 0; i < 3; i++) {
      CHECK(approx(lp.values.data[i], 0.5, 1e-9), "x[%zu]=0.5 (%g)", i,
            lp.values.data[i]);
      CHECK(lp.lp_vars.data[i] == (int32_t)(i + 1), "lp_vars[%zu]", i);
      CHECK(lp.phases.data[i] == 1, "phase[%zu]=+1", i);
    }
  }
  CHECK(lp.pivots > 0, "pivots>0 (%zu)", lp.pivots);
  cf_lp_guide_result_free(&lp);
  cf_cnf_formula_free(&f);
}

static void test_php32_determinism(void) {
  CfCnfFormula f;
  CfLpGuideResult a, b;
  printf("test_php32_determinism\n");
  cf_cnf_formula_init(&f);
  PUSH2(&f, 1, 2);
  PUSH2(&f, 1, 3);
  PUSH2(&f, 2, 3);
  cf_lp_guide_result_init(&a);
  cf_lp_guide_result_init(&b);
  CHECK(cf_compute_lp_guidance(&f, NULL, &a), "compute a");
  CHECK(cf_compute_lp_guidance(&f, NULL, &b), "compute b");
  CHECK(a.pivots == b.pivots, "pivots equal (%zu vs %zu)", a.pivots, b.pivots);
  CHECK(a.values.len == b.values.len &&
            memcmp(a.values.data, b.values.data,
                   a.values.len * sizeof(double)) == 0,
        "values bit-identical");
  CHECK(a.phases.len == b.phases.len &&
            memcmp(a.phases.data, b.phases.data, a.phases.len) == 0,
        "phases identical");
  cf_lp_guide_result_free(&a);
  cf_lp_guide_result_free(&b);
  cf_cnf_formula_free(&f);
}

static void test_single_alo(void) {
  CfCnfFormula f;
  CfLpGuideResult lp;
  printf("test_single_alo\n");
  cf_cnf_formula_init(&f);
  PUSH2(&f, 1, 2);
  cf_lp_guide_result_init(&lp);
  CHECK(cf_compute_lp_guidance(&f, NULL, &lp), "compute single alo");
  CHECK(lp.engaged, "engaged (%s/%s)", lp.status, lp.reason);
  CHECK(lp.vars == 2 && lp.template_rows == 1 && lp.total_rows == 3,
        "shape vars/template/total (%zu/%zu/%zu)", lp.vars,
        lp.template_rows, lp.total_rows);
  CHECK(lp.values.len == 2, "two values");
  CHECK(approx(lp.values.data[0] + lp.values.data[1], 1.0, 1e-9),
        "phase-II optimum sum==1 (%g)", lp.values.data[0] + lp.values.data[1]);
  CHECK(lp.values.data[0] >= -1e-12 && lp.values.data[0] <= 1.0 + 1e-12 &&
            lp.values.data[1] >= -1e-12 && lp.values.data[1] <= 1.0 + 1e-12,
        "values in box");
  CHECK(lp.phases.len == 2, "dense phases len 2");
  CHECK(lp.phases.data[0] == (lp.values.data[0] >= 0.5 ? 1 : -1) &&
            lp.phases.data[1] == (lp.values.data[1] >= 0.5 ? 1 : -1),
        "phases match rounding rule");
  cf_lp_guide_result_free(&lp);
  cf_cnf_formula_free(&f);
}

static void test_infeasible_float(void) {
  CfCnfFormula f;
  CfLpGuideResult lp;
  printf("test_infeasible_float\n");
  cf_cnf_formula_init(&f);
  PUSH2(&f, 1, 2);
  PUSH2(&f, 3, 4);
  PUSH2(&f, -1, -2);
  PUSH2(&f, -1, -3);
  PUSH2(&f, -1, -4);
  PUSH2(&f, -2, -3);
  PUSH2(&f, -2, -4);
  PUSH2(&f, -3, -4);
  cf_lp_guide_result_init(&lp);
  CHECK(cf_compute_lp_guidance(&f, NULL, &lp), "compute infeasible");
  CHECK(!lp.feasible && !lp.engaged, "not engaged");
  CHECK(strcmp(lp.status, "infeasible_float") == 0, "status (%s)", lp.status);
  CHECK(strncmp(lp.reason, "lp_infeasible_float_obj=", 24) == 0,
        "reason prefix (%s)", lp.reason);
  CHECK(lp.vars == 4, "vars=4 (%zu)", lp.vars);
  CHECK(lp.template_rows == 3, "template=3 (%zu)", lp.template_rows);
  CHECK(lp.phases_applied == 0 && lp.phases.len == 0, "no phases");
  cf_lp_guide_result_free(&lp);
  cf_cnf_formula_free(&f);
}

static void test_abstains(void) {
  CfLpGuideResult lp;
  printf("test_abstains\n");
  /* empty CNF */
  {
    CfCnfFormula f;
    cf_cnf_formula_init(&f);
    cf_lp_guide_result_init(&lp);
    CHECK(cf_compute_lp_guidance(&f, NULL, &lp), "compute empty");
    CHECK(strcmp(lp.status, "abstain") == 0 &&
              strcmp(lp.reason, "lp_empty_cnf") == 0,
          "empty cnf abstain (%s/%s)", lp.status, lp.reason);
    CHECK(lp.vars == 0 && !lp.engaged, "empty vars");
    cf_lp_guide_result_free(&lp);
    cf_cnf_formula_free(&f);
  }
  /* only an empty clause: no primary family */
  {
    CfCnfFormula f;
    cf_cnf_formula_init(&f);
    push(&f, NULL, 0);
    cf_lp_guide_result_init(&lp);
    CHECK(cf_compute_lp_guidance(&f, NULL, &lp), "compute empty clause");
    CHECK(strcmp(lp.reason, "lp_no_primary_family") == 0,
          "no primary (%s)", lp.reason);
    cf_lp_guide_result_free(&lp);
    cf_cnf_formula_free(&f);
  }
  /* repeated variable in the primary group */
  {
    CfCnfFormula f;
    cf_cnf_formula_init(&f);
    PUSH3(&f, 1, 1, 2);
    cf_lp_guide_result_init(&lp);
    CHECK(cf_compute_lp_guidance(&f, NULL, &lp), "compute repeated");
    CHECK(strcmp(lp.reason, "lp_alo_repeated_variable") == 0,
          "repeated (%s)", lp.reason);
    cf_lp_guide_result_free(&lp);
    cf_cnf_formula_free(&f);
  }
  /* extraction cap_vars: PHP32 with max_vars=2 */
  {
    CfCnfFormula f;
    CfLpGuideLimits limits = cf_lp_guide_limits_default();
    cf_cnf_formula_init(&f);
    build_php(&f, 3, 2);
    limits.max_vars = 2;
    cf_lp_guide_result_init(&lp);
    CHECK(cf_compute_lp_guidance(&f, &limits, &lp), "compute cap_vars");
    CHECK(strcmp(lp.reason, "cap_vars") == 0, "cap_vars (%s)", lp.reason);
    CHECK(lp.vars == 6, "cap_vars keeps union count (%zu)", lp.vars);
    CHECK(lp.alo_rows == 3 && lp.amo_rows == 0, "cap_vars rows (%zu/%zu)",
          lp.alo_rows, lp.amo_rows);
    cf_lp_guide_result_free(&lp);
    cf_cnf_formula_free(&f);
  }
  /* extraction cap_rows: PHP32 with max_template_rows=2 */
  {
    CfCnfFormula f;
    CfLpGuideLimits limits = cf_lp_guide_limits_default();
    cf_cnf_formula_init(&f);
    build_php(&f, 3, 2);
    limits.max_template_rows = 2;
    cf_lp_guide_result_init(&lp);
    CHECK(cf_compute_lp_guidance(&f, &limits, &lp), "compute cap_rows");
    CHECK(strcmp(lp.reason, "cap_rows") == 0, "cap_rows (%s)", lp.reason);
    cf_lp_guide_result_free(&lp);
    cf_cnf_formula_free(&f);
  }
  /* tableau cell cap */
  {
    CfCnfFormula f;
    CfLpGuideLimits limits = cf_lp_guide_limits_default();
    cf_cnf_formula_init(&f);
    build_php(&f, 3, 2);
    limits.max_cells = 10;
    cf_lp_guide_result_init(&lp);
    CHECK(cf_compute_lp_guidance(&f, &limits, &lp), "compute cap cells");
    CHECK(strcmp(lp.reason, "cap_tableau_cells") == 0, "cells (%s)",
          lp.reason);
    cf_lp_guide_result_free(&lp);
    cf_cnf_formula_free(&f);
  }
  /* pivot cap */
  {
    CfCnfFormula f;
    CfLpGuideLimits limits = cf_lp_guide_limits_default();
    cf_cnf_formula_init(&f);
    build_php(&f, 3, 2);
    limits.max_pivots = 0;
    cf_lp_guide_result_init(&lp);
    CHECK(cf_compute_lp_guidance(&f, &limits, &lp), "compute cap pivots");
    CHECK(strcmp(lp.reason, "cap_pivots") == 0, "pivots cap (%s)", lp.reason);
    CHECK(lp.pivots >= 1, "pivots counted (%zu)", lp.pivots);
    cf_lp_guide_result_free(&lp);
    cf_cnf_formula_free(&f);
  }
  /* deadline already expired */
  {
    CfCnfFormula f;
    CfLpGuideLimits limits = cf_lp_guide_limits_default();
    cf_cnf_formula_init(&f);
    build_php(&f, 3, 2);
    limits.max_seconds = -1.0;
    cf_lp_guide_result_init(&lp);
    CHECK(cf_compute_lp_guidance(&f, &limits, &lp), "compute deadline");
    CHECK(strcmp(lp.reason, "cap_time") == 0, "deadline (%s)", lp.reason);
    cf_lp_guide_result_free(&lp);
    cf_cnf_formula_free(&f);
  }
  /* dense var id cap */
  {
    CfCnfFormula f;
    cf_cnf_formula_init(&f);
    PUSH2(&f, 4000001, 4000002);
    cf_lp_guide_result_init(&lp);
    CHECK(cf_compute_lp_guidance(&f, NULL, &lp), "compute dense cap");
    CHECK(strcmp(lp.reason, "cap_var_id_dense") == 0, "dense (%s)",
          lp.reason);
    CHECK(lp.vars == 2, "dense vars (%zu)", lp.vars);
    cf_lp_guide_result_free(&lp);
    cf_cnf_formula_free(&f);
  }
}

static void test_solver_php32(void) {
  CfCnfFormula f;
  CfLpGuideResult lp;
  bool model_ok = false;
  int result;
  printf("test_solver_php32\n");
  cf_cnf_formula_init(&f);
  build_php(&f, 3, 2);
  cf_lp_guide_result_init(&lp);
  CHECK(cf_compute_lp_guidance(&f, NULL, &lp), "compute php32 for solver");
  /* PHP(3,2)'s template LP is the Farkas refutation itself:
   * infeasible_float, never engaged, so the solve runs unguided
   * and still proves UNSAT. */
  CHECK(!lp.engaged && strcmp(lp.status, "infeasible_float") == 0,
        "php32 LP infeasible_float (%s/%s)", lp.status, lp.reason);
  CHECK(lp.vars == 6 && lp.template_rows == 5, "php32 LP shape (%zu/%zu)",
        lp.vars, lp.template_rows);
  result = solve_with_phases(&f, &lp, 6, &model_ok);
  CHECK(result == CF_RESULT_UNSAT, "php32 unsat (%d)", result);
  cf_lp_guide_result_free(&lp);
  cf_cnf_formula_free(&f);
}

/* deterministic LCG for the random battery (test-local oracle
 * draws; not the solver RNG) */
static uint64_t rng_state = 0x243F6A8885A308D3ULL;
static uint32_t rng_next(void) {
  rng_state = rng_state * 6364136223846793005ULL + 1442695040888963407ULL;
  return (uint32_t)(rng_state >> 33);
}

static void test_random_verdicts(void) {
  int trial;
  printf("test_random_verdicts\n");
  for (trial = 0; trial < 200; trial++) {
    CfCnfFormula f;
    CfLpGuideResult lp;
    int32_t nvars = 1 + (int32_t)(rng_next() % 7);
    int nclauses = (int)(rng_next() % 15);
    int ci;
    bool expected_sat;
    bool model_ok = false;
    int guided, unguided;
    cf_cnf_formula_init(&f);
    for (ci = 0; ci < nclauses; ci++) {
      int32_t buf[3];
      int len = 1 + (int)(rng_next() % 3);
      int t;
      for (t = 0; t < len; t++) {
        int32_t var = 1 + (int32_t)(rng_next() % (uint32_t)nvars);
        buf[t] = (rng_next() & 1) ? var : -var;
      }
      push(&f, buf, (size_t)len);
    }
    expected_sat = brute_sat(&f);
    cf_lp_guide_result_init(&lp);
    CHECK(cf_compute_lp_guidance(&f, NULL, &lp), "random compute trial %d",
          trial);
    if (lp.engaged) {
      size_t vi;
      CHECK(lp.values.len == lp.lp_vars.len, "widths aligned trial %d", trial);
      CHECK(lp.phases.len == (lp.lp_vars.len > 0
                                  ? (size_t)lp.lp_vars.data[lp.lp_vars.len - 1]
                                  : 0),
            "dense phases width trial %d", trial);
      for (vi = 0; vi < lp.values.len; vi++) {
        double v = lp.values.data[vi];
        int32_t var = lp.lp_vars.data[vi];
        CHECK(v >= 0.0 && v <= 1.0, "box trial %d", trial);
        CHECK(lp.phases.data[(size_t)var - 1] == (v >= 0.5 ? 1 : -1),
              "phase rounding trial %d var %d", trial, (int)var);
      }
    } else {
      CHECK(lp.phases_applied == 0, "no phases when not engaged trial %d",
            trial);
    }
    guided = solve_with_phases(&f, &lp, nvars, &model_ok);
    CHECK((guided == CF_RESULT_SAT) == expected_sat,
          "guided verdict trial %d (got %d, brute sat=%d)", trial, guided,
          expected_sat ? 1 : 0);
    if (guided == CF_RESULT_SAT)
      CHECK(model_ok, "guided model satisfies trial %d", trial);
    unguided = solve_with_phases(&f, NULL, nvars, &model_ok);
    CHECK((unguided == CF_RESULT_SAT) == expected_sat,
          "unguided verdict trial %d", trial);
    if (unguided == CF_RESULT_SAT)
      CHECK(model_ok, "unguided model satisfies trial %d", trial);
    cf_lp_guide_result_free(&lp);
    cf_cnf_formula_free(&f);
    if (fails > 20) break;
  }
}

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  test_env_parse();
  test_php32_feasible();
  test_php32_determinism();
  test_single_alo();
  test_infeasible_float();
  test_abstains();
  test_solver_php32();
  test_random_verdicts();
  printf("test_cf_lp_guide: %d checks, %d failures\n", checks, fails);
  return fails != 0;
}
