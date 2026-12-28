/* test_cf_thread.c - Phase 11 threading foundation tests.
 *
 * Covers:
 *  - cf_thread shim basics: spawn/join arg+result propagation, NULL
 *    argument rejection, mutex-protected counter, atomic flag/int64
 *    helpers (sequential semantics + concurrent fetch_add total),
 *    the cancel-flag pattern (worker polls CfAtomicFlag), and the
 *    solver-interrupt pattern (another thread interrupts a running
 *    solve through the atomic interrupted flag, then the owner
 *    clears it and re-solves).
 *  - Concurrent independent solves: T=4 and T=8 threads each solve
 *    distinct CNFs (PHP instances + seeded random 3-SAT) starting
 *    from a common start gate, compared against sequential oracles
 *    computed on the main thread: verdict, exact model (also
 *    validated against the CNF), and all CfStats counters except
 *    the *_ns timing fields must match per instance.
 *  - Sort-context stress (the old g_sort_ctx failure mode): many
 *    iterations of Cadical-reduce sorts (cf_cmp_int_worse), VMTF
 *    bump sorts (cf_cmp_stamp) and GC sorts on solvers whose
 *    clause/activity arrays differ by instance, all released
 *    simultaneously. Under the pre-Phase-11 process-global context
 *    this corrupts comparisons; with thread-local contexts every
 *    iteration must reproduce its sequential oracle exactly.
 *  - Concurrent inprocessing solves (the cf_inprocess sort
 *    contexts: vivify learned/occ/order, subsume size, eliminate
 *    cost), same oracle comparison.
 *  - cf_new/cf_free churn from many threads at once (no allocator
 *    repointing anywhere in this test: the freeze-after-init
 *    contract in cf_solver.h).
 *
 * Workers never print and never touch shared mutable state except
 * through the shim primitives under test; per-job results are
 * aggregated by the main thread after join.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cf_mt64.h"
#include "cf_solver.h"
#include "cf_thread.h"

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

/* ---------------- instances ---------------- */
#define T_MAX_VARS 256
#define T_MAX_CLAUSES 1024
#define T_MAX_CLAUSE_LEN 16
#define T_MAX_MODEL 256
#define T_NINST 11

typedef struct {
  int32_t lits[T_MAX_CLAUSES][T_MAX_CLAUSE_LEN];
  int32_t len[T_MAX_CLAUSES];
  int nclauses;
  int nvars;
  const char* name;
} TInstance;

static TInstance g_insts[T_NINST];
enum {
  I_PHP65 = 0,
  I_PHP76 = 1,
  I_RANDA = 2,
  I_RANDB = 3,
  I_PHP87 = 4,
  I_PHP98 = 5,
  I_PHP109 = 6,
  I_RANDC = 7,
  I_RANDD = 8,
  I_RANDE = 9,
  I_RANDF = 10
};

static void t_add(TInstance* f, const int32_t* lits, int n) {
  int i;
  for (i = 0; i < n; i++) {
    int32_t av = lits[i] < 0 ? -lits[i] : lits[i];
    f->lits[f->nclauses][i] = lits[i];
    if (av > f->nvars) f->nvars = (int)av;
  }
  f->len[f->nclauses] = n;
  f->nclauses++;
}

static void t_build_php(TInstance* f, const char* name, int pigeons, int holes) {
  int p, h, p1, p2;
  memset(f, 0, sizeof(*f));
  f->name = name;
  for (p = 0; p < pigeons; p++) {
    int32_t lits[T_MAX_CLAUSE_LEN];
    for (h = 0; h < holes; h++) lits[h] = p * holes + h + 1;
    t_add(f, lits, holes);
  }
  for (h = 0; h < holes; h++)
    for (p1 = 0; p1 < pigeons; p1++)
      for (p2 = p1 + 1; p2 < pigeons; p2++) {
        int32_t lits[2] = {-(p1 * holes + h + 1), -(p2 * holes + h + 1)};
        t_add(f, lits, 2);
      }
}

static void t_build_random3(TInstance* f, const char* name, int nvars,
                            int nclauses, uint64_t seed) {
  CfMt64 rng;
  int c, j;
  memset(f, 0, sizeof(*f));
  f->name = name;
  f->nvars = nvars;
  cf_mt64_seed(&rng, seed);
  for (c = 0; c < nclauses; c++) {
    int32_t lits[3];
    int vars[3];
    for (j = 0; j < 3; j++) {
      int v, k, dup;
      do {
        v = 1 + (int)(cf_mt64_next(&rng) % (uint64_t)nvars);
        dup = 0;
        for (k = 0; k < j; k++)
          if (vars[k] == v) dup = 1;
      } while (dup);
      vars[j] = v;
      lits[j] = (cf_mt64_next(&rng) & 1u) ? v : -v;
    }
    t_add(f, lits, 3);
  }
}

/* PHP(9,8) with clause order and in-clause literal order reversed:
 * same size as php98 but a different solver trajectory/state, at a
 * fraction of PHP(10,9)'s cost (keeps the TSan runs affordable). */
static void t_build_php_rev(TInstance* f, const char* name, int pigeons,
                            int holes) {
  int i, j;
  t_build_php(f, name, pigeons, holes);
  for (i = 0; i < f->nclauses / 2; i++) {
    int32_t tmp_len = f->len[i];
    int32_t tmp_lits[T_MAX_CLAUSE_LEN];
    memcpy(tmp_lits, f->lits[i], sizeof(tmp_lits));
    f->len[i] = f->len[f->nclauses - 1 - i];
    memcpy(f->lits[i], f->lits[f->nclauses - 1 - i], sizeof(f->lits[i]));
    f->len[f->nclauses - 1 - i] = tmp_len;
    memcpy(f->lits[f->nclauses - 1 - i], tmp_lits, sizeof(tmp_lits));
  }
  for (i = 0; i < f->nclauses; i++)
    for (j = 0; j < f->len[i] / 2; j++) {
      int32_t tmp = f->lits[i][j];
      f->lits[i][j] = f->lits[i][f->len[i] - 1 - j];
      f->lits[i][f->len[i] - 1 - j] = tmp;
    }
}

static void t_build_instances(void) {
  t_build_php(&g_insts[I_PHP65], "php65", 6, 5);
  t_build_php(&g_insts[I_PHP76], "php76", 7, 6);
  t_build_random3(&g_insts[I_RANDA], "randA-n45", 45, 190, 111);
  t_build_random3(&g_insts[I_RANDB], "randB-n50", 50, 210, 222);
  t_build_php(&g_insts[I_PHP87], "php87", 8, 7);
  t_build_php(&g_insts[I_PHP98], "php98", 9, 8);
  t_build_php_rev(&g_insts[I_PHP109], "php98r", 9, 8);
  t_build_random3(&g_insts[I_RANDC], "randC-n40", 40, 175, 333);
  t_build_random3(&g_insts[I_RANDD], "randD-n60", 60, 250, 444);
  t_build_random3(&g_insts[I_RANDE], "randE-n35", 35, 150, 555);
  t_build_random3(&g_insts[I_RANDF], "randF-n55", 55, 230, 666);
}

/* ---------------- solving one instance ---------------- */
enum { VAR_CADICAL_VMTF = 0, VAR_CADICAL = 1, VAR_INPROCESS = 2, VAR_COUNT = 3 };

typedef struct {
  int inst_idx;
  int result;
  CfStats stats;
  int32_t model[T_MAX_MODEL];
  size_t model_len;
  bool ok;
  bool model_valid;
} TResult;

static TResult g_expected[T_NINST][VAR_COUNT];
static bool g_expected_ready[T_NINST][VAR_COUNT];

static CfStatus t_apply_options(CfSolver* s, int variant) {
  CfOptions o = cf_options_library_default();
  if (variant == VAR_CADICAL_VMTF || variant == VAR_CADICAL) {
    /* test_cf_oom run_opts shape: Cadical reduce (the
     * cf_cmp_int_worse sort site), arena-watch-order GC (the
     * cf_cmp_activity_var site), seeded cold restarts. VMTF variant
     * additionally enables the VMTF bump sort (cf_cmp_stamp). */
    o.reduce_policy = CF_RED_CADICAL;
    o.restart_policy = CF_RST_GEOMETRIC;
    o.blocking_literals = 1;
    o.clause_minimization = 1;
    o.clause_shrinking = 0;
    o.binary_strengthening.max_size = 0;
    o.arena_watch_order = 1;
    o.mode_switching = 1;
    o.first_mode_phase_conflicts = 5000;
    o.seed = 42;
    o.cold_restart_interval = 997;
    if (variant == VAR_CADICAL_VMTF) {
      o.vmtf = 1;
      o.mode_focused_vmtf = 1;
    } else {
      o.vmtf = 0;
      o.mode_focused_vmtf = 0;
    }
  } else { /* VAR_INPROCESS: every lane on, tiny interval */
    o.inprocess.probe = 1;
    o.inprocess.vivify = 1;
    o.inprocess.subsume = 1;
    o.inprocess.eliminate = 1;
    o.inprocess.substitute = 1;
    o.inprocess.eliminate_per_round = 0;
    o.inprocess_interval = 5;
    o.inprocess_anytime = 1; /* due rounds without waiting for a restart */
  }
  return cf_configure(s, &o);
}

static bool t_model_satisfies(const TInstance* f, const int32_t* model,
                              size_t model_len) {
  int i, j;
  for (i = 0; i < f->nclauses; i++) {
    bool sat = false;
    for (j = 0; j < f->len[i]; j++) {
      int32_t lit = f->lits[i][j];
      int32_t var = lit < 0 ? -lit : lit;
      int32_t m;
      if (var < 1 || (size_t)var > model_len) return false;
      m = model[var - 1];
      if ((lit > 0 && m > 0) || (lit < 0 && m < 0)) sat = true;
    }
    if (!sat) return false;
  }
  return true;
}

static void t_solve_instance(int inst_idx, int variant, TResult* out) {
  const TInstance* f = &g_insts[inst_idx];
  CfSolver* s;
  int i;
  memset(out, 0, sizeof(*out));
  out->inst_idx = inst_idx;
  out->result = -100;
  s = cf_new();
  if (s == NULL) return;
  if (t_apply_options(s, variant) != CF_OK) {
    cf_free(s);
    return;
  }
  for (i = 0; i < f->nclauses; i++) {
    if (cf_add_clause(s, f->lits[i], (size_t)f->len[i]) != 1) {
      cf_free(s);
      return;
    }
  }
  out->result = cf_solve(s);
  out->stats = s->stats;
  {
    size_t mlen = 0;
    const int32_t* m = cf_model(s, &mlen);
    out->model_len = mlen;
    if (m != NULL && mlen <= T_MAX_MODEL)
      memcpy(out->model, m, mlen * sizeof(int32_t));
    else if (mlen > T_MAX_MODEL)
      out->model_len = T_MAX_MODEL + 1; /* forces a compare failure */
  }
  out->model_valid =
      out->result == CF_RESULT_SAT &&
      t_model_satisfies(f, out->model, out->model_len);
  out->ok = true;
  cf_free(s);
}

/* Timing fields are the only legitimate per-run variance. */
static bool t_stats_equal_except_timing(const CfStats* a, const CfStats* b,
                                        int* bad_field) {
  static const size_t timing_offsets[] = {
      offsetof(CfStats, search_ns), offsetof(CfStats, proof_record_ns),
      offsetof(CfStats, focused_mode_ns), offsetof(CfStats, stable_mode_ns),
      offsetof(CfStats, propagate_ns), offsetof(CfStats, minimize_ns),
      offsetof(CfStats, reduce_database_ns),
      offsetof(CfStats, garbage_collect_ns)};
  const uint64_t* wa = (const uint64_t*)a;
  const uint64_t* wb = (const uint64_t*)b;
  size_t i, t;
  *bad_field = -1;
  for (i = 0; i < CF_STATS_FIELD_COUNT; i++) {
    bool timing = false;
    for (t = 0; t < sizeof(timing_offsets) / sizeof(timing_offsets[0]); t++)
      if (timing_offsets[t] == i * sizeof(uint64_t)) timing = true;
    if (!timing && wa[i] != wb[i]) {
      *bad_field = (int)i;
      return false;
    }
  }
  return true;
}

static bool t_result_matches_expected(const TResult* got, const TResult* want) {
  int bad = -1;
  if (!got->ok || got->inst_idx != want->inst_idx) return false;
  if (got->result != want->result) return false;
  if (got->result == CF_RESULT_SAT && !got->model_valid) return false;
  if (got->model_len != want->model_len) return false;
  if (got->model_len > 0 &&
      memcmp(got->model, want->model, got->model_len * sizeof(int32_t)) != 0)
    return false;
  return t_stats_equal_except_timing(&got->stats, &want->stats, &bad);
}

/* ---------------- concurrent solve runner ---------------- */
typedef struct {
  const int* inst_indices;
  int ninsts;
  int variant;
  int worker_id;
  int iterations;
  CfAtomicI64* ready;
  CfAtomicFlag* go;
  TResult* results; /* iterations slots, owned by this worker */
} TSolveJob;

static void* t_solve_worker(void* arg) {
  TSolveJob* job = (TSolveJob*)arg;
  int it;
  (void)cf_atomic_i64_fetch_add(job->ready, 1);
  while (!cf_atomic_flag_load(job->go)) {
    /* start gate: spin until the main thread releases all workers */
  }
  for (it = 0; it < job->iterations; it++) {
    int idx = (job->worker_id + it) % job->ninsts;
    t_solve_instance(job->inst_indices[idx], job->variant, &job->results[it]);
  }
  return (void*)(intptr_t)(job->worker_id + 777);
}

static void t_run_concurrent(const char* label, const int* inst_indices,
                             int ninsts, int variant, int nthreads,
                             int iterations) {
  TResult* results;
  TSolveJob jobs[8];
  CfThread* threads[8];
  CfAtomicI64 ready;
  CfAtomicFlag go;
  int w, it, failures = 0;
  printf("group %s: T=%d variant=%d iterations=%d instances=%d\n", label,
         nthreads, variant, iterations, ninsts);
  results = (TResult*)calloc((size_t)nthreads * (size_t)iterations,
                             sizeof(TResult));
  CHECK(results != NULL, "%s: results alloc", label);
  if (results == NULL) return;
  cf_atomic_i64_init(&ready, 0);
  cf_atomic_flag_init(&go);
  for (w = 0; w < nthreads; w++) {
    jobs[w].inst_indices = inst_indices;
    jobs[w].ninsts = ninsts;
    jobs[w].variant = variant;
    jobs[w].worker_id = w;
    jobs[w].iterations = iterations;
    jobs[w].ready = &ready;
    jobs[w].go = &go;
    jobs[w].results = &results[(size_t)w * (size_t)iterations];
    threads[w] = NULL;
    CHECK(cf_thread_create(&threads[w], t_solve_worker, &jobs[w]),
          "%s: create worker %d", label, w);
  }
  while (cf_atomic_i64_load(&ready) < nthreads) {
    /* wait for every worker to reach the gate */
  }
  cf_atomic_flag_store(&go, true);
  for (w = 0; w < nthreads; w++) {
    void* res = NULL;
    bool joined = threads[w] != NULL && cf_thread_join(threads[w], &res);
    threads[w] = NULL;
    CHECK(joined, "%s: join worker %d", label, w);
    CHECK(res == (void*)(intptr_t)(w + 777),
          "%s: worker %d result propagation", label, w);
    if (!joined) failures++;
  }
  for (w = 0; w < nthreads; w++)
    for (it = 0; it < iterations; it++) {
      TResult* got = &results[(size_t)w * (size_t)iterations + (size_t)it];
      int inst_idx = inst_indices[(w + it) % ninsts];
      const TResult* want = &g_expected[inst_idx][variant];
      ++g_checks;
      if (!g_expected_ready[inst_idx][variant] ||
          !t_result_matches_expected(got, want)) {
        ++g_fails;
        failures++;
        if (g_fails <= 25)
          printf("  FAIL %s worker=%d iter=%d inst=%s got result=%d ok=%d "
                 "model_valid=%d len=%zu; want result=%d len=%zu\n",
                 label, w, it, g_insts[inst_idx].name, got->result,
                 (int)got->ok, (int)got->model_valid, got->model_len,
                 want->result, want->model_len);
      }
    }
  CHECK(failures == 0, "%s: %d mismatched iterations", label, failures);
  free(results);
}

/* ---------------- shim basics ---------------- */
typedef struct {
  int id;
  int64_t value;
} TBasicArg;

static void* t_basic_worker(void* arg) {
  TBasicArg* a = (TBasicArg*)arg;
  a->value = (int64_t)a->id * 1000 + 7;
  return (void*)(intptr_t)(a->id + 12345);
}

typedef struct {
  CfMutex* mutex;
  int64_t plain;
} TMutexShared;

typedef struct {
  TMutexShared* shared;
  int64_t increments;
} TMutexArg;

static void* t_mutex_worker(void* arg) {
  TMutexArg* a = (TMutexArg*)arg;
  int64_t i;
  for (i = 0; i < a->increments; i++) {
    if (!cf_mutex_lock(a->shared->mutex)) return (void*)(intptr_t)-1;
    a->shared->plain++;
    if (!cf_mutex_unlock(a->shared->mutex)) return (void*)(intptr_t)-1;
  }
  return NULL;
}

typedef struct {
  CfAtomicI64* counter;
  int64_t increments;
} TAtomicArg;

static void* t_atomic_worker(void* arg) {
  TAtomicArg* a = (TAtomicArg*)arg;
  int64_t i;
  for (i = 0; i < a->increments; i++) (void)cf_atomic_i64_fetch_add(a->counter, 1);
  return NULL;
}

typedef struct {
  CfAtomicFlag stop;
  CfAtomicI64 ticks;
} TCancelShared;

static void* t_cancel_worker(void* arg) {
  TCancelShared* s = (TCancelShared*)arg;
  int64_t i;
  for (i = 0; i < 200000000LL; i++) {
    (void)cf_atomic_i64_fetch_add(&s->ticks, 1);
    if (cf_atomic_flag_load(&s->stop)) break;
  }
  return NULL;
}

typedef struct {
  CfAtomicFlag started;
  CfSolver* solver; /* published to main via started (release/acquire) */
  int first;
  int second;
  bool ok;
} TInterruptShared;

static void* t_interrupt_worker(void* arg) {
  TInterruptShared* sh = (TInterruptShared*)arg;
  const TInstance* f = &g_insts[I_PHP98];
  CfSolver* s = cf_new();
  int i;
  sh->ok = false;
  sh->first = -100;
  sh->second = -100;
  if (s == NULL) return NULL;
  if (t_apply_options(s, VAR_CADICAL_VMTF) != CF_OK) {
    cf_free(s);
    return NULL;
  }
  for (i = 0; i < f->nclauses; i++)
    if (cf_add_clause(s, f->lits[i], (size_t)f->len[i]) != 1) {
      cf_free(s);
      return NULL;
    }
  sh->solver = s;
  cf_atomic_flag_store(&sh->started, true);
  sh->first = cf_solve(s);
  cf_clear_interrupt(s);
  sh->second = cf_solve(s);
  sh->ok = true;
  cf_free(s);
  /* sh->solver is never written again after publication: the main
   * thread copies it under the started flag's acquire load, and a
   * later write here would race that read (the relaxed interrupt
   * atomic creates no happens-before edge). */
  return NULL;
}

static void t_test_shim_basics(void) {
  printf("group shim_basics\n");
  /* NULL rejection + sequential atomic semantics. */
  {
    CfThread* t = (CfThread*)(intptr_t)1;
    CfMutex* m = (CfMutex*)(intptr_t)1;
    CfAtomicFlag flag;
    CfAtomicI64 counter;
    CHECK(!cf_thread_create(NULL, t_basic_worker, NULL), "create NULL out");
    CHECK(!cf_thread_create(&t, NULL, NULL) && t == NULL, "create NULL func");
    CHECK(!cf_thread_join(NULL, NULL), "join NULL thread");
    CHECK(!cf_mutex_create(NULL), "mutex create NULL out");
    CHECK(cf_mutex_create(&m) && m != NULL, "mutex create");
    cf_mutex_destroy(m);
    CHECK(!cf_mutex_lock(NULL) && !cf_mutex_unlock(NULL), "mutex NULL ops");
    cf_mutex_destroy(NULL); /* NULL-safe, must not crash */
    cf_atomic_flag_init(&flag);
    CHECK(!cf_atomic_flag_load(&flag), "flag init false");
    CHECK(cf_atomic_flag_exchange(&flag, true) == false, "flag exchange old");
    CHECK(cf_atomic_flag_load(&flag), "flag after exchange");
    CHECK(cf_atomic_flag_exchange(&flag, false) == true, "flag exchange old2");
    cf_atomic_flag_store(&flag, true);
    CHECK(cf_atomic_flag_load(&flag), "flag store/load");
    cf_atomic_i64_init(&counter, -5);
    CHECK(cf_atomic_i64_load(&counter) == -5, "i64 init");
    CHECK(cf_atomic_i64_fetch_add(&counter, 7) == -5, "i64 fetch_add old");
    CHECK(cf_atomic_i64_load(&counter) == 2, "i64 after add");
    CHECK(cf_atomic_i64_exchange(&counter, 100) == 2, "i64 exchange old");
    cf_atomic_i64_store(&counter, -1);
    CHECK(cf_atomic_i64_load(&counter) == -1, "i64 store/load");
  }
  /* Spawn/join arg + result propagation. */
  {
    TBasicArg args[8];
    CfThread* threads[8];
    int i;
    for (i = 0; i < 8; i++) {
      void* res = NULL;
      args[i].id = i;
      args[i].value = 0;
      threads[i] = NULL;
      CHECK(cf_thread_create(&threads[i], t_basic_worker, &args[i]),
            "basic create %d", i);
      /* join immediately in a second loop below keeps every thread */
      (void)res;
    }
    for (i = 0; i < 8; i++) {
      void* res = NULL;
      CHECK(cf_thread_join(threads[i], &res), "basic join %d", i);
      threads[i] = NULL;
      CHECK(res == (void*)(intptr_t)(i + 12345), "basic result %d", i);
      CHECK(args[i].value == (int64_t)i * 1000 + 7, "basic arg write %d", i);
    }
  }
  /* Mutex contention: plain counter touched only under the mutex. */
  {
    TMutexShared shared;
    TMutexArg args[8];
    CfThread* threads[8];
    int i;
    shared.plain = 0;
    shared.mutex = NULL;
    CHECK(cf_mutex_create(&shared.mutex), "mutex counter create");
    for (i = 0; i < 8; i++) {
      args[i].shared = &shared;
      args[i].increments = 20000;
      threads[i] = NULL;
      CHECK(cf_thread_create(&threads[i], t_mutex_worker, &args[i]),
            "mutex worker create %d", i);
    }
    for (i = 0; i < 8; i++) {
      void* res = (void*)(intptr_t)1;
      CHECK(cf_thread_join(threads[i], &res) && res == NULL,
            "mutex worker join %d", i);
      threads[i] = NULL;
    }
    CHECK(shared.plain == 8 * 20000, "mutex counter = %lld want 160000",
          (long long)shared.plain);
    cf_mutex_destroy(shared.mutex);
  }
  /* Concurrent atomic fetch_add total. */
  {
    CfAtomicI64 counter;
    TAtomicArg args[8];
    CfThread* threads[8];
    int i;
    cf_atomic_i64_init(&counter, 0);
    for (i = 0; i < 8; i++) {
      args[i].counter = &counter;
      args[i].increments = 10000;
      threads[i] = NULL;
      CHECK(cf_thread_create(&threads[i], t_atomic_worker, &args[i]),
            "atomic worker create %d", i);
    }
    for (i = 0; i < 8; i++) {
      CHECK(cf_thread_join(threads[i], NULL), "atomic worker join %d", i);
      threads[i] = NULL;
    }
    CHECK(cf_atomic_i64_load(&counter) == 80000, "atomic total = %lld",
          (long long)cf_atomic_i64_load(&counter));
  }
  /* Cancel-flag pattern. */
  {
    TCancelShared shared;
    CfThread* th = NULL;
    cf_atomic_flag_init(&shared.stop);
    cf_atomic_i64_init(&shared.ticks, 0);
    CHECK(cf_thread_create(&th, t_cancel_worker, &shared), "cancel create");
    while (cf_atomic_i64_load(&shared.ticks) <= 1000) {
      /* spin until the worker is demonstrably running */
    }
    cf_atomic_flag_store(&shared.stop, true);
    CHECK(cf_thread_join(th, NULL), "cancel join");
    CHECK(cf_atomic_i64_load(&shared.ticks) > 1000, "cancel ticks = %lld",
          (long long)cf_atomic_i64_load(&shared.ticks));
    CHECK(cf_atomic_flag_load(&shared.stop), "cancel flag set");
  }
  /* Cross-thread solver interrupt (watchdog pattern), then owner
   * clears and re-solves to the same UNSAT verdict. */
  {
    TInterruptShared shared;
    CfThread* th = NULL;
    memset(&shared, 0, sizeof(shared));
    cf_atomic_flag_init(&shared.started);
    CHECK(cf_thread_create(&th, t_interrupt_worker, &shared), "interrupt create");
    while (!cf_atomic_flag_load(&shared.started)) {
      /* spin until the solver pointer is published */
    }
    {
      /* Single synchronized read (see the worker note); the local
       * copy is used from here on. */
      CfSolver* solver = shared.solver;
      CHECK(solver != NULL, "interrupt solver published");
      if (solver != NULL) cf_solver_interrupt(solver);
    }
    CHECK(cf_thread_join(th, NULL), "interrupt join");
    CHECK(shared.ok, "interrupt worker completed both solves");
    CHECK(shared.first == CF_RESULT_UNKNOWN || shared.first == CF_RESULT_UNSAT,
          "interrupt first result=%d (UNKNOWN if interrupt landed, UNSAT if late)",
          shared.first);
    CHECK(shared.second == CF_RESULT_UNSAT, "interrupt re-solve result=%d",
          shared.second);
  }
}

/* ---------------- cf_new/cf_free churn ---------------- */
typedef struct {
  int id;
  int failures;
  uint64_t sink;
} TChurnJob;

static void* t_churn_worker(void* arg) {
  TChurnJob* job = (TChurnJob*)arg;
  static const int32_t f_sat[2][2] = {{1, 2}, {-1, 2}};
  static const int32_t f_unsat[2][1] = {{1}, {-1}};
  static const int32_t f_chain[3][2] = {{1, 0}, {-1, 2}, {-2, 3}};
  static const int lens_sat[2] = {2, 2};
  static const int lens_unsat[2] = {1, 1};
  static const int lens_chain[3] = {1, 2, 2};
  static const int expected[3] = {CF_RESULT_SAT, CF_RESULT_UNSAT, CF_RESULT_SAT};
  int it;
  for (it = 0; it < 200; it++) {
    int which = (job->id + it) % 3;
    CfSolver* s = cf_new();
    CfOptions o = cf_options_library_default();
    int r, i;
    if (s == NULL) {
      job->failures++;
      continue;
    }
    job->sink += cf_now_ns() & 1u;
    if (cf_configure(s, &o) != CF_OK) job->failures++;
    /* add_clause returns 1 accepted, 0 rejected-inconsistent (the
     * UNSAT pair's second unit), <0 invalid/OOM. */
    if (which == 0) {
      for (i = 0; i < 2; i++)
        if (cf_add_clause(s, f_sat[i], (size_t)lens_sat[i]) < 0) job->failures++;
    } else if (which == 1) {
      for (i = 0; i < 2; i++)
        if (cf_add_clause(s, f_unsat[i], (size_t)lens_unsat[i]) < 0) job->failures++;
    } else {
      for (i = 0; i < 3; i++)
        if (cf_add_clause(s, f_chain[i], (size_t)lens_chain[i]) < 0) job->failures++;
    }
    r = cf_solve(s);
    if (r != expected[which]) job->failures++;
    cf_free(s);
  }
  return NULL;
}

static void t_test_churn(void) {
  TChurnJob jobs[8];
  CfThread* threads[8];
  int i;
  printf("group churn_new_free: T=8 x 200\n");
  for (i = 0; i < 8; i++) {
    jobs[i].id = i;
    jobs[i].failures = 0;
    jobs[i].sink = 0;
    threads[i] = NULL;
    CHECK(cf_thread_create(&threads[i], t_churn_worker, &jobs[i]),
          "churn create %d", i);
  }
  for (i = 0; i < 8; i++) {
    CHECK(cf_thread_join(threads[i], NULL), "churn join %d", i);
    threads[i] = NULL;
    CHECK(jobs[i].failures == 0, "churn worker %d failures=%d", i,
          jobs[i].failures);
  }
}

/* ---------------- main ---------------- */
int main(void) {
  int i;
  static const int php_insts[4] = {I_PHP65, I_PHP76, I_PHP87, I_PHP98};
  static const int inproc_insts[4] = {I_PHP65, I_PHP76, I_PHP87, I_RANDB};

  t_build_instances();

  /* Sequential oracles on the main thread (also the cf_new
   * pre-initialization point for the lazy caches). */
  printf("oracle: sequential reference solves\n");
  for (i = 0; i < T_NINST; i++) {
    t_solve_instance(i, VAR_CADICAL_VMTF, &g_expected[i][VAR_CADICAL_VMTF]);
    g_expected_ready[i][VAR_CADICAL_VMTF] = g_expected[i][VAR_CADICAL_VMTF].ok;
    CHECK(g_expected[i][VAR_CADICAL_VMTF].ok, "oracle %s cadical_vmtf:",
          g_insts[i].name);
    CHECK(g_expected[i][VAR_CADICAL_VMTF].result == CF_RESULT_SAT ||
              g_expected[i][VAR_CADICAL_VMTF].result == CF_RESULT_UNSAT,
          "oracle %s verdict %d", g_insts[i].name,
          g_expected[i][VAR_CADICAL_VMTF].result);
    if (g_expected[i][VAR_CADICAL_VMTF].result == CF_RESULT_SAT)
      CHECK(g_expected[i][VAR_CADICAL_VMTF].model_valid,
            "oracle %s model valid", g_insts[i].name);
  }
  for (i = 0; i < 4; i++) {
    int idx = php_insts[i];
    t_solve_instance(idx, VAR_CADICAL, &g_expected[idx][VAR_CADICAL]);
    g_expected_ready[idx][VAR_CADICAL] = g_expected[idx][VAR_CADICAL].ok;
    CHECK(g_expected[idx][VAR_CADICAL].ok, "oracle %s cadical: ", g_insts[idx].name);
    CHECK(g_expected[idx][VAR_CADICAL].result == CF_RESULT_UNSAT,
          "oracle %s cadical UNSAT", g_insts[idx].name);
  }
  for (i = 0; i < 4; i++) {
    int idx = inproc_insts[i];
    t_solve_instance(idx, VAR_INPROCESS, &g_expected[idx][VAR_INPROCESS]);
    g_expected_ready[idx][VAR_INPROCESS] =
        g_expected[idx][VAR_INPROCESS].ok;
    CHECK(g_expected[idx][VAR_INPROCESS].ok, "oracle %s inprocess: ",
          g_insts[idx].name);
    CHECK(g_expected[idx][VAR_INPROCESS].stats.inprocess_rounds >= 2,
          "oracle %s inprocess rounds=%llu want >=2 (preprocess + search)",
          g_insts[idx].name,
          (unsigned long long)g_expected[idx][VAR_INPROCESS].stats.inprocess_rounds);
  }
  /* Sort-site firing evidence on the sequential oracles: Cadical
   * deletions imply the cf_cmp_int_worse reduce sort ran. */
  CHECK(g_expected[I_PHP87][VAR_CADICAL].stats.deleted > 0,
        "php87 cadical deleted=%llu (reduce sort fired)",
        (unsigned long long)g_expected[I_PHP87][VAR_CADICAL].stats.deleted);
  CHECK(g_expected[I_PHP98][VAR_CADICAL].stats.deleted > 0,
        "php98 cadical deleted=%llu (reduce sort fired)",
        (unsigned long long)g_expected[I_PHP98][VAR_CADICAL].stats.deleted);
  CHECK(g_expected[I_PHP98][VAR_CADICAL_VMTF].stats.conflicts > 0,
        "php98 vmtf conflicts=%llu",
        (unsigned long long)g_expected[I_PHP98][VAR_CADICAL_VMTF].stats.conflicts);
  for (i = 0; i < T_NINST; i++) {
    const TResult* e = &g_expected[i][VAR_CADICAL_VMTF];
    printf("  oracle %-10s result=%d conflicts=%llu deleted=%llu gc=%llu "
           "learned=%llu\n",
           g_insts[i].name, e->result,
           (unsigned long long)e->stats.conflicts,
           (unsigned long long)e->stats.deleted,
           (unsigned long long)e->stats.garbage_collections,
           (unsigned long long)e->stats.learned);
  }
  t_test_shim_basics();

  {
    static const int idx_all[T_NINST] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    t_run_concurrent("concurrent_T4", idx_all, T_NINST, VAR_CADICAL_VMTF, 4, 4);
    t_run_concurrent("concurrent_T8", idx_all, T_NINST, VAR_CADICAL_VMTF, 8, 2);
  }
  /* Sort-context stress: different clause/activity arrays per
   * worker, released together, many iterations. */
  t_run_concurrent("sort_stress_vmtf", php_insts, 4, VAR_CADICAL_VMTF, 4, 16);
  t_run_concurrent("sort_stress_cadical_gc", php_insts, 4, VAR_CADICAL, 4, 6);
  /* Inprocessing sort contexts under concurrency. */
  t_run_concurrent("inprocess_T4", inproc_insts, 4, VAR_INPROCESS, 4, 4);

  t_test_churn();

  printf("test_cf_thread: %d checks, %d failures\n", g_checks, g_fails);
  return g_fails == 0 ? 0 : 1;
}
