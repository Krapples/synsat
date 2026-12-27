#pragma once

#include "lrup_proof.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <iosfwd>
#include <random>
#include <span>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

/* Forward declaration of the C17 core's solver view (complete type in
 * cport/propagate.h). Declared here so the private trampoline
 * signatures below name the exact C type - no void* punning, no
 * function-pointer casts at the call boundary. */
struct CpSolver;

namespace synsat {

enum class Result : int { Unknown = 0, Sat = 10, Unsat = 20 };
// Cadical: CaDiCaL's reduce. Reasons in conflict analysis mark their clause
// used (and recompute its glue); a reduce keeps used clauses of glue <= 2 and
// clauses of glue <= 6 used since the last reduce, then deletes 75% of the rest
// by glue and size. Reduces come every 25 * sqrt(conflicts) conflicts,
// starting at 300; it ignores set_reduce_interval / set_reduce_increment.
// Kissat: the same used marks and protection, but Kissat's schedule: reduce
// every 1000 * sqrt(reductions) conflicts and delete 90% - 40% / log10(r + 9)
// of the candidates (50% at first, about 70% after 100 reductions). It keeps a
// smaller database, which shortens watch lists on formulas with few variables.
enum class ReducePolicy : int { Lbd = 0, Size = 1, Scope = 2, TieredLbd = 3, Cadical = 4, Kissat = 5 };
enum class RestartPolicy : int { Geometric = 0, Luby = 1, DynamicLbd = 2 };
// Vsids: activity heap. Vmtf: CaDiCaL's focused mode - a variable-move-to-
// front queue bumped in stamp order, glue-average restarts and trail reuse
// (the restart policy is then ignored).
enum class DecisionHeuristic : int { Vsids = 0, Vmtf = 1 };
enum class VariableReorder { Off, RootUnits, Trail };
enum class InitialVariableOrder : int {
  Creation = 0,
  ReverseCreation = 1,
  RolePriority = 2
};
enum class InitialPolarity : int { Positive = 0, Negative = 1 };

// Variable roles are optional hints supplied by the exact-synthesis encoder.
// Unknown variables remain ordinary SAT variables and are solved correctly.
enum class VarRole : int {
  Unknown = 0,
  GateOperation = 1,
  FaninSelector = 2,
  TruthValue = 3,
  GateArgument = 4,
  ReadOrUse = 5,
  Auxiliary = 6
};

struct VariableScope {
  VarRole role = VarRole::Unknown;
  int gate = -1;
  int row = -1;
};

struct DrupStep {
  std::vector<int> literals;
  bool deletion = false;
};

struct Stats {
  std::uint64_t conflicts = 0;
  std::uint64_t decisions = 0;
  std::uint64_t propagations = 0;
  std::uint64_t restarts = 0;
  std::uint64_t reused_levels = 0;  // decision levels kept by trail reuse
  std::uint64_t learned = 0;
  std::uint64_t deleted = 0;
  std::uint64_t reason_uses = 0;
  std::uint64_t watcher_blocker_hits = 0;
  std::uint64_t watcher_visits = 0;
  std::uint64_t watcher_clause_fetches = 0;
  std::uint64_t watcher_stale_entries = 0;
  std::uint64_t watcher_relocations = 0;
  std::uint64_t binary_visits = 0;
  std::uint64_t binary_propagations = 0;
  std::uint64_t binary_conflicts = 0;
  std::uint64_t learned_literals_before_minimization = 0;
  std::uint64_t learned_literals_removed = 0;
  std::uint64_t dwarf_scans = 0;  // pops + dependency literals charged to minimization
  std::uint64_t learned_literals_shrunk = 0;  // removed by all-UIP shrinking
  std::uint64_t garbage_collections = 0;
  std::uint64_t clauses_relocated = 0;
  std::uint64_t watcher_clause_remaps = 0;
  std::uint64_t binary_clause_remaps = 0;
  std::uint64_t native_cardinality_propagations = 0;
  std::uint64_t native_cardinality_conflicts = 0;
  std::uint64_t long_clause_literal_scans = 0;
  std::uint64_t learned_lbd_updates = 0;
  std::uint64_t subsumed_clauses = 0;
  std::uint64_t exported_clauses = 0;
  std::uint64_t imported_clauses = 0;
  std::uint64_t binary_clauses_simplified = 0;
  // Inprocessing (set_inprocessing).
  std::uint64_t inprocess_rounds = 0;
  std::uint64_t inprocess_propagations = 0;  // propagations spent probing/vivifying
  std::uint64_t root_simplified_clauses = 0;
  std::uint64_t probes = 0;
  std::uint64_t failed_literals = 0;
  std::uint64_t vivify_checks = 0;
  std::uint64_t vivified_clauses = 0;
  std::uint64_t vivified_literals = 0;
  std::uint64_t inprocess_subsumed = 0;
  std::uint64_t strengthened_clauses = 0;
  std::uint64_t eliminated_variables = 0;
  std::uint64_t resolvents = 0;
  std::uint64_t gates = 0;
  std::uint64_t substituted_variables = 0;
  // W22-A per-technique budget accounting (cheap counters, no clocks).
  std::uint64_t subsume_steps = 0;
  std::uint64_t eliminate_steps = 0;
  std::uint64_t gate_detection_steps = 0;
  std::uint64_t root_simplify_calls = 0;
  std::uint64_t root_simplify_scans = 0;  // calls that actually scanned (not gated out)
  std::uint64_t root_simplify_literals = 0;
  std::uint64_t slice_scan_steps = 0;  // CSR builds/scans charged for slice accounting (P2)
  std::uint64_t search_ns = 0;
  std::uint64_t proof_record_ns = 0;
  // Mode switching (set_mode_switching).
  std::uint64_t mode_switches = 0;
  std::uint64_t stable_conflicts = 0;  // conflicts while in stable mode
  std::uint64_t rephases = 0;
  // Periodic seeded cold restarts that forgot branching order (see
  // set_cold_restart_interval). add_stats below sums it like every
  // other field; bump kStatsFieldCount when adding fields.
  std::uint64_t cold_restarts = 0;
  // Stall-triggered inprocessing triggers (see set_stall_inprocess):
  // times the stall sampler brought next_inprocess_at_ forward.
  std::uint64_t stall_triggers = 0;
  // Conflicts searched with the VMTF queue while mode switching is on.
  // For a VMTF-focused variant this equals conflicts - stable_conflicts;
  // a lane that loses VMTF at a mode switch shows only its first phase.
  std::uint64_t focused_vmtf_conflicts = 0;
  // Kissat-style rephase walking (set_rephase_kissat): flips spent by W
  // slots and W slots that strictly improved the saved assignment.
  std::uint64_t walk_flips = 0;
  std::uint64_t walk_improved = 0;
  // Diagnostics (append-last; scratch instrumentation): per-mode segment
  // time/conflicts/propagations, flushed only at mode switches and at
  // solve() exit (steady_clock reads at those boundaries only). Focused =
  // not stable_ at flush time (all search when mode switching is off).
  // mode_stable_conflicts is segment-attributed and may differ from
  // stable_conflicts above by root conflicts / solve-boundary effects.
  std::uint64_t focused_mode_ns = 0;
  std::uint64_t stable_mode_ns = 0;
  std::uint64_t focused_mode_conflicts = 0;
  std::uint64_t stable_mode_conflicts = 0;
  std::uint64_t focused_mode_propagations = 0;
  std::uint64_t stable_mode_propagations = 0;
  // Diagnostics: decision excursions in the main search loop. An excursion
  // is the interval after a search decision until the next search decision
  // (or solve() exit). clean = 0 conflicts in it, sc = exactly 1, mc = >=2.
  // sc_learned/mc_learned classify each learned clause at conflict time by
  // the excursion conflict count including that conflict (1 -> sc class,
  // >=2 -> mc class), so an excursion later finalized mc contributes its
  // first learned clause to sc_learned. Conflicts with no pending search
  // decision (assumption-only prefixes) are in neither learned class.
  std::uint64_t sc_decisions = 0;
  std::uint64_t mc_decisions = 0;
  std::uint64_t clean_decisions = 0;
  std::uint64_t sc_learned = 0;
  std::uint64_t mc_learned = 0;
  std::uint64_t sc_learned_lbd_sum = 0;
  std::uint64_t mc_learned_lbd_sum = 0;
  // SD0 counters (construct3 round2-04 s2; appended last). Populated only
  // while the decision census is on (set_decision_census); census-off runs
  // leave every sd0_* field at zero and writers omit the sd0 block (0 is
  // never read as a measurement). Role classes per census definitions:
  // struct = GateOperation/FaninSelector, sim = TruthValue or GateArgument
  // with row >= 0, other = everything else. Splits are never OR-combined.
  // Tier 1 (hook: learned-clause attach in search(), post-minimisation,
  // classified by asserting-literal role):
  std::uint64_t sd0_learned_n_struct = 0;
  std::uint64_t sd0_learned_n_sim = 0;
  std::uint64_t sd0_learned_n_other = 0;
  std::uint64_t sd0_lbd_sum_struct = 0;
  std::uint64_t sd0_lbd_sum_sim = 0;
  std::uint64_t sd0_lbd_sum_other = 0;
  std::uint64_t sd0_lbd_le6_n_struct = 0;
  std::uint64_t sd0_lbd_le6_n_sim = 0;
  std::uint64_t sd0_lbd_le6_n_other = 0;
  std::uint64_t sd0_size_sum_struct = 0;
  std::uint64_t sd0_size_sum_sim = 0;
  std::uint64_t sd0_size_sum_other = 0;
  // Tier 2 controls: full-trail / original-conflict-clause role counts at
  // each analyze() entry, and backtrack-level sums at attach (asserting
  // role). Margin histogram over sampled sim decisions (census stride):
  // r = branching_score(picked sim) / best unassigned structural score,
  // buckets [0,1) [1,1.429) [1.429,2.5) [2.5,10) [10,inf).
  std::uint64_t sd0_trail_n_struct = 0;
  std::uint64_t sd0_trail_n_sim = 0;
  std::uint64_t sd0_trail_n_other = 0;
  std::uint64_t sd0_conf_n_struct = 0;
  std::uint64_t sd0_conf_n_sim = 0;
  std::uint64_t sd0_conf_n_other = 0;
  std::uint64_t sd0_btlevel_sum_struct = 0;
  std::uint64_t sd0_btlevel_sum_sim = 0;
  std::uint64_t sd0_btlevel_sum_other = 0;
  std::uint64_t sd0_margin_n = 0;
  std::uint64_t sd0_margin_hist0 = 0;
  std::uint64_t sd0_margin_hist1 = 0;
  std::uint64_t sd0_margin_hist2 = 0;
  std::uint64_t sd0_margin_hist3 = 0;
  std::uint64_t sd0_margin_hist4 = 0;
  // Latches set on the stats() copy (see Solver::stats): learned-role sum
  // differs from learned, resp. sim decisions > 0 at stride 1 with no
  // margin sample. Additive like every field (counts of merged solves
  // whose copy fired).
  std::uint64_t sd0_anomaly_learned_mismatch = 0;
  std::uint64_t sd0_anomaly_margin_zero = 0;
  // Presence flag (writer gate; not a measured counter): set to 1 by
  // set_decision_census(true), summed by add_stats.
  std::uint64_t sd0_census_enabled = 0;
  // GE detector/elimination work counters (construct3 round2-05 s2;
  // appended last). Populated from XorGaussResult at xor-gauss call
  // sites; zero when no GF(2) detector ran on this path (writers gate
  // the ge block on any counter being nonzero). Rows/entries/wordops
  // count elimination work in xor_gauss.cpp (pivot scans, XOR updates,
  // zero checks); visits promote the prim/window detector budgets.
  std::uint64_t ge_rows_touched = 0;
  std::uint64_t ge_row_entries_scanned = 0;
  std::uint64_t ge_wordops = 0;
  std::uint64_t ge_det_visits_prim = 0;
  std::uint64_t ge_det_visits_win = 0;
  std::uint64_t ge_abstain_cap_visits_prim = 0;
  std::uint64_t ge_abstain_cap_visits_win = 0;
  std::uint64_t ge_abstain_matrix_cap = 0;
  // Per-phase timers (appended last; profile-out/phase-timers-design.md
  // SS2-SS3). Populated only while phase timing is on
  // (set_phase_timing(true), default off: no clock reads, search
  // bit-identical); timer values are never read by search.
  // garbage_collect_ns is a subset of reduce_database_ns on the reduce
  // path (reduce -> maybe_garbage_collect -> garbage_collect) and the
  // two must never be summed; reduce_database_ns excludes
  // proof_record_ns. phase_timing_enabled is a presence latch (not a
  // measurement): set to 1 by the setter so writers can distinguish
  // timing-off (keys absent) from phase-absent (keys present, value 0).
  std::uint64_t propagate_ns = 0;
  std::uint64_t minimize_ns = 0;
  std::uint64_t reduce_database_ns = 0;
  std::uint64_t garbage_collect_ns = 0;
  std::uint64_t phase_timing_enabled = 0;

  // Add every counter of `other` into this one. Every field is a plain
  // additive counter (including the integer-nanosecond timers search_ns
  // and proof_record_ns), so combination is per-field unsigned addition
  // (wrapping). Safe when `other` aliases *this: each field is read
  // before it is written and no line reads a different field.
  void add_stats(const Stats& other);
};

// Bump when a field is added to Stats; add_stats must sum it too. The
// structured-binding declaration in Stats::add_stats (cdcl/synsat.cpp)
// enforces the same count at compile time.
inline constexpr std::size_t kStatsFieldCount = 119;
static_assert(sizeof(Stats) == kStatsFieldCount * sizeof(std::uint64_t));
static_assert(std::is_standard_layout_v<Stats> &&
              alignof(Stats) == sizeof(std::uint64_t));

// Opt-in decision census (env SYNSAT_DECISION_CENSUS via the synthesis
// encoder; solver API set_decision_census). Default off: no counter is
// touched and search is bit-identical. When on, every search decision is
// classified by VarRole. Simulation variables (TruthValue, and GateArgument
// with row >= 0, i.e. per-row gate outputs / mux arguments) get the refined
// split: (i) already assigned at pick time, (ii) forced across all
// completions of the current trail as shown by a failed-literal unit
// propagation test (assuming either polarity UP-conflicts), (iii) otherwise
// free. sim_prefix_complete / sim_ancestor_complete count the trail-only
// structural conditions (every structural variable of gates <= / < the sim
// gate already on the trail).
struct DecisionCensus {
  std::uint64_t total = 0;
  std::array<std::uint64_t, 7> by_role{};  // indexed by VarRole
  std::uint64_t sim_total = 0;
  std::uint64_t sim_assigned_i = 0;
  std::uint64_t sim_ii_forced = 0;
  std::uint64_t sim_prefix_complete = 0;
  std::uint64_t sim_ancestor_complete = 0;
  std::uint64_t sim_prefix_and_forced = 0;
  std::uint64_t sim_iii = 0;
  std::uint64_t sim_eval_skipped = 0;
  std::uint64_t sim_eval_done = 0;
  std::uint64_t sim_struct_all_assigned = 0;
  std::uint64_t sim_struct_none_assigned = 0;
};

// SOB (structural-order branching) scratch A/B state, env SYNSAT_SOB_ARM via
// the synthesis encoder. Arm 0 = control (legacy heap picker, untouched).
// Arm 1 = sim-last tiers. Arm 2 = sim never picked normally; failed-literal
// probing fallback. Arm 3 = gate-blocked. Counters only move in arm 2.
struct SobStats {
  std::uint64_t fallback_invocations = 0;
  std::uint64_t fallback_forced = 0;
  std::uint64_t fallback_both_conflict = 0;
};

// Called on the solving thread with a read-only counter snapshot. Callbacks
// must not mutate the solver or re-enter solve(); exceptions are swallowed.
using ProgressCallback = std::function<void(const Stats&)>;

// Inprocessing in the style of CaDiCaL and Kissat. Each technique derives
// clauses that are RUP (logged to LRUP with hints) and deletes clauses,
// so refutation proofs stay checkable by lrat_isa. DRUP logging disables it.
struct InprocessOptions {
  bool probe = false;      // failed-literal probing on binary-graph roots
  bool vivify = false;     // vivification of learned and irredundant clauses
  bool subsume = false;    // backward subsumption and self-subsuming strengthening
  // Bounded variable elimination with gate detection (AND/equivalence, ITE,
  // XOR). Satisfiability preserving only: eliminated variables are restored in
  // models, and must not appear in later clauses, native constraints or
  // assumptions. Freeze any variables needed by future calls before solving.
  bool eliminate = false;
  // Equivalent-literal substitution: strongly connected components of the
  // binary implication graph are replaced by one representative literal.
  // Satisfiability preserving like elimination (replaced variables are
  // restored in models); frozen variables are never replaced.
  bool substitute = false;
  // Gradual elimination cap (P4, DESIGN §3.1 adapted to rounds mode):
  // maximum variables eliminated per eliminate_variables call; 0 = no cap.
  // The measured default is 0 (uncapped): on SDP_106 the first eliminate
  // call alone removes 22,028 variables and rounds are infrequent, so every
  // binding cap swept (64..8192) starved eliminations below 80% of the
  // uncapped count and cut conflicts@30s, while uncapped the CSR eliminate
  // + per-variable purge trajectory is identical to pre-P4 rounds mode.
  // The cap remains available for sweeping (--eliminate-per-round).
  std::uint64_t eliminate_per_round = 0;
};

// Binary strengthening of learned clauses (part of clause minimization):
// drops l from (l v y v R) when the binary clause (-l v y) exists. It scans
// the binary implication list of every clause literal, which on binary-heavy
// formulas can cost a fifth of the run (crusti_g2io: ~16k entries per
// conflict). The defaults keep the full pass; any limit changes the search.
// Glucose applies it only to clauses of size <= 30 and LBD <= 6.
struct BinaryStrengtheningLimits {
  std::uint32_t max_size = 0xFFFFFFFFu;  // skip larger clauses; 0 turns it off
  std::uint32_t max_lbd = 0xFFFFFFFFu;   // skip clauses of higher glue
  // Implication entries scanned per conflict; the remaining literals are kept.
  std::uint64_t max_scans = 0xFFFFFFFFFFFFFFFFull;
};

class Solver {
public:
  Solver();
  ~Solver();

  bool add_clause(const std::vector<int>& clause);
  bool add_clause(std::span<const int> clause);
  bool add_clause(std::initializer_list<int> clause) {
    return add_clause(std::span<const int>(clause.begin(), clause.size()));
  }
  // Adds an at-most-one constraint over positive variable IDs. This native
  // form is intended for non-proof runs; proof runs should use its pairwise
  // CNF expansion so exported DRUP has an explicit input formula. Throws
  // std::logic_error when DRUP or LRUP recording is already enabled, and
  // enabling either recording afterwards throws while a stored constraint
  // (two or more distinct variables; a 0/1-variable call stores nothing)
  // is present, so a native constraint can never silently yield an
  // unprovable proof-backed UNSAT.
  void add_native_at_most_one(const std::vector<int>& variables);
  void set_variable_scope(int variable, VariableScope scope);
  void set_reduce_policy(ReducePolicy policy);
  void set_reduce_interval(std::uint64_t learned_clause_interval);
  // Garbage collection lays clauses out in watch order along the decision
  // order (CaDiCaL's arenatype=3) instead of clause-ID order. Search is the
  // same either way; only memory locality changes.
  void set_arena_watch_order(bool enabled);
  // VSIDS restarts keep the decision levels whose decisions still outrank the
  // next heap variable (trail reuse, as CaDiCaL does in both modes). VMTF
  // restarts always reuse the trail.
  void set_trail_reuse(bool enabled);
  // 0 (default): each reduce interval is 1.5x the previous one.
  // N > 0: arithmetic growth by N per reduce (Glucose-style), so the live
  // learned database grows like sqrt(conflicts) instead of linearly.
  void set_reduce_increment(std::uint64_t learned_clause_increment);
  void set_restart_policy(RestartPolicy policy);
  void set_decision_heuristic(DecisionHeuristic heuristic);
  void set_variable_reorder(VariableReorder mode);
  // Also bump the variables in the reasons of the learned clause's literals
  // (CaDiCaL's bumpreason, depth 1).
  void set_reason_bumping(bool enabled);
  void set_synthesis_branching(bool enabled);
  // Env-gated decision census (default off, bit-identical when off).
  // eval_limit caps the hypothetical-completion evaluations for sim
  // decisions (UINT64_MAX = evaluate all); skipped ones are counted.
  void set_decision_census(bool enabled, std::uint64_t eval_limit = ~0ULL,
                           std::uint64_t eval_stride = 1);
  DecisionCensus decision_census() const { return census_; }
  // SOB scratch A/B (env SYNSAT_SOB_ARM via synthesis encoder; default 0 =
  // control, pick_branch_variable is the legacy heap/VMTF path bit-identical).
  // Arms 1-3 pick by argmax branching_score() (same VSIDS score + tie-break
  // as the heap) within eligibility tiers built from VariableScope:
  // structural = FaninSelector/GateOperation (+ variables marked via
  // mark_sob_extra_structural, e.g. the synthesis inverter), sim =
  // TruthValue / GateArgument with row >= 0 (census definition), other =
  // everything else. Arm 1: structural, then other, then sim. Arm 2:
  // structural, then sim only via the probing fallback (triggered the moment
  // no structural variable is unassigned), other only if no sim remains.
  // Arm 3: structural of the earliest incomplete
  // gate plus prefix-complete sims (gate < that gate), VSIDS argmax over the
  // union; when no structural variable is unassigned, sim/other by score.
  void set_sob_arm(int arm);
  int sob_arm() const { return sob_arm_; }
  SobStats sob_stats() const { return sob_; }
  // `variable` is a 1-based literal id as in set_variable_scope; internal
  // index variable-1 is treated as structural for SOB tiers (arm 0 ignores).
  void mark_sob_extra_structural(int variable);
  void set_clause_subsumption(bool enabled);
  void set_binary_implication_simplification(bool enabled);
  void set_inprocessing(const InprocessOptions& options);
  // Conflicts between inprocessing rounds: base * sqrt(round) (default 4000).
  void set_inprocess_interval(std::uint64_t base);
  // Run a due inprocessing round at the next conflict even without a restart
  // (default: only at restarts, which a rarely restarting search seldom
  // reaches). Changes the search when on.
  void set_inprocess_anytime(bool enabled);
  // Deterministic seeding. Intended to be called before solve(); it reseeds
  // rng_ and, when a cold-restart interval is set, re-arms the next cold
  // restart one interval from the current conflict count. If called after
  // solving has started (learning present), the new seed applies going
  // forward from that point; existing activities, phases and clauses are
  // untouched. seed 0 (the default) is the legacy path: the RNG is never
  // drawn from and search is bit-identical to an unseeded solver.
  void set_seed(std::uint64_t seed);
  // Every `conflicts` conflicts (0 = off, the default), forget branching
  // ORDER only: variable activities decay toward their mean and are jittered
  // by the seeded RNG (multiplicative U(0.5, 1.5) per variable), then the
  // decision heap is rebuilt. Saved phases, learnt clauses and the trail are
  // never touched. Active only when seed != 0; an interval set while the
  // seed is 0 is inert (no RNG draws, legacy search). Counted in
  // Stats::cold_restarts. Under VMTF the move-to-front queue order is left
  // untouched (conservative skip, see synsat.cpp): the jittered activities
  // still take effect in any VSIDS phase.
  void set_cold_restart_interval(std::uint64_t conflicts);
  // Stall-triggered inprocessing (default off): sample the conflict rate
  // every 256 conflicts inside the solve loop; when a window's rate falls
  // below 30% of its EMA and at least inprocess_interval_ conflicts (base
  // 4000) have passed since the last inprocess round, bring next_inprocess_at_
  // forward to now so the existing restart dispatch runs a round. Respects
  // the existing gates (assumption_level == 0 at dispatch, and
  // inprocessing_enabled(), which is false under DRUP proof recording).
  void set_stall_inprocess(bool enabled);
  // Keeps a variable from being eliminated, so later clauses and assumptions
  // may use it. Assumption variables of the first solve are frozen too.
  void freeze_variable(int variable);
  bool variable_eliminated(int variable) const;
  void set_blocking_literals(bool enabled);  // default on
  void set_clause_minimization(bool enabled);
  // Applies when clause minimization is on (see BinaryStrengtheningLimits).
  void set_binary_strengthening_limits(const BinaryStrengtheningLimits& limits);
  // All-UIP shrinking (Feng & Bacchus 2020): replace each lower decision
  // level's literals in a learned clause by that level's UIP when possible.
  // Default off: on synthesis refutations it costs more conflicts than it
  // saves (see AigOptions::clause_shrinking).
  void set_clause_shrinking(bool enabled);
  // CaDiCaL/Kissat-style alternation between a focused mode (VMTF decisions,
  // glue-average restarts) and a stable mode (VSIDS decisions, reluctant
  // doubling restarts in units of 1024 conflicts, decisions on target
  // phases), plus periodic rephasing of the saved phases (best, original,
  // best, inverted; set_rephase_kissat switches to Kissat's schedule).
  // The first focused phase lasts 1000 conflicts; every
  // later phase gets the propagations the first one used, doubled after each
  // stable phase. Overrides the decision heuristic and restart policy. Off by
  // default; changes the search when on.
  void set_mode_switching(bool enabled);
  // Variants of mode switching (call before set_mode_switching): focused mode
  // with VSIDS instead of VMTF (glue-average restarts either way), or stable
  // mode only (no focused phases; reluctant doubling, target phases and
  // rephasing remain).
  void set_mode_variant(bool focused_vmtf, bool stable_only);
  // Length of the first focused phase in conflicts (later phase budgets derive
  // from it). CLI default runs use 5000 (measured faster on mrpp-class SAT);
  // library default stays 1000.
  void set_first_mode_phase_conflicts(std::uint64_t conflicts);
  // Kissat-style rephasing (default off; --rephase-kissat on the CLI).
  // Changes ONLY the rephase step inside mode switching: stable-only
  // firing (an overdue rephase waits for the next stable restart), the
  // B,W,I,B,W,O schedule (best, walking local search, inverted, best,
  // walking, original), the 1000*k*log10(k+9)^3 conflict cadence (k =
  // rephase count after increment), an explicit flush to the assumption
  // level (level 0 without assumptions) before firing, target-phase
  // reset on every rephase with the best snapshot reset only on B steps,
  // and best/target snapshots taken in stable mode only. The walking
  // step greedily flips variables from the saved assignment to reduce
  // unsatisfied irredundant clauses, bounded by the elapsed rephase
  // interval in flips (capped), and exports only on strict improvement.
  // Inert without mode switching (rephases dispatch from mode-switch
  // restarts). Off: legacy B,O,B,I schedule with 1000*k cadence,
  // bit-identical search.
  void set_rephase_kissat(bool enabled);
  // Throws std::logic_error when enabling DRUP while LRUP is on, while a
  // stored native at-most-one constraint is present (see
  // add_native_at_most_one), or while the proof log would be incomplete.
  void set_proof_enabled(bool enabled);
  void set_proof_timing(bool enabled);
  // Per-phase ns timers (propagate/minimize/reduce/GC) into Stats;
  // default off (zero clock reads, bit-identical search). Enabling
  // latches stats_.phase_timing_enabled = 1 (writer gate). Timer
  // values are never read by search, so trajectories cannot change.
  void set_phase_timing(bool enabled);
  // Enable before adding clauses. An assumption refutation concludes with the
  // clause excluding that assumption tuple, or the empty clause at the root.
  // Throws std::logic_error when clauses or a stored native at-most-one
  // constraint are already present, or when DRUP is already enabled.
  void enable_lrup();
  void write_lrup(std::ostream& output) const;
  void write_lrup_binary(std::ostream& output) const;
  void set_initial_variable_order(InitialVariableOrder order);
  void set_initial_polarity(InitialPolarity polarity);
  // Per-variable preferred signs seeding saved_phase_ only (stage 1: target/
  // best snapshots and rephase fills are untouched): phases[v-1] is +1
  // (prefer true) or -1 (prefer false); 0 means no opinion and falls back to
  // the initial polarity. Entries outside {-1,0,+1} throw. Call after
  // set_initial_polarity() (load-bearing order: that setter fills uniformly)
  // and before solve(); variables ensured later consume the stored copy.
  void set_initial_phases(const std::vector<std::int8_t>& phases);
  // Reserve an unused variable without branching on it. Adding it to a
  // constraint activates it and prevents further deactivation.
  void set_variable_active(int variable, bool active);
  // Create all missing IDs through last_variable without inserting them in
  // the decision heap. Existing variables keep their current state.
  void reserve_inactive_variables(int last_variable);
  void set_limits(std::uint64_t conflict_limit, std::uint64_t propagation_limit);
  // Optional low-frequency progress hook (every 4096 conflicts). It runs
  // after conflict limits and clause-exchange polling, never in propagation.
  // Best-effort: a solve returning at a limit can skip its pending tick.
  void set_progress_callback(ProgressCallback callback);

  // With proofs on, an UNSAT answer under assumptions logs the clause
  // (-a1 v ... v -ak) over the given assumptions; it is RUP from the clauses
  // and the logged lemmas, so cube refutations compose into one DRUP proof.
  Result solve(const std::vector<int>& assumptions = {});
  void interrupt();
  void clear_interrupt();
  // Undo all decisions (after a solve that stopped above level zero), so
  // clauses can be added against the root assignment only.
  void backtrack_to_root();
  // Cube-and-conquer split choice for the cube given by `assumptions`: among
  // variables 1..variable_limit left unassigned by propagating them, the
  // `candidates` with the highest branching scores are ranked by lookahead
  // (product of the propagations of both phases, failed literals skipped;
  // if every candidate fails one phase, the top score is used). Returns 0
  // when the assumptions conflict, nothing is unassigned, or the solver is
  // interrupted. Learns and logs nothing, and leaves the solver at level zero.
  int select_split_variable(const std::vector<int>& assumptions, int variable_limit,
                            int candidates = 16);

  int variable_count() const;
  int clause_count() const;
  const std::vector<int>& model() const;
  const std::vector<int>& assumption_core() const;
  // LRUP: the proof reference of the clause that negates assumption_core()
  // after the last UNSAT solve under assumptions (0 if none was recorded), and
  // a weakening of an earlier addition (clause must contain its literals).
  LrupReference last_core_reference() const { return last_core_reference_; }
  void add_lrup_weakening(std::vector<int> clause, LrupReference from);

  // Clause sharing between solvers over a common prefix of variables (the
  // shared CNF's). Learned clauses of at most max_size literals, all over
  // variables 1..variable_limit, are queued for take_exported_clauses()
  // with their LRUP addition number (0 without LRUP). max_size 0 disables.
  struct ExportedClause {
    std::vector<int> literals;
    std::uint64_t addition = 0;
  };
  void set_clause_export(int variable_limit, int max_size);
  // A bounded export window for a producer with a periodic exchange.
  void set_clause_export_window(int max_lbd, std::size_t literal_budget);
  // The poll runs on the solver thread and can drain exports. If it reports
  // inbound work, import runs at level zero and the original assumptions are
  // propagated again. Neither callback may reenter solve().
  void set_clause_exchange(std::function<bool()> poll, std::function<void()> import,
                           std::uint64_t conflict_interval = 256);
  std::vector<ExportedClause> take_exported_clauses();
  // Adds a clause another solver derived, between solves (decision level 0).
  // Under LRUP it is logged as an addition without hints, whose 1-based
  // number is returned (0 if nothing was logged); its derivation must be
  // supplied with the proof (see CubeLrupImport). Not with DRUP.
  std::uint64_t import_clause(const std::vector<int>& clause);
  Stats stats() const;
  std::string drup_proof() const;
  // Every logged lemma (learned clauses and assumption lemmas), whatever the
  // last result; an empty clause appears once the clauses are refuted.
  std::string drup_lemmas() const;
  // Consume the proof of a retired solver without converting it to text.
  std::vector<DrupStep> take_drup_steps() &&;
  LrupLog take_lrup_steps() &&;
  // Like take_lrup_steps, but only for a complete refutation from the last
  // solve (the condition write_lrup checks). Proof additions are numbered after
  // the input_clause_count() clauses passed to add_clause.
  LrupLog take_lrup_refutation() &&;
  std::size_t input_clause_count() const { return static_cast<std::size_t>(input_clause_count_); }

private:
  Result solve_internal(const std::vector<int>& assumptions);
  struct Clause;
  struct ClauseStructuralMetadata;
  // A decision-heap entry carries its variable's branching_score, so sifting
  // compares within the heap array instead of loading each variable's
  // activity (and multiplier) and branching on the scoring mode. Invariant:
  // every in-heap entry has score == branching_score(variable);
  // bump_variable refreshes and sifts immediately. (A deferred-bump variant
  // that sifted lazily at pick time measured as a severe search regression
  // on mrpp-class instances and was reverted; see wave-10 notes.)
  struct HeapEntry {
    double score = 0.0;
    int variable = -1;
  };
  bool heap_entry_higher(const HeapEntry& left, const HeapEntry& right) const;
  bool heap_tie_higher(int left, int right) const;
  void refresh_heap_scores();
  // A long-clause watch. ref is the arena offset of the clause's first
  // literal; its header (kClauseHeader ints: id, size or 0 once deleted, scan
  // position, uses since the last flush) sits just before it, so propagation
  // reads and writes one place in memory.
  struct Watcher {
    std::uint32_t ref = 0;
    int blocker = 0;
  };
  static constexpr std::size_t kClauseHeader = 4;
  static constexpr std::size_t kHeaderUses = 3;  // header slot of the use count
  // Assignment level and reason, together: enqueue writes both and conflict
  // analysis and minimization read both, so one cache line serves.
  struct VarInfo {
    int level = 0;
    int reason = -1;
  };
  void mark_clause_deleted(int clause);
  struct BinaryImplication {
    int implied = 0;
    int reason = -1;
  };
  // Everything propagation visits when a literal becomes true, indexed by
  // literal_index of that literal: its binary implications (clauses
  // -literal | implied), then the long clauses watching -literal. Keeping both
  // list headers together saves a cache miss per propagated literal.
  // The two sides live in separate flat pools (binary_pool_/watcher_pool_)
  // addressed by offset segments, so the C17 propagate core in
  // cport/propagate.c works on exactly this layout (its CpWatchLists is
  // the same 24-byte directory over the same pools).
  struct WatchSegment {
    std::uint32_t begin = 0;
    std::uint32_t size = 0;
    std::uint32_t capacity = 0;
  };
  // Hybrid clauses list (Temp experiment): flat pool segment, or direct
  // owner buffer when the DIRECT bit in capacity is set. Direct buffers
  // are realloc-managed and freed in ~Solver.
  struct ClauseList {
    union {
      std::uint32_t begin = 0;
      Watcher* data;
    };
    std::uint32_t size = 0;
    std::uint32_t capacity = 0;
    static constexpr std::uint32_t kDirectBit = 0x80000000u;
    bool direct() const { return (capacity & kDirectBit) != 0; }
    std::uint32_t real_capacity() const { return capacity & ~kDirectBit; }
  };
  struct WatchLists {
    WatchSegment binary;
    ClauseList clauses;
  };
  static_assert(sizeof(Watcher) == 8);
  static_assert(sizeof(BinaryImplication) == 8);
  static_assert(sizeof(WatchSegment) == 12);
  static_assert(sizeof(ClauseList) == 16);
  static_assert(sizeof(WatchLists) == 32);
  // Assignment trail with a persistent sized extent (cintnarrow2 M5;
  // Astra B2 logical-length abstraction, cintmech M5): size() is the
  // LOGICAL length all solver readers use, but the storage stays sized
  // to sized_extent() >= size() across propagate calls. The C17 core
  // appends directly inside [trail_len, trail_sized) - always
  // constructed elements, never reserved-unconstructed capacity - and
  // the owner logical length is synced only at propagate exit
  // (set_logical). Keeping the sized extent removes the sized reset at
  // sync-back (resize(trail_len)) that forced a 65-int
  // value-initializing resize on the next generating call's first
  // append (cintmech M5: ~61 cyc/growth joint estimate, freq
  // 0.646 growths/call on mrpp). data() readers outside propagate
  // read indices < size() (logical bounds), as with a plain vector.
  struct TrailVec {
    std::vector<int> storage_;
    std::size_t logical_ = 0;
    std::size_t size() const { return logical_; }
    bool empty() const { return logical_ == 0; }
    std::size_t sized_extent() const { return storage_.size(); }
    std::size_t capacity() const { return storage_.capacity(); }
    int& operator[](std::size_t i) { return storage_[i]; }
    const int& operator[](std::size_t i) const { return storage_[i]; }
    int* data() { return storage_.data(); }
    const int* data() const { return storage_.data(); }
    int* begin() { return storage_.data(); }
    int* end() { return storage_.data() + logical_; }
    const int* begin() const { return storage_.data(); }
    const int* end() const { return storage_.data() + logical_; }
    void push_back(int v) {
      if (logical_ < storage_.size()) {
        storage_[logical_++] = v;
      } else {
        storage_.push_back(v);
        ++logical_;
      }
    }
    // Logical-length resize with vector semantics (grow
    // value-initializes the gap; shrink keeps the sized extent).
    void resize(std::size_t n) {
      if (n <= logical_) {
        logical_ = n;
        return;
      }
      if (n > storage_.size()) {
        storage_.resize(n);
      } else {
        for (std::size_t i = logical_; i < n; ++i) storage_[i] = 0;
      }
      logical_ = n;
    }
    // Grow the sized extent (value-initializing the new elements)
    // without changing the logical length. Used by the propagate
    // reserve trampoline; the C core writes inside the sized extent.
    void ensure_sized(std::size_t need) {
      if (storage_.size() < need) storage_.resize(need);
    }
    // Sync the logical length after a propagate call (the core's
    // trail_len; <= sized_extent by the core's append invariant).
    void set_logical(std::size_t n) {
      if (n > storage_.size()) storage_.resize(n);
      logical_ = n;
    }
  };
  // Segment views over the flat pools, in list order.
  std::span<const BinaryImplication> binary_list(std::size_t list_index) const;
  std::span<const Watcher> watcher_list(std::size_t list_index) const;
  // Append with the segment growth/rebase policy of the C core
  // (capacity*2 or 8, at least size+4; the segment moves to the pool end).
  void append_binary_implication(std::size_t list_index, BinaryImplication implication);
  void append_watcher(std::size_t list_index, Watcher watcher);
  // Flattened native-AMO CSR cache (rebuilt when the variable or
  // constraint count changes; the lists themselves are append-only).
  void ensure_amo_cache();
  // C17 propagate trampolines: signatures match the C callback types
  // in cport/propagate.h exactly (the header forward-declares CpSolver;
  // the complete type is included only by synsat.cpp).
  static bool cp_poll_trampoline(void* ctx);
  static bool cp_reserve_binary_trampoline(void* ctx, ::CpSolver* view, std::size_t need);
  static bool cp_reserve_watcher_trampoline(void* ctx, ::CpSolver* view, std::size_t need);
  static bool cp_grow_watcher_trampoline(void* ctx, ::CpSolver* view, std::size_t list_index,
                                         std::uint32_t need_capacity, bool migrate);
  static bool cp_reserve_trail_trampoline(void* ctx, ::CpSolver* view, std::size_t need);
  static void cp_refresh_used_trampoline(void* ctx, ::CpSolver* view, int clause_id);
  static int cp_native_reason_trampoline(void* ctx, ::CpSolver* view, int first_variable,
                                         int second_variable);
  enum class ClauseTier : std::uint8_t { Core = 0, Active = 1, Disposable = 2 };

  int decision_level() const;
  int literal_value(int literal) const;
  // Unchecked value lookup for literals already known to be in range.
  int fast_value(int literal) const { return values_[literal]; }
  // Value of the zero-based variable (that of its positive literal).
  int variable_value(int variable) const { return values_[variable + 1]; }
  void set_literal_true(int literal) {
    values_[literal] = 1;
    values_[-literal] = -1;
  }
  void grow_values(int variable_count);
  void rebuild_heap();
  // Seeded FO cold restart: decay + jitter activities, rebuild the heap.
  // No allocation and no RNG draws when seed_ == 0, so it cannot throw out
  // of solve() and is a no-op on the legacy path.
  void cold_restart_forget_order();
  // One 256-conflict stall sample (see set_stall_inprocess). Runs only on
  // the solve thread at the clause-exchange poll point; reads no counters
  // cross-thread and touches no proof state.
  void sample_stall_inprocess_rate();
  void update_learned_lbd(int clause);
  // exact_levels selects the level test: a level_seen_ stamp match when
  // true, the legacy mod-32 abstract_levels mask when false (scratch A/B
  // toggle SYNSAT_DWARF_EXACT in synsat.cpp).
  bool literal_redundant(int variable, std::uint32_t abstract_levels,
                         std::uint32_t level_stamp, bool exact_levels,
                         std::uint64_t& scans_left);
  int literal_index(int literal) const;
  bool enqueue(int literal, int reason_clause);
  void enqueue_unassigned(int literal, int reason_clause);
  int propagate();
  void new_decision_level();
  void cancel_until(int level);
  int pick_branch_variable();
  void maybe_reorder_variables();
  void bump_variable(int variable);
  void vmtf_enqueue(int variable);
  void vmtf_dequeue(int variable);
  void vmtf_note_unassigned(int variable);
  void vmtf_bump(std::vector<int>& variables);
  int vmtf_next_unassigned();
  int reuse_trail_level(int assumption_level);
  void bump_analyzed(const std::vector<int>& learned_clause);
  void bump_reason_clause(int clause);
  void reduce_database_cadical(const std::vector<std::uint8_t>& locked);
  void decay_activities();
  void analyze(int conflict_clause, std::vector<int>& learned_clause,
               int& backtrack_level, int& lbd);
  void minimize_learned_clause(std::vector<int>& learned_clause);
  void strengthen_learned_clause_binary(std::vector<int>& learned_clause);
  void shrink_learned_clause(std::vector<int>& learned_clause);
  void recompute_learned_quality(std::vector<int>& learned_clause,
                                 int& backtrack_level, int& lbd);
  using ProofRef = LrupReference;
  ProofRef record_lrup(const std::vector<int>& lemma, std::span<const int> falsified,
                       ProofRef conflict, bool learned = false);
  void record_lrup_conflict(int clause, const std::vector<int>& assumptions = {});
  void record_lrup_deletion(int clause);
  int attach_clause(const std::vector<int>& literals, bool learned, int lbd,
                    bool attach_watches = true, ProofRef proof_ref = 0);
  int native_at_most_one_reason(int first_variable, int second_variable);
  void reduce_database();
  void garbage_collect();
  void maybe_garbage_collect();
  void rebuild_clause_occurrences();
  bool subsumed_by_existing(const std::vector<int>& literals) const;
  void simplify_binary_implications();
  void record_learned_lbd(int lbd);
  void note_clause_use(int clause);
  void refresh_used_clause(int clause);
  void flush_clause_uses(int clause);
  void flush_all_clause_uses();
  ProofRef root_unit_reference(int variable);
  int clause_size(int clause) const;
  int clause_literal(int clause, std::size_t position) const;
  int& clause_literal(int clause, std::size_t position);
  std::vector<int> copy_clause_literals(int clause) const;
  std::span<const int> clause_span(int clause) const;
  void ensure_variable(int variable, bool active = true);
  void compute_clause_metadata(int clause);
  void collect_assumption_core_from_clause(int clause);
  void begin_assumption_core_walk();
  void collect_assumption_core_from_variable(int variable);
  void add_heap_entry(int variable);
  void remove_heap_entry(int variable);
  void sift_heap_up(std::size_t position);
  void sift_heap_down(std::size_t position);
  bool heap_higher_priority(int left, int right) const;
  double branching_score(int variable) const;

  // Inprocessing (inprocess.cpp). All run at decision level 0.
  bool inprocessing_enabled() const;
  bool inprocess(bool preprocessing);
  bool propagate_root();
  bool root_simplify();
  bool learn_root_unit(int literal, ProofRef proof_ref, bool learned);
  int add_derived_clause(const std::vector<int>& literals, bool learned, int lbd, ProofRef proof_ref);
  void delete_inprocessed_clause(int clause);
  void prune_deleted_binary_watches();
  void finish_inprocessing();
  bool probe_failed_literals(std::uint64_t budget);
  bool vivify_clauses(std::uint64_t budget, bool learned);
  bool subsume_clauses(std::uint64_t budget);
  void build_occ_cache();
  void ensure_occ_cache();
  bool eliminate_variables(std::uint64_t budget, int bound);
  void extend_model();
  void check_not_eliminated(int literal) const;

  int variable_count_ = 0;
  ProofRef input_clause_count_ = 0;
  int active_clause_count_ = 0;
  bool consistent_ = true;
  bool proof_enabled_ = false;
  bool proof_timing_ = false;
  bool phase_timing_ = false;
  bool lrup_enabled_ = false;
  bool last_call_unsat_ = false;
  ReducePolicy reduce_policy_ = ReducePolicy::Lbd;
  RestartPolicy restart_policy_ = RestartPolicy::Geometric;
  // On by default (2026-12): measured 1.54x faster (geo-mean) on synthesis
  // CNFs through the DIMACS front end, faster on multi-output synthesis, and
  // 1.27x / 1.76x total time on the 220 NPN4 classes. It changes the search
  // path, so individual instances can need more conflicts and run slower.
  bool blocking_literals_ = true;
  bool clause_minimization_ = true;
  BinaryStrengtheningLimits binary_strengthening_;
  bool clause_shrinking_ = false;
  bool synthesis_branching_ = false;
  // Decision census scratch (only touched when census_enabled_).
  bool census_enabled_ = false;
  std::uint64_t census_eval_limit_ = ~0ULL;
  std::uint64_t census_eval_stride_ = 1;
  std::uint64_t census_evals_done_ = 0;
  DecisionCensus census_;
  bool census_struct_built_ = false;
  std::vector<int> census_all_structural_;
  std::vector<std::vector<int>> census_struct_by_gate_;
  std::vector<std::vector<int>> census_occ_;
  std::size_t census_occ_clauses_ = 0;
  std::vector<std::int8_t> census_assign_;
  std::vector<int> census_queue_;
  void census_build_structural();
  void census_note_decision(int variable);
  // SOB scratch A/B (only consulted when sob_arm_ != 0).
  int sob_arm_ = 0;
  SobStats sob_;
  bool sob_built_ = false;
  std::vector<char> sob_extra_flag_;
  std::vector<int> sob_structural_all_;
  std::vector<int> sob_sim_vars_;
  std::vector<int> sob_other_vars_;
  std::vector<std::vector<int>> sob_struct_by_gate_;  // index = gate (>= 0)
  std::vector<int> sob_extra_list_;  // marked structural vars (e.g. inverter)
  std::vector<std::int8_t> sob_polarity_override_;  // arm-2 forced polarity
  void sob_build();
  bool sob_better(int left, int right) const;
  int sob_best_in(const std::vector<int>& candidates) const;
  int sob_best_sim_before(int gate) const;
  bool sob_probe_conflicts(int variable, bool positive, bool& interrupted);
  int sob_pick_branch_variable();
  int census_eval_forced(int variable);  // 1 = failed-literal UP forces it, 0 = not
  bool clause_subsumption_ = false;
  bool binary_implication_simplification_ = false;
  bool binary_implication_simplification_pending_ = false;
  InitialVariableOrder initial_variable_order_ = InitialVariableOrder::Creation;
  InitialPolarity initial_polarity_ = InitialPolarity::Positive;
  enum VariableState : std::uint8_t { Inactive, Active, Referenced };
  std::vector<VariableState> variable_active_;
  void mark_variable_referenced(int variable);
  std::vector<int> assumption_by_level_;
  std::vector<int> assumption_core_;
  std::uint64_t conflict_limit_ = 0;
  std::uint64_t propagation_limit_ = 0;
  std::atomic<bool> interrupted_{false};

  std::vector<Clause> clauses_;
  // Allocated only while scope-based retention is active; keeps infrequent
  // synthesis annotations out of the hot clause descriptors.
  std::vector<ClauseStructuralMetadata> structural_metadata_;
  std::vector<int> literal_arena_;
  std::vector<int> live_long_learned_;
  std::vector<int> minimize_membership_;
  // One byte per literal, indexed by the signed literal around the middle
  // element (as values_): the learned clause's literals during binary
  // strengthening, tested with a single load per binary implication.
  std::vector<std::uint8_t> literal_marks_;
  std::vector<std::uint32_t> minimize_visit_;
  std::uint32_t minimize_epoch_ = 0;
  // Per-conflict scratch buffers, kept to avoid an allocation per conflict.
  std::vector<int> analyze_touched_;
  std::vector<int> learned_scratch_;
  std::vector<int> minimize_stack_;
  std::vector<int> minimize_visited_;
  std::vector<int> minimize_removed_;
  std::vector<int> minimize_order_;  // cheap-first candidate snapshot (dwarf)
  std::vector<std::uint8_t> shrink_mark_;  // 1: in the clause, 2: open at the shrunk level
  std::vector<int> shrink_marked_;
  std::vector<std::pair<int, int>> shrink_levels_;  // (level, clause index)
  std::vector<int> shrink_variables_;  // variables with the in-clause mark
  std::vector<int> add_clause_scratch_;
  std::vector<int> root_false_scratch_;
  std::vector<int> metadata_gates_;
  std::vector<int> metadata_rows_;
  std::vector<double> reorder_scores_;  // maybe_reorder_variables scratch
  // Assumption-core walk: stamped visit marks and a reused stack.
  std::vector<std::uint32_t> core_seen_;
  std::uint32_t core_stamp_ = 0;
  std::vector<int> core_stack_;
  // Literals already in assumption_core_ (by literal_index), stamped once
  // per solve when the core is cleared: order-preserving dedup.
  std::vector<std::uint32_t> assumption_seen_;
  std::uint32_t assumption_stamp_ = 0;
  // Deleted clauses not yet collected, for maybe_garbage_collect.
  std::size_t dead_clause_count_ = 0;
  std::size_t dead_literal_count_ = 0;
  // Unit clauses learned above level 0 (under assumptions). They are lost on
  // the final backtrack, so the next solve re-asserts them at level 0.
  std::vector<std::pair<int, int>> pending_root_units_;
  // Cached synthesis-branching multiplier per variable (role-derived).
  std::vector<double> branch_multiplier_;
  bool scope_metadata_dirty_ = false;
  std::vector<WatchLists> watch_lists_;
  // Flat watch pools behind the WatchLists segments. Their sizes are the
  // pools' high-water allocation extents (abandoned segment holes stay
  // counted), matching the C core's binary_pool_len/watcher_pool_len.
  std::vector<BinaryImplication> binary_pool_;
  std::vector<Watcher> watcher_pool_;
  std::vector<std::uint32_t> amo_occ_offsets_, amo_con_offsets_;
  std::vector<int> amo_occ_entries_, amo_con_vars_;
  std::size_t amo_cache_var_count_ = 0, amo_cache_con_count_ = 0;
  bool amo_cache_valid_ = false;
  std::vector<std::vector<int>> native_at_most_one_occurrences_;
  std::vector<std::vector<int>> native_at_most_one_constraints_;
  std::unordered_map<std::uint64_t, int> native_reason_clauses_;
  std::vector<std::vector<int>> clause_occurrences_;
  // P2 CSR occurrence cache (superset: all non-deleted clauses at build,
  // lazily-deleted entries filtered at use; design §2). Segments have slack
  // (cap = count + count/2 + 16); attach_clause appends while valid.
  std::vector<std::uint32_t> occ_offsets_;
  std::vector<std::uint32_t> occ_counts_;
  std::vector<std::uint32_t> occ_caps_;
  std::vector<int> occ_entries_;
  bool occ_cache_valid_ = false;
  std::uint64_t occ_appended_since_build_ = 0;
  // Assignment by literal: values_[l] is 1, -1 or 0 for every literal l with
  // |l| <= variable_count_, so lookups need no abs or negation (CaDiCaL's
  // vals). values_ points to the middle of value_storage_, whose capacity
  // grows geometrically.
  std::vector<std::int8_t> value_storage_;
  std::int8_t* values_ = nullptr;
  int value_capacity_ = 0;
  std::vector<VarInfo> var_info_;
  TrailVec trail_;
  std::vector<int> trail_limits_;
  std::size_t queue_head_ = 0;
  std::vector<std::uint8_t> seen_;
  std::vector<std::uint32_t> level_seen_;
  std::vector<double> variable_activity_;
  std::vector<int> heap_position_;
  std::vector<std::int8_t> saved_phase_;
  std::vector<std::int8_t> initial_phases_;  // pending per-var phases; empty = unset
  std::vector<VariableScope> variable_scope_;
  std::vector<int> model_;
  std::vector<DrupStep> proof_steps_;
  std::uint64_t proof_extra_ = 0;  // logged lemmas that are not learned clauses
  std::uint64_t proof_deletions_ = 0;
  // Irredundant derived clauses added while no proof was recording. Any later
  // DRUP enablement would produce proofs the checker cannot reproduce, so
  // set_proof_enabled refuses while this is nonzero.
  std::uint64_t unlogged_derived_ = 0;
  std::string format_proof() const;
  LrupLog lrup_steps_;
  std::vector<ProofRef> lrup_refs_;
  ProofRef lrup_additions_ = 0;
  ProofRef last_core_reference_ = 0;
  int export_variable_limit_ = 0;
  int export_max_size_ = 0;
  int export_max_lbd_ = 0;
  std::size_t export_literals_ = 0, export_literal_budget_ = 0;
  std::function<bool()> poll_clauses_;
  std::function<void()> import_clauses_;
  bool in_clause_exchange_ = false;  // callbacks on the stack: solve() must not reenter
  std::uint64_t next_clause_poll_ = 0;
  std::uint64_t clause_poll_interval_ = 256;
  ProgressCallback progress_callback_;
  bool in_progress_callback_ = false;
  std::uint64_t next_progress_at_ = 4096;
  VariableReorder variable_reorder_ = VariableReorder::Off;
  std::uint64_t next_reorder_at_ = 0;
  std::size_t reordered_root_units_ = 0;
  std::vector<ExportedClause> exported_clauses_;
  std::vector<std::uint32_t> lrup_seen_;
  std::uint32_t lrup_stamp_ = 0;
  std::vector<int> lrup_stack_;
  // Vivification conflict analysis.
  std::vector<std::uint32_t> vivify_seen_;
  std::uint32_t vivify_stamp_ = 0;
  std::vector<int> vivify_stack_;
  // Arena offset of the clause vivification propagates without.
  std::uint32_t vivify_ignore_ref_ = 0xFFFFFFFFu;
  // Hints are collected here, then copied once into an exactly sized step.
  std::vector<ProofRef> lrup_hint_scratch_;
  std::vector<std::pair<int, int>> lrup_binary_reasons_;
  // LRUP unit clause of each root-level assignment (0 until a hint needs it),
  // so hints cite one unit instead of walking its root derivation again.
  std::vector<ProofRef> root_unit_refs_;
  std::vector<int> root_unit_stack_;
  std::vector<ProofRef> root_unit_hints_;

  // The queue is defined out-of-line because HeapEntry is private.
  std::vector<HeapEntry> heap_storage_;
  Stats stats_;
  // Seeding (set_seed). rng_ is drawn from only while seed_ != 0, so the
  // default seed_ == 0 path never touches it and stays bit-identical.
  std::uint64_t seed_ = 0;
  std::mt19937_64 rng_;
  std::uint64_t cold_restart_interval_ = 0;  // conflicts; 0 = off
  std::uint64_t next_cold_restart_at_ = 0;   // conflicts
  double variable_increment_ = 1.0;
  std::uint64_t learned_since_reduce_ = 0;
  std::uint64_t next_reduce_at_ = 2000;
  std::uint64_t reduce_increment_ = 0;
  std::uint64_t restart_interval_ = 100;
  std::uint64_t restart_index_ = 1;
  std::uint64_t conflicts_since_restart_ = 0;
  std::vector<int> recent_lbd_window_;
  std::size_t recent_lbd_next_ = 0;
  std::size_t recent_lbd_count_ = 0;
  std::uint64_t recent_lbd_sum_ = 0;
  double global_lbd_average_ = 0.0;
  std::uint64_t global_lbd_samples_ = 0;
  std::uint64_t dynamic_restart_min_conflicts_ = 50;
  bool vmtf_ = false;
  bool arena_watch_order_ = true;
  bool trail_reuse_ = false;
  bool reason_bumping_ = false;
  std::vector<int> vmtf_prev_, vmtf_next_;
  std::vector<std::uint64_t> vmtf_stamp_;
  std::vector<int> vmtf_radix_scratch_;  // vmtf_bump LSD radix ping-pong buffer
  int vmtf_first_ = -1, vmtf_last_ = -1, vmtf_search_ = -1;
  std::uint64_t vmtf_counter_ = 0;
  // Focused-mode restarts: fast and slow glue averages (CaDiCaL's 33 and 1e5
  // conflicts, bias-corrected from the first conflict).
  double glue_fast_ = 0.0, glue_slow_ = 0.0;
  std::uint64_t glue_samples_ = 0;
  // Mode switching state (set_mode_switching).
  bool mode_switching_ = false;
  bool stable_ = false;
  bool mode_focused_vmtf_ = true;
  bool mode_stable_only_ = false;
  std::uint64_t mode_conflicts_ = 1000;   // the first focused phase, in conflicts
  std::uint64_t mode_ticks_ = 0;          // later phases, in propagations (0: unset)
  std::uint64_t mode_start_conflicts_ = 0, mode_start_propagations_ = 0;
  std::uint64_t stable_luby_index_ = 1, stable_restart_interval_ = 1024;
  std::uint64_t next_rephase_at_ = 1000, rephase_count_ = 0;
  std::vector<std::int8_t> target_phase_, best_phase_;  // 0: none
  std::size_t target_assigned_ = 0, best_assigned_ = 0;
  bool rephase_kissat_ = false;  // Kissat-style rephasing (set_rephase_kissat)
  // Diagnostics segment/excursion state (see Stats fields at end). Segment
  // markers are separate from mode_start_* so flushing never alters the
  // legacy mode-switch phase budgets.
  bool diag_timing_active_ = false;
  std::chrono::steady_clock::time_point diag_segment_start_{};
  std::uint64_t diag_segment_conflicts_ = 0;
  std::uint64_t diag_segment_propagations_ = 0;
  bool diag_excursion_pending_ = false;
  std::uint64_t diag_excursion_conflicts_ = 0;
  void diag_flush_mode_segment(std::chrono::steady_clock::time_point now);
  void diag_finalize_excursion();
  void update_target_phases();
  void walking_rephase(std::uint64_t interval);
  void maybe_switch_mode_or_rephase(int assumption_level);
  bool substitute_equivalences();
  std::uint64_t reduce_round_ = 0;
  std::uint32_t level_stamp_ = 0;
  int last_result_ = static_cast<int>(Result::Unknown);

  InprocessOptions inprocess_{};
  bool preprocessed_ = false;
  bool inprocessing_active_ = false;  // analyze must not bump (probing)
  bool binary_deleted_ = false;      // a binary clause was deleted: prune its watches
  std::uint64_t next_inprocess_at_ = 0;    // conflicts
  std::uint64_t inprocess_interval_ = 4000;
  // Stall-triggered inprocessing sampling state (set_stall_inprocess).
  // Initialized at solve entry and sampled every 256 conflicts on the solve
  // thread only; idle (no clock reads) while disabled.
  bool stall_inprocess_ = false;
  std::uint64_t next_stall_sample_at_ = 0;  // conflicts
  std::uint64_t stall_sample_conflicts_ = 0;
  std::chrono::steady_clock::time_point stall_sample_time_{};
  double stall_ema_rate_ = 0.0;  // conflicts/second, EMA over windows
  bool stall_ema_valid_ = false;
  std::uint64_t stall_last_inprocess_conflicts_ = 0;
  std::uint64_t stall_seen_inprocess_round_ = 0;
  bool inprocess_anytime_ = false;
  std::uint64_t inprocess_round_ = 0;
  std::uint64_t eliminate_round_ = 0;
  std::uint64_t search_propagations_mark_ = 0;
  std::size_t probe_cursor_ = 0;
  std::vector<std::uint8_t> frozen_;
  std::vector<std::uint8_t> eliminated_;
  // Model reconstruction stack: entry k is extension_[extension_starts_[k]]
  // (the witness literal) followed by the clause's literals.
  std::vector<int> extension_;
  std::vector<std::size_t> extension_starts_;
  std::vector<std::uint32_t> inprocess_mark_;
  std::uint32_t inprocess_stamp_ = 0;
  // W22-A root_simplify gating: persistent locked-reason stamp array (the
  // vivify_seen_ pattern) plus a clause/trail version. A completed scan is
  // recorded against the version, root trail size and clause count at its
  // end; a later call with all three unchanged is a no-op and is skipped.
  std::vector<std::uint32_t> root_locked_seen_;
  std::uint32_t root_locked_stamp_ = 0;
  // P2 subsume locked set: stamped member replacing the per-call vector.
  std::vector<std::uint32_t> subsume_locked_seen_;
  std::uint32_t subsume_locked_stamp_ = 0;
  std::uint64_t inprocess_clause_version_ = 0;  // bumped by add/delete of a derived clause
  std::uint64_t root_simplify_version_ = 0;
  std::size_t root_simplify_trail_size_ = 0;
  std::size_t root_simplify_clause_count_ = 0;
  std::uint64_t root_simplify_conflicts_ = 0;  // stats_.conflicts at the last completed scan
  bool root_simplify_completed_ = false;
  // W22-A subsume rotation cursor and eliminate retry memo.
  std::size_t subsume_cursor_ = 0;
  std::vector<int> elim_fail_bound_;  // per variable: bound at last give-up failure, -1 = none
  std::vector<int> elim_fail_occ_;    // per variable: live occurrence count at that failure
};

} // namespace synsat
