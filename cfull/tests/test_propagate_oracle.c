/* Adapted from ../cport/test_propagate.c for the cfull owned API (plan 3.6.1);
 * scenario expectations unchanged. See test_cf_unit.c. */
/* C17 scenario tests for the C port of Solver::propagate.
 *
 * Expectations: solver-audit-out/cport-oracle-expectations.md (derived from
 * HEAD cdcl/synsat.cpp:1874-2112 and the prototype at :1927-2217).
 * Oracle sec.0 conventions: fresh solver per scenario, blocking literals on,
 * keep_satisfied_watch off, ignored_ref = none, decision level 1, counters
 * start at 0, trail prefix literals are already-assigned/processed, and
 * queue_head points at the trigger literal. Every scenario asserts the
 * full counter row (sec.8 checklist): return value, queue_head, trail
 * order, values, info{level,reason} for literals assigned during the call,
 * clause literals + full header, watch-list contents and order.
 *
 * Adaptation notes (spec draft -> real cport/propagate.h):
 * - Types are CfWatcher / CfBinaryImplication / CfWatchSegment /
 *   CfWatchLists / CfSolver / ExpStats; entry points cp_init, cp_free,
 *   cp_enqueue, cp_new_decision_level, cp_attach_clause,
 *   cf_append_binary_implication, cf_append_watcher, cp_propagate.
 * - No-conflict return is the named constant CF_NO_CONFLICT (-1).
 * - Oracle clause ids (40..99) are not attach-order ids (cp_attach_clause
 *   numbers 0,1,2,...): ids are rewritten into the arena header after
 *   attach (header[0] is the conflict/unit reason the oracle asserts),
 *   and binary implications are appended directly so their reason fields
 *   carry the oracle numbers 40..45 exactly.
 * - Level 1 is produced by one cf_new_decision_level_pub() call before any
 *   enqueue (cp_propagate captures trail_limits_len).
 *
 * Exit status: 0 iff every scenario passes.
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


#include <stdio.h>
#include <string.h>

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

static int checks;
static int fails;

/* ---------- setup helpers ---------- */

static void setup_solver(CfSolver* s) {
  test_init(s, 32);
  cf_new_decision_level_pub(s); /* level 1, as in oracle sec.0.1 */
}

static size_t enqueue_lit(CfSolver* s, int32_t lit) {
  bool ok = cf_enqueue_pub(s, lit, -1); /* reason < 0: no propagations count */
  CHECK(ok, "cf_enqueue_pub(%d) returned false", (int)lit);
  return s->trail_len - 1;
}

static const CfClauseList* clauses_for(const CfSolver* s,
                                         int32_t assigned_true_lit) {
  return &s->watch_lists[(size_t)cf_literal_index_of(assigned_true_lit)].clauses;
}

static const CfWatcher* watcher_at(const CfSolver* s,
                                   const CfClauseList* seg, uint32_t i) {
  if (i >= seg->size) return NULL;
  if ((seg->capacity & CF_CLAUSE_DIRECT) != 0) return &seg->u.data[i];
  return &s->watcher_pool[seg->u.begin + i];
}

static CfWatcher* watcher_mut(CfSolver* s, int32_t assigned_true_lit,
                              uint32_t i) {
  CfClauseList* seg = &s->watch_lists[(size_t)cf_literal_index_of(assigned_true_lit)].clauses;
  if (i >= seg->size) return NULL;
  if ((seg->capacity & CF_CLAUSE_DIRECT) != 0) return &seg->u.data[i];
  return &s->watcher_pool[seg->u.begin + i];
}

/* Ref of the clause just attached: attach_clause appends its first watch
 * to list[-first] last among that segment's entries. */
static uint32_t attach_ref(const CfSolver* s, int32_t first_lit) {
  const CfClauseList* seg = clauses_for(s, -first_lit);
  const CfWatcher* w = seg->size != 0 ? watcher_at(s, seg, seg->size - 1) : NULL;
  CHECK(w != NULL, "no watcher for clause starting %d", (int)first_lit);
  return w != NULL ? w->ref : 0;
}

static int32_t* header_of(CfSolver* s, uint32_t ref) {
  return s->arena + ref - 4; /* [id, size, scan_pos, uses] */
}

static void set_header(CfSolver* s, uint32_t ref, int32_t oracle_id,
                       int32_t scan_pos) {
  int32_t* h = header_of(s, ref);
  h[0] = oracle_id;
  h[2] = scan_pos;
}

/* ---------- assertion helpers ---------- */

static void check_stats(const CfSolver* s, const ExpStats* want) {
#define FIELD(name)                                                          \
  CHECK(s->stats.name == want->name, "stats.%s = %llu, want %llu", #name,    \
        (unsigned long long)s->stats.name, (unsigned long long)want->name)
  FIELD(propagations);
  FIELD(binary_visits);
  FIELD(binary_propagations);
  FIELD(binary_conflicts);
  FIELD(watcher_visits);
  CHECK(s->stats.watcher_blocker_hits == want->blocker_hits, "stats.blocker_hits = %llu, want %llu",
        (unsigned long long)s->stats.watcher_blocker_hits, (unsigned long long)want->blocker_hits);
  FIELD(watcher_clause_fetches);
  FIELD(watcher_stale_entries);
  FIELD(watcher_relocations);
  FIELD(long_clause_literal_scans);
  FIELD(reason_uses);
#undef FIELD
  CHECK(s->stats.watcher_clause_fetches ==
            s->stats.watcher_visits - s->stats.watcher_blocker_hits,
        "fetches != visits - blocker_hits");
  CHECK(s->stats.reason_uses == s->stats.propagations,
        "reason_uses != propagations");
}

static void check_trail(const CfSolver* s, const int32_t* want, size_t n) {
  CHECK(s->trail_len == n, "trail_len = %zu, want %zu", s->trail_len, n);
  size_t m = s->trail_len < n ? s->trail_len : n;
  for (size_t i = 0; i < m; i++)
    CHECK(s->trail[i] == want[i], "trail[%zu] = %d, want %d", i,
          (int)s->trail[i], (int)want[i]);
}

static void check_value(const CfSolver* s, int32_t lit, int32_t want) {
  int32_t got = cp_literal_value(s, lit);
  CHECK(got == want, "value(%d) = %d, want %d", (int)lit, (int)got,
        (int)want);
}

static void check_info(const CfSolver* s, int32_t var, int32_t level,
                       int32_t reason) {
  const CfVarInfo* info = &s->info[var - 1];
  CHECK(info->level == level && info->reason == reason,
        "info[var %d] = {%d,%d}, want {%d,%d}", (int)var, (int)info->level,
        (int)info->reason, (int)level, (int)reason);
}

static void check_clause(const CfSolver* s, uint32_t ref, int32_t oracle_id,
                         const int32_t* lits, size_t n, int32_t scan_pos,
                         int32_t uses) {
  const int32_t* h = s->arena + ref - 4;
  CHECK(h[0] == oracle_id, "clause@%u header[0] = %d, want %d",
        (unsigned)ref, (int)h[0], (int)oracle_id);
  CHECK(h[1] == (int32_t)n, "clause@%u header[1] = %d, want %zu",
        (unsigned)ref, (int)h[1], n);
  CHECK(h[2] == scan_pos, "clause@%u header[2] = %d, want %d", (unsigned)ref,
        (int)h[2], (int)scan_pos);
  CHECK(h[3] == uses, "clause@%u header[3] = %d, want %d", (unsigned)ref,
        (int)h[3], (int)uses);
  for (size_t i = 0; i < n; i++)
    CHECK(s->arena[ref + i] == lits[i],
          "clause@%u literals[%zu] = %d, want %d", (unsigned)ref, i,
          (int)s->arena[ref + i], (int)lits[i]);
}

typedef struct {
  uint32_t ref;
  int32_t blocker;
} ExpWatcher;

static void check_clause_seg(const CfSolver* s, int32_t assigned_true_lit,
                             const ExpWatcher* want, uint32_t n) {
  const CfClauseList* seg = clauses_for(s, assigned_true_lit);
  CHECK(seg->size == n, "clauses[assigned %d].size = %u, want %u",
        (int)assigned_true_lit, (unsigned)seg->size, (unsigned)n);
  uint32_t m = seg->size < n ? seg->size : n;
  for (uint32_t i = 0; i < m; i++) {
    const CfWatcher* w = watcher_at(s, seg, i);
    CHECK(w != NULL && w->ref == want[i].ref && w->blocker == want[i].blocker,
          "clauses[assigned %d][%u] = {ref %u, blocker %d}, want {%u, %d}",
          (int)assigned_true_lit, (unsigned)i,
          w != NULL ? (unsigned)w->ref : 0u,
          w != NULL ? (int)w->blocker : 0, (unsigned)want[i].ref,
          (int)want[i].blocker);
  }
}

typedef struct {
  int32_t implied;
  int32_t reason;
} ExpBinary;

static void check_binary_seg(const CfSolver* s, int32_t assigned_true_lit,
                             const ExpBinary* want, uint32_t n) {
  const CfWatchSegment* seg =
      &s->watch_lists[(size_t)cf_literal_index_of(assigned_true_lit)].binary;
  CHECK(seg->size == n, "binary[assigned %d].size = %u, want %u",
        (int)assigned_true_lit, (unsigned)seg->size, (unsigned)n);
  uint32_t m = seg->size < n ? seg->size : n;
  for (uint32_t i = 0; i < m; i++) {
    const CfBinaryImplication* b = &s->binary_pool[seg->begin + i];
    CHECK(b->implied == want[i].implied && b->reason == want[i].reason,
          "binary[assigned %d][%u] = {%d,%d}, want {%d,%d}",
          (int)assigned_true_lit, (unsigned)i, (int)b->implied,
          (int)b->reason, (int)want[i].implied, (int)want[i].reason);
  }
}

static void append_binary(CfSolver* s, int32_t assigned_true_lit,
                          int32_t implied, int32_t reason) {
  CfBinaryImplication imp;
  imp.implied = implied;
  imp.reason = reason;
  bool ok = cf_append_binary_implication(
      s, (size_t)cf_literal_index_of(assigned_true_lit), imp);
  CHECK(ok, "append_binary(%d -> %d) failed", (int)assigned_true_lit,
        (int)implied);
}

static int32_t attach(CfSolver* s, const int32_t* lits, size_t n,
                      int32_t first_lit, uint32_t* ref_out) {
  int32_t id = cp_attach_clause(s, lits, n);
  CHECK(id >= 0, "cp_attach_clause(first=%d) returned %d", (int)first_lit,
        (int)id);
  *ref_out = attach_ref(s, first_lit);
  return id;
}

/* ---------- scenarios (oracle sec.1-sec.7) ---------- */

static void scenario1_binary_unit(void) {
  CfSolver s;
  setup_solver(&s);
  append_binary(&s, 1, 4, 40);
  append_binary(&s, 1, 2, 42);
  append_binary(&s, 1, 3, 43);
  (void)enqueue_lit(&s, 4);            /* prefix, already processed */
  s.queue_head = enqueue_lit(&s, 1);   /* trigger */

  int32_t ret = cf_propagate(&s);

  CHECK(ret == CF_NO_CONFLICT, "return = %d, want %d", (int)ret,
        (int)CF_NO_CONFLICT);
  const int32_t want_trail[] = {4, 1, 2, 3};
  check_trail(&s, want_trail, 4);
  CHECK(s.queue_head == 4, "queue_head = %zu, want 4", s.queue_head);
  check_value(&s, 1, 1);
  check_value(&s, 2, 1);
  check_value(&s, 3, 1);
  check_value(&s, 4, 1);
  check_info(&s, 2, 1, 42);
  check_info(&s, 3, 1, 43);
  const ExpBinary want_bin[] = {{4, 40}, {2, 42}, {3, 43}};
  check_binary_seg(&s, 1, want_bin, 3);
  check_clause_seg(&s, 1, NULL, 0);
  check_binary_seg(&s, 2, NULL, 0);
  check_clause_seg(&s, 2, NULL, 0);
  check_binary_seg(&s, 3, NULL, 0);
  check_clause_seg(&s, 3, NULL, 0);
  ExpStats want;
  memset(&want, 0, sizeof(want));
  want.propagations = 2;
  want.reason_uses = 2;
  want.binary_visits = 3;
  want.binary_propagations = 2;
  check_stats(&s, &want);
  test_free(&s);
}

static void scenario2_binary_conflict(void) {
  CfSolver s;
  setup_solver(&s);
  append_binary(&s, 1, 2, 42);
  append_binary(&s, 1, 3, 43);
  append_binary(&s, 1, 4, 44);
  append_binary(&s, 1, 5, 45);
  const int32_t sentinel_lits[] = {-1, 9, 10};
  uint32_t ref99 = 0;
  (void)attach(&s, sentinel_lits, 3, -1, &ref99);
  set_header(&s, ref99, 99, 2);

  (void)enqueue_lit(&s, 3);            /* prefix */
  (void)enqueue_lit(&s, -4);           /* prefix: var4 false */
  s.queue_head = enqueue_lit(&s, 1);   /* trigger */

  int32_t ret = cf_propagate(&s);

  CHECK(ret == 44, "return = %d, want 44", (int)ret);
  const int32_t want_trail[] = {3, -4, 1, 2};
  check_trail(&s, want_trail, 4);
  CHECK(s.queue_head == 2, "queue_head = %zu, want 2", s.queue_head);
  check_value(&s, 1, 1);
  check_value(&s, 2, 1);
  check_value(&s, 3, 1);
  check_value(&s, 4, -1);
  check_value(&s, 5, 0);
  check_info(&s, 2, 1, 42);
  const ExpBinary want_bin[] = {{2, 42}, {3, 43}, {4, 44}, {5, 45}};
  check_binary_seg(&s, 1, want_bin, 4);
  const ExpWatcher want_clauses[] = {{ref99, 9}};
  check_clause_seg(&s, 1, want_clauses, 1);
  check_clause(&s, ref99, 99, sentinel_lits, 3, 2, 0);
  ExpStats want;
  memset(&want, 0, sizeof(want));
  want.propagations = 1;
  want.reason_uses = 1;
  want.binary_visits = 3;
  want.binary_propagations = 1;
  want.binary_conflicts = 1;
  check_stats(&s, &want);
  test_free(&s);
}

static void scenario3_blocker_hit(void) {
  CfSolver s;
  setup_solver(&s);
  const int32_t lits50[] = {-1, 6, 7, 8};
  const int32_t lits51[] = {-1, 9, 10, 14};
  uint32_t ref50 = 0, ref51 = 0;
  (void)attach(&s, lits50, 4, -1, &ref50);
  set_header(&s, ref50, 50, 3);
  (void)attach(&s, lits51, 4, -1, &ref51);
  set_header(&s, ref51, 51, 2);

  (void)enqueue_lit(&s, 6);            /* prefix */
  (void)enqueue_lit(&s, 9);            /* prefix */
  s.queue_head = enqueue_lit(&s, 1);   /* trigger */

  int32_t ret = cf_propagate(&s);

  CHECK(ret == CF_NO_CONFLICT, "return = %d, want %d", (int)ret,
        (int)CF_NO_CONFLICT);
  const int32_t want_trail[] = {6, 9, 1};
  check_trail(&s, want_trail, 3);
  CHECK(s.queue_head == 3, "queue_head = %zu, want 3", s.queue_head);
  check_value(&s, 1, 1);
  check_value(&s, 6, 1);
  check_value(&s, 9, 1);
  check_value(&s, 7, 0);
  check_value(&s, 8, 0);
  const ExpWatcher want_seg[] = {{ref50, 6}, {ref51, 9}};
  check_clause_seg(&s, 1, want_seg, 2);
  check_clause(&s, ref50, 50, lits50, 4, 3, 0);
  check_clause(&s, ref51, 51, lits51, 4, 2, 0);
  ExpStats want;
  memset(&want, 0, sizeof(want));
  want.watcher_visits = 2;
  want.blocker_hits = 2;
  want.watcher_clause_fetches = 0;
  check_stats(&s, &want);
  test_free(&s);
}

static void scenario4_relocation(void) {
  CfSolver s;
  setup_solver(&s);
  const int32_t lits61[] = {-1, 11, 12};
  const int32_t lits60[] = {-1, 6, 7, 8, 9, 10};
  const int32_t lits62[] = {-1, 13, 14};
  const int32_t lits63[] = {9, 15, 16};
  uint32_t ref60 = 0, ref61 = 0, ref62 = 0, ref63 = 0;
  (void)attach(&s, lits61, 3, -1, &ref61); /* oracle source order: 61,60,62 */
  set_header(&s, ref61, 61, 2);
  (void)attach(&s, lits60, 6, -1, &ref60);
  set_header(&s, ref60, 60, 2);
  (void)attach(&s, lits62, 3, -1, &ref62);
  set_header(&s, ref62, 62, 2);
  (void)attach(&s, lits63, 3, 9, &ref63);
  set_header(&s, ref63, 63, 2);

  (void)enqueue_lit(&s, 11);           /* prefix */
  (void)enqueue_lit(&s, 13);           /* prefix */
  (void)enqueue_lit(&s, 10);           /* prefix */
  (void)enqueue_lit(&s, -7);           /* prefix: var7 false */
  (void)enqueue_lit(&s, -8);           /* prefix: var8 false */
  s.queue_head = enqueue_lit(&s, 1);   /* trigger */

  int32_t ret = cf_propagate(&s);

  CHECK(ret == CF_NO_CONFLICT, "return = %d, want %d", (int)ret,
        (int)CF_NO_CONFLICT);
  const int32_t want_trail[] = {11, 13, 10, -7, -8, 1};
  check_trail(&s, want_trail, 6);
  CHECK(s.queue_head == 6, "queue_head = %zu, want 6", s.queue_head);
  check_value(&s, 1, 1);
  check_value(&s, 6, 0);
  check_value(&s, 7, -1);
  check_value(&s, 8, -1);
  check_value(&s, 9, 0);
  check_value(&s, 10, 1);
  check_value(&s, 11, 1);
  check_value(&s, 13, 1);
  const int32_t want60[] = {9, 6, 7, 8, -1, 10};
  check_clause(&s, ref60, 60, want60, 6, 4, 0);
  check_clause(&s, ref61, 61, lits61, 3, 2, 0);
  check_clause(&s, ref62, 62, lits62, 3, 2, 0);
  check_clause(&s, ref63, 63, lits63, 3, 2, 0);
  const ExpWatcher want_src[] = {{ref61, 11}, {ref62, 13}};
  check_clause_seg(&s, 1, want_src, 2);
  const ExpWatcher want_dest[] = {{ref63, 15}, {ref60, 6}};
  check_clause_seg(&s, -9, want_dest, 2);
  ExpStats want;
  memset(&want, 0, sizeof(want));
  want.watcher_visits = 3;
  want.blocker_hits = 2;
  want.watcher_clause_fetches = 1;
  want.watcher_relocations = 1;
  want.long_clause_literal_scans = 3;
  check_stats(&s, &want);
  test_free(&s);
}

static void scenario5_satisfied_other(void) {
  CfSolver s;
  setup_solver(&s);
  const int32_t lits70[] = {-1, 6, 7, 8};
  const int32_t lits71[] = {-1, 9, 10};
  uint32_t ref70 = 0, ref71 = 0;
  (void)attach(&s, lits70, 4, -1, &ref70);
  set_header(&s, ref70, 70, 3);
  (void)attach(&s, lits71, 3, -1, &ref71);
  set_header(&s, ref71, 71, 2);
  CfWatcher* w0 = watcher_mut(&s, 1, 0);
  CHECK(w0 != NULL && w0->ref == ref70, "source[0] is not clause 70");
  if (w0 != NULL) w0->blocker = 7; /* oracle precondition: blocker != other */

  (void)enqueue_lit(&s, 6);            /* prefix */
  (void)enqueue_lit(&s, 9);            /* prefix */
  (void)enqueue_lit(&s, -7);           /* prefix: var7 false */
  s.queue_head = enqueue_lit(&s, 1);   /* trigger */

  int32_t ret = cf_propagate(&s);

  CHECK(ret == CF_NO_CONFLICT, "return = %d, want %d", (int)ret,
        (int)CF_NO_CONFLICT);
  const int32_t want_trail[] = {6, 9, -7, 1};
  check_trail(&s, want_trail, 4);
  CHECK(s.queue_head == 4, "queue_head = %zu, want 4", s.queue_head);
  check_value(&s, 1, 1);
  check_value(&s, 6, 1);
  check_value(&s, 7, -1);
  check_value(&s, 9, 1);
  const ExpWatcher want_seg[] = {{ref70, 6}, {ref71, 9}};
  check_clause_seg(&s, 1, want_seg, 2);
  check_clause(&s, ref70, 70, lits70, 4, 3, 0);
  check_clause(&s, ref71, 71, lits71, 3, 2, 0);
  ExpStats want;
  memset(&want, 0, sizeof(want));
  want.watcher_visits = 2;
  want.blocker_hits = 1;
  want.watcher_clause_fetches = 1;
  check_stats(&s, &want);
  test_free(&s);
}

static void scenario6a_exhaustion_unit(void) {
  CfSolver s;
  setup_solver(&s);
  const int32_t lits80[] = {-1, 6, 7, 8, 9};
  uint32_t ref80 = 0;
  (void)attach(&s, lits80, 5, -1, &ref80);
  set_header(&s, ref80, 80, 4);

  (void)enqueue_lit(&s, -7);           /* prefix */
  (void)enqueue_lit(&s, -8);           /* prefix */
  (void)enqueue_lit(&s, -9);           /* prefix */
  s.queue_head = enqueue_lit(&s, 1);   /* trigger */

  int32_t ret = cf_propagate(&s);

  CHECK(ret == CF_NO_CONFLICT, "return = %d, want %d", (int)ret,
        (int)CF_NO_CONFLICT);
  const int32_t want_trail[] = {-7, -8, -9, 1, 6};
  check_trail(&s, want_trail, 5);
  CHECK(s.queue_head == 5, "queue_head = %zu, want 5", s.queue_head);
  check_value(&s, 1, 1);
  check_value(&s, 6, 1);
  check_value(&s, 7, -1);
  check_value(&s, 8, -1);
  check_value(&s, 9, -1);
  check_info(&s, 6, 1, 80);
  const ExpWatcher want_seg[] = {{ref80, 6}};
  check_clause_seg(&s, 1, want_seg, 1);
  check_clause(&s, ref80, 80, lits80, 5, 2, 1);
  ExpStats want;
  memset(&want, 0, sizeof(want));
  want.propagations = 1;
  want.reason_uses = 1;
  want.watcher_visits = 1;
  want.watcher_clause_fetches = 1;
  want.long_clause_literal_scans = 3;
  check_stats(&s, &want);
  test_free(&s);
}

static void scenario6b_exhaustion_conflict(void) {
  CfSolver s;
  setup_solver(&s);
  const int32_t lits83[] = {-1, 20, 21, 22};
  const int32_t lits80[] = {-1, 6, 7, 8, 9};
  const int32_t lits84[] = {-1, 23, 24};
  uint32_t ref83 = 0, ref80 = 0, ref84 = 0;
  (void)attach(&s, lits83, 4, -1, &ref83); /* source order: 83,80,84 */
  set_header(&s, ref83, 83, 2);
  (void)attach(&s, lits80, 5, -1, &ref80);
  set_header(&s, ref80, 80, 4);
  (void)attach(&s, lits84, 3, -1, &ref84);
  set_header(&s, ref84, 84, 2);
  check_clause_seg(&s, -22, NULL, 0); /* dest must start empty */

  (void)enqueue_lit(&s, -7);           /* prefix */
  (void)enqueue_lit(&s, -8);           /* prefix */
  (void)enqueue_lit(&s, -9);           /* prefix */
  (void)enqueue_lit(&s, -21);          /* prefix */
  (void)enqueue_lit(&s, -6);           /* prefix: var6 false (other) */
  (void)enqueue_lit(&s, 23);           /* prefix */
  s.queue_head = enqueue_lit(&s, 1);   /* trigger */

  int32_t ret = cf_propagate(&s);

  CHECK(ret == 80, "return = %d, want 80", (int)ret);
  const int32_t want_trail[] = {-7, -8, -9, -21, -6, 23, 1};
  check_trail(&s, want_trail, 7);
  CHECK(s.queue_head == 6, "queue_head = %zu, want 6", s.queue_head);
  check_value(&s, 1, 1);
  check_value(&s, 6, -1);
  check_value(&s, 20, 0);
  check_value(&s, 21, -1);
  check_value(&s, 22, 0);
  check_value(&s, 23, 1);
  const int32_t want83[] = {22, 20, 21, -1};
  check_clause(&s, ref83, 83, want83, 4, 3, 0);
  check_clause(&s, ref80, 80, lits80, 5, 2, 0);
  check_clause(&s, ref84, 84, lits84, 3, 2, 0);
  const ExpWatcher want_src[] = {{ref80, 6}, {ref84, 23}};
  check_clause_seg(&s, 1, want_src, 2);
  const ExpWatcher want_dest[] = {{ref83, 20}};
  check_clause_seg(&s, -22, want_dest, 1);
  ExpStats want;
  memset(&want, 0, sizeof(want));
  want.watcher_visits = 2;
  want.watcher_clause_fetches = 2;
  want.watcher_relocations = 1;
  want.long_clause_literal_scans = 5;
  check_stats(&s, &want);
  test_free(&s);
}

static void scenario7_wrapped_scan(void) {
  CfSolver s;
  setup_solver(&s);
  const int32_t lits90[] = {-1, 6, 11, 12, 13, 14, 15};
  uint32_t ref90 = 0;
  (void)attach(&s, lits90, 7, -1, &ref90);
  set_header(&s, ref90, 90, 4);
  check_clause_seg(&s, -12, NULL, 0); /* dest must start empty */

  (void)enqueue_lit(&s, -11);          /* prefix */
  (void)enqueue_lit(&s, -13);          /* prefix */
  (void)enqueue_lit(&s, -14);          /* prefix */
  (void)enqueue_lit(&s, -15);          /* prefix */
  s.queue_head = enqueue_lit(&s, 1);   /* trigger */

  int32_t ret = cf_propagate(&s);

  CHECK(ret == CF_NO_CONFLICT, "return = %d, want %d", (int)ret,
        (int)CF_NO_CONFLICT);
  const int32_t want_trail[] = {-11, -13, -14, -15, 1};
  check_trail(&s, want_trail, 5);
  CHECK(s.queue_head == 5, "queue_head = %zu, want 5", s.queue_head);
  check_value(&s, 1, 1);
  check_value(&s, 6, 0);
  check_value(&s, 11, -1);
  check_value(&s, 12, 0);
  check_value(&s, 13, -1);
  check_value(&s, 14, -1);
  check_value(&s, 15, -1);
  const int32_t want90[] = {12, 6, 11, -1, 13, 14, 15};
  check_clause(&s, ref90, 90, want90, 7, 3, 0);
  check_clause_seg(&s, 1, NULL, 0);
  const ExpWatcher want_dest[] = {{ref90, 6}};
  check_clause_seg(&s, -12, want_dest, 1);
  ExpStats want;
  memset(&want, 0, sizeof(want));
  want.watcher_visits = 1;
  want.watcher_clause_fetches = 1;
  want.watcher_relocations = 1;
  want.long_clause_literal_scans = 5;
  check_stats(&s, &want);
  test_free(&s);
}

typedef void (*ScenarioFn)(void);

typedef struct {
  const char* name;
  ScenarioFn fn;
} Scenario;

int oracle_main(void) {
  static const Scenario scenarios[] = {
      {"1 binary_unit_implication", scenario1_binary_unit},
      {"2 binary_conflict", scenario2_binary_conflict},
      {"3 blocker_hit_skip", scenario3_blocker_hit},
      {"4 watcher_relocation", scenario4_relocation},
      {"5 satisfied_other_retention", scenario5_satisfied_other},
      {"6a long_exhaustion_unit", scenario6a_exhaustion_unit},
      {"6b long_exhaustion_conflict_preserve_tail",
       scenario6b_exhaustion_conflict},
      {"7 wrapped_circular_scan", scenario7_wrapped_scan},
  };
  int failed_scenarios = 0;
  for (size_t i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
    checks = 0;
    fails = 0;
    scenarios[i].fn();
    if (fails == 0) {
      printf("PASS %s (%d checks)\n", scenarios[i].name, checks);
    } else {
      printf("FAIL %s (%d of %d checks failed)\n", scenarios[i].name, fails,
             checks);
      failed_scenarios++;
    }
  }
  printf("%zu scenarios, %d failed\n",
         sizeof(scenarios) / sizeof(scenarios[0]), failed_scenarios);
  return failed_scenarios == 0 ? 0 : 1;
}
