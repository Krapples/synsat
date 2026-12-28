/* cf_solver.h - owned-state C17 solver subset (plan 3.1/3.2).
 * Transliterates the plain-CDCL default path of cdcl/synsat.{hpp,cpp}:
 * normalize/attach, heap/VSIDS/VMTF, analyze + dwarf minimize
 * (mod-32 default via env toggle), binary-strengthen gate, shrink,
 * Cadical/Lbd/Size/Scope/TieredLbd/Kissat reduce, GC + watch-order placement,
 * mode switching + legacy/Kissat rephase (walking), glue/Luby/geometric/dynamic restarts,
 * blocking literals, phase timers. Proof recording (Phase 5: DRUP steps +
 * chunked LRUP log via cfcert cf_lrup_log, poison-guarded enablement,
 * assumption lemmas, proof_record_ns) is present; inprocessing lanes
 * (Phase 9, cf_inprocess.c) are present; xor/competitive transforms
 * live in their own TUs (rejected flags stay rejected in cf_main).
 *
 * CONCURRENCY CONTRACT (cfull-contract item D, 2026-12-27; Phase 11
 * reentrancy refactor, plan R3 option (a)): independent CfSolvers MAY
 * be solved concurrently from different threads in one process (one
 * owning thread per solver at a time; see test_cf_thread). A single
 * CfSolver must still not be driven concurrently from multiple
 * threads, with two sanctioned exceptions that touch only its atomic
 * interrupted flag: cf_solver_interrupt / cf_clear_interrupt may be
 * called from another thread (the cf_main watchdog pattern), and
 * allocations behind the cfp_* pointers below must not be repointed
 * concurrently. The CLI (synsat_cfull) remains single-solver by
 * construction. Shared process state after the Phase 11 audit
 * (file:line as of this contract; re-audit after refactors):
 *   - cf_solver.c:373 g_sort_ctx (comparators cf_cmp_stamp:374,
 *     cf_cmp_int_worse:2914, cf_cmp_activity_var:2930; save/set/restore
 *     at 380-383, 2957-2961, 3221-3224) and the four cf_inprocess.c
 *     sort contexts g_ip_sort_ctx:289, g_ip_occ:298, g_ip_order:313,
 *     g_ip_elim_cost:942 are thread-local: the save/modify/restore
 *     nesting is preserved per thread and concurrent sorts on
 *     different solvers cannot swap contexts. All affected
 *     comparators are total orders with unique-id tie-breaks, and
 *     the libc qsort is unchanged, so single-threaded results are
 *     bit-identical (see the Phase 11 report for the full audit).
 *   - cf_allocator.h cfp_malloc/cfp_calloc/cfp_realloc/cfp_free:
 *     process-global allocator function pointers (defined once in
 *     cf_allocator.c; cfcert_lib/csynth reach the same definition by
 *     link or direct-source compile - see cf_allocator.h).
 *     Freeze-after-init contract: install any replacement allocator
 *     before the first concurrent use and never repoint while a
 *     solve/create is in flight on any thread. The production
 *     defaults are never repointed; the OOM-injection tests repoint
 *     single-threaded only (grandfathered, not a supported pattern
 *     under concurrency). Memory from the cfp family, cf_grow_bytes
 *     and cfcert_grow is released through cfp_free (Name##_free in
 *     cf_vec.h included);
 *     plain-malloc/strdup/OS memory keeps plain free().
 *   - cf_solver.c cf_dwarf_toggles (env caches, now packed bits
 *     behind an atomic published flag) and cf_now_ns QPF cache
 *     (Windows, CAS-published): thread-safe lazy init, plus
 *     pre-initialization on every cf_new. POSIX cf_now_ns is
 *     stateless (clock_gettime).
 *   - cf_tempfile.c:66/68: temp-file uniqueness counter (Interlocked /
 *     _Atomic fetch-add): thread-safe by construction and shareable
 *     across solvers; verified atomic-safe in the Phase 11 audit, no
 *     change made.
 *   - cf_main.c:110 "dense-cap noted" flag and the tracked-temp
 *     paths at cf_main.c:264-266: CLI-exe-only statics, unreachable
 *     from library embeds; the CLI drives one solver per process.
 *   - cfcert/cf_farkas.c sort contexts cf_sort_ctx_lits and
 *     cf_weighted_sort_adj are thread-local (allocator-unification
 *     slice; the dead cf_group_front_ctx was removed), and
 *     cfcert/cf_util.c QPF lazy caches (cfcert_now_ns/cfcert_now_ms)
 *     are CAS-published like cf_now_ns above: concurrent Farkas
 *     detector/diagnose calls are supported (one owning thread per
 *     CfCnf/detection at a time; see test_cfcert_thread). cf_farkas.c
 *     comparator cf_cmp_clause_desc still has no id tie-break -
 *     duplicate clauses compare equal and rely on same-libc qsort
 *     determinism, unchanged (parity).
 * Immutable: cf_decompress.c:46 cf_crc32_table and every other
 * static const table in cfull_lib TUs (cf_mt64, cf_sha256,
 * cf_lp_guide epsilons, cf_registry in the exe) are compile-time
 * constants with no runtime writes.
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
 * atomic interrupted flag). */
#ifndef CFULL_CF_SOLVER_H
#define CFULL_CF_SOLVER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h> /* FILE* for proof writers below */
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

/* Decision census snapshot (cdcl DecisionCensus, synsat.hpp:280-294):
 * per-decision role counts plus the sim (TruthValue / GateArgument with
 * row >= 0) refinement. by_role is indexed by CF_ROLE_*. Populated only
 * while the census is enabled (cf_set_decision_census); the sd0_* Stats
 * fields carry the margin histogram and Tier1/Tier2 counters (they are
 * part of the frozen 119-field CfStats, exactly as upstream). */
typedef struct {
  uint64_t total;
  uint64_t by_role[7];
  uint64_t sim_total;
  uint64_t sim_assigned_i;
  uint64_t sim_ii_forced;
  uint64_t sim_prefix_complete;
  uint64_t sim_ancestor_complete;
  uint64_t sim_prefix_and_forced;
  uint64_t sim_iii;
  uint64_t sim_eval_skipped;
  uint64_t sim_eval_done;
  uint64_t sim_struct_all_assigned;
  uint64_t sim_struct_none_assigned;
} CfDecisionCensus;

/* SOB (structural-order branching) counters (cdcl SobStats,
 * synsat.hpp:300-304): only the arm-2 probing fallback moves them. */
typedef struct {
  uint64_t fallback_invocations;
  uint64_t fallback_forced;
  uint64_t fallback_both_conflict;
} CfSobStats;

/* Clause-sharing export (Phase 11B; cdcl Solver::ExportedClause /
 * set_clause_export{,_window} / set_clause_exchange / take_exported_clauses,
 * synsat.hpp:567-583, synsat.cpp:1700-1732,3967-3980,4090-4107). Learned
 * clauses within the configured size/LBD/literal-budget window over
 * variables 1..export_variable_limit are queued with their LRUP addition
 * number (0 without LRUP); the exchange callbacks run on the solver
 * thread: poll (every `conflict_interval` conflicts, 256 by default in
 * the competitive portfolio) drains exports and reports whether inbound
 * clauses were collected, whereupon the solver cancels to level 0,
 * imports, and re-applies the assumptions exactly like cdcl's
 * reapply_assumptions jump. Neither callback may reenter cf_solve on the
 * same solver (guarded, CF_PROP_CONFIG), matching cdcl's logic_error. */
typedef struct {
  CfIntVec literals;
  uint64_t addition;
} CfExportedClause;
typedef struct CfSolver CfSolver;
typedef bool (*CfClauseExchangePoll)(CfSolver* s, void* ctx);
typedef void (*CfClauseExchangeImport)(CfSolver* s, void* ctx);

/* Proof-recording types (Phase 5; cdcl DrupStep / LrupReference).
 * CfI64Vec mirrors the cf_vec.h typed-vec idiom for signed proof
 * references (positive = 1-based input clause ordinal, negative =
 * minus the 1-based ordinal of a proof addition). */
typedef struct { int64_t* data; size_t len, cap; } CfI64Vec;
static inline bool CfI64Vec_reserve(CfI64Vec* v, size_t need) {
  void* next = cf_grow_bytes(v->data, &v->cap, need, sizeof(int64_t));
  if (next == NULL) return false;
  v->data = (int64_t*)next;
  return true;
}
static inline bool CfI64Vec_push(CfI64Vec* v, int64_t value) {
  if (!CfI64Vec_reserve(v, v->len + 1)) return false;
  v->data[v->len++] = value;
  return true;
}
static inline void CfI64Vec_free(CfI64Vec* v) { free(v->data); v->data = NULL; v->len = 0; v->cap = 0; }
static inline bool cf_i64vec_resize(CfI64Vec* v, size_t n) {
  if (n <= v->len) { v->len = n; return true; }
  if (!CfI64Vec_reserve(v, n)) return false;
  for (size_t i = v->len; i < n; i++) v->data[i] = 0;
  v->len = n;
  return true;
}

/* One DRUP step (cdcl DrupStep): a lemma, or a deletion of the clause
 * with exactly these literals when deletion is true. */
typedef struct {
  CfIntVec literals;
  bool deletion;
} CfDrupStep;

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

  /* Clause-sharing export/exchange (synsat.hpp:919-926,934): default
   * (calloc) values disable export completely (export_max_size 0), so
   * the per-learned-clause check is a single int compare. */
  int32_t export_variable_limit;
  int32_t export_max_size;
  int32_t export_max_lbd;
  size_t export_literals;
  size_t export_literal_budget;
  CfClauseExchangePoll clause_exchange_poll;
  CfClauseExchangeImport clause_exchange_import;
  void* clause_exchange_ctx;
  bool in_clause_exchange; /* reentrancy guard, solver thread only */
  uint64_t next_clause_poll;
  uint64_t clause_poll_interval;
  CfExportedClause* exported_clauses;
  size_t exported_len, exported_cap;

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

  /* Proof recording (synsat.hpp:765-768,907-949; Phase 5). All cold:
   * every field is zero (cf_new calloc) until recording is enabled, and
   * every recording hook is guarded by proof_enabled/lrup_enabled
   * (one predictable branch, no allocation or clock read when off,
   * mirroring the progress-observer disabled property). lrup_log is a
   * CfLrupLog* (cfcert/cf_lrup_log.h) allocated by cf_enable_lrup;
   * keeping it opaque avoids pulling cfcert headers into every
   * cf_solver.h consumer. */
  bool proof_enabled;   /* DRUP recording (set_proof_enabled) */
  bool proof_timing;    /* time recording into stats.proof_record_ns */
  bool lrup_enabled;    /* LRUP recording (enable_lrup) */
  bool last_call_unsat; /* last solve returned UNSAT (synsat.cpp
                           last_call_unsat_) */
  CfDrupStep* proof_steps;
  size_t proof_steps_len, proof_steps_cap;
  uint64_t proof_extra;     /* logged lemmas that are not learned clauses */
  uint64_t proof_deletions; /* DRUP deletion steps logged */
  uint64_t unlogged_derived; /* derived clauses added while neither proof
                                was recording (add_derived_clause poison;
                                in cfull learned attaches count here) */
  void* lrup_log;           /* CfLrupLog*, allocated on cf_enable_lrup */
  CfI64Vec lrup_refs;       /* per-clause proof reference, parallel to
                               clauses[] while LRUP is enabled */
  int64_t lrup_additions;   /* LRUP additions logged so far */
  int64_t last_core_reference; /* ref of the negated-core clause of the
                                  last UNSAT-under-assumptions solve, 0 */
  CfU32Vec lrup_seen;
  uint32_t lrup_stamp;
  CfIntVec lrup_stack;
  CfI64Vec lrup_hint_scratch;
  CfIntVec lrup_binary_lits;    /* removed literal per binary-strengthen hit */
  CfIntVec lrup_binary_reasons; /* matching binary clause id, parallel */
  CfI64Vec root_unit_refs;      /* per-variable lazily built root-unit refs */
  CfIntVec root_unit_stack;
  CfI64Vec root_unit_hints;
  CfIntVec root_false_scratch;  /* root-falsified literals of add_clause */
  CfI64Vec gc_compact_refs;     /* GC scratch, parallel compacted lrup_refs */

  /* Inprocessing state (Phase 9; cdcl synsat.hpp:1021-1069 fields +
   * occ CSR 882-887). All-zero from cf_new except inprocess_interval
   * (4000, set there); frozen/eliminated grow with ensure_variable.
   * The lanes live in cf_inprocess.c and drive this state through the
   * cf_ip_* hooks below plus direct field access (the struct is the
   * internal solver layout, as in synsat.hpp). */
  CfInprocessOptions inprocess;
  bool preprocessed;
  bool inprocessing_active; /* analyze must not bump while set */
  bool binary_deleted;      /* a deleted binary clause still watches */
  uint64_t next_inprocess_at;
  uint64_t inprocess_interval;
  bool stall_inprocess;
  uint64_t next_stall_sample_at;
  uint64_t stall_sample_conflicts;
  uint64_t stall_sample_time_ns;
  double stall_ema_rate;
  bool stall_ema_valid;
  uint64_t stall_last_inprocess_conflicts;
  uint64_t stall_seen_inprocess_round;
  bool inprocess_anytime;
  uint64_t inprocess_round;
  uint64_t eliminate_round;
  uint64_t search_propagations_mark;
  size_t probe_cursor;
  CfU8Vec frozen;
  CfU8Vec eliminated;
  CfIntVec extension;        /* witness + clause literals per entry */
  CfU64Vec extension_starts; /* start index of each entry in extension */
  CfU32Vec inprocess_mark;
  uint32_t inprocess_stamp;
  CfU32Vec vivify_seen;
  uint32_t vivify_stamp;
  CfIntVec vivify_stack;
  CfU32Vec root_locked_seen;
  uint32_t root_locked_stamp;
  CfU32Vec subsume_locked_seen;
  uint32_t subsume_locked_stamp;
  uint64_t inprocess_clause_version;
  uint64_t root_simplify_version;
  size_t root_simplify_trail_size;
  size_t root_simplify_clause_count;
  uint64_t root_simplify_conflicts;
  bool root_simplify_completed;
  size_t subsume_cursor;
  CfIntVec elim_fail_bound;
  CfIntVec elim_fail_occ;
  /* P2 CSR occurrence cache over literal_index (attach hook appends;
   * invalidated on segment overflow, >1/4 growth, or GC remap). */
  CfU32Vec occ_offsets;
  CfU32Vec occ_counts;
  CfU32Vec occ_caps;
  CfIntVec occ_entries;
  bool occ_cache_valid;
  uint64_t occ_appended_since_build;

  /* Decision census + SOB scratch (synsat.hpp:781-813). All state is
   * touched only when census_enabled / sob_arm != 0 respectively, so
   * census-off runs are bit-identical (one predictable branch at each
   * hook, no allocation, no clock read). census_eval_limit defaults to
   * UINT64_MAX and census_eval_stride to 1 (set in cf_new). The census
   * structural list is built once, lazily at the first sim decision,
   * and never rebuilt (upstream census_build_structural is sticky);
   * the occurrence CSR for the failed-literal evaluation is rebuilt
   * when the clause count grows past census_occ_clauses + max(1024,
   * census_occ_clauses/10), exactly like upstream. */
  bool census_enabled;
  uint64_t census_eval_limit;
  uint64_t census_eval_stride;
  uint64_t census_evals_done;
  CfDecisionCensus census;
  bool census_struct_built;
  CfIntVec census_all_structural;
  size_t* census_occ_offsets; /* CSR over literal index, slots+1 entries */
  int32_t* census_occ_entries;
  size_t census_occ_slots;
  size_t census_occ_clauses;
  CfI8Vec census_assign;
  CfIntVec census_queue;
  int32_t sob_arm;
  CfSobStats sob;
  bool sob_built;
  CfU8Vec sob_extra_flag;
  CfIntVec sob_structural_all;
  CfIntVec sob_sim_vars;
  CfIntVec sob_other_vars;
  CfIntVec sob_extra_list;
  CfI8Vec sob_polarity_override; /* arm-2 forced polarity per variable */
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

/* Clause sharing (Solver::set_clause_export{,_window}/set_clause_exchange/
 * take_exported_clauses, synsat.cpp:1700-1732): export window setters
 * clamp negatives to 0 (0 disables that bound). cf_set_clause_exchange
 * requires BOTH callbacks non-NULL or both NULL (clearing; cdcl throws
 * std::invalid_argument otherwise -- here a mismatched pair is ignored,
 * leaving the previous registration untouched); conflict_interval 0
 * reads as 1; the next poll is armed at conflicts + interval (clamped).
 * cf_take_exported_clauses transfers the queued exports (ownership of
 * each literals vector passes to the caller; free with
 * cf_free_exported_clauses), resets the literal budget counter, and
 * returns false with *out == NULL / *out_len == 0 on a NULL solver or
 * NULL out-params. Export allocation failure inside the search sets the
 * sticky terminal_error (no verdict), like the other recording hooks. */
void cf_set_clause_export(CfSolver* s, int32_t variable_limit, int32_t max_size);
void cf_set_clause_export_window(CfSolver* s, int32_t max_lbd, size_t literal_budget);
void cf_set_clause_exchange(CfSolver* s, CfClauseExchangePoll poll,
                            CfClauseExchangeImport import, void* ctx,
                            uint64_t conflict_interval);
bool cf_take_exported_clauses(CfSolver* s, CfExportedClause** out, size_t* out_len);
void cf_free_exported_clauses(CfExportedClause* clauses, size_t n);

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

/* Decision census (Solver::set_decision_census / decision_census,
 * synsat.hpp:395-397, synsat.cpp:1139-1145): default off. eval_limit
 * caps the hypothetical-completion (failed-literal) evaluations for
 * sim decisions (UINT64_MAX evaluates all; skipped ones are counted);
 * eval_stride samples every stride-th sim decision for the margin
 * histogram and the forced/free evaluation (0 reads as 1). Enabling
 * sets stats.sd0_census_enabled = 1 (the writer gate); disabling
 * leaves it set, exactly like upstream. */
void cf_set_decision_census(CfSolver* s, bool enabled, uint64_t eval_limit,
                            uint64_t eval_stride);
CfDecisionCensus cf_decision_census(const CfSolver* s);

/* SOB scratch A/B (Solver::set_sob_arm / sob_arm / sob_stats /
 * mark_sob_extra_structural, synsat.hpp:398-416): default arm 0 =
 * control (legacy heap/VMTF pick, bit-identical). Arms 1-3 pick by
 * argmax branching score (same VSIDS score + tie-break as the heap)
 * within eligibility tiers built from variable scopes: structural =
 * FaninSelector/GateOperation plus variables marked extra-structural,
 * sim = TruthValue/GateArgument with row >= 0, other = everything
 * else. Arm 1: structural, then other, then sim. Arm 2: structural,
 * then sim only via the probing fallback (triggered the moment no
 * structural variable is unassigned; the fallback probes both
 * polarities of the best sim and records a forced polarity when
 * exactly one conflicts), other only if no sim remains. Arm 3:
 * structural of the earliest incomplete gate (marked extra-structural
 * variables first, as one block) plus prefix-complete sims (gate <
 * that gate), VSIDS argmax over the union; when no structural
 * variable is unassigned, sim/other by score. cf_set_sob_arm returns
 * CF_INVALID (no state change) outside [0,3], where cdcl throws
 * std::invalid_argument. mark takes a 1-based variable id. */
CfStatus cf_set_sob_arm(CfSolver* s, int32_t arm);
int32_t cf_sob_arm(const CfSolver* s);
CfSobStats cf_sob_stats(const CfSolver* s);
void cf_mark_sob_extra_structural(CfSolver* s, int32_t variable);

/* Stats snapshot (Solver::stats, synsat.cpp:4257-4272): by-value copy
 * of the live counters with the SD0 anomaly latches applied on the
 * copy only when the census is enabled (learned-role sum != learned,
 * resp. stride-1 sim decisions with no margin sample). The pure
 * sd0_* fields live in CfStats itself (frozen 119-field schema), so
 * census-off snapshots are field-identical to the live counters. */
CfStats cf_stats_snapshot(const CfSolver* s);

/* Cube-search hooks (Phase 11b; cdcl Solver::backtrack_to_root /
 * select_split_variable, synsat.cpp:4170-4252). Added because the
 * upstream cube splitter needs both: backtrack_to_root before adding
 * node-definition clauses, and select_split_variable as the March
 * scorer fallback and exact-tie leader. cf_backtrack_to_root is
 * cancel_until(0). cf_select_split_variable transliterates the C++
 * probe (assumption propagation, top-`candidates` branching-score
 * shortlist, two-sided propagation product); returns a 1-based
 * variable or 0 when no split is viable. Where cdcl throws
 * (out-of-range/eliminated assumption) or allocates (the candidate
 * heap), the C form abandons to 0 after cancelling to level 0,
 * exactly like the C++ abandon path; the caller treats 0 as
 * unsplittable. Solver-thread only. */
void cf_backtrack_to_root(CfSolver* s);
int32_t cf_select_split_variable(CfSolver* s, const int32_t* assumptions,
                                 size_t n_assumptions, int32_t variable_limit,
                                 int32_t candidates);

/* ---- Proof recording (Phase 5; cdcl synsat.hpp:500-516,561-601) ----
 * Either DRUP (text proof_steps) or LRUP (chunked CfLrupLog from
 * cfcert) may record, never both. Recording failures (allocation or an
 * internal trace invariant) set the sticky terminal_error and make the
 * triggering solve/add return CF_PROP_OOM/CF_OOM: no verdict is ever
 * produced from an incomplete proof log (cf_oom patterns). Refusals
 * below return CF_INVALID where cdcl throws std::logic_error /
 * std::invalid_argument; the C++ messages are listed per function. */
void cf_set_proof_timing(CfSolver* s, bool enabled);

/* DRUP enablement (Solver::set_proof_enabled): refuses while LRUP is on
 * ("choose DRUP or LRUP") and whenever the log would be incomplete --
 * proof_steps_len != stats.learned + proof_extra + proof_deletions, or
 * unlogged_derived != 0 ("cannot enable DRUP after learning or
 * inprocessing without a complete proof log"). (cdcl also refuses with
 * a stored native at-most-one constraint; cfull stores none -- the AMO
 * surface is the unreachable stub cf_amo_reason -- so that arm is
 * vacuous here.) Disabling always succeeds and retains the steps. */
CfStatus cf_set_proof_enabled(CfSolver* s, bool enabled);

/* LRUP enablement (Solver::enable_lrup): pre-clause only. Refuses when
 * input clauses or clauses already exist, or DRUP is on ("enable LRUP
 * before adding clauses, without DRUP"); the native-cardinality arm of
 * the C++ check is vacuous in cfull as above. Allocates the chunked
 * log; CF_OOM leaves the solver unchanged. */
CfStatus cf_enable_lrup(CfSolver* s);

bool cf_proof_enabled(const CfSolver* s);
bool cf_lrup_enabled(const CfSolver* s);
uint64_t cf_input_clause_count(const CfSolver* s);
/* LRUP: proof reference of the clause negating the last assumption
 * core (0 when none was recorded; Solver::last_core_reference). */
int64_t cf_last_core_reference(const CfSolver* s);

/* DRUP text (Solver::drup_proof formatting, synsat.cpp:4434-4456):
 * writes "d "-prefixed deletion lines and "<lit>... 0" lemma lines.
 * Writes nothing and returns true when DRUP is off or the last solve
 * was not UNSAT (the C++ empty string); returns false only on I/O
 * failure. The caller owns `out` (open it binary for byte parity). */
bool cf_write_drup(FILE* out, const CfSolver* s);

/* Consume the DRUP steps (Solver::take_drup_steps &&): transfers the
 * array to out_steps and out_len and clears proof_enabled. Free with
 * cf_free_drup_steps. False on NULL arguments (outputs untouched). */
bool cf_take_drup_steps(CfSolver* s, CfDrupStep** out_steps, size_t* out_len);
void cf_free_drup_steps(CfDrupStep* steps, size_t n_steps);

/* LRUP writers (Solver::write_lrup/write_lrup_binary). Fail with the
 * C++ messages "no complete LRUP refutation is available" (text) /
 * "no LRUP refutation available" (binary) in err when LRUP is off, the
 * last solve was not UNSAT, the log is empty, or its last step is a
 * deletion; I/O failures carry the C++ writer messages. The binary
 * form is the standalone absolute-ID LRAT framing, produced by an
 * iterator-fed writer in cf_solver.c (cfcert's chunk writer emits the
 * cube-package framing; see the Phase 5 report). err may be NULL. */
bool cf_write_lrup(FILE* out, const CfSolver* s, char* err, size_t err_cap);
bool cf_write_lrup_binary(FILE* out, const CfSolver* s, char* err, size_t err_cap);

/* Consume the LRUP log (Solver::take_lrup_steps/take_lrup_refutation
 * &&): *out_log is a caller-initialized CfLrupLog (cf_lrup_log.h),
 * overwritten by the solver's log (chunk ownership transfers; free
 * with cf_lrup_log_free) and clears lrup_enabled. The refutation form
 * first applies the write_lrup completeness check (same message).
 * False on NULL solver/out_log (nothing consumed). */
bool cf_take_lrup_steps(CfSolver* s, void* out_log);
bool cf_take_lrup_refutation(CfSolver* s, void* out_log, char* err, size_t err_cap);

/* Log the weakening `clause` of addition `from` (negative reference;
 * Solver::add_lrup_weakening). CF_INVALID when LRUP is off ("LRUP
 * weakening needs LRUP proof logging"), `from` is not an earlier
 * addition ("LRUP weakening must refer to an earlier proof
 * addition"), the clause does not contain every literal of the
 * referenced addition ("LRUP weakening does not contain the
 * referenced clause's literals"), or a literal is zero. */
CfStatus cf_add_lrup_weakening(CfSolver* s, const int32_t* clause, size_t n,
                               int64_t from);

/* Import a clause derived elsewhere, between solves at decision level
 * 0 (Solver::import_clause). On CF_OK *out_addition (may be NULL) is
 * the 1-based LRUP addition number logged for it, or 0 when nothing
 * was logged (LRUP off, tautology, empty after normalization, or the
 * solver already inconsistent). Under LRUP the full normalized clause
 * is logged hint-free first (its derivation is supplied with the
 * proof by the caller), then root-simplified/attached like a learned
 * clause of LBD 2; a root-false remainder is logged again with hints.
 * CF_INVALID with DRUP on ("clause import is not supported with
 * DRUP"), decision_level != 0, or an invalid literal (0 or beyond
 * CF_KMAX_VARIABLE, NULL input with n > 0). */
CfStatus cf_import_clause(CfSolver* s, const int32_t* input, size_t n,
                          uint64_t* out_addition);

/* ---- Inprocessing internal hooks (Phase 9; cdcl inprocess.cpp) ----
 * The lanes in cf_inprocess.c run at decision level 0 through these
 * recording-aware paths: derived clauses are added then deleted
 * (add-then-delete discipline), never edited in place, so LRUP logs
 * stay checker-valid and watch/reason references never dangle.
 * DRUP recording (proof_enabled) disables inprocessing (the lanes
 * check cf_inprocessing_enabled); LRUP keeps it. Failures set the
 * sticky terminal_error and return false/-1: no verdict is produced
 * from a broken round. */
int32_t cf_propagate_now(CfSolver* s);
bool cf_ip_propagate_root(CfSolver* s);
bool cf_ip_analyze(CfSolver* s, int32_t conflict_clause, CfIntVec* learned,
                   int32_t* backtrack_level, int32_t* lbd);
bool cf_ip_record_lrup(CfSolver* s, const int32_t* lemma, size_t n_lemma,
                       const int32_t* falsified, size_t n_falsified,
                       int64_t conflict_ref, bool learned, int64_t* out_ref);
bool cf_ip_record_lrup_conflict(CfSolver* s, int32_t clause_id);
bool cf_ip_record_lrup_deletion(CfSolver* s, int32_t clause_id);
bool cf_ip_lrup_ref(CfSolver* s, int32_t clause_id, int64_t* out_ref);
/* Log a lemma with explicit hints (subsume/eliminate/substitute
 * resolvents and equivalence binaries); returns the negative 1-based
 * addition reference, or 0 on failure (terminal_error set). */
int64_t cf_ip_lrup_add(CfSolver* s, const int32_t* lemma, size_t n_lemma,
                       const int64_t* hints, size_t n_hints);
/* add_derived_clause: poison-counts unrecorded derived clauses, then
 * attaches (learned counted by the attach then un-counted here, as
 * in cdcl). Returns the clause id or -1 on failure. */
int32_t cf_ip_add_derived(CfSolver* s, const int32_t* literals, size_t n,
                          bool learned, int32_t lbd, int64_t proof_ref);
bool cf_ip_delete_clause(CfSolver* s, int32_t clause_id);
void cf_ip_prune_deleted_binary(CfSolver* s);
CfStatus cf_ip_maybe_gc(CfSolver* s);
void cf_ip_remove_heap_entry(CfSolver* s, int32_t variable);
bool cf_ip_var_eliminated(const CfSolver* s, int32_t variable /*1-based*/);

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
