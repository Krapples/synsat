/* C17 port of the v2 Solver::propagate hot core (cdcl/synsat.cpp).
 *
 * Mirrors the layout of the C++ prototype: a 24-byte WatchLists directory
 * entry per literal (two 12-byte WatchSegments), flat binary_pool /
 * watcher_pool segments addressed by offset, a clause arena of
 * [id, size, scan_pos, uses] headers followed by literals, and int8
 * values indexed around the middle element (values[lit] for signed lit).
 *
 * Integrated scope (Solver::propagate owns the storage and passes a
 * per-call CpSolver view of it): interrupt polling, the native
 * at-most-one block (over flattened AMO CSR passed in the view), and
 * the tiered-LBD reason refresh (callback) are all ported; allocation
 * growth goes through reserve callbacks into the owner's vectors when
 * they are set, and through realloc in the standalone test setup when
 * they are NULL. Conflict return, tail preservation, blocker hits,
 * relocations (watch moves), the satisfied-other retention, the
 * keep-satisfied-watch path and the circular long-clause scan follow
 * cdcl/synsat.cpp propagate().
 */
#ifndef CPORT_PROPAGATE_H
#define CPORT_PROPAGATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* This header is included from C++ (cdcl/synsat.cpp) as well as C;
 * MSVC C++ has no _Static_assert keyword. */
#ifdef __cplusplus
#define CP_STATIC_ASSERT(condition, message) static_assert(condition, message)
#else
#define CP_STATIC_ASSERT(condition, message) _Static_assert(condition, message)
#endif

#if defined(__clang__)
/* CpSolver is a cold state struct; its padding is not the hot layout
 * (the asserted 8/12/24-byte types above/below carry no padding). */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wpadded"
#endif

/* CP_NO_CONFLICT and CP_ABORTED mirror the C++ kNoConflict/kInterrupted;
 * CP_OOM is an allocation failure inside propagation (FATAL: the
 * integrated caller turns it into a C++ bad_alloc after syncing the
 * view back, and the solver must not be resumed afterwards - a failed
 * assign/relocation may be partially committed by design of the fatal
 * path, so CP_OOM is never an interruption); CP_CONFIG is a loud
 * integrated-configuration error (a mandatory callback is missing). */
enum { CP_NO_CONFLICT = -1, CP_ABORTED = -2, CP_OOM = -3, CP_CONFIG = -4 };

/* HEAD kMaxVariable (cdcl/synsat.cpp): literals outside this range are
 * rejected by the standalone helpers instead of overflowing index math
 * (cp_abs_lit computes the magnitude in int64, so INT32_MIN is safe). */
enum { CP_MAX_VARIABLE = 1073741824 };

/* Watched-literal selection ablation toggle: 1 = both-loads branchless
 * form (the v2 prototype default), 0 = HEAD's conditional select-other
 * single load. Set by the build (SYNSAT_CP_BRANCHLESS_WATCHED). */
#ifndef CP_BRANCHLESS_WATCHED
#define CP_BRANCHLESS_WATCHED 1
#endif

/* Scalar blocker-x4 (Astra R2 item 1) ablation toggle: 1 = enabled. */
#ifndef CP_BLOCKER_X4
#define CP_BLOCKER_X4 1
#endif

typedef struct {
  uint32_t ref;
  int32_t blocker;
} CpWatcher;

typedef struct {
  int32_t implied;
  int32_t reason;
} CpBinaryImplication;

typedef struct {
  uint32_t begin;
  uint32_t size;
  uint32_t capacity;
} CpWatchSegment;

/* Hybrid per-list watcher arm (cintsentinel Temp experiment): each
 * clauses list is either a flat-pool segment (DIRECT bit clear) or a
 * direct owner buffer (CP_CLAUSE_DIRECT set in capacity). A flat list
 * migrates to direct at a growth event when its size reaches
 * CP_WATCHER_MIGRATE_T. 16-byte descriptor; real capacities stay
 * below 2^31 (growth checks > UINT32_MAX/2), so the top bit is free. */
#ifndef CP_WATCHER_MIGRATE_T
#define CP_WATCHER_MIGRATE_T 32
#endif
#define CP_CLAUSE_DIRECT 0x80000000u
#define CP_CLAUSE_CAP(cap_) ((cap_) & ~CP_CLAUSE_DIRECT)

typedef struct {
  union {
    uint32_t begin;    /* flat mode: offset into watcher_pool */
    CpWatcher* data;   /* direct mode: owner buffer */
  } u;
  uint32_t size;
  uint32_t capacity;   /* CP_CLAUSE_DIRECT | real capacity */
} CpClauseList;

typedef struct {
  CpWatchSegment binary;
  CpClauseList clauses;
} CpWatchLists;

CP_STATIC_ASSERT(sizeof(CpWatcher) == 8, "Watcher must be 8 bytes");
CP_STATIC_ASSERT(sizeof(CpBinaryImplication) == 8, "BinaryImplication must be 8 bytes");
CP_STATIC_ASSERT(sizeof(CpWatchSegment) == 12, "WatchSegment must be 12 bytes");
CP_STATIC_ASSERT(sizeof(CpClauseList) == 16, "ClauseList must be 16 bytes");
CP_STATIC_ASSERT(sizeof(CpWatchLists) == 32, "WatchLists must be 32 bytes");

typedef struct {
  int32_t level;
  int32_t reason;
} CpVarInfo;

typedef struct {
  uint64_t propagations;
  uint64_t binary_visits;
  uint64_t binary_propagations;
  uint64_t binary_conflicts;
  uint64_t watcher_visits;
  uint64_t blocker_hits;
  uint64_t watcher_clause_fetches; /* derived: visits - blocker_hits */
  uint64_t watcher_stale_entries;
  uint64_t watcher_relocations; /* watch moves */
  uint64_t long_clause_literal_scans;
  uint64_t reason_uses;
  uint64_t native_cardinality_propagations;
  uint64_t native_cardinality_conflicts;
} CpStats;

/* Forward declaration: the integrated-mode callback fields below refer
 * to CpSolver itself, which an anonymous typedef cannot name inside its
 * own definition. */
typedef struct CpSolver CpSolver;
struct CpSolver {
  int32_t value_capacity;
  int8_t* value_storage;
  int8_t* values; /* middle element: values[lit], lit signed */

  CpWatchLists* watch_lists;
  int32_t watch_var_capacity; /* variables covered by watch_lists/info */

  CpBinaryImplication* binary_pool;
  size_t binary_pool_len;
  size_t binary_pool_cap;
  CpWatcher* watcher_pool;
  size_t watcher_pool_len;
  size_t watcher_pool_cap;

  int32_t* arena;
  size_t arena_len;
  size_t arena_cap;

  int32_t* trail;
  size_t trail_len;
  size_t trail_cap;
  size_t queue_head;
  int32_t* trail_limits;
  size_t trail_limits_len;
  size_t trail_limits_cap;

  CpVarInfo* info;

  int32_t clause_count; /* next clause id */
  bool blocking;
  bool keep_satisfied_watch; /* C++: vmtf_ */
  uint32_t ignored_ref;      /* vivify ignore ref; UINT32_MAX = none */

  /* ---- Integrated-mode view extensions (NULL/derived by default) ----
   * Reserve callbacks grow the owner's storage to at least the requested
   * element count and refresh the matching pointer/length/capacity
   * fields of this view before returning true; false means allocation
   * failure (cp_propagate returns CP_OOM). Trail reserve additionally
   * grows the owner's sized extent to at least need and updates
   * trail_sized/capacity. NULL selects the standalone realloc path. */
  void* cb_ctx;
  bool (*reserve_binary)(void* ctx, CpSolver* s, size_t need);
  /* Flat watcher-pool reserve (unchanged from cint): grow the flat
   * pool to at least need elements (flat lists only). */
  bool (*reserve_watcher)(void* ctx, CpSolver* s, size_t need);
  /* Cold watcher-list growth (hybrid arm): ensure list_index holds at
   * least need_capacity elements. migrate=1: flat->direct migration
   * (allocate need_capacity, copy current size elements from the flat
   * segment, flip descriptor to direct). migrate=0: grow an already
   * direct list's buffer (realloc), preserving contents. Failure
   * leaves the descriptor untouched. NULL = standalone handling. */
  bool (*grow_watcher)(void* ctx, CpSolver* s, size_t list_index,
                       uint32_t need_capacity, bool migrate);
  bool (*reserve_trail)(void* ctx, CpSolver* s, size_t need);
  size_t trail_sized; /* owner elements sized in the trail vector */
  bool (*is_interrupted)(void* ctx);
  /* TieredLBD: when refresh_used is set and this callback exists, a
   * unit propagation calls it instead of incrementing header[3]. */
  bool refresh_used;
  void (*refresh_used_clause)(void* ctx, CpSolver* s, int32_t clause_id);
  /* Native at-most-one reason lookup/creation; it syncs the arena
   * pointer/length/capacity of this view if it grows the arena. */
  int32_t (*native_reason)(void* ctx, CpSolver* s, int32_t first_variable,
                            int32_t second_variable);
  /* Flattened native-AMO CSR: occ_offsets has amo_var_count+1 entries
   * (per-variable constraint-id ranges into amo_occ_entries, in order);
   * con_offsets has #constraints+1 entries (per-constraint variable
   * ranges into amo_con_vars, in order). */
  uint32_t amo_var_count;
  const uint32_t* amo_occ_offsets;
  const int32_t* amo_occ_entries;
  const uint32_t* amo_con_offsets;
  const int32_t* amo_con_vars;
  /* Set by a callback that caught an allocation failure it could not
   * return more precisely; cp_propagate turns it into CP_OOM. */
  bool callback_oom;

  CpStats stats;
};

#ifdef __cplusplus
extern "C" {
#endif

/* Returns false (s zeroed) if the initial variable growth fails. */
bool cp_init(CpSolver* s, int32_t nvars);
void cp_free(CpSolver* s);

int32_t cp_literal_index(int32_t literal);
int32_t cp_literal_value(const CpSolver* s, int32_t literal);
bool cp_enqueue(CpSolver* s, int32_t literal, int32_t reason);
/* Returns false (no level recorded) on allocation failure. */
bool cp_new_decision_level(CpSolver* s);

/* Appends header [id, size, 2, 0] + literals to the arena and attaches
 * watches exactly like Solver::attach_clause. Returns the clause id,
 * or -1 on empty clause / allocation failure. Unit clauses attach no
 * watches (the caller enqueues them), as in the C++ code. */
int32_t cp_attach_clause(CpSolver* s, const int32_t* literals, size_t n);

bool cp_append_binary_implication(CpSolver* s, size_t list_index,
                                  CpBinaryImplication imp);
bool cp_append_watcher(CpSolver* s, size_t list_index, CpWatcher watcher);

/* Drains the trail queue. Returns CP_NO_CONFLICT, a clause id on
 * conflict, CP_ABORTED when the interrupt poll fires, or CP_OOM on
 * allocation failure inside propagation. */
int32_t cp_propagate(CpSolver* s);

#ifdef __cplusplus
}
#endif

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#endif
