/* cs_synthesis.h - single-thread single-output synthesis search (SYN-2A,
 * plan Phase 7 non-proof subset): C port of the baseline parts of
 * synthesis/synthesis.cpp + synthesis/synthesis.hpp (SsvAigEncoding encoder
 * core, CEGAR loop, solve_budget dispatch, minimum_aig budget loop).
 *
 * Solver-API subset consumed from cfull (Phase 2a, current API only):
 * cf_new/cf_free, cf_configure (CfOptions), cf_set_synthesis_branching,
 * cf_set_variable_scope, cf_set_variable_active, cf_ensure_variable,
 * cf_add_clause, cf_solve_with_assumptions (empty assumptions in this
 * slice), cf_set_limits, cf_model, cf_clear_interrupt-free path, plus the
 * public CfSolver fields variable_count / input_clause_count / stats /
 * initial_order (cf_configure has no initial-order setter; the field is
 * set before any variable is created, mirroring the C++ setter order).
 *
 * Explicitly NOT in this slice (each refused with a clean error at the CLI
 * or library entry, never silently ignored or faked):
 *   - proof recording (--proof-prefix/--lrup-star/--check-proofs/
 *     --proof-timing, cube certificates): Phases 5/12;
 *   - parallel search (--cubes > 0, --portfolio > 1, topology fences,
 *     --auto Levin): Phase 11; --cubes auto (-1) runs the single-thread
 *     path, which is verdict-equivalent (the cube split only partitions
 *     the same encoding);
 *   - multi-output (--multi-output and friends): Phase 8;
 *   - encoder zoo flags beyond the baseline (reader caps/residual
 *     frontier, recursive elimination, single-reader, essential-input,
 *     signed-paths, canalization pruning, full/signed-reconvergence
 *     noreapply, prefix-colex, factored-mux, non-original clause order,
 *     dynamic simulation variables, CEGAR replay, reuse-cegar-rows,
 *     light/adaptive profiles): Phase 8;
 *   - --cardinality native: cfull has no native at-most-one constraint
 *     yet, so this is refused rather than silently falling back to
 *     pairwise (which would change encoding identity and JSON fields);
 *   - --inprocess: cfull has no inprocessing lanes yet (Phase 9);
 *   - census/SOB env knobs (SYNSAT_DECISION_CENSUS / SYNSAT_SOB_ARM arms
 *     1..3): Phase 12 decision D6. The sd0-star/ge-star JSON blocks are omitted
 *     (cfull counters stay zero and the C++ tool omits them whenever the
 *     census is disabled, which is the default); enabling either env knob
 *     is refused instead of reporting silent zeros;
 *   - --math-certificate(-db) wiring: Phase 12. The certified
 *     first-gate floors helper (cs_certified_first_gate_floors in
 *     cs_math_store) IS consumed internally by --first-gate-bounds,
 *     exactly where the C++ encoder uses it.
 *
 * CEGAR shuffling uses cf_mt64 (the MT19937-64 draw sequence is identical
 * to std::mt19937_64) with Fisher-Yates. std::shuffle's algorithm is
 * implementation-defined, so shuffled row order may differ from the C++
 * tool when a shuffle path is taken; verdicts are unaffected (every row
 * added is still an exact cared row) and the --no-cegar golden encoding
 * involves no shuffle at all.
 */
#ifndef CSYNTH_CS_SYNTHESIS_H
#define CSYNTH_CS_SYNTHESIS_H

#include "cs_synth.h"
#include "cf_stats.h"

#include <stddef.h>
#include <stdint.h>

/* AigStatus (synthesis.hpp). */
enum {
  CS_AIG_UNKNOWN = 0,
  CS_AIG_SAT = 1,
  CS_AIG_UNSAT = 2
};
const char *cs_aig_status_name(int status);

/* CegarRowPolicy / CegarRefinement / ExactlyOnePolicy / SearchProfile /
 * ClauseInsertionOrder / InitialVariableOrder values mirror synthesis.hpp. */
enum {
  CS_CEGAR_ROW_RANDOM = 0,
  CS_CEGAR_ROW_FIRST = 1,
  CS_CEGAR_ROW_DIVERSE = 2,
  CS_CEGAR_ROW_INFORMATION_GAIN = 3
};
enum {
  CS_CEGAR_REFINE_SINGLE = 0,
  CS_CEGAR_REFINE_BATCH = 1,
  CS_CEGAR_REFINE_ALL = 2,
  CS_CEGAR_REFINE_ADAPTIVE = 3
};
enum {
  CS_EXACTLY_ONE_SEQUENTIAL = 0,
  CS_EXACTLY_ONE_PAIRWISE = 1,
  CS_EXACTLY_ONE_HYBRID = 2,
  CS_EXACTLY_ONE_NATIVE = 3 /* refused: no native AMO in cfull yet */
};
enum {
  CS_SEARCH_PROFILE_STANDARD = 0,
  CS_SEARCH_PROFILE_LIGHT = 1,    /* refused in this slice (Phase 8) */
  CS_SEARCH_PROFILE_ADAPTIVE = 2 /* refused in this slice (Phase 8) */
};
enum {
  CS_CLAUSE_ORDER_ORIGINAL = 0 /* the only order implemented here */
};
enum {
  CS_INITIAL_ORDER_CREATION = 0,
  CS_INITIAL_ORDER_REVERSE = 1,
  CS_INITIAL_ORDER_ROLE = 2
};

/* Search options: the CsOptions base (constructive/bounds/witness-cache
 * knobs plus the symmetry-predicate inputs, defaults = C++ AigOptions)
 * plus the Phase 7 search fields. witness_cache stays a borrowed string
 * in base (may be NULL). cube_workers mirrors the C++ default of -1
 * (auto); -1 and 0 run the single-thread path here, >= 1 is refused. */
typedef struct {
  CsOptions base;
  int cegar;
  int initial_rows;
  uint64_t seed;
  int cegar_row_policy;
  int cegar_refinement;
  int cegar_batch_size;
  int exactly_one;
  int pairwise_threshold;
  int all_steps_used;
  int colex_fanins;
  int operator_order;       /* on/off */
  int basic_no_reapplication;
  int basic_and_absorption;
  int basic_or_absorption;
  int truth_table_operators; /* 1 on, 0 off, -1 auto (C++ semantics) */
  int symmetry_limit;
  int preallocate_simulation_variables;
  int trace_cegar_cnf; /* keep the clause list for --trace-cnf dumps */
  int initial_variable_order;
  int initial_polarity_positive;
  int reduce_policy;  /* CfReducePolicy values (cf_options.h) */
  int restart_policy; /* CfRestartPolicy values */
  uint64_t reduce_interval;
  uint64_t reduce_increment;
  int blocking_literals;
  int clause_minimization;
  int clause_shrinking;
  int clause_subsumption;
  int binary_implication_simplification;
  int synthesis_branching;
  uint64_t conflict_budget;
  int first_gate_bounds;
  int search_profile;
  int portfolio_workers;
  int cube_workers;
  /* Phase 8 zoo switches, present so library callers get a clean refusal
   * instead of silent acceptance. The CLI refuses these flags earlier. */
  int factored_mux;
  int prefix_colex;
  int clause_insertion_order;
} CsSearchOptions;

void cs_search_options_init(CsSearchOptions *options);

/* One stored clause (only populated when trace_cegar_cnf is on). */
typedef struct {
  int32_t *lits;
  size_t count;
} CsStoredClause;

/* Full per-budget result (AigBudgetResult subset produced by the
 * single-thread path). Owned by the caller after a successful call;
 * release with cs_budget_result_clear. gates/cnf/row arrays are NULL
 * when empty. method is "sat" unless a constructive shortcut supplied
 * the witness. Symmetric flags are encoder ground truth. */
typedef struct {
  int status;
  int budget;
  int rows_added;
  int rows_reused;
  int variables;
  int clauses;
  int first_gate_choices_excluded;
  double first_gate_bounds_seconds;
  CfStats stats;
  CsGate *gates;
  size_t gate_count;
  int output_node;
  int output_inverted;
  char method[64];
  int native_cardinality_used; /* always 0 here (native is refused) */
  CsStoredClause *cnf;
  size_t cnf_count;
  int cegar_base_clause_count;
  int cegar_base_variables;
  int *cegar_rows;
  size_t cegar_row_count;
  int *counterexample_rows;
  size_t counterexample_count;
  size_t *cegar_clause_offsets;
  int *cegar_round_variables;
  int symmetric_input_order_applied;
  int signed_symmetry_order_applied;
  int symmetry_options_proved_compatible;
} CsBudgetResult;

void cs_budget_result_clear(CsBudgetResult *result);

/* Per-budget summary kept in the minimum result (AigBudgetSummary). */
typedef struct {
  int status;
  int budget;
  int rows_added;
  int rows_reused;
  int variables;
  int clauses;
  double seconds;
  CfStats stats;
} CsBudgetSummary;

/* Minimum-search result (AigMinimumResult subset). Owned by the caller;
 * release with cs_minimum_result_clear. certified_math_lower_bound is
 * always 0 in this slice (math-certificate wiring is Phase 12). */
typedef struct {
  int status;
  int steps;
  int output_is_constant;
  int constant_value;
  int output_node;
  int output_inverted;
  CsGate *gates;
  size_t gate_count;
  CsBudgetSummary *budgets;
  size_t budget_count;
  int mathematical_lower_bound;
  int certified_math_lower_bound;
  int archived_bounds_enabled;
  uint64_t constructive_attempts;
  double constructive_seconds;
  int constructive_upper_bound;
  char constructive_method[64];
  char witness_method[64];
} CsMinimumResult;

void cs_minimum_result_clear(CsMinimumResult *result);

/* Budget callback invoked once per searched budget (also for the
 * constructive-shortcut budget), after the budget completes. Returning
 * nonzero aborts the search (used by the CLI --time-limit prediction).
 * The budget pointer is only valid during the call. */
typedef int (*CsBudgetCallback)(const CsBudgetResult *budget, double seconds,
                                void *ctx);

/* Single-budget search (solve_aig_minimum_budget). seed_rows are seed
 * CEGAR rows (may be NULL when seed_count == 0). Returns 0 on success
 * (*out filled; status may be UNKNOWN), -1 on invalid input and -2 on
 * allocation/internal failure, with a message in err[0..err_cap). */
int cs_solve_aig_minimum_budget(int n, const uint8_t *truth,
                                const uint8_t *care, size_t rows, int budget,
                                const CsSearchOptions *options,
                                const int *seed_rows, size_t seed_count,
                                CsBudgetResult *out, char *err,
                                size_t err_cap);

/* Increasing-budget minimum search (minimum_aig). Returns 0 on success
 * (*out filled), -1/-2 as above. */
int cs_minimum_aig(int n, const uint8_t *truth, const uint8_t *care,
                   size_t rows, int start, int max_budget,
                   const CsSearchOptions *options, CsBudgetCallback on_budget,
                   void *callback_ctx, CsMinimumResult *out, char *err,
                   size_t err_cap);

/* Trust tiers for this slice (proof recording is always off, so SAT is
 * proof-backed by simulation check and UNSAT is search-conditional;
 * the minimum tier additionally honors --trust-archived-bounds). */
int cs_search_budget_trust_tier(int status);
int cs_search_minimum_trust_tier(int status, int trust_archived_bounds);

/* Simulation check (satisfies_aig). Returns 1 when the circuit matches
 * truth on every cared row, 0 on mismatch, -1 on malformed gates/tables.
 * output_is_constant selects the constant form (constant_value 0/1). */
int cs_satisfies_aig(int n, const uint8_t *truth, const uint8_t *care,
                     size_t rows, const CsGate *gates, size_t gate_count,
                     int output_node, int output_inverted,
                     int output_is_constant, int constant_value);

#endif /* CSYNTH_CS_SYNTHESIS_H */
