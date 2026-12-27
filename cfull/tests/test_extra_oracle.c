/* Adapted from ../cport/test_extra.c for the cfull owned API (plan 3.6.1);
 * scenario expectations unchanged. See test_cf_unit.c. */
/* Extra C17 scenarios for propagate paths outside the 7 oracle
 * scenarios in test_propagate.c (cport-oracle-expectations.md):
 * keep-satisfied-watch (vmtf_ path), stale entries, mid-scan segment
 * growth with pointer rebase, and binary segment growth order.
 * Expectations hand-traced from cdcl/synsat.cpp propagate().
 * Exit code 0 iff every check passes.
 */
#include "cf_solver.h"

/* --- cfull owned-API shim: adapts the cport cp_* oracle scenarios to
 * the owned CfSolver API (plan 3.6.1). ExpStats mirrors CpStats fields;
 * blocker_hits maps to CfStats.watcher_blocker_hits. Stack-struct
 * scenarios keep working via a heap-copy free shim. --- */
#include <stdlib.h>
typedef struct {
  uint64_t propagations, binary_visits, binary_propagations, binary_conflicts;
  uint64_t watcher_visits, blocker_hits, watcher_clause_fetches;
  uint64_t watcher_stale_entries, watcher_relocations;
  uint64_t long_clause_literal_scans, reason_uses;
  uint64_t native_cardinality_propagations, native_cardinality_conflicts;
} ExpStats;
static void test_init(CfSolver* s, int32_t nvars) {
  CfSolver* fresh = cf_new();
  *s = *fresh;
  free(fresh);
  cf_ensure_variable(s, nvars, true);
}
static void test_free(CfSolver* s) {
  CfSolver* copy = (CfSolver*)malloc(sizeof(CfSolver));
  *copy = *s;
  cf_free(copy);
}
static int32_t cp_literal_value(const CfSolver* s, int32_t lit) {
  return cf_literal_value_pub(s, lit);
}
static int32_t cp_attach_clause(CfSolver* s, const int32_t* lits, size_t n) {
  return cf_attach_clause_pub(s, lits, n);
}


#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif

static int g_checks;
static int g_failures;

#define CHECK_EQ_I64(expected, actual)                                    \
  do {                                                                    \
    int64_t e_ = (int64_t)(expected);                                     \
    int64_t a_ = (int64_t)(actual);                                       \
    g_checks++;                                                           \
    if (e_ != a_) {                                                       \
      g_failures++;                                                       \
      printf("  FAIL %s:%d: %s expected=%" PRId64 " actual=%" PRId64 "\n",\
             __FILE__, __LINE__, #actual, e_, a_);                        \
    }                                                                     \
  } while (0)

#define CHECK(cond)                                                       \
  do {                                                                    \
    g_checks++;                                                           \
    if (!(cond)) {                                                        \
      g_failures++;                                                       \
      printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);            \
    }                                                                     \
  } while (0)

static void check_stats(const CfSolver* s, const ExpStats* expected,
                        const char* name) {
  struct {
    const char* field;
    uint64_t expected;
    uint64_t actual;
  } rows[11];
  rows[0].field = "propagations";
  rows[0].expected = expected->propagations;
  rows[0].actual = s->stats.propagations;
  rows[1].field = "binary_visits";
  rows[1].expected = expected->binary_visits;
  rows[1].actual = s->stats.binary_visits;
  rows[2].field = "binary_propagations";
  rows[2].expected = expected->binary_propagations;
  rows[2].actual = s->stats.binary_propagations;
  rows[3].field = "binary_conflicts";
  rows[3].expected = expected->binary_conflicts;
  rows[3].actual = s->stats.binary_conflicts;
  rows[4].field = "watcher_visits";
  rows[4].expected = expected->watcher_visits;
  rows[4].actual = s->stats.watcher_visits;
  rows[5].field = "blocker_hits";
  rows[5].expected = expected->blocker_hits;
  rows[5].actual = s->stats.watcher_blocker_hits;
  rows[6].field = "watcher_clause_fetches";
  rows[6].expected = expected->watcher_clause_fetches;
  rows[6].actual = s->stats.watcher_clause_fetches;
  rows[7].field = "watcher_stale_entries";
  rows[7].expected = expected->watcher_stale_entries;
  rows[7].actual = s->stats.watcher_stale_entries;
  rows[8].field = "watcher_relocations";
  rows[8].expected = expected->watcher_relocations;
  rows[8].actual = s->stats.watcher_relocations;
  rows[9].field = "long_clause_literal_scans";
  rows[9].expected = expected->long_clause_literal_scans;
  rows[9].actual = s->stats.long_clause_literal_scans;
  rows[10].field = "reason_uses";
  rows[10].expected = expected->reason_uses;
  rows[10].actual = s->stats.reason_uses;
  for (int i = 0; i < 11; i++) {
    g_checks++;
    if (rows[i].expected != rows[i].actual) {
      g_failures++;
      printf("  FAIL stats %s.%s expected=%" PRIu64 " actual=%" PRIu64 "\n",
             name, rows[i].field, rows[i].expected, rows[i].actual);
    }
  }
}

static int32_t* find_header(CfSolver* s, int32_t clause_id) {
  size_t pos = 0;
  while (pos + 4 <= s->arena_len) {
    int32_t id = s->arena[pos];
    int32_t n = s->arena[pos + 1];
    if (id == clause_id) return &s->arena[pos];
    pos += 4 + (size_t)n;
  }
  return NULL;
}

static CfClauseList* clause_seg(CfSolver* s, int32_t literal) {
  return &s->watch_lists[cf_literal_index_of(literal)].clauses;
}

static CfWatchSegment* binary_seg(CfSolver* s, int32_t literal) {
  return &s->watch_lists[cf_literal_index_of(literal)].binary;
}

static void scenario(const char* name, int failures_before) {
  if (g_failures == failures_before)
    printf("PASS %s\n", name);
  else
    printf("FAIL %s (%d new failures)\n", name, g_failures - failures_before);
}

/* E1: keep-satisfied-watch (C++ vmtf_ path). Replacement 4 already
 * true: watch stays, blocker := 4, literals not swapped,
 * scans = 1 rejected + 1 qualifier = 2, header[2]=3, relocations=0. */
static void e1_keep_satisfied(void) {
  int before = g_failures;
  CfSolver s;
  test_init(&s, 5);
  s.vmtf = true;
  int32_t lit[5] = {1, 2, 3, 4, 5};
  CHECK_EQ_I64(0, cp_attach_clause(&s, lit, 5));
  CHECK(cf_enqueue_pub(&s, -3, -1));
  CHECK(cf_enqueue_pub(&s, 4, -1));
  CHECK(cf_enqueue_pub(&s, -1, -1));
  CHECK_EQ_I64(CF_NO_CONFLICT, cf_propagate(&s));
  ExpStats expected;
  memset(&expected, 0, sizeof(expected));
  expected.watcher_visits = 1;
  expected.watcher_clause_fetches = 1;
  expected.long_clause_literal_scans = 2;
  check_stats(&s, &expected, "e1");
  int32_t* header = find_header(&s, 0);
  CHECK(header != NULL);
  if (header != NULL) {
    CHECK_EQ_I64(3, header[2]);
    CHECK_EQ_I64(1, header[4]);
    CHECK_EQ_I64(2, header[5]);
    CHECK_EQ_I64(3, header[6]);
    CHECK_EQ_I64(4, header[7]);
    CHECK_EQ_I64(5, header[8]);
  }
  CfClauseList* seg = clause_seg(&s, -1);
  CHECK_EQ_I64(1, seg->size);
  if (seg->size == 1) CHECK_EQ_I64(4, s.watcher_pool[seg->u.begin].blocker);
  CHECK_EQ_I64(0, clause_seg(&s, -4)->size);
  test_free(&s);
  scenario("e1_keep_satisfied_watch", before);
}

/* E2: stale entry via header size < 3 (deleted-clause shape): dropped. */
static void e2_stale_short(void) {
  int before = g_failures;
  CfSolver s;
  test_init(&s, 3);
  int32_t lit[3] = {1, 2, 3};
  CHECK_EQ_I64(0, cp_attach_clause(&s, lit, 3));
  int32_t* header = find_header(&s, 0);
  CHECK(header != NULL);
  if (header != NULL) header[1] = 2;
  CHECK(cf_enqueue_pub(&s, -1, -1));
  CHECK_EQ_I64(CF_NO_CONFLICT, cf_propagate(&s));
  ExpStats expected;
  memset(&expected, 0, sizeof(expected));
  expected.watcher_visits = 1;
  expected.watcher_clause_fetches = 1;
  expected.watcher_stale_entries = 1;
  check_stats(&s, &expected, "e2");
  CHECK_EQ_I64(0, clause_seg(&s, -1)->size);
  test_free(&s);
  scenario("e2_stale_short_clause", before);
}

/* E3: stale entry via watched mismatch (neither watched literal is the
 * falsified one after positions 0/2 are swapped): dropped. */
static void e3_stale_mismatch(void) {
  int before = g_failures;
  CfSolver s;
  test_init(&s, 3);
  int32_t lit[3] = {1, 2, 3};
  CHECK_EQ_I64(0, cp_attach_clause(&s, lit, 3));
  int32_t* header = find_header(&s, 0);
  CHECK(header != NULL);
  if (header != NULL) {
    int32_t tmp = header[4];
    header[4] = header[6];
    header[6] = tmp;
  }
  CHECK(cf_enqueue_pub(&s, -1, -1));
  CHECK_EQ_I64(CF_NO_CONFLICT, cf_propagate(&s));
  ExpStats expected;
  memset(&expected, 0, sizeof(expected));
  expected.watcher_visits = 1;
  expected.watcher_clause_fetches = 1;
  expected.watcher_stale_entries = 1;
  check_stats(&s, &expected, "e3");
  CHECK_EQ_I64(0, clause_seg(&s, -1)->size);
  test_free(&s);
  scenario("e3_stale_watched_mismatch", before);
}

/* E4: relocation into a full destination segment (size==capacity==8)
 * forces append_watcher growth (cap 8->16, segment moved) and pointer
 * rebase mid-scan; the blocker-hit watcher behind it must still be
 * processed and compacted to slot 0 (redundant-store-skip path). */
static void e4_relocation_rebase(void) {
  int before = g_failures;
  CfSolver s;
  test_init(&s, 40);
  int32_t c0[4] = {1, 2, 3, 4};
  CHECK_EQ_I64(0, cp_attach_clause(&s, c0, 4));
  for (int i = 0; i < 8; i++) {
    int32_t filler[3] = {4, 20 + 2 * i, 21 + 2 * i};
    CHECK_EQ_I64(1 + i, cp_attach_clause(&s, filler, 3));
  }
  int32_t c1[3] = {1, 5, 6};
  CHECK_EQ_I64(9, cp_attach_clause(&s, c1, 3));
  CfClauseList* dest = clause_seg(&s, -4);
  CHECK_EQ_I64(8, dest->size);
  CHECK_EQ_I64(8, dest->capacity);
  uint32_t old_dest_begin = dest->u.begin;
  CHECK(cf_enqueue_pub(&s, -3, -1));
  CHECK(cf_enqueue_pub(&s, 5, -1));
  CHECK(cf_enqueue_pub(&s, -1, -1));
  CHECK_EQ_I64(CF_NO_CONFLICT, cf_propagate(&s));
  ExpStats expected;
  memset(&expected, 0, sizeof(expected));
  expected.watcher_visits = 2;
  expected.blocker_hits = 1;
  expected.watcher_clause_fetches = 1;
  expected.watcher_relocations = 1;
  expected.long_clause_literal_scans = 2;
  check_stats(&s, &expected, "e4");
  dest = clause_seg(&s, -4);
  CHECK_EQ_I64(9, dest->size);
  CHECK_EQ_I64(16, dest->capacity);
  CHECK(dest->u.begin != old_dest_begin);
  if (dest->size == 9) {
    for (int i = 0; i < 8; i++) {
      CHECK_EQ_I64(20 + 2 * i, s.watcher_pool[dest->u.begin + (uint32_t)i].blocker);
    }
    CHECK_EQ_I64(2, s.watcher_pool[dest->u.begin + 8].blocker);
  }
  CfClauseList* src = clause_seg(&s, -1);
  CHECK_EQ_I64(1, src->size);
  if (src->size == 1) {
    int32_t* c1header = find_header(&s, 9);
    CHECK(c1header != NULL);
    if (c1header != NULL) {
      uint32_t c1ref = (uint32_t)(c1header - s.arena) + 4u;
      CHECK_EQ_I64(c1ref, s.watcher_pool[src->u.begin].ref);
    }
    CHECK_EQ_I64(5, s.watcher_pool[src->u.begin].blocker);
  }
  int32_t* h0 = find_header(&s, 0);
  CHECK(h0 != NULL);
  if (h0 != NULL) {
    CHECK_EQ_I64(4, h0[4]);
    CHECK_EQ_I64(1, h0[7]);
    CHECK_EQ_I64(3, h0[2]);
  }
  test_free(&s);
  scenario("e4_relocation_growth_rebase", before);
}

/* E5: binary segment growth (9th append moves cap 8 -> 16) preserves
 * attach order; propagation implies 2..10 in order. */
static void e5_binary_growth(void) {
  int before = g_failures;
  CfSolver s;
  test_init(&s, 10);
  for (int32_t v = 2; v <= 10; v++) {
    int32_t lit[2] = {-1, v};
    CHECK_EQ_I64(v - 2, cp_attach_clause(&s, lit, 2));
  }
  CfWatchSegment* seg = binary_seg(&s, 1);
  CHECK_EQ_I64(9, seg->size);
  CHECK_EQ_I64(16, seg->capacity);
  if (seg->size == 9) {
    for (int32_t v = 2; v <= 10; v++) {
      CHECK_EQ_I64(v, s.binary_pool[seg->begin + (uint32_t)(v - 2)].implied);
      CHECK_EQ_I64(v - 2, s.binary_pool[seg->begin + (uint32_t)(v - 2)].reason);
    }
  }
  CHECK(cf_enqueue_pub(&s, 1, -1));
  CHECK_EQ_I64(CF_NO_CONFLICT, cf_propagate(&s));
  ExpStats expected;
  memset(&expected, 0, sizeof(expected));
  expected.propagations = 9;
  expected.binary_visits = 9;
  expected.binary_propagations = 9;
  expected.reason_uses = 9;
  check_stats(&s, &expected, "e5");
  CHECK_EQ_I64(10, (int64_t)s.trail_len);
  for (int32_t v = 2; v <= 10; v++) CHECK_EQ_I64(1, cp_literal_value(&s, v));
  test_free(&s);
  scenario("e5_binary_segment_growth_order", before);
}

int extra_main(void) {
  CHECK_EQ_I64(32, (int64_t)sizeof(CfWatchLists));
  CHECK_EQ_I64(8, (int64_t)sizeof(CfWatcher));
  CHECK_EQ_I64(8, (int64_t)sizeof(CfBinaryImplication));
  e1_keep_satisfied();
  e2_stale_short();
  e3_stale_mismatch();
  e4_relocation_rebase();
  e5_binary_growth();
  printf("checks=%d failures=%d\n", g_checks, g_failures);
  if (g_failures == 0) printf("ALL EXTRA SCENARIOS PASS\n");
#if defined(__clang__)
  /* pop is emitted after main via the matching push at file top */
#endif
  return g_failures == 0 ? 0 : 1;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
