#pragma once

#include <stddef.h>
#include <stdint.h>

// SYNSAT_BUILD_DLL (building the shared library itself) takes precedence
// over SYNSAT_STATIC (propagated PUBLIC by synsat_core) so the
// synsat_c_api_shared target exports exactly the C API symbols; all other
// combinations resolve as before.
#if defined(_WIN32) && defined(SYNSAT_BUILD_DLL)
#  define SYNSAT_API __declspec(dllexport)
#elif defined(SYNSAT_STATIC)
#  define SYNSAT_API
#elif defined(_WIN32)
#  define SYNSAT_API __declspec(dllimport)
#else
#  define SYNSAT_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct SynsatHandle SynsatHandle;

// Number of uint64_t fields in SynsatStats below (mirrors
// synsat::kStatsFieldCount / synsat::Stats). ABI policy (see
// docs/LIBRARY_API.md): the legacy 114-field layout is FROZEN from the
// release that adds the sized API below -- synsat_get_stats keeps
// writing exactly these 912 bytes at exactly these offsets (removal
// no earlier than 2.0). New counters go only into the sized core/diag
// schemas, never into this struct.
#define SYNSAT_STATS_FIELD_COUNT 114

// Sized stats schemas (synsat_get_stats_sized). Kinds are stable;
// schema versions bump per kind when a schema grows incompatibly.
#define SYNSAT_STATS_KIND_CORE 1u   /* frozen at 1.x */
#define SYNSAT_STATS_KIND_DIAG 2u   /* may evolve minor-to-minor */
#define SYNSAT_CORE_STATS_SCHEMA_VERSION 1u
#define SYNSAT_DIAG_STATS_SCHEMA_VERSION 1u
// Data-field counts, excluding the 4-word header of each sized struct.
#define SYNSAT_CORE_STATS_FIELD_COUNT 18u
#define SYNSAT_DIAG_STATS_FIELD_COUNT 101u

typedef struct SynsatStats {
  uint64_t conflicts;
  uint64_t decisions;
  uint64_t propagations;
  uint64_t restarts;
  uint64_t reused_levels;
  uint64_t learned;
  uint64_t deleted;
  uint64_t reason_uses;
  uint64_t watcher_blocker_hits;
  uint64_t watcher_visits;
  uint64_t watcher_clause_fetches;
  uint64_t watcher_stale_entries;
  uint64_t watcher_relocations;
  uint64_t binary_visits;
  uint64_t binary_propagations;
  uint64_t binary_conflicts;
  uint64_t learned_literals_before_minimization;
  uint64_t learned_literals_removed;
  uint64_t dwarf_scans;
  uint64_t learned_literals_shrunk;
  uint64_t garbage_collections;
  uint64_t clauses_relocated;
  uint64_t watcher_clause_remaps;
  uint64_t binary_clause_remaps;
  uint64_t native_cardinality_propagations;
  uint64_t native_cardinality_conflicts;
  uint64_t long_clause_literal_scans;
  uint64_t learned_lbd_updates;
  uint64_t subsumed_clauses;
  uint64_t exported_clauses;
  uint64_t imported_clauses;
  uint64_t binary_clauses_simplified;
  uint64_t inprocess_rounds;
  uint64_t inprocess_propagations;
  uint64_t root_simplified_clauses;
  uint64_t probes;
  uint64_t failed_literals;
  uint64_t vivify_checks;
  uint64_t vivified_clauses;
  uint64_t vivified_literals;
  uint64_t inprocess_subsumed;
  uint64_t strengthened_clauses;
  uint64_t eliminated_variables;
  uint64_t resolvents;
  uint64_t gates;
  uint64_t substituted_variables;
  uint64_t subsume_steps;
  uint64_t eliminate_steps;
  uint64_t gate_detection_steps;
  uint64_t root_simplify_calls;
  uint64_t root_simplify_scans;
  uint64_t root_simplify_literals;
  uint64_t slice_scan_steps;
  uint64_t search_ns;
  uint64_t proof_record_ns;
  uint64_t mode_switches;
  uint64_t stable_conflicts;
  uint64_t rephases;
  uint64_t cold_restarts;
  uint64_t stall_triggers;
  uint64_t focused_vmtf_conflicts;
  uint64_t walk_flips;
  uint64_t walk_improved;
  uint64_t focused_mode_ns;
  uint64_t stable_mode_ns;
  uint64_t focused_mode_conflicts;
  uint64_t stable_mode_conflicts;
  uint64_t focused_mode_propagations;
  uint64_t stable_mode_propagations;
  uint64_t sc_decisions;
  uint64_t mc_decisions;
  uint64_t clean_decisions;
  uint64_t sc_learned;
  uint64_t mc_learned;
  uint64_t sc_learned_lbd_sum;
  uint64_t mc_learned_lbd_sum;
  uint64_t sd0_learned_n_struct;
  uint64_t sd0_learned_n_sim;
  uint64_t sd0_learned_n_other;
  uint64_t sd0_lbd_sum_struct;
  uint64_t sd0_lbd_sum_sim;
  uint64_t sd0_lbd_sum_other;
  uint64_t sd0_lbd_le6_n_struct;
  uint64_t sd0_lbd_le6_n_sim;
  uint64_t sd0_lbd_le6_n_other;
  uint64_t sd0_size_sum_struct;
  uint64_t sd0_size_sum_sim;
  uint64_t sd0_size_sum_other;
  uint64_t sd0_trail_n_struct;
  uint64_t sd0_trail_n_sim;
  uint64_t sd0_trail_n_other;
  uint64_t sd0_conf_n_struct;
  uint64_t sd0_conf_n_sim;
  uint64_t sd0_conf_n_other;
  uint64_t sd0_btlevel_sum_struct;
  uint64_t sd0_btlevel_sum_sim;
  uint64_t sd0_btlevel_sum_other;
  uint64_t sd0_margin_n;
  uint64_t sd0_margin_hist0;
  uint64_t sd0_margin_hist1;
  uint64_t sd0_margin_hist2;
  uint64_t sd0_margin_hist3;
  uint64_t sd0_margin_hist4;
  uint64_t sd0_anomaly_learned_mismatch;
  uint64_t sd0_anomaly_margin_zero;
  uint64_t sd0_census_enabled;
  uint64_t ge_rows_touched;
  uint64_t ge_row_entries_scanned;
  uint64_t ge_wordops;
  uint64_t ge_det_visits_prim;
  uint64_t ge_det_visits_win;
  uint64_t ge_abstain_cap_visits_prim;
  uint64_t ge_abstain_cap_visits_win;
  uint64_t ge_abstain_matrix_cap;
} SynsatStats;

// Sized core schema: 4-word header + the 18 CORE fields (REPORT.md
// s1.1, in legacy order). (4 + 18) * 8 = 176 bytes at schema 1.
typedef struct SynsatCoreStats {
  uint64_t schema_version;
  uint64_t struct_size;
  uint64_t field_count;
  uint64_t reserved0;
  uint64_t conflicts;
  uint64_t decisions;
  uint64_t propagations;
  uint64_t restarts;
  uint64_t reused_levels;
  uint64_t learned;
  uint64_t deleted;
  uint64_t reason_uses;
  uint64_t binary_propagations;
  uint64_t binary_conflicts;
  uint64_t garbage_collections;
  uint64_t search_ns;
  uint64_t proof_record_ns;
  uint64_t mode_switches;
  uint64_t stable_conflicts;
  uint64_t rephases;
  uint64_t focused_mode_ns;
  uint64_t stable_mode_ns;
} SynsatCoreStats;

// Sized diag schema: 4-word header + 58 DIAG fields then 38 SCRATCH
// fields, each group in legacy order, then the 5 per-phase timer
// fields (diag-only: appended after the frozen legacy fields, never
// in SynsatStats above). (4 + 101) * 8 = 840 bytes at schema 1.
// Append-only growth is safe under the sized getter (it never writes
// beyond capacity and reports the required size), so the schema
// version stays 1; Scratch fields may be dropped at a future bump.
typedef struct SynsatDiagStats {
  uint64_t schema_version;
  uint64_t struct_size;
  uint64_t field_count;
  uint64_t reserved0;
  uint64_t watcher_blocker_hits;
  uint64_t watcher_visits;
  uint64_t watcher_clause_fetches;
  uint64_t watcher_stale_entries;
  uint64_t watcher_relocations;
  uint64_t binary_visits;
  uint64_t learned_literals_before_minimization;
  uint64_t learned_literals_removed;
  uint64_t dwarf_scans;
  uint64_t learned_literals_shrunk;
  uint64_t clauses_relocated;
  uint64_t watcher_clause_remaps;
  uint64_t binary_clause_remaps;
  uint64_t native_cardinality_propagations;
  uint64_t native_cardinality_conflicts;
  uint64_t long_clause_literal_scans;
  uint64_t learned_lbd_updates;
  uint64_t subsumed_clauses;
  uint64_t exported_clauses;
  uint64_t imported_clauses;
  uint64_t binary_clauses_simplified;
  uint64_t inprocess_rounds;
  uint64_t inprocess_propagations;
  uint64_t root_simplified_clauses;
  uint64_t probes;
  uint64_t failed_literals;
  uint64_t vivify_checks;
  uint64_t vivified_clauses;
  uint64_t vivified_literals;
  uint64_t inprocess_subsumed;
  uint64_t strengthened_clauses;
  uint64_t eliminated_variables;
  uint64_t resolvents;
  uint64_t gates;
  uint64_t substituted_variables;
  uint64_t subsume_steps;
  uint64_t eliminate_steps;
  uint64_t gate_detection_steps;
  uint64_t root_simplify_calls;
  uint64_t root_simplify_scans;
  uint64_t root_simplify_literals;
  uint64_t slice_scan_steps;
  uint64_t cold_restarts;
  uint64_t stall_triggers;
  uint64_t focused_vmtf_conflicts;
  uint64_t walk_flips;
  uint64_t walk_improved;
  uint64_t focused_mode_conflicts;
  uint64_t stable_mode_conflicts;
  uint64_t focused_mode_propagations;
  uint64_t stable_mode_propagations;
  uint64_t sc_decisions;
  uint64_t mc_decisions;
  uint64_t clean_decisions;
  uint64_t sc_learned;
  uint64_t mc_learned;
  uint64_t sc_learned_lbd_sum;
  uint64_t mc_learned_lbd_sum;
  uint64_t sd0_learned_n_struct;
  uint64_t sd0_learned_n_sim;
  uint64_t sd0_learned_n_other;
  uint64_t sd0_lbd_sum_struct;
  uint64_t sd0_lbd_sum_sim;
  uint64_t sd0_lbd_sum_other;
  uint64_t sd0_lbd_le6_n_struct;
  uint64_t sd0_lbd_le6_n_sim;
  uint64_t sd0_lbd_le6_n_other;
  uint64_t sd0_size_sum_struct;
  uint64_t sd0_size_sum_sim;
  uint64_t sd0_size_sum_other;
  uint64_t sd0_trail_n_struct;
  uint64_t sd0_trail_n_sim;
  uint64_t sd0_trail_n_other;
  uint64_t sd0_conf_n_struct;
  uint64_t sd0_conf_n_sim;
  uint64_t sd0_conf_n_other;
  uint64_t sd0_btlevel_sum_struct;
  uint64_t sd0_btlevel_sum_sim;
  uint64_t sd0_btlevel_sum_other;
  uint64_t sd0_margin_n;
  uint64_t sd0_margin_hist0;
  uint64_t sd0_margin_hist1;
  uint64_t sd0_margin_hist2;
  uint64_t sd0_margin_hist3;
  uint64_t sd0_margin_hist4;
  uint64_t sd0_anomaly_learned_mismatch;
  uint64_t sd0_anomaly_margin_zero;
  uint64_t sd0_census_enabled;
  uint64_t ge_rows_touched;
  uint64_t ge_row_entries_scanned;
  uint64_t ge_wordops;
  uint64_t ge_det_visits_prim;
  uint64_t ge_det_visits_win;
  uint64_t ge_abstain_cap_visits_prim;
  uint64_t ge_abstain_cap_visits_win;
  uint64_t ge_abstain_matrix_cap;
  uint64_t propagate_ns;
  uint64_t minimize_ns;
  uint64_t reduce_database_ns;
  uint64_t garbage_collect_ns;
  uint64_t phase_timing_enabled;
} SynsatDiagStats;

enum {
  SYNSAT_UNKNOWN = 0,
  SYNSAT_SAT = 10,
  SYNSAT_UNSAT = 20
};

enum {
  SYNSAT_REDUCE_LBD = 0,
  SYNSAT_REDUCE_SIZE = 1,
  SYNSAT_REDUCE_SCOPE = 2,
  SYNSAT_REDUCE_TIERED_LBD = 3,
  SYNSAT_REDUCE_CADICAL = 4,
  SYNSAT_REDUCE_KISSAT = 5
};

// Contract:
// - Threading: use a handle from one thread at a time, except that
//   synsat_interrupt / synsat_clear_interrupt may run concurrently with
//   synsat_solve on another thread. synsat_destroy must not race with any
//   other call on the same handle.
// - WARNING -- empty clauses differ by entry point (intentional; do not
//   assume one behaviour at the other): synsat_add_clause with count == 0
//   (literals may be null) or with every literal equal to 0 is a clean
//   no-op: it returns 0, installs no clause, leaves synsat_clause_count
//   unchanged, and does not poison the handle, which stays fully usable
//   for later adds and solves. A zero literal embedded in a non-empty
//   clause is ignored, as if it were absent. By contrast, an empty
//   clause parsed from DIMACS input (synsat_load_dimacs /
//   synsat_load_dimacs_string) DOES make the internal solver UNSAT,
//   exactly as when the CLI feeds clauses to Solver::add_clause.
// - synsat_load_dimacs / synsat_load_dimacs_string parse the whole input
//   before touching the solver and only then add its clauses: on a parse
//   or I/O error they return 0, leave the solver untouched, and do NOT
//   poison the handle; a null or poisoned handle returns 0 without
//   touching. The "p cnf <vars> <clauses>" header is required, counts
//   must match exactly, and no literal may exceed <vars> (the CLI's
//   acceptance rules); a '%' token ends the input. Actual literals are
//   also capped at 1<<24 (the solver's dense-storage budget). Success
//   (1) means the file was loaded, not that the formula is SAT: an empty
//   clause or contradictory units load successfully and make the solver
//   UNSAT. Only allocation failures while adding (after a successful
//   parse) poison the handle, like other internal failures below.
// - Failure: out-of-range enum arguments to synsat_create fall back to the
//   default policy; setters ignore out-of-range values. If an operation
//   fails internally (for example an allocation), the handle is poisoned:
//   later calls fail (0 / SYNSAT_UNKNOWN) except synsat_interrupt,
//   synsat_clear_interrupt and synsat_destroy. Create a new handle to retry.
// - synsat_copy_model / synsat_copy_core return the required number of
//   int elements; synsat_copy_proof / synsat_copy_lrup_proof return the
//   required buffer size including the trailing NUL. Passing a null
//   output (or zero capacity for the text copies) queries the size only.
// - synsat_copy_core copies Solver::assumption_core() after the last
//   solve: the subset of that call's assumptions (as given, signed)
//   responsible for the UNSAT verdict. It is empty when the last solve
//   was SAT, UNKNOWN, had no assumptions (including a root UNSAT), or
//   no solve has run yet. The core need not be minimal.
// - LRUP (choose DRUP or LRUP, never both): synsat_enable_lrup must be
//   called before adding any clause (Solver::enable_lrup). Enabling it
//   afterwards, or while DRUP recording is on, fails internally and
//   poisons the handle like other setters. synsat_copy_lrup_proof then
//   returns the text LRUP refutation of the last solve -- the same
//   serialization Solver::write_lrup produces (the non-consuming
//   equivalent of take_lrup_refutation(), which moves the solver) --
//   only when that solve was UNSAT with a complete refutation recorded;
//   otherwise the proof is empty (required size 1). Copying does not
//   consume the proof: the handle stays usable and the copy is
//   repeatable until the next solve. Binary LRUP is not exposed here.
// - SynsatStats mirrors synsat::Stats field-for-field in declaration
//   order and is SYNSAT_STATS_FIELD_COUNT * sizeof(uint64_t) bytes.
//   LEGACY (frozen): since the sized API below was added, this layout
//   never grows -- synsat_get_stats always writes exactly 912 bytes
//   at exactly today's offsets, so old compiled consumers stay safe
//   against a newer shared library. Removal no earlier than 2.0.
//   It still writes unconditionally (no capacity parameter): prefer
//   synsat_get_stats_sized for new code.
// - Stats ABI policy: legacy SynsatStats is frozen (above); new
//   consumers use the sized core/diag schemas. Core schema 1 freezes
//   at 1.x; diag may bump minor-to-minor (check the header words).
//   Feature-detect sized support by symbol presence plus
//   synsat_stats_schema_version(), never by version-string parsing.
// - synsat_version() returns the library version string ("0.10.0" for
//   this release), owned by the library; do not free it. It matches
//   SYNSAT_VERSION_STRING in <synsat/version.hpp>.
SYNSAT_API const char* synsat_version(void);
SYNSAT_API uint32_t synsat_stats_size(void);
SYNSAT_API SynsatHandle* synsat_create(int reduce_policy);
SYNSAT_API void synsat_destroy(SynsatHandle* handle);
SYNSAT_API int synsat_add_clause(SynsatHandle* handle, const int* literals, size_t count);
SYNSAT_API int synsat_load_dimacs(SynsatHandle* handle, const char* path);
SYNSAT_API int synsat_load_dimacs_string(SynsatHandle* handle, const char* text);
SYNSAT_API void synsat_set_variable_scope(SynsatHandle* handle, int variable, int role, int gate, int row);
SYNSAT_API void synsat_set_reduce_interval(SynsatHandle* handle, uint64_t learned_clause_interval);
SYNSAT_API void synsat_set_restart_policy(SynsatHandle* handle, int restart_policy);
SYNSAT_API void synsat_set_synthesis_branching(SynsatHandle* handle, int enabled);
SYNSAT_API void synsat_set_clause_subsumption(SynsatHandle* handle, int enabled);
SYNSAT_API void synsat_set_binary_implication_simplification(SynsatHandle* handle, int enabled);
// Blocking literals are on by default; pass 0 to turn them off.
SYNSAT_API void synsat_set_blocking_literals(SynsatHandle* handle, int enabled);
SYNSAT_API void synsat_set_clause_minimization(SynsatHandle* handle, int enabled);
SYNSAT_API void synsat_set_proof_enabled(SynsatHandle* handle, int enabled);
// LRUP recording (alternative to DRUP above): call before adding clauses.
SYNSAT_API void synsat_enable_lrup(SynsatHandle* handle);
SYNSAT_API void synsat_set_limits(SynsatHandle* handle, uint64_t conflict_limit, uint64_t propagation_limit);
SYNSAT_API int synsat_solve(SynsatHandle* handle, const int* assumptions, size_t count);
SYNSAT_API size_t synsat_copy_model(SynsatHandle* handle, int* output, size_t capacity);
SYNSAT_API size_t synsat_copy_core(SynsatHandle* handle, int* output, size_t capacity);
SYNSAT_API size_t synsat_copy_proof(SynsatHandle* handle, char* output, size_t capacity);
SYNSAT_API size_t synsat_copy_lrup_proof(SynsatHandle* handle, char* output, size_t capacity);
SYNSAT_API int synsat_get_stats(SynsatHandle* handle, SynsatStats* output);
// Current schema version of a sized-stats kind in this library
// (0 = unknown kind). Lets consumers feature-detect before calling
// synsat_get_stats_sized.
SYNSAT_API uint32_t synsat_stats_schema_version(uint32_t kind);
// Size-negotiated sized stats copy-out. Returns the required buffer
// size in bytes for (kind) in this library, or 0 on null/poisoned
// handle or unknown kind (nothing written). out==NULL or
// capacity==0 queries the size only. Otherwise writes
// min(capacity, required) bytes, NEVER beyond capacity; if capacity
// is below the 4-word header nothing is written. If capacity >=
// header, header words are written first: word0 = schema_version
// actually used (want_schema if nonzero and <= library current, else
// library current; the caller MUST check word0 before reading
// fields), word1 = required struct_size, word2 = field word count
// including header, word3 = reserved (0). Every word up to
// min(capacity, required) is written (unpopulated tail zero-filled).
// want_schema==0 means library current; want_schema > current uses
// current and reports it in word0; want_schema < current writes the
// prefix common to both append-only schemas.
SYNSAT_API size_t synsat_get_stats_sized(SynsatHandle* handle, uint32_t kind,
                                         uint32_t want_schema, void* out,
                                         size_t capacity);
SYNSAT_API int synsat_variable_count(SynsatHandle* handle);
SYNSAT_API int synsat_clause_count(SynsatHandle* handle);
SYNSAT_API void synsat_interrupt(SynsatHandle* handle);
SYNSAT_API void synsat_clear_interrupt(SynsatHandle* handle);

#ifdef __cplusplus
}
static_assert(sizeof(SynsatStats) ==
              SYNSAT_STATS_FIELD_COUNT * sizeof(uint64_t));
static_assert(sizeof(SynsatCoreStats) ==
              (4u + SYNSAT_CORE_STATS_FIELD_COUNT) * sizeof(uint64_t));
static_assert(sizeof(SynsatDiagStats) ==
              (4u + SYNSAT_DIAG_STATS_FIELD_COUNT) * sizeof(uint64_t));
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(SynsatStats) ==
               SYNSAT_STATS_FIELD_COUNT * sizeof(uint64_t),
               "SynsatStats size");
_Static_assert(sizeof(SynsatCoreStats) ==
               (4u + SYNSAT_CORE_STATS_FIELD_COUNT) * sizeof(uint64_t),
               "SynsatCoreStats size");
_Static_assert(sizeof(SynsatDiagStats) ==
               (4u + SYNSAT_DIAG_STATS_FIELD_COUNT) * sizeof(uint64_t),
               "SynsatDiagStats size");
#endif
