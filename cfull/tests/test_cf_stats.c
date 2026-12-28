/* test_cf_stats.c - distinct-value pin for cf_stats_add (CfStats
 * accumulation over all CF_STATS_FIELD_COUNT fields). Mirrors the
 * intent of the former C++ Stats::add_stats test: distinct sentinel
 * per field index (a = 1000 + i, b = 2000 + i, so the sum must be
 * 3000 + 2*i) so a transposed, duplicated, or omitted accumulation
 * step cannot pass. cf_stats_add is a flat word loop
 * (cfull/cf_stats.h), so this test pins the loop bound and the
 * per-word accumulation; field ORDER is pinned separately by
 * tools/check_stats_mirrors.py (M1 expected list vs CfStats, M3/M4
 * mirrors). CfStats is static-asserted to be exactly 119 uint64_t
 * words, so the word view below (the same view cf_stats_add uses)
 * addresses field i at word i. Also ports the aliasing / identity /
 * wrapping spot checks of the former test. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cf_stats.h"

static int checks = 0;
static int fails = 0;
#define CHECK(cond, ...)                                                     \
  do {                                                                       \
    ++checks;                                                                \
    if (!(cond)) {                                                           \
      ++fails;                                                               \
      printf("  FAIL line %d: ", __LINE__);                                  \
      printf(__VA_ARGS__);                                                   \
      putchar('\n');                                                         \
    }                                                                        \
  } while (0)

_Static_assert(CF_STATS_FIELD_COUNT == 119, "CfStats must be 119 fields");
_Static_assert(sizeof(CfStats) == CF_STATS_FIELD_COUNT * sizeof(uint64_t),
               "CfStats must be 119 uint64_t words");

static void test_distinct_values(void) {
  CfStats a, b;
  uint64_t* wa = (uint64_t*)&a;
  uint64_t* wb = (uint64_t*)&b;
  size_t i;
  memset(&a, 0, sizeof(a));
  memset(&b, 0, sizeof(b));
  for (i = 0; i < CF_STATS_FIELD_COUNT; i++) {
    wa[i] = 1000 + i;
    wb[i] = 2000 + i;
  }
  cf_stats_add(&a, &b);
  for (i = 0; i < CF_STATS_FIELD_COUNT; i++) {
    CHECK(wa[i] == 3000 + 2 * (uint64_t)i,
          "field %u: got %llu, expected %llu", (unsigned)i,
          (unsigned long long)wa[i],
          (unsigned long long)(3000 + 2 * (uint64_t)i));
  }
}

static void test_alias_identity_wrap(void) {
  /* Aliasing: self-add doubles every field (each word is read before
   * it is written). */
  CfStats x;
  memset(&x, 0, sizeof(x));
  x.conflicts = 3;
  x.search_ns = 5;
  x.walk_improved = 7;
  x.phase_timing_enabled = 9;
  cf_stats_add(&x, &x);
  CHECK(x.conflicts == 6, "alias conflicts: got %llu",
        (unsigned long long)x.conflicts);
  CHECK(x.search_ns == 10, "alias search_ns: got %llu",
        (unsigned long long)x.search_ns);
  CHECK(x.walk_improved == 14, "alias walk_improved: got %llu",
        (unsigned long long)x.walk_improved);
  CHECK(x.phase_timing_enabled == 18, "alias phase_timing_enabled: got %llu",
        (unsigned long long)x.phase_timing_enabled);

  /* Identity: adding a zero CfStats changes nothing. */
  {
    CfStats y = x;
    CfStats zero;
    memset(&zero, 0, sizeof(zero));
    cf_stats_add(&y, &zero);
    CHECK(y.conflicts == x.conflicts && y.search_ns == x.search_ns &&
              y.walk_improved == x.walk_improved &&
              y.phase_timing_enabled == x.phase_timing_enabled,
          "identity: adding zero changed a field");
  }

  /* Wrapping: unsigned addition wraps modulo 2^64. */
  {
    CfStats w, v;
    memset(&w, 0, sizeof(w));
    memset(&v, 0, sizeof(v));
    w.conflicts = UINT64_MAX;
    w.decisions = 1;
    v.conflicts = 1;
    v.decisions = UINT64_MAX;
    cf_stats_add(&w, &v);
    CHECK(w.conflicts == 0, "wrap conflicts: got %llu",
          (unsigned long long)w.conflicts);
    CHECK(w.decisions == 0, "wrap decisions: got %llu",
          (unsigned long long)w.decisions);
  }
}

int main(void) {
  test_distinct_values();
  test_alias_identity_wrap();
  printf("test_cf_stats: %d checks, %d failures\n", checks, fails);
  return fails ? 1 : 0;
}
