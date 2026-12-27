/* test_cfcert_math_store.c - C port of the generator/store blocks of
 * tests/test_math_certificate.cpp, against the csynth generator sources
 * compiled directly into this test (see cfcert/CMakeLists.txt):
 *   - exhaustive ternary roundtrip (6,561 codes): generated certificate
 *     checks to cs_circuit_lower_bound, and small (exact+1) is rejected
 *     whenever exact < 6
 *   - random-circuit partial-spec roundtrips, n=4..6 (C++ mt19937 ->
 *     local xorshift64 with a fixed seed; same intent, not the same
 *     corpus)
 *   - independent four-input floor vs enumerated_bounds4 capped at 5,
 *     all 32,768 ids (checker-side enumeration, no tables)
 *   - ba3f / parity4 generator texts: FNV-1a64 pins from the SYN-1
 *     report, checker lowers 4/5 (enum4) and 8, npn reuse present
 *   - parity3 store: first call generates, second reuses with identical
 *     text, wrong-target cache entry and garbage entry are regenerated,
 *     exactly one published file remains
 *   - enumerate_four key separation (four- prefix), floors helper
 *
 * The minimum_aig integration blocks of the C++ test are NOT ported
 * (SAT-search driver, Phase 7). */
#include "cf_math.h"
#include "cf_util.h"
#include "cs_bounds.h"
#include "cs_data.h"
#include "cs_math_store.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#include <Windows.h>
#include <direct.h>
#include <process.h>
#else
#include <dirent.h>
#include <unistd.h>
#endif

#define H "SYNSAT-AIG-BOUND-1\n"

static int failures = 0;

static void check(int cond, const char *what) {
  if (!cond) {
    printf("FAIL: %s\n", what);
    failures += 1;
  }
}

static uint64_t fnv_text(const char *text) {
  uint64_t h = UINT64_C(0xcbf29ce484222325);
  const unsigned char *p = (const unsigned char *)text;
  while (*p) {
    h ^= *p++;
    h *= UINT64_C(0x100000001b3);
  }
  return h;
}

static int check_generated(const char *text, const CfMathTarget *expected,
                           int *lower_out) {
  CfMathBound bound;
  char err[256];
  err[0] = '\0';
  if (cf_check_math_certificate_text(text, strlen(text), expected, &bound,
                                     err, sizeof(err)) != 0) {
    printf("FAIL: generated certificate rejected: %s\ncert:\n%s\n", err, text);
    failures += 1;
    return -1;
  }
  *lower_out = bound.lower;
  return 0;
}

static uint64_t rng_state = UINT64_C(0x9e3779b97f4a7c15);
static uint64_t rng_next(void) {
  uint64_t x = rng_state;
  x ^= x >> 12;
  x ^= x << 25;
  x ^= x >> 27;
  rng_state = x;
  return x * UINT64_C(0x2545f4914f6cdd1d);
}

/* Exhaustive ternary roundtrip (C++ test lines 51-67). */
static void test_exhaustive_ternary(void) {
  uint8_t truth[8], care[8];
  int code;
  for (code = 0; code < 6561; ++code) {
    int remaining = code;
    int row, lower = -1, exact;
    CfMathTarget target;
    char *text;
    char reject_text[256];
    int written;
    for (row = 0; row < 8; ++row) {
      care[row] = (remaining % 3 != 0);
      truth[row] = (remaining % 3 == 2);
      remaining /= 3;
    }
    if (cf_pack_math_target(3, truth, care, 8, &target) != 0) {
      check(0, "ternary pack");
      return;
    }
    text = cs_format_math_certificate(3, truth, care, 8, 0);
    if (!text) {
      check(0, "ternary certificate generated");
      return;
    }
    if (check_generated(text, &target, &lower) != 0) {
      free(text);
      return;
    }
    free(text);
    exact = cs_circuit_lower_bound(3, truth, care, 8, 0, 0);
    if (lower != exact) {
      printf("FAIL: ternary code %d lower %d exact %d\n", code, lower, exact);
      failures += 1;
      return;
    }
    if (exact < 6) {
      CfMathBound bound;
      char err[256];
      err[0] = '\0';
      written = snprintf(reject_text, sizeof(reject_text),
                         H "3 %llu %llu small %d\nroot 0\n",
                         (unsigned long long)target.truth,
                         (unsigned long long)target.care, exact + 1);
      if (written < 0 ||
          cf_check_math_certificate_text(reject_text, strlen(reject_text),
                                         &target, &bound, err,
                                         sizeof(err)) == 0) {
        printf("FAIL: ternary code %d small %d accepted\n", code, exact + 1);
        failures += 1;
        return;
      }
    }
  }
}

/* Random signed circuits give known-size upper bounds (C++ test lines
 * 70-98, with a local fixed-seed xorshift instead of mt19937). */
static void test_random_circuits(void) {
  int n, trial;
  for (n = 4; n <= 6; ++n) {
    for (trial = 0; trial < 100; ++trial) {
      uint64_t wires[16];
      int wire_count = 0;
      const int rows = 1 << n;
      int gates, k, row, lower = -1;
      uint8_t t[64], c[64];
      CfMathTarget target;
      char *text;
      for (row = 0; row < n; ++row) {
        uint64_t column = 0;
        int r;
        for (r = 0; r < rows; ++r)
          if ((r >> row) & 1) column |= UINT64_C(1) << r;
        wires[wire_count++] = column;
      }
      gates = 1 + (int)(rng_next() % 10);
      for (k = 0; k < gates; ++k) {
        uint64_t a = wires[rng_next() % (uint64_t)wire_count];
        uint64_t b = wires[rng_next() % (uint64_t)wire_count];
        if (rng_next() % 2) a = ~a;
        if (rng_next() % 2) b = ~b;
        wires[wire_count++] = a & b;
      }
      for (row = 0; row < rows; ++row) {
        t[row] = (uint8_t)((wires[wire_count - 1] >> row) & 1);
        c[row] = (uint8_t)(rng_next() % 3 != 0);
      }
      if (cf_pack_math_target(n, t, c, (size_t)rows, &target) != 0) {
        check(0, "random pack");
        return;
      }
      text = cs_format_math_certificate(n, t, c, (size_t)rows, 0);
      if (!text) {
        check(0, "random certificate generated");
        return;
      }
      if (check_generated(text, &target, &lower) != 0) {
        free(text);
        return;
      }
      free(text);
      if (lower > gates) {
        printf("FAIL: random n=%d lower %d exceeds known size %d\n", n, lower,
               gates);
        failures += 1;
        return;
      }
    }
  }
}

static void test_four_input_enumeration(void) {
  unsigned id;
  for (id = 0; id < 32768; ++id) {
    int known = cs_enumerated_bounds4[id];
    int expected = known < CF_CERTIFIED_FOUR_INPUT_CAP
                       ? known
                       : CF_CERTIFIED_FOUR_INPUT_CAP;
    const CfMathTarget target = {4, (uint64_t)(id << 1), 0xffff};
    const int got = cf_independent_four_input_lower_bound(target);
    if (got != expected) {
      printf("FAIL: independent floor id=%u got=%d want=%d\n", id, got,
             expected);
      failures += 1;
      return;
    }
  }
}

static void tables_from_tt(int n, uint64_t tt, uint8_t *truth, uint8_t *care) {
  const int rows = 1 << n;
  int r;
  for (r = 0; r < rows; ++r) {
    truth[r] = (uint8_t)((tt >> r) & 1u);
    care[r] = 1;
  }
}

static void test_generator_texts(void) {
  uint8_t truth[16], care[16];
  int lower = -1;
  char *text;
  CfMathTarget target;

  tables_from_tt(4, 0xba3f, truth, care);
  check(cf_pack_math_target(4, truth, care, 16, &target) == 0, "ba3f pack");
  text = cs_format_math_certificate(4, truth, care, 16, 0);
  check(text != NULL, "ba3f certificate generated");
  if (text) {
    check_generated(text, &target, &lower);
    check(lower == 4, "ba3f lower 4");
    check(strstr(text, " small4 ") == NULL, "ba3f without enum4 has no small4");
    check(fnv_text(text) == UINT64_C(2070299356117682356),
          "ba3f cert text FNV pin (SYN-1)");
    free(text);
  }
  text = cs_format_math_certificate(4, truth, care, 16, 1);
  check(text != NULL, "ba3f enum4 certificate generated");
  if (text) {
    check_generated(text, &target, &lower);
    check(lower == 5, "ba3f enum4 lower 5");
    check(strstr(text, " small4 5\n") != NULL, "ba3f enum4 has small4 5");
    check(fnv_text(text) == UINT64_C(3298627782801889438),
          "ba3f enum4 cert text FNV pin (SYN-1)");
    free(text);
  }

  tables_from_tt(4, 0x6996, truth, care);
  check(cf_pack_math_target(4, truth, care, 16, &target) == 0, "parity4 pack");
  text = cs_format_math_certificate(4, truth, care, 16, 0);
  check(text != NULL, "parity4 certificate generated");
  if (text) {
    check_generated(text, &target, &lower);
    check(lower == 8, "parity4 lower 8 (NPN reuse preserves bound)");
    check(strstr(text, " npn ") != NULL, "parity4 producer reuses via npn");
    check(fnv_text(text) == UINT64_C(17324658497194229762),
          "parity4 cert text FNV pin (SYN-1)");
    free(text);
  }
}

/* ---- filesystem helpers for the store tests ---- */

static unsigned long test_pid(void) {
#if defined(_WIN32)
  return (unsigned long)_getpid();
#else
  return (unsigned long)getpid();
#endif
}

static void make_test_dir(char *buf, size_t cap, const char *tag) {
  static unsigned sequence = 0;
  (void)snprintf(buf, cap, "cfmath-%s-test-%llu-%lu-%u", tag,
                 (unsigned long long)time(NULL), test_pid(), sequence++);
}

static int dir_entry_count(const char *directory) {
  int count = 0;
#if defined(_WIN32)
  char pattern[1024];
  WIN32_FIND_DATAA data;
  HANDLE handle;
  (void)snprintf(pattern, sizeof(pattern), "%s\\*", directory);
  handle = FindFirstFileA(pattern, &data);
  if (handle == INVALID_HANDLE_VALUE) return -1;
  do {
    if (strcmp(data.cFileName, ".") != 0 && strcmp(data.cFileName, "..") != 0)
      ++count;
  } while (FindNextFileA(handle, &data));
  FindClose(handle);
#else
  DIR *dir = opendir(directory);
  struct dirent *entry;
  if (!dir) return -1;
  while ((entry = readdir(dir)) != NULL) {
    if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0)
      ++count;
  }
  closedir(dir);
#endif
  return count;
}

static void remove_test_dir(const char *directory) {
  /* Remove the (at most a few) published files, then the directory. */
#if defined(_WIN32)
  char pattern[1024];
  WIN32_FIND_DATAA data;
  HANDLE handle;
  (void)snprintf(pattern, sizeof(pattern), "%s\\*", directory);
  handle = FindFirstFileA(pattern, &data);
  if (handle != INVALID_HANDLE_VALUE) {
    do {
      char path[1024];
      if (strcmp(data.cFileName, ".") == 0 || strcmp(data.cFileName, "..") == 0)
        continue;
      (void)snprintf(path, sizeof(path), "%s\\%s", directory, data.cFileName);
      (void)remove(path);
    } while (FindNextFileA(handle, &data));
    FindClose(handle);
  }
  (void)_rmdir(directory);
#else
  DIR *dir = opendir(directory);
  if (dir) {
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
      char path[1024];
      if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
        continue;
      (void)snprintf(path, sizeof(path), "%s/%s", directory, entry->d_name);
      (void)remove(path);
    }
    closedir(dir);
  }
  (void)rmdir(directory);
#endif
}

static int write_file(const char *path, const char *text) {
  FILE *f = cfcert_fopen(path, "wb");
  if (!f) return -1;
  if (fwrite(text, 1, strlen(text), f) != strlen(text)) {
    fclose(f);
    return -1;
  }
  return fclose(f) == 0 ? 0 : -1;
}

static int ends_with(const char *text, const char *suffix) {
  const size_t tlen = strlen(text), slen = strlen(suffix);
  return tlen >= slen && strcmp(text + tlen - slen, suffix) == 0;
}

/* Parity3 store reuse/regeneration (C++ test lines 171-197). */
static void test_store_parity3(void) {
  uint8_t truth[8], care[8];
  int row;
  char directory[256];
  char err[256];
  CsStoredMathCertificate created, loaded, repaired, regenerated;
  char *generated;

  for (row = 0; row < 8; ++row) {
    care[row] = 1;
    truth[row] = (uint8_t)((0x96 >> row) & 1);
  }
  make_test_dir(directory, sizeof(directory), "store");
  remove_test_dir(directory);
  err[0] = '\0';

  memset(&created, 0, sizeof(created));
  check(cs_get_math_certificate(directory, 3, truth, care, 8, 0, &created, err,
                                sizeof(err)) == 0,
        "store first call succeeds");
  check(!created.reused && created.lower == 6,
        "store first call generates with lower 6");
  check(created.path && ends_with(created.path, "aig-bound-1-n3-96-ff.math"),
        "store filename encodes the exact target");
  generated = cs_format_math_certificate(3, truth, care, 8, 0);
  check(generated && created.text && strcmp(generated, created.text) == 0,
        "store text equals generator text");

  memset(&loaded, 0, sizeof(loaded));
  check(cs_get_math_certificate(directory, 3, truth, care, 8, 0, &loaded, err,
                                sizeof(err)) == 0,
        "store second call succeeds");
  check(loaded.reused && loaded.text && created.text &&
            strcmp(loaded.text, created.text) == 0,
        "store second call reuses identical text");

  /* A valid certificate for the wrong target at the key path must be
   * regenerated, never returned (check-on-hit). */
  check(write_file(created.path, H "3 105 255 small 6\nroot 0\n") == 0,
        "plant wrong-target cache entry");
  memset(&repaired, 0, sizeof(repaired));
  check(cs_get_math_certificate(directory, 3, truth, care, 8, 0, &repaired, err,
                                sizeof(err)) == 0,
        "store repairs wrong-target entry");
  check(!repaired.reused && repaired.text && created.text &&
            strcmp(repaired.text, created.text) == 0,
        "repaired entry regenerated identically");
  check(dir_entry_count(directory) == 1,
        "store leaves only the published proof");

  /* Garbage at the key path likewise regenerates. */
  check(write_file(created.path, "not a certificate\n") == 0,
        "plant garbage cache entry");
  memset(&regenerated, 0, sizeof(regenerated));
  check(cs_get_math_certificate(directory, 3, truth, care, 8, 0, &regenerated,
                                err, sizeof(err)) == 0,
        "store repairs garbage entry");
  check(!regenerated.reused && regenerated.text && created.text &&
            strcmp(regenerated.text, created.text) == 0,
        "garbage entry regenerated identically");

  /* Invalid targets are errors with *out zeroed. */
  {
    CsStoredMathCertificate bad;
    memset(&bad, 0, sizeof(bad));
    err[0] = '\0';
    check(cs_get_math_certificate(directory, 7, truth, care, 8, 0, &bad, err,
                                  sizeof(err)) != 0 &&
              bad.path == NULL && bad.text == NULL && err[0] != '\0',
          "store invalid n rejected");
  }

  free(generated);
  cs_stored_math_certificate_release(&created);
  cs_stored_math_certificate_release(&loaded);
  cs_stored_math_certificate_release(&repaired);
  cs_stored_math_certificate_release(&regenerated);
  remove_test_dir(directory);
}

/* enumerate_four key separation: distinct files, each checked hit. */
static void test_store_enum4_keys(void) {
  uint8_t truth[16], care[16];
  char directory[256];
  char err[256];
  CsStoredMathCertificate plain, four, plain2;

  tables_from_tt(4, 0xba3f, truth, care);
  make_test_dir(directory, sizeof(directory), "enum4");
  remove_test_dir(directory);
  err[0] = '\0';

  memset(&plain, 0, sizeof(plain));
  check(cs_get_math_certificate(directory, 4, truth, care, 16, 0, &plain, err,
                                sizeof(err)) == 0 &&
            !plain.reused && plain.lower == 4,
        "store plain ba3f generates lower 4");
  check(plain.path && ends_with(plain.path, "aig-bound-1-n4-ba3f-ffff.math"),
        "plain key has no four- prefix");

  memset(&four, 0, sizeof(four));
  check(cs_get_math_certificate(directory, 4, truth, care, 16, 1, &four, err,
                                sizeof(err)) == 0 &&
            !four.reused && four.lower == 5,
        "store enum4 ba3f generates lower 5");
  check(four.path &&
            ends_with(four.path, "aig-bound-1-four-n4-ba3f-ffff.math"),
        "enum4 key carries the four- prefix");
  check(plain.path && four.path && strcmp(plain.path, four.path) != 0,
        "enum4 keys are distinct files");
  check(dir_entry_count(directory) == 2, "both enum4 keys published");

  memset(&plain2, 0, sizeof(plain2));
  check(cs_get_math_certificate(directory, 4, truth, care, 16, 0, &plain2, err,
                                sizeof(err)) == 0 &&
            plain2.reused && plain2.lower == 4,
        "plain key reuses its own entry");

  cs_stored_math_certificate_release(&plain);
  cs_stored_math_certificate_release(&four);
  cs_stored_math_certificate_release(&plain2);
  remove_test_dir(directory);
}

static void test_floors(void) {
  uint8_t truth[64], care[64];
  int floors[64];
  size_t pairs = 999;
  int i, p;

  /* AND2: hand-derived floors for ops {8,2,4,14} are {1,2,2,2}. */
  tables_from_tt(2, 8, truth, care);
  check(cs_certified_first_gate_floors(2, truth, care, 4, floors, 64,
                                       &pairs) == 0 &&
            pairs == 1 && floors[0] == 1 && floors[1] == 2 && floors[2] == 2 &&
            floors[3] == 2,
        "AND2 certified first-gate floors {1,2,2,2}");

  /* n < 2: no pairs, success. */
  pairs = 999;
  tables_from_tt(1, 2, truth, care);
  check(cs_certified_first_gate_floors(1, truth, care, 2, floors, 64,
                                       &pairs) == 0 &&
            pairs == 0,
        "n=1 floors have no pairs");

  /* Capacity and arity guards. */
  tables_from_tt(4, 0x6996, truth, care);
  check(cs_certified_first_gate_floors(4, truth, care, 16, floors, 2,
                                       &pairs) != 0,
        "floors undersized buffer rejected");
  check(cs_certified_first_gate_floors(7, truth, care, 16, floors, 64,
                                       &pairs) != 0,
        "floors n=7 rejected");

  /* Parity4: 6 pairs; by input symmetry every pair has identical floors,
   * each within 1..8 (cofactor restrictions of parity4 are <= parity3). */
  check(cs_certified_first_gate_floors(4, truth, care, 16, floors, 64,
                                       &pairs) == 0 &&
            pairs == 6,
        "parity4 floors pair count 6");
  for (p = 0; p < 6; ++p) {
    for (i = 0; i < 4; ++i) {
      check(floors[p * 4 + i] >= 1 && floors[p * 4 + i] <= 8,
            "parity4 floor within 1..8");
      check(floors[p * 4 + i] == floors[i], "parity4 floors symmetric");
    }
  }
}

int main(void) {
  test_exhaustive_ternary();
  test_random_circuits();
  test_four_input_enumeration();
  test_generator_texts();
  test_store_parity3();
  test_store_enum4_keys();
  test_floors();
  if (failures) {
    printf("test_cfcert_math_store: %d failure(s)\n", failures);
    return 1;
  }
  printf("test_cfcert_math_store: all checks passed\n");
  return 0;
}
