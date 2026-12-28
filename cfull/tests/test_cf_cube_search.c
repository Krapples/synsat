/* test_cf_cube_search.c - Phase 11b cf_cube_search unit gate.
 *
 * Coverage: verdict equivalence vs sequential cf_solve (trivial,
 * pigeonhole, random 3SAT) at workers 1/2/4/8 with/without the
 * root worker, clause sharing on/off, cube-inprocessing wiring,
 * the deterministic no-split regimes (workers=1: exactly one cube;
 * workers=2 with root: the cube worker never idles, so no splits),
 * memory-budget behaviour (tiny budget still solves: the last
 * worker is never retired), time-limit UNKNOWN, invalid-option
 * failures, cf_select_split_variable sanity, and cube-LRUP
 * packages verified in-process by the cfcert cube checker
 * (cf_cube_check_cnf) for both the root-refuter and split shapes.
 *
 * Split/sharing counters under parallel contention are timing
 * dependent upstream too; only the deterministic-regime counts
 * are asserted exactly.
 */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cf_cube.h"
#include "cf_cube_search.h"
#include "cf_solver.h"

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond, ...)                                                     \
  do {                                                                       \
    g_checks++;                                                              \
    if (!(cond)) {                                                           \
      g_failures++;                                                          \
      printf("FAIL %s:%d: ", __FILE__, __LINE__);                            \
      printf(__VA_ARGS__);                                                   \
      printf("\n");                                                          \
    }                                                                        \
  } while (0)

static CfOptions base_options(void) {
  CfOptions o = cf_options_library_default();
  o.reduce_policy = CF_RED_CADICAL;
  o.mode_switching = 1;
  o.mode_focused_vmtf = 0;
  o.mode_stable_only = 0;
  o.binary_strengthening.max_size = 0; /* CLI default */
  return o;
}

static void add_clause(CfCnfFormula* f, const int32_t* lits, size_t n) {
  if (!cf_cnf_formula_push(f, lits, n)) {
    printf("FAIL: formula push OOM\n");
    g_failures++;
  }
}

/* PHP(pigeons=holes+1, holes), lit(p,h) = 1 + p*holes + h. */
static void make_php(CfCnfFormula* f, int holes) {
  int pigeons = holes + 1;
  int p, h, a, b;
  cf_cnf_formula_init(f);
  for (p = 0; p < pigeons; p++) {
    int32_t clause[16];
    for (h = 0; h < holes; h++) clause[h] = 1 + p * holes + h;
    add_clause(f, clause, (size_t)holes);
  }
  for (h = 0; h < holes; h++) {
    for (a = 0; a < pigeons; a++) {
      for (b = a + 1; b < pigeons; b++) {
        int32_t clause[2];
        clause[0] = -(1 + a * holes + h);
        clause[1] = -(1 + b * holes + h);
        add_clause(f, clause, 2);
      }
    }
  }
}

static uint64_t g_rng_state;
static uint64_t rng_next(void) {
  g_rng_state = g_rng_state * UINT64_C(6364136223846793005) +
                UINT64_C(1442695040888963407);
  return g_rng_state >> 11;
}

/* Random 3SAT: n vars, m clauses of 3 distinct vars. */
static void make_random_3sat(CfCnfFormula* f, int n, int m, uint64_t seed) {
  int i;
  g_rng_state = seed != 0 ? seed : 1;
  cf_cnf_formula_init(f);
  for (i = 0; i < m; i++) {
    int32_t clause[3];
    int32_t vars[3];
    int k, j;
    for (k = 0; k < 3; k++) {
      int32_t v;
      bool dup;
      do {
        dup = false;
        v = 1 + (int32_t)(rng_next() % (uint64_t)n);
        for (j = 0; j < k; j++)
          if (vars[j] == v) dup = true;
      } while (dup);
      vars[k] = v;
      clause[k] = (rng_next() & 1) ? v : -v;
    }
    add_clause(f, clause, 3);
  }
}

static int sequential_verdict(const CfCnfFormula* f,
                              const CfOptions* base) {
  CfSolver* s = cf_new();
  int result;
  size_t i;
  if (s == NULL) return -999;
  if (cf_configure(s, base) != CF_OK) {
    cf_free(s);
    return -999;
  }
  for (i = 0; i < f->len; i++)
    (void)cf_add_clause(s, f->clauses[i].data, f->clauses[i].len);
  result = cf_solve(s);
  cf_free(s);
  return result;
}

static CfCubeSearchOptions cube_options(int workers) {
  CfCubeSearchOptions o = cf_cube_search_options_default();
  o.workers = workers;
  return o;
}

static void run_case(const CfCnfFormula* f, int32_t declared,
                     const CfCubeSearchOptions* copts, const char* what) {
  CfOptions base = base_options();
  CfCubeSearchResult r;
  int expected = sequential_verdict(f, &base);
  bool ok = cf_cube_search(f, declared, copts, &base, &r);
  CHECK(ok, "%s: search failed (oom=%d failed=%d error=%s)", what, r.oom,
        r.failed, r.error);
  if (ok) {
    CHECK(r.status == expected, "%s: verdict %d != sequential %d", what,
          r.status, expected);
    if (r.status == CF_RESULT_SAT) {
      CHECK(r.model.len == (size_t)declared, "%s: model len %zu != %d",
            what, r.model.len, declared);
      CHECK(cf_cube_search_valid_model(f, r.model.data, r.model.len),
            "%s: SAT model does not satisfy the CNF", what);
    }
  }
  cf_cube_search_result_free(&r);
}

/* Verify a certificate against the original CNF via the cfcert
 * checker (write binary package to a tmpfile, rewind, check). */
static bool verify_certificate(const CfCnfFormula* f, int32_t declared,
                               const CfCubeCertificate* cert,
                               size_t* covered_out) {
  FILE* tmp = tmpfile();
  bool ok = false;
  char err[256] = "";
  CfCnf orig;
  const int32_t** ptrs = NULL;
  size_t* lens = NULL;
  size_t i;
  if (tmp == NULL) return false;
  if (!cf_cube_write_binary(tmp, cert, err, sizeof(err))) {
    printf("  write_binary failed: %s\n", err);
    fclose(tmp);
    return false;
  }
  rewind(tmp);
  ptrs = (const int32_t**)malloc((f->len != 0 ? f->len : 1) * sizeof(void*));
  lens = (size_t*)malloc((f->len != 0 ? f->len : 1) * sizeof(size_t));
  if (ptrs == NULL || lens == NULL) {
    free(ptrs);
    free(lens);
    fclose(tmp);
    return false;
  }
  for (i = 0; i < f->len; i++) {
    ptrs[i] = f->clauses[i].data;
    lens[i] = f->clauses[i].len;
  }
  if (!cf_cnf_from_clauses(ptrs, lens, f->len, declared, &orig)) {
    free(ptrs);
    free(lens);
    fclose(tmp);
    return false;
  }
  ok = cf_cube_check_cnf(tmp, &orig, declared, covered_out, err,
                         sizeof(err));
  if (!ok) printf("  cube check failed: %s\n", err);
  cf_cnf_free(&orig);
  free(ptrs);
  free(lens);
  fclose(tmp);
  return ok;
}

static void test_trivial(void) {
  CfCnfFormula f;
  CfCubeSearchOptions o;
  CfOptions base = base_options();
  printf("test_trivial\n");
  /* SAT */
  cf_cnf_formula_init(&f);
  { int32_t c[] = {1, 2}; add_clause(&f, c, 2); }
  { int32_t c[] = {-1}; add_clause(&f, c, 1); }
  o = cube_options(2);
  run_case(&f, 2, &o, "trivial SAT w2");
  o = cube_options(4);
  run_case(&f, 2, &o, "trivial SAT w4");
  cf_cnf_formula_free(&f);
  /* UNSAT unit contradiction */
  cf_cnf_formula_init(&f);
  { int32_t c[] = {1}; add_clause(&f, c, 1); }
  { int32_t c[] = {-1}; add_clause(&f, c, 1); }
  o = cube_options(1);
  run_case(&f, 1, &o, "trivial UNSAT w1");
  o = cube_options(4);
  run_case(&f, 1, &o, "trivial UNSAT w4");
  cf_cnf_formula_free(&f);
  /* empty CNF: SAT */
  cf_cnf_formula_init(&f);
  o = cube_options(2);
  run_case(&f, 3, &o, "empty CNF w2");
  cf_cnf_formula_free(&f);
  /* empty clause: UNSAT */
  cf_cnf_formula_init(&f);
  add_clause(&f, NULL, 0);
  o = cube_options(2);
  run_case(&f, 2, &o, "empty clause w2");
  /* empty clause with LRUP: certificate must verify. */
  {
    CfCubeSearchResult r;
    CfCubeSearchOptions lo = cube_options(2);
    size_t covered = 0;
    lo.lrup = true;
    CHECK(cf_cube_search(&f, 2, &lo, &base, &r), "empty clause lrup run");
    CHECK(r.status == CF_RESULT_UNSAT, "empty clause lrup UNSAT");
    CHECK(r.certificate != NULL, "empty clause lrup certificate present");
    if (r.certificate != NULL)
      CHECK(verify_certificate(&f, 2, r.certificate, &covered) &&
                covered >= 1,
            "empty clause certificate verifies (covered=%zu)", covered);
    cf_cube_search_result_free(&r);
  }
  cf_cnf_formula_free(&f);
}

static void test_php_equivalence(void) {
  CfCnfFormula f;
  int holes;
  int workers_list[] = {1, 2, 4, 8};
  size_t wi;
  printf("test_php_equivalence\n");
  for (holes = 4; holes <= 6; holes++) {
    make_php(&f, holes);
    for (wi = 0; wi < sizeof(workers_list) / sizeof(workers_list[0]); wi++) {
      char what[64];
      CfCubeSearchOptions o = cube_options(workers_list[wi]);
      int32_t declared = (holes + 1) * holes;
      snprintf(what, sizeof(what), "php holes=%d w=%d", holes,
               workers_list[wi]);
      run_case(&f, declared, &o, what);
    }
    cf_cnf_formula_free(&f);
  }
}

static void test_random_equivalence(void) {
  CfCnfFormula f;
  uint64_t seeds[] = {1, 7, 42, 12345};
  size_t si;
  int w;
  printf("test_random_equivalence\n");
  for (si = 0; si < sizeof(seeds) / sizeof(seeds[0]); si++) {
    make_random_3sat(&f, 25, 110, seeds[si]);
    for (w = 1; w <= 4; w *= 2) {
      char what[64];
      CfCubeSearchOptions o = cube_options(w);
      snprintf(what, sizeof(what), "rand3sat25 seed=%llu w=%d",
               (unsigned long long)seeds[si], w);
      run_case(&f, 25, &o, what);
    }
    cf_cnf_formula_free(&f);
  }
  /* Harder mixed batch. */
  make_random_3sat(&f, 40, 170, 999);
  {
    CfCubeSearchOptions o = cube_options(4);
    run_case(&f, 40, &o, "rand3sat40 w4");
    o = cube_options(4);
    o.root_worker = false;
    run_case(&f, 40, &o, "rand3sat40 w4 noroot");
  }
  cf_cnf_formula_free(&f);
}

static void test_deterministic_regimes(void) {
  CfCnfFormula f;
  CfOptions base = base_options();
  CfCubeSearchOptions o;
  CfCubeSearchResult r1, r2;
  printf("test_deterministic_regimes\n");
  make_php(&f, 5);
  /* workers=1: no root (needs 2+), single cube worker solves the
   * whole formula; splitting is impossible (nobody idles to ask). */
  o = cube_options(1);
  CHECK(cf_cube_search(&f, 30, &o, &base, &r1), "w1 run");
  CHECK(r1.status == CF_RESULT_UNSAT, "w1 UNSAT");
  CHECK(r1.cube.cubes == 1 && r1.cube.splits == 0 && r1.cube.refuted == 1,
        "w1 deterministic counts cubes=%llu splits=%llu refuted=%llu",
        (unsigned long long)r1.cube.cubes, (unsigned long long)r1.cube.splits,
        (unsigned long long)r1.cube.refuted);
  CHECK(!r1.cube.root_worker, "w1 no root worker");
  cf_cube_search_result_free(&r1);
  /* workers=2 with root: the only cube worker never idles while its
   * cube runs, and the root worker never asks to split, so still no
   * splits; the root refutes the formula whole. */
  o = cube_options(2);
  CHECK(cf_cube_search(&f, 30, &o, &base, &r1), "w2 run");
  CHECK(r1.status == CF_RESULT_UNSAT, "w2 UNSAT");
  CHECK(r1.cube.cubes == 1 && r1.cube.splits == 0,
        "w2 deterministic counts cubes=%llu splits=%llu",
        (unsigned long long)r1.cube.cubes, (unsigned long long)r1.cube.splits);
  CHECK(r1.cube.root_worker, "w2 root worker ran");
  cf_cube_search_result_free(&r1);
  /* seed determinism at w1: identical stats on repeat. */
  o = cube_options(1);
  o.seed = 42;
  CHECK(cf_cube_search(&f, 30, &o, &base, &r1), "w1 seeded run1");
  CHECK(cf_cube_search(&f, 30, &o, &base, &r2), "w1 seeded run2");
  CHECK(r1.status == r2.status && r1.stats.conflicts == r2.stats.conflicts &&
            r1.cube.cubes == r2.cube.cubes,
        "w1 seeded stats deterministic (%llu vs %llu conflicts)",
        (unsigned long long)r1.stats.conflicts,
        (unsigned long long)r2.stats.conflicts);
  cf_cube_search_result_free(&r1);
  cf_cube_search_result_free(&r2);
  cf_cnf_formula_free(&f);
}

static void test_sharing_and_noroot(void) {
  CfCnfFormula f;
  CfCubeSearchOptions o;
  printf("test_sharing_and_noroot\n");
  make_php(&f, 7);
  o = cube_options(4);
  o.split_seconds = 0.0;
  o.root_worker = false;
  run_case(&f, 56, &o, "php7 w4 noroot split0 share");
  o.share = false;
  run_case(&f, 56, &o, "php7 w4 noroot split0 noshare");
  o = cube_options(4);
  o.split_seconds = 0.0;
  run_case(&f, 56, &o, "php7 w4 root split0 share");
  cf_cnf_formula_free(&f);
}

static void test_lrup_packages(void) {
  CfCnfFormula f;
  CfOptions base = base_options();
  printf("test_lrup_packages\n");
  /* Root-refuter shape (workers=2, splits impossible). */
  make_php(&f, 5);
  {
    CfCubeSearchOptions o = cube_options(2);
    CfCubeSearchResult r;
    size_t covered = 0;
    o.lrup = true;
    CHECK(cf_cube_search(&f, 30, &o, &base, &r), "lrup root run");
    CHECK(r.status == CF_RESULT_UNSAT, "lrup root UNSAT");
    CHECK(r.certificate != NULL, "lrup root certificate present");
    if (r.certificate != NULL) {
      CHECK(verify_certificate(&f, 30, r.certificate, &covered),
            "lrup root certificate verifies (covered=%zu)", covered);
    }
    cf_cube_search_result_free(&r);
  }
  /* SAT with lrup: no certificate. */
  {
    CfCnfFormula sat;
    CfCubeSearchOptions o = cube_options(2);
    CfCubeSearchResult r;
    cf_cnf_formula_init(&sat);
    { int32_t c[] = {1, 2}; add_clause(&sat, c, 2); }
    o.lrup = true;
    CHECK(cf_cube_search(&sat, 2, &o, &base, &r), "lrup SAT run");
    CHECK(r.status == CF_RESULT_SAT, "lrup SAT status");
    CHECK(r.certificate == NULL, "lrup SAT has no certificate");
    cf_cube_search_result_free(&r);
    cf_cnf_formula_free(&sat);
  }
  /* UNSAT without lrup: no certificate. */
  {
    CfCubeSearchOptions o = cube_options(2);
    CfCubeSearchResult r;
    CHECK(cf_cube_search(&f, 30, &o, &base, &r), "nolrup run");
    CHECK(r.certificate == NULL, "nolrup certificate absent");
    cf_cube_search_result_free(&r);
  }
  cf_cnf_formula_free(&f);
  /* Split shape: no root, split_seconds=0, larger PHP. Splits may
   * or may not fire depending on timing, but the package must
   * verify either way (refuter path included). */
  make_php(&f, 8);
  {
    CfCubeSearchOptions o = cube_options(4);
    CfCubeSearchResult r;
    size_t covered = 0;
    o.lrup = true;
    o.root_worker = false;
    o.split_seconds = 0.0;
    o.max_depth = 10;
    CHECK(cf_cube_search(&f, 72, &o, &base, &r), "lrup split run");
    CHECK(r.status == CF_RESULT_UNSAT, "lrup split UNSAT (err=%s)", r.error);
    CHECK(r.certificate != NULL, "lrup split certificate present");
    if (r.certificate != NULL) {
      CHECK(verify_certificate(&f, 72, r.certificate, &covered),
            "lrup split certificate verifies (covered=%zu cubes=%llu "
            "splits=%llu)",
            covered, (unsigned long long)r.cube.cubes,
            (unsigned long long)r.cube.splits);
    }
    cf_cube_search_result_free(&r);
  }
  cf_cnf_formula_free(&f);
}

static void test_cube_inprocess(void) {
  CfCnfFormula f;
  CfOptions base = base_options();
  CfCubeSearchOptions o;
  CfCubeSearchResult r;
  printf("test_cube_inprocess\n");
  base.inprocess.probe = 1;
  base.inprocess.vivify = 1;
  base.inprocess.subsume = 1;
  base.inprocess.eliminate = 1;
  make_php(&f, 5);
  o = cube_options(2);
  o.cube_inprocessing = true;
  CHECK(cf_cube_search(&f, 30, &o, &base, &r), "cube-inprocess run");
  CHECK(r.status == CF_RESULT_UNSAT, "cube-inprocess UNSAT (err=%s)",
        r.error);
  cf_cube_search_result_free(&r);
  /* Default: cube workers have inprocessing cleared, root keeps it. */
  o.cube_inprocessing = false;
  CHECK(cf_cube_search(&f, 30, &o, &base, &r), "root-inprocess run");
  CHECK(r.status == CF_RESULT_UNSAT, "root-inprocess UNSAT (err=%s)",
        r.error);
  cf_cube_search_result_free(&r);
  cf_cnf_formula_free(&f);
}

static void test_memory_and_time(void) {
  CfCnfFormula f;
  CfOptions base = base_options();
  CfCubeSearchOptions o;
  CfCubeSearchResult r;
  printf("test_memory_and_time\n");
  make_php(&f, 5);
  /* Tiny budget: at most the first worker starts, but the last
   * worker is never retired, so the search still completes. */
  o = cube_options(4);
  o.memory_limit_bytes = UINT64_C(1) << 20;
  CHECK(cf_cube_search(&f, 30, &o, &base, &r), "tiny-memory run");
  CHECK(r.status == CF_RESULT_UNSAT, "tiny-memory UNSAT (err=%s)", r.error);
  CHECK(r.cube.workers_started >= 1, "tiny-memory started=%d",
        r.cube.workers_started);
  cf_cube_search_result_free(&r);
  cf_cnf_formula_free(&f);
  /* Time limit: hard PHP cannot finish in 200 ms. */
  make_php(&f, 11);
  o = cube_options(4);
  o.time_limit_seconds = 0.2;
  CHECK(cf_cube_search(&f, 132, &o, &base, &r), "time-limit run");
  CHECK(r.status == CF_RESULT_UNKNOWN, "time-limit UNKNOWN (got %d)",
        r.status);
  cf_cube_search_result_free(&r);
  cf_cnf_formula_free(&f);
}

static void test_invalid_options(void) {
  CfCnfFormula f;
  CfOptions base = base_options();
  CfCubeSearchOptions o;
  CfCubeSearchResult r;
  printf("test_invalid_options\n");
  cf_cnf_formula_init(&f);
  { int32_t c[] = {1}; add_clause(&f, c, 1); }
  o = cube_options(0);
  CHECK(!cf_cube_search(&f, 1, &o, &base, &r) && r.failed,
        "workers=0 rejected");
  cf_cube_search_result_free(&r);
  o = cube_options(2);
  o.max_depth = 41;
  CHECK(!cf_cube_search(&f, 1, &o, &base, &r) && r.failed,
        "max_depth=41 rejected");
  cf_cube_search_result_free(&r);
  o = cube_options(2);
  CHECK(!cf_cube_search(&f, 0, &o, &base, &r) && r.failed,
        "literal outside declared range rejected");
  cf_cube_search_result_free(&r);
  o = cube_options(2);
  o.time_limit_seconds = -1.0;
  CHECK(!cf_cube_search(&f, 1, &o, &base, &r) && r.failed,
        "negative time limit rejected");
  cf_cube_search_result_free(&r);
  cf_cnf_formula_free(&f);
}

static void test_select_split_variable(void) {
  CfSolver* s;
  CfOptions base = base_options();
  int32_t picked;
  printf("test_select_split_variable\n");
  s = cf_new();
  CHECK(s != NULL, "solver new");
  if (s == NULL) return;
  CHECK(cf_configure(s, &base) == CF_OK, "configure");
  { int32_t c[] = {1, 2, 3}; CHECK(cf_add_clause(s, c, 3) == 1, "add1"); }
  { int32_t c[] = {-1, 2}; CHECK(cf_add_clause(s, c, 2) == 1, "add2"); }
  { int32_t c[] = {-2, 3}; CHECK(cf_add_clause(s, c, 2) == 1, "add3"); }
  { int32_t c[] = {1, -3}; CHECK(cf_add_clause(s, c, 2) == 1, "add4"); }
  { int32_t c[] = {-1, -2}; CHECK(cf_add_clause(s, c, 2) == 1, "add5"); }
  picked = cf_select_split_variable(s, NULL, 0, 3, 4);
  CHECK(picked >= 1 && picked <= 3, "picked in range (got %d)", picked);
  CHECK(cf_decision_level_pub(s) == 0, "back at root after probe");
  {
    /* Assumption 1 propagates to every variable: no candidate. */
    int32_t assumptions[] = {1};
    picked = cf_select_split_variable(s, assumptions, 1, 3, 4);
    CHECK(picked == 0, "all-implied picks 0 (got %d)", picked);
    CHECK(cf_decision_level_pub(s) == 0, "back at root after abandon");
  }
  /* All remaining vars forced: unit clauses assign everything. */
  {
    CfSolver* s2 = cf_new();
    int32_t picked2;
    CHECK(s2 != NULL, "solver2 new");
    if (s2 != NULL) {
      CHECK(cf_configure(s2, &base) == CF_OK, "configure2");
      { int32_t c[] = {1}; (void)cf_add_clause(s2, c, 1); }
      { int32_t c[] = {2}; (void)cf_add_clause(s2, c, 1); }
      picked2 = cf_select_split_variable(s2, NULL, 0, 2, 4);
      CHECK(picked2 == 0, "all-assigned picks 0 (got %d)", picked2);
      cf_free(s2);
    }
  }
  cf_free(s);
}

int main(void) {
  test_trivial();
  test_php_equivalence();
  test_random_equivalence();
  test_deterministic_regimes();
  test_sharing_and_noroot();
  test_lrup_packages();
  test_cube_inprocess();
  test_memory_and_time();
  test_invalid_options();
  test_select_split_variable();
  printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
