/* C17 port of propagate(); see propagate.h for scope. */
#include "propagate.h"

#include <stdlib.h>
#include <string.h>

#if defined(_MSC_VER)
#include <immintrin.h>
#endif

#if defined(__clang__)
/* This TU mirrors the oracle's raw-pointer hot loop (values indexed by
 * the signed literal around the middle element); mixed declarations
 * are standard C17. Both lints fire on the idiom, not on defects. */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif

#define CP_CLAUSE_HEADER 4
#define CP_HEADER_USES 3

static void cp_prefetch_t0(const void* address) {
#if defined(__clang__) || defined(__GNUC__)
  __builtin_prefetch(address, 0, 3);
#elif defined(_MSC_VER)
  _mm_prefetch((const char*)address, _MM_HINT_T0);
#else
  (void)address;
#endif
}

/* Magnitude without negating INT32_MIN (undefined in int32): the
 * negation is done in int64, so every int32 input is safe here. */
static uint32_t cp_abs_u(int32_t literal) {
  int64_t value = (int64_t)literal;
  return (uint32_t)(value < 0 ? -value : value);
}

/* Only call with a range-validated literal (|lit| <= CP_MAX_VARIABLE);
 * validated callers check cp_abs_u first. */
static int32_t cp_abs_lit(int32_t literal) {
  return (int32_t)cp_abs_u(literal);
}

int32_t cp_literal_index(int32_t literal) {
  uint32_t magnitude = cp_abs_u(literal);
  if (magnitude == 0 || magnitude > (uint32_t)CP_MAX_VARIABLE) return -1;
  int32_t variable = (int32_t)magnitude - 1;
  return 2 * variable + (literal < 0 ? 1 : 0);
}

int32_t cp_literal_value(const CpSolver* s, int32_t literal) {
  if (literal == 0 || s->values == NULL) return 0;
  if (cp_abs_u(literal) > (uint32_t)s->value_capacity) return 0;
  return (int32_t)s->values[literal];
}

/* Typed growth helper: returns the (possibly moved) allocation, or NULL
 * on failure/overflow with *cap unchanged. No void** aliasing of the
 * caller's typed pointer members. */
static void* cp_grow_bytes(void* data, size_t* cap, size_t need, size_t elem) {
  if (*cap >= need) return data;
  if (elem != 0 && need > SIZE_MAX / elem) return NULL;
  size_t grown = *cap != 0 ? *cap : 16;
  while (grown < need) {
    if (grown > SIZE_MAX / 2) {
      grown = need;
      break;
    }
    grown *= 2;
  }
  if (elem != 0 && grown > SIZE_MAX / elem) return NULL;
  void* next = realloc(data, grown * elem);
  if (next == NULL) return NULL;
  *cap = grown;
  return next;
}

/* Mirror grow_values: doubling capacity (saturating at CP_MAX_VARIABLE,
 * as HEAD does), storage 2*cap+1, middle index. */
static bool cp_grow_values(CpSolver* s, int32_t variable_count) {
  if (variable_count > CP_MAX_VARIABLE) return false;
  if (variable_count <= s->value_capacity) return true;
  int32_t doubled = s->value_capacity > CP_MAX_VARIABLE / 2
                        ? CP_MAX_VARIABLE
                        : 2 * s->value_capacity;
  int32_t capacity = variable_count > doubled ? variable_count : doubled;
  int8_t* storage = (int8_t*)calloc((size_t)(2 * (int64_t)capacity + 1), 1);
  if (storage == NULL) return false;
  if (s->value_storage != NULL) {
    memcpy(storage + (capacity - s->value_capacity), s->value_storage,
           (size_t)(2 * (int64_t)s->value_capacity + 1));
  }
  free(s->value_storage);
  s->value_storage = storage;
  s->values = storage + capacity;
  s->value_capacity = capacity;
  return true;
}

static bool cp_ensure_vars(CpSolver* s, int32_t variable_count) {
  if (!cp_grow_values(s, variable_count)) return false;
  if (variable_count <= s->watch_var_capacity) return true;
  int32_t old = s->watch_var_capacity;
  int32_t capacity = s->value_capacity;
  /* Commit each successful realloc immediately (a moved block cannot be
   * un-moved if the second allocation fails); the logical capacity is
   * only published after both succeed, so a partial growth retries
   * cleanly. The untouched-info reason init is -1, as in HEAD. */
  CpWatchLists* lists =
      (CpWatchLists*)realloc(s->watch_lists, (size_t)capacity * 2u * sizeof(CpWatchLists));
  if (lists == NULL) return false;
  s->watch_lists = lists;
  CpVarInfo* info = (CpVarInfo*)realloc(s->info, (size_t)capacity * sizeof(CpVarInfo));
  if (info == NULL) return false;
  s->info = info;
  memset(lists + (size_t)old * 2u, 0, (size_t)(capacity - old) * 2u * sizeof(CpWatchLists));
  memset(info + old, 0, (size_t)(capacity - old) * sizeof(CpVarInfo));
  for (int32_t i = old; i < capacity; i++) info[i].reason = -1;
  s->watch_var_capacity = capacity;
  return true;
}

bool cp_init(CpSolver* s, int32_t nvars) {
  memset(s, 0, sizeof(*s));
  s->blocking = true;
  s->keep_satisfied_watch = false;
  s->ignored_ref = UINT32_MAX;
  if (nvars < 0 || nvars > CP_MAX_VARIABLE) return false;
  if (nvars == 0) return true;
  return cp_ensure_vars(s, nvars);
}

void cp_free(CpSolver* s) {
  if (s->watch_lists != NULL) {
    size_t nlists = (size_t)(s->watch_var_capacity > 0 ? s->watch_var_capacity : 0) * 2u;
    for (size_t i = 0; i < nlists; i++)
      if ((s->watch_lists[i].clauses.capacity & CP_CLAUSE_DIRECT) != 0)
        free(s->watch_lists[i].clauses.u.data);
  }
  free(s->value_storage);
  free(s->watch_lists);
  free(s->binary_pool);
  free(s->watcher_pool);
  free(s->arena);
  free(s->trail);
  free(s->trail_limits);
  free(s->info);
  memset(s, 0, sizeof(*s));
}

/* Ensure room for one more trail element BEFORE any assignment state is
 * mutated (reserve-before-mutate; a failure leaves values/info intact). */
static bool cp_trail_reserve_one(CpSolver* s) {
  if (s->reserve_trail != NULL) {
    /* Integrated: the owner's vector is sized (never just reserved) up
     * to trail_sized, so writes stay inside constructed elements. */
    if (s->trail_len + 1 > s->trail_sized) {
      /* Chunk growth, not doubling: the owner's resize value-initializes
       * every newly sized element, so doubling from trail_sized would
       * zero-fill an entire trail-length of ints per growth. Growing by
       * a fixed chunk past the needed length bounds that to 65 ints per
       * growth while still amortizing the reserve callback over
       * subsequent appends. The owner's sized extent persists across
       * propagate calls (cintnarrow2 M5: no sized reset at sync-back),
       * so most calls' first append is already in-extent and this path
       * runs only once per 65 appends. Overflow-checked. */
      size_t grown = s->trail_len + 1 + 64;
      if (grown < s->trail_len + 1) return false;
      if (!s->reserve_trail(s->cb_ctx, s, grown)) return false;
    }
    return true;
  }
  void* next = cp_grow_bytes(s->trail, &s->trail_cap, s->trail_len + 1,
                             sizeof(int32_t));
  if (next == NULL) return false;
  s->trail = (int32_t*)next;
  return true;
}

bool cp_enqueue(CpSolver* s, int32_t literal, int32_t reason) {
  if (literal == 0 || cp_abs_u(literal) > (uint32_t)CP_MAX_VARIABLE) return false;
  if (!cp_ensure_vars(s, cp_abs_lit(literal))) return false;
  int32_t value = (int32_t)s->values[literal];
  if (value != 0) return value > 0;
  if (!cp_trail_reserve_one(s)) return false;
  int32_t variable = cp_abs_lit(literal) - 1;
  s->values[literal] = 1;
  s->values[-literal] = -1;
  s->info[variable].level = (int32_t)s->trail_limits_len;
  s->info[variable].reason = reason;
  s->trail[s->trail_len++] = literal;
  if (reason >= 0) s->stats.propagations++;
  return true;
}

bool cp_new_decision_level(CpSolver* s) {
  void* next = cp_grow_bytes(s->trail_limits, &s->trail_limits_cap,
                             s->trail_limits_len + 1, sizeof(int32_t));
  if (next == NULL) return false;
  s->trail_limits = (int32_t*)next;
  s->trail_limits[s->trail_limits_len++] = (int32_t)s->trail_len;
  return true;
}

static void* cp_pool_grow(void* data, size_t* cap, size_t need, size_t elem) {
  return cp_grow_bytes(data, cap, need, elem);
}

/* Checked segment-growth arithmetic (shared by both pools): the
 * uint32 segment invariant size <= capacity and begin+capacity <=
 * pool_len <= UINT32_MAX is validated BEFORE storage is modified, and
 * capacity doubling / pool extension are overflow-checked in size_t.
 * On success the out-params describe the grown segment location;
 * nothing is mutated yet. */
static bool cp_segment_growth(uint32_t size, uint32_t capacity, uint32_t begin,
                              size_t pool_len, uint32_t* new_begin,
                              uint32_t* new_capacity, size_t* need) {
  if (size > capacity) return false;
  if ((uint64_t)begin + (uint64_t)capacity > (uint64_t)pool_len) return false;
  if (capacity > UINT32_MAX / 2) return false;
  if (size > UINT32_MAX - 4u) return false;
  uint32_t grown = capacity != 0 ? capacity * 2u : 8u;
  if (grown < size + 4u) grown = size + 4u;
  if (pool_len > (size_t)UINT32_MAX - (size_t)grown) return false;
  *new_begin = (uint32_t)pool_len;
  *new_capacity = grown;
  *need = pool_len + (size_t)grown;
  return true;
}

bool cp_append_binary_implication(CpSolver* s, size_t list_index,
                                  CpBinaryImplication imp) {
  CpWatchSegment* seg = &s->watch_lists[list_index].binary;
  if (seg->size > seg->capacity ||
      (uint64_t)seg->begin + (uint64_t)seg->capacity > (uint64_t)s->binary_pool_len)
    return false;
  if (seg->size < seg->capacity) {
    s->binary_pool[seg->begin + seg->size++] = imp;
    return true;
  }
  uint32_t old_size = seg->size;
  uint32_t new_begin = 0, new_capacity = 0;
  size_t need = 0;
  if (!cp_segment_growth(seg->size, seg->capacity, seg->begin, s->binary_pool_len,
                         &new_begin, &new_capacity, &need))
    return false;
  if (s->reserve_binary != NULL) {
    if (!s->reserve_binary(s->cb_ctx, s, need)) return false;
  } else {
    void* next = cp_pool_grow(s->binary_pool, &s->binary_pool_cap, need,
                              sizeof(CpBinaryImplication));
    if (next == NULL) return false;
    s->binary_pool = (CpBinaryImplication*)next;
    s->binary_pool_len = need;
  }
  CpBinaryImplication* base = s->binary_pool;
  for (uint32_t i = 0; i < old_size; i++) base[new_begin + i] = base[seg->begin + i];
  seg->begin = new_begin;
  seg->capacity = new_capacity;
  base[new_begin + old_size] = imp;
  seg->size = old_size + 1u;
  return true;
}

/* Hybrid growth arithmetic: same new-capacity formula everywhere
 * (capacity*2 or 8, at least size+4), overflow-checked. */
static bool cp_clause_new_capacity(uint32_t size, uint32_t capacity, uint32_t* grown) {
  if (size > capacity) return false;
  if (capacity > UINT32_MAX / 2) return false;
  if (size > UINT32_MAX - 4u) return false;
  uint32_t g = capacity != 0 ? capacity * 2u : 8u;
  if (g < size + 4u) g = size + 4u;
#if SIZE_MAX / 8 <= UINT32_MAX /* sizeof(CpWatcher)==8 (CP_STATIC_ASSERT in propagate.h) */
  if ((uint64_t)g > (uint64_t)SIZE_MAX / sizeof(CpWatcher)) return false;
#endif
  *grown = g;
  return true;
}

/* Grow/migrate one clauses list to at least need_capacity elements of
 * real capacity. migrate=1 converts a flat list to direct (copying its
 * current elements); migrate=0 grows an already-direct list. On
 * failure the descriptor is untouched (realloc/malloc semantics). */
static bool cp_clause_grow_direct(CpSolver* s, size_t list_index, uint32_t need,
                                  bool migrate) {
  CpClauseList* seg = &s->watch_lists[list_index].clauses;
  if (s->grow_watcher != NULL) {
    if (!s->grow_watcher(s->cb_ctx, s, list_index, need, migrate)) return false;
    seg = &s->watch_lists[list_index].clauses;
    return (seg->capacity & CP_CLAUSE_DIRECT) != 0 &&
           CP_CLAUSE_CAP(seg->capacity) >= need && seg->u.data != NULL;
  }
  if (migrate) {
    CpWatcher* fresh = (CpWatcher*)malloc((size_t)need * sizeof(CpWatcher));
    if (fresh == NULL) return false;
    if (seg->size != 0)
      memcpy(fresh, s->watcher_pool + seg->u.begin, (size_t)seg->size * sizeof(CpWatcher));
    seg->u.data = fresh;
    seg->capacity = need | CP_CLAUSE_DIRECT;
    return true;
  }
  void* next = realloc(seg->u.data, (size_t)need * sizeof(CpWatcher));
  if (next == NULL) return false;
  seg->u.data = (CpWatcher*)next;
  seg->capacity = need | CP_CLAUSE_DIRECT;
  return true;
}

/* Flat-pool segment growth (unchanged cint path) for one clauses list
 * that stays flat. */
static bool cp_clause_grow_flat(CpSolver* s, size_t list_index, uint32_t* new_capacity) {
  CpClauseList* seg = &s->watch_lists[list_index].clauses;
  uint32_t old_size = seg->size;
  uint32_t new_begin = 0, grown = 0;
  size_t need = 0;
  if (!cp_segment_growth(seg->size, CP_CLAUSE_CAP(seg->capacity), seg->u.begin,
                         s->watcher_pool_len, &new_begin, &grown, &need))
    return false;
  if (s->reserve_watcher != NULL) {
    if (!s->reserve_watcher(s->cb_ctx, s, need)) return false;
  } else {
    void* next = cp_pool_grow(s->watcher_pool, &s->watcher_pool_cap, need,
                              sizeof(CpWatcher));
    if (next == NULL) return false;
    s->watcher_pool = (CpWatcher*)next;
    s->watcher_pool_len = need;
  }
  CpWatcher* base = s->watcher_pool;
  for (uint32_t i = 0; i < old_size; i++) base[new_begin + i] = base[seg->u.begin + i];
  seg->u.begin = new_begin;
  seg->capacity = grown;
  *new_capacity = grown;
  return true;
}

bool cp_append_watcher(CpSolver* s, size_t list_index, CpWatcher watcher) {
  CpClauseList* seg = &s->watch_lists[list_index].clauses;
  uint32_t cap = CP_CLAUSE_CAP(seg->capacity);
  bool direct = (seg->capacity & CP_CLAUSE_DIRECT) != 0;
  if (seg->size > cap) return false;
  if (direct) {
    if (cap != 0 && seg->u.data == NULL) return false;
  } else if ((uint64_t)seg->u.begin + (uint64_t)cap > (uint64_t)s->watcher_pool_len) {
    return false;
  }
  if (seg->size < cap) {
    if (direct) seg->u.data[seg->size++] = watcher;
    else s->watcher_pool[seg->u.begin + seg->size++] = watcher;
    return true;
  }
  uint32_t grown = 0;
  if (!cp_clause_new_capacity(seg->size, cap, &grown)) return false;
  if (direct) {
    if (!cp_clause_grow_direct(s, list_index, grown, false)) return false;
  } else if (seg->size >= (uint32_t)CP_WATCHER_MIGRATE_T) {
    if (!cp_clause_grow_direct(s, list_index, grown, true)) return false;
  } else {
    uint32_t nc = 0;
    if (!cp_clause_grow_flat(s, list_index, &nc)) return false;
  }
  seg = &s->watch_lists[list_index].clauses;
  if (seg->capacity & CP_CLAUSE_DIRECT) seg->u.data[seg->size++] = watcher;
  else s->watcher_pool[seg->u.begin + seg->size++] = watcher;
  return true;
}

/* Grow a clauses list (only) so one more watcher fits, without
 * appending: relocation reserves this BEFORE swapping the clause
 * literals, so a growth failure leaves the clause unswapped and the
 * watch unmoved (reserve-before-mutate). Growth may move the flat
 * pool, migrate the list to a fresh direct buffer, or realloc a
 * direct buffer; callers rebase cursors from offsets iff the
 * destination is the list being scanned. */
static bool cp_ensure_clause_capacity(CpSolver* s, size_t list_index) {
  CpClauseList* seg = &s->watch_lists[list_index].clauses;
  uint32_t cap = CP_CLAUSE_CAP(seg->capacity);
  bool direct = (seg->capacity & CP_CLAUSE_DIRECT) != 0;
  if (seg->size > cap) return false;
  if (direct) {
    if (cap != 0 && seg->u.data == NULL) return false;
  } else if ((uint64_t)seg->u.begin + (uint64_t)cap > (uint64_t)s->watcher_pool_len) {
    return false;
  }
  if (seg->size < cap) return true;
  uint32_t grown = 0;
  if (!cp_clause_new_capacity(seg->size, cap, &grown)) return false;
  if (direct) return cp_clause_grow_direct(s, list_index, grown, false);
  if (seg->size >= (uint32_t)CP_WATCHER_MIGRATE_T)
    return cp_clause_grow_direct(s, list_index, grown, true);
  uint32_t nc = 0;
  return cp_clause_grow_flat(s, list_index, &nc);
}

static bool cp_arena_push(CpSolver* s, int32_t value) {
  void* next = cp_grow_bytes(s->arena, &s->arena_cap, s->arena_len + 1,
                             sizeof(int32_t));
  if (next == NULL) return false;
  s->arena = (int32_t*)next;
  s->arena[s->arena_len++] = value;
  return true;
}

int32_t cp_attach_clause(CpSolver* s, const int32_t* literals, size_t n) {
  if (n == 0 || literals == NULL) return -1;
  /* Range guards mirroring HEAD attach_clause: the size header is an
   * int32 and arena offsets are uint32 references. */
  if (n > (size_t)INT32_MAX) return -1;
  if ((uint64_t)s->arena_len + 4u + (uint64_t)n > (uint64_t)UINT32_MAX) return -1;
  for (size_t i = 0; i < n; i++) {
    uint32_t magnitude = cp_abs_u(literals[i]);
    if (magnitude == 0 || magnitude > (uint32_t)CP_MAX_VARIABLE) return -1;
    if (!cp_ensure_vars(s, (int32_t)magnitude)) return -1;
  }
  /* Input-lifetime guard: if the caller's literals alias the arena
   * itself, arena growth during the copy below would move the source.
   * Snapshot into owned storage first in that case only. */
  int32_t* owned = NULL;
  const int32_t* input = literals;
  if (s->arena != NULL) {
    uintptr_t begin = (uintptr_t)s->arena;
    uintptr_t end = begin + s->arena_cap * sizeof(int32_t);
    uintptr_t src = (uintptr_t)literals;
    if (src >= begin && src < end) {
      owned = (int32_t*)malloc(n * sizeof(int32_t));
      if (owned == NULL) return -1;
      memcpy(owned, literals, n * sizeof(int32_t));
      input = owned;
    }
  }
  const size_t arena_start = s->arena_len;
  int32_t id = s->clause_count;
  bool ok = cp_arena_push(s, id) && cp_arena_push(s, (int32_t)n) &&
            cp_arena_push(s, 2) && cp_arena_push(s, 0);
  uint32_t ref = (uint32_t)s->arena_len;
  for (size_t i = 0; ok && i < n; i++) ok = cp_arena_push(s, input[i]);
  if (!ok) {
    s->arena_len = arena_start; /* roll back the partial clause */
    free(owned);
    return -1;
  }
  bool appended_first = false;
  if (n == 2) {
    int32_t first = input[0];
    int32_t second = input[1];
    CpBinaryImplication a;
    a.implied = second;
    a.reason = id;
    CpBinaryImplication b;
    b.implied = first;
    b.reason = id;
    size_t first_index = (size_t)cp_literal_index(-first);
    size_t second_index = (size_t)cp_literal_index(-second);
    ok = cp_append_binary_implication(s, first_index, a);
    appended_first = ok;
    if (ok) ok = cp_append_binary_implication(s, second_index, b);
    if (!ok && appended_first) s->watch_lists[first_index].binary.size--;
  } else if (n >= 3) {
    int32_t first = input[0];
    int32_t second = input[1];
    CpWatcher a;
    a.ref = ref;
    a.blocker = second;
    CpWatcher b;
    b.ref = ref;
    b.blocker = first;
    size_t first_index = (size_t)cp_literal_index(-first);
    size_t second_index = (size_t)cp_literal_index(-second);
    ok = cp_append_watcher(s, first_index, a);
    appended_first = ok;
    if (ok) ok = cp_append_watcher(s, second_index, b);
    if (!ok && appended_first) s->watch_lists[first_index].clauses.size--;
  }
  free(owned);
  if (!ok) {
    s->arena_len = arena_start; /* no partial install, no id consumed */
    return -1;
  }
  s->clause_count++;
  return id;
}

typedef struct {
  uint64_t propagations;
  uint64_t binary_visits;
  uint64_t binary_propagations;
  uint64_t binary_conflicts;
  uint64_t watcher_visits;
  uint64_t blocker_hits;
  uint64_t watcher_stale_entries;
  uint64_t watcher_relocations;
  uint64_t long_clause_literal_scans;
  uint64_t native_propagations;
  uint64_t native_conflicts;
} CpCounters;

static void cp_counters_flush(CpSolver* s, const CpCounters* c) {
  s->stats.propagations += c->propagations;
  s->stats.binary_visits += c->binary_visits;
  s->stats.binary_propagations += c->binary_propagations;
  s->stats.binary_conflicts += c->binary_conflicts;
  s->stats.watcher_visits += c->watcher_visits;
  s->stats.blocker_hits += c->blocker_hits;
  s->stats.watcher_clause_fetches += c->watcher_visits - c->blocker_hits;
  s->stats.watcher_stale_entries += c->watcher_stale_entries;
  s->stats.watcher_relocations += c->watcher_relocations;
  s->stats.long_clause_literal_scans += c->long_clause_literal_scans;
  s->stats.reason_uses += c->propagations;
  s->stats.native_cardinality_propagations += c->native_propagations;
  s->stats.native_cardinality_conflicts += c->native_conflicts;
}

/* Interrupt polling (HEAD propagate): NULL callback means never. */
static bool cp_poll(const CpSolver* s) {
  return s->is_interrupted != NULL && s->is_interrupted(s->cb_ctx);
}

/* Preserve the unread tail on conflict/interrupt/OOM exits: charge the
 * consumed prefix to watcher_visits, compact the tail behind the kept
 * prefix, and shrink the segment to the kept+tail extent. When nothing
 * was dropped (read == write) the tail is already in its final slots. */
static void cp_preserve_tail(CpCounters* counters, CpWatcher** read_io,
                             CpWatcher** write_io, CpWatcher* begin,
                             CpWatcher* end, CpClauseList* segment) {
  counters->watcher_visits += (uint64_t)(*read_io - begin);
  if (*read_io != *write_io) {
    CpWatcher* compacted = *write_io;
    while (*read_io != end) *compacted++ = *(*read_io)++;
    segment->size = (uint32_t)(compacted - begin);
  }
}

/* Inlined assignment for cp_propagate's hot paths: the common case is
 * a single compare against the cached trail limit (trail_limit local,
 * refreshed only on the cold path); cp_trail_reserve_one runs only when
 * the trail must grow. Reserve-before-mutate is preserved: on overflow
 * the trail is grown first, so a failure (ok_ == false) returns with
 * values/info untouched and no propagation counted. Uses cp_propagate
 * locals s/values/info/level/counters; literal_ is side-effect-free at
 * all call sites and is evaluated once. */
#define CP_ASSIGN_FAST(literal_, reason_, ok_)                                     \
  do {                                                                             \
    (ok_) = true;                                                                  \
    size_t len_ = s->trail_len;                                                    \
    if (len_ >= trail_limit) {                                                     \
      if (!cp_trail_reserve_one(s)) {                                              \
        (ok_) = false;                                                             \
      } else {                                                                     \
        trail_limit = integrated_trail ? s->trail_sized : s->trail_cap;            \
        len_ = s->trail_len;                                                       \
        if (len_ >= trail_limit) (ok_) = false;                                    \
      }                                                                            \
    }                                                                              \
    if (ok_) {                                                                     \
      int32_t lit_ = (literal_);                                                   \
      uint32_t mag_ = lit_ < 0 ? 0u - (uint32_t)lit_ : (uint32_t)lit_;              \
      values[lit_] = 1;                                                            \
      values[-lit_] = -1;                                                          \
      info[mag_ - 1u].level = level;                                               \
      info[mag_ - 1u].reason = (reason_);                                          \
      s->trail[len_] = lit_;                                                       \
      s->trail_len = len_ + 1;                                                     \
      counters.propagations++;                                                     \
    }                                                                              \
  } while (0)

int32_t cp_propagate(CpSolver* s) {
  /* Loud integrated-configuration validation (never a silent fallback):
   * reserve callbacks are all-or-none, a tiered refresh requires its
   * callback, and the native-AMO CSR is all-or-none with its reason
   * callback. The standalone setup (all NULL) passes trivially. */
  {
    int reserve_count = (s->reserve_binary != NULL) + (s->reserve_watcher != NULL) +
                        (s->grow_watcher != NULL) + (s->reserve_trail != NULL);
    bool amo_any = s->amo_occ_offsets != NULL || s->amo_occ_entries != NULL ||
                   s->amo_con_offsets != NULL || s->amo_con_vars != NULL ||
                   s->amo_var_count != 0;
    bool amo_all = s->amo_occ_offsets != NULL && s->amo_occ_entries != NULL &&
                   s->amo_con_offsets != NULL && s->amo_con_vars != NULL;
    if (reserve_count != 0 && reserve_count != 4) return CP_CONFIG;
    if (s->refresh_used && s->refresh_used_clause == NULL) return CP_CONFIG;
    if ((amo_any && !amo_all) || (amo_all && s->native_reason == NULL)) return CP_CONFIG;
  }
  if (s->queue_head == s->trail_len) return CP_NO_CONFLICT;
  CpCounters counters;
  memset(&counters, 0, sizeof(counters));

  int8_t* values = s->values;
  CpVarInfo* info = s->info;
  CpWatchLists* watch_lists = s->watch_lists;
  bool blocking = s->blocking;
  bool keep_satisfied_watch = s->keep_satisfied_watch;
  uint32_t ignored = s->ignored_ref;
  int32_t level = (int32_t)s->trail_limits_len;
  /* Cached trail growth limit for CP_ASSIGN_FAST (one local; refreshed
   * only on the cold reserve path). Integrated mode grows toward
   * trail_sized, standalone toward trail_cap. */
  const bool integrated_trail = s->reserve_trail != NULL;
  size_t trail_limit = integrated_trail ? s->trail_sized : s->trail_cap;
  bool assign_ok;

  /* Interrupt poll state (mirrors HEAD: a 1024-assignment countdown at
   * the loop top, a native-AMO visited counter across the whole call,
   * and a poll_at cursor every 4096 entries inside each watch list;
   * poll_at is never crossed by any scan below). */
  uint32_t interrupt_countdown = 1024;
  uint64_t amo_visited = 0;
  const bool native = s->amo_occ_offsets != NULL && s->amo_con_offsets != NULL &&
                      s->native_reason != NULL;
  while (s->queue_head < s->trail_len) {
    if (--interrupt_countdown == 0) {
      interrupt_countdown = 1024;
      if (cp_poll(s)) {
        cp_counters_flush(s, &counters);
        return CP_ABORTED;
      }
    }
    int32_t assigned = s->trail[s->queue_head];
    /* Two-stage lookahead: directory entry 8 ahead, segment data 3 ahead. */
    if (s->queue_head + 8 < s->trail_len) {
      int32_t future = s->trail[s->queue_head + 8];
      cp_prefetch_t0(&watch_lists[cp_literal_index(future)]);
    }
    if (s->queue_head + 3 < s->trail_len) {
      int32_t future = s->trail[s->queue_head + 3];
      CpWatchLists* future_lists = &watch_lists[cp_literal_index(future)];
      if (future_lists->binary.size != 0)
        cp_prefetch_t0(s->binary_pool + future_lists->binary.begin);
      if (future_lists->clauses.size != 0)
        cp_prefetch_t0((future_lists->clauses.capacity & CP_CLAUSE_DIRECT) != 0
                           ? (const void*)future_lists->clauses.u.data
                           : (const void*)(s->watcher_pool + future_lists->clauses.u.begin));
    }

    /* Native at-most-one block (HEAD order: occurrences of the assigned
     * variable, variables in constraint order; the reason is looked up
     * before the conflict test, exactly as in HEAD). Replaying the
     * assignment after an interruption is idempotent: already-assigned
     * others read value > 0 and are skipped. */
    if (native && assigned > 0 && (uint32_t)(assigned - 1) < s->amo_var_count) {
      uint32_t selected = (uint32_t)(assigned - 1);
      uint32_t occ_begin = s->amo_occ_offsets[selected];
      uint32_t occ_end = s->amo_occ_offsets[selected + 1];
      for (uint32_t oi = occ_begin; oi < occ_end; oi++) {
        uint32_t constraint_id = s->amo_occ_entries[oi];
        uint32_t var_begin = s->amo_con_offsets[constraint_id];
        uint32_t var_end = s->amo_con_offsets[constraint_id + 1];
        for (uint32_t vi = var_begin; vi < var_end; vi++) {
          int32_t other = s->amo_con_vars[vi];
          if (other == assigned) continue;
          if (((amo_visited++) & 4095U) == 0U && cp_poll(s)) {
            cp_counters_flush(s, &counters);
            return CP_ABORTED;
          }
          int32_t native_value = (int32_t)values[-other];
          if (native_value > 0) continue;
          int32_t native_reason = s->native_reason(s->cb_ctx, s, assigned, other);
          watch_lists = s->watch_lists; /* reason creation may grow storage */
          if (native_reason < 0 || s->callback_oom) {
            cp_counters_flush(s, &counters);
            return CP_OOM;
          }
          if (native_value < 0) {
            counters.native_conflicts++;
            cp_counters_flush(s, &counters);
            return native_reason;
          }
          CP_ASSIGN_FAST(-other, native_reason, assign_ok);
          if (!assign_ok) {
            cp_counters_flush(s, &counters);
            return CP_OOM;
          }
          counters.native_propagations++;
        }
      }
    }

    int32_t falsified = -assigned;
    CpWatchLists* lists = &watch_lists[cp_literal_index(assigned)];

    /* Binary scan (no clause-descriptor touch). The poll cursor sits
     * every 4096 implications and is checked before the implication at
     * the cursor is read; on interrupt the visits charged are exactly
     * the consumed prefix and the assignment stays queued for replay. */
    {
      CpWatchSegment* binary_segment = &lists->binary;
      if (binary_segment->size != 0) {
        CpBinaryImplication* base = s->binary_pool;
        CpBinaryImplication* begin = base + binary_segment->begin;
        CpBinaryImplication* end = begin + binary_segment->size;
        CpBinaryImplication* poll_at =
            begin + (ptrdiff_t)((end - begin) < 4096 ? (size_t)(end - begin) : 4096);
        CpBinaryImplication* implication = begin;
        while (implication != end) {
          if (implication == poll_at) {
            if (cp_poll(s)) {
              counters.binary_visits += (uint64_t)(implication - begin);
              cp_counters_flush(s, &counters);
              return CP_ABORTED;
            }
            poll_at += (ptrdiff_t)((end - poll_at) < 4096 ? (size_t)(end - poll_at) : 4096);
          }
          int32_t value = (int32_t)values[implication->implied];
          if (value == 0) {
            CP_ASSIGN_FAST(implication->implied, implication->reason, assign_ok);
            if (!assign_ok) {
              counters.binary_visits +=
                  (uint64_t)(implication - begin) + 1u;
              cp_counters_flush(s, &counters);
              return CP_OOM;
            }
            counters.binary_propagations++;
          } else if (value < 0) {
            counters.binary_visits += (uint64_t)(implication - begin) + 1u;
            counters.binary_conflicts++;
            cp_counters_flush(s, &counters);
            return implication->reason;
          }
          implication++;
        }
        counters.binary_visits += (uint64_t)(end - begin);
      }
    }

    /* Long watcher scan. */
    {
      CpClauseList* clause_segment = &lists->clauses;
      if (clause_segment->size != 0) {
        bool clause_direct = (clause_segment->capacity & CP_CLAUSE_DIRECT) != 0;
        CpWatcher* watcher_base = clause_direct ? clause_segment->u.data
                                                : s->watcher_pool;
        CpWatcher* begin = clause_direct ? watcher_base
                                         : watcher_base + clause_segment->u.begin;
        CpWatcher* end = begin + clause_segment->size;
        CpWatcher* read = begin;
        CpWatcher* write = begin;
        CpWatcher* poll_at =
            begin + (ptrdiff_t)((end - begin) < 4096 ? (size_t)(end - begin) : 4096);
        /* Blocker-x4 (Astra R2 item 1, scalar B1): armed only after one
         * confirmed scalar blocker hit; entered only on the uncompacted
         * prefix (write == read, so the next four slots are already in
         * their final positions and a full hit needs no stores). */
        bool blocker_armed = false;
        /* With CP_BLOCKER_X4=0 the armed flag is set below but never
         * read; this use keeps clang -Werror builds clean in that
         * configuration (no behavioral effect either way). */
        (void)blocker_armed;
        int32_t* arena = s->arena;

        while (read != end) {
          if (read == poll_at) {
            if (cp_poll(s)) {
              cp_preserve_tail(&counters, &read, &write, begin, end, clause_segment);
              cp_counters_flush(s, &counters);
              return CP_ABORTED;
            }
            poll_at += (ptrdiff_t)((end - poll_at) < 4096 ? (size_t)(end - poll_at) : 4096);
          }
#if CP_BLOCKER_X4
          if (blocking && blocker_armed && write == read) {
            /* Bound by min(end, poll_at): the group never crosses the
             * poll cursor, so the interrupt is still observed in order. */
            CpWatcher* limit = poll_at < end ? poll_at : end;
            if ((size_t)(limit - read) >= 4) {
              int32_t a = (int32_t)values[read[0].blocker];
              int32_t b = (int32_t)values[read[1].blocker];
              int32_t c = (int32_t)values[read[2].blocker];
              int32_t d = (int32_t)values[read[3].blocker];
              if ((a + b) + (c + d) == 4) {
                /* All four blockers true (each value is in {-1,0,1}):
                 * consume the whole group, counters += consumed only,
                 * cursors advance together with no stores. */
                counters.blocker_hits += 4;
                read += 4;
                write += 4;
                continue;
              }
              if (a > 0) {
                /* Miss, but the first lane is a confirmed hit: consume
                 * exactly that known prefix (no store, write == read)
                 * instead of discarding it and re-probing it scalarly. */
                counters.blocker_hits += 1;
                read += 1;
                write += 1;
                continue;
              }
              /* Miss with no known prefix: discard the speculative rest
               * and fall through to the scalar logic for this watcher. */
            }
          }
#endif
          CpWatcher watcher = *read++;
          blocker_armed = false;
          if (blocking && values[watcher.blocker] > 0) {
            /* Store-skip: already in its final slot when write == read-1. */
            if (write != read - 1) *write = watcher;
            write++;
            counters.blocker_hits++;
            blocker_armed = true;
            continue;
          }
          if (watcher.ref == ignored) {
            *write++ = watcher;
            continue;
          }
          int32_t* literals = arena + watcher.ref;
          int32_t* header = literals - CP_CLAUSE_HEADER;
          size_t literal_count = (size_t)header[1];
          if (literal_count < 3) {
            counters.watcher_stale_entries++;
            continue;
          }
#if CP_BRANCHLESS_WATCHED
          /* Both-loads branchless selection (v2 prototype form). */
          int32_t lit0 = literals[0];
          int32_t lit1 = literals[1];
          int32_t value0 = (int32_t)values[lit0];
          int32_t value1 = (int32_t)values[lit1];
          bool first_watched = lit0 == falsified;
          if (!first_watched && lit1 != falsified) {
            counters.watcher_stale_entries++;
            continue;
          }
          int32_t watched = first_watched ? 0 : 1;
          int32_t other = first_watched ? lit1 : lit0;
          int32_t other_value = first_watched ? value1 : value0;
#else
          /* HEAD conditional form: select the other watched literal,
           * then load only its value. */
          int32_t watched = -1;
          if (literals[0] == falsified) watched = 0;
          else if (literals[1] == falsified) watched = 1;
          if (watched < 0) {
            counters.watcher_stale_entries++;
            continue;
          }
          int32_t other = literals[1 - watched];
          int32_t other_value = (int32_t)values[other];
#endif
          if (other_value > 0) {
            CpWatcher kept;
            kept.ref = watcher.ref;
            kept.blocker = other;
            *write++ = kept;
            continue;
          }

          size_t scan_start = (size_t)header[2];
          if (scan_start < 2 || scan_start >= literal_count) scan_start = 2;
          size_t k = scan_start;
          int32_t value = -1;
          while (k < literal_count && (value = (int32_t)values[literals[k]]) < 0) k++;
          counters.long_clause_literal_scans += (uint64_t)(k - scan_start);
          if (k == literal_count) {
            k = 2;
            while (k < scan_start && (value = (int32_t)values[literals[k]]) < 0) k++;
            counters.long_clause_literal_scans += (uint64_t)(k - 2u);
          }
          if (value >= 0) {
            counters.long_clause_literal_scans++; /* +1 qualifier rule */
            header[2] = (int32_t)k;
            if (value > 0 && keep_satisfied_watch) {
              CpWatcher kept;
              kept.ref = watcher.ref;
              kept.blocker = literals[k];
              *write++ = kept;
            } else {
              int32_t replacement = literals[k];
              size_t dest_index = (size_t)cp_literal_index(-replacement);
              CpWatcher moved;
              moved.ref = watcher.ref;
              moved.blocker = other;
              /* Reserve-before-mutate: grow the destination segment
               * first (rebasing every cursor if the pool moves), so a
               * failure leaves the clause literals unswapped and the
               * watch unmoved; the swap + append below cannot fail. */
              if (watch_lists[dest_index].clauses.size ==
                  CP_CLAUSE_CAP(watch_lists[dest_index].clauses.capacity)) {
                ptrdiff_t read_offset = read - begin;
                ptrdiff_t write_offset = write - begin;
                ptrdiff_t end_offset = end - begin;
                ptrdiff_t poll_offset = poll_at - begin;
                if (!cp_ensure_clause_capacity(s, dest_index)) {
                  /* On failure nothing moved (reserve-before-mutate):
                   * cursors still point into the intact source buffer. */
                  cp_preserve_tail(&counters, &read, &write, begin, end,
                                   clause_segment);
                  cp_counters_flush(s, &counters);
                  return CP_OOM;
                }
                /* Always rebase after dest growth (rare): a flat dest
                 * growth may move the shared watcher pool under a flat
                 * source, migration/realloc moves a same-list source
                 * buffer, and a direct dest growth leaves a flat source
                 * in the (unmoved) pool -- offsets rebuild correctly in
                 * every case from the descriptor's current location. */
                clause_direct = (clause_segment->capacity & CP_CLAUSE_DIRECT) != 0;
                watcher_base = clause_direct ? clause_segment->u.data
                                             : s->watcher_pool;
                begin = clause_direct ? watcher_base
                                      : watcher_base + clause_segment->u.begin;
                end = begin + end_offset;
                read = begin + read_offset;
                write = begin + write_offset;
                poll_at = begin + poll_offset;
              }
              literals[k] = literals[watched];
              literals[watched] = replacement;
              CpClauseList* dest = &watch_lists[dest_index].clauses;
              if ((dest->capacity & CP_CLAUSE_DIRECT) != 0)
                dest->u.data[dest->size++] = moved;
              else
                s->watcher_pool[dest->u.begin + dest->size++] = moved;
              counters.watcher_relocations++;
            }
            continue;
          }

          header[2] = (int32_t)(scan_start + 1 == literal_count ? 2 : scan_start + 1);
          int32_t clause_id = header[0];
          {
            CpWatcher kept;
            kept.ref = watcher.ref;
            kept.blocker = other;
            *write++ = kept;
          }
          if (other_value < 0) {
            /* Conflict: keep the unread tail, leave assignment queued. */
            cp_preserve_tail(&counters, &read, &write, begin, end, clause_segment);
            cp_counters_flush(s, &counters);
            return clause_id;
          }
          if (s->refresh_used && s->refresh_used_clause != NULL) {
            /* TieredLBD: refresh reason uses/LBD at every use instead of
             * counting the use in the arena header. */
            s->refresh_used_clause(s->cb_ctx, s, clause_id);
            arena = s->arena;
            if (s->callback_oom) {
              cp_preserve_tail(&counters, &read, &write, begin, end, clause_segment);
              cp_counters_flush(s, &counters);
              return CP_OOM;
            }
          } else {
            /* Header use count, unsigned wrap via uint32_t cast (HEAD
             * count_header_use); never signed-overflow. */
            header[CP_HEADER_USES] =
                (int32_t)((uint32_t)header[CP_HEADER_USES] + 1u);
          }
          CP_ASSIGN_FAST(other, clause_id, assign_ok);
          if (!assign_ok) {
            cp_preserve_tail(&counters, &read, &write, begin, end, clause_segment);
            cp_counters_flush(s, &counters);
            return CP_OOM;
          }
        }
        counters.watcher_visits += (uint64_t)(end - begin);
        clause_segment->size = (uint32_t)(write - begin);
      }
    }
    s->queue_head++;
  }
  cp_counters_flush(s, &counters);
  return CP_NO_CONFLICT;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
