/* cf_exploratory_stub_helper.c - deterministic Satsuma-compatible stub
 * for the --exploratory-symmetry CLI test. No external solver required.
 *
 * Invocation: <stub> fix --file <cnf> --out-file <rewrite>
 * Mode from CF_EXPLORATORY_STUB_MODE:
 *   refute    write "p cnf 1 1\n0\n" (lone empty clause), exit 0
 *   sat       copy --file verbatim to --out-file, exit 0
 *   nonempty  write "p cnf 1 1\n1 0\n", exit 0
 *   garbage   write "not dimacs\n", exit 0
 *   error     exit 3 without writing an output
 *   sleep     sleep 30 s (caller timeout case)
 * Unset/unknown modes default to "sat" (identity rewrite). */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <windows.h>
#else
#include <errno.h>
#include <time.h>
#endif

static FILE* cf_open_file(const char* path, const char* mode) {
#if defined(_WIN32)
  FILE* file = NULL;
  return fopen_s(&file, path, mode) == 0 ? file : NULL;
#else
  return fopen(path, mode);
#endif
}

static int cf_write_text(const char* path, const char* text) {
  FILE* file = cf_open_file(path, "wb");
  if (file == NULL) return 4;
  if (fputs(text, file) == EOF) {
    fclose(file);
    return 4;
  }
  return fclose(file) == 0 ? 0 : 4;
}

static int cf_copy_file(const char* src, const char* dst) {
  FILE* in = cf_open_file(src, "rb");
  FILE* out;
  char buf[8192];
  size_t n;
  int rc = 0;
  if (in == NULL) return 4;
  out = cf_open_file(dst, "wb");
  if (out == NULL) {
    fclose(in);
    return 4;
  }
  while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
    if (fwrite(buf, 1, n, out) != n) {
      rc = 4;
      break;
    }
  }
  if (ferror(in)) rc = 4;
  if (fclose(out) != 0) rc = 4;
  fclose(in);
  return rc;
}

int main(int argc, char** argv) {
  const char* mode = getenv("CF_EXPLORATORY_STUB_MODE");
  const char* in_path = NULL;
  const char* out_path = NULL;
  int i;
  if (mode == NULL || mode[0] == '\0') mode = "sat";
  if (argc < 2 || strcmp(argv[1], "fix") != 0) return 3;
  for (i = 2; i + 1 < argc; i++) {
    if (strcmp(argv[i], "--file") == 0) in_path = argv[i + 1];
    if (strcmp(argv[i], "--out-file") == 0) out_path = argv[i + 1];
  }
  if (out_path == NULL) return 3;
  if (strcmp(mode, "error") == 0) return 3;
  if (strcmp(mode, "refute") == 0) return cf_write_text(out_path, "p cnf 1 1\n0\n");
  if (strcmp(mode, "nonempty") == 0) return cf_write_text(out_path, "p cnf 1 1\n1 0\n");
  if (strcmp(mode, "garbage") == 0) return cf_write_text(out_path, "not dimacs\n");
  if (strcmp(mode, "sleep") == 0) {
#if defined(_WIN32)
    Sleep(30000);
#else
    struct timespec ts = {30, 0};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
#endif
    return 0;
  }
  if (in_path == NULL) return 3;
  return cf_copy_file(in_path, out_path); /* "sat" (identity) */
}
