/* test_cs_witness.c - C equivalent of tests/test_witness_library.cpp:
 * exhaustive validation of every complete truth table through four
 * inputs via an independent scalar simulator, witness-cache fault
 * isolation (SW1), append semantics, and constructive golden cases
 * recorded from the C++ synsat_synth --construct-only oracle. */
#include "cs_bounds.h"
#include "cs_constructive.h"
#include "cs_data.h"
#include "cs_synth.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static FILE *cs_fopen(const char *path, const char *mode) {
#if defined(_WIN32)
  FILE *f = NULL;
  if (fopen_s(&f, path, mode) != 0) return NULL;
  return f;
#else
  return fopen(path, mode);
#endif
}

static int cs_freopen_stderr(const char *path) {
  /* Binary mode so the captured warning keeps LF bytes on Windows
   * (text mode would CRLF-translate). */
#if defined(_WIN32)
  FILE *stream = stderr;
  return freopen_s(&stream, path, "wb", stderr) == 0;
#else
  return freopen(path, "wb", stderr) != NULL;
#endif
}

static int failures = 0;

static void check(int cond, const char *what, int n, unsigned f) {
  if (!cond) {
    printf("FAIL: %s n=%d tt=%u\n", what, n, f);
    failures += 1;
  }
}

static int simulates_xor2(const CsConstructiveResult *w) {
  int r;
  if (!w->found) return 0;
  for (r = 0; r < 4; ++r) {
    int v[8];
    size_t count = 2, i;
    int out;
    v[0] = r & 1;
    v[1] = (r >> 1) & 1;
    for (i = 0; i < w->gate_count; ++i) {
      const CsGate *g = &w->gates[i];
      if (g->fanin0 < 0 || g->fanin0 >= g->fanin1 || g->fanin1 >= (int)count) return 0;
      v[count++] = (g->truth_table >> (v[g->fanin0] + 2 * v[g->fanin1])) & 1;
    }
    out = w->output_is_constant ? w->constant_value
                                : v[w->output_node] ^ (w->output_inverted ? 1 : 0);
    if (out != ((6 >> r) & 1)) return 0;
  }
  return 1;
}

static char *read_file(const char *path) {
  FILE *in = cs_fopen(path, "rb");
  char *buf;
  size_t cap = 4096, len = 0;
  if (!in) return NULL;
  buf = (char *)malloc(cap);
  if (!buf) { fclose(in); return NULL; }
  for (;;) {
    size_t got;
    if (len + 1024 + 1 > cap) {
      char *next;
      cap *= 2;
      next = (char *)realloc(buf, cap);
      if (!next) { free(buf); fclose(in); return NULL; }
      buf = next;
    }
    got = fread(buf + len, 1, 1024, in);
    len += got;
    if (got < 1024) break;
  }
  fclose(in);
  buf[len] = '\0';
  return buf;
}

static int write_file(const char *path, const char *content) {
  FILE *out = cs_fopen(path, "wb");
  if (!out) return 0;
  fputs(content, out);
  return fclose(out) == 0;
}

static int stderr_counter = 0;

/* Runs the XOR2 cache probe with stderr redirected to a temp file so the
 * exact aggregated warning text can be asserted. stderr ends up attached
 * to the null device; the next probe reopens it. */
static void run_xor2_cache(const char *path, CsConstructiveResult *out, char **warn_out) {
  char tmpname[64];
  uint8_t t[4] = {0, 1, 1, 0};
  uint8_t c[4] = {1, 1, 1, 1};
  CsOptions options;
  int rc;
  snprintf(tmpname, sizeof(tmpname), "cs_witness_stderr_%d.txt", stderr_counter++);
  if (!cs_freopen_stderr(tmpname)) {
    printf("FAIL: cannot redirect stderr for cache probe\n");
    failures += 1;
  }
  cs_options_init(&options);
  options.witness_cache = path;
  rc = cs_construct_aig(2, t, c, 4, 3, 3, &options, out);
  if (rc != 0) {
    printf("FAIL: cache probe construct rc=%d\n", rc);
    failures += 1;
  }
  fflush(stderr);
#ifdef _WIN32
  (void)cs_freopen_stderr("NUL");
#else
  (void)cs_freopen_stderr("/dev/null");
#endif
  *warn_out = read_file(tmpname);
  remove(tmpname);
}

static void test_exhaustive_library(void) {
  CsOptions options;
  int all = 0, exact = 0;
  int n;
  cs_options_init(&options);
  options.constructive = 1;
  options.constructive_attempts = 1;
  for (n = 0; n <= 4; ++n) {
    const int rows = 1 << n;
    const unsigned mask = rows == 32 ? 0xffffffffu : ((1u << rows) - 1u);
    unsigned f;
    for (f = 0; f <= mask; ++f) {
      uint8_t t[16], c[16];
      CsConstructiveResult w;
      int r, size, lb, rc;
      for (r = 0; r < rows; ++r) {
        t[r] = (uint8_t)((f >> r) & 1u);
        c[r] = 1;
      }
      rc = cs_construct_aig(n, t, c, (size_t)rows, 15, 15, &options, &w);
      check(rc == 0, "construct rc", n, f);
      check(w.found, "missing witness", n, f);
      check(w.attempts == 0, "unexpected search", n, f);
      if (!w.found) { cs_constructive_result_clear(&w); continue; }
      for (r = 0; r < rows; ++r) {
        int v[32];
        size_t count = 0, i;
        int j, out;
        for (j = 0; j < n; ++j) v[count++] = (r >> j) & 1;
        for (i = 0; i < w.gate_count; ++i) {
          const CsGate *g = &w.gates[i];
          check(g->fanin0 >= 0 && g->fanin0 < g->fanin1 &&
                    g->fanin1 < (int)count,
                "bad fanins", n, f);
          check(g->truth_table == 2 || g->truth_table == 4 ||
                    g->truth_table == 8 || g->truth_table == 14,
                "bad operator", n, f);
          v[count++] =
              (g->truth_table >> (v[g->fanin0] + 2 * v[g->fanin1])) & 1;
        }
        out = w.output_is_constant ? w.constant_value
                                    : v[w.output_node] ^ (w.output_inverted ? 1 : 0);
        check(out == t[r], "incorrect witness", n, f);
      }
      size = (int)w.gate_count;
      lb = cs_circuit_lower_bound(n, t, c, (size_t)rows, 0, 0);
      check(lb >= 0 && lb <= size, "bound exceeds witness", n, f);
      if (n <= 3) check(lb == size, "small exact size mismatch", n, f);
      if (n == 4) {
        const int e =
            cs_enumerated_bounds4[(f ^ (f & 1 ? mask : 0u)) >> 1];
        if (e <= 6) check(size == e, "enumerated size mismatch", n, f);
      }
      all += 1;
      exact += lb == size;
      cs_constructive_result_clear(&w);
      if (failures > 20) return;
    }
  }
  printf("Exhaustive scalar witness validation: %d truth tables; %d meet "
         "the independent mathematical lower bound.\n",
         all, exact);
  check(all == 65814, "exhaustive count (2+4+16+256+65536)", 0, 0);
}

static void test_cache_fault_isolation(void) {
  const char *good = "SW1 2 6 3 4 0 2 0 1 4 0 1 14 2 3\n";
  const char *poison = "SW1 2 6 3 4 0 2 0 1 4 0 1 2 2 3\n";
  const char *bad_version = "SX1 2 6 3 4 0 2 0 1 4 0 1 14 2 3\n";
  const char *truncated = "SW1 2 6 3 4 0 2 0 1 4 0";
  const char *warn1 = "warning: ignored 1 invalid witness-cache line(s)\n";
  CsConstructiveResult w;
  char *warn = NULL;
  size_t gi;

  /* (1) corrupt line + valid line */
  check(write_file("cs_cache_corrupt_then_good.txt", ""), "write cache1", 2, 6);
  {
    char buf[1024];
    snprintf(buf, sizeof(buf), "%s%s", bad_version, good);
    check(write_file("cs_cache_corrupt_then_good.txt", buf), "write cache1b", 2, 6);
  }
  run_xor2_cache("cs_cache_corrupt_then_good.txt", &w, &warn);
  check(w.found && strcmp(w.method, "witness-cache") == 0 && simulates_xor2(&w),
        "cache valid line after corrupt line not used", 2, 6);
  check(warn && strcmp(warn, warn1) == 0, "expected single invalid-line warning", 2, 6);
  free(warn); warn = NULL;
  cs_constructive_result_clear(&w);
  remove("cs_cache_corrupt_then_good.txt");

  /* (1b) two invalid lines, one aggregated warning */
  {
    char buf[1024];
    snprintf(buf, sizeof(buf), "%s%s\n%s", bad_version, truncated, good);
    check(write_file("cs_cache_two_bad.txt", buf), "write cache2", 2, 6);
  }
  run_xor2_cache("cs_cache_two_bad.txt", &w, &warn);
  check(w.found && strcmp(w.method, "witness-cache") == 0 && simulates_xor2(&w),
        "cache valid line after two bad lines not used", 2, 6);
  check(warn && strcmp(warn, "warning: ignored 2 invalid witness-cache line(s)\n") == 0,
        "expected aggregated 2-line warning", 2, 6);
  free(warn); warn = NULL;
  cs_constructive_result_clear(&w);
  remove("cs_cache_two_bad.txt");

  /* (2) poisoned only entry: never emitted, falls back */
  check(write_file("cs_cache_poison.txt", poison), "write cache3", 2, 6);
  run_xor2_cache("cs_cache_poison.txt", &w, &warn);
  check(w.found && strcmp(w.method, "witness-cache") != 0 && simulates_xor2(&w),
        "poisoned cache entry emitted or fallback failed", 2, 6);
  {
    int poisoned = w.gate_count == 3 && w.gates[2].truth_table == 2;
    check(!poisoned, "poisoned gates emitted", 2, 6);
  }
  check(warn && strcmp(warn, warn1) == 0, "expected poisoned-line warning", 2, 6);
  free(warn); warn = NULL;
  cs_constructive_result_clear(&w);
  remove("cs_cache_poison.txt");

  /* (3) valid line then truncated final line */
  {
    char buf[1024];
    snprintf(buf, sizeof(buf), "%s%s", good, truncated);
    check(write_file("cs_cache_good_trunc.txt", buf), "write cache4", 2, 6);
  }
  run_xor2_cache("cs_cache_good_trunc.txt", &w, &warn);
  check(w.found && strcmp(w.method, "witness-cache") == 0 && simulates_xor2(&w),
        "cache valid line before truncated line not used", 2, 6);
  check(warn && strcmp(warn, warn1) == 0, "expected truncated-line warning", 2, 6);
  free(warn); warn = NULL;
  cs_constructive_result_clear(&w);
  remove("cs_cache_good_trunc.txt");

  /* header-only line */
  check(write_file("cs_cache_header.txt", "SW1 2 6 3 4 0\n"), "write cache5", 2, 6);
  run_xor2_cache("cs_cache_header.txt", &w, &warn);
  check(w.found && strcmp(w.method, "witness-cache") != 0 && simulates_xor2(&w),
        "header-only cache not handled", 2, 6);
  check(warn && strcmp(warn, warn1) == 0, "expected header-only warning", 2, 6);
  free(warn); warn = NULL;
  cs_constructive_result_clear(&w);
  remove("cs_cache_header.txt");

  /* missing and empty caches silently ignored */
  run_xor2_cache("cs_cache_missing.txt", &w, &warn);
  check(w.found && strcmp(w.method, "witness-cache") != 0 && simulates_xor2(&w) &&
            warn && warn[0] == '\0',
        "missing cache changed behavior", 2, 6);
  free(warn); warn = NULL;
  cs_constructive_result_clear(&w);

  check(write_file("cs_cache_empty.txt", ""), "write cache6", 2, 6);
  run_xor2_cache("cs_cache_empty.txt", &w, &warn);
  check(w.found && strcmp(w.method, "witness-cache") != 0 && simulates_xor2(&w) &&
            warn && warn[0] == '\0',
        "empty cache changed behavior", 2, 6);
  free(warn); warn = NULL;
  cs_constructive_result_clear(&w);
  remove("cs_cache_empty.txt");

  (void)gi;
  printf("Witness-cache fault isolation: corrupt, poisoned, truncated and "
         "header-only lines skipped with one warning; valid entries and "
         "silently-missing/empty caches unchanged.\n");
}

static void test_append_cache(void) {
  uint8_t t[4] = {0, 1, 1, 0};
  uint8_t c[4] = {1, 1, 1, 1};
  uint8_t partial[4] = {1, 1, 1, 0};
  CsOptions options;
  CsConstructiveResult w;
  const char *path = "cs_cache_append.txt";
  char *content;
  int rc;
  cs_options_init(&options);
  options.constructive = 1;
  rc = cs_construct_aig(2, t, c, 4, 3, 3, &options, &w);
  check(rc == 0 && w.found, "append setup construct", 2, 6);
  remove(path);
  rc = cs_append_witness_cache(path, 2, t, c, 4, &w, 1);
  check(rc == 0, "append valid witness", 2, 6);
  content = read_file(path);
  check(content && strncmp(content, "SW1 2 6 ", 8) == 0, "appended SW1 line shape", 2, 6);
  free(content);
  /* dedup: a second append of the same witness is a no-op */
  rc = cs_append_witness_cache(path, 2, t, c, 4, &w, 1);
  check(rc == 0, "append dedup rc", 2, 6);
  content = read_file(path);
  check(content && strchr(content + 1, '\n') == strrchr(content, '\n') &&
            content[strlen(content) - 1] == '\n',
        "append dedup keeps one line", 2, 6);
  free(content);
  /* non-SAT status is a silent no-op */
  rc = cs_append_witness_cache(path, 2, t, c, 4, &w, 0);
  check(rc == 0, "append non-SAT no-op", 2, 6);
  /* partial care is a silent no-op */
  rc = cs_append_witness_cache(path, 2, t, partial, 4, &w, 1);
  check(rc == 0, "append partial-care no-op", 2, 6);
  /* invalid witness refused */
  {
    CsConstructiveResult bad = w;
    CsGate bad_gates[3];
    memcpy(bad_gates, w.gates, sizeof(bad_gates));
    bad_gates[2].truth_table = 2;
    bad.gates = bad_gates;
    rc = cs_append_witness_cache(path, 2, t, c, 4, &bad, 1);
    check(rc == -2, "append refuses invalid witness", 2, 6);
  }
  cs_constructive_result_clear(&w);
  remove(path);
}

static void expect_gates(const CsConstructiveResult *w, const int (*expected)[3],
                         size_t count, const char *label) {
  size_t i;
  if (w->gate_count != count) {
    printf("FAIL: %s gate count %zu != %zu\n", label, w->gate_count, count);
    failures += 1;
    return;
  }
  for (i = 0; i < count; ++i) {
    if (w->gates[i].truth_table != expected[i][0] ||
        w->gates[i].fanin0 != expected[i][1] || w->gates[i].fanin1 != expected[i][2]) {
      printf("FAIL: %s gate %zu = [%d,%d,%d], want [%d,%d,%d]\n", label, i,
             w->gates[i].truth_table, w->gates[i].fanin0, w->gates[i].fanin1,
             expected[i][0], expected[i][1], expected[i][2]);
      failures += 1;
      return;
    }
  }
}

static void test_constructive_goldens(void) {
  CsOptions options;
  CsConstructiveResult w;
  uint8_t t[16], c[16];
  int r, rc;
  static const int xor2_gates[3][3] = {{2, 0, 1}, {4, 0, 1}, {14, 2, 3}};
  static const int parity4_gates[9][3] = {
      {2, 1, 3}, {4, 1, 3}, {14, 4, 5}, {4, 2, 6}, {2, 2, 6},
      {14, 7, 8}, {4, 0, 9}, {2, 0, 9}, {14, 10, 11}};

  /* XOR2 enumerated-library lookup, attempts 0 */
  {
    uint8_t t2[4] = {0, 1, 1, 0}, c2[4] = {1, 1, 1, 1};
    cs_options_init(&options);
    options.constructive = 1;
    rc = cs_construct_aig(2, t2, c2, 4, 3, 3, &options, &w);
    check(rc == 0 && w.found, "xor2 construct", 2, 6);
    check(w.attempts == 0 && strcmp(w.method, "enumerated-library") == 0,
          "xor2 method/attempts", 2, 6);
    check(w.output_node == 4 && !w.output_inverted && !w.output_is_constant,
          "xor2 output", 2, 6);
    expect_gates(&w, xor2_gates, 3, "xor2");
    cs_constructive_result_clear(&w);
  }

  /* Zero-gate literal and constant */
  {
    uint8_t t2[4] = {0, 1, 0, 1}, c2[4] = {1, 1, 1, 1};
    cs_options_init(&options);
    options.constructive = 1;
    rc = cs_construct_aig(2, t2, c2, 4, 0, 0, &options, &w);
    check(rc == 0 && w.found && w.output_is_constant == 0 && w.output_node == 0 &&
              w.gate_count == 0 && w.attempts == 0 && strcmp(w.method, "literal") == 0,
          "literal zero-gate witness", 2, 0xa);
    cs_constructive_result_clear(&w);
    {
      uint8_t t0[4] = {0, 0, 0, 0};
      rc = cs_construct_aig(2, t0, c2, 4, 0, 0, &options, &w);
      check(rc == 0 && w.found && w.output_is_constant && w.constant_value == 0 &&
                w.gate_count == 0,
            "constant zero-gate witness", 2, 0);
      cs_constructive_result_clear(&w);
    }
  }

  /* PARITY4 tables */
  for (r = 0; r < 16; ++r) {
    t[r] = (uint8_t)((0x6996 >> r) & 1u);
    c[r] = 1;
  }

  /* Supplemental-library witness at the optimum, full attempt budget
   * (oracle attempts: 50000). */
  cs_options_init(&options);
  options.constructive = 1;
  rc = cs_construct_aig(4, t, c, 16, 12, 8, &options, &w);
  check(rc == 0 && w.found, "parity4 construct", 4, 0x6996);
  check(w.attempts == 50000, "parity4 attempts == oracle 50000", 4, 0x6996);
  check(strcmp(w.method, "supplemental-library") == 0, "parity4 method", 4, 0x6996);
  check(w.output_node == 12 && !w.output_inverted, "parity4 output", 4, 0x6996);
  expect_gates(&w, parity4_gates, 9, "parity4");
  cs_constructive_result_clear(&w);

  /* Below the optimum: NO_WITNESS with oracle attempts 24. */
  cs_options_init(&options);
  options.constructive = 1;
  rc = cs_construct_aig(4, t, c, 16, 3, 8, &options, &w);
  check(rc == 0 && !w.found, "parity4 max3 no witness", 4, 0x6996);
  check(w.attempts == 24, "parity4 max3 attempts == oracle 24", 4, 0x6996);
  cs_constructive_result_clear(&w);

  /* Recursive mode reaches the same gates via the recursive Shannon
   * form with the full attempt budget (oracle attempts: 50000). */
  cs_options_init(&options);
  options.constructive = 1;
  options.recursive_constructive = 1;
  rc = cs_construct_aig(4, t, c, 16, 12, 8, &options, &w);
  check(rc == 0 && w.found, "parity4 recursive construct", 4, 0x6996);
  check(w.attempts == 50000, "parity4 recursive attempts == oracle 50000", 4, 0x6996);
  check(strcmp(w.method, "recursive-cofactor-shannon") == 0,
        "parity4 recursive method", 4, 0x6996);
  expect_gates(&w, parity4_gates, 9, "parity4 recursive");
  cs_constructive_result_clear(&w);
}

int main(void) {
  test_exhaustive_library();
  test_constructive_goldens();
  test_append_cache();
  test_cache_fault_isolation();
  if (failures) {
    printf("test_cs_witness: %d failure(s)\n", failures);
    return 1;
  }
  printf("test_cs_witness: all checks passed\n");
  return 0;
}
