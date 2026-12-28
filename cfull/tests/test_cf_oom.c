/* test_cf_oom.c - allocator failure-injection sweep (cfullharden Stage A,
 * strengthened by cfull-contract item C, 2026-12-27).
 *
 * Repoints the cfull allocator indirection (cfp_malloc/calloc/realloc,
 * cf_vec.h; defined once in cf_allocator.c) at a failing wrapper and
 * sweeps injection modes: (cfp_free is repointed at a passthrough that
 * never counts/fails, so sweep counts are unchanged by unification.)
 *   - POINT: fail the Nth allocation only, N=1..bound per formula;
 *   - FAILALL_AFTER_N: every allocation after the Nth fails;
 *   - EVERYKTH: every k-th allocation fails.
 * Every run records whether any injected failure actually fired, in which
 * phase (cf_new / cf_configure / cf_add_clause / cf_solve / cf_free), the
 * cf_configure status, whether clause insertion failed, and the sticky
 * terminal_error after solve.
 *
 * Intended contract (Stage-A consistent, sticky terminal_error):
 *   an allocation failure consumed by a run implies NO definitive verdict
 *   (UNKNOWN / terminal-error code / cf_new failure), never SAT/UNSAT.
 * This test enforces the strict fired-based form: fired => no SAT/UNSAT.
 * Measurement basis (2026-12-27, pre-strengthening harness on identical
 * sweeps incl. all modes below): ZERO fired+verdict runs - every consumed
 * failure path either aborts via CF_PROP_OOM/CF_OOM (attach, analyze incl.
 * minimize/shrink buffer growth, reduce, GC, binary simplification,
 * propagate watcher growth) or sets the sticky terminal_error honored at
 * the SAT/UNSAT return points. No consumed-and-proceeded production bug
 * was found, so no production fix was made for this item and the strict
 * assertion stands (it is not weakened). If a future fired+verdict run
 * appears, classify it (consumed-and-proceeded = production bug; failure
 * in a never-consumed/optional path = refine to consumed-failure
 * semantics with written rationale) before touching this assertion.
 *
 * Assertions per run:
 *   - clean run gives the expected verdict (PHP10: UNKNOWN at cap) and a
 *     claimed SAT model always satisfies every clause;
 *   - fired injection => result is never SAT/UNSAT (strict contract);
 *   - SAT only for expected-SAT formulas with a valid model; UNSAT only
 *     for expected-UNSAT formulas (cap-limited PHP10: no verdict at all);
 *   - clause-insertion failure => negative (terminal) result, never a
 *     definitive verdict;
 *   - a failure fired during a cf_configure phase => that cf_configure
 *     returned CF_OOM (contract item A: cf_set_reduce_policy is
 *     CfStatus-returning and cf_configure checks terminal_error before
 *     returning CF_OK). Targeted A coverage (scope-reconfig sweep) is
 *     LIBRARY-level: the CLI has no allocation-injection hook, so the
 *     cf_main rc2 branch is verified by inspection plus error-byte parity
 *     suites, not by injection here.
 *   - PHP10 clean runs assert GC actually ran (stats.garbage_collections
 *     > 0; CLI probe: gc_runs=2 at the 1000-conflict cap) and the seeded
 *     run asserts cold restarts fired (stats.cold_restarts > 0).
 *
 * Coverage: original 7 tiny formulas x {base, clause-subsumption,
 * binary-implication-simplification} variants at conflict cap 50;
 * scope-reconfig (clauses added, then CF_RED_SCOPE configure - the
 * item-A allocation site); PHP10 (90 vars / 415 clauses, generated in
 * test) at cap 1000 for GC, plus seeded s42/i997 cold-restart runs;
 * persistent-failure modes on a subset. Sweep bounds are stated per
 * formula in the output (runtime budget: PHP10 clean ~15 ms).
 *
 * F2 regression (kind 4, php65-min): minimization + shrinking +
 * all-lane inprocess + LRUP on PHP65 (auditor oom3 shape, fired+UNSAT
 * at N=132 pre-fix). Sweeps every allocation point of the clean run;
 * kind-4 assertions additionally require terminal_error set whenever
 * an injection fires during cf_solve, and the exact clean verdict
 * whenever nothing fired. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cf_solver.h"

enum { MODE_POINT = 0, MODE_FAILALL_AFTER = 1, MODE_EVERYKTH = 2 };
enum { PH_NEW = 1, PH_CONFIG = 2, PH_ADD = 4, PH_SOLVE = 8, PH_FREE = 16, PH_LRUP = 32 };

static uint64_t g_calls = 0;
static int g_mode = MODE_POINT;
static uint64_t g_param = 0; /* N (point / fail-all-after) or k (every-kth) */
static int g_fired = 0;
static int g_fired_phases = 0;
static int g_phase = PH_NEW;

static int inject_now(void) {
  int fail = 0;
  ++g_calls;
  if (g_mode == MODE_POINT) fail = (g_param != 0 && g_calls == g_param);
  else if (g_mode == MODE_FAILALL_AFTER) fail = (g_calls > g_param);
  else fail = (g_param != 0 && (g_calls % g_param) == 0);
  if (fail) { g_fired++; g_fired_phases |= g_phase; }
  return fail;
}
static void* t_malloc(size_t n) { return inject_now() ? NULL : malloc(n); }
static void* t_calloc(size_t a, size_t b) { return inject_now() ? NULL : calloc(a, b); }
static void* t_realloc(void* p, size_t n) { return inject_now() ? NULL : realloc(p, n); }
/* cfp_free passthrough (allocator unification): frees never consume
 * injection budget and never fail, so sweep counts are unchanged;
 * installing it proves cfp-family frees route through the pointer. */
static void t_free(void* p) { free(p); }

typedef struct { int32_t lits[16]; int len; } CfTestClause;
typedef struct {
  const char* name;
  CfTestClause clauses[512];
  size_t nclauses;
  int expected; /* CF_RESULT_SAT / UNSAT, or UNKNOWN for cap-limited PHP10 */
  int kind;     /* 0 tiny, 1 scope-reconfig, 2 php-seeded, 3 php-gc,
                   4 php65-min (minimization/shrink/inprocess/LRUP F2 shape) */
} CfTestFormula;

static void tf_add(CfTestFormula* f, const int32_t* lits, int len) {
  CfTestClause* c = &f->clauses[f->nclauses++];
  c->len = len;
  for (int i = 0; i < len; i++) c->lits[i] = lits[i];
}
static void tf_add_rows(CfTestFormula* f, const int32_t* flat, size_t nrows, size_t maxlen) {
  for (size_t i = 0; i < nrows; i++) {
    const int32_t* row = flat + i * maxlen;
    int len = 0;
    while (len < (int)maxlen && row[len] != 0) len++;
    tf_add(f, row, len);
  }
}

static CfTestFormula formulas[16];
static size_t nformulas = 0;
static CfTestFormula* tf_new(const char* name, int expected, int kind) {
  CfTestFormula* f = &formulas[nformulas++];
  memset(f, 0, sizeof(*f));
  f->name = name; f->expected = expected; f->kind = kind;
  return f;
}
static void build_formulas(void) {
  static const int32_t f_reviewer[] = {-1, 2, 1, 0, -2, 0};
  static const int32_t f_units_sat[] = {1, 0, -1, 2};
  static const int32_t f_units_unsat[] = {1, 0, -1, 2, -2, 0};
  static const int32_t f_empty[] = {1, 0, 0, 0};
  static const int32_t f_sat[] = {1, 2, -2, 0};
  static const int32_t f_full3_unsat[] = {1, 2, 3, -1, 2, 3, 1, -2, 3, 1, 2, -3,
                                          -1, -2, 3, -1, 2, -3, 1, -2, -3, -1, -2, -3};
  static const int32_t f_full3_sat[] = {1, 2, 3, -1, 2, 3, 1, -2, 3, 1, 2, -3,
                                        -1, -2, 3, -1, 2, -3, 1, -2, -3};
  tf_add_rows(tf_new("reviewer-unsat", CF_RESULT_UNSAT, 0), f_reviewer, 3, 2);
  tf_add_rows(tf_new("units-sat", CF_RESULT_SAT, 0), f_units_sat, 2, 2);
  tf_add_rows(tf_new("units-unsat", CF_RESULT_UNSAT, 0), f_units_unsat, 3, 2);
  tf_add_rows(tf_new("units-empty-clause", CF_RESULT_UNSAT, 0), f_empty, 2, 2);
  tf_add_rows(tf_new("sat-gate", CF_RESULT_SAT, 0), f_sat, 2, 2);
  tf_add_rows(tf_new("full3-unsat", CF_RESULT_UNSAT, 0), f_full3_unsat, 8, 3);
  tf_add_rows(tf_new("full3-sat", CF_RESULT_SAT, 0), f_full3_sat, 7, 3);
  /* Scope-reconfig: clauses are added first, then cf_configure runs with
   * CF_RED_SCOPE, sizing scope metadata to the existing clauses - the
   * allocation site behind contract item A. */
  tf_add_rows(tf_new("scope2-reviewer", CF_RESULT_UNSAT, 1), f_reviewer, 3, 2);
  tf_add_rows(tf_new("scope2-full3sat", CF_RESULT_SAT, 1), f_full3_sat, 7, 3);
  /* PHP10 (10 pigeons, 9 holes): UNSAT, 90 vars, 415 clauses. At the
   * 1000-conflict cap the clean run is UNKNOWN with GC runs (see header). */
  for (int kind = 2; kind <= 3; kind++) {
    CfTestFormula* f = tf_new(kind == 2 ? "php10-seeded-s42i997" : "php10-gc",
                              CF_RESULT_UNKNOWN, kind);
    for (int p = 0; p < 10; p++) {
      int32_t lits[9];
      for (int h = 0; h < 9; h++) lits[h] = p * 9 + h + 1;
      tf_add(f, lits, 9);
    }
    for (int h = 0; h < 9; h++)
      for (int p1 = 0; p1 < 10; p1++)
        for (int p2 = p1 + 1; p2 < 10; p2++) {
          int32_t lits[2] = {-(p1 * 9 + h + 1), -(p2 * 9 + h + 1)};
          tf_add(f, lits, 2);
        }
  }
  /* PHP65-min (kind 4, F2 regression): 6 pigeons, 5 holes (30 vars, 81
   * clauses), run with minimization + shrinking + all inprocess lanes +
   * LRUP enabled -- the auditor oom3 configuration that produced
   * fired+UNSAT at N=132 pre-fix (minimization push OOM swallowed as
   * "not redundant"). Solved fully (UNSAT) within the conflict cap. */
  {
    CfTestFormula* f = tf_new("php65-min", CF_RESULT_UNSAT, 4);
    for (int p = 0; p < 6; p++) {
      int32_t lits[5];
      for (int h = 0; h < 5; h++) lits[h] = p * 5 + h + 1;
      tf_add(f, lits, 5);
    }
    for (int h = 0; h < 5; h++)
      for (int p1 = 0; p1 < 6; p1++)
        for (int p2 = p1 + 1; p2 < 6; p2++) {
          int32_t lits[2] = {-(p1 * 5 + h + 1), -(p2 * 5 + h + 1)};
          tf_add(f, lits, 2);
        }
  }
}

static bool model_valid(const CfSolver* s, const CfTestFormula* f) {
  if (s->model.len != (size_t)s->variable_count) return false;
  for (size_t i = 0; i < f->nclauses; i++) {
    bool sat = false;
    for (int j = 0; j < f->clauses[i].len; j++) {
      int32_t lit = f->clauses[i].lits[j];
      int32_t m = s->model.data[(size_t)(lit < 0 ? -lit : lit) - 1];
      if ((lit > 0 && m > 0) || (lit < 0 && m < 0)) { sat = true; break; }
    }
    if (!sat) return false;
  }
  return true;
}

typedef struct {
  int result;              /* cf_solve result, or -100 when cf_new failed */
  int cfg_status;          /* first cf_configure status */
  int cfg2_status;         /* scope-reconfig status (kind 1 only, else -1) */
  int lr_status;           /* cf_enable_lrup status (kind 4 only, else -1) */
  bool cfg_fired;          /* a failure fired during the first configure */
  bool cfg2_fired;         /* a failure fired during the scope re-configure */
  bool lr_fired;           /* a failure fired during cf_enable_lrup (kind 4) */
  bool add_failed;
  bool terminal;
  int fired_count;
  int fired_phases;
  uint64_t calls;
  bool model_ok;
  uint64_t gc;
  uint64_t cold;
} CfRunOut;

static CfOptions run_opts(const CfTestFormula* f, bool use_subsumption, bool use_binsimp) {
  CfOptions o = cf_options_library_default();
  o.reduce_policy = CF_RED_CADICAL;
  o.restart_policy = CF_RST_GEOMETRIC;
  o.blocking_literals = 1;
  o.clause_minimization = 1;
  o.clause_shrinking = 0;
  o.binary_strengthening.max_size = 0;
  o.arena_watch_order = 1;
  o.mode_switching = 1;
  o.clause_subsumption = use_subsumption ? 1 : 0;
  o.binary_implication_simplification = use_binsimp ? 1 : 0;
  o.mode_focused_vmtf = 0;
  o.first_mode_phase_conflicts = 5000;
  o.conflict_limit = (f->kind >= 2) ? 1000 : 50;
  if (f->kind == 2) { o.seed = 42; o.cold_restart_interval = 997; }
  if (f->kind == 4) {
    /* Auditor oom3 configuration: shrink + minimize + all-lane inprocess
     * at interval 1 anytime (LRUP enable happens in run_once). This is
     * the lane whose analyze-path pushes (minimize stack/visited,
     * shrink vectors) produced the F2 fired+verdict. */
    o.clause_shrinking = 1;
    o.clause_minimization = 1;
    o.inprocess.probe = 1;
    o.inprocess.vivify = 1;
    o.inprocess.subsume = 1;
    o.inprocess.eliminate = 1;
    o.inprocess.substitute = 1;
    o.inprocess_interval = 1;
    o.inprocess_anytime = 1;
  }
  return o;
}

static CfRunOut run_once(const CfTestFormula* f, int mode, uint64_t param,
                         bool use_subs, bool use_binsimp) {
  CfRunOut ro;
  int fired_before;
  memset(&ro, 0, sizeof(ro));
  ro.cfg2_status = -1;
  ro.lr_status = -1;
  g_calls = 0; g_mode = mode; g_param = param; g_fired = 0; g_fired_phases = 0;
  g_phase = PH_NEW;
  CfSolver* s = cf_new();
  if (s == NULL) {
    ro.result = -100; ro.calls = g_calls;
    ro.fired_count = g_fired; ro.fired_phases = g_fired_phases;
    return ro;
  }
  g_phase = PH_CONFIG;
  fired_before = g_fired;
  {
    CfOptions o0 = run_opts(f, use_subs, use_binsimp);
    ro.cfg_status = (int)cf_configure(s, &o0);
  }
  ro.cfg_fired = (g_fired > fired_before);
  if (f->kind == 4) {
    g_phase = PH_LRUP;
    fired_before = g_fired;
    ro.lr_status = (int)cf_enable_lrup(s);
    ro.lr_fired = (g_fired > fired_before);
  }
  g_phase = PH_ADD;
  for (size_t i = 0; i < f->nclauses; i++) {
    int r = cf_add_clause(s, f->clauses[i].lits, (size_t)f->clauses[i].len);
    if (r < 0) ro.add_failed = true;
  }
  if (f->kind == 1) {
    CfOptions so = run_opts(f, use_subs, use_binsimp);
    so.reduce_policy = CF_RED_SCOPE;
    g_phase = PH_CONFIG;
    fired_before = g_fired;
    ro.cfg2_status = (int)cf_configure(s, &so);
    ro.cfg2_fired = (g_fired > fired_before);
    g_phase = PH_ADD;
  }
  if (f->kind == 4 && ro.lr_status != CF_OK) {
    /* A real caller honors cf_enable_lrup's CF_OOM and never solves
     * (cf_main aborts on the status); mirror that here so an LRUP-phase
     * injection cannot masquerade as a solve-phase fired+verdict. */
    ro.result = -101;
    ro.terminal = s->terminal_error;
  } else {
    g_phase = PH_SOLVE;
    ro.result = cf_solve(s);
    ro.terminal = s->terminal_error;
    ro.model_ok = (ro.result == CF_RESULT_SAT) && model_valid(s, f);
    ro.gc = s->stats.garbage_collections;
    ro.cold = s->stats.cold_restarts;
  }
  g_phase = PH_FREE;
  cf_free(s);
  ro.calls = g_calls; ro.fired_count = g_fired; ro.fired_phases = g_fired_phases;
  return ro;
}

static int g_fails = 0;
static void failf(const char* formula, int variant, int mode, uint64_t n, const char* what, int result) {
  ++g_fails;
  if (g_fails <= 25)
    printf("  FAIL %s var=%d mode=%d N=%llu: %s (result=%d)\n", formula, variant, mode,
           (unsigned long long)n, what, result);
}

static void check_run(const CfTestFormula* f, int variant, int mode, uint64_t n, const CfRunOut* ro) {
  bool verdict = (ro->result == CF_RESULT_SAT || ro->result == CF_RESULT_UNSAT);
  if (ro->fired_count > 0 && verdict)
    failf(f->name, variant, mode, n, "injected failure fired but definitive verdict returned", ro->result);
  if (ro->cfg_fired && ro->cfg_status != CF_OOM)
    failf(f->name, variant, mode, n, "failure fired in cf_configure but status != CF_OOM", ro->result);
  if (ro->cfg2_fired && ro->cfg2_status != CF_OOM)
    failf(f->name, variant, mode, n, "failure fired in scope cf_configure but status != CF_OOM", ro->result);
  if (ro->lr_fired && ro->lr_status != CF_OOM)
    failf(f->name, variant, mode, n, "failure fired in cf_enable_lrup but status != CF_OOM", ro->result);
  if (f->kind == 4) {
    /* F2 contract on the minimization path: an injection consumed during
     * cf_solve must leave the sticky terminal_error set (and, via the
     * global check above, no SAT/UNSAT verdict); a run where nothing
     * fired must reproduce the clean verdict exactly. Exception: a run
     * that aborted with the CF_PROP_OOM error code itself satisfies
     * no-verdict even when terminal_error is unset -- that is the
     * propagate lane's return-code contract (cf_propagate.c watcher
     * growth surfaces CF_PROP_OOM without the sticky flag; measured at
     * php65-min N=1059, cf_clause_grow_direct). Minimization/shrink/
     * analyze OOMs in cf_solver.c set the sticky flag, so they are
     * still caught by the terminal half of this assertion. */
    if ((ro->fired_phases & PH_SOLVE) && !ro->terminal && ro->result != CF_PROP_OOM)
      failf(f->name, variant, mode, n, "failure fired in solve but terminal_error not set", ro->result);
    if (ro->fired_count == 0 && ro->result != f->expected)
      failf(f->name, variant, mode, n, "unfired run verdict drift vs baseline", ro->result);
  }
  if (ro->result == -100 || ro->result == -101) return; /* cf_new / cf_enable_lrup failed: no verdict, contract met */
  if (ro->add_failed && ro->result >= 0)
    failf(f->name, variant, mode, n, "add failed but solve returned a non-error result", ro->result);
  if (ro->result == CF_RESULT_SAT) {
    if (f->expected != CF_RESULT_SAT)
      failf(f->name, variant, mode, n, "false SAT under injection", ro->result);
    else if (!ro->model_ok)
      failf(f->name, variant, mode, n, "SAT with invalid model under injection", ro->result);
  } else if (ro->result == CF_RESULT_UNSAT) {
    if (f->expected != CF_RESULT_UNSAT)
      failf(f->name, variant, mode, n, "false UNSAT under injection", ro->result);
  }
}

int main(void) {
  build_formulas();
  void (*saved_free)(void*) = cfp_free;
  cfp_malloc = t_malloc; cfp_calloc = t_calloc; cfp_realloc = t_realloc;
  cfp_free = t_free;
  for (size_t fi = 0; fi < nformulas; fi++) {
    const CfTestFormula* f = &formulas[fi];
    int variants = (f->kind == 0) ? 3 : 1; /* tiny: base/subs/binsimp */
    for (int variant = 0; variant < variants; variant++) {
      bool subs = (variant == 1), binsimp = (variant == 2);
      CfRunOut clean = run_once(f, MODE_POINT, 0, subs, binsimp);
      if (clean.result != f->expected)
        failf(f->name, variant, MODE_POINT, 0, "clean verdict mismatch", clean.result);
      if (clean.result == CF_RESULT_SAT && !clean.model_ok)
        failf(f->name, variant, MODE_POINT, 0, "clean SAT model invalid", clean.result);
      if (clean.cfg_status != CF_OK || (f->kind == 1 && clean.cfg2_status != CF_OK))
        failf(f->name, variant, MODE_POINT, 0, "clean cf_configure status != CF_OK", clean.result);
      if (f->kind == 4 && clean.lr_status != CF_OK)
        failf(f->name, variant, MODE_POINT, 0, "clean cf_enable_lrup status != CF_OK", clean.result);
      if ((f->kind == 2 || f->kind == 3) && clean.gc == 0)
        failf(f->name, variant, MODE_POINT, 0, "clean PHP10 run did not run GC", clean.result);
      if (f->kind == 2 && clean.cold == 0)
        failf(f->name, variant, MODE_POINT, 0, "clean seeded run fired no cold restart", clean.result);
      uint64_t sweep_max;
      if (f->kind == 4) sweep_max = clean.calls + 10; /* minimization alloc points span the whole run */
      else if (f->kind >= 2) sweep_max = clean.calls + 10 < 400 ? clean.calls + 10 : 400;
      else sweep_max = clean.calls + 10 > 220 ? clean.calls + 10 : 220;
      for (uint64_t n = 1; n <= sweep_max; n++) {
        CfRunOut ro = run_once(f, MODE_POINT, n, subs, binsimp);
        check_run(f, variant, MODE_POINT, n, &ro);
      }
      printf("%s var=%d: clean=%d cfg=%d allocs=%llu gc=%llu cold=%llu point=1..%llu\n",
             f->name, variant, clean.result, clean.cfg_status,
             (unsigned long long)clean.calls, (unsigned long long)clean.gc,
             (unsigned long long)clean.cold, (unsigned long long)sweep_max);
    }
  }
  /* Persistent-failure modes on a subset (fail-all-after-N, every-kth). */
  static const char* subset[] = {"reviewer-unsat", "full3-sat", "php10-gc", "php10-seeded-s42i997"};
  static const uint64_t after_ns[] = {0, 1, 5, 20, 50, 100, 1000000};
  static const uint64_t ks[] = {1, 2, 3, 7};
  for (size_t si = 0; si < sizeof(subset) / sizeof(subset[0]); si++) {
    const CfTestFormula* f = NULL;
    for (size_t i = 0; i < nformulas; i++)
      if (strcmp(formulas[i].name, subset[si]) == 0) f = &formulas[i];
    if (f == NULL) continue;
    int variants = (f->kind == 0) ? 2 : 1; /* tiny subset: base + subs */
    for (int variant = 0; variant < variants; variant++) {
      for (size_t k = 0; k < sizeof(after_ns) / sizeof(after_ns[0]); k++) {
        CfRunOut ro = run_once(f, MODE_FAILALL_AFTER, after_ns[k], variant == 1, false);
        check_run(f, variant, MODE_FAILALL_AFTER, after_ns[k], &ro);
      }
      for (size_t k = 0; k < sizeof(ks) / sizeof(ks[0]); k++) {
        CfRunOut ro = run_once(f, MODE_EVERYKTH, ks[k], variant == 1, false);
        check_run(f, variant, MODE_EVERYKTH, ks[k], &ro);
      }
      printf("%s var=%d: persistent modes done (failures so far=%d)\n", f->name, variant, g_fails);
    }
  }
  printf("oom-sweep failures=%d\n", g_fails);
  cfp_free = saved_free;
  return g_fails == 0 ? 0 : 1;
}
