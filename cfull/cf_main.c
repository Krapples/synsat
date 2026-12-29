/* cf_main.c - plain-branch CLI subset of cdcl/main.cpp (plan 4.4).
 * Accepted flags are implemented; deferred flags exit 2 with
 * "unsupported in cfull prototype: <flag>". Exit codes 10/20/0/2. */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L /* fileno/isatty/access declarations under -std=c17 */
#endif
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include <errno.h> /* ERANGE for std::stod-parity parse errors (11b) */
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#if !defined(_WIN32)
#include <stdatomic.h> /* MSVC cl defines __STDC_NO_ATOMICS__: _WIN32 uses Interlocked* below */
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>

#if defined(_WIN32)
#include <Windows.h>
#include <process.h>
#else
#include <pthread.h>
#include <time.h> /* nanosleep/struct timespec */
#endif

#include "cf_solver.h"
#include "cf_dimacs.h"
#include "cf_sha256.h"
#include "cf_decompress.h"
#include "cf_registry.h"
#include "cf_binary_factor.h"
#include "cf_feature_transform.h"
#include "cf_lp_guide.h"
#include "cf_xor_gauss.h"
#include "cf_external.h"
#include "cf_kissat_wrapper.h"
#include "cf_symmetry.h"
#include "cf_tempfile.h"
#include "cf_large_id.h"
#include "cf_exploratory.h"
#include "cf_check_proof.h" /* Phase 12 --check-proof dispatch (cf_cnf.h too) */
#include "cf_competitive.h" /* Phase 11 competitive portfolio */
#include "cf_cube_search.h" /* Phase 11b cube-and-conquer */
#include "cf_cube.h"        /* cf_cube_write_binary (cfcert) */
#include "cf_farkas.h"      /* Phase 11B farkas-lane cert recheck (cfcert) */
#include "cf_lrup_log.h"    /* Phase 11B GF(2) retain emission */
/* DRUP checker for retained kissat-proof rechecks: the exe target
 * renames cf_check_drup to the cfull_lib cf_compdrup_* copy (see
 * cfull/CMakeLists.txt); CfDrupStep collides with cf_solver.h's type. */
#define CfDrupStep CfDrupStepView
#include "cf_drup.h"
#undef CfDrupStep
#include "cf_lrup.h" /* cf_check_lrup{,_binary} (renamed cf_xgchk_* in exe) */

/* Injected by CMake for --version (the synsat target only, mirroring
 * cdcl/main.cpp); fallbacks keep cf_main.c buildable standalone. */
#ifndef SYNSAT_PROJECT_VERSION
#define SYNSAT_PROJECT_VERSION "unknown"
#endif
#ifndef SYNSAT_GIT_HASH
#define SYNSAT_GIT_HASH "unknown"
#endif
#ifndef SYNSAT_BUILD_TYPE
#define SYNSAT_BUILD_TYPE "unknown"
#endif

#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

enum { CF_KHEADER_RESERVE_CAP = 1 << 20, CF_KMAX_DENSE_VAR = 1 << 24 };

/* ---- helpers ---- */
static bool cf_parse_u64(const char* text, uint64_t* out) {
  /* Baseline parity (verified on cint-narrow2 FDBEBF01): the C++ CLI
   * rejects BOTH '-' and '+' forms ("--conflicts -1" and "--conflicts
   * +5" both exit 2). Digits only, no sign, no overflow. */
  if (text == NULL || *text == '\0') return false;
  const char* p = text;
  if (*p == '-' || *p == '+') return false;
  uint64_t value = 0;
  for (; *p; p++) {
    if (*p < '0' || *p > '9') return false;
    uint64_t digit = (uint64_t)(*p - '0');
    if (value > (UINT64_MAX - digit) / 10) return false;
    value = value * 10 + digit;
  }
  *out = value;
  return true;
}

/* returns 0 ok, 2 on error (message printed) */
static int cf_need_value(int argc, char** argv, int* io_i, const char* flag, uint64_t* out) {
  (void)argc;
  const char* text = argv[++*io_i];
  if (!cf_parse_u64(text, out)) {
    fprintf(stderr, "synsat: %s requires a nonnegative decimal integer\n", flag);
    return 2;
  }
  return 0;
}

typedef struct {
  CfSolver* solver;
  CfFormulaIdBuilder builder;
  uint64_t enc_clauses, enc_lits, enc_len1, enc_len2, enc_len3, enc_len4_7, enc_len8plus, enc_maxlen;
  /* LP-guide clause retention (plain sequential branch only):
   * non-NULL iff SYNSAT_LP_GUIDE=1; lp_oom distinguishes a
   * retention allocation failure from a DIMACS parse failure. */
  CfCnfFormula* lp_cnf;
  bool lp_oom;
  /* Opt-in large-ID admission probe: the header/literal over-cap
   * check aborts cf_read_dimacs BEFORE any dense internal allocation. */
  const char* large_id_engine;
  bool admission_over_cap;
  int32_t declared;
} CfParseCtx;

static bool cf_on_header(void* ctx, int32_t declared) {
  CfParseCtx* p = (CfParseCtx*)ctx;
  p->declared = declared;
  if (p->large_id_engine != NULL && declared > CF_KMAX_DENSE_VAR) {
    p->admission_over_cap = true;
    return false; /* abort before cf_ensure_variable / dense state */
  }
  if (declared > CF_KMAX_DENSE_VAR) {
    static int noted = 0;
    if (!noted) {
      noted = 1;
      fprintf(stderr,
              "c dense-cap: declared variables %" PRId32
              " exceeds the dense-variable cap %d (1<<24); dense storage/model "
              "emission capped at %d, verdict/exit semantics unchanged\n",
              declared, CF_KMAX_DENSE_VAR, CF_KMAX_DENSE_VAR);
    }
  }
  cf_formula_id_reset(&p->builder, declared);
  int32_t reserve = declared < CF_KHEADER_RESERVE_CAP ? declared : CF_KHEADER_RESERVE_CAP;
  if (reserve > 0) {
    if (cf_ensure_variable(p->solver, reserve, true) != CF_OK) return false;
  }
  return true;
}

static bool cf_on_clause(void* ctx, const int32_t* clause, size_t n) {
  CfParseCtx* p = (CfParseCtx*)ctx;
  if (p->large_id_engine != NULL) {
    size_t k;
    for (k = 0; k < n; k++) {
      int32_t lit = clause[k];
      if (lit > CF_KMAX_DENSE_VAR || lit < -CF_KMAX_DENSE_VAR) {
        p->admission_over_cap = true;
        return false; /* abort before cf_add_clause / cf_ensure_variable_bool */
      }
    }
  }
  cf_formula_id_add_clause(&p->builder, clause, n);
  p->enc_clauses++;
  p->enc_lits += n;
  if (n == 1) p->enc_len1++;
  else if (n == 2) p->enc_len2++;
  else if (n == 3) p->enc_len3++;
  else if (n >= 4 && n <= 7) p->enc_len4_7++;
  else if (n >= 8) p->enc_len8plus++;
  if (n > p->enc_maxlen) p->enc_maxlen = n;
  if (p->lp_cnf != NULL && !cf_cnf_formula_push(p->lp_cnf, clause, n)) {
    p->lp_oom = true;
    return false;
  }
  int r = cf_add_clause(p->solver, clause, n);
  if (r == -1 || r == -2) return false;
  if (p->solver->terminal_error) return false;
  return true;
}

/* watchdog thread: atomic stop flag. MSVC cl has no C11 atomics
 * (__STDC_NO_ATOMICS__), so _WIN32 uses Interlocked* on a LONG
 * (lock-free, acquire-equivalent load via compare-exchange with 0);
 * POSIX uses C17 atomic_bool. Same observable semantics. */
typedef struct {
  CfSolver* solver;
  unsigned long long sleep_ms;
#if defined(_WIN32)
  LONG stop;
#else
  atomic_bool stop;
#endif
} CfWatchdog;
#if defined(_WIN32)
static unsigned __stdcall cf_watchdog_main(void* arg) {
  CfWatchdog* w = (CfWatchdog*)arg;
  unsigned long long waited = 0;
  while (waited < w->sleep_ms && InterlockedCompareExchange(&w->stop, 0, 0) == 0) {
    unsigned long long chunk = w->sleep_ms - waited > 10 ? 10 : w->sleep_ms - waited;
    Sleep((DWORD)chunk);
    waited += chunk;
  }
  if (InterlockedCompareExchange(&w->stop, 0, 0) == 0) cf_solver_interrupt(w->solver);
  return 0;
}
#else
static void* cf_watchdog_main(void* arg) {
  CfWatchdog* w = (CfWatchdog*)arg;
  /* Deadline-based (not waited+=chunk): cumulative chunk accounting
   * drifts when nanosleep returns early/late; cf_now_ns() >= deadline
   * is the actual elapsed-time check. 10 ms slices keep stop polling
   * responsive; EINTR resumes with the remaining slice. */
  uint64_t deadline_ns = cf_now_ns() + w->sleep_ms * 1000000ULL;
  while (cf_now_ns() < deadline_ns && !atomic_load_explicit(&w->stop, memory_order_acquire)) {
    uint64_t remaining_ns = deadline_ns - cf_now_ns();
    uint64_t slice_ns = remaining_ns > 10000000ULL ? 10000000ULL : remaining_ns;
    struct timespec req;
    struct timespec rem;
    bool sleep_failed = false;
    req.tv_sec = (time_t)(slice_ns / 1000000000ULL);
    req.tv_nsec = (long)(slice_ns % 1000000000ULL);
    while (nanosleep(&req, &rem) != 0) {
      if (errno != EINTR) { sleep_failed = true; break; }
      req = rem;
      if (atomic_load_explicit(&w->stop, memory_order_acquire)) break;
    }
    if (sleep_failed) break; /* cannot sleep: interrupt now, never busy-spin to deadline */
  }
  if (!atomic_load_explicit(&w->stop, memory_order_acquire)) cf_solver_interrupt(w->solver);
  return NULL;
}
#endif

/* One-shot bounded timer over CfWatchdog (binary-factor model-repair
 * bound, mirroring main.cpp's repair thread): arm starts the shared
 * watchdog body against a solver for sleep_ms; stop signals and
 * joins, and is a no-op when not armed (idempotent). */
typedef struct {
  CfWatchdog wd;
#if defined(_WIN32)
  HANDLE thread;
#else
  pthread_t thread;
  bool started;
#endif
} CfBoundedTimer;

static unsigned long long cf_seconds_to_ms_saturating(double seconds) {
  double ms = seconds * 1000.0;
  if (!(ms < (double)INT_MAX)) return (unsigned long long)INT_MAX;
  if (ms < 1.0) return 1;
  return (unsigned long long)ms;
}

static bool cf_bounded_timer_arm(CfBoundedTimer* t, CfSolver* solver,
                                 unsigned long long sleep_ms) {
  memset(t, 0, sizeof(*t));
  t->wd.solver = solver;
  t->wd.sleep_ms = sleep_ms;
#if defined(_WIN32)
  t->wd.stop = 0; /* initialized before thread creation */
  {
    uintptr_t thread_id = _beginthreadex(NULL, 0, cf_watchdog_main, &t->wd, 0, NULL);
    if (thread_id == 0) return false;
    t->thread = (HANDLE)thread_id;
  }
#else
  atomic_init(&t->wd.stop, false);
  if (pthread_create(&t->thread, NULL, cf_watchdog_main, &t->wd) != 0) return false;
  t->started = true;
#endif
  return true;
}

static void cf_bounded_timer_stop(CfBoundedTimer* t) {
#if defined(_WIN32)
  if (t->thread != NULL) {
    InterlockedExchange(&t->wd.stop, 1);
    WaitForSingleObject(t->thread, INFINITE);
    CloseHandle(t->thread);
    t->thread = NULL;
  }
#else
  if (t->started) {
    atomic_store_explicit(&t->wd.stop, true, memory_order_release);
    (void)pthread_join(t->thread, NULL);
    t->started = false;
  }
#endif
}

/* Tracked temp files for the external modes (sequential symmetry
 * output, kissat-wrapper stdin temp CNF): removed at process exit
 * through atexit, mirroring upstream's TemporaryFile destructors on
 * every return path without threading cleanup through each exit. */
static char g_cf_symmetry_temp_path[8192];
static char g_cf_kwrap_temp_path[8192];
static char g_cf_largeid_input_temp_path[8192];
static char g_cf_largeid_stdout_temp_path[8192];
static char g_cf_exploratory_input_temp_path[8192];
static char g_cf_exploratory_rewrite_temp_path[8192];
static char g_cf_exploratory_stdout_temp_path[8192];
static int g_cf_temp_cleanup_registered = 0;

static void cf_remove_tracked_temps_at_exit(void) {
  cf_remove_file_quietly(g_cf_symmetry_temp_path);
  cf_remove_file_quietly(g_cf_kwrap_temp_path);
  cf_remove_file_quietly(g_cf_largeid_input_temp_path);
  cf_remove_file_quietly(g_cf_largeid_stdout_temp_path);
  cf_remove_file_quietly(g_cf_exploratory_input_temp_path);
  cf_remove_file_quietly(g_cf_exploratory_rewrite_temp_path);
  cf_remove_file_quietly(g_cf_exploratory_stdout_temp_path);
}

static void cf_register_temp_cleanup(void) {
  if (!g_cf_temp_cleanup_registered) {
    atexit(cf_remove_tracked_temps_at_exit);
    g_cf_temp_cleanup_registered = 1;
  }
}

/* Saturating seconds -> ns conversion for slice deadlines
 * (main.cpp kwrap_deadline_for / symmetry repair bounds): <= 0 or
 * NaN reads 0 (already expired); huge budgets saturate at UINT64_MAX
 * (the cf_now_ns() "no deadline" sentinel used by the detectors). */
static uint64_t cf_seconds_to_ns_saturating(double seconds) {
  double ns = seconds * 1000000000.0;
  if (!(ns > 0.0)) return 0;
  if (ns >= 9.0e18) return UINT64_MAX;
  return (uint64_t)ns;
}

static uint64_t cf_deadline_after_ns(uint64_t start_ns, double budget_seconds) {
  uint64_t budget_ns = cf_seconds_to_ns_saturating(budget_seconds);
  if (budget_ns == UINT64_MAX || budget_ns > UINT64_MAX - start_ns) return UINT64_MAX;
  return start_ns + budget_ns;
}

/* Bounded solve before a deadline (main.cpp solve_bounded_before,
 * used by kissat-wrapper slice C): an already-expired deadline
 * reads UNKNOWN without solving; otherwise a CfBoundedTimer thread
 * interrupts the throwaway solver at the deadline, exactly like the
 * repair-solve timers above. Returns the cf_solve result. */
static int cf_solve_bounded_before(CfSolver* solver, uint64_t deadline_ns) {
  uint64_t now_ns = cf_now_ns();
  CfBoundedTimer timer;
  unsigned long long sleep_ms;
  int result;
  if (now_ns >= deadline_ns) return CF_RESULT_UNKNOWN;
  sleep_ms = (unsigned long long)((deadline_ns - now_ns + 999999ULL) / 1000000ULL);
  if (sleep_ms == 0) sleep_ms = 1;
  if (!cf_bounded_timer_arm(&timer, solver, sleep_ms)) {
    /* Timer thread unavailable: interrupt now rather than run
     * unbounded past the slice deadline. */
    cf_solver_interrupt(solver);
    return cf_solve(solver);
  }
  result = cf_solve(solver);
  cf_bounded_timer_stop(&timer);
  return result;
}

/* ---- environment / helper-path helpers (print-config parity) ---- */
static char* cf_env_dup(const char* name) {
#if defined(_WIN32)
  char* value = NULL;
  size_t size = 0;
  if (_dupenv_s(&value, &size, name) != 0 || value == NULL) return NULL;
  (void)size;
  return value;
#else
  const char* value = getenv(name);
  char* copy;
  size_t len;
  if (value == NULL) return NULL;
  len = strlen(value) + 1;
  copy = (char*)malloc(len);
  if (copy != NULL) memcpy(copy, value, len);
  return copy;
#endif
}
static bool cf_env_equals(const char* name, const char* expected) {
  char* value = cf_env_dup(name);
  bool eq = value != NULL && strcmp(value, expected) == 0;
  free(value);
  return eq;
}

/* Existence probe for the upstream bogus-helper-path diagnostics
 * (main.cpp:2926-2932, 2994-3001): fopen-for-read; directories open on
 * POSIX but fail reads -- treat a successful fopen as existence here,
 * matching std::filesystem::exists for regular paths. */
static bool cf_path_exists(const char* path) {
  FILE* f = NULL;
#if defined(_WIN32)
  if (fopen_s(&f, path, "rb") != 0) return false;
#else
  f = fopen(path, "rb");
  if (f == NULL) return false;
#endif
  fclose(f);
  return true;
}

/* Plain-DIMACS passthrough eligibility (main.cpp:538-565): no '%'
 * byte anywhere, no gzip/xz magic, non-empty readable file. */
static bool cf_is_plain_dimacs_passthrough(const char* path) {
  FILE* f = NULL;
  unsigned char magic[6] = {0};
  size_t magic_count = 0;
  bool ok = true;
#if defined(_WIN32)
  if (fopen_s(&f, path, "rb") != 0) return false;
#else
  f = fopen(path, "rb");
  if (f == NULL) return false;
#endif
  for (;;) {
    unsigned char buf[65536];
    size_t got = fread(buf, 1, sizeof(buf), f);
    if (got == 0) break;
    if (memchr(buf, '%', got) != NULL) {
      ok = false;
      break;
    }
    if (magic_count < sizeof(magic)) {
      size_t take = sizeof(magic) - magic_count;
      if (take > got) take = got;
      memcpy(magic + magic_count, buf, take);
      magic_count += take;
    }
  }
  if (ferror(f)) ok = false;
  fclose(f);
  if (!ok || magic_count == 0) return false;
  if (magic_count == 6 && memcmp(magic, "\xfd\x37\x7a\x58\x5a\x00", 6) == 0)
    return false;
  if (magic_count >= 2 && magic[0] == 0x1f && magic[1] == 0x8b) return false;
  return true;
}
static bool cf_stderr_is_terminal(void) {
#if defined(_WIN32)
  return _isatty(_fileno(stderr)) != 0;
#else
  return isatty(fileno(stderr)) != 0;
#endif
}
/* Progress enable/source (main.cpp:2123-2140): TTY default, CLI override,
 * then SYNSAT_PROGRESS force/off/auto; unrecognized values fall back. */
static void cf_progress_state(int progress_override, bool* enabled, const char** source) {
  const bool terminal = cf_stderr_is_terminal() && !cf_env_equals("TERM", "dumb");
  bool en = terminal;
  const char* src = "tty";
  if (progress_override >= 0) {
    en = progress_override != 0;
    src = "cli";
  } else if (cf_env_equals("SYNSAT_PROGRESS", "force")) {
    en = true;
    src = "env";
  } else if (cf_env_equals("SYNSAT_PROGRESS", "off")) {
    en = false;
    src = "env";
  } else if (cf_env_equals("SYNSAT_PROGRESS", "auto")) {
    en = terminal;
    src = "env";
  }
  *enabled = en;
  *source = src;
}

/* Progress emission: mirrors main.cpp's ProgressReporter (690-740).
 * The solver invokes cf_progress_observer on the SOLVER thread every
 * 4096 conflicts (cf_set_progress_observer) with a by-value snapshot;
 * this formatter throttles to the first line at >=1.0s elapsed, then
 * at most one line per 5s, and formats the identical line to stderr.
 * No thread ever reads live CfStats: elapsed/since-last are derived
 * from the snapshot tick (cf_now_ns() read by the solver at firing
 * time) against this struct's started_ns/last_publish_ns, both on the
 * same monotonic clock the Phase 2b poller used, preserving its
 * timing origin (search start). The C++ deadline-extension note is
 * repair-solver-only and never fires on the plain path, so it is not
 * emitted here. The --time-limit watchdog thread is separate and
 * untouched: it shares no plain state with this formatter (it touches
 * only the solver's atomic interrupted flag). */
typedef struct {
  uint64_t started_ns;
  uint64_t last_publish_ns;
  int published;
  double time_limit; /* seconds; 0 = no budget bar */
  int no_color;      /* NO_COLOR set: omit the budget_bar brackets */
} CfProgress;

/* Solver-thread observer: throttle (main.cpp ProgressReporter::
 * publish: first line >=1.0s, then >=5s gaps), then format and write
 * one progress line (field order and %.1f formatting identical), or
 * the elapsed-only form when no time limit is set. Runs only on the
 * solver thread, only every 4096 conflicts, only when progress is
 * enabled; the snapshot is by value, so nothing here touches live
 * solver state. */
static void cf_progress_observer(void* ctx, CfProgressSnapshot snapshot) {
  CfProgress* p = (CfProgress*)ctx;
  /* snapshot.now_ns is monotonic and >= started_ns by construction
   * (read by the solver after started_ns was taken); the guard only
   * keeps a hypothetical earlier tick from wrapping the doubles. */
  double elapsed_s = snapshot.now_ns >= p->started_ns
                         ? (double)(snapshot.now_ns - p->started_ns) / 1e9
                         : 0.0;
  double since_last_s;
  uint64_t conflicts = snapshot.conflicts;
  uint64_t decisions = snapshot.decisions;
  uint64_t restarts = snapshot.restarts;
  uint64_t learned = snapshot.learned;
  if ((!p->published && elapsed_s < 1.0) ||
      (p->published && snapshot.now_ns - p->last_publish_ns < 5000000000ULL))
    return;
  since_last_s = (double)(snapshot.now_ns - p->last_publish_ns) / 1e9;
  if (p->time_limit > 0) {
    double consumed = elapsed_s / p->time_limit;
    int percent;
    int filled;
    int i;
    if (consumed < 0.0) consumed = 0.0;
    if (consumed > 1.0) consumed = 1.0;
    percent = (int)(consumed * 100.0);
    filled = percent * 20 / 100;
    fprintf(stderr, "c progress budget_consumed=%d%% budget_bar=", percent);
    if (!p->no_color) fputc('[', stderr);
    for (i = 0; i < 20; i++) fputc(i < filled ? '#' : '-', stderr);
    if (!p->no_color) fputc(']', stderr);
    fprintf(stderr,
            " elapsed=%.1fs limit=%.1fs conflicts=%" PRIu64 " decisions=%" PRIu64
            " restarts=%" PRIu64 " learnt=%" PRIu64 " since_last_publish=%.1fs\n",
            elapsed_s, p->time_limit, conflicts, decisions, restarts, learned,
            since_last_s);
  } else {
    fprintf(stderr,
            "c progress elapsed=%.1fs conflicts=%" PRIu64 " decisions=%" PRIu64
            " restarts=%" PRIu64 " learnt=%" PRIu64 " since_last_publish=%.1fs\n",
            elapsed_s, conflicts, decisions, restarts, learned, since_last_s);
  }
  fflush(stderr);
  p->last_publish_ns = snapshot.now_ns;
  p->published = 1;
}

/* Feed a materialized formula into the solver (binary-factor
 * sequential branch): reserve clamped variables, then add clauses
 * in order. False on allocation failure / invalid literal (the
 * transformed literals are valid by construction, so only OOM is
 * reachable there). Mirrors main.cpp's reserve()+add_clause loop;
 * a 0 return (rejected-inconsistent, e.g. an empty clause) is the
 * solver recording inconsistency, not a feed failure. */
static bool cf_feed_cnf_formula(CfSolver* solver, const CfCnfFormula* f,
                                int32_t reserve_vars) {
  size_t i;
  if (reserve_vars > 0 &&
      cf_ensure_variable(solver, reserve_vars, true) != CF_OK)
    return false;
  for (i = 0; i < f->len; i++) {
    int r = cf_add_clause(solver, f->clauses[i].data, f->clauses[i].len);
    if (r == -1 || r == -2 || solver->terminal_error) return false;
  }
  return true;
}

static void cf_transform_state_free(CfCnfFormula* original,
                                    CfBinaryFactorResult* binary_result,
                                    CfIntVec* assignment,
                                    CfFeatureTransformResult* feature_result,
                                    CfXorGaussResult* xor_result,
                                    CfXorGaussPrimProofResult* xor_prim_result,
                                    CfXorGaussSuperProofResult* xor_super_result,
                                    CfGf2TierCResult* xor_tierc_result) {
  cf_cnf_formula_free(original);
  cf_binary_factor_result_free(binary_result);
  CfIntVec_free(assignment);
  cf_feature_transform_result_free(feature_result);
  cf_xor_gauss_result_free(xor_result);
  cf_xor_gauss_prim_proof_result_free(xor_prim_result);
  cf_xor_gauss_super_proof_result_free(xor_super_result);
  cf_gf2_tierc_result_free(xor_tierc_result);
}

/* Sequential-transform model repair (main.cpp binary-factor block
 * :4793-4856 / feature-transform block :4683-4745, identical except
 * the stderr label): solve the original formula under the projected
 * literals as units (only for variables present in the original
 * clauses), with a default-configured library solver and the repair
 * timer bound max(10s, remaining --time-limit) when a limit is set.
 * Prints the "c <label> model repair ..." line to stderr on a
 * completed repair solve. On SAT, *assignment_out receives the
 * re-projected indexed assignment and *satisfied_out its clause check.
 * Returns 0 ok, 1 allocation failure, 2 timer-start failure. */
static int cf_transform_repair_solve(const char* repair_label,
                                     const CfCnfFormula* original,
                                     const CfCnfFormula* present_formula,
                                  int32_t declared, int32_t orig_limit,
                                  const CfIntVec* assignment,
                                  CfProgress* progress, double time_limit,
                                  uint64_t started_ns, int* result_out,
                                  CfIntVec* assignment_out,
                                  bool* satisfied_out,
                                  bool synthesis_branching) {
  int rc = 0;
  CfSolver* repair = NULL;
  unsigned char* present = NULL;
  CfBoundedTimer timer;
  bool timer_started = false;
  bool progress_registered = false;
  int repaired = CF_RESULT_UNKNOWN;
  int64_t var;
  size_t i;

  memset(&timer, 0, sizeof(timer));
  *result_out = CF_RESULT_UNKNOWN;
  *satisfied_out = false;
  if (orig_limit < 0) orig_limit = 0;
  present = (unsigned char*)calloc((size_t)orig_limit + 1, sizeof(unsigned char));
  if (present == NULL) return 1;
  /* present_formula (symmetry only): the variables still present in
   * the satsuma-rewritten formula gate which projected literals
   * become repair units (main.cpp:4567-4585); NULL keeps the
   * binary/feature rule (variables present in the original). */
  {
    const CfCnfFormula* present_src =
        present_formula != NULL ? present_formula : original;
    for (i = 0; i < present_src->len; i++) {
      size_t j;
      for (j = 0; j < present_src->clauses[i].len; j++) {
        int32_t lit = present_src->clauses[i].data[j];
        int32_t v = lit == INT32_MIN ? INT32_MAX : (lit < 0 ? -lit : lit);
        if (v >= 1 && v <= orig_limit) present[v] = 1;
      }
    }
  }
  repair = cf_new();
  if (repair == NULL) {
    rc = 1;
    goto done;
  }
  {
    CfOptions repair_options = cf_options_library_default();
    repair_options.synthesis_branching = synthesis_branching ? 1 : 0;
    if (cf_configure(repair, &repair_options) != CF_OK ||
        repair->terminal_error) {
      rc = 1;
      goto done;
    }
  }
  if (progress != NULL) {
    cf_set_progress_observer(repair, cf_progress_observer, progress);
    progress_registered = true;
  }
  if (declared > 0) {
    int32_t reserve_vars =
        declared < CF_KHEADER_RESERVE_CAP ? declared : CF_KHEADER_RESERVE_CAP;
    if (cf_ensure_variable(repair, reserve_vars, true) != CF_OK) {
      rc = 1;
      goto done;
    }
  }
  for (i = 0; i < original->len; i++) {
    int r = cf_add_clause(repair, original->clauses[i].data,
                          original->clauses[i].len);
    if (r == -1 || r == -2 || repair->terminal_error) {
      rc = 1;
      goto done;
    }
  }
  for (var = 1; var <= orig_limit; var++) {
    int32_t lit = (size_t)(var - 1) < assignment->len
                      ? assignment->data[(size_t)(var - 1)]
                      : 0;
    if (lit != 0 && present[(size_t)var]) {
      int r = cf_add_clause(repair, &lit, 1);
      if (r == -1 || r == -2 || repair->terminal_error) {
        rc = 1;
        goto done;
      }
    }
  }
  if (time_limit > 0) {
    double elapsed_s = (double)(cf_now_ns() - started_ns) / 1e9;
    double remaining_s = time_limit - elapsed_s;
    double repair_seconds = remaining_s > 10.0 ? remaining_s : 10.0;
    if (!cf_bounded_timer_arm(&timer, repair,
                              cf_seconds_to_ms_saturating(repair_seconds))) {
      rc = 2;
      goto done;
    }
    timer_started = true;
  }
  repaired = cf_solve(repair);
  if (timer_started) {
    cf_bounded_timer_stop(&timer);
    timer_started = false;
  }
  if (repaired == CF_PROP_OOM || repaired == CF_PROP_CONFIG ||
      repair->terminal_error) {
    rc = 1;
    goto done;
  }
  fprintf(stderr, "c %s model repair %s\n", repair_label,
          repaired == CF_RESULT_SAT ? "sat"
          : repaired == CF_RESULT_UNSAT ? "unsat"
                                        : "unknown");
  *result_out = repaired;
  if (repaired == CF_RESULT_SAT) {
    int projected = cf_cnf_project_model(original, repair->model.data,
                                         repair->model.len, orig_limit,
                                         assignment_out);
    if (projected < 0) {
      rc = 1;
      goto done;
    }
    *satisfied_out = projected == 1;
  }
done:
  if (timer_started) cf_bounded_timer_stop(&timer);
  if (progress_registered) cf_set_progress_observer(repair, NULL, NULL);
  cf_free(repair);
  free(present);
  return rc;
}

/* ---- Phase 11B competitive retained-proof rechecks ---- */

static bool cf_build_ccnf(const CfCnfFormula* f, int32_t declared, CfCnf* out) {
  const int32_t** ptrs = NULL;
  size_t* lens = NULL;
  size_t i;
  memset(out, 0, sizeof(*out));
  if (f->len != 0) {
    ptrs = (const int32_t**)malloc(f->len * sizeof(*ptrs));
    lens = (size_t*)malloc(f->len * sizeof(*lens));
    if (ptrs == NULL || lens == NULL) {
      free(ptrs);
      free(lens);
      return false;
    }
  }
  for (i = 0; i < f->len; i++) {
    ptrs[i] = f->clauses[i].data;
    lens[i] = f->clauses[i].len;
  }
  if (!cf_cnf_from_clauses(ptrs, lens, f->len, declared, out)) {
    free(ptrs);
    free(lens);
    return false;
  }
  free(ptrs);
  free(lens);
  return true;
}

static bool cf_write_text_file(const char* path, const char* text, size_t len) {
  FILE* f = NULL;
  bool ok;
#if defined(_WIN32)
  if (fopen_s(&f, path, "wb") != 0) return false;
#else
  f = fopen(path, "wb");
  if (f == NULL) return false;
#endif
  ok = len == 0 || fwrite(text, 1, len, f) == len;
  if (fclose(f) != 0) ok = false;
  return ok;
}

static char* cf_read_whole_file_main(const char* path, size_t* len_out) {
  FILE* f = NULL;
  char* buf = NULL;
  size_t len = 0, cap = 0;
  *len_out = 0;
#if defined(_WIN32)
  if (fopen_s(&f, path, "rb") != 0) return NULL;
#else
  f = fopen(path, "rb");
  if (f == NULL) return NULL;
#endif
  for (;;) {
    size_t got;
    if (len + 65536 + 1 > cap) {
      size_t ncap = cap != 0 ? cap * 2 : 65536;
      char* next = (char*)realloc(buf, ncap);
      if (next == NULL) {
        free(buf);
        fclose(f);
        return NULL;
      }
      buf = next;
      cap = ncap;
    }
    got = fread(buf + len, 1, cap - len - 1, f);
    len += got;
    if (got < cap - len - 1) break;
  }
  fclose(f);
  if (buf == NULL) {
    buf = (char*)malloc(1);
    if (buf == NULL) return NULL;
  }
  buf[len] = '\0';
  *len_out = len;
  return buf;
}

/* DRUP-recheck a proof FILE*/ /* (written bytes) against the formula. */
static bool cf_recheck_drup_file(const CfCnfFormula* f, int32_t declared,
                                 const char* proof_path, size_t* lemmas_out,
                                 size_t* failed_out, char* msg, size_t msg_cap) {
  CfCnf ccnf;
  FILE* pf = NULL;
  CfDrupResult res;
  bool ok = false;
  if (lemmas_out != NULL) *lemmas_out = 0;
  if (failed_out != NULL) *failed_out = 0;
  if (!cf_build_ccnf(f, declared, &ccnf)) {
    snprintf(msg, msg_cap, "out of memory");
    return false;
  }
#if defined(_WIN32)
  if (fopen_s(&pf, proof_path, "rb") != 0) pf = NULL;
#else
  pf = fopen(proof_path, "rb");
#endif
  if (pf == NULL) {
    snprintf(msg, msg_cap, "cannot reopen written proof");
    cf_cnf_free(&ccnf);
    return false;
  }
  res = cf_check_drup(&ccnf, pf, CF_NO_DEADLINE);
  fclose(pf);
  if (lemmas_out != NULL) *lemmas_out = res.lemmas;
  if (failed_out != NULL) *failed_out = res.failed_lemma;
  snprintf(msg, msg_cap, "%s", res.message);
  ok = res.ok && res.refuted;
  cf_cnf_free(&ccnf);
  return ok;
}

/* DRUP-recheck retained in-memory text via a tmpfile stream. */
static bool cf_recheck_drup_text(const CfCnfFormula* f, int32_t declared,
                                 const char* text, size_t len,
                                 size_t* lemmas_out, size_t* failed_out,
                                 char* msg, size_t msg_cap) {
  CfCnf ccnf;
  FILE* pf = tmpfile();
  CfDrupResult res;
  bool ok = false;
  if (lemmas_out != NULL) *lemmas_out = 0;
  if (failed_out != NULL) *failed_out = 0;
  if (pf == NULL) {
    snprintf(msg, msg_cap, "out of memory");
    return false;
  }
  if (len != 0 && fwrite(text, 1, len, pf) != len) {
    snprintf(msg, msg_cap, "out of memory");
    fclose(pf);
    return false;
  }
  rewind(pf);
  if (!cf_build_ccnf(f, declared, &ccnf)) {
    snprintf(msg, msg_cap, "out of memory");
    fclose(pf);
    return false;
  }
  res = cf_check_drup(&ccnf, pf, CF_NO_DEADLINE);
  fclose(pf);
  if (lemmas_out != NULL) *lemmas_out = res.lemmas;
  if (failed_out != NULL) *failed_out = res.failed_lemma;
  snprintf(msg, msg_cap, "%s", res.message);
  ok = res.ok && res.refuted;
  cf_cnf_free(&ccnf);
  return ok;
}

/* LRUP-recheck a written proof file (gf2 retain acceptance). */
static bool cf_recheck_lrup_file(const CfCnfFormula* f, int32_t declared,
                                 const char* proof_path, bool binary,
                                 size_t* lemmas_out, char* msg,
                                 size_t msg_cap) {
  CfCnf ccnf;
  FILE* pf = NULL;
  CfLrupResult res;
  bool ok = false;
  if (lemmas_out != NULL) *lemmas_out = 0;
  if (!cf_build_ccnf(f, declared, &ccnf)) {
    snprintf(msg, msg_cap, "out of memory");
    return false;
  }
#if defined(_WIN32)
  if (fopen_s(&pf, proof_path, "rb") != 0) pf = NULL;
#else
  pf = fopen(proof_path, "rb");
#endif
  if (pf == NULL) {
    snprintf(msg, msg_cap, "cannot reopen written proof");
    cf_cnf_free(&ccnf);
    return false;
  }
  res = binary ? cf_check_lrup_binary(&ccnf, pf, NULL, 0)
               : cf_check_lrup(&ccnf, pf, NULL, 0, CF_NO_DEADLINE);
  fclose(pf);
  if (lemmas_out != NULL) *lemmas_out = res.lemmas;
  snprintf(msg, msg_cap, "%s", res.message);
  ok = res.ok && res.refuted;
  cf_cnf_free(&ccnf);
  return ok;
}

/* Competitive dense-cap refusal exemption (Phase 13 PF2): upstream,
 * a competitive race over a header declaring more than
 * kMaxDenseVariable (1<<24) variables refuses with
 * "synsat: variable count exceeds the dense storage budget (cap
 * 16777216)", exit 2. The throw is Solver::ensure_variable
 * (synsat.cpp:208-210) via set_variable_scope(variables) in
 * solve_formula (competitive_search.cpp:1422), where `variables` is
 * the DIMACS declared count handed to competitive_search
 * (main.cpp:4119; read_dimacs main.cpp:476) -- clause literals are
 * bounded by the declared count (main.cpp:494), so the declared
 * count is the whole threshold ("exceeds" is strict: at-cap scopes
 * are admitted). cfull's lanes clamp their reserve instead of
 * throwing, so cf_main refuses acceptance of the race result here.
 *
 * Exempt are the sparse winners that in cdcl return *before* (or
 * instead of) the throwing dense scope, so the stored lane error is
 * never rethrown (competitive_search.cpp:4311 rethrows only when
 * the winner is still Unknown; the detector early returns at
 * :3755-3774, :3793-3798, :3821-3825, :3879-3883, :3896-3914):
 *  - xor-gauss specialist UNSAT (main-thread detector stage, runs
 *    in race and sequential shapes alike; fenced off under a proof
 *    request, hence the !proof_backed_required condition), and
 *  - in the sequential competitive shape only (no cascade/sharing
 *    race: the detector stages run on the calling thread before
 *    any dense solve): a verified farkas-lane win (not fenced by
 *    proof options), feature-transform/binary-factor UNSAT wins
 *    (transformed-scope solves returning at :1530-1533/:1628-1631),
 *    and 2-sat/horn specialist wins (specialize(), gated on
 *    valid_model for SAT at :3896-3897).
 * Everything else -- dense CDCL lane wins, UNKNOWN, failed and OOM
 * results alike -- is refused: in cdcl those paths all reach the
 * same ensure_variable throw (the OOM/failed channels in cfull are
 * clamp/emulation artifacts cdcl never reaches over-cap). When the
 * memory guard forces the sequential shape despite cascade/sharing
 * flags, the sequential exemptions can be missed; that residual is
 * machine-dependent in cdcl too (its guard admission decides). */
static bool cf_competitive_dense_cap_exempt(const CfCompetitiveResult* cres,
                                            bool proof_backed_required,
                                            bool sequential_shape) {
  if (cres->oom || cres->failed) return false;
  if (cres->status == CF_RESULT_UNSAT && !proof_backed_required &&
      strcmp(cres->method, "xor-gauss") == 0)
    return true;
  if (!sequential_shape) return false;
  if (cres->status == CF_RESULT_UNSAT && cres->farkas_verified &&
      strcmp(cres->method, "farkas-lane") == 0)
    return true;
  if (!proof_backed_required && cres->status == CF_RESULT_UNSAT &&
      (strcmp(cres->method, "feature-transform") == 0 ||
       strcmp(cres->method, "binary-factor") == 0))
    return true;
  if (!proof_backed_required &&
      (cres->status == CF_RESULT_SAT || cres->status == CF_RESULT_UNSAT) &&
      (strcmp(cres->method, "2-sat") == 0 || strcmp(cres->method, "horn") == 0))
    return true;
  return false;
}

/* json_escape (main.cpp:144-168) for the diagnose input display. */
static char* cf_diag_json_escape(const char* text) {
  static const char hex[] = "0123456789abcdef";
  size_t len = strlen(text);
  char* out = (char*)malloc(len * 6 + 1);
  char* w;
  const unsigned char* p;
  if (out == NULL) return NULL;
  w = out;
  for (p = (const unsigned char*)text; *p != '\0'; p++) {
    unsigned char ch = *p;
    switch (ch) {
      case '"': *w++ = '\\'; *w++ = '"'; break;
      case '\\': *w++ = '\\'; *w++ = '\\'; break;
      case '\b': *w++ = '\\'; *w++ = 'b'; break;
      case '\f': *w++ = '\\'; *w++ = 'f'; break;
      case '\n': *w++ = '\\'; *w++ = 'n'; break;
      case '\r': *w++ = '\\'; *w++ = 'r'; break;
      default:
        if (ch < 0x20) {
          *w++ = '\\';
          *w++ = 'u';
          *w++ = '0';
          *w++ = '0';
          *w++ = hex[ch >> 4];
          *w++ = hex[ch & 0x0f];
        } else {
          *w++ = (char)ch;
        }
        break;
    }
  }
  *w = '\0';
  return out;
}

/* --diagnose scout (main.cpp run_diagnose:1371-1497): load the
 * input (plain/gzip/xz by magic bytes, exactly like the solver
 * path; stdin when no positional path is given), run NO solving,
 * print the deterministic report to stdout and exit 0. Detector
 * order matches upstream: router fingerprint, xor-gauss analyze
 * (no deadline, no derived equations), Farkas partition detect
 * (default caps), AMO greedy scout. --stats-json is reported as
 * ignored/absent and otherwise has no effect. Allocation failure
 * exits 2 with the CLI out-of-memory line (upstream throws through
 * its top-level catch). */
static int cf_run_diagnose(const char* input_path, bool stats_json_requested) {
  CfCnfFormula formula;
  CfCnfInput cnf_input;
  FILE* input = stdin;
  int32_t declared_variables = 0;
  int load_rc;
  uint64_t enc_clauses = 0, enc_lits = 0, enc_len1 = 0, enc_len2 = 0,
           enc_len3 = 0, enc_len4_7 = 0, enc_len8plus = 0, enc_maxlen = 0;
  CfDiagFingerprint fp;
  CfXorGaussResult xg;
  CfDiagFarkasScout fk;
  CfDiagAmoScout amo;
  bool prim_inc;
  CfDiagTier tier;
  char* escaped = NULL;
  char* quoted = NULL;
  const char* input_display = "stdin";
  char reason_token[264];
  size_t ci;

  cf_cnf_formula_init(&formula);
  memset(&cnf_input, 0, sizeof(cnf_input));
  if (input_path != NULL) {
    char input_error[4096];
    if (!cf_open_cnf_input(input_path, &cnf_input, input_error,
                           sizeof(input_error))) {
      fprintf(stderr, "%s\n", input_error);
      return 2;
    }
    input = cnf_input.file;
  }
  load_rc = cf_cnf_load_dimacs(input, &formula, &declared_variables);
  if (input_path != NULL) cf_close_cnf_input(&cnf_input);
  if (load_rc == CF_CNF_LOAD_OOM) {
    cf_cnf_formula_free(&formula);
    fprintf(stderr, "synsat: out of memory\n");
    return 2;
  }
  if (load_rc != CF_CNF_LOAD_OK) {
    cf_cnf_formula_free(&formula);
    fprintf(stderr, "c diagnose: cannot parse DIMACS input %s\n",
            input_path != NULL ? input_path : "from stdin");
    return 2;
  }
  if (declared_variables > CF_KMAX_DENSE_VAR) {
    fprintf(stderr,
            "c dense-cap: declared variables %" PRId32
            " exceeds the dense-variable cap %d (1<<24); dense storage/model "
            "emission capped at %d, verdict/exit semantics unchanged\n",
            declared_variables, CF_KMAX_DENSE_VAR, CF_KMAX_DENSE_VAR);
  }
  for (ci = 0; ci < formula.len; ci++) {
    size_t len = formula.clauses[ci].len;
    ++enc_clauses;
    enc_lits += len;
    if (len == 1) ++enc_len1;
    else if (len == 2) ++enc_len2;
    else if (len == 3) ++enc_len3;
    else if (len >= 4 && len <= 7) ++enc_len4_7;
    else if (len >= 8) ++enc_len8plus;
    if (len > enc_maxlen) enc_maxlen = len;
  }
  memset(&fp, 0, sizeof(fp));
  cf_xor_gauss_result_init(&xg);
  memset(&fk, 0, sizeof(fk));
  memset(&amo, 0, sizeof(amo));
  if (!cf_diag_compute_fingerprint(&formula, declared_variables, &fp) ||
      !cf_analyze_xor_gauss(&formula, 0, 6, 200000, 0, NULL, &xg) ||
      !cf_diag_farkas_scout(&formula, &fk) ||
      !cf_diag_amo_scout(&formula, &amo)) {
    cf_xor_gauss_result_free(&xg);
    cf_cnf_formula_free(&formula);
    fprintf(stderr, "synsat: out of memory\n");
    return 2;
  }
  prim_inc = fp.gf2_inconsistent || xg.prim_inconsistent;
  tier = cf_diag_eval_tier(&fp, prim_inc, false);
  if (input_path != NULL) {
    input_display = input_path;
    if (strchr(input_path, ' ') != NULL) {
      escaped = cf_diag_json_escape(input_path);
      if (escaped != NULL) {
        quoted = (char*)malloc(strlen(escaped) + 3);
        if (quoted != NULL) {
          snprintf(quoted, strlen(escaped) + 3, "\"%s\"", escaped);
          input_display = quoted;
        }
      }
    }
  }
  {
    const char* src = fk.reason[0] != '\0' ? fk.reason : "-";
    size_t t;
    for (t = 0; src[t] != '\0' && t + 1 < sizeof(reason_token); t++) {
      char c = src[t];
      reason_token[t] = (c == ' ' || c == '\t' || c == '\n' || c == '\r')
                            ? '_'
                            : c;
    }
    reason_token[t] = '\0';
  }
  printf("c diagnose input=%s stats_json=%s solving=none verdict=none\n",
         input_display, stats_json_requested ? "ignored" : "absent");
  printf("c diagnose enc_vars=%" PRId32 " enc_clauses=%" PRIu64
         " enc_lits=%" PRIu64 " enc_len1=%" PRIu64 " enc_len2=%" PRIu64
         " enc_len3=%" PRIu64 " enc_len4_7=%" PRIu64 " enc_len8plus=%" PRIu64
         " enc_maxlen=%" PRIu64 " enc_frac_binary=%.6f\n",
         declared_variables, enc_clauses, enc_lits, enc_len1, enc_len2,
         enc_len3, enc_len4_7, enc_len8plus, enc_maxlen,
         enc_clauses > 0 ? (double)enc_len2 / (double)enc_clauses : 0.0);
  printf("c diagnose fp_vars=%" PRIu64 " fp_clauses=%" PRIu64
         " fp_lits=%" PRIu64 " fp_avglen=%.6f fp_fracbin=%.6f fp_xor2=%" PRIu64
         " fp_xor3=%" PRIu64 " fp_occmax=%" PRIu64 " fp_occmed=%" PRIu64
         " fp_dom_len=%" PRIu64 " fp_dom_frac=%.6f fp_pairmax=%" PRIu64
         " fp_paircapped=%d fp_small=%d fp_gf2_inconsistent=%d"
         " fp_gf2_capped=%d method=router_fingerprint_replicated\n",
         fp.vars, fp.clauses, fp.lits, fp.avglen, fp.fracbin, fp.xor2,
         fp.xor3, fp.occmax, fp.occmed, fp.dom_len, fp.dom_frac, fp.pairmax,
         fp.paircapped ? 1 : 0, fp.is_small ? 1 : 0,
         fp.gf2_inconsistent ? 1 : 0, fp.gf2_capped ? 1 : 0);
  printf("c diagnose router_strategy rule=%s tier=%s reason=%s"
         " prim_inconsistent=%d prim_source=census_or_xor_scout"
         " proof_requested=0\n",
         tier.rule, tier.tier, tier.reason, prim_inc ? 1 : 0);
  printf("c diagnose suggested: synsat --competitive <input> "
         "(see README: Choosing a mode)\n");
  printf("c diagnose amo_scout method=greedy_binary_clique_cover"
         " groups_ge3=%" PRIu64 " groups_ge2=%" PRIu64 " max_size=%" PRIu64
         " literals=%" PRIu64 " edges=%" PRIu64 " capped=%d abstain=%s"
         " label=scout_no_verdict\n",
         amo.groups_ge3, amo.groups_ge2, amo.max_size, amo.literals,
         amo.edges, amo.capped ? 1 : 0, amo.abstain);
  printf("c diagnose xor_scout prim_blocks=%zu prim_vars=%zu prim_rank=%zu"
         " prim_inconsistent=%d super_blocks=%zu super_vars=%zu"
         " super_rank=%zu inconsistent=%d"
         " abstain_cap_visits_prim=%zu abstain_cap_visits_win=%zu"
         " abstain_matrix_cap=%zu label=detector_only_no_verdict\n",
         xg.prim_blocks, xg.prim_vars, xg.prim_rank,
         xg.prim_inconsistent ? 1 : 0, xg.blocks, xg.super_vars, xg.rank,
         xg.inconsistent ? 1 : 0, xg.ge_abstain_cap_visits_prim,
         xg.ge_abstain_cap_visits_win, xg.ge_abstain_matrix_cap);
  printf("c diagnose farkas_scout outcome=%s reason=%s"
         " primary_groups=%" PRIu64 " primary_literals=%" PRIu64
         " alo_groups=%" PRIu64 " amo_groups=%" PRIu64 " rhs_diff=%" PRId64
         " bk_truncated=%d label=scout_detector_only_no_verdict_claim\n",
         fk.refuted ? "refuted_candidate" : "abstain", reason_token,
         fk.primary_groups, fk.primary_literals, fk.alo_groups,
         fk.amo_groups, fk.rhs_diff, fk.bk_truncated ? 1 : 0);
  printf("c diagnose symmetry: not probed (use --competitive satsuma lane)\n");
  printf("c diagnose end exit=0\n");
  fflush(stdout);
  free(escaped);
  free(quoted);
  cf_xor_gauss_result_free(&xg);
  cf_cnf_formula_free(&formula);
  return 0;
}

/* --check-proof standalone mode (main.cpp:2142-2301, Phase 12):
 * usage/io errors exit 2 with the upstream lines; otherwise the
 * proof bytes are sniffed and tried through cf_check_proof_dispatch
 * (DRUP/LRUP text, LRUP binary, Farkas v1/staged), the upstream
 * JSON verdict prints to stdout, and the exit code is 0 verified /
 * 1 rejected. No solving happens and solving flags parsed alongside
 * (--proof output paths, --certified/--require-proof alias, stats)
 * are ignored, exactly as upstream (its block returns before every
 * other wiring step; solver_cli.cmake pins the alias being ignored).
 * The CNF loads through the cfcert CfCnf reader (plain DIMACS with
 * header, like the checker executables; upstream's read_dimacs also
 * accepts headerless clause lists -- a documented cfcert-side
 * divergence, see cf_cnf.h). */
static int cf_run_check_proof(const char* input_path, const char* proof_path) {
  uint64_t check_started_ns = cf_now_ns();
  FILE* cnf_file = NULL;
  FILE* proof_file = NULL;
  CfCnf cnf;
  uint8_t* proof_bytes = NULL;
  size_t proof_len = 0, proof_cap = 0;
  CfProofAttempt attempt;
  double seconds;
  char* esc_format;
  char* esc_mode;
  char* esc_message;
  int rc = 2;

  if (input_path == NULL || proof_path == NULL) {
    fprintf(stderr, "usage: synsat --check-proof <cnf> <proof>\n");
    return 2;
  }
#if defined(_WIN32)
  if (fopen_s(&cnf_file, input_path, "rb") != 0) cnf_file = NULL;
#else
  cnf_file = fopen(input_path, "rb");
#endif
  if (cnf_file == NULL) {
    fprintf(stderr, "cannot open CNF: %s\n", input_path);
    return 2;
  }
  if (!cf_cnf_load(cnf_file, &cnf)) {
    /* cf_read_dimacs reports failure without a reason string (the
     * cfcert checker mains emit the same generic text). */
    fprintf(stderr, "cannot read CNF: invalid DIMACS input\n");
    fclose(cnf_file);
    return 2;
  }
  fclose(cnf_file);
#if defined(_WIN32)
  if (fopen_s(&proof_file, proof_path, "rb") != 0) proof_file = NULL;
#else
  proof_file = fopen(proof_path, "rb");
#endif
  if (proof_file == NULL) {
    fprintf(stderr, "cannot open proof: %s\n", proof_path);
    goto done;
  }
  for (;;) {
    size_t got;
    if (proof_len == proof_cap) {
      size_t next_cap = proof_cap != 0 ? proof_cap * 2 : 65536;
      uint8_t* next = (uint8_t*)realloc(proof_bytes, next_cap);
      if (next == NULL) {
        fprintf(stderr, "synsat: out of memory\n");
        fclose(proof_file);
        goto done;
      }
      proof_bytes = next;
      proof_cap = next_cap;
    }
    got = fread(proof_bytes + proof_len, 1, proof_cap - proof_len, proof_file);
    proof_len += got;
    if (got == 0) break;
  }
  if (ferror(proof_file)) {
    fprintf(stderr, "cannot read proof: %s\n", proof_path);
    fclose(proof_file);
    goto done;
  }
  fclose(proof_file);

  cf_proof_attempt_init(&attempt);
  (void)cf_check_proof_dispatch(&cnf, proof_bytes, proof_len, &attempt);
  seconds = (double)(cf_now_ns() - check_started_ns) / 1000000000.0;
  esc_format = cf_diag_json_escape(attempt.format);
  esc_mode = cf_diag_json_escape(attempt.format);
  esc_message = cf_diag_json_escape(attempt.message);
  if (esc_format == NULL || esc_mode == NULL || esc_message == NULL) {
    free(esc_format);
    free(esc_mode);
    free(esc_message);
    fprintf(stderr, "synsat: out of memory\n");
    goto done;
  }
  printf("{\"ok\":%s,\"refuted\":%s,\"verified\":%s,\"format\":\"%s\","
         "\"mode\":\"%s\",\"clauses\":%zu,\"lemmas\":%zu,\"deletions\":%zu,"
         "\"failed_lemma\":%zu,\"failed_line\":%zu,\"checked_lemmas\":%zu,"
         "\"rat_steps\":%zu,\"seconds\":%g,\"message\":\"%s\"}\n",
         attempt.ok ? "true" : "false", attempt.refuted ? "true" : "false",
         attempt.verified ? "true" : "false", esc_format, esc_mode,
         cf_cnf_clause_count(&cnf), attempt.lemmas, attempt.deletions,
         attempt.failed_lemma, attempt.failed_line, attempt.checked_lemmas,
         attempt.rat_steps, seconds, esc_message);
  fflush(stdout);
  free(esc_format);
  free(esc_mode);
  free(esc_message);
  rc = attempt.verified ? 0 : 1;
done:
  free(proof_bytes);
  cf_cnf_free(&cnf);
  return rc;
}

static const char* cf_bool_str(bool value) { return value ? "true" : "false"; }
static const char* cf_onoff_str(bool value) { return value ? "on" : "off"; }

/* --print-config: effective-config preview (main.cpp:2303-2522) for the
 * flag subset cfull accepts. Keys/values mirror the baseline exactly;
 * lane/transform/proof keys are the (only reachable) defaults because
 * cfull rejects those flags with exit 2 during parsing (documented
 * deltas in Temp/opencode/cfullp2/report.md). */
static void cf_print_config(const char* input_path, const CfOptions* opt,
                            const char* initial_phases_path, double time_limit, bool print_stats,
                            bool print_stats_json, bool no_model, int progress_override,
                            const char* strategy_arg, const char* argv0,
                            const char* proof_path, const char* lrup_path,
                            bool lrup_binary, bool feature_transform_preview,
                            bool binary_factor_preview, bool xor_gauss,
                            long long binary_factor_bound,
                            double binary_factor_gate, bool diagnose_mode,
                            bool symmetry_preview, const char* satsuma_explicit,
                            const char* kissat_explicit, double symmetry_limit,
                            bool kissat_wrapper, double kwrap_gf2_slice,
                            bool kwrap_gf2_proof, double kwrap_satsuma_slice,
                            double kwrap_feature_slice,
                            const char* dump_transformed_cnf_path,
                            bool certified_mode, bool require_proof_mode,
                            bool comp_any, bool comp_specialists,
                            bool comp_iterative, bool comp_cascade,
                            bool comp_sharing, bool comp_xor, bool comp_feature,
                            bool comp_binary, bool satsuma_lane_preview,
                            bool kissat_lane_preview,
                            bool kissat_proof_lane_preview,
                            bool kissat_seed_lane_preview,
                            bool kissat_pref_preview,
                            int comp_threads, bool router_on,
                            int cube_workers, double cube_split_seconds,
                            int cube_depth, int cube_lookahead,
                            uint64_t cube_memory_bytes, bool cube_share,
                            bool cube_root_worker, bool cube_inprocess,
                            const char* cube_lrup_path) {
  const char* reduce_name =
      opt->reduce_policy == CF_RED_LBD          ? "lbd"
      : opt->reduce_policy == CF_RED_SIZE       ? "size"
      : opt->reduce_policy == CF_RED_SCOPE      ? "scope"
      : opt->reduce_policy == CF_RED_TIERED_LBD ? "tiered-lbd"
      : opt->reduce_policy == CF_RED_KISSAT     ? "kissat"
                                                : "cadical";
  const char* restart_name = opt->restart_policy == CF_RST_LUBY         ? "luby"
                             : opt->restart_policy == CF_RST_DYNAMIC_LBD ? "dynamic-lbd"
                                                                          : "geometric";
  const char* modes_variant = !opt->mode_switching     ? "off"
                              : opt->mode_stable_only  ? "stable"
                              : opt->mode_focused_vmtf ? "vmtf"
                                                       : "vsids";
  char satsuma_path[1024];
  char kissat_path[1024];
  char double_buf[64];
  char* seed_raw;
  bool progress_enabled;
  const char* progress_source;
  cf_resolve_helper_path(satsuma_explicit != NULL ? satsuma_explicit : "",
                         "SYNSAT_SATSUMA",
#if defined(_WIN32)
                         "satsuma.exe",
#else
                         "satsuma",
#endif
                         argv0, satsuma_path, sizeof(satsuma_path));
  cf_resolve_helper_path(kissat_explicit != NULL ? kissat_explicit : "",
                         "SYNSAT_KISSAT",
#if defined(_WIN32)
                         "kissat.exe",
#else
                         "kissat",
#endif
                         argv0, kissat_path, sizeof(kissat_path));
  seed_raw = cf_env_dup("SYNSAT_KISSAT_SEED");
  cf_progress_state(progress_override, &progress_enabled, &progress_source);

  printf("input_file=%s\n", input_path != NULL ? input_path : "");
  printf("reduce=%s\n", reduce_name);
  printf("reduce_interval=%llu\n", (unsigned long long)opt->reduce_interval);
  printf("reduce_increment=%llu\n", (unsigned long long)opt->reduce_increment);
  printf("restart=%s\n", restart_name);
  printf("initial_polarity=%s\n", opt->initial_polarity_positive ? "positive" : "negative");
  printf("initial_phases=%s\n", initial_phases_path != NULL ? initial_phases_path : "");
  printf("blocking_literals=%s\n", cf_bool_str(opt->blocking_literals != 0));
  printf("arena_watch_order=%s\n", cf_bool_str(opt->arena_watch_order != 0));
  printf("arena_order=%s\n", cf_bool_str(opt->arena_watch_order != 0));
  printf("reuse_trail=%s\n", cf_bool_str(opt->trail_reuse != 0));
  printf("vmtf=%s\n", cf_bool_str(opt->vmtf != 0));
  printf("bump_reasons=%s\n", cf_bool_str(opt->reason_bumping != 0));
  printf("clause_shrinking=%s\n", cf_bool_str(opt->clause_shrinking != 0));
  printf("shrink=%s\n", cf_bool_str(opt->clause_shrinking != 0));
  printf("synthesis_branching=%s\n",
         cf_bool_str(opt->synthesis_branching != 0));
  printf("clause_subsumption=%s\n", cf_bool_str(opt->clause_subsumption != 0));
  printf("binary_implication_simplification=%s\n",
         cf_bool_str(opt->binary_implication_simplification != 0));
  printf("binary_strengthening_max_size=%u\n", opt->binary_strengthening.max_size);
  printf("binary_strengthening_max_lbd=%u\n", opt->binary_strengthening.max_lbd);
  printf("binary_strengthening_max_scans=%llu\n",
         (unsigned long long)opt->binary_strengthening.max_scans);
  printf("binary_strengthen=%s\n", cf_onoff_str(opt->binary_strengthening.max_size != 0));
  printf("modes=%s\n", cf_onoff_str(opt->mode_switching != 0));
  printf("mode_switching=%s\n", cf_bool_str(opt->mode_switching != 0));
  printf("modes_variant=%s\n", modes_variant);
  printf("mode_focused_vmtf=%s\n", cf_bool_str(opt->mode_focused_vmtf != 0));
  printf("mode_stable_only=%s\n", cf_bool_str(opt->mode_stable_only != 0));
  printf("rephase_kissat=%s\n", cf_bool_str(opt->rephase_kissat != 0));
  {
    int any_inprocess = opt->inprocess.probe || opt->inprocess.vivify ||
                        opt->inprocess.subsume || opt->inprocess.eliminate ||
                        opt->inprocess.substitute;
    printf("inprocess=%s\n", cf_onoff_str(any_inprocess != 0));
  }
  printf("inprocess_probe=%s\n", cf_bool_str(opt->inprocess.probe != 0));
  printf("inprocess_vivify=%s\n", cf_bool_str(opt->inprocess.vivify != 0));
  printf("inprocess_subsume=%s\n", cf_bool_str(opt->inprocess.subsume != 0));
  printf("inprocess_eliminate=%s\n", cf_bool_str(opt->inprocess.eliminate != 0));
  printf("inprocess_substitute=%s\n", cf_bool_str(opt->inprocess.substitute != 0));
  printf("eliminate_per_round=%llu\n",
         (unsigned long long)opt->inprocess.eliminate_per_round);
  printf("inprocess_interval=%llu\n", (unsigned long long)opt->inprocess_interval);
  printf("inprocess_anytime=%s\n", cf_bool_str(opt->inprocess_anytime != 0));
  printf("seed=%llu\n", (unsigned long long)opt->seed);
  printf("conflict_limit=%llu\n", (unsigned long long)opt->conflict_limit);
  printf("cold_restart_interval=%llu\n",
         (unsigned long long)opt->cold_restart_interval);
  printf("stall_inprocess=%s\n", cf_bool_str(opt->stall_inprocess != 0));
  snprintf(double_buf, sizeof(double_buf), "%.15g", time_limit);
  printf("time_limit=%s\n", double_buf);
  printf("symmetry=%s\n", cf_bool_str(symmetry_preview));
  printf("satsuma=%s\n", satsuma_path);
  snprintf(double_buf, sizeof(double_buf), "%.15g", symmetry_limit);
  printf("symmetry_limit=%s\n", double_buf);
  printf("xor_gauss=%s\n", cf_bool_str(xor_gauss));
  printf("feature_transform=%s\n", cf_bool_str(feature_transform_preview));
  printf("binary_factor=%s\n", cf_bool_str(binary_factor_preview));
  printf("binary_factor_bound=%lld\n", binary_factor_bound);
  printf("cubes=%d\n", cube_workers);
  snprintf(double_buf, sizeof(double_buf), "%.15g", cube_split_seconds);
  printf("cube_split_seconds=%s\n", double_buf);
  printf("cube_depth=%d\n", cube_depth);
  printf("cube_lookahead=%d\n", cube_lookahead);
  printf("cube_memory_bytes=%llu\n", (unsigned long long)cube_memory_bytes);
  printf("cube_share=%s\n", cf_bool_str(cube_share));
  printf("cube_root_worker=%s\n", cf_bool_str(cube_root_worker));
  printf("cube_inprocess=%s\n", cf_bool_str(cube_inprocess));
  printf("cube_lrup=%s\n", cube_lrup_path != NULL ? cube_lrup_path : "");
  printf("competitive=%s\n", cf_bool_str(comp_any));
  printf("competitive_specialists=%s\n", cf_bool_str(comp_specialists));
  printf("competitive_iterative_symmetry=%s\n", cf_bool_str(comp_iterative));
  printf("competitive_cascade=%s\n", cf_bool_str(comp_cascade));
  printf("competitive_preprocess_race=%s\n", cf_bool_str(comp_cascade));
  printf("competitive_sharing_portfolio=%s\n", cf_bool_str(comp_sharing));
  printf("competitive_xor_gauss=%s\n", cf_bool_str(comp_xor));
  printf("competitive_feature_transform=%s\n", cf_bool_str(comp_feature));
  printf("competitive_binary_factor=%s\n", cf_bool_str(comp_binary));
  printf("competitive_satsuma_lane=%s\n", cf_bool_str(satsuma_lane_preview));
  printf("competitive_satsuma_path=%s\n", satsuma_path);
  printf("competitive_kissat_lane=%s\n", cf_bool_str(kissat_lane_preview));
  printf("competitive_kissat_path=%s\n", kissat_path);
  printf("competitive_kissat_proof_lane=%s\n",
         cf_bool_str(kissat_proof_lane_preview));
  printf("competitive_kissat_proof_path=%s\n", kissat_path);
  printf("competitive_kissat_seed_lane=%s\n",
         cf_bool_str(kissat_seed_lane_preview));
  printf("competitive_kissat_seed_path=%s\n", kissat_path);
  printf("competitive_kissat_seed=%s\n",
         (seed_raw != NULL && seed_raw[0] != '\0') ? seed_raw : "1");
  printf("competitive_kissat_proof_preference=%s\n",
         cf_bool_str(kissat_pref_preview));
  printf("kissat_wrapper=%s\n", cf_bool_str(kissat_wrapper));
  printf("kissat_wrapper_path=%s\n", kissat_path);
  snprintf(double_buf, sizeof(double_buf), "%.15g", kwrap_gf2_slice);
  printf("kwrap_gf2_slice_seconds=%s\n", double_buf);
  printf("kwrap_gf2_proof=%s\n", cf_bool_str(kwrap_gf2_proof));
  snprintf(double_buf, sizeof(double_buf), "%.15g", kwrap_satsuma_slice);
  printf("kwrap_satsuma_slice_seconds=%s\n", double_buf);
  snprintf(double_buf, sizeof(double_buf), "%.15g", kwrap_feature_slice);
  printf("kwrap_feature_slice_seconds=%s\n", double_buf);
  printf("competitive_threads=%d\n", comp_threads);
  printf("competitive_combo_lane=%s\n",
         cf_bool_str(cf_env_equals("SYNSAT_EXPERIMENT_COMBO_LANE", "1")));
  printf("competitive_binary_factor_inprocess_lane=%s\n",
         cf_bool_str(cf_env_equals("SYNSAT_EXPERIMENT_FACTOR_ELIM", "1")));
  printf("competitive_elimsub_lane=%s\n",
         cf_bool_str(cf_env_equals("SYNSAT_EXPERIMENT_ELIMSUB_LANE", "1")));
  printf("binary_factor_gate=%g\n", binary_factor_gate);
  printf("router=%s\n", cf_onoff_str(router_on));
  printf("strategy_requested=%s\n",
         (strategy_arg != NULL && strategy_arg[0] != '\0') ? strategy_arg : "none");
  /* Strategy preview chain (main.cpp:2351-2358). */
  printf("strategy=%s\n", kissat_wrapper          ? "kissat-wrapper"
                              : cube_workers > 0   ? "cubes"
                              : comp_any           ? "competitive"
                              : symmetry_preview   ? "symmetry"
                              : feature_transform_preview ? "feature-transform"
                              : binary_factor_preview ? "binary-factor"
                              : xor_gauss                ? "xor-gauss"
                                                         : "cdcl");
  printf("proof=%s\n", proof_path != NULL ? proof_path : "");
  printf("lrup=%s\n", lrup_path != NULL ? lrup_path : "");
  printf("lrup_binary=%s\n", cf_bool_str(lrup_binary));
  printf("certified=%s\n", cf_bool_str(certified_mode));
  printf("require_proof=%s\n", cf_bool_str(require_proof_mode));
  printf("trust_tier_required=%s\n",
         (proof_path != NULL || lrup_path != NULL || certified_mode ||
          cube_lrup_path != NULL)
             ? "proof-backed"
             : "any");
  printf("stats=%s\n", cf_bool_str(print_stats));
  printf("stats_json=%s\n", cf_bool_str(print_stats_json));
  printf("phase_timing=%s\n", cf_bool_str(opt->phase_timing != 0));
  printf("print_config=true\n");
  printf("no_model=%s\n", cf_bool_str(no_model));
  printf("progress=%s\n", cf_onoff_str(progress_enabled));
  printf("progress_source=%s\n", progress_source);
  printf("dump_transformed_cnf=%s\n",
         dump_transformed_cnf_path != NULL ? dump_transformed_cnf_path : "");
  printf("check_proof=false\n");
  printf("diagnose=%s\n", cf_bool_str(diagnose_mode));
  free(seed_raw);
}

/* ---- --initial-phases parser (main.cpp:573-688 transliteration) ---- */
static bool cf_model_is_space(int c) { return c == ' ' || (c >= 9 && c <= 13); }

/* One std::getline-equivalent line (delimiter '\n' stripped, '\r' kept):
 * returns length >= 0, or -1 at EOF with no data. Buffer owned by caller. */
static long cf_read_model_line(FILE* input, char** buf, size_t* cap) {
  long len = 0;
  int c;
  if (*buf == NULL) {
    *cap = 256;
    *buf = (char*)malloc(*cap);
    if (*buf == NULL) return -1;
  }
  while ((c = fgetc(input)) != EOF && c != '\n') {
    if ((size_t)len + 2 > *cap) {
      char* next;
      *cap *= 2;
      next = (char*)realloc(*buf, *cap);
      if (next == NULL) return -1;
      *buf = next;
    }
    (*buf)[len++] = (char)c;
  }
  if (c == EOF && len == 0) return -1;
  if ((size_t)len + 1 > *cap) {
    char* next = (char*)realloc(*buf, (size_t)len + 1);
    if (next == NULL) return -1;
    *buf = next;
    *cap = (size_t)len + 1;
  }
  (*buf)[len] = '\0';
  return len;
}

/* Heap-sized error string (baseline fail() builds an unbounded
 * std::string, main.cpp:640,656): tokens are referenced in place in
 * the dynamically grown line buffer and formatted with %.*s, so no
 * fixed-size token copy truncates the diagnostic. *error_out is
 * caller-owned (NULL on success / allocation failure). */
static void cf_phases_set_error(char** error_out, const char* fmt, ...) {
  va_list ap;
  int need;
  char* buf;
  free(*error_out);
  *error_out = NULL;
  va_start(ap, fmt);
  need = vsnprintf(NULL, 0, fmt, ap);
  va_end(ap);
  if (need < 0) return;
  buf = (char*)malloc((size_t)need + 1);
  if (buf == NULL) return;
  va_start(ap, fmt);
  (void)vsnprintf(buf, (size_t)need + 1, fmt, ap);
  va_end(ap);
  *error_out = buf;
}

static bool cf_read_initial_phases(const char* path, int8_t** phases_out, size_t* n_out,
                                   char** error_out) {
  FILE* input;
  char* line = NULL;
  size_t line_cap = 0;
  int8_t* phases = NULL;
  size_t phases_len = 0, phases_cap = 0;
  bool terminated = false, seen_s = false, seen_data = false;
  bool ok = false;
  long line_len;
  *phases_out = NULL;
  *n_out = 0;
  *error_out = NULL;
#if defined(_WIN32)
  if (fopen_s(&input, path, "rb") != 0) input = NULL;
#else
  input = fopen(path, "rb");
#endif
  if (input == NULL) {
    cf_phases_set_error(error_out, "cannot open file (E1)");
    return false;
  }
#define CF_PHASES_FAIL(...) do { cf_phases_set_error(error_out, __VA_ARGS__); goto done; } while (0)
  while ((line_len = cf_read_model_line(input, &line, &line_cap)) >= 0) {
    size_t begin = 0, end, pos;
    const char* body;
    size_t body_len;
    while (begin < (size_t)line_len && cf_model_is_space((unsigned char)line[begin])) begin++;
    if (begin == (size_t)line_len) continue; /* blank line */
    if (line[begin] == 'c') continue;        /* whole-line comment */
    if (terminated) CF_PHASES_FAIL("tokens after terminator 0 (E5)");
    if (line[begin] == 's') {
      end = (size_t)line_len;
      while (end > begin && cf_model_is_space((unsigned char)line[end - 1])) end--;
      if (seen_s || seen_data) CF_PHASES_FAIL("misplaced 's' line (E2)");
      if (!(end - begin == strlen("s SATISFIABLE") &&
            memcmp(line + begin, "s SATISFIABLE", end - begin) == 0))
        CF_PHASES_FAIL("expected a single 's SATISFIABLE' line (E2)");
      seen_s = true;
      continue;
    }
    body = line + begin;
    body_len = (size_t)line_len - begin;
    if (body[0] == 'v') {
      if (body_len > 1 && !cf_model_is_space((unsigned char)body[1]))
        CF_PHASES_FAIL("malformed 'v' line (E2)");
      body++;
      body_len--;
    } else if (!(body[0] >= '0' && body[0] <= '9') && body[0] != '+' && body[0] != '-') {
      CF_PHASES_FAIL("unexpected line in model file (E2)");
    }
    pos = 0;
    while (pos < body_len) {
      size_t tok_end, digit;
      long long magnitude = 0;
      bool negative = false, bad_token = false;
      while (pos < body_len && cf_model_is_space((unsigned char)body[pos])) pos++;
      if (pos == body_len) break;
      if (terminated) CF_PHASES_FAIL("tokens after terminator 0 (E5)");
      tok_end = pos;
      while (tok_end < body_len && !cf_model_is_space((unsigned char)body[tok_end])) tok_end++;
      digit = pos;
      if (body[digit] == '+' || body[digit] == '-') {
        negative = body[digit] == '-';
        digit++;
      }
      if (digit == tok_end) {
        CF_PHASES_FAIL("non-integer token '%.*s' (E2)", (int)(tok_end - pos), body + pos);
      }
      for (; digit < tok_end; digit++) {
        const char ch = body[digit];
        if (ch < '0' || ch > '9') {
          bad_token = true;
          break;
        }
        magnitude = magnitude * 10 + (ch - '0');
        if (magnitude > INT_MAX) {
          bad_token = true;
          break;
        }
      }
      if (bad_token) {
        CF_PHASES_FAIL("non-integer or out-of-range token '%.*s' (E2)", (int)(tok_end - pos),
                       body + pos);
      }
      if (magnitude == 0) {
        if (!(tok_end - pos == 1 && body[pos] == '0')) {
          CF_PHASES_FAIL("non-integer or out-of-range token '%.*s' (E2)", (int)(tok_end - pos),
                         body + pos);
        }
        terminated = true;
        pos = tok_end;
        continue;
      }
      {
        const int variable = (int)magnitude;
        size_t index;
        seen_data = true;
        if (variable > CF_KMAX_DENSE_VAR)
          CF_PHASES_FAIL("variable %d out of range (E2)", variable);
        if ((size_t)variable > phases_len) {
          /* Geometric growth (baseline phases.resize amortized growth,
           * main.cpp:670): double capacity until it covers the new
           * maximum variable instead of exact realloc + memset per
           * ascending token. variable <= CF_KMAX_DENSE_VAR bounds
           * the doubling. Only the newly covered range is zeroed. */
          size_t grown = (size_t)variable;
          size_t new_cap = phases_cap != 0 ? phases_cap : 16;
          int8_t* next;
          while (new_cap < grown) new_cap *= 2;
          next = (int8_t*)realloc(phases, new_cap);
          if (next == NULL) CF_PHASES_FAIL("cannot read file (E1)");
          memset(next + phases_len, 0, new_cap - phases_len);
          phases = next;
          phases_cap = new_cap;
          phases_len = grown;
        }
        index = (size_t)(variable - 1);
        if (phases[index] != 0) CF_PHASES_FAIL("duplicate variable %d (E3)", variable);
        phases[index] = negative ? -1 : 1;
      }
      pos = tok_end;
    }
  }
  if (ferror(input)) CF_PHASES_FAIL("cannot read file (E1)");
  if (!terminated) CF_PHASES_FAIL("missing terminator 0 (E5)");
  if (phases_len == 0) CF_PHASES_FAIL("empty model (E6)");
  {
    size_t i;
    for (i = 0; i < phases_len; i++)
      if (phases[i] == 0) CF_PHASES_FAIL("missing variable %zu (E4)", i + 1);
  }
  *phases_out = phases;
  *n_out = phases_len;
  phases = NULL;
  ok = true;
done:
  free(phases);
  free(line);
  fclose(input);
#undef CF_PHASES_FAIL
  return ok;
}

/* --help is assembled from the C registry table (cf_registry.h),
 * replicating the C++ synsat_help_text() output byte-for-byte. The
 * registry carries all 93 names (accepted and deferred alike)
 * without status annotations, exactly like kSynsatHelpTable. */
static void cf_print_help(void) {
  char* text = cf_registry_help_text();
  if (text != NULL) {
    fputs(text, stdout);
    free(text);
  } else {
    fputs("usage: synsat [options] [CNF file]\n", stdout);
  }
  /* Opt-in admission flag is outside the frozen 93-name registry so the
   * registry golden/help-parity tests stay byte-identical. */
  fputs("\nopt-in large-ID admission:\n"
        "  --large-id-engine ABS_PATH  direct external engine for inputs exceeding\n"
        "                              the 1<<24 dense-variable cap (SAT model\n"
        "                              independently checked; external UNSAT refused\n"
        "                              as UNKNOWN)\n"
        "\nopt-in exploratory symmetry (unverified diagnostics only):\n"
        "  --exploratory-symmetry ABS_PATH  run a Satsuma-compatible helper on\n"
        "                                  the original CNF before CDCL; an\n"
        "                                  empty-clause rewrite reports\n"
        "                                  UNVERIFIED REFUTATION as s UNKNOWN /\n"
        "                                  exit 0 (never exit 20)\n"
        "  --exploratory-report FILE  optional structured JSON report for the\n"
        "                           exploratory probe (requires\n"
        "                           --exploratory-symmetry)\n",
        stdout);
}

static bool cf_is_deferred_flag(const char* arg) {
  const CfOption* entry = cf_registry_find(arg);
  if (entry != NULL) return entry->status == CF_OPT_DEFERRED;
  /* Legacy prefix families for non-registry spellings (e.g. a typo'd
   * --cube-foo): preserved verbatim so such spellings keep the exact
   * "unsupported in cfull prototype: <flag>" exit-2 behavior. */
  static const char* const prefixes[] = {
      "--competitive", "--cube-", "--cubes", "--kissat", "--binary-factor"};
  for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
    size_t n = strlen(prefixes[i]);
    if (strncmp(arg, prefixes[i], n) == 0 && arg[n] != '\0') return true;
  }
  return false;
}

int main(int argc, char** argv) {
  CfOptions opt = cf_options_library_default();
  /* CLI defaults (main.cpp:1504-1577) */
  opt.reduce_policy = CF_RED_CADICAL;
  opt.restart_policy = CF_RST_GEOMETRIC;
  opt.initial_polarity_positive = 1;
  opt.vmtf = 0;
  opt.reason_bumping = 0;
  opt.blocking_literals = 1;
  opt.clause_minimization = 1;
  opt.clause_shrinking = 0;
  opt.binary_strengthening.max_size = 0; /* CLI off by default */
  opt.binary_strengthening.max_lbd = 0xFFFFFFFFu;
  opt.binary_strengthening.max_scans = 0xFFFFFFFFFFFFFFFFull;
  opt.arena_watch_order = 1;
  opt.trail_reuse = 0;
  opt.mode_switching = 1;
  opt.mode_focused_vmtf = 0;
  opt.mode_stable_only = 0;
  opt.rephase_kissat = 0;
  opt.clause_subsumption = 0;
  opt.binary_implication_simplification = 0;
  opt.seed = 0;
  opt.cold_restart_interval = 0;
  opt.reduce_interval = 0;
  opt.reduce_increment = 0;
  opt.conflict_limit = 0;
  opt.phase_timing = 0;

  const char* input_path = NULL;
  const char* large_id_engine = NULL; /* --large-id-engine ABS_PATH (opt-in) */
  const char* admission_cnf_path = NULL; /* original bytes passed to engine */
  bool large_id_engaged = false;
  int result = CF_RESULT_UNKNOWN;
  CfLargeIdResult large_id_result;
  memset(&large_id_result, 0, sizeof(large_id_result));
  const char* exploratory_symmetry = NULL; /* --exploratory-symmetry ABS_PATH (opt-in) */
  const char* exploratory_report = NULL;   /* --exploratory-report FILE (opt-in) */
  CfExploratoryResult exploratory_result;
  cf_exploratory_result_init(&exploratory_result);
  bool print_stats = false;
  bool print_stats_json = false;
  bool no_model = false;
  double time_limit = 0;
  int progress_override = -1;
  const char* initial_phases_path = NULL;
  const char* strategy_arg = NULL;
  bool print_config = false;
  bool diagnose = false; /* --diagnose scout (Phase 9) */
  bool certified = false;      /* --certified (Phase 12) */
  bool require_proof = false;  /* --require-proof alias spelling */
  bool check_proof = false; /* --check-proof standalone mode (Phase 12);
                               pre-scanned below so its two positional
                               files are accepted wherever it appears */
  const char* check_proof_path = NULL; /* second positional in
                                          --check-proof mode */
  const char* proof_path = NULL; /* --proof FILE (DRUP text) */
  const char* lrup_path = NULL;  /* --lrup/--lrup-binary FILE */
  bool lrup_binary = false;
  bool binary_factor = false; /* raw pre-fence --binary-factor (or
                                 --strategy binary-factor); fenced off
                                 below when a proof file is requested */
  bool feature_transform = false; /* raw pre-fence --feature-transform
                                     (or --strategy feature-transform);
                                     fenced off below when a proof file
                                     is requested */
  bool xor_gauss = false; /* raw --xor-gauss (or --strategy xor-gauss);
                             never fenced (main.cpp:2595-2604):
                             --proof/--cube-lrup refuse, --lrup/
                             --lrup-binary use the self-checked
                             builders */
  long long binary_factor_bound = 0; /* --binary-factor-bound N */
  double binary_factor_gate = 5; /* --binary-factor-gate PCT (CLI
                                    default 5; competitive lanes only in
                                    cdcl - the sequential branch ignores
                                    it, mirrored here) */
  bool symmetry = false; /* raw pre-fence --symmetry (or --strategy
                            symmetry); fenced off below when a proof
                            file is requested (sequential shape) */
  const char* satsuma_path = NULL;   /* --satsuma PATH */
  const char* kissat_path = NULL;    /* --kissat PATH */
  bool kissat_wrapper = false;       /* --kissat-wrapper (main.cpp:1740) */
  double symmetry_limit = 0;         /* --symmetry-limit S (0: default) */
  const char* dump_transformed_cnf_path = NULL; /* --dump-transformed-cnf FILE */
  /* Competitive portfolio (main.cpp CompetitiveSearchOptions wiring,
   * Phase 11A+B): --competitive sets every lane flag including sharing. */
  bool comp_specialists = false;
  bool comp_iterative = false;
  bool comp_cascade = false;
  bool comp_sharing = false;
  bool comp_xor = false;
  bool comp_feature = false;
  bool comp_binary = false;
  int comp_threads_arg = 0; /* --competitive-threads N (0: auto) */
  /* Cube-and-conquer (main.cpp:1562-1565,1764-1801; Phase 11b):
   * --cubes N worker threads, off unless N > 0. */
  int cube_workers = 0;
  double cube_split_seconds = 0.5;
  int cube_depth = 40;
  int cube_lookahead = 16;
  uint64_t cube_memory_bytes = 0;
  bool cube_share = true;
  bool cube_root_worker = true;
  bool cube_inprocess = false;
  const char* cube_lrup_path = NULL;
  bool router_shadow_flag = false; /* --router-shadow */
  bool comp_router_shadow = false; /* effective after --strategy wiring */
  /* --kissat-wrapper slice budgets (main.cpp:2092-2101 defaults; env
   * parsed after --diagnose dispatch, only when the wrapper is on). */
  double kwrap_gf2_slice = 1.0;
  double kwrap_satsuma_slice = 0.5;
  double kwrap_feature_slice = 2.0;
  bool kwrap_gf2_proof = true;

  /* Pre-scan so --check-proof's two positional files are accepted
   * wherever the flag appears (main.cpp:1587-1590). */
  for (int i = 1; i < argc; i++)
    if (strcmp(argv[i], "--check-proof") == 0) check_proof = true;

  for (int i = 1; i < argc; i++) {
    const char* arg = argv[i];
    if (strcmp(arg, "--reduce") == 0) {
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      const char* v = argv[++i];
      if (strcmp(v, "lbd") == 0) opt.reduce_policy = CF_RED_LBD;
      else if (strcmp(v, "size") == 0) opt.reduce_policy = CF_RED_SIZE;
      else if (strcmp(v, "tiered-lbd") == 0) opt.reduce_policy = CF_RED_TIERED_LBD;
      else if (strcmp(v, "cadical") == 0) opt.reduce_policy = CF_RED_CADICAL;
      else if (strcmp(v, "kissat") == 0) opt.reduce_policy = CF_RED_KISSAT;
      else if (strcmp(v, "scope") == 0) opt.reduce_policy = CF_RED_SCOPE;
      else { fprintf(stderr, "unknown reduction policy: %s\n", v); return 2; }
    } else if (strcmp(arg, "--reduce-interval") == 0) {
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      int rc = cf_need_value(argc, argv, &i, arg, &opt.reduce_interval);
      if (rc) return rc;
    } else if (strcmp(arg, "--reduce-increment") == 0) {
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      int rc = cf_need_value(argc, argv, &i, arg, &opt.reduce_increment);
      if (rc) return rc;
    } else if (strcmp(arg, "--restart") == 0) {
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      const char* v = argv[++i];
      if (strcmp(v, "geometric") == 0) opt.restart_policy = CF_RST_GEOMETRIC;
      else if (strcmp(v, "luby") == 0) opt.restart_policy = CF_RST_LUBY;
      else if (strcmp(v, "dynamic-lbd") == 0) opt.restart_policy = CF_RST_DYNAMIC_LBD;
      else { fprintf(stderr, "unknown restart policy: %s\n", v); return 2; }
    } else if (strcmp(arg, "--initial-polarity") == 0) {
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      const char* v = argv[++i];
      if (strcmp(v, "positive") == 0) opt.initial_polarity_positive = 1;
      else if (strcmp(v, "negative") == 0) opt.initial_polarity_positive = 0;
      else { fprintf(stderr, "unknown initial polarity: %s\n", v); return 2; }
    } else if (strcmp(arg, "--initial-phases") == 0) {
      const char* v;
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      /* Duplicate/empty handled after the loop check in main (baseline
       * throws at parse time; messages mirrored at use below). */
      v = argv[++i];
      if (initial_phases_path != NULL) {
        fprintf(stderr, "synsat: choose one initial-phases file\n");
        return 2;
      }
      if (v[0] == '\0') {
        fprintf(stderr, "synsat: --initial-phases needs a phases file\n");
        return 2;
      }
      initial_phases_path = v;
    } else if (strcmp(arg, "--proof") == 0) {
      /* main.cpp:1606-1609: duplicate/empty are parse errors. */
      const char* v;
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      if (proof_path != NULL) {
        fprintf(stderr, "synsat: choose one DRUP output\n");
        return 2;
      }
      v = argv[++i];
      if (v[0] == '\0') {
        fprintf(stderr, "synsat: %s needs an output path\n", arg);
        return 2;
      }
      proof_path = v;
    } else if (strcmp(arg, "--lrup") == 0 || strcmp(arg, "--lrup-binary") == 0) {
      /* main.cpp:1610-1614. */
      const char* v;
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      if (lrup_path != NULL) {
        fprintf(stderr, "choose one LRUP output\n");
        return 2;
      }
      v = argv[++i];
      if (v[0] == '\0') {
        fprintf(stderr, "synsat: %s needs an output path\n", arg);
        return 2;
      }
      lrup_path = v;
      lrup_binary = strcmp(arg, "--lrup-binary") == 0;
    } else if (strcmp(arg, "--xor-gauss") == 0) {
      /* main.cpp:1726 */
      xor_gauss = true;
    } else if (strcmp(arg, "--feature-transform") == 0) {
      /* main.cpp:1728 */
      feature_transform = true;
    } else if (strcmp(arg, "--binary-factor") == 0) {
      /* main.cpp:1730 */
      binary_factor = true;
    } else if (strcmp(arg, "--binary-factor-bound") == 0) {
      /* main.cpp:1732 (parse_u32): u32 range checked after cf_need_value. */
      uint64_t bound_value;
      int rc;
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      rc = cf_need_value(argc, argv, &i, arg, &bound_value);
      if (rc) return rc;
      if (bound_value > 0xFFFFFFFFull) {
        fprintf(stderr, "synsat: %s is out of range\n", arg);
        return 2;
      }
      binary_factor_bound = (long long)bound_value;
    } else if (strcmp(arg, "--binary-factor-gate") == 0) {
      /* main.cpp:1665-1672: percentage in [0,1000). Stored for
       * --print-config; the sequential branch does not gate on it
       * (cdcl applies the gate in the competitive binary-factor
       * lane only, competitive_search.cpp:3858). */
      const char* v;
      char* end = NULL;
      double gate_value;
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      v = argv[++i];
      gate_value = strtod(v, &end);
      if (end == v || *end != '\0' || !isfinite(gate_value) || gate_value < 0 ||
          gate_value >= 1000) {
        fprintf(stderr,
                "synsat: --binary-factor-gate requires a percentage in [0,1000)\n");
        return 2;
      }
      binary_factor_gate = gate_value;
    } else if (strcmp(arg, "--print-config") == 0) {
      print_config = true;
    } else if (strcmp(arg, "--diagnose") == 0) {
      diagnose = true;
    } else if (strcmp(arg, "--certified") == 0) {
      /* main.cpp:1643-1644 */
      certified = true;
    } else if (strcmp(arg, "--require-proof") == 0) {
      /* main.cpp:1645-1647: alias spelling sets certified and records
       * that the alias spelling was given (reporting only). */
      certified = true;
      require_proof = true;
    } else if (strcmp(arg, "--check-proof") == 0) {
      /* main.cpp:1654-1655 (also pre-scanned above); the standalone
       * dispatch runs after --diagnose handling below. This branch
       * precedes cf_is_deferred_flag in the chain. */
      check_proof = true;
    } else if (strcmp(arg, "--stats") == 0) {
      print_stats = true;
    } else if (strcmp(arg, "--stats-json") == 0 || strcmp(arg, "--stats=json") == 0) {
      print_stats_json = true;
      print_stats = true;
    } else if (strcmp(arg, "--phase-timing") == 0) {
      opt.phase_timing = 1;
    } else if (strcmp(arg, "--progress") == 0) {
      progress_override = 1;
    } else if (strcmp(arg, "--no-progress") == 0) {
      progress_override = 0;
    } else if (strcmp(arg, "--no-model") == 0) {
      no_model = true;
    } else if (strcmp(arg, "--no-modes") == 0) {
      opt.mode_switching = 0;
    } else if (strcmp(arg, "--modes") == 0 || strcmp(arg, "--modes-vsids") == 0) {
      opt.mode_switching = 1;
      opt.mode_focused_vmtf = 0;
      opt.mode_stable_only = 0;
    } else if (strcmp(arg, "--modes-vmtf") == 0) {
      opt.mode_switching = 1;
      opt.mode_focused_vmtf = 1;
      opt.mode_stable_only = 0;
    } else if (strcmp(arg, "--modes-stable") == 0) {
      opt.mode_switching = 1;
      opt.mode_stable_only = 1;
    } else if (strcmp(arg, "--rephase-kissat") == 0) {
      opt.rephase_kissat = 1;
    } else if (strcmp(arg, "--no-rephase-kissat") == 0) {
      opt.rephase_kissat = 0;
    } else if (strcmp(arg, "--clause-subsumption") == 0) {
      opt.clause_subsumption = 1;
    } else if (strcmp(arg, "--synthesis-branching") == 0) {
      opt.synthesis_branching = 1;
    } else if (strcmp(arg, "--binary-implication-simplification") == 0) {
      opt.binary_implication_simplification = 1;
    } else if (strcmp(arg, "--seed") == 0) {
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      int rc = cf_need_value(argc, argv, &i, arg, &opt.seed);
      if (rc) return rc;
    } else if (strcmp(arg, "--cold-restart-interval") == 0) {
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      int rc = cf_need_value(argc, argv, &i, arg, &opt.cold_restart_interval);
      if (rc) return rc;
    } else if (strcmp(arg, "--conflicts") == 0) {
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      int rc = cf_need_value(argc, argv, &i, arg, &opt.conflict_limit);
      if (rc) return rc;
    } else if (strcmp(arg, "--time-limit") == 0) {
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      const char* v = argv[++i];
      char* end = NULL;
      double seconds = strtod(v, &end);
      if (end == v || *end != '\0' || !isfinite(seconds) || seconds <= 0) {
        fprintf(stderr, "synsat: --time-limit needs a positive number of seconds\n");
        return 2;
      }
      time_limit = seconds;
    } else if (strcmp(arg, "--blocking-literals") == 0) {
      opt.blocking_literals = 1;
    } else if (strcmp(arg, "--no-blocking-literals") == 0) {
      opt.blocking_literals = 0;
    } else if (strcmp(arg, "--reuse-trail") == 0) {
      opt.trail_reuse = 1;
    } else if (strcmp(arg, "--no-arena-order") == 0) {
      opt.arena_watch_order = 0;
    } else if (strcmp(arg, "--vmtf") == 0) {
      opt.vmtf = 1;
    } else if (strcmp(arg, "--bump-reasons") == 0) {
      opt.reason_bumping = 1;
    } else if (strcmp(arg, "--shrink") == 0) {
      opt.clause_shrinking = 1;
    } else if (strcmp(arg, "--no-shrink") == 0) {
      opt.clause_shrinking = 0;
    } else if (strcmp(arg, "--no-binary-strengthen") == 0) {
      opt.binary_strengthening.max_size = 0;
    } else if (strcmp(arg, "--binary-strengthen") == 0) {
      opt.binary_strengthening.max_size = 0xFFFFFFFFu;
      opt.binary_strengthening.max_lbd = 0xFFFFFFFFu;
      opt.binary_strengthening.max_scans = 0xFFFFFFFFFFFFFFFFull;
    } else if (strcmp(arg, "--binary-strengthen-glucose") == 0) {
      opt.binary_strengthening.max_size = 30;
      opt.binary_strengthening.max_lbd = 6;
    } else if (strcmp(arg, "--binary-strengthen-size") == 0) {
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      uint64_t v;
      int rc = cf_need_value(argc, argv, &i, arg, &v);
      if (rc) return rc;
      if (v > 0xFFFFFFFFull) {
        fprintf(stderr, "synsat: %s is out of range\n", arg);
        return 2;
      }
      opt.binary_strengthening.max_size = (uint32_t)v;
    } else if (strcmp(arg, "--binary-strengthen-lbd") == 0) {
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      uint64_t v;
      int rc = cf_need_value(argc, argv, &i, arg, &v);
      if (rc) return rc;
      if (v > 0xFFFFFFFFull) {
        fprintf(stderr, "synsat: %s is out of range\n", arg);
        return 2;
      }
      opt.binary_strengthening.max_lbd = (uint32_t)v;
      if (opt.binary_strengthening.max_size == 0)
        opt.binary_strengthening.max_size = 0xFFFFFFFFu;
    } else if (strcmp(arg, "--binary-strengthen-budget") == 0) {
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      int rc = cf_need_value(argc, argv, &i, arg, &opt.binary_strengthening.max_scans);
      if (rc) return rc;
      if (opt.binary_strengthening.max_size == 0)
        opt.binary_strengthening.max_size = 0xFFFFFFFFu;
    } else if (strcmp(arg, "--strategy") == 0) {
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      const char* v = argv[++i];
      if (strcmp(v, "cdcl") == 0) {
        /* plain path, no-op (recorded for --print-config) */
      } else if (strcmp(v, "feature-transform") == 0) {
        /* main.cpp:1938: the sequential feature-transform specialist */
        feature_transform = true;
      } else if (strcmp(v, "binary-factor") == 0) {
        /* main.cpp:1940: the sequential binary-factor specialist */
        binary_factor = true;
      } else if (strcmp(v, "xor-gauss") == 0) {
        /* main.cpp:1942: the sequential xor-gauss specialist */
        xor_gauss = true;
      } else if (strcmp(v, "symmetry") == 0) {
        /* main.cpp:1936-1937: the sequential symmetry specialist */
        symmetry = true;
      } else if (strcmp(v, "competitive") == 0 || strcmp(v, "auto") == 0) {
        /* main.cpp:1920-1921: resolved by the post-parse strategy
         * block below (auto = competitive race + router shadow). */
      } else if (strcmp(v, "cubes") == 0) {
        /* main.cpp:1934-1935: resolved post-parse (default 8 workers
         * when --cubes was not given). */
      } else {
        fprintf(stderr, "unsupported in cfull prototype: --strategy %s\n", v);
        return 2;
      }
      strategy_arg = v;
    } else if (strcmp(arg, "--inprocess") == 0) {
      /* main.cpp:1810-1811: probe+vivify+subsume+eliminate (not
       * substitute, which has its own flag). */
      opt.inprocess.probe = 1;
      opt.inprocess.vivify = 1;
      opt.inprocess.subsume = 1;
      opt.inprocess.eliminate = 1;
    } else if (strcmp(arg, "--inprocess-interval") == 0) {
      int rc;
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      rc = cf_need_value(argc, argv, &i, arg, &opt.inprocess_interval);
      if (rc) return rc;
    } else if (strcmp(arg, "--inprocess-anytime") == 0) {
      opt.inprocess_anytime = 1;
    } else if (strcmp(arg, "--stall-inprocess") == 0) {
      opt.stall_inprocess = 1;
    } else if (strcmp(arg, "--probe") == 0) {
      opt.inprocess.probe = 1;
    } else if (strcmp(arg, "--vivify") == 0) {
      opt.inprocess.vivify = 1;
    } else if (strcmp(arg, "--subsume") == 0) {
      opt.inprocess.subsume = 1;
    } else if (strcmp(arg, "--eliminate") == 0) {
      opt.inprocess.eliminate = 1;
    } else if (strcmp(arg, "--eliminate-per-round") == 0) {
      int rc;
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      rc = cf_need_value(argc, argv, &i, arg, &opt.inprocess.eliminate_per_round);
      if (rc) return rc;
    } else if (strcmp(arg, "--substitute") == 0) {
      opt.inprocess.substitute = 1;
    } else if (strcmp(arg, "--no-probe") == 0) {
      opt.inprocess.probe = 0;
    } else if (strcmp(arg, "--no-vivify") == 0) {
      opt.inprocess.vivify = 0;
    } else if (strcmp(arg, "--no-subsume") == 0) {
      opt.inprocess.subsume = 0;
    } else if (strcmp(arg, "--no-eliminate") == 0) {
      opt.inprocess.eliminate = 0;
    } else if (strcmp(arg, "--no-substitute") == 0) {
      opt.inprocess.substitute = 0;
    } else if (strcmp(arg, "--symmetry") == 0) {
      /* main.cpp:1724 */
      symmetry = true;
    } else if (strcmp(arg, "--satsuma") == 0) {
      /* main.cpp:1734-1736 */
      const char* v;
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      v = argv[++i];
      if (v[0] == '\0') {
        fprintf(stderr, "synsat: --satsuma needs a path\n");
        return 2;
      }
      satsuma_path = v;
    } else if (strcmp(arg, "--kissat") == 0) {
      /* main.cpp:1737-1739 */
      const char* v;
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      v = argv[++i];
      if (v[0] == '\0') {
        fprintf(stderr, "synsat: --kissat needs a path\n");
        return 2;
      }
      kissat_path = v;
    } else if (strcmp(arg, "--kissat-wrapper") == 0) {
      /* main.cpp:1740-1741 */
      kissat_wrapper = true;
    } else if (strcmp(arg, "--large-id-engine") == 0) {
      /* Opt-in direct admission: strictly an explicit absolute engine
       * path; never a bare PATH name, never a relative path. */
      const char* v;
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      v = argv[++i];
      if (v[0] == '\0' || !cf_large_id_is_absolute(v)) {
        fprintf(stderr,
                "synsat: --large-id-engine requires an absolute engine path\n");
        return 2;
      }
      large_id_engine = v;
    } else if (strcmp(arg, "--exploratory-symmetry") == 0) {
      /* Opt-in exploratory symmetry: strictly an explicit absolute
       * helper path, never a bare PATH name or relative path. */
      const char* v;
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      v = argv[++i];
      if (v[0] == '\0' || !cf_large_id_is_absolute(v)) {
        fprintf(stderr,
                "synsat: --exploratory-symmetry requires an absolute helper path\n");
        return 2;
      }
      exploratory_symmetry = v;
    } else if (strcmp(arg, "--exploratory-report") == 0) {
      const char* v;
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      v = argv[++i];
      if (v[0] == '\0') {
        fprintf(stderr, "synsat: --exploratory-report needs an output path\n");
        return 2;
      }
      exploratory_report = v;
    } else if (strcmp(arg, "--symmetry-limit") == 0) {
      /* main.cpp:1742-1749 */
      const char* v;
      char* end = NULL;
      double seconds;
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      v = argv[++i];
      seconds = strtod(v, &end);
      if (end == v || *end != '\0' || !isfinite(seconds) || seconds <= 0) {
        fprintf(stderr, "synsat: --symmetry-limit needs a positive number of seconds\n");
        return 2;
      }
      symmetry_limit = seconds;
    } else if (strcmp(arg, "--dump-transformed-cnf") == 0) {
      /* main.cpp:1656-1659 */
      const char* v;
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      v = argv[++i];
      if (v[0] == '\0') {
        fprintf(stderr, "synsat: %s needs an output path\n", arg);
        return 2;
      }
      dump_transformed_cnf_path = v;
    } else if (strcmp(arg, "--specialists") == 0) {
      /* main.cpp:1750-1751 */
      comp_specialists = true;
    } else if (strcmp(arg, "--iterative-symmetry") == 0) {
      /* main.cpp:1752-1753 */
      comp_iterative = true;
    } else if (strcmp(arg, "--preprocess-race") == 0) {
      /* main.cpp:1754-1755 */
      comp_cascade = true;
    } else if (strcmp(arg, "--sharing-portfolio") == 0) {
      /* main.cpp:1756-1757 */
      comp_sharing = true;
    } else if (strcmp(arg, "--competitive") == 0) {
      /* main.cpp:1758-1763: {specialists, iterative, cascade, sharing}
       * + xor/feature/binary. The reset also preserves a
       * --competitive-threads seen so far via comp_threads_arg,
       * exactly as upstream. */
      comp_specialists = true;
      comp_iterative = true;
      comp_cascade = true;
      comp_sharing = true;
      comp_xor = true;
      comp_feature = true;
      comp_binary = true;
    } else if (strcmp(arg, "--competitive-threads") == 0) {
      /* main.cpp:1660-1664: parse_interval + <=1024 range. */
      uint64_t threads_value;
      int rc;
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      rc = cf_need_value(argc, argv, &i, arg, &threads_value);
      if (rc) return rc;
      if (threads_value > 1024) {
        fprintf(stderr, "synsat: %s is out of range\n", arg);
        return 2;
      }
      comp_threads_arg = (int)threads_value;
    } else if (strcmp(arg, "--cubes") == 0) {
      /* main.cpp:1764-1767: parse_interval + <=1024 range. */
      uint64_t workers_value;
      int rc;
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      rc = cf_need_value(argc, argv, &i, arg, &workers_value);
      if (rc) return rc;
      if (workers_value > 1024) {
        fprintf(stderr, "synsat: %s is out of range\n", arg);
        return 2;
      }
      cube_workers = (int)workers_value;
    } else if (strcmp(arg, "--cube-split-seconds") == 0) {
      /* main.cpp:1768-1774 */
      const char* v;
      char* end = NULL;
      double seconds;
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      v = argv[++i];
      errno = 0;
      seconds = strtod(v, &end);
      /* std::stod throws before the range check (main.cpp:1771-1773):
       * no conversion -> "invalid stod argument", ERANGE (over/under-
       * flow) -> "stod argument out of range", both via the catch. */
      if (end == v) {
        fprintf(stderr, "synsat: invalid stod argument\n");
        return 2;
      }
      if (errno == ERANGE) {
        fprintf(stderr, "synsat: stod argument out of range\n");
        return 2;
      }
      if (*end != '\0' || !isfinite(seconds) || seconds < 0.0) {
        fprintf(stderr,
                "synsat: --cube-split-seconds needs a nonnegative number\n");
        return 2;
      }
      cube_split_seconds = seconds;
    } else if (strcmp(arg, "--cube-depth") == 0) {
      /* main.cpp:1775-1778 (parse_u32 + 1..40) */
      uint64_t depth_value;
      int rc;
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      rc = cf_need_value(argc, argv, &i, arg, &depth_value);
      if (rc) return rc;
      if (depth_value > 0xFFFFFFFFull) {
        fprintf(stderr, "synsat: %s is out of range\n", arg);
        return 2;
      }
      if (depth_value < 1 || depth_value > 40) {
        fprintf(stderr, "synsat: --cube-depth needs 1..40\n");
        return 2;
      }
      cube_depth = (int)depth_value;
    } else if (strcmp(arg, "--cube-lookahead") == 0) {
      /* main.cpp:1779-1783 (parse_u32 + 1..1024) */
      uint64_t lookahead_value;
      int rc;
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      rc = cf_need_value(argc, argv, &i, arg, &lookahead_value);
      if (rc) return rc;
      if (lookahead_value > 0xFFFFFFFFull) {
        fprintf(stderr, "synsat: %s is out of range\n", arg);
        return 2;
      }
      if (lookahead_value < 1 || lookahead_value > 1024) {
        fprintf(stderr, "synsat: --cube-lookahead needs 1..1024\n");
        return 2;
      }
      cube_lookahead = (int)lookahead_value;
    } else if (strcmp(arg, "--cube-memory") == 0) {
      /* main.cpp:1784-1791: GB for the whole process; 0 = automatic. */
      const char* v;
      char* end = NULL;
      double gigabytes;
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      v = argv[++i];
      errno = 0;
      gigabytes = strtod(v, &end);
      /* std::stod throws first (main.cpp:1788), as above. */
      if (end == v) {
        fprintf(stderr, "synsat: invalid stod argument\n");
        return 2;
      }
      if (errno == ERANGE) {
        fprintf(stderr, "synsat: stod argument out of range\n");
        return 2;
      }
      if (*end != '\0' || !(gigabytes >= 0.0) || gigabytes > 1e6) {
        fprintf(stderr,
                "synsat: --cube-memory needs a nonnegative number of GB\n");
        return 2;
      }
      cube_memory_bytes = (uint64_t)(gigabytes * 1073741824.0);
    } else if (strcmp(arg, "--no-cube-share") == 0) {
      /* main.cpp:1792-1793 */
      cube_share = false;
    } else if (strcmp(arg, "--no-cube-root") == 0) {
      /* main.cpp:1794-1795 */
      cube_root_worker = false;
    } else if (strcmp(arg, "--cube-inprocess") == 0) {
      /* main.cpp:1796-1797 */
      cube_inprocess = true;
    } else if (strcmp(arg, "--cube-lrup") == 0) {
      /* main.cpp:1798-1801 */
      const char* v;
      if (i + 1 >= argc) { fprintf(stderr, "unknown option: %s\n", arg); return 2; }
      if (cube_lrup_path != NULL) {
        fprintf(stderr, "synsat: choose one cube LRUP output\n");
        return 2;
      }
      v = argv[++i];
      if (v[0] == '\0') {
        fprintf(stderr, "synsat: %s needs an output path\n", arg);
        return 2;
      }
      cube_lrup_path = v;
    } else if (strcmp(arg, "--router-shadow") == 0) {
      /* main.cpp:1673-1674 */
      router_shadow_flag = true;
    } else if (cf_is_deferred_flag(arg)) {
      fprintf(stderr, "unsupported in cfull prototype: %s\n", arg);
      return 2;
    } else if (strcmp(arg, "--version") == 0) {
      printf("synsat version %s git %s build %s\n", SYNSAT_PROJECT_VERSION,
             SYNSAT_GIT_HASH,
             SYNSAT_BUILD_TYPE[0] != '\0' ? SYNSAT_BUILD_TYPE : "unknown");
      return 0;
    } else if (strcmp(arg, "--help") == 0) {
      cf_print_help();
      return 0;
    } else if (arg[0] == '-' && arg[1] != '\0') {
      fprintf(stderr, "unknown option: %s\n", arg);
      return 2;
    } else if (input_path == NULL) {
      input_path = arg;
    } else if (check_proof && check_proof_path == NULL) {
      /* main.cpp:1880-1881: the second positional in --check-proof
       * mode is the proof file. */
      check_proof_path = arg;
    } else {
      fprintf(stderr, "only one input file is supported\n");
      return 2;
    }
  }

  if (exploratory_report != NULL && exploratory_symmetry == NULL) {
    fprintf(stderr, "synsat: --exploratory-report requires --exploratory-symmetry\n");
    return 2;
  }

  /* --diagnose dispatch (main.cpp:1892-1898), immediately after
   * parsing and before every other wiring step (plain-CDCL
   * requirements, --initial-phases reading, --print-config, proof
   * conflicts/fencing, strategy lanes): the scout ignores all
   * solving flags. --check-proof is the one refused combination
   * with its own message. Deferred families (--competitive*,
   * --cubes*, --cube-*, --inprocess*, --kissat*, --symmetry, ...)
   * already exited 2 during parsing above, so combining them with
   * --diagnose keeps that documented Phase 5/9-class exit-2 here
   * instead of upstream's scout-and-ignore. */
  if (diagnose) {
    if (check_proof) {
      fprintf(stderr, "--diagnose cannot be combined with --check-proof\n");
      return 2;
    }
    return cf_run_diagnose(input_path, print_stats_json);
  }

  /* --strategy / --router-shadow wiring (main.cpp:1900-1953, part-A
   * subset): auto = competitive race + router shadow ON; competitive
   * = same race with shadow OFF; cdcl clears the competitive fields.
   * Explicit specialist flags force the router off (upstream:
   * explicit_specialist covers cubes too, deferred here). Only the
   * shadow label exists: tiers are logged, never acted on. */
  bool any_competitive =
      comp_specialists || comp_iterative || comp_cascade || comp_sharing;
  if (strategy_arg != NULL) {
    if (strcmp(strategy_arg, "auto") == 0 ||
        strcmp(strategy_arg, "competitive") == 0) {
      comp_specialists = true;
      comp_iterative = true;
      comp_cascade = true;
      comp_sharing = true;
      comp_xor = true;
      comp_feature = true;
      comp_binary = true;
    } else if (strcmp(strategy_arg, "cdcl") == 0) {
      comp_specialists = false;
      comp_iterative = false;
      comp_cascade = false;
      comp_sharing = false;
      comp_xor = false;
      comp_feature = false;
      comp_binary = false;
    } else if (strcmp(strategy_arg, "cubes") == 0) {
      /* main.cpp:1934-1935 */
      if (cube_workers == 0) cube_workers = 8;
    }
    any_competitive =
        comp_specialists || comp_iterative || comp_cascade || comp_sharing;
  }
  {
    bool explicit_specialist =
        symmetry || xor_gauss || feature_transform || binary_factor ||
        cube_workers > 0;
    bool strategy_blocks_router =
        strategy_arg != NULL &&
        (strcmp(strategy_arg, "cdcl") == 0 ||
         strcmp(strategy_arg, "cubes") == 0 ||
         strcmp(strategy_arg, "symmetry") == 0 ||
         strcmp(strategy_arg, "feature-transform") == 0 ||
         strcmp(strategy_arg, "binary-factor") == 0 ||
         strcmp(strategy_arg, "xor-gauss") == 0);
    comp_router_shadow =
        (router_shadow_flag ||
         (strategy_arg != NULL && strcmp(strategy_arg, "auto") == 0)) &&
        !explicit_specialist && !strategy_blocks_router;
  }

  /* Auto external/detector lanes (main.cpp:1954-2087, Phase 11B):
   * a competitive race auto-requests the satsuma lane (unless killed
   * or explicit --symmetry), the three kissat lanes (independent kill
   * switches; seed value parsed from SYNSAT_KISSAT_SEED), the proof
   * preference, and the Farkas lane (default ON in competitive).
   * Banners print here (pre --print-config) exactly where upstream
   * prints the elimsub/bin-inprocess/farkas ones. */
  const bool competitive_race = any_competitive;
  const bool satsuma_lane_killed = cf_env_equals("SYNSAT_NO_SATSUMA_LANE", "1") ||
                                   cf_env_equals("SYNSAT_EXPERIMENT_NO_SATSUMA_LANE", "1");
  const bool auto_satsuma_lane =
      !symmetry && competitive_race && !satsuma_lane_killed;
  const bool kissat_lane_killed = cf_env_equals("SYNSAT_NO_KISSAT_LANE", "1") ||
                                  cf_env_equals("SYNSAT_EXPERIMENT_NO_KISSAT_LANE", "1");
  const bool auto_kissat_lane = competitive_race && !kissat_lane_killed;
  const bool kissat_proof_lane_killed =
      cf_env_equals("SYNSAT_NO_KISSAT_PROOF_LANE", "1") ||
      cf_env_equals("SYNSAT_EXPERIMENT_NO_KISSAT_PROOF_LANE", "1");
  const bool auto_kissat_proof_lane =
      competitive_race && !kissat_proof_lane_killed;
  const bool kissat_seed_lane_killed =
      cf_env_equals("SYNSAT_NO_KISSAT_SEED_LANE", "1") ||
      cf_env_equals("SYNSAT_EXPERIMENT_NO_KISSAT_SEED_LANE", "1");
  const char* kissat_seed_raw = getenv("SYNSAT_KISSAT_SEED");
  bool kissat_seed_valid = true;
  long long kissat_seed_env = 1;
  if (kissat_seed_raw != NULL && kissat_seed_raw[0] != '\0') {
    char* seed_end = NULL;
    long long parsed = strtoll(kissat_seed_raw, &seed_end, 10);
    if (seed_end == kissat_seed_raw || *seed_end != '\0' || parsed < 0 ||
        parsed > 2147483647LL) {
      kissat_seed_valid = false;
    } else {
      kissat_seed_env = parsed;
    }
  }
  const bool auto_kissat_seed_lane =
      competitive_race && !kissat_seed_lane_killed && kissat_seed_valid;
  const bool kissat_proof_preference_killed =
      cf_env_equals("SYNSAT_NO_KISSAT_PROOF_PREFERENCE", "1") ||
      cf_env_equals("SYNSAT_EXPERIMENT_NO_KISSAT_PROOF_PREFERENCE", "1");
  const bool farkas_lane_default =
      !cf_env_equals("SYNSAT_NO_FARKAS_LANE", "1");
  if (cf_env_equals("SYNSAT_EXPERIMENT_FACTOR_ELIM", "1"))
    fprintf(stderr,
            "c binary-factor-inprocess lane enabled "
            "(SYNSAT_EXPERIMENT_FACTOR_ELIM=1)\n");
  if (cf_env_equals("SYNSAT_EXPERIMENT_ELIMSUB_LANE", "1"))
    fprintf(stderr,
            "c elimsub-cdcl lane enabled (SYNSAT_EXPERIMENT_ELIMSUB_LANE=1)\n");
  if (farkas_lane_default && competitive_race)
    fprintf(stderr,
            "c farkas-lane enabled (competitive default; "
            "SYNSAT_NO_FARKAS_LANE=1 kills)\n");

  /* --check-proof standalone dispatch (main.cpp:2142-2301): runs
   * after --diagnose and before --print-config / proof-conflict /
   * fence wiring (upstream returns from the same point, so a
   * --print-config or --proof combination is parsed but inert in
   * this mode). Deferred flags already exited 2 at parse time. */
  if (check_proof) {
    return cf_run_check_proof(input_path, check_proof_path);
  }

  /* --kissat-wrapper slice budgets (main.cpp:2088-2101): env read
   * once, only when the wrapper is selected (after --diagnose, so a
   * diagnose run never consults these names, exactly as upstream);
   * a malformed value with the wrapper on is a usage error. */
  if (kissat_wrapper) {
    if (!cf_kwrap_parse_slice_env("SYNSAT_KWRAP_GF2_S", 1.0, &kwrap_gf2_slice)) {
      fprintf(stderr, "synsat: SYNSAT_KWRAP_GF2_S requires a nonnegative number of seconds\n");
      return 2;
    }
    if (!cf_kwrap_parse_slice_env("SYNSAT_KWRAP_SATSUMA_S", 0.5, &kwrap_satsuma_slice)) {
      fprintf(stderr, "synsat: SYNSAT_KWRAP_SATSUMA_S requires a nonnegative number of seconds\n");
      return 2;
    }
    if (!cf_kwrap_parse_slice_env("SYNSAT_KWRAP_FEATURE_S", 2.0, &kwrap_feature_slice)) {
      fprintf(stderr, "synsat: SYNSAT_KWRAP_FEATURE_S requires a nonnegative number of seconds\n");
      return 2;
    }
    if (!cf_kwrap_parse_gf2_proof_env(&kwrap_gf2_proof)) {
      fprintf(stderr, "synsat: SYNSAT_KWRAP_GF2_PROOF requires 0 or 1\n");
      return 2;
    }
  }

  /* Plain-CDCL requirements (main.cpp:2103-2113), checked on the raw
   * pre-fence binary_factor/feature_transform flags before the phases
   * file is read or --print-config runs: --conflicts and
   * --initial-phases refuse the sequential transforms outright (a
   * later proof fence does not rescue the combination in cdcl
   * either). */
  if (opt.conflict_limit != 0 &&
      (kissat_wrapper || symmetry || binary_factor || feature_transform ||
       xor_gauss || any_competitive || cube_workers > 0)) {
    fprintf(stderr, "synsat: --conflicts requires plain CDCL search\n");
    return 2;
  }
  if (initial_phases_path != NULL &&
      (kissat_wrapper || symmetry || binary_factor || feature_transform ||
       xor_gauss || any_competitive || cube_workers > 0 ||
       (strategy_arg != NULL && strcmp(strategy_arg, "cdcl") != 0))) {
    fprintf(stderr, "synsat: --initial-phases requires plain CDCL search\n");
    return 2;
  }

  /* --initial-phases: the plain-CDCL requirement is already enforced
   * (every non-plain flag exits 2 during parsing above); read the model
   * now, before --print-config (main.cpp:2114-2121 precedes :2303). */
  int8_t* initial_phases = NULL;
  size_t initial_phases_len = 0;
  if (initial_phases_path != NULL) {
    char* phases_error = NULL;
    if (!cf_read_initial_phases(initial_phases_path, &initial_phases, &initial_phases_len,
                                &phases_error)) {
      fprintf(stderr, "--initial-phases: %s: %s\n", initial_phases_path,
              phases_error != NULL ? phases_error : "cannot read file (E1)");
      free(phases_error);
      return 2;
    }
    free(phases_error);
  }

  if (print_config) {
    /* Transform-fence preview (main.cpp:2341-2350): a proof file
     * request or --certified fences the sequential transform off
     * (--cube-lrup stays deferred exit-2 in cfull, so it cannot
     * contribute here). */
    /* Upstream preview (main.cpp:2344-2346): the competitive
     * satsuma-lane shape of --symmetry is not fenced here (part A
     * refuses that combination after --print-config; the preview
     * still mirrors upstream). */
    /* Transform-fence preview (main.cpp:2341-2350): --cube-lrup
     * alone never fences (Phase 11b). */
    const bool transform_fence_preview =
        (proof_path != NULL || lrup_path != NULL || certified) &&
        cube_lrup_path == NULL;
    bool symmetry_preview =
        symmetry &&
        !(transform_fence_preview && !(comp_cascade || comp_sharing));
    const bool satsuma_lane_preview =
        ((symmetry && (comp_cascade || comp_sharing)) || auto_satsuma_lane) &&
        proof_path == NULL && lrup_path == NULL && !certified &&
        cube_lrup_path == NULL;
    const bool kissat_pref_preview = auto_kissat_lane &&
                                     auto_kissat_proof_lane &&
                                     !kissat_proof_preference_killed;
    bool feature_transform_preview =
        feature_transform && !transform_fence_preview;
    bool binary_factor_preview =
        binary_factor && !transform_fence_preview;
    cf_print_config(input_path, &opt, initial_phases_path, time_limit, print_stats,
                    print_stats_json, no_model, progress_override, strategy_arg, argv[0],
                    proof_path, lrup_path, lrup_binary, feature_transform_preview,
                    binary_factor_preview, xor_gauss, binary_factor_bound,
                    binary_factor_gate, diagnose, symmetry_preview, satsuma_path,
                    kissat_path, symmetry_limit, kissat_wrapper, kwrap_gf2_slice,
                    kwrap_gf2_proof, kwrap_satsuma_slice, kwrap_feature_slice,
                    dump_transformed_cnf_path, certified, require_proof,
                    any_competitive, comp_specialists, comp_iterative,
                    comp_cascade, comp_sharing, comp_xor, comp_feature,
                    comp_binary, satsuma_lane_preview, auto_kissat_lane,
                    auto_kissat_proof_lane, auto_kissat_seed_lane,
                    kissat_pref_preview, comp_threads_arg, comp_router_shadow,
                    cube_workers, cube_split_seconds, cube_depth,
                    cube_lookahead, cube_memory_bytes, cube_share,
                    cube_root_worker, cube_inprocess, cube_lrup_path);
    free(initial_phases);
    return 0;
  }

  /* Proof-kind conflict (main.cpp:2524-2527), after --print-config as
   * in cdcl. The refusals cdcl checks here against --cubes /
   * --competitive / --symmetry / --feature-transform /
   * --kissat-wrapper are unreachable in cfull (deferred exit-2 at
   * parse time above). --shrink, --clause-subsumption,
   * --binary-implication-simplification and the binary-strengthen
   * gates are recordable in cfull and compose with both proof
   * kinds, mirroring cdcl. */
  if (proof_path != NULL && lrup_path != NULL) {
    fprintf(stderr, "choose either --proof or --lrup/--lrup-binary\n");
    free(initial_phases);
    return 2;
  }

  /* Competitive + explicit sequential transforms (main.cpp:2529-2535):
   * --competitive already runs them as lanes; the explicit sequential
   * flags are refused (a proof fence does not rescue the combination). */
  if (any_competitive && (xor_gauss || feature_transform || binary_factor)) {
    fprintf(stderr,
            "--competitive already runs --xor-gauss/--feature-transform/"
            "--binary-factor as lanes; drop the explicit sequential flag(s)\n");
    free(initial_phases);
    return 2;
  }

  /* Cube fences (main.cpp:2528-2549; Phase 11b): cubes refuse the
   * competitive strategies outright, --proof/--lrup never combine
   * with cubes (cube-LRUP is the certificate), and --cube-lrup
   * needs --cubes. `use_cubes` is mutable: --certified may fence
   * cubes off below, exactly as upstream. */
  bool use_cubes = cube_workers > 0;
  if (use_cubes && any_competitive) {
    fprintf(stderr, "choose either --cubes or the competitive strategies\n");
    free(initial_phases);
    return 2;
  }
  if (use_cubes && (proof_path != NULL || lrup_path != NULL)) {
    fprintf(stderr,
            "--cubes certifies UNSAT with --cube-lrup FILE, not --proof/--lrup\n");
    free(initial_phases);
    return 2;
  }
  if (cube_lrup_path != NULL && !use_cubes) {
    fprintf(stderr, "--cube-lrup needs --cubes N\n");
    free(initial_phases);
    return 2;
  }

  /* --symmetry with a cascade/sharing race is the satsuma-LANE shape
   * upstream (Phase 11B): the sequential rewrite below is skipped and
   * the lane wiring further down hands the resolved satsuma path to
   * the race (proof-ineligible; proof options disable the lane). */

  /* --kissat-wrapper fencing (main.cpp:2551-2585): sequential
   * one-core mode; competing selectors refused up front. The
   * competitive/cubes disjuncts stay deferred exit-2 at parse time
   * in cfull; strategy_arg covers the accepted strategy values
   * (upstream refuses any non-empty --strategy with the wrapper). */
  if (kissat_wrapper && (any_competitive || strategy_arg != NULL)) {
    fprintf(stderr,
            "--kissat-wrapper is a sequential one-core mode; drop "
            "--competitive/--specialists/--preprocess-race/"
            "--sharing-portfolio/--iterative-symmetry/--strategy\n");
    free(initial_phases);
    return 2;
  }
  if (kissat_wrapper && use_cubes) {
    /* main.cpp:2571-2573 */
    fprintf(stderr, "--kissat-wrapper uses the sequential solver; drop --cubes\n");
    free(initial_phases);
    return 2;
  }
  if (kissat_wrapper && (symmetry || xor_gauss || feature_transform || binary_factor)) {
    fprintf(stderr,
            "--kissat-wrapper runs its slices internally; drop the explicit "
            "--symmetry/--xor-gauss/--feature-transform/--binary-factor flag(s)\n");
    free(initial_phases);
    return 2;
  }
  if (kissat_wrapper && proof_path != NULL) {
    fprintf(stderr,
            "--kissat-wrapper supports only LRUP proofs (slice-A prim/super "
            "builders, as for --xor-gauss); drop --proof (use --lrup/"
            "--lrup-binary/--certified)\n");
    free(initial_phases);
    return 2;
  }

  /* --xor-gauss proof refusal (main.cpp:2595-2600), before the
   * transform-conflict refusals and fencing: a prim-affine
   * refutation is certified by an LRUP resolution proof and a
   * super-only one by a DEFINE+GAUSS text certificate, so
   * --lrup/--lrup-binary are allowed while --proof (DRUP) and
   * --cube-lrup refuse (Phase 11b). */
  if (xor_gauss && (proof_path != NULL || cube_lrup_path != NULL)) {
    fprintf(stderr,
            "--xor-gauss supports only LRUP proofs (prim-affine, or "
            "super DEFINE+GAUSS with --lrup); drop --proof/--cube-lrup "
            "(use --lrup/--lrup-binary)\n");
    free(initial_phases);
    return 2;
  }
  if (xor_gauss && use_cubes) {
    /* main.cpp:2601-2603 */
    fprintf(stderr, "--xor-gauss uses the sequential solver; drop --cubes\n");
    free(initial_phases);
    return 2;
  }

  /* Transform-conflict refusals (main.cpp:2649-2656), after
   * --print-config, the proof-kind conflict and the xor proof
   * refusal but before fencing: the sequential rewrites are never
   * chained in these combinations, and a proof fence does not
   * rescue them. (--xor-gauss + --feature-transform is NOT refused:
   * xor runs first, feature second if consistent, main.cpp:3857ff.)
   * The --cube-lrup/--cubes refusals interleaved below are
   * main.cpp:2612-2644 (Phase 11b). */
  if (feature_transform && cube_lrup_path != NULL) {
    fprintf(stderr,
            "--feature-transform is unverified (the transformed CNF has no proof "
            "against the original clauses); drop --cube-lrup (use --proof/"
            "--lrup/--lrup-binary, which fence the transform off)\n");
    free(initial_phases);
    return 2;
  }
  if (feature_transform && use_cubes) {
    fprintf(stderr,
            "--feature-transform uses the sequential solver; drop --cubes\n");
    free(initial_phases);
    return 2;
  }
  if (feature_transform && symmetry) {
    fprintf(stderr,
            "--feature-transform and --symmetry both rewrite the "
            "formula; choose one\n");
    free(initial_phases);
    return 2;
  }
  if (binary_factor && cube_lrup_path != NULL) {
    fprintf(stderr,
            "--binary-factor is unverified (the transformed CNF has no proof "
            "against the original clauses); drop --cube-lrup (use --proof/"
            "--lrup/--lrup-binary, which fence the transform off)\n");
    free(initial_phases);
    return 2;
  }
  if (binary_factor && use_cubes) {
    fprintf(stderr,
            "--binary-factor uses the sequential solver; drop --cubes\n");
    free(initial_phases);
    return 2;
  }
  if (binary_factor && symmetry) {
    fprintf(stderr,
            "--binary-factor and --symmetry both rewrite the "
            "formula; choose one\n");
    free(initial_phases);
    return 2;
  }
  if (binary_factor && xor_gauss) {
    fprintf(stderr,
            "--binary-factor and --xor-gauss both rewrite the "
            "formula; choose one\n");
    free(initial_phases);
    return 2;
  }
  if (binary_factor && feature_transform) {
    fprintf(stderr,
            "--binary-factor and --feature-transform both rewrite the "
            "formula; choose one\n");
    free(initial_phases);
    return 2;
  }

  /* Proof-backed fencing (main.cpp:2658-2694): --feature-transform
   * and --binary-factor are unverified sequential transforms, so a
   * --proof/--lrup/--lrup-binary request OR --certified fences each
   * off and proof-solves the original CNF instead of refusing (the
   * stderr prefix is "c certified: " under --certified, else
   * "c proof-backed: "). --xor-gauss is deliberately NOT fenced
   * (its builders self-certify; the --proof refusal above is its
   * only proof fence), so with both --xor-gauss and
   * --feature-transform under --lrup/--certified the feature stage
   * is fenced while the xor stage still runs. (--cube-lrup alone
   * never fences: fence_sequential_transforms requires it empty,
   * main.cpp:2674-2676; the cube-lrup transform combinations were
   * refused above.) --shrink on/off does not interact: it applies
   * inside whichever solver runs, exactly as in cdcl. */
  {
    const char* fence_prefix = certified ? "c certified: " : "c proof-backed: ";
    const bool fence_sequential =
        (proof_path != NULL || lrup_path != NULL || certified) &&
        cube_lrup_path == NULL;
    if (feature_transform && fence_sequential) {
      feature_transform = false;
      fprintf(stderr,
              "%s--feature-transform fenced off (no proof "
              "against the original clauses); solving with proof-recording CDCL\n",
              fence_prefix);
    }
    if (binary_factor && fence_sequential) {
      binary_factor = false;
      fprintf(stderr,
              "%s--binary-factor fenced off (no proof "
              "against the original clauses); solving with proof-recording CDCL\n",
              fence_prefix);
    }
    /* Sequential --symmetry fence (main.cpp:2689-2693): the satsuma
     * rewrite adds clauses with no proof against the original, so a
     * proof request or --certified fences the sequential shape off.
     * The competitive satsuma-lane shape (cascade/sharing race) is
     * not fenced here; the lane itself is disabled by proof options
     * at wiring time below. */
    if (symmetry && !(comp_cascade || comp_sharing) && fence_sequential) {
      symmetry = false;
      fprintf(stderr,
              "%s--symmetry (sequential) fenced off (no proof "
              "against the original clauses); solving with proof-recording CDCL\n",
              fence_prefix);
    }
  }
  if (certified && use_cubes && cube_lrup_path == NULL) {
    /* main.cpp:2695-2700: cubes without a checkable certificate are
     * fenced off under --certified; the sequential proof-recording
     * solve on the original CNF replaces them. */
    cube_workers = 0;
    use_cubes = false;
    fprintf(stderr,
            "c certified: --cubes without --cube-lrup fenced off "
            "(no checkable certificate); solving with proof-recording CDCL\n");
  }

  /* Sequential --symmetry (main.cpp:2743-2859): run satsuma fix on
   * the input file and solve its output instead. A proof request
   * already fenced the sequential shape off above; --cube-lrup
   * (deferred exit-2 at parse) is the only remaining upstream
   * refusal here and is unreachable in cfull. The competitive
   * satsuma-lane shape is Phase 11. Time accounted exactly as
   * upstream: the limit is reduced by the helper's wall seconds and
   * `started` (below) begins after the helper returns. */
  bool symmetry_applied = false;
  bool symmetry_refuted = false;
  bool dump_transformed_written = false;
  CfSatsumaFixResult symmetry_run;
  char satsuma_resolved_path_buf[1024] = "";
  cf_satsuma_fix_result_init(&symmetry_run);
  /* Competitive satsuma-lane shape (main.cpp:2771-2781): with a
   * cascade/sharing race, --symmetry (and the auto lane) run as a
   * concurrent lane instead of preprocessing sequentially. */
  const bool satsuma_as_lane =
      (symmetry && (comp_cascade || comp_sharing)) || auto_satsuma_lane;
  if (symmetry && !satsuma_as_lane) {
    if (cube_lrup_path != NULL) {
      /* main.cpp:2805-2810 (the only refusal reaching here). */
      fprintf(stderr,
              "--symmetry is unverified (symmetry-breaking clauses have no RUP proof); "
              "drop --cube-lrup (use --proof/--lrup/--lrup-binary, which fence "
              "--symmetry off)\n");
      free(initial_phases);
      return 2;
    }
    if (input_path == NULL) {
      fprintf(stderr, "--symmetry needs an input file\n");
      free(initial_phases);
      return 2;
    }
    {
      bool satsuma_resolved = cf_resolve_satsuma(
          satsuma_path, argv[0], satsuma_resolved_path_buf,
          sizeof(satsuma_resolved_path_buf));
      double symmetry_run_limit =
          symmetry_limit > 0
              ? symmetry_limit
              : time_limit > 0 ? (time_limit / 4 < 30.0 ? time_limit / 4 : 30.0) : 0;
      const char* why;
      cf_run_satsuma_fix(satsuma_resolved_path_buf, satsuma_resolved, input_path,
                         symmetry_run_limit, "synsat-symmetry-", &symmetry_run);
      symmetry_applied = cf_satsuma_fix_applied(&symmetry_run);
      symmetry_refuted = symmetry_applied && symmetry_run.refuted;
      why = cf_satsuma_fix_why(&symmetry_run);
      if (symmetry_applied) {
        snprintf(g_cf_symmetry_temp_path, sizeof(g_cf_symmetry_temp_path), "%s",
                 symmetry_run.output_path);
        cf_register_temp_cleanup();
        if (dump_transformed_cnf_path != NULL) {
          char dump_err[9000];
          int dump_rc = cf_dump_transformed_file(
              dump_transformed_cnf_path, input_path, symmetry_run.output_path,
              dump_err, sizeof(dump_err));
          if (dump_rc != CF_DUMP_OK) {
            fprintf(stderr, "synsat: %s\n", dump_err);
            free(initial_phases);
            return 2;
          }
          dump_transformed_written = true;
        }
      }
      fprintf(stderr, "c symmetry satsuma %s seconds %g%s%s%s\n",
              satsuma_resolved_path_buf, symmetry_run.seconds,
              symmetry_applied ? " applied" : " not applied: ",
              symmetry_applied ? "" : why, symmetry_refuted ? " refuted" : "");
      if (time_limit > 0) {
        double remaining_s = time_limit - symmetry_run.seconds;
        time_limit = remaining_s < 0.001 ? 0.001 : remaining_s;
      }
    }
  }

  /* Step-1 retain banners (main.cpp:2905-2911): printed on every
   * text-proof run (the competitive retain wiring they announce is
   * Phase 11; the banner lines themselves are unconditional there).
   * --cube-lrup participation stays deferred exit-2 in cfull. */
  if (!lrup_binary && (proof_path != NULL || lrup_path != NULL) &&
      cube_lrup_path == NULL &&
      !cf_env_equals("SYNSAT_NO_FARKAS_CERT_RETAIN", "1")) {
    fprintf(stderr,
            "c farkas-cert retain enabled (text proof file requested; "
            "SYNSAT_NO_FARKAS_CERT_RETAIN=1 kills)\n");
  }
  if (lrup_path != NULL && !cf_env_equals("SYNSAT_NO_GF2_PROOF_RETAIN", "1")) {
    fprintf(stderr,
            "c gf2-proof retain enabled (--lrup requested; "
            "SYNSAT_NO_GF2_PROOF_RETAIN=1 kills)\n");
  }
  if (cf_env_equals("SYNSAT_EXPERIMENT_COMBO_LANE", "1"))
    fprintf(stderr,
            "c combo-lane enabled (SYNSAT_EXPERIMENT_COMBO_LANE=1): "
            "preprocessed-cdcl lane = FLAG-ABL combo (modes-vmtf "
            "reuse-trail bump-reasons inprocess substitute)\n");

  /* Satsuma/kissat lane wiring (main.cpp:2916-3056, Phase 11B):
   * resolve helpers once (satsuma beside-exe/$SYNSAT_SATSUMA/PATH;
   * kissat likewise), emit deterministic bogus-path diagnostics and
   * the requested/disabled banners. The competitive branch below
   * consumes satsuma_lane_wired/kissat_*_wired. */
  const bool proof_backed_required_w =
      proof_path != NULL || lrup_path != NULL || certified ||
      cube_lrup_path != NULL;
  char satsuma_lane_path_buf[1024] = "";
  bool satsuma_lane_wired = false;
  char kissat_lane_path_buf[1024] = "";
  bool kissat_lane_wired = false, kissat_proof_lane_wired = false,
       kissat_seed_lane_wired = false;
  if (satsuma_as_lane) {
    const bool satsuma_resolved = cf_resolve_satsuma(
        satsuma_path, argv[0], satsuma_lane_path_buf,
        sizeof(satsuma_lane_path_buf));
    satsuma_lane_wired = satsuma_resolved && !proof_backed_required_w;
    if (satsuma_resolved &&
        strpbrk(satsuma_lane_path_buf, "/\\") != NULL &&
        !cf_path_exists(satsuma_lane_path_buf))
      fprintf(stderr, "c satsuma-lane error: satsuma path does not exist: %s\n",
              satsuma_lane_path_buf);
    fprintf(stderr, "c satsuma-lane %s satsuma %s%s\n",
            satsuma_lane_wired
                ? "requested (admission pending: small_formula + thread "
                  "budget in competitive_search)"
                : (proof_path != NULL || lrup_path != NULL ||
                   cube_lrup_path != NULL)
                      ? "disabled (proof requested)"
                      : certified ? "disabled (certified)"
                                  : "disabled (satsuma not resolved)",
            satsuma_lane_path_buf,
            satsuma_resolved
                ? ""
                : " (not found (searched beside exe, $SYNSAT_SATSUMA, PATH))");
  }
  if (auto_kissat_lane || auto_kissat_proof_lane || auto_kissat_seed_lane) {
    const bool kissat_resolved = cf_resolve_kissat(
        kissat_path, argv[0], kissat_lane_path_buf,
        sizeof(kissat_lane_path_buf));
    kissat_lane_wired = auto_kissat_lane && kissat_resolved;
    kissat_proof_lane_wired = auto_kissat_proof_lane && kissat_resolved;
    kissat_seed_lane_wired = auto_kissat_seed_lane && kissat_resolved;
    if (kissat_resolved && strpbrk(kissat_lane_path_buf, "/\\") != NULL &&
        !cf_path_exists(kissat_lane_path_buf))
      fprintf(stderr, "c kissat-lane error: kissat path does not exist: %s\n",
              kissat_lane_path_buf);
    if (auto_kissat_lane)
      fprintf(stderr, "c kissat-lane %s kissat %s%s\n",
              kissat_lane_wired
                  ? "requested (admission pending: thread budget in "
                    "competitive_search)"
                  : "disabled (kissat not resolved)",
              kissat_lane_path_buf,
              kissat_resolved
                  ? ""
                  : " (not found (searched beside exe, $SYNSAT_KISSAT, PATH))");
    if (auto_kissat_proof_lane)
      fprintf(stderr, "c kissat-proof-lane %s kissat %s%s\n",
              kissat_proof_lane_wired
                  ? "requested (admission pending: thread budget in "
                    "competitive_search)"
                  : "disabled (kissat not resolved)",
              kissat_lane_path_buf,
              kissat_resolved
                  ? ""
                  : " (not found (searched beside exe, $SYNSAT_KISSAT, PATH))");
    if (auto_kissat_seed_lane)
      fprintf(stderr, "c kissat-seed-lane %s kissat %s seed %lld%s\n",
              kissat_seed_lane_wired
                  ? "requested (admission pending: thread budget in "
                    "competitive_search)"
                  : "disabled (kissat not resolved)",
              kissat_lane_path_buf, kissat_seed_env,
              kissat_resolved
                  ? ""
                  : " (not found (searched beside exe, $SYNSAT_KISSAT, PATH))");
  }
  if (competitive_race && kissat_lane_killed)
    fprintf(stderr, "c kissat-lane disabled (SYNSAT_NO_KISSAT_LANE=1)\n");
  if (competitive_race && kissat_proof_lane_killed)
    fprintf(stderr, "c kissat-proof-lane disabled (SYNSAT_NO_KISSAT_PROOF_LANE=1)\n");
  if (competitive_race && kissat_seed_lane_killed)
    fprintf(stderr, "c kissat-seed-lane disabled (SYNSAT_NO_KISSAT_SEED_LANE=1)\n");
  else if (competitive_race && !kissat_seed_valid)
    fprintf(stderr,
            "c kissat-seed-lane disabled (invalid SYNSAT_KISSAT_SEED '%s': "
            "expected an integer in [0, 2147483647])\n",
            kissat_seed_raw != NULL ? kissat_seed_raw : "");
  if (competitive_race && kissat_proof_preference_killed)
    fprintf(stderr,
            "c kissat-proof-preference disabled "
            "(SYNSAT_NO_KISSAT_PROOF_PREFERENCE=1)\n");

  uint64_t started_ns = cf_now_ns();

  /* configure: first-phase conflicts for VSIDS-focused variant (main.cpp) */
  if (opt.mode_switching && !opt.mode_focused_vmtf) opt.first_mode_phase_conflicts = 5000;

  CfSolver* solver = cf_new();
  if (solver == NULL) {
    fprintf(stderr, "synsat: out of memory\n");
    free(initial_phases);
    return 2;
  }
  CfStatus configure_status = cf_configure(solver, &opt);
  if (configure_status != CF_OK || solver->terminal_error) {
    /* Configure-time OOM (e.g. CF_RED_SCOPE metadata grow inside
     * cf_set_reduce_policy, or the subsumption rebuild inside
     * cf_set_clause_subsumption): cf_configure returns CF_OOM for both,
     * and the sticky terminal_error check covers any future setter.
     * Baseline throws inside configure() (main.cpp:3121) and its
     * top-level catch exits 2. Without this check, parsing would fail
     * later via cf_on_header/cf_on_clause and misreport 'invalid or
     * incomplete DIMACS CNF input'. Exit before the watchdog/input are
     * opened; the OOM bytes match the cf_new-failure and post-solve
     * sites below. Single unified branch: exactly one message. */
    fprintf(stderr, "synsat: out of memory\n");
    cf_free(solver);
    free(initial_phases);
    return 2;
  }
  if (initial_phases_len > 0) {
    /* main.cpp:3117 configure() applies the pending phases. */
    if (cf_set_initial_phases(solver, initial_phases, initial_phases_len) != CF_OK) {
      fprintf(stderr, "synsat: out of memory\n");
      cf_free(solver);
      free(initial_phases);
      return 2;
    }
  }

  /* Proof recording setup (main.cpp configure_proof, :3157-3172),
   * before any clause is added: LRUP is pre-clause only, DRUP refuses
   * an incomplete log (impossible on this fresh solver), and proof
   * timing is enabled whenever recording is. Under --certified with
   * no proof file, internal DRUP recording is enabled and never
   * written out (upstream :3159-3164: set_proof_enabled is on when
   * no LRUP file was requested and a DRUP file or --certified is
   * present), so the verdict tier can be proof-backed file-lessly. */
  bool proof_recording_enabled =
      proof_path != NULL || lrup_path != NULL || certified;
  const char* proof_output_path = proof_path != NULL ? proof_path : lrup_path;
  if (lrup_path != NULL) {
    CfStatus pst = cf_enable_lrup(solver);
    if (pst != CF_OK) {
      fprintf(stderr, "synsat: %s\n",
              pst == CF_OOM ? "out of memory"
                            : "enable LRUP before adding clauses, without DRUP");
      cf_free(solver);
      free(initial_phases);
      return 2;
    }
  } else if (proof_path != NULL || certified) {
    if (cf_set_proof_enabled(solver, true) != CF_OK) {
      fprintf(stderr,
              "synsat: cannot enable DRUP after learning or inprocessing "
              "without a complete proof log\n");
      cf_free(solver);
      free(initial_phases);
      return 2;
    }
  }
  cf_set_proof_timing(solver, proof_recording_enabled);

  /* Open input by magic bytes (decompress.cpp open_cnf_file parity):
   * plain passthrough, gzip inflated to an exclusive-create temp file,
   * .xz rejected with the baseline remedy. Errors are the baseline's
   * one-line diagnostics, printed verbatim, exit 2. */
  FILE* input = stdin;
  CfCnfInput cnf_input;
  FILE* symmetry_solved_file = NULL;
  memset(&cnf_input, 0, sizeof(cnf_input));
  if (symmetry_applied) {
    /* solve_path is the satsuma temp output (main.cpp:3061 opens
     * solve_path, not input_path); the original is re-read on demand
     * for ids / model projection / telemetry. */
#if defined(_WIN32)
    if (fopen_s(&symmetry_solved_file, symmetry_run.output_path, "rb") != 0)
      symmetry_solved_file = NULL;
#else
    symmetry_solved_file = fopen(symmetry_run.output_path, "rb");
#endif
    if (symmetry_solved_file == NULL) {
      fprintf(stderr, "invalid or incomplete DIMACS CNF input\n");
      cf_free(solver);
      free(initial_phases);
      return 2;
    }
    input = symmetry_solved_file;
  } else if (input_path == NULL) {
    setvbuf(stdin, NULL, _IOFBF, 256 * 1024);
    if (large_id_engine != NULL || exploratory_symmetry != NULL) {
      /* Stream-copy stdin verbatim to an exclusive temp file before the
       * header probe so the external engine sees the exact original bytes. */
      FILE* saved = NULL;
      char chunk[65536];
      size_t got;
      char* stdin_temp_path =
          large_id_engine != NULL ? g_cf_largeid_input_temp_path
                                  : g_cf_exploratory_input_temp_path;
      const char* stdin_temp_prefix =
          large_id_engine != NULL ? "synsat_largeid_in_" : "synsat_exploratory_in_";
      if (!cf_create_exclusive_temp_file(stdin_temp_prefix, ".cnf", stdin_temp_path,
                                         large_id_engine != NULL
                                             ? sizeof(g_cf_largeid_input_temp_path)
                                             : sizeof(g_cf_exploratory_input_temp_path),
                                         &saved)) {
        fprintf(stderr, "synsat: cannot create temporary file for stdin\n");
        cf_free(solver);
        free(initial_phases);
        return 2;
      }
      cf_register_temp_cleanup();
      while ((got = fread(chunk, 1, sizeof(chunk), stdin)) > 0) {
        if (fwrite(chunk, 1, got, saved) != got) {
          fclose(saved);
          fprintf(stderr, "synsat: cannot copy stdin to temporary file\n");
          cf_free(solver);
          free(initial_phases);
          return 2;
        }
      }
      if (ferror(stdin) || fclose(saved) != 0) {
        fprintf(stderr, "synsat: cannot copy stdin to temporary file\n");
        cf_free(solver);
        free(initial_phases);
        return 2;
      }
#if defined(_WIN32)
      if (fopen_s(&cnf_input.file, stdin_temp_path, "rb") != 0)
        cnf_input.file = NULL;
#else
      cnf_input.file = fopen(stdin_temp_path, "rb");
#endif
      if (cnf_input.file == NULL) {
        fprintf(stderr, "synsat: cannot reopen stdin temporary file\n");
        cf_free(solver);
        free(initial_phases);
        return 2;
      }
      cnf_input.is_temporary = false;
      cnf_input.temp_path[0] = '\0';
      input = cnf_input.file;
      admission_cnf_path = stdin_temp_path;
    }
  } else {
    char input_error[4096];
    if (!cf_open_cnf_input(input_path, &cnf_input, input_error, sizeof(input_error))) {
      fprintf(stderr, "%s\n", input_error);
      cf_free(solver);
      free(initial_phases);
      return 2;
    }
    input = cnf_input.file;
    /* No second setvbuf here: cf_open_cnf_input already set the buffer
     * before its magic peek; setvbuf after I/O is undefined (and broke
     * plain-file parsing under MSVC). cf_dimacs buffers 1 MiB itself. */
  }

  /* Proof-output overwrite guard (main.cpp:3060,3067-3071): after the
   * input opened successfully (an open failure exits above with the
   * upstream cannot-open line, matching upstream precedence) and
   * before any solving or proof emission, refuse a proof output path
   * that already exists and denotes the same file as the input CNF
   * (identical spelling, ./-style respellings, symlinks, hardlinks).
   * Upstream throws std::invalid_argument and its top-level catch
   * prints "synsat: ..." with exit 2; the input bytes are untouched.
   * output_path is lrup_path when set, else proof_path (the same
   * selection as upstream) -- --lrup-binary shares lrup_path. Stdin
   * input (input_path NULL) needs no guard, exactly as upstream.
   * --check-proof/--diagnose/--print-config already returned above,
   * so their inert --proof combinations never reach this guard,
   * matching upstream dispatch order. The identity check itself is
   * cf_dump_guard_overwrite (the --dump-transformed-cnf guard):
   * Windows GetFileInformationByHandle volume+index (UCRT st_ino is
   * 0 for every file), POSIX stat dev+inode, plus a canonical-path
   * fallback -- both paths must exist, as upstream's
   * exists()+equivalent() requires. */
  if (proof_output_path != NULL && input_path != NULL) {
    char guard_err[256] = "";
    if (cf_dump_guard_overwrite(input_path, proof_output_path, guard_err,
                                sizeof(guard_err)) == CF_DUMP_GUARD) {
      fprintf(stderr, "synsat: proof output would overwrite the input CNF\n");
      cf_close_cnf_input(&cnf_input);
      cf_free(solver);
      free(initial_phases);
      return 2;
    }
  }

  /* Cube-LRUP overwrite guard (main.cpp:3072-3074): the package
   * output must not truncate the input CNF. */
  if (cube_lrup_path != NULL && input_path != NULL) {
    char guard_err[256] = "";
    if (cf_dump_guard_overwrite(input_path, cube_lrup_path, guard_err,
                                sizeof(guard_err)) == CF_DUMP_GUARD) {
      fprintf(stderr,
              "synsat: cube LRUP output would overwrite the input CNF\n");
      if (input_path != NULL) cf_close_cnf_input(&cnf_input);
      cf_free(solver);
      free(initial_phases);
      return 2;
    }
  }

  /* watchdog */
  CfWatchdog watchdog;
  watchdog.solver = solver;
#if defined(_WIN32)
  watchdog.stop = 0; /* initialized before thread creation */
#else
  atomic_init(&watchdog.stop, false);
#endif
  /* Saturating clamp before the unsigned cast: time_limit is finite
   * (parse rejects non-finite) but unbounded above, and casting an
   * out-of-range double to unsigned long long is UB. INT_MAX ms
   * (~24.8 days) is indistinguishable from unbounded for any run. */
  watchdog.sleep_ms = 0;
  if (time_limit > 0) {
    double ms = time_limit * 1000.0;
    watchdog.sleep_ms =
        ms >= (double)INT_MAX ? (unsigned long long)INT_MAX : (unsigned long long)ms;
    /* Sub-ms limits (e.g. 0.0005 -> 0 ms): truncating to 0 would make the
     * watchdog interrupt before parsing starts. Baseline waits a true
     * duration<double>(time_limit) (main.cpp:3274); clamp to the closest
     * representable 1 ms (overshoot <= 1 ms vs the requested limit). */
    if (watchdog.sleep_ms == 0) watchdog.sleep_ms = 1;
  }
#if defined(_WIN32)
  HANDLE watchdog_thread = NULL;
  if (time_limit > 0) {
    uintptr_t thread_id = _beginthreadex(NULL, 0, cf_watchdog_main, &watchdog, 0, NULL);
    watchdog_thread = thread_id != 0 ? (HANDLE)thread_id : NULL;
    if (watchdog_thread == NULL) {
      /* Baseline std::thread construction throws system_error
       * (uncaught -> terminate) on failure (main.cpp:3272); the old
       * cfull code silently left --time-limit unenforced. Graceful
       * rc2 is the documented cfull-side divergence (below). */
      fprintf(stderr, "synsat: cannot start --time-limit watchdog\n");
      if (input_path != NULL) cf_close_cnf_input(&cnf_input);
      cf_free(solver);
      free(initial_phases);
      return 2;
    }
  }
#else
  pthread_t watchdog_thread;
  bool watchdog_started = false;
  if (time_limit > 0) {
    if (pthread_create(&watchdog_thread, NULL, cf_watchdog_main, &watchdog) != 0) {
      /* Same disposition as the _WIN32 thread-start failure above:
       * message, input/solver cleanup, exit 2 (never silently run
       * with --time-limit unenforced). */
      fprintf(stderr, "synsat: cannot start --time-limit watchdog\n");
      if (input_path != NULL) cf_close_cnf_input(&cnf_input);
      cf_free(solver);
      free(initial_phases);
      return 2;
    }
    watchdog_started = true;
  }
#endif

  /* Sequential-transform state (main.cpp:3845-4079 branch): the
   * original CNF is materialized once, analyzed by the selected
   * transform (binary-factor and feature-transform are mutually
   * exclusive above, so one materialization serves both), and the
   * transformed (or, when no block applies, the original) CNF is fed
   * to the solver below. Kept alive through model repair and verdict
   * emission; every exit path after this point frees it. */
  CfCnfFormula transform_original;
  CfBinaryFactorResult binary_result;
  CfFeatureTransformResult feature_result;
  CfXorGaussResult xor_result;
  CfXorGaussPrimProofResult xor_prim_result;
  CfXorGaussSuperProofResult xor_super_result;
  CfGf2TierCResult xor_tierc_result;
  CfIntVec transform_assignment;
  bool binary_applied = false;
  bool feature_applied = false;
  bool binary_transformed_refuted = false;
  bool feature_transformed_refuted = false;
  bool xor_refuted = false;
  bool xor_prim_proved = false;
  bool xor_super_proved = false;
  bool transform_preset = false;
  int preset_result = CF_RESULT_UNKNOWN;
  /* Competitive branch outcome (Phase 11A): copied out of the race
   * result inside the branch (the result struct is freed there), then
   * consumed by verdict/proof/stats emission below -- mirroring
   * used_candidate in cdcl/main.cpp. */
  bool competitive_have_model = false;
  bool competitive_used = false;
  bool competitive_unproved_refuted = false;
  char competitive_method[40] = "";
  /* Phase 11B competitive verified-win carry (main.cpp candidate
   * exceptions): set inside the competitive branch, consumed by
   * verdict/proof emission below. comp_keep holds the race result
   * fields needed for verdict lines/stats (transferred ownership,
   * freed after the stdout verdict block). */
  bool competitive_proof_verified = false;
  bool competitive_kissat_emitted = false;
  bool competitive_farkas_emitted = false;
  bool competitive_gf2_emitted = false;
  bool competitive_farkas_bound = false;
  bool competitive_gf2_bound = false;
  CfCompetitiveResult comp_keep;
  memset(&comp_keep, 0, sizeof(comp_keep));
  /* Cube branch outcome (Phase 11b; main.cpp cube_result): copied
   * out of the cube result inside the branch, then consumed by
   * verdict/proof/stats emission below -- mirroring used_candidate
   * for the competitive race. */
  bool cubes_used = false;
  bool cube_have_model = false;
  CfCubeSearchResult cube_keep;
  cf_cube_search_result_init(&cube_keep);
  bool transform_oom = false;
  bool transform_load_oom = false;
  bool transform_ids = false;
  char transform_id_original[65] = "";
  char transform_id_solved[65] = "";
  int32_t transform_original_maxvar = 0;
  /* Phase 10b symmetry / dump / kissat-wrapper state (main.cpp
   * locals at :3233-3248 + the dump helpers at :2702-2741).
   * symmetry_original_declared feeds model emission/truncation on
   * the symmetry path (main.cpp symmetry_original_variables);
   * kwrap model lives in transform_assignment (indexed), like the
   * binary/feature projected assignments. */
  int32_t symmetry_original_declared = 0;
  bool symmetry_model_applied = false;
  char transform_error[9000] = "";
  bool transform_error_set = false;
  bool kwrap_satsuma_refuted = false;
  bool kwrap_kissat_refuted = false;
  bool kwrap_have_model = false;
  char kwrap_winning_slice[32] = "none";
  char kwrap_gf2_outcome[48] = "not-run";
  char kwrap_satsuma_outcome[48] = "not-run";
  char kwrap_feature_outcome[48] = "not-run";
  char kwrap_kissat_outcome[48] = "not-run";
  char kwrap_plain_outcome[48] = "not-run";
  double kwrap_gf2_budget = 0, kwrap_satsuma_budget = 0, kwrap_feature_budget = 0;
  double kwrap_gf2_seconds = 0, kwrap_satsuma_seconds = 0, kwrap_feature_seconds = 0;
  double kwrap_kissat_seconds = 0, kwrap_plain_seconds = 0;
  cf_cnf_formula_init(&transform_original);
  cf_binary_factor_result_init(&binary_result);
  cf_feature_transform_result_init(&feature_result);
  cf_xor_gauss_result_init(&xor_result);
  cf_xor_gauss_prim_proof_result_init(&xor_prim_result);
  cf_xor_gauss_super_proof_result_init(&xor_super_result);
  cf_gf2_tierc_result_init(&xor_tierc_result);
  memset(&transform_assignment, 0, sizeof(transform_assignment));

  /* LP guidance (main.cpp:3254,4439-4503): env-gated exactly as
   * upstream (SYNSAT_LP_GUIDE == "1", no CLI flag), plain
   * sequential branch only -- the transform/cube/competitive
   * branches never collect clauses for it or report it. With
   * --symmetry applied on the plain path, collection is skipped
   * and the guide abstains (reason symmetry_applied,
   * main.cpp:4479-4481). Scalars mirror main.cpp's lp_guide_*
   * locals for the stderr line and the --stats lp_guide_stats
   * line. */
  const bool lp_guide_enabled = cf_env_equals("SYNSAT_LP_GUIDE", "1");
  CfCnfFormula lp_cnf_materialized;
  bool plain_sequential_branch = false;
  bool lp_guide_attempted = false;
  double lp_guide_seconds = 0.0;
  size_t lp_guide_vars = 0, lp_guide_template_rows = 0,
         lp_guide_fractional = 0, lp_guide_phases_applied = 0;
  char lp_guide_status[24] = "";
  char lp_guide_reason[256] = "";
  cf_cnf_formula_init(&lp_cnf_materialized);

  CfParseCtx parse_ctx;
  memset(&parse_ctx, 0, sizeof(parse_ctx));
  parse_ctx.solver = solver;
  parse_ctx.large_id_engine = large_id_engine;
  parse_ctx.builder.seeded = false;
  cf_sha256_reset(&parse_ctx.builder.sha);
  CfDimacsCallbacks callbacks;
  callbacks.ctx = &parse_ctx;
  callbacks.on_header = cf_on_header;
  callbacks.on_clause = cf_on_clause;
  int32_t declared_variables = 0;
  bool parsed;

  /* Opt-in exploratory symmetry (--exploratory-symmetry ABS_PATH):
   * probe the ORIGINAL CNF with the supplied Satsuma-compatible helper
   * BEFORE internal CDCL. Only helper success plus a parseable empty-
   * clause rewrite counts as an unverified refutation, which reports
   * `s UNKNOWN` / exit 0 with an explicit UNVERIFIED REFUTATION line --
   * never exit 20, never proof-backed, no proof artifact. Anything else
   * (SAT/non-empty rewrite, helper error/timeout, missing engine) falls
   * through to the exact normal internal solve. */
  if (exploratory_symmetry != NULL) {
    const char* explore_cnf =
        admission_cnf_path != NULL
            ? admission_cnf_path
            : (cnf_input.temp_path[0] != '\0' ? cnf_input.temp_path : input_path);
    cf_exploratory_probe(exploratory_symmetry, explore_cnf, time_limit,
                         &exploratory_result);
    snprintf(g_cf_exploratory_rewrite_temp_path,
             sizeof(g_cf_exploratory_rewrite_temp_path), "%s",
             exploratory_result.rewrite_path);
    snprintf(g_cf_exploratory_stdout_temp_path,
             sizeof(g_cf_exploratory_stdout_temp_path), "%s",
             exploratory_result.stdout_path);
    cf_register_temp_cleanup();
    if (exploratory_report != NULL) {
      if (!cf_exploratory_write_report(exploratory_report, exploratory_symmetry,
                                       &exploratory_result))
        fprintf(stderr,
                "c exploratory-symmetry: cannot write report: %s\n",
                exploratory_report);
    }
    if (exploratory_result.status == CF_EXPLORATORY_REFUTED) {
#if defined(_WIN32)
      if (watchdog_thread) {
        InterlockedExchange(&watchdog.stop, 1);
        WaitForSingleObject(watchdog_thread, INFINITE);
        CloseHandle(watchdog_thread);
        watchdog_thread = NULL;
      }
#else
      if (watchdog_started) {
        atomic_store_explicit(&watchdog.stop, true, memory_order_release);
        (void)pthread_join(watchdog_thread, NULL);
        watchdog_started = false;
      }
#endif
      fprintf(stderr,
              "c exploratory-symmetry: path=%s engine_s=%.3g "
              "vars=%" PRIu32 "->%" PRIu32 " clauses=%" PRIu32 "->%" PRIu32 " "
              "UNVERIFIED REFUTATION (SR/VeriPB proof, no contracted DRUP/LRUP replay)\n",
              exploratory_symmetry, exploratory_result.seconds,
              exploratory_result.vars_before, exploratory_result.vars_after,
              exploratory_result.clauses_before, exploratory_result.clauses_after);
      result = CF_RESULT_UNKNOWN;
      goto cf_after_solve;
    }
  }

  if (symmetry_refuted) {
    /* Satsuma refuted the formula itself (main.cpp:3279-3281): the
     * verdict is preset UNSAT and no dispatch branch parses the
     * stream. Both formula ids + enc_* bind from re-reads of the
     * original and the satsuma output (main.cpp:4891-4910). */
    parsed = true;
    transform_preset = true;
    preset_result = CF_RESULT_UNSAT;
    {
      CfCnfFormula sym_orig;
      CfCnfInput sym_in;
      char sym_err[256];
      int32_t sym_decl = 0;
      int sym_rc;
      cf_cnf_formula_init(&sym_orig);
      memset(&sym_in, 0, sizeof(sym_in));
      sym_err[0] = '\0';
      if (input_path != NULL &&
          cf_open_cnf_input(input_path, &sym_in, sym_err, sizeof(sym_err))) {
        sym_rc = cf_cnf_load_dimacs(sym_in.file, &sym_orig, &sym_decl);
        cf_close_cnf_input(&sym_in);
        if (sym_rc == CF_CNF_LOAD_OK) {
          size_t ci;
          cf_cnf_formula_id_hex(&sym_orig, sym_decl, transform_id_original);
          symmetry_original_declared = sym_decl;
          declared_variables = sym_decl;
          transform_ids = true;
          for (ci = 0; ci < sym_orig.len; ci++) {
            size_t n = sym_orig.clauses[ci].len;
            parse_ctx.enc_clauses++;
            parse_ctx.enc_lits += n;
            if (n == 1) parse_ctx.enc_len1++;
            else if (n == 2) parse_ctx.enc_len2++;
            else if (n == 3) parse_ctx.enc_len3++;
            else if (n >= 4 && n <= 7) parse_ctx.enc_len4_7++;
            else if (n >= 8) parse_ctx.enc_len8plus++;
            if (n > parse_ctx.enc_maxlen) parse_ctx.enc_maxlen = n;
          }
        } else if (sym_rc == CF_CNF_LOAD_OOM) {
          transform_oom = true;
        }
      }
      cf_cnf_formula_free(&sym_orig);
    }
    {
      int32_t solved_decl = 0;
      char solved_hex[65] = "";
      if (cf_cnf_formula_id_from_file(symmetry_run.output_path, &solved_decl,
                                      solved_hex)) {
        memcpy(transform_id_solved, solved_hex, sizeof(transform_id_solved));
        transform_ids = true;
      }
    }
    if (transform_id_original[0] == '\0')
      memcpy(transform_id_original, transform_id_solved,
             sizeof(transform_id_original));
    if (transform_id_solved[0] == '\0')
      memcpy(transform_id_solved, transform_id_original,
             sizeof(transform_id_solved));
  } else if (kissat_wrapper) {
    /* Sequential one-core wrapper (main.cpp:3282-3844): slice A
     * xor-gauss GF(2), slice B satsuma refutation-only, slice C
     * pair-feature, main stock kissat on the original CNF, then the
     * plain sequential fallback on the same core. Every slice is
     * capped by its env budget AND the remaining --time-limit
     * (accounted from started_ns); a slice with no accepted verdict
     * falls through. Proof-backed acceptance/discards mirror
     * upstream exactly (see the slice comments below). */
    int load_rc = cf_cnf_load_dimacs(input, &transform_original, &declared_variables);
    parsed = load_rc == CF_CNF_LOAD_OK;
    transform_load_oom = load_rc == CF_CNF_LOAD_OOM;
    if (parsed) {
      int kwrap_result = CF_RESULT_UNKNOWN;
      bool kwrap_done = false;
      /* proof_backed_required (main.cpp:2781): a proof file request
       * or --certified; unverified slice UNSAT verdicts are then
       * discarded (never accepted) and the plain fallback below
       * re-solves with proof recording. */
      const bool proof_backed_required =
          proof_path != NULL || lrup_path != NULL || certified;
      CfProgress kwrap_progress;
      bool kwrap_progress_enabled = false;
      const char* kwrap_progress_source = NULL;
      char kwrap_original_path_buf[8192] = "";
      const char* kwrap_original_path = NULL;
      size_t ci;
      if (declared_variables > CF_KMAX_DENSE_VAR) {
        fprintf(stderr,
                "c dense-cap: declared variables %" PRId32
                " exceeds the dense-variable cap %d (1<<24); dense storage/model "
                "emission capped at %d, verdict/exit semantics unchanged\n",
                declared_variables, CF_KMAX_DENSE_VAR, CF_KMAX_DENSE_VAR);
      }
      for (ci = 0; ci < transform_original.len; ci++) {
        size_t n = transform_original.clauses[ci].len;
        parse_ctx.enc_clauses++;
        parse_ctx.enc_lits += n;
        if (n == 1) parse_ctx.enc_len1++;
        else if (n == 2) parse_ctx.enc_len2++;
        else if (n == 3) parse_ctx.enc_len3++;
        else if (n >= 4 && n <= 7) parse_ctx.enc_len4_7++;
        else if (n >= 8) parse_ctx.enc_len8plus++;
        if (n > parse_ctx.enc_maxlen) parse_ctx.enc_maxlen = n;
      }
      transform_original_maxvar = cf_cnf_max_variable(&transform_original);
      cf_cnf_formula_id_hex(&transform_original, declared_variables,
                            transform_id_original);
      memcpy(transform_id_solved, transform_id_original, sizeof(transform_id_solved));
      transform_ids = true;
      cf_progress_state(progress_override, &kwrap_progress_enabled,
                        &kwrap_progress_source);
      (void)kwrap_progress_source;
      memset(&kwrap_progress, 0, sizeof(kwrap_progress));
      kwrap_progress.started_ns = cf_now_ns();
      kwrap_progress.last_publish_ns = kwrap_progress.started_ns;
      kwrap_progress.time_limit = time_limit;
      {
        char* no_color = cf_env_dup("NO_COLOR");
        kwrap_progress.no_color = no_color != NULL;
        free(no_color);
      }
      /* Original CNF path for the external slices (no rewrite): the
       * decompressed temp file for gzip input, the named input file
       * otherwise; stdin writes the parsed clauses to an exclusive
       * temp file once (main.cpp:3333-3362). */
      if (input_path != NULL && cnf_input.is_temporary) {
        snprintf(kwrap_original_path_buf, sizeof(kwrap_original_path_buf), "%s",
                 cnf_input.temp_path);
        kwrap_original_path = kwrap_original_path_buf;
      } else if (input_path != NULL) {
        kwrap_original_path = input_path;
      } else {
        FILE* kwrap_raw_input = NULL;
        cf_register_temp_cleanup();
        if (!cf_create_exclusive_temp_file("synsat-kwrap-input-", ".cnf",
                                           g_cf_kwrap_temp_path,
                                           sizeof(g_cf_kwrap_temp_path),
                                           &kwrap_raw_input)) {
          snprintf(transform_error, sizeof(transform_error),
                   "cannot write wrapper temp CNF in %s", g_cf_kwrap_temp_path);
          transform_error_set = true;
          transform_oom = true;
        } else {
          bool kwrap_wrote =
              cf_write_dimacs_formula(kwrap_raw_input, declared_variables,
                                      &transform_original);
          int kwrap_close_rc = fclose(kwrap_raw_input);
          if (!kwrap_wrote) {
            snprintf(transform_error, sizeof(transform_error),
                     "cannot write wrapper temp CNF in %s", g_cf_kwrap_temp_path);
            transform_error_set = true;
            transform_oom = true;
          } else if (kwrap_close_rc != 0) {
            snprintf(transform_error, sizeof(transform_error),
                     "cannot finish wrapper temp CNF in %s", g_cf_kwrap_temp_path);
            transform_error_set = true;
            transform_oom = true;
          } else {
            snprintf(kwrap_original_path_buf, sizeof(kwrap_original_path_buf), "%s",
                     g_cf_kwrap_temp_path);
            kwrap_original_path = kwrap_original_path_buf;
          }
        }
      }
      /* Slice A: xor-gauss GF(2) attempt (main.cpp:3379-3495). The
       * builders share the slice deadline when no proof is
       * requested; under a proof request they run unbounded exactly
       * as the sequential --xor-gauss path. Only a builder that
       * could not be ATTEMPTED at all (SYNSAT_KWRAP_GF2_PROOF=0, or
       * analysis consumed the slice) takes the unverified accept;
       * an attempted-but-failed/timed-out builder discards. */
      {
        double remaining_now =
            time_limit <= 0
                ? INFINITY
                : time_limit - (double)(cf_now_ns() - started_ns) / 1000000000.0;
        kwrap_gf2_budget =
            remaining_now <= 0 ? 0 : (kwrap_gf2_slice < remaining_now ? kwrap_gf2_slice
                                                                      : remaining_now);
        if (kwrap_gf2_budget <= 0) {
          snprintf(kwrap_gf2_outcome, sizeof(kwrap_gf2_outcome), "skipped-budget");
        } else if (!transform_error_set) {
          uint64_t slice_started_ns = cf_now_ns();
          uint64_t slice_deadline_ns =
              cf_deadline_after_ns(slice_started_ns, kwrap_gf2_budget);
          bool analyzed = cf_analyze_xor_gauss(&transform_original, 0, 6, 200000,
                                               slice_deadline_ns, NULL, &xor_result);
          kwrap_gf2_seconds =
              (double)(cf_now_ns() - slice_started_ns) / 1000000000.0;
          if (!analyzed) {
            transform_oom = true;
            kwrap_done = true; /* abort remaining slices (OOM divergence) */
          } else {
            solver->stats.ge_rows_touched += xor_result.ge_rows_touched;
            solver->stats.ge_row_entries_scanned +=
                xor_result.ge_row_entries_scanned;
            solver->stats.ge_wordops += xor_result.ge_wordops;
            solver->stats.ge_det_visits_prim += xor_result.ge_det_visits_prim;
            solver->stats.ge_det_visits_win += xor_result.ge_det_visits_win;
            solver->stats.ge_abstain_cap_visits_prim +=
                xor_result.ge_abstain_cap_visits_prim;
            solver->stats.ge_abstain_cap_visits_win +=
                xor_result.ge_abstain_cap_visits_win;
            solver->stats.ge_abstain_matrix_cap += xor_result.ge_abstain_matrix_cap;
            if (xor_result.inconsistent) {
              bool proved = false;
              bool builder_attempted = false;
              bool builder_timed_out = false;
              bool builder_unavailable = false;
              char builder_failure[512] = "";
              const bool try_builder = proof_backed_required || kwrap_gf2_proof;
              CfXorGaussProofOptions proof_options =
                  cf_xor_gauss_proof_options_default();
              if (try_builder && !proof_backed_required) {
                if (cf_now_ns() >= slice_deadline_ns) {
                  builder_unavailable = true;
                } else {
                  proof_options.deadline_ns = slice_deadline_ns;
                }
              }
              if (try_builder && !builder_unavailable && xor_result.prim_inconsistent) {
                uint64_t proof_started_ns = cf_now_ns();
                bool built_ok = cf_build_xor_gauss_prim_proof(
                    &transform_original, &proof_options, &xor_prim_result);
                double proof_seconds =
                    (double)(cf_now_ns() - proof_started_ns) / 1000000000.0;
                kwrap_gf2_seconds += proof_seconds;
                fprintf(stderr, "c kissat-wrapper gf2 prim proof available=%d seconds=%g\n",
                        built_ok && xor_prim_result.proof_available ? 1 : 0,
                        proof_seconds);
                if (built_ok && xor_prim_result.proof_available) {
                  xor_prim_proved = true;
                  proved = true;
                } else {
                  builder_attempted = true;
                  builder_timed_out = built_ok && xor_prim_result.deadline_exceeded;
                  snprintf(builder_failure, sizeof(builder_failure), "%s",
                           xor_prim_result.failure);
                }
              } else if (try_builder && !builder_unavailable &&
                         !xor_result.prim_inconsistent && !lrup_binary) {
                uint64_t proof_started_ns = cf_now_ns();
                bool built_ok = cf_build_xor_gauss_super_proof(
                    &transform_original, &proof_options, declared_variables,
                    &xor_super_result);
                double proof_seconds =
                    (double)(cf_now_ns() - proof_started_ns) / 1000000000.0;
                kwrap_gf2_seconds += proof_seconds;
                fprintf(stderr,
                        "c kissat-wrapper gf2 super proof available=%d seconds=%g\n",
                        built_ok && xor_super_result.proof_available ? 1 : 0,
                        proof_seconds);
                if (built_ok && xor_super_result.proof_available) {
                  xor_super_proved = true;
                  proved = true;
                } else {
                  builder_attempted = true;
                  builder_timed_out = built_ok && xor_super_result.deadline_exceeded;
                  snprintf(builder_failure, sizeof(builder_failure), "%s",
                           xor_super_result.failure);
                }
              } else if (try_builder && !proof_backed_required &&
                         !xor_result.prim_inconsistent && lrup_binary) {
                builder_unavailable = true;
              }
              if (proved) {
                kwrap_result = CF_RESULT_UNSAT;
                snprintf(kwrap_gf2_outcome, sizeof(kwrap_gf2_outcome), "%s",
                         xor_result.prim_inconsistent ? "proved-prim" : "proved-super");
                snprintf(kwrap_winning_slice, sizeof(kwrap_winning_slice), "gf2");
                kwrap_done = true;
              } else if (proof_backed_required) {
                snprintf(kwrap_gf2_outcome, sizeof(kwrap_gf2_outcome),
                         "refuted-unproved-discarded");
                fprintf(stderr,
                        "c kissat-wrapper gf2 refutation discarded (proof "
                        "required, no verified proof built)\n");
              } else if (!builder_attempted) {
                xor_refuted = true;
                kwrap_result = CF_RESULT_UNSAT;
                snprintf(kwrap_gf2_outcome, sizeof(kwrap_gf2_outcome), "refuted");
                snprintf(kwrap_winning_slice, sizeof(kwrap_winning_slice), "gf2");
                kwrap_done = true;
              } else {
                snprintf(kwrap_gf2_outcome, sizeof(kwrap_gf2_outcome), "%s",
                         builder_timed_out ? "refuted-proof-timeout-discarded"
                                           : "refuted-proof-discarded");
                fprintf(stderr,
                        "c kissat-wrapper gf2 refutation discarded "
                        "(proof-by-default builder %s",
                        builder_timed_out ? "timed out in slice budget" : "failed");
                if (builder_failure[0] != '\0')
                  fprintf(stderr, ": %s", builder_failure);
                fprintf(stderr, ")\n");
              }
            } else {
              snprintf(kwrap_gf2_outcome, sizeof(kwrap_gf2_outcome), "no-refutation");
            }
          }
        }
        fprintf(stderr, "c kissat-wrapper slice=gf2 outcome=%s seconds=%g budget=%g\n",
                kwrap_gf2_outcome, kwrap_gf2_seconds, kwrap_gf2_budget);
      }
      /* Slice B: satsuma fix, refutation-only (main.cpp:3502-3561).
       * Success iff satsuma started cleanly, exited 0, and its
       * output contains an empty clause; unverified tier, discarded
       * under a proof requirement. */
      if (!kwrap_done && !transform_oom && !transform_error_set) {
        double remaining_now =
            time_limit <= 0
                ? INFINITY
                : time_limit - (double)(cf_now_ns() - started_ns) / 1000000000.0;
        kwrap_satsuma_budget =
            remaining_now <= 0
                ? 0
                : (kwrap_satsuma_slice < remaining_now ? kwrap_satsuma_slice
                                                       : remaining_now);
        if (kwrap_satsuma_budget <= 0) {
          snprintf(kwrap_satsuma_outcome, sizeof(kwrap_satsuma_outcome), "skipped-budget");
        } else {
          char satsuma_buf[1024] = "";
          bool satsuma_resolved = cf_resolve_satsuma(satsuma_path, argv[0], satsuma_buf,
                                                     sizeof(satsuma_buf));
          if (!satsuma_resolved) {
            snprintf(kwrap_satsuma_outcome, sizeof(kwrap_satsuma_outcome), "unavailable");
          } else {
            CfSatsumaFixResult fix_result;
            bool refuted = false;
            cf_run_satsuma_fix(satsuma_buf, true, kwrap_original_path,
                               kwrap_satsuma_budget, "synsat-kwrap-satsuma-",
                               &fix_result);
            kwrap_satsuma_seconds = fix_result.seconds;
            if (!fix_result.started) {
              snprintf(kwrap_satsuma_outcome, sizeof(kwrap_satsuma_outcome),
                       "could-not-start");
            } else if (fix_result.timed_out) {
              snprintf(kwrap_satsuma_outcome, sizeof(kwrap_satsuma_outcome), "timeout");
            } else if (fix_result.exit_code != 0) {
              snprintf(kwrap_satsuma_outcome, sizeof(kwrap_satsuma_outcome), "failed");
            } else if (fix_result.refuted) {
              refuted = true;
              snprintf(kwrap_satsuma_outcome, sizeof(kwrap_satsuma_outcome), "refuted");
            } else {
              snprintf(kwrap_satsuma_outcome, sizeof(kwrap_satsuma_outcome),
                       "no-refutation");
            }
            if (refuted && !proof_backed_required) {
              char solved_hex[65] = "";
              int32_t solved_decl = 0;
              kwrap_satsuma_refuted = true;
              kwrap_result = CF_RESULT_UNSAT;
              snprintf(kwrap_winning_slice, sizeof(kwrap_winning_slice), "satsuma");
              kwrap_done = true;
              if (cf_cnf_formula_id_from_file(fix_result.output_path, &solved_decl,
                                              solved_hex) &&
                  solved_hex[0] != '\0') {
                memcpy(transform_id_solved, solved_hex, sizeof(transform_id_solved));
              }
            } else if (refuted) {
              snprintf(kwrap_satsuma_outcome, sizeof(kwrap_satsuma_outcome),
                       "refuted-discarded-proof");
              fprintf(stderr,
                      "c kissat-wrapper satsuma refutation discarded (proof "
                      "required)\n");
            }
            cf_remove_file_quietly(fix_result.output_path);
          }
        }
        fprintf(stderr,
                "c kissat-wrapper slice=satsuma outcome=%s seconds=%g budget=%g\n",
                kwrap_satsuma_outcome, kwrap_satsuma_seconds, kwrap_satsuma_budget);
      }
      /* Slice C: pair-feature attempt (main.cpp:3571-3732). The
       * transformed solve (and any repair solve) runs on throwaway
       * solvers interrupted at the slice deadline; a transformed
       * SAT is accepted only with a model verified against the
       * original clauses; a transformed UNSAT is unverified and
       * discarded under a proof requirement. */
      if (!kwrap_done && !transform_oom && !transform_error_set) {
        double remaining_now =
            time_limit <= 0
                ? INFINITY
                : time_limit - (double)(cf_now_ns() - started_ns) / 1000000000.0;
        kwrap_feature_budget =
            remaining_now <= 0
                ? 0
                : (kwrap_feature_slice < remaining_now ? kwrap_feature_slice
                                                       : remaining_now);
        if (kwrap_feature_budget <= 0) {
          snprintf(kwrap_feature_outcome, sizeof(kwrap_feature_outcome), "skipped-budget");
        } else {
          uint64_t slice_started_ns = cf_now_ns();
          uint64_t slice_deadline_ns =
              cf_deadline_after_ns(slice_started_ns, kwrap_feature_budget);
          bool analyzed = cf_analyze_feature_transform(
              &transform_original, declared_variables, slice_deadline_ns, NULL,
              &feature_result);
          kwrap_feature_seconds =
              (double)(cf_now_ns() - slice_started_ns) / 1000000000.0;
          snprintf(kwrap_feature_outcome, sizeof(kwrap_feature_outcome), "no-transform");
          if (!analyzed) {
            transform_oom = true;
            kwrap_done = true; /* abort remaining slices (OOM divergence) */
          } else if (feature_result.has_transform) {
            if (dump_transformed_cnf_path != NULL && !transform_error_set) {
              int dump_rc = cf_dump_transformed_clauses(
                  dump_transformed_cnf_path, input_path, &feature_result.transformed,
                  feature_result.transformed_vars, transform_error,
                  sizeof(transform_error));
              if (dump_rc != CF_DUMP_OK) {
                transform_error_set = true;
                transform_oom = true;
                kwrap_done = true;
              } else {
                dump_transformed_written = true;
              }
            }
            if (!transform_error_set) {
              CfSolver* feat_solver = cf_new();
              if (feat_solver == NULL) {
                transform_oom = true;
                kwrap_done = true;
              } else {
                int feat_result = CF_RESULT_UNKNOWN;
                bool feat_oom = false;
                if (cf_configure(feat_solver, &opt) != CF_OK ||
                    feat_solver->terminal_error) {
                  feat_oom = true;
                }
                if (!feat_oom && kwrap_progress_enabled)
                  cf_set_progress_observer(feat_solver, cf_progress_observer,
                                           &kwrap_progress);
                if (!feat_oom && feature_result.transformed_vars > 0) {
                  int32_t reserve_vars = feature_result.transformed_vars <
                                                 CF_KHEADER_RESERVE_CAP
                                             ? feature_result.transformed_vars
                                             : CF_KHEADER_RESERVE_CAP;
                  if (cf_ensure_variable(feat_solver, reserve_vars, true) != CF_OK)
                    feat_oom = true;
                }
                if (!feat_oom &&
                    !cf_feed_cnf_formula(feat_solver, &feature_result.transformed, 0))
                  feat_oom = true;
                if (!feat_oom) {
                  feat_result =
                      cf_solve_bounded_before(feat_solver, slice_deadline_ns);
                  if (feat_result == CF_PROP_OOM || feat_solver->terminal_error)
                    feat_oom = true;
                }
                if (feat_oom) {
                  transform_oom = true;
                  kwrap_done = true;
                } else if (feat_result == CF_RESULT_UNSAT) {
                  if (!proof_backed_required) {
                    feature_transformed_refuted = true;
                    kwrap_result = CF_RESULT_UNSAT;
                    snprintf(kwrap_feature_outcome, sizeof(kwrap_feature_outcome),
                             "refuted");
                    snprintf(kwrap_winning_slice, sizeof(kwrap_winning_slice),
                             "feature");
                    kwrap_done = true;
                    cf_cnf_formula_id_hex(&feature_result.transformed,
                                          feature_result.transformed_vars,
                                          transform_id_solved);
                  } else {
                    snprintf(kwrap_feature_outcome, sizeof(kwrap_feature_outcome),
                             "refuted-discarded-proof");
                  }
                } else if (feat_result == CF_RESULT_SAT) {
                  int32_t orig_maxvar_c = transform_original_maxvar;
                  CfIntVec slice_assign;
                  unsigned char* present = NULL;
                  int projected;
                  bool satisfied = false;
                  memset(&slice_assign, 0, sizeof(slice_assign));
                  projected = cf_cnf_project_model(
                      &transform_original, feat_solver->model.data,
                      feat_solver->model.len, orig_maxvar_c, &slice_assign);
                  if (projected < 0) {
                    transform_oom = true;
                    kwrap_done = true;
                  } else {
                    satisfied = projected == 1;
                  }
                  if (!satisfied && !transform_oom &&
                      cf_now_ns() < slice_deadline_ns) {
                    present = (unsigned char*)calloc((size_t)orig_maxvar_c + 1,
                                                     sizeof(unsigned char));
                    if (present == NULL) {
                      transform_oom = true;
                      kwrap_done = true;
                    } else {
                      CfSolver* repair = NULL;
                      size_t pi;
                      for (pi = 0; pi < transform_original.len; pi++) {
                        size_t pj;
                        for (pj = 0; pj < transform_original.clauses[pi].len; pj++) {
                          int32_t lit = transform_original.clauses[pi].data[pj];
                          int32_t v = lit == INT32_MIN
                                          ? INT32_MAX
                                          : (lit < 0 ? -lit : lit);
                          if (v >= 1 && v <= orig_maxvar_c) present[v] = 1;
                        }
                      }
                      repair = cf_new();
                      if (repair == NULL ||
                          cf_configure(repair, &opt) != CF_OK ||
                          repair->terminal_error) {
                        transform_oom = true;
                        kwrap_done = true;
                      } else {
                        int32_t var;
                        bool repair_oom = false;
                        if (kwrap_progress_enabled)
                          cf_set_progress_observer(repair, cf_progress_observer,
                                                   &kwrap_progress);
                        if (declared_variables > 0) {
                          int32_t reserve_vars =
                              declared_variables < CF_KHEADER_RESERVE_CAP
                                  ? declared_variables
                                  : CF_KHEADER_RESERVE_CAP;
                          if (cf_ensure_variable(repair, reserve_vars, true) != CF_OK)
                            repair_oom = true;
                        }
                        if (!repair_oom &&
                            !cf_feed_cnf_formula(repair, &transform_original, 0))
                          repair_oom = true;
                        for (var = 1; var <= orig_maxvar_c && !repair_oom; var++) {
                          int32_t lit =
                              (size_t)(var - 1) < slice_assign.len
                                  ? slice_assign.data[(size_t)(var - 1)]
                                  : 0;
                          if (lit != 0 && present[(size_t)var]) {
                            int r = cf_add_clause(repair, &lit, 1);
                            if (r == -1 || r == -2 || repair->terminal_error)
                              repair_oom = true;
                          }
                        }
                        if (repair_oom) {
                          transform_oom = true;
                          kwrap_done = true;
                        } else if (cf_solve_bounded_before(repair, slice_deadline_ns) ==
                                   CF_RESULT_SAT) {
                          CfIntVec repaired_assign;
                          int reproj;
                          memset(&repaired_assign, 0, sizeof(repaired_assign));
                          reproj = cf_cnf_project_model(
                              &transform_original, repair->model.data,
                              repair->model.len, orig_maxvar_c, &repaired_assign);
                          if (reproj < 0) {
                            CfIntVec_free(&repaired_assign);
                            transform_oom = true;
                            kwrap_done = true;
                          } else {
                            CfIntVec_free(&slice_assign);
                            slice_assign = repaired_assign;
                            satisfied = reproj == 1;
                          }
                        }
                        if (kwrap_progress_enabled)
                          cf_set_progress_observer(repair, NULL, NULL);
                      }
                      cf_free(repair);
                      free(present);
                      present = NULL;
                    }
                  }
                  if (!transform_oom && satisfied) {
                    CfIntVec_free(&transform_assignment);
                    transform_assignment = slice_assign;
                    memset(&slice_assign, 0, sizeof(slice_assign));
                    kwrap_have_model = true;
                    kwrap_result = CF_RESULT_SAT;
                    snprintf(kwrap_feature_outcome, sizeof(kwrap_feature_outcome),
                             "sat-verified");
                    snprintf(kwrap_winning_slice, sizeof(kwrap_winning_slice),
                             "feature");
                    kwrap_done = true;
                    cf_cnf_formula_id_hex(&feature_result.transformed,
                                          feature_result.transformed_vars,
                                          transform_id_solved);
                  } else if (!transform_oom) {
                    snprintf(kwrap_feature_outcome, sizeof(kwrap_feature_outcome),
                             "sat-unverified-discarded");
                  }
                  CfIntVec_free(&slice_assign);
                  free(present);
                } else {
                  snprintf(kwrap_feature_outcome, sizeof(kwrap_feature_outcome),
                           "timeout");
                }
                if (kwrap_progress_enabled)
                  cf_set_progress_observer(feat_solver, NULL, NULL);
                cf_free(feat_solver);
              }
              kwrap_feature_seconds =
                  (double)(cf_now_ns() - slice_started_ns) / 1000000000.0;
            }
          }
        }
        fprintf(stderr,
                "c kissat-wrapper slice=feature outcome=%s seconds=%g budget=%g\n",
                kwrap_feature_outcome, kwrap_feature_seconds, kwrap_feature_budget);
      }
      /* Main slice: stock kissat on the original CNF path
       * (main.cpp:3742-3810), or vendored Kissat in-process via
       * IPASIR when SYNSAT_HAVE_KISSAT_LIB is defined (see below).
       * Every failure mode falls through to the plain sequential
       * fallback. */
      if (!kwrap_done && !transform_oom && !transform_error_set) {
        char kissat_buf[1024] = "";
        bool kissat_resolved =
            cf_resolve_kissat(kissat_path, argv[0], kissat_buf, sizeof(kissat_buf));
        double remaining_now =
            time_limit <= 0
                ? INFINITY
                : time_limit - (double)(cf_now_ns() - started_ns) / 1000000000.0;
        bool inprocess_done = false;
#if defined(SYNSAT_HAVE_KISSAT_LIB)
        /* Vendored Kissat (SYNSAT_KISSAT_VENDORED=ON): plain
         * sequential main slice solved in-process via IPASIR, no
         * helper binary consulted -- unless the user explicitly
         * named a helper with --kissat PATH, which stays honored
         * (subprocess below) exactly as before. Verdict/model
         * handling mirrors the subprocess branch below
         * branch-for-branch (model verify, proof_backed_required
         * discard). Proof-emitting lanes stay subprocess: IPASIR
         * has no proof sink. */
        if (remaining_now > 0 &&
            (kissat_path == NULL || kissat_path[0] == '\0') &&
            cf_kissat_wrapper_have_inprocess()) {
          CfIntVec kissat_model;
          int status = CF_RESULT_UNKNOWN;
          uint64_t slice_started_ns = cf_now_ns();
          double budget_seconds = isfinite(remaining_now) ? remaining_now : 0;
          bool solved_ok;
          memset(&kissat_model, 0, sizeof(kissat_model));
          solved_ok = cf_kissat_wrapper_solve_inprocess(
              &transform_original, declared_variables, budget_seconds, &status,
              &kissat_model);
          kwrap_kissat_seconds =
              (double)(cf_now_ns() - slice_started_ns) / 1000000000.0;
          snprintf(kissat_buf, sizeof(kissat_buf), "(vendored kissat_lib)");
          if (!solved_ok) {
            snprintf(kwrap_kissat_outcome, sizeof(kwrap_kissat_outcome),
                     "could-not-start");
          } else if (status == CF_RESULT_UNKNOWN) {
            /* Deadline expiry reads UNKNOWN here (subprocess: the
             * timed_out flag); label it timeout to keep the outcome
             * vocabulary identical when the budget was consumed. */
            snprintf(kwrap_kissat_outcome, sizeof(kwrap_kissat_outcome), "%s",
                     isfinite(remaining_now) &&
                             kwrap_kissat_seconds >= remaining_now
                         ? "timeout"
                         : "unknown");
          } else if (status == CF_RESULT_SAT) {
            if (cf_kwrap_model_satisfies(&transform_original, kissat_model.data,
                                         kissat_model.len)) {
              CfIntVec_free(&transform_assignment);
              transform_assignment = kissat_model;
              memset(&kissat_model, 0, sizeof(kissat_model));
              kwrap_have_model = true;
              kwrap_result = CF_RESULT_SAT;
              snprintf(kwrap_kissat_outcome, sizeof(kwrap_kissat_outcome),
                       "sat-verified");
              snprintf(kwrap_winning_slice, sizeof(kwrap_winning_slice),
                       "kissat");
              kwrap_done = true;
            } else {
              snprintf(kwrap_kissat_outcome, sizeof(kwrap_kissat_outcome),
                       "sat-invalid-discarded");
            }
          } else if (!proof_backed_required) {
            kwrap_kissat_refuted = true;
            kwrap_result = CF_RESULT_UNSAT;
            snprintf(kwrap_kissat_outcome, sizeof(kwrap_kissat_outcome),
                     "refuted");
            snprintf(kwrap_winning_slice, sizeof(kwrap_winning_slice), "kissat");
            kwrap_done = true;
          } else {
            snprintf(kwrap_kissat_outcome, sizeof(kwrap_kissat_outcome),
                     "refuted-discarded-proof");
            fprintf(stderr,
                    "c kissat-wrapper kissat UNSAT discarded (proof "
                    "required); re-solving with proof recording\n");
          }
          CfIntVec_free(&kissat_model);
          inprocess_done = true;
        }
#endif
        if (inprocess_done) {
        } else if (!kissat_resolved) {
          snprintf(kwrap_kissat_outcome, sizeof(kwrap_kissat_outcome), "unavailable");
          fprintf(stderr,
                  "c kissat-wrapper kissat unavailable (not found "
                  "(searched beside exe, $SYNSAT_KISSAT, PATH)); falling "
                  "through to plain sequential CDCL\n");
        } else if (remaining_now <= 0) {
          snprintf(kwrap_kissat_outcome, sizeof(kwrap_kissat_outcome), "skipped-budget");
        } else {
          size_t capture_cap = cf_kwrap_kissat_capture_cap(declared_variables);
          double timeout_seconds = isfinite(remaining_now) ? remaining_now : 0;
          const char* kissat_argv[] = {kissat_buf, "-q", kwrap_original_path, NULL};
          CfExternalRun run = cf_external_run_capture(
              kissat_argv, timeout_seconds, capture_cap, NULL);
          kwrap_kissat_seconds = run.seconds;
          if (!run.started) {
            snprintf(kwrap_kissat_outcome, sizeof(kwrap_kissat_outcome),
                     "could-not-start");
          } else if (run.timed_out) {
            snprintf(kwrap_kissat_outcome, sizeof(kwrap_kissat_outcome), "timeout");
          } else if (run.stdout_truncated) {
            snprintf(kwrap_kissat_outcome, sizeof(kwrap_kissat_outcome),
                     "output-truncated");
          } else {
            CfIntVec kissat_model;
            int status = CF_RESULT_UNKNOWN;
            bool parsed_ok;
            memset(&kissat_model, 0, sizeof(kissat_model));
            parsed_ok = cf_parse_kissat_wrapper_output(
                run.stdout_text != NULL ? run.stdout_text : "", run.stdout_len,
                declared_variables, &status, &kissat_model);
            if (!parsed_ok) {
              snprintf(kwrap_kissat_outcome, sizeof(kwrap_kissat_outcome),
                       "parse-failed");
            } else if (run.exit_code != status) {
              /* status is CF_RESULT_* == the kissat exit convention
               * (SAT 10 / UNSAT 20 / UNKNOWN 0), as upstream maps. */
              snprintf(kwrap_kissat_outcome, sizeof(kwrap_kissat_outcome),
                       "exit-mismatch");
            } else if (status == CF_RESULT_UNKNOWN) {
              snprintf(kwrap_kissat_outcome, sizeof(kwrap_kissat_outcome), "unknown");
            } else if (status == CF_RESULT_SAT) {
              if (cf_kwrap_model_satisfies(&transform_original, kissat_model.data,
                                           kissat_model.len)) {
                CfIntVec_free(&transform_assignment);
                transform_assignment = kissat_model;
                memset(&kissat_model, 0, sizeof(kissat_model));
                kwrap_have_model = true;
                kwrap_result = CF_RESULT_SAT;
                snprintf(kwrap_kissat_outcome, sizeof(kwrap_kissat_outcome),
                         "sat-verified");
                snprintf(kwrap_winning_slice, sizeof(kwrap_winning_slice), "kissat");
                kwrap_done = true;
              } else {
                snprintf(kwrap_kissat_outcome, sizeof(kwrap_kissat_outcome),
                         "sat-invalid-discarded");
              }
            } else if (!proof_backed_required) {
              kwrap_kissat_refuted = true;
              kwrap_result = CF_RESULT_UNSAT;
              snprintf(kwrap_kissat_outcome, sizeof(kwrap_kissat_outcome), "refuted");
              snprintf(kwrap_winning_slice, sizeof(kwrap_winning_slice), "kissat");
              kwrap_done = true;
            } else {
              snprintf(kwrap_kissat_outcome, sizeof(kwrap_kissat_outcome),
                       "refuted-discarded-proof");
              fprintf(stderr,
                      "c kissat-wrapper kissat UNSAT discarded (proof "
                      "required); re-solving with proof recording\n");
            }
            CfIntVec_free(&kissat_model);
          }
          cf_external_run_free(&run);
        }
        fprintf(stderr, "c kissat-wrapper slice=kissat outcome=%s seconds=%g kissat=%s\n",
                kwrap_kissat_outcome, kwrap_kissat_seconds, kissat_buf);
      }
      /* Plain sequential fallback on the original clauses with the
       * remaining budget (main.cpp:3816-3838); also the resolution
       * path for a discarded unverified UNSAT under a proof
       * requirement (the main solver already has recording enabled
       * from the common proof setup, exactly as configure_proof
       * leaves it). */
      if (!kwrap_done && !transform_oom && !transform_error_set) {
        double remaining_now =
            time_limit <= 0
                ? INFINITY
                : time_limit - (double)(cf_now_ns() - started_ns) / 1000000000.0;
        if (remaining_now <= 0.001) {
          snprintf(kwrap_plain_outcome, sizeof(kwrap_plain_outcome), "skipped-budget");
          kwrap_result = CF_RESULT_UNKNOWN;
        } else {
          int32_t reserve_vars = declared_variables < CF_KHEADER_RESERVE_CAP
                                     ? declared_variables
                                     : CF_KHEADER_RESERVE_CAP;
          if (!cf_feed_cnf_formula(solver, &transform_original, reserve_vars)) {
            transform_oom = true;
          } else {
            uint64_t plain_started_ns = cf_now_ns();
            if (kwrap_progress_enabled)
              cf_set_progress_observer(solver, cf_progress_observer, &kwrap_progress);
            kwrap_result = cf_solve(solver);
            if (kwrap_progress_enabled)
              cf_set_progress_observer(solver, NULL, NULL);
            kwrap_plain_seconds =
                (double)(cf_now_ns() - plain_started_ns) / 1000000000.0;
            snprintf(kwrap_plain_outcome, sizeof(kwrap_plain_outcome), "%s",
                     kwrap_result == CF_RESULT_SAT     ? "sat"
                     : kwrap_result == CF_RESULT_UNSAT ? "unsat"
                                                       : "unknown");
            if (kwrap_result == CF_RESULT_SAT || kwrap_result == CF_RESULT_UNSAT)
              snprintf(kwrap_winning_slice, sizeof(kwrap_winning_slice), "plain");
          }
        }
        fprintf(stderr, "c kissat-wrapper slice=plain outcome=%s seconds=%g\n",
                kwrap_plain_outcome, kwrap_plain_seconds);
      }
      fprintf(stderr, "c kissat-wrapper winning_slice=%s result=%s\n",
              kwrap_winning_slice,
              kwrap_result == CF_RESULT_SAT     ? "sat"
              : kwrap_result == CF_RESULT_UNSAT ? "unsat"
                                                : "unknown");
      transform_preset = true;
      preset_result = kwrap_result;
    }
  } else if (use_cubes) {
    /* Cube branch (main.cpp:4081-4095; Phase 11b): materialize the
     * CNF and run cf_cube_search with the remaining --time-limit as
     * its deadline. The verdict/stats/model/certificate are copied
     * out for emission below (cube_result in cdcl). With the
     * sequential --symmetry rewrite applied, the stream here is
     * the satsuma output: the solved id binds from it and the
     * original id + enc_* from input_path, and the SAT model is
     * handed to the symmetry projection through solver->model. */
    int load_rc = cf_cnf_load_dimacs(input, &transform_original, &declared_variables);
    parsed = load_rc == CF_CNF_LOAD_OK;
    transform_load_oom = load_rc == CF_CNF_LOAD_OOM;
    cubes_used = true;
    if (parsed) {
      size_t ci;
      if (declared_variables > CF_KMAX_DENSE_VAR) {
        fprintf(stderr,
                "c dense-cap: declared variables %" PRId32
                " exceeds the dense-variable cap %d (1<<24); dense storage/model "
                "emission capped at %d, verdict/exit semantics unchanged\n",
                declared_variables, CF_KMAX_DENSE_VAR, CF_KMAX_DENSE_VAR);
      }
      for (ci = 0; ci < transform_original.len; ci++) {
        size_t n = transform_original.clauses[ci].len;
        parse_ctx.enc_clauses++;
        parse_ctx.enc_lits += n;
        if (n == 1) parse_ctx.enc_len1++;
        else if (n == 2) parse_ctx.enc_len2++;
        else if (n == 3) parse_ctx.enc_len3++;
        else if (n >= 4 && n <= 7) parse_ctx.enc_len4_7++;
        else if (n >= 8) parse_ctx.enc_len8plus++;
        if (n > parse_ctx.enc_maxlen) parse_ctx.enc_maxlen = n;
      }
      transform_original_maxvar = cf_cnf_max_variable(&transform_original);
      cf_cnf_formula_id_hex(&transform_original, declared_variables,
                            transform_id_solved);
      transform_ids = true;
      if (symmetry_applied) {
        CfCnfFormula sym_orig;
        CfCnfInput sym_in;
        char sym_err[256];
        int32_t sym_decl = 0;
        int sym_rc;
        cf_cnf_formula_init(&sym_orig);
        memset(&sym_in, 0, sizeof(sym_in));
        sym_err[0] = '\0';
        memcpy(transform_id_original, transform_id_solved,
               sizeof(transform_id_original));
        if (input_path != NULL &&
            cf_open_cnf_input(input_path, &sym_in, sym_err, sizeof(sym_err))) {
          sym_rc = cf_cnf_load_dimacs(sym_in.file, &sym_orig, &sym_decl);
          cf_close_cnf_input(&sym_in);
          if (sym_rc == CF_CNF_LOAD_OK) {
            cf_cnf_formula_id_hex(&sym_orig, sym_decl, transform_id_original);
            symmetry_original_declared = sym_decl;
            parse_ctx.enc_clauses = 0;
            parse_ctx.enc_lits = 0;
            parse_ctx.enc_len1 = 0;
            parse_ctx.enc_len2 = 0;
            parse_ctx.enc_len3 = 0;
            parse_ctx.enc_len4_7 = 0;
            parse_ctx.enc_len8plus = 0;
            parse_ctx.enc_maxlen = 0;
            for (ci = 0; ci < sym_orig.len; ci++) {
              size_t n = sym_orig.clauses[ci].len;
              parse_ctx.enc_clauses++;
              parse_ctx.enc_lits += n;
              if (n == 1) parse_ctx.enc_len1++;
              else if (n == 2) parse_ctx.enc_len2++;
              else if (n == 3) parse_ctx.enc_len3++;
              else if (n >= 4 && n <= 7) parse_ctx.enc_len4_7++;
              else if (n >= 8) parse_ctx.enc_len8plus++;
              if (n > parse_ctx.enc_maxlen) parse_ctx.enc_maxlen = n;
            }
          } else if (sym_rc == CF_CNF_LOAD_OOM) {
            transform_oom = true;
          }
        }
        cf_cnf_formula_free(&sym_orig);
      } else {
        memcpy(transform_id_original, transform_id_solved,
               sizeof(transform_id_original));
      }
      {
        CfCubeSearchOptions copts = cf_cube_search_options_default();
        CfCubeSearchResult cres;
        bool cube_ok;
        copts.workers = cube_workers;
        copts.split_seconds = cube_split_seconds;
        copts.max_depth = cube_depth;
        copts.lookahead_candidates = cube_lookahead;
        copts.share = cube_share;
        copts.lrup = cube_lrup_path != NULL;
        copts.root_worker = cube_root_worker;
        copts.cube_inprocessing = cube_inprocess;
        copts.memory_limit_bytes = cube_memory_bytes;
        copts.seed = opt.seed;
        if (time_limit > 0) {
          double elapsed_s =
              (double)(cf_now_ns() - started_ns) / 1000000000.0;
          double remaining_s = time_limit - elapsed_s;
          copts.time_limit_seconds = remaining_s < 0.001 ? 0.001 : remaining_s;
        }
        cf_cube_search_result_init(&cres);
        cube_ok = cf_cube_search(&transform_original, declared_variables,
                                 &copts, &opt, &cres);
        if (cres.oom || (!cube_ok && !cres.failed)) {
          transform_oom = true;
        } else if (cres.failed) {
          snprintf(transform_error, sizeof(transform_error), "%s", cres.error);
          transform_error_set = true;
        } else {
          transform_preset = true;
          preset_result = cres.status;
          solver->stats = cres.stats;
          if (cres.status == CF_RESULT_SAT) {
            if (symmetry_applied) {
              /* Hand the model to the symmetry projection below
               * (it reads solver->model, main.cpp:4517 model). */
              CfIntVec_free(&solver->model);
              memset(&solver->model, 0, sizeof(solver->model));
              for (ci = 0; ci < cres.model.len; ci++)
                (void)CfIntVec_push(&solver->model, cres.model.data[ci]);
            }
            CfIntVec_free(&transform_assignment);
            transform_assignment = cres.model;
            memset(&cres.model, 0, sizeof(cres.model));
            cube_have_model = true;
          }
        }
        cube_keep = cres;
        memset(&cres, 0, sizeof(cres));
        cf_cube_search_result_free(&cres);
      }
    }
  } else if (any_competitive) {
    /* Competitive branch (main.cpp:4096-4436, part-A surface):
     * materialize the CNF, race it via cf_competitive_search, apply
     * the method-agnostic discard (a competitive UNSAT under a proof
     * request is discarded and re-solved sequentially with proof
     * recording on the main solver, exactly as upstream -- verified
     * kissat/farkas/GF2 exceptions are Phase 11B lanes), else preset
     * the candidate verdict/stats/model for emission below. */
    int load_rc = cf_cnf_load_dimacs(input, &transform_original, &declared_variables);
    parsed = load_rc == CF_CNF_LOAD_OK;
    transform_load_oom = load_rc == CF_CNF_LOAD_OOM;
    if (parsed) {
      size_t ci;
      if (declared_variables > CF_KMAX_DENSE_VAR) {
        fprintf(stderr,
                "c dense-cap: declared variables %" PRId32
                " exceeds the dense-variable cap %d (1<<24); dense storage/model "
                "emission capped at %d, verdict/exit semantics unchanged\n",
                declared_variables, CF_KMAX_DENSE_VAR, CF_KMAX_DENSE_VAR);
      }
      for (ci = 0; ci < transform_original.len; ci++) {
        size_t n = transform_original.clauses[ci].len;
        parse_ctx.enc_clauses++;
        parse_ctx.enc_lits += n;
        if (n == 1) parse_ctx.enc_len1++;
        else if (n == 2) parse_ctx.enc_len2++;
        else if (n == 3) parse_ctx.enc_len3++;
        else if (n >= 4 && n <= 7) parse_ctx.enc_len4_7++;
        else if (n >= 8) parse_ctx.enc_len8plus++;
        if (n > parse_ctx.enc_maxlen) parse_ctx.enc_maxlen = n;
      }
      transform_original_maxvar = cf_cnf_max_variable(&transform_original);
      cf_cnf_formula_id_hex(&transform_original, declared_variables,
                            transform_id_original);
      memcpy(transform_id_solved, transform_id_original, sizeof(transform_id_solved));
      transform_ids = true;
      {
        CfCompetitiveOptions copts;
        CfCompetitiveResult cres;
        bool proof_backed_required_c =
            proof_path != NULL || lrup_path != NULL || certified;
        bool comp_ok;
        memset(&copts, 0, sizeof(copts));
        copts.specialists = comp_specialists;
        copts.iterative_symmetry = comp_iterative;
        copts.cascade = comp_cascade;
        copts.sharing_portfolio = comp_sharing;
        copts.xor_gauss = comp_xor;
        copts.feature_transform = comp_feature;
        copts.binary_factor = comp_binary;
        copts.max_threads = comp_threads_arg;
        copts.router_shadow = comp_router_shadow;
        copts.proof_requested = proof_backed_required_c;
        copts.certified = certified;
        copts.seed = opt.seed;
        copts.binary_factor_gate_pct = binary_factor_gate;
        copts.elimsub_lane = cf_env_equals("SYNSAT_EXPERIMENT_ELIMSUB_LANE", "1");
        copts.combo_lane = cf_env_equals("SYNSAT_EXPERIMENT_COMBO_LANE", "1");
        copts.binary_factor_inprocess_lane =
            cf_env_equals("SYNSAT_EXPERIMENT_FACTOR_ELIM", "1");
        copts.satsuma_lane = satsuma_lane_wired;
        copts.satsuma_path =
            satsuma_lane_wired ? satsuma_lane_path_buf : NULL;
        copts.kissat_lane = kissat_lane_wired;
        copts.kissat_proof_lane = kissat_proof_lane_wired;
        copts.kissat_seed_lane = kissat_seed_lane_wired;
        copts.kissat_path =
            (kissat_lane_wired || kissat_proof_lane_wired ||
             kissat_seed_lane_wired)
                ? kissat_lane_path_buf
                : NULL;
        copts.kissat_seed = (int64_t)kissat_seed_env;
        copts.kissat_proof_preference =
            auto_kissat_lane && auto_kissat_proof_lane &&
            !kissat_proof_preference_killed;
        copts.kissat_input_path =
            (input_path != NULL && !symmetry_applied &&
             cf_is_plain_dimacs_passthrough(input_path))
                ? input_path
                : NULL;
        copts.kissat_proof_retain_text =
            (proof_path != NULL && lrup_path == NULL) ||
            (certified && proof_path == NULL && lrup_path == NULL);
        copts.kissat_proof_emit_eligible = copts.kissat_proof_retain_text;
        copts.farkas_lane = farkas_lane_default;
        copts.farkas_formula_id_original = transform_id_original;
        copts.gf2_formula_id_original = transform_id_original;
        copts.farkas_retain_cert_text =
            !lrup_binary && (proof_path != NULL || lrup_path != NULL) &&
            !cf_env_equals("SYNSAT_NO_FARKAS_CERT_RETAIN", "1");
        copts.gf2_proof_mode =
            cf_env_equals("SYNSAT_NO_GF2_PROOF_RETAIN", "1")
                ? 0
                : (lrup_path != NULL ? (lrup_binary ? 2 : 1) : 0);
        if (time_limit > 0) {
          double elapsed_s =
              (double)(cf_now_ns() - started_ns) / 1000000000.0;
          double remaining_s = time_limit - elapsed_s;
          copts.time_limit_seconds = remaining_s < 0.001 ? 0.001 : remaining_s;
        }
        cf_competitive_result_init(&cres);
        comp_ok = cf_competitive_search(&transform_original,
                                        declared_variables, &copts, &opt,
                                        stderr, &cres);
        snprintf(competitive_method, sizeof(competitive_method), "%s",
                 cres.method);
        /* Dense-cap refusal (Phase 13 PF2, competitive_search.cpp
         * solve_formula -> Solver::ensure_variable throw): a race
         * over a declared count above CF_KMAX_DENSE_VAR refuses in
         * cdcl with the budget line below (printed by the common
         * transform-error exit as "synsat: <what>", exit 2), never
         * reaching verdict emission. The refusal supersedes the
         * oom/failed channels and any dense-lane verdict; sparse
         * detector wins that precede the throw upstream are exempt
         * (see cf_competitive_dense_cap_exempt). The parse-time
         * dense-cap diagnostic above has already been emitted,
         * exactly as upstream's read_dimacs note precedes the
         * throw. Plain (non-competitive) over-cap solves are NOT
         * refused -- upstream's plain paths clamp and solve. */
        if (declared_variables > CF_KMAX_DENSE_VAR &&
            !cf_competitive_dense_cap_exempt(
                &cres, proof_backed_required_c,
                !(copts.cascade || copts.sharing_portfolio))) {
          snprintf(transform_error, sizeof(transform_error),
                   "variable count exceeds the dense storage budget (cap %d)",
                   CF_KMAX_DENSE_VAR);
          transform_error_set = true;
        } else if (cres.oom || (!comp_ok && !cres.failed)) {
          transform_oom = true;
        } else if (cres.failed) {
          snprintf(transform_error, sizeof(transform_error), "%s", cres.error);
          transform_error_set = true;
        } else {
          bool used = cres.status == CF_RESULT_SAT ||
                      (cres.status == CF_RESULT_UNSAT &&
                       !proof_backed_required_c);
          /* Verified-win acceptance exceptions (main.cpp:4161-4418):
           * farkas-lane, kissat-proof-lane and GF(2) builder-retain
           * UNSAT wins under proof_backed_required are kept only via
           * the upstream emit/recheck paths; everything else discards
           * and re-solves below. */
          if (!used && cres.status == CF_RESULT_UNSAT &&
              proof_backed_required_c && !symmetry_applied &&
              strcmp(cres.method, "farkas-lane") == 0 && cres.farkas_verified &&
              cres.farkas_formula_id[0] != '\0' &&
              strcmp(cres.farkas_formula_id, transform_id_original) == 0 &&
              strcmp(cres.farkas_formula_id_original, transform_id_original) ==
                  0) {
            if (proof_path == NULL && lrup_path == NULL) {
              used = true;
              competitive_farkas_bound = true;
              fprintf(stderr,
                      "c farkas-lane certified: verified UNSAT accepted "
                      "without sequential re-solve\n");
            } else if (!lrup_binary && cres.farkas_cert_text != NULL) {
              const char* cert_path =
                  proof_path != NULL ? proof_path : lrup_path;
              bool emitted = cf_write_text_file(
                  cert_path, cres.farkas_cert_text, cres.farkas_cert_text_len);
              bool rechecked = false;
              char recheck_failure[256] = "";
              if (emitted) {
                size_t written_len = 0;
                char* written =
                    cf_read_whole_file_main(cert_path, &written_len);
                if (written != NULL) {
                  CfCnf ccnf;
                  if (cf_build_ccnf(&transform_original, declared_variables,
                                    &ccnf)) {
                    if (strcmp(cres.farkas_cert_format, "farkas-staged") == 0) {
                      CfFarkasStagedCheckResult r = cf_check_farkas_staged_text(
                          &ccnf, written, written_len, transform_id_original);
                      rechecked = r.ok && r.refuted;
                      snprintf(recheck_failure, sizeof(recheck_failure), "%s",
                               r.message);
                    } else {
                      CfFarkasCheckResult r = cf_check_farkas_text(
                          &ccnf, written, written_len, transform_id_original);
                      rechecked = r.ok && r.refuted;
                      snprintf(recheck_failure, sizeof(recheck_failure), "%s",
                               r.message);
                    }
                    cf_cnf_free(&ccnf);
                  }
                  free(written);
                } else {
                  snprintf(recheck_failure, sizeof(recheck_failure),
                           "cannot reopen written proof");
                }
              }
              if (emitted && rechecked) {
                used = true;
                competitive_farkas_bound = true;
                competitive_farkas_emitted = true;
                fprintf(stderr,
                        "c farkas-lane cert emitted to %s bytes %zu format=%s; "
                        "verified win accepted without sequential re-solve "
                        "(proof_emitted=false: Farkas cert, not DRUP/LRUP)\n",
                        cert_path, cres.farkas_cert_text_len,
                        cres.farkas_cert_format[0] != '\0'
                            ? cres.farkas_cert_format
                            : "farkas-v1");
              } else {
                fprintf(stderr,
                        "c farkas-lane cert emit failed (%s); discarding win "
                        "and re-solving sequentially\n",
                        !emitted ? "write error" : recheck_failure);
              }
            } else {
              fprintf(stderr,
                      "c farkas-lane UNSAT discarded (proof file requested; "
                      "Farkas certificate is not DRUP/LRUP): re-solving "
                      "sequentially\n");
            }
          }
          if (!used && cres.status == CF_RESULT_UNSAT &&
              proof_backed_required_c &&
              strcmp(cres.method, "kissat-proof-lane") == 0 &&
              (cres.proof_verified || cres.proof_text != NULL)) {
            if (proof_path == NULL && lrup_path == NULL) {
              if (cres.proof_verified) {
                used = true;
                competitive_proof_verified = true;
                fprintf(stderr,
                        "c kissat-proof-lane certified: verified UNSAT "
                        "accepted without sequential re-solve\n");
              } else {
                size_t lemmas = 0, failed = 0;
                char msg[256] = "";
                if (cf_recheck_drup_text(&transform_original, declared_variables,
                                         cres.proof_text, cres.proof_text_len,
                                         &lemmas, &failed, msg,
                                         sizeof(msg))) {
                  used = true;
                  competitive_proof_verified = true;
                  fprintf(stderr,
                          "c kissat-proof-lane certified: retained proof "
                          "checked by caller (lemmas %zu); verified UNSAT "
                          "accepted without sequential re-solve\n",
                          lemmas);
                } else {
                  fprintf(stderr,
                          "c kissat-proof-lane certified: retained proof "
                          "failed caller check (failed_lemma=%zu message=%s); "
                          "discarding win and re-solving sequentially\n",
                          failed, msg);
                }
              }
            } else if (proof_path != NULL && lrup_path == NULL) {
              if (cres.proof_text != NULL) {
                bool emitted = cf_write_text_file(proof_path, cres.proof_text,
                                                  cres.proof_text_len);
                bool rechecked = false;
                size_t lemmas = 0, failed = 0;
                char msg[256] = "cannot reopen written proof";
                if (emitted)
                  rechecked = cf_recheck_drup_file(
                      &transform_original, declared_variables, proof_path,
                      &lemmas, &failed, msg, sizeof(msg));
                if (emitted && rechecked) {
                  used = true;
                  competitive_kissat_emitted = true;
                  competitive_proof_verified = true;
                  fprintf(stderr,
                          "c kissat-proof-lane proof emitted to %s bytes %zu "
                          "rechecked_lemmas %zu; verified win accepted "
                          "without sequential re-solve\n",
                          proof_path, cres.proof_text_len, lemmas);
                } else {
                  fprintf(stderr,
                          "c kissat-proof-lane proof emit failed (%s); "
                          "discarding win and re-solving sequentially\n",
                          !emitted ? "write error" : msg);
                }
              } else {
                fprintf(stderr,
                        "c kissat-proof-lane proof emit skipped (no retained "
                        "proof text: over cap or retention unavailable); "
                        "discarding win and re-solving sequentially\n");
              }
            } else {
              fprintf(stderr,
                      "c kissat-proof-lane UNSAT discarded (LRUP/cube-LRUP "
                      "format requested; DRUP text does not convert): "
                      "re-solving sequentially\n");
            }
          }
          if (!used && cres.status == CF_RESULT_UNSAT &&
              proof_backed_required_c && !symmetry_applied &&
              strcmp(cres.method, "xor-gauss") == 0 &&
              cres.gf2_proof_retained && lrup_path != NULL &&
              proof_path == NULL) {
            bool emitted = false;
            size_t emitted_bytes = 0;
            {
              FILE* pf = NULL;
#if defined(_WIN32)
              if (fopen_s(&pf, lrup_path, "wb") == 0) {
#else
              pf = fopen(lrup_path, "wb");
              if (pf != NULL) {
#endif
                char werr[256] = "";
                if (strcmp(cres.gf2_proof_kind, "prim") == 0) {
                  /* Standalone absolute-ID writers (the cf_lrup_log
                   * chunk writers use the cube-package framing). */
                  CfXorGaussPrimProofResult shim;
                  memset(&shim, 0, sizeof(shim));
                  shim.proof_log = cres.gf2_proof_log;
                  emitted = lrup_binary
                                ? cf_xor_gauss_prim_proof_write_binary(
                                      pf, &shim,
                                      (uint64_t)cres.gf2_proof_inputs, werr,
                                      sizeof(werr))
                                : cf_xor_gauss_prim_proof_write_text(
                                      pf, &shim,
                                      (uint64_t)cres.gf2_proof_inputs, werr,
                                      sizeof(werr));
                } else if (strcmp(cres.gf2_proof_kind, "super") == 0 &&
                           !lrup_binary) {
                  emitted = cres.gf2_super_text_len == 0 ||
                            fwrite(cres.gf2_super_text, 1,
                                   cres.gf2_super_text_len, pf) ==
                                cres.gf2_super_text_len;
                }
                if (fclose(pf) != 0) emitted = false;
              }
            }
            {
              size_t wl = 0;
              char* wt = cf_read_whole_file_main(lrup_path, &wl);
              if (wt != NULL) {
                emitted_bytes = wl;
                free(wt);
              }
            }
            {
              bool rechecked = false;
              size_t lemmas = 0;
              char msg[256] = "cannot reopen written proof";
              char failbuf[300] = "";
              if (emitted)
                rechecked = cf_recheck_lrup_file(
                    &transform_original, declared_variables, lrup_path,
                    lrup_binary && strcmp(cres.gf2_proof_kind, "prim") == 0,
                    &lemmas, msg, sizeof(msg));
              if (emitted && rechecked) {
                used = true;
                competitive_gf2_emitted = true;
                fprintf(stderr,
                        "c xor-gauss competitive proof emitted to %s kind=%s "
                        "bytes %zu rechecked_lemmas %zu; verified win accepted "
                        "without sequential re-solve\n",
                        lrup_path, cres.gf2_proof_kind, emitted_bytes, lemmas);
              } else {
                snprintf(failbuf, sizeof(failbuf), "%s",
                         !emitted ? "write error" : msg);
                fprintf(stderr,
                        "c xor-gauss competitive proof emit failed (%s); "
                        "discarding win and re-solving sequentially\n",
                        failbuf);
              }
            }
          }
          if (used && cres.status == CF_RESULT_UNSAT &&
              strcmp(cres.method, "farkas-lane") == 0 && cres.farkas_verified &&
              strcmp(cres.farkas_formula_id, transform_id_original) == 0 &&
              strcmp(cres.farkas_formula_id_original, transform_id_original) ==
                  0)
            competitive_farkas_bound = true;
          if (used && cres.status == CF_RESULT_UNSAT &&
              strcmp(cres.method, "xor-gauss") == 0 && cres.gf2_verified &&
              strcmp(cres.gf2_formula_id, transform_id_original) == 0 &&
              strcmp(cres.gf2_formula_id_original, transform_id_original) == 0)
            competitive_gf2_bound = true;
          if (used && cres.status == CF_RESULT_UNSAT &&
              strcmp(cres.method, "kissat-proof-lane") == 0 &&
              cres.proof_verified)
            competitive_proof_verified = true;
          transform_preset = true;
          if (used) {
            competitive_used = true;
            solver->stats = cres.stats;
            preset_result = cres.status;
            if (cres.formula_id_solved[0] != '\0')
              memcpy(transform_id_solved, cres.formula_id_solved,
                     sizeof(transform_id_solved));
            if (cres.status == CF_RESULT_UNSAT)
              competitive_unproved_refuted = true;
            if (cres.status == CF_RESULT_SAT) {
              CfIntVec_free(&transform_assignment);
              transform_assignment = cres.model;
              memset(&cres.model, 0, sizeof(cres.model));
              competitive_have_model = true;
            }
          } else if (cres.status == CF_RESULT_UNSAT) {
            /* Method-agnostic discard (main.cpp:4427-4435): re-solve
             * sequentially with proof recording on the main solver
             * (recording was enabled before parsing); a SAT here
             * disagrees with the discarded UNSAT and errors. */
            int32_t reserve_vars = declared_variables < CF_KHEADER_RESERVE_CAP
                                       ? declared_variables
                                       : CF_KHEADER_RESERVE_CAP;
            if (!cf_feed_cnf_formula(solver, &transform_original,
                                     reserve_vars)) {
              transform_oom = true;
            } else {
              CfProgress comp_progress;
              bool comp_progress_enabled = false;
              const char* comp_progress_source = NULL;
              int resolve_result;
              cf_progress_state(progress_override, &comp_progress_enabled,
                                &comp_progress_source);
              (void)comp_progress_source;
              memset(&comp_progress, 0, sizeof(comp_progress));
              comp_progress.started_ns = cf_now_ns();
              comp_progress.last_publish_ns = comp_progress.started_ns;
              comp_progress.time_limit = time_limit;
              if (comp_progress_enabled)
                cf_set_progress_observer(solver, cf_progress_observer,
                                         &comp_progress);
              resolve_result = cf_solve(solver);
              if (comp_progress_enabled)
                cf_set_progress_observer(solver, NULL, NULL);
              if (resolve_result == CF_RESULT_SAT) {
                snprintf(transform_error, sizeof(transform_error),
                         "competitive UNSAT result disagrees with the "
                         "original CNF");
                transform_error_set = true;
                preset_result = CF_RESULT_UNKNOWN;
              } else {
                preset_result = resolve_result;
              }
            }
          } else {
            solver->stats = cres.stats;
            preset_result = CF_RESULT_UNKNOWN;
          }
        }
        /* Transfer the race result snapshot for verdict/stats emission
         * below (owned pointers move; the freed husk is empty). */
        comp_keep = cres;
        memset(&cres, 0, sizeof(cres));
        cf_competitive_result_free(&cres);
      }
    }
  } else if (xor_gauss) {
    /* Sequential xor-gauss branch (main.cpp:3857-3980, with the
     * feature-transform chain at :3982-4020): materialize the CNF,
     * run analyze_xor_gauss (no deadline), print the detector line,
     * then either preset UNSAT from a handled inconsistent system
     * (prim LRUP builder under --lrup/--lrup-binary, super
     * DEFINE+GAUSS builder under text --lrup, Tier-C checker PASS
     * with no proof file, or the unverified accept when Tier-C
     * abstains) or fall through: binary super-only under
     * --lrup-binary and builder failures solve the original with
     * proof recording, consistent systems chain into
     * --feature-transform when present. --binary-factor combined
     * with --xor-gauss was refused above; --proof likewise. */
    int load_rc = cf_cnf_load_dimacs(input, &transform_original, &declared_variables);
    parsed = load_rc == CF_CNF_LOAD_OK;
    transform_load_oom = load_rc == CF_CNF_LOAD_OOM;
    if (parsed) {
      size_t ci;
      bool gauss_handled = false;
      if (declared_variables > CF_KMAX_DENSE_VAR) {
        fprintf(stderr,
                "c dense-cap: declared variables %" PRId32
                " exceeds the dense-variable cap %d (1<<24); dense storage/model "
                "emission capped at %d, verdict/exit semantics unchanged\n",
                declared_variables, CF_KMAX_DENSE_VAR, CF_KMAX_DENSE_VAR);
      }
      for (ci = 0; ci < transform_original.len; ci++) {
        size_t n = transform_original.clauses[ci].len;
        parse_ctx.enc_clauses++;
        parse_ctx.enc_lits += n;
        if (n == 1) parse_ctx.enc_len1++;
        else if (n == 2) parse_ctx.enc_len2++;
        else if (n == 3) parse_ctx.enc_len3++;
        else if (n >= 4 && n <= 7) parse_ctx.enc_len4_7++;
        else if (n >= 8) parse_ctx.enc_len8plus++;
        if (n > parse_ctx.enc_maxlen) parse_ctx.enc_maxlen = n;
      }
      transform_original_maxvar = cf_cnf_max_variable(&transform_original);
      cf_cnf_formula_id_hex(&transform_original, declared_variables,
                            transform_id_original);
      memcpy(transform_id_solved, transform_id_original, sizeof(transform_id_solved));
      transform_ids = true;
      if (symmetry_applied) {
        /* The materialized cnf is the satsuma rewrite
         * (main.cpp:3853-3855): bind the original id from
         * input_path and re-count enc_* over the original (the
         * stats-emission re-read upstream). */
        CfCnfFormula sym_orig;
        CfCnfInput sym_in;
        char sym_err[256];
        int32_t sym_decl = 0;
        int sym_rc;
        cf_cnf_formula_init(&sym_orig);
        memset(&sym_in, 0, sizeof(sym_in));
        sym_err[0] = '\0';
        if (input_path != NULL &&
            cf_open_cnf_input(input_path, &sym_in, sym_err, sizeof(sym_err))) {
          sym_rc = cf_cnf_load_dimacs(sym_in.file, &sym_orig, &sym_decl);
          cf_close_cnf_input(&sym_in);
          if (sym_rc == CF_CNF_LOAD_OK) {
            /* reuses the xor branch's ci (declared at its top) */
            cf_cnf_formula_id_hex(&sym_orig, sym_decl, transform_id_original);
            symmetry_original_declared = sym_decl;
            parse_ctx.enc_clauses = 0;
            parse_ctx.enc_lits = 0;
            parse_ctx.enc_len1 = 0;
            parse_ctx.enc_len2 = 0;
            parse_ctx.enc_len3 = 0;
            parse_ctx.enc_len4_7 = 0;
            parse_ctx.enc_len8plus = 0;
            parse_ctx.enc_maxlen = 0;
            for (ci = 0; ci < sym_orig.len; ci++) {
              size_t n = sym_orig.clauses[ci].len;
              parse_ctx.enc_clauses++;
              parse_ctx.enc_lits += n;
              if (n == 1) parse_ctx.enc_len1++;
              else if (n == 2) parse_ctx.enc_len2++;
              else if (n == 3) parse_ctx.enc_len3++;
              else if (n >= 4 && n <= 7) parse_ctx.enc_len4_7++;
              else if (n >= 8) parse_ctx.enc_len8plus++;
              if (n > parse_ctx.enc_maxlen) parse_ctx.enc_maxlen = n;
            }
          } else if (sym_rc == CF_CNF_LOAD_OOM) {
            transform_oom = true;
          }
        }
        cf_cnf_formula_free(&sym_orig);
      }
      {
        uint64_t gauss_started_ns = cf_now_ns();
        bool analyzed = cf_analyze_xor_gauss(&transform_original, 0, 6, 200000,
                                             0, NULL, &xor_result);
        double gauss_seconds =
            (double)(cf_now_ns() - gauss_started_ns) / 1000000000.0;
        if (!analyzed) {
          transform_oom = true;
        } else {
          /* GE harvest merge (main.cpp add_xor_ge): the counters
           * travel in solver->stats so --stats-json reports them
           * exactly as the cdcl merge into its Stats does. */
          solver->stats.ge_rows_touched += xor_result.ge_rows_touched;
          solver->stats.ge_row_entries_scanned +=
              xor_result.ge_row_entries_scanned;
          solver->stats.ge_wordops += xor_result.ge_wordops;
          solver->stats.ge_det_visits_prim += xor_result.ge_det_visits_prim;
          solver->stats.ge_det_visits_win += xor_result.ge_det_visits_win;
          solver->stats.ge_abstain_cap_visits_prim +=
              xor_result.ge_abstain_cap_visits_prim;
          solver->stats.ge_abstain_cap_visits_win +=
              xor_result.ge_abstain_cap_visits_win;
          solver->stats.ge_abstain_matrix_cap += xor_result.ge_abstain_matrix_cap;
          printf("c xor-gauss blocks=%zu super_vars=%zu rank=%zu "
                 "prim_blocks=%zu prim_vars=%zu prim_rank=%zu "
                 "prim_inconsistent=%d inconsistent=%d seconds=%g\n",
                 xor_result.blocks, xor_result.super_vars, xor_result.rank,
                 xor_result.prim_blocks, xor_result.prim_vars,
                 xor_result.prim_rank, xor_result.prim_inconsistent ? 1 : 0,
                 xor_result.inconsistent ? 1 : 0, gauss_seconds);
          fflush(stdout);
          if (xor_result.inconsistent) {
            if ((lrup_path != NULL || certified) && xor_result.prim_inconsistent) {
              uint64_t proof_started_ns = cf_now_ns();
              bool built_ok = cf_build_xor_gauss_prim_proof(
                  &transform_original, NULL, &xor_prim_result);
              double proof_seconds =
                  (double)(cf_now_ns() - proof_started_ns) / 1000000000.0;
              if (!built_ok) {
                transform_oom = true;
              } else {
                printf("c xor-gauss proof available=%d dependency=%zu "
                       "resolvents=%zu seconds=%g\n",
                       xor_prim_result.proof_available ? 1 : 0,
                       xor_prim_result.dependency_size,
                       xor_prim_result.resolvents, proof_seconds);
                fflush(stdout);
                if (xor_prim_result.proof_available) {
                  xor_prim_proved = true;
                  gauss_handled = true;
                } else if (xor_prim_result.failure[0] != '\0') {
                  printf("c xor-gauss proof unavailable: %s; falling back "
                         "to proof-recording solve\n",
                         xor_prim_result.failure);
                  fflush(stdout);
                }
              }
            } else if ((lrup_path != NULL || certified) &&
                       !xor_result.prim_inconsistent && !lrup_binary) {
              uint64_t proof_started_ns = cf_now_ns();
              bool built_ok = cf_build_xor_gauss_super_proof(
                  &transform_original, NULL, declared_variables,
                  &xor_super_result);
              double proof_seconds =
                  (double)(cf_now_ns() - proof_started_ns) / 1000000000.0;
              if (!built_ok) {
                transform_oom = true;
              } else {
                printf("c xor-gauss super proof available=%d dependency=%zu "
                       "supers=%zu bytes=%zu seconds=%g\n",
                       xor_super_result.proof_available ? 1 : 0,
                       xor_super_result.dependency_size, xor_super_result.supers,
                       xor_super_result.text_len, proof_seconds);
                fflush(stdout);
                if (xor_super_result.proof_available) {
                  xor_super_proved = true;
                  gauss_handled = true;
                } else if (xor_super_result.failure[0] != '\0') {
                  printf("c xor-gauss super proof unavailable: %s; falling "
                         "back to proof-recording solve\n",
                         xor_super_result.failure);
                  fflush(stdout);
                }
              }
            } else if (lrup_path == NULL && !certified && symmetry_applied) {
              /* Tier-C is bound to the original CNF; with a symmetry
               * rewrite the cnf here is not the original, so the
               * unverified accept stands with no tierc line
               * (main.cpp:3939-3971). */
              xor_refuted = true;
              gauss_handled = true;
            } else if (lrup_path == NULL && !certified) {
              /* No proof file and no --certified: Tier-C producer +
               * checker gate (main.cpp:3928-3972). Under --certified
               * the builder branches above own this case (falling
               * through to the proof-recording solve on failure),
               * exactly as upstream. */
              bool tierc_proved = false;
              uint64_t tierc_started_ns = cf_now_ns();
              bool built_ok = cf_build_gf2_tierc_certificate(
                  &transform_original, NULL, &xor_tierc_result);
              double tierc_seconds =
                  (double)(cf_now_ns() - tierc_started_ns) / 1000000000.0;
              printf("c xor-gauss tierc available=%d system=%s dependency=%zu "
                     "W=%" PRIu64 " seconds=%g\n",
                     xor_tierc_result.available ? 1 : 0,
                     xor_tierc_result.system[0] != '\0' ? xor_tierc_result.system
                                                       : "-",
                     xor_tierc_result.dependency_size, xor_tierc_result.work,
                     tierc_seconds);
              fflush(stdout);
              if (built_ok && xor_tierc_result.available &&
                  transform_id_original[0] != '\0') {
                tierc_proved = true;
                gauss_handled = true;
              } else if (xor_tierc_result.failure[0] != '\0') {
                printf("c xor-gauss tierc unavailable: %s; unverified "
                       "refutation\n",
                       xor_tierc_result.failure);
                fflush(stdout);
              }
              if (!tierc_proved) {
                xor_refuted = true;
                gauss_handled = true;
              }
            }
            /* Remaining case: --lrup-binary with only the window
             * (super) system inconsistent falls through to the
             * proof-recording solve below (gauss_handled stays
             * false), as in cdcl. */
          }
          if (!transform_oom && gauss_handled) {
            transform_preset = true;
            preset_result = CF_RESULT_UNSAT;
          } else if (!transform_oom && feature_transform) {
            /* xor runs first; feature second when consistent
             * (main.cpp:3982). A handled inconsistency preset
             * above skips this stage entirely. */
            uint64_t feature_started_ns = cf_now_ns();
            bool fanlz = cf_analyze_feature_transform(
                &transform_original, declared_variables, 0, NULL,
                &feature_result);
            if (!fanlz) {
              transform_oom = true;
            } else {
              double feature_seconds =
                  (double)(cf_now_ns() - feature_started_ns) / 1000000000.0;
              int32_t reserve_vars;
              printf("c feature-transform blocks=%zu supers=%zu feature=%s "
                     "clauses=%zu->%zu seconds=%g\n",
                     feature_result.blocks, feature_result.supers,
                     feature_result.feature[0] != '\0' ? feature_result.feature
                                                       : "none",
                     feature_result.clauses_before, feature_result.clauses_after,
                     feature_seconds);
              fflush(stdout);
              if (feature_result.has_transform) {
                feature_applied = true;
                cf_cnf_formula_id_hex(&feature_result.transformed,
                                      feature_result.transformed_vars,
                                      transform_id_solved);
                if (dump_transformed_cnf_path != NULL && !transform_error_set) {
                  int dump_rc = cf_dump_transformed_clauses(
                      dump_transformed_cnf_path, input_path,
                      &feature_result.transformed, feature_result.transformed_vars,
                      transform_error, sizeof(transform_error));
                  if (dump_rc != CF_DUMP_OK) {
                    transform_error_set = true;
                    transform_oom = true;
                  } else {
                    dump_transformed_written = true;
                  }
                }
                reserve_vars = feature_result.transformed_vars <
                                       CF_KHEADER_RESERVE_CAP
                                   ? feature_result.transformed_vars
                                   : CF_KHEADER_RESERVE_CAP;
                if (!cf_feed_cnf_formula(solver, &feature_result.transformed,
                                          reserve_vars))
                  transform_oom = true;
              } else {
                reserve_vars = declared_variables < CF_KHEADER_RESERVE_CAP
                                   ? declared_variables
                                   : CF_KHEADER_RESERVE_CAP;
                if (!cf_feed_cnf_formula(solver, &transform_original,
                                          reserve_vars))
                  transform_oom = true;
              }
            }
          } else if (!transform_oom) {
            int32_t reserve_vars = declared_variables < CF_KHEADER_RESERVE_CAP
                                       ? declared_variables
                                       : CF_KHEADER_RESERVE_CAP;
            if (!cf_feed_cnf_formula(solver, &transform_original, reserve_vars))
              transform_oom = true;
          }
        }
      }
    }
  } else if (binary_factor) {
    int load_rc = cf_cnf_load_dimacs(input, &transform_original, &declared_variables);
    parsed = load_rc == CF_CNF_LOAD_OK;
    transform_load_oom = load_rc == CF_CNF_LOAD_OOM;
    if (parsed) {
      size_t ci;
      /* Dense-cap note (cf_on_header parity; header already read). */
      if (declared_variables > CF_KMAX_DENSE_VAR) {
        fprintf(stderr,
                "c dense-cap: declared variables %" PRId32
                " exceeds the dense-variable cap %d (1<<24); dense storage/model "
                "emission capped at %d, verdict/exit semantics unchanged\n",
                declared_variables, CF_KMAX_DENSE_VAR, CF_KMAX_DENSE_VAR);
      }
      /* enc_* histogram over the original clauses (cdcl recomputes
       * it by re-reading the input at stats emission; the values
       * are the same and stdin keeps the existing omission). */
      for (ci = 0; ci < transform_original.len; ci++) {
        size_t n = transform_original.clauses[ci].len;
        parse_ctx.enc_clauses++;
        parse_ctx.enc_lits += n;
        if (n == 1) parse_ctx.enc_len1++;
        else if (n == 2) parse_ctx.enc_len2++;
        else if (n == 3) parse_ctx.enc_len3++;
        else if (n >= 4 && n <= 7) parse_ctx.enc_len4_7++;
        else if (n >= 8) parse_ctx.enc_len8plus++;
        if (n > parse_ctx.enc_maxlen) parse_ctx.enc_maxlen = n;
      }
      transform_original_maxvar = cf_cnf_max_variable(&transform_original);
      cf_cnf_formula_id_hex(&transform_original, declared_variables,
                            transform_id_original);
      memcpy(transform_id_solved, transform_id_original, sizeof(transform_id_solved));
      transform_ids = true;
      {
        CfBinaryFactorOptions binary_options =
            cf_binary_factor_options_default();
        uint64_t binary_deadline_ns = 0;
        bool analyzed;
        binary_options.bound = binary_factor_bound;
        if (time_limit > 0) {
          double half_ns = time_limit * 0.5 * 1000000000.0;
          binary_deadline_ns =
              half_ns >= 9.0e18 ? UINT64_MAX
                                : cf_now_ns() + (uint64_t)half_ns;
        }
        analyzed = cf_analyze_binary_factor(&transform_original,
                                            declared_variables, &binary_options,
                                            binary_deadline_ns, NULL,
                                            &binary_result);
        if (!analyzed) {
          transform_oom = true;
        } else {
          int32_t reserve_vars;
          printf("c binary-factor aux=%zu binary_clauses=%zu->%zu seconds=%g\n",
                 binary_result.aux_vars, binary_result.binary_before,
                 binary_result.binary_after, binary_result.seconds);
          fflush(stdout);
          if (binary_result.has_transform) {
            binary_applied = true;
            cf_cnf_formula_id_hex(&binary_result.transformed,
                                  binary_result.transformed_vars,
                                  transform_id_solved);
            if (dump_transformed_cnf_path != NULL && !transform_error_set) {
              int dump_rc = cf_dump_transformed_clauses(
                  dump_transformed_cnf_path, input_path, &binary_result.transformed,
                  binary_result.transformed_vars, transform_error,
                  sizeof(transform_error));
              if (dump_rc != CF_DUMP_OK) {
                transform_error_set = true;
                transform_oom = true;
              } else {
                dump_transformed_written = true;
              }
            }
            reserve_vars = binary_result.transformed_vars <
                                   CF_KHEADER_RESERVE_CAP
                               ? binary_result.transformed_vars
                               : CF_KHEADER_RESERVE_CAP;
            if (!cf_feed_cnf_formula(solver, &binary_result.transformed,
                                     reserve_vars))
              transform_oom = true;
          } else {
            reserve_vars = declared_variables < CF_KHEADER_RESERVE_CAP
                               ? declared_variables
                               : CF_KHEADER_RESERVE_CAP;
            if (!cf_feed_cnf_formula(solver, &transform_original, reserve_vars))
              transform_oom = true;
          }
        }
      }
    }
  } else if (feature_transform) {
    /* Sequential pair-feature branch (main.cpp:3982-4020): materialize
     * the original CNF, analyze with NO deadline (the cdcl sequential
     * call passes none), print the detector line, then feed the
     * transformed CNF when a block factored or the original clauses
     * otherwise. Super-variables sit above max(declared, clause)
     * variables, so model projection below drops exactly them. */
    int load_rc = cf_cnf_load_dimacs(input, &transform_original, &declared_variables);
    parsed = load_rc == CF_CNF_LOAD_OK;
    transform_load_oom = load_rc == CF_CNF_LOAD_OOM;
    if (parsed) {
      size_t ci;
      /* Dense-cap note (cf_on_header parity; header already read). */
      if (declared_variables > CF_KMAX_DENSE_VAR) {
        fprintf(stderr,
                "c dense-cap: declared variables %" PRId32
                " exceeds the dense-variable cap %d (1<<24); dense storage/model "
                "emission capped at %d, verdict/exit semantics unchanged\n",
                declared_variables, CF_KMAX_DENSE_VAR, CF_KMAX_DENSE_VAR);
      }
      /* enc_* histogram over the original clauses (cdcl recomputes
       * it by re-reading the input at stats emission; the values
       * are the same and stdin keeps the existing omission). */
      for (ci = 0; ci < transform_original.len; ci++) {
        size_t n = transform_original.clauses[ci].len;
        parse_ctx.enc_clauses++;
        parse_ctx.enc_lits += n;
        if (n == 1) parse_ctx.enc_len1++;
        else if (n == 2) parse_ctx.enc_len2++;
        else if (n == 3) parse_ctx.enc_len3++;
        else if (n >= 4 && n <= 7) parse_ctx.enc_len4_7++;
        else if (n >= 8) parse_ctx.enc_len8plus++;
        if (n > parse_ctx.enc_maxlen) parse_ctx.enc_maxlen = n;
      }
      transform_original_maxvar = cf_cnf_max_variable(&transform_original);
      cf_cnf_formula_id_hex(&transform_original, declared_variables,
                            transform_id_original);
      memcpy(transform_id_solved, transform_id_original, sizeof(transform_id_solved));
      transform_ids = true;
      {
        uint64_t feature_started_ns = cf_now_ns();
        bool analyzed = cf_analyze_feature_transform(
            &transform_original, declared_variables, 0, NULL, &feature_result);
        if (!analyzed) {
          transform_oom = true;
        } else {
          int32_t reserve_vars;
          double feature_seconds =
              (double)(cf_now_ns() - feature_started_ns) / 1000000000.0;
          printf("c feature-transform blocks=%zu supers=%zu feature=%s "
                 "clauses=%zu->%zu seconds=%g\n",
                 feature_result.blocks, feature_result.supers,
                 feature_result.feature[0] != '\0' ? feature_result.feature
                                                   : "none",
                 feature_result.clauses_before, feature_result.clauses_after,
                 feature_seconds);
          fflush(stdout);
          if (feature_result.has_transform) {
            feature_applied = true;
            cf_cnf_formula_id_hex(&feature_result.transformed,
                                  feature_result.transformed_vars,
                                  transform_id_solved);
            if (dump_transformed_cnf_path != NULL && !transform_error_set) {
              int dump_rc = cf_dump_transformed_clauses(
                  dump_transformed_cnf_path, input_path, &feature_result.transformed,
                  feature_result.transformed_vars, transform_error,
                  sizeof(transform_error));
              if (dump_rc != CF_DUMP_OK) {
                transform_error_set = true;
                transform_oom = true;
              } else {
                dump_transformed_written = true;
              }
            }
            reserve_vars = feature_result.transformed_vars <
                                   CF_KHEADER_RESERVE_CAP
                               ? feature_result.transformed_vars
                               : CF_KHEADER_RESERVE_CAP;
            if (!cf_feed_cnf_formula(solver, &feature_result.transformed,
                                     reserve_vars))
              transform_oom = true;
          } else {
            reserve_vars = declared_variables < CF_KHEADER_RESERVE_CAP
                               ? declared_variables
                               : CF_KHEADER_RESERVE_CAP;
            if (!cf_feed_cnf_formula(solver, &transform_original, reserve_vars))
              transform_oom = true;
          }
        }
      }
    }
  } else {
    plain_sequential_branch = true;
    parse_ctx.lp_cnf =
        lp_guide_enabled && !symmetry_applied ? &lp_cnf_materialized : NULL;
    parsed = cf_read_dimacs(input, &declared_variables, &callbacks);
    if (parsed && symmetry_applied) {
      /* The streamed formula is the satsuma rewrite: solved id from
       * the streaming builder, original id + enc_* from input_path
       * (main.cpp:4454-4460; enc re-read at stats emission). */
      CfCnfFormula sym_orig;
      CfCnfInput sym_in;
      char sym_err[256];
      int32_t sym_decl = 0;
      int sym_rc;
      cf_formula_id_finish_hex(&parse_ctx.builder, transform_id_solved);
      cf_cnf_formula_init(&sym_orig);
      memset(&sym_in, 0, sizeof(sym_in));
      sym_err[0] = '\0';
      transform_ids = true;
      memcpy(transform_id_original, transform_id_solved,
             sizeof(transform_id_original));
      if (input_path != NULL &&
          cf_open_cnf_input(input_path, &sym_in, sym_err, sizeof(sym_err))) {
        sym_rc = cf_cnf_load_dimacs(sym_in.file, &sym_orig, &sym_decl);
        cf_close_cnf_input(&sym_in);
        if (sym_rc == CF_CNF_LOAD_OK) {
          size_t ci;
          cf_cnf_formula_id_hex(&sym_orig, sym_decl, transform_id_original);
          symmetry_original_declared = sym_decl;
          parse_ctx.enc_clauses = 0;
          parse_ctx.enc_lits = 0;
          parse_ctx.enc_len1 = 0;
          parse_ctx.enc_len2 = 0;
          parse_ctx.enc_len3 = 0;
          parse_ctx.enc_len4_7 = 0;
          parse_ctx.enc_len8plus = 0;
          parse_ctx.enc_maxlen = 0;
          for (ci = 0; ci < sym_orig.len; ci++) {
            size_t n = sym_orig.clauses[ci].len;
            parse_ctx.enc_clauses++;
            parse_ctx.enc_lits += n;
            if (n == 1) parse_ctx.enc_len1++;
            else if (n == 2) parse_ctx.enc_len2++;
            else if (n == 3) parse_ctx.enc_len3++;
            else if (n >= 4 && n <= 7) parse_ctx.enc_len4_7++;
            else if (n >= 8) parse_ctx.enc_len8plus++;
            if (n > parse_ctx.enc_maxlen) parse_ctx.enc_maxlen = n;
          }
        }
      }
      cf_cnf_formula_free(&sym_orig);
    }
  }
  if (symmetry_solved_file != NULL) {
    fclose(symmetry_solved_file);
    symmetry_solved_file = NULL;
  } else {
    cf_close_cnf_input(&cnf_input);
  }
  if (!parsed) {
    if (parse_ctx.admission_over_cap && large_id_engine != NULL) {
      /* Over-cap detected in cf_on_header/cf_on_clause BEFORE any dense
       * internal allocation. Abandon the internal solve and hand the
       * ORIGINAL CNF bytes directly to the explicitly supplied engine.
       * All output/stats go through the normal verdict path below; no
       * new JSON keys are introduced. */
      FILE* out_temp = NULL;
      const char* engine_cnf =
          admission_cnf_path != NULL ? admission_cnf_path : input_path;
#if defined(_WIN32)
      if (watchdog_thread) {
        InterlockedExchange(&watchdog.stop, 1);
        WaitForSingleObject(watchdog_thread, INFINITE);
        CloseHandle(watchdog_thread);
        watchdog_thread = NULL;
      }
#else
      if (watchdog_started) {
        atomic_store_explicit(&watchdog.stop, true, memory_order_release);
        (void)pthread_join(watchdog_thread, NULL);
        watchdog_started = false;
      }
#endif
      large_id_engaged = true;
      declared_variables = parse_ctx.declared;
      if (engine_cnf == NULL ||
          !cf_create_exclusive_temp_file("synsat_largeid_out_", ".txt",
                                         g_cf_largeid_stdout_temp_path,
                                         sizeof(g_cf_largeid_stdout_temp_path),
                                         &out_temp)) {
        large_id_result.status = CF_LARGE_ID_ENGINE_ERROR;
        snprintf(large_id_result.diag, sizeof(large_id_result.diag),
                 "cannot create engine stdout temp file");
      } else {
        cf_register_temp_cleanup();
        fclose(out_temp);
        cf_large_id_admit(large_id_engine, engine_cnf, parse_ctx.declared,
                          time_limit, g_cf_largeid_stdout_temp_path,
                          &large_id_result);
      }
      if (large_id_result.status == CF_LARGE_ID_OK) {
        result = CF_RESULT_SAT;
        fprintf(stderr,
                "c large-id-engine path=%s engine_s=%.3g check_s=%.3g %s\n",
                large_id_engine, large_id_result.engine_seconds,
                large_id_result.check_seconds, large_id_result.diag);
      } else {
        result = CF_RESULT_UNKNOWN;
        fprintf(stderr,
                "c large-id-engine path=%s engine_s=%.3g check_s=%.3g "
                "UNKNOWN: %s\n",
                large_id_engine, large_id_result.engine_seconds,
                large_id_result.check_seconds, large_id_result.diag);
      }
      goto cf_after_solve;
    }
    if (transform_load_oom || parse_ctx.lp_oom)
      fprintf(stderr, "synsat: out of memory\n");
    else
      fprintf(stderr, "invalid or incomplete DIMACS CNF input\n");
#if defined(_WIN32)
    if (watchdog_thread) {
      InterlockedExchange(&watchdog.stop, 1); /* inside _WIN32 guard */
      WaitForSingleObject(watchdog_thread, INFINITE);
      CloseHandle(watchdog_thread);
    }
#else
    if (watchdog_started) {
      atomic_store_explicit(&watchdog.stop, true, memory_order_release);
      (void)pthread_join(watchdog_thread, NULL);
      watchdog_started = false;
    }
#endif
    cf_cnf_formula_free(&lp_cnf_materialized);
    cf_transform_state_free(&transform_original, &binary_result,
                              &transform_assignment, &feature_result, &xor_result,
                               &xor_prim_result, &xor_super_result,
                               &xor_tierc_result);
    cf_free(solver);
    free(initial_phases);
    return 2;
  }

  if (transform_error_set) {
    /* Dump/temp write failure (main.cpp dump helpers throw; the
     * top-level catch prints "synsat: <what>" and exits 2 before
     * any solve/verdict). */
    fprintf(stderr, "synsat: %s\n", transform_error);
#if defined(_WIN32)
    if (watchdog_thread) {
      InterlockedExchange(&watchdog.stop, 1); /* inside _WIN32 guard */
      WaitForSingleObject(watchdog_thread, INFINITE);
      CloseHandle(watchdog_thread);
      watchdog_thread = NULL;
    }
#else
    if (watchdog_started) {
      atomic_store_explicit(&watchdog.stop, true, memory_order_release);
      (void)pthread_join(watchdog_thread, NULL);
      watchdog_started = false;
    }
#endif
    cf_cnf_formula_free(&lp_cnf_materialized);
    cf_transform_state_free(&transform_original, &binary_result,
                              &transform_assignment, &feature_result, &xor_result,
                               &xor_prim_result, &xor_super_result,
                               &xor_tierc_result);
    cf_free(solver);
    free(initial_phases);
    return 2;
  }

  /* --initial-phases E7 + summary (main.cpp:4462-4476) */
  if (initial_phases_len > 0 && initial_phases_len > (size_t)declared_variables) {
    fprintf(stderr,
            "--initial-phases: model covers %zu variables but CNF declares %d (E7)\n",
            initial_phases_len, declared_variables);
#if defined(_WIN32)
    if (watchdog_thread) {
      InterlockedExchange(&watchdog.stop, 1); /* inside _WIN32 guard */
      WaitForSingleObject(watchdog_thread, INFINITE);
      CloseHandle(watchdog_thread);
      watchdog_thread = NULL;
    }
#else
    if (watchdog_started) {
      atomic_store_explicit(&watchdog.stop, true, memory_order_release);
      (void)pthread_join(watchdog_thread, NULL);
      watchdog_started = false;
    }
#endif
    cf_cnf_formula_free(&lp_cnf_materialized);
    cf_transform_state_free(&transform_original, &binary_result,
                              &transform_assignment, &feature_result, &xor_result,
                               &xor_prim_result, &xor_super_result,
                               &xor_tierc_result);
    cf_free(solver);
    free(initial_phases);
    return 2;
  }
  if (initial_phases_len > 0) {
    size_t pos = 0, neg = 0, pi;
    for (pi = 0; pi < initial_phases_len; pi++) {
      if (initial_phases[pi] > 0) pos++;
      else if (initial_phases[pi] < 0) neg++;
    }
    fprintf(stderr, "c initial-phases=%s vars=%zu pos=%zu neg=%zu declared=%d\n",
            initial_phases_path, initial_phases_len, pos, neg, declared_variables);
  }

  if (dump_transformed_cnf_path != NULL && !dump_transformed_written)
    fprintf(stderr, "c dump_transformed_cnf skipped (no transform)\n");

  /* LP guidance (main.cpp:4477-4503): plain sequential branch
   * only, after the E7 check and the initial-phases summary, only
   * when the env gate is on. CLI initial phases abstain it
   * (reason cli_initial_phases_present, all counters zero);
   * symmetry_applied abstention is unreachable here (deferred).
   * On engaged, the LP phases become the solver's pending initial
   * phases; every other outcome solves unguided. The stderr line
   * uses upstream's default %g double formatting. An allocation
   * failure sets transform_oom (the common OOM exit below, no
   * lp_guide line -- upstream throws bad_alloc there). */
  if (plain_sequential_branch && lp_guide_enabled) {
    lp_guide_attempted = true;
    if (symmetry_applied) {
      snprintf(lp_guide_status, sizeof(lp_guide_status), "abstain");
      snprintf(lp_guide_reason, sizeof(lp_guide_reason), "symmetry_applied");
    } else if (initial_phases_len > 0) {
      snprintf(lp_guide_status, sizeof(lp_guide_status), "abstain");
      snprintf(lp_guide_reason, sizeof(lp_guide_reason),
               "cli_initial_phases_present");
    } else {
      CfLpGuideResult lp_result;
      CfLpGuideLimits lp_limits = cf_lp_guide_limits_default();
      bool lp_ok;
      cf_lp_guide_result_init(&lp_result);
      lp_ok = cf_compute_lp_guidance(&lp_cnf_materialized, &lp_limits,
                                     &lp_result);
      if (!lp_ok) {
        transform_oom = true;
      } else {
        lp_guide_seconds = lp_result.seconds;
        lp_guide_vars = lp_result.vars;
        lp_guide_template_rows = lp_result.template_rows;
        lp_guide_fractional = lp_result.fractional_count;
        lp_guide_phases_applied = lp_result.phases_applied;
        snprintf(lp_guide_status, sizeof(lp_guide_status), "%s",
                 lp_result.status);
        snprintf(lp_guide_reason, sizeof(lp_guide_reason), "%s",
                 lp_result.reason);
        if (lp_result.engaged &&
            cf_set_initial_phases(solver, lp_result.phases.data,
                                  lp_result.phases.len) != CF_OK)
          transform_oom = true;
      }
      cf_lp_guide_result_free(&lp_result);
    }
    if (!transform_oom) {
      fprintf(stderr,
              "c lp_guide status=%s reason=%s lp_seconds=%g vars=%zu"
              " template_rows=%zu fractional_count=%zu phases_applied=%zu\n",
              lp_guide_status, lp_guide_reason, lp_guide_seconds,
              lp_guide_vars, lp_guide_template_rows, lp_guide_fractional,
              lp_guide_phases_applied);
    }
    cf_cnf_formula_free(&lp_cnf_materialized);
    parse_ctx.lp_cnf = NULL;
  }

  uint64_t search_started_ns = cf_now_ns();
  /* Progress observer (see CfProgress): registered for this solve
   * only and invoked by the solver itself every 4096 conflicts, so
   * progress lines are emitted from the solver thread and never
   * interleave with verdict/stats output. When progress is disabled
   * no observer is registered and the solver pays one NULL-pointer
   * compare per conflict (no clock read, no atomic). */
  CfProgress progress;
  bool progress_enabled = false;
  const char* progress_source = NULL;
  memset(&progress, 0, sizeof(progress));
  cf_progress_state(progress_override, &progress_enabled, &progress_source);
  (void)progress_source;
  progress.started_ns = search_started_ns;
  progress.last_publish_ns = search_started_ns;
  progress.time_limit = time_limit;
  {
    char* no_color = cf_env_dup("NO_COLOR");
    progress.no_color = no_color != NULL;
    free(no_color);
  }
  if (transform_oom) {
    /* Materialize/analyze/feed failure: no solve runs; the common
     * terminal-error block below reports it (watchdog stopped there,
     * as on the plain path). */
    result = CF_PROP_OOM;
  } else if (transform_preset) {
    /* Handled xor-gauss inconsistency (proved builder, Tier-C PASS,
     * or unverified accept): the verdict is preset UNSAT and no
     * solver run happens, exactly as in cdcl where gauss_inconsistent
     * skips every solve below. */
    result = preset_result;
  } else {
    if (progress_enabled)
      cf_set_progress_observer(solver, cf_progress_observer, &progress);
    result = cf_solve(solver);
    if (progress_enabled) cf_set_progress_observer(solver, NULL, NULL);
  }
  /* With proof timing on, cf_solve already timed search_ns itself
   * (excluding proof_record_ns, synsat.cpp:3659); otherwise keep the
   * historical CLI-side accumulation, byte-identical for plain runs.
   * A preset xor verdict ran no solve, so its search_ns stays 0. */
  if (!proof_recording_enabled && !transform_preset)
    solver->stats.search_ns += cf_now_ns() - search_started_ns;
#if defined(_WIN32)
  if (watchdog_thread) {
    InterlockedExchange(&watchdog.stop, 1); /* inside _WIN32 guard */
    WaitForSingleObject(watchdog_thread, INFINITE);
    CloseHandle(watchdog_thread);
    watchdog_thread = NULL;
  }
#else
  if (watchdog_started) {
    atomic_store_explicit(&watchdog.stop, true, memory_order_release);
    (void)pthread_join(watchdog_thread, NULL);
    watchdog_started = false;
  }
#endif
  if (result == CF_PROP_OOM || solver->terminal_error) {
    /* terminal error: error exit, NO definitive verdict line */
    fprintf(stderr, "synsat: out of memory\n");
    cf_transform_state_free(&transform_original, &binary_result,
                              &transform_assignment, &feature_result, &xor_result,
                               &xor_prim_result, &xor_super_result,
                               &xor_tierc_result);
    cf_free(solver);
    free(initial_phases);
    return 2;
  }
  if (result == CF_PROP_CONFIG) {
    fprintf(stderr, "synsat: solver configuration error\n");
    cf_transform_state_free(&transform_original, &binary_result,
                              &transform_assignment, &feature_result, &xor_result,
                               &xor_prim_result, &xor_super_result,
                               &xor_tierc_result);
    cf_free(solver);
    free(initial_phases);
    return 2;
  }

  /* Symmetry model projection/repair (main.cpp:4520-4645): project
   * the satsuma-output model onto the original variables and check
   * every original clause; repair-solve the original under the
   * projected literals still present in the satsuma output when the
   * projection is incomplete (satsuma assigns simplified-out
   * variables unreliably), else report UNKNOWN. */
  if (symmetry_applied && result == CF_RESULT_SAT) {
    CfCnfFormula sym_original_formula;
    CfCnfFormula sym_solved_formula;
    CfCnfInput sym_in;
    char sym_err[256];
    int32_t sym_decl = 0;
    int32_t sym_used = 0;
    int projected = 0;
    bool sym_failed = false;
    const char* sym_fail_msg = "out of memory";
    cf_cnf_formula_init(&sym_original_formula);
    cf_cnf_formula_init(&sym_solved_formula);
    memset(&sym_in, 0, sizeof(sym_in));
    sym_err[0] = '\0';
    if (input_path == NULL ||
        !cf_open_cnf_input(input_path, &sym_in, sym_err, sizeof(sym_err))) {
      sym_failed = true;
      sym_fail_msg = "cannot re-read the original CNF to check the model";
    } else {
      int sym_rc = cf_cnf_load_dimacs(sym_in.file, &sym_original_formula, &sym_decl);
      cf_close_cnf_input(&sym_in);
      if (sym_rc == CF_CNF_LOAD_OOM) {
        sym_failed = true;
      } else if (sym_rc != CF_CNF_LOAD_OK) {
        sym_failed = true;
        sym_fail_msg = "cannot re-read the original CNF to check the model";
      }
    }
    if (!sym_failed) {
      FILE* sym_solved_file = NULL;
#if defined(_WIN32)
      if (fopen_s(&sym_solved_file, symmetry_run.output_path, "rb") != 0)
        sym_solved_file = NULL;
#else
      sym_solved_file = fopen(symmetry_run.output_path, "rb");
#endif
      if (sym_solved_file != NULL) {
        int sym_rc = cf_cnf_load_dimacs(sym_solved_file, &sym_solved_formula, NULL);
        fclose(sym_solved_file);
        if (sym_rc == CF_CNF_LOAD_OOM) sym_failed = true;
        /* A parse failure here reads as an empty present set,
         * mirroring upstream's unchecked re-read. */
      }
    }
    if (!sym_failed) {
      symmetry_original_declared = sym_decl;
      projected = cf_symmetry_project_model(
          &sym_original_formula, solver->model.data, solver->model.len,
          &transform_assignment, &sym_used);
      if (projected < 0) {
        sym_failed = true;
      } else if (projected == 0) {
        CfIntVec repair_assignment;
        int repaired_result = CF_RESULT_UNKNOWN;
        bool repair_satisfied = false;
        int repair_rc;
        memset(&repair_assignment, 0, sizeof(repair_assignment));
        repair_rc = cf_transform_repair_solve(
            "symmetry", &sym_original_formula, &sym_solved_formula, sym_decl,
            sym_used, &transform_assignment,
            progress_enabled ? &progress : NULL, time_limit, started_ns,
            &repaired_result, &repair_assignment, &repair_satisfied,
            opt.synthesis_branching != 0);
        if (repair_rc == 1) {
          CfIntVec_free(&repair_assignment);
          sym_failed = true;
        } else if (repair_rc == 2) {
          CfIntVec_free(&repair_assignment);
          sym_failed = true;
          sym_fail_msg = "cannot start --time-limit watchdog";
        } else if (repaired_result == CF_RESULT_SAT) {
          CfIntVec_free(&transform_assignment);
          transform_assignment = repair_assignment;
          memset(&repair_assignment, 0, sizeof(repair_assignment));
          projected = repair_satisfied ? 1 : 0;
        } else {
          CfIntVec_free(&repair_assignment);
        }
      }
      if (!sym_failed && projected == 0) {
        fprintf(stderr,
                "c symmetry: no model of the original formula recovered; "
                "reporting UNKNOWN\n");
        result = CF_RESULT_UNKNOWN;
      } else if (!sym_failed) {
        symmetry_model_applied = true;
      }
    }
    cf_cnf_formula_free(&sym_original_formula);
    cf_cnf_formula_free(&sym_solved_formula);
    if (sym_failed) {
      fprintf(stderr, "synsat: %s\n", sym_fail_msg);
      cf_transform_state_free(&transform_original, &binary_result,
                                &transform_assignment, &feature_result, &xor_result,
                                 &xor_prim_result, &xor_super_result,
                                 &xor_tierc_result);
      cf_free(solver);
      free(initial_phases);
      return 2;
    }
  }

  /* Binary-factor model projection/repair (main.cpp:4754-4864):
   * project the factored model onto the original variables and
   * check every original clause; repair-solve the original under
   * the projected units when the projection is incomplete, and
   * report UNKNOWN rather than an unchecked SAT when no original
   * model is recovered. */
  if (binary_applied && result == CF_RESULT_UNSAT)
    binary_transformed_refuted = true;
  if (binary_applied && result == CF_RESULT_SAT) {
    int projected = cf_cnf_project_model(&transform_original, solver->model.data,
                                         solver->model.len,
                                         transform_original_maxvar,
                                         &transform_assignment);
    if (projected < 0) {
      fprintf(stderr, "synsat: out of memory\n");
      cf_transform_state_free(&transform_original, &binary_result,
                              &transform_assignment, &feature_result, &xor_result,
                               &xor_prim_result, &xor_super_result,
                               &xor_tierc_result);
      cf_free(solver);
      free(initial_phases);
      return 2;
    }
    if (projected == 0) {
      CfIntVec repair_assignment;
      int repaired_result = CF_RESULT_UNKNOWN;
      bool repair_satisfied = false;
      int repair_rc;
      memset(&repair_assignment, 0, sizeof(repair_assignment));
      repair_rc = cf_transform_repair_solve(
          "binary-factor", &transform_original, NULL, declared_variables,
          transform_original_maxvar,
          &transform_assignment, progress_enabled ? &progress : NULL, time_limit,
          started_ns, &repaired_result, &repair_assignment, &repair_satisfied,
            opt.synthesis_branching != 0);
      if (repair_rc == 1) {
        CfIntVec_free(&repair_assignment);
        fprintf(stderr, "synsat: out of memory\n");
        cf_transform_state_free(&transform_original, &binary_result,
                                &transform_assignment, &feature_result, &xor_result,
                               &xor_prim_result, &xor_super_result,
                               &xor_tierc_result);
        cf_free(solver);
        free(initial_phases);
        return 2;
      }
      if (repair_rc == 2) {
        CfIntVec_free(&repair_assignment);
        fprintf(stderr, "synsat: cannot start --time-limit watchdog\n");
        cf_transform_state_free(&transform_original, &binary_result,
                                &transform_assignment, &feature_result, &xor_result,
                               &xor_prim_result, &xor_super_result,
                               &xor_tierc_result);
        cf_free(solver);
        free(initial_phases);
        return 2;
      }
      if (repaired_result == CF_RESULT_SAT) {
        CfIntVec_free(&transform_assignment);
        transform_assignment = repair_assignment;
        memset(&repair_assignment, 0, sizeof(repair_assignment));
        projected = repair_satisfied ? 1 : 0;
      } else {
        CfIntVec_free(&repair_assignment);
      }
    }
    if (projected == 0) {
      fprintf(stderr,
              "c binary-factor: no model of the original formula recovered; "
              "reporting UNKNOWN\n");
      result = CF_RESULT_UNKNOWN;
    }
  }

  /* Feature-transform model projection/repair (main.cpp:4647-4752):
   * the same shape as the binary-factor block above with the
   * feature-transform labels; super-variables drop out of the
   * projection, and an unrepairable projection reports UNKNOWN
   * rather than an unchecked SAT. */
  if (feature_applied && result == CF_RESULT_UNSAT)
    feature_transformed_refuted = true;
  if (feature_applied && result == CF_RESULT_SAT) {
    int projected = cf_cnf_project_model(&transform_original, solver->model.data,
                                         solver->model.len,
                                         transform_original_maxvar,
                                         &transform_assignment);
    if (projected < 0) {
      fprintf(stderr, "synsat: out of memory\n");
      cf_transform_state_free(&transform_original, &binary_result,
                              &transform_assignment, &feature_result, &xor_result,
                               &xor_prim_result, &xor_super_result,
                               &xor_tierc_result);
      cf_free(solver);
      free(initial_phases);
      return 2;
    }
    if (projected == 0) {
      CfIntVec repair_assignment;
      int repaired_result = CF_RESULT_UNKNOWN;
      bool repair_satisfied = false;
      int repair_rc;
      memset(&repair_assignment, 0, sizeof(repair_assignment));
      repair_rc = cf_transform_repair_solve(
          "feature-transform", &transform_original, NULL, declared_variables,
          transform_original_maxvar,
          &transform_assignment, progress_enabled ? &progress : NULL, time_limit,
          started_ns, &repaired_result, &repair_assignment, &repair_satisfied,
            opt.synthesis_branching != 0);
      if (repair_rc == 1) {
        CfIntVec_free(&repair_assignment);
        fprintf(stderr, "synsat: out of memory\n");
        cf_transform_state_free(&transform_original, &binary_result,
                                &transform_assignment, &feature_result, &xor_result,
                               &xor_prim_result, &xor_super_result,
                               &xor_tierc_result);
        cf_free(solver);
        free(initial_phases);
        return 2;
      }
      if (repair_rc == 2) {
        CfIntVec_free(&repair_assignment);
        fprintf(stderr, "synsat: cannot start --time-limit watchdog\n");
        cf_transform_state_free(&transform_original, &binary_result,
                                &transform_assignment, &feature_result, &xor_result,
                               &xor_prim_result, &xor_super_result,
                               &xor_tierc_result);
        cf_free(solver);
        free(initial_phases);
        return 2;
      }
      if (repaired_result == CF_RESULT_SAT) {
        CfIntVec_free(&transform_assignment);
        transform_assignment = repair_assignment;
        memset(&repair_assignment, 0, sizeof(repair_assignment));
        projected = repair_satisfied ? 1 : 0;
      } else {
        CfIntVec_free(&repair_assignment);
      }
    }
    if (projected == 0) {
      fprintf(stderr,
              "c feature-transform: no model of the original formula recovered; "
              "reporting UNKNOWN\n");
      result = CF_RESULT_UNKNOWN;
    }
  }
cf_after_solve: ;
  double elapsed_s = (double)(cf_now_ns() - started_ns) / 1e9;

  /* verdict formula ids */
  char formula_id_original[65] = "";
  char formula_id_solved[65] = "";
  if (transform_ids) {
    /* Transform branch bound both ids at materialization time:
     * solved is the factored CNF id when a transform applied. */
    memcpy(formula_id_original, transform_id_original, sizeof(formula_id_original));
    memcpy(formula_id_solved, transform_id_solved, sizeof(formula_id_solved));
  } else if (parse_ctx.builder.seeded) {
    cf_formula_id_finish_hex(&parse_ctx.builder, formula_id_solved);
    memcpy(formula_id_original, formula_id_solved, sizeof(formula_id_original));
  }
  bool transform_applied = strcmp(formula_id_original, formula_id_solved) != 0 &&
                           formula_id_original[0] != '\0' && formula_id_solved[0] != '\0';

  int32_t effective_declared =
      symmetry_applied ? symmetry_original_declared : declared_variables;
  bool model_truncated = !large_id_engaged && result == CF_RESULT_SAT &&
                         effective_declared > CF_KMAX_DENSE_VAR;
  bool model_emitted = result == CF_RESULT_SAT && !no_model;
  /* sequential_recording_won (main.cpp:4916-4920): recording + UNSAT
   * on the plain/fenced/fall-through paths; a transformed refutation
   * never counts as recorded. */
  /* cube_proof_won (main.cpp:4921-4923; Phase 11b). */
  const bool cube_proof_won = result == CF_RESULT_UNSAT && cubes_used &&
                              !symmetry_applied &&
                              cube_lrup_path != NULL &&
                              cube_keep.certificate != NULL;
  bool proof_recorded = result == CF_RESULT_UNSAT &&
                        ((proof_recording_enabled && !xor_refuted &&
                          !binary_transformed_refuted &&
                          !feature_transformed_refuted && !symmetry_applied &&
                          !kwrap_satsuma_refuted && !kwrap_kissat_refuted &&
                          !competitive_unproved_refuted && !cubes_used) ||
                         xor_prim_proved || xor_super_proved ||
                         competitive_gf2_emitted || cube_proof_won);
  /* Tier-C bound (main.cpp:4973-4977 sequential site): proof-backed
   * only from a checker PASS bound to formula_id_original. */
  bool xor_tierc_bound = result == CF_RESULT_UNSAT &&
                         xor_tierc_result.available &&
                         formula_id_original[0] != '\0';
  const char* trust_tier;
  if (result == CF_RESULT_UNKNOWN) trust_tier = "unknown";
  else if (result == CF_RESULT_SAT)
    trust_tier = (no_model || model_truncated || !model_emitted) ? "unverified" : "proof-backed";
  else trust_tier = (proof_recorded || xor_tierc_bound ||
                     competitive_proof_verified || competitive_farkas_bound ||
                     competitive_gf2_bound || cube_proof_won)
                        ? "proof-backed"
                        : "unverified";

  /* Demote guard (main.cpp:5007-5022, R4a): under --certified/
   * --require-proof an UNSAT verdict is emitted only with a
   * proof-backed tier; otherwise demote to UNKNOWN (exit 0, no
   * proof file written) rather than emitting an unverified UNSAT.
   * SAT and UNKNOWN verdicts are untouched (SAT --no-model stays
   * unverified exit 10 by design). */
  bool require_proof_demoted = false;
  if (certified && result == CF_RESULT_UNSAT &&
      strcmp(trust_tier, "proof-backed") != 0) {
    result = CF_RESULT_UNKNOWN;
    trust_tier = "unknown";
    proof_recorded = false;
    require_proof_demoted = true;
    fprintf(stderr,
            "c proof-backed-required: UNSAT without proof-backed tier; "
            "reporting UNKNOWN\n");
  }

  /* ---- stdout verdict ---- */
  if (strcmp(trust_tier, "unverified") == 0) {
    if (result == CF_RESULT_SAT && no_model) {
      printf("c UNVERIFIED: SAT model suppressed (--no-model); no witness emitted to check\n");
    } else if (result == CF_RESULT_SAT && model_truncated) {
      printf("c UNVERIFIED: SAT model truncated at var cap; no complete witness emitted to check\n");
    } else if (result == CF_RESULT_UNSAT) {
      /* Path-specific lines in upstream order (main.cpp:5033-5199);
       * several may fire together (e.g. symmetry + xor refutation). */
      bool specific_printed = false;
      if (symmetry_applied) {
        printf("c UNVERIFIED: symmetry breaking (satsuma) added clauses without a proof\n");
        specific_printed = true;
      }
      if (xor_refuted) {
        printf("c UNVERIFIED: xor-gauss equations have no DRUP proof\n");
        specific_printed = true;
      }
      if (feature_transformed_refuted) {
        printf("c UNVERIFIED: feature-transform (pair features) transformed clauses "
               "have no proof against the original formula\n");
        specific_printed = true;
      }
      if (binary_transformed_refuted) {
        printf("c UNVERIFIED: binary-factor (auxiliary divider variables) transformed "
               "clauses have no proof against the original formula\n");
        specific_printed = true;
      }
      if (kwrap_satsuma_refuted) {
        printf("c UNVERIFIED: satsuma fix refutation (kissat-wrapper slice) "
               "has no proof against the original formula\n");
        specific_printed = true;
      }
      if (kwrap_kissat_refuted) {
        printf("c UNVERIFIED: kissat subprocess verdict (kissat-wrapper "
               "main slice) has no proof against the original formula\n");
        specific_printed = true;
      }
      /* Competitive lane wins (main.cpp:5049-5200): path-specific
       * lines keyed on the winning method; comp_keep carries the
       * race result fields. */
      if (competitive_used && strcmp(competitive_method, "xor-gauss") == 0) {
        printf("c xor-gauss blocks=%zu super_vars=%zu rank=%zu "
               "prim_blocks=%zu prim_vars=%zu prim_rank=%zu inconsistent=1\n",
               comp_keep.xor_blocks, comp_keep.xor_super_vars, comp_keep.xor_rank,
               comp_keep.xor_prim_blocks, comp_keep.xor_prim_vars,
               comp_keep.xor_prim_rank);
        printf("c UNVERIFIED: xor-gauss equations have no DRUP proof\n");
        if (comp_keep.gf2_abstain_reason[0] != '\0')
          printf("c xor-gauss tierc unavailable: %s\n",
                 comp_keep.gf2_abstain_reason);
        specific_printed = true;
      }
      if (competitive_used &&
          strcmp(competitive_method, "feature-transform") == 0) {
        printf("c feature-transform blocks=%zu supers=%zu\n",
               comp_keep.feature_blocks, comp_keep.feature_supers);
        printf("c UNVERIFIED: feature-transform (pair features) transformed clauses "
               "have no proof against the original formula\n");
        specific_printed = true;
      }
      if (competitive_used &&
          strcmp(competitive_method, "binary-factor") == 0) {
        printf("c binary-factor aux=%zu binary_clauses=%zu->%zu\n",
               comp_keep.binary_factor_aux, comp_keep.binary_factor_binary_before,
               comp_keep.binary_factor_binary_after);
        printf("c UNVERIFIED: binary-factor (auxiliary divider variables) transformed "
               "clauses have no proof against the original formula\n");
        specific_printed = true;
      }
      if (competitive_used &&
          strcmp(competitive_method, "binary-factor-inprocess") == 0) {
        printf("c binary-factor-inprocess aux=%zu binary_clauses=%zu->%zu\n",
               comp_keep.binary_factor_aux, comp_keep.binary_factor_binary_before,
               comp_keep.binary_factor_binary_after);
        printf("c UNVERIFIED: binary-factor + inprocessing transformed clauses "
               "have no proof against the original formula\n");
        specific_printed = true;
      }
      if (competitive_used &&
          strcmp(competitive_method, "satsuma-lane") == 0) {
        printf("c UNVERIFIED: satsuma symmetry-breaking clauses have no proof "
               "against the original formula\n");
        specific_printed = true;
      }
      if (competitive_used && strcmp(competitive_method, "kissat-lane") == 0) {
        printf("c UNVERIFIED: kissat subprocess verdict has no proof "
               "against the original formula\n");
        specific_printed = true;
      }
      if (competitive_used &&
          strcmp(competitive_method, "kissat-proof-lane") == 0 &&
          !competitive_proof_verified) {
        printf("c UNVERIFIED: kissat-proof-lane UNSAT proof was not checked "
               "within budget; no verified proof against the original formula\n");
        specific_printed = true;
      }
      if (competitive_used &&
          strcmp(competitive_method, "kissat-seed-lane") == 0) {
        printf("c UNVERIFIED: kissat-seed-lane subprocess verdict (seed %lld) "
               "has no proof against the original formula\n",
               (long long)comp_keep.kissat_seed);
        specific_printed = true;
      }
      if (competitive_used &&
          strcmp(competitive_method, "farkas-lane") == 0 &&
          !competitive_farkas_bound) {
        printf("c UNVERIFIED: farkas-lane verdict not bound to the "
               "original formula id; no verified Farkas certificate\n");
        specific_printed = true;
      }
      if (cubes_used && !specific_printed) {
        /* main.cpp:5233-5235 (generic cube line). */
        printf("c UNVERIFIED: cube search without --cube-lrup recorded no "
               "checkable certificate against the original formula\n");
        specific_printed = true;
      }
      if (!specific_printed) {
        printf("c UNVERIFIED: UNSAT without proof recording (no --proof/--lrup certificate "
               "emitted and --certified/--require-proof not given)\n");
      }
    }
  }
  if (result == CF_RESULT_UNSAT && xor_tierc_bound) {
    printf("c xor-gauss tierc verified system=%s dependency=%zu W=%" PRIu64
           " formula_id_original=%s\n",
           xor_tierc_result.system, xor_tierc_result.dependency_size,
           xor_tierc_result.work, formula_id_original);
  }
  /* Competitive verified-win lines (main.cpp:5049-5081, 5171-5180). */
  if (result == CF_RESULT_UNSAT && competitive_used &&
      strcmp(competitive_method, "xor-gauss") == 0 &&
      (competitive_gf2_emitted || competitive_gf2_bound)) {
    printf("c xor-gauss blocks=%zu super_vars=%zu rank=%zu "
           "prim_blocks=%zu prim_vars=%zu prim_rank=%zu inconsistent=1\n",
           comp_keep.xor_blocks, comp_keep.xor_super_vars, comp_keep.xor_rank,
           comp_keep.xor_prim_blocks, comp_keep.xor_prim_vars,
           comp_keep.xor_prim_rank);
    if (competitive_gf2_emitted) {
      printf("c xor-gauss competitive proof verified kind=%s dependency=%zu "
             "formula_id_original=%s\n",
             comp_keep.gf2_proof_kind, comp_keep.gf2_dependency_size,
             formula_id_original);
    } else {
      printf("c xor-gauss tierc verified system=%s dependency=%zu W=%" PRIu64
             " formula_id_original=%s\n",
             comp_keep.gf2_system, comp_keep.gf2_dependency_size,
             comp_keep.gf2_work, formula_id_original);
    }
  }
  if (result == CF_RESULT_UNSAT && competitive_used &&
      strcmp(competitive_method, "farkas-lane") == 0 &&
      competitive_farkas_bound) {
    printf("c farkas-lane verified D=%" PRIu64 " Z=%" PRIu64 " margin=%" PRId64
           " seconds=%g formula_id_original=%s\n",
           comp_keep.farkas_cited, comp_keep.farkas_nnz, comp_keep.farkas_margin,
           comp_keep.farkas_seconds, formula_id_original);
  }
  if (large_id_engaged && result == CF_RESULT_SAT && no_model) {
    printf("c UNVERIFIED: SAT model suppressed (--no-model); no witness emitted to check\n");
    printf("s SATISFIABLE\n");
  } else if (large_id_engaged && result == CF_RESULT_SAT) {
    /* Independently validated complete model over ALL declared variables. */
    int column = 0;
    int variable;
    printf("s SATISFIABLE\nv");
    for (variable = 1; variable <= effective_declared; variable++) {
      int positive = large_id_result.model != NULL &&
                     large_id_result.model[variable] > 0;
      printf(" %d", positive ? variable : -variable);
      if (++column == 20) { printf("\nv"); column = 0; }
    }
    printf(" 0\n");
  } else if (result == CF_RESULT_SAT && no_model) {
    printf("s SATISFIABLE\n");
  } else if (result == CF_RESULT_SAT) {
    int print_variables = effective_declared < CF_KMAX_DENSE_VAR ? effective_declared
                                                                 : CF_KMAX_DENSE_VAR;
    if (effective_declared > CF_KMAX_DENSE_VAR)
      printf("c model truncated at var cap (declared %" PRId32 ")\n", effective_declared);
    /* assignment: default -1, model overrides. On the transformed
     * (factored / feature) path the indexed source is the
     * projected/repaired assignment over the original variables
     * (len = original max clause variable); absent entries print
     * negative, as in cdcl. */
    printf("s SATISFIABLE\nv");
    int column = 0;
    const int32_t* emission_model = solver->model.data;
    size_t model_len = solver->model.len;
    if (binary_applied || feature_applied || symmetry_model_applied || kwrap_have_model ||
        competitive_have_model || cube_have_model) {
      emission_model = transform_assignment.data;
      model_len = transform_assignment.len;
    }
    for (int variable = 1; variable <= print_variables; variable++) {
      int positive = 0;
      if ((size_t)(variable - 1) < model_len) {
        int32_t lit = emission_model[variable - 1];
        positive = lit > 0;
      }
      printf(" %d", positive ? variable : -variable);
      if (++column == 20) { printf("\nv"); column = 0; }
    }
    printf(" 0\n");
  } else if (result == CF_RESULT_UNSAT) {
    printf("s UNSATISFIABLE\n");
  } else {
    printf("s UNKNOWN\n");
  }
  fflush(stdout);
  /* comp_keep is freed after stats emission below (its fields feed
   * the competitive stats-json blocks). */

  /* ---- proof file (main.cpp:5292-5312) ----
   * Written only on UNSAT (SAT/UNKNOWN create no file); open/finish
   * failures exit 2 after the verdict line, before stats, as in cdcl.
   * proof_emitted (main.cpp:4938-4940) requires a recorded UNSAT and
   * a named output path. */
  bool proof_emitted = false;
  if (result == CF_RESULT_UNSAT && cube_lrup_path != NULL) {
    /* Cube-LRUP package (main.cpp:5280-5287), written before any
     * --proof/--lrup output (the two never combine with cubes). */
    FILE* pkg_out = NULL;
    if (cube_keep.certificate == NULL) {
      fprintf(stderr, "synsat: cube search kept no certificate\n");
      cf_transform_state_free(&transform_original, &binary_result,
                              &transform_assignment, &feature_result, &xor_result,
                               &xor_prim_result, &xor_super_result,
                               &xor_tierc_result);
      cf_free(solver);
      free(initial_phases);
      return 2;
    }
#if defined(_WIN32)
    if (fopen_s(&pkg_out, cube_lrup_path, "wb") != 0) pkg_out = NULL;
#else
    pkg_out = fopen(cube_lrup_path, "wb");
#endif
    if (pkg_out == NULL) {
      fprintf(stderr, "cannot open cube LRUP output: %s\n", cube_lrup_path);
      cf_transform_state_free(&transform_original, &binary_result,
                              &transform_assignment, &feature_result, &xor_result,
                               &xor_prim_result, &xor_super_result,
                               &xor_tierc_result);
      cf_free(solver);
      free(initial_phases);
      return 2;
    }
    {
      char pkg_err[256] = "";
      bool pkg_ok = cf_cube_write_binary(pkg_out, cube_keep.certificate,
                                         pkg_err, sizeof(pkg_err));
      int pkg_close = fclose(pkg_out);
      if (!pkg_ok) {
        if (pkg_err[0] != '\0')
          fprintf(stderr, "synsat: %s\n", pkg_err);
        else
          fprintf(stderr, "cannot finish cube LRUP output: %s\n",
                  cube_lrup_path);
        cf_transform_state_free(&transform_original, &binary_result,
                                &transform_assignment, &feature_result, &xor_result,
                                 &xor_prim_result, &xor_super_result,
                                 &xor_tierc_result);
        cf_free(solver);
        free(initial_phases);
        return 2;
      }
      if (pkg_close != 0) {
        fprintf(stderr, "cannot finish cube LRUP output: %s\n", cube_lrup_path);
        cf_transform_state_free(&transform_original, &binary_result,
                                &transform_assignment, &feature_result, &xor_result,
                                 &xor_prim_result, &xor_super_result,
                                 &xor_tierc_result);
        cf_free(solver);
        free(initial_phases);
        return 2;
      }
    }
    proof_emitted = cube_proof_won;
  }
  if (result == CF_RESULT_UNSAT &&
      (competitive_kissat_emitted || competitive_gf2_emitted)) {
    /* Retained lane proof already written + rechecked in the branch
     * (main.cpp:4938-4940 kissat_proof_emitted / gf2_candidate_proved). */
    proof_emitted = true;
  } else if (result == CF_RESULT_UNSAT && proof_output_path != NULL &&
             !competitive_farkas_emitted) {
    FILE* proof_out = NULL;
#if defined(_WIN32)
    if (fopen_s(&proof_out, proof_output_path, "wb") != 0) proof_out = NULL;
#else
    proof_out = fopen(proof_output_path, "wb");
#endif
    if (proof_out == NULL) {
      fprintf(stderr, "cannot open proof output: %s\n", proof_output_path);
      cf_transform_state_free(&transform_original, &binary_result,
                              &transform_assignment, &feature_result, &xor_result,
                               &xor_prim_result, &xor_super_result,
                               &xor_tierc_result);
      cf_free(solver);
      free(initial_phases);
      return 2;
    }
    bool proof_ok;
    char proof_err[256] = "";
    if (xor_prim_proved) {
      /* Prim builder log (main.cpp:5296-5302): text or binary over
       * the original clause count, never the solver's log. */
      proof_ok = lrup_binary
                     ? cf_xor_gauss_prim_proof_write_binary(
                           proof_out, &xor_prim_result, transform_original.len,
                           proof_err, sizeof(proof_err))
                     : cf_xor_gauss_prim_proof_write_text(
                           proof_out, &xor_prim_result, transform_original.len,
                           proof_err, sizeof(proof_err));
    } else if (xor_super_proved) {
      /* Super DEFINE+GAUSS text certificate (main.cpp:5303-5306);
       * text-only by construction, reached only under --lrup. */
      proof_ok = xor_super_result.text_len == 0 ||
                 fwrite(xor_super_result.text, 1, xor_super_result.text_len,
                        proof_out) == xor_super_result.text_len;
    } else if (lrup_path != NULL) {
      proof_ok = lrup_binary
                     ? cf_write_lrup_binary(proof_out, solver, proof_err,
                                            sizeof(proof_err))
                     : cf_write_lrup(proof_out, solver, proof_err, sizeof(proof_err));
    } else {
      proof_ok = cf_write_drup(proof_out, solver);
    }
    int close_rc = fclose(proof_out);
    if (!proof_ok) {
      if (proof_err[0] != '\0')
        fprintf(stderr, "synsat: %s\n", proof_err);
      else
        fprintf(stderr, "cannot finish proof output: %s\n", proof_output_path);
      cf_transform_state_free(&transform_original, &binary_result,
                              &transform_assignment, &feature_result, &xor_result,
                               &xor_prim_result, &xor_super_result,
                               &xor_tierc_result);
      cf_free(solver);
      free(initial_phases);
      return 2;
    }
    if (close_rc != 0) {
      fprintf(stderr, "cannot finish proof output: %s\n", proof_output_path);
      cf_transform_state_free(&transform_original, &binary_result,
                              &transform_assignment, &feature_result, &xor_result,
                               &xor_prim_result, &xor_super_result,
                               &xor_tierc_result);
      cf_free(solver);
      free(initial_phases);
      return 2;
    }
    proof_emitted = proof_recorded;
  }

  /* ---- stderr stats ---- */
  if (print_stats || print_stats_json) {
    const CfStats* s = &solver->stats;
    if (cubes_used) {
      /* main.cpp:5330-5344 (Phase 11b). */
      const CfCubeSearchStats* c = &cube_keep.cube;
      fprintf(stderr,
              "c cubes workers %d nodes %" PRIu64 " splits %" PRIu64
              " refuted %" PRIu64 " core_pruned %" PRIu64 " cancelled %" PRIu64
              " imported %" PRIu64 " max_depth %d root_worker %d "
              "solved_by_root %d march_splits %" PRIu64 "\n",
              cube_workers, c->cubes, c->splits, c->refuted, c->core_pruned,
              c->cancelled, c->imported, c->max_depth,
              c->root_worker ? 1 : 0, c->solved_by_root ? 1 : 0,
              c->march_splits);
      fprintf(stderr,
              "c cube_memory workers_started %d workers_retired %d "
              "limit_mib %" PRIu64 " worker_estimate_mib %" PRIu64
              " peak_mib %" PRIu64 "\n",
              c->workers_started, c->workers_retired, c->memory_limit_mib,
              c->worker_memory_estimate_mib, c->peak_memory_mib);
    }
    fprintf(stderr,
            "c conflicts %" PRIu64 " decisions %" PRIu64 " propagations %" PRIu64
            " restarts %" PRIu64 " reused_levels %" PRIu64 " learned %" PRIu64
            " deleted %" PRIu64 " reason_uses %" PRIu64 " blocker_hits %" PRIu64
            " watcher_visits %" PRIu64 " clause_fetches %" PRIu64
            " stale_watchers %" PRIu64 " watch_moves %" PRIu64
            " binary_visits %" PRIu64 " binary_propagations %" PRIu64
            " binary_conflicts %" PRIu64 " minimized_literals %" PRIu64
            " shrunk_literals %" PRIu64 " gc_runs %" PRIu64
            " clauses_relocated %" PRIu64 " watcher_clause_remaps %" PRIu64
            " binary_clause_remaps %" PRIu64 " long_clause_literal_scans %" PRIu64
            " lbd_updates %" PRIu64 " subsumed_clauses %" PRIu64
            " binary_clauses_simplified %" PRIu64 "\n",
            s->conflicts, s->decisions, s->propagations, s->restarts, s->reused_levels,
            s->learned, s->deleted, s->reason_uses, s->watcher_blocker_hits,
            s->watcher_visits, s->watcher_clause_fetches, s->watcher_stale_entries,
            s->watcher_relocations, s->binary_visits, s->binary_propagations,
            s->binary_conflicts, s->learned_literals_removed, s->learned_literals_shrunk,
            s->garbage_collections, s->clauses_relocated, s->watcher_clause_remaps,
            s->binary_clause_remaps, s->long_clause_literal_scans,
            s->learned_lbd_updates, s->subsumed_clauses, s->binary_clauses_simplified);
    if (lp_guide_attempted)
      fprintf(stderr,
              "c lp_guide_stats status=%s reason=%s lp_seconds=%g vars=%zu"
              " template_rows=%zu fractional_count=%zu phases_applied=%zu\n",
              lp_guide_status, lp_guide_reason, lp_guide_seconds,
              lp_guide_vars, lp_guide_template_rows, lp_guide_fractional,
              lp_guide_phases_applied);
    if (s->inprocess_rounds) {
      /* main.cpp:5409-5427 (only when inprocessing ran, so default
       * --stats output stays byte-identical). */
      fprintf(stderr,
              "c inprocess rounds %" PRIu64 " propagations %" PRIu64
              " root_simplified %" PRIu64 " probes %" PRIu64 " failed %" PRIu64
              " vivify_checks %" PRIu64 " vivified %" PRIu64
              " vivified_literals %" PRIu64 " subsumed %" PRIu64
              " strengthened %" PRIu64 " eliminated %" PRIu64
              " resolvents %" PRIu64 " gates %" PRIu64 " substituted %" PRIu64 "\n",
              s->inprocess_rounds, s->inprocess_propagations,
              s->root_simplified_clauses, s->probes, s->failed_literals,
              s->vivify_checks, s->vivified_clauses, s->vivified_literals,
              s->inprocess_subsumed, s->strengthened_clauses,
              s->eliminated_variables, s->resolvents, s->gates,
              s->substituted_variables);
      fprintf(stderr,
              "c inprocess2 subsume_steps %" PRIu64 " eliminate_steps %" PRIu64
              " gate_steps %" PRIu64 " root_calls %" PRIu64 " root_scans %" PRIu64
              " root_literals %" PRIu64 "\n",
              s->subsume_steps, s->eliminate_steps, s->gate_detection_steps,
              s->root_simplify_calls, s->root_simplify_scans,
              s->root_simplify_literals);
    }
    fprintf(stderr, "c modes switches %" PRIu64 " stable_conflicts %" PRIu64
                    " rephases %" PRIu64 " restarts %" PRIu64 "\n",
            s->mode_switches, s->stable_conflicts, s->rephases, s->restarts);
    if (s->cold_restarts) fprintf(stderr, "c cold_restarts %" PRIu64 "\n", s->cold_restarts);
    if (s->focused_vmtf_conflicts)
      fprintf(stderr, "c focused_vmtf_conflicts %" PRIu64 "\n", s->focused_vmtf_conflicts);
    if (s->stall_triggers) fprintf(stderr, "c stall_triggers %" PRIu64 "\n", s->stall_triggers);
    if (s->walk_flips || s->walk_improved)
      fprintf(stderr, "c walk flips %" PRIu64 " improved %" PRIu64 "\n",
              s->walk_flips, s->walk_improved);
    if (s->focused_mode_ns || s->stable_mode_ns)
      fprintf(stderr,
              "c mode_time focused_ns %" PRIu64 " stable_ns %" PRIu64
              " focused_conflicts %" PRIu64 " stable_conflicts_mode %" PRIu64
              " focused_props %" PRIu64 " stable_props %" PRIu64 "\n",
              s->focused_mode_ns, s->stable_mode_ns, s->focused_mode_conflicts,
              s->stable_mode_conflicts, s->focused_mode_propagations,
              s->stable_mode_propagations);
    if (s->sc_decisions || s->mc_decisions || s->clean_decisions || s->sc_learned || s->mc_learned)
      fprintf(stderr,
              "c scmc decisions sc %" PRIu64 " mc %" PRIu64 " clean %" PRIu64
              " sc_learned %" PRIu64 " mc_learned %" PRIu64
              " sc_lbd_sum %" PRIu64 " mc_lbd_sum %" PRIu64 "\n",
              s->sc_decisions, s->mc_decisions, s->clean_decisions, s->sc_learned,
              s->mc_learned, s->sc_learned_lbd_sum, s->mc_learned_lbd_sum);
    fprintf(stderr, "c stats_version 1\n");
    fprintf(stderr, "c trust_tier %s\n", trust_tier);
    fprintf(stderr, "c proof_recorded %d proof_emitted %d model_emitted %d model_truncated %d\n",
            proof_recorded ? 1 : 0, proof_emitted ? 1 : 0,
            model_emitted ? 1 : 0, model_truncated ? 1 : 0);
    if (kissat_wrapper) {
      fprintf(stderr, "c search_method kissat-wrapper\n");
      fprintf(stderr,
              "c kissat-wrapper-stats winning_slice=%s slice=gf2 outcome=%s "
              "seconds=%g budget=%g\n",
              kwrap_winning_slice, kwrap_gf2_outcome, kwrap_gf2_seconds,
              kwrap_gf2_budget);
      fprintf(stderr,
              "c kissat-wrapper-stats slice=satsuma outcome=%s seconds=%g budget=%g\n",
              kwrap_satsuma_outcome, kwrap_satsuma_seconds, kwrap_satsuma_budget);
      fprintf(stderr,
              "c kissat-wrapper-stats slice=feature outcome=%s seconds=%g budget=%g\n",
              kwrap_feature_outcome, kwrap_feature_seconds, kwrap_feature_budget);
      fprintf(stderr, "c kissat-wrapper-stats slice=kissat outcome=%s seconds=%g\n",
              kwrap_kissat_outcome, kwrap_kissat_seconds);
      fprintf(stderr, "c kissat-wrapper-stats slice=plain outcome=%s seconds=%g\n",
              kwrap_plain_outcome, kwrap_plain_seconds);
    }
    if (competitive_used)
      fprintf(stderr, "c search_method %s\n", competitive_method);
    fprintf(stderr, "c elapsed %g\n", elapsed_s);
    if (print_stats_json) {
      double now_elapsed = (double)(cf_now_ns() - started_ns) / 1e9;
      fprintf(stderr, "{\"version\":1,\"stats_schema\":1,\"elapsed_s\":%.15g", now_elapsed);
#define JNUM(key, val) fprintf(stderr, ",\"%s\":%" PRIu64, key, (uint64_t)(val))
#define JNUMD(key, val) fprintf(stderr, ",\"%s\":%.15g", key, (double)(val))
      JNUM("conflicts", s->conflicts);
      JNUM("decisions", s->decisions);
      JNUM("propagations", s->propagations);
      JNUM("restarts", s->restarts);
      JNUM("reused_levels", s->reused_levels);
      JNUM("learned", s->learned);
      JNUM("learnt", s->learned);
      JNUM("deleted", s->deleted);
      JNUM("reason_uses", s->reason_uses);
      JNUM("blocker_hits", s->watcher_blocker_hits);
      JNUM("watcher_blocker_hits", s->watcher_blocker_hits);
      JNUM("watcher_visits", s->watcher_visits);
      JNUM("clause_fetches", s->watcher_clause_fetches);
      JNUM("watcher_clause_fetches", s->watcher_clause_fetches);
      JNUM("stale_watchers", s->watcher_stale_entries);
      JNUM("watcher_stale_entries", s->watcher_stale_entries);
      JNUM("watch_moves", s->watcher_relocations);
      JNUM("watcher_relocations", s->watcher_relocations);
      JNUM("binary_visits", s->binary_visits);
      JNUM("binary_propagations", s->binary_propagations);
      JNUM("binary_conflicts", s->binary_conflicts);
      JNUM("learned_literals_before_minimization", s->learned_literals_before_minimization);
      JNUM("minimized_literals", s->learned_literals_removed);
      JNUM("learned_literals_removed", s->learned_literals_removed);
      JNUM("dwarf_scans", s->dwarf_scans);
      JNUM("shrunk_literals", s->learned_literals_shrunk);
      JNUM("learned_literals_shrunk", s->learned_literals_shrunk);
      JNUM("gc_runs", s->garbage_collections);
      JNUM("garbage_collections", s->garbage_collections);
      JNUM("clauses_relocated", s->clauses_relocated);
      JNUM("watcher_clause_remaps", s->watcher_clause_remaps);
      JNUM("binary_clause_remaps", s->binary_clause_remaps);
      JNUM("native_cardinality_propagations", s->native_cardinality_propagations);
      JNUM("native_cardinality_conflicts", s->native_cardinality_conflicts);
      JNUM("long_clause_literal_scans", s->long_clause_literal_scans);
      JNUM("lbd_updates", s->learned_lbd_updates);
      JNUM("learned_lbd_updates", s->learned_lbd_updates);
      JNUM("subsumed_clauses", s->subsumed_clauses);
      JNUM("exported_clauses", s->exported_clauses);
      JNUM("imported_clauses", s->imported_clauses);
      JNUM("binary_clauses_simplified", s->binary_clauses_simplified);
      JNUM("inprocess_rounds", s->inprocess_rounds);
      JNUM("inprocess_propagations", s->inprocess_propagations);
      JNUM("root_simplified_clauses", s->root_simplified_clauses);
      JNUM("probes", s->probes);
      JNUM("failed_literals", s->failed_literals);
      JNUM("vivify_checks", s->vivify_checks);
      JNUM("vivified_clauses", s->vivified_clauses);
      JNUM("vivified_literals", s->vivified_literals);
      JNUM("inprocess_subsumed", s->inprocess_subsumed);
      JNUM("strengthened_clauses", s->strengthened_clauses);
      JNUM("eliminated_variables", s->eliminated_variables);
      JNUM("resolvents", s->resolvents);
      JNUM("gates", s->gates);
      JNUM("substituted_variables", s->substituted_variables);
      JNUM("subsume_steps", s->subsume_steps);
      JNUM("eliminate_steps", s->eliminate_steps);
      JNUM("gate_detection_steps", s->gate_detection_steps);
      JNUM("root_simplify_calls", s->root_simplify_calls);
      JNUM("root_simplify_scans", s->root_simplify_scans);
      JNUM("root_simplify_literals", s->root_simplify_literals);
      JNUM("search_ns", s->search_ns);
      JNUM("proof_record_ns", s->proof_record_ns);
      JNUM("mode_switches", s->mode_switches);
      JNUM("stable_conflicts", s->stable_conflicts);
      JNUM("rephases", s->rephases);
      JNUM("cold_restarts", s->cold_restarts);
      JNUM("stall_triggers", s->stall_triggers);
      JNUM("focused_vmtf_conflicts", s->focused_vmtf_conflicts);
      JNUM("focused_mode_ns", s->focused_mode_ns);
      JNUM("stable_mode_ns", s->stable_mode_ns);
      JNUM("focused_mode_conflicts", s->focused_mode_conflicts);
      JNUM("stable_mode_conflicts", s->stable_mode_conflicts);
      JNUM("focused_mode_propagations", s->focused_mode_propagations);
      JNUM("stable_mode_propagations", s->stable_mode_propagations);
      JNUM("sc_decisions", s->sc_decisions);
      JNUM("mc_decisions", s->mc_decisions);
      JNUM("clean_decisions", s->clean_decisions);
      JNUM("sc_learned", s->sc_learned);
      JNUM("mc_learned", s->mc_learned);
      JNUM("sc_learned_lbd_sum", s->sc_learned_lbd_sum);
      JNUM("mc_learned_lbd_sum", s->mc_learned_lbd_sum);
      if (s->ge_det_visits_prim || s->ge_det_visits_win || s->ge_rows_touched ||
          s->ge_wordops || s->ge_abstain_matrix_cap ||
          s->ge_abstain_cap_visits_prim || s->ge_abstain_cap_visits_win ||
          s->ge_row_entries_scanned) {
        JNUM("ge_rows_touched", s->ge_rows_touched);
        JNUM("ge_row_entries_scanned", s->ge_row_entries_scanned);
        JNUM("ge_wordops", s->ge_wordops);
        JNUM("ge_det_visits_prim", s->ge_det_visits_prim);
        JNUM("ge_det_visits_win", s->ge_det_visits_win);
        JNUM("ge_abstain_cap_visits_prim", s->ge_abstain_cap_visits_prim);
        JNUM("ge_abstain_cap_visits_win", s->ge_abstain_cap_visits_win);
        JNUM("ge_abstain_matrix_cap", s->ge_abstain_matrix_cap);
      }
      if (s->phase_timing_enabled > 0) {
        JNUM("propagate_ns", s->propagate_ns);
        JNUM("minimize_ns", s->minimize_ns);
        JNUM("reduce_database_ns", s->reduce_database_ns);
        JNUM("garbage_collect_ns", s->garbage_collect_ns);
        JNUM("phase_timing_enabled", s->phase_timing_enabled);
      }
      fprintf(stderr, ",\"trust_tier\":\"%s\"", trust_tier);
      fprintf(stderr, ",\"formula_id_original\":\"%s\"", formula_id_original);
      fprintf(stderr, ",\"formula_id_solved\":\"%s\"", formula_id_solved);
      fprintf(stderr, ",\"transform_applied\":%s", transform_applied ? "true" : "false");
      fprintf(stderr, ",\"certified\":%s,\"require_proof\":%s",
              certified ? "true" : "false", require_proof ? "true" : "false");
      fprintf(stderr, ",\"proof_recorded\":%s,\"proof_emitted\":%s",
              proof_recorded ? "true" : "false", proof_emitted ? "true" : "false");
      if (competitive_used)
        fprintf(stderr, ",\"search_method\":\"%s\"", competitive_method);
      /* Phase 11B competitive fields (main.cpp:5653-5732), each gated
       * exactly as upstream so killed/absent lanes stay byte-identical. */
      if (competitive_used &&
          strcmp(competitive_method, "kissat-proof-lane") == 0)
        fprintf(stderr, ",\"proof_verified\":%s",
                competitive_proof_verified ? "true" : "false");
      if (competitive_gf2_bound) {
        fprintf(stderr, ",\"gf2_verified\":true");
        fprintf(stderr, ",\"gf2_system\":\"%s\"", comp_keep.gf2_system);
        JNUM("gf2_dependency", comp_keep.gf2_dependency_size);
        JNUM("gf2_work", comp_keep.gf2_work);
      }
      if (competitive_used &&
          strcmp(competitive_method, "kissat-seed-lane") == 0) {
        fprintf(stderr, ",\"kissat_seed\":%lld", (long long)comp_keep.kissat_seed);
      }
      if (competitive_used &&
          (comp_keep.kissat_pref_waited || comp_keep.kissat_pref_converted ||
           comp_keep.kissat_pref_fell_back)) {
        fprintf(stderr, ",\"kissat_proof_preference_waited\":%s",
                comp_keep.kissat_pref_waited ? "true" : "false");
        fprintf(stderr, ",\"kissat_proof_preference_converted\":%s",
                comp_keep.kissat_pref_converted ? "true" : "false");
        fprintf(stderr, ",\"kissat_proof_preference_fell_back\":%s",
                comp_keep.kissat_pref_fell_back ? "true" : "false");
        JNUMD("kissat_proof_preference_wait_seconds",
              comp_keep.kissat_pref_wait_seconds);
        JNUMD("kissat_proof_preference_estimated_seconds",
              comp_keep.kissat_pref_estimated_seconds);
      }
      if (competitive_used && comp_keep.farkas_abstain_n > 0) {
        const char* fr = comp_keep.farkas_abstain_reason;
        JNUM("farkas_abstain_n", comp_keep.farkas_abstain_n);
        fprintf(stderr, ",\"farkas_abstain_reason\":\"%s\"", fr);
        JNUM("farkas_abstain_cap_literals", strcmp(fr, "cap_literals") == 0);
        JNUM("farkas_abstain_no_expected_id", strcmp(fr, "no_expected_id") == 0);
        JNUM("farkas_abstain_empty_cnf", strcmp(fr, "empty_cnf") == 0);
        JNUM("farkas_abstain_no_primary_family",
             strcmp(fr, "no_primary_family") == 0);
        JNUM("farkas_abstain_cap_primary_literals",
             strcmp(fr, "cap_primary_literals") == 0);
        JNUM("farkas_abstain_alo_not_literal_partition",
             strcmp(fr, "alo_not_literal_partition") == 0);
        JNUM("farkas_abstain_alo_repeated_variable",
             strcmp(fr, "alo_repeated_variable") == 0);
        JNUM("farkas_abstain_cap_bk", strcmp(fr, "cap_bk") == 0);
        JNUM("farkas_abstain_cap_bk_work", strcmp(fr, "cap_bk_work") == 0);
        JNUM("farkas_abstain_cap_bk_cliques", strcmp(fr, "cap_bk_cliques") == 0);
        JNUM("farkas_abstain_rhs_nonpositive",
             strcmp(fr, "rhs_nonpositive") == 0);
        JNUM("farkas_abstain_no_partition", strcmp(fr, "no_partition") == 0);
      }
      if (cubes_used) {
        /* main.cpp:5734-5745 (Phase 11b). */
        const CfCubeSearchStats* c = &cube_keep.cube;
        JNUM("cubes_workers", (uint64_t)cube_workers);
        JNUM("cubes_nodes", c->cubes);
        JNUM("cubes_splits", c->splits);
        JNUM("cubes_refuted", c->refuted);
        JNUM("cubes_core_pruned", c->core_pruned);
        JNUM("cubes_cancelled", c->cancelled);
        JNUM("cubes_imported", c->imported);
        JNUM("cubes_max_depth", (uint64_t)c->max_depth);
        JNUM("cubes_solved_by_root", c->solved_by_root ? 1 : 0);
      }
      fprintf(stderr, ",\"model_emitted\":%s,\"model_truncated\":%s",
              model_emitted ? "true" : "false", model_truncated ? "true" : "false");
      if (require_proof_demoted)
        fprintf(stderr, ",\"require_proof_demoted\":true");
      if (input_path != NULL) {
        JNUM("enc_vars", (uint64_t)effective_declared);
        JNUM("enc_clauses", parse_ctx.enc_clauses);
        JNUM("enc_lits", parse_ctx.enc_lits);
        JNUM("enc_len1", parse_ctx.enc_len1);
        JNUM("enc_len2", parse_ctx.enc_len2);
        JNUM("enc_len3", parse_ctx.enc_len3);
        JNUM("enc_len4_7", parse_ctx.enc_len4_7);
        JNUM("enc_len8plus", parse_ctx.enc_len8plus);
        JNUM("enc_maxlen", parse_ctx.enc_maxlen);
        JNUMD("enc_frac_binary",
              parse_ctx.enc_clauses > 0
                  ? (double)parse_ctx.enc_len2 / (double)parse_ctx.enc_clauses
                  : 0.0);
      }
      {
        /* Satsuma telemetry (main.cpp:5820-5852): counted from the
         * original and solved files at emission time. */
        uint32_t satsuma_vars_before = 0, satsuma_vars_after = 0,
                 satsuma_clauses_before = 0, satsuma_clauses_after = 0;
        if (competitive_used && comp_keep.satsuma_vars_before > 0) {
          /* Competitive satsuma-lane telemetry (main.cpp:5823-5827). */
          satsuma_vars_before = (uint32_t)comp_keep.satsuma_vars_before;
          satsuma_vars_after = (uint32_t)comp_keep.satsuma_vars_after;
          satsuma_clauses_before = (uint32_t)comp_keep.satsuma_clauses_before;
          satsuma_clauses_after = (uint32_t)comp_keep.satsuma_clauses_after;
        } else if (symmetry_applied && input_path != NULL) {
          cf_cnf_file_counts(input_path, &satsuma_vars_before,
                             &satsuma_clauses_before);
          cf_cnf_file_counts(symmetry_run.output_path, &satsuma_vars_after,
                             &satsuma_clauses_after);
        }
        if (satsuma_vars_before > 0) {
          JNUM("satsuma_vars_before", satsuma_vars_before);
          JNUM("satsuma_vars_after", satsuma_vars_after);
          JNUM("satsuma_clauses_before", satsuma_clauses_before);
          JNUM("satsuma_clauses_after", satsuma_clauses_after);
        }
      }
      if (kissat_wrapper) {
        fprintf(stderr, ",\"wrapper_mode\":\"kissat-wrapper\"");
        fprintf(stderr, ",\"kwrap_winning_slice\":\"%s\"", kwrap_winning_slice);
        fprintf(stderr, ",\"kwrap_gf2_outcome\":\"%s\"", kwrap_gf2_outcome);
        JNUMD("kwrap_gf2_seconds", kwrap_gf2_seconds);
        JNUMD("kwrap_gf2_budget_s", kwrap_gf2_budget);
        fprintf(stderr, ",\"kwrap_satsuma_outcome\":\"%s\"", kwrap_satsuma_outcome);
        JNUMD("kwrap_satsuma_seconds", kwrap_satsuma_seconds);
        JNUMD("kwrap_satsuma_budget_s", kwrap_satsuma_budget);
        fprintf(stderr, ",\"kwrap_feature_outcome\":\"%s\"", kwrap_feature_outcome);
        JNUMD("kwrap_feature_seconds", kwrap_feature_seconds);
        JNUMD("kwrap_feature_budget_s", kwrap_feature_budget);
        fprintf(stderr, ",\"kwrap_kissat_outcome\":\"%s\"", kwrap_kissat_outcome);
        JNUMD("kwrap_kissat_seconds", kwrap_kissat_seconds);
        fprintf(stderr, ",\"kwrap_plain_outcome\":\"%s\"", kwrap_plain_outcome);
        JNUMD("kwrap_plain_seconds", kwrap_plain_seconds);
      }
      fprintf(stderr, "}\n");
#undef JNUM
#undef JNUMD
    }
  }

  cf_transform_state_free(&transform_original, &binary_result,
                              &transform_assignment, &feature_result, &xor_result,
                               &xor_prim_result, &xor_super_result,
                               &xor_tierc_result);
  cf_large_id_result_free(&large_id_result);
  cf_free(solver);
  free(initial_phases);
  cf_competitive_result_free(&comp_keep);
  cf_cube_search_result_free(&cube_keep);
  return result == CF_RESULT_SAT ? 10 : result == CF_RESULT_UNSAT ? 20 : 0;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
