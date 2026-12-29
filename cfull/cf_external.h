/* cf_external.h - external helper process execution, transliterated
 * from cdcl/external_process.{hpp,cpp} (synsat::ExternalRun,
 * run_external, run_external_capture), plus the helper-path resolver
 * moved here from cf_main.c (main.cpp resolve_helper_path).
 *
 * Semantics mirror upstream exactly where callers observe them:
 * - stdout is either discarded to the null device (run) or piped back
 *   capped at max_capture_bytes with excess drained/discarded so the
 *   child never blocks on a full pipe (run_capture). stderr always
 *   goes to the null device, as upstream.
 * - time_limit_seconds <= 0 (or NaN) means no timeout. On timeout the
 *   child is killed (whole process tree/group where supported).
 * - exit_code is valid only when started && !timed_out && !cancelled;
 *   it is -1 in every other case (including a signal death on POSIX,
 *   and a spawn failure on both platforms).
 * - seconds is wall-clock (monotonic) elapsed for the whole call.
 *
 * One deliberate divergence from upstream: run_external_capture checks
 * the cancel token BEFORE spawning. Upstream spawns first and kills on
 * its first poll, reporting started=true; here a pre-raised token
 * reports started=false, cancelled=true and the child never runs.
 * Callers that check cancelled before started (the Phase 10/11
 * wrappers written against this header) observe the same outcome.
 *
 * Ownership: a capture run's stdout_text is a malloc'd NUL-terminated
 * buffer ("" when nothing was captured, even on spawn failure);
 * release it with cf_external_run_free. A discard run's stdout_text
 * is NULL. stdout_len is the retained byte count (<= cap) and may be
 * shorter than strlen(stdout_text) only if the child emitted NULs. */
#ifndef CFULL_CF_EXTERNAL_H
#define CFULL_CF_EXTERNAL_H

#include <stdbool.h>
#if !defined(_WIN32)
#include <stdatomic.h> /* MSVC cl defines __STDC_NO_ATOMICS__: _WIN32 uses
                          a volatile long + Interlocked* below, mirroring
                          the cfcert CfCancelFlag pattern. */
#endif
#include <stddef.h>
#include <stdint.h>

/* Cancel token: a flag a peer thread raises to kill a capture run.
 * On POSIX an atomic_bool (store with cf_external_cancel_set, or
 * atomic_store directly); on Windows a volatile long driven by
 * Interlocked* inside cf_external.c. Same observable semantics as
 * the cfcert deadline cancel token, distinct symbols so cfull_lib
 * and cfcert_lib can co-link. */
#if defined(_WIN32)
typedef struct {
  volatile long flag;
} CfExternalCancelFlag;
#else
typedef atomic_bool CfExternalCancelFlag;
#endif
typedef const CfExternalCancelFlag* CfExternalCancelToken;

void cf_external_cancel_init(CfExternalCancelFlag* flag);
void cf_external_cancel_set(CfExternalCancelFlag* flag);
bool cf_external_cancel_is_set(const CfExternalCancelFlag* flag);

/* Outcome of cf_external_run / cf_external_run_capture, mirroring
 * synsat::ExternalRun field-for-field. */
typedef struct {
  bool started;    /* the program was found and launched */
  bool timed_out;  /* killed at the time limit */
  bool cancelled;  /* killed because the cancel token was raised */
  int exit_code;   /* valid when started && !timed_out && !cancelled;
                      -1 otherwise */
  double seconds;  /* wall-clock time */
  /* capture runs only: captured stdout (capped, NUL-terminated) */
  char* stdout_text;
  size_t stdout_len; /* retained bytes, excluding the NUL terminator */
  /* capture runs only: more output arrived after the cap was reached
   * (excess is drained/discarded so the child never blocks) */
  bool stdout_truncated;
} CfExternalRun;

void cf_external_run_init(CfExternalRun* run);
/* Frees run->stdout_text and re-initializes *run. NULL-safe. */
void cf_external_run_free(CfExternalRun* run);

/* Runs argv[0] with the given arguments (argv is NULL-terminated),
 * its standard output and error discarded. Kills it (and, where
 * supported, its process tree) after time_limit_seconds when that is
 * positive. Callers should pass a resolved path: a bare name is
 * searched on PATH, except that Windows also searches the current
 * directory (CreateProcess semantics, as upstream).
 * Used by the CLI's unverified symmetry-breaking mode to run satsuma
 * as a separate process. */
CfExternalRun cf_external_run(const char* const* argv, double time_limit_seconds);

/* Like cf_external_run, but the child's stdout is piped back into
 * stdout_text instead of being discarded (stderr still goes to the
 * null device). Capture is capped at max_capture_bytes. When cancel
 * is non-NULL it is polled while the child runs and the child (tree)
 * is killed as soon as it is raised -- external-process lanes use
 * this so a race won by another lane does not leave the caller
 * blocked until the child's own timeout. Kill-on-timeout semantics
 * are otherwise identical to cf_external_run. */
CfExternalRun cf_external_run_capture(const char* const* argv,
                                      double time_limit_seconds,
                                      size_t max_capture_bytes,
                                      const CfExternalCancelFlag* cancel);

/* Like cf_external_run (stderr discarded, stdout not captured in memory),
 * but redirects the child's stdout to stdout_path (created/truncated) so
 * arbitrarily large engine stdout can be streamed to disk. started=false
 * when the file cannot be opened or the spawn fails; timeout/cancel kill
 * the whole tree exactly as in cf_external_run. */
CfExternalRun cf_external_run_to_file(const char* const* argv,
                                      double time_limit_seconds,
                                      const char* stdout_path);

/* Helper resolution (main.cpp resolve_helper_path, formerly a
 * cf_main.c static): explicit path as given, then beside-exe (only
 * when that file exists), then the env var as given, then PATH
 * (skipping empty and "." entries). An explicit or env value is
 * returned as given even when it does not exist; empty means nothing
 * resolved. Writes a NUL-terminated result into out[0..cap)
 * (truncated exactly as snprintf truncates) whenever cap > 0. */
void cf_resolve_helper_path(const char* explicit_path, const char* env_name,
                            const char* helper_name, const char* argv0, char* out,
                            size_t cap);

#endif /* CFULL_CF_EXTERNAL_H */
