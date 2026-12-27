/* test_cf_incremental.c - Phase 2a embeddable internal API tests:
 * cf_solve_with_assumptions + cf_assumption_core, cf_set_limits,
 * cf_clear_interrupt, cf_model, cf_set_variable_active,
 * cf_set_variable_scope/cf_set_synthesis_branching, and incremental
 * add-between-solves (CEGAR pattern). Behavioral spec mirrors
 * cdcl Solver semantics (synsat.cpp solve_internal/assumption core walk)
 * and the subset of tests/test_incremental_solver.cpp that needs no
 * proof recording/inprocessing. Verdicts and cores are cross-checked
 * against exhaustive enumeration (deterministic cf_mt64 seeds). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cf_solver.h"
#include "cf_mt64.h"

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

static CfSolver* new_solver(void) {
  CfSolver* s = cf_new();
  CfOptions o = cf_options_library_default();
  CHECK(s != NULL, "cf_new");
  CHECK(cf_configure(s, &o) == CF_OK, "cf_configure defaults");
  return s;
}
static void add_ok(CfSolver* s, const int32_t* lits, size_t n) {
  int r = cf_add_clause(s, lits, n);
  CHECK(r >= 0, "cf_add_clause rejected unexpectedly r=%d", r);
}
static int lit_holds(int32_t lit, unsigned mask) {
  int var = (lit < 0 ? -lit : lit) - 1;
  return (int)((mask >> var) & 1u) == (lit > 0);
}
static bool mask_satisfies(const int32_t (*cnf)[3], const int* lens, int ncnf,
                           const int32_t* assumptions, size_t na, unsigned mask) {
  for (size_t i = 0; i < na; i++)
    if (assumptions[i] != 0 && !lit_holds(assumptions[i], mask)) return false;
  for (int c = 0; c < ncnf; c++) {
    bool any = false;
    for (int j = 0; j < lens[c]; j++)
      if (lit_holds(cnf[c][j], mask)) any = true;
    if (!any) return false;
  }
  return true;
}
static bool brute_sat(const int32_t (*cnf)[3], const int* lens, int ncnf, int nvars,
                      const int32_t* assumptions, size_t na) {
  unsigned total = 1u << nvars;
  for (unsigned mask = 0; mask < total; mask++)
    if (mask_satisfies(cnf, lens, ncnf, assumptions, na, mask)) return true;
  return false;
}
static unsigned model_mask(const CfSolver* s, int nvars) {
  unsigned mask = 0;
  size_t len = 0;
  const int32_t* m = cf_model(s, &len);
  CHECK(len == (size_t)nvars, "model len=%zu want %d", len, nvars);
  if (m == NULL) return 0;
  for (int v = 0; v < nvars && (size_t)v < len; v++)
    if (m[v] > 0) mask |= 1u << v;
  return mask;
}
/* Core must be a deduped subset of assumptions that is itself UNSAT. */
static void check_core(const CfSolver* s, const int32_t (*cnf)[3], const int* lens,
                       int ncnf, int nvars, const int32_t* assumptions, size_t na) {
  size_t clen = 0;
  const int32_t* core = cf_assumption_core(s, &clen);
  for (size_t i = 0; i < clen; i++) {
    bool member = false;
    for (size_t j = 0; j < na; j++)
      if (assumptions[j] == core[i]) member = true;
    CHECK(member, "core lit %d not in assumptions", (int)core[i]);
    for (size_t j = i + 1; j < clen; j++)
      CHECK(core[i] != core[j], "core has duplicate lit %d", (int)core[i]);
  }
  CHECK(!brute_sat(cnf, lens, ncnf, nvars, core, clen),
        "core of length %zu is not UNSAT by enumeration", clen);
}
static bool core_contains(const CfSolver* s, int32_t lit) {
  size_t clen = 0;
  const int32_t* core = cf_assumption_core(s, &clen);
  for (size_t i = 0; i < clen; i++)
    if (core[i] == lit) return true;
  return false;
}

static void test_assumption_basics(void) {
  printf("test_assumption_basics\n");
  static const int32_t cnf[2][3] = {{1, 2, 0}, {-1, 2, 0}};
  static const int lens[2] = {2, 2};
  CfSolver* s = new_solver();
  add_ok(s, cnf[0], 2);
  add_ok(s, cnf[1], 2);

  const int32_t a_pos[] = {1};
  CHECK(cf_solve_with_assumptions(s, a_pos, 1) == CF_RESULT_SAT, "assume {1} SAT");
  size_t len = 0;
  const int32_t* m = cf_model(s, &len);
  CHECK(len == 2 && m != NULL && m[0] == 1, "model under {1}");
  CHECK(s->assumption_core.len == 0, "core empty on SAT");

  const int32_t a_neg[] = {-1};
  CHECK(cf_solve_with_assumptions(s, a_neg, 1) == CF_RESULT_SAT, "assume {-1} SAT");
  m = cf_model(s, &len);
  CHECK(len == 2 && m[0] == -1 && m[1] == 2, "model under {-1}");

  const int32_t a_bad[] = {-1, -2};
  CHECK(cf_solve_with_assumptions(s, a_bad, 2) == CF_RESULT_UNSAT,
        "assume {-1,-2} UNSAT");
  check_core(s, cnf, lens, 2, 2, a_bad, 2);
  CHECK(cf_model(s, &len) == s->model.data && len == 0, "model empty on UNSAT");

  /* UNSAT under assumptions must not poison the clause set. */
  CHECK(cf_solve(s) == CF_RESULT_SAT, "plain re-solve SAT after assumption UNSAT");

  const int32_t a_zero[] = {0, 2};
  CHECK(cf_solve_with_assumptions(s, a_zero, 2) == CF_RESULT_SAT,
        "zero assumption skipped");
  const int32_t a_dup[] = {1, 1};
  CHECK(cf_solve_with_assumptions(s, a_dup, 2) == CF_RESULT_SAT,
        "duplicate assumption SAT");
  /* Assumption on a not-yet-created variable ensures it (cdcl parity). */
  const int32_t a_new[] = {5};
  CHECK(cf_solve_with_assumptions(s, a_new, 1) == CF_RESULT_SAT,
        "assume fresh var5 SAT");
  m = cf_model(s, &len);
  CHECK(len == 5 && m[4] == 5, "fresh var5 in model");
  CHECK(s->variable_count == 5, "assumption ensured variables");
  CHECK(cf_solve_with_assumptions(s, NULL, 0) == CF_RESULT_SAT,
        "NULL/0 assumptions == plain solve");
  cf_free(s);
}

static void test_assumption_cores(void) {
  printf("test_assumption_cores\n");
  /* Root-refuted clauses: empty core under any assumptions. */
  {
    CfSolver* s = new_solver();
    const int32_t u1[] = {1};
    const int32_t u2[] = {-1};
    add_ok(s, u1, 1);
    CHECK(cf_add_clause(s, u2, 1) == 0, "contradictory unit rejected-inconsistent");
    const int32_t a[] = {1};
    CHECK(cf_solve_with_assumptions(s, a, 1) == CF_RESULT_UNSAT, "root UNSAT");
    CHECK(s->assumption_core.len == 0, "empty core at root refutation");
    CHECK(cf_solve_with_assumptions(s, NULL, 0) == CF_RESULT_UNSAT, "root UNSAT plain");
    CHECK(s->assumption_core.len == 0, "empty core plain UNSAT");
    cf_free(s);
  }
  /* Plain UNSAT by search (assumptions empty): empty core. */
  {
    CfSolver* s = new_solver();
    const int32_t c[4][3] = {{1, 2, 0}, {1, -2, 0}, {-1, 2, 0}, {-1, -2, 0}};
    for (int i = 0; i < 4; i++) add_ok(s, c[i], 2);
    CHECK(cf_solve(s) == CF_RESULT_UNSAT, "full-2var UNSAT");
    CHECK(s->assumption_core.len == 0, "empty core on plain UNSAT");
    cf_free(s);
  }
  /* Implied assumptions are skipped and never enter the core. */
  {
    static const int32_t cnf[2][3] = {{1, 0, 0}, {-1, 2, 0}};
    static const int lens[2] = {1, 2};
    CfSolver* s = new_solver();
    add_ok(s, cnf[0], 1);
    add_ok(s, cnf[1], 2);
    const int32_t a[] = {1, -2};
    CHECK(cf_solve_with_assumptions(s, a, 2) == CF_RESULT_UNSAT, "{1,-2} UNSAT");
    CHECK(core_contains(s, -2), "core contains -2");
    CHECK(!core_contains(s, 1), "core excludes already-true 1");
    check_core(s, cnf, lens, 2, 2, a, 2);
    cf_free(s);
  }
  /* Contradictory assumptions: core is the pair. */
  {
    static const int32_t cnf[1][3] = {{1, 2, 0}};
    static const int lens[1] = {2};
    CfSolver* s = new_solver();
    add_ok(s, cnf[0], 2);
    const int32_t a[] = {1, -1};
    CHECK(cf_solve_with_assumptions(s, a, 2) == CF_RESULT_UNSAT, "{1,-1} UNSAT");
    CHECK(core_contains(s, 1) && core_contains(s, -1), "core is {1,-1}");
    check_core(s, cnf, lens, 1, 2, a, 2);
    cf_free(s);
  }
  /* Propagation chain: {1,4} refutes via 1->2->3->-4. */
  {
    static const int32_t cnf[3][3] = {{-1, 2, 0}, {-2, 3, 0}, {-3, -4, 0}};
    static const int lens[3] = {2, 2, 2};
    CfSolver* s = new_solver();
    for (int i = 0; i < 3; i++) add_ok(s, cnf[i], 2);
    const int32_t a[] = {1, 4};
    CHECK(cf_solve_with_assumptions(s, a, 2) == CF_RESULT_UNSAT, "chain {1,4} UNSAT");
    CHECK(core_contains(s, 1) && core_contains(s, 4), "core is {1,4}");
    check_core(s, cnf, lens, 3, 4, a, 2);
    const int32_t a1[] = {1};
    CHECK(cf_solve_with_assumptions(s, a1, 1) == CF_RESULT_SAT, "chain {1} SAT");
    cf_free(s);
  }
}

static void test_incremental_adds(void) {
  printf("test_incremental_adds\n");
  /* Scripted CEGAR-style adds against a maintained clause list. */
  static int32_t cnf[8][3];
  static const int lens[8] = {2, 2, 1, 0, 0, 0, 0, 0};
  int ncnf = 0;
  CfSolver* s = new_solver();
  const int32_t c1[] = {1, 2}, c2[] = {2, 3};
  add_ok(s, c1, 2);
  memcpy(cnf[ncnf++], c1, sizeof(int32_t) * 2);
  add_ok(s, c2, 2);
  memcpy(cnf[ncnf++], c2, sizeof(int32_t) * 2);
  const int32_t a_neg2[] = {-2};
  CHECK(cf_solve_with_assumptions(s, a_neg2, 1) == CF_RESULT_SAT, "pre-add {-2} SAT");
  CHECK(mask_satisfies(cnf, lens, ncnf, a_neg2, 1, model_mask(s, 3)),
        "pre-add model satisfies CNF+assumptions");

  const int32_t c3[] = {-2};
  add_ok(s, c3, 1);
  memcpy(cnf[ncnf++], c3, sizeof(int32_t) * 1);
  CHECK(cf_solve(s) == CF_RESULT_SAT, "post-add plain SAT");
  CHECK(mask_satisfies(cnf, lens, ncnf, NULL, 0, model_mask(s, 3)),
        "post-add model satisfies");
  /* Assumptions stay valid after adds; root unit -2 makes {2} UNSAT with
   * the single-literal core {-2}... {2} itself is false at the root. */
  const int32_t a2[] = {2};
  CHECK(cf_solve_with_assumptions(s, a2, 1) == CF_RESULT_UNSAT, "post-add {2} UNSAT");
  CHECK(s->assumption_core.len == 1 && core_contains(s, 2), "core is {2}");
  check_core(s, cnf, lens, ncnf, 3, a2, 1);
  CHECK(cf_solve(s) == CF_RESULT_SAT, "plain SAT survives assumption UNSAT");
  cf_free(s);

  /* Blocking the current model row excludes it on re-solve (CEGAR step)
   * on a looser formula with several models. */
  {
    static int32_t cnf2[4][3];
    static const int lens2[4] = {2, 2, 3, 0};
    int n2 = 0;
    CfSolver* s2 = new_solver();
    add_ok(s2, c1, 2);
    memcpy(cnf2[n2++], c1, sizeof(int32_t) * 2);
    add_ok(s2, c2, 2);
    memcpy(cnf2[n2++], c2, sizeof(int32_t) * 2);
    CHECK(cf_solve(s2) == CF_RESULT_SAT, "block setup SAT");
    unsigned first = model_mask(s2, 3);
    size_t len = 0;
    const int32_t* m = cf_model(s2, &len);
    int32_t block[3];
    for (int v = 0; v < 3; v++) block[v] = -(m[v] > 0 ? v + 1 : -(v + 1));
    add_ok(s2, block, 3);
    memcpy(cnf2[n2++], block, sizeof(block));
    CHECK(cf_solve(s2) == CF_RESULT_SAT, "blocked-row re-solve SAT");
    unsigned second = model_mask(s2, 3);
    CHECK(second != first, "blocked row excluded");
    CHECK(mask_satisfies(cnf2, lens2, n2, NULL, 0, second),
          "blocked-row model satisfies");
    cf_free(s2);
  }
}

static void test_random_differential(void) {
  printf("test_random_differential\n");
  enum { NVARS = 6, MAXC = 24 };
  static const int32_t assume_sets[5][2] = {
      {1, 2}, {-1, 2}, {1, -2}, {-1, -2}, {0, 0}};
  static const size_t assume_lens[5] = {2, 2, 2, 2, 0};
  CfMt64 rng;
  cf_mt64_seed(&rng, 0x5eed1234ULL);
  for (int trial = 0; trial < 48; trial++) {
    int32_t cnf[MAXC][3];
    int lens[MAXC];
    int ncnf = 0;
    CfSolver* s = new_solver();
    CHECK(cf_ensure_variable(s, NVARS, true) == CF_OK, "ensure 6");
    for (int phase = 0; phase < 2; phase++) {
      int add = phase == 0 ? 18 : 4;
      for (int i = 0; i < add; i++) {
        int width = 2 + (int)(cf_mt64_next(&rng) % 2u);
        for (int j = 0; j < width; j++) {
          int v = 1 + (int)(cf_mt64_next(&rng) % NVARS);
          cnf[ncnf][j] = (cf_mt64_next(&rng) & 1u) ? v : -v;
        }
        lens[ncnf] = width;
        int r = cf_add_clause(s, cnf[ncnf], (size_t)width);
        CHECK(r >= 0, "random add r=%d", r);
        ncnf++;
      }
      for (int ai = 0; ai < 5; ai++) {
        const int32_t* a = assume_sets[ai];
        size_t na = assume_lens[ai];
        bool want_sat = brute_sat(cnf, lens, ncnf, NVARS, a, na);
        int r = cf_solve_with_assumptions(s, a, na);
        CHECK(r == (want_sat ? CF_RESULT_SAT : CF_RESULT_UNSAT),
              "trial %d phase %d assumptions %d verdict r=%d want_sat=%d",
              trial, phase, ai, r, (int)want_sat);
        if (want_sat && r == CF_RESULT_SAT) {
          CHECK(mask_satisfies(cnf, lens, ncnf, a, na, model_mask(s, NVARS)),
                "trial %d phase %d assumptions %d model invalid", trial, phase, ai);
          CHECK(s->assumption_core.len == 0, "SAT core empty");
        } else if (!want_sat && r == CF_RESULT_UNSAT) {
          check_core(s, cnf, lens, ncnf, NVARS, a, na);
        }
      }
      bool want_plain = brute_sat(cnf, lens, ncnf, NVARS, NULL, 0);
      int r = cf_solve(s);
      CHECK(r == (want_plain ? CF_RESULT_SAT : CF_RESULT_UNSAT),
            "trial %d phase %d plain verdict", trial, phase);
    }
    cf_free(s);
  }
}

static void test_limits_and_interrupt(void) {
  printf("test_limits_and_interrupt\n");
  /* PHP(6,5): UNSAT, needs conflicts; a 1-conflict budget stops it. */
  {
    CfSolver* s = new_solver();
    for (int p = 0; p < 6; p++) {
      int32_t clause[5];
      for (int h = 0; h < 5; h++) clause[h] = p * 5 + h + 1;
      add_ok(s, clause, 5);
    }
    for (int h = 0; h < 5; h++)
      for (int p = 0; p < 6; p++)
        for (int q = p + 1; q < 6; q++) {
          const int32_t clause[2] = {-(p * 5 + h + 1), -(q * 5 + h + 1)};
          add_ok(s, clause, 2);
        }
    cf_set_limits(s, 1, 0);
    CHECK(cf_solve(s) == CF_RESULT_UNKNOWN, "conflict limit 1 -> UNKNOWN");
    CHECK(cf_solve(s) == CF_RESULT_UNKNOWN, "limits are per-solve relative");
    cf_set_limits(s, 0, 0);
    CHECK(cf_solve(s) == CF_RESULT_UNSAT, "unlimited PHP(6,5) UNSAT");
    cf_free(s);
  }
  /* Propagation limit: decisions drive binary propagations in-solve. */
  {
    CfSolver* s = new_solver();
    const int32_t chain[4][2] = {{1, 2}, {-2, 3}, {-3, 4}, {-4, 5}};
    for (int i = 0; i < 4; i++) add_ok(s, chain[i], 2);
    cf_set_limits(s, 0, 1);
    CHECK(cf_solve(s) == CF_RESULT_UNKNOWN, "propagation limit 1 -> UNKNOWN");
    cf_set_limits(s, 0, 0);
    CHECK(cf_solve(s) == CF_RESULT_SAT, "chain SAT unlimited");
    size_t len = 0;
    const int32_t* m = cf_model(s, &len);
    CHECK(len == 5 && m[0] == 1 && m[4] == 5, "chain model all true");
    cf_free(s);
  }
  /* Preset interrupt: UNKNOWN until cleared (deterministic, no thread). */
  {
    CfSolver* s = new_solver();
    const int32_t c1[] = {1, 2}, c2[] = {-1, 2};
    add_ok(s, c1, 2);
    add_ok(s, c2, 2);
    cf_solver_interrupt(s);
    CHECK(cf_solver_is_interrupted(s), "interrupt flag set");
    CHECK(cf_solve(s) == CF_RESULT_UNKNOWN, "interrupted solve UNKNOWN");
    size_t len = 99;
    (void)cf_model(s, &len);
    CHECK(len == 0, "model empty after UNKNOWN");
    cf_clear_interrupt(s);
    CHECK(!cf_solver_is_interrupted(s), "interrupt cleared");
    const int32_t a[] = {-1};
    CHECK(cf_solve_with_assumptions(s, a, 1) == CF_RESULT_SAT,
          "post-clear assumption SAT");
    cf_solver_interrupt(s);
    CHECK(cf_solve_with_assumptions(s, a, 1) == CF_RESULT_UNKNOWN,
          "re-interrupted assumption solve UNKNOWN");
    cf_clear_interrupt(s);
    CHECK(cf_solve_with_assumptions(s, a, 1) == CF_RESULT_SAT, "re-cleared SAT");
    cf_free(s);
  }
}

static void test_inactive_variables(void) {
  printf("test_inactive_variables\n");
  /* Reserved-inactive variable: never branched, default-false in model,
   * but assignable by assumption (cdcl reserve/set_variable_active). */
  {
    static const int32_t cnf[2][3] = {{1, 2, 0}, {-1, 2, 0}};
    static const int lens[2] = {2, 2};
    CfSolver* s = new_solver();
    CHECK(cf_ensure_variable(s, 4, false) == CF_OK, "reserve 1..4 inactive");
    /* Variables 1,2 become Referenced via clauses; 3 stays Active after
     * explicit reactivation (the row-activation pattern, synthesis.cpp:2128);
     * 4 stays Inactive. */
    CHECK(cf_set_variable_active(s, 3, true) == CF_OK, "activate 3");
    add_ok(s, cnf[0], 2);
    add_ok(s, cnf[1], 2);
    CHECK(cf_solve(s) == CF_RESULT_SAT, "inactive-mix SAT");
    unsigned mask = model_mask(s, 4);
    CHECK(mask_satisfies(cnf, lens, 2, NULL, 0, mask), "model satisfies");
    const int32_t* m = cf_model(s, NULL);
    CHECK(m != NULL && m[3] == -4, "inactive var4 defaults false in model");
    const int32_t a4[] = {4};
    CHECK(cf_solve_with_assumptions(s, a4, 1) == CF_RESULT_SAT,
          "assume inactive {4} SAT");
    m = cf_model(s, NULL);
    CHECK(m != NULL && m[3] == 4, "inactive var4 true by assumption");
    const int32_t an4[] = {-4};
    CHECK(cf_solve_with_assumptions(s, an4, 1) == CF_RESULT_SAT,
          "assume inactive {-4} SAT");
    /* Referenced stickiness: after clause use, deactivation is a no-op. */
    const int32_t c3[] = {3, 1};
    add_ok(s, c3, 2);
    CHECK(cf_set_variable_active(s, 3, false) == CF_OK, "deactivate referenced");
    CHECK(cf_pick_branch_pub(s) >= 0, "referenced var1 still branchable");
    cf_free(s);
  }
  /* Branching exclusion / referenced stickiness via the pick hook. */
  {
    CfSolver* s = new_solver();
    CHECK(cf_ensure_variable(s, 2, true) == CF_OK, "ensure 2");
    CHECK(cf_set_variable_active(s, 1, false) == CF_OK, "deactivate 1");
    CHECK(cf_pick_branch_pub(s) == 1, "inactive var1 excluded from branching");
    cf_free(s);
    s = new_solver();
    CHECK(cf_ensure_variable(s, 2, true) == CF_OK, "ensure 2 (b)");
    const int32_t c[] = {1, 2};
    add_ok(s, c, 2);
    CHECK(cf_set_variable_active(s, 1, false) == CF_OK, "deactivate referenced 1");
    CHECK(cf_pick_branch_pub(s) == 0, "referenced var1 remains branchable");
    cf_free(s);
    s = new_solver();
    CHECK(cf_set_variable_active(s, 0, true) == CF_INVALID, "var 0 invalid");
    CHECK(cf_set_variable_active(s, -3, true) == CF_INVALID, "negative var invalid");
    cf_free(s);
  }
}

static void test_variable_scopes(void) {
  printf("test_variable_scopes\n");
  /* Scope-reduce metadata from set scopes (compute at attach + dirty
   * refresh at solve). */
  {
    CfSolver* s = cf_new();
    CfOptions o = cf_options_library_default();
    o.reduce_policy = CF_RED_SCOPE;
    CHECK(s != NULL && cf_configure(s, &o) == CF_OK, "scope-policy configure");
    CHECK(cf_set_variable_scope(s, 1, CF_ROLE_FANIN_SELECTOR, 0, 5) == CF_OK,
          "scope var1");
    CHECK(cf_set_variable_scope(s, 2, CF_ROLE_TRUTH_VALUE, 0, 7) == CF_OK,
          "scope var2");
    CHECK(cf_set_variable_scope(s, 3, CF_ROLE_GATE_OPERATION, 2, -1) == CF_OK,
          "scope var3");
    CHECK(s->variable_count == 3, "set scope ensures variables");
    const int32_t c0[] = {1, 2, 3};
    const int32_t c1[] = {1, -2};
    add_ok(s, c0, 3);
    add_ok(s, c1, 2);
    CHECK(cf_solve(s) == CF_RESULT_SAT, "scoped solve SAT");
    CHECK(s->scope_meta_len == 2, "scope metadata sized");
    const CfClauseMeta* m0 = &s->scope_meta[0];
    CHECK(m0->gate_scope == 2 && m0->row_scope == 2 && m0->role_kinds == 3,
          "meta0 scopes gate=%d row=%d kinds=%d", (int)m0->gate_scope,
          (int)m0->row_scope, (int)m0->role_kinds);
    CHECK(m0->role_histogram[CF_ROLE_FANIN_SELECTOR] == 1 &&
              m0->role_histogram[CF_ROLE_TRUTH_VALUE] == 1 &&
              m0->role_histogram[CF_ROLE_GATE_OPERATION] == 1 &&
              m0->role_histogram[CF_ROLE_UNKNOWN] == 0,
          "meta0 histogram");
    const CfClauseMeta* m1 = &s->scope_meta[1];
    CHECK(m1->gate_scope == 1 && m1->row_scope == 2 && m1->role_kinds == 2,
          "meta1 scopes");
    cf_free(s);
  }
  /* Scopes assigned after clauses refresh once at solve (dirty path). */
  {
    CfSolver* s = cf_new();
    CfOptions o = cf_options_library_default();
    o.reduce_policy = CF_RED_SCOPE;
    CHECK(s != NULL && cf_configure(s, &o) == CF_OK, "scope configure (b)");
    const int32_t c0[] = {1, 2};
    add_ok(s, c0, 2);
    CHECK(cf_set_variable_scope(s, 1, CF_ROLE_AUXILIARY, 9, 3) == CF_OK,
          "late scope var1");
    CHECK(cf_solve(s) == CF_RESULT_SAT, "late-scope solve SAT");
    const CfClauseMeta* m0 = &s->scope_meta[0];
    CHECK(m0->gate_scope == 1 && m0->row_scope == 1 &&
              m0->role_histogram[CF_ROLE_AUXILIARY] == 1 &&
              m0->role_histogram[CF_ROLE_UNKNOWN] == 1 && m0->role_kinds == 2,
          "dirty refresh meta gate=%d row=%d", (int)m0->gate_scope,
          (int)m0->row_scope);
    cf_free(s);
  }
  /* Synthesis-branching multipliers change the pick; off keeps ties. */
  {
    CfSolver* s = new_solver();
    CHECK(cf_ensure_variable(s, 2, true) == CF_OK, "ensure 2 (scopes)");
    CHECK(cf_set_variable_scope(s, 1, CF_ROLE_AUXILIARY, -1, -1) == CF_OK, "aux");
    CHECK(cf_set_variable_scope(s, 2, CF_ROLE_GATE_OPERATION, -1, -1) == CF_OK,
          "gateop");
    CHECK(cf_pick_branch_pub(s) == 0, "no synthesis branching: creation tie");
    cf_free(s);
    s = new_solver();
    CHECK(cf_ensure_variable(s, 2, true) == CF_OK, "ensure 2 (scopes b)");
    cf_set_synthesis_branching(s, true);
    CHECK(cf_set_variable_scope(s, 1, CF_ROLE_AUXILIARY, -1, -1) == CF_OK, "aux b");
    CHECK(cf_set_variable_scope(s, 2, CF_ROLE_GATE_OPERATION, -1, -1) == CF_OK,
          "gateop b");
    CHECK(cf_pick_branch_pub(s) == 1, "synthesis branching prefers GateOperation");
    cf_free(s);
  }
  /* Invalid roles/variables rejected without state change. */
  {
    CfSolver* s = new_solver();
    CHECK(cf_set_variable_scope(s, 1, 99, 0, 0) == CF_INVALID, "role 99 invalid");
    CHECK(cf_set_variable_scope(s, 1, -1, 0, 0) == CF_INVALID, "role -1 invalid");
    CHECK(cf_set_variable_scope(s, 0, CF_ROLE_UNKNOWN, 0, 0) == CF_INVALID,
          "var 0 invalid");
    CHECK(s->variable_count == 0, "invalid scopes did not ensure");
    cf_free(s);
  }
}

static void test_invalid_assumptions_and_accessors(void) {
  printf("test_invalid_assumptions_and_accessors\n");
  CfSolver* s = new_solver();
  const int32_t c1[] = {1, 2};
  add_ok(s, c1, 2);
  CHECK(cf_solve(s) == CF_RESULT_SAT, "seed SAT for state checks");
  size_t before = s->model.len;
  const int32_t a_null[] = {1};
  CHECK(cf_solve_with_assumptions(s, NULL, 2) == CF_SOLVE_INVALID,
        "NULL buffer invalid");
  CHECK(s->model.len == before, "invalid call left model untouched");
  const int32_t a_min[] = {INT32_MIN};
  CHECK(cf_solve_with_assumptions(s, a_min, 1) == CF_SOLVE_INVALID,
        "INT32_MIN invalid");
  const int32_t a_big[] = {2000000000};
  CHECK(cf_solve_with_assumptions(s, a_big, 1) == CF_SOLVE_INVALID,
        "oversized literal invalid");
  CHECK(s->model.len == before, "invalid calls left state untouched");
  CHECK(cf_solve_with_assumptions(s, a_null, 1) == CF_RESULT_SAT,
        "solver usable after invalid calls");
  CHECK(cf_solve_with_assumptions(NULL, a_null, 1) == CF_SOLVE_INVALID,
        "NULL solver invalid");
  size_t len = 77;
  CHECK(cf_model(NULL, &len) == NULL && len == 0, "cf_model NULL-safe");
  CHECK(cf_assumption_core(NULL, &len) == NULL && len == 0, "cf_core NULL-safe");
  CHECK(cf_model(s, NULL) != NULL, "cf_model NULL out_len ok");
  CHECK(cf_assumption_core(s, NULL) == s->assumption_core.data ||
            s->assumption_core.len == 0,
        "cf_core accessor consistent");
  cf_free(s);
}

int main(void) {
  test_assumption_basics();
  test_assumption_cores();
  test_incremental_adds();
  test_random_differential();
  test_limits_and_interrupt();
  test_inactive_variables();
  test_variable_scopes();
  test_invalid_assumptions_and_accessors();
  printf("test_cf_incremental: %d checks, %d failures\n", checks, fails);
  return fails != 0;
}
