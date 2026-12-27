/* cf_propagate.c - absorbed from cport/propagate.c (967 lines) with the
 * CpSolver view/callbacks deleted (plan 3.1): reserves act directly on
 * owned CfSolver fields, TieredLBD refresh is inlined via
 * cf_refresh_used_clause, poll reads the owned interrupt flag, and the
 * native-AMO block is a compiled-unreachable stub (CSR always empty). */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include "cf_propagate.h"
#include "cf_solver.h"
#include "cf_vec.h"

#include <stdlib.h>
#include <string.h>

#if defined(_MSC_VER)
#include <immintrin.h>
#endif

#define CF_CLAUSE_HEADER 4
#define CF_HEADER_USES 3

static void cf_prefetch_t0(const void* address) {
#if defined(__clang__) || defined(__GNUC__)
  __builtin_prefetch(address, 0, 3);
#elif defined(_MSC_VER)
  _mm_prefetch((const char*)address, _MM_HINT_T0);
#else
  (void)address;
#endif
}

static uint32_t cf_abs_u(int32_t literal) {
  int64_t value = (int64_t)literal;
  return (uint32_t)(value < 0 ? -value : value);
}

/* Pool reserve: grow allocation to >= need elements and publish the
 * high-water extent len=need (matches the integrated trampolines). */
static bool cf_pool_reserve(void** data, size_t* cap, size_t* len, size_t need, size_t elem) {
  void* next = cf_grow_bytes(*data, cap, need, elem);
  if (next == NULL) return false;
  *data = next;
  *len = need;
  return true;
}

static bool cf_segment_growth(uint32_t size, uint32_t capacity, uint32_t begin,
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

bool cf_append_binary_implication(CfSolver* s, size_t list_index, CfBinaryImplication imp) {
  CfWatchSegment* seg = &s->watch_lists[list_index].binary;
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
  if (!cf_segment_growth(seg->size, seg->capacity, seg->begin, s->binary_pool_len,
                         &new_begin, &new_capacity, &need))
    return false;
  if (!cf_pool_reserve((void**)&s->binary_pool, &s->binary_pool_cap, &s->binary_pool_len,
                       need, sizeof(CfBinaryImplication)))
    return false;
  CfBinaryImplication* base = s->binary_pool;
  for (uint32_t i = 0; i < old_size; i++) base[new_begin + i] = base[seg->begin + i];
  seg->begin = new_begin;
  seg->capacity = new_capacity;
  base[new_begin + old_size] = imp;
  seg->size = old_size + 1u;
  return true;
}

static bool cf_clause_new_capacity(uint32_t size, uint32_t capacity, uint32_t* grown) {
  if (size > capacity) return false;
  if (capacity > UINT32_MAX / 2) return false;
  if (size > UINT32_MAX - 4u) return false;
  uint32_t g = capacity != 0 ? capacity * 2u : 8u;
  if (g < size + 4u) g = size + 4u;
#if SIZE_MAX / 8 <= UINT32_MAX /* sizeof(CfWatcher)==8 (_Static_assert in cf_propagate.h) */
  if ((uint64_t)g > (uint64_t)SIZE_MAX / sizeof(CfWatcher)) return false;
#endif
  *grown = g;
  return true;
}

static bool cf_clause_grow_direct(CfSolver* s, size_t list_index, uint32_t need, bool migrate) {
  CfClauseList* seg = &s->watch_lists[list_index].clauses;
  if (migrate) {
    CfWatcher* fresh = (CfWatcher*)cfp_malloc((size_t)need * sizeof(CfWatcher));
    if (fresh == NULL) return false;
    if (seg->size != 0)
      memcpy(fresh, s->watcher_pool + seg->u.begin, (size_t)seg->size * sizeof(CfWatcher));
    seg->u.data = fresh;
    seg->capacity = need | CF_CLAUSE_DIRECT;
    return true;
  }
  void* next = cfp_realloc(seg->u.data, (size_t)need * sizeof(CfWatcher));
  if (next == NULL) return false;
  seg->u.data = (CfWatcher*)next;
  seg->capacity = need | CF_CLAUSE_DIRECT;
  return true;
}

static bool cf_clause_grow_flat(CfSolver* s, size_t list_index, uint32_t* new_capacity) {
  CfClauseList* seg = &s->watch_lists[list_index].clauses;
  uint32_t old_size = seg->size;
  uint32_t new_begin = 0, grown = 0;
  size_t need = 0;
  if (!cf_segment_growth(seg->size, CF_CLAUSE_CAP(seg->capacity), seg->u.begin,
                         s->watcher_pool_len, &new_begin, &grown, &need))
    return false;
  if (!cf_pool_reserve((void**)&s->watcher_pool, &s->watcher_pool_cap, &s->watcher_pool_len,
                       need, sizeof(CfWatcher)))
    return false;
  CfWatcher* base = s->watcher_pool;
  for (uint32_t i = 0; i < old_size; i++) base[new_begin + i] = base[seg->u.begin + i];
  seg->u.begin = new_begin;
  seg->capacity = grown;
  *new_capacity = grown;
  return true;
}

bool cf_append_watcher(CfSolver* s, size_t list_index, CfWatcher watcher) {
  CfClauseList* seg = &s->watch_lists[list_index].clauses;
  uint32_t cap = CF_CLAUSE_CAP(seg->capacity);
  bool direct = (seg->capacity & CF_CLAUSE_DIRECT) != 0;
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
  if (!cf_clause_new_capacity(seg->size, cap, &grown)) return false;
  if (direct) {
    if (!cf_clause_grow_direct(s, list_index, grown, false)) return false;
  } else if (seg->size >= (uint32_t)CF_WATCHER_MIGRATE_T) {
    if (!cf_clause_grow_direct(s, list_index, grown, true)) return false;
  } else {
    uint32_t nc = 0;
    if (!cf_clause_grow_flat(s, list_index, &nc)) return false;
  }
  seg = &s->watch_lists[list_index].clauses;
  if (seg->capacity & CF_CLAUSE_DIRECT) seg->u.data[seg->size++] = watcher;
  else s->watcher_pool[seg->u.begin + seg->size++] = watcher;
  return true;
}

/* Grow a clauses list (only) so one more watcher fits, without appending. */
static bool cf_ensure_clause_capacity(CfSolver* s, size_t list_index) {
  CfClauseList* seg = &s->watch_lists[list_index].clauses;
  uint32_t cap = CF_CLAUSE_CAP(seg->capacity);
  bool direct = (seg->capacity & CF_CLAUSE_DIRECT) != 0;
  if (seg->size > cap) return false;
  if (direct) {
    if (cap != 0 && seg->u.data == NULL) return false;
  } else if ((uint64_t)seg->u.begin + (uint64_t)cap > (uint64_t)s->watcher_pool_len) {
    return false;
  }
  if (seg->size < cap) return true;
  uint32_t grown = 0;
  if (!cf_clause_new_capacity(seg->size, cap, &grown)) return false;
  if (direct) return cf_clause_grow_direct(s, list_index, grown, false);
  if (seg->size >= (uint32_t)CF_WATCHER_MIGRATE_T)
    return cf_clause_grow_direct(s, list_index, grown, true);
  uint32_t nc = 0;
  return cf_clause_grow_flat(s, list_index, &nc);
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
} CfCounters;

static void cf_counters_flush(CfSolver* s, const CfCounters* c) {
  s->stats.propagations += c->propagations;
  s->stats.binary_visits += c->binary_visits;
  s->stats.binary_propagations += c->binary_propagations;
  s->stats.binary_conflicts += c->binary_conflicts;
  s->stats.watcher_visits += c->watcher_visits;
  s->stats.watcher_blocker_hits += c->blocker_hits;
  s->stats.watcher_clause_fetches += c->watcher_visits - c->blocker_hits;
  s->stats.watcher_stale_entries += c->watcher_stale_entries;
  s->stats.watcher_relocations += c->watcher_relocations;
  s->stats.long_clause_literal_scans += c->long_clause_literal_scans;
  s->stats.reason_uses += c->propagations;
  s->stats.native_cardinality_propagations += c->native_propagations;
  s->stats.native_cardinality_conflicts += c->native_conflicts;
}

static void cf_preserve_tail(CfCounters* counters, CfWatcher** read_io,
                             CfWatcher** write_io, CfWatcher* begin,
                             CfWatcher* end, CfClauseList* segment) {
  counters->watcher_visits += (uint64_t)(*read_io - begin);
  if (*read_io != *write_io) {
    CfWatcher* compacted = *write_io;
    while (*read_io != end) *compacted++ = *(*read_io)++;
    segment->size = (uint32_t)(compacted - begin);
  }
}

#define CF_ASSIGN_FAST(literal_, reason_, ok_)                                     \
  do {                                                                             \
    (ok_) = true;                                                                  \
    size_t len_ = s->trail_len;                                                    \
    if (len_ >= trail_limit) {                                                     \
      if (!cf_trail_reserve_one(s)) {                                              \
        (ok_) = false;                                                             \
      } else {                                                                     \
        trail_limit = s->trail_sized;                                              \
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

int32_t cf_propagate(CfSolver* s) {
  if (s->terminal_error) return CF_PROP_OOM;
  if (s->queue_head == s->trail_len) return CF_NO_CONFLICT;
  CfCounters counters;
  memset(&counters, 0, sizeof(counters));

  int8_t* values = s->values;
  CfVarInfo* info = s->info;
  CfWatchLists* watch_lists = s->watch_lists;
  bool blocking = s->blocking_literals;
  bool keep_satisfied_watch = s->vmtf;
  uint32_t ignored = s->vivify_ignore_ref;
  int32_t level = (int32_t)s->trail_limits_len;
  size_t trail_limit = s->trail_sized;
  bool assign_ok;

  uint32_t interrupt_countdown = 1024;
  uint64_t amo_visited = 0;
  /* Native AMO stub: CSR always empty Phase 1 (no AMO constraints can be
   * added), so this is false and the block below is unreachable. */
  const bool native = s->amo_occ_offsets != NULL && s->amo_con_offsets != NULL &&
                      s->amo_var_count != 0;
  (void)amo_visited;
  while (s->queue_head < s->trail_len) {
    if (--interrupt_countdown == 0) {
      interrupt_countdown = 1024;
      if (cf_solver_is_interrupted(s)) {
        cf_counters_flush(s, &counters);
        return CF_ABORTED;
      }
    }
    int32_t assigned = s->trail[s->queue_head];
    if (s->queue_head + 8 < s->trail_len) {
      int32_t future = s->trail[s->queue_head + 8];
      cf_prefetch_t0(&watch_lists[cf_literal_index_of(future)]);
    }
    if (s->queue_head + 3 < s->trail_len) {
      int32_t future = s->trail[s->queue_head + 3];
      CfWatchLists* future_lists = &watch_lists[cf_literal_index_of(future)];
      if (future_lists->binary.size != 0)
        cf_prefetch_t0(s->binary_pool + future_lists->binary.begin);
      if (future_lists->clauses.size != 0)
        cf_prefetch_t0((future_lists->clauses.capacity & CF_CLAUSE_DIRECT) != 0
                           ? (const void*)future_lists->clauses.u.data
                           : (const void*)(s->watcher_pool + future_lists->clauses.u.begin));
    }

    if (native && assigned > 0 && (uint32_t)(assigned - 1) < s->amo_var_count) {
      uint32_t selected = (uint32_t)(assigned - 1);
      uint32_t occ_begin = s->amo_occ_offsets[selected];
      uint32_t occ_end = s->amo_occ_offsets[selected + 1];
      for (uint32_t oi = occ_begin; oi < occ_end; oi++) {
        uint32_t constraint_id = (uint32_t)s->amo_occ_entries[oi];
        uint32_t var_begin = s->amo_con_offsets[constraint_id];
        uint32_t var_end = s->amo_con_offsets[constraint_id + 1];
        for (uint32_t vi = var_begin; vi < var_end; vi++) {
          int32_t other = s->amo_con_vars[vi];
          if (other == assigned) continue;
          if (((amo_visited++) & 4095U) == 0U && cf_solver_is_interrupted(s)) {
            cf_counters_flush(s, &counters);
            return CF_ABORTED;
          }
          int32_t native_value = (int32_t)values[-other];
          if (native_value > 0) continue;
          int32_t native_reason = cf_amo_reason(s, assigned, other);
          watch_lists = s->watch_lists;
          values = s->values;
          info = s->info;
          if (native_reason < 0 || s->callback_oom) {
            cf_counters_flush(s, &counters);
            return CF_PROP_OOM;
          }
          if (native_value < 0) {
            counters.native_conflicts++;
            cf_counters_flush(s, &counters);
            return native_reason;
          }
          CF_ASSIGN_FAST(-other, native_reason, assign_ok);
          if (!assign_ok) {
            cf_counters_flush(s, &counters);
            return CF_PROP_OOM;
          }
          counters.native_propagations++;
        }
      }
    }

    int32_t falsified = -assigned;
    CfWatchLists* lists = &watch_lists[cf_literal_index_of(assigned)];

    {
      CfWatchSegment* binary_segment = &lists->binary;
      if (binary_segment->size != 0) {
        CfBinaryImplication* base = s->binary_pool;
        CfBinaryImplication* begin = base + binary_segment->begin;
        CfBinaryImplication* end = begin + binary_segment->size;
        CfBinaryImplication* poll_at =
            begin + (ptrdiff_t)((end - begin) < 4096 ? (size_t)(end - begin) : 4096);
        CfBinaryImplication* implication = begin;
        while (implication != end) {
          if (implication == poll_at) {
            if (cf_solver_is_interrupted(s)) {
              counters.binary_visits += (uint64_t)(implication - begin);
              cf_counters_flush(s, &counters);
              return CF_ABORTED;
            }
            poll_at += (ptrdiff_t)((end - poll_at) < 4096 ? (size_t)(end - poll_at) : 4096);
          }
          int32_t value = (int32_t)values[implication->implied];
          if (value == 0) {
            CF_ASSIGN_FAST(implication->implied, implication->reason, assign_ok);
            if (!assign_ok) {
              counters.binary_visits += (uint64_t)(implication - begin) + 1u;
              cf_counters_flush(s, &counters);
              return CF_PROP_OOM;
            }
            counters.binary_propagations++;
          } else if (value < 0) {
            counters.binary_visits += (uint64_t)(implication - begin) + 1u;
            counters.binary_conflicts++;
            cf_counters_flush(s, &counters);
            return implication->reason;
          }
          implication++;
        }
        counters.binary_visits += (uint64_t)(end - begin);
      }
    }

    {
      CfClauseList* clause_segment = &lists->clauses;
      if (clause_segment->size != 0) {
        bool clause_direct = (clause_segment->capacity & CF_CLAUSE_DIRECT) != 0;
        CfWatcher* watcher_base = clause_direct ? clause_segment->u.data : s->watcher_pool;
        CfWatcher* begin = clause_direct ? watcher_base
                                         : watcher_base + clause_segment->u.begin;
        CfWatcher* end = begin + clause_segment->size;
        CfWatcher* read = begin;
        CfWatcher* write = begin;
        CfWatcher* poll_at =
            begin + (ptrdiff_t)((end - begin) < 4096 ? (size_t)(end - begin) : 4096);
        bool blocker_armed = false;
        (void)blocker_armed;
        int32_t* arena = s->arena;

        while (read != end) {
          if (read == poll_at) {
            if (cf_solver_is_interrupted(s)) {
              cf_preserve_tail(&counters, &read, &write, begin, end, clause_segment);
              cf_counters_flush(s, &counters);
              return CF_ABORTED;
            }
            poll_at += (ptrdiff_t)((end - poll_at) < 4096 ? (size_t)(end - poll_at) : 4096);
          }
#if CF_BLOCKER_X4
          if (blocking && blocker_armed && write == read) {
            CfWatcher* limit = poll_at < end ? poll_at : end;
            if ((size_t)(limit - read) >= 4) {
              int32_t a = (int32_t)values[read[0].blocker];
              int32_t b = (int32_t)values[read[1].blocker];
              int32_t c = (int32_t)values[read[2].blocker];
              int32_t d = (int32_t)values[read[3].blocker];
              if ((a + b) + (c + d) == 4) {
                counters.blocker_hits += 4;
                read += 4;
                write += 4;
                continue;
              }
              if (a > 0) {
                counters.blocker_hits += 1;
                read += 1;
                write += 1;
                continue;
              }
            }
          }
#endif
          CfWatcher watcher = *read++;
          blocker_armed = false;
          if (blocking && values[watcher.blocker] > 0) {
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
          int32_t* header = literals - CF_CLAUSE_HEADER;
          size_t literal_count = (size_t)header[1];
          if (literal_count < 3) {
            counters.watcher_stale_entries++;
            continue;
          }
#if CF_BRANCHLESS_WATCHED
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
            CfWatcher kept;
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
            counters.long_clause_literal_scans++;
            header[2] = (int32_t)k;
            if (value > 0 && keep_satisfied_watch) {
              CfWatcher kept;
              kept.ref = watcher.ref;
              kept.blocker = literals[k];
              *write++ = kept;
            } else {
              int32_t replacement = literals[k];
              size_t dest_index = (size_t)cf_literal_index_of(-replacement);
              CfWatcher moved;
              moved.ref = watcher.ref;
              moved.blocker = other;
              if (watch_lists[dest_index].clauses.size ==
                  CF_CLAUSE_CAP(watch_lists[dest_index].clauses.capacity)) {
                ptrdiff_t read_offset = read - begin;
                ptrdiff_t write_offset = write - begin;
                ptrdiff_t end_offset = end - begin;
                ptrdiff_t poll_offset = poll_at - begin;
                if (!cf_ensure_clause_capacity(s, dest_index)) {
                  cf_preserve_tail(&counters, &read, &write, begin, end, clause_segment);
                  cf_counters_flush(s, &counters);
                  return CF_PROP_OOM;
                }
                clause_direct = (clause_segment->capacity & CF_CLAUSE_DIRECT) != 0;
                watcher_base = clause_direct ? clause_segment->u.data : s->watcher_pool;
                begin = clause_direct ? watcher_base
                                      : watcher_base + clause_segment->u.begin;
                end = begin + end_offset;
                read = begin + read_offset;
                write = begin + write_offset;
                poll_at = begin + poll_offset;
                arena = s->arena;
                values = s->values;
                info = s->info;
              }
              literals[k] = literals[watched];
              literals[watched] = replacement;
              CfClauseList* dest = &watch_lists[dest_index].clauses;
              if ((dest->capacity & CF_CLAUSE_DIRECT) != 0)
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
            CfWatcher kept;
            kept.ref = watcher.ref;
            kept.blocker = other;
            *write++ = kept;
          }
          if (other_value < 0) {
            cf_preserve_tail(&counters, &read, &write, begin, end, clause_segment);
            cf_counters_flush(s, &counters);
            return clause_id;
          }
          if (s->reduce_policy == CF_RED_TIERED_LBD) {
            cf_refresh_used_clause(s, clause_id);
            arena = s->arena;
            if (s->callback_oom) {
              cf_preserve_tail(&counters, &read, &write, begin, end, clause_segment);
              cf_counters_flush(s, &counters);
              return CF_PROP_OOM;
            }
          } else {
            header[CF_HEADER_USES] =
                (int32_t)((uint32_t)header[CF_HEADER_USES] + 1u);
          }
          CF_ASSIGN_FAST(other, clause_id, assign_ok);
          if (!assign_ok) {
            cf_preserve_tail(&counters, &read, &write, begin, end, clause_segment);
            cf_counters_flush(s, &counters);
            return CF_PROP_OOM;
          }
        }
        counters.watcher_visits += (uint64_t)(end - begin);
        clause_segment->size = (uint32_t)(write - begin);
      }
    }
    s->queue_head++;
  }
  (void)cf_abs_u;
  cf_counters_flush(s, &counters);
  return CF_NO_CONFLICT;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
