/* test_cf_census.c - Phase 12 census slice: decision census (SD0),
 * SOB arms, stats snapshot latches, and census-off identity.
 * Mirrors cdcl Solver::set_decision_census / census_note_decision /
 * set_sob_arm / sob_pick_branch_variable / stats() (synsat.cpp
 * 1139-1508,4257-4272). Small hand-built formulas give exact expected
 * census classifications; the synth-level JSON parity against
 * synsat_synth runs in csynth/tests. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
static void scope_ok(CfSolver* s, int32_t var, int32_t role, int32_t gate,
                     int32_t row) {
  CfStatus st = cf_set_variable_scope(s, var, role, gate, row);
  CHECK(st == CF_OK, "cf_set_variable_scope var=%d st=%d", var, (int)st);
}
static uint64_t sd0_sum(const CfStats* st) {
  return st->sd0_learned_n_struct + st->sd0_learned_n_sim + st->sd0_learned_n_other +
         st->sd0_lbd_sum_struct + st->sd0_lbd_sum_sim + st->sd0_lbd_sum_other +
         st->sd0_lbd_le6_n_struct + st->sd0_lbd_le6_n_sim + st->sd0_lbd_le6_n_other +
         st->sd0_size_sum_struct + st->sd0_size_sum_sim + st->sd0_size_sum_other +
         st->sd0_trail_n_struct + st->sd0_trail_n_sim + st->sd0_trail_n_other +
         st->sd0_conf_n_struct + st->sd0_conf_n_sim + st->sd0_conf_n_other +
         st->sd0_btlevel_sum_struct + st->sd0_btlevel_sum_sim +
         st->sd0_btlevel_sum_other + st->sd0_margin_n + st->sd0_margin_hist0 +
         st->sd0_margin_hist1 + st->sd0_margin_hist2 + st->sd0_margin_hist3 +
         st->sd0_margin_hist4 + st->sd0_anomaly_learned_mismatch +
         st->sd0_anomaly_margin_zero;
}

/* Census-off identity: a conflict-rich UNSAT leaves every sd0_* field
 * and the whole DecisionCensus struct at zero, and the snapshot is
 * field-identical to the live counters. */
static void test_census_off_zeros(void) {
  static const int32_t c1[] = {1, 2}, c2[] = {1, -2}, c3[] = {-1, 2},
                       c4[] = {-1, -2};
  CfSolver* s = new_solver();
  CfDecisionCensus cen;
  CfStats snap;
  int result = cf_solve(s);
  /* (solve before adding clauses would be SAT on an empty solver) */
  CHECK(result == CF_RESULT_SAT, "empty solve SAT, got %d", result);
  cf_free(s);
  s = new_solver();
  add_ok(s, c1, 2);
  add_ok(s, c2, 2);
  add_ok(s, c3, 2);
  add_ok(s, c4, 2);
  scope_ok(s, 1, CF_ROLE_TRUTH_VALUE, 0, 0);
  result = cf_solve(s);
  CHECK(result == CF_RESULT_UNSAT, "unsat formula, got %d", result);
  CHECK(s->stats.learned > 0, "learned clauses created, learned=%llu",
        (unsigned long long)s->stats.learned);
  CHECK(s->stats.sd0_census_enabled == 0, "sd0 gate stays 0 census-off");
  CHECK(sd0_sum(&s->stats) == 0, "all sd0_* counters zero census-off, sum=%llu",
        (unsigned long long)sd0_sum(&s->stats));
  cen = cf_decision_census(s);
  CHECK(cen.total == 0 && cen.sim_total == 0 && cen.sim_eval_done == 0 &&
            cen.sim_ii_forced == 0 && cen.sim_iii == 0,
        "DecisionCensus struct zero census-off");
  snap = cf_stats_snapshot(s);
  CHECK(snap.conflicts == s->stats.conflicts && snap.learned == s->stats.learned &&
            snap.sd0_anomaly_learned_mismatch == 0 &&
            snap.sd0_anomaly_margin_zero == 0,
        "snapshot == live stats census-off");
  cf_free(s);
  printf("test_census_off_zeros done\n");
}

/* Exact classifications on a two-decision SAT formula: structural
 * vars 1,2 are root-assigned false, sim var 3 is the only sim
 * decision, var 4 (Unknown) the other decision. */
static void build_basic(CfSolver* s) {
  static const int32_t u1[] = {-1}, u2[] = {-2}, c34[] = {3, 4};
  scope_ok(s, 1, CF_ROLE_GATE_OPERATION, 0, -1);
  scope_ok(s, 2, CF_ROLE_FANIN_SELECTOR, 0, -1);
  scope_ok(s, 3, CF_ROLE_TRUTH_VALUE, 0, 0);
  add_ok(s, u1, 1);
  add_ok(s, u2, 1);
  add_ok(s, c34, 2);
}
static void test_census_basic(void) {
  CfSolver* s = new_solver();
  CfDecisionCensus cen;
  CfStats snap;
  int result;
  build_basic(s);
  cf_set_decision_census(s, true, UINT64_MAX, 1);
  CHECK(s->stats.sd0_census_enabled == 1, "census latch set by setter");
  result = cf_solve(s);
  CHECK(result == CF_RESULT_SAT, "basic SAT, got %d", result);
  cen = cf_decision_census(s);
  CHECK(cen.total == s->stats.decisions, "census total == decisions %llu vs %llu",
        (unsigned long long)cen.total, (unsigned long long)s->stats.decisions);
  CHECK(cen.by_role[CF_ROLE_TRUTH_VALUE] == 1, "one truth-value decision, got %llu",
        (unsigned long long)cen.by_role[CF_ROLE_TRUTH_VALUE]);
  CHECK(cen.by_role[CF_ROLE_GATE_OPERATION] == 0 &&
            cen.by_role[CF_ROLE_FANIN_SELECTOR] == 0,
        "no structural decisions (root-assigned)");
  CHECK(cen.sim_total == 1, "sim_total==1, got %llu",
        (unsigned long long)cen.sim_total);
  CHECK(cen.sim_assigned_i == 0, "picked sim was unassigned");
  CHECK(s->stats.sd0_margin_n == 1 && s->stats.sd0_margin_hist4 == 1 &&
            s->stats.sd0_margin_hist0 == 0 && s->stats.sd0_margin_hist1 == 0 &&
            s->stats.sd0_margin_hist2 == 0 && s->stats.sd0_margin_hist3 == 0,
        "margin: no unassigned structural score -> top bucket (n=%llu h4=%llu)",
        (unsigned long long)s->stats.sd0_margin_n,
        (unsigned long long)s->stats.sd0_margin_hist4);
  CHECK(cen.sim_prefix_complete == 1, "gate-0 structural all assigned -> prefix");
  CHECK(cen.sim_ancestor_complete == 1, "gate 0 -> ancestor vacuous");
  CHECK(cen.sim_struct_all_assigned == 1, "all structural assigned");
  CHECK(cen.sim_struct_none_assigned == 0, "not none-assigned");
  CHECK(cen.sim_eval_done == 1 && cen.sim_eval_skipped == 0, "eval ran once");
  CHECK(cen.sim_ii_forced + cen.sim_iii == 1, "forced/free partition");
  /* (3 v 4) with 1,2 false: neither value of 3 is UP-forced. */
  CHECK(cen.sim_ii_forced == 0 && cen.sim_iii == 1, "var3 is free, ii=%llu iii=%llu",
        (unsigned long long)cen.sim_ii_forced, (unsigned long long)cen.sim_iii);
  CHECK(s->stats.sd0_trail_n_struct == 0 && s->stats.learned == 0,
        "no conflicts -> Tier1/Tier2 silent");
  snap = cf_stats_snapshot(s);
  CHECK(snap.sd0_anomaly_learned_mismatch == 0 && snap.sd0_anomaly_margin_zero == 0,
        "no anomaly latches on a clean census run");
  CHECK(snap.sd0_margin_n == s->stats.sd0_margin_n, "snapshot carries margin");
  cf_free(s);
  printf("test_census_basic done\n");
}

/* eval_limit = 0: the failed-literal evaluation is skipped (counted),
 * margin sampling unaffected. */
static void test_census_eval_limit(void) {
  CfSolver* s = new_solver();
  CfDecisionCensus cen;
  build_basic(s);
  cf_set_decision_census(s, true, 0, 1);
  CHECK(cf_solve(s) == CF_RESULT_SAT, "SAT under eval_limit=0");
  cen = cf_decision_census(s);
  CHECK(cen.sim_eval_done == 0 && cen.sim_eval_skipped == 1,
        "limit 0 skips the evaluation (done=%llu skipped=%llu)",
        (unsigned long long)cen.sim_eval_done,
        (unsigned long long)cen.sim_eval_skipped);
  CHECK(cen.sim_ii_forced == 0 && cen.sim_iii == 0, "no forced/free verdict");
  CHECK(s->stats.sd0_margin_n == 1, "margin still sampled at stride 1");
  cf_free(s);
  printf("test_census_eval_limit done\n");
}

/* Stride 2 over two sim decisions: only the second (sim_total % 2 == 0)
 * is margin-sampled and evaluated; the first is skipped for both. */
static void test_census_stride(void) {
  static const int32_t u1[] = {-1}, u2[] = {-2}, c34[] = {3, 4};
  CfSolver* s = new_solver();
  CfDecisionCensus cen;
  scope_ok(s, 1, CF_ROLE_GATE_OPERATION, 0, -1);
  scope_ok(s, 2, CF_ROLE_FANIN_SELECTOR, 0, -1);
  scope_ok(s, 3, CF_ROLE_TRUTH_VALUE, 0, 0);
  scope_ok(s, 4, CF_ROLE_TRUTH_VALUE, 0, 1);
  add_ok(s, u1, 1);
  add_ok(s, u2, 1);
  add_ok(s, c34, 2);
  cf_set_decision_census(s, true, UINT64_MAX, 2);
  CHECK(cf_solve(s) == CF_RESULT_SAT, "SAT under stride 2");
  cen = cf_decision_census(s);
  CHECK(cen.sim_total == 2, "two sim decisions, got %llu",
        (unsigned long long)cen.sim_total);
  CHECK(s->stats.sd0_margin_n == 1, "stride 2 samples every 2nd sim, n=%llu",
        (unsigned long long)s->stats.sd0_margin_n);
  CHECK(s->stats.sd0_margin_hist4 == 1, "sampled margin in top bucket");
  CHECK(cen.sim_eval_skipped == 1 && cen.sim_eval_done == 1,
        "first skipped, second evaluated (skipped=%llu done=%llu)",
        (unsigned long long)cen.sim_eval_skipped,
        (unsigned long long)cen.sim_eval_done);
  /* stride 0 reads as 1 (setter clamp) */
  cf_set_decision_census(s, true, UINT64_MAX, 0);
  CHECK(s->census_eval_stride == 1, "stride 0 clamped to 1");
  cf_free(s);
  printf("test_census_stride done\n");
}

/* Stats snapshot anomaly latches fire on the copy only (upstream
 * Solver::stats semantics). */
static void test_snapshot_latches(void) {
  CfSolver* s = new_solver();
  CfStats snap;
  build_basic(s);
  cf_set_decision_census(s, true, UINT64_MAX, 1);
  CHECK(cf_solve(s) == CF_RESULT_SAT, "SAT");
  /* Poke the counters so both latch conditions hold on the copy. */
  s->stats.learned = 7;               /* role sum (0) != learned */
  s->stats.sd0_margin_n = 0;
  s->census.sim_total = 1;            /* already 1; margin now zero */
  snap = cf_stats_snapshot(s);
  CHECK(snap.sd0_anomaly_learned_mismatch == 1, "mismatch latch on copy");
  CHECK(snap.sd0_anomaly_margin_zero == 1, "margin-zero latch on copy");
  CHECK(s->stats.sd0_anomaly_learned_mismatch == 0 &&
            s->stats.sd0_anomaly_margin_zero == 0,
        "live stats untouched by snapshot");
  cf_free(s);
  /* NULL handling */
  {
    CfDecisionCensus cen = cf_decision_census(NULL);
    CfSobStats sob = cf_sob_stats(NULL);
    CfStats zero = cf_stats_snapshot(NULL);
    CHECK(cen.total == 0 && sob.fallback_invocations == 0 &&
              zero.conflicts == 0 && cf_sob_arm(NULL) == 0,
          "NULL-solver accessors return zeros");
  }
  printf("test_snapshot_latches done\n");
}

/* SOB setter validation + mark no-ops. */
static void test_sob_setters(void) {
  CfSolver* s = new_solver();
  CHECK(cf_sob_arm(s) == 0, "default arm 0");
  CHECK(cf_set_sob_arm(s, 4) == CF_INVALID, "arm 4 refused");
  CHECK(cf_set_sob_arm(s, -1) == CF_INVALID, "arm -1 refused");
  CHECK(cf_sob_arm(s) == 0, "refused arms leave state unchanged");
  CHECK(cf_set_sob_arm(s, 2) == CF_OK && cf_sob_arm(s) == 2, "arm 2 accepted");
  CHECK(cf_set_sob_arm(s, 0) == CF_OK && cf_sob_arm(s) == 0, "arm 0 restore");
  cf_mark_sob_extra_structural(s, 0);
  cf_mark_sob_extra_structural(s, -3);
  cf_mark_sob_extra_structural(NULL, 5);
  CHECK(s->sob_extra_flag.len == 0, "non-positive marks are no-ops");
  cf_mark_sob_extra_structural(s, 3);
  CHECK(s->sob_extra_flag.len == 3 && s->sob_extra_flag.data[2] == 1,
        "mark grows the flag prefix");
  cf_free(s);
  printf("test_sob_setters done\n");
}

/* Arm 1 picks structural before sim; arm 0 (control) picks the heap
 * choice (creation order at zero scores). */
static void test_sob_arm1_pick(void) {
  CfSolver* s = new_solver();
  scope_ok(s, 1, CF_ROLE_TRUTH_VALUE, 0, 0);     /* sim, index 0 */
  scope_ok(s, 2, CF_ROLE_GATE_OPERATION, 0, -1); /* structural, index 1 */
  CHECK(cf_pick_branch_pub(s) == 0, "arm 0 control picks var1");
  CHECK(cf_set_sob_arm(s, 1) == CF_OK, "arm1 set");
  CHECK(cf_pick_branch_pub(s) == 1, "arm 1 picks structural var2 first");
  CHECK(cf_sob_stats(s).fallback_invocations == 0, "arm 1 never probes");
  cf_free(s);
  printf("test_sob_arm1_pick done\n");
}

/* Arm 2: structural first; once assigned, the sim fallback probes both
 * polarities. (-2 v -1) with var2 true forces var1 false (exactly one
 * polarity conflicts -> fallback_forced). Adding ( -2 v 1 ) makes both
 * polarities conflict -> fallback_both_conflict. */
static void test_sob_arm2_fallback(void) {
  static const int32_t c1[] = {-2, -1};
  static const int32_t c2[] = {-2, 1};
  CfSolver* s = new_solver();
  CfSobStats sob;
  scope_ok(s, 1, CF_ROLE_TRUTH_VALUE, 0, 0);
  scope_ok(s, 2, CF_ROLE_GATE_OPERATION, 0, -1);
  add_ok(s, c1, 2);
  CHECK(cf_set_sob_arm(s, 2) == CF_OK, "arm2 set");
  CHECK(cf_pick_branch_pub(s) == 1, "arm 2 picks structural first");
  sob = cf_sob_stats(s);
  CHECK(sob.fallback_invocations == 0, "no fallback while structural remains");
  CHECK(cf_new_decision_level_pub(s), "open decision level");
  CHECK(cf_enqueue_pub(s, 2, -1), "assign structural var2 true");
  CHECK(cf_pick_branch_pub(s) == 0, "fallback picks the sim var1");
  sob = cf_sob_stats(s);
  CHECK(sob.fallback_invocations == 1, "one fallback invocation, got %llu",
        (unsigned long long)sob.fallback_invocations);
  CHECK(sob.fallback_forced == 1 && sob.fallback_both_conflict == 0,
        "exactly one polarity conflicts -> forced");
  cf_free(s);
  /* both-conflict variant */
  s = new_solver();
  scope_ok(s, 1, CF_ROLE_TRUTH_VALUE, 0, 0);
  scope_ok(s, 2, CF_ROLE_GATE_OPERATION, 0, -1);
  add_ok(s, c1, 2);
  add_ok(s, c2, 2);
  CHECK(cf_set_sob_arm(s, 2) == CF_OK, "arm2 set (both)");
  CHECK(cf_new_decision_level_pub(s), "open level (both)");
  CHECK(cf_enqueue_pub(s, 2, -1), "assign var2 true (both)");
  CHECK(cf_pick_branch_pub(s) == 0, "fallback picks var1 (both)");
  sob = cf_sob_stats(s);
  CHECK(sob.fallback_invocations == 1 && sob.fallback_forced == 0 &&
            sob.fallback_both_conflict == 1,
        "both polarities conflict (inv=%llu forced=%llu both=%llu)",
        (unsigned long long)sob.fallback_invocations,
        (unsigned long long)sob.fallback_forced,
        (unsigned long long)sob.fallback_both_conflict);
  cf_free(s);
  printf("test_sob_arm2_fallback done\n");
}

/* Arm 3 gate-blocked: the earliest incomplete structural gate (1)
 * restricts picks to its structural vars plus sims of earlier gates
 * (var2 gate0); the marked extra-structural block (var1) wins first. */
static void test_sob_arm3_pick(void) {
  CfSolver* s = new_solver();
  scope_ok(s, 1, CF_ROLE_TRUTH_VALUE, 5, 0); /* sim gate 5, index 0 */
  scope_ok(s, 2, CF_ROLE_TRUTH_VALUE, 0, 0); /* sim gate 0, index 1 */
  scope_ok(s, 3, CF_ROLE_GATE_OPERATION, 1, -1); /* structural gate 1 */
  CHECK(cf_set_sob_arm(s, 3) == CF_OK, "arm3 set");
  CHECK(cf_pick_branch_pub(s) == 1,
        "arm 3 union {struct gate1, sim gate<1} tie -> var2");
  cf_mark_sob_extra_structural(s, 1);
  CHECK(cf_pick_branch_pub(s) == 0, "extra-structural block picked first");
  cf_free(s);
  printf("test_sob_arm3_pick done\n");
}

/* SOB arm 2 through a full solve: verdict correct, census counters
 * stay zero (census off), SOB counters exposed via the accessor. */
static void test_sob_solve(void) {
  CfSolver* s = new_solver();
  CfSobStats sob;
  build_basic(s);
  CHECK(cf_set_sob_arm(s, 2) == CF_OK, "arm2 set");
  CHECK(cf_solve(s) == CF_RESULT_SAT, "arm2 solve SAT");
  CHECK(s->stats.sd0_census_enabled == 0 && sd0_sum(&s->stats) == 0,
        "census counters untouched under SOB-only");
  sob = cf_sob_stats(s);
  /* Both structural vars are root-assigned, so the first pick falls
   * through to the sim fallback exactly once (var3); probing var3 in
   * (3 v 4) conflicts on neither polarity -> not forced. */
  CHECK(sob.fallback_invocations == 1 && sob.fallback_forced == 0 &&
            sob.fallback_both_conflict == 0,
        "one fallback invocation at the var3 pick (inv=%llu forced=%llu)",
        (unsigned long long)sob.fallback_invocations,
        (unsigned long long)sob.fallback_forced);
  cf_free(s);
  printf("test_sob_solve done\n");
}

int main(void) {
  test_census_off_zeros();
  test_census_basic();
  test_census_eval_limit();
  test_census_stride();
  test_snapshot_latches();
  test_sob_setters();
  test_sob_arm1_pick();
  test_sob_arm2_fallback();
  test_sob_arm3_pick();
  test_sob_solve();
  printf("test_cf_census: %d checks, %d failures\n", checks, fails);
  return fails ? 1 : 0;
}
