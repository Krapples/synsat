/* test_cf_binary_factor.c - Phase 9 binary-factor brute-force
 * harness, transliterated from tests/test_binary_factor.cpp:
 * hand cases (K_{2,3} block, bound refusal, declared-wide aux id,
 * duplicate edge, sparse no-op, units twin), randomized small CNFs
 * (verdict agreement between original and transformed solves,
 * projected-model validation, brute-force equivalence), plus
 * budget/deadline bail shapes, the DIMACS loader, formula-id and
 * projection helpers, and an allocator-failure sweep over analyze.
 * The C++ random driver is std::mt19937 (seed 20261210); here the
 * draws come from cf_mt64 at the same seed - the oracle logic (not
 * the draw sequence) is transliterated, as in the other cf tests. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cf_binary_factor.h"
#include "cf_mt64.h"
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

static int32_t cf_t_max_variable(const CfCnfFormula* f) {
  return cf_cnf_max_variable(f);
}

/* Exhaustive satisfiability over every variable appearing in the CNF
 * (variables absent from all clauses cannot affect the verdict). */
static bool brute_sat(const CfCnfFormula* f) {
  int32_t vars = cf_t_max_variable(f);
  uint64_t total, mask;
  size_t i, j;
  if (vars > 24) return false; /* caller guards the enumeration size */
  total = 1ULL << (unsigned)vars;
  for (mask = 0; mask < total; mask++) {
    bool all = true;
    for (i = 0; i < f->len; i++) {
      bool hit = false;
      const CfIntVec* c = &f->clauses[i];
      for (j = 0; j < c->len; j++) {
        int32_t lit = c->data[j];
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

static size_t binary_count(const CfCnfFormula* f) {
  size_t count = 0, i;
  for (i = 0; i < f->len; i++)
    if (f->clauses[i].len == 2) count++;
  return count;
}

static bool formula_equal(const CfCnfFormula* a, const CfCnfFormula* b) {
  size_t i;
  if (a->len != b->len) return false;
  for (i = 0; i < a->len; i++) {
    if (a->clauses[i].len != b->clauses[i].len) return false;
    if (a->clauses[i].len > 0 &&
        memcmp(a->clauses[i].data, b->clauses[i].data,
               a->clauses[i].len * sizeof(int32_t)) != 0)
      return false;
  }
  return true;
}

static void push2(CfCnfFormula* f, int32_t a, int32_t b) {
  int32_t lits[2] = {a, b};
  CHECK(cf_cnf_formula_push(f, lits, 2), "formula push (binary)");
}
static void push1(CfCnfFormula* f, int32_t a) {
  int32_t lits[1] = {a};
  CHECK(cf_cnf_formula_push(f, lits, 1), "formula push (unit)");
}
static void pushn(CfCnfFormula* f, const int32_t* lits, size_t n) {
  CHECK(cf_cnf_formula_push(f, lits, n), "formula push (n-ary)");
}

/* Solve with a default-configured solver (the C++ test's bare
 * Solver). model_out receives the indexed signed-lit model. */
static int solve_cnf(const CfCnfFormula* f, int32_t variables,
                     CfIntVec* model_out) {
  CfSolver* s = cf_new();
  CfOptions o = cf_options_library_default();
  int status = CF_RESULT_UNKNOWN;
  size_t i;
  model_out->len = 0;
  CHECK(s != NULL, "cf_new in solve_cnf");
  if (s == NULL) return status;
  CHECK(cf_configure(s, &o) == CF_OK, "cf_configure in solve_cnf");
  if (variables > 0)
    CHECK(cf_ensure_variable(s, variables, true) == CF_OK,
          "cf_ensure_variable in solve_cnf");
  for (i = 0; i < f->len; i++) {
    int r = cf_add_clause(s, f->clauses[i].data, f->clauses[i].len);
    CHECK(r >= 0, "cf_add_clause in solve_cnf r=%d", r);
  }
  status = cf_solve(s);
  {
    size_t len = 0;
    const int32_t* m = cf_model(s, &len);
    if (m != NULL && len > 0) {
      CHECK(CfIntVec_reserve(model_out, len), "model reserve");
      memcpy(model_out->data, m, len * sizeof(int32_t));
      model_out->len = len;
    }
  }
  cf_free(s);
  return status;
}

/* The projected factored model (aux ids dropped) must satisfy every
 * original clause; variables the solver left unset count as false. */
static bool projection_satisfies(const CfCnfFormula* original,
                                 const int32_t* model, size_t model_len,
                                 int32_t orig_limit) {
  int8_t* value = (int8_t*)calloc((size_t)orig_limit + 1, sizeof(int8_t));
  size_t i, j;
  bool ok = true;
  CHECK(value != NULL, "projection value alloc");
  if (value == NULL) return false;
  for (i = 0; i < model_len; i++) {
    int32_t lit = model[i];
    int32_t var = lit < 0 ? -lit : lit;
    if (var >= 1 && var <= orig_limit) value[var] = lit > 0 ? 1 : -1;
  }
  for (i = 0; i < original->len && ok; i++) {
    bool hit = false;
    const CfIntVec* c = &original->clauses[i];
    for (j = 0; j < c->len; j++) {
      int32_t lit = c->data[j];
      int32_t var = lit < 0 ? -lit : lit;
      int8_t v = (var >= 1 && var <= orig_limit) ? value[var] : 0;
      if ((lit > 0 && v > 0) || (lit < 0 && v < 0)) {
        hit = true;
        break;
      }
    }
    if (!hit) ok = false;
  }
  free(value);
  return ok;
}

/* Solver-verdict equivalence plus (for SAT) projected-model
 * verification against the original clauses. */
static void expect_equivalent(const CfCnfFormula* cnf, int32_t declared,
                              const char* what) {
  CfBinaryFactorResult factored;
  CfIntVec orig_model, trans_model;
  int orig_status, trans_status;
  cf_binary_factor_result_init(&factored);
  memset(&orig_model, 0, sizeof(orig_model));
  memset(&trans_model, 0, sizeof(trans_model));
  CHECK(cf_analyze_binary_factor(cnf, declared, NULL, 0, NULL, &factored),
        "%s: analyze succeeds", what);
  orig_status = solve_cnf(cnf, declared, &orig_model);
  trans_status = solve_cnf(&factored.transformed, factored.transformed_vars,
                           &trans_model);
  CHECK(orig_status == trans_status,
        "%s: verdict(transformed) == verdict(original) (%d vs %d)", what,
        trans_status, orig_status);
  if (orig_status == CF_RESULT_SAT) {
    int32_t orig_limit = declared > cf_t_max_variable(cnf)
                             ? declared
                             : cf_t_max_variable(cnf);
    CHECK(trans_status == CF_RESULT_SAT &&
              projection_satisfies(cnf, trans_model.data, trans_model.len,
                                   orig_limit),
          "%s: projected factored model satisfies the original", what);
  }
  if (cf_t_max_variable(&factored.transformed) <= 20)
    CHECK(brute_sat(cnf) == brute_sat(&factored.transformed),
          "%s: brute-force equivalence", what);
  CfIntVec_free(&orig_model);
  CfIntVec_free(&trans_model);
  cf_binary_factor_result_free(&factored);
}

static void build_k23(CfCnfFormula* cnf) {
  static const int32_t fs[2] = {1, 2};
  static const int32_t qs[3] = {3, 4, 5};
  int i, j;
  cf_cnf_formula_init(cnf);
  for (i = 0; i < 2; i++)
    for (j = 0; j < 3; j++) push2(cnf, fs[i], qs[j]);
}

static void hand_cases(void) {
  CfCnfFormula block, unsat, dup, sparse, expected;
  CfBinaryFactorResult factored;
  printf("hand_cases\n");
  build_k23(&block);

  /* K_{2,3}: one block, reduction (2-1)*3-2 = 1 > bound 0, 6 -> 5. */
  cf_binary_factor_result_init(&factored);
  CHECK(cf_analyze_binary_factor(&block, 5, NULL, 0, NULL, &factored),
        "K23 analyze");
  CHECK(factored.has_transform && factored.aux_vars == 1,
        "K23: exactly one divider allocated");
  CHECK(factored.applications == 1, "K23: one application");
  CHECK(factored.binary_before == 6 && factored.binary_after == 5,
        "K23: binary clauses 6->5 (%zu->%zu)", factored.binary_before,
        factored.binary_after);
  CHECK(factored.clauses_before == 6 && factored.clauses_after == 5,
        "K23: clauses 6->5");
  CHECK(factored.transformed_vars == 6, "K23: aux id above original max");
  CHECK(!factored.budget_exhausted && !factored.deadline_exceeded,
        "K23: no budget/deadline bail");
  /* Exact rebuilt clause list: originals (all removed) then dividers
   * in chain order, quotients sorted. */
  cf_cnf_formula_init(&expected);
  push2(&expected, 6, 1);
  push2(&expected, 6, 2);
  push2(&expected, -6, 3);
  push2(&expected, -6, 4);
  push2(&expected, -6, 5);
  CHECK(formula_equal(&factored.transformed, &expected),
        "K23: transformed clauses are (6,1)(6,2)(-6,3)(-6,4)(-6,5) by order");
  cf_cnf_formula_free(&expected);
  cf_binary_factor_result_free(&factored);
  expect_equivalent(&block, 5, "K23 SAT");

  /* Same block with units pinning f1=f2=true, q3=q4=q5=false (every
   * clause is satisfied by its factor literal; verdict agreement
   * is what is pinned here - the C++ original labels this "UNSAT"
   * in a comment, but the instance is satisfiable). */
  cf_cnf_formula_init(&unsat);
  CHECK(cf_cnf_formula_clone(&unsat, &block), "clone K23 for UNSAT twin");

  push1(&unsat, 1);
  push1(&unsat, 2);
  push1(&unsat, -3);
  push1(&unsat, -4);
  push1(&unsat, -5);
  expect_equivalent(&unsat, 5, "K23 units");
  cf_cnf_formula_free(&unsat);

  /* Bound parameter: reduction 1 is not > bound 1, so nothing applies. */
  {
    CfBinaryFactorOptions bound_one = cf_binary_factor_options_default();
    bound_one.bound = 1;
    cf_binary_factor_result_init(&factored);
    CHECK(cf_analyze_binary_factor(&block, 5, &bound_one, 0, NULL, &factored),
          "K23 bound=1 analyze");
    CHECK(!factored.has_transform && factored.aux_vars == 0 &&
              formula_equal(&factored.transformed, &block),
          "K23 bound=1: no factorization, clauses unchanged");
    cf_binary_factor_result_free(&factored);
  }

  /* Declared-but-unused header variables stay below the aux ids. */
  cf_binary_factor_result_init(&factored);
  CHECK(cf_analyze_binary_factor(&block, 10, NULL, 0, NULL, &factored),
        "K23 declared=10 analyze");
  CHECK(factored.has_transform && factored.transformed_vars == 11,
        "K23 declared=10: aux allocated at 11");
  cf_binary_factor_result_free(&factored);

  /* Duplicate binary edges: the live multiset keeps one copy of the
   * duplicated edge (prototype semantics) and equivalence holds. */
  cf_cnf_formula_init(&dup);
  CHECK(cf_cnf_formula_clone(&dup, &block), "clone K23 for duplicate case");
  push2(&dup, 1, 3);
  cf_binary_factor_result_init(&factored);
  CHECK(cf_analyze_binary_factor(&dup, 5, NULL, 0, NULL, &factored),
        "K23 duplicate analyze");
  CHECK(factored.binary_before == 7 && factored.binary_after == 6,
        "K23 duplicate: binary clauses 7->6 (%zu->%zu)",
        factored.binary_before, factored.binary_after);
  cf_binary_factor_result_free(&factored);
  expect_equivalent(&dup, 5, "K23 duplicate");
  cf_cnf_formula_free(&dup);

  /* No-factor control: a sparse binary graph (all degrees 1) is a no-op. */
  cf_cnf_formula_init(&sparse);
  push2(&sparse, 1, 2);
  push2(&sparse, 3, 4);
  push2(&sparse, 5, 6);
  {
    static const int32_t tern[3] = {1, 3, 5};
    pushn(&sparse, tern, 3);
  }
  cf_binary_factor_result_init(&factored);
  CHECK(cf_analyze_binary_factor(&sparse, 6, NULL, 0, NULL, &factored),
        "sparse analyze");
  CHECK(!factored.has_transform && factored.aux_vars == 0 &&
            formula_equal(&factored.transformed, &sparse),
        "sparse: 0 aux, clauses unchanged");
  CHECK(binary_count(&sparse) == 3, "sparse binary count sanity");
  cf_binary_factor_result_free(&factored);
  expect_equivalent(&sparse, 6, "sparse");
  cf_cnf_formula_free(&sparse);
  cf_cnf_formula_free(&block);
}

static void edge_cases(void) {
  CfCnfFormula f, expected;
  CfBinaryFactorResult factored;
  CfBinaryFactorOptions opts;
  printf("edge_cases\n");

  /* Empty formula: identity transform, SAT both ways. */
  cf_cnf_formula_init(&f);
  cf_binary_factor_result_init(&factored);
  CHECK(cf_analyze_binary_factor(&f, 0, NULL, 0, NULL, &factored),
        "empty analyze");
  CHECK(!factored.has_transform && factored.aux_vars == 0 &&
            factored.transformed.len == 0 && factored.clauses_before == 0,
        "empty: no transform");
  cf_binary_factor_result_free(&factored);
  expect_equivalent(&f, 0, "empty");
  cf_cnf_formula_free(&f);

  /* Tautological binary clause (1,-1): a binary edge of degree 1 per
   * endpoint - below the schedule threshold, identity transform. */
  cf_cnf_formula_init(&f);
  push2(&f, 1, -1);
  cf_binary_factor_result_init(&factored);
  CHECK(cf_analyze_binary_factor(&f, 1, NULL, 0, NULL, &factored),
        "tautology analyze");
  CHECK(!factored.has_transform && factored.binary_before == 1 &&
            formula_equal(&factored.transformed, &f),
        "tautology: identity transform");
  cf_binary_factor_result_free(&factored);
  expect_equivalent(&f, 1, "tautology");
  cf_cnf_formula_free(&f);

  /* Repeated-literal binary clause (1,1): counted in binary_before
   * (size 2) but not an edge; alone it is an identity transform. */
  cf_cnf_formula_init(&f);
  push2(&f, 1, 1);
  cf_binary_factor_result_init(&factored);
  CHECK(cf_analyze_binary_factor(&f, 1, NULL, 0, NULL, &factored),
        "dup-lit analyze");
  CHECK(!factored.has_transform && factored.binary_before == 1 &&
            formula_equal(&factored.transformed, &f),
        "dup-lit: identity transform");
  cf_binary_factor_result_free(&factored);
  expect_equivalent(&f, 1, "dup-lit");
  cf_cnf_formula_free(&f);

  /* K23 plus a repeated-literal clause: the non-edge clause is
   * emitted verbatim in place during the rebuild. */
  build_k23(&f);
  push2(&f, 1, 1);
  cf_binary_factor_result_init(&factored);
  CHECK(cf_analyze_binary_factor(&f, 5, NULL, 0, NULL, &factored),
        "K23+dup-lit analyze");
  CHECK(factored.has_transform && factored.binary_before == 7 &&
            factored.binary_after == 6 && factored.clauses_after == 6,
        "K23+dup-lit: counts 7->6 (%zu->%zu clauses %zu)",
        factored.binary_before, factored.binary_after, factored.clauses_after);
  cf_cnf_formula_init(&expected);
  push2(&expected, 1, 1);
  push2(&expected, 6, 1);
  push2(&expected, 6, 2);
  push2(&expected, -6, 3);
  push2(&expected, -6, 4);
  push2(&expected, -6, 5);
  CHECK(formula_equal(&factored.transformed, &expected),
        "K23+dup-lit: non-edge clause retained in place");
  cf_cnf_formula_free(&expected);
  cf_binary_factor_result_free(&factored);
  expect_equivalent(&f, 5, "K23+dup-lit");
  cf_cnf_formula_free(&f);

  /* Option edges on K23. */
  build_k23(&f);
  opts = cf_binary_factor_options_default();
  opts.passes = 0;
  cf_binary_factor_result_init(&factored);
  CHECK(cf_analyze_binary_factor(&f, 5, &opts, 0, NULL, &factored),
        "passes=0 analyze");
  CHECK(!factored.has_transform && formula_equal(&factored.transformed, &f),
        "passes=0: identity");
  cf_binary_factor_result_free(&factored);

  opts = cf_binary_factor_options_default();
  opts.max_factors = 1;
  cf_binary_factor_result_init(&factored);
  CHECK(cf_analyze_binary_factor(&f, 5, &opts, 0, NULL, &factored),
        "max_factors=1 analyze");
  CHECK(!factored.has_transform && formula_equal(&factored.transformed, &f),
        "max_factors=1: chain cannot grow, identity");
  cf_binary_factor_result_free(&factored);

  opts = cf_binary_factor_options_default();
  opts.min_degree_first = 4;
  cf_binary_factor_result_init(&factored);
  CHECK(cf_analyze_binary_factor(&f, 5, &opts, 0, NULL, &factored),
        "min_degree=4 analyze");
  CHECK(!factored.has_transform && formula_equal(&factored.transformed, &f),
        "min_degree=4: empty schedule, identity");
  cf_binary_factor_result_free(&factored);

  /* Scan budget 1: the first chain scan aborts on the second visit;
   * fail-open identity with budget_exhausted set. */
  opts = cf_binary_factor_options_default();
  opts.neighbor_scan_budget = 1;
  cf_binary_factor_result_init(&factored);
  CHECK(cf_analyze_binary_factor(&f, 5, &opts, 0, NULL, &factored),
        "budget=1 analyze");
  CHECK(!factored.has_transform && factored.budget_exhausted &&
            !factored.deadline_exceeded &&
            formula_equal(&factored.transformed, &f),
        "budget=1: exhausted, identity");
  cf_binary_factor_result_free(&factored);
  cf_cnf_formula_free(&f);

  /* Cancel set before the ready: pass-top bail discards the partial
   * transform (transformed left EMPTY, counts keep input totals). */
  build_k23(&f);
  {
    bool cancel = true;
    cf_binary_factor_result_init(&factored);
    CHECK(cf_analyze_binary_factor(&f, 5, NULL, 0, &cancel, &factored),
          "cancel analyze");
    CHECK(factored.deadline_exceeded && !factored.has_transform &&
              factored.aux_vars == 0 && factored.transformed.len == 0 &&
              factored.clauses_before == 6 && factored.clauses_after == 6 &&
              factored.binary_before == 6 && factored.binary_after == 6 &&
              factored.transformed_vars == 5,
          "cancel: deadline bail shape (transformed empty)");
    cf_binary_factor_result_free(&factored);
  }
  cf_cnf_formula_free(&f);

  /* Cancel during setup (>1024 clauses): partial binary_before is
   * the count of size-2 clauses seen before the 1024th clause. */
  cf_cnf_formula_init(&f);
  {
    int i;
    bool cancel = true;
    for (i = 0; i < 2000; i++) push2(&f, 1, 2);
    cf_binary_factor_result_init(&factored);
    CHECK(cf_analyze_binary_factor(&f, 2, NULL, 0, &cancel, &factored),
          "setup-cancel analyze");
    CHECK(factored.deadline_exceeded && factored.transformed.len == 0 &&
              factored.binary_before == 1023 &&
              factored.binary_after == 1023 &&
              factored.clauses_before == 2000 &&
              factored.clauses_after == 2000,
          "setup-cancel: partial binary_before=1023 (got %zu)",
          factored.binary_before);
    cf_binary_factor_result_free(&factored);
  }
  cf_cnf_formula_free(&f);
}

static FILE* cf_t_tmpfile(void) {
#if defined(_WIN32)
  FILE* f = NULL;
  return tmpfile_s(&f) == 0 ? f : NULL;
#else
  return tmpfile();
#endif
}

static void load_id_project_cases(void) {
  CfCnfFormula f, expected;
  CfBinaryFactorResult factored;
  int32_t declared = -1;
  FILE* tmp;
  char id_orig[65], id_trans[65], id_wide[65], id_clone[65];
  CfIntVec assignment;
  static const int32_t sparse_model[3] = {6, 1, -3};
  static const int32_t full_model[5] = {1, 2, 3, 4, 5};
  printf("load_id_project_cases\n");

  build_k23(&expected);
  tmp = cf_t_tmpfile();
  CHECK(tmp != NULL, "tmpfile");
  if (tmp == NULL) {
    cf_cnf_formula_free(&expected);
    return;
  }
  fputs("p cnf 5 6\n1 3 0\n1 4 0\n1 5 0\n2 3 0\n2 4 0\n2 5 0\n", tmp);
  rewind(tmp);
  cf_cnf_formula_init(&f);
  CHECK(cf_cnf_load_dimacs(tmp, &f, &declared) == CF_CNF_LOAD_OK,
        "load K23 ok");
  CHECK(declared == 5 && formula_equal(&f, &expected),
        "load K23: declared/clauses match");
  fclose(tmp);

  /* Malformed inputs classify as parse failures. */
  tmp = cf_t_tmpfile();
  CHECK(tmp != NULL, "tmpfile (bad)");
  if (tmp != NULL) {
    CfCnfFormula partial;
    cf_cnf_formula_init(&partial);
    fputs("1 0\n", tmp); /* no header */
    rewind(tmp);
    CHECK(cf_cnf_load_dimacs(tmp, &partial, &declared) == CF_CNF_LOAD_PARSE,
          "load without header is a parse failure");
    cf_cnf_formula_free(&partial);
    fclose(tmp);
  }
  tmp = cf_t_tmpfile();
  CHECK(tmp != NULL, "tmpfile (truncated)");
  if (tmp != NULL) {
    CfCnfFormula partial;
    cf_cnf_formula_init(&partial);
    fputs("p cnf 1 2\n1 0\n", tmp); /* declared 2 clauses, gave 1 */
    rewind(tmp);
    CHECK(cf_cnf_load_dimacs(tmp, &partial, &declared) == CF_CNF_LOAD_PARSE,
          "load truncated is a parse failure");
    cf_cnf_formula_free(&partial);
    fclose(tmp);
  }

  /* Formula ids: transform/the declared count change the id, a clone
   * does not. */
  cf_binary_factor_result_init(&factored);
  CHECK(cf_analyze_binary_factor(&f, 5, NULL, 0, NULL, &factored),
        "id-case analyze");
  cf_cnf_formula_id_hex(&f, 5, id_orig);
  cf_cnf_formula_id_hex(&factored.transformed, factored.transformed_vars,
                        id_trans);
  cf_cnf_formula_id_hex(&f, 10, id_wide);
  {
    CfCnfFormula clone;
    cf_cnf_formula_init(&clone);
    CHECK(cf_cnf_formula_clone(&clone, &f), "clone for id");
    cf_cnf_formula_id_hex(&clone, 5, id_clone);
    cf_cnf_formula_free(&clone);
  }
  CHECK(strcmp(id_orig, id_trans) != 0, "transform changes formula id");
  CHECK(strcmp(id_orig, id_wide) != 0, "declared count changes formula id");
  CHECK(strcmp(id_orig, id_clone) == 0, "clone keeps formula id");
  CHECK(strlen(id_orig) == 64, "formula id is 64 hex chars");
  cf_binary_factor_result_free(&factored);

  /* Projection helper: aux literals drop out, unset = false. */
  memset(&assignment, 0, sizeof(assignment));
  CHECK(cf_cnf_project_model(&f, sparse_model, 3, 5, &assignment) == 0,
        "project sparse model: clause (2,3) unsatisfied");
  CHECK(assignment.len == 5 && assignment.data[0] == 1 &&
            assignment.data[2] == -3 && assignment.data[1] == 0,
        "project sparse model: indexed assignment shape");
  CfIntVec_free(&assignment);
  memset(&assignment, 0, sizeof(assignment));
  CHECK(cf_cnf_project_model(&f, full_model, 5, 5, &assignment) == 1,
        "project full model: satisfies K23");
  CfIntVec_free(&assignment);

  cf_cnf_formula_free(&f);
  cf_cnf_formula_free(&expected);
}

/* Randomized equivalence over small binary CNFs (fixed seed).
 * Verdicts must agree (solver and, where the enumeration stays
 * small, brute force), and every factored SAT model must project
 * to an original model. */
static void random_cases(void) {
  CfMt64 rng;
  int factored_cases = 0;
  int trial;
  printf("random_cases\n");
  cf_mt64_seed(&rng, 20261210ULL);
  for (trial = 0; trial < 300; trial++) {
    int32_t vars = 6 + (int32_t)(cf_mt64_next(&rng) % 3u); /* 6..8 */
    CfCnfFormula cnf;
    int clauses = 8 + (int)(cf_mt64_next(&rng) % 22u);
    int i;
    CfBinaryFactorResult factored;
    CfIntVec orig_model, trans_model;
    int orig_status, trans_status;
    cf_cnf_formula_init(&cnf);
    for (i = 0; i < clauses; i++) {
      int kind = (int)(cf_mt64_next(&rng) % 10u);
      if (kind == 0) { /* occasional unit */
        int32_t v = 1 + (int32_t)(cf_mt64_next(&rng) % (uint64_t)vars);
        push1(&cnf, (cf_mt64_next(&rng) & 1u) ? v : -v);
      } else if (kind == 1) { /* ternary, repeated vars allowed */
        int32_t clause[3];
        int j;
        for (j = 0; j < 3; j++) {
          int32_t v = 1 + (int32_t)(cf_mt64_next(&rng) % (uint64_t)vars);
          clause[j] = (cf_mt64_next(&rng) & 1u) ? v : -v;
        }
        pushn(&cnf, clause, 3);
      } else { /* binary over two distinct variables */
        int32_t a = 1 + (int32_t)(cf_mt64_next(&rng) % (uint64_t)vars);
        int32_t b = 1 + (int32_t)(cf_mt64_next(&rng) % (uint64_t)vars);
        while (b == a)
          b = 1 + (int32_t)(cf_mt64_next(&rng) % (uint64_t)vars);
        push2(&cnf, (cf_mt64_next(&rng) & 1u) ? a : -a,
              (cf_mt64_next(&rng) & 1u) ? b : -b);
      }
    }
    cf_binary_factor_result_init(&factored);
    memset(&orig_model, 0, sizeof(orig_model));
    memset(&trans_model, 0, sizeof(trans_model));
    CHECK(cf_analyze_binary_factor(&cnf, vars, NULL, 0, NULL, &factored),
          "random #%d: analyze", trial);
    if (factored.aux_vars > 0) factored_cases++;
    orig_status = solve_cnf(&cnf, vars, &orig_model);
    trans_status = solve_cnf(&factored.transformed, factored.transformed_vars,
                             &trans_model);
    CHECK(orig_status == trans_status, "random #%d: verdicts agree", trial);
    if (orig_status == CF_RESULT_SAT) {
      int32_t orig_limit = vars > cf_t_max_variable(&cnf)
                               ? vars
                               : cf_t_max_variable(&cnf);
      CHECK(trans_status == CF_RESULT_SAT &&
                projection_satisfies(&cnf, trans_model.data, trans_model.len,
                                     orig_limit),
            "random #%d: projected factored model satisfies the original",
            trial);
    }
    if (cf_t_max_variable(&factored.transformed) <= 18)
      CHECK(brute_sat(&cnf) == brute_sat(&factored.transformed),
            "random #%d: brute-force equivalence", trial);
    CfIntVec_free(&orig_model);
    CfIntVec_free(&trans_model);
    cf_binary_factor_result_free(&factored);
    cf_cnf_formula_free(&cnf);
    if (fails > 20) return; /* keep the log bounded on systematic failure */
  }
  CHECK(factored_cases >= 20,
        "random suite actually exercised factorization (aux>0 in >=20 "
        "cases, got %d)",
        factored_cases);
}

/* ---- allocator-failure sweep over analyze (point failures) ---- */
static uint64_t g_calls = 0;
static uint64_t g_fail_at = 0; /* 0 = count only, never fail */
static int g_fired = 0;
static int inject_fail_now(void) {
  ++g_calls;
  if (g_fail_at != 0 && g_calls == g_fail_at) {
    g_fired = 1;
    return 1;
  }
  return 0;
}
static void* t_malloc(size_t n) { return inject_fail_now() ? NULL : malloc(n); }
static void* t_calloc(size_t a, size_t b) {
  return inject_fail_now() ? NULL : calloc(a, b);
}
static void* t_realloc(void* p, size_t n) {
  return inject_fail_now() ? NULL : realloc(p, n);
}

static void oom_cases(void) {
  CfCnfFormula block;
  CfBinaryFactorResult factored;
  void* (*real_malloc)(size_t) = cfp_malloc;
  void* (*real_calloc)(size_t, size_t) = cfp_calloc;
  void* (*real_realloc)(void*, size_t) = cfp_realloc;
  uint64_t total, n;
  printf("oom_cases\n");
  build_k23(&block);

  /* Clean counting run: how many allocations does analyze make? */
  g_calls = 0;
  g_fail_at = 0;
  g_fired = 0;
  cfp_malloc = t_malloc;
  cfp_calloc = t_calloc;
  cfp_realloc = t_realloc;
  cf_binary_factor_result_init(&factored);
  CHECK(cf_analyze_binary_factor(&block, 5, NULL, 0, NULL, &factored),
        "oom clean counting run succeeds");
  total = g_calls;
  cfp_malloc = real_malloc;
  cfp_calloc = real_calloc;
  cfp_realloc = real_realloc;
  CHECK(factored.has_transform, "oom clean run factored K23");
  cf_binary_factor_result_free(&factored);
  CHECK(total > 0, "oom clean run allocated (%llu calls)",
        (unsigned long long)total);

  /* Every single-point failure must be consumed as a false return
   * (never a partial verdict-bearing result). */
  for (n = 1; n <= total; n++) {
    bool ok;
    g_calls = 0;
    g_fail_at = n;
    g_fired = 0;
    cfp_malloc = t_malloc;
    cfp_calloc = t_calloc;
    cfp_realloc = t_realloc;
    cf_binary_factor_result_init(&factored);
    ok = cf_analyze_binary_factor(&block, 5, NULL, 0, NULL, &factored);
    cfp_malloc = real_malloc;
    cfp_calloc = real_calloc;
    cfp_realloc = real_realloc;
    if (g_fired)
      CHECK(!ok, "injected failure %llu consumed as false",
            (unsigned long long)n);
    cf_binary_factor_result_free(&factored);
  }
  g_fail_at = 0;
  cf_cnf_formula_free(&block);
}

int main(void) {
  hand_cases();
  edge_cases();
  load_id_project_cases();
  random_cases();
  oom_cases();
  printf("test_cf_binary_factor: %d checks, %d failures\n", checks, fails);
  return fails != 0;
}
