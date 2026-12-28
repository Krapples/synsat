/* cf_solver.h - owned-state C17 solver subset (plan 3.1/3.2).
 * Transliterates the plain-CDCL default path of cdcl/synsat.{hpp,cpp}:
 * normalize/attach, heap/VSIDS/VMTF, analyze + dwarf minimize
 * (mod-32 default via env toggle), binary-strengthen gate, shrink,
 * Cadical/Lbd/Size/Scope/TieredLbd/Kissat reduce, GC + watch-order placement,
 * mode switching + legacy/Kissat rephase (walking), glue/Luby/geometric/dynamic restarts,
 * blocking literals, phase timers. Proof/LRUP/inprocess/xor/competitive
 * are absent Phase 1 (flags rejected in cf_main).
 *
 * CONCURRENCY CONTRACT (cfull-contract item D, 2026-12-27): cfull_lib does
 * NOT support simultaneous independent solves within one process. A single
 * CfSolver must not be driven concurrently from multiple threads, and two
 * CfSolvers must not be solved concurrently in one process. Process-level
 * parallelism (one solver per process) is unaffected and is the supported
 * model; the CLI (synsat_cfull) is single-solver-per-process by
 * construction. Shared mutable state found by audit (file:line as of this
 * contract; re-audit after refactors):
 *   - cf_solver.c:311 g_sort_ctx: the qsort comparator context pointer.
 *     Comparators cf_cmp_stamp (cf_solver.c:312), cf_cmp_int_worse
 *     (cf_solver.c:2226) and cf_cmp_activity_var (cf_solver.c:2242)
 *     read it. Call sites save/restore it around qsort
 *     (cf_solver.c:318-321, 2269-2273, 2488-2491). The save/restore
 *     pattern assumes no interleaving: a concurrent sort on another
 *     solver, or a nested sort, corrupts the context mid-comparison.
 *   - cf_vec.h:30-32 cfp_malloc/cfp_calloc/cfp_realloc: process-global
 *     allocator function pointers (defined cf_solver.c:35-37). Repointing
 *     them (the OOM-injection test does) is process-global and must not
 *     race with any concurrent solve.
 *   - cf_solver.c:1771-1772: cf_dwarf_toggles lazy env caches (function-
 *     local statics state/exact_v/cheap_v), initialized unsynchronized on
 *     first use; concurrent first calls race on the cache writes (values
 *     derive from the same environment, but the race is not sanctioned).
 *   - cf_solver.c:46: cf_now_ns QueryPerformanceFrequency cache
 *     (function-local static, Windows only), same lazy-init pattern.
 *   - cf_tempfile.c:66/68: temp-file uniqueness counter (Interlocked /
 *     _Atomic fetch-add): thread-safe by construction and shareable, but
 *     still process-global sequence state across solvers.
 *   - cf_main.c:84: CLI-only "dense-cap noted" one-shot flag (function-
 *     local static in cf_on_header); unreachable from library embeds.
 * Immutable after this contract: cf_decompress.c:41 cf_crc32_table is
 * static const (compile-time table; no runtime build or guard remains).
 * Environment variables are read via getenv/_dupenv_s (dwarf toggles,
 * SYNSAT_MAX_DECOMPRESSED_BYTES); mutating the process environment
 * concurrently with solves is the caller's responsibility.
 * Phase 2a additions (assumption-core stamps/stacks, variable scopes,
 * metadata scratch) are per-CfSolver fields; they add no new
 * process-global mutable state.
 * Progress observer fields (progress_observer/_ctx/next_progress_at/
 * in_progress_callback) are likewise per-CfSolver and solver-thread
 * only: the setter is called by the owning thread before solve, the
 * observer runs on the solver thread with a by-value snapshot, and no
 * other thread reads them (the --time-limit watchdog touches only the
 * atomic interrupted flag).
 * No reentrancy refactor is planned; embedders needing parallelism run
 * one process per solver. */
#ifndef CFULL_CF_SOLVER_H
#define CFULL_CF_SOLVER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#if !defined(_WIN32)
#include <stdatomic.h> /* POSIX _Atomic int interrupted below; MSVC cl
                         defines __STDC_NO_ATOMICS__ (Windows keeps
                         volatile long + InterlockedExchange) */
#endif

#include "cf_vec.h"
#include "cf_stats.h"
#include "cf_options.h"
#include "cf_propagate.h"
#include "cf_mt64.h"

/* CfSolver is a cold state struct; its padding is not a hot layout
 * (the asserted 8/12/16/32-byte types carry no padding). */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wpadded"
#pragma clang diagnostic ignored "-Wpre-c11-compat"
#endif

enum { CF_RESULT_UNKNOWN = 0, CF_RESULT_SAT = 10, CF_RESULT_UNSAT = 20 };
/* cf_solve_with_assumptions rejection (out-of-range literal / NULL buffer
 * with n > 0 / NULL solver). Returned before any solver state change. */
enum { CF_SOLVE_INVALID = -5 };
enum { CF_TIER_CORE = 0, CF_TIER_ACTIVE = 1, CF_TIER_DISPOSABLE = 2 };
enum { CF_VAR_INACTIVE = 0, CF_VAR_ACTIVE = 1, CF_VAR_REFERENCED = 2 };
enum { CF_ORDER_CREATION = 0, CF_ORDER_REVERSE = 1, CF_ORDER_ROLE_PRIORITY = 2 };

/* Variable roles/scopes (cdcl VarRole/VariableScope, synsat.hpp:49-63).
 * Stored per variable by cf_set_variable_scope; Unknown/-1/-1 defaults. */
enum {
  CF_ROLE_UNKNOWN = 0,
  CF_ROLE_GATE_OPERATION = 1,
  CF_ROLE_FANIN_SELECTOR = 2,
  CF_ROLE_TRUTH_VALUE = 3,
  CF_ROLE_GATE_ARGUMENT = 4,
  CF_ROLE_READ_OR_USE = 5,
  CF_ROLE_AUXILIARY = 6
};
typedef struct {
  uint8_t role; /* CF_ROLE_* */
  int32_t gate;
  int32_t row;
} CfVarScope;

typedef struct {
  double recent_activity;
  uint32_t offset;
  uint32_t size;
  int32_t lbd;
  uint32_t reason_uses;
  bool learned;
  bool deleted;
  bool native_reason;
  uint8_t tier;
  uint8_t used;
  bool vivified;
} CfClause;
_Static_assert(sizeof(CfClause) == 32, "CfClause must be 32 bytes");

typedef struct { double score; int32_t variable; } CfHeapEntry;

typedef struct { int32_t clause; int32_t tier; double quality; double recent; } CfReduceCandidate;
/* Scope-reduce per-clause structural metadata (synsat_internal.hpp:34-39). */
typedef struct {
  int32_t gate_scope;
  int32_t row_scope;
  int32_t role_kinds;
  int32_t role_histogram[7];
} CfClauseMeta;
_Static_assert(sizeof(CfClauseMeta) == 40, "CfClauseMeta must be 40 bytes");
typedef struct { int32_t level; int32_t index; } CfShrinkLevel;
typedef struct { int32_t lit; int32_t clause; } CfPendingUnit;

/* Progress snapshot (cdcl ProgressCallback, synsat.hpp:308): a by-value
 * copy of the progress-relevant counters plus the monotonic tick at
 * callback time, assembled on the solver thread so no other thread ever
 * reads live CfStats. now_ns is cf_now_ns() read inside the solver at
 * firing time (only ever read when an observer is registered). */
typedef struct {
  uint64_t conflicts;
  uint64_t decisions;
  uint64_t restarts;
  uint64_t learned;
  uint64_t now_ns;
} CfProgressSnapshot;
typedef void (*CfProgressObserver)(void* ctx, CfProgressSnapshot snapshot);

typedef struct CfSolver {
  /* variable / clause bookkeeping */
  int32_t variable_count;
  uint64_t input_clause_count;
  int32_t active_clause_count;
  bool consistent;
  int32_t initial_order; /* creation only on CLI path */

  CfReducePolicy reduce_policy;
  CfRestartPolicy restart_policy;
  bool blocking_literals;
  bool clause_minimization;
  CfBinaryStrengtheningLimits binary_strengthening;
  bool clause_shrinking;
  bool initial_polarity_positive;
  bool synthesis_branching; /* role-multiplier scoring (synsat.hpp:780) */
  bool scope_metadata_dirty; /* Scope-policy clause metadata is stale */
  uint64_t conflict_limit;
  uint64_t propagation_limit;
#if defined(_WIN32)
  volatile long interrupted; /* InterlockedExchange on Windows */
#else
  atomic_int interrupted; /* watchdog thread stores, solver thread loads;
                             access only via cf_solver_interrupt /
                             cf_solver_is_interrupted (relaxed) */
#endif
  bool phase_timing;
  bool callback_oom; /* set by cf_refresh_used_clause on allocation failure */
  bool terminal_error; /* sticky: any allocation/config failure; checked at
                          solve entry and before every SAT/UNSAT verdict */
  int32_t last_result;

  /* clauses + arena (header [id,size,scan,uses] before literals) */
  CfClause* clauses;
  size_t clauses_len, clauses_cap;
  int32_t* arena;
  size_t arena_len, arena_cap;
  CfIntVec live_long_learned;
  CfClauseMeta* scope_meta; /* Scope policy only; len == clauses_len while active */
  size_t scope_meta_len, scope_meta_cap;
  CfIntVec metadata_gates; /* compute_clause_metadata scratch (reused) */
  CfIntVec metadata_rows;
  CfIntVec minimize_membership; /* int32 storing literal, truthy test */
  CfU8Vec literal_marks;
  CfU32Vec minimize_visit;
  uint32_t minimize_epoch;
  CfIntVec analyze_touched;
  CfIntVec learned_scratch;
  CfIntVec minimize_stack;
  CfIntVec minimize_visited;
  CfIntVec minimize_removed;
  CfIntVec minimize_order;
  CfU8Vec shrink_mark;
  CfIntVec shrink_marked;
  /* shrink_levels as parallel vecs */
  CfIntVec shrink_level_vals;
  CfIntVec shrink_level_idx;
  CfIntVec shrink_variables;
  CfIntVec add_clause_scratch;
  CfPendingUnit* pending_root_units;
  size_t pending_len, pending_cap;
  size_t dead_clause_count;
  size_t dead_literal_count;

  /* watch directory + flat pools (high-water extents in *_len) */
  CfWatchLists* watch_lists;
  size_t watch_lists_len; /* logical entries = 2*variable_count */
  size_t watch_lists_cap; /* geometric capacity (Stage B; >= len) */
  CfBinaryImplication* binary_pool;
  size_t binary_pool_len, binary_pool_cap;
  CfWatcher* watcher_pool;
  size_t watcher_pool_len, watcher_pool_cap;

  /* AMO stub Phase 1: always empty/null, cf_amo_reason unreachable */
  uint32_t amo_var_count;
  const uint32_t* amo_occ_offsets;
  const int32_t* amo_occ_entries;
  const uint32_t* amo_con_offsets;
  const int32_t* amo_con_vars;

  /* values middle-indexed */
  int8_t* value_storage;
  int8_t* values;
  int32_t value_capacity;
  CfVarInfo* info;
  size_t info_len;
  size_t info_cap; /* geometric capacity (Stage B; >= len) */

  /* trail with persistent sized extent (M5) */
  int32_t* trail;
  size_t trail_len;
  size_t trail_sized;
  size_t trail_cap;
  int32_t* trail_limits;
  size_t trail_limits_len, trail_limits_cap;
  size_t queue_head;

  CfU8Vec seen;
  CfU32Vec level_seen; /* lazy, depth-indexed: grown on first use by level */
  uint32_t level_stamp;
  CfDoubleVec variable_activity;
  CfIntVec heap_position;
  CfI8Vec saved_phase;
  CfI8Vec target_phase;
  CfI8Vec best_phase;
  CfI8Vec initial_phases; /* pending per-var phases; empty = unset
                             (synsat.hpp:1032 initial_phases_) */
  CfU8Vec variable_active;
  CfVarScope* variable_scope; /* lazy allocated prefix: entries at or
                                 beyond variable_scope_len (incl. the
                                 never-scoped case len==0) read as the
                                 Unknown/-1/-1 default; grown only by
                                 cf_set_variable_scope */
  size_t variable_scope_len, variable_scope_cap;
  CfIntVec assumption_by_level; /* lazy, depth-indexed (reset per solve) */
  CfIntVec assumption_core; /* core of last UNSAT-under-assumptions solve */
  CfU32Vec core_seen; /* lazy: sized to variable_count on first core walk */
  uint32_t core_stamp;
  CfU32Vec assumption_seen; /* lazy: sized on first core collection */
  uint32_t assumption_stamp;
  CfIntVec core_stack;
  CfIntVec model;

  /* VMTF queue */
  CfIntVec vmtf_prev;
  CfIntVec vmtf_next;
  CfU64Vec vmtf_stamp;
  int32_t vmtf_first, vmtf_last, vmtf_search;
  uint64_t vmtf_counter;
  bool vmtf;

  /* heap */
  CfHeapEntry* heap_storage;
  size_t heap_len, heap_cap;

  /* reusable reduce/GC scratch (Stage B: owned, len reset per use) */
  CfU8Vec reduce_locked;
  CfIntVec reduce_candidates;
  CfReduceCandidate* reduce_generic;
  size_t reduce_generic_len, reduce_generic_cap;
  int32_t* gc_remap;
  size_t gc_remap_cap;
  CfClause* gc_compact_clauses;
  size_t gc_compact_clauses_cap;
  CfClauseMeta* gc_compact_meta;
  size_t gc_compact_meta_cap;
  CfIntVec gc_compact_literals;
  CfIntVec gc_placement;
  CfIntVec gc_order;
  CfU8Vec gc_placed;

  CfStats stats;

  /* Progress observer (synsat.cpp:1720-1727,4108-4127): NULL (the
   * calloc default) disables reporting completely -- the per-conflict
   * check is a single NULL-pointer compare with no clock read and no
   * atomic access. next_progress_at is armed by the setter (and
   * re-armed before each firing) at conflicts + 4096, clamped. */
  CfProgressObserver progress_observer;
  void* progress_observer_ctx;
  uint64_t next_progress_at;
  bool in_progress_callback; /* reentrancy guard, solver thread only */

  /* clause-subsumption / binary-implication gates (synsat.hpp:933-935,
   * 1006). Occurrences are CSR over literal_index: segment i covers
   * entries[offsets[i], offsets[i]+counts[i]) with capacity caps[i];
   * rebuilt on enable/GC, appended on attach while enabled. */
  bool clause_subsumption;
  bool binary_implication_simplification;
  bool binary_implication_simplification_pending;
  uint32_t* subocc_offsets;
  uint32_t* subocc_counts;
  uint32_t* subocc_caps;
  int32_t* subocc_entries;
  size_t subocc_len;          /* literal indices (2*variable_count) */
  size_t subocc_offsets_cap, subocc_counts_cap, subocc_caps_cap;
  size_t subocc_entries_len;  /* high-water end of entries (abandoned
                                 segment blocks retained until rebuild) */
  size_t subocc_entries_cap;

  /* seeded cold restart (synsat.hpp:1086-1089 rng_/seed_/interval/next) */
  uint64_t seed;
  CfMt64 rng;
  uint64_t cold_restart_interval;
  uint64_t next_cold_restart_at;

  double variable_increment;
  uint64_t learned_since_reduce;
  uint64_t next_reduce_at;
  uint64_t reduce_increment;
  uint64_t reduce_round;
  uint64_t restart_interval;
  uint64_t restart_index;
  uint64_t conflicts_since_restart;
  CfIntVec recent_lbd_window;
  size_t recent_lbd_next, recent_lbd_count;
  uint64_t recent_lbd_sum;
  double global_lbd_average;
  uint64_t global_lbd_samples;
  uint64_t dynamic_restart_min_conflicts;

  bool arena_watch_order;
  bool trail_reuse;
  bool reason_bumping;

  double glue_fast, glue_slow;
  uint64_t glue_samples;

  /* mode switching */
  bool mode_switching;
  bool stable;
  bool mode_focused_vmtf;
  bool mode_stable_only;
  uint64_t mode_conflicts;
  uint64_t mode_ticks;
  uint64_t mode_start_conflicts, mode_start_propagations;
  uint64_t stable_luby_index, stable_restart_interval;
  uint64_t next_rephase_at, rephase_count;
  bool rephase_kissat;
  size_t target_assigned, best_assigned;

  /* diag segment/excursion (stats-visible, plan 2.3) */
  bool diag_timing_active;
  uint64_t diag_segment_start_ns;
  uint64_t diag_segment_conflicts, diag_segment_propagations;
  bool diag_excursion_pending;
  uint64_t diag_excursion_conflicts;

  uint32_t vivify_ignore_ref; /* always UINT32_MAX Phase 1 (no vivify) */
} CfSolver;

/* lifecycle */
CfSolver* cf_new(void);
void cf_free(CfSolver* s);
uint64_t cf_now_ns(void);

/* Apply CfOptions in main.cpp configure() order. */
CfStatus cf_configure(CfSolver* s, const CfOptions* o);

/* synsat.cpp:1648-1657 setters (enable rebuilds occurrences / clears). */
bool cf_set_clause_subsumption(CfSolver* s, bool enabled);
void cf_set_binary_implication_simplification(CfSolver* s, bool enabled);

/* Pending per-variable initial phases (synsat.cpp:1969
 * set_initial_phases): stores phases (-1/0/+1; other values are
 * CF_INVALID) and applies nonzero entries to existing saved_phase;
 * variables created later (ensure) pick their entry up there
 * (synsat.cpp:237-242). */
CfStatus cf_set_initial_phases(CfSolver* s, const int8_t* phases, size_t n);

/* Add a clause. Returns 1 accepted (incl. tautology/satisfied-at-root),
 * 0 rejected-inconsistent (empty clause / root enqueue failure /
 * already inconsistent), -1 invalid literal, -2 (CF_OOM negative) on
 * allocation failure. Mirrors Solver::add_clause bool + exceptions. */
int cf_add_clause(CfSolver* s, const int32_t* input, size_t n);

/* Ensure variables 1..last exist (header reserve uses the clamped
 * count; see cf_main). active=false reserves inactive (no heap entry). */
CfStatus cf_ensure_variable(CfSolver* s, int32_t variable, bool active);

/* Solve with no assumptions. Returns CF_RESULT_* or negative
 * (CF_PROP_OOM) on terminal allocation/config failure. */
int cf_solve(CfSolver* s);

/* Solve under assumptions (cdcl Solver::solve(assumptions),
 * synsat.cpp:3844-3887): assumption literals are pushed in order as
 * decisions above level 0; 0 literals are skipped; an already-true
 * assumption opens no level. Returns CF_RESULT_* (UNKNOWN on interrupt /
 * per-solve limit), CF_PROP_OOM on terminal failure, or CF_SOLVE_INVALID
 * for a NULL solver, (n > 0 && assumptions == NULL), or any literal with
 * |lit| > CF_KMAX_VARIABLE (INT32_MIN included) -- the invalid form makes
 * NO solver state change (cdcl throws before touching solve state). */
int cf_solve_with_assumptions(CfSolver* s, const int32_t* assumptions, size_t n);

/* Model / assumption core of the last solve (signed literals indexed by
 * variable-1; Solver::model()/assumption_core(), synsat.hpp:559-560).
 * cf_model is non-empty only after SAT; cf_assumption_core only after an
 * UNSAT-under-assumptions solve (empty when the clauses alone refute, on
 * SAT, and on UNKNOWN). Contents are in cdcl walk order (deduped by
 * literal), NOT assumption order. Pointers stay valid until the next
 * solve; out_len may be NULL. */
const int32_t* cf_model(const CfSolver* s, size_t* out_len);
const int32_t* cf_assumption_core(const CfSolver* s, size_t* out_len);

/* Per-solve limits (Solver::set_limits, synsat.cpp:1869): 0 = unlimited.
 * Counts are relative to each solve's start counters, so the setter may
 * be re-armed between incremental solves (CEGAR remaining-budget). */
void cf_set_limits(CfSolver* s, uint64_t conflict_limit, uint64_t propagation_limit);

/* Progress observer (Solver::set_progress_callback, synsat.cpp:1720):
 * registers an optional observer invoked on the solver thread every
 * 4096 conflicts with a by-value CfProgressSnapshot; NULL disables it
 * (the default). The threshold is armed at current conflicts + 4096,
 * clamped at UINT64_MAX. The observer must not reenter cf_solve /
 * cf_solve_with_assumptions on this solver (guarded: such a call
 * returns CF_PROP_CONFIG) and must not mutate the solver; the snapshot
 * is a copy, so nothing needs to be retained. Observability must never
 * change the verdict: the CLI observer only formats to stderr. */
void cf_set_progress_observer(CfSolver* s, CfProgressObserver observer, void* ctx);

/* Variable active flag (Solver::set_variable_active, synsat.cpp:1846):
 * 1-based; ensures the variable first. A Referenced variable (occurring
 * in an added clause) keeps its flag -- the call is a CF_OK no-op.
 * Inactive variables are excluded from branching but remain assignable
 * via propagation, assumptions, and the model. */
CfStatus cf_set_variable_active(CfSolver* s, int32_t variable, bool active);

/* Variable scope (Solver::set_variable_scope, synsat.cpp:968): role is a
 * CF_ROLE_* value (validated 0..6), gate/row arbitrary (C++ defaults -1).
 * Ensures the variable first, stores the scope, refreshes the heap score
 * in place (sifting under synthesis branching / RolePriority), and marks
 * Scope-policy clause metadata dirty (recomputed once at next solve).
 * variable <= 0 returns CF_INVALID with no state change (C++ is silent). */
CfStatus cf_set_variable_scope(CfSolver* s, int32_t variable, int32_t role,
                               int32_t gate, int32_t row);

/* Synthesis branching (Solver::set_synthesis_branching, synsat.cpp:1133):
 * enables per-role score multipliers in branching scores and rebuilds
 * the heap. Off (default) leaves plain-activity scores bit-identical. */
void cf_set_synthesis_branching(CfSolver* s, bool enabled);

/* Test hooks (owned-API propagate oracle scenarios, plan 3.6.1). */
int32_t cf_propagate_now(CfSolver* s);
bool cf_enqueue_pub(CfSolver* s, int32_t literal, int32_t reason);
bool cf_new_decision_level_pub(CfSolver* s);
int32_t cf_literal_value_pub(const CfSolver* s, int32_t literal);
int cf_decision_level_pub(const CfSolver* s);
void cf_cancel_until_pub(CfSolver* s, int level);
int32_t cf_attach_clause_pub(CfSolver* s, const int32_t* lits, size_t n);
uint64_t cf_luby_value_pub(uint64_t index);
int cf_normalize_pub(const int32_t* input, size_t n, CfIntVec* out);
int32_t cf_pick_branch_pub(CfSolver* s);
void cf_bump_variable_pub(CfSolver* s, int32_t variable);

/* Direct helpers used by cf_propagate.c */
void cf_refresh_used_clause(CfSolver* s, int32_t clause_id);
int32_t cf_amo_reason(CfSolver* s, int32_t first_variable, int32_t second_variable);
bool cf_trail_reserve_one(CfSolver* s);
int32_t cf_literal_index_of(int32_t literal);
bool cf_solver_is_interrupted(const CfSolver* s);
void cf_solver_interrupt(CfSolver* s);
void cf_clear_interrupt(CfSolver* s); /* Solver::clear_interrupt */

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#endif /* CFULL_CF_SOLVER_H */
