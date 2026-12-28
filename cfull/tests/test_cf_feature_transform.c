/* test_cf_feature_transform.c - Phase 9 feature-transform
 * brute-force harness, transliterated from
 * tests/test_feature_transform.cpp: hand cases (XOR/OR/AND planted
 * blocks over consecutive pairs, clause/literal arithmetic, the
 * forced UNSAT twin), randomized planted-block equivalence (200
 * trials: solver-verdict agreement, projected-model satisfaction,
 * brute-force equivalence), a no-factor control (50 trials), plus
 * deadline-bail shape, the primitive-affine skip, exact transformed
 * clause order, and an allocator-failure sweep over analyze.
 * The C++ random drivers are std::mt19937; here the draws come from
 * cf_mt64 at the same seeds - the oracle logic (not the draw
 * sequence) is transliterated, as in the other cf tests. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cf_binary_factor.h"
#include "cf_feature_transform.h"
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

static int32_t t_max_variable(const CfCnfFormula* f) {
  return cf_cnf_max_variable(f);
}

static size_t total_literals(const CfCnfFormula* f) {
  size_t total = 0, i;
  for (i = 0; i < f->len; i++) total += f->clauses[i].len;
  return total;
}

/* Exhaustive satisfiability by precompiled pos/neg masks (the C++
 * test's brute_sat). Callers keep max_variable <= 20. */
static bool brute_sat(const CfCnfFormula* f) {
  const int32_t vars = t_max_variable(f);
  uint32_t assignments, assignment;
  size_t i, j;
  if (vars > 20) return false; /* caller guards the enumeration size */
  assignments = vars == 0 ? 1u : (1u << (unsigned)vars);
  for (assignment = 0; assignment < assignments; ++assignment) {
    bool all = true;
    for (i = 0; i < f->len; i++) {
      uint32_t posmask = 0, negmask = 0;
      const CfIntVec* c = &f->clauses[i];
      bool hit;
      for (j = 0; j < c->len; j++) {
        const int32_t lit = c->data[j];
        const uint32_t bit = 1u << (unsigned)((lit < 0 ? -lit : lit) - 1);
        if (lit > 0)
          posmask |= bit;
        else
          negmask |= bit;
      }
      hit = (assignment & posmask) != 0 || (~assignment & negmask) != 0;
      if (!hit) {
        all = false;
        break;
      }
    }
    if (all) return true;
  }
  return false;
}

static void pushn(CfCnfFormula* f, const int32_t* lits, size_t n) {
  CHECK(cf_cnf_formula_push(f, lits, n), "formula push");
}
static void push1(CfCnfFormula* f, int32_t a) { pushn(f, &a, 1); }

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

/* Solve with a default-configured solver (the C++ test's bare
 * Solver). model_out receives the signed-lit model. */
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

/* Solver-verdict equivalence plus (for SAT) projected-model
 * verification against the original clauses, plus brute-force
 * equivalence whenever both enumerations stay within 20 variables.
 * When no block factors, the production caller solves the original
 * CNF unchanged; mirror that here. Returns the block count. */
static size_t expect_equivalent(const CfCnfFormula* cnf, int32_t declared,
                                const char* what) {
  CfFeatureTransformResult result;
  CfIntVec orig_model, trans_model;
  const CfCnfFormula* effective;
  int32_t effective_vars;
  int orig_status, trans_status;
  size_t blocks;
  cf_feature_transform_result_init(&result);
  memset(&orig_model, 0, sizeof(orig_model));
  memset(&trans_model, 0, sizeof(trans_model));
  CHECK(cf_analyze_feature_transform(cnf, declared, 0, NULL, &result),
        "%s: analyze succeeds", what);
  blocks = result.blocks;
  effective = result.has_transform ? &result.transformed : cnf;
  effective_vars = result.has_transform ? result.transformed_vars : declared;
  orig_status = solve_cnf(cnf, declared, &orig_model);
  trans_status = solve_cnf(effective, effective_vars, &trans_model);
  CHECK(orig_status == trans_status,
        "%s: verdict(transformed) == verdict(original) (%d vs %d)", what,
        trans_status, orig_status);
  if (orig_status == CF_RESULT_SAT) {
    CfIntVec assignment;
    int projected;
    memset(&assignment, 0, sizeof(assignment));
    projected = cf_cnf_project_model(cnf, trans_model.data, trans_model.len,
                                     t_max_variable(cnf), &assignment);
    CHECK(trans_status == CF_RESULT_SAT && projected == 1,
          "%s: projected transformed model satisfies the original", what);
    CfIntVec_free(&assignment);
  }
  CHECK(t_max_variable(cnf) <= 20 && t_max_variable(effective) <= 20,
        "%s: brute-force enumeration stays within 20 variables", what);
  if (t_max_variable(cnf) <= 20 && t_max_variable(effective) <= 20)
    CHECK(brute_sat(cnf) == brute_sat(effective),
          "%s: brute-force equivalence", what);
  CfIntVec_free(&orig_model);
  CfIntVec_free(&trans_model);
  cf_feature_transform_result_free(&result);
  return blocks;
}

static int feature_value(int bit_a, int bit_b, int type) {
  /* FeatureKind in xor_gauss.cpp: 0 = XOR, 1 = OR, 2 = AND. */
  return type == 0 ? (bit_a ^ bit_b) : type == 1 ? (bit_a | bit_b) : (bit_a & bit_b);
}

/* Clauses over variables base..base+n-1 (consecutive pairs) forbidding
 * exactly the assignments whose per-pair feature code is not allowed.
 * Every clause has the full block variable set, so the clauses form
 * one exact-varset group for the detector. */
static void planted_block(CfCnfFormula* cnf, int base, int n, int type,
                          const char* allowed, size_t nallowed) {
  const int m = n / 2;
  int assignment, i;
  (void)nallowed;
  for (assignment = 0; assignment < (1 << n); ++assignment) {
    int code = 0, k;
    int32_t clause[6];
    for (k = 0; k < m; ++k) {
      const int a = (assignment >> (2 * k)) & 1;
      const int b = (assignment >> (2 * k + 1)) & 1;
      if (feature_value(a, b, type)) code |= 1 << k;
    }
    if (allowed[code]) continue;
    for (i = 0; i < n; ++i) {
      const int var = base + i;
      clause[i] = ((assignment >> i) & 1) ? -var : var;
    }
    pushn(cnf, clause, (size_t)n);
  }
}

static void hand_cases(void) {
  printf("hand_cases\n");
  /* XOR features over (1,2)(3,4)(5,6) forbidding the single feature
   * pattern 111: 8 assignments are forbidden, one 6-clause each.
   * The induced form is the single clause (-s1 -s2 -s3) plus three
   * 4-clause XOR definitions. Clause count therefore rises 8 -> 13
   * (the definitions dominate at this block size) while literals fall
   * 48 -> 39. */
  {
    char allowed[8] = {1, 1, 1, 1, 1, 1, 1, 0};
    CfCnfFormula cnf, expected;
    CfFeatureTransformResult result;
    cf_cnf_formula_init(&cnf);
    planted_block(&cnf, 1, 6, 0, allowed, 8);
    cf_feature_transform_result_init(&result);
    CHECK(cf_analyze_feature_transform(&cnf, 6, 0, NULL, &result),
          "hand XOR analyze");
    CHECK(result.blocks == 1 && result.supers == 3 &&
              strcmp(result.feature, "xor") == 0,
          "hand XOR: one block, three supers, xor feature");
    CHECK(result.clauses_before == 8 && result.clauses_after == 13 &&
              result.transformed_vars == 9,
          "hand XOR: clauses 8->13 (12 definitions + 1 induced)");
    CHECK(result.has_transform, "hand XOR: has_transform");
    CHECK(total_literals(&result.transformed) < total_literals(&cnf),
          "hand XOR: literal count reduces (48->39)");
    CHECK(brute_sat(&cnf), "hand XOR: original is SAT (brute force)");
    /* Exact transformed clause list (definitions in pair order, then
     * the single induced clause). */
    cf_cnf_formula_init(&expected);
    {
      static const int32_t d[13][4] = {
          {1, 2, -7, 0},   {1, -2, 7, 0},  {-1, 2, 7, 0},  {-1, -2, -7, 0},
          {3, 4, -8, 0},   {3, -4, 8, 0},  {-3, 4, 8, 0},  {-3, -4, -8, 0},
          {5, 6, -9, 0},   {5, -6, 9, 0},  {-5, 6, 9, 0},  {-5, -6, -9, 0},
          {-7, -8, -9, 0}};
      static const size_t dlen[13] = {3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3};
      int i;
      for (i = 0; i < 13; i++) pushn(&expected, d[i], dlen[i]);
    }
    CHECK(formula_equal(&result.transformed, &expected),
          "hand XOR: transformed clauses exact (definitions + induced)");
    cf_cnf_formula_free(&expected);
    cf_feature_transform_result_free(&result);
    expect_equivalent(&cnf, 6, "hand XOR forbids 111");

    /* UNSAT variant: units force every pair unequal (feature 111). */
    {
      static const int32_t units[6] = {1, -2, 3, -4, 5, -6};
      int i;
      for (i = 0; i < 6; i++) push1(&cnf, units[i]);
    }
    cf_feature_transform_result_init(&result);
    CHECK(cf_analyze_feature_transform(&cnf, 6, 0, NULL, &result),
          "hand XOR UNSAT analyze");
    CHECK(result.blocks == 1 && result.supers == 3,
          "hand XOR UNSAT: block still detected");
    cf_feature_transform_result_free(&result);
    expect_equivalent(&cnf, 6, "hand XOR forbids 111, forced 111");
    CHECK(!brute_sat(&cnf), "hand XOR UNSAT: brute force refutes");
    cf_cnf_formula_free(&cnf);
  }

  /* OR features with the affine induced function s1^s2^s3 = 0
   * (even parity patterns {0,3,5,6} allowed): 36 assignments are
   * forbidden in the primitive encoding; the transform is 9
   * definition clauses + 4 induced clauses. */
  {
    char allowed[8] = {1, 0, 0, 1, 0, 1, 1, 0};
    CfCnfFormula cnf;
    CfFeatureTransformResult result;
    cf_cnf_formula_init(&cnf);
    planted_block(&cnf, 1, 6, 1, allowed, 8);
    cf_feature_transform_result_init(&result);
    CHECK(cf_analyze_feature_transform(&cnf, 6, 0, NULL, &result),
          "hand OR analyze");
    CHECK(result.blocks == 1 && result.supers == 3 &&
              strcmp(result.feature, "or") == 0,
          "hand OR: one block, three supers, or feature");
    CHECK(result.clauses_before == 36 && result.clauses_after == 13 &&
              result.clauses_after < result.clauses_before &&
              result.transformed_vars == 9,
          "hand OR: clauses 36->13");
    cf_feature_transform_result_free(&result);
    expect_equivalent(&cnf, 6, "hand OR parity-even");
    CHECK(brute_sat(&cnf), "hand OR: original is SAT (brute force)");
    cf_cnf_formula_free(&cnf);
  }

  /* AND features with the affine induced function s1^s2^s3 = 1
   * (odd parity patterns {1,2,4,7} allowed): same clause arithmetic
   * (36 primitive clauses -> 9 definitions + 4 induced). */
  {
    char allowed[8] = {0, 1, 1, 0, 1, 0, 0, 1};
    CfCnfFormula cnf;
    CfFeatureTransformResult result;
    cf_cnf_formula_init(&cnf);
    planted_block(&cnf, 1, 6, 2, allowed, 8);
    cf_feature_transform_result_init(&result);
    CHECK(cf_analyze_feature_transform(&cnf, 6, 0, NULL, &result),
          "hand AND analyze");
    CHECK(result.blocks == 1 && result.supers == 3 &&
              strcmp(result.feature, "and") == 0,
          "hand AND: one block, three supers, and feature");
    CHECK(result.clauses_before == 36 && result.clauses_after == 13 &&
              result.clauses_after < result.clauses_before &&
              result.transformed_vars == 9,
          "hand AND: clauses 36->13");
    cf_feature_transform_result_free(&result);
    expect_equivalent(&cnf, 6, "hand AND parity-odd");
    CHECK(brute_sat(&cnf), "hand AND: original is SAT (brute force)");
    cf_cnf_formula_free(&cnf);
  }
}

static void edge_cases(void) {
  CfCnfFormula f;
  CfFeatureTransformResult result;
  printf("edge_cases\n");

  /* Empty formula: no records; transformed stays EMPTY (upstream
   * shape, unlike binary-factor's clone-on-noop) and
   * transformed_vars = max(declared, 0). */
  cf_cnf_formula_init(&f);
  cf_feature_transform_result_init(&result);
  CHECK(cf_analyze_feature_transform(&f, 0, 0, NULL, &result), "empty analyze");
  CHECK(result.blocks == 0 && result.supers == 0 && !result.has_transform &&
            result.transformed.len == 0 && result.clauses_before == 0 &&
            result.transformed_vars == 0 && result.feature[0] == '\0',
        "empty: no transform, empty transformed");
  cf_feature_transform_result_free(&result);
  cf_feature_transform_result_init(&result);
  CHECK(cf_analyze_feature_transform(&f, 5, 0, NULL, &result),
        "empty declared=5 analyze");
  CHECK(result.transformed_vars == 5,
        "empty declared=5: transformed_vars = declared");
  cf_feature_transform_result_free(&result);
  expect_equivalent(&f, 0, "empty");
  cf_cnf_formula_free(&f);

  /* Cancel set before the ready: the clause_max scan bails at clause
   * 0 and returns the zero shape (transformed_vars still 0). */
  {
    char allowed[8] = {1, 1, 1, 1, 1, 1, 1, 0};
    bool cancel = true;
    cf_cnf_formula_init(&f);
    planted_block(&f, 1, 6, 0, allowed, 8);
    cf_feature_transform_result_init(&result);
    CHECK(cf_analyze_feature_transform(&f, 6, 0, &cancel, &result),
          "cancel analyze");
    CHECK(result.blocks == 0 && result.supers == 0 && !result.has_transform &&
              result.transformed.len == 0 && result.clauses_before == 8 &&
              result.clauses_after == 8 && result.transformed_vars == 0 &&
              result.feature[0] == '\0',
          "cancel: deadline bail shape (transformed empty, vars 0)");
    cf_feature_transform_result_free(&result);
    cf_cnf_formula_free(&f);
  }

  /* Primitive-affine skip: the exact-varset group over {1,2,3,4}
   * forbidding every odd-parity assignment has an affine truth
   * table, so the detector leaves it to the GF(2) path even though
   * its clauses could factor. */
  cf_cnf_formula_init(&f);
  {
    int assignment, i;
    for (assignment = 0; assignment < 16; ++assignment) {
      int32_t clause[4];
      int parity = 0;
      for (i = 0; i < 4; ++i) parity ^= (assignment >> i) & 1;
      if (parity == 0) continue; /* keep even parity allowed */
      for (i = 0; i < 4; ++i)
        clause[i] = ((assignment >> i) & 1) ? -(i + 1) : (i + 1);
      pushn(&f, clause, 4);
    }
  }
  cf_feature_transform_result_init(&result);
  CHECK(cf_analyze_feature_transform(&f, 4, 0, NULL, &result),
        "prim-affine analyze");
  CHECK(result.blocks == 0 && !result.has_transform &&
            result.transformed.len == 0,
        "prim-affine: group skipped, no transform");
  cf_feature_transform_result_free(&result);
  expect_equivalent(&f, 4, "prim-affine skip");
  cf_cnf_formula_free(&f);

  /* Declared-wide header: supers sit above the declared count. */
  {
    char allowed[8] = {1, 1, 1, 1, 1, 1, 1, 0};
    cf_cnf_formula_init(&f);
    planted_block(&f, 1, 6, 0, allowed, 8);
    cf_feature_transform_result_init(&result);
    CHECK(cf_analyze_feature_transform(&f, 20, 0, NULL, &result),
          "declared=20 analyze");
    CHECK(result.has_transform && result.transformed_vars == 23,
          "declared=20: supers at 21,22,23 (got %d)",
          result.transformed_vars);
    cf_feature_transform_result_free(&result);
    cf_cnf_formula_free(&f);
  }
}

/* Randomized equivalence: planted pair-feature blocks over disjoint
 * variable sets plus filler clauses (each filler clause contains a
 * filler variable, so no filler clause joins a planted block's
 * exact-varset group) and occasional units. Block sizes keep the
 * transformed variable count <= 17, inside the brute-force budget. */
static void random_cases(void) {
  CfMt64 rng;
  int with_blocks = 0;
  int trial;
  printf("random_cases\n");
  cf_mt64_seed(&rng, 20261210ULL);
  for (trial = 0; trial < 200; ++trial) {
    struct Spec {
      int base;
      int n;
      int type;
      char allowed[8];
      size_t nallowed;
    } specs[2];
    const int block_count = 1 + (int)(cf_mt64_next(&rng) % 2u);
    int total = 0;
    int supers_total = 0;
    const int filler = 2;
    int declared, b, i;
    CfCnfFormula cnf;
    size_t blocks;
    for (b = 0; b < block_count; ++b) {
      int n = (cf_mt64_next(&rng) & 1u) ? 6 : 4;
      int type, patterns;
      uint32_t allowed_mask;
      if (b == 1 && specs[0].n == 6 && n == 6) n = 4;
      type = (int)(cf_mt64_next(&rng) % 3u);
      patterns = 1 << (n / 2);
      do {
        allowed_mask = (uint32_t)cf_mt64_next(&rng) & ((1u << patterns) - 1u);
      } while (allowed_mask == 0 || allowed_mask == (1u << patterns) - 1u);
      specs[b].base = total + 1;
      specs[b].n = n;
      specs[b].type = type;
      specs[b].nallowed = (size_t)patterns;
      {
        int code;
        for (code = 0; code < patterns; ++code)
          specs[b].allowed[code] =
              (char)((allowed_mask >> code) & 1u);
      }
      total += n;
      supers_total += n / 2;
    }
    declared = total + filler;
    CHECK(declared + supers_total <= 17,
          "random generation stays inside the brute-force budget");
    cf_cnf_formula_init(&cnf);
    for (b = 0; b < block_count; ++b)
      planted_block(&cnf, specs[b].base, specs[b].n, specs[b].type,
                    specs[b].allowed, specs[b].nallowed);
    {
      const int filler_clauses = 4 + (int)(cf_mt64_next(&rng) % 4u);
      for (i = 0; i < filler_clauses; ++i) {
        int32_t clause[3];
        size_t clen = 0;
        const int first = total + 1 + (i % filler);
        const int extra = 1 + (int)(cf_mt64_next(&rng) % 2u);
        clause[clen++] = (cf_mt64_next(&rng) & 1u) ? first : -first;
        while ((int)clen < 1 + extra) {
          const int var = 1 + (int)(cf_mt64_next(&rng) % (uint64_t)declared);
          bool duplicate = false;
          size_t j;
          for (j = 0; j < clen; ++j)
            duplicate = duplicate || clause[j] == var || clause[j] == -var;
          if (!duplicate)
            clause[clen++] = (cf_mt64_next(&rng) & 1u) ? var : -var;
        }
        pushn(&cnf, clause, clen);
      }
    }
    if (cf_mt64_next(&rng) % 4u == 0) { /* occasional units */
      const int units = 1 + (int)(cf_mt64_next(&rng) % 3u);
      int u;
      for (u = 0; u < units; ++u) {
        const int var = 1 + (int)(cf_mt64_next(&rng) % (uint64_t)declared);
        push1(&cnf, (cf_mt64_next(&rng) & 1u) ? var : -var);
      }
    }
    for (i = (int)cnf.len; i > 1; --i) {
      const size_t j = (size_t)(cf_mt64_next(&rng) % (uint64_t)i);
      CfIntVec tmp = cnf.clauses[i - 1];
      cnf.clauses[i - 1] = cnf.clauses[j];
      cnf.clauses[j] = tmp;
    }
    blocks = expect_equivalent(&cnf, declared, "random");
    if (blocks > 0) ++with_blocks;
    cf_cnf_formula_free(&cnf);
    if (fails > 20) return; /* keep the log bounded on systematic failure */
  }
  printf("feature-transform randomized: 200 trials, %d with blocks > 0\n",
         with_blocks);
  CHECK(with_blocks >= 30,
        "random suite actually exercised the transform (blocks>0 often)");
}

/* No-factor control: random width-4/6 clauses over 8 variables with
 * no planted structure. Detection is not asserted (0 blocks is
 * acceptable); soundness is: any block the detector does accept must
 * still give an equisatisfiable transform. */
static void no_factor_cases(void) {
  CfMt64 rng;
  int with_blocks = 0;
  int trial;
  printf("no_factor_cases\n");
  cf_mt64_seed(&rng, 0x5eed1234ULL);
  for (trial = 0; trial < 50; ++trial) {
    CfCnfFormula cnf;
    int i;
    size_t blocks;
    cf_cnf_formula_init(&cnf);
    for (i = 0; i < 24; ++i) {
      const int width = (cf_mt64_next(&rng) & 1u) ? 6 : 4;
      int32_t vars[6];
      int32_t clause[6];
      int nv = 0;
      while (nv < width) {
        const int var = 1 + (int)(cf_mt64_next(&rng) % 8u);
        bool dup = false;
        int j;
        for (j = 0; j < nv; ++j) dup = dup || vars[j] == var;
        if (!dup) vars[nv++] = var;
      }
      {
        int j;
        for (j = 0; j < width; ++j)
          clause[j] = (cf_mt64_next(&rng) & 1u) ? vars[j] : -vars[j];
      }
      pushn(&cnf, clause, (size_t)width);
    }
    blocks = expect_equivalent(&cnf, 8, "no-factor");
    if (blocks > 0) ++with_blocks;
    cf_cnf_formula_free(&cnf);
    if (fails > 20) return;
  }
  printf("feature-transform no-factor control: 50 trials, %d with blocks > 0 "
         "(equivalence asserted either way)\n",
         with_blocks);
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
  CfFeatureTransformResult result;
  void* (*real_malloc)(size_t) = cfp_malloc;
  void* (*real_calloc)(size_t, size_t) = cfp_calloc;
  void* (*real_realloc)(void*, size_t) = cfp_realloc;
  uint64_t total, n;
  char allowed[8] = {1, 1, 1, 1, 1, 1, 1, 0};
  printf("oom_cases\n");
  cf_cnf_formula_init(&block);
  planted_block(&block, 1, 6, 0, allowed, 8);

  /* Clean counting run: how many allocations does analyze make? */
  g_calls = 0;
  g_fail_at = 0;
  g_fired = 0;
  cfp_malloc = t_malloc;
  cfp_calloc = t_calloc;
  cfp_realloc = t_realloc;
  cf_feature_transform_result_init(&result);
  CHECK(cf_analyze_feature_transform(&block, 6, 0, NULL, &result),
        "oom clean counting run succeeds");
  total = g_calls;
  cfp_malloc = real_malloc;
  cfp_calloc = real_calloc;
  cfp_realloc = real_realloc;
  CHECK(result.has_transform, "oom clean run transformed the block");
  cf_feature_transform_result_free(&result);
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
    cf_feature_transform_result_init(&result);
    ok = cf_analyze_feature_transform(&block, 6, 0, NULL, &result);
    cfp_malloc = real_malloc;
    cfp_calloc = real_calloc;
    cfp_realloc = real_realloc;
    if (g_fired)
      CHECK(!ok, "injected failure %llu consumed as false",
            (unsigned long long)n);
    cf_feature_transform_result_free(&result);
  }
  g_fail_at = 0;
  cf_cnf_formula_free(&block);
}

int main(void) {
  hand_cases();
  edge_cases();
  random_cases();
  no_factor_cases();
  oom_cases();
  printf("test_cf_feature_transform: %d checks, %d failures\n", checks, fails);
  return fails != 0;
}
