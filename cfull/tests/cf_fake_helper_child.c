/* cf_fake_helper_child.c - portable fake satsuma/kissat helper for
 * the Phase 10b external-mode tests (deterministic; no real helper
 * binary is required or consulted). The mode is selected through
 * the environment so one compiled child serves every case:
 *   CF_FAKE_SATSUMA_MODE   (invocation: fix --file <in> --out-file <out>)
 *   CF_FAKE_KISSAT_MODE    (invocation: -q <file>)
 * Unset/empty modes default to satsuma "identity" (copy --file to
 * --out-file) and kissat "unknown" (s UNKNOWN, exit 0).
 *
 * Satsuma modes:
 *   identity      copy input bytes to --out-file, exit 0
 *   apply_sat     write the canned 2-var SAT rewrite
 *                 "p cnf 2 3\n1 2 0\n-1 0\n2 0\n", exit 0
 *   apply_unsat   write "p cnf 1 2\n1 0\n-1 0\n", exit 0
 *   refute        write "p cnf 1 1\n0\n" (lone empty clause), exit 0
 *   garbage       write "not dimacs\n", exit 0
 *   fail          write nothing, exit 3
 *   empty_ok      write nothing, exit 0
 *   sleep         sleep 30 s (for caller timeout tests)
 * Kissat modes (stdout on the -q invocation):
 *   sat           "s SATISFIABLE\nv -1 2 0\n", exit 10
 *   sat_badmodel  "s SATISFIABLE\nv 1 -2 0\n", exit 10
 *   unsat         "s UNSATISFIABLE\n", exit 20
 *   unknown       "s UNKNOWN\n", exit 0
 *   garbage       "hello\n", exit 0 (parse failure upstream)
 *   exit_mismatch "s SATISFIABLE\nv -1 2 0\n", exit 20
 *   sleep         sleep 30 s
 *   proof_unsat   UNSATISFIABLE exit 20; with --factor=false writes the
 *                 canned binary DRUP proof of PHP(4,3) (see
 *                 cf_write_canned_proof) to the proof path (last argv),
 *                 for the Phase 11B competitive kissat-proof-lane tests
 *   pref_convert  factored argv (no --factor=false): sleep 6 s then
 *                 UNSAT; proof argv: sleep 7 s, canned proof, UNSAT
 *                 (Phase 11B preference-wait conversion test)
 * Output is binary mode on Windows (byte-identical everywhere). */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#else
#include <errno.h>
#include <time.h>
#include <unistd.h>
#endif

static FILE* cf_open_file(const char* path, const char* mode) {
#if defined(_WIN32)
  FILE* file = NULL;
  return fopen_s(&file, path, mode) == 0 ? file : NULL;
#else
  return fopen(path, mode);
#endif
}

static void cf_sleep_30(void) {
#if defined(_WIN32)
  Sleep(30000);
#else
  struct timespec ts;
  ts.tv_sec = 30;
  ts.tv_nsec = 0;
  while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
  }
#endif
}

static const char* cf_mode_env(const char* name, const char* fallback) {
  const char* value = getenv(name);
  if (value == NULL || value[0] == '\0') return fallback;
  return value;
}

static int cf_write_text_file(const char* path, const char* text) {
  FILE* file = cf_open_file(path, "wb");
  if (file == NULL) return 4;
  if (fputs(text, file) == EOF) {
    fclose(file);
    return 4;
  }
  if (fclose(file) != 0) return 4;
  return 0;
}

static int cf_copy_file(const char* src, const char* dst) {
  FILE* in = cf_open_file(src, "rb");
  FILE* out;
  char buffer[8192];
  size_t n;
  int rc = 0;
  if (in == NULL) return 4;
  out = cf_open_file(dst, "wb");
  if (out == NULL) {
    fclose(in);
    return 4;
  }
  while ((n = fread(buffer, 1, sizeof(buffer), in)) > 0) {
    if (fwrite(buffer, 1, n, out) != n) {
      rc = 4;
      break;
    }
  }
  if (ferror(in)) rc = 4;
  if (fclose(out) != 0) rc = 4;
  fclose(in);
  return rc;
}

static int run_satsuma(int argc, char** argv) {
  const char* mode = cf_mode_env("CF_FAKE_SATSUMA_MODE", "identity");
  const char* in_path = NULL;
  const char* out_path = NULL;
  int i;
  for (i = 2; i + 1 < argc; i++) {
    if (strcmp(argv[i], "--file") == 0) in_path = argv[i + 1];
    if (strcmp(argv[i], "--out-file") == 0) out_path = argv[i + 1];
  }
  if (out_path == NULL) return 3;
  if (strcmp(mode, "sleep") == 0) {
    cf_sleep_30();
    return 0;
  }
  if (strcmp(mode, "fail") == 0) return 3;
  if (strcmp(mode, "empty_ok") == 0) return 0;
  if (strcmp(mode, "refute") == 0)
    return cf_write_text_file(out_path, "p cnf 1 1\n0\n");
  if (strcmp(mode, "apply_sat") == 0)
    return cf_write_text_file(out_path, "p cnf 2 3\n1 2 0\n-1 0\n2 0\n");
  if (strcmp(mode, "apply_unsat") == 0)
    return cf_write_text_file(out_path, "p cnf 1 2\n1 0\n-1 0\n");
  if (strcmp(mode, "garbage") == 0)
    return cf_write_text_file(out_path, "not dimacs\n");
  /* identity (default and unknown spellings): copy --file verbatim */
  if (in_path == NULL) return 3;
  return cf_copy_file(in_path, out_path);
}

static void cf_sleep_seconds(int seconds) {
#if defined(_WIN32)
  Sleep((DWORD)seconds * 1000);
#else
  struct timespec ts;
  ts.tv_sec = seconds;
  ts.tv_nsec = 0;
  while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
  }
#endif
}

/* Canned binary DRUP proof of PHP(4,3) (lemmas (-2 7 4), (-6 10 7),
 * (-1), (-9 7), (-8 6), (-12 6), (-5 8 12), (6), () -- the synsat
 * solver's own --proof output for that CNF, transcoded offline). */
static int cf_write_canned_proof(const char* path) {
  static const unsigned char proof[] = {97, 5, 14, 8, 0,  97, 13, 20, 14, 0,
                                        97, 3, 0,  97, 19, 14, 0, 97, 17, 12,
                                        0,  97, 25, 12, 0, 97,  11, 16, 24, 0,
                                        97, 12, 0, 97, 0};
  FILE* file = cf_open_file(path, "wb");
  if (file == NULL) return 4;
  if (fwrite(proof, 1, sizeof(proof), file) != sizeof(proof)) {
    fclose(file);
    return 4;
  }
  if (fclose(file) != 0) return 4;
  return 0;
}

static int run_kissat(int argc, char** argv) {
  const char* mode = cf_mode_env("CF_FAKE_KISSAT_MODE", "unknown");
  bool proof_argv = false;
  int i;
  for (i = 1; i < argc; i++)
    if (strcmp(argv[i], "--factor=false") == 0) proof_argv = true;
  if (strcmp(mode, "proof_unsat") == 0 || strcmp(mode, "pref_convert") == 0) {
    if (strcmp(mode, "pref_convert") == 0)
      cf_sleep_seconds(proof_argv ? 7 : 6);
    if (proof_argv && argc >= 2) {
      int rc = cf_write_canned_proof(argv[argc - 1]);
      if (rc != 0) return rc;
    }
    fputs("s UNSATISFIABLE\n", stdout);
    fflush(stdout);
    return 20;
  }
  if (strcmp(mode, "sleep") == 0) {
    cf_sleep_30();
    return 0;
  }
  if (strcmp(mode, "sat") == 0) {
    fputs("s SATISFIABLE\nv -1 2 0\n", stdout);
    fflush(stdout);
    return 10;
  }
  if (strcmp(mode, "sat_badmodel") == 0) {
    fputs("s SATISFIABLE\nv 1 -2 0\n", stdout);
    fflush(stdout);
    return 10;
  }
  if (strcmp(mode, "unsat") == 0) {
    fputs("s UNSATISFIABLE\n", stdout);
    fflush(stdout);
    return 20;
  }
  if (strcmp(mode, "garbage") == 0) {
    fputs("hello\n", stdout);
    fflush(stdout);
    return 0;
  }
  if (strcmp(mode, "exit_mismatch") == 0) {
    fputs("s SATISFIABLE\nv -1 2 0\n", stdout);
    fflush(stdout);
    return 20;
  }
  /* unknown (default) */
  fputs("s UNKNOWN\n", stdout);
  fflush(stdout);
  return 0;
}

int main(int argc, char** argv) {
#if defined(_WIN32)
  _setmode(_fileno(stdout), _O_BINARY);
  _setmode(_fileno(stderr), _O_BINARY);
#endif
  if (argc >= 2 && strcmp(argv[1], "fix") == 0) return run_satsuma(argc, argv);
  if (argc >= 2 && strcmp(argv[1], "-q") == 0) return run_kissat(argc, argv);
  return 3;
}
