/* test_cf_inprocess.c - Phase 9 inprocessing lane tests.
 *
 * Source intents transliterated from the C++ suite
 * (tests/test_incremental_solver.cpp; there is no test_inprocess*.cpp):
 *   - elimination_guards(): freeze + eliminate, eliminated-variable
 *     refusals on add_clause/import_clause/freeze/assumptions, model
 *     reconstruction. NOT PORTED: the native at-most-one clauses of
 *     that test (cfull has no native AMO storage; cf_amo_reason is
 *     the unreachable stub) and its clause-exchange section.
 *   - eliminate_per_round_cap(): cap=1 eliminates strictly fewer
 *     variables than uncapped inside rounds*cap+slack, models valid.
 *   - compare_with_enumeration(): 128-trial LRUP+inprocess vs
 *     exhaustive enumeration over assumption sets, with the LRUP
 *     proof (required = negated-assumption exclusion) checked by
 *     the renamed cf_xgchk_* checker copy in cfull_lib. Trial count
 *     reduced to 64 for CTest time; random draws come from cf_mt64
 *     at a fixed seed (oracle logic transliterated, draw sequence
 *     differs from std::mt19937 as in the other cf tests).
 * Not ported from C++: competitive_paths/cube sections of
 * test_incremental_solver.cpp (Phase 11), exchange_reapplies_
 * assumptions (the clause-exchange API exists for competitive
 * sharing; this unit scenario is unported),
 * cube_recovers_from_worker_startup_failure (process-startup
 * timing; cf_cube_search has no equivalent case), and the
 * solver_cli.cmake fence/lanes sections (gated externally against
 * synsat_cpp in the Phase 9 oracle battery, see phase9 report).
 *
 * Added here (Phase 9 gate): per-lane differential vs brute force
 * (each lane alone + combined, verdicts and original-formula model
 * validity), substitute smoke, frozen-variable respect, DRUP fence
 * (inprocessing disabled, rounds stay zero), statistics zero when
 * inprocessing is off, and a stall-sampler smoke run.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cf_inprocess.h"
#include "cf_mt64.h"
#include "cf_solver.h"

/* Renamed LRUP checker declarations (cfull_lib compiles cf_lrup.c
 * with every export renamed cf_xgchk_*; see cfull/CMakeLists.txt). */
#define cf_cancel_flag_init cf_xgchk_cancel_flag_init
#define cf_cancel_set cf_xgchk_cancel_set
#define cf_cancel_is_set cf_xgchk_cancel_is_set
#define cf_now_ms cf_xgchk_now_ms
#define cf_deadline_from_now_ms cf_xgchk_deadline_from_now_ms
#define cf_deadline_poll cf_xgchk_deadline_poll
#define cf_lrup_clause_id cf_xgchk_lrup_clause_id
#define cf_lrup_result_init cf_xgchk_lrup_result_init
#define cf_check_lrup cf_xgchk_check_lrup
#define cf_check_lrup_binary cf_xgchk_check_lrup_binary
#define cf_check_lrup_steps cf_xgchk_check_lrup_steps
#define cf_check_lrup_steps_source cf_xgchk_check_lrup_steps_source
#include "cf_cnf.h"
#include "cf_lrup.h"
#undef cf_cancel_flag_init
#undef cf_cancel_set
#undef cf_cancel_is_set
#undef cf_now_ms
#undef cf_deadline_from_now_ms
#undef cf_deadline_poll
#undef cf_lrup_clause_id
#undef cf_lrup_result_init
#undef cf_check_lrup
#undef cf_check_lrup_binary
#undef cf_check_lrup_steps
#undef cf_check_lrup_steps_source
#include "cf_util.h"

static int g_checks = 0;
static int g_fails = 0;
#define CHECK(cond, ...)                                                     \
  do {                                                                       \
    ++g_checks;                                                              \
    if (!(cond)) {                                                           \
      ++g_fails;                                                             \
      printf("  FAIL %s:%d: ", __FILE__, __LINE__);                           \
      printf(__VA_ARGS__);                                                   \
      printf("\n");                                                          \
    }                                                                        \
  } while (0)

#define T_MAXVARS 12
#define T_MAXCLAUSES 96
typedef struct {
  int32_t lits[8];
  int n;
} TClause;
typedef struct {
  TClause clauses[T_MAXCLAUSES];
  int n_clauses;
  int nvars;
} TFormula;

static void tf_add(TFormula* f, const int32_t* lits, int n) {
  TClause* c = &f->clauses[f->n_clauses++];
  c->n = n;
  for (int i = 0; i < n; i++) {
    c->lits[i] = lits[i];
    int av = lits[i] < 0 ? -lits[i] : lits[i];
    if (av > f->nvars) f->nvars = av;
  }
}
static bool tf_satisfies_mask(const TFormula* f, uint32_t mask,
                              const int32_t* assumptions, int n_assumptions) {
  for (int i = 0; i < n_assumptions; i++) {
    int32_t lit = assumptions[i];
    bool holds = (((mask >> (abs(lit) - 1)) & 1u) != 0) == (lit > 0);
    if (!holds) return false;
  }
  for (int ci = 0; ci < f->n_clauses; ci++) {
    const TClause* c = &f->clauses[ci];
    bool ok = false;
    for (int i = 0; i < c->n; i++) {
      int32_t lit = c->lits[i];
      if ((((mask >> (abs(lit) - 1)) & 1u) != 0) == (lit > 0)) ok = true;
    }
    if (c->n == 0) ok = false;
    if (!ok) return false;
  }
  return true;
}
static bool tf_brute_sat(const TFormula* f, const int32_t* assumptions,
                         int n_assumptions) {
  uint32_t total = 1u << f->nvars;
  for (uint32_t mask = 0; mask < total; mask++)
    if (tf_satisfies_mask(f, mask, assumptions, n_assumptions)) return true;
  return false;
}
static bool tf_model_valid(const TFormula* f, const int32_t* model, size_t len,
                           const int32_t* assumptions, int n_assumptions) {
  if (len < (size_t)f->nvars) return false;
  uint32_t mask = 0;
  for (int v = 0; v < f->nvars; v++)
    if (model[v] > 0) mask |= 1u << v;
  return tf_satisfies_mask(f, mask, assumptions, n_assumptions);
}
static CfSolver* tf_new_solver(const TFormula* f) {
  CfSolver* s = cf_new();
  if (s == NULL) return NULL;
  if (f->nvars > 0 && cf_ensure_variable(s, f->nvars, true) != CF_OK) {
    cf_free(s);
    return NULL;
  }
  for (int i = 0; i < f->n_clauses; i++) {
    int rc = cf_add_clause(s, f->clauses[i].lits, (size_t)f->clauses[i].n);
    if (rc < 0) {
      cf_free(s);
      return NULL;
    }
  }
  return s;
}
static bool tf_build_checker(const TFormula* f, CfCnf* out) {
  const int32_t* ptrs[T_MAXCLAUSES];
  size_t lens[T_MAXCLAUSES];
  for (int i = 0; i < f->n_clauses; i++) {
    ptrs[i] = f->clauses[i].lits;
    lens[i] = (size_t)f->clauses[i].n;
  }
  return cf_cnf_from_clauses(ptrs, lens, (size_t)f->n_clauses, -1, out);
}
static void tf_check_lrup(CfSolver* s, const TFormula* f, const int32_t* exclusion,
                          int n_exclusion) {
  CfCnf cnf;
  FILE* proof;
  char err[256] = "";
  CfClauseRef required;
  CfLrupResult check;
  CHECK(tf_build_checker(f, &cnf), "build checker cnf");
  proof = cfcert_tmpfile();
  CHECK(proof != NULL, "tmpfile");
  if (proof == NULL) {
    cf_cnf_free(&cnf);
    return;
  }
  CHECK(cf_write_lrup(proof, s, err, sizeof(err)), "write lrup: %s", err);
  rewind(proof);
  required.lits = exclusion;
  required.len = (size_t)n_exclusion;
  cf_xgchk_lrup_result_init(&check);
  check = cf_xgchk_check_lrup(&cnf, proof, n_exclusion > 0 ? &required : NULL,
                              n_exclusion > 0 ? 1 : 0, CF_NO_DEADLINE);
  CHECK(check.ok, "lrup check ok (%s)", check.message);
  fclose(proof);
  cf_cnf_free(&cnf);
}

/* ---------- elimination_guards (adapted; no native AMO) ---------- */
static void test_elimination_guards(void) {
  CfInprocessOptions opts = {0};
  CfSolver* s = cf_new();
  int32_t before;
  int32_t clause12[2] = {1, 2};
  int32_t bad[2] = {5, -1};
  int32_t assum[1] = {-1};
  int32_t assum2[1] = {2};
  size_t model_len = 0;
  const int32_t* model;
  printf("test_elimination_guards\n");
  CHECK(s != NULL, "cf_new");
  if (s == NULL) return;
  opts.eliminate = 1;
  cf_set_inprocessing(s, &opts);
  CHECK(cf_freeze_variable(s, 2) == CF_OK, "freeze 2");
  CHECK(cf_freeze_variable(s, 0) == CF_INVALID, "freeze 0 invalid");
  CHECK(cf_add_clause(s, clause12, 2) == 1, "add {1,2}");
  CHECK(cf_solve(s) == CF_RESULT_SAT, "solve SAT");
  CHECK(cf_variable_eliminated(s, 1), "pure variable 1 eliminated");
  CHECK(!cf_variable_eliminated(s, 2), "frozen variable 2 kept");
  model = cf_model(s, &model_len);
  CHECK(model_len >= 2 && model[1] > 0, "model reconstruction keeps frozen var");
  before = s->variable_count;
  CHECK(cf_add_clause(s, bad, 2) == -1, "add with eliminated var refused");
  CHECK(s->variable_count == before, "refused add grew the model");
  CHECK(cf_freeze_variable(s, 1) == CF_INVALID, "freeze eliminated refused");
  CHECK(cf_import_clause(s, bad, 2, NULL) == CF_INVALID,
        "import with eliminated var refused");
  CHECK(cf_solve_with_assumptions(s, assum, 1) == CF_SOLVE_INVALID,
        "assumption on eliminated var refused");
  CHECK(cf_solve_with_assumptions(s, assum2, 1) == CF_RESULT_SAT,
        "solve under frozen assumption still works");
  cf_free(s);
}

/* ---------- eliminate_per_round_cap (transliterated) ---------- */
static void run_elim_cap_case(uint64_t cap, uint64_t* eliminated, uint64_t* rounds,
                              TFormula* model_out, int* model_n,
                              bool* verdict_sat) {
  TFormula f;
  CfInprocessOptions opts = {0};
  CfSolver* s;
  int32_t core[3][3] = {{1, 2, 0}, {-1, -2, 0}, {1, -2, 0}};
  int core_n[3] = {2, 2, 2};
  memset(&f, 0, sizeof(f));
  for (int i = 0; i < 3; i++) tf_add(&f, core[i], core_n[i]);
  for (int v = 3; v <= 9; v++) {
    int32_t c1[2] = {v, 1};
    int32_t c2[2] = {v, -2};
    tf_add(&f, c1, 2);
    tf_add(&f, c2, 2);
  }
  *model_n = f.nvars;
  *verdict_sat = tf_brute_sat(&f, NULL, 0);
  opts.eliminate = 1;
  opts.eliminate_per_round = cap;
  s = tf_new_solver(&f);
  CHECK(s != NULL, "elim-cap solver");
  if (s == NULL) return;
  cf_set_inprocessing(s, &opts);
  CHECK(cf_freeze_variable(s, 1) == CF_OK, "freeze 1");
  CHECK(cf_freeze_variable(s, 2) == CF_OK, "freeze 2");
  {
    int result = cf_solve(s);
    size_t mlen = 0;
    const int32_t* m = cf_model(s, &mlen);
    CHECK(result == (*verdict_sat ? CF_RESULT_SAT : CF_RESULT_UNSAT),
          "elim-cap verdict vs brute force");
    if (result == CF_RESULT_SAT) {
      CHECK(tf_model_valid(&f, m, mlen, NULL, 0), "elim-cap model satisfies");
      (void)model_out;
    }
  }
  *eliminated = s->stats.eliminated_variables;
  *rounds = s->stats.inprocess_rounds;
  cf_free(s);
}
static void test_eliminate_per_round_cap(void) {
  uint64_t uncapped_eliminated = 0, uncapped_rounds = 0;
  uint64_t capped_eliminated = 0, capped_rounds = 0;
  bool sat = false;
  int mn = 0;
  printf("test_eliminate_per_round_cap\n");
  run_elim_cap_case(0, &uncapped_eliminated, &uncapped_rounds, NULL, &mn, &sat);
  CHECK(sat, "elim-cap premise SAT");
  CHECK(uncapped_eliminated >= 5,
        "uncapped elimination removes at least 5 (got %llu)",
        (unsigned long long)uncapped_eliminated);
  run_elim_cap_case(1, &capped_eliminated, &capped_rounds, NULL, &mn, &sat);
  CHECK(capped_eliminated <= capped_rounds * 1 + 1,
        "cap=1 eliminated %llu > rounds*1+1 (%llu)",
        (unsigned long long)capped_eliminated, (unsigned long long)capped_rounds);
  CHECK(capped_eliminated >= 1 && capped_eliminated < uncapped_eliminated,
        "cap=1 eliminates some but strictly fewer (%llu vs %llu)",
        (unsigned long long)capped_eliminated,
        (unsigned long long)uncapped_eliminated);
}

/* ---------- compare_with_enumeration (transliterated) ---------- */
static void test_compare_with_enumeration(void) {
  CfMt64 rng;
  const int variables = 6;
  const int trials = 64;
  int32_t assumption_sets[5][2] = {{1, 2}, {-1, 2}, {1, -2}, {-1, -2}, {0, 0}};
  int assumption_n[5] = {2, 2, 2, 2, 0};
  printf("test_compare_with_enumeration\n");
  cf_mt64_seed(&rng, 0x5a7u);
  for (int trial = 0; trial < trials; trial++) {
    TFormula f;
    CfInprocessOptions opts = {0};
    CfSolver* s;
    memset(&f, 0, sizeof(f));
    f.nvars = variables;
    for (int i = 0; i < 18; i++) {
      int32_t clause[3];
      int width = 2 + (int)(cf_mt64_next(&rng) % 2);
      for (int j = 0; j < width; j++) {
        int32_t v = 1 + (int32_t)(cf_mt64_next(&rng) % 6);
        clause[j] = (cf_mt64_next(&rng) & 1u) ? v : -v;
      }
      tf_add(&f, clause, width);
    }
    opts.probe = 1;
    opts.vivify = 1;
    opts.subsume = 1;
    opts.eliminate = 1;
    s = cf_new();
    CHECK(s != NULL, "enum solver");
    if (s == NULL) return;
    CHECK(cf_enable_lrup(s) == CF_OK, "enable lrup");
    cf_set_inprocessing(s, &opts);
    CHECK(cf_freeze_variable(s, 1) == CF_OK, "freeze 1");
    CHECK(cf_freeze_variable(s, 2) == CF_OK, "freeze 2");
    CHECK(cf_ensure_variable(s, variables, true) == CF_OK, "ensure 6");
    for (int i = 0; i < f.n_clauses; i++)
      CHECK(cf_add_clause(s, f.clauses[i].lits, (size_t)f.clauses[i].n) >= 0,
            "enum add clause");
    for (int a = 0; a < 5; a++) {
      bool sat = tf_brute_sat(&f, assumption_sets[a], assumption_n[a]);
      int result = cf_solve_with_assumptions(s, assumption_sets[a],
                                             (size_t)assumption_n[a]);
      CHECK(result == (sat ? CF_RESULT_SAT : CF_RESULT_UNSAT),
            "trial %d assumptions %d verdict", trial, a);
      if (result == CF_RESULT_SAT) {
        size_t mlen = 0;
        const int32_t* m = cf_model(s, &mlen);
        CHECK(tf_model_valid(&f, m, mlen, assumption_sets[a], assumption_n[a]),
              "trial %d reconstructed model valid", trial);
      } else if (result == CF_RESULT_UNSAT) {
        int32_t exclusion[2];
        for (int i = 0; i < assumption_n[a]; i++)
          exclusion[i] = -assumption_sets[a][i];
        tf_check_lrup(s, &f, exclusion, assumption_n[a]);
      }
    }
    cf_free(s);
    if (g_fails > 20) return; /* keep output bounded on systemic failure */
  }
}

/* ---------- per-lane differential vs brute force ---------- */
static void test_lane_differential(void) {
  struct LaneCase {
    const char* name;
    int probe, vivify, subsume, eliminate, substitute, anytime;
  };
  struct LaneCase cases[8] = {
      {"off", 0, 0, 0, 0, 0, 0},
      {"probe", 1, 0, 0, 0, 0, 0},
      {"vivify", 0, 1, 0, 0, 0, 1},
      {"subsume", 0, 0, 1, 0, 0, 0},
      {"eliminate", 0, 0, 0, 1, 0, 0},
      {"substitute", 0, 0, 0, 0, 1, 0},
      {"inprocess", 1, 1, 1, 1, 0, 0},
      {"all+anytime", 1, 1, 1, 1, 1, 1},
  };
  CfMt64 rng;
  int formulas = 0;
  printf("test_lane_differential\n");
  cf_mt64_seed(&rng, 0x1eaf1234u);
  for (int trial = 0; trial < 120; trial++) {
    TFormula f;
    int nvars = 4 + (int)(cf_mt64_next(&rng) % 4); /* 4..7 */
    int nclauses = 10 + (int)(cf_mt64_next(&rng) % 18);
    memset(&f, 0, sizeof(f));
    f.nvars = nvars;
    for (int i = 0; i < nclauses; i++) {
      int32_t clause[5];
      int width = 1 + (int)(cf_mt64_next(&rng) % 4); /* 1..4 */
      int w = width <= nvars ? width : nvars;
      for (int j = 0; j < w; j++) {
        int32_t v = 1 + (int32_t)(cf_mt64_next(&rng) % (uint64_t)nvars);
        clause[j] = (cf_mt64_next(&rng) & 1u) ? v : -v;
      }
      tf_add(&f, clause, w);
    }
    bool brute = tf_brute_sat(&f, NULL, 0);
    formulas++;
    for (int c = 0; c < 8; c++) {
      CfInprocessOptions opts = {0};
      CfSolver* s = tf_new_solver(&f);
      int result;
      CHECK(s != NULL, "lane solver %s", cases[c].name);
      if (s == NULL) continue;
      opts.probe = cases[c].probe;
      opts.vivify = cases[c].vivify;
      opts.subsume = cases[c].subsume;
      opts.eliminate = cases[c].eliminate;
      opts.substitute = cases[c].substitute;
      cf_set_inprocessing(s, &opts);
      if (cases[c].anytime) cf_set_inprocess_anytime(s, true);
      if (cases[c].vivify) cf_set_inprocess_interval(s, 1);
      result = cf_solve(s);
      CHECK(result == (brute ? CF_RESULT_SAT : CF_RESULT_UNSAT),
            "lane %s trial %d verdict %d vs brute %d", cases[c].name, trial,
            result, brute ? 1 : 0);
      if (result == CF_RESULT_SAT) {
        size_t mlen = 0;
        const int32_t* m = cf_model(s, &mlen);
        CHECK(tf_model_valid(&f, m, mlen, NULL, 0),
              "lane %s trial %d model valid on original", cases[c].name, trial);
      }
      cf_free(s);
    }
    if (g_fails > 20) return;
  }
  CHECK(formulas == 120, "lane differential covered %d formulas", formulas);
}

/* ---------- substitute smoke + frozen respect ---------- */
static void test_substitute_and_frozen(void) {
  TFormula f;
  CfInprocessOptions opts = {0};
  CfSolver* s;
  int32_t c1[2] = {-1, 2};
  int32_t c2[2] = {1, -2};
  int32_t c3[2] = {1, 3};
  int32_t c4[2] = {-2, 3};
  printf("test_substitute_and_frozen\n");
  memset(&f, 0, sizeof(f));
  tf_add(&f, c1, 2);
  tf_add(&f, c2, 2);
  tf_add(&f, c3, 2);
  tf_add(&f, c4, 2);
  opts.substitute = 1;
  s = tf_new_solver(&f);
  CHECK(s != NULL, "subst solver");
  if (s != NULL) {
    int result;
    cf_set_inprocessing(s, &opts);
    result = cf_solve(s);
    CHECK(result == CF_RESULT_SAT, "subst solve SAT");
    if (result == CF_RESULT_SAT) {
      size_t mlen = 0;
      const int32_t* m = cf_model(s, &mlen);
      CHECK(tf_model_valid(&f, m, mlen, NULL, 0), "subst model valid");
    }
    CHECK(s->stats.substituted_variables >= 1,
          "substitute replaced a variable (%llu)",
          (unsigned long long)s->stats.substituted_variables);
    cf_free(s);
  }
  /* Frozen variable is never eliminated even when pure-cost optimal. */
  {
    TFormula g;
    CfSolver* s2;
    int32_t g1[2] = {1, 2};
    int32_t g2[2] = {1, -2};
    memset(&g, 0, sizeof(g));
    tf_add(&g, g1, 2);
    tf_add(&g, g2, 2);
    memset(&opts, 0, sizeof(opts));
    opts.eliminate = 1;
    opts.substitute = 1;
    s2 = tf_new_solver(&g);
    CHECK(s2 != NULL, "frozen solver");
    if (s2 != NULL) {
      cf_set_inprocessing(s2, &opts);
      CHECK(cf_freeze_variable(s2, 1) == CF_OK, "freeze pure var");
      CHECK(cf_solve(s2) == CF_RESULT_SAT, "frozen solve SAT");
      CHECK(!cf_variable_eliminated(s2, 1), "frozen var not eliminated");
      cf_free(s2);
    }
  }
}

/* ---------- DRUP fence + zero-when-off + stall smoke ---------- */
static void test_fences_and_stats(void) {
  TFormula f;
  CfInprocessOptions opts = {0};
  CfSolver* s;
  int32_t c1[3] = {1, 2, 3};
  int32_t c2[3] = {-1, -2, 3};
  int32_t c3[3] = {1, -2, -3};
  printf("test_fences_and_stats\n");
  memset(&f, 0, sizeof(f));
  tf_add(&f, c1, 3);
  tf_add(&f, c2, 3);
  tf_add(&f, c3, 3);
  opts.probe = opts.vivify = opts.subsume = opts.eliminate = opts.substitute = 1;
  /* DRUP recording disables inprocessing (inprocessing_enabled). */
  s = tf_new_solver(&f);
  CHECK(s != NULL, "drup fence solver");
  if (s != NULL) {
    cf_set_inprocessing(s, &opts);
    CHECK(cf_set_proof_enabled(s, true) == CF_OK, "enable DRUP");
    CHECK(!cf_inprocessing_enabled(s), "inprocessing disabled under DRUP");
    CHECK(cf_solve(s) == CF_RESULT_SAT, "drup-fenced solve SAT");
    CHECK(s->stats.inprocess_rounds == 0, "no inprocess rounds under DRUP");
    cf_free(s);
  }
  /* Off by default: reserved counters stay zero. */
  s = tf_new_solver(&f);
  CHECK(s != NULL, "off solver");
  if (s != NULL) {
    CHECK(cf_solve(s) == CF_RESULT_SAT, "off solve SAT");
    CHECK(s->stats.inprocess_rounds == 0 && s->stats.probes == 0 &&
              s->stats.vivify_checks == 0 && s->stats.eliminated_variables == 0 &&
              s->stats.substituted_variables == 0 &&
              s->stats.root_simplify_calls == 0,
          "inprocess counters zero when off");
    cf_free(s);
  }
  /* Stall smoke: verdict unaffected; triggers are wall-clock dependent
   * and deliberately not asserted. */
  s = tf_new_solver(&f);
  CHECK(s != NULL, "stall solver");
  if (s != NULL) {
    cf_set_inprocessing(s, &opts);
    cf_set_stall_inprocess(s, true);
    cf_set_inprocess_anytime(s, true);
    cf_set_inprocess_interval(s, 1);
    CHECK(cf_solve(s) == CF_RESULT_SAT, "stall solve SAT");
    cf_free(s);
  }
}

int main(void) {
  test_elimination_guards();
  test_eliminate_per_round_cap();
  test_compare_with_enumeration();
  test_lane_differential();
  test_substitute_and_frozen();
  test_fences_and_stats();
  printf("test_cf_inprocess: %d checks, %d failures\n", g_checks, g_fails);
  return g_fails != 0;
}
