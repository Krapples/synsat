/* Integration scenarios for the integrated C17 propagate core
 * (cport/propagate.c with callbacks): interrupt poll replay at the
 * 1024-assignment countdown and at 4096-entry poll_at cursors, blocker-x4
 * lanes, native-AMO arena-moving reason creation and conflict reuse,
 * tiered-LBD refresh vs header-use wrap, vivify ignore, forced-moving
 * reserve growth, injected trail allocation failure (CP_OOM with no
 * partial assignment), loud CP_CONFIG validation, and exactly-once
 * counter flushing across repeated calls. Complements the 437 oracle
 * checks (test_propagate.c) and 160 extra checks (test_extra.c). */
#include "propagate.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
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

static int32_t* find_header(CpSolver* s, int32_t clause_id) {
  size_t pos = 0;
  while (pos + 4 <= s->arena_len) {
    int32_t id = s->arena[pos];
    int32_t n = s->arena[pos + 1];
    if (id == clause_id) return &s->arena[pos];
    pos += 4 + (size_t)n;
  }
  return NULL;
}

static CpClauseList* clause_seg(CpSolver* s, int32_t literal) {
  return &s->watch_lists[cp_literal_index(literal)].clauses;
}

static void scenario(const char* name, int failures_before) {
  if (g_failures == failures_before)
    printf("PASS %s\n", name);
  else
    printf("FAIL %s (%d new failures)\n", name, g_failures - failures_before);
}

/* ---- poll callback ---- */
typedef struct {
  int calls;
  int fire_at; /* call index (0-based) that reports interrupted; -1 = never */
} PollCtx;

static bool poll_cb(void* ctx) {
  PollCtx* poll = (PollCtx*)ctx;
  return poll->calls++ == poll->fire_at;
}

/* S1: loop-top interrupt after 1024 assignments, then replay. */
static void s1_interrupt_countdown(void) {
  int before = g_failures;
  CpSolver s;
  PollCtx poll = {0, 0};
  CHECK(cp_init(&s, 3000));
  for (int32_t v = 1; v <= 2000; v++) CHECK(cp_enqueue(&s, v, -1));
  s.is_interrupted = poll_cb;
  s.cb_ctx = &poll;
  CHECK_EQ_I64(CP_ABORTED, cp_propagate(&s));
  CHECK_EQ_I64(1023, (int64_t)s.queue_head); /* current assignment stays queued */
  CHECK_EQ_I64(0, (int64_t)s.stats.propagations);
  poll.fire_at = -1;
  CHECK_EQ_I64(CP_NO_CONFLICT, cp_propagate(&s));
  CHECK_EQ_I64(2000, (int64_t)s.queue_head);
  cp_free(&s);
  scenario("s1_interrupt_countdown_replay", before);
}

/* S2: blocker-x4 up to the 4096 poll_at boundary, interrupt + replay.
 * 4100 clauses {1,2,c_i} watch -1 with blocker 2 (true). Processing -1
 * hits blockers (scalar first, then x4 groups) until read==poll_at==4096,
 * where the first poll fires. preserve_tail must keep the segment
 * intact (read==write there), and the replay re-scans the same list. */
static void s2_blocker_x4_poll_boundary(void) {
  int before = g_failures;
  CpSolver s;
  PollCtx poll = {0, 0};
  CHECK(cp_init(&s, 4200));
  for (int i = 0; i < 4100; i++) {
    int32_t lit[3] = {1, 2, 3 + i};
    CHECK_EQ_I64(i, cp_attach_clause(&s, lit, 3));
  }
  CHECK(cp_enqueue(&s, 2, -1));
  CHECK(cp_enqueue(&s, -1, -1));
  s.is_interrupted = poll_cb;
  s.cb_ctx = &poll;
  CHECK_EQ_I64(CP_ABORTED, cp_propagate(&s));
  CHECK_EQ_I64(1, (int64_t)s.queue_head); /* -1 assignment still queued */
  CHECK_EQ_I64(4096, (int64_t)s.stats.blocker_hits);
  CHECK_EQ_I64(4096, (int64_t)s.stats.watcher_visits);
  CHECK_EQ_I64(4100, (int64_t)clause_seg(&s, -1)->size); /* tail preserved */
  poll.fire_at = -1;
  CHECK_EQ_I64(CP_NO_CONFLICT, cp_propagate(&s));
  CHECK_EQ_I64(8196, (int64_t)s.stats.blocker_hits);
  CHECK_EQ_I64(8196, (int64_t)s.stats.watcher_visits);
  CHECK_EQ_I64(4100, (int64_t)clause_seg(&s, -1)->size);
  CHECK_EQ_I64(2, (int64_t)s.queue_head);
  cp_free(&s);
  scenario("s2_blocker_x4_poll_boundary_replay", before);
}

/* S3: blocker-x4 lanes. Watchers w0..w5 on the -1 list with blockers
 * 2,4,5,6,7,9; values true for 2,4,5,6,9 (7 unassigned). Scalar hit w0
 * arms x4; the (4,5,6,7) probe misses but lane a=4 is true, so exactly
 * the known prefix is consumed three times; w4 (blocker 7) then falls
 * to scalar logic and relocates; w5 is a scalar hit. */
static void s3_blocker_x4_lanes(void) {
  int before = g_failures;
  CpSolver s;
  CHECK(cp_init(&s, 20));
  const int32_t blockers[6] = {2, 4, 5, 6, 7, 9};
  for (int i = 0; i < 6; i++) {
    int32_t lit[3] = {1, blockers[i], 12 + i};
    CHECK_EQ_I64(i, cp_attach_clause(&s, lit, 3));
  }
  const int32_t true_blockers[5] = {2, 4, 5, 6, 9};
  for (int i = 0; i < 5; i++) CHECK(cp_enqueue(&s, true_blockers[i], -1));
  CHECK(cp_enqueue(&s, -1, -1));
  CHECK_EQ_I64(CP_NO_CONFLICT, cp_propagate(&s));
  CHECK_EQ_I64(5, (int64_t)s.stats.blocker_hits); /* w0 + 3 prefix + w5 */
  CHECK_EQ_I64(6, (int64_t)s.stats.watcher_visits); /* only the -1 list scans */
  CHECK_EQ_I64(0, (int64_t)s.stats.watcher_stale_entries);
  CHECK_EQ_I64(1, (int64_t)s.stats.watcher_relocations); /* w4 */
  CHECK_EQ_I64(1, (int64_t)s.stats.long_clause_literal_scans); /* w4 qualifier +1 */
  CpClauseList* seg = clause_seg(&s, -1);
  CHECK_EQ_I64(5, (int64_t)seg->size);
  if (seg->size == 5) CHECK_EQ_I64(9, s.watcher_pool[seg->u.begin + 4].blocker);
  cp_free(&s);
  scenario("s3_blocker_x4_lanes", before);
}

/* ---- native AMO callbacks ---- */
typedef struct {
  int calls;
  int creations;
  int moved; /* arena pointer changed during the callback */
  int32_t last_reason;
  int32_t seen_a;
  int32_t seen_b;
} AmoCtx;

/* Reason creation that deliberately MOVES the arena (malloc new before
 * free old), then appends a synthetic binary reason clause directly. */
static int32_t amo_reason_move(void* ctx, CpSolver* s, int32_t a, int32_t b) {
  AmoCtx* amo = (AmoCtx*)ctx;
  amo->calls++;
  amo->seen_a = a;
  amo->seen_b = b;
  size_t new_cap = s->arena_cap * 2 + 64;
  int32_t* fresh = (int32_t*)malloc(new_cap * sizeof(int32_t));
  if (fresh == NULL) return -1;
  memcpy(fresh, s->arena, s->arena_len * sizeof(int32_t));
  amo->moved = fresh != s->arena;
  free(s->arena);
  s->arena = fresh;
  s->arena_cap = new_cap;
  int32_t id = 500 + amo->creations++;
  s->arena[s->arena_len++] = id;
  s->arena[s->arena_len++] = 2;
  s->arena[s->arena_len++] = 2;
  s->arena[s->arena_len++] = 0;
  s->arena[s->arena_len++] = -a;
  s->arena[s->arena_len++] = -b;
  amo->last_reason = id;
  return id;
}

/* Cached reason creation (pair seen -> same id, no new clause). */
static int32_t amo_reason_cached(void* ctx, CpSolver* s, int32_t a, int32_t b) {
  AmoCtx* amo = (AmoCtx*)ctx;
  amo->calls++;
  if (amo->creations > 0) return amo->last_reason;
  if (s->arena_len + 6 > s->arena_cap) {
    size_t new_cap = (s->arena_len + 6) * 2 + 16;
    int32_t* fresh = (int32_t*)realloc(s->arena, new_cap * sizeof(int32_t));
    if (fresh == NULL) return -1;
    s->arena = fresh;
    s->arena_cap = new_cap;
  }
  int32_t id = 500;
  amo->creations++;
  amo->last_reason = id;
  s->arena[s->arena_len++] = id;
  s->arena[s->arena_len++] = 2;
  s->arena[s->arena_len++] = 2;
  s->arena[s->arena_len++] = 0;
  s->arena[s->arena_len++] = -a;
  s->arena[s->arena_len++] = -b;
  return id;
}

/* S4: AMO reason creation moves the arena; a long watcher for the same
 * assignment must then read/write the clause in the NEW arena. */
static void s4_amo_arena_move(void) {
  int before = g_failures;
  CpSolver s;
  AmoCtx amo;
  memset(&amo, 0, sizeof(amo));
  CHECK(cp_init(&s, 4));
  int32_t clause0[3] = {-1, 3, 4};
  CHECK_EQ_I64(0, cp_attach_clause(&s, clause0, 3));
  static const uint32_t occ_offsets[5] = {0, 1, 2, 2, 2};
  static const int32_t occ_entries[2] = {0, 0};
  static const uint32_t con_offsets[2] = {0, 2};
  static const int32_t con_vars[2] = {1, 2};
  s.amo_var_count = 4;
  s.amo_occ_offsets = occ_offsets;
  s.amo_occ_entries = occ_entries;
  s.amo_con_offsets = con_offsets;
  s.amo_con_vars = con_vars;
  s.native_reason = amo_reason_move;
  s.cb_ctx = &amo;
  CHECK(cp_enqueue(&s, 1, -1));
  CHECK_EQ_I64(CP_NO_CONFLICT, cp_propagate(&s));
  CHECK(amo.moved);
  CHECK_EQ_I64(1, amo.calls);
  CHECK_EQ_I64(-1, cp_literal_value(&s, 2)); /* -2 assigned by AMO */
  CHECK_EQ_I64(500, s.info[1].reason);
  CHECK_EQ_I64(1, (int64_t)s.stats.native_cardinality_propagations);
  int32_t* header = find_header(&s, 0);
  CHECK(header != NULL);
  if (header != NULL) {
    /* Clause0 {-1,3,4} relocated: literals swapped to {4,3,-1} in the
     * moved arena, scan_pos=2 (qualifier index). */
    CHECK_EQ_I64(4, header[4]);
    CHECK_EQ_I64(3, header[5]);
    CHECK_EQ_I64(-1, header[6]);
    CHECK_EQ_I64(2, header[2]);
  }
  CHECK_EQ_I64(1, (int64_t)clause_seg(&s, -4)->size);
  CHECK_EQ_I64(0, (int64_t)clause_seg(&s, 1)->size);
  cp_free(&s);
  scenario("s4_amo_arena_move_long_watcher", before);
}

/* S5: AMO conflict returns the created reason; after a manual backtrack
 * the cached reason is reused without a second creation. */
static void s5_amo_conflict_reuse(void) {
  int before = g_failures;
  CpSolver s;
  AmoCtx amo;
  memset(&amo, 0, sizeof(amo));
  CHECK(cp_init(&s, 2));
  static const uint32_t occ_offsets[3] = {0, 1, 2};
  static const int32_t occ_entries[2] = {0, 0};
  static const uint32_t con_offsets[2] = {0, 2};
  static const int32_t con_vars[2] = {1, 2};
  s.amo_var_count = 2;
  s.amo_occ_offsets = occ_offsets;
  s.amo_occ_entries = occ_entries;
  s.amo_con_offsets = con_offsets;
  s.amo_con_vars = con_vars;
  s.native_reason = amo_reason_cached;
  s.cb_ctx = &amo;
  CHECK(cp_enqueue(&s, 1, -1));
  CHECK(cp_enqueue(&s, 2, -1));
  CHECK_EQ_I64(500, cp_propagate(&s)); /* conflict reason, exact id */
  CHECK_EQ_I64(1, (int64_t)s.stats.native_cardinality_conflicts);
  CHECK_EQ_I64(0, (int64_t)s.queue_head);
  CHECK_EQ_I64(1, amo.creations);
  /* Manual backtrack of variable 2 (standalone solver has no cancel). */
  s.values[2] = 0;
  s.values[-2] = 0;
  s.info[1].reason = -1;
  s.info[1].level = 0;
  s.trail_len = 1;
  CHECK_EQ_I64(CP_NO_CONFLICT, cp_propagate(&s));
  CHECK_EQ_I64(2, amo.calls);
  CHECK_EQ_I64(1, amo.creations); /* cached: no second creation */
  CHECK_EQ_I64(-1, cp_literal_value(&s, 2));
  CHECK_EQ_I64(500, s.info[1].reason);
  CHECK_EQ_I64(1, (int64_t)s.stats.native_cardinality_propagations);
  cp_free(&s);
  scenario("s5_amo_conflict_reason_reuse", before);
}

/* ---- tiered refresh callback ---- */
typedef struct {
  int calls;
  int32_t seen_clause;
  int32_t seen_var1_reason; /* s->info[0].reason observed live */
} RefreshCtx;

static void refresh_cb(void* ctx, CpSolver* s, int32_t clause_id) {
  RefreshCtx* refresh = (RefreshCtx*)ctx;
  refresh->calls++;
  refresh->seen_clause = clause_id;
  refresh->seen_var1_reason = s->info[0].reason;
}

/* S6: tiered refresh (header[3] untouched, live VarInfo visible),
 * header-use uint32 wrap, and loud CP_CONFIG without the callback. */
static void s6_tiered_and_header(void) {
  int before = g_failures;
  /* 6a tiered */
  {
    CpSolver s;
    RefreshCtx refresh = {0, -1, 0};
    CHECK(cp_init(&s, 3));
    int32_t lit[3] = {1, 2, 3};
    CHECK_EQ_I64(0, cp_attach_clause(&s, lit, 3));
    int32_t* header = find_header(&s, 0);
    CHECK(header != NULL);
    if (header != NULL) header[3] = 7;
    CHECK(cp_enqueue(&s, -1, -1));
    CHECK(cp_enqueue(&s, -3, -1));
    s.refresh_used = true;
    s.refresh_used_clause = refresh_cb;
    s.cb_ctx = &refresh;
    CHECK_EQ_I64(CP_NO_CONFLICT, cp_propagate(&s));
    CHECK_EQ_I64(1, refresh.calls);
    CHECK_EQ_I64(0, refresh.seen_clause);
    CHECK_EQ_I64(-1, refresh.seen_var1_reason); /* live info from enqueue */
    header = find_header(&s, 0);
    CHECK(header != NULL);
    if (header != NULL) CHECK_EQ_I64(7, header[3]); /* not incremented */
    CHECK_EQ_I64(1, cp_literal_value(&s, 2));
    CHECK_EQ_I64(0, s.info[1].reason);
    cp_free(&s);
  }
  /* 6b header wrap INT32_MAX -> INT32_MIN (uint32 cast, no UB) */
  {
    CpSolver s;
    CHECK(cp_init(&s, 3));
    int32_t lit[3] = {1, 2, 3};
    CHECK_EQ_I64(0, cp_attach_clause(&s, lit, 3));
    int32_t* header = find_header(&s, 0);
    CHECK(header != NULL);
    if (header != NULL) header[3] = INT32_MAX;
    CHECK(cp_enqueue(&s, -1, -1));
    CHECK(cp_enqueue(&s, -3, -1));
    CHECK_EQ_I64(CP_NO_CONFLICT, cp_propagate(&s));
    header = find_header(&s, 0);
    CHECK(header != NULL);
    if (header != NULL) CHECK_EQ_I64(INT32_MIN, header[3]);
    cp_free(&s);
  }
  /* 6c loud config error: tiered without callback */
  {
    CpSolver s;
    CHECK(cp_init(&s, 3));
    int32_t lit[3] = {1, 2, 3};
    CHECK_EQ_I64(0, cp_attach_clause(&s, lit, 3));
    CHECK(cp_enqueue(&s, -1, -1));
    s.refresh_used = true; /* refresh_used_clause stays NULL */
    CHECK_EQ_I64(CP_CONFIG, cp_propagate(&s));
    CHECK_EQ_I64(0, (int64_t)s.queue_head);
    CHECK_EQ_I64(0, (int64_t)s.stats.propagations);
    cp_free(&s);
  }
  scenario("s6_tiered_header_wrap_config", before);
}

/* S7: vivify ignore retains the watcher verbatim, no fetch/scan. */
static void s7_vivify_ignore(void) {
  int before = g_failures;
  CpSolver s;
  CHECK(cp_init(&s, 3));
  int32_t lit[3] = {1, 2, 3};
  CHECK_EQ_I64(0, cp_attach_clause(&s, lit, 3));
  int32_t* header = find_header(&s, 0);
  CHECK(header != NULL);
  if (header != NULL) s.ignored_ref = (uint32_t)(header - s.arena) + 4u;
  CHECK(cp_enqueue(&s, -1, -1));
  CHECK_EQ_I64(CP_NO_CONFLICT, cp_propagate(&s));
  CHECK_EQ_I64(1, (int64_t)s.stats.watcher_visits);
  CHECK_EQ_I64(1, (int64_t)s.stats.watcher_clause_fetches);
  CHECK_EQ_I64(0, (int64_t)s.stats.long_clause_literal_scans);
  CHECK_EQ_I64(0, (int64_t)s.stats.propagations);
  CHECK_EQ_I64(1, (int64_t)clause_seg(&s, -1)->size);
  CHECK_EQ_I64(0, cp_literal_value(&s, 2));
  cp_free(&s);
  scenario("s7_vivify_ignore", before);
}

/* ---- moving reserve callbacks (forced realloc that always moves) ---- */
typedef struct {
  int watcher_moves;
  int binary_moves;
  int trail_moves;
  int fail_trail;
} ReserveCtx;

static bool reserve_watcher_move(void* ctx, CpSolver* s, size_t need) {
  ReserveCtx* reserve = (ReserveCtx*)ctx;
  CpWatcher* fresh = (CpWatcher*)malloc(need * sizeof(CpWatcher));
  if (fresh == NULL) return false;
  if (s->watcher_pool != NULL)
    memcpy(fresh, s->watcher_pool, s->watcher_pool_len * sizeof(CpWatcher));
  if (fresh != s->watcher_pool) reserve->watcher_moves++;
  free(s->watcher_pool);
  s->watcher_pool = fresh;
  s->watcher_pool_len = need;
  s->watcher_pool_cap = need;
  return true;
}


static bool grow_watcher_move(void* ctx, CpSolver* s, size_t list_index,
                              uint32_t need_capacity, bool migrate) {
  ReserveCtx* reserve = (ReserveCtx*)ctx;
  CpClauseList* seg = &s->watch_lists[list_index].clauses;
  if (migrate) {
    CpWatcher* fresh = (CpWatcher*)malloc((size_t)need_capacity * sizeof(CpWatcher));
    if (fresh == NULL) return false;
    if (seg->size != 0)
      memcpy(fresh, s->watcher_pool + seg->u.begin, (size_t)seg->size * sizeof(CpWatcher));
    reserve->watcher_moves++;
    seg->u.data = fresh;
    seg->capacity = need_capacity | CP_CLAUSE_DIRECT;
    return true;
  }
  CpWatcher* fresh = (CpWatcher*)malloc((size_t)need_capacity * sizeof(CpWatcher));
  if (fresh == NULL) return false;
  if (seg->u.data != NULL && seg->size != 0)
    memcpy(fresh, seg->u.data, (size_t)seg->size * sizeof(CpWatcher));
  if (fresh != seg->u.data) reserve->watcher_moves++;
  free(seg->u.data);
  seg->u.data = fresh;
  seg->capacity = need_capacity | CP_CLAUSE_DIRECT;
  return true;
}

static bool reserve_binary_move(void* ctx, CpSolver* s, size_t need) {
  ReserveCtx* reserve = (ReserveCtx*)ctx;
  CpBinaryImplication* fresh =
      (CpBinaryImplication*)malloc(need * sizeof(CpBinaryImplication));
  if (fresh == NULL) return false;
  if (s->binary_pool != NULL)
    memcpy(fresh, s->binary_pool, s->binary_pool_len * sizeof(CpBinaryImplication));
  if (fresh != s->binary_pool) reserve->binary_moves++;
  free(s->binary_pool);
  s->binary_pool = fresh;
  s->binary_pool_len = need;
  s->binary_pool_cap = need;
  return true;
}

static bool reserve_trail_move(void* ctx, CpSolver* s, size_t need) {
  ReserveCtx* reserve = (ReserveCtx*)ctx;
  if (reserve->fail_trail) return false;
  int32_t* fresh = (int32_t*)calloc(need, sizeof(int32_t));
  if (fresh == NULL) return false;
  if (s->trail != NULL && s->trail_len > 0)
    memcpy(fresh, s->trail, s->trail_len * sizeof(int32_t));
  if (fresh != s->trail) reserve->trail_moves++;
  free(s->trail);
  s->trail = fresh;
  s->trail_sized = need;
  s->trail_cap = need;
  return true;
}

/* S8: relocation growth with a forced-moving watcher reserve (pool
 * pointer changes mid-scan; cursors must rebase), then an injected
 * trail-reserve failure (CP_OOM, no partially installed assignment). */
static void s8_moving_reserve_and_oom(void) {
  int before = g_failures;
  {
    CpSolver s;
    ReserveCtx reserve;
    memset(&reserve, 0, sizeof(reserve));
    CHECK(cp_init(&s, 40));
    s.cb_ctx = &reserve;
    s.reserve_watcher = reserve_watcher_move;
    s.grow_watcher = grow_watcher_move;
    s.reserve_binary = reserve_binary_move;
    s.reserve_trail = reserve_trail_move;
    s.trail_sized = 0;
    int32_t c0[4] = {1, 2, 3, 4};
    CHECK_EQ_I64(0, cp_attach_clause(&s, c0, 4));
    for (int i = 0; i < 8; i++) {
      int32_t filler[3] = {4, 20 + 2 * i, 21 + 2 * i};
      CHECK_EQ_I64(1 + i, cp_attach_clause(&s, filler, 3));
    }
    int32_t c1[3] = {1, 5, 6};
    CHECK_EQ_I64(9, cp_attach_clause(&s, c1, 3));
    CpClauseList* dest = clause_seg(&s, -4);
    CHECK_EQ_I64(8, (int64_t)dest->size);
    CHECK_EQ_I64(8, (int64_t)dest->capacity);
    uint32_t old_det_begin = dest->u.begin;
    CpWatcher* old_pool = s.watcher_pool;
    int moves_before = reserve.watcher_moves;
    CHECK(cp_enqueue(&s, -3, -1));
    CHECK(cp_enqueue(&s, 5, -1));
    CHECK(cp_enqueue(&s, -1, -1));
    CHECK_EQ_I64(CP_NO_CONFLICT, cp_propagate(&s));
    CHECK(reserve.watcher_moves > moves_before); /* pool actually moved */
    CHECK(s.watcher_pool != old_pool);
    dest = clause_seg(&s, -4);
    CHECK_EQ_I64(9, (int64_t)dest->size);
    CHECK_EQ_I64(16, (int64_t)dest->capacity);
    CHECK(dest->u.begin != old_det_begin);
    if (dest->size == 9) {
      for (int i = 0; i < 8; i++)
        CHECK_EQ_I64(20 + 2 * i, s.watcher_pool[dest->u.begin + (uint32_t)i].blocker);
      CHECK_EQ_I64(2, s.watcher_pool[dest->u.begin + 8].blocker);
    }
    CHECK_EQ_I64(2, (int64_t)s.stats.watcher_visits);
    CHECK_EQ_I64(1, (int64_t)s.stats.blocker_hits);
    CHECK_EQ_I64(1, (int64_t)s.stats.watcher_relocations);
    cp_free(&s);
  }
  {
    CpSolver s;
    ReserveCtx reserve;
    memset(&reserve, 0, sizeof(reserve));
    CHECK(cp_init(&s, 3));
    int32_t lit[3] = {1, 2, 3};
    CHECK_EQ_I64(0, cp_attach_clause(&s, lit, 3));
    CHECK(cp_enqueue(&s, -1, -1));
    CHECK(cp_enqueue(&s, -3, -1));
    s.cb_ctx = &reserve;
    s.reserve_watcher = reserve_watcher_move;
    s.grow_watcher = grow_watcher_move;
    s.reserve_binary = reserve_binary_move;
    s.reserve_trail = reserve_trail_move;
    s.trail_sized = s.trail_len; /* force the reserve on the next assign */
    reserve.fail_trail = 1;
    CHECK_EQ_I64(CP_OOM, cp_propagate(&s));
    CHECK_EQ_I64(0, cp_literal_value(&s, 2)); /* no partial assignment */
    CHECK_EQ_I64(-1, s.info[1].reason);       /* untouched-info init */
    cp_free(&s);
  }
  scenario("s8_moving_reserve_and_trail_oom", before);
}

/* S9: repeated calls flush counters exactly once (empty second call). */
static void s9_repeated_flush(void) {
  int before = g_failures;
  CpSolver s;
  CHECK(cp_init(&s, 3));
  int32_t lit[2] = {-1, 2};
  CHECK_EQ_I64(0, cp_attach_clause(&s, lit, 2));
  CHECK(cp_enqueue(&s, 1, -1));
  CHECK_EQ_I64(CP_NO_CONFLICT, cp_propagate(&s));
  CHECK_EQ_I64(1, (int64_t)s.stats.propagations);
  CHECK_EQ_I64(1, (int64_t)s.stats.binary_visits);
  CHECK_EQ_I64(1, (int64_t)s.stats.reason_uses);
  CpStats snapshot = s.stats;
  CHECK_EQ_I64(CP_NO_CONFLICT, cp_propagate(&s));
  CHECK(memcmp(&snapshot, &s.stats, sizeof(CpStats)) == 0);
  /* Untouched VarInfo (variable 3) reason init is -1 (HEAD default). */
  CHECK_EQ_I64(-1, s.info[2].reason);
  cp_free(&s);
  scenario("s9_repeated_call_flush_once", before);
}

int main(void) {
  CHECK_EQ_I64(32, (int64_t)sizeof(CpWatchLists));
  s1_interrupt_countdown();
  s2_blocker_x4_poll_boundary();
  s3_blocker_x4_lanes();
  s4_amo_arena_move();
  s5_amo_conflict_reuse();
  s6_tiered_and_header();
  s7_vivify_ignore();
  s8_moving_reserve_and_oom();
  s9_repeated_flush();
  printf("checks=%d failures=%d\n", g_checks, g_failures);
  if (g_failures == 0) printf("ALL INTEGRATION SCENARIOS PASS\n");
  return g_failures == 0 ? 0 : 1;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
