#pragma once

#include "synsat.hpp"

#include <cstdint>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace synsat {

struct CubeLrupCertificate;

enum class AigStatus { Sat, Unsat, Unknown };
enum class CegarRowPolicy {
  SeededRandom = 0,
  FirstCounterexample = 1,
  Diverse = 2,
  InformationGain = 3
};
enum class CegarRefinement { Single = 0, Batch = 1, AllFailing = 2, Adaptive = 3 };
enum class SearchProfile { Standard = 0, Light = 1, Adaptive = 2 };
enum class ExactlyOnePolicy { Sequential = 0, Pairwise = 1, Hybrid = 2, Native = 3 };
enum class OperatorOrderPolicy { Native = 0, PercyAig = 1 };
enum class ClauseInsertionOrder {
  Original = 0,
  ShortFirst = 1,
  LongFirst = 2,
  Lexicographic = 3
};

struct AigGate {
  int truth_table = 0;
  int fanin0 = -1;
  int fanin1 = -1;
};

struct AigOptions {
  // SSV row refinement: begin with a small subset, then add counterexamples.
  bool cegar = true;
  int initial_rows = 4;
  std::uint64_t seed = 0;
  // Per-budget seed portfolio: N > 1 runs N copies of each budget's search
  // with different CEGAR row seeds in parallel; the first SAT/UNSAT wins.
  int portfolio_workers = 1;
  // Rotate CDCL restarts by worker; worker 0 keeps the caller’s policy.
  bool diversify_portfolio_restarts = false;
  // Per-budget cube split: N >= 1 solves one cube per fanin-pair combination
  // of the last cube_depth gates on N threads; UNSAT needs every cube UNSAT,
  // any SAT cube is a witness. 0 = off. -1 (default, auto) enables the split
  // for standard CEGAR without topology fence, trace or multi-worker
  // portfolio: 6 threads, or 16 for n=4 at budgets >=8; with LRUP, 8 threads
  // and only with retain_cube_lrup, whose kept cube-LRUP package is then the
  // certificate. Never more threads than the hardware reports. The default cube depth
  // remains 2.
  int cube_workers = -1;
  int cube_depth = 2;  // split on the fanin pairs of the last cube_depth gates
  bool cube_reuse = true;  // with CEGAR, one encoding per thread across its cubes
  // Split long-running cubes into the cubes one gate deeper (needs CEGAR and
  // cube_reuse; off for DRUP certificates), up to cube_split_levels gates
  // below cube_depth. A worker looking for work splits a running cube once it
  // has run cube_split_factor times the mean finished cube and at least
  // cube_split_min_seconds (0 factor: only once the queue is empty), and
  // otherwise, with nothing left to take, the longest-running cube.
  bool cube_splitting = true;
  int cube_split_levels = 1;
  double cube_split_factor = 0.0;
  double cube_split_min_seconds = 1.0;
  // After a cube's refutation, mark every untaken cube that its assumption
  // core also rules out (the core fixes fewer gates than the cube) as refuted;
  // under LRUP the refuting worker lists them, each weakened from the core.
  bool cube_core_skip = false;
  // Clause sharing between cube workers (CEGAR reuse; LRUP or no proof):
  // learned clauses of at most cube_share_size literals over the common
  // encoding's variables go to a pool, and each worker adds the others'
  // before its next cube. Under LRUP each part lists its imports, which the
  // flattened proof replaces by their derivations. 0 size disables.
  bool cube_share = false;
  int cube_share_size = 2;
  int cube_share_limit = 1 << 20;  // pool entries
  // Exchange during search as well as at cube boundaries. Uses adaptive
  // LBD filtering and raises the maximum shared width to at least eight.
  bool cube_share_live = false;
  // Cube runs at budgets of 9 gates or more whose split, core-skip and share
  // options are all at their basic values use cube_split_levels 3,
  // cube_split_factor 10, cube_core_skip and cube_share instead (0.94x on the
  // hard n=5 set). Smaller budgets keep the basic values. false: never.
  bool cube_hard_defaults = true;
  // Hand out base cubes in reverse index order. The cubes whose last gates read
  // the newest gates (high digits) are the slowest; reversed, they start first.
  // Off: on the hard n=5 set it halved ex3's tail but was 1.07x slower overall
  // (hard cubes then start without the rows and clauses of the easy ones).
  bool cube_hard_first = false;
  CegarRowPolicy cegar_row_policy = CegarRowPolicy::SeededRandom;
  // AllFailing by default since 2026-12-04. With truth-table operators and
  // symgroup, binary LRUP, single-threaded: on 32 NPN4 runs it was 2.11x
  // faster than the old defaults (geometric mean; 2.16x total time) and 2.02x
  // (1.81x) on 32 held-out runs, proofs 1.8-1.9x smaller. On 38 five-input
  // runs (NPN4 classes extended by x4) it was 1.04x (1.13x) over Single.
  CegarRefinement cegar_refinement = CegarRefinement::AllFailing;
  int cegar_batch_size = 4;
  // Optional explicit row order. The listed cared rows are inserted in this
  // order before heuristic counterexample selection continues.
  std::vector<int> cegar_replay_rows;
  // Allocate all cared-row simulation variables before the first SAT call;
  // unactivated row variables stay out of the decision heap until used.
  bool preallocate_simulation_variables = true;
  // Reuse valid target rows discovered at smaller budgets as seeds at larger
  // budgets. This changes only the initial abstraction, never the solution set.
  // Off by default: on 36 NPN4 classes (0.5-60 s, --cubes 0, 2026-12) it was
  // 0.85x geo-mean, 1.78x more total time, and slower on 19 of 36 (up to 10x);
  // seeding rows early mostly makes the smaller, UNSAT budgets harder.
  bool reuse_cegar_rows_across_budgets = false;
  ExactlyOnePolicy exactly_one = ExactlyOnePolicy::Sequential;
  int pairwise_threshold = 8;

  // These are minimum-search constraints. The public API searches increasing
  // budgets from a caller-supplied proved lower bound; it is not an exact-size
  // arbitrary-prefix synthesis API.
  bool all_steps_used = true;
  bool colex_fanins = true;
  bool operator_order = true;
  OperatorOrderPolicy operator_order_policy = OperatorOrderPolicy::Native;
  bool basic_no_reapplication = true;
  bool basic_and_absorption = true;
  bool basic_or_absorption = true;
  bool full_no_reapplication = false;
  // Minimum-search-only phase-aware reconvergence rewrites. Disabled by default.
  bool signed_reconvergence_no_reapplication = false;
  // Symmetric-input order (Percy's symvar): when swapping inputs i < j leaves
  // the specification unchanged, the first gate reading i comes no later than
  // the first gate reading j. Proved compatible with the default breaks above
  // (colex, operator order, all-steps-used, basic no-reapplication). Its
  // combination with other opt-in pruning is unproved.
  // 1 = on, 0 = off, -1 (default, auto) = on unless an opt-in pruning rule
  // outside that proof is enabled (see symmetry_options_proved_compatible).
  int symmetric_input_order = -1;
  // Signed-symmetry order: the symvar argument applied to every specification
  // symmetry tau(x)_i = x_{map[i]} xor s_i (input permutations with optional
  // input negations; n > 6 searches unsigned permutations only). Same proof
  // scope as symvar. 1 = on, 0 = off, -1 (default, auto) = on inside that scope.
  // Auto since 2026-12-04: with truth-table operators and all-failing CEGAR
  // refinement it was part of the measured 2.0x default (see cegar_refinement).
  int signed_symmetry_order = -1;
  int symmetry_limit = 64;  // at most this many symmetries, smallest support first

  // Reorders clauses only within a formula-construction batch. The emitted
  // CNF and proof input use the same order as the solver.
  ClauseInsertionOrder clause_insertion_order = ClauseInsertionOrder::Original;
  bool trace_cegar_cnf = false;

  InitialVariableOrder initial_variable_order = InitialVariableOrder::Creation;
  InitialPolarity initial_polarity = InitialPolarity::Positive;

  bool produce_proof = false;
  bool lrup_proof = false;  // Requires produce_proof.
  bool lrup_binary_proof = false;  // Binary LRUP output, for lrat_isa.
  // Return an UNSAT budget's LRUP refutation as AigBudgetResult::lrup_steps
  // instead of formatting lrup / lrup_binary in memory, so the caller can
  // stream it to a file. Single-solver and portfolio searches; not cubes.
  bool lrup_retain_steps = false;
  bool retain_cube_lrup = false;  // Keep the checked package for export.
  bool proof_timing = false;  // Measure hot proof-recording code.
  bool verify_worker_proofs = false;  // Check an UNSAT claim before accepting it from a worker.
  // Optional textual mathematical certificate. Minimum search checks it
  // against the target before relying on its floor.
  std::string math_certificate;
  bool synthesis_branching = false;
  bool clause_subsumption = false;
  bool binary_implication_simplification = false;
  ReducePolicy reduce_policy = ReducePolicy::Lbd;
  // Probing, vivification and subsumption (Solver::set_inprocessing), at the
  // start of solves and between search rounds without assumptions. Variable
  // elimination stays off: CEGAR rows add clauses over any variable.
  bool inprocess = false;
  std::uint64_t reduce_interval = 2000;
  // Learned-clause reduce schedule: +300 per reduce (0 = geometric x1.5); see
  // Solver::set_reduce_increment.
  std::uint64_t reduce_increment = 300;
  RestartPolicy restart_policy = RestartPolicy::Geometric;
  // Standard watched-literal blocker cache. On by default since 2026-12-04:
  // on 11 four-input functions x 3 seeds, single-threaded, it cut time per
  // conflict 1.51x (geometric mean; never slower) and total time 1.61x. It
  // also changes the search path, so single runs vary from 0.29x to 10x.
  bool blocking_literals = true;
  bool clause_minimization = true;
  // All-UIP shrinking of learned clauses (--shrink), after minimization and
  // bumping each block's UIP, as in Kissat/CaDiCaL. Off: with LRUP it measured
  // 1.07x geo / 1.24x total on 32 NPN4 classes x 2 seeds but 0.89x / 0.80x on
  // 31 held-out classes (0.72x on runs over 5 s), and 1.00x / 1.02x on 12 hard
  // n=4 refutations, with 3.5% more conflicts. Proofs stay valid (lrat_isa).
  bool clause_shrinking = false;
  // Encode operators by their three nonzero-row truth-table positions instead
  // of one-hot over four operators: the same circuits, encoded differently, so
  // inside the symvar/symgroup proof scope. 1 = on, 0 = off, -1 (default, auto)
  // = on except with --monotone, which needs the one-hot encoding. Auto since
  // 2026-12-04: on 32 NPN4 classes x 2 seeds with binary LRUP, single-threaded,
  // it alone was 1.54x faster (geometric mean) and 1.18x in total time, and
  // 2.01x / 2.08x on 32 held-out runs; proofs 1.5-1.7x smaller.
  int truth_table_operators = -1;
  // Monotone basis: AND and OR gates only, no free input or output negation
  // (the pequalnp desk's Monotone2 / RepSizeAtMost model for non-constant
  // functions; copies and constant gates never shrink a minimum circuit).
  // The cared function must extend to a monotone function.
  bool monotone = false;
  // Factor selector-controlled fanin muxes from shared gate-operator semantics.
  bool factored_mux = false;
  // Target-derived sound restrictions on the final gate and PI fanout.
  bool prune_output_canalization = false;
  bool first_gate_bounds = false;
  bool cofactor_reader_caps = false;
  // Use recursive restriction-complexity lower bounds in the cofactor reader
  // frontier inequality. This is stronger than support-only reader caps.
  bool residual_frontier = false;
  // Exhaustive small-function lookup and recursive gate-elimination bounds.
  bool complexity_bounds = false;
  // Generalize elimination to every cared opposite-output pair (up to six
  // remaining inputs). Also strengthens requested reader caps.
  bool fanout_elimination_bound = false;
  // Historical >=4-input solver verdicts are NOT proof checked. Explicit opt-in.
  bool trust_archived_bounds = false;
  // Encode constant propagation under tight cofactors, and sole-reader rules.
  bool recursive_gate_elimination = false;
  int elimination_max_slack = 2;
  bool single_reader_constraints = false;
  int max_reader_subset_size = 1;
  bool essential_input_coverage = false;
  bool signed_path_constraints = false;
  // Reuse the sequential fanin selector prefixes to encode colex order.
  bool prefix_colex = false;
  // Independent topology fences can be solved by a small worker pool.
  int topology_workers = 1;
  // Skip fences violating higher-level fanin-slot capacity.
  bool filter_impossible_fences = false;
  // Optional witness-only pre-search, capped by candidate count.
  bool constructive = false;
  bool recursive_constructive = false;
  std::uint64_t constructive_attempts = 50000;
  int constructive_extra_gates = 2;
  std::string witness_cache;
  SearchProfile search_profile = SearchProfile::Standard;
  std::uint64_t light_conflicts = 10000;
  // Internal per-budget cumulative limit across incremental SAT calls.
  std::uint64_t conflict_budget = 0;
};

struct AigBudgetResult {
  AigStatus status = AigStatus::Unknown;
  int budget = -1;
  int rows_added = 0;
  int rows_reused = 0;
  int variables = 0;
  int clauses = 0;
  int first_gate_choices_excluded = 0;
  double first_gate_bounds_seconds = 0.0;
  Stats stats;
  std::vector<AigGate> gates;
  int output_node = -1;
  bool output_inverted = false;
  std::vector<std::vector<int>> cnf;
  int cegar_base_clause_count = 0;
  int cegar_base_variables = 0;
  // Cared assignment rows included in this budget's formula, in insertion order.
  std::vector<int> cegar_rows;
  // After each CEGAR row insertion, these give the cumulative clause count
  // and variable count, allowing exact round CNFs to be reconstructed.
  std::vector<std::size_t> cegar_clause_offsets;
  std::vector<int> cegar_round_variables;
  bool native_cardinality_used = false;
  // Rows generated from full-table candidate mismatches; these are the safe
  // selective candidates carried to a larger gate budget.
  std::vector<int> counterexample_rows;
  std::string drup;
  std::string lrup;
  std::string lrup_binary;
  // Set instead of lrup / lrup_binary under lrup_retain_steps. Proof additions
  // are numbered after the cnf.size() input clauses.
  std::shared_ptr<const LrupLog> lrup_steps;
  int worker_certificates_checked = 0;
  double proof_check_seconds = -1.0;  // Set when a worker checked the returned artifact.
  double worker_check_sum_seconds = 0.0;  // Sum of elapsed check times across workers.
  double worker_check_max_seconds = 0.0;  // Largest per-worker sum.
  double cube_coverage_check_seconds = 0.0;
  double cube_assembly_seconds = 0.0;
  double proof_format_seconds = 0.0;
  std::size_t covered_cubes = 0;
  // Cube split load balance: summed and longest single-cube solve time, and
  // the wall time from handing out the last cube to the last worker finishing.
  int cubes_solved = 0;
  double cube_solve_sum_seconds = 0.0;
  double cube_solve_max_seconds = 0.0;
  double cube_tail_seconds = 0.0;
  int cube_splits = 0;      // prefixes split into sub-cubes once the queue was empty
  int cube_core_skips = 0;  // queued cubes ruled out by another cube's core
  int cube_shared_clauses = 0;  // clauses entered into the sharing pool
  int cube_sub_exclusions = 0;  // refuted depth-(d + 1) sub-cubes (listed in the LRUP package)
  std::shared_ptr<const CubeLrupCertificate> cube_lrup;
  bool light_attempted = false;
  bool light_fallback = false;
  double light_seconds = 0.0;
  std::uint64_t light_conflicts = 0;
  std::string method = "sat";
  // Non-empty when this record came from one member of a topology-fence family.
  std::vector<int> topology_fence;
  // Applied symmetry scope for this budget, recorded by the encoder that
  // built the CNF (ground truth, including portfolio/cube workers and
  // topology fences). The *_applied flags mean the order was enabled in
  // the encoding; symmetry_options_proved_compatible is the options-only
  // predicate above (topology fences are outside the proof regardless).
  bool symmetric_input_order_applied = false;
  bool signed_symmetry_order_applied = false;
  bool symmetry_options_proved_compatible = false;
};

struct AigBudgetSummary {
  AigStatus status = AigStatus::Unknown;
  int budget = -1;
  int rows_added = 0;
  int rows_reused = 0;
  int variables = 0;
  int clauses = 0;
  double seconds = 0.0;
  Stats stats;
  int topology_fences_attempted = 0;
  int topology_workers_used = 0;
};

struct AigMinimumResult {
  AigStatus status = AigStatus::Unknown;
  int steps = -1;
  bool output_is_constant = false;
  int constant_value = 0;
  int output_node = -1;
  bool output_inverted = false;
  std::vector<AigGate> gates;
  std::vector<AigBudgetSummary> budgets;
  int mathematical_lower_bound = 0;
  int certified_math_lower_bound = 0;
  bool archived_bounds_enabled = false;
  std::uint64_t constructive_attempts = 0;
  double constructive_seconds = 0.0;
  int constructive_upper_bound = -1;
  std::string constructive_method;
  std::string witness_method = "sat";
  std::vector<int> topology_fence;
};

using AigBudgetCallback = std::function<void(const AigBudgetResult&, double)>;

// Truth and care are row-indexed vectors of length 2^n. Assignment row t sets
// input i to bit i of t. Care entries of zero are unconstrained.
AigBudgetResult solve_aig_minimum_budget(
    int n, const std::vector<std::uint8_t>& truth,
    const std::vector<std::uint8_t>& care, int budget,
    const AigOptions& options = {});

// True when the option combination is inside the proved symvar/symgroup
// scope: native operator order, the default breaks, and none of the opt-in
// pruning rules the proof does not cover (including signed-reconvergence
// no-reapplication). Single definition shared by the search and the CLI.
bool symmetry_options_proved_compatible(const AigOptions& options);

// Synthesis trust tiers (analogue of the solver's trust_tier; see
// docs/man/synsat.1, docs/man/synsat_synth.1, and the "Trust tiers
// (library callers)" section of docs/LIBRARY_API.md). The tier names
// what the reported claim rests on:
//   ProofBacked       - recorded certificates back the claim: proof mode
//                       (produce_proof: DRUP/LRUP budget refutations, checked
//                       when --check-proofs is on), a checked mathematical
//                       certificate floor, or a SAT budget witness whose
//                       gates were simulation-checked against the cared rows.
//   BoundConditional  - the floor rests on --trust-archived-bounds:
//                       historical >=4-input solver verdicts that are NOT
//                       proof checked. In proof mode the archived floor is
//                       bypassed (only the certified floor skips budgets),
//                       so proof mode reports ProofBacked instead.
//   SearchConditional - plain minimum search / unchecked structural bounds:
//                       rests on solver UNSAT budgets (no certificates) and
//                       on --start, which must be a proved lower bound.
//   Unknown           - undecided.
enum class SynthTrustTier { ProofBacked, BoundConditional, SearchConditional, Unknown };

const char* synth_trust_tier_name(SynthTrustTier tier);

// Tier for one searched budget. A SAT budget's gates are simulation-checked
// before the verdict is accepted; an UNSAT budget is proof-backed only in
// proof mode.
SynthTrustTier synth_budget_trust_tier(AigStatus status, bool proof_recorded);

// Tier for a minimum-search verdict (SAT steps / UNSAT_WITHIN_RANGE).
SynthTrustTier synth_minimum_trust_tier(AigStatus status, bool proof_recorded,
                                        bool trust_archived_bounds);

// Tier for a standalone lower-bound claim (--bound-only, constructive-gate
// floors): proof-backed only for a checked mathematical certificate.
SynthTrustTier synth_bound_trust_tier(bool certified_math_bound,
                                      bool trust_archived_bounds);

// Applied symmetry scope for an option combination. Mirrors the encoder:
// forced orders (== 1) apply even outside the proved scope; auto orders
// (-1) apply only inside it, and topology-fence encodes are outside it.
struct SynthSymmetryScope {
  bool symmetric_input_order_applied = false;
  bool signed_symmetry_order_applied = false;
  bool options_proved_compatible = false;
  bool topology_fence = false;
};

SynthSymmetryScope synth_symmetry_scope(const AigOptions& options,
                                        bool topology_fence = false);

// "off" (neither order applied), "proved-compatible" (applied orders are
// inside the proved scope), or "unproved" (an applied order rests on a
// combination the symvar proof does not cover).
const char* synth_symmetry_scope_name(const SynthSymmetryScope& scope);

// Search increasing gate budgets from start, which must be a sound lower bound
// for nontrivial functions. Constants and literals are detected directly at
// budget zero. Minimum-search constraints are enabled only in this interface.
AigMinimumResult minimum_aig(
    int n, const std::vector<std::uint8_t>& truth,
    const std::vector<std::uint8_t>& care, int start, int max_budget,
    const AigOptions& options = {},
    const AigBudgetCallback& on_budget = {});

// Minimum search decomposed into exhaustive single-output topology fences.
// Each fence fixes gate counts by depth; all fences for every tested budget
// are explored, so this is complete for the same minimum AIG problem.
AigMinimumResult minimum_aig_topology_fences(
    int n, const std::vector<std::uint8_t>& truth,
    const std::vector<std::uint8_t>& care, int start, int max_budget,
    const AigOptions& options = {},
    const AigBudgetCallback& on_fence = {});

std::vector<std::uint8_t> evaluate_aig(
    int n, const std::vector<AigGate>& gates, int output_node,
    bool output_inverted);

bool satisfies_aig(
    int n, const std::vector<std::uint8_t>& truth,
    const std::vector<std::uint8_t>& care, const std::vector<AigGate>& gates,
    int output_node, bool output_inverted);

const char* aig_status_name(AigStatus status);

} // namespace synsat
