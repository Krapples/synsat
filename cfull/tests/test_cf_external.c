/* test_cf_external.c - Phase 3 cf_external port tests: spawn/capture
 * (stdout captured byte-exact, stderr discarded as upstream), exit
 * propagation, timeout kill, cancel before/during a run, process-tree
 * kill of a grandchild sleeper, missing-executable shape, the upstream
 * capture cap/truncation boundaries, and cf_resolve_helper_path
 * (explicit > beside-exe > env > PATH, dot/empty PATH entries skipped).
 * The child is a small portable helper (cf_external_child.c) compiled
 * by the test build; no shell scripts.
 *
 * Upstream had no dedicated external_process test target; semantics
 * pinned here are read from cdcl/external_process.{hpp,cpp} and the
 * caller checks in competitive_search.cpp / main.cpp (started first,
 * then timed_out/cancelled, then exit_code). */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L /* setenv/unsetenv/nanosleep/pthread under -std=c17 */
#endif
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cf_external.h"

#if defined(_WIN32)
#include <windows.h>
#include <io.h>
#include <process.h>
#else
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#endif

static int g_fails = 0;
static int g_checks = 0;
static char g_child[4096];

#define CHECK(cond, ...)                                       \
  do {                                                         \
    g_checks++;                                                \
    if (!(cond)) {                                             \
      g_fails++;                                               \
      printf("FAIL %s:%d: ", __FILE__, __LINE__);              \
      printf(__VA_ARGS__);                                     \
      printf("\n");                                            \
    }                                                          \
  } while (0)

static bool cf_file_exists_test(const char* path) {
  if (path == NULL || path[0] == '\0') return false;
#if defined(_WIN32)
  return _access(path, 0) == 0;
#else
  return access(path, F_OK) == 0;
#endif
}

static unsigned long cf_self_pid(void) {
#if defined(_WIN32)
  return (unsigned long)GetCurrentProcessId();
#else
  return (unsigned long)getpid();
#endif
}

static void cf_sleep_ms(unsigned ms) {
#if defined(_WIN32)
  Sleep(ms);
#else
  struct timespec ts;
  ts.tv_sec = (time_t)(ms / 1000u);
  ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
  while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
  }
#endif
}

static bool cf_run_text_equals(const CfExternalRun* run, const char* expected) {
  size_t want = strlen(expected);
  return run->stdout_text != NULL && run->stdout_len == want &&
         memcmp(run->stdout_text, expected, want) == 0;
}

static bool cf_run_starts_with(const CfExternalRun* run, const char* prefix) {
  size_t want = strlen(prefix);
  return run->stdout_text != NULL && run->stdout_len >= want &&
         memcmp(run->stdout_text, prefix, want) == 0;
}

/* ---------------- child path resolution ---------------- */

static void cf_resolve_child_path(const char* argv0) {
  (void)argv0; /* the Windows fallback below uses the module path */
  g_child[0] = '\0';
#ifdef CF_EXTERNAL_CHILD_EXE
  snprintf(g_child, sizeof(g_child), "%s", CF_EXTERNAL_CHILD_EXE);
  if (cf_file_exists_test(g_child)) return;
#endif
#if defined(_WIN32)
  {
    char module_path[MAX_PATH];
    DWORD length = GetModuleFileNameA(NULL, module_path, (DWORD)sizeof(module_path));
    if (length > 0 && length < (DWORD)sizeof(module_path)) {
      char* sep = strrchr(module_path, '\\');
      if (sep != NULL) {
        *sep = '\0';
        snprintf(g_child, sizeof(g_child), "%s\\cf_external_child.exe", module_path);
        if (cf_file_exists_test(g_child)) return;
      }
    }
  }
  snprintf(g_child, sizeof(g_child), ".\\cf_external_child.exe");
#else
  if (argv0 != NULL) {
    const char* sep = strrchr(argv0, '/');
    if (sep != NULL && sep != argv0) {
      size_t dir_len = (size_t)(sep - argv0);
      if (dir_len + 1 + strlen("/cf_external_child") < sizeof(g_child)) {
        memcpy(g_child, argv0, dir_len);
        g_child[dir_len] = '/';
        strcpy(g_child + dir_len + 1, "cf_external_child");
        if (cf_file_exists_test(g_child)) return;
      }
    }
  }
  snprintf(g_child, sizeof(g_child), "./cf_external_child");
#endif
}

/* ---------------- cancel thread (during-run tests) ---------------- */

typedef struct {
  CfExternalCancelFlag* flag;
  unsigned delay_ms;
} CfCancelRequest;

typedef struct {
#if defined(_WIN32)
  HANDLE thread;
#else
  pthread_t thread;
#endif
  bool started;
} CfCancelThread;

#if defined(_WIN32)
static unsigned __stdcall cf_cancel_thread_main(void* ctx) {
  CfCancelRequest* request = (CfCancelRequest*)ctx;
  Sleep(request->delay_ms);
  cf_external_cancel_set(request->flag);
  return 0;
}
#else
static void* cf_cancel_thread_main(void* ctx) {
  CfCancelRequest* request = (CfCancelRequest*)ctx;
  cf_sleep_ms(request->delay_ms);
  cf_external_cancel_set(request->flag);
  return NULL;
}
#endif

static bool cf_start_cancel_thread(CfCancelThread* out, CfCancelRequest* request) {
  memset(out, 0, sizeof(*out));
#if defined(_WIN32)
  out->thread = (HANDLE)_beginthreadex(NULL, 0, cf_cancel_thread_main, request, 0, NULL);
  out->started = out->thread != NULL;
#else
  out->started = pthread_create(&out->thread, NULL, cf_cancel_thread_main, request) == 0;
#endif
  return out->started;
}

static void cf_join_cancel_thread(CfCancelThread* thread) {
  if (!thread->started) return;
#if defined(_WIN32)
  WaitForSingleObject(thread->thread, INFINITE);
  CloseHandle(thread->thread);
#else
  pthread_join(thread->thread, NULL);
#endif
  thread->started = false;
}

/* ---------------- process death check (grandchild) ---------------- */

static bool cf_pid_is_dead(unsigned long pid) {
  if (pid == 0) return false;
#if defined(_WIN32)
  {
    HANDLE process =
        OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, (DWORD)pid);
    DWORD code = 0;
    BOOL ok;
    /* A fully terminated process with no handles left has no pid to
     * open: ERROR_INVALID_PARAMETER means dead-and-gone, not alive. */
    if (process == NULL) return GetLastError() == ERROR_INVALID_PARAMETER;
    ok = GetExitCodeProcess(process, &code);
    CloseHandle(process);
    return ok != FALSE && code != STILL_ACTIVE;
  }
#else
#if defined(__linux__)
  {
    /* A killed orphan reparents to init; in a container whose PID 1
     * never wait()s it lingers as a zombie, which kill(pid, 0) still
     * reports as existing. The /proc state field tells the truth. */
    char stat_path[64];
    char buffer[512];
    FILE* file;
    size_t n;
    char* close_paren;
    snprintf(stat_path, sizeof(stat_path), "/proc/%lu/stat", pid);
    file = fopen(stat_path, "r");
    if (file != NULL) {
      n = fread(buffer, 1, sizeof(buffer) - 1, file);
      fclose(file);
      buffer[n] = '\0';
      close_paren = strrchr(buffer, ')');
      if (close_paren != NULL && close_paren[1] == ' ' && close_paren[2] != '\0') {
        char state = close_paren[2];
        return state == 'Z' || state == 'X' || state == 'x';
      }
      return false;
    }
  }
#endif
  if (kill((pid_t)pid, 0) == 0) return false;
  return errno == ESRCH;
#endif
}

static bool cf_wait_pid_dead(unsigned long pid, int attempts) {
  int i;
  for (i = 0; i < attempts; i++) {
    if (cf_pid_is_dead(pid)) return true;
    cf_sleep_ms(20);
  }
  return cf_pid_is_dead(pid);
}

/* ---------------- env save/restore ---------------- */

static char* cf_dup_env_value(const char* name) {
  const char* value = getenv(name);
  char* copy;
  size_t len;
  if (value == NULL) return NULL;
  len = strlen(value) + 1;
  copy = (char*)malloc(len);
  if (copy != NULL) memcpy(copy, value, len);
  return copy;
}

static void cf_set_env_test(const char* name, const char* value) {
#if defined(_WIN32)
  /* _putenv_s(name, "") leaves an empty-but-present variable, which
   * cf_resolve_helper_path treats exactly like an unset one (its
   * empty checks), so empty serves as unset on Windows. */
  _putenv_s(name, value != NULL ? value : "");
#else
  if (value != NULL) {
    setenv(name, value, 1);
  } else {
    unsetenv(name);
  }
#endif
}

static void cf_restore_env_test(const char* name, char* saved) {
  cf_set_env_test(name, saved);
  free(saved);
}

/* fopen_s on Windows (C4996 under /WX), plain fopen elsewhere. */
static FILE* cf_open_file_test(const char* path, const char* mode) {
#if defined(_WIN32)
  FILE* file = NULL;
  return fopen_s(&file, path, mode) == 0 ? file : NULL;
#else
  return fopen(path, mode);
#endif
}

static bool cf_write_empty_file(const char* path) {
  FILE* file = cf_open_file_test(path, "w");
  if (file == NULL) return false;
  fclose(file);
  return true;
}

/* ---------------- helper-path cases ---------------- */

static void cf_test_helper_path(void) {
  const char* env_name = "SYNSAT_CFTEST_HELPER";
#if defined(_WIN32)
  const char* helper = "cfext_unique_helper_xyz";
#else
  const char* helper = "cfext_unique_helper_xyz";
#endif
  char* saved_env = cf_dup_env_value(env_name);
  char* saved_path = cf_dup_env_value("PATH");
  char out[1024];
#if defined(_WIN32)
  char expected[1024]; /* the POSIX beside case uses beside_rel below */
#endif

  /* explicit wins as-given, even nonexistent */
  cf_set_env_test(env_name, "/env/path/helper");
  cf_set_env_test("PATH", "/whatever");
  cf_resolve_helper_path("/explicit/helper.exe", env_name, helper, "some/prog", out,
                         sizeof(out));
  CHECK(strcmp(out, "/explicit/helper.exe") == 0, "explicit as-given (got %s)", out);

  /* beside-exe wins over env when the beside file exists */
#if defined(_WIN32)
  {
    char module_path[MAX_PATH];
    DWORD length = GetModuleFileNameA(NULL, module_path, (DWORD)sizeof(module_path));
    CHECK(length > 0 && length < (DWORD)sizeof(module_path), "module path for beside");
    if (length > 0 && length < (DWORD)sizeof(module_path)) {
      char* sep = strrchr(module_path, '\\');
      CHECK(sep != NULL, "module dir sep");
      if (sep != NULL) {
        *sep = '\0';
        snprintf(expected, sizeof(expected), "%s\\%s", module_path, helper);
        CHECK(cf_write_empty_file(expected), "plant beside-exe helper %s", expected);
        cf_resolve_helper_path("", env_name, helper, "ignored", out, sizeof(out));
        CHECK(strcmp(out, expected) == 0, "beside-exe beats env (got %s want %s)", out,
              expected);
        remove(expected);
      }
    }
  }
#else
  {
    char beside_rel[256];
    snprintf(beside_rel, sizeof(beside_rel), "./%s", helper);
    CHECK(cf_write_empty_file(beside_rel), "plant argv0-dir helper %s", beside_rel);
    cf_resolve_helper_path("", env_name, helper, "./cf_run_prog", out, sizeof(out));
    CHECK(strcmp(out, beside_rel) == 0, "argv0-dir beats env (got %s want %s)", out,
          beside_rel);
    remove(beside_rel);
  }
#endif

  /* env next, as-given even when nonexistent (beside now absent) */
  cf_set_env_test(env_name, "/env/path/helper");
  cf_set_env_test("PATH", "/nonexistent_dir_xyz");
  cf_resolve_helper_path("", env_name, helper, "some/prog", out, sizeof(out));
  CHECK(strcmp(out, "/env/path/helper") == 0, "env as-given (got %s)", out);

  /* nothing anywhere -> empty */
  cf_set_env_test(env_name, NULL);
  cf_set_env_test("PATH", "");
  cf_resolve_helper_path("", env_name, helper, "some/prog", out, sizeof(out));
  CHECK(out[0] == '\0', "missing everywhere -> empty (got %s)", out);

  /* PATH search finds a planted file; a leading empty entry is skipped */
  {
    char dir_name[256];
    char planted[1024];
    char path_value[1200];
    snprintf(dir_name, sizeof(dir_name), "cfext_pathdir_%lu", cf_self_pid());
#if defined(_WIN32)
    CHECK(CreateDirectoryA(dir_name, NULL) != FALSE, "mkdir %s", dir_name);
    snprintf(planted, sizeof(planted), "%s\\%s", dir_name, helper);
#else
    CHECK(mkdir(dir_name, 0777) == 0, "mkdir %s", dir_name);
    snprintf(planted, sizeof(planted), "%s/%s", dir_name, helper);
#endif
    CHECK(cf_write_empty_file(planted), "plant PATH helper %s", planted);
#if defined(_WIN32)
    snprintf(path_value, sizeof(path_value), ";%s", dir_name);
#else
    snprintf(path_value, sizeof(path_value), ":%s", dir_name);
    /* dot entry skipped: only "." on PATH must not find ./helper even
     * when one sits in the CWD (argv0 has no slash, so the beside-exe
     * POSIX rule cannot fire and mask the PATH result). */
    {
      char dot_planted[256];
      snprintf(dot_planted, sizeof(dot_planted), "./%s", helper);
      CHECK(cf_write_empty_file(dot_planted), "plant dot helper");
      cf_set_env_test(env_name, NULL);
      cf_set_env_test("PATH", ".");
      cf_resolve_helper_path("", env_name, helper, "prog", out, sizeof(out));
      CHECK(out[0] == '\0', "PATH dot entry skipped (got %s)", out);
      remove(dot_planted);
    }
#endif
    cf_set_env_test(env_name, NULL);
    cf_set_env_test("PATH", path_value);
    cf_resolve_helper_path("", env_name, helper, "some/prog", out, sizeof(out));
    CHECK(strcmp(out, planted) == 0, "PATH finds planted (got %s want %s)", out, planted);
    remove(planted);
#if defined(_WIN32)
    RemoveDirectoryA(dir_name);
#else
    rmdir(dir_name);
#endif
  }

  cf_restore_env_test(env_name, saved_env);
  cf_restore_env_test("PATH", saved_path);
}

/* ---------------- main ---------------- */

int main(int argc, char** argv) {
  CfExternalRun run;
  CfExternalCancelFlag cancel;
  const char* child_argv0;

  cf_resolve_child_path(argc > 0 ? argv[0] : NULL);
  child_argv0 = g_child;
  CHECK(cf_file_exists_test(child_argv0), "cf_external_child helper found at %s",
        child_argv0);
  if (!cf_file_exists_test(child_argv0)) {
    printf("test_cf_external: helper missing, cannot run spawn tests\n");
    return 1;
  }

  /* init/free defaults */
  cf_external_run_init(&run);
  CHECK(!run.started && !run.timed_out && !run.cancelled, "run init flags clear");
  CHECK(run.exit_code == -1, "run init exit_code -1 (got %d)", run.exit_code);
  CHECK(run.seconds == 0.0 && run.stdout_text == NULL && run.stdout_len == 0 &&
            !run.stdout_truncated,
        "run init capture empty");
  cf_external_run_free(&run);
  cf_external_run_free(&run); /* double free after re-init is a no-op */
  cf_external_run_free(NULL);

  /* empty argv */
  {
    const char* empty_argv[] = {NULL};
    run = cf_external_run_capture(empty_argv, 0, 1024, NULL);
    CHECK(!run.started && run.exit_code == -1 && !run.timed_out && !run.cancelled,
          "empty argv capture shape");
    CHECK(cf_run_text_equals(&run, ""), "empty argv capture stdout empty string");
    cf_external_run_free(&run);
    run = cf_external_run(empty_argv, 0);
    CHECK(!run.started && run.exit_code == -1 && run.stdout_text == NULL,
          "empty argv discard shape");
    cf_external_run_free(&run);
  }

  /* echo: stdout captured exact, stderr discarded (upstream) */
  {
    const char* echo_argv[] = {child_argv0, "echo", NULL};
    run = cf_external_run_capture(echo_argv, 10, 1 << 20, NULL);
    CHECK(run.started && !run.timed_out && !run.cancelled, "echo started flags");
    CHECK(run.exit_code == 0, "echo exit 0 (got %d)", run.exit_code);
    CHECK(run.seconds >= 0.0 && run.seconds < 5.0, "echo seconds sane (%g)", run.seconds);
    CHECK(cf_run_text_equals(&run, "hello stdout\n"),
          "echo stdout exact, stderr discarded (len=%zu)", run.stdout_len);
    CHECK(!run.stdout_truncated, "echo not truncated");
    cf_external_run_free(&run);

    run = cf_external_run(echo_argv, 10);
    CHECK(run.started && run.exit_code == 0 && run.stdout_text == NULL &&
              run.stdout_len == 0,
          "echo discard shape");
    cf_external_run_free(&run);
  }

  /* argv quoting round-trip (spaces, quotes, backslashes, empty) */
  {
    const char* args_argv[] = {child_argv0, "printargs", "a b", "c\"d", "e\\", "",
                               "trailing\\", " \\ ", NULL};
    run = cf_external_run_capture(args_argv, 10, 1 << 20, NULL);
    CHECK(run.started && run.exit_code == 0, "printargs exit 0 (got %d)", run.exit_code);
    CHECK(cf_run_text_equals(&run, "a b\nc\"d\ne\\\n\ntrailing\\\n \\ \n"),
          "printargs quoting exact (len=%zu)", run.stdout_len);
    cf_external_run_free(&run);
  }

  /* nonzero exit propagation, including a legitimate 127 */
  {
    const char* exit7_argv[] = {child_argv0, "exitcode", "7", NULL};
    const char* exit127_argv[] = {child_argv0, "exitcode", "127", NULL};
    const char* exit3_argv[] = {child_argv0, "exitcode", "3", NULL};
    run = cf_external_run_capture(exit7_argv, 10, 4096, NULL);
    CHECK(run.started && run.exit_code == 7, "exit 7 propagates (got %d)",
          run.exit_code);
    CHECK(cf_run_text_equals(&run, "exiting\n"), "exit7 stdout");
    cf_external_run_free(&run);
    run = cf_external_run_capture(exit127_argv, 10, 4096, NULL);
    CHECK(run.started && run.exit_code == 127,
          "legitimate 127 started+exit (got started=%d exit=%d)", run.started ? 1 : 0,
          run.exit_code);
    cf_external_run_free(&run);
    run = cf_external_run(exit3_argv, 10);
    CHECK(run.started && run.exit_code == 3, "discard exit 3 (got %d)", run.exit_code);
    cf_external_run_free(&run);
  }

  /* missing executable: started=false, exit -1, empty capture */
  {
    const char* missing_argv[] = {"/definitely/missing/cfext_no_such_helper_xyz_12345",
                                  NULL};
    const char* bare_missing_argv[] = {"cfext_no_such_bare_helper_xyz_12345", NULL};
    run = cf_external_run_capture(missing_argv, 10, 4096, NULL);
    CHECK(!run.started && run.exit_code == -1 && !run.timed_out && !run.cancelled,
          "missing capture shape (started=%d exit=%d)", run.started ? 1 : 0,
          run.exit_code);
    CHECK(cf_run_text_equals(&run, "") && !run.stdout_truncated,
          "missing capture stdout empty");
    CHECK(run.seconds < 5.0, "missing returns promptly (%g)", run.seconds);
    cf_external_run_free(&run);
    run = cf_external_run(missing_argv, 10);
    CHECK(!run.started && run.exit_code == -1 && run.stdout_text == NULL,
          "missing discard shape");
    cf_external_run_free(&run);
    run = cf_external_run_capture(bare_missing_argv, 10, 4096, NULL);
    CHECK(!run.started && run.exit_code == -1, "bare missing name shape");
    cf_external_run_free(&run);
  }

  /* capture caps: upstream boundary (exact fill not truncated) */
  {
    const char* big_argv[] = {child_argv0, "big", "300000", NULL};
    const char* big_exact_argv[] = {child_argv0, "big", "1000", NULL};
    const char* big_over_argv[] = {child_argv0, "big", "1001", NULL};
    const char* big_zero_argv[] = {child_argv0, "big", "0", NULL};
    size_t i;
    bool pattern_ok;
    run = cf_external_run_capture(big_argv, 20, 1000, NULL);
    CHECK(run.started && run.exit_code == 0, "big exit 0");
    CHECK(run.stdout_len == 1000, "big capped at 1000 (got %zu)", run.stdout_len);
    CHECK(run.stdout_truncated, "big truncated flag");
    pattern_ok = run.stdout_text != NULL;
    if (pattern_ok) {
      for (i = 0; i < run.stdout_len; i++) {
        if (run.stdout_text[i] != (char)('0' + (int)(i % 10))) pattern_ok = false;
      }
    }
    CHECK(pattern_ok, "big retained prefix pattern exact");
    cf_external_run_free(&run);

    run = cf_external_run_capture(big_exact_argv, 10, 1000, NULL);
    CHECK(run.stdout_len == 1000 && !run.stdout_truncated,
          "exact-cap fill not truncated (len=%zu trunc=%d)", run.stdout_len,
          run.stdout_truncated ? 1 : 0);
    cf_external_run_free(&run);

    run = cf_external_run_capture(big_over_argv, 10, 1000, NULL);
    CHECK(run.stdout_len == 1000 && run.stdout_truncated,
          "one-over-cap truncated (len=%zu)", run.stdout_len);
    cf_external_run_free(&run);

    run = cf_external_run_capture(big_zero_argv, 10, 100, NULL);
    CHECK(run.stdout_len == 0 && !run.stdout_truncated && run.exit_code == 0,
          "zero output not truncated");
    cf_external_run_free(&run);

    run = cf_external_run_capture(big_exact_argv, 10, 0, NULL);
    CHECK(run.stdout_len == 0 && run.stdout_truncated && run.exit_code == 0,
          "zero cap truncates any output");
    cf_external_run_free(&run);
  }

  /* timeout: sleeper killed promptly, both modes */
  {
    const char* sleep_argv[] = {child_argv0, "sleep", "30", NULL};
    run = cf_external_run(sleep_argv, 0.5);
    CHECK(run.started && run.timed_out && !run.cancelled, "timeout discard flags");
    CHECK(run.exit_code == -1, "timeout exit -1 (got %d)", run.exit_code);
    CHECK(run.seconds >= 0.4 && run.seconds < 5.0, "timeout prompt (%g)", run.seconds);
    cf_external_run_free(&run);

    run = cf_external_run_capture(sleep_argv, 0.5, 4096, NULL);
    CHECK(run.started && run.timed_out && run.exit_code == -1, "timeout capture flags");
    CHECK(cf_run_starts_with(&run, "sleeping\n"), "timeout capture keeps flushed prefix");
    CHECK(run.seconds >= 0.4 && run.seconds < 5.0, "timeout capture prompt (%g)",
          run.seconds);
    cf_external_run_free(&run);

    {
      const char* short_sleep_argv[] = {child_argv0, "sleep", "1", NULL};
      run = cf_external_run(short_sleep_argv, 10);
      CHECK(run.started && !run.timed_out && run.exit_code == 0 &&
                run.seconds >= 0.8,
            "sleeper finishing inside its budget (exit=%d seconds=%g)", run.exit_code,
            run.seconds);
      cf_external_run_free(&run);
    }

    /* flooding child: draining past the cap must not starve the
     * timeout check (each wait iteration drains a bounded amount) */
    {
      const char* flood_argv[] = {child_argv0, "flood", NULL};
      run = cf_external_run_capture(flood_argv, 1.0, 1000, NULL);
      CHECK(run.started && run.timed_out && run.exit_code == -1,
            "flood child still times out (exit=%d)", run.exit_code);
      CHECK(run.stdout_len == 1000 && run.stdout_truncated, "flood capped+truncated");
      CHECK(run.seconds >= 0.8 && run.seconds < 5.0, "flood timeout prompt (%g)",
            run.seconds);
      cf_external_run_free(&run);
    }
  }

  /* grandchild tree kill on timeout (capture: grandchild holds pipe) */
  {
    char pidfile[512];
    const char* gc_argv[5];
    unsigned long grandchild_pid = 0;
    FILE* file;
    snprintf(pidfile, sizeof(pidfile), "cfext_gc_%lu.txt", cf_self_pid());
    remove(pidfile);
    gc_argv[0] = child_argv0;
    gc_argv[1] = "grandchild";
    gc_argv[2] = pidfile;
    gc_argv[3] = "30";
    gc_argv[4] = NULL;
    run = cf_external_run_capture(gc_argv, 1.0, 4096, NULL);
    CHECK(run.started && run.timed_out && !run.cancelled && run.exit_code == -1,
          "grandchild timeout flags");
    CHECK(run.seconds >= 0.8 && run.seconds < 5.0,
          "grandchild timeout prompt (%g)", run.seconds);
    file = cf_open_file_test(pidfile, "r");
    CHECK(file != NULL, "grandchild pidfile written");
    if (file != NULL) {
#if defined(_WIN32)
      const int scanned = fscanf_s(file, "%lu", &grandchild_pid);
#else
      const int scanned = fscanf(file, "%lu", &grandchild_pid);
#endif
      CHECK(scanned == 1 && grandchild_pid != 0, "grandchild pid parsed (%lu)",
            grandchild_pid);
      fclose(file);
    }
    if (grandchild_pid != 0) {
      CHECK(cf_wait_pid_dead(grandchild_pid, 100),
            "grandchild sleeper dead after tree kill (pid %lu)", grandchild_pid);
    }
    cf_external_run_free(&run);
    remove(pidfile);
  }

  /* cancel before start: token preset, child never runs */
  {
    char touchfile[512];
    const char* touch_argv[4];
    snprintf(touchfile, sizeof(touchfile), "cfext_touch_%lu.txt", cf_self_pid());
    remove(touchfile);
    touch_argv[0] = child_argv0;
    touch_argv[1] = "touch";
    touch_argv[2] = touchfile;
    touch_argv[3] = NULL;
    cf_external_cancel_init(&cancel);
    CHECK(!cf_external_cancel_is_set(&cancel), "cancel init clear");
    cf_external_cancel_set(&cancel);
    CHECK(cf_external_cancel_is_set(&cancel), "cancel set sticks");
    run = cf_external_run_capture(touch_argv, 0, 4096, &cancel);
    CHECK(!run.started && run.cancelled && !run.timed_out && run.exit_code == -1,
          "cancel-before-start shape (started=%d cancelled=%d)", run.started ? 1 : 0,
          run.cancelled ? 1 : 0);
    CHECK(cf_run_text_equals(&run, ""), "cancel-before-start stdout empty");
    CHECK(!cf_file_exists_test(touchfile), "cancel-before-start child never ran");
    CHECK(run.seconds < 5.0, "cancel-before-start prompt (%g)", run.seconds);
    cf_external_run_free(&run);
    remove(touchfile);
  }

  /* cancel during run: peer thread raises the token at ~250 ms */
  {
    const char* sleep_argv[] = {child_argv0, "sleep", "30", NULL};
    CfCancelRequest request;
    CfCancelThread thread;
    cf_external_cancel_init(&cancel);
    request.flag = &cancel;
    request.delay_ms = 250;
    CHECK(cf_start_cancel_thread(&thread, &request), "cancel thread started");
    run = cf_external_run_capture(sleep_argv, 0, 4096, &cancel);
    cf_join_cancel_thread(&thread);
    CHECK(run.started && run.cancelled && !run.timed_out && run.exit_code == -1,
          "cancel-during-run flags");
    CHECK(run.seconds >= 0.1 && run.seconds < 5.0, "cancel-during prompt (%g)",
          run.seconds);
    CHECK(cf_run_starts_with(&run, "sleeping\n"), "cancel-during flushed prefix kept");
    cf_external_run_free(&run);
  }

#if !defined(_WIN32)
  /* signal death: started, exit_code -1 (upstream WIFEXITED rule) */
  {
    const char* term_argv[] = {child_argv0, "selfterm", NULL};
    run = cf_external_run_capture(term_argv, 10, 4096, NULL);
    CHECK(run.started && !run.timed_out && !run.cancelled && run.exit_code == -1,
          "signal death exit -1 (started=%d exit=%d)", run.started ? 1 : 0,
          run.exit_code);
    cf_external_run_free(&run);
  }
#endif

  cf_test_helper_path();

  printf("test_cf_external: child=%s (%d checks, %d failures)\n", g_child, g_checks,
         g_fails);
  return g_fails == 0 ? 0 : 1;
}
