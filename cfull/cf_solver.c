/* cf_solver.c - transliteration of the plain-CDCL subset of
 * cdcl/synsat.cpp (see cf_solver.h). Operation order / FP arithmetic
 * preserved; no /fp:fast (plan 2.4). */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L /* clock_gettime/timespec/CLOCK_MONOTONIC under -std=c17 */
#endif
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
/* Exact double equality is the transliterated heap-order semantics
 * (C++ heap_entry_higher compares scores with !=). */
#pragma clang diagnostic ignored "-Wfloat-equal"
#endif
#include "cf_solver.h"
#include "cf_inprocess.h" /* Phase 9 lanes: round driver, model extension, stall */
#include "cf_lrup_log.h" /* chunked CfLrupLog (cfcert); see cfull/CMakeLists.txt */

#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <Windows.h>
#include <intrin.h>
#else
#include <time.h>
#endif

/* Allocator indirection (cfp_malloc/calloc/realloc/free) is defined
 * once in cf_allocator.c and declared in cf_allocator.h (pulled in
 * via cf_vec.h); the OOM test repoints the pointers there. */

enum { CF_KMAX_VARIABLE = 1073741824 };
enum { CF_KMAX_DENSE = 1 << 24 };
enum { CF_PROGRESS_INTERVAL = 4096 }; /* synsat.cpp:1722,4109 */
enum { CF_CLAUSE_HEADER = 4, CF_HEADER_USES = 3 };
static const uint8_t CF_KMAX_USED = 31;

uint64_t cf_now_ns(void) {
#if defined(_WIN32)
  /* Phase 11: thread-safe lazy QPF cache (was an unsynchronized
   * function-local static). The first caller publishes via CAS;
   * later callers take one atomic load. cf_new also pre-initializes
   * (see there), so concurrent first solves never race the init. */
  static volatile LONG64 freq_cache = 0;
  LONG64 freq = InterlockedCompareExchange64(&freq_cache, 0, 0);
  if (freq == 0) {
    LARGE_INTEGER f;
    LONG64 prev;
    QueryPerformanceFrequency(&f);
    prev = InterlockedCompareExchange64(&freq_cache, f.QuadPart, 0);
    freq = prev != 0 ? prev : f.QuadPart;
  }
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  uint64_t ticks = (uint64_t)now.QuadPart;
  uint64_t sec = ticks / (uint64_t)freq;
  uint64_t rem = ticks % (uint64_t)freq;
  return sec * 1000000000ULL + (uint64_t)((long double)rem * 1000000000.0L / (long double)freq);
#else
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}

/* ElapsedTimer analogue (synsat.cpp:24-45): an active timer with no
 * clock read when disabled (the NULL-sink cases), and an optional
 * exclusion sink whose growth during the span is subtracted (solve()
 * search_ns excludes proof_record_ns; reduce_database_ns likewise). */
typedef struct {
  uint64_t start;
  uint64_t* total;
  const uint64_t* exclude;
  uint64_t exclude_start;
  bool active;
} CfTimer;
static CfTimer cf_timer_begin_ex(uint64_t* total_slot, const uint64_t* exclude_slot,
                                 bool enabled) {
  CfTimer t;
  t.total = total_slot;
  t.exclude = exclude_slot;
  t.active = enabled && total_slot != NULL;
  t.start = t.active ? cf_now_ns() : 0;
  t.exclude_start = (t.active && exclude_slot != NULL) ? *exclude_slot : 0;
  return t;
}
static CfTimer cf_timer_begin(uint64_t* total_slot, bool enabled) {
  return cf_timer_begin_ex(total_slot, NULL, enabled);
}
static void cf_timer_end(CfTimer* t) {
  if (!t->active) return;
  uint64_t now = cf_now_ns();
  uint64_t duration = now > t->start ? now - t->start : 0;
  if (t->exclude != NULL) {
    uint64_t excluded = *t->exclude - t->exclude_start;
    duration = duration > excluded ? duration - excluded : 0;
  }
  *t->total += duration;
}

/* cf_lrup_log.c (compiled into cfull_lib, cfull/CMakeLists.txt)
 * references cf_lrup_clause_id, whose definition lives in the checker
 * TU cfcert/cf_lrup.c alongside the CfCnf DB -- which cfull binaries
 * must not also pull in (see the cfull/CMakeLists.txt linkage note;
 * the cfp_* allocator globals are no longer a blocker - they are
 * defined once in cf_allocator.c - but the cf_lrup.c checker copy in
 * cfull_lib is the macro-renamed cf_xgchk_* one, D1). Mirrors
 * cfcert/cf_lrup.c exactly; the cfcert_lib copy stays canonical for
 * checker executables. */
uint64_t cf_lrup_clause_id(uint64_t input_clauses, int64_t reference) {
  if (reference >= 0) return (uint64_t)reference;
  return input_clauses + (uint64_t)(-(reference + 1)) + 1u;
}

void cf_solver_interrupt(CfSolver* s) {
#if defined(_WIN32)
  _InterlockedExchange(&s->interrupted, 1);
#else
  atomic_store_explicit(&s->interrupted, 1, memory_order_relaxed);
#endif
}
bool cf_solver_is_interrupted(const CfSolver* s) {
#if defined(_WIN32)
  return s->interrupted != 0;
#else
  return atomic_load_explicit(&s->interrupted, memory_order_relaxed) != 0;
#endif
}
void cf_clear_interrupt(CfSolver* s) {
#if defined(_WIN32)
  _InterlockedExchange(&s->interrupted, 0);
#else
  atomic_store_explicit(&s->interrupted, 0, memory_order_relaxed);
#endif
}

static int64_t cf_abs64(int32_t lit) { int64_t v = lit; return v < 0 ? -v : v; }
static int32_t cf_abs_lit(int32_t lit) { return (int32_t)cf_abs64(lit); }

int32_t cf_literal_index_of(int32_t literal) {
  int32_t variable = cf_abs_lit(literal) - 1;
  return 2 * variable + (literal < 0 ? 1 : 0);
}
static int cf_decision_level(const CfSolver* s) { return (int)s->trail_limits_len; }
static int32_t cf_variable_value(const CfSolver* s, int32_t variable /*0-based*/) {
  return (int32_t)s->values[variable + 1];
}
static int cf_lit_value(const CfSolver* s, int32_t lit) {
  if (lit == 0 || lit == INT32_MIN) return 0;
  if (cf_abs64(lit) > s->variable_count) return 0;
  return (int32_t)s->values[lit];
}
int32_t cf_literal_value_pub(const CfSolver* s, int32_t literal) { return cf_lit_value(s, literal); }
int cf_decision_level_pub(const CfSolver* s) { return cf_decision_level(s); }

/* ---------- heap ---------- */
/* synsat.cpp:493-504 role_multiplier (Unknown/default 1.00). Applied only
 * under synthesis branching (synsat.cpp:507-515); multiplier is a pure
 * function of the stored role, so no per-variable cache is kept. */
static double cf_role_multiplier(int32_t role) {
  switch (role) {
    case CF_ROLE_GATE_OPERATION: return 1.10;
    case CF_ROLE_FANIN_SELECTOR: return 1.06;
    case CF_ROLE_GATE_ARGUMENT: return 1.03;
    case CF_ROLE_TRUTH_VALUE: return 1.00;
    case CF_ROLE_READ_OR_USE: return 0.94;
    case CF_ROLE_AUXILIARY: return 0.88;
    default: return 1.00;
  }
}
static double cf_branching_score(const CfSolver* s, int32_t variable) {
  double activity = s->variable_activity.data[variable];
  if (!s->synthesis_branching) return activity;
  int32_t role = CF_ROLE_UNKNOWN;
  if (variable >= 0 && (size_t)variable < s->variable_scope_len)
    role = s->variable_scope[variable].role;
  double multiplier = cf_role_multiplier(role);
  return activity * multiplier + 0.001 * multiplier;
}
/* synsat.cpp:472-490 RolePriority rank (GateOperation best). */
static int cf_role_rank(const CfSolver* s, int32_t variable) {
  int32_t role = CF_ROLE_UNKNOWN;
  if (variable >= 0 && (size_t)variable < s->variable_scope_len)
    role = s->variable_scope[variable].role;
  switch (role) {
    case CF_ROLE_GATE_OPERATION: return 0;
    case CF_ROLE_FANIN_SELECTOR: return 1;
    case CF_ROLE_TRUTH_VALUE: return 2;
    case CF_ROLE_GATE_ARGUMENT: return 3;
    case CF_ROLE_READ_OR_USE: return 4;
    case CF_ROLE_AUXILIARY: return 5;
    default: return 6;
  }
}
static bool cf_heap_tie_higher(const CfSolver* s, int32_t left, int32_t right) {
  if (s->initial_order == CF_ORDER_REVERSE) return left > right;
  if (s->initial_order == CF_ORDER_ROLE_PRIORITY) {
    int left_rank = cf_role_rank(s, left), right_rank = cf_role_rank(s, right);
    if (left_rank != right_rank) return left_rank < right_rank;
  }
  return left < right;
}
static bool cf_heap_entry_higher(const CfSolver* s, const CfHeapEntry* l, const CfHeapEntry* r) {
  if (l->score != r->score) return l->score > r->score;
  if (s->initial_order == CF_ORDER_CREATION) return l->variable < r->variable;
  return cf_heap_tie_higher(s, l->variable, r->variable);
}
static bool cf_heap_higher_priority(const CfSolver* s, int32_t left, int32_t right) {
  double ls = cf_branching_score(s, left), rs = cf_branching_score(s, right);
  if (ls != rs) return ls > rs;
  return cf_heap_tie_higher(s, left, right);
}
static void cf_refresh_heap_scores(CfSolver* s) {
  for (size_t i = 0; i < s->heap_len; i++)
    s->heap_storage[i].score = cf_branching_score(s, s->heap_storage[i].variable);
}
static void cf_sift_heap_up(CfSolver* s, size_t position) {
  CfHeapEntry* heap = s->heap_storage;
  int32_t* where = s->heap_position.data;
  CfHeapEntry entry = heap[position];
  size_t start = position;
  while (position > 0) {
    size_t parent = (position - 1) / 2;
    if (!cf_heap_entry_higher(s, &entry, &heap[parent])) break;
    heap[position] = heap[parent];
    where[heap[position].variable] = (int32_t)position;
    position = parent;
  }
  if (position != start) {
    heap[position] = entry;
    where[entry.variable] = (int32_t)position;
  }
}
static void cf_sift_heap_down(CfSolver* s, size_t position) {
  size_t size = s->heap_len;
  if (position >= size / 2) return;
  CfHeapEntry* heap = s->heap_storage;
  int32_t* where = s->heap_position.data;
  CfHeapEntry entry = heap[position];
  size_t start = position;
  while (position < size / 2) {
    size_t left = 2 * position + 1;
    size_t right = left + 1;
    size_t best = left;
    if (right < size && cf_heap_entry_higher(s, &heap[right], &heap[left])) best = right;
    if (!cf_heap_entry_higher(s, &heap[best], &entry)) break;
    heap[position] = heap[best];
    where[heap[position].variable] = (int32_t)position;
    position = best;
  }
  if (position != start) {
    heap[position] = entry;
    where[entry.variable] = (int32_t)position;
  }
}
/* synsat.cpp:526-530 rebuild_heap: refresh scores then heapify by
 * sifting down from the last parent to the root. Caller: seeded cold
 * restart (synsat.cpp:1209). */
static void cf_rebuild_heap(CfSolver* s) {
  cf_refresh_heap_scores(s);
  for (size_t position = s->heap_len / 2; position > 0; --position)
    cf_sift_heap_down(s, position - 1);
}

/* synsat.cpp:1184-1211 cold_restart_forget_order: decay activities
 * halfway toward their mean, jitter by seeded U(0.5,1.5) via the top-53
 * bits mapping, rebuild heap, count. VMTF queue untouched (same skip). */
static void cf_cold_restart_forget_order(CfSolver* s) {
  double sum = 0.0;
  double mean;
  size_t i;
  if (s->seed == 0 || s->cold_restart_interval == 0 || s->variable_activity.len == 0)
    return;
  for (i = 0; i < s->variable_activity.len; i++) sum += s->variable_activity.data[i];
  mean = sum / (double)s->variable_activity.len;
  for (i = 0; i < s->variable_activity.len; i++) {
    double decayed = 0.5 * s->variable_activity.data[i] + 0.5 * mean;
    double unit =
        (double)(cf_mt64_next(&s->rng) >> 11) * (1.0 / 9007199254740992.0);
    s->variable_activity.data[i] = decayed * (0.5 + unit);
  }
  cf_rebuild_heap(s);
  s->stats.cold_restarts++;
}
static bool cf_heap_push(CfSolver* s, CfHeapEntry e) {
  void* next = cf_grow_bytes(s->heap_storage, &s->heap_cap, s->heap_len + 1, sizeof(CfHeapEntry));
  if (next == NULL) return false;
  s->heap_storage = (CfHeapEntry*)next;
  s->heap_storage[s->heap_len++] = e;
  return true;
}
static bool cf_add_heap_entry(CfSolver* s, int32_t variable) {
  if (variable < 0 || variable >= s->variable_count) return true;
  if (cf_variable_value(s, variable) != 0) return true;
  if (s->variable_active.data[variable] == CF_VAR_INACTIVE) return true;
  if (s->heap_position.data[variable] >= 0) return true;
  s->heap_position.data[variable] = (int32_t)s->heap_len;
  CfHeapEntry e;
  e.score = cf_branching_score(s, variable);
  e.variable = variable;
  if (!cf_heap_push(s, e)) { s->heap_position.data[variable] = -1; return false; }
  cf_sift_heap_up(s, s->heap_len - 1);
  return true;
}
static void cf_remove_heap_entry(CfSolver* s, int32_t variable) {
  if (variable < 0 || (size_t)variable >= s->heap_position.len) return;
  int32_t stored = s->heap_position.data[variable];
  if (stored < 0) return;
  size_t position = (size_t)stored;
  size_t last = s->heap_len - 1;
  s->heap_position.data[variable] = -1;
  if (position == last) { s->heap_len--; return; }
  s->heap_storage[position] = s->heap_storage[last];
  s->heap_position.data[s->heap_storage[position].variable] = (int32_t)position;
  s->heap_len--;
  if (position > 0 && cf_heap_entry_higher(s, &s->heap_storage[position],
                                           &s->heap_storage[(position - 1) / 2]))
    cf_sift_heap_up(s, position);
  else
    cf_sift_heap_down(s, position);
}

/* ---------- VMTF ---------- */
static void cf_vmtf_enqueue(CfSolver* s, int32_t variable) {
  size_t v = (size_t)variable;
  s->vmtf_prev.data[v] = s->vmtf_last;
  s->vmtf_next.data[v] = -1;
  if (s->vmtf_last >= 0) s->vmtf_next.data[s->vmtf_last] = variable;
  else s->vmtf_first = variable;
  s->vmtf_last = variable;
  s->vmtf_stamp.data[v] = ++s->vmtf_counter;
}
static void cf_vmtf_dequeue(CfSolver* s, int32_t variable) {
  size_t v = (size_t)variable;
  int32_t prev = s->vmtf_prev.data[v], next = s->vmtf_next.data[v];
  if (prev >= 0) s->vmtf_next.data[prev] = next;
  else s->vmtf_first = next;
  if (next >= 0) s->vmtf_prev.data[next] = prev;
  else s->vmtf_last = prev;
  if (s->vmtf_search == variable) s->vmtf_search = prev >= 0 ? prev : next;
}
static void cf_vmtf_note_unassigned(CfSolver* s, int32_t variable) {
  if (s->vmtf_search < 0 ||
      s->vmtf_stamp.data[variable] > s->vmtf_stamp.data[s->vmtf_search])
    s->vmtf_search = variable;
}
/* Phase 11 reentrancy (plan R3 option (a), thread-local variant):
 * the qsort comparator context is thread-local instead of a plain
 * process global, keeping the existing save/set/restore call sites
 * (and their nesting semantics) verbatim per thread. Chosen over a
 * context-carrying sort portability layer (MSVC _qsort_s vs glibc
 * qsort_r vs BSD/macOS qsort_r argument-order variants): it keeps
 * the libc qsort + comparators byte-for-byte, so single-threaded
 * output is identical by construction (all three comparators are
 * total orders with unique-id tie-breaks -- cf_cmp_stamp stamps are
 * unique per ensured variable -- so even the sorted result does not
 * depend on the sort algorithm), and it costs no comparator
 * indirection. __declspec(thread) on Windows (MSVC/clang-cl/MinGW),
 * _Thread_local elsewhere. */
#if defined(_WIN32)
#define CF_SOLVER_THREAD_LOCAL __declspec(thread)
#else
#define CF_SOLVER_THREAD_LOCAL _Thread_local
#endif
static CF_SOLVER_THREAD_LOCAL CfSolver* g_sort_ctx = NULL;
static int cf_cmp_stamp(const void* a, const void* b) {
  int32_t x = *(const int32_t*)a, y = *(const int32_t*)b;
  uint64_t sx = g_sort_ctx->vmtf_stamp.data[x], sy = g_sort_ctx->vmtf_stamp.data[y];
  return sx < sy ? -1 : sx > sy ? 1 : 0;
}
static void cf_vmtf_bump(CfSolver* s, CfIntVec* variables) {
  CfSolver* saved = g_sort_ctx;
  g_sort_ctx = s;
  if (variables->len > 1) qsort(variables->data, variables->len, sizeof(int32_t), cf_cmp_stamp);
  g_sort_ctx = saved;
  for (size_t i = 0; i < variables->len; i++) {
    int32_t variable = variables->data[i];
    if (variable != s->vmtf_last) {
      cf_vmtf_dequeue(s, variable);
      cf_vmtf_enqueue(s, variable);
    }
    if (cf_variable_value(s, variable) == 0) s->vmtf_search = variable;
  }
}
static int32_t cf_vmtf_next_unassigned(CfSolver* s) {
  int32_t variable = s->vmtf_search;
  while (variable >= 0 && (cf_variable_value(s, variable) != 0 ||
                           s->variable_active.data[variable] == CF_VAR_INACTIVE))
    variable = s->vmtf_prev.data[variable];
  if (variable >= 0) s->vmtf_search = variable;
  return variable;
}

/* ---------- values / ensure_variable ---------- */
static bool cf_grow_values(CfSolver* s, int32_t variable_count) {
  if (variable_count <= s->value_capacity) return true;
  int32_t doubled = s->value_capacity > CF_KMAX_VARIABLE / 2 ? CF_KMAX_VARIABLE
                                                           : 2 * s->value_capacity;
  int32_t capacity = variable_count > doubled ? variable_count : doubled;
  int8_t* storage = (int8_t*)cfp_calloc((size_t)(2 * (int64_t)capacity + 1), 1);
  if (storage == NULL) return false;
  if (s->value_storage != NULL) {
    memcpy(storage + (capacity - s->value_capacity), s->value_storage,
           (size_t)(2 * (int64_t)s->value_capacity + 1));
  }
  cfp_free(s->value_storage);
  s->value_storage = storage;
  s->values = storage + capacity;
  s->value_capacity = capacity;
  return true;
}

/* ---------- clause-occurrence CSR (synsat.cpp:3645-3683) ---------- */
/* Segment i (literal_index) holds clause ids in attach/id order,
 * including ids of clauses deleted since the last rebuild (baseline
 * vector-of-vectors keeps them; subsumed_by_existing skips deleted).
 * Rebuilds happen only at baseline points (enable, GC), so candidate
 * list sizes/tie-breaks match exactly. Append growth relocates only
 * the overflowing segment (never a clause-scan rebuild). */
static bool cf_subocc_grow_segment(CfSolver* s, size_t idx) {
  /* Relocate this segment to a fresh block appended at the entries
   * high-water end (copying only this segment); the abandoned block is
   * reclaimed at the next rebuild. Repacking every segment on each
   * growth was quadratic on literal-heavy streaming parses. */
  size_t oldcap = s->subocc_caps[idx];
  size_t newcap = oldcap != 0 ? oldcap * 2 : 16;
  while (newcap <= (size_t)s->subocc_counts[idx]) newcap *= 2;
  size_t new_total = s->subocc_entries_len + newcap;
  if (new_total > (size_t)UINT32_MAX) {
    s->callback_oom = true;
    s->terminal_error = true;
    return false;
  }
  void* next = cf_grow_bytes(s->subocc_entries, &s->subocc_entries_cap, new_total,
                             sizeof(int32_t));
  if (next == NULL) {
    s->callback_oom = true;
    s->terminal_error = true;
    return false;
  }
  s->subocc_entries = (int32_t*)next;
  size_t newoff = s->subocc_entries_len;
  if (s->subocc_counts[idx] != 0)
    memcpy(s->subocc_entries + newoff,
           s->subocc_entries + s->subocc_offsets[idx],
           (size_t)s->subocc_counts[idx] * sizeof(int32_t));
  s->subocc_offsets[idx] = (uint32_t)newoff;
  s->subocc_caps[idx] = (uint32_t)newcap;
  s->subocc_entries_len = new_total;
  return true;
}
static bool cf_subocc_append(CfSolver* s, int32_t literal, int32_t id) {
  int32_t idx32 = cf_literal_index_of(literal);
  if (idx32 < 0 || (size_t)idx32 >= s->subocc_len) {
    s->callback_oom = true;
    s->terminal_error = true;
    return false;
  }
  size_t idx = (size_t)idx32;
  if ((size_t)s->subocc_counts[idx] >= (size_t)s->subocc_caps[idx] &&
      !cf_subocc_grow_segment(s, idx))
    return false;
  s->subocc_entries[(size_t)s->subocc_offsets[idx] + s->subocc_counts[idx]++] = id;
  return true;
}
static bool cf_subocc_resize(CfSolver* s, size_t nlit) {
  if (nlit <= s->subocc_len) { s->subocc_len = nlit; return true; }
  void* next = cf_grow_bytes(s->subocc_offsets, &s->subocc_offsets_cap, nlit,
                             sizeof(uint32_t));
  if (next == NULL) return false;
  s->subocc_offsets = (uint32_t*)next;
  next = cf_grow_bytes(s->subocc_counts, &s->subocc_counts_cap, nlit, sizeof(uint32_t));
  if (next == NULL) return false;
  s->subocc_counts = (uint32_t*)next;
  next = cf_grow_bytes(s->subocc_caps, &s->subocc_caps_cap, nlit, sizeof(uint32_t));
  if (next == NULL) return false;
  s->subocc_caps = (uint32_t*)next;
  for (size_t i = s->subocc_len; i < nlit; i++) {
    s->subocc_offsets[i] = (uint32_t)s->subocc_entries_len;
    s->subocc_counts[i] = 0;
    s->subocc_caps[i] = 0;
  }
  s->subocc_len = nlit;
  return true;
}
static bool cf_subocc_rebuild(CfSolver* s) {
  size_t nlit = 2 * (size_t)s->variable_count;
  /* cf_grow_bytes with need 0 returns the (possibly NULL) data: success. */
  void* next = cf_grow_bytes(s->subocc_offsets, &s->subocc_offsets_cap, nlit,
                             sizeof(uint32_t));
  if (next == NULL && nlit > 0) { s->callback_oom = true; s->terminal_error = true; return false; }
  s->subocc_offsets = (uint32_t*)next;
  next = cf_grow_bytes(s->subocc_counts, &s->subocc_counts_cap, nlit, sizeof(uint32_t));
  if (next == NULL && nlit > 0) { s->callback_oom = true; s->terminal_error = true; return false; }
  s->subocc_counts = (uint32_t*)next;
  next = cf_grow_bytes(s->subocc_caps, &s->subocc_caps_cap, nlit, sizeof(uint32_t));
  if (next == NULL && nlit > 0) { s->callback_oom = true; s->terminal_error = true; return false; }
  s->subocc_caps = (uint32_t*)next;
  if (nlit > 0) memset(s->subocc_counts, 0, nlit * sizeof(uint32_t));
  for (size_t id = 0; id < s->clauses_len; id++) {
    if (s->clauses[id].deleted) continue;
    const int32_t* lits = s->arena + s->clauses[id].offset;
    for (uint32_t pos = 0; pos < s->clauses[id].size; pos++) {
      int32_t idx = cf_literal_index_of(lits[pos]);
      if (idx >= 0 && (size_t)idx < nlit) s->subocc_counts[idx]++;
    }
  }
  size_t total = 0;
  for (size_t i = 0; i < nlit; i++) {
    uint32_t cnt = s->subocc_counts[i];
    size_t cap = cnt != 0 ? (size_t)cnt + (size_t)cnt / 2 + 16 : 0;
    s->subocc_offsets[i] = (uint32_t)total;
    s->subocc_caps[i] = (uint32_t)cap;
    total += cap;
    if (total > (size_t)UINT32_MAX) {
      s->callback_oom = true;
      s->terminal_error = true;
      return false;
    }
  }
  int32_t* fresh = NULL;
  size_t entries_cap = 0;
  if (total > 0) {
    next = cf_grow_bytes(NULL, &entries_cap, total, sizeof(int32_t));
    if (next == NULL) { s->callback_oom = true; s->terminal_error = true; return false; }
    fresh = (int32_t*)next;
  }
  cfp_free(s->subocc_entries);
  s->subocc_entries = fresh;
  s->subocc_entries_cap = entries_cap;
  s->subocc_entries_len = total;
  s->subocc_len = nlit;
  if (nlit > 0) memset(s->subocc_counts, 0, nlit * sizeof(uint32_t));
  for (size_t id = 0; id < s->clauses_len; id++) {
    if (s->clauses[id].deleted) continue;
    const int32_t* lits = s->arena + s->clauses[id].offset;
    for (uint32_t pos = 0; pos < s->clauses[id].size; pos++) {
      int32_t idx = cf_literal_index_of(lits[pos]);
      if (idx >= 0 && (size_t)idx < nlit)
        fresh[(size_t)s->subocc_offsets[idx] + s->subocc_counts[idx]++] = (int32_t)id;
    }
  }
  return true;
}
bool cf_set_clause_subsumption(CfSolver* s, bool enabled) {
  if (s == NULL) return false;
  if (s->clause_subsumption == enabled) return true;
  if (enabled) {
    if (!cf_subocc_rebuild(s)) return false;
  } else {
    s->subocc_len = 0;
    s->subocc_entries_len = 0;
  }
  s->clause_subsumption = enabled;
  return true;
}
void cf_set_binary_implication_simplification(CfSolver* s, bool enabled) {
  if (s == NULL) return;
  s->binary_implication_simplification = enabled;
  s->binary_implication_simplification_pending = enabled;
}
static bool cf_subsumed_by_existing(CfSolver* s, const int32_t* literals, size_t n) {
  if (n == 0) return false;
  size_t best = 0;
  uint32_t best_count = 0;
  bool have = false;
  for (size_t i = 0; i < n; i++) {
    int32_t idx32 = cf_literal_index_of(literals[i]);
    if (idx32 < 0 || (size_t)idx32 >= s->subocc_len) continue;
    uint32_t cnt = s->subocc_counts[idx32];
    if (cnt != 0 && (!have || cnt < best_count)) {
      have = true;
      best = (size_t)idx32;
      best_count = cnt;
    }
  }
  if (!have) return false;
  for (uint32_t k = 0; k < s->subocc_counts[best]; k++) {
    int32_t id = s->subocc_entries[(size_t)s->subocc_offsets[best] + k];
    if (id < 0 || (size_t)id >= s->clauses_len) continue;
    const CfClause* clause = &s->clauses[id];
    if (clause->deleted || (size_t)clause->size > n) continue;
    bool subset = true;
    const int32_t* clits = s->arena + clause->offset;
    for (uint32_t pos = 0; pos < clause->size && subset; pos++) {
      bool found = false;
      for (size_t j = 0; j < n; j++)
        if (literals[j] == clits[pos]) { found = true; break; }
      if (!found) subset = false;
    }
    if (subset) return true;
  }
  return false;
}

/* Roll back ensure lengths to old_count (shrinking never allocates). */
static void cf_ensure_rollback(CfSolver* s, int32_t old_count) {
  s->seen.len = (size_t)old_count;
  s->minimize_membership.len = (size_t)old_count;
  s->literal_marks.len = 2 * (size_t)old_count + 1;
  if (old_count == 0 && s->literal_marks.len > 1 && s->variable_count == 0) s->literal_marks.len = 1;
  s->shrink_mark.len = (size_t)old_count;
  s->minimize_visit.len = (size_t)old_count;
  /* Lazy arrays (scope/core/assumption stamps, level storage): never
   * extend on rollback -- that would fabricate uninitialized prefix
   * entries; truncate only. Absent allocations stay absent. */
  if (s->level_seen.len > (size_t)old_count + 1)
    s->level_seen.len = (size_t)old_count + 1;
  s->variable_activity.len = (size_t)old_count;
  s->heap_position.len = (size_t)old_count;
  s->saved_phase.len = (size_t)old_count;
  s->target_phase.len = (size_t)old_count;
  s->best_phase.len = (size_t)old_count;
  s->variable_active.len = (size_t)old_count;
  if (s->variable_scope_len > (size_t)old_count)
    s->variable_scope_len = (size_t)old_count;
  if (s->core_seen.len > (size_t)old_count) s->core_seen.len = (size_t)old_count;
  if (s->assumption_seen.len > 2 * (size_t)old_count)
    s->assumption_seen.len = 2 * (size_t)old_count;
  if (s->assumption_by_level.len > (size_t)old_count + 1)
    s->assumption_by_level.len = (size_t)old_count + 1;
  s->vmtf_prev.len = (size_t)old_count;
  s->vmtf_next.len = (size_t)old_count;
  s->vmtf_stamp.len = (size_t)old_count;
  s->frozen.len = (size_t)old_count;
  s->eliminated.len = (size_t)old_count;
  s->watch_lists_len = 2 * (size_t)old_count;
  s->info_len = (size_t)old_count;
  /* Tail segments added by a failed grow had zero capacity, so the
   * entries extent is unchanged (synsat.cpp:280-281 resize rollback). */
  s->subocc_len = s->clause_subsumption ? 2 * (size_t)old_count : 0;
}

static bool cf_ensure_variable_bool(CfSolver* s, int32_t variable, bool active) {
  if (s->terminal_error) return false;
  if (variable <= s->variable_count) return true;
  if (variable > CF_KMAX_VARIABLE || variable > CF_KMAX_DENSE) return false;
  int32_t old_count = s->variable_count;
  bool ok = true;
  size_t v = (size_t)variable;
  ok = ok && cf_grow_values(s, variable);
  /* watch lists/info: geometric capacity (Stage B), logical extent
   * exactly 2*variable / variable; only new logical entries init. */
  if (ok) {
    void* next = cf_grow_bytes(s->watch_lists, &s->watch_lists_cap, 2 * v, sizeof(CfWatchLists));
    if (next == NULL) ok = false;
    else {
      s->watch_lists = (CfWatchLists*)next;
      memset(s->watch_lists + 2 * (size_t)old_count, 0,
             2 * (v - (size_t)old_count) * sizeof(CfWatchLists));
      s->watch_lists_len = 2 * v;
    }
  }
  if (ok) {
    void* next = cf_grow_bytes(s->info, &s->info_cap, v, sizeof(CfVarInfo));
    if (next == NULL) ok = false;
    else {
      s->info = (CfVarInfo*)next;
      for (size_t i = (size_t)old_count; i < v; i++) { s->info[i].level = 0; s->info[i].reason = -1; }
      s->info_len = v;
    }
  }
  int8_t pol = s->initial_polarity_positive ? 1 : -1;
  ok = ok && cf_u8vec_resize(&s->seen, v);
  ok = ok && cf_intvec_resize(&s->minimize_membership, v);
  ok = ok && cf_u8vec_resize(&s->literal_marks, 2 * v + 1);
  ok = ok && cf_u8vec_resize(&s->shrink_mark, v);
  ok = ok && cf_u32vec_resize(&s->minimize_visit, v);
  /* level_seen is depth-indexed and lazy: grown by cf_level_seen_ensure
   * (and the exact-levels minimize path) on first use, not per variable. */
  ok = ok && cf_doublevec_resize(&s->variable_activity, v);
  /* heap_position new entries must be -1, not 0 */
  if (ok) {
    if (!cf_intvec_resize(&s->heap_position, v)) ok = false;
    else for (size_t i = (size_t)old_count; i < v; i++) s->heap_position.data[i] = -1;
  }
  ok = ok && cf_i8vec_resize_fill(&s->saved_phase, v, pol);
  /* Pending initial phases (synsat.cpp:237-242): newly created entries
   * in [old_count, min(phases, variable)) take their phase when nonzero. */
  if (ok && s->initial_phases.len > 0) {
    const size_t end = s->initial_phases.len < v ? s->initial_phases.len : v;
    size_t i;
    for (i = (size_t)old_count; i < end; i++)
      if (s->initial_phases.data[i] != 0) s->saved_phase.data[i] = s->initial_phases.data[i];
  }
  ok = ok && cf_i8vec_resize_fill(&s->target_phase, v, 0);
  ok = ok && cf_i8vec_resize_fill(&s->best_phase, v, 0);
  if (ok) {
    if (!CfU8Vec_reserve(&s->variable_active, v)) ok = false;
    else {
      for (size_t i = (size_t)old_count; i < v; i++)
        s->variable_active.data[i] = active ? CF_VAR_ACTIVE : CF_VAR_INACTIVE;
      s->variable_active.len = v;
    }
  }
  /* Lazy Phase 2a storage (Astra follow-up #3): variable scopes are
   * allocated by cf_set_variable_scope (absent prefix reads as the
   * Unknown/-1/-1 default at every reader); core_seen is sized by
   * cf_begin_core_walk on first walk; assumption_seen on first core
   * collection; assumption_by_level by decision depth (reset/grown in
   * cf_solve_internal). A header reserve therefore allocates none of
   * them for never-scoped variables. */
  if (ok && s->clause_subsumption) ok = cf_subocc_resize(s, 2 * v);
  if (ok) {
    if (!cf_intvec_resize(&s->vmtf_prev, v)) ok = false;
    else for (size_t i = (size_t)old_count; i < v; i++) s->vmtf_prev.data[i] = -1;
  }
  if (ok) {
    if (!cf_intvec_resize(&s->vmtf_next, v)) ok = false;
    else for (size_t i = (size_t)old_count; i < v; i++) s->vmtf_next.data[i] = -1;
  }
  ok = ok && cf_u64vec_resize(&s->vmtf_stamp, v);
  /* Inprocessing freeze/eliminated flags (synsat.cpp:252-253). */
  ok = ok && cf_u8vec_resize(&s->frozen, v);
  ok = ok && cf_u8vec_resize(&s->eliminated, v);
  /* Stage A pre-size: a variable is on the trail at most once and on
   * the heap at most once, and decision depth <= variable_count, so
   * sizing trail/trail_limits/heap_storage to the new count here makes
   * every later push/reserve in those structures infallible. */
  if (ok) {
    void* next = cf_grow_bytes(s->trail, &s->trail_cap, v, sizeof(int32_t));
    if (next == NULL) ok = false;
    else {
      s->trail = (int32_t*)next;
      if (v > s->trail_sized) {
        memset(s->trail + s->trail_sized, 0, (v - s->trail_sized) * sizeof(int32_t));
        s->trail_sized = v;
      }
    }
  }
  if (ok) {
    void* next = cf_grow_bytes(s->trail_limits, &s->trail_limits_cap, v, sizeof(int32_t));
    if (next == NULL) ok = false;
    else s->trail_limits = (int32_t*)next;
  }
  if (ok) {
    void* next = cf_grow_bytes(s->heap_storage, &s->heap_cap, v, sizeof(CfHeapEntry));
    if (next == NULL) ok = false;
    else s->heap_storage = (CfHeapEntry*)next;
  }
  if (!ok) {
    cf_ensure_rollback(s, old_count);
    s->callback_oom = true; s->terminal_error = true;
    return false;
  }
  /* Heap entries for the new variables BEFORE committing
   * variable_count (mirrors cf_add_heap_entry minus its count guard;
   * the pre-reserved capacity makes the pushes infallible, checked
   * anyway). On failure: truncate + rebuild positions, roll back. */
  {
    size_t heap_len_before = s->heap_len;
    bool heap_ok = true;
    for (int32_t var = old_count; var < variable; var++) {
      if (!active) continue;
      if (cf_variable_value(s, var) != 0) continue;
      if (s->variable_active.data[var] == CF_VAR_INACTIVE) continue;
      if (s->heap_position.data[var] >= 0) continue;
      s->heap_position.data[var] = (int32_t)s->heap_len;
      CfHeapEntry e;
      e.score = cf_branching_score(s, var);
      e.variable = var;
      if (!cf_heap_push(s, e)) { s->heap_position.data[var] = -1; heap_ok = false; break; }
      cf_sift_heap_up(s, s->heap_len - 1);
    }
    if (!heap_ok) {
      s->heap_len = heap_len_before;
      for (size_t i = 0; i < v; i++) s->heap_position.data[i] = -1;
      for (size_t i = 0; i < s->heap_len; i++)
        s->heap_position.data[s->heap_storage[i].variable] = (int32_t)i;
      cf_ensure_rollback(s, old_count);
      s->callback_oom = true; s->terminal_error = true;
      return false;
    }
  }
  s->variable_count = variable;
  for (int32_t var = old_count; var < variable; var++) {
    cf_vmtf_enqueue(s, var);
    if (active) cf_vmtf_note_unassigned(s, var);
  }
  return true;
}

CfStatus cf_ensure_variable(CfSolver* s, int32_t variable, bool active) {
  if (variable < 0) return CF_INVALID;
  if (variable > CF_KMAX_VARIABLE || variable > CF_KMAX_DENSE) return CF_INVALID;
  return cf_ensure_variable_bool(s, variable, active) ? CF_OK : CF_OOM;
}

/* ---------- trail ---------- */
bool cf_trail_reserve_one(CfSolver* s) {
  if (s->trail_len + 1 > s->trail_sized) {
    size_t grown = s->trail_len + 1 + 64;
    if (grown < s->trail_len + 1) { s->callback_oom = true; s->terminal_error = true; return false; }
    void* next = cf_grow_bytes(s->trail, &s->trail_cap, grown, sizeof(int32_t));
    if (next == NULL) { s->callback_oom = true; s->terminal_error = true; return false; }
    s->trail = (int32_t*)next;
    memset(s->trail + s->trail_sized, 0, (grown - s->trail_sized) * sizeof(int32_t));
    s->trail_sized = grown;
  }
  return true;
}

static void cf_set_lit_true(CfSolver* s, int32_t lit) {
  s->values[lit] = 1;
  s->values[-lit] = -1;
}
/* Reserve-before-assign (Stage A): the trail slot is reserved FIRST; on
 * failure values/info stay untouched and the sticky terminal error is
 * set. After cf_ensure_variable_bool pre-sizes the trail to
 * variable_count the reserve cannot fail for a genuinely unassigned
 * variable, but the check is kept as the semantic guard. */
static bool cf_enqueue_unassigned(CfSolver* s, int32_t lit, int32_t reason) {
  if (!cf_trail_reserve_one(s)) return false;
  int32_t variable = cf_abs_lit(lit) - 1;
  cf_set_lit_true(s, lit);
  s->info[variable].level = cf_decision_level(s);
  s->info[variable].reason = reason;
  s->trail[s->trail_len++] = lit;
  if (reason >= 0) s->stats.propagations++;
  return true;
}
static bool cf_enqueue(CfSolver* s, int32_t lit, int32_t reason) {
  int value = (int)s->values[lit];
  if (value != 0) return value > 0;
  return cf_enqueue_unassigned(s, lit, reason);
}
bool cf_enqueue_pub(CfSolver* s, int32_t lit, int32_t reason) {
  if (lit == 0 || cf_abs64(lit) > CF_KMAX_VARIABLE) return false;
  if (!cf_ensure_variable_bool(s, cf_abs_lit(lit), true)) return false;
  return cf_enqueue(s, lit, reason);
}
static bool cf_new_decision_level_bool(CfSolver* s) {
  void* next = cf_grow_bytes(s->trail_limits, &s->trail_limits_cap,
                             s->trail_limits_len + 1, sizeof(int32_t));
  if (next == NULL) { s->callback_oom = true; s->terminal_error = true; return false; }
  s->trail_limits = (int32_t*)next;
  s->trail_limits[s->trail_limits_len++] = (int32_t)s->trail_len;
  return true;
}
bool cf_new_decision_level_pub(CfSolver* s) { return cf_new_decision_level_bool(s); }

static void cf_cancel_until(CfSolver* s, int level) {
  if (cf_decision_level(s) <= level) return;
  size_t target = (size_t)s->trail_limits[level];
  for (size_t i = s->trail_len; i > target; --i) {
    int32_t lit = s->trail[i - 1];
    int32_t variable = cf_abs_lit(lit) - 1;
    s->saved_phase.data[variable] = lit > 0 ? 1 : -1;
    s->values[lit] = 0;
    s->values[-lit] = 0;
    s->info[variable].level = 0;
    s->info[variable].reason = -1;
    if (s->heap_position.data[variable] < 0 &&
        !cf_add_heap_entry(s, variable)) {
      /* never discard a failed reinsertion: sticky terminal error */
      s->callback_oom = true; s->terminal_error = true;
    }
    if (s->vmtf) cf_vmtf_note_unassigned(s, variable);
  }
  s->trail_len = target;
  s->trail_limits_len = (size_t)level;
  if (s->queue_head > s->trail_len) s->queue_head = s->trail_len;
}
void cf_cancel_until_pub(CfSolver* s, int level) { cf_cancel_until(s, level); }

static int cf_reuse_trail_level(CfSolver* s, int assumption_level) {
  if (!s->vmtf) {
    if (!s->trail_reuse) return assumption_level;
    while (s->heap_len > 0) {
      int32_t front = s->heap_storage[0].variable;
      if (cf_variable_value(s, front) == 0 &&
          s->variable_active.data[front] != CF_VAR_INACTIVE) break;
      cf_remove_heap_entry(s, front);
    }
    if (s->heap_len == 0) return assumption_level;
    int32_t next_variable = s->heap_storage[0].variable;
    int vsids_level = assumption_level;
    while (vsids_level < cf_decision_level(s)) {
      int32_t decision = s->trail[s->trail_limits[vsids_level]];
      if (!cf_heap_higher_priority(s, cf_abs_lit(decision) - 1, next_variable)) break;
      ++vsids_level;
    }
    s->stats.reused_levels += (uint64_t)(vsids_level - assumption_level);
    return vsids_level;
  }
  int32_t next = cf_vmtf_next_unassigned(s);
  if (next < 0) return assumption_level;
  uint64_t limit = s->vmtf_stamp.data[next];
  int level = assumption_level;
  while (level < cf_decision_level(s)) {
    int32_t decision = s->trail[s->trail_limits[level]];
    if (s->vmtf_stamp.data[cf_abs_lit(decision) - 1] < limit) break;
    ++level;
  }
  s->stats.reused_levels += (uint64_t)(level - assumption_level);
  return level;
}

/* ---------- clause accessors ---------- */
static uint32_t cf_clause_size(const CfSolver* s, int32_t id) { return s->clauses[id].size; }
static int32_t cf_clause_lit(const CfSolver* s, int32_t id, size_t pos) {
  return s->arena[s->clauses[id].offset + pos];
}
static void cf_mark_clause_deleted(CfSolver* s, int32_t id) {
  s->clauses[id].deleted = true;
  s->arena[s->clauses[id].offset - CF_CLAUSE_HEADER + 1] = 0;
}
/* ---------- VSIDS bump / decay ---------- */
static void cf_bump_variable(CfSolver* s, int32_t variable) {
  s->variable_activity.data[variable] += s->variable_increment;
  if (s->heap_position.data[variable] >= 0) {
    size_t position = (size_t)s->heap_position.data[variable];
    s->heap_storage[position].score = cf_branching_score(s, variable);
    cf_sift_heap_up(s, position);
  }
  if (s->variable_activity.data[variable] > 1e100) {
    for (size_t i = 0; i < s->variable_activity.len; i++) s->variable_activity.data[i] *= 1e-100;
    s->variable_increment *= 1e-100;
    cf_refresh_heap_scores(s);
  }
}
static void cf_decay_activities(CfSolver* s) {
  if (s->mode_switching && s->vmtf) return;
  s->variable_increment *= 1.0 / 0.95;
  if (s->variable_increment > 1e100) {
    for (size_t i = 0; i < s->variable_activity.len; i++) s->variable_activity.data[i] *= 1e-100;
    s->variable_increment *= 1e-100;
    cf_refresh_heap_scores(s);
  }
}

/* ---------- learned LBD / clause uses ---------- */
static bool cf_level_stamp_next(CfSolver* s) {
  if (++s->level_stamp == 0) {
    if (s->level_seen.len > 0)
      memset(s->level_seen.data, 0, s->level_seen.len * sizeof(uint32_t));
    s->level_stamp = 1;
  }
  return true;
}
static bool cf_level_seen_ensure(CfSolver* s, int32_t level) {
  if ((size_t)level < s->level_seen.len) return true;
  if (!cf_u32vec_resize(&s->level_seen, (size_t)level + 1)) {
    s->callback_oom = true; s->terminal_error = true;
    return false;
  }
  return true;
}
static void cf_update_learned_lbd(CfSolver* s, int32_t clause_id) {
  CfClause* clause = &s->clauses[clause_id];
  if (!clause->learned || s->reduce_policy != CF_RED_TIERED_LBD) return;
  cf_level_stamp_next(s);
  int current_lbd = 0;
  const int32_t* literals = s->arena + clause->offset;
  uint32_t size = clause->size;
  for (uint32_t i = 0; i < size; i++) {
    int32_t variable = cf_abs_lit(literals[i]) - 1;
    int level = s->info[variable].level;
    if (level <= 0) continue;
    if (!cf_level_seen_ensure(s, level)) { s->callback_oom = true; s->terminal_error = true; return; }
    if (s->level_seen.data[level] != s->level_stamp) {
      s->level_seen.data[level] = s->level_stamp;
      ++current_lbd;
    }
  }
  if (current_lbd == 0) current_lbd = 1;
  clause = &s->clauses[clause_id];
  if (current_lbd < clause->lbd) {
    clause->lbd = current_lbd;
    s->stats.learned_lbd_updates++;
  }
  clause->tier = clause->lbd <= 2 ? CF_TIER_CORE
                                  : (clause->lbd <= 6 || clause->reason_uses >= 4
                                         ? CF_TIER_ACTIVE : CF_TIER_DISPOSABLE);
}
void cf_refresh_used_clause(CfSolver* s, int32_t clause_id) {
  CfClause* clause = &s->clauses[clause_id];
  if (clause->reason_uses != UINT32_MAX) ++clause->reason_uses;
  clause->recent_activity += 1.0;
  cf_update_learned_lbd(s, clause_id);
}
static void cf_note_clause_use(CfSolver* s, int32_t clause_id) {
  if (clause_id < 0 || (size_t)clause_id >= s->clauses_len) return;
  s->stats.reason_uses++;
  if (s->reduce_policy == CF_RED_TIERED_LBD) {
    cf_refresh_used_clause(s, clause_id);
    return;
  }
  int32_t* slot = &s->arena[s->clauses[clause_id].offset - CF_CLAUSE_HEADER + CF_HEADER_USES];
  *slot = (int32_t)((uint32_t)*slot + 1u);
}
static double cf_add_ones(double value, uint32_t count) {
  double addend = (double)count;
  double sum = value + addend;
  double addend_part = sum - value;
  double error = (value - (sum - addend_part)) + (addend - addend_part);
  if (error == 0.0 && sum <= 9007199254740992.0) return sum;
  for (uint32_t i = 0; i < count; ++i) value += 1.0;
  return value;
}
static void cf_flush_clause_uses(CfSolver* s, int32_t clause_id) {
  CfClause* clause = &s->clauses[clause_id];
  int32_t* slot = &s->arena[clause->offset - CF_CLAUSE_HEADER + CF_HEADER_USES];
  uint32_t uses = (uint32_t)*slot;
  if (uses == 0) return;
  *slot = 0;
  const uint32_t kMaxUses = UINT32_MAX;
  clause->reason_uses = uses > kMaxUses - clause->reason_uses ? kMaxUses
                                                              : clause->reason_uses + uses;
  clause->recent_activity = cf_add_ones(clause->recent_activity, uses);
}
static void cf_flush_all_clause_uses(CfSolver* s) {
  for (size_t id = 0; id < s->clauses_len; id++)
    if (!s->clauses[id].deleted) cf_flush_clause_uses(s, (int32_t)id);
}

/* Scope metadata (synsat.cpp:706-736): distinct gate/row counts over the
 * clause literals' variable scopes plus the per-role histogram. Variables
 * without a stored scope (never ensured past variable_scope_len) read as
 * the C++ default VariableScope{Unknown,-1,-1}, so the plain CLI path
 * (no scopes ever set) folds every literal to role 0 with scopes 0 --
 * identical to the pre-Phase-2a stub. Scratch vectors are reused across
 * calls; on allocation failure the entry is zeroed (role_kinds 0 makes
 * the Scope-reduce recompute guard retry it) and the sticky terminal
 * error is set, mirroring other void helpers (cf_refresh_used_clause). */
static int cf_cmp_int_plain(const void* a, const void* b) {
  int32_t x = *(const int32_t*)a, y = *(const int32_t*)b;
  return x < y ? -1 : x > y ? 1 : 0;
}
static size_t cf_count_distinct_sorted(CfIntVec* v) {
  size_t n = 0;
  if (v->len > 1) qsort(v->data, v->len, sizeof(int32_t), cf_cmp_int_plain);
  for (size_t i = 0; i < v->len; i++)
    if (i == 0 || v->data[i] != v->data[i - 1]) n++;
  return n;
}
static void cf_compute_clause_metadata(CfSolver* s, int32_t clause_id) {
  CfClauseMeta* meta = &s->scope_meta[clause_id];
  CfIntVec* gates = &s->metadata_gates;
  CfIntVec* rows = &s->metadata_rows;
  bool roles[7] = {false, false, false, false, false, false, false};
  memset(meta, 0, sizeof(*meta));
  gates->len = 0;
  rows->len = 0;
  const int32_t* literals = s->arena + s->clauses[clause_id].offset;
  uint32_t size = s->clauses[clause_id].size;
  for (uint32_t i = 0; i < size; i++) {
    int32_t variable = cf_abs_lit(literals[i]) - 1;
    if (variable < 0 || variable >= s->variable_count) continue;
    int32_t role = CF_ROLE_UNKNOWN, gate = -1, row = -1;
    if ((size_t)variable < s->variable_scope_len) {
      role = s->variable_scope[variable].role;
      gate = s->variable_scope[variable].gate;
      row = s->variable_scope[variable].row;
    }
    if (role >= 0 && role < 7) {
      roles[role] = true;
      meta->role_histogram[role]++;
    }
    if (gate >= 0 && !CfIntVec_push(gates, gate)) {
      s->callback_oom = true;
      s->terminal_error = true;
      memset(meta, 0, sizeof(*meta));
      return;
    }
    if (row >= 0 && !CfIntVec_push(rows, row)) {
      s->callback_oom = true;
      s->terminal_error = true;
      memset(meta, 0, sizeof(*meta));
      return;
    }
  }
  meta->gate_scope = (int32_t)cf_count_distinct_sorted(gates);
  meta->row_scope = (int32_t)cf_count_distinct_sorted(rows);
  for (int r = 0; r < 7; r++)
    if (roles[r]) meta->role_kinds++;
}

/* ---------- proof recording helpers (Phase 5) ---------- */
/* DRUP step slots are reserved (array + literal buffer) before the
 * transactional attach publishes, so the post-publish fill cannot
 * allocate; a failed attach leaves the reserved slot at len 0 for
 * reuse (its buffer is freed with the array). New array slots are
 * zeroed on growth (cf_grow_bytes does not initialize). */
static bool cf_drup_reserve_slot(CfSolver* s, size_t n_lits, size_t* idx_out) {
  if (s->proof_steps_len >= s->proof_steps_cap) {
    size_t old_cap = s->proof_steps_cap;
    void* next = cf_grow_bytes(s->proof_steps, &s->proof_steps_cap,
                               s->proof_steps_len + 1, sizeof(CfDrupStep));
    if (next == NULL) return false;
    s->proof_steps = (CfDrupStep*)next;
    for (size_t i = old_cap; i < s->proof_steps_cap; i++)
      memset(&s->proof_steps[i], 0, sizeof(CfDrupStep));
  }
  CfDrupStep* step = &s->proof_steps[s->proof_steps_len];
  step->literals.len = 0;
  step->deletion = false;
  /* (CfIntVec_reserve(…, 0) on an empty vec reports failure through
   * cf_grow_bytes returning NULL data, so skip the zero case.) */
  if (n_lits > 0 && !CfIntVec_reserve(&step->literals, n_lits)) return false;
  *idx_out = s->proof_steps_len;
  return true;
}
static void cf_drup_fill_slot(CfSolver* s, const int32_t* literals, size_t n_lits,
                              bool deletion) {
  CfDrupStep* step = &s->proof_steps[s->proof_steps_len];
  if (n_lits > 0) memcpy(step->literals.data, literals, n_lits * sizeof(int32_t));
  step->literals.len = n_lits;
  step->deletion = deletion;
  s->proof_steps_len++;
}
static bool cf_drup_push(CfSolver* s, const int32_t* literals, size_t n_lits,
                         bool deletion) {
  size_t idx = 0;
  if (!cf_drup_reserve_slot(s, n_lits, &idx)) return false;
  cf_drup_fill_slot(s, literals, n_lits, deletion);
  return true;
}
/* Recording allocation/invariant failure: sticky terminal error, so
 * the triggering solve/add returns an error and no verdict is ever
 * taken from the broken log (cf_oom patterns). */
static void cf_proof_fail(CfSolver* s) {
  s->callback_oom = true;
  s->terminal_error = true;
}
/* Forward declarations: full recorders sit after the normalize helpers
 * (cf_record_lrup_conflict needs cf_cmp_lit_var). */
static bool cf_record_lrup(CfSolver* s, const int32_t* lemma, size_t n_lemma,
                           const int32_t* falsified, size_t n_falsified,
                           int64_t conflict_ref, bool learned, int64_t* out_ref);
static bool cf_record_lrup_conflict(CfSolver* s, int32_t clause_id,
                                    const int32_t* assumptions, size_t n_assumptions);
static bool cf_record_lrup_deletion(CfSolver* s, int32_t clause_id);
static bool cf_lrup_ref_at(CfSolver* s, int32_t clause_id, int64_t* out_ref);

/* ---------- attach ---------- */
static int32_t cf_attach_clause(CfSolver* s, const int32_t* literals, size_t n,
                                bool learned, int32_t lbd, bool attach_watches,
                                int64_t proof_ref) {
  if (n == 0) { s->callback_oom = true; s->terminal_error = true; return -1; }
  int32_t id = (int32_t)s->clauses_len;
  if (n > (size_t)INT32_MAX ||
      (uint64_t)s->arena_len + CF_CLAUSE_HEADER + (uint64_t)n > (uint64_t)UINT32_MAX) {
    s->callback_oom = true; s->terminal_error = true;
    return -1;
  }
  /* Transactional attach (Stage A): bulk-reserve arena header+literals,
   * the clause descriptor and (for learned) live_long_learned FIRST;
   * append watches (invisible until publish) next, undoing the first
   * append if the second fails; only then publish arena/descriptor.
   * On any failure no partial clause is visible and the sticky
   * terminal error is set. Success state/growth order is identical
   * to the previous publish-then-append order. */
  {
    void* next_arena = cf_grow_bytes(s->arena, &s->arena_cap,
                                     s->arena_len + CF_CLAUSE_HEADER + n, sizeof(int32_t));
    if (next_arena == NULL) { s->callback_oom = true; s->terminal_error = true; return -1; }
    s->arena = (int32_t*)next_arena;
    void* next_clauses = cf_grow_bytes(s->clauses, &s->clauses_cap, s->clauses_len + 1, sizeof(CfClause));
    if (next_clauses == NULL) { s->callback_oom = true; s->terminal_error = true; return -1; }
    s->clauses = (CfClause*)next_clauses;
    if (learned && n > 2 && !CfIntVec_reserve(&s->live_long_learned, s->live_long_learned.len + 1)) {
      s->callback_oom = true; s->terminal_error = true; return -1;
    }
    if (s->reduce_policy == CF_RED_SCOPE) {
      void* next_meta = cf_grow_bytes(s->scope_meta, &s->scope_meta_cap,
                                      s->clauses_len + 1, sizeof(CfClauseMeta));
      if (next_meta == NULL) { s->callback_oom = true; s->terminal_error = true; return -1; }
      s->scope_meta = (CfClauseMeta*)next_meta;
    }
    /* Proof recording reserves (Phase 5): the DRUP step slot for a
     * learned clause and the parallel LRUP reference slot. Both are
     * capacity-only here; the appends happen at the publish counting
     * point below, so every failure/rollback path above that point
     * leaves both logs untouched. Guarded by the enable flags: with
     * recording off these are two predictable branches, no allocation. */
    if (learned && s->proof_enabled) {
      size_t slot_idx = 0;
      if (!cf_drup_reserve_slot(s, n, &slot_idx)) {
        s->callback_oom = true; s->terminal_error = true; return -1;
      }
    }
    if (s->lrup_enabled &&
        !CfI64Vec_reserve(&s->lrup_refs, s->clauses_len + 1)) {
      s->callback_oom = true; s->terminal_error = true; return -1;
    }
  }
  uint32_t offset = (uint32_t)(s->arena_len + CF_CLAUSE_HEADER);
  if (attach_watches && n == 2) {
    int32_t first = literals[0], second = literals[1];
    size_t first_index = (size_t)cf_literal_index_of(-first);
    CfBinaryImplication a; a.implied = second; a.reason = id;
    CfBinaryImplication b; b.implied = first; b.reason = id;
    if (!cf_append_binary_implication(s, first_index, a)) {
      s->callback_oom = true; s->terminal_error = true;
      return -1;
    }
    if (!cf_append_binary_implication(s, (size_t)cf_literal_index_of(-second), b)) {
      s->watch_lists[first_index].binary.size--;
      s->callback_oom = true; s->terminal_error = true;
      return -1;
    }
  } else if (attach_watches && n >= 3) {
    int32_t first = literals[0], second = literals[1];
    size_t first_index = (size_t)cf_literal_index_of(-first);
    CfWatcher a; a.ref = offset; a.blocker = second;
    CfWatcher b; b.ref = offset; b.blocker = first;
    if (!cf_append_watcher(s, first_index, a)) {
      s->callback_oom = true; s->terminal_error = true;
      return -1;
    }
    if (!cf_append_watcher(s, (size_t)cf_literal_index_of(-second), b)) {
      s->watch_lists[first_index].clauses.size--;
      s->callback_oom = true; s->terminal_error = true;
      return -1;
    }
  }
  CfClause clause;
  memset(&clause, 0, sizeof(clause));
  clause.offset = offset;
  clause.size = (uint32_t)n;
  clause.learned = learned;
  clause.lbd = lbd;
  clause.tier = lbd <= 2 ? CF_TIER_CORE : (lbd <= 6 ? CF_TIER_ACTIVE : CF_TIER_DISPOSABLE);
  clause.recent_activity = 0.0;
  s->arena[s->arena_len] = id;
  s->arena[s->arena_len + 1] = (int32_t)n;
  s->arena[s->arena_len + 2] = 2;
  s->arena[s->arena_len + 3] = 0;
  memcpy(s->arena + s->arena_len + CF_CLAUSE_HEADER, literals, n * sizeof(int32_t));
  {
    /* Transactional publish (item 8): remember the pending flag so a
     * subocc append failure below can fully roll back -- occurrence
     * counts appended so far, both watch appends, the pending flag,
     * and the arena/descriptor publish -- leaving no partially
     * visible clause (scope metadata is computed only after the
     * appends succeed, so it needs no rollback). The sticky terminal
     * error is still set by the failing append/grow. Success-path
     * append order (per literal position, synsat.cpp:791-795) and all
     * counters are unchanged. */
    bool saved_pending = s->binary_implication_simplification_pending;
    s->arena_len += CF_CLAUSE_HEADER + n;
    s->clauses[s->clauses_len++] = clause;
    if (!learned) s->binary_implication_simplification_pending = true;
    if (s->clause_subsumption) {
      size_t appended = 0;
      bool append_failed = false;
      for (size_t pos = 0; pos < n; pos++) {
        if (!cf_subocc_append(s, literals[pos], id)) {
          append_failed = true;
          break;
        }
        appended++;
      }
      if (append_failed) {
        for (size_t pos = 0; pos < appended; pos++) {
          int32_t idx32 = cf_literal_index_of(literals[pos]);
          if (idx32 >= 0 && (size_t)idx32 < s->subocc_len)
            s->subocc_counts[(size_t)idx32]--;
        }
        if (attach_watches && n == 2) {
          s->watch_lists[(size_t)cf_literal_index_of(-literals[0])].binary.size--;
          s->watch_lists[(size_t)cf_literal_index_of(-literals[1])].binary.size--;
        } else if (attach_watches && n >= 3) {
          s->watch_lists[(size_t)cf_literal_index_of(-literals[0])].clauses.size--;
          s->watch_lists[(size_t)cf_literal_index_of(-literals[1])].clauses.size--;
        }
        s->binary_implication_simplification_pending = saved_pending;
        s->clauses_len--;
        s->arena_len -= CF_CLAUSE_HEADER + n;
        return -1;
      }
    }
  }
  /* P2 CSR occurrence append hook (synsat.cpp:663-679): gated on a
   * built inprocess cache; segment overflow or >1/4 growth since the
   * build invalidates (never read while invalid). Placed after the
   * transactional publish above so a rolled-back attach appends
   * nothing. */
  if (s->occ_cache_valid) {
    for (size_t pos = 0; pos < n; pos++) {
      int32_t occ_index = cf_literal_index_of(literals[pos]);
      if (occ_index < 0 || (size_t)occ_index >= s->occ_counts.len ||
          s->occ_counts.data[occ_index] >= s->occ_caps.data[occ_index]) {
        s->occ_cache_valid = false;
        break;
      }
      s->occ_entries.data[s->occ_offsets.data[occ_index] + s->occ_counts.data[occ_index]++] = id;
      if (++s->occ_appended_since_build > s->occ_entries.len / 4) {
        s->occ_cache_valid = false;
        break;
      }
    }
  }
  s->active_clause_count++;
  if (learned) {
    s->stats.learned++;
    if (n > 2) s->live_long_learned.data[s->live_long_learned.len++] = id;
    s->learned_since_reduce++;
    /* Poison accounting (synsat.cpp set_proof_enabled guard): a
     * derived clause learned while neither proof was recording can
     * never be re-enabled into a complete DRUP log. In cdcl this
     * counter lives in add_derived_clause (inprocess); cfull's only
     * derived-clause entry point is this attach, and the learned-count
     * mismatch in the guard covers the same cases -- both fire. */
    if (!s->proof_enabled && !s->lrup_enabled) s->unlogged_derived++;
    if (s->proof_enabled) {
      /* Slot reserved pre-publish; the fill is a memcpy. The C++
       * timer also covers its allocation; timing the fill here keeps
       * proof_record_ns populated without a second clock pair. */
      CfTimer ptiming = cf_timer_begin(&s->stats.proof_record_ns, s->proof_timing);
      cf_drup_fill_slot(s, literals, n, false);
      cf_timer_end(&ptiming);
    }
  }
  if (s->lrup_enabled) s->lrup_refs.data[s->lrup_refs.len++] = proof_ref;
  if (s->reduce_policy == CF_RED_SCOPE) {
    s->scope_meta_len = s->clauses_len;
    cf_compute_clause_metadata(s, id);
  }
  return id;
}

int32_t cf_amo_reason(CfSolver* s, int32_t first_variable, int32_t second_variable) {
  (void)s; (void)first_variable; (void)second_variable;
  return -1; /* unreachable stub Phase 1 */
}

/* ---------- normalize / add_clause ---------- */
static int cf_cmp_lit_var(const void* a, const void* b) {
  int32_t x = *(const int32_t*)a, y = *(const int32_t*)b;
  int64_t xv = cf_abs64(x), yv = cf_abs64(y);
  if (xv != yv) return xv < yv ? -1 : 1;
  return x < y ? -1 : x > y ? 1 : 0;
}
static bool cf_normalize_clause_inplace(CfIntVec* v) {
  size_t write = 0;
  /* zeros already removed by caller for >8 path via compaction below */
  for (size_t read = 0; read < v->len; read++) {
    int32_t lit = v->data[read];
    if (write != 0 && v->data[write - 1] == lit) continue;
    if (write != 0 && v->data[write - 1] == -lit) return false;
    v->data[write++] = lit;
  }
  v->len = write;
  return true;
}
/* Returns 1 ok, 0 tautology, -1 OOM. out is reused scratch. */
static int cf_normalize_input(const int32_t* input, size_t n, CfIntVec* out) {
  if (n > 8) {
    out->len = 0;
    for (size_t i = 0; i < n; i++)
      if (!CfIntVec_push(out, input[i])) return -1;
    /* remove zeros, sort, dedup (normalize_clause semantics) */
    size_t w = 0;
    for (size_t r = 0; r < out->len; r++) if (out->data[r] != 0) out->data[w++] = out->data[r];
    out->len = w;
    if (out->len > 1) qsort(out->data, out->len, sizeof(int32_t), cf_cmp_lit_var);
    return cf_normalize_clause_inplace(out) ? 1 : 0;
  }
  out->len = 0;
  for (size_t i = 0; i < n; i++) {
    int32_t lit = input[i];
    if (lit == 0) continue;
    int64_t variable = cf_abs64(lit);
    if (out->len == 0 || cf_abs64(out->data[out->len - 1]) < variable) {
      if (!CfIntVec_push(out, lit)) return -1;
      continue;
    }
    size_t pos = out->len;
    while (pos && cf_abs64(out->data[pos - 1]) > variable) --pos;
    if (pos && cf_abs64(out->data[pos - 1]) == variable) {
      if (out->data[pos - 1] != lit) return 0;
      continue;
    }
    if (!CfIntVec_push(out, lit)) return -1;
    for (size_t j = out->len - 1; j > pos; --j) out->data[j] = out->data[j - 1];
    out->data[pos] = lit;
  }
  return 1;
}
static void cf_mark_variable_referenced(CfSolver* s, int32_t variable /*1-based*/) {
  size_t index = (size_t)(variable - 1);
  bool was_inactive = s->variable_active.data[index] == CF_VAR_INACTIVE;
  s->variable_active.data[index] = CF_VAR_REFERENCED;
  if (was_inactive) {
    if (!cf_add_heap_entry(s, variable - 1)) { s->callback_oom = true; s->terminal_error = true; }
    cf_vmtf_note_unassigned(s, variable - 1);
  }
}

/* ---------- LRUP recording (synsat.cpp:1560-1815) ---------- */
/* normalize_clause (synsat.cpp:112-131): strip zeros, sort by
 * (abs, lit), dedup adjacent; false on a tautology (adjacent
 * opposites). In place; allocation-free (qsort only). */
static bool cf_normalize_clause_vec(CfIntVec* v) {
  size_t write = 0;
  for (size_t read = 0; read < v->len; read++)
    if (v->data[read] != 0) v->data[write++] = v->data[read];
  v->len = write;
  if (v->len > 1) qsort(v->data, v->len, sizeof(int32_t), cf_cmp_lit_var);
  return cf_normalize_clause_inplace(v);
}
static bool cf_lrup_ref_at(CfSolver* s, int32_t clause_id, int64_t* out_ref) {
  if (clause_id < 0 || (size_t)clause_id >= s->lrup_refs.len) {
    cf_proof_fail(s);
    return false;
  }
  *out_ref = s->lrup_refs.data[clause_id];
  return true;
}
static CfLrupLog* cf_log_of(CfSolver* s) { return (CfLrupLog*)s->lrup_log; }

/* The unit clause of a root-level assignment, derived on first use
 * (synsat.cpp:1621-1666 root_unit_reference). Reasons point to earlier
 * root assignments, so the explicit post-order stack logs each unit
 * after the units it cites. */
static bool cf_root_unit_reference(CfSolver* s, int32_t variable /*0-based*/,
                                   int64_t* out_ref) {
  if (s->root_unit_refs.len < s->info_len &&
      !cf_i64vec_resize(&s->root_unit_refs, s->info_len)) {
    cf_proof_fail(s);
    return false;
  }
  if (variable < 0 || (size_t)variable >= s->root_unit_refs.len) {
    cf_proof_fail(s);
    return false;
  }
  if (s->root_unit_refs.data[variable] != 0) {
    *out_ref = s->root_unit_refs.data[variable];
    return true;
  }
  CfIntVec* stack = &s->root_unit_stack;
  stack->len = 0;
  if (!CfIntVec_push(stack, variable)) { cf_proof_fail(s); return false; }
  while (stack->len > 0) {
    int32_t current = stack->data[stack->len - 1];
    if (current < 0 || (size_t)current >= s->root_unit_refs.len) {
      cf_proof_fail(s);
      return false;
    }
    size_t index = (size_t)current;
    if (s->root_unit_refs.data[index] != 0) {
      stack->len--;
      continue;
    }
    int32_t reason = s->info[index].reason;
    if (reason < 0 || s->info[index].level != 0 ||
        cf_variable_value(s, current) == 0) {
      cf_proof_fail(s); /* "LRUP root unit has no root reason" */
      return false;
    }
    uint32_t rsize = cf_clause_size(s, reason);
    if (rsize == 1) {
      int64_t ref = 0;
      if (!cf_lrup_ref_at(s, reason, &ref)) return false;
      s->root_unit_refs.data[index] = ref;
      stack->len--;
      continue;
    }
    bool ready = true;
    for (uint32_t q = 0; q < rsize; q++) {
      int32_t dep = cf_abs_lit(cf_clause_lit(s, reason, q)) - 1;
      if (dep != current &&
          (dep < 0 || (size_t)dep >= s->root_unit_refs.len ||
           s->root_unit_refs.data[dep] == 0)) {
        if (dep < 0 || (size_t)dep >= s->root_unit_refs.len ||
            !CfIntVec_push(stack, dep)) {
          cf_proof_fail(s);
          return false;
        }
        ready = false;
      }
    }
    if (!ready) continue;
    stack->len--;
    CfI64Vec* hints = &s->root_unit_hints;
    hints->len = 0;
    for (uint32_t q = 0; q < rsize; q++) {
      int32_t dep = cf_abs_lit(cf_clause_lit(s, reason, q)) - 1;
      if (dep == current) continue;
      if (!CfI64Vec_push(hints, s->root_unit_refs.data[dep])) {
        cf_proof_fail(s);
        return false;
      }
    }
    int64_t reason_ref = 0;
    if (!cf_lrup_ref_at(s, reason, &reason_ref)) return false;
    if (!CfI64Vec_push(hints, reason_ref)) { cf_proof_fail(s); return false; }
    int32_t unit = cf_variable_value(s, current) > 0 ? current + 1 : -(current + 1);
    if (!cf_lrup_log_add(cf_log_of(s), &unit, 1, hints->data, hints->len)) {
      cf_proof_fail(s);
      return false;
    }
    s->root_unit_refs.data[index] = -++s->lrup_additions;
  }
  *out_ref = s->root_unit_refs.data[variable];
  return true;
}

/* record_lrup (synsat.cpp:1560-1614): negating `lemma` fixes its
 * variables to their trail values; walk backwards from the falsified
 * clause, emitting each other variable's reason after its
 * dependencies (explicit stack, negative entries are emit markers),
 * then the conflict reference last. Returns the new addition's
 * reference (-(++lrup_additions)) in *out_ref. `falsified` may view
 * the arena: its absolute values are copied to the stack before any
 * walk reads clause literals. */
static bool cf_record_lrup(CfSolver* s, const int32_t* lemma, size_t n_lemma,
                           const int32_t* falsified, size_t n_falsified,
                           int64_t conflict_ref, bool learned, int64_t* out_ref) {
  CfTimer timing = cf_timer_begin(&s->stats.proof_record_ns, s->proof_timing);
  bool ok = false;
  if (s->lrup_seen.len < (size_t)s->variable_count &&
      !cf_u32vec_resize(&s->lrup_seen, (size_t)s->variable_count)) {
    cf_proof_fail(s);
    goto done;
  }
  if (++s->lrup_stamp == 0) {
    if (s->lrup_seen.len > 0)
      memset(s->lrup_seen.data, 0, s->lrup_seen.len * sizeof(uint32_t));
    s->lrup_stamp = 1;
  }
  uint32_t stamp = s->lrup_stamp;
  for (size_t i = 0; i < n_lemma; i++) {
    int32_t var = cf_abs_lit(lemma[i]) - 1;
    if (var < 0 || (size_t)var >= s->lrup_seen.len) { cf_proof_fail(s); goto done; }
    s->lrup_seen.data[var] = stamp;
  }
  CfI64Vec* hints = &s->lrup_hint_scratch;
  hints->len = 0;
  CfIntVec* stack = &s->lrup_stack;
  stack->len = 0;
  if (learned) {
    /* Binary minimization removals (recorded by strengthen): reverse
     * order makes each binary hint unit, as in cdcl. */
    for (size_t i = s->lrup_binary_lits.len; i > 0; i--) {
      int32_t lit = s->lrup_binary_lits.data[i - 1];
      int32_t reason = s->lrup_binary_reasons.data[i - 1];
      int32_t var = cf_abs_lit(lit) - 1;
      if (var < 0 || (size_t)var >= s->lrup_seen.len) { cf_proof_fail(s); goto done; }
      s->lrup_seen.data[var] = stamp;
      int64_t ref = 0;
      if (!cf_lrup_ref_at(s, reason, &ref)) goto done;
      if (!CfI64Vec_push(hints, ref)) { cf_proof_fail(s); goto done; }
    }
  }
  for (size_t i = 0; i < n_falsified; i++) {
    if (!CfIntVec_push(stack, cf_abs_lit(falsified[i]))) {
      cf_proof_fail(s);
      goto done;
    }
  }
  while (stack->len > 0) {
    int32_t entry = stack->data[--stack->len];
    int32_t variable = cf_abs_lit(entry) - 1;
    if (variable < 0 || variable >= s->variable_count ||
        (size_t)variable >= s->info_len) {
      cf_proof_fail(s);
      goto done;
    }
    int32_t reason = s->info[variable].reason;
    if (entry < 0) {
      int64_t ref = 0;
      if (!cf_lrup_ref_at(s, reason, &ref)) goto done;
      if (!CfI64Vec_push(hints, ref)) { cf_proof_fail(s); goto done; }
      continue;
    }
    if (s->lrup_seen.data[variable] == stamp) continue;
    s->lrup_seen.data[variable] = stamp;
    if (s->info[variable].level == 0) {
      int64_t ref = 0;
      if (!cf_root_unit_reference(s, variable, &ref)) goto done;
      if (!CfI64Vec_push(hints, ref)) { cf_proof_fail(s); goto done; }
      continue;
    }
    if (reason < 0) { cf_proof_fail(s); goto done; } /* unexplained decision */
    if (!CfIntVec_push(stack, -entry)) { cf_proof_fail(s); goto done; }
    uint32_t rsize = cf_clause_size(s, reason);
    for (uint32_t q = 0; q < rsize; q++) {
      int32_t dep = cf_abs_lit(cf_clause_lit(s, reason, q));
      if (dep != entry && !CfIntVec_push(stack, dep)) {
        cf_proof_fail(s);
        goto done;
      }
    }
  }
  if (!CfI64Vec_push(hints, conflict_ref)) { cf_proof_fail(s); goto done; }
  if (!cf_lrup_log_add(cf_log_of(s), lemma, n_lemma, hints->data, hints->len)) {
    cf_proof_fail(s);
    goto done;
  }
  *out_ref = -++s->lrup_additions;
  ok = true;
done:
  cf_timer_end(&timing);
  return ok;
}

static bool cf_record_lrup_deletion(CfSolver* s, int32_t clause_id) {
  CfTimer timing = cf_timer_begin(&s->stats.proof_record_ns, s->proof_timing);
  int64_t ref = 0;
  bool ok = cf_lrup_ref_at(s, clause_id, &ref) &&
            cf_lrup_log_add_deletion(cf_log_of(s), ref);
  if (!ok) cf_proof_fail(s);
  cf_timer_end(&timing);
  return ok;
}

/* record_lrup_conflict (synsat.cpp:1668-1698): log the clause negating
 * the assumption core (proved against the live trail), then weaken it
 * to the full negated-assumptions exclusion when they differ. With no
 * assumptions (or a root conflict) the proved clause is empty and the
 * solver becomes inconsistent. */
static bool cf_record_lrup_conflict(CfSolver* s, int32_t clause_id,
                                    const int32_t* assumptions, size_t n_assumptions) {
  CfIntVec exclusion = {0};
  CfIntVec core = {0};
  bool ok = false;
  for (size_t i = 0; i < n_assumptions; i++) {
    if (!CfIntVec_push(&exclusion, assumptions[i])) { cf_proof_fail(s); goto done; }
  }
  if (!cf_normalize_clause_vec(&exclusion)) {
    /* Tautological exclusion: its negation contradicts itself. */
    CfTimer timing = cf_timer_begin(&s->stats.proof_record_ns, s->proof_timing);
    exclusion.len = 0;
    for (size_t i = 0; i < n_assumptions; i++) {
      if (assumptions[i] != 0 &&
          !CfIntVec_push(&exclusion, -assumptions[i])) {
        cf_timer_end(&timing);
        cf_proof_fail(s);
        goto done;
      }
    }
    if (!cf_lrup_log_add(cf_log_of(s), exclusion.data, exclusion.len, NULL, 0)) {
      cf_timer_end(&timing);
      cf_proof_fail(s);
      goto done;
    }
    cf_timer_end(&timing);
    s->lrup_additions++;
    s->last_core_reference = 0;
    ok = true;
    goto done;
  }
  for (size_t i = 0; i < exclusion.len; i++) exclusion.data[i] = -exclusion.data[i];
  if (clause_id < 0) { cf_proof_fail(s); goto done; }
  if (n_assumptions > 0) {
    for (size_t i = 0; i < s->assumption_core.len; i++) {
      if (!CfIntVec_push(&core, s->assumption_core.data[i])) {
        cf_proof_fail(s);
        goto done;
      }
    }
  }
  if (!cf_normalize_clause_vec(&core)) { cf_proof_fail(s); goto done; }
  for (size_t i = 0; i < core.len; i++) core.data[i] = -core.data[i];
  {
    int64_t conflict_ref = 0;
    int64_t proved = 0;
    if (!cf_lrup_ref_at(s, clause_id, &conflict_ref)) goto done;
    const int32_t* cspan = s->arena + s->clauses[clause_id].offset;
    uint32_t csize = cf_clause_size(s, clause_id);
    if (!cf_record_lrup(s, core.data, core.len, cspan, csize, conflict_ref,
                        false, &proved))
      goto done;
    s->last_core_reference = proved;
    if (core.len == 0) {
      s->consistent = false;
    } else if (exclusion.len != core.len ||
               (core.len > 0 &&
                memcmp(exclusion.data, core.data, core.len * sizeof(int32_t)) != 0)) {
      CfTimer timing = cf_timer_begin(&s->stats.proof_record_ns, s->proof_timing);
      int64_t hint = proved;
      bool added = cf_lrup_log_add(cf_log_of(s), exclusion.data, exclusion.len,
                                   &hint, 1);
      cf_timer_end(&timing);
      if (!added) { cf_proof_fail(s); goto done; }
      s->lrup_additions++;
    }
  }
  ok = true;
done:
  CfIntVec_free(&exclusion);
  CfIntVec_free(&core);
  return ok;
}

int cf_add_clause(CfSolver* s, const int32_t* input, size_t n) {
  int32_t largest = 0;
  for (size_t i = 0; i < n; i++) {
    int32_t lit = input[i];
    if (lit < -CF_KMAX_VARIABLE || lit > CF_KMAX_VARIABLE) return -1;
    int32_t av = cf_abs_lit(lit);
    if (av > largest) largest = av;
  }
  /* Eliminated variables must not recur (synsat.cpp:874-875,
   * check_not_eliminated throws logic_error): refused before any
   * growth, with the invalid-literal return code. */
  if (s->extension_starts.len > 0) {
    for (size_t i = 0; i < n; i++)
      if (cf_ip_var_eliminated(s, cf_abs_lit(input[i]))) return -1;
  }
  if (s->consistent && !cf_ensure_variable_bool(s, largest, true)) return -2;
  s->input_clause_count++;
  if (!s->consistent) return 0;
  CfIntVec* literals = &s->add_clause_scratch;
  int norm = cf_normalize_input(input, n, literals);
  if (norm < 0) { s->callback_oom = true; s->terminal_error = true; return -2; }
  if (norm == 0) return 1; /* tautology; variables stay ensured */
  /* LRUP root simplification bookkeeping (synsat.cpp:883-915): the
   * input reference is this clause's ordinal; root-false literals are
   * remembered so a shortened remainder can be logged against the
   * full input clause. The scratch reset is allocation-free and the
   * pushes are LRUP-guarded, so recording-off adds pay one len store. */
  int64_t proof_ref = (int64_t)s->input_clause_count;
  CfIntVec* root_false = &s->root_false_scratch;
  root_false->len = 0;
  if (s->trail_len > 0 && cf_decision_level(s) == 0) {
    size_t write = 0;
    for (size_t read = 0; read < literals->len; read++) {
      int32_t lit = literals->data[read];
      int value = (int)s->values[lit];
      if (value > 0) return 1;
      if (value == 0) literals->data[write++] = lit;
      else if (s->lrup_enabled && !CfIntVec_push(root_false, lit)) {
        cf_proof_fail(s);
        return -2;
      }
    }
    literals->len = write;
  }
  if (literals->len == 0) {
    if (s->lrup_enabled &&
        !cf_record_lrup(s, literals->data, 0, root_false->data, root_false->len,
                        proof_ref, false, &proof_ref))
      return -2;
    s->consistent = false;
    return 0;
  }
  if (s->clause_subsumption && cf_subsumed_by_existing(s, literals->data, literals->len)) {
    s->stats.subsumed_clauses++;
    return 1;
  }
  if (root_false->len > 0 &&
      !cf_record_lrup(s, literals->data, literals->len, root_false->data,
                      root_false->len, proof_ref, false, &proof_ref))
    return -2;
  for (size_t i = 0; i < literals->len; i++)
    cf_mark_variable_referenced(s, cf_abs_lit(literals->data[i]));
  int32_t id = cf_attach_clause(s, literals->data, literals->len, false, 0, true,
                                proof_ref);
  if (id < 0) return -2;
  if (cf_clause_size(s, id) == 1 && !cf_enqueue(s, cf_clause_lit(s, id, 0), id)) {
    if (s->terminal_error || s->callback_oom) return -2;
    if (s->lrup_enabled && !cf_record_lrup_conflict(s, id, NULL, 0)) return -2;
    s->consistent = false;
    return 0;
  }
  return 1;
}

/* ---------- LRUP weakening / clause import (synsat.cpp:1734-1810) ---------- */
CfStatus cf_add_lrup_weakening(CfSolver* s, const int32_t* clause, size_t n,
                               int64_t from) {
  if (s == NULL) return CF_INVALID;
  if (!s->lrup_enabled || s->lrup_log == NULL)
    return CF_INVALID; /* "LRUP weakening needs LRUP proof logging" */
  if (from >= 0 || from < -s->lrup_additions)
    return CF_INVALID; /* "must refer to an earlier proof addition" */
  if (n > 0 && clause == NULL) return CF_INVALID;
  for (size_t i = 0; i < n; i++)
    if (clause[i] == 0) return CF_INVALID; /* zero literal in LRUP step */
  uint64_t target = (uint64_t)(-from);
  uint64_t addition = 0;
  bool found = false;
  CfLrupLogIter iter;
  cf_lrup_log_iter_init(&iter, cf_log_of(s));
  CfLrupStep step;
  bool bad_subset = false;
  while (cf_lrup_log_iter_next(&iter, &step)) {
    if (step.deletion != 0) continue;
    if (++addition != target) continue;
    found = true;
    for (size_t i = 0; i < step.n_literals && !bad_subset; i++) {
      bool present = false;
      for (size_t j = 0; j < n; j++)
        if (clause[j] == step.literals[i]) { present = true; break; }
      if (!present) bad_subset = true;
    }
    break;
  }
  bool iter_error = iter.error;
  cf_lrup_log_iter_free(&iter);
  if (iter_error || !found) return CF_INVALID;
  if (bad_subset) return CF_INVALID; /* "does not contain the referenced
                                        clause's literals" */
  if (!cf_lrup_log_add(cf_log_of(s), clause, n, &from, 1)) {
    cf_proof_fail(s);
    return CF_OOM;
  }
  s->lrup_additions++;
  return CF_OK;
}

CfStatus cf_import_clause(CfSolver* s, const int32_t* input, size_t n,
                          uint64_t* out_addition) {
  if (out_addition != NULL) *out_addition = 0;
  if (s == NULL) return CF_INVALID;
  if (s->proof_enabled) return CF_INVALID; /* "not supported with DRUP" */
  if (cf_decision_level(s) != 0) return CF_INVALID;
  if (n > 0 && input == NULL) return CF_INVALID;
  int32_t largest = 0;
  for (size_t i = 0; i < n; i++) {
    int32_t lit = input[i];
    if (lit == 0 || lit < -CF_KMAX_VARIABLE || lit > CF_KMAX_VARIABLE)
      return CF_INVALID;
    int32_t av = cf_abs_lit(lit);
    if (av > largest) largest = av;
  }
  if (!s->consistent) return CF_OK;
  /* synsat.cpp:1744-1745: eliminated variables must not recur. */
  if (s->extension_starts.len > 0) {
    for (size_t i = 0; i < n; i++)
      if (cf_ip_var_eliminated(s, cf_abs_lit(input[i]))) return CF_INVALID;
  }
  if (!cf_ensure_variable_bool(s, largest, true)) return CF_OOM;
  CfIntVec* literals = &s->add_clause_scratch;
  int norm = cf_normalize_input(input, n, literals);
  if (norm < 0) { cf_proof_fail(s); return CF_OOM; }
  if (norm == 0 || literals->len == 0) return CF_OK;
  s->stats.imported_clauses++;
  uint64_t addition = 0;
  int64_t proof_ref = 0;
  if (s->lrup_enabled) {
    if (!cf_lrup_log_add(cf_log_of(s), literals->data, literals->len, NULL, 0)) {
      cf_proof_fail(s);
      return CF_OOM;
    }
    proof_ref = -++s->lrup_additions;
    addition = (uint64_t)(-proof_ref);
    if (out_addition != NULL) *out_addition = addition;
  }
  CfIntVec* root_false = &s->root_false_scratch;
  root_false->len = 0;
  size_t write = 0;
  for (size_t read = 0; read < literals->len; read++) {
    int32_t lit = literals->data[read];
    int value = cf_lit_value(s, lit);
    if (value > 0) return CF_OK;
    if (value == 0) literals->data[write++] = lit;
    else if (s->lrup_enabled && !CfIntVec_push(root_false, lit)) {
      cf_proof_fail(s);
      return CF_OOM;
    }
  }
  literals->len = write;
  if (literals->len == 0) {
    if (s->lrup_enabled &&
        !cf_record_lrup(s, literals->data, 0, root_false->data, root_false->len,
                        proof_ref, false, &proof_ref))
      return CF_OOM;
    s->consistent = false;
    return CF_OK;
  }
  if (s->clause_subsumption &&
      cf_subsumed_by_existing(s, literals->data, literals->len))
    return CF_OK;
  if (root_false->len > 0 &&
      !cf_record_lrup(s, literals->data, literals->len, root_false->data,
                      root_false->len, proof_ref, false, &proof_ref))
    return CF_OOM;
  for (size_t i = 0; i < literals->len; i++)
    cf_mark_variable_referenced(s, cf_abs_lit(literals->data[i]));
  /* Attached like a learned clause of LBD 2 (the core tier). */
  int32_t id = cf_attach_clause(s, literals->data, literals->len, true, 2, true,
                                proof_ref);
  if (id < 0) return CF_OOM;
  if (cf_clause_size(s, id) == 1 && !cf_enqueue(s, cf_clause_lit(s, id, 0), id)) {
    if (s->terminal_error || s->callback_oom) return CF_OOM;
    if (s->lrup_enabled && !cf_record_lrup_conflict(s, id, NULL, 0))
      return CF_OOM;
    s->consistent = false;
  }
  return CF_OK;
}

/* ---------- luby ---------- */
static uint64_t cf_luby_value(uint64_t index) {
  if (index == 0) return 1;
  for (;;) {
    uint64_t size = 1;
    while (size <= index) {
      if (size > UINT64_MAX / 2) return 1;
      size <<= 1;
    }
    if (index == size - 1) return size >> 1;
    index = index - (size >> 1) + 1;
  }
}

/* ---------- diag ---------- */
static void cf_diag_flush(CfSolver* s) {
  if (!s->diag_timing_active) return;
  uint64_t now = cf_now_ns();
  uint64_t elapsed = now > s->diag_segment_start_ns ? now - s->diag_segment_start_ns : 0;
  uint64_t dconf = s->stats.conflicts >= s->diag_segment_conflicts
                       ? s->stats.conflicts - s->diag_segment_conflicts : 0;
  uint64_t dprops = s->stats.propagations >= s->diag_segment_propagations
                        ? s->stats.propagations - s->diag_segment_propagations : 0;
  if (s->stable) {
    s->stats.stable_mode_ns += elapsed;
    s->stats.stable_mode_conflicts += dconf;
    s->stats.stable_mode_propagations += dprops;
  } else {
    s->stats.focused_mode_ns += elapsed;
    s->stats.focused_mode_conflicts += dconf;
    s->stats.focused_mode_propagations += dprops;
  }
  s->diag_segment_start_ns = now;
  s->diag_segment_conflicts = s->stats.conflicts;
  s->diag_segment_propagations = s->stats.propagations;
}
static void cf_diag_finalize_excursion(CfSolver* s) {
  if (!s->diag_excursion_pending) return;
  if (s->diag_excursion_conflicts == 1) s->stats.sc_decisions++;
  else if (s->diag_excursion_conflicts >= 2) s->stats.mc_decisions++;
  else s->stats.clean_decisions++;
  s->diag_excursion_pending = false;
  s->diag_excursion_conflicts = 0;
}

/* ---------- mode switching / rephase (legacy) ---------- */
static void cf_update_target_phases(CfSolver* s) {
  int level = cf_decision_level(s);
  if (level == 0) return;
  size_t consistent = (size_t)s->trail_limits[level - 1];
  bool target = s->stable && consistent > s->target_assigned;
  /* Kissat snapshots best in stable mode only (synsat.cpp:2413). */
  bool best = (!s->rephase_kissat || s->stable) && consistent > s->best_assigned;
  if (!target && !best) return;
  for (size_t i = 0; i < consistent; i++) {
    int32_t lit = s->trail[i];
    int8_t phase = lit > 0 ? 1 : -1;
    size_t variable = (size_t)(cf_abs_lit(lit) - 1);
    if (target) s->target_phase.data[variable] = phase;
    if (best) s->best_phase.data[variable] = phase;
  }
  if (target) s->target_assigned = consistent;
  if (best) s->best_assigned = consistent;
}
/* Bounded walking local search for a Kissat 'W' rephase slot:
 * transliteration of Solver::walking_rephase (synsat.cpp:2436-2573).
 * Greedily flips variables of the saved assignment to reduce unsatisfied
 * irredundant clauses (deduped per clause, tautologies dropped); the
 * saved phases are overwritten only on strict improvement. Deterministic;
 * touches phases and walk counters only. Cold allocations fail terminal
 * (the C++ path throws bad_alloc there). */
static void cf_walking_rephase(CfSolver* s, uint64_t interval) {
  size_t vars = (size_t)s->variable_count;
  if (vars == 0 || s->saved_phase.len < vars || s->clauses_len == 0) return;
  size_t nlits = 2 * vars;
  int32_t* uni_lits = NULL;
  size_t uni_lits_len = 0, uni_lits_cap = 0;
  int32_t* uni_off = NULL;
  size_t uni_off_cap = 0;
  int32_t* uni_cnt = NULL;
  size_t uni_cnt_cap = 0;
  size_t uni_len = 0;
  uint32_t* lit_seen = (uint32_t*)cfp_calloc(nlits, sizeof(uint32_t));
  int8_t* var_sign = (int8_t*)cfp_calloc(vars, sizeof(int8_t));
  int32_t* touched = (int32_t*)cfp_malloc(vars * sizeof(int32_t));
  int32_t* norm = (int32_t*)cfp_malloc(vars * sizeof(int32_t));
  size_t* occ_off = NULL;
  size_t* occ_cur = NULL;
  int32_t* occ_entries = NULL;
  int32_t* sat_count = NULL;
  int32_t* unsat_list = NULL;
  int32_t* unsat_pos = NULL;
  int8_t* assign = NULL;
  uint32_t* cand_seen = NULL;
  int32_t* candidates = NULL;
  bool oom = (lit_seen == NULL || var_sign == NULL || touched == NULL || norm == NULL);
  uint32_t stamp = 0;
  for (size_t id = 0; id < s->clauses_len && !oom; id++) {
    const CfClause* clause = &s->clauses[id];
    if (clause->learned || clause->deleted || clause->native_reason || clause->size == 0)
      continue;
    if (++stamp == 0) {
      memset(lit_seen, 0, nlits * sizeof(uint32_t));
      stamp = 1;
    }
    size_t touched_len = 0, norm_len = 0;
    bool tautology = false;
    const int32_t* lits = s->arena + clause->offset;
    for (uint32_t i = 0; i < clause->size; i++) {
      int32_t literal = lits[i];
      size_t variable = (size_t)(cf_abs_lit(literal) - 1);
      int8_t sign = literal > 0 ? 1 : -1;
      if (var_sign[variable] == (int8_t)-sign) { tautology = true; break; }
      size_t index = (size_t)cf_literal_index_of(literal);
      if (lit_seen[index] == stamp) continue;
      if (var_sign[variable] == 0) touched[touched_len++] = (int32_t)variable;
      var_sign[variable] = sign;
      lit_seen[index] = stamp;
      norm[norm_len++] = literal;
    }
    for (size_t t = 0; t < touched_len; t++) var_sign[(size_t)touched[t]] = 0;
    if (!tautology && norm_len > 0) {
      if (uni_lits_len + norm_len > (size_t)INT32_MAX) { oom = true; break; }
      void* next_lits = cf_grow_bytes(uni_lits, &uni_lits_cap,
                                      uni_lits_len + norm_len, sizeof(int32_t));
      void* next_off = cf_grow_bytes(uni_off, &uni_off_cap, uni_len + 1, sizeof(int32_t));
      void* next_cnt = cf_grow_bytes(uni_cnt, &uni_cnt_cap, uni_len + 1, sizeof(int32_t));
      if (next_lits == NULL || next_off == NULL || next_cnt == NULL) { oom = true; break; }
      uni_lits = (int32_t*)next_lits;
      uni_off = (int32_t*)next_off;
      uni_cnt = (int32_t*)next_cnt;
      uni_off[uni_len] = (int32_t)uni_lits_len;
      uni_cnt[uni_len] = (int32_t)norm_len;
      uni_len++;
      memcpy(uni_lits + uni_lits_len, norm, norm_len * sizeof(int32_t));
      uni_lits_len += norm_len;
    }
  }
  if (oom) {
    s->callback_oom = true;
    s->terminal_error = true;
    goto walk_done;
  }
  if (uni_len == 0 || uni_len > 0x7FFFFFFFu) goto walk_done;
  occ_off = (size_t*)cfp_calloc(nlits + 1, sizeof(size_t));
  occ_cur = (size_t*)cfp_malloc((nlits ? nlits : 1) * sizeof(size_t));
  occ_entries = (int32_t*)cfp_malloc((uni_lits_len ? uni_lits_len : 1) * sizeof(int32_t));
  sat_count = (int32_t*)cfp_malloc(uni_len * sizeof(int32_t));
  unsat_list = (int32_t*)cfp_malloc(uni_len * sizeof(int32_t));
  unsat_pos = (int32_t*)cfp_malloc(uni_len * sizeof(int32_t));
  assign = (int8_t*)cfp_malloc(vars * sizeof(int8_t));
  /* cand_seen/candidates are allocated AFTER the initial_unsat==0
   * early exit below, matching baseline order (synsat.cpp:2503-2508:
   * cand_seen/candidates are declared after the initial_unsat check).
   * Allocating them here made an injected alloc failure go terminal
   * where the baseline returns no-op. */
  if (occ_off == NULL || occ_cur == NULL || occ_entries == NULL || sat_count == NULL ||
      unsat_list == NULL || unsat_pos == NULL || assign == NULL) {
    s->callback_oom = true;
    s->terminal_error = true;
    goto walk_done;
  }
  for (size_t ci = 0; ci < uni_len; ci++) {
    const int32_t* ulits = uni_lits + uni_off[ci];
    for (int32_t k = 0; k < uni_cnt[ci]; k++)
      occ_off[(size_t)cf_literal_index_of(ulits[k]) + 1]++;
  }
  {
    size_t running = 0;
    for (size_t i = 0; i < nlits; i++) {
      size_t count = occ_off[i + 1];
      occ_off[i] = running;
      occ_cur[i] = running;
      running += count;
    }
    occ_off[nlits] = running;
  }
  for (size_t ci = 0; ci < uni_len; ci++) {
    const int32_t* ulits = uni_lits + uni_off[ci];
    for (int32_t k = 0; k < uni_cnt[ci]; k++)
      occ_entries[occ_cur[(size_t)cf_literal_index_of(ulits[k])]++] = (int32_t)ci;
  }
  memcpy(assign, s->saved_phase.data, vars * sizeof(int8_t));
  size_t unsat_len = 0;
  for (size_t ci = 0; ci < uni_len; ci++) {
    int32_t count = 0;
    const int32_t* ulits = uni_lits + uni_off[ci];
    for (int32_t k = 0; k < uni_cnt[ci]; k++) {
      int32_t literal = ulits[k];
      bool lit_true = (literal > 0) == (assign[(size_t)(cf_abs_lit(literal) - 1)] > 0);
      if (lit_true) ++count;
    }
    sat_count[ci] = count;
    unsat_pos[ci] = -1;
    if (count == 0) {
      unsat_pos[ci] = (int32_t)unsat_len;
      unsat_list[unsat_len++] = (int32_t)ci;
    }
  }
  {
    size_t initial_unsat = unsat_len;
    if (initial_unsat == 0) goto walk_done;
    cand_seen = (uint32_t*)cfp_calloc(vars, sizeof(uint32_t));
    candidates = (int32_t*)cfp_malloc(vars * sizeof(int32_t));
    if (cand_seen == NULL || candidates == NULL) {
      s->callback_oom = true;
      s->terminal_error = true;
      goto walk_done;
    }
    uint64_t budget = interval < 100000 ? interval : 100000;
    uint64_t flips = 0;
    uint32_t cand_stamp = 0;
    while (unsat_len > 0 && flips < budget) {
      size_t cand_len = 0;
      if (++cand_stamp == 0) {
        memset(cand_seen, 0, vars * sizeof(uint32_t));
        cand_stamp = 1;
      }
      for (size_t u = 0; u < unsat_len; u++) {
        int32_t ci = unsat_list[u];
        const int32_t* ulits = uni_lits + uni_off[ci];
        for (int32_t k = 0; k < uni_cnt[ci]; k++) {
          int variable = cf_abs_lit(ulits[k]) - 1;
          if (cand_seen[(size_t)variable] != cand_stamp) {
            cand_seen[(size_t)variable] = cand_stamp;
            candidates[cand_len++] = variable;
          }
        }
      }
      if (cand_len == 0) break;
      int best_variable = -1;
      long long best_delta = 0;
      for (size_t c = 0; c < cand_len; c++) {
        int variable = candidates[c];
        bool positive = assign[(size_t)variable] > 0;
        int32_t becomes_true = positive ? -(variable + 1) : variable + 1;
        int32_t becomes_false = positive ? variable + 1 : -(variable + 1);
        long long delta = 0;
        size_t bt = (size_t)cf_literal_index_of(becomes_true);
        for (size_t o = occ_off[bt]; o < occ_off[bt + 1]; o++)
          if (sat_count[occ_entries[o]] == 0) --delta;
        size_t bf = (size_t)cf_literal_index_of(becomes_false);
        for (size_t o = occ_off[bf]; o < occ_off[bf + 1]; o++)
          if (sat_count[occ_entries[o]] == 1) ++delta;
        if (best_variable < 0 || delta < best_delta) {
          best_delta = delta;
          best_variable = variable;
        }
      }
      if (best_variable < 0 || best_delta >= 0) break;
      {
        bool positive = assign[(size_t)best_variable] > 0;
        int32_t becomes_true = positive ? -(best_variable + 1) : best_variable + 1;
        int32_t becomes_false = positive ? best_variable + 1 : -(best_variable + 1);
        size_t bt = (size_t)cf_literal_index_of(becomes_true);
        for (size_t o = occ_off[bt]; o < occ_off[bt + 1]; o++) {
          int32_t ci = occ_entries[o];
          int32_t count = sat_count[ci];
          if (count == 0) {
            int32_t at = unsat_pos[ci];
            int32_t last = unsat_list[unsat_len - 1];
            unsat_list[(size_t)at] = last;
            unsat_pos[last] = at;
            unsat_len--;
            unsat_pos[ci] = -1;
          }
          sat_count[ci] = count + 1;
        }
        size_t bf = (size_t)cf_literal_index_of(becomes_false);
        for (size_t o = occ_off[bf]; o < occ_off[bf + 1]; o++) {
          int32_t ci = occ_entries[o];
          if (--sat_count[ci] == 0) {
            unsat_pos[ci] = (int32_t)unsat_len;
            unsat_list[unsat_len++] = ci;
          }
        }
        assign[(size_t)best_variable] = positive ? -1 : 1;
      }
      ++flips;
    }
    s->stats.walk_flips += flips;
    if (unsat_len < initial_unsat) {
      memcpy(s->saved_phase.data, assign, vars * sizeof(int8_t));
      ++s->stats.walk_improved;
    }
  }
walk_done:
  cfp_free(uni_lits);
  cfp_free(uni_off);
  cfp_free(uni_cnt);
  cfp_free(lit_seen);
  cfp_free(var_sign);
  cfp_free(touched);
  cfp_free(norm);
  cfp_free(occ_off);
  cfp_free(occ_cur);
  cfp_free(occ_entries);
  cfp_free(sat_count);
  cfp_free(unsat_list);
  cfp_free(unsat_pos);
  cfp_free(assign);
  cfp_free(cand_seen);
  cfp_free(candidates);
}

static void cf_maybe_switch_mode_or_rephase(CfSolver* s, int assumption_level) {
  uint64_t conflicts = s->stats.conflicts - s->mode_start_conflicts;
  uint64_t ticks = s->stats.propagations - s->mode_start_propagations;
  if (!s->mode_stable_only &&
      (s->mode_ticks == 0 ? conflicts >= s->mode_conflicts : ticks >= s->mode_ticks)) {
    if (s->mode_ticks == 0) s->mode_ticks = ticks > 1 ? ticks : 1;
    else if (s->stable) s->mode_ticks *= 2;
    cf_diag_flush(s);
    cf_cancel_until(s, assumption_level);
    s->stable = !s->stable;
    s->vmtf = !s->stable && s->mode_focused_vmtf;
    s->vmtf_search = s->vmtf_last;
    s->target_assigned = 0;
    s->stable_luby_index = 1;
    s->stable_restart_interval = 1024;
    s->conflicts_since_restart = 0;
    s->mode_start_conflicts = s->stats.conflicts;
    s->mode_start_propagations = s->stats.propagations;
    s->stats.mode_switches++;
  }
  /* Kissat rephasing fires in stable mode only (synsat.cpp:2602). */
  if (s->stats.conflicts >= s->next_rephase_at && (!s->rephase_kissat || s->stable)) {
    s->rephase_count++;
    int8_t original = s->initial_polarity_positive ? 1 : -1;
    if (s->rephase_kissat) {
      /* Kissat cadence (synsat.cpp:2612-2621): interval after fire k is
       * 1000*k*log10(k+9)^3 with k the count after increment. */
      double scaling = (double)s->rephase_count *
          pow(log10((double)s->rephase_count + 9.0), 3.0);
      double delta = 1000.0 * scaling;
      uint64_t interval = delta >= 1.8e19 ? UINT64_MAX : (uint64_t)delta;
      s->next_rephase_at = interval > UINT64_MAX - s->stats.conflicts
                               ? UINT64_MAX
                               : s->stats.conflicts + interval;
      /* Flush before firing (synsat.cpp:2625). */
      cf_cancel_until(s, assumption_level);
      char type = 'B';
      switch ((s->rephase_count - 1) % 6) { /* B, W, I, B, W, O */
        case 0: case 3:
          type = 'B';
          for (size_t v = 0; v < s->best_phase.len; v++)
            if (s->best_phase.data[v]) s->saved_phase.data[v] = s->best_phase.data[v];
          break;
        case 1: case 4:
          type = 'W';
          cf_walking_rephase(s, interval);
          break;
        case 2:
          type = 'I';
          for (size_t v = 0; v < s->saved_phase.len; v++)
            s->saved_phase.data[v] = (int8_t)(-original);
          break;
        default:
          type = 'O';
          for (size_t v = 0; v < s->saved_phase.len; v++) s->saved_phase.data[v] = original;
          break;
      }
      if (s->target_phase.len > s->saved_phase.len) s->target_phase.len = s->saved_phase.len;
      for (size_t v = 0; v < s->saved_phase.len; v++) s->target_phase.data[v] = s->saved_phase.data[v];
      s->target_assigned = 0;
      if (type == 'B') s->best_assigned = 0; /* best survives W/I/O */
    } else {
      s->next_rephase_at = s->stats.conflicts + 1000 * (s->rephase_count + 1);
      switch (s->rephase_count % 4) {
        case 1: case 3:
          for (size_t v = 0; v < s->best_phase.len; v++)
            if (s->best_phase.data[v]) s->saved_phase.data[v] = s->best_phase.data[v];
          break;
        case 2:
          for (size_t v = 0; v < s->saved_phase.len; v++) s->saved_phase.data[v] = original;
          break;
        default:
          for (size_t v = 0; v < s->saved_phase.len; v++)
            s->saved_phase.data[v] = (int8_t)(-original);
          break;
      }
      /* target_phase_ = saved_phase_ (sizes: target len == saved len) */
      if (s->target_phase.len > s->saved_phase.len) s->target_phase.len = s->saved_phase.len;
      for (size_t v = 0; v < s->saved_phase.len; v++) s->target_phase.data[v] = s->saved_phase.data[v];
      s->target_assigned = 0;
      s->best_assigned = 0;
    }
    s->stats.rephases++;
  }
}

/* ---------- analyze / minimize ---------- */
static void cf_bump_reason_clause(CfSolver* s, int32_t clause_id) {
  CfClause* clause = &s->clauses[clause_id];
  if (!clause->learned || clause->size <= 2) return;
  clause->used = CF_KMAX_USED;
  if (clause->lbd <= 1) return;
  cf_level_stamp_next(s);
  int glue = 0;
  const int32_t* literals = s->arena + clause->offset;
  uint32_t size = clause->size;
  for (uint32_t i = 0; i < size; i++) {
    int level = s->info[cf_abs_lit(literals[i]) - 1].level;
    if (level <= 0) continue;
    if (!cf_level_seen_ensure(s, level)) { s->callback_oom = true; s->terminal_error = true; return; }
    clause = &s->clauses[clause_id];
    if (s->level_seen.data[level] != s->level_stamp) {
      s->level_seen.data[level] = s->level_stamp;
      ++glue;
    }
  }
  if (glue == 0) glue = 1;
  clause = &s->clauses[clause_id];
  if (glue < clause->lbd) {
    clause->lbd = glue;
    s->stats.learned_lbd_updates++;
  }
}

static bool cf_bump_analyzed(CfSolver* s, const CfIntVec* learned) {
  CfIntVec* bumped = &s->analyze_touched;
  size_t analyzed_count = bumped->len;
  if (s->reason_bumping && learned->len > 1) {
    for (size_t i = 0; i < bumped->len; i++) s->seen.data[bumped->data[i]] = 1;
    size_t limit = bumped->len + 10 * learned->len;
    for (size_t i = 1; i < learned->len && bumped->len < limit; i++) {
      int32_t reason = s->info[cf_abs_lit(learned->data[i]) - 1].reason;
      if (reason < 0) continue;
      const int32_t* literals = s->arena + s->clauses[reason].offset;
      uint32_t csize = s->clauses[reason].size;
      for (uint32_t k = 0; k < csize && bumped->len < limit; k++) {
        int32_t variable = cf_abs_lit(literals[k]) - 1;
        if (s->seen.data[variable] || s->info[variable].level == 0) continue;
        s->seen.data[variable] = 1;
        if (!CfIntVec_push(bumped, variable)) {
          /* Roll back seen marks (mirrors the success-path clear below)
           * and set the sticky terminal error: an allocation failure in
           * analyze must not surface as a plain false with clean state
           * for a later retry. */
          for (size_t bi = 0; bi < bumped->len; bi++) s->seen.data[bumped->data[bi]] = 0;
          s->callback_oom = true;
          s->terminal_error = true;
          return false;
        }
      }
    }
    for (size_t i = 0; i < bumped->len; i++) s->seen.data[bumped->data[i]] = 0;
  }
  if (s->vmtf) cf_vmtf_bump(s, bumped);
  else if (s->reason_bumping) {
    for (size_t i = analyzed_count; i < bumped->len; i++) cf_bump_variable(s, bumped->data[i]);
  }
  return true;
}

static bool cf_literal_redundant(CfSolver* s, int32_t root, uint32_t abstract_levels,
                                 uint32_t level_stamp, bool exact_levels,
                                 uint64_t* scans_left) {
  uint32_t failed = s->minimize_epoch;
  uint32_t removable = s->minimize_epoch + 1;
  s->minimize_stack.len = 0;
  s->minimize_visited.len = 0;
  if (!CfIntVec_push(&s->minimize_stack, root)) {
    /* OOM is not "not redundant": set the sticky terminal error so the
     * caller aborts minimization (fired => no verdict). No marks were
     * stamped yet (visited is empty). */
    s->callback_oom = true;
    s->terminal_error = true;
    return false;
  }
  while (s->minimize_stack.len > 0) {
    if (*scans_left == 0) {
      for (size_t i = 0; i < s->minimize_visited.len; i++)
        s->minimize_visit.data[s->minimize_visited.data[i]] = 0;
      return false;
    }
    --*scans_left;
    int32_t variable = s->minimize_stack.data[--s->minimize_stack.len];
    int32_t reason = s->info[variable].reason;
    const int32_t* literals = s->arena + s->clauses[reason].offset;
    uint32_t size = s->clauses[reason].size;
    for (uint32_t i = 0; i < size; i++) {
      if (*scans_left == 0) {
        for (size_t j = 0; j < s->minimize_visited.len; j++)
          s->minimize_visit.data[s->minimize_visited.data[j]] = 0;
        return false;
      }
      --*scans_left;
      int32_t dependency = cf_abs_lit(literals[i]) - 1;
      size_t d = (size_t)dependency;
      CfVarInfo dependency_info = s->info[d];
      if (dependency == variable || dependency_info.level == 0) continue;
      if (s->minimize_membership.data[d] != 0) continue;
      uint32_t mark = s->minimize_visit.data[d];
      if (mark == removable) continue;
      int32_t dependency_reason = dependency_info.reason;
      bool level_absent = exact_levels
          ? ((size_t)dependency_info.level >= s->level_seen.len ||
             s->level_seen.data[dependency_info.level] != level_stamp)
          : (((1U << (dependency_info.level & 31)) & abstract_levels) == 0);
      if (mark == failed || dependency_reason < 0 || level_absent ||
          s->clauses[dependency_reason].deleted) {
        for (size_t j = 0; j < s->minimize_visited.len; j++)
          s->minimize_visit.data[s->minimize_visited.data[j]] = 0;
        s->minimize_visit.data[d] = failed;
        return false;
      }
      s->minimize_visit.data[d] = removable;
      if (!CfIntVec_push(&s->minimize_visited, dependency) ||
          !CfIntVec_push(&s->minimize_stack, dependency)) {
        /* Allocation failure mid-exploration: roll back every epoch mark
         * (the just-stamped dependency may not be in minimize_visited if
         * that push failed, so clear it explicitly) and set the sticky
         * terminal error. Returning a plain false here would be read as
         * "not redundant" by cf_minimize_learned_clause, and the stale
         * removable mark could let a later literal in the same clause
         * skip an unexplored subtree. */
        for (size_t j = 0; j < s->minimize_visited.len; j++)
          s->minimize_visit.data[s->minimize_visited.data[j]] = 0;
        s->minimize_visit.data[d] = 0;
        s->callback_oom = true;
        s->terminal_error = true;
        return false;
      }
    }
  }
  return true;
}

/* Env-derived toggle values, computed into locals (no statics). */
static void cf_dwarf_compute(bool* exact_out, bool* cheap_out) {
  const char* names[2] = {"SYNSAT_DWARF_EXACT", "SYNSAT_DWARF_CHEAP_FIRST"};
  bool* outs[2] = {exact_out, cheap_out};
  *exact_out = false;
  *cheap_out = false;
  for (int k = 0; k < 2; k++) {
    char* raw = NULL;
#if defined(_WIN32)
    size_t sz = 0;
#endif
    bool has = false;
#if defined(_WIN32)
    has = (_dupenv_s(&raw, &sz, names[k]) == 0 && raw != NULL);
#else
    const char* e = getenv(names[k]);
    has = e != NULL;
    raw = e ? (char*)e : NULL;
#endif
    if (has && raw) {
      char buf[32];
      size_t i = 0;
      for (; raw[i] && i < sizeof(buf) - 1; i++) {
        char c = raw[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        buf[i] = c;
      }
      buf[i] = '\0';
      *outs[k] = strcmp(buf, "1") == 0 || strcmp(buf, "on") == 0 || strcmp(buf, "true") == 0;
    }
#if defined(_WIN32)
    free(raw); /* _dupenv_s buffer: plain free(), not cfp_free (non-cfp memory) */
#endif
  }
}

/* Phase 11: thread-safe published cache (was unsynchronized lazy
 * statics). Concurrent first callers may each compute the same
 * env-derived values (the environment must not be mutated
 * concurrently, per the header contract) and publish identical
 * packed bits through atomics; readers pair an acquire load of the
 * state with the packed bits stored before the release store. A
 * racing caller returns its own computed locals, which equal the
 * published bits under the contract. cf_new pre-initializes too. */
static void cf_dwarf_toggles(bool* exact_levels, bool* cheap_first) {
#if defined(_WIN32)
  static volatile long dwarf_state = 0; /* 0 = unpublished, 1 = published */
  static volatile long dwarf_packed = 0; /* bit0 exact, bit1 cheap */
  if (InterlockedCompareExchange(&dwarf_state, 0, 0) == 0) {
    bool exact_v = false, cheap_v = false;
    long packed;
    cf_dwarf_compute(&exact_v, &cheap_v);
    packed = (exact_v ? 1 : 0) | (cheap_v ? 2 : 0);
    InterlockedExchange(&dwarf_packed, packed);
    InterlockedExchange(&dwarf_state, 1);
    *exact_levels = exact_v;
    *cheap_first = cheap_v;
    return;
  }
  {
    long packed = InterlockedCompareExchange(&dwarf_packed, 0, 0);
    *exact_levels = (packed & 1) != 0;
    *cheap_first = (packed & 2) != 0;
  }
#else
  static _Atomic int dwarf_state = 0;
  static _Atomic int dwarf_packed = 0;
  if (atomic_load_explicit(&dwarf_state, memory_order_acquire) == 0) {
    bool exact_v = false, cheap_v = false;
    int packed;
    cf_dwarf_compute(&exact_v, &cheap_v);
    packed = (exact_v ? 1 : 0) | (cheap_v ? 2 : 0);
    atomic_store_explicit(&dwarf_packed, packed, memory_order_relaxed);
    atomic_store_explicit(&dwarf_state, 1, memory_order_release);
    *exact_levels = exact_v;
    *cheap_first = cheap_v;
    return;
  }
  {
    int packed = atomic_load_explicit(&dwarf_packed, memory_order_acquire);
    *exact_levels = (packed & 1) != 0;
    *cheap_first = (packed & 2) != 0;
  }
#endif
}

static bool cf_minimize_learned_clause(CfSolver* s, CfIntVec* learned) {
  CfTimer timing = cf_timer_begin(&s->stats.minimize_ns, s->phase_timing);
  bool result = true;
  s->minimize_removed.len = 0;
  if (learned->len <= 1) { cf_timer_end(&timing); return true; }
  if (s->minimize_epoch >= UINT32_MAX - 2) {
    memset(s->minimize_visit.data, 0, s->minimize_visit.len * sizeof(uint32_t));
    s->minimize_epoch = 0;
  }
  s->minimize_epoch += 2;
  bool exact_levels, cheap_first;
  cf_dwarf_toggles(&exact_levels, &cheap_first);
  uint32_t abstract_levels = 0;
  uint32_t level_stamp = 0;
  if (exact_levels) {
    cf_level_stamp_next(s);
    level_stamp = s->level_stamp;
    size_t needed = (size_t)cf_decision_level(s) + 1;
    if (s->level_seen.len < needed && !cf_u32vec_resize(&s->level_seen, needed)) {
      result = false;
      s->callback_oom = true;
      s->terminal_error = true;
    }
  }
  for (size_t i = 0; i < learned->len; i++) {
    int32_t lit = learned->data[i];
    size_t variable = (size_t)(cf_abs_lit(lit) - 1);
    s->minimize_membership.data[variable] = lit;
    int level = s->info[variable].level;
    if (exact_levels) {
      if (level > 0 && (size_t)level < s->level_seen.len)
        s->level_seen.data[level] = level_stamp;
    } else {
      abstract_levels |= 1U << (level & 31);
    }
  }
  uint64_t budget = 4096 + 32 * (uint64_t)learned->len;
  uint64_t scans_left = budget;
  size_t write = 1;
  size_t orig_len = learned->len;
  /* Set when an allocation fails mid-minimization (cf_literal_redundant
   * or the minimize_removed push): the sticky terminal error is already
   * set, remaining literals are copied verbatim (preserving the
   * membership-cleanup epilogue below), and false propagates to
   * cf_analyze -> CF_PROP_OOM so no verdict is emitted. Without this,
   * a redundant-check OOM reads as ordinary "keep literal". */
  bool oom = false;
  if (cheap_first) {
    /* snapshot bucketed by reason size ascending (stable within bucket) */
    if (!cf_intvec_resize(&s->minimize_order, orig_len - 1)) {
      /* Membership was stamped above; clear it before bailing out. */
      for (size_t i = 0; i < learned->len; i++)
        s->minimize_membership.data[cf_abs_lit(learned->data[i]) - 1] = 0;
      s->callback_oom = true;
      s->terminal_error = true;
      cf_timer_end(&timing);
      return false;
    }
    size_t offsets[9] = {0};
    for (size_t i = 1; i < orig_len; i++) {
      int32_t lit = learned->data[i];
      int32_t reason = s->info[cf_abs_lit(lit) - 1].reason;
      size_t bucket = 8;
      if (reason >= 0 && !s->clauses[reason].deleted) {
        uint32_t sz = s->clauses[reason].size;
        bucket = sz >= 8 ? 8 : sz;
      }
      offsets[bucket]++;
    }
    size_t running = 0;
    size_t starts[9];
    for (int b = 0; b < 9; b++) { starts[b] = running; running += offsets[b]; }
    size_t curs[9];
    memcpy(curs, starts, sizeof(curs));
    for (size_t i = 1; i < orig_len; i++) {
      int32_t lit = learned->data[i];
      int32_t reason = s->info[cf_abs_lit(lit) - 1].reason;
      size_t bucket = 8;
      if (reason >= 0 && !s->clauses[reason].deleted) {
        uint32_t sz = s->clauses[reason].size;
        bucket = sz >= 8 ? 8 : sz;
      }
      s->minimize_order.data[curs[bucket]++] = lit;
    }
    for (size_t i = 0; i < s->minimize_order.len; i++) {
      int32_t lit = s->minimize_order.data[i];
      if (oom || scans_left == 0) { learned->data[write++] = lit; continue; }
      int32_t variable = cf_abs_lit(lit) - 1;
      int32_t reason = s->info[variable].reason;
      if (reason >= 0 && !s->clauses[reason].deleted &&
          cf_literal_redundant(s, variable, abstract_levels, level_stamp, exact_levels, &scans_left)) {
        if (!CfIntVec_push(&s->minimize_removed, variable)) {
          result = false;
          oom = true;
          s->callback_oom = true;
          s->terminal_error = true;
          learned->data[write++] = lit;
        } else {
          s->stats.learned_literals_removed++;
        }
      } else {
        if (s->terminal_error) { result = false; oom = true; }
        learned->data[write++] = lit;
      }
    }
  } else {
    /* in-place compaction over the original range: save lits first via
     * index reads because write <= read always */
    for (size_t i = 1; i < orig_len; i++) {
      int32_t lit = learned->data[i];
      if (oom || scans_left == 0) { learned->data[write++] = lit; continue; }
      int32_t variable = cf_abs_lit(lit) - 1;
      int32_t reason = s->info[variable].reason;
      if (reason >= 0 && !s->clauses[reason].deleted &&
          cf_literal_redundant(s, variable, abstract_levels, level_stamp, exact_levels, &scans_left)) {
        if (!CfIntVec_push(&s->minimize_removed, variable)) {
          result = false;
          oom = true;
          s->callback_oom = true;
          s->terminal_error = true;
          learned->data[write++] = lit;
        } else {
          s->stats.learned_literals_removed++;
        }
      } else {
        if (s->terminal_error) { result = false; oom = true; }
        learned->data[write++] = lit;
      }
    }
  }
  s->stats.dwarf_scans += budget - scans_left;
  learned->len = write;
  for (size_t i = 0; i < s->minimize_removed.len; i++)
    s->minimize_membership.data[s->minimize_removed.data[i]] = 0;
  for (size_t i = 0; i < learned->len; i++)
    s->minimize_membership.data[cf_abs_lit(learned->data[i]) - 1] = 0;
  cf_timer_end(&timing);
  return result;
}

static bool cf_strengthen_learned_clause_binary(CfSolver* s, CfIntVec* learned) {
  if (learned->len <= 1) return true;
  const CfBinaryStrengtheningLimits* limits = &s->binary_strengthening;
  if (learned->len > limits->max_size) return true;
  if (limits->max_lbd != 0xFFFFFFFFu) {
    cf_level_stamp_next(s);
    uint32_t glue = 0;
    for (size_t i = 0; i < learned->len; i++) {
      int level = s->info[cf_abs_lit(learned->data[i]) - 1].level;
      if (level <= 0) continue;
      if (!cf_level_seen_ensure(s, level)) {
        s->callback_oom = true;
        s->terminal_error = true;
        return false;
      }
      if (s->level_seen.data[level] == s->level_stamp) continue;
      s->level_seen.data[level] = s->level_stamp;
      if (++glue > limits->max_lbd) return true;
    }
  }
  uint64_t scans_left = limits->max_scans;
  uint8_t* marks = s->literal_marks.data + s->variable_count;
  for (size_t i = 0; i < learned->len; i++) marks[learned->data[i]] = 1;
  size_t write = 1;
  for (size_t i = 1; i < learned->len; i++) {
    int32_t lit = learned->data[i];
    if (scans_left == 0) { learned->data[write++] = lit; continue; }
    CfWatchSegment* seg = &s->watch_lists[cf_literal_index_of(lit)].binary;
    const CfBinaryImplication* begin = s->binary_pool + seg->begin;
    uint64_t available = seg->size < scans_left ? seg->size : scans_left;
    const CfBinaryImplication* end = begin + available;
    const CfBinaryImplication* match = begin;
    while (match != end && !marks[match->implied]) ++match;
    scans_left -= match != end ? (uint64_t)(match - begin) + 1 : available;
    if (match != end) {
      if (s->lrup_enabled &&
          (!CfIntVec_push(&s->lrup_binary_lits, lit) ||
           !CfIntVec_push(&s->lrup_binary_reasons, match->reason))) {
        cf_proof_fail(s);
        return false;
      }
      marks[lit] = 0;
      s->stats.learned_literals_removed++;
    } else {
      learned->data[write++] = lit;
    }
  }
  learned->len = write;
  for (size_t i = 0; i < learned->len; i++) marks[learned->data[i]] = 0;
  return true;
}

/* shrink (all-UIP): levels sorted by (level, index) via merge sort */
static void cf_shrink_sort_pairs(int32_t* vals, int32_t* idx, int32_t* tv, int32_t* ti,
                                 size_t lo, size_t hi) {
  if (hi - lo < 2) return;
  size_t mid = lo + (hi - lo) / 2;
  cf_shrink_sort_pairs(vals, idx, tv, ti, lo, mid);
  cf_shrink_sort_pairs(vals, idx, tv, ti, mid, hi);
  size_t i = lo, j = mid, k = lo;
  while (i < mid && j < hi) {
    if (vals[i] < vals[j] || (vals[i] == vals[j] && idx[i] <= idx[j])) {
      tv[k] = vals[i]; ti[k] = idx[i]; i++;
    } else { tv[k] = vals[j]; ti[k] = idx[j]; j++; }
    k++;
  }
  while (i < mid) { tv[k] = vals[i]; ti[k] = idx[i]; i++; k++; }
  while (j < hi) { tv[k] = vals[j]; ti[k] = idx[j]; j++; k++; }
  for (size_t t = lo; t < hi; t++) { vals[t] = tv[t]; idx[t] = ti[t]; }
}
static bool cf_shrink_learned_clause(CfSolver* s, CfIntVec* learned) {
  if (learned->len <= 2) return true;
  const uint8_t kInClause = 1, kOpen = 2;
  s->shrink_level_vals.len = 0;
  s->shrink_level_idx.len = 0;
  s->shrink_variables.len = 0;
  bool minimized = s->clause_minimization;
  uint32_t removable = s->minimize_epoch + 1;
  if (minimized) {
    for (size_t i = 0; i < s->minimize_removed.len; i++) {
      int32_t variable = s->minimize_removed.data[i];
      s->shrink_mark.data[variable] = kInClause;
      if (!CfIntVec_push(&s->shrink_variables, variable)) {
        s->callback_oom = true;
        s->terminal_error = true;
        goto shrink_done;
      }
    }
  }
  for (size_t i = 1; i < learned->len; i++) {
    int32_t variable = cf_abs_lit(learned->data[i]) - 1;
    s->shrink_mark.data[variable] = kInClause;
    if (!CfIntVec_push(&s->shrink_variables, variable)) {
      s->callback_oom = true;
      s->terminal_error = true;
      goto shrink_done;
    }
    if (!CfIntVec_push(&s->shrink_level_vals, s->info[variable].level)) {
      s->callback_oom = true;
      s->terminal_error = true;
      goto shrink_done;
    }
    if (!CfIntVec_push(&s->shrink_level_idx, (int32_t)i)) {
      s->callback_oom = true;
      s->terminal_error = true;
      goto shrink_done;
    }
  }
  size_t nlev = s->shrink_level_vals.len;
  if (nlev > 1) {
    int32_t* tv = (int32_t*)cfp_malloc(nlev * sizeof(int32_t));
    int32_t* ti = (int32_t*)cfp_malloc(nlev * sizeof(int32_t));
    if (!tv || !ti) {
      cfp_free(tv);
      cfp_free(ti);
      s->callback_oom = true;
      s->terminal_error = true;
      goto shrink_done;
    }
    cf_shrink_sort_pairs(s->shrink_level_vals.data, s->shrink_level_idx.data, tv, ti, 0, nlev);
    cfp_free(tv); cfp_free(ti);
  }
  size_t removed = 0;
  size_t begin = 0;
  while (begin < nlev) {
    int32_t level = s->shrink_level_vals.data[begin];
    size_t end = begin + 1;
    while (end < nlev && s->shrink_level_vals.data[end] == level) end++;
    size_t count = end - begin;
    if (count >= 2 && level > 0 && level < cf_decision_level(s)) {
      s->shrink_marked.len = 0;
      for (size_t j = begin; j < end; j++) {
        int32_t variable = cf_abs_lit(learned->data[s->shrink_level_idx.data[j]]) - 1;
        s->shrink_mark.data[variable] |= kOpen;
        if (!CfIntVec_push(&s->shrink_marked, variable)) {
          s->callback_oom = true;
          s->terminal_error = true;
          goto shrink_done;
        }
      }
      size_t open = count;
      int first = s->trail_limits[level - 1];
      int32_t uip = 0;
      bool ok = true;
      for (int index = s->trail_limits[level] - 1; index >= first; --index) {
        int32_t lit = s->trail[index];
        int32_t variable = cf_abs_lit(lit) - 1;
        if (!(s->shrink_mark.data[variable] & kOpen)) continue;
        if (open == 1) { uip = lit; break; }
        int32_t reason = s->info[variable].reason;
        if (reason < 0 || s->clauses[reason].deleted) { ok = false; break; }
        const int32_t* rlits = s->arena + s->clauses[reason].offset;
        uint32_t rsize = s->clauses[reason].size;
        bool bad = false;
        for (uint32_t q = 0; q < rsize; q++) {
          int32_t dependency = cf_abs_lit(rlits[q]) - 1;
          size_t d = (size_t)dependency;
          if (dependency == variable || s->info[d].level == 0) continue;
          if (s->info[d].level == level) {
            if (!(s->shrink_mark.data[d] & kOpen)) {
              s->shrink_mark.data[d] |= kOpen;
              if (!CfIntVec_push(&s->shrink_marked, dependency)) {
                s->callback_oom = true;
                s->terminal_error = true;
                goto shrink_done;
              }
              ++open;
            }
          } else if (!(s->shrink_mark.data[d] & kInClause) &&
                     !(minimized && s->minimize_visit.data[d] == removable)) {
            bad = true; break;
          }
        }
        if (bad) { ok = false; break; }
        --open;
      }
      for (size_t j = 0; j < s->shrink_marked.len; j++)
        s->shrink_mark.data[s->shrink_marked.data[j]] &= (uint8_t)~kOpen;
      if (ok && uip != 0) {
        learned->data[s->shrink_level_idx.data[begin]] = -uip;
        for (size_t j = begin + 1; j < end; j++)
          learned->data[s->shrink_level_idx.data[j]] = 0;
        int32_t uip_var = cf_abs_lit(uip) - 1;
        if (!(s->shrink_mark.data[uip_var] & kInClause)) {
          s->shrink_mark.data[uip_var] = kInClause;
          if (!CfIntVec_push(&s->shrink_variables, uip_var)) {
            s->callback_oom = true;
            s->terminal_error = true;
            goto shrink_done;
          }
          cf_bump_variable(s, uip_var);
        }
        removed += count - 1;
      }
    }
    begin = end;
  }
  for (size_t i = 0; i < s->shrink_variables.len; i++)
    s->shrink_mark.data[s->shrink_variables.data[i]] = 0;
  if (removed == 0) return true;
  size_t w = 1;
  for (size_t i = 1; i < learned->len; i++)
    if (learned->data[i] != 0) learned->data[w++] = learned->data[i];
  learned->len = w;
  s->stats.learned_literals_shrunk += removed;
  return true;
shrink_done:
  /* Allocation-failure exits land here (the success path returns above):
   * clear every mark this call stamped -- kInClause via shrink_variables
   * and any in-progress kOpen bits via shrink_marked -- so a later call
   * cannot misread stale marks. The sticky terminal error was set at
   * each goto site, so cf_analyze propagates CF_PROP_OOM and no verdict
   * can be taken from the partially shrunk clause. */
  for (size_t i = 0; i < s->shrink_variables.len; i++)
    s->shrink_mark.data[s->shrink_variables.data[i]] = 0;
  for (size_t i = 0; i < s->shrink_marked.len; i++)
    s->shrink_mark.data[s->shrink_marked.data[i]] &= (uint8_t)~kOpen;
  return false;
}

static bool cf_recompute_learned_quality(CfSolver* s, CfIntVec* learned,
                                         int32_t* backtrack_level, int32_t* lbd) {
  *backtrack_level = 0;
  size_t best = 1;
  cf_level_stamp_next(s);
  *lbd = 0;
  for (size_t i = 0; i < learned->len; i++) {
    int level = s->info[cf_abs_lit(learned->data[i]) - 1].level;
    if (i != 0 && level > *backtrack_level) {
      *backtrack_level = level;
      best = i;
    }
    if (level > 0) {
      if (!cf_level_seen_ensure(s, level)) {
        s->callback_oom = true;
        s->terminal_error = true;
        return false;
      }
      if (s->level_seen.data[level] != s->level_stamp) {
        s->level_seen.data[level] = s->level_stamp;
        ++*lbd;
      }
    }
  }
  if (best != 1) {
    int32_t tmp = learned->data[1];
    learned->data[1] = learned->data[best];
    learned->data[best] = tmp;
  }
  return true;
}

/* ---------- decision census + SOB (synsat.cpp:1139-1508) ---------- */
/* All hooks below are reached only under census_enabled / sob_arm != 0,
 * so the census-off path pays one predictable branch per hook and no
 * allocation or clock read (mirroring the progress-observer discipline). */
static CfVarScope cf_scope_of(const CfSolver* s, int32_t variable) {
  CfVarScope scope;
  scope.role = CF_ROLE_UNKNOWN;
  scope.gate = -1;
  scope.row = -1;
  if (variable >= 0 && (size_t)variable < s->variable_scope_len)
    scope = s->variable_scope[variable];
  return scope;
}
/* synsat.cpp:1150-1156 sd0_role_class: 0=struct, 1=sim, 2=other. */
static int cf_sd0_role_class(const CfSolver* s, int32_t variable) {
  CfVarScope scope;
  if (variable < 0 || (size_t)variable >= s->variable_scope_len) return 2;
  scope = s->variable_scope[variable];
  if (scope.role == CF_ROLE_GATE_OPERATION || scope.role == CF_ROLE_FANIN_SELECTOR)
    return 0;
  if (scope.role == CF_ROLE_TRUTH_VALUE ||
      (scope.role == CF_ROLE_GATE_ARGUMENT && scope.row >= 0))
    return 1;
  return 2;
}
/* synsat.cpp:1326-1341 census_build_structural (sticky once built;
 * gates are consulted through cf_scope_of, with gate < 0 mapped to
 * bucket 0 exactly as upstream's by-gate resize). */
static bool cf_census_build_structural(CfSolver* s) {
  size_t scoped, v;
  if (s->census_struct_built) return true;
  s->census_struct_built = true;
  if (s->variable_count <= 0) return true;
  scoped = (size_t)s->variable_count < s->variable_scope_len
               ? (size_t)s->variable_count
               : s->variable_scope_len;
  for (v = 0; v < scoped; v++) {
    CfVarScope scope = s->variable_scope[v];
    if (scope.role != CF_ROLE_FANIN_SELECTOR && scope.role != CF_ROLE_GATE_OPERATION)
      continue;
    if (!CfIntVec_push(&s->census_all_structural, (int32_t)v)) {
      s->callback_oom = true;
      s->terminal_error = true;
      return false;
    }
  }
  return true;
}
/* synsat.cpp:1354-1426 census_eval_forced: standalone failed-literal
 * UP over a CSR occurrence index rebuilt on the same growth rule
 * (clause_total > occ_clauses + max(1024, occ_clauses/10)); never
 * mutates solver state. Returns 1 when either polarity UP-conflicts
 * (the opposite value is forced), else 0. Allocation failure sets the
 * sticky terminal error (upstream throws) and returns 0. */
static int cf_census_eval_forced(CfSolver* s, int32_t variable) {
  size_t clause_total = s->clauses_len;
  size_t add = s->census_occ_clauses / 10;
  int result = 0;
  CfI8Vec base_assign;
  CfIntVec base_queue;
  int ai;
  memset(&base_assign, 0, sizeof(base_assign));
  memset(&base_queue, 0, sizeof(base_queue));
  if (add < 1024) add = 1024;
  if (s->census_occ_offsets == NULL ||
      clause_total > s->census_occ_clauses + add) {
    size_t slots = s->variable_count > 0 ? 2 * (size_t)s->variable_count : 0;
    size_t* counts = (size_t*)cfp_calloc(slots ? slots : 1, sizeof(size_t));
    size_t* offsets = NULL;
    size_t* cursor = NULL;
    int32_t* entries = NULL;
    size_t id, i;
    if (counts == NULL) goto oom;
    for (id = 0; id < s->clauses_len; id++) {
      uint32_t pos, size;
      if (s->clauses[id].deleted) continue;
      size = s->clauses[id].size;
      for (pos = 0; pos < size; pos++) {
        int32_t lit = s->arena[s->clauses[id].offset + pos];
        size_t idx = (size_t)(2 * (cf_abs_lit(lit) - 1) + (lit < 0 ? 1 : 0));
        if (cf_abs_lit(lit) >= 1 && idx < slots) counts[idx]++;
      }
    }
    offsets = (size_t*)cfp_malloc((slots + 1) * sizeof(size_t));
    if (offsets == NULL) { cfp_free(counts); goto oom; }
    offsets[0] = 0;
    for (i = 0; i < slots; i++) offsets[i + 1] = offsets[i] + counts[i];
    entries = (int32_t*)cfp_malloc((offsets[slots] ? offsets[slots] : 1) *
                                   sizeof(int32_t));
    if (entries == NULL) { cfp_free(counts); cfp_free(offsets); goto oom; }
    cursor = (size_t*)cfp_malloc((slots ? slots : 1) * sizeof(size_t));
    if (cursor == NULL) {
      cfp_free(counts); cfp_free(offsets); cfp_free(entries); goto oom;
    }
    memcpy(cursor, offsets, slots * sizeof(size_t));
    for (id = 0; id < s->clauses_len; id++) {
      uint32_t pos, size;
      if (s->clauses[id].deleted) continue;
      size = s->clauses[id].size;
      for (pos = 0; pos < size; pos++) {
        int32_t lit = s->arena[s->clauses[id].offset + pos];
        size_t idx = (size_t)(2 * (cf_abs_lit(lit) - 1) + (lit < 0 ? 1 : 0));
        if (cf_abs_lit(lit) >= 1 && idx < slots)
          entries[cursor[idx]++] = (int32_t)id;
      }
    }
    cfp_free(counts);
    cfp_free(cursor);
    cfp_free(s->census_occ_offsets);
    cfp_free(s->census_occ_entries);
    s->census_occ_offsets = offsets;
    s->census_occ_entries = entries;
    s->census_occ_slots = slots;
    s->census_occ_clauses = clause_total;
  }
  {
    size_t nvars = s->variable_count > 0 ? (size_t)s->variable_count : 0;
    int32_t v;
    if (!cf_i8vec_resize_fill(&s->census_assign, nvars, 0)) goto oom;
    if (nvars > 0) memset(s->census_assign.data, 0, nvars * sizeof(int8_t));
    s->census_queue.len = 0;
    for (v = 0; v < s->variable_count; v++) {
      int32_t value = cf_variable_value(s, v);
      if (value == 0) continue;
      s->census_assign.data[v] = (int8_t)value;
      if (!CfIntVec_push(&s->census_queue, value > 0 ? v + 1 : -(v + 1)))
        goto oom;
    }
    if (nvars > 0) {
      if (!CfI8Vec_reserve(&base_assign, nvars)) goto oom;
      memcpy(base_assign.data, s->census_assign.data, nvars * sizeof(int8_t));
      base_assign.len = nvars;
    }
    if (!CfIntVec_reserve(&base_queue, s->census_queue.len ? s->census_queue.len : 1))
      goto oom;
    if (s->census_queue.len > 0)
      memcpy(base_queue.data, s->census_queue.data,
             s->census_queue.len * sizeof(int32_t));
    base_queue.len = s->census_queue.len;
  }
  for (ai = 0; ai < 2; ai++) {
    int32_t assumption = ai == 0 ? variable + 1 : -(variable + 1);
    size_t head = 0;
    int conflict = 0;
    if ((size_t)variable >= s->census_assign.len) break;
    if (base_assign.len > 0)
      memcpy(s->census_assign.data, base_assign.data,
             base_assign.len * sizeof(int8_t));
    s->census_queue.len = base_queue.len;
    if (base_queue.len > 0)
      memcpy(s->census_queue.data, base_queue.data,
             base_queue.len * sizeof(int32_t));
    s->census_assign.data[variable] = assumption > 0 ? 1 : -1;
    if (!CfIntVec_push(&s->census_queue, assumption)) goto oom;
    while (head < s->census_queue.len && !conflict) {
      int32_t false_lit = -s->census_queue.data[head++];
      size_t idx =
          (size_t)(2 * (cf_abs_lit(false_lit) - 1) + (false_lit < 0 ? 1 : 0));
      size_t ei;
      if (cf_abs_lit(false_lit) < 1 || idx >= s->census_occ_slots) continue;
      for (ei = s->census_occ_offsets[idx];
           ei < s->census_occ_offsets[idx + 1] && !conflict; ei++) {
        int32_t cid = s->census_occ_entries[ei];
        uint32_t pos, size;
        int unassigned = 0;
        int32_t last_unassigned = 0;
        bool satisfied = false;
        if (cid < 0 || (size_t)cid >= s->clauses_len ||
            s->clauses[cid].deleted)
          continue;
        size = s->clauses[cid].size;
        for (pos = 0; pos < size; pos++) {
          int32_t lit = s->arena[s->clauses[cid].offset + pos];
          int32_t av = cf_abs_lit(lit) - 1;
          int lv = av >= 0 && (size_t)av < s->census_assign.len
                       ? (int)s->census_assign.data[av]
                       : 0;
          if (lv == 0) {
            unassigned++;
            last_unassigned = lit;
          } else if ((lit > 0 && lv > 0) || (lit < 0 && lv < 0)) {
            satisfied = true;
            break;
          }
        }
        if (satisfied) continue;
        if (unassigned == 0) {
          conflict = 1;
          break;
        }
        if (unassigned == 1) {
          int32_t uv = cf_abs_lit(last_unassigned) - 1;
          if (uv >= 0 && (size_t)uv < s->census_assign.len &&
              s->census_assign.data[uv] == 0) {
            s->census_assign.data[uv] = last_unassigned > 0 ? 1 : -1;
            if (!CfIntVec_push(&s->census_queue, last_unassigned)) goto oom;
          }
        }
      }
    }
    if (conflict) {
      result = 1;
      break;
    }
  }
  CfI8Vec_free(&base_assign);
  CfIntVec_free(&base_queue);
  return result;
oom:
  s->callback_oom = true;
  s->terminal_error = true;
  CfI8Vec_free(&base_assign);
  CfIntVec_free(&base_queue);
  return 0;
}
/* synsat.cpp:1428-1508 census_note_decision. */
static void cf_census_note_decision(CfSolver* s, int32_t variable) {
  CfVarScope scope;
  bool is_sim, prefix_complete, ancestor_complete;
  size_t i;
  uint64_t assigned_structural = 0;
  s->census.total++;
  scope = cf_scope_of(s, variable);
  if (scope.role < 7) s->census.by_role[scope.role]++;
  is_sim = scope.role == CF_ROLE_TRUTH_VALUE ||
           (scope.role == CF_ROLE_GATE_ARGUMENT && scope.row >= 0);
  if (!is_sim) return;
  s->census.sim_total++;
  if (!cf_census_build_structural(s)) return;
  if (s->census_eval_stride == 1 ||
      s->census.sim_total % s->census_eval_stride == 0) {
    double best_struct = 0;
    for (i = 0; i < s->census_all_structural.len; i++) {
      int32_t v = s->census_all_structural.data[i];
      if (cf_variable_value(s, v) == 0) {
        double score = cf_branching_score(s, v);
        if (score > best_struct) best_struct = score;
      }
    }
    s->stats.sd0_margin_n++;
    if (best_struct <= 0) {
      s->stats.sd0_margin_hist4++;
    } else {
      double r = cf_branching_score(s, variable) / best_struct;
      if (r < 1.0) s->stats.sd0_margin_hist0++;
      else if (r < 1.429) s->stats.sd0_margin_hist1++;
      else if (r < 2.5) s->stats.sd0_margin_hist2++;
      else if (r < 10.0) s->stats.sd0_margin_hist3++;
      else s->stats.sd0_margin_hist4++;
    }
  }
  if (cf_variable_value(s, variable) != 0) {
    s->census.sim_assigned_i++;
    return;
  }
  for (i = 0; i < s->census_all_structural.len; i++)
    if (cf_variable_value(s, s->census_all_structural.data[i]) != 0)
      assigned_structural++;
  if (s->census_all_structural.len > 0) {
    if (assigned_structural == (uint64_t)s->census_all_structural.len)
      s->census.sim_struct_all_assigned++;
    else if (assigned_structural == 0)
      s->census.sim_struct_none_assigned++;
  }
  prefix_complete = scope.gate >= 0;
  if (prefix_complete) {
    for (i = 0; i < s->census_all_structural.len; i++) {
      int32_t v = s->census_all_structural.data[i];
      CfVarScope ss = cf_scope_of(s, v);
      int32_t gv = ss.gate >= 0 ? ss.gate : 0;
      if (gv <= scope.gate && cf_variable_value(s, v) == 0) {
        prefix_complete = false;
        break;
      }
    }
  }
  if (prefix_complete) s->census.sim_prefix_complete++;
  ancestor_complete = scope.gate >= 0;
  if (ancestor_complete) {
    for (i = 0; i < s->census_all_structural.len; i++) {
      int32_t v = s->census_all_structural.data[i];
      CfVarScope ss = cf_scope_of(s, v);
      int32_t gv = ss.gate >= 0 ? ss.gate : 0;
      if (gv < scope.gate && cf_variable_value(s, v) == 0) {
        ancestor_complete = false;
        break;
      }
    }
  }
  if (ancestor_complete) s->census.sim_ancestor_complete++;
  if (s->census_evals_done >= s->census_eval_limit ||
      (s->census_eval_stride > 1 &&
       s->census.sim_total % s->census_eval_stride != 0)) {
    s->census.sim_eval_skipped++;
    return;
  }
  s->census_evals_done++;
  s->census.sim_eval_done++;
  if (cf_census_eval_forced(s, variable) == 1) {
    s->census.sim_ii_forced++;
    if (prefix_complete) s->census.sim_prefix_and_forced++;
  } else {
    s->census.sim_iii++;
  }
}
/* SOB scratch A/B (synsat.cpp:1159-1324). Arm 0 never reaches here. */
static bool cf_sob_better(const CfSolver* s, int32_t left, int32_t right) {
  double left_score, right_score;
  if (left < 0) return false;
  if (right < 0) return true;
  left_score = cf_branching_score(s, left);
  right_score = cf_branching_score(s, right);
  if (left_score != right_score) return left_score > right_score;
  return cf_heap_tie_higher(s, left, right);
}
static bool cf_sob_usable(const CfSolver* s, int32_t v) {
  if (v < 0 || (size_t)v >= s->variable_active.len) return false;
  return cf_variable_value(s, v) == 0 &&
         s->variable_active.data[v] != CF_VAR_INACTIVE;
}
static int32_t cf_sob_best_in(const CfSolver* s, const int32_t* candidates,
                              size_t n) {
  int32_t best = -1;
  size_t i;
  for (i = 0; i < n; i++) {
    int32_t v = candidates[i];
    if (!cf_sob_usable(s, v)) continue;
    if (cf_sob_better(s, v, best)) best = v;
  }
  return best;
}
static bool cf_sob_build(CfSolver* s) {
  int32_t v;
  s->sob_structural_all.len = 0;
  s->sob_sim_vars.len = 0;
  s->sob_other_vars.len = 0;
  s->sob_extra_list.len = 0;
  for (v = 0; v < s->variable_count; v++) {
    CfVarScope scope = cf_scope_of(s, v);
    bool extra = (size_t)v < s->sob_extra_flag.len &&
                 s->sob_extra_flag.data[v] != 0;
    bool is_structural = extra || scope.role == CF_ROLE_FANIN_SELECTOR ||
                         scope.role == CF_ROLE_GATE_OPERATION;
    bool is_sim = !is_structural &&
                  (scope.role == CF_ROLE_TRUTH_VALUE ||
                   (scope.role == CF_ROLE_GATE_ARGUMENT && scope.row >= 0));
    if (is_structural) {
      if (!CfIntVec_push(&s->sob_structural_all, v)) goto oom;
      if (extra && !CfIntVec_push(&s->sob_extra_list, v)) goto oom;
    } else if (is_sim) {
      if (!CfIntVec_push(&s->sob_sim_vars, v)) goto oom;
    } else {
      if (!CfIntVec_push(&s->sob_other_vars, v)) goto oom;
    }
  }
  s->sob_polarity_override.len = 0;
  if (!cf_i8vec_resize_fill(&s->sob_polarity_override,
                            s->variable_count > 0 ? (size_t)s->variable_count : 0,
                            0))
    goto oom;
  s->sob_built = true;
  return true;
oom:
  s->callback_oom = true;
  s->terminal_error = true;
  return false;
}
static int32_t cf_sob_best_sim_before(const CfSolver* s, int32_t gate) {
  int32_t best = -1;
  size_t i;
  for (i = 0; i < s->sob_sim_vars.len; i++) {
    int32_t v = s->sob_sim_vars.data[i];
    CfVarScope scope;
    if (v < 0 || (size_t)v >= s->variable_active.len ||
        (size_t)v >= s->variable_scope_len)
      continue;
    scope = s->variable_scope[v];
    if (scope.gate < 0 || scope.gate >= gate) continue;
    if (!cf_sob_usable(s, v)) continue;
    if (cf_sob_better(s, v, best)) best = v;
  }
  return best;
}
/* synsat.cpp:1244-1256 sob_probe_conflicts. */
static bool cf_sob_probe_conflicts(CfSolver* s, int32_t variable, bool positive,
                                   bool* interrupted) {
  int base = cf_decision_level(s);
  int32_t outcome;
  *interrupted = false;
  if (!cf_new_decision_level_bool(s)) {
    *interrupted = true;
    return false;
  }
  if (!cf_enqueue_unassigned(s, positive ? variable + 1 : -(variable + 1), -1)) {
    cf_cancel_until(s, base);
    *interrupted = true;
    return false;
  }
  outcome = cf_propagate(s);
  cf_cancel_until(s, base);
  if (outcome == CF_ABORTED || outcome == CF_PROP_OOM) {
    *interrupted = true;
    return false;
  }
  return outcome != CF_NO_CONFLICT;
}
/* synsat.cpp:1258-1324 sob_pick_branch_variable. The arm-3 gate
 * buckets are scanned from the structural list (earliest gate with an
 * unassigned structural variable; gate < 0 structural variables form
 * no bucket, exactly as upstream). */
static int32_t cf_sob_pick_branch_variable(CfSolver* s) {
  if (!s->sob_built ||
      s->sob_polarity_override.len !=
          (s->variable_count > 0 ? (size_t)s->variable_count : 0)) {
    if (!cf_sob_build(s)) return -1;
  }
  if (s->sob_arm == 1) {
    int32_t best = cf_sob_best_in(s, s->sob_structural_all.data,
                                  s->sob_structural_all.len);
    if (best >= 0) return best;
    best = cf_sob_best_in(s, s->sob_other_vars.data, s->sob_other_vars.len);
    if (best >= 0) return best;
    return cf_sob_best_in(s, s->sob_sim_vars.data, s->sob_sim_vars.len);
  }
  if (s->sob_arm == 2) {
    int32_t best = cf_sob_best_in(s, s->sob_structural_all.data,
                                  s->sob_structural_all.len);
    bool interrupted_pos = false, interrupted_neg = false;
    bool conflict_pos, conflict_neg;
    if (best >= 0) return best;
    best = cf_sob_best_in(s, s->sob_sim_vars.data, s->sob_sim_vars.len);
    if (best < 0)
      return cf_sob_best_in(s, s->sob_other_vars.data, s->sob_other_vars.len);
    s->sob.fallback_invocations++;
    if ((size_t)best < s->sob_polarity_override.len)
      s->sob_polarity_override.data[best] = 0;
    conflict_pos = cf_sob_probe_conflicts(s, best, true, &interrupted_pos);
    conflict_neg = cf_sob_probe_conflicts(s, best, false, &interrupted_neg);
    if (!interrupted_pos && !interrupted_neg &&
        (size_t)best < s->sob_polarity_override.len) {
      if (conflict_pos && !conflict_neg) {
        s->sob_polarity_override.data[best] = -1;
        s->sob.fallback_forced++;
      } else if (conflict_neg && !conflict_pos) {
        s->sob_polarity_override.data[best] = 1;
        s->sob.fallback_forced++;
      } else if (conflict_pos && conflict_neg) {
        s->sob.fallback_both_conflict++;
      }
    }
    return best;
  }
  if (s->sob_arm == 3) {
    int32_t block_gate = -2;
    int block_kind = 0; /* 1 = extra list, 2 = gate bucket */
    int32_t best;
    int32_t sim;
    size_t i;
    if (cf_sob_best_in(s, s->sob_extra_list.data, s->sob_extra_list.len) >= 0) {
      block_gate = -1;
      block_kind = 1;
    } else {
      int32_t bg = -1;
      for (i = 0; i < s->sob_structural_all.len; i++) {
        int32_t v = s->sob_structural_all.data[i];
        int32_t g;
        if (!cf_sob_usable(s, v)) continue;
        g = cf_scope_of(s, v).gate;
        if (g >= 0 && (bg < 0 || g < bg)) bg = g;
      }
      if (bg >= 0) {
        block_gate = bg;
        block_kind = 2;
      }
    }
    if (block_kind == 0) {
      int32_t other;
      best = cf_sob_best_in(s, s->sob_sim_vars.data, s->sob_sim_vars.len);
      other = cf_sob_best_in(s, s->sob_other_vars.data, s->sob_other_vars.len);
      if (cf_sob_better(s, other, best)) best = other;
      return best;
    }
    if (block_kind == 1) {
      best = cf_sob_best_in(s, s->sob_extra_list.data, s->sob_extra_list.len);
    } else {
      best = -1;
      for (i = 0; i < s->sob_structural_all.len; i++) {
        int32_t v = s->sob_structural_all.data[i];
        if (cf_scope_of(s, v).gate != block_gate) continue;
        if (!cf_sob_usable(s, v)) continue;
        if (cf_sob_better(s, v, best)) best = v;
      }
    }
    sim = cf_sob_best_sim_before(s, block_gate);
    if (cf_sob_better(s, sim, best)) best = sim;
    return best;
  }
  return -1;
}

static bool cf_analyze(CfSolver* s, int32_t conflict_clause, CfIntVec* learned,
                       int32_t* backtrack_level, int32_t* lbd) {
  if (s->lrup_enabled) {
    s->lrup_binary_lits.len = 0;
    s->lrup_binary_reasons.len = 0;
  }
  learned->len = 0;
  if (!CfIntVec_push(learned, 0)) {
    s->callback_oom = true;
    s->terminal_error = true;
    return false;
  }
  int paths = 0;
  int32_t pivot = 0;
  int trail_index = (int)s->trail_len - 1;
  int32_t clause_id = conflict_clause;
  CfIntVec* touched = &s->analyze_touched;
  touched->len = 0;
  /* SD0 Tier 2 (synsat.cpp:2517-2525): full-trail and original-conflict
   * role counts at analyze() entry. Observational only. */
  if (s->census_enabled) {
    uint64_t* trail_fields[3] = {&s->stats.sd0_trail_n_struct,
                                 &s->stats.sd0_trail_n_sim,
                                 &s->stats.sd0_trail_n_other};
    uint64_t* conf_fields[3] = {&s->stats.sd0_conf_n_struct,
                                &s->stats.sd0_conf_n_sim,
                                &s->stats.sd0_conf_n_other};
    size_t ti;
    uint32_t ci;
    for (ti = 0; ti < s->trail_len; ti++)
      ++*trail_fields[cf_sd0_role_class(s, cf_abs_lit(s->trail[ti]) - 1)];
    for (ci = 0; ci < s->clauses[conflict_clause].size; ci++)
      ++*conf_fields[cf_sd0_role_class(
          s, cf_abs_lit(s->arena[s->clauses[conflict_clause].offset + ci]) - 1)];
  }
  int current_level = cf_decision_level(s);
  bool bump = !s->vmtf && !s->inprocessing_active; /* synsat.cpp:2532 */
  bool mark_used = s->reduce_policy == CF_RED_CADICAL || s->reduce_policy == CF_RED_KISSAT;
  for (;;) {
    if (mark_used) cf_bump_reason_clause(s, clause_id);
    if (s->callback_oom) return false;
    const int32_t* literals = s->arena + s->clauses[clause_id].offset;
    uint32_t size = s->clauses[clause_id].size;
    int32_t pivot_skip = pivot != 0 ? cf_abs_lit(pivot) - 1 : -1;
    for (uint32_t i = 0; i < size; i++) {
      int32_t lit = literals[i];
      int32_t variable = cf_abs_lit(lit) - 1;
      if (variable == pivot_skip || s->seen.data[variable]) continue;
      int level = s->info[variable].level;
      if (level == 0) continue;
      s->seen.data[variable] = 1;
      if (!CfIntVec_push(touched, variable)) {
        /* variable was marked seen above but never entered touched;
         * clear both it and the touched prefix, mirroring the sibling
         * error paths below. */
        s->seen.data[variable] = 0;
        for (size_t ci = 0; ci < touched->len; ci++) s->seen.data[touched->data[ci]] = 0;
        s->callback_oom = true;
        s->terminal_error = true;
        return false;
      }
      if (bump) cf_bump_variable(s, variable);
      if (level == current_level) ++paths;
      else if (!CfIntVec_push(learned, lit)) {
        for (size_t ci = 0; ci < touched->len; ci++) s->seen.data[touched->data[ci]] = 0;
        s->callback_oom = true;
        s->terminal_error = true;
        return false;
      }
    }
    while (trail_index >= 0 && !s->seen.data[cf_abs_lit(s->trail[trail_index]) - 1]) --trail_index;
    if (trail_index < 0) {
      for (size_t i = 0; i < touched->len; i++) s->seen.data[touched->data[i]] = 0;
      s->callback_oom = true; s->terminal_error = true;
      return false;
    }
    pivot = s->trail[trail_index--];
    int32_t pivot_variable = cf_abs_lit(pivot) - 1;
    s->seen.data[pivot_variable] = 0;
    --paths;
    clause_id = s->info[pivot_variable].reason;
    if (paths > 0 && clause_id < 0) {
      for (size_t i = 0; i < touched->len; i++) s->seen.data[touched->data[i]] = 0;
      s->callback_oom = true; s->terminal_error = true;
      return false;
    }
    if (paths <= 0) break;
  }
  learned->data[0] = -pivot;
  for (size_t i = 0; i < touched->len; i++) s->seen.data[touched->data[i]] = 0;
  s->stats.learned_literals_before_minimization += learned->len;
  if (s->clause_minimization && !cf_minimize_learned_clause(s, learned)) return false;
  if (s->clause_shrinking && !cf_shrink_learned_clause(s, learned)) return false;
  if (s->clause_minimization && !cf_strengthen_learned_clause_binary(s, learned)) return false;
  if (!cf_recompute_learned_quality(s, learned, backtrack_level, lbd)) return false;
  /* synsat.cpp:2588: no reason bumping inside inprocessing either. */
  if ((s->vmtf || s->reason_bumping) && !s->inprocessing_active &&
      !cf_bump_analyzed(s, learned))
    return false;
  return true;
}

/* ---------- pick branch ---------- */
static int32_t cf_pick_branch_variable(CfSolver* s) {
  if (s->sob_arm != 0) return cf_sob_pick_branch_variable(s); /* SOB A/B */
  if (s->vmtf) return cf_vmtf_next_unassigned(s);
  while (s->heap_len > 0) {
    int32_t variable = s->heap_storage[0].variable;
    cf_remove_heap_entry(s, variable);
    if (cf_variable_value(s, variable) == 0 &&
        s->variable_active.data[variable] != CF_VAR_INACTIVE)
      return variable;
  }
  for (int32_t v = 0; v < s->variable_count; v++)
    if (cf_variable_value(s, v) == 0 && s->variable_active.data[v] != CF_VAR_INACTIVE)
      return v;
  return -1;
}

/* ---------- record learned lbd (dynamic restart) ---------- */
static bool cf_record_learned_lbd(CfSolver* s, int32_t lbd) {
  if (s->restart_policy != CF_RST_DYNAMIC_LBD) return true;
  if (s->recent_lbd_window.len == 0) {
    if (!cf_intvec_resize(&s->recent_lbd_window, 64)) return false;
  }
  if (s->global_lbd_samples == 0) s->global_lbd_average = (double)lbd;
  else {
    const double kSlow = 16384.0;
    double alpha = (double)s->global_lbd_samples < kSlow
                       ? 1.0 / (double)(s->global_lbd_samples + 1)
                       : 1.0 / kSlow;
    s->global_lbd_average += alpha * ((double)lbd - s->global_lbd_average);
  }
  s->global_lbd_samples++;
  if (s->recent_lbd_count == s->recent_lbd_window.len)
    s->recent_lbd_sum -= (uint64_t)s->recent_lbd_window.data[s->recent_lbd_next];
  else
    ++s->recent_lbd_count;
  s->recent_lbd_window.data[s->recent_lbd_next] = lbd;
  s->recent_lbd_sum += (uint64_t)lbd;
  s->recent_lbd_next = (s->recent_lbd_next + 1) % s->recent_lbd_window.len;
  return true;
}

/* ---------- reduce / GC ---------- */
static CfStatus cf_garbage_collect(CfSolver* s);
static CfStatus cf_maybe_garbage_collect(CfSolver* s) {
  const size_t kClauseBytes = 40;
  const size_t kHeaderInts = 3;
  /* Scope metadata counts toward the payload (synsat.cpp:3629-3638):
   * 40 B per clause while the metadata vector is non-empty. */
  size_t metadata_per = s->scope_meta_len ? sizeof(CfClauseMeta) : 0;
  size_t arena_ints = s->arena_len - s->clauses_len * (CF_CLAUSE_HEADER - kHeaderInts);
  size_t total_bytes = s->clauses_len * kClauseBytes + arena_ints * sizeof(int32_t) +
                       s->scope_meta_len * sizeof(CfClauseMeta);
  if (total_bytes == 0) return CF_OK;
  size_t dead_bytes = s->dead_clause_count * (kClauseBytes + metadata_per) +
                      s->dead_literal_count * sizeof(int32_t);
  if (dead_bytes >= (total_bytes + 3) / 4) return cf_garbage_collect(s);
  return CF_OK;
}

static int cf_cmp_int_worse(const void* a, const void* b) {
  int32_t x = *(const int32_t*)a, y = *(const int32_t*)b;
  const CfClause* cx = &g_sort_ctx->clauses[x];
  const CfClause* cy = &g_sort_ctx->clauses[y];
  if (cx->lbd != cy->lbd) return cx->lbd > cy->lbd ? -1 : 1;
  if (cx->size != cy->size) return cx->size > cy->size ? -1 : 1;
  return x < y ? -1 : x > y ? 1 : 0;
}
static int cf_cmp_candidate_worse(const void* a, const void* b) {
  const CfReduceCandidate* x = (const CfReduceCandidate*)a;
  const CfReduceCandidate* y = (const CfReduceCandidate*)b;
  if (x->tier != y->tier) return x->tier > y->tier ? -1 : 1;
  if (x->quality != y->quality) return x->quality > y->quality ? -1 : 1;
  if (x->recent != y->recent) return x->recent < y->recent ? -1 : 1;
  return x->clause < y->clause ? -1 : x->clause > y->clause ? 1 : 0;
}
static int cf_cmp_activity_var(const void* a, const void* b) {
  int32_t x = *(const int32_t*)a, y = *(const int32_t*)b;
  double ax = g_sort_ctx->variable_activity.data[x];
  double ay = g_sort_ctx->variable_activity.data[y];
  if (ax != ay) return ax > ay ? -1 : 1;
  return x < y ? -1 : x > y ? 1 : 0;
}

static CfStatus cf_reduce_database_cadical(CfSolver* s, const uint8_t* locked) {
  CfIntVec candidates = s->reduce_candidates;
  candidates.len = 0;
  CfStatus st = CF_OK;
  for (size_t i = 0; i < s->live_long_learned.len; i++) {
    int32_t id = s->live_long_learned.data[i];
    if (locked[id]) continue;
    CfClause* clause = &s->clauses[id];
    uint8_t used = clause->used;
    if (used) clause->used--;
    if (clause->lbd <= 2 && used) continue;
    if (clause->lbd <= 6 && used >= CF_KMAX_USED - 1) continue;
    if (!CfIntVec_push(&candidates, id)) { st = CF_OOM; break; }
  }
  if (st == CF_OK) {
    bool kissat = s->reduce_policy == CF_RED_KISSAT;
    double percent = kissat ? 90.0 - 40.0 / log10((double)(s->reduce_round + 1) + 9.0) : 75.0;
    size_t remove_count =
        (size_t)((double)candidates.len * percent / 100.0);
    CfSolver* saved = g_sort_ctx;
    g_sort_ctx = s;
    if (candidates.len > 1)
      qsort(candidates.data, candidates.len, sizeof(int32_t), cf_cmp_int_worse);
    g_sort_ctx = saved;
    for (size_t i = 0; i < remove_count; i++) {
      int32_t id = candidates.data[i];
      /* Deletion recording (synsat.cpp:3108-3115), in sorted order. */
      if (s->proof_enabled) {
        CfTimer ptiming = cf_timer_begin(&s->stats.proof_record_ns, s->proof_timing);
        const int32_t* dlits = s->arena + s->clauses[id].offset;
        bool pushed = cf_drup_push(s, dlits, s->clauses[id].size, true);
        cf_timer_end(&ptiming);
        if (!pushed) {
          cf_proof_fail(s);
          s->reduce_candidates = candidates;
          return CF_OOM;
        }
        s->proof_deletions++;
      }
      if (s->lrup_enabled && !cf_record_lrup_deletion(s, id)) {
        s->reduce_candidates = candidates;
        return CF_OOM;
      }
      cf_mark_clause_deleted(s, id);
      s->dead_clause_count++;
      s->dead_literal_count += s->clauses[id].size;
      s->active_clause_count--;
      s->stats.deleted++;
    }
    /* erase deleted from live_long_learned (stable) */
    size_t w = 0;
    for (size_t i = 0; i < s->live_long_learned.len; i++) {
      int32_t id = s->live_long_learned.data[i];
      if (!s->clauses[id].deleted) s->live_long_learned.data[w++] = id;
    }
    s->live_long_learned.len = w;
    if (remove_count != 0) st = cf_maybe_garbage_collect(s);
  }
  s->reduce_candidates = candidates;
  if (st != CF_OK) { s->terminal_error = true; return st; }
  s->reduce_round++;
  s->learned_since_reduce = 0;
  double delta = 25.0 * (sqrt((double)s->stats.conflicts) > 1.0
                             ? sqrt((double)s->stats.conflicts) : 1.0);
  double irredundant = (double)s->active_clause_count - (double)s->live_long_learned.len;
  if (irredundant > 1e5) delta *= log10(irredundant / 1e4);
  if (s->reduce_policy == CF_RED_KISSAT)
    delta = 1000.0 * sqrt((double)(s->reduce_round + 1));
  double d = delta > 1.0 ? delta : 1.0;
  s->next_reduce_at = (uint64_t)d;
  return CF_OK;
}

static CfStatus cf_reduce_database(CfSolver* s) {
  /* synsat.cpp:3140: the phase timer excludes proof-record time. */
  CfTimer timing = cf_timer_begin_ex(&s->stats.reduce_database_ns,
                                     &s->stats.proof_record_ns, s->phase_timing);
  CfStatus st = CF_OK;
  if (!cf_u8vec_resize(&s->reduce_locked, s->clauses_len ? s->clauses_len : 1)) {
    cf_timer_end(&timing);
    s->terminal_error = true;
    return CF_OOM;
  }
  memset(s->reduce_locked.data, 0, s->reduce_locked.len);
  uint8_t* locked = s->reduce_locked.data;
  for (size_t i = 0; i < s->trail_len; i++) {
    int32_t reason = s->info[cf_abs_lit(s->trail[i]) - 1].reason;
    if (reason >= 0 && (size_t)reason < s->clauses_len) locked[reason] = 1;
  }
  if (s->reduce_policy == CF_RED_CADICAL || s->reduce_policy == CF_RED_KISSAT) {
    st = cf_reduce_database_cadical(s, locked);
    cf_timer_end(&timing);
    if (st != CF_OK) s->terminal_error = true;
    return st;
  }
  if (s->reduce_policy == CF_RED_SCOPE) {
    /* synsat.cpp:3327-3333: size metadata to clauses, recompute any entry
     * whose role_kinds is still 0. Attach/set-policy keep it sized and
     * computed, so this is a fidelity guard; growth failure is terminal. */
    if (s->scope_meta_len < s->clauses_len) {
      void* next_meta = cf_grow_bytes(s->scope_meta, &s->scope_meta_cap,
                                      s->clauses_len ? s->clauses_len : 1,
                                      sizeof(CfClauseMeta));
      if (next_meta == NULL) {
        cf_timer_end(&timing);
        s->terminal_error = true;
        return CF_OOM;
      }
      s->scope_meta = (CfClauseMeta*)next_meta;
      memset(s->scope_meta + s->scope_meta_len, 0,
             (s->clauses_len - s->scope_meta_len) * sizeof(CfClauseMeta));
      s->scope_meta_len = s->clauses_len;
    }
    for (size_t li = 0; li < s->live_long_learned.len; li++) {
      int32_t id = s->live_long_learned.data[li];
      if (s->scope_meta[id].role_kinds == 0) cf_compute_clause_metadata(s, id);
    }
  }
  /* generic path: Lbd / Size / TieredLbd / Scope */
  CfReduceCandidate* candidates = s->reduce_generic;
  size_t cand_len = 0, cand_cap = s->reduce_generic_cap;
  for (size_t li = 0; li < s->live_long_learned.len && st == CF_OK; li++) {
    int32_t i = s->live_long_learned.data[li];
    cf_flush_clause_uses(s, i);
    CfClause* clause = &s->clauses[i];
    clause->recent_activity *= 0.5;
    if (locked[i]) continue;
    if (s->reduce_policy == CF_RED_TIERED_LBD && clause->tier == CF_TIER_CORE) continue;
    double quality = 0.0;
    if (s->reduce_policy == CF_RED_SIZE) quality = (double)clause->size;
    else if (s->reduce_policy == CF_RED_SCOPE) {
      /* Structural utility (synsat.cpp:3351-3363); larger quality = worse. */
      const CfClauseMeta* meta = &s->scope_meta[i];
      const double structural_cost = 1.0 + (double)meta->gate_scope +
                                     (double)meta->row_scope + (double)meta->role_kinds;
      const double literal_count = (double)clause->size;
      double role_concentration = 0.0;
      for (int r = 0; r < 7; r++) {
        const double fraction = (double)meta->role_histogram[r] / literal_count;
        role_concentration += fraction * fraction;
      }
      const double utility = (1.0 + clause->recent_activity) /
                             ((1.0 + (double)clause->lbd) * (1.0 + literal_count) *
                              structural_cost * (1.0 + role_concentration));
      quality = -utility;
    } else {
      quality = (double)clause->lbd; /* Lbd, TieredLbd */
    }
    CfReduceCandidate cand;
    cand.clause = i;
    cand.tier = s->reduce_policy == CF_RED_TIERED_LBD ? clause->tier : 0;
    cand.quality = quality;
    cand.recent = clause->recent_activity;
    void* next = cf_grow_bytes(candidates, &cand_cap, cand_len + 1, sizeof(CfReduceCandidate));
    if (next == NULL) { st = CF_OOM; break; }
    candidates = (CfReduceCandidate*)next;
    candidates[cand_len++] = cand;
  }
  if (st == CF_OK) {
    size_t remove_count = cand_len / 2;
    if (cand_len > 1) qsort(candidates, cand_len, sizeof(CfReduceCandidate), cf_cmp_candidate_worse);
    for (size_t i = 0; i < remove_count; i++) {
      int32_t id = candidates[i].clause;
      /* Deletion recording (synsat.cpp:3207-3216), in sorted order. */
      if (s->proof_enabled) {
        CfTimer ptiming = cf_timer_begin(&s->stats.proof_record_ns, s->proof_timing);
        const int32_t* dlits = s->arena + s->clauses[id].offset;
        bool pushed = cf_drup_push(s, dlits, s->clauses[id].size, true);
        cf_timer_end(&ptiming);
        if (!pushed) { cf_proof_fail(s); st = CF_OOM; break; }
        s->proof_deletions++;
      }
      if (s->lrup_enabled && !cf_record_lrup_deletion(s, id)) { st = CF_OOM; break; }
      cf_mark_clause_deleted(s, id);
      s->dead_clause_count++;
      s->dead_literal_count += s->clauses[id].size;
      s->active_clause_count--;
      s->stats.deleted++;
    }
    size_t w = 0;
    for (size_t i = 0; i < s->live_long_learned.len; i++) {
      int32_t id = s->live_long_learned.data[i];
      if (!s->clauses[id].deleted) s->live_long_learned.data[w++] = id;
    }
    s->live_long_learned.len = w;
    if (remove_count != 0 && st == CF_OK) st = cf_maybe_garbage_collect(s);
  }
  s->reduce_generic = candidates;
  s->reduce_generic_len = cand_len;
  s->reduce_generic_cap = cand_cap;
  cf_timer_end(&timing);
  if (st != CF_OK) { s->terminal_error = true; return st; }
  s->reduce_round++;
  s->learned_since_reduce = 0;
  s->next_reduce_at += s->reduce_increment != 0 ? s->reduce_increment
                                                : (s->next_reduce_at / 2 > 1 ? s->next_reduce_at / 2 : 1);
  return CF_OK;
}

static CfStatus cf_garbage_collect(CfSolver* s) {
  CfTimer timing = cf_timer_begin(&s->stats.garbage_collect_ns, s->phase_timing);
  CfStatus st = CF_OK;
  bool occ_rebuild_failed = false;
  size_t old_count = s->clauses_len;
  /* reusable owned scratch (Stage B); synced back at the single exit */
  int32_t* remap = s->gc_remap;
  size_t remap_cap = s->gc_remap_cap;
  {
    void* next = cf_grow_bytes(remap, &remap_cap, old_count ? old_count : 1, sizeof(int32_t));
    if (next == NULL) st = CF_OOM; else remap = (int32_t*)next;
  }
  CfClause* compact_clauses = s->gc_compact_clauses;
  size_t compact_clauses_cap = s->gc_compact_clauses_cap;
  CfClauseMeta* compact_meta = s->gc_compact_meta;
  size_t compact_meta_cap = s->gc_compact_meta_cap;
  bool meta_active = s->scope_meta_len > 0;
  if (meta_active) {
    void* next = cf_grow_bytes(compact_meta, &compact_meta_cap,
                               (size_t)s->active_clause_count ? (size_t)s->active_clause_count : 1,
                               sizeof(CfClauseMeta));
    if (next == NULL) st = CF_OOM; else compact_meta = (CfClauseMeta*)next;
  }
  {
    void* next = cf_grow_bytes(compact_clauses, &compact_clauses_cap,
                               (size_t)s->active_clause_count ? (size_t)s->active_clause_count : 1,
                               sizeof(CfClause));
    if (next == NULL) st = CF_OOM; else compact_clauses = (CfClause*)next;
  }
  CfIntVec compact_literals = s->gc_compact_literals;
  compact_literals.len = 0;
  /* LRUP refs compact alongside the clauses (synsat.cpp:3239-3253). */
  CfI64Vec compact_refs = s->gc_compact_refs;
  compact_refs.len = 0;
  bool refs_active = s->lrup_enabled;
  if (refs_active && st == CF_OK &&
      !CfI64Vec_reserve(&compact_refs,
                        (size_t)s->active_clause_count ? (size_t)s->active_clause_count : 1))
    st = CF_OOM;
  CfIntVec placement = s->gc_placement;
  placement.len = 0;
  CfU8Vec placed = s->gc_placed;
  placed.len = 0;
  CfIntVec order = s->gc_order;
  order.len = 0;
  size_t live_lit_count = 0;
  if (st == CF_OK) {
    memset(remap, 0xFF, old_count * sizeof(int32_t));
    for (size_t i = 0; i < old_count; i++)
      if (!s->clauses[i].deleted) live_lit_count += CF_CLAUSE_HEADER + s->clauses[i].size;
    /* Reserve skipped at zero live literals: CfIntVec_reserve reports
     * failure for need 0 on a NULL buffer (cf_grow_bytes returns the
     * NULL data), and inprocessing can delete every clause before
     * finish_inprocessing's GC (plain CDCL never reaches zero live
     * clauses). The C++ vector reserve(0) is a no-op. */
    if (live_lit_count > 0 && !CfIntVec_reserve(&compact_literals, live_lit_count))
      st = CF_OOM;
  }
  if (st == CF_OK) {
    /* assign new ids in id order */
    int32_t next_id = 0;
    for (size_t old_id = 0; old_id < old_count; old_id++) {
      if (s->clauses[old_id].deleted) continue;
      remap[old_id] = next_id;
      compact_clauses[next_id] = s->clauses[old_id];
      if (meta_active) compact_meta[next_id] = s->scope_meta[old_id];
      if (refs_active) compact_refs.data[next_id] = s->lrup_refs.data[old_id];
      next_id++;
    }
    if (refs_active) compact_refs.len = (size_t)next_id;
  }
  if (st == CF_OK) {
    if (s->arena_watch_order) {
      if (!cf_u8vec_resize(&placed, old_count)) st = CF_OOM;
      if (st == CF_OK && s->vmtf) {
        for (int32_t v = s->vmtf_last; v >= 0; v = s->vmtf_prev.data[v]) {
          if (!CfIntVec_push(&order, v)) { st = CF_OOM; break; }
        }
      }
      if (st == CF_OK && order.len != (size_t)s->variable_count) {
        order.len = 0;
        for (int32_t v = 0; v < s->variable_count; v++)
          if (!CfIntVec_push(&order, v)) { st = CF_OOM; break; }
        if (st == CF_OK && order.len > 1) {
          CfSolver* saved = g_sort_ctx;
          g_sort_ctx = s;
          qsort(order.data, order.len, sizeof(int32_t), cf_cmp_activity_var);
          g_sort_ctx = saved;
        }
      }
      for (int sign = -1; sign <= 1 && st == CF_OK; sign += 2) {
        for (size_t oi = 0; oi < order.len && st == CF_OK; oi++) {
          int32_t v = order.data[oi];
          int32_t likely = s->saved_phase.data[v] >= 0 ? v + 1 : -(v + 1);
          size_t list_index = (size_t)cf_literal_index_of(-sign * likely);
          CfClauseList* seg = &s->watch_lists[list_index].clauses;
          const CfWatcher* list = (seg->capacity & CF_CLAUSE_DIRECT)
                                      ? seg->u.data
                                      : s->watcher_pool + seg->u.begin;
          for (uint32_t wi = 0; wi < seg->size; wi++) {
            uint32_t ref = list[wi].ref;
            if (ref < CF_CLAUSE_HEADER || ref >= s->arena_len) continue;
            int32_t old_id = s->arena[ref - CF_CLAUSE_HEADER];
            if (old_id < 0 || (size_t)old_id >= old_count) continue;
            if (placed.data[old_id] || remap[old_id] < 0) continue;
            placed.data[old_id] = 1;
            if (!CfIntVec_push(&placement, old_id)) { st = CF_OOM; break; }
          }
        }
      }
      if (st == CF_OK) {
        for (size_t old_id = 0; old_id < old_count; old_id++)
          if (remap[old_id] >= 0 && !placed.data[old_id]) {
            if (!CfIntVec_push(&placement, (int32_t)old_id)) { st = CF_OOM; break; }
          }
      }
    } else {
      for (size_t old_id = 0; old_id < old_count; old_id++)
        if (remap[old_id] >= 0 && !CfIntVec_push(&placement, (int32_t)old_id)) { st = CF_OOM; break; }
    }
  }
  if (st == CF_OK) {
    for (size_t pi = 0; pi < placement.len; pi++) {
      int32_t old_id = placement.data[pi];
      const CfClause* old_clause = &s->clauses[old_id];
      int32_t new_id = remap[old_id];
      const int32_t* old_header = s->arena + old_clause->offset - CF_CLAUSE_HEADER;
      int32_t hdr[4];
      hdr[0] = new_id; hdr[1] = old_header[1]; hdr[2] = old_header[2]; hdr[3] = old_header[CF_HEADER_USES];
      /* reserve whole room then store (push per int is fine too) */
      for (int h = 0; h < 4; h++)
        if (!CfIntVec_push(&compact_literals, hdr[h])) { st = CF_OOM; break; }
      if (st != CF_OK) break;
      compact_clauses[new_id].offset = (uint32_t)compact_literals.len;
      const int32_t* old_begin = s->arena + old_clause->offset;
      if (!CfIntVec_reserve(&compact_literals, compact_literals.len + old_clause->size)) { st = CF_OOM; break; }
      memcpy(compact_literals.data + compact_literals.len, old_begin,
             old_clause->size * sizeof(int32_t));
      compact_literals.len += old_clause->size;
    }
  }
  /* validate before mutating */
  if (st == CF_OK) {
    for (size_t i = 0; i < s->info_len && st == CF_OK; i++) {
      int32_t reason = s->info[i].reason;
      if (reason < 0) continue;
      if ((size_t)reason >= old_count || remap[reason] < 0) st = CF_CONFIG;
    }
    for (size_t i = 0; st == CF_OK && i < s->live_long_learned.len; i++) {
      int32_t id = s->live_long_learned.data[i];
      if (id < 0 || (size_t)id >= old_count || remap[id] < 0) st = CF_CONFIG;
    }
  }
  if (st == CF_OK) {
    /* filter pending root units with deleted clauses */
    size_t w = 0;
    for (size_t i = 0; i < s->pending_len; i++) {
      int32_t old_id = s->pending_root_units[i].clause;
      if (old_id >= 0 && (size_t)old_id < old_count && remap[old_id] >= 0)
        s->pending_root_units[w++] = s->pending_root_units[i];
    }
    s->pending_len = w;
    for (size_t i = 0; i < s->info_len; i++)
      if (s->info[i].reason >= 0) s->info[i].reason = remap[s->info[i].reason];
    for (size_t i = 0; i < s->live_long_learned.len; i++)
      s->live_long_learned.data[i] = remap[s->live_long_learned.data[i]];
    for (size_t i = 0; i < s->pending_len; i++)
      s->pending_root_units[i].clause = remap[s->pending_root_units[i].clause];

    CfClause* old_clauses = s->clauses;
    size_t old_clauses_cap = s->clauses_cap;
    int32_t* old_arena = s->arena;
    size_t old_arena_len = s->arena_len;
    (void)old_clauses_cap;
    s->clauses = compact_clauses;
    compact_clauses = NULL;
    compact_clauses_cap = 0;
    s->clauses_len = (size_t)s->active_clause_count;
    s->clauses_cap = s->clauses_len ? s->clauses_len : 1;
    s->arena = compact_literals.data;
    s->arena_len = compact_literals.len;
    s->arena_cap = compact_literals.cap;
    compact_literals.data = NULL;
    compact_literals.len = 0;
    compact_literals.cap = 0;
    s->active_clause_count = (int32_t)s->clauses_len;
    if (meta_active) {
      cfp_free(s->scope_meta);
      s->scope_meta = compact_meta;
      /* compact_meta_cap is the compact buffer's true capacity (tracked
       * through cf_grow_bytes above); the pre-GC scope_meta_cap belongs
       * to the freed buffer and must not carry over, or the next attach
       * growth check would accept the undersized compact buffer. */
      s->scope_meta_cap = compact_meta_cap;
      s->scope_meta_len = s->clauses_len;
      compact_meta = NULL;
      compact_meta_cap = 0;
    }
    if (refs_active) {
      cfp_free(s->lrup_refs.data);
      s->lrup_refs = compact_refs;
      compact_refs.data = NULL;
      compact_refs.len = 0;
      compact_refs.cap = 0;
    }

    /* synsat.cpp:3553: clause ids/arena were remapped, so occurrence
     * lists must be rebuilt from the compacted clauses. Deferred
     * failure reporting keeps watch compaction below consistent.
     * Terminal containment (item 8 review): a rebuild failure sets
     * the sticky callback_oom+terminal_error inside
     * cf_subocc_rebuild, GC increments are suppressed below, and the
     * deferred CF_OOM here returns PROP_OOM from every caller
     * (solve entry rejects terminal_error before any verdict), so no
     * verdict can be produced from the inconsistent CSR state.
     * Aborting GC midway instead would leave watch lists pointing at
     * pre-remap ids, which is strictly worse. */
    if (s->clause_subsumption && !cf_subocc_rebuild(s)) occ_rebuild_failed = true;
    s->occ_cache_valid = false; /* clause ids remapped (synsat.cpp:3383) */

    /* compact watcher lists in place (old arena needed for old ids) */
    for (size_t list_index = 0; list_index < s->watch_lists_len; list_index++) {
      CfClauseList* seg = &s->watch_lists[list_index].clauses;
      if (seg->size == 0) continue;
      CfWatcher* list = (seg->capacity & CF_CLAUSE_DIRECT) ? seg->u.data
                                                           : s->watcher_pool + seg->u.begin;
      int32_t watched_literal = (list_index & 1U)
          ? (int32_t)(list_index / 2 + 1)
          : -(int32_t)(list_index / 2 + 1);
      size_t wr = 0;
      for (uint32_t rd = 0; rd < seg->size; rd++) {
        CfWatcher old = list[rd];
        if (old.ref < CF_CLAUSE_HEADER || old.ref >= old_arena_len) continue;
        int32_t old_id = old_arena[old.ref - CF_CLAUSE_HEADER];
        if (old_id < 0 || (size_t)old_id >= old_count) continue;
        int32_t new_id = remap[old_id];
        if (new_id < 0) continue;
        CfClause* clause = &s->clauses[new_id];
        if (clause->size < 3) continue;
        const int32_t* literals = s->arena + clause->offset;
        int32_t other;
        if (literals[0] == watched_literal) other = literals[1];
        else if (literals[1] == watched_literal) other = literals[0];
        else continue;
        list[wr].ref = clause->offset;
        list[wr].blocker = other;
        wr++;
        s->stats.watcher_clause_remaps++;
      }
      seg->size = (uint32_t)wr;
    }
    for (size_t list_index = 0; list_index < s->watch_lists_len; list_index++) {
      CfWatchSegment* seg = &s->watch_lists[list_index].binary;
      if (seg->size == 0) continue;
      CfBinaryImplication* list = s->binary_pool + seg->begin;
      int32_t falsified_literal = (list_index & 1U)
          ? -(int32_t)(list_index / 2 + 1)
          : (int32_t)(list_index / 2 + 1);
      size_t wr = 0;
      for (uint32_t rd = 0; rd < seg->size; rd++) {
        CfBinaryImplication old = list[rd];
        if (old.reason < 0 || (size_t)old.reason >= old_count) continue;
        int32_t new_id = remap[old.reason];
        if (new_id < 0) continue;
        const CfClause* clause = &s->clauses[new_id];
        if (clause->size != 2) continue;
        int32_t first = cf_clause_lit(s, new_id, 0);
        int32_t second = cf_clause_lit(s, new_id, 1);
        bool forward = -first == falsified_literal && second == old.implied;
        bool reverse = -second == falsified_literal && first == old.implied;
        if (!forward && !reverse) continue;
        list[wr].implied = old.implied;
        list[wr].reason = new_id;
        wr++;
        s->stats.binary_clause_remaps++;
      }
      seg->size = (uint32_t)wr;
    }
    cfp_free(old_clauses);
    cfp_free(old_arena);
    s->dead_clause_count = 0;
    s->dead_literal_count = 0;
    if (occ_rebuild_failed) {
      st = CF_OOM;
    } else {
      s->stats.garbage_collections++;
      s->stats.clauses_relocated += s->clauses_len;
    }
  }
  s->gc_remap = remap;
  s->gc_remap_cap = remap_cap;
  s->gc_compact_clauses = compact_clauses;
  s->gc_compact_clauses_cap = compact_clauses_cap;
  s->gc_compact_meta = compact_meta;
  s->gc_compact_meta_cap = compact_meta_cap;
  s->gc_compact_literals = compact_literals;
  s->gc_compact_refs = compact_refs;
  s->gc_placement = placement;
  s->gc_placed = placed;
  s->gc_order = order;
  cf_timer_end(&timing);
  if (st != CF_OK) s->terminal_error = true;
  return st;
}

/* ---------- propagate wrapper ---------- */
int32_t cf_propagate_now(CfSolver* s) {
  CfTimer timing = cf_timer_begin(&s->stats.propagate_ns, s->phase_timing);
  int32_t result = cf_propagate(s);
  cf_timer_end(&timing);
  return result;
}

/* ---------- binary implication simplification (synsat.cpp:3685-3759) --- */
/* CSR binary graph: node = literal_index, edges packed by source node in
 * clause-id order (same per-node order as the baseline vector-of-vectors
 * push_back build). BFS excluded-clause/deleted checks read live clause
 * flags, so clauses simplified earlier in the pass drop out of reach. */
typedef struct {
  CfSolver* s;
  const uint32_t* goff;
  const int32_t* gtgt;
  const int32_t* gclause;
  size_t node_count;
  size_t edge_total;
  CfU32Vec* seen;
  uint32_t stamp;
  CfIntVec* queue;
} CfBinGraph;
static bool cf_reachable_without(CfBinGraph* g, int32_t source, int32_t target,
                                 int32_t excluded_clause) {
  CfSolver* s = g->s;
  if (++g->stamp == 0) {
    memset(g->seen->data, 0, g->seen->len * sizeof(uint32_t));
    g->stamp = 1;
  }
  g->queue->len = 0;
  g->seen->data[source] = g->stamp;
  if (!CfIntVec_push(g->queue, source)) {
    s->callback_oom = true;
    s->terminal_error = true;
    return false;
  }
  for (size_t head = 0; head < g->queue->len; head++) {
    int32_t node = g->queue->data[head];
    size_t begin = g->goff[node];
    size_t end = (size_t)node + 1 < g->node_count ? g->goff[node + 1] : g->edge_total;
    for (size_t e = begin; e < end; e++) {
      int32_t eclause = g->gclause[e];
      if (eclause == excluded_clause) continue;
      if (eclause < 0 || (size_t)eclause >= s->clauses_len ||
          s->clauses[eclause].deleted)
        continue;
      int32_t etarget = g->gtgt[e];
      if (etarget == target) return true;
      if (g->seen->data[etarget] != g->stamp) {
        g->seen->data[etarget] = g->stamp;
        if (!CfIntVec_push(g->queue, etarget)) {
          s->callback_oom = true;
          s->terminal_error = true;
          return false;
        }
      }
    }
  }
  return false;
}
static CfStatus cf_simplify_binary_implications(CfSolver* s) {
  CfU32Vec goff;
  CfU32Vec gcnt;
  CfU32Vec seen;
  CfIntVec gtgt;
  CfIntVec gclause;
  CfIntVec queue;
  CfU8Vec locked;
  CfStatus st = CF_OK;
  bool changed = false;
  size_t node_count = s->watch_lists_len;
  size_t edge_total = 0;
  CfBinGraph g;
  memset(&goff, 0, sizeof(goff));
  memset(&gcnt, 0, sizeof(gcnt));
  memset(&seen, 0, sizeof(seen));
  memset(&gtgt, 0, sizeof(gtgt));
  memset(&gclause, 0, sizeof(gclause));
  memset(&queue, 0, sizeof(queue));
  memset(&locked, 0, sizeof(locked));
  s->binary_implication_simplification_pending = false;
  if (!cf_u32vec_resize(&gcnt, node_count ? node_count : 1)) goto oom;
  for (size_t id = 0; id < s->clauses_len; id++) {
    const CfClause* clause = &s->clauses[id];
    if (clause->deleted || clause->size != 2) continue;
    int32_t first = cf_clause_lit(s, (int32_t)id, 0);
    int32_t second = cf_clause_lit(s, (int32_t)id, 1);
    int32_t a = cf_literal_index_of(-first);
    int32_t b = cf_literal_index_of(-second);
    /* uint32 overflow guards (item 9; same terminal-error pattern as
     * the subocc guards): a per-node count or the packed offset
     * total must never silently truncate above UINT32_MAX. */
    if (a >= 0 && (size_t)a < node_count) {
      if (gcnt.data[a] >= UINT32_MAX) goto oom;
      gcnt.data[a]++;
    }
    if (b >= 0 && (size_t)b < node_count) {
      if (gcnt.data[b] >= UINT32_MAX) goto oom;
      gcnt.data[b]++;
    }
  }
  if (!cf_u32vec_resize(&goff, node_count ? node_count : 1)) goto oom;
  for (size_t i = 0; i < node_count; i++) {
    if (edge_total > (size_t)UINT32_MAX) goto oom;
    goff.data[i] = (uint32_t)edge_total;
    edge_total += (size_t)gcnt.data[i];
  }
  if (edge_total > (size_t)UINT32_MAX) goto oom;
  if (!cf_intvec_resize(&gtgt, edge_total ? edge_total : 1)) goto oom;
  if (!cf_intvec_resize(&gclause, edge_total ? edge_total : 1)) goto oom;
  if (node_count > 0) memset(gcnt.data, 0, node_count * sizeof(uint32_t));
  for (size_t id = 0; id < s->clauses_len; id++) {
    const CfClause* clause = &s->clauses[id];
    if (clause->deleted || clause->size != 2) continue;
    int32_t first = cf_clause_lit(s, (int32_t)id, 0);
    int32_t second = cf_clause_lit(s, (int32_t)id, 1);
    int32_t a = cf_literal_index_of(-first);
    int32_t b = cf_literal_index_of(-second);
    if (a >= 0 && (size_t)a < node_count) {
      size_t pos = (size_t)goff.data[a] + gcnt.data[a]++;
      gtgt.data[pos] = cf_literal_index_of(second);
      gclause.data[pos] = (int32_t)id;
    }
    if (b >= 0 && (size_t)b < node_count) {
      size_t pos = (size_t)goff.data[b] + gcnt.data[b]++;
      gtgt.data[pos] = cf_literal_index_of(first);
      gclause.data[pos] = (int32_t)id;
    }
  }
  if (!cf_u32vec_resize(&seen, node_count ? node_count : 1)) goto oom;
  if (!CfIntVec_reserve(&queue, node_count)) goto oom;
  if (!cf_u8vec_resize(&locked, s->clauses_len ? s->clauses_len : 1)) goto oom;
  for (size_t i = 0; i < s->trail_len; i++) {
    int32_t var = cf_abs_lit(s->trail[i]) - 1;
    if (var < 0 || (size_t)var >= s->info_len) continue;
    int32_t reason = s->info[var].reason;
    if (reason >= 0 && (size_t)reason < s->clauses_len) locked.data[reason] = 1;
  }
  g.s = s;
  g.goff = goff.data;
  g.gtgt = gtgt.data;
  g.gclause = gclause.data;
  g.node_count = node_count;
  g.edge_total = edge_total;
  g.seen = &seen;
  g.stamp = 0;
  g.queue = &queue;
  for (size_t id = 0; id < s->clauses_len; id++) {
    const CfClause* clause = &s->clauses[id];
    if (clause->deleted || clause->size != 2 || locked.data[id] || clause->native_reason)
      continue;
    int32_t first = cf_clause_lit(s, (int32_t)id, 0);
    int32_t second = cf_clause_lit(s, (int32_t)id, 1);
    uint32_t csize = clause->size;
    bool reach = cf_reachable_without(&g, cf_literal_index_of(-first),
                                      cf_literal_index_of(second), (int32_t)id);
    if (s->terminal_error) goto oom;
    if (!reach)
      reach = cf_reachable_without(&g, cf_literal_index_of(-second),
                                   cf_literal_index_of(first), (int32_t)id);
    if (s->terminal_error) goto oom;
    if (reach) {
      /* LRUP deletion only (synsat.cpp:3573): DRUP logs no step here,
       * matching cdcl -- the checker simply keeps the input clause. */
      if (s->lrup_enabled && !cf_record_lrup_deletion(s, (int32_t)id)) goto oom;
      cf_mark_clause_deleted(s, (int32_t)id);
      s->dead_clause_count++;
      s->dead_literal_count += csize;
      s->active_clause_count--;
      s->stats.binary_clauses_simplified++;
      changed = true;
    }
  }
  CfU32Vec_free(&goff);
  CfU32Vec_free(&gcnt);
  CfU32Vec_free(&seen);
  CfIntVec_free(&gtgt);
  CfIntVec_free(&gclause);
  CfIntVec_free(&queue);
  CfU8Vec_free(&locked);
  if (changed) st = cf_garbage_collect(s);
  return st;
oom:
  CfU32Vec_free(&goff);
  CfU32Vec_free(&gcnt);
  CfU32Vec_free(&seen);
  CfIntVec_free(&gtgt);
  CfIntVec_free(&gclause);
  CfIntVec_free(&queue);
  CfU8Vec_free(&locked);
  s->callback_oom = true;
  s->terminal_error = true;
  return CF_OOM;
}

/* ---------- assumption core (synsat.cpp:3585-3644) ---------- */
/* Explicit-stack implication walk from a conflict: every decision-level
 * variable reached whose reason is -1 is an assumption; it is reported
 * once (literal-index stamp), in walk order. Level-0 variables stop the
 * walk. Reverse-push + mark-at-pop reproduces the recursive pre-order.
 * Allocation failure sets the sticky terminal error; false means the
 * triggering solve must return CF_PROP_OOM instead of a verdict. */
static bool cf_begin_core_walk(CfSolver* s) {
  if (s->core_seen.len < (size_t)s->variable_count) {
    if (!cf_u32vec_resize(&s->core_seen, (size_t)s->variable_count)) {
      s->callback_oom = true;
      s->terminal_error = true;
      return false;
    }
  }
  if (++s->core_stamp == 0) {
    if (s->core_seen.len > 0)
      memset(s->core_seen.data, 0, s->core_seen.len * sizeof(uint32_t));
    s->core_stamp = 1;
  }
  return true;
}
static void cf_collect_core_from_variable(CfSolver* s, int32_t start) {
  CfIntVec* stack = &s->core_stack;
  stack->len = 0;
  if (!CfIntVec_push(stack, start)) {
    s->callback_oom = true;
    s->terminal_error = true;
    return;
  }
  while (stack->len > 0) {
    int32_t variable = stack->data[--stack->len];
    if (variable < 0 || variable >= s->variable_count ||
        s->core_seen.data[variable] == s->core_stamp)
      continue;
    s->core_seen.data[variable] = s->core_stamp;
    int level = s->info[variable].level;
    if (level <= 0) continue;
    int32_t reason = s->info[variable].reason;
    if (reason < 0) {
      if ((size_t)level < s->assumption_by_level.len) {
        int32_t assumption = s->assumption_by_level.data[level];
        if (assumption != 0) {
          size_t index = (size_t)cf_literal_index_of(assumption);
          size_t seen_size = 2 * (size_t)s->variable_count;
          if (s->assumption_seen.len < seen_size &&
              !cf_u32vec_resize(&s->assumption_seen, seen_size)) {
            s->callback_oom = true;
            s->terminal_error = true;
            return;
          }
          if (s->assumption_seen.data[index] != s->assumption_stamp) {
            s->assumption_seen.data[index] = s->assumption_stamp;
            if (!CfIntVec_push(&s->assumption_core, assumption)) {
              s->callback_oom = true;
              s->terminal_error = true;
              return;
            }
          }
        }
      }
      continue;
    }
    for (int32_t position = (int32_t)cf_clause_size(s, reason) - 1; position >= 0;
         --position) {
      int32_t literal = cf_clause_lit(s, reason, (size_t)position);
      if (cf_lit_value(s, literal) < 0) {
        if (!CfIntVec_push(stack, cf_abs_lit(literal) - 1)) {
          s->callback_oom = true;
          s->terminal_error = true;
          return;
        }
      }
    }
  }
}
static void cf_collect_core_from_clause(CfSolver* s, int32_t clause_id) {
  if (clause_id < 0) return;
  if (!cf_begin_core_walk(s)) return;
  uint32_t size = cf_clause_size(s, clause_id);
  for (uint32_t position = 0; position < size; position++) {
    int32_t literal = cf_clause_lit(s, clause_id, position);
    if (cf_lit_value(s, literal) < 0)
      cf_collect_core_from_variable(s, cf_abs_lit(literal) - 1);
  }
}

/* ---------- solve ---------- */
static int cf_solve_internal(CfSolver* s, const int32_t* assumptions, size_t n_assumptions) {
  s->model.len = 0;
  s->assumption_core.len = 0;
  s->last_core_reference = 0; /* synsat.cpp:3761 */
  if (++s->assumption_stamp == 0) {
    if (s->assumption_seen.len > 0)
      memset(s->assumption_seen.data, 0,
             s->assumption_seen.len * sizeof(uint32_t));
    s->assumption_stamp = 1;
  }
  if (s->terminal_error) return CF_PROP_OOM;
  if (!s->consistent) { s->last_result = CF_RESULT_UNSAT; return CF_RESULT_UNSAT; }
  cf_cancel_until(s, 0);
  if (s->binary_implication_simplification &&
      s->binary_implication_simplification_pending) {
    CfStatus sst = cf_simplify_binary_implications(s);
    if (sst == CF_OOM) return CF_PROP_OOM;
    if (sst != CF_OK) return CF_PROP_CONFIG;
  }
  /* Scope-policy clause metadata refresh (synsat.cpp:3773-3777): scopes
   * set since the last solve mark it dirty; recompute once here. */
  if (s->scope_metadata_dirty) {
    if (s->scope_meta_len < s->clauses_len) {
      void* next = cf_grow_bytes(s->scope_meta, &s->scope_meta_cap,
                                 s->clauses_len ? s->clauses_len : 1,
                                 sizeof(CfClauseMeta));
      if (next == NULL) { s->callback_oom = true; s->terminal_error = true; return CF_PROP_OOM; }
      s->scope_meta = (CfClauseMeta*)next;
      memset(s->scope_meta + s->scope_meta_len, 0,
             (s->clauses_len - s->scope_meta_len) * sizeof(CfClauseMeta));
      s->scope_meta_len = s->clauses_len;
    }
    for (size_t id = 0; id < s->clauses_len; id++)
      cf_compute_clause_metadata(s, (int32_t)id);
    s->scope_metadata_dirty = false;
    if (s->terminal_error || s->callback_oom) return CF_PROP_OOM;
  }
  /* assumption_by_level reset (synsat.cpp:3762 assign(1,0)); capacity kept. */
  if (!CfIntVec_reserve(&s->assumption_by_level, 1)) {
    s->callback_oom = true;
    s->terminal_error = true;
    return CF_PROP_OOM;
  }
  s->assumption_by_level.len = 1;
  s->assumption_by_level.data[0] = 0;
  uint64_t start_conflicts = s->stats.conflicts;
  cf_ip_arm_stall(s); /* synsat.cpp:3781-3794 (no-op while stall off) */
  uint64_t start_propagations = s->stats.propagations;
  bool reapplied_after_exchange = false;
reapply_assumptions: /* synsat.cpp:3796 (clause-exchange jump target) */
  /* Pending root units learned under assumptions at a backtrack level
   * above 0 (synsat.cpp:3804-3818): consequences of the clauses alone,
   * re-enqueued at the root; a false one refutes the clause set itself
   * (empty core). Deleted clauses are skipped (GC remaps live ones). */
  for (size_t i = 0; i < s->pending_len; i++) {
    CfPendingUnit unit = s->pending_root_units[i];
    if (unit.clause < 0 || (size_t)unit.clause >= s->clauses_len) continue;
    if (s->clauses[unit.clause].deleted) continue;
    if (cf_lit_value(s, unit.lit) < 0) {
      if (s->lrup_enabled && !cf_record_lrup_conflict(s, unit.clause, NULL, 0))
        return CF_PROP_OOM;
      s->consistent = false;
      s->last_result = CF_RESULT_UNSAT;
      s->pending_len = 0;
      return CF_RESULT_UNSAT;
    }
    if (!cf_enqueue(s, unit.lit, unit.clause) &&
        (s->terminal_error || s->callback_oom))
      return CF_PROP_OOM;
  }
  s->pending_len = 0;
  if (!reapplied_after_exchange) start_propagations = s->stats.propagations;
  int32_t conflict = cf_propagate_now(s);
  if (conflict == CF_ABORTED) return CF_RESULT_UNKNOWN;
  if (conflict == CF_PROP_OOM) return CF_PROP_OOM;
  if (conflict >= 0) {
    if (s->terminal_error || s->callback_oom) return CF_PROP_OOM;
    if (s->lrup_enabled && !cf_record_lrup_conflict(s, conflict, NULL, 0))
      return CF_PROP_OOM;
    s->consistent = false;
    s->last_result = CF_RESULT_UNSAT;
    return CF_RESULT_UNSAT;
  }
  /* Preprocessing / due inprocess round at solve start
   * (synsat.cpp:3829-3842): the first round of a solve runs as
   * preprocessing whenever inprocessing is enabled and not yet run;
   * later solves run a due round here too. Assumption variables are
   * frozen so they keep their meaning. */
  if (cf_inprocessing_enabled(s) &&
      (!s->preprocessed || s->stats.conflicts >= s->next_inprocess_at)) {
    for (size_t ai = 0; ai < n_assumptions; ai++) {
      int32_t literal = assumptions[ai];
      if (literal != 0 && cf_abs_lit(literal) <= s->variable_count) {
        int32_t av = cf_abs_lit(literal);
        if ((size_t)av <= s->frozen.len) s->frozen.data[av - 1] = 1;
      }
    }
    bool preprocessing = !s->preprocessed;
    s->preprocessed = true;
    if (!cf_run_inprocess(s, preprocessing)) {
      if (s->terminal_error || s->callback_oom) return CF_PROP_OOM;
      s->last_result = CF_RESULT_UNSAT;
      return CF_RESULT_UNSAT;
    }
    if (cf_solver_is_interrupted(s)) return CF_RESULT_UNKNOWN;
    if (s->terminal_error) return CF_PROP_OOM;
  }
  int assumption_level = cf_decision_level(s);
  /* Push assumptions as decisions (synsat.cpp:3844-3887). Already-true
   * assumptions open no level; an already-false one (root or propagated)
   * collects the implied assumptions plus itself as the core. Every UNSAT
   * exit collects BEFORE cancel_until(0) (the walk reads the live trail)
   * and leaves learned clauses intact for the next incremental solve. */
  if (n_assumptions > 0) {
    for (size_t ai = 0; ai < n_assumptions; ai++) {
      int32_t literal = assumptions[ai];
      if (literal == 0) continue;
      if (!cf_ensure_variable_bool(s, cf_abs_lit(literal), true))
        return CF_PROP_OOM;
      int value = cf_lit_value(s, literal);
      if (value > 0) continue;
      if (value < 0) {
        if (!cf_begin_core_walk(s)) return CF_PROP_OOM;
        cf_collect_core_from_variable(s, cf_abs_lit(literal) - 1);
        if (!CfIntVec_push(&s->assumption_core, literal) ||
            s->terminal_error || s->callback_oom)
          return CF_PROP_OOM;
        if (s->lrup_enabled &&
            !cf_record_lrup_conflict(s, s->info[cf_abs_lit(literal) - 1].reason,
                                     assumptions, n_assumptions))
          return CF_PROP_OOM;
        cf_cancel_until(s, 0);
        s->last_result = CF_RESULT_UNSAT;
        return CF_RESULT_UNSAT;
      }
      if (!cf_new_decision_level_bool(s)) return CF_PROP_OOM;
      int level = cf_decision_level(s);
      if (!cf_intvec_resize(&s->assumption_by_level, (size_t)level + 1)) {
        s->callback_oom = true;
        s->terminal_error = true;
        return CF_PROP_OOM;
      }
      s->assumption_by_level.data[level] = literal;
      if (!cf_enqueue(s, literal, -1)) {
        if (s->terminal_error || s->callback_oom) return CF_PROP_OOM;
        if (!CfIntVec_push(&s->assumption_core, literal)) {
          s->callback_oom = true;
          s->terminal_error = true;
          return CF_PROP_OOM;
        }
        if (s->lrup_enabled &&
            !cf_record_lrup_conflict(s, s->info[cf_abs_lit(literal) - 1].reason,
                                     assumptions, n_assumptions))
          return CF_PROP_OOM;
        cf_cancel_until(s, 0);
        s->last_result = CF_RESULT_UNSAT;
        return CF_RESULT_UNSAT;
      }
      conflict = cf_propagate_now(s);
      if (conflict == CF_ABORTED) { cf_cancel_until(s, 0); return CF_RESULT_UNKNOWN; }
      if (conflict == CF_PROP_OOM) return CF_PROP_OOM;
      if (conflict >= 0) {
        cf_collect_core_from_clause(s, conflict);
        if (s->terminal_error || s->callback_oom) return CF_PROP_OOM;
        if (s->lrup_enabled &&
            !cf_record_lrup_conflict(s, conflict, assumptions, n_assumptions))
          return CF_PROP_OOM;
        cf_cancel_until(s, 0);
        s->last_result = CF_RESULT_UNSAT;
        return CF_RESULT_UNSAT;
      }
    }
    assumption_level = cf_decision_level(s);
  }
  s->conflicts_since_restart = 0;
  for (;;) {
    if (cf_solver_is_interrupted(s)) { cf_cancel_until(s, 0); return CF_RESULT_UNKNOWN; }
    conflict = cf_propagate_now(s);
    if (conflict == CF_ABORTED) { cf_cancel_until(s, 0); return CF_RESULT_UNKNOWN; }
    if (conflict == CF_PROP_OOM) return CF_PROP_OOM;
    if (conflict >= 0) {
      s->stats.conflicts++;
      s->conflicts_since_restart++;
      cf_note_clause_use(s, conflict);
      if (s->callback_oom || s->terminal_error) return CF_PROP_OOM;
      if (cf_decision_level(s) <= assumption_level) {
        bool root_conflict = cf_decision_level(s) == 0;
        /* synsat.cpp:3912: collect while the trail is live. Plain path
         * (assumption_level 0): decision level <= 0 here, so every
         * assigned variable is at level 0 and the walk provably stops
         * immediately with an empty core -- skip it (and its first-walk
         * core_seen allocation) instead of running the walk. */
        if (assumption_level > 0) {
          cf_collect_core_from_clause(s, conflict);
          if (s->terminal_error || s->callback_oom) return CF_PROP_OOM;
        }
        /* LRUP before backtracking (synsat.cpp:3913-3915): a root
         * conflict logs the empty clause, otherwise the negated core
         * of the given assumptions. When assumption_level == 0 the
         * core walk above is the provably-empty plain path, and the
         * recorded core is likewise empty. */
        if (s->lrup_enabled &&
            !cf_record_lrup_conflict(s, conflict,
                                     root_conflict ? NULL : assumptions,
                                     root_conflict ? 0 : n_assumptions))
          return CF_PROP_OOM;
        cf_cancel_until(s, 0);
        s->last_result = CF_RESULT_UNSAT;
        if (root_conflict) s->consistent = false;
        return CF_RESULT_UNSAT;
      }
      if (s->diag_excursion_pending) s->diag_excursion_conflicts++;
      int32_t backtrack_level = 0, lbd = 0;
      s->callback_oom = false;
      if (!cf_analyze(s, conflict, &s->learned_scratch, &backtrack_level, &lbd))
        return CF_PROP_OOM;
      if (s->diag_excursion_pending && s->diag_excursion_conflicts == 1) {
        s->stats.sc_learned++;
        s->stats.sc_learned_lbd_sum += (uint64_t)lbd;
      } else if (s->diag_excursion_pending && s->diag_excursion_conflicts >= 2) {
        s->stats.mc_learned++;
        s->stats.mc_learned_lbd_sum += (uint64_t)lbd;
      }
      if (s->mode_switching) {
        cf_update_target_phases(s);
        if (s->stable) s->stats.stable_conflicts++;
        if (s->vmtf) s->stats.focused_vmtf_conflicts++;
      }
      /* LRUP hint capture before backtracking resets reasons
       * (synsat.cpp:3941-3943): the trace walks the live trail. */
      int64_t proof_ref = 0;
      if (s->lrup_enabled) {
        int64_t conflict_ref = 0;
        if (!cf_lrup_ref_at(s, conflict, &conflict_ref)) return CF_PROP_OOM;
        const int32_t* cspan = s->arena + s->clauses[conflict].offset;
        if (!cf_record_lrup(s, s->learned_scratch.data, s->learned_scratch.len,
                            cspan, cf_clause_size(s, conflict), conflict_ref,
                            true, &proof_ref))
          return CF_PROP_OOM;
      }
      int bt = backtrack_level > assumption_level ? backtrack_level : assumption_level;
      cf_cancel_until(s, bt);
      /* learned scratch may have been invalidated by cancel? No: trail
       * cancel does not touch learned_scratch. */
      int32_t learned_id = cf_attach_clause(s, s->learned_scratch.data,
                                            s->learned_scratch.len, true, lbd, true,
                                            proof_ref);
      if (learned_id < 0) return CF_PROP_OOM;
      /* SD0 Tier 1 + btlevel (synsat.cpp:3948-3965): final learned
       * clause classified by asserting-literal role. Census-only. */
      if (s->census_enabled && s->learned_scratch.len > 0) {
        const int c = cf_sd0_role_class(
            s, cf_abs_lit(s->learned_scratch.data[0]) - 1);
        uint64_t* n_f[3] = {&s->stats.sd0_learned_n_struct,
                            &s->stats.sd0_learned_n_sim,
                            &s->stats.sd0_learned_n_other};
        uint64_t* lbd_f[3] = {&s->stats.sd0_lbd_sum_struct,
                              &s->stats.sd0_lbd_sum_sim,
                              &s->stats.sd0_lbd_sum_other};
        uint64_t* le6_f[3] = {&s->stats.sd0_lbd_le6_n_struct,
                              &s->stats.sd0_lbd_le6_n_sim,
                              &s->stats.sd0_lbd_le6_n_other};
        uint64_t* size_f[3] = {&s->stats.sd0_size_sum_struct,
                               &s->stats.sd0_size_sum_sim,
                               &s->stats.sd0_size_sum_other};
        uint64_t* bt_f[3] = {&s->stats.sd0_btlevel_sum_struct,
                             &s->stats.sd0_btlevel_sum_sim,
                             &s->stats.sd0_btlevel_sum_other};
        ++*n_f[c];
        *lbd_f[c] += (uint64_t)(lbd > 0 ? lbd : 0);
        if (lbd <= 6) ++*le6_f[c];
        *size_f[c] += (uint64_t)s->learned_scratch.len;
        *bt_f[c] += (uint64_t)(backtrack_level > 0 ? backtrack_level : 0);
      }
      if (!cf_record_learned_lbd(s, lbd)) return CF_PROP_OOM;
      /* Clause-sharing export (synsat.cpp:3967-3980): queue the learned
       * clause when it fits the configured window. Disabled (the
       * default) this is one int compare. A queueing allocation failure
       * is terminal, like a recording failure (no verdict). */
      if (s->export_max_size > 0 &&
          s->learned_scratch.len <= (size_t)s->export_max_size &&
          (s->export_max_lbd == 0 || lbd <= s->export_max_lbd) &&
          (s->export_literal_budget == 0 ||
           (s->export_literals < s->export_literal_budget &&
            s->learned_scratch.len <=
                s->export_literal_budget - s->export_literals)) &&
          (!s->lrup_enabled || proof_ref < 0)) {
        bool in_range = true;
        size_t li;
        for (li = 0; li < s->learned_scratch.len; li++) {
          if (cf_abs_lit(s->learned_scratch.data[li]) > s->export_variable_limit) {
            in_range = false;
            break;
          }
        }
        if (in_range) {
          CfExportedClause packet;
          memset(&packet, 0, sizeof(packet));
          if (s->exported_len == s->exported_cap) {
            size_t ncap = s->exported_cap != 0 ? s->exported_cap * 2 : 64;
            void* next = cf_grow_bytes(s->exported_clauses, &s->exported_cap, ncap,
                                       sizeof(CfExportedClause));
            if (next == NULL) {
              s->terminal_error = true;
              return CF_PROP_OOM;
            }
            s->exported_clauses = (CfExportedClause*)next;
          }
          packet.addition =
              s->lrup_enabled && proof_ref < 0 ? (uint64_t)(-proof_ref) : 0;
          if (!CfIntVec_reserve(&packet.literals, s->learned_scratch.len)) {
            s->terminal_error = true;
            return CF_PROP_OOM;
          }
          memcpy(packet.literals.data, s->learned_scratch.data,
                 s->learned_scratch.len * sizeof(int32_t));
          packet.literals.len = s->learned_scratch.len;
          s->exported_clauses[s->exported_len++] = packet;
          s->export_literals += s->learned_scratch.len;
          s->stats.exported_clauses++;
        }
      }
      int32_t asserting = cf_clause_lit(s, learned_id, 0);
      if (cf_clause_size(s, learned_id) == 1 && cf_decision_level(s) > 0) {
        CfPendingUnit unit;
        unit.lit = asserting;
        unit.clause = learned_id;
        void* next = cf_grow_bytes(s->pending_root_units, &s->pending_cap,
                                   s->pending_len + 1, sizeof(CfPendingUnit));
        if (next == NULL) { s->terminal_error = true; return CF_PROP_OOM; }
        s->pending_root_units = (CfPendingUnit*)next;
        s->pending_root_units[s->pending_len++] = unit;
      }
      if (!cf_enqueue(s, asserting, learned_id)) {
        if (s->terminal_error || s->callback_oom) return CF_PROP_OOM;
        /* synsat.cpp:3985/3993: a failed asserting enqueue collects the
         * core from the learned clause before backtracking. Plain path
         * (assumption_level 0): assumption_by_level was reset to len 1
         * and never grown, so no reached variable can name an
         * assumption and the walk provably leaves the core empty --
         * skip it as at the root-conflict exit above. */
        if (assumption_level > 0) {
          cf_collect_core_from_clause(s, learned_id);
          if (s->terminal_error || s->callback_oom) return CF_PROP_OOM;
        }
        if (s->lrup_enabled &&
            !cf_record_lrup_conflict(s, learned_id, assumptions, n_assumptions))
          return CF_PROP_OOM;
        cf_cancel_until(s, 0);
        s->last_result = CF_RESULT_UNSAT;
        return CF_RESULT_UNSAT;
      }
      if (s->callback_oom || s->terminal_error) return CF_PROP_OOM;
      cf_decay_activities(s);
      if (s->learned_since_reduce >= s->next_reduce_at) {
        CfStatus rst = cf_reduce_database(s);
        if (rst != CF_OK) return rst == CF_OOM ? CF_PROP_OOM : CF_PROP_CONFIG;
      }
      bool stable_restart = s->mode_switching && s->stable &&
                            s->conflicts_since_restart >= s->stable_restart_interval;
      bool dynamic_restart = !s->mode_switching && s->restart_policy == CF_RST_DYNAMIC_LBD &&
          s->conflicts_since_restart >= s->dynamic_restart_min_conflicts &&
          s->recent_lbd_count == s->recent_lbd_window.len && s->recent_lbd_window.len > 0 &&
          (double)s->recent_lbd_sum / (double)s->recent_lbd_count >
              1.25 * s->global_lbd_average;
      bool scheduled_restart = !s->mode_switching && !s->vmtf &&
                               s->restart_policy != CF_RST_DYNAMIC_LBD &&
                               s->conflicts_since_restart >= s->restart_interval;
      bool focused_restart = false;
      bool restarted = false;
      if (s->vmtf || (s->mode_switching && !s->stable)) {
        s->glue_samples++;
        double n = (double)s->glue_samples;
        double fast_alpha = 1.0 / 33.0 > 1.0 / n ? 1.0 / 33.0 : 1.0 / n;
        double slow_alpha = 1e-5 > 1.0 / n ? 1e-5 : 1.0 / n;
        s->glue_fast += fast_alpha * ((double)lbd - s->glue_fast);
        s->glue_slow += slow_alpha * ((double)lbd - s->glue_slow);
        focused_restart = s->conflicts_since_restart >= 2 && s->glue_fast > 1.10 * s->glue_slow;
      }
      if (focused_restart) {
        restarted = true;
        cf_cancel_until(s, cf_reuse_trail_level(s, assumption_level));
        s->stats.restarts++;
        s->conflicts_since_restart = 0;
      } else if (stable_restart) {
        restarted = true;
        cf_cancel_until(s, cf_reuse_trail_level(s, assumption_level));
        s->stats.restarts++;
        s->conflicts_since_restart = 0;
        s->stable_luby_index++;
        uint64_t factor = cf_luby_value(s->stable_luby_index);
        s->stable_restart_interval = 1024 * (factor < 1024 ? factor : 1024);
      } else if (!s->vmtf && (dynamic_restart || scheduled_restart)) {
        restarted = true;
        cf_cancel_until(s, cf_reuse_trail_level(s, assumption_level));
        s->stats.restarts++;
        s->conflicts_since_restart = 0;
        if (s->restart_policy == CF_RST_LUBY) {
          s->restart_index++;
          uint64_t factor = cf_luby_value(s->restart_index);
          s->restart_interval = factor > UINT64_MAX / 100 ? UINT64_MAX : 100 * factor;
        } else {
          uint64_t half = s->restart_interval / 2;
          s->restart_interval += half > 100 ? half : 100;
        }
      }
      if (restarted && s->mode_switching) cf_maybe_switch_mode_or_rephase(s, assumption_level);
      /* synsat.cpp:4235-4242 seeded cold restart at this post-conflict
       * point (after mode-switch, before limits); inert unless seeded. */
      if (s->seed != 0 && s->cold_restart_interval > 0 &&
          s->stats.conflicts >= s->next_cold_restart_at) {
        cf_cold_restart_forget_order(s);
        s->next_cold_restart_at =
            s->stats.conflicts > UINT64_MAX - s->cold_restart_interval
                ? UINT64_MAX
                : s->stats.conflicts + s->cold_restart_interval;
      }
      /* Inprocessing at restarts (synsat.cpp:4067-4088): needs
       * decision level 0, so runs only without assumptions here;
       * incremental solves run it at their start instead. --inprocess-
       * anytime also runs a due round without waiting for a restart. */
      if ((restarted || s->inprocess_anytime) && assumption_level == 0 &&
          s->stats.conflicts >= s->next_inprocess_at && cf_inprocessing_enabled(s)) {
        cf_cancel_until(s, 0);
        if (!cf_run_inprocess(s, false)) {
          if (s->terminal_error || s->callback_oom) return CF_PROP_OOM;
          s->last_result = CF_RESULT_UNSAT;
          return CF_RESULT_UNSAT;
        }
        if (s->terminal_error) return CF_PROP_OOM;
      }
      if ((s->conflict_limit && s->stats.conflicts - start_conflicts >= s->conflict_limit) ||
          (s->propagation_limit && s->stats.propagations - start_propagations >= s->propagation_limit)) {
        cf_cancel_until(s, 0);
        return CF_RESULT_UNKNOWN;
      }
      if (s->stall_inprocess && s->stats.conflicts >= s->next_stall_sample_at)
        cf_ip_sample_stall(s);
      /* Clause exchange (synsat.cpp:4090-4107): every poll interval, the
       * poll callback drains this solver's exports and collects inbound
       * clauses from peers; when it reports work, cancel to level 0,
       * import at the root, reset the assumption stack, and re-apply
       * the assumptions from the reapply label (which also re-enqueues
       * pending root units and re-propagates). Disabled (NULL poll, the
       * default) this is one pointer compare per conflict. */
      if (s->clause_exchange_poll != NULL &&
          s->stats.conflicts >= s->next_clause_poll) {
        CfClauseExchangePoll poll_cb = s->clause_exchange_poll;
        CfClauseExchangeImport import_cb = s->clause_exchange_import;
        void* exchange_ctx = s->clause_exchange_ctx;
        s->next_clause_poll =
            s->stats.conflicts > UINT64_MAX - s->clause_poll_interval
                ? UINT64_MAX
                : s->stats.conflicts + s->clause_poll_interval;
        s->in_clause_exchange = true;
        if (poll_cb(s, exchange_ctx)) {
          cf_cancel_until(s, 0);
          import_cb(s, exchange_ctx);
          if (!CfIntVec_reserve(&s->assumption_by_level, 1)) {
            s->in_clause_exchange = false;
            s->callback_oom = true;
            s->terminal_error = true;
            return CF_PROP_OOM;
          }
          s->assumption_by_level.len = 1;
          s->assumption_by_level.data[0] = 0;
          reapplied_after_exchange = true;
          s->in_clause_exchange = false;
          goto reapply_assumptions;
        }
        s->in_clause_exchange = false;
      }
      /* Progress observer (synsat.cpp:4108-4127): invoked on this
       * (solver) thread every CF_PROGRESS_INTERVAL conflicts with a
       * by-value snapshot. Disabled (NULL observer, the default) this
       * is one pointer compare per conflict -- cf_now_ns() below is
       * reached only when an observer is registered AND the interval
       * threshold is crossed, and there is no atomic access here.
       * The next threshold is armed BEFORE invocation (as in cdcl),
       * and the callback pair is copied to locals first so an observer
       * that replaces its own registration cannot disturb the call in
       * flight. */
      if (s->progress_observer != NULL && s->stats.conflicts >= s->next_progress_at) {
        CfProgressObserver observer = s->progress_observer;
        void* observer_ctx = s->progress_observer_ctx;
        CfProgressSnapshot snapshot;
        s->next_progress_at = s->stats.conflicts > UINT64_MAX - (uint64_t)CF_PROGRESS_INTERVAL
                                  ? UINT64_MAX
                                  : s->stats.conflicts + (uint64_t)CF_PROGRESS_INTERVAL;
        snapshot.conflicts = s->stats.conflicts;
        snapshot.decisions = s->stats.decisions;
        snapshot.restarts = s->stats.restarts;
        snapshot.learned = s->stats.learned;
        snapshot.now_ns = cf_now_ns();
        s->in_progress_callback = true;
        observer(observer_ctx, snapshot);
        s->in_progress_callback = false;
      }
      continue;
    }
    if ((s->conflict_limit && s->stats.conflicts - start_conflicts >= s->conflict_limit) ||
        (s->propagation_limit && s->stats.propagations - start_propagations >= s->propagation_limit)) {
      cf_cancel_until(s, 0);
      return CF_RESULT_UNKNOWN;
    }
    int32_t variable = cf_pick_branch_variable(s);
    if (variable < 0) {
      if (s->terminal_error || s->callback_oom) return CF_PROP_OOM;
      if (!cf_intvec_resize(&s->model, (size_t)s->variable_count)) return CF_PROP_OOM;
      for (int32_t v = 0; v < s->variable_count; v++)
        s->model.data[v] = cf_variable_value(s, v) > 0 ? v + 1 : -(v + 1);
      if (s->extension_starts.len > 0) cf_extend_model(s);
      cf_cancel_until(s, 0);
      s->last_result = CF_RESULT_SAT;
      return CF_RESULT_SAT;
    }
    cf_diag_finalize_excursion(s);
    s->diag_excursion_pending = true;
    s->diag_excursion_conflicts = 0;
    s->stats.decisions++;
    if (s->census_enabled) {
      cf_census_note_decision(s, variable);
      if (s->terminal_error || s->callback_oom) return CF_PROP_OOM;
    }
    if (!cf_new_decision_level_bool(s)) return CF_PROP_OOM;
    {
      int8_t target = s->stable ? s->target_phase.data[variable] : 0;
      int8_t phase = target ? target : s->saved_phase.data[variable];
      int8_t sob_override = 0; /* arm-2 probing-forced polarity, if any */
      int32_t decision;
      if (s->sob_arm == 2 && variable >= 0 &&
          (size_t)variable < s->sob_polarity_override.len) {
        sob_override = s->sob_polarity_override.data[variable];
        s->sob_polarity_override.data[variable] = 0;
      }
      decision = sob_override > 0 ? variable + 1
                 : sob_override < 0 ? -(variable + 1)
                 : (phase >= 0 ? variable + 1 : -(variable + 1));
      if (!cf_enqueue(s, decision, -1)) return CF_PROP_OOM;
    }
  }
}

static int cf_solve_common(CfSolver* s, const int32_t* assumptions, size_t n) {
  /* synsat.cpp:3651-3652: progress callbacks run inside the solve on
   * this thread; reentering from one would corrupt the search, so the
   * reentrant call is rejected before any state change. */
  if (s->in_clause_exchange) return CF_PROP_CONFIG;
  if (s->in_progress_callback) return CF_PROP_CONFIG;
  if (s->terminal_error) return CF_PROP_OOM;
  if (!s->diag_timing_active) {
    s->diag_timing_active = true;
    s->diag_segment_start_ns = cf_now_ns();
    s->diag_segment_conflicts = s->stats.conflicts;
    s->diag_segment_propagations = s->stats.propagations;
  }
  s->last_call_unsat = false;
  /* Search timing (synsat.cpp:3659-3660): only when proof_timing is
   * on does the solver time search_ns itself (excluding
   * proof_record_ns growth); with proof timing off the CLI keeps its
   * historical unconditional search_ns accumulation and this timer
   * reads no clock. */
  CfTimer search_timing =
      cf_timer_begin_ex(&s->stats.search_ns, &s->stats.proof_record_ns,
                        s->proof_timing);
  /* synsat.cpp:3661-3662: per-solve census/SOB deltas for the stderr
   * diagnostics below (printed only on a normal internal return). */
  CfDecisionCensus census_before = s->census;
  CfSobStats sob_before = s->sob;
  int result = cf_solve_internal(s, assumptions, n);
  cf_diag_flush(s);
  s->diag_timing_active = false;
  cf_diag_finalize_excursion(s);
  /* synsat.cpp:3680-3723: SYNSAT_CENSUS / SYNSAT_SOB stderr lines. */
  if (result >= 0 && s->census_enabled) {
    const CfDecisionCensus* c = &s->census;
    fprintf(stderr,
            "SYNSAT_CENSUS total=%llu role_unknown=%llu role_gateop=%llu "
            "role_fanin=%llu role_truth=%llu role_gatearg=%llu role_read=%llu "
            "role_aux=%llu sim_total=%llu sim_i=%llu sim_ii_forced=%llu "
            "sim_prefix_complete=%llu sim_ancestor_complete=%llu "
            "sim_prefix_and_forced=%llu sim_iii=%llu sim_eval_skipped=%llu "
            "sim_eval_done=%llu sim_struct_all=%llu sim_struct_none=%llu "
            "vars=%d clauses=%zu stat_decisions=%llu stat_conflicts=%llu\n",
            (unsigned long long)(c->total - census_before.total),
            (unsigned long long)(c->by_role[0] - census_before.by_role[0]),
            (unsigned long long)(c->by_role[1] - census_before.by_role[1]),
            (unsigned long long)(c->by_role[2] - census_before.by_role[2]),
            (unsigned long long)(c->by_role[3] - census_before.by_role[3]),
            (unsigned long long)(c->by_role[4] - census_before.by_role[4]),
            (unsigned long long)(c->by_role[5] - census_before.by_role[5]),
            (unsigned long long)(c->by_role[6] - census_before.by_role[6]),
            (unsigned long long)(c->sim_total - census_before.sim_total),
            (unsigned long long)(c->sim_assigned_i - census_before.sim_assigned_i),
            (unsigned long long)(c->sim_ii_forced - census_before.sim_ii_forced),
            (unsigned long long)(c->sim_prefix_complete -
                                 census_before.sim_prefix_complete),
            (unsigned long long)(c->sim_ancestor_complete -
                                 census_before.sim_ancestor_complete),
            (unsigned long long)(c->sim_prefix_and_forced -
                                 census_before.sim_prefix_and_forced),
            (unsigned long long)(c->sim_iii - census_before.sim_iii),
            (unsigned long long)(c->sim_eval_skipped -
                                 census_before.sim_eval_skipped),
            (unsigned long long)(c->sim_eval_done - census_before.sim_eval_done),
            (unsigned long long)(c->sim_struct_all_assigned -
                                 census_before.sim_struct_all_assigned),
            (unsigned long long)(c->sim_struct_none_assigned -
                                 census_before.sim_struct_none_assigned),
            s->variable_count, s->clauses_len,
            (unsigned long long)s->stats.decisions,
            (unsigned long long)s->stats.conflicts);
  }
  if (result >= 0 && s->sob_arm != 0) {
    fprintf(stderr,
            "SYNSAT_SOB arm=%d fallback_invocations=%llu fallback_forced=%llu "
            "fallback_both_conflict=%llu stat_decisions=%llu "
            "stat_conflicts=%llu\n",
            s->sob_arm,
            (unsigned long long)(s->sob.fallback_invocations -
                                 sob_before.fallback_invocations),
            (unsigned long long)(s->sob.fallback_forced - sob_before.fallback_forced),
            (unsigned long long)(s->sob.fallback_both_conflict -
                                 sob_before.fallback_both_conflict),
            (unsigned long long)s->stats.decisions,
            (unsigned long long)s->stats.conflicts);
  }
  /* DRUP final lemma (synsat.cpp:3724-3751): on UNSAT the negated
   * assumptions (nonzero, in order) when the clause set itself is
   * consistent, else the empty clause; skipped when the last step
   * already is the empty clause. (cdcl's dedup pass over a sorted
   * copy is observationally a no-op -- every lemma element is found
   * in the unique copy -- so the verbatim negated list is pushed.) */
  if (result == CF_RESULT_UNSAT && s->proof_enabled) {
    CfTimer proof_timing = cf_timer_begin(&s->stats.proof_record_ns, s->proof_timing);
    CfIntVec lemma = {0};
    bool lemma_ok = true;
    if (s->consistent) {
      for (size_t i = 0; i < n; i++) {
        if (assumptions[i] != 0 && !CfIntVec_push(&lemma, -assumptions[i])) {
          lemma_ok = false;
          break;
        }
      }
    }
    if (lemma_ok && s->proof_steps_len > 0 &&
        s->proof_steps[s->proof_steps_len - 1].literals.len == 0) {
      /* empty clause already logged */
    } else if (lemma_ok &&
               cf_drup_push(s, lemma.data, lemma.len, false)) {
      s->proof_extra++;
    } else {
      lemma_ok = false;
    }
    CfIntVec_free(&lemma);
    cf_timer_end(&proof_timing);
    if (!lemma_ok) {
      cf_proof_fail(s);
      cf_timer_end(&search_timing);
      return CF_PROP_OOM;
    }
  }
  s->last_call_unsat = (result == CF_RESULT_UNSAT);
  cf_timer_end(&search_timing);
  return result;
}

int cf_solve(CfSolver* s) { return cf_solve_common(s, NULL, 0); }

int cf_solve_with_assumptions(CfSolver* s, const int32_t* assumptions, size_t n) {
  if (s == NULL) return CF_SOLVE_INVALID;
  if (n > 0 && assumptions == NULL) return CF_SOLVE_INVALID;
  /* Pre-validate every literal before touching solve state (cdcl solve()
   * throws invalid_argument here, synsat.cpp:3663-3665; kMaxVariable is
   * INT_MAX/2+1 == CF_KMAX_VARIABLE, synsat.cpp:104). Literals inside the
   * dense cap pass and let ensure() judge, as add_clause does. */
  for (size_t i = 0; i < n; i++) {
    int32_t literal = assumptions[i];
    if (literal == 0) continue;
    if (cf_abs64(literal) > CF_KMAX_VARIABLE) return CF_SOLVE_INVALID;
    /* synsat.cpp:3666: once anything was eliminated, assumptions must
     * not name eliminated variables. */
    if (s->extension_starts.len > 0 && cf_ip_var_eliminated(s, cf_abs_lit(literal)))
      return CF_SOLVE_INVALID;
  }
  return cf_solve_common(s, assumptions, n);
}

const int32_t* cf_model(const CfSolver* s, size_t* out_len) {
  if (out_len != NULL) *out_len = s != NULL ? s->model.len : 0;
  return s != NULL ? s->model.data : NULL;
}
const int32_t* cf_assumption_core(const CfSolver* s, size_t* out_len) {
  if (out_len != NULL) *out_len = s != NULL ? s->assumption_core.len : 0;
  return s != NULL ? s->assumption_core.data : NULL;
}
void cf_set_limits(CfSolver* s, uint64_t conflict_limit, uint64_t propagation_limit) {
  if (s == NULL) return;
  s->conflict_limit = conflict_limit;
  s->propagation_limit = propagation_limit;
}

/* Solver::set_progress_callback (synsat.cpp:1720-1727): arm the next
 * firing at conflicts + 4096 (clamped). NULL observer disables (the
 * calloc default); ctx is dropped with it. */
void cf_set_progress_observer(CfSolver* s, CfProgressObserver observer, void* ctx) {
  if (s == NULL) return;
  s->progress_observer = observer;
  s->progress_observer_ctx = observer != NULL ? ctx : NULL;
  s->next_progress_at = s->stats.conflicts > UINT64_MAX - (uint64_t)CF_PROGRESS_INTERVAL
                            ? UINT64_MAX
                            : s->stats.conflicts + (uint64_t)CF_PROGRESS_INTERVAL;
}
/* Solver::set_clause_export{,_window} (synsat.cpp:1700-1708): clamp
 * negatives to 0 exactly as cdcl's std::max(0, ...). */
void cf_set_clause_export(CfSolver* s, int32_t variable_limit, int32_t max_size) {
  if (s == NULL) return;
  s->export_variable_limit = variable_limit > 0 ? variable_limit : 0;
  s->export_max_size = max_size > 0 ? max_size : 0;
}
void cf_set_clause_export_window(CfSolver* s, int32_t max_lbd, size_t literal_budget) {
  if (s == NULL) return;
  s->export_max_lbd = max_lbd > 0 ? max_lbd : 0;
  s->export_literal_budget = literal_budget;
}
/* Solver::set_clause_exchange (synsat.cpp:1710-1718): a mismatched pair
 * is ignored here (cdcl throws; documented in cf_solver.h). */
void cf_set_clause_exchange(CfSolver* s, CfClauseExchangePoll poll,
                            CfClauseExchangeImport import, void* ctx,
                            uint64_t conflict_interval) {
  if (s == NULL) return;
  if ((poll == NULL) != (import == NULL)) return;
  s->clause_exchange_poll = poll;
  s->clause_exchange_import = import;
  s->clause_exchange_ctx = poll != NULL ? ctx : NULL;
  s->clause_poll_interval = conflict_interval > 0 ? conflict_interval : 1;
  s->next_clause_poll = s->stats.conflicts > UINT64_MAX - s->clause_poll_interval
                            ? UINT64_MAX
                            : s->stats.conflicts + s->clause_poll_interval;
}
/* Solver::take_exported_clauses (synsat.cpp:1729-1732). */
bool cf_take_exported_clauses(CfSolver* s, CfExportedClause** out, size_t* out_len) {
  if (s == NULL || out == NULL || out_len == NULL) return false;
  *out = s->exported_clauses;
  *out_len = s->exported_len;
  s->exported_clauses = NULL;
  s->exported_len = 0;
  s->exported_cap = 0;
  s->export_literals = 0;
  return true;
}
void cf_free_exported_clauses(CfExportedClause* clauses, size_t n) {
  size_t i;
  if (clauses == NULL) return;
  for (i = 0; i < n; i++) CfIntVec_free(&clauses[i].literals);
  cfp_free(clauses); /* array grew via cf_grow_bytes (cfp_* indirection) */
}
void cf_set_synthesis_branching(CfSolver* s, bool enabled) {
  if (s == NULL || s->synthesis_branching == enabled) return;
  s->synthesis_branching = enabled;
  cf_rebuild_heap(s);
}

/* synsat.cpp:1139-1145 set_decision_census. */
void cf_set_decision_census(CfSolver* s, bool enabled, uint64_t eval_limit,
                            uint64_t eval_stride) {
  if (s == NULL) return;
  s->census_enabled = enabled;
  s->census_eval_limit = eval_limit;
  s->census_eval_stride = eval_stride >= 1 ? eval_stride : 1;
  if (enabled) s->stats.sd0_census_enabled = 1;
}
CfDecisionCensus cf_decision_census(const CfSolver* s) {
  CfDecisionCensus empty;
  memset(&empty, 0, sizeof(empty));
  return s != NULL ? s->census : empty;
}
/* synsat.cpp:1159-1172 set_sob_arm / mark_sob_extra_structural. */
CfStatus cf_set_sob_arm(CfSolver* s, int32_t arm) {
  if (s == NULL || arm < 0 || arm > 3) return CF_INVALID;
  s->sob_arm = arm;
  s->sob_built = false;
  return CF_OK;
}
int32_t cf_sob_arm(const CfSolver* s) { return s != NULL ? s->sob_arm : 0; }
CfSobStats cf_sob_stats(const CfSolver* s) {
  CfSobStats empty;
  memset(&empty, 0, sizeof(empty));
  return s != NULL ? s->sob : empty;
}
void cf_mark_sob_extra_structural(CfSolver* s, int32_t variable) {
  size_t index;
  if (s == NULL || variable <= 0) return;
  index = (size_t)(variable - 1);
  if (index >= s->sob_extra_flag.len) {
    if (!cf_u8vec_resize(&s->sob_extra_flag, index + 1)) {
      s->callback_oom = true;
      s->terminal_error = true;
      return;
    }
  }
  s->sob_extra_flag.data[index] = 1;
  s->sob_built = false;
}
/* synsat.cpp:4257-4272 Solver::stats (anomaly latches on the copy). */
CfStats cf_stats_snapshot(const CfSolver* s) {
  CfStats out;
  memset(&out, 0, sizeof(out));
  if (s == NULL) return out;
  out = s->stats;
  if (s->census_enabled) {
    uint64_t role_sum = out.sd0_learned_n_struct + out.sd0_learned_n_sim +
                        out.sd0_learned_n_other;
    if (role_sum != out.learned) out.sd0_anomaly_learned_mismatch = 1;
    if (s->census_eval_stride == 1 && s->census.sim_total > 0 &&
        out.sd0_margin_n == 0)
      out.sd0_anomaly_margin_zero = 1;
  }
  return out;
}

/* ---- proof recording public API (synsat.cpp:1525-1558,4434-4489) ---- */
void cf_set_proof_timing(CfSolver* s, bool enabled) {
  if (s == NULL) return;
  s->proof_timing = enabled;
}
CfStatus cf_set_proof_enabled(CfSolver* s, bool enabled) {
  if (s == NULL) return CF_INVALID;
  if (enabled && s->lrup_enabled) return CF_INVALID; /* choose DRUP or LRUP */
  if (enabled &&
      (s->proof_steps_len !=
           (size_t)(s->stats.learned + s->proof_extra + s->proof_deletions) ||
       s->unlogged_derived != 0))
    return CF_INVALID; /* incomplete proof log */
  s->proof_enabled = enabled;
  return CF_OK;
}
CfStatus cf_enable_lrup(CfSolver* s) {
  if (s == NULL) return CF_INVALID;
  if (s->input_clause_count != 0 || s->clauses_len != 0 || s->proof_enabled)
    return CF_INVALID; /* enable LRUP before adding clauses, without DRUP */
  if (s->lrup_enabled) return CF_OK;
  if (s->lrup_log == NULL) {
    CfLrupLog* log = (CfLrupLog*)cfp_calloc(1, sizeof(CfLrupLog));
    if (log == NULL) return CF_OOM;
    cf_lrup_log_init(log);
    s->lrup_log = log;
  }
  s->lrup_enabled = true;
  return CF_OK;
}
bool cf_proof_enabled(const CfSolver* s) { return s != NULL && s->proof_enabled; }
bool cf_lrup_enabled(const CfSolver* s) { return s != NULL && s->lrup_enabled; }
uint64_t cf_input_clause_count(const CfSolver* s) {
  return s != NULL ? s->input_clause_count : 0;
}
int64_t cf_last_core_reference(const CfSolver* s) {
  return s != NULL ? s->last_core_reference : 0;
}
bool cf_write_drup(FILE* out, const CfSolver* s) {
  if (out == NULL || s == NULL) return false;
  if (!s->proof_enabled || !s->last_call_unsat) return true; /* empty proof */
  for (size_t i = 0; i < s->proof_steps_len; i++) {
    const CfDrupStep* step = &s->proof_steps[i];
    if (step->deletion && fputs("d ", out) == EOF) return false;
    for (size_t j = 0; j < step->literals.len; j++) {
      if (fprintf(out, "%" PRId32 " ", step->literals.data[j]) < 0) return false;
    }
    if (fputs("0\n", out) == EOF) return false;
  }
  return ferror(out) == 0;
}
bool cf_take_drup_steps(CfSolver* s, CfDrupStep** out_steps, size_t* out_len) {
  if (s == NULL || out_steps == NULL || out_len == NULL) return false;
  s->proof_enabled = false;
  *out_steps = s->proof_steps;
  *out_len = s->proof_steps_len;
  s->proof_steps = NULL;
  s->proof_steps_len = 0;
  s->proof_steps_cap = 0;
  return true;
}
void cf_free_drup_steps(CfDrupStep* steps, size_t n_steps) {
  if (steps == NULL) return;
  for (size_t i = 0; i < n_steps; i++) CfIntVec_free(&steps[i].literals);
  cfp_free(steps);
}
static void cf_proof_set_err(char* err, size_t err_cap, const char* message) {
  if (err == NULL || err_cap == 0) return;
  size_t len = strlen(message);
  if (len >= err_cap) len = err_cap - 1;
  memcpy(err, message, len);
  err[len] = '\0';
}
static bool cf_lrup_refutation_available(const CfSolver* s) {
  const CfLrupLog* log = (const CfLrupLog*)s->lrup_log;
  return s->lrup_enabled && s->last_call_unsat && log != NULL &&
         cf_lrup_log_size(log) > 0 && !cf_lrup_log_last_is_deletion(log);
}
bool cf_write_lrup(FILE* out, const CfSolver* s, char* err, size_t err_cap) {
  if (out == NULL || s == NULL) {
    cf_proof_set_err(err, err_cap, "invalid LRUP output");
    return false;
  }
  if (!cf_lrup_refutation_available(s)) {
    cf_proof_set_err(err, err_cap, "no complete LRUP refutation is available");
    return false;
  }
  return cf_lrup_log_write_text(out, s->input_clause_count,
                                (const CfLrupLog*)s->lrup_log, err, err_cap);
}
/* Standalone binary LRUP writer (certificates/lrup_binary.cpp:142-180
 * write_lrup_binary_steps_impl over the LrupLog iterator): per step
 * 'a', absolute addition id, literals, 0, absolute hint ids, 0;
 * deletion 'd', absolute deleted id, 0; sign-varint integers.
 * cfcert's cf_lrup_log_write_binary cannot serve here: it writes the
 * log chunks verbatim, which is the cube-package binary encoding
 * (relative references, no absolute ids) -- both lrup_check binaries
 * reject that framing. cfcert's cf_write_lrup_binary_steps has the
 * right format but takes a step array; feeding it from the chunked
 * log would materialize the step vector the chunked log exists to
 * avoid. This iterator-fed writer is Phase 5's workaround; the
 * missing cfcert API is reported as a gap (see the Phase 5 report). */
typedef struct {
  FILE* out;
  unsigned char buf[65536];
  size_t len;
  bool failed;
} CfProofBinWriter;
static bool cf_proof_bin_flush(CfProofBinWriter* w) {
  if (w->len == 0) return true;
  if (fwrite(w->buf, 1, w->len, w->out) != w->len) {
    w->failed = true;
    return false;
  }
  w->len = 0;
  return true;
}
static bool cf_proof_bin_byte(CfProofBinWriter* w, unsigned char byte) {
  if (w->failed) return false;
  if (w->len == sizeof(w->buf) && !cf_proof_bin_flush(w)) return false;
  w->buf[w->len++] = byte;
  return true;
}
static bool cf_proof_bin_varint(CfProofBinWriter* w, int64_t value) {
  uint64_t encoded;
  if (value >= 0) {
    encoded = (uint64_t)value * 2u;
  } else {
    uint64_t magnitude = (uint64_t)(-(value + 1)) + 1u;
    if (magnitude > (UINT64_MAX - 1u) / 2u) {
      w->failed = true;
      return false;
    }
    encoded = magnitude * 2u + 1u;
  }
  while (encoded >= 128u) {
    if (!cf_proof_bin_byte(w, (unsigned char)(128u | (encoded & 127u))))
      return false;
    encoded >>= 7;
  }
  return cf_proof_bin_byte(w, (unsigned char)encoded);
}
bool cf_write_lrup_binary(FILE* out, const CfSolver* s, char* err, size_t err_cap) {
  if (out == NULL || s == NULL) {
    cf_proof_set_err(err, err_cap, "invalid LRUP output");
    return false;
  }
  if (!cf_lrup_refutation_available(s)) {
    cf_proof_set_err(err, err_cap, "no LRUP refutation available");
    return false;
  }
  if (s->input_clause_count > (uint64_t)INT64_MAX) {
    cf_proof_set_err(err, err_cap, "too many input clauses for binary LRUP IDs");
    return false;
  }
  CfProofBinWriter w;
  memset(&w, 0, sizeof(w));
  w.out = out;
  uint64_t last_id = s->input_clause_count;
  CfLrupLogIter iter;
  cf_lrup_log_iter_init(&iter, (const CfLrupLog*)s->lrup_log);
  CfLrupStep step;
  bool ok = true;
  while (ok && cf_lrup_log_iter_next(&iter, &step)) {
    if (step.deletion != 0) {
      uint64_t deleted = cf_lrup_clause_id(s->input_clause_count, step.deletion);
      if (deleted > (uint64_t)INT64_MAX) {
        cf_proof_set_err(err, err_cap,
                         "LRUP deletion ID is too large for binary encoding");
        ok = false;
        break;
      }
      ok = cf_proof_bin_byte(&w, (unsigned char)'d') &&
           cf_proof_bin_varint(&w, (int64_t)deleted) && cf_proof_bin_varint(&w, 0);
    } else {
      if (last_id == (uint64_t)INT64_MAX) {
        cf_proof_set_err(err, err_cap,
                         "LRUP addition ID is too large for binary encoding");
        ok = false;
        break;
      }
      for (size_t j = 0; ok && j < step.n_literals; j++) {
        if (step.literals[j] == 0) {
          cf_proof_set_err(err, err_cap, "zero literal in LRUP step");
          ok = false;
        }
      }
      for (size_t j = 0; ok && j < step.n_hints; j++) {
        if (step.hints[j] == 0) {
          cf_proof_set_err(err, err_cap, "zero hint in LRUP step");
          ok = false;
        } else if (cf_lrup_clause_id(s->input_clause_count, step.hints[j]) >
                   (uint64_t)INT64_MAX) {
          cf_proof_set_err(err, err_cap,
                           "LRUP hint ID is too large for binary encoding");
          ok = false;
        }
      }
      if (!ok) break;
      last_id++;
      ok = cf_proof_bin_byte(&w, (unsigned char)'a') &&
           cf_proof_bin_varint(&w, (int64_t)last_id);
      for (size_t j = 0; ok && j < step.n_literals; j++)
        ok = cf_proof_bin_varint(&w, step.literals[j]);
      if (ok) ok = cf_proof_bin_varint(&w, 0);
      for (size_t j = 0; ok && j < step.n_hints; j++)
        ok = cf_proof_bin_varint(
            &w, (int64_t)cf_lrup_clause_id(s->input_clause_count, step.hints[j]));
      if (ok) ok = cf_proof_bin_varint(&w, 0);
    }
  }
  if (ok && iter.error) {
    cf_proof_set_err(err, err_cap, "failed reading LRUP log");
    ok = false;
  }
  cf_lrup_log_iter_free(&iter);
  if (ok && !cf_proof_bin_flush(&w)) ok = false;
  if (!ok && err != NULL && err_cap > 0 && err[0] == '\0')
    cf_proof_set_err(err, err_cap, "failed writing binary LRUP output");
  if (ok && ferror(out)) {
    cf_proof_set_err(err, err_cap, "failed writing binary LRUP output");
    ok = false;
  }
  return ok;
}
bool cf_take_lrup_steps(CfSolver* s, void* out_log) {
  if (s == NULL || out_log == NULL) return false;
  CfLrupLog* out = (CfLrupLog*)out_log;
  s->lrup_enabled = false;
  if (s->lrup_log == NULL) {
    cf_lrup_log_init(out);
    return true;
  }
  CfLrupLog* log = (CfLrupLog*)s->lrup_log;
  *out = *log; /* chunk ownership transfers to the caller */
  cfp_free(log);
  s->lrup_log = NULL;
  return true;
}
bool cf_take_lrup_refutation(CfSolver* s, void* out_log, char* err, size_t err_cap) {
  if (s == NULL || out_log == NULL) return false;
  if (!cf_lrup_refutation_available(s)) {
    cf_proof_set_err(err, err_cap, "no complete LRUP refutation is available");
    return false;
  }
  return cf_take_lrup_steps(s, out_log);
}
CfStatus cf_set_variable_active(CfSolver* s, int32_t variable, bool active) {
  if (s == NULL || variable <= 0) return CF_INVALID;
  if (!cf_ensure_variable_bool(s, variable, true)) return CF_OOM;
  size_t index = (size_t)(variable - 1);
  if (s->variable_active.data[index] == CF_VAR_REFERENCED) return CF_OK;
  s->variable_active.data[index] = active ? CF_VAR_ACTIVE : CF_VAR_INACTIVE;
  if (active) {
    if (!cf_add_heap_entry(s, variable - 1)) {
      s->callback_oom = true;
      s->terminal_error = true;
      return CF_OOM;
    }
    cf_vmtf_note_unassigned(s, variable - 1);
  } else {
    cf_remove_heap_entry(s, variable - 1);
  }
  return CF_OK;
}
CfStatus cf_set_variable_scope(CfSolver* s, int32_t variable, int32_t role,
                               int32_t gate, int32_t row) {
  if (s == NULL || variable <= 0) return CF_INVALID;
  if (role < CF_ROLE_UNKNOWN || role > CF_ROLE_AUXILIARY) return CF_INVALID;
  if (!cf_ensure_variable_bool(s, variable, true)) return CF_OOM;
  size_t index = (size_t)(variable - 1);
  /* Lazy scope storage: grow the allocated prefix to index+1 here (the
   * first cf_set_variable_scope for a high variable allocates once for
   * the prefix; gap entries get the Unknown/-1/-1 default readers
   * already assume). Failure leaves scope_len untouched and is sticky,
   * mirroring ensure failure -- no verdict change. */
  if (index + 1 > s->variable_scope_len) {
    void* next = cf_grow_bytes(s->variable_scope, &s->variable_scope_cap,
                               index + 1, sizeof(CfVarScope));
    if (next == NULL) {
      s->callback_oom = true;
      s->terminal_error = true;
      return CF_OOM;
    }
    s->variable_scope = (CfVarScope*)next;
    for (size_t i = s->variable_scope_len; i <= index; i++) {
      s->variable_scope[i].role = CF_ROLE_UNKNOWN;
      s->variable_scope[i].gate = -1;
      s->variable_scope[i].row = -1;
    }
    s->variable_scope_len = index + 1;
  }
  s->variable_scope[index].role = (uint8_t)role;
  s->variable_scope[index].gate = gate;
  s->variable_scope[index].row = row;
  int32_t position = s->heap_position.data[index];
  if (position >= 0) {
    s->heap_storage[(size_t)position].score = cf_branching_score(s, variable - 1);
    if (s->synthesis_branching || s->initial_order == CF_ORDER_ROLE_PRIORITY) {
      cf_sift_heap_up(s, (size_t)position);
      cf_sift_heap_down(s, (size_t)s->heap_position.data[index]);
    }
  }
  if (s->reduce_policy == CF_RED_SCOPE && s->clauses_len > 0)
    s->scope_metadata_dirty = true;
  return CF_OK;
}

/* ---------- test hooks ---------- */
int32_t cf_attach_clause_pub(CfSolver* s, const int32_t* lits, size_t n) {
  return cf_attach_clause(s, lits, n, false, 0, true, 0);
}
uint64_t cf_luby_value_pub(uint64_t index) { return cf_luby_value(index); }
int cf_normalize_pub(const int32_t* input, size_t n, CfIntVec* out) {
  return cf_normalize_input(input, n, out);
}
int32_t cf_pick_branch_pub(CfSolver* s) { return cf_pick_branch_variable(s); }
void cf_bump_variable_pub(CfSolver* s, int32_t variable) { cf_bump_variable(s, variable); }

/* ---------- inprocessing hooks (Phase 9; inprocess.cpp) ---------- */
bool cf_ip_var_eliminated(const CfSolver* s, int32_t variable) {
  return s != NULL && variable >= 1 && variable <= s->variable_count &&
         (size_t)variable <= s->eliminated.len && s->eliminated.data[variable - 1] != 0;
}

bool cf_ip_propagate_root(CfSolver* s) {
  int32_t conflict = cf_propagate_now(s);
  if (conflict == CF_ABORTED) return true;
  if (conflict == CF_PROP_OOM) {
    s->callback_oom = true;
    s->terminal_error = true;
    return false;
  }
  if (conflict >= 0) {
    if (s->lrup_enabled && !cf_record_lrup_conflict(s, conflict, NULL, 0)) return false;
    s->consistent = false;
    return false;
  }
  return !s->terminal_error;
}

bool cf_ip_analyze(CfSolver* s, int32_t conflict_clause, CfIntVec* learned,
                   int32_t* backtrack_level, int32_t* lbd) {
  if (!cf_analyze(s, conflict_clause, learned, backtrack_level, lbd)) {
    s->callback_oom = true;
    s->terminal_error = true;
    return false;
  }
  return true;
}

bool cf_ip_record_lrup(CfSolver* s, const int32_t* lemma, size_t n_lemma,
                       const int32_t* falsified, size_t n_falsified,
                       int64_t conflict_ref, bool learned, int64_t* out_ref) {
  return cf_record_lrup(s, lemma, n_lemma, falsified, n_falsified, conflict_ref,
                        learned, out_ref);
}

bool cf_ip_record_lrup_conflict(CfSolver* s, int32_t clause_id) {
  return cf_record_lrup_conflict(s, clause_id, NULL, 0);
}

bool cf_ip_record_lrup_deletion(CfSolver* s, int32_t clause_id) {
  return cf_record_lrup_deletion(s, clause_id);
}

bool cf_ip_lrup_ref(CfSolver* s, int32_t clause_id, int64_t* out_ref) {
  return cf_lrup_ref_at(s, clause_id, out_ref);
}

int64_t cf_ip_lrup_add(CfSolver* s, const int32_t* lemma, size_t n_lemma,
                       const int64_t* hints, size_t n_hints) {
  CfTimer timing = cf_timer_begin(&s->stats.proof_record_ns, s->proof_timing);
  bool ok = cf_lrup_log_add(cf_log_of(s), lemma, n_lemma, hints, n_hints);
  cf_timer_end(&timing);
  if (!ok) {
    cf_proof_fail(s);
    return 0;
  }
  return -++s->lrup_additions;
}

int32_t cf_ip_add_derived(CfSolver* s, const int32_t* literals, size_t n,
                          bool learned, int32_t lbd, int64_t proof_ref) {
  /* Poison accounting (inprocess.cpp:78): in cdcl every derived
   * clause counts once here. cfull's attach already counts learned
   * attaches, so only the irredundant case is counted here; the
   * total per derived clause is the same. */
  if (!s->proof_enabled && !s->lrup_enabled && !learned) s->unlogged_derived++;
  if (n == 0) {
    s->callback_oom = true;
    s->terminal_error = true;
    return -1;
  }
  int32_t id = cf_attach_clause(s, literals, n, learned, lbd, true, proof_ref);
  if (id < 0) return -1;
  s->inprocess_clause_version++;
  if (learned) {
    /* attach_clause counted it as newly learned by search; undo
     * (inprocess.cpp:81-85). LRUP additions are unaffected. */
    if (s->stats.learned > 0) s->stats.learned--;
    if (s->learned_since_reduce > 0) s->learned_since_reduce--;
  }
  return id;
}

bool cf_ip_delete_clause(CfSolver* s, int32_t clause_id) {
  if (clause_id < 0 || (size_t)clause_id >= s->clauses_len) {
    s->callback_oom = true;
    s->terminal_error = true;
    return false;
  }
  CfClause* clause = &s->clauses[clause_id];
  if (clause->deleted) return true;
  if (s->lrup_enabled && !cf_record_lrup_deletion(s, clause_id)) return false;
  clause = &s->clauses[clause_id]; /* recording may grow scratch, not clauses */
  if (clause->size == 2) s->binary_deleted = true;
  cf_mark_clause_deleted(s, clause_id);
  s->inprocess_clause_version++;
  s->dead_clause_count++;
  s->dead_literal_count += clause->size;
  s->active_clause_count--;
  return true;
}

void cf_ip_prune_deleted_binary(CfSolver* s) {
  if (!s->binary_deleted) return;
  s->binary_deleted = false;
  for (size_t i = 0; i < s->watch_lists_len; i++) {
    CfWatchSegment* seg = &s->watch_lists[i].binary;
    size_t write = 0;
    for (uint32_t read = 0; read < seg->size; read++) {
      CfBinaryImplication imp = s->binary_pool[seg->begin + read];
      if (imp.reason >= 0 && (size_t)imp.reason < s->clauses_len &&
          s->clauses[imp.reason].deleted)
        continue;
      s->binary_pool[seg->begin + write++] = imp;
    }
    seg->size = (uint32_t)write;
  }
}

CfStatus cf_ip_maybe_gc(CfSolver* s) { return cf_maybe_garbage_collect(s); }

void cf_ip_remove_heap_entry(CfSolver* s, int32_t variable) {
  cf_remove_heap_entry(s, variable);
}

/* ---------- configure / lifecycle ---------- */
static CfStatus cf_set_reduce_policy(CfSolver* s, CfReducePolicy policy) {
  cf_flush_all_clause_uses(s);
  s->reduce_policy = policy;
  if (policy == CF_RED_CADICAL) s->next_reduce_at = 300;
  if (policy == CF_RED_KISSAT) s->next_reduce_at = 1000;
  if (policy == CF_RED_SCOPE) {
    /* synsat.cpp:1128-1131: size metadata to clauses and compute each. */
    void* next = cf_grow_bytes(s->scope_meta, &s->scope_meta_cap,
                               s->clauses_len ? s->clauses_len : 1,
                               sizeof(CfClauseMeta));
    if (next == NULL) {
      s->callback_oom = true;
      s->terminal_error = true;
      return CF_OOM;
    }
    s->scope_meta = (CfClauseMeta*)next;
    s->scope_meta_len = s->clauses_len;
    for (size_t id = 0; id < s->clauses_len; id++)
      cf_compute_clause_metadata(s, (int32_t)id);
  } else {
    s->scope_meta_len = 0;
  }
  return CF_OK;
}
static void cf_set_restart_policy(CfSolver* s, CfRestartPolicy policy) {
  s->restart_policy = policy;
  s->restart_index = 1;
  s->restart_interval = 100;
  s->recent_lbd_window.len = 0;
  s->recent_lbd_next = 0;
  s->recent_lbd_count = 0;
  s->recent_lbd_sum = 0;
  s->global_lbd_average = 0.0;
  s->global_lbd_samples = 0;
}
/* synsat.cpp:1158-1182 set_seed / set_cold_restart_interval (saturating
 * re-arm from current conflicts; seed 0 / interval 0 disarms). */
static void cf_set_seed(CfSolver* s, uint64_t seed) {
  s->seed = seed;
  cf_mt64_seed(&s->rng, seed);
  if (seed != 0 && s->cold_restart_interval > 0) {
    s->next_cold_restart_at =
        s->stats.conflicts > UINT64_MAX - s->cold_restart_interval
            ? UINT64_MAX
            : s->stats.conflicts + s->cold_restart_interval;
  } else if (seed == 0) {
    s->next_cold_restart_at = 0;
  }
}
static void cf_set_cold_restart_interval(CfSolver* s, uint64_t conflicts) {
  s->cold_restart_interval = conflicts;
  if (conflicts > 0 && s->seed != 0) {
    s->next_cold_restart_at =
        s->stats.conflicts > UINT64_MAX - conflicts
            ? UINT64_MAX
            : s->stats.conflicts + conflicts;
  } else if (conflicts == 0) {
    s->next_cold_restart_at = 0;
  }
}
static void cf_set_decision_heuristic(CfSolver* s, bool vmtf) {
  s->vmtf = vmtf;
  s->vmtf_search = s->vmtf_last;
}
static void cf_set_mode_switching(CfSolver* s, bool enabled) {
  s->mode_switching = enabled;
  s->stable = false;
  if (enabled) {
    s->stable = s->mode_stable_only;
    s->vmtf = !s->stable && s->mode_focused_vmtf;
    s->vmtf_search = s->vmtf_last;
    s->mode_start_conflicts = s->stats.conflicts;
    s->mode_start_propagations = s->stats.propagations;
    s->next_rephase_at = s->stats.conflicts + 1000;
  }
}

CfStatus cf_configure(CfSolver* s, const CfOptions* o) {
  /* Status contract: any sub-call allocation failure surfaces as CF_OOM
   * (never CF_OK with the sticky terminal_error set). The only allocating
   * setters on this path are cf_set_reduce_policy (SCOPE metadata grow)
   * and cf_set_clause_subsumption (subocc rebuild); the remaining setters
   * (restart/decision/mode/seed/cold-restart/binary-implication) perform
   * no allocation and cannot set terminal_error. */
  if (cf_set_reduce_policy(s, o->reduce_policy) != CF_OK) return CF_OOM;
  if (s->terminal_error) return CF_OOM;
  if (o->reduce_interval) {
    if (o->reduce_policy != CF_RED_CADICAL && o->reduce_policy != CF_RED_KISSAT)
      s->next_reduce_at = o->reduce_interval > 1 ? o->reduce_interval : 1;
  }
  if (o->reduce_increment) s->reduce_increment = o->reduce_increment;
  s->arena_watch_order = o->arena_watch_order != 0;
  s->trail_reuse = o->trail_reuse != 0;
  cf_set_restart_policy(s, o->restart_policy);
  s->initial_polarity_positive = o->initial_polarity_positive != 0;
  {
    int8_t phase = s->initial_polarity_positive ? 1 : -1;
    for (size_t i = 0; i < s->saved_phase.len; i++) s->saved_phase.data[i] = phase;
  }
  if (o->vmtf) cf_set_decision_heuristic(s, true);
  s->reason_bumping = o->reason_bumping != 0;
  s->clause_minimization = o->clause_minimization != 0;
  /* Baseline configure order (main.cpp:3120-3124): synthesis ->
   * subsumption -> binsimp -> blocking -> shrinking (item 10; the
   * setters are independent, so this is audit cleanliness with zero
   * observable change on success. clause_minimization above has no
   * baseline configure counterpart. On subsumption rebuild failure
   * the sticky terminal error is set inside the rebuild, so the
   * not-yet-assigned blocking/shrinking fields are never observable
   * through a verdict.) */
  cf_set_synthesis_branching(s, o->synthesis_branching != 0);
  if (!cf_set_clause_subsumption(s, o->clause_subsumption != 0)) return CF_OOM;
  cf_set_binary_implication_simplification(s, o->binary_implication_simplification != 0);
  s->blocking_literals = o->blocking_literals != 0;
  s->clause_shrinking = o->clause_shrinking != 0;
  s->binary_strengthening = o->binary_strengthening;
  /* main.cpp:3126-3127: inprocessing lanes, then the interval only
   * when nonzero (0 keeps the solver default 4000). Anytime/stall
   * follow at their main.cpp:3142/3146 points below. */
  cf_set_inprocessing(s, &o->inprocess);
  if (o->inprocess_interval) cf_set_inprocess_interval(s, o->inprocess_interval);
  s->rephase_kissat = o->rephase_kissat != 0;
  if (o->mode_switching) {
    s->mode_focused_vmtf = o->mode_focused_vmtf != 0;
    s->mode_stable_only = o->mode_stable_only != 0;
    cf_set_mode_switching(s, true);
    if (!o->mode_focused_vmtf && o->first_mode_phase_conflicts)
      s->mode_conflicts = o->first_mode_phase_conflicts > 1 ? o->first_mode_phase_conflicts : 1;
  }
  if (o->vmtf) cf_set_decision_heuristic(s, true);
  if (o->inprocess_anytime) cf_set_inprocess_anytime(s, true);
  /* main.cpp:3143-3144: seed then cold-restart interval, only if nonzero */
  if (o->seed) cf_set_seed(s, o->seed);
  if (o->cold_restart_interval)
    cf_set_cold_restart_interval(s, o->cold_restart_interval);
  if (o->conflict_limit || o->propagation_limit) {
    s->conflict_limit = o->conflict_limit;
    s->propagation_limit = o->propagation_limit;
  }
  if (o->stall_inprocess) cf_set_stall_inprocess(s, true);
  s->phase_timing = o->phase_timing != 0;
  if (s->phase_timing) s->stats.phase_timing_enabled = 1;
  /* Final guard: no setter group above may leave a sticky terminal error
   * behind a CF_OK return. */
  if (s->terminal_error) return CF_OOM;
  return CF_OK;
}

/* synsat.cpp:4170 backtrack_to_root (Phase 11b cube hook). */
void cf_backtrack_to_root(CfSolver* s) {
  if (s == NULL) return;
  cf_cancel_until(s, 0);
}

/* synsat.cpp:4172-4252 select_split_variable (Phase 11b cube hook):
 * the activity-lookahead fallback behind the March scorer. The C++
 * min-heap shortlist is replaced by a repeated-scan selection of the
 * same top-`keep` set under the same total order (score descending,
 * variable ascending -- upstream's `worse` comparator), so the
 * returned variable is identical; only the allocation profile
 * differs (keep entries, no per-variable heap). */
typedef struct {
  double score;
  int32_t variable; /* 0-based */
} CfSplitCandidate;

static bool cf_split_candidate_better(const CfSplitCandidate* left,
                                      const CfSplitCandidate* right) {
  if (left->score != right->score) return left->score > right->score;
  return left->variable < right->variable;
}

/* Min-heap under the upstream `worse` order (synsat.cpp:4203-4218):
 * the root is the worst retained candidate (lowest score, ties the
 * highest variable). push/pop mirror std::push_heap/pop_heap with
 * that comparator, so the retained set and its final sort match. */
static void cf_split_heap_swap(CfSplitCandidate* heap, size_t a, size_t b) {
  CfSplitCandidate tmp = heap[a];
  heap[a] = heap[b];
  heap[b] = tmp;
}
static void cf_split_heap_push(CfSplitCandidate* heap, size_t n) {
  size_t at = n - 1;
  while (at > 0) {
    size_t parent = (at - 1) / 2;
    if (!cf_split_candidate_better(&heap[parent], &heap[at])) break;
    cf_split_heap_swap(heap, parent, at);
    at = parent;
  }
}
static void cf_split_heap_pop_worst(CfSplitCandidate* heap, size_t n) {
  size_t at = 0;
  if (n == 0) return;
  heap[0] = heap[n - 1];
  for (;;) {
    size_t left = 2 * at + 1, right = left + 1, worst = at;
    if (left < n - 1 &&
        cf_split_candidate_better(&heap[worst], &heap[left]))
      worst = left;
    if (right < n - 1 &&
        cf_split_candidate_better(&heap[worst], &heap[right]))
      worst = right;
    if (worst == at) break;
    cf_split_heap_swap(heap, at, worst);
    at = worst;
  }
}

int32_t cf_select_split_variable(CfSolver* s, const int32_t* assumptions,
                                 size_t n_assumptions, int32_t variable_limit,
                                 int32_t candidates) {
  int32_t largest_variable = 0;
  size_t i;
  int32_t limit, keep, variable;
  CfSplitCandidate* best;
  size_t best_len = 0;
  int base_level;
  size_t base_trail;
  int32_t chosen = 0;
  double chosen_product = -1.0;
  bool have_extension;
  if (s == NULL) return 0;
  if (n_assumptions > 0 && assumptions == NULL) return 0;
  for (i = 0; i < n_assumptions; i++) {
    int64_t lit = assumptions[i];
    int32_t var;
    if (lit < -CF_KMAX_VARIABLE || lit > CF_KMAX_VARIABLE) return 0;
    var = cf_abs_lit(assumptions[i]);
    if (s->extension_starts.len > 0 &&
        cf_variable_eliminated(s, var)) {
      /* cdcl check_not_eliminated throws here; the cube caller treats
       * abandon (0) as unsplittable. No state change yet. */
      return 0;
    }
    if (var > largest_variable) largest_variable = var;
  }
  if (!s->consistent) return 0;
  cf_cancel_until(s, 0);
  if (largest_variable > 0 &&
      !cf_ensure_variable_bool(s, largest_variable, true)) {
    return 0;
  }
  limit = variable_limit < s->variable_count ? variable_limit : s->variable_count;
  if (limit <= 0) return 0;
  if (cf_propagate(s) != CF_NO_CONFLICT) {
    cf_cancel_until(s, 0);
    return 0;
  }
  for (i = 0; i < n_assumptions; i++) {
    int32_t lit = assumptions[i];
    int value;
    if (lit == 0) continue;
    value = cf_lit_value(s, lit);
    if (value > 0) continue;
    if (value < 0) {
      cf_cancel_until(s, 0);
      return 0;
    }
    if (!cf_new_decision_level_bool(s) || !cf_enqueue_unassigned(s, lit, -1)) {
      cf_cancel_until(s, 0);
      return 0;
    }
    if (cf_propagate(s) != CF_NO_CONFLICT) {
      cf_cancel_until(s, 0);
      return 0;
    }
  }
  keep = candidates < 1 ? 1 : candidates;
  if (keep > limit) keep = limit;
  /* +1: the push-then-pop-worst step transiently holds keep+1
   * entries (upstream reserves keep+1 likewise). */
  best = (CfSplitCandidate*)malloc(((size_t)keep + 1) *
                                   sizeof(CfSplitCandidate));
  if (best == NULL) {
    cf_cancel_until(s, 0);
    return 0;
  }
  have_extension = s->extension_starts.len > 0;
  for (variable = 0; variable < limit; variable++) {
    CfSplitCandidate candidate;
    if ((variable & 4095) == 0 && cf_solver_is_interrupted(s)) {
      free(best);
      cf_cancel_until(s, 0);
      return 0;
    }
    if (cf_variable_value(s, variable) != 0) continue;
    if ((size_t)variable < s->variable_active.len &&
        s->variable_active.data[variable] == CF_VAR_INACTIVE)
      continue;
    if (have_extension && cf_variable_eliminated(s, variable + 1)) continue;
    candidate.score = cf_branching_score(s, variable);
    candidate.variable = variable;
    if (best_len == (size_t)keep &&
        !cf_split_candidate_better(&candidate, &best[0]))
      continue;
    best[best_len++] = candidate;
    cf_split_heap_push(best, best_len);
    if (best_len > (size_t)keep) {
      cf_split_heap_pop_worst(best, best_len);
      best_len--;
    }
  }
  if (best_len == 0) {
    free(best);
    cf_cancel_until(s, 0);
    return 0;
  }
  /* Sort retained candidates best-first (score desc, variable asc):
   * insertion sort, keep <= limit and typically <= 1024. */
  for (i = 1; i < best_len; i++) {
    CfSplitCandidate key = best[i];
    size_t j = i;
    while (j > 0 && cf_split_candidate_better(&key, &best[j - 1])) {
      best[j] = best[j - 1];
      j--;
    }
    best[j] = key;
  }
  base_level = cf_decision_level(s);
  base_trail = s->trail_len;
  for (i = 0; i < best_len; i++) {
    double propagated[2];
    bool failed = false;
    int side;
    variable = best[i].variable;
    for (side = 0; side < 2; side++) {
      int32_t conflict;
      int32_t lit = side == 0 ? variable + 1 : -(variable + 1);
      if (!cf_new_decision_level_bool(s) || !cf_enqueue_unassigned(s, lit, -1)) {
        propagated[side] = (double)(s->trail_len - base_trail);
        cf_cancel_until(s, base_level);
        failed = true;
        continue;
      }
      conflict = cf_propagate(s);
      propagated[side] = (double)(s->trail_len - base_trail);
      cf_cancel_until(s, base_level);
      if (conflict == CF_ABORTED) {
        free(best);
        cf_cancel_until(s, 0);
        return 0;
      }
      if (conflict != CF_NO_CONFLICT) failed = true;
    }
    if (failed) continue;
    {
      double product = propagated[0] * propagated[1];
      if (product > chosen_product) {
        chosen_product = product;
        chosen = variable + 1;
      }
    }
  }
  if (chosen == 0) chosen = best[0].variable + 1;
  free(best);
  cf_cancel_until(s, 0);
  return chosen;
}

/* synsat.cpp:1969 set_initial_phases: validate entries, store pending,
 * apply nonzero entries to the existing saved_phase prefix. */
CfStatus cf_set_initial_phases(CfSolver* s, const int8_t* phases, size_t n) {
  size_t i, count;
  if (s == NULL) return CF_INVALID;
  if (n > 0 && phases == NULL) return CF_INVALID;
  for (i = 0; i < n; i++)
    if (phases[i] < -1 || phases[i] > 1) return CF_INVALID;
  if (!CfI8Vec_reserve(&s->initial_phases, n)) {
    s->terminal_error = true;
    return CF_OOM;
  }
  if (n > 0) memcpy(s->initial_phases.data, phases, n);
  s->initial_phases.len = n;
  count = n < s->saved_phase.len ? n : s->saved_phase.len;
  for (i = 0; i < count; i++)
    if (phases[i] != 0) s->saved_phase.data[i] = phases[i];
  return CF_OK;
}

CfSolver* cf_new(void) {
  CfSolver* s = (CfSolver*)cfp_calloc(1, sizeof(CfSolver));
  if (s == NULL) return NULL;
#if !defined(_WIN32)
  atomic_init(&s->interrupted, 0);
#endif
  s->consistent = true;
  s->reduce_policy = CF_RED_LBD;
  s->restart_policy = CF_RST_GEOMETRIC;
  s->blocking_literals = true;
  s->clause_minimization = true;
  s->binary_strengthening.max_size = 0xFFFFFFFFu;
  s->binary_strengthening.max_lbd = 0xFFFFFFFFu;
  s->binary_strengthening.max_scans = 0xFFFFFFFFFFFFFFFFull;
  s->initial_polarity_positive = true;
  s->arena_watch_order = true;
  s->variable_increment = 1.0;
  s->next_reduce_at = 2000;
  s->restart_interval = 100;
  s->restart_index = 1;
  s->dynamic_restart_min_conflicts = 50;
  s->mode_focused_vmtf = true;
  s->mode_conflicts = 1000;
  s->stable_luby_index = 1;
  s->stable_restart_interval = 1024;
  s->next_rephase_at = 1000;
  s->vmtf_first = -1;
  s->vmtf_last = -1;
  s->vmtf_search = -1;
  s->vivify_ignore_ref = UINT32_MAX;
  s->inprocess_interval = 4000; /* synsat.hpp:1026 */
  s->census_eval_limit = UINT64_MAX; /* synsat.hpp:783 (~0ULL) */
  s->census_eval_stride = 1;        /* synsat.hpp:784 */
  s->literal_marks.len = 0;
  /* Phase 11: pre-initialize the process-lazy caches (QPF frequency,
   * dwarf env toggles) on the creating thread. Both inits are also
   * thread-safe under concurrent first use (see cf_now_ns /
   * cf_dwarf_toggles); this just makes the common embedding pattern
   * (create on the owner thread, then fan out) take the fast path
   * from the first concurrent solve. No cfp_* allocation happens
   * here, so OOM-injection counting is unaffected. */
  {
    bool dwarf_exact = false, dwarf_cheap = false;
    (void)cf_now_ns();
    cf_dwarf_toggles(&dwarf_exact, &dwarf_cheap);
  }
  return s;
}

void cf_free(CfSolver* s) {
  if (s == NULL) return;
  if (s->watch_lists != NULL) {
    for (size_t i = 0; i < s->watch_lists_len; i++)
      if ((s->watch_lists[i].clauses.capacity & CF_CLAUSE_DIRECT) != 0)
        cfp_free(s->watch_lists[i].clauses.u.data);
  }
  cfp_free(s->watch_lists);
  cfp_free(s->clauses);
  cfp_free(s->arena);
  CfIntVec_free(&s->live_long_learned);
  CfIntVec_free(&s->minimize_membership);
  CfU8Vec_free(&s->literal_marks);
  CfU32Vec_free(&s->minimize_visit);
  CfIntVec_free(&s->analyze_touched);
  CfIntVec_free(&s->learned_scratch);
  CfIntVec_free(&s->minimize_stack);
  CfIntVec_free(&s->minimize_visited);
  CfIntVec_free(&s->minimize_removed);
  CfIntVec_free(&s->minimize_order);
  CfU8Vec_free(&s->shrink_mark);
  CfIntVec_free(&s->shrink_marked);
  CfIntVec_free(&s->shrink_level_vals);
  CfIntVec_free(&s->shrink_level_idx);
  CfIntVec_free(&s->shrink_variables);
  CfIntVec_free(&s->add_clause_scratch);
  cfp_free(s->pending_root_units);
  cfp_free(s->binary_pool);
  cfp_free(s->watcher_pool);
  cfp_free(s->value_storage);
  cfp_free(s->info);
  cfp_free(s->trail);
  cfp_free(s->trail_limits);
  CfU8Vec_free(&s->seen);
  CfU32Vec_free(&s->level_seen);
  CfDoubleVec_free(&s->variable_activity);
  CfIntVec_free(&s->heap_position);
  CfI8Vec_free(&s->saved_phase);
  CfI8Vec_free(&s->target_phase);
  CfI8Vec_free(&s->best_phase);
  CfI8Vec_free(&s->initial_phases);
  CfU8Vec_free(&s->variable_active);
  cfp_free(s->variable_scope);
  CfIntVec_free(&s->assumption_by_level);
  CfIntVec_free(&s->assumption_core);
  CfU32Vec_free(&s->core_seen);
  CfU32Vec_free(&s->assumption_seen);
  CfIntVec_free(&s->core_stack);
  CfIntVec_free(&s->model);
  cf_free_exported_clauses(s->exported_clauses, s->exported_len);
  CfIntVec_free(&s->vmtf_prev);
  CfIntVec_free(&s->vmtf_next);
  CfU64Vec_free(&s->vmtf_stamp);
  cfp_free(s->heap_storage);
  CfIntVec_free(&s->recent_lbd_window);
  CfU8Vec_free(&s->reduce_locked);
  CfIntVec_free(&s->reduce_candidates);
  cfp_free(s->reduce_generic);
  cfp_free(s->scope_meta);
  CfIntVec_free(&s->metadata_gates);
  CfIntVec_free(&s->metadata_rows);
  cfp_free(s->gc_compact_meta);
  cfp_free(s->gc_remap);
  cfp_free(s->gc_compact_clauses);
  CfIntVec_free(&s->gc_compact_literals);
  CfIntVec_free(&s->gc_placement);
  CfIntVec_free(&s->gc_order);
  CfU8Vec_free(&s->gc_placed);
  cfp_free(s->subocc_offsets);
  cfp_free(s->subocc_counts);
  cfp_free(s->subocc_caps);
  cfp_free(s->subocc_entries);
  /* Proof recording state (Phase 5). Reserved-but-unfilled DRUP slots
   * (attach failures) hold literal buffers past proof_steps_len. */
  for (size_t i = 0; i < s->proof_steps_cap; i++)
    CfIntVec_free(&s->proof_steps[i].literals);
  cfp_free(s->proof_steps);
  if (s->lrup_log != NULL) {
    cf_lrup_log_free((CfLrupLog*)s->lrup_log);
    cfp_free(s->lrup_log);
  }
  CfI64Vec_free(&s->lrup_refs);
  CfU32Vec_free(&s->lrup_seen);
  CfIntVec_free(&s->lrup_stack);
  CfI64Vec_free(&s->lrup_hint_scratch);
  CfIntVec_free(&s->lrup_binary_lits);
  CfIntVec_free(&s->lrup_binary_reasons);
  CfI64Vec_free(&s->root_unit_refs);
  CfIntVec_free(&s->root_unit_stack);
  CfI64Vec_free(&s->root_unit_hints);
  CfIntVec_free(&s->root_false_scratch);
  CfI64Vec_free(&s->gc_compact_refs);
  CfU8Vec_free(&s->frozen);
  CfU8Vec_free(&s->eliminated);
  CfIntVec_free(&s->extension);
  CfU64Vec_free(&s->extension_starts);
  CfU32Vec_free(&s->inprocess_mark);
  CfU32Vec_free(&s->vivify_seen);
  CfIntVec_free(&s->vivify_stack);
  CfU32Vec_free(&s->root_locked_seen);
  CfU32Vec_free(&s->subsume_locked_seen);
  CfIntVec_free(&s->elim_fail_bound);
  CfIntVec_free(&s->elim_fail_occ);
  CfU32Vec_free(&s->occ_offsets);
  CfU32Vec_free(&s->occ_counts);
  CfU32Vec_free(&s->occ_caps);
  CfIntVec_free(&s->occ_entries);
  CfIntVec_free(&s->census_all_structural);
  cfp_free(s->census_occ_offsets);
  cfp_free(s->census_occ_entries);
  CfI8Vec_free(&s->census_assign);
  CfIntVec_free(&s->census_queue);
  CfU8Vec_free(&s->sob_extra_flag);
  CfIntVec_free(&s->sob_structural_all);
  CfIntVec_free(&s->sob_sim_vars);
  CfIntVec_free(&s->sob_other_vars);
  CfIntVec_free(&s->sob_extra_list);
  CfI8Vec_free(&s->sob_polarity_override);
  cfp_free(s);
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
