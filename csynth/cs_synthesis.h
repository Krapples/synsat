/* cs_synthesis.h - single-thread single-output synthesis search (SYN-2A,
 * plan Phase 7 non-proof subset; SYN-3 adds the Phase 7 proof-mode
 * remainder + Phase 12 proof wiring for the single-thread path): C port
 * of the baseline parts of synthesis/synthesis.cpp +
 * synthesis/synthesis.hpp (SsvAigEncoding encoder core, CEGAR loop,
 * solve_budget dispatch, minimum_aig budget loop).
 *
 * Solver-API subset consumed from cfull (Phase 2a + Phase 5 proof
 * recording): cf_new/cf_free, cf_configure (CfOptions),
 * cf_set_synthesis_branching, cf_set_variable_scope,
 * cf_set_variable_active, cf_ensure_variable, cf_add_clause,
 * cf_solve_with_assumptions (empty assumptions, plus the
 * circuit-guided trial assumptions below),
 * cf_set_limits, cf_model, cf_clear_interrupt-free path,
 * cf_enable_lrup / cf_set_proof_enabled / cf_set_proof_timing (Phase 5,
 * before any clause), cf_set_decision_census / cf_set_sob_arm /
 * cf_mark_sob_extra_structural / cf_stats_snapshot (Phase 12 census;
 * env-gated per encoder, synthesis.cpp:440-466,488),
 * cf_write_drup / cf_write_lrup /
 * cf_write_lrup_binary (non-retained formatting), and
 * cf_take_lrup_refutation (retained-steps streaming; the log is the
 * chunked CfLrupLog, handed to the caller in the budget result), plus
 * the public CfSolver fields variable_count / input_clause_count /
 * stats / initial_order (cf_configure has no initial-order setter; the
 * field is set before any variable is created, mirroring the C++
 * setter order). Proof checking is NOT done here: like the C++ CLI, the
 * caller checks the emitted proof artifacts (cfcert checkers) and owns
 * the proof_checked JSON fields.
 *
 * Explicitly NOT in this slice (each refused with a clean error at the CLI
 * or library entry, never silently ignored or faked):
 *   - cube proof packages (--cube-lrup with a positive cube count,
 *     --check-joined-drup): Phase 11 (--cube-lrup without cubes and
 *     --check-joined-drup are refused with the C++ messages);
 *   - parallel search: explicit --cubes > 0 is implemented (Phase 11
 *     synth slice, static partition: one cube per fanin-pair combination
 *     of the last cube_depth gates, one reused encoding per worker
 *     thread, non-proof modes only - proof output or a CEGAR CNF trace
 *     with cubes > 0 is refused; cube proof packages are Phase 11b).
 *     --portfolio > 1, topology fences and --auto Levin stay refused;
 *     --cubes auto (-1) still runs the single-thread path, which is
 *     verdict-equivalent for non-proof search (the cube split only
 *     partitions the same encoding);
 *   - multi-output (--multi-output and friends): Phase 8;
 *   - encoder zoo flags beyond the baseline and batches 1/2a/2b:
 *     none remain refused in that set. Batch 1 (reader
 *     caps/residual frontier, recursive elimination, single-reader,
 *     essential-input, signed-paths, plus
 *     --elimination-max-slack/--reader-subsets), batch 2a
 *     (canalization pruning, full/signed-reconvergence noreapply -
 *     minimum-search only, prefix-colex, factored-mux) and batch 2b
 *     (non-original clause order, dynamic simulation variables,
 *     CEGAR replay rows, reuse-cegar-rows across budgets,
 *     light/adaptive search profiles with --light-conflicts, and the
 *     --monotone full (AND/OR) basis) are implemented in the encoder
 *     below;
 *   - --cardinality native: cfull has no native at-most-one constraint
 *     yet, so this is refused rather than silently falling back to
 *     pairwise (which would change encoding identity and JSON fields);
 *   - --inprocess: cfull has no inprocessing lanes yet (Phase 9);
 *   - census/SOB env knobs (SYNSAT_DECISION_CENSUS, SYNSAT_CENSUS_EVAL_LIMIT,
 *     SYNSAT_CENSUS_EVAL_STRIDE, SYNSAT_SOB_ARM arms 0..3): implemented
 *     (Phase 12 census slice; synthesis.cpp:440-466). The sd0-star/ge-star
 *     JSON blocks are emitted by cs_main iff the census ran / a GE detector
 *     recorded work, exactly as synthesis_cli.cpp gates them; with the
 *     knobs unset both blocks are omitted and search is bit-identical;
 *   - --auto Levin interleaving: deferred (SYN-12A evidence in the slice
 *     report - candidate caps derive from measured wall time of threaded
 *     cube/portfolio slices, so the schedule is not thread-independent);
 *     the CLI keeps its exact refusal.
 *
 * Math-certificate integration (SYN-12A): CsSearchOptions.math_certificate
 * mirrors AigOptions.math_certificate; cs_minimum_aig checks it against
 * the packed target before the zero-gate shortcuts (synthesis.cpp:3682)
 * and the certified floor then skips budgets exactly as in C++. The CLI
 * obtains the text via cs_get_math_certificate (--math-certificate-db)
 * or cs_format_math_certificate (--math-certificate) and, as in C++,
 * sets produce_proof + check_proofs when either flag is present. The
 * certified first-gate floors helper (cs_certified_first_gate_floors in
 * cs_math_store) is consumed internally by --first-gate-bounds, exactly
 * where the C++ encoder uses it.
 *
 * CEGAR shuffling uses cf_mt64 (the MT19937-64 draw sequence is identical
 * to std::mt19937_64) with Fisher-Yates. std::shuffle's algorithm is
 * implementation-defined, so shuffled row order may differ from the C++
 * tool when a shuffle path is taken; verdicts are unaffected (every row
 * added is still an exact cared row) and the --no-cegar golden encoding
 * involves no shuffle at all.
 *
 * Circuit-guided assumptions (Astra B3, Level B): in the sequential
 * exact-encoding path only (!cegar, full care, uncapped, non-proof,
 * native/non-monotone/colex encoding, budget <= 15 - the full
 * engagement list is on enc_guide_assumptions in cs_synthesis.c), a
 * candidate circuit - an exclusive sum of disjoint degree-1/2
 * monomials simulated against the target before use - is proposed as
 * temporary SAT assumptions over the UNALTERED budget CNF, and the
 * ordinary model decode + per-row simulation decides. No clause is
 * added, removed or reordered, so CNF bytes/hashes and
 * variable/clause counts are unchanged (the k9 trace hash and k8
 * counts still pin), verdicts and the optimal budget (steps) are
 * unchanged, and a conditional UNSAT under assumptions reruns the
 * unrestricted solve - an assumption conflict can never become a
 * budget UNSAT, and the assumption core is not used for pruning.
 * Divergence (Level B, engaged runs only): solver search stats
 * (conflicts/decisions/propagations and the rest of CfStats) and the
 * identity of the valid SAT witness may differ from the sequential
 * search and from the C++ tool; both witnesses simulate correctly at
 * the same optimal budget. Where the guide declines, search -
 * stats included - is identical to the pre-guide sequential path.
 * No JSON fields are added for this; the divergence is carried by
 * the stats values themselves.
 */
#ifndef CSYNTH_CS_SYNTHESIS_H
#define CSYNTH_CS_SYNTHESIS_H

#include "cs_synth.h"
#include "cf_stats.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h> /* FILE* for the retained-LRUP writers */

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
  CS_SEARCH_PROFILE_LIGHT = 1,
  CS_SEARCH_PROFILE_ADAPTIVE = 2
};
enum {
  CS_CLAUSE_ORDER_ORIGINAL = 0,
  CS_CLAUSE_ORDER_SHORT_FIRST = 1,
  CS_CLAUSE_ORDER_LONG_FIRST = 2,
  CS_CLAUSE_ORDER_LEXICOGRAPHIC = 3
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
 * (auto): -1 and 0 run the single-thread path; >= 1 runs the explicit
 * static cube split (workers clamped to the hardware thread count,
 * non-proof search only - see the file header). */
typedef struct {
  CsOptions base;
  int cegar;
  int initial_rows;
  uint64_t seed;
  int cegar_row_policy;
  int cegar_refinement;
  int cegar_batch_size;
  /* Batch-2b CEGAR row controls (AigOptions cegar_replay_rows /
   * reuse_cegar_rows_across_budgets). Replay rows are borrowed for the
   * duration of a call (may be NULL when the count is 0). */
  const int *cegar_replay_rows;
  size_t cegar_replay_count;
  int reuse_cegar_rows_across_budgets;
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
  uint64_t light_conflicts; /* AigOptions light_conflicts (default 10000) */
  int portfolio_workers;
  int cube_workers;
  /* Cube split depth in gates (AigOptions cube_depth, default 2): the
   * fanin pairs of the last cube_depth gates form the cube product.
   * Values < 1 are raised to 1 (upstream std::max(1, cube_depth)); the
   * solver lowers the depth until the product fits 2^18 cubes. */
  int cube_depth;
  /* Proof modes (AigOptions produce_proof/lrup_proof/lrup_binary_proof/
   * lrup_retain_steps/proof_timing). lrup_retain_steps returns an UNSAT
   * budget's LRUP refutation as retained steps (result->lrup_steps)
   * instead of formatting lrup/lrup_binary in memory, so the caller can
   * stream it to a file per budget (the CLI sets it for the single
   * solver, mirroring synthesis_cli.cpp). */
  int produce_proof;
  int lrup_proof;
  int lrup_binary_proof;
  int lrup_retain_steps;
  int proof_timing;
  /* Phase 8 batch-2a zoo switches (factored_mux, prefix_colex),
   * consumed by the encoder. */
  int factored_mux;
  int prefix_colex;
  int clause_insertion_order;
  /* Batch-1 zoo tuning (AigOptions elimination_max_slack = 2,
   * max_reader_subset_size = 1). The on/off switches live in base
   * (CsOptions: cofactor_reader_caps, residual_frontier,
   * recursive_gate_elimination, single_reader_constraints,
   * essential_input_coverage, signed_path_constraints). */
  int elimination_max_slack;
  int max_reader_subset_size;
  /* Checked math certificate text (AigOptions.math_certificate): borrowed
   * for the call, may be NULL or "". Consumed only by cs_minimum_aig,
   * which verifies it against the packed target (cf_math) and records
   * the certified floor; the single-budget entry ignores it exactly as
   * C++ solve_aig_minimum_budget does. */
  const char *math_certificate;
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
  /* Adaptive-profile attempt fields (AigBudgetResult light_*): set only
   * when search_profile == Adaptive ran through solve_profile. */
  int light_attempted;
  int light_fallback;
  double light_seconds;
  uint64_t light_conflicts;
  /* Cube-split fields (AigBudgetResult names): set only when the budget
   * ran the explicit cube split (cube_workers > 0); cubes_solved counts
   * finished cube runs merged before termination (exact - the full cube
   * product - on UNSAT budgets; schedule-dependent on SAT budgets,
   * where it also depends on how many in-flight cubes finish before
   * the interrupt lands). cube_splits / cube_sub_exclusions /
   * cube_core_skips / cube_shared_clauses are always 0 in v1 (no
   * adaptive splitting, core-skip or clause sharing). */
  int cubes_solved;
  double cube_solve_sum_seconds;
  double cube_solve_max_seconds;
  double cube_tail_seconds;
  int cube_splits;
  int cube_sub_exclusions;
  int cube_core_skips;
  int cube_shared_clauses;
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
  /* Proof artifacts (only populated in proof modes; cnf above is then
   * also populated, as in AigBudgetResult). drup is the formatted DRUP
   * text (empty unless the budget is UNSAT). lrup/lrup_binary are the
   * formatted non-retained LRUP texts. lrup_steps is an owned
   * CfLrupLog* (cfcert/cf_lrup_log.h, kept opaque here) when
   * lrup_retain_steps took the refutation; proof additions are numbered
   * after cnf_count input clauses. proof_format_seconds is the encoder
   * formatting time, set only when proof_timing && produce_proof &&
   * status == UNSAT (0 otherwise), mirroring synthesis.cpp. */
  char *drup;
  size_t drup_len;
  char *lrup;
  size_t lrup_len;
  char *lrup_binary;
  size_t lrup_binary_len;
  void *lrup_steps;
  double proof_format_seconds;
} CsBudgetResult;

/* Stream a retained LRUP refutation (result->lrup_steps) to out in the
 * standalone text (absolute-ID) or binary (absolute-ID, the
 * write_lrup_binary_steps framing) form, mirroring the C++ CLI writers.
 * Returns 0 on success, -1 with a message in err[0..err_cap). */
int cs_budget_lrup_write_text(const CsBudgetResult *result, FILE *out,
                              char *err, size_t err_cap);
int cs_budget_lrup_write_binary(const CsBudgetResult *result, FILE *out,
                                char *err, size_t err_cap);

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
  /* Cube-split fields copied from the budget result (0 on the
   * sequential path). */
  int cubes_solved;
  double cube_solve_sum_seconds;
  double cube_solve_max_seconds;
  double cube_tail_seconds;
} CsBudgetSummary;

/* Minimum-search result (AigMinimumResult subset). Owned by the caller;
 * release with cs_minimum_result_clear. certified_math_lower_bound is
 * the checked floor from options.math_certificate (0 when none was
 * supplied, SYN-12A). */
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

/* Trust tiers (synth_budget_trust_tier / synth_minimum_trust_tier):
 * SAT is proof-backed by simulation check; UNSAT is proof-backed only
 * when proof recording is on (produce_proof); the minimum tier is
 * bound-conditional only for --trust-archived-bounds without proof
 * recording (in proof mode only the certified floor skips budgets). */
int cs_search_budget_trust_tier(int status, int produce_proof);
int cs_search_minimum_trust_tier(int status, int produce_proof,
                                 int trust_archived_bounds);

/* Simulation check (satisfies_aig). Returns 1 when the circuit matches
 * truth on every cared row, 0 on mismatch, -1 on malformed gates/tables.
 * output_is_constant selects the constant form (constant_value 0/1). */
int cs_satisfies_aig(int n, const uint8_t *truth, const uint8_t *care,
                     size_t rows, const CsGate *gates, size_t gate_count,
                     int output_node, int output_inverted,
                     int output_is_constant, int constant_value);

#endif /* CSYNTH_CS_SYNTHESIS_H */
