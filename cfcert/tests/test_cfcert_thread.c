/* test_cfcert_thread.c - concurrent Farkas detector/checker calls
 * against sequential oracles (allocator-unification slice; closes
 * the cf_farkas sort-context race, audit F4 / Phase 11 row 7).
 *
 * The staged/weighted detector paths sort through process-global
 * context pointers (cf_sort_ctx_lits in cf_clause_index_build,
 * cf_weighted_sort_adj in the weighted meta-clique search). Those
 * contexts are now thread-local (cfcert/cf_farkas.c, the Phase 11
 * TLS pattern), and the cf_util QPF lazy caches are CAS-published.
 * This test hammers all three detector entry points (partition =
 * the --diagnose scout, weighted, staged) plus cf_check_farkas /
 * cf_check_farkas_staged from 4 threads released through a common
 * start gate, comparing kind/reason/accounting/certificate
 * fingerprint/checker verdict per call against sequential
 * main-thread oracles on the same instances:
 *   - phase A: per-thread CfCnf copies (each worker owns its CNF);
 *   - phase B: one shared read-only CfCnf per instance (the exact
 *     F4 harness shape: concurrent staged+weighted calls);
 *   - phase C: build/detect/free churn (cfcert_grow now grows via
 *     cfp_realloc, released via cfp_free - exercised concurrently).
 * Workers never print and touch no shared mutable state except the
 * atomic start gate; per-job counters are aggregated after join
 * (the test_cf_thread pattern).
 */
#include "cf_allocator.h"
#include "cf_farkas.h"
#include "cf_thread.h"
#include "cf_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond, ...)                                                     \
  do {                                                                       \
    ++g_checks;                                                              \
    if (!(cond)) {                                                           \
      ++g_failures;                                                          \
      printf("  FAIL %s:%d: ", __FILE__, __LINE__);                           \
      printf(__VA_ARGS__);                                                   \
      printf("\n");                                                          \
    }                                                                        \
  } while (0)

/* ---------------- clause builder (from test_cfcert_farkas) ---------------- */

typedef struct {
  int32_t** lits;
  size_t* lens;
  size_t n;
  size_t lits_cap;
  size_t lens_cap;
} TestClauses;

static void tc_init(TestClauses* tc) { memset(tc, 0, sizeof(*tc)); }

static void tc_free(TestClauses* tc) {
  size_t i;
  for (i = 0; i < tc->n; ++i) free(tc->lits[i]); /* plain malloc copies */
  cfp_free(tc->lits); /* cfcert_grow arrays: cfp-paired */
  cfp_free(tc->lens);
  memset(tc, 0, sizeof(*tc));
}

static bool tc_add(TestClauses* tc, const int32_t* lits, size_t n) {
  int32_t* copy = NULL;
  if (n != 0) {
    copy = (int32_t*)malloc(n * sizeof(int32_t));
    if (copy == NULL) return false;
    memcpy(copy, lits, n * sizeof(int32_t));
  }
  if (!cfcert_grow((void**)&tc->lits, &tc->lits_cap, tc->n + 1, sizeof(int32_t*)) ||
      !cfcert_grow((void**)&tc->lens, &tc->lens_cap, tc->n + 1, sizeof(size_t))) {
    free(copy);
    return false;
  }
  tc->lits[tc->n] = copy;
  tc->lens[tc->n] = n;
  ++tc->n;
  return true;
}

static bool tc_add2(TestClauses* tc, int32_t a, int32_t b) {
  int32_t pair[2];
  pair[0] = a;
  pair[1] = b;
  return tc_add(tc, pair, 2);
}

static bool tc_to_cnf(const TestClauses* tc, CfCnf* out) {
  return cf_cnf_from_clauses((const int32_t* const*)tc->lits, tc->lens, tc->n, -1, out);
}

/* Generators ported from tests/test_farkas.cpp (same clause shapes
 * as test_cfcert_farkas: square-free PHP, planted weighted clique,
 * staged rphp). */
static bool square_free(TestClauses* tc, int p, int h) {
  int pp, hh, a, b;
  for (pp = 0; pp < p; ++pp) {
    int32_t clause[64];
    for (hh = 0; hh < h; ++hh) clause[hh] = pp * h + hh + 1;
    if (!tc_add(tc, clause, (size_t)h)) return false;
  }
  for (hh = 0; hh < h; ++hh) {
    for (a = 0; a < p; ++a) {
      for (b = a + 1; b < p; ++b) {
        if (!tc_add2(tc, -(a * h + hh + 1), -(b * h + hh + 1))) return false;
      }
    }
  }
  return true;
}

static bool gc_like(TestClauses* tc, int nvert, int k) {
  int v, c, a, b;
  int edges[64][2];
  int n_edges = 0;
  for (v = 0; v < nvert; ++v) {
    int32_t clause[64];
    int p;
    for (p = 0; p < k; ++p) clause[p] = v * k + p + 1;
    if (!tc_add(tc, clause, (size_t)k)) return false;
  }
  for (a = 0; a <= k; ++a) {
    for (b = a + 1; b <= k; ++b) {
      edges[n_edges][0] = a;
      edges[n_edges][1] = b;
      ++n_edges;
    }
  }
  if (nvert > k + 1) {
    edges[n_edges][0] = 0;
    edges[n_edges][1] = k + 1;
    ++n_edges;
    edges[n_edges][0] = 1;
    edges[n_edges][1] = k + 1;
    ++n_edges;
  }
  {
    int e;
    for (e = 0; e < n_edges; ++e) {
      for (c = 0; c < k; ++c) {
        if (!tc_add2(tc, -(edges[e][0] * k + c + 1), -(edges[e][1] * k + c + 1)))
          return false;
      }
    }
  }
  return true;
}

static bool rphp_like(TestClauses* tc, int n, int k) {
  int p, h, a, b, kk;
  for (p = 0; p < n; ++p) {
    int32_t clause[64];
    for (h = 0; h < n; ++h) clause[h] = p * n + h + 1;
    if (!tc_add(tc, clause, (size_t)n)) return false;
  }
  for (h = 0; h < n; ++h) {
    for (a = 0; a < n; ++a) {
      for (b = a + 1; b < n; ++b) {
        if (!tc_add2(tc, -(a * n + h + 1), -(b * n + h + 1))) return false;
      }
    }
  }
  for (h = 0; h < n; ++h) {
    for (p = 0; p < n; ++p) {
      if (!tc_add2(tc, -(p * n + h + 1), n * n + n * k + h + 1)) return false;
    }
  }
  for (h = 0; h < n; ++h) {
    int32_t clause[64];
    clause[0] = -(n * n + n * k + h + 1);
    for (kk = 0; kk < k; ++kk) clause[kk + 1] = n * n + h * k + kk + 1;
    if (!tc_add(tc, clause, (size_t)k + 1)) return false;
  }
  for (a = 0; a < n; ++a) {
    for (b = a + 1; b < n; ++b) {
      for (kk = 0; kk < k; ++kk) {
        int32_t clause[4];
        clause[0] = -(n * n + n * k + a + 1);
        clause[1] = -(n * n + n * k + b + 1);
        clause[2] = -(n * n + a * k + kk + 1);
        clause[3] = -(n * n + b * k + kk + 1);
        if (!tc_add(tc, clause, 4)) return false;
      }
    }
  }
  return true;
}

/* ---------------- oracles ---------------- */

enum { INST_PHP32 = 0, INST_GC53 = 1, INST_RPHP32 = 2, N_INST = 3 };
enum { DET_PARTITION = 0, DET_WEIGHTED = 1, DET_STAGED = 2, N_DET = 3 };

typedef struct {
  int kind; /* CfFarkasDetectionKind or CfFarkasStagedDetectionKind */
  char reason[256];
  uint64_t rows, cited, nnz, bits;
  uint64_t eff_nnz, work;
  int64_t margin; /* rhs_diff for v1, margin for staged */
  uint64_t cert_fp;
  bool check_ok; /* checker accepts the bound certificate (refuted only) */
} Oracle;

static uint64_t fp_mix(uint64_t h, uint64_t v) {
  h ^= v + (uint64_t)0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
  return h;
}

static uint64_t v1_cert_fp(const CfFarkasCertificate* cert) {
  uint64_t h = 1469598103934665603ULL;
  size_t i, j;
  h = fp_mix(h, (uint64_t)cert->n_rows);
  for (i = 0; i < cert->n_rows; ++i) {
    h = fp_mix(h, (uint64_t)cert->rows[i].templ);
    h = fp_mix(h, (uint64_t)cert->rows[i].n_literals);
    h = fp_mix(h, (uint64_t)cert->rows[i].multiplier);
    for (j = 0; j < cert->rows[i].n_literals; ++j)
      h = fp_mix(h, (uint64_t)(uint32_t)cert->rows[i].literals[j]);
  }
  return h;
}

static uint64_t staged_cert_fp(const CfFarkasStagedCertificate* cert) {
  uint64_t h = 1469598103934665603ULL;
  size_t i, j;
  h = fp_mix(h, (uint64_t)cert->n_records);
  for (i = 0; i < cert->n_records; ++i) {
    h = fp_mix(h, (uint64_t)cert->records[i].kind);
    h = fp_mix(h, cert->records[i].ge ? 1u : 0u);
    h = fp_mix(h, (uint64_t)cert->records[i].n_literals);
    for (j = 0; j < cert->records[i].n_literals; ++j)
      h = fp_mix(h, (uint64_t)(uint32_t)cert->records[i].literals[j]);
  }
  return h;
}

static TestClauses g_tc[N_INST];
static CfCnf g_shared_cnf[N_INST]; /* phase B: read-only after build */
static Oracle g_oracle[N_INST][N_DET];

static void oracle_one_v1(int inst, int det, const CfCnf* cnf, bool weighted) {
  CfFarkasDetection d = weighted ? cf_detect_weighted_farkas(cnf, NULL)
                                 : cf_detect_partition_farkas(cnf, NULL);
  Oracle* o = &g_oracle[inst][det];
  memset(o, 0, sizeof(*o));
  o->kind = (int)d.kind;
  snprintf(o->reason, sizeof(o->reason), "%s", d.reason);
  o->rows = d.rows;
  o->cited = d.cited;
  o->nnz = d.nnz;
  o->bits = d.bits;
  o->margin = d.rhs_diff;
  o->cert_fp = v1_cert_fp(&d.certificate);
  if (d.kind == CF_FARKAS_DETECT_REFUTED) {
    CfFarkasCheckResult r;
    CHECK(cf_farkas_bind_formula_id(&d.certificate, "oracle-id"),
          "oracle bind inst=%d det=%d", inst, det);
    r = cf_check_farkas(cnf, &d.certificate, "oracle-id");
    o->check_ok = r.ok && r.refuted;
  }
  cf_farkas_detection_free(&d);
}

static void oracle_one_staged(int inst, const CfCnf* cnf) {
  CfFarkasStagedDetection d = cf_detect_staged_farkas(cnf, NULL);
  Oracle* o = &g_oracle[inst][DET_STAGED];
  memset(o, 0, sizeof(*o));
  o->kind = (int)d.kind;
  snprintf(o->reason, sizeof(o->reason), "%s", d.reason);
  o->rows = d.rows;
  o->cited = d.cited;
  o->nnz = d.nnz;
  o->bits = d.bits;
  o->eff_nnz = d.eff_nnz;
  o->work = d.work;
  o->margin = d.margin;
  o->cert_fp = staged_cert_fp(&d.certificate);
  if (d.kind == CF_FARKAS_STAGED_DETECT_REFUTED) {
    CfFarkasStagedCheckResult r;
    CHECK(cf_farkas_staged_bind_formula_id(&d.certificate, "oracle-id"),
          "oracle staged bind inst=%d", inst);
    r = cf_check_farkas_staged(cnf, &d.certificate, "oracle-id");
    o->check_ok = r.ok && r.refuted;
  }
  cf_farkas_staged_detection_free(&d);
}

/* Runs one detector on cnf (worker side; no printing, counts into
 * the job counters). Returns checks performed via *job. */
typedef struct {
  int worker_id;
  CfAtomicFlag* gate;
  int checks;
  int failures;
} Job;

static void job_check(Job* job, bool cond, const char* what, int inst, int det) {
  ++job->checks;
  if (!cond) {
    ++job->failures;
    if (job->failures <= 5)
      printf("  worker %d FAIL %s inst=%d det=%d\n", job->worker_id, what, inst, det);
  }
}

static void run_det_v1(Job* job, int inst, int det, const CfCnf* cnf) {
  const Oracle* o = &g_oracle[inst][det];
  bool weighted = det == DET_WEIGHTED;
  CfFarkasDetection d = weighted ? cf_detect_weighted_farkas(cnf, NULL)
                                 : cf_detect_partition_farkas(cnf, NULL);
  job_check(job, (int)d.kind == o->kind, "kind", inst, det);
  job_check(job, strcmp(d.reason, o->reason) == 0, "reason", inst, det);
  job_check(job, d.rows == o->rows && d.cited == o->cited && d.nnz == o->nnz &&
                     d.bits == o->bits && d.rhs_diff == o->margin,
            "accounting", inst, det);
  job_check(job, v1_cert_fp(&d.certificate) == o->cert_fp, "cert fingerprint", inst, det);
  if (d.kind == CF_FARKAS_DETECT_REFUTED) {
    CfFarkasCheckResult r;
    job_check(job, cf_farkas_bind_formula_id(&d.certificate, "oracle-id"), "bind", inst, det);
    r = cf_check_farkas(cnf, &d.certificate, "oracle-id");
    job_check(job, r.ok && r.refuted == o->check_ok, "checker verdict", inst, det);
  }
  cf_farkas_detection_free(&d);
}

static void run_det_staged(Job* job, int inst, const CfCnf* cnf) {
  const Oracle* o = &g_oracle[inst][DET_STAGED];
  CfFarkasStagedDetection d = cf_detect_staged_farkas(cnf, NULL);
  job_check(job, (int)d.kind == o->kind, "kind", inst, DET_STAGED);
  job_check(job, strcmp(d.reason, o->reason) == 0, "reason", inst, DET_STAGED);
  job_check(job, d.rows == o->rows && d.cited == o->cited && d.nnz == o->nnz &&
                     d.bits == o->bits && d.eff_nnz == o->eff_nnz && d.work == o->work &&
                     d.margin == o->margin,
            "accounting", inst, DET_STAGED);
  job_check(job, staged_cert_fp(&d.certificate) == o->cert_fp, "cert fingerprint", inst,
            DET_STAGED);
  if (d.kind == CF_FARKAS_STAGED_DETECT_REFUTED) {
    CfFarkasStagedCheckResult r;
    job_check(job, cf_farkas_staged_bind_formula_id(&d.certificate, "oracle-id"), "bind",
              inst, DET_STAGED);
    r = cf_check_farkas_staged(cnf, &d.certificate, "oracle-id");
    job_check(job, r.ok && r.refuted == o->check_ok, "checker verdict", inst, DET_STAGED);
  }
  cf_farkas_staged_detection_free(&d);
}

static void run_all_detectors(Job* job, int inst, const CfCnf* cnf) {
  run_det_v1(job, inst, DET_PARTITION, cnf);
  run_det_v1(job, inst, DET_WEIGHTED, cnf);
  run_det_staged(job, inst, cnf);
}

static void* worker_fn(void* arg) {
  Job* job = (Job*)arg;
  int iter, inst = 0;
  uint64_t prev_ns = 0;
  while (!cf_atomic_flag_load(job->gate)) {
    /* spin until main releases all workers together */
  }
  /* Clock sanity under concurrency (Windows CAS caches / POSIX
   * stateless): samples must be monotonic within this thread. */
  for (iter = 0; iter < 100; ++iter) {
    uint64_t now = cfcert_now_ns();
    job_check(job, now >= prev_ns, "cfcert_now_ns monotonic", inst, DET_PARTITION);
    prev_ns = now;
    (void)cfcert_now_ms();
  }
  /* Phase A: per-thread CNF copies. */
  for (iter = 0; iter < 12; ++iter) {
    for (inst = 0; inst < N_INST; ++inst) {
      CfCnf cnf;
      bool built = tc_to_cnf(&g_tc[inst], &cnf);
      job_check(job, built, "phase A cnf build", inst, DET_PARTITION);
      if (built) {
        run_all_detectors(job, inst, &cnf);
        cf_cnf_free(&cnf);
      }
    }
  }
  /* Phase B: shared read-only CNFs (detectors take const CfCnf*). */
  for (iter = 0; iter < 12; ++iter) {
    for (inst = 0; inst < N_INST; ++inst) run_all_detectors(job, inst, &g_shared_cnf[inst]);
  }
  /* Phase C: churn - build/detect/free cycles on the partition path. */
  for (iter = 0; iter < 30; ++iter) {
    CfCnf cnf;
    inst = (job->worker_id + iter) % N_INST;
    if (tc_to_cnf(&g_tc[inst], &cnf)) {
      run_det_v1(job, inst, DET_PARTITION, &cnf);
      cf_cnf_free(&cnf);
    } else {
      job_check(job, false, "phase C cnf build", inst, DET_PARTITION);
    }
  }
  return NULL;
}

int main(void) {
  enum { N_THREADS = 4 };
  Job jobs[N_THREADS];
  CfThread* threads[N_THREADS];
  CfAtomicFlag gate;
  int inst, t;

  for (inst = 0; inst < N_INST; ++inst) tc_init(&g_tc[inst]);
  CHECK(square_free(&g_tc[INST_PHP32], 3, 2), "php32 build");
  CHECK(gc_like(&g_tc[INST_GC53], 5, 3), "gc53 build");
  CHECK(rphp_like(&g_tc[INST_RPHP32], 3, 2), "rphp32 build");

  /* Sequential oracles (also pin the known-good verdicts: php32
   * partition refutes, gc53 weighted refutes while partition
   * abstains, rphp32 staged refutes - test_cfcert_farkas values). */
  for (inst = 0; inst < N_INST; ++inst) {
    CHECK(tc_to_cnf(&g_tc[inst], &g_shared_cnf[inst]), "shared cnf build inst=%d", inst);
    oracle_one_v1(inst, DET_PARTITION, &g_shared_cnf[inst], false);
    oracle_one_v1(inst, DET_WEIGHTED, &g_shared_cnf[inst], true);
    oracle_one_staged(inst, &g_shared_cnf[inst]);
  }
  CHECK(g_oracle[INST_PHP32][DET_PARTITION].kind == CF_FARKAS_DETECT_REFUTED &&
            g_oracle[INST_PHP32][DET_PARTITION].check_ok,
        "oracle php32 partition refutes+checks");
  CHECK(g_oracle[INST_GC53][DET_WEIGHTED].kind == CF_FARKAS_DETECT_REFUTED &&
            g_oracle[INST_GC53][DET_WEIGHTED].check_ok &&
            g_oracle[INST_GC53][DET_PARTITION].kind == CF_FARKAS_DETECT_ABSTAIN,
        "oracle gc53 weighted refutes, partition abstains");
  CHECK(g_oracle[INST_RPHP32][DET_STAGED].kind == CF_FARKAS_STAGED_DETECT_REFUTED &&
            g_oracle[INST_RPHP32][DET_STAGED].check_ok,
        "oracle rphp32 staged refutes+checks");

  cf_atomic_flag_init(&gate);
  for (t = 0; t < N_THREADS; ++t) {
    jobs[t].worker_id = t;
    jobs[t].gate = &gate;
    jobs[t].checks = 0;
    jobs[t].failures = 0;
    threads[t] = NULL;
    CHECK(cf_thread_create(&threads[t], worker_fn, &jobs[t]), "thread create %d", t);
  }
  cf_atomic_flag_store(&gate, true);
  for (t = 0; t < N_THREADS; ++t) {
    if (threads[t] != NULL) {
      void* result = NULL;
      CHECK(cf_thread_join(threads[t], &result), "thread join %d", t);
      CHECK(result == NULL, "worker result NULL %d", t);
    }
    g_checks += jobs[t].checks;
    g_failures += jobs[t].failures;
    printf("worker %d: %d checks, %d failures\n", t, jobs[t].checks, jobs[t].failures);
  }

  for (inst = 0; inst < N_INST; ++inst) {
    cf_cnf_free(&g_shared_cnf[inst]);
    tc_free(&g_tc[inst]);
  }
  printf("test_cfcert_thread: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
