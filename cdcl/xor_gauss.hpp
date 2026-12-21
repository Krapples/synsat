#pragma once

#include "competitive_search.hpp"  // synsat::CnfFormula
#include "lrup_proof.hpp"          // synsat::LrupLog

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace synsat {

// OR-pair XOR detection + prim-affine detection + GF(2) elimination
// (unverified path).
//
// A "super-variable" is an unordered pair of primitive variables; its value is
// the OR of the pair. Some instances consist of contiguous blocks of 13/14
// clauses over exactly 6 primitive variables (3 pairs) whose conjunction is
// equivalent to S1 ^ S2 ^ S3 = c for the three pair-ORs. Detection is sound by
// exhaustive verification: a candidate window is accepted only when, for some
// pairing of its 6 variables into 3 pairs and some c in {0,1}, all 64
// assignments satisfy (block satisfied <=> (OR(p1)^OR(p2)^OR(p3)) == c). The
// pairing/rhs heuristics only affect coverage, never soundness of a recorded
// equation.
//
// Independently, order-invariant candidate clusters are formed from the same
// clause list: varset groups (clauses sharing their exact sorted variable
// set) and subset clusters (for each varset V, |V| <= 6, every clause whose
// variables are a subset of V). A cluster is accepted as primitive-affine
// only when its exact truth table over the <= 2^6 assignments of V is an
// affine subspace (its satisfying set has power-of-two size and is closed
// under XOR after translation by a satisfying assignment); the nullspace
// basis then gives GF(2) equations directly over the primitive variables.
// Clusters are selected greedily without clause overlap (larger clusters
// first), so no clause feeds two primitive equations. Pair-feature
// factorization (super-variable systems beyond the window scan above) is
// deliberately not part of this path.
//
// Verified equations of each system are eliminated separately over GF(2); an
// inconsistent system refutes the formula. The prim-affine system can be
// certified with an LRUP resolution proof (build_xor_gauss_prim_proof
// below); the window system can be certified with a text DEFINE+GAUSS
// certificate (build_xor_gauss_super_proof below), so a super-only
// refutation stays UNVERIFIED only on the no-proof fast path and falls
// back to a proof-recording solve when no usable proof can be built (or
// when a binary LRUP proof was requested -- the binary format cannot
// express define/gauss steps). The detector
// is fail-open: budgets in the implementation bound its cost and no/low
// equations fall through to the normal solve; equations verified
// before a budget runs out remain sound.
// One GF(2) equation XOR(vars) = rhs over primitive variables. `vars`
// holds positive variable ids, sorted ascending and distinct (as produced
// by analyze_xor_gauss); `rhs` is normalized to 0 or 1.
struct XorEquation {
  std::vector<int> vars;
  int rhs = 0;
};

struct XorGaussResult {
  std::size_t blocks = 0;       // verified window (super-variable) equations
  std::size_t super_vars = 0;   // distinct super-variable columns
  std::size_t rank = 0;         // GF(2) rank over super-variables
  bool inconsistent = false;    // window OR primitive system inconsistent
  std::size_t prim_blocks = 0;  // verified primitive equations emitted
  std::size_t prim_vars = 0;    // distinct primitive-variable columns
  std::size_t prim_rank = 0;    // GF(2) rank over primitive variables
  bool prim_inconsistent = false;
  // Short derived equations retained from a CONSISTENT primitive system
  // (wave 39): logical consequences of the verified prim-affine equations,
  // deduplicated by (sorted vars, rhs) and ordered shortest-first. Always
  // empty unless derivation was enabled (see analyze_xor_gauss) and both
  // systems are consistent. The window/super system never contributes:
  // its basis rows are over OR super-variables, not primitive variables,
  // so they are not primitive XOR equations. When derivation is disabled
  // this is empty and all pre-existing counters/proofs are unchanged.
  std::vector<XorEquation> derived_equations;
  std::size_t derived_pairs_examined = 0;  // basis-row pairs tried (bounded)
  // GE work counters (construct3 round2-05 s2; observational only, never
  // read by detector control flow): elimination row touches (pivot-scan
  // examinations + XOR-eliminated rows), entries (set bits) in XOR-updated
  // rows, dense word ops (XOR updates + zero-check scans), promoted
  // prim/window detector visit budgets, and per-code abstain counts for
  // the caps that exist here (visit budgets, GF(2) matrix cap).
  std::size_t ge_rows_touched = 0;
  std::size_t ge_row_entries_scanned = 0;
  std::size_t ge_wordops = 0;
  std::size_t ge_det_visits_prim = 0;
  std::size_t ge_det_visits_win = 0;
  std::size_t ge_abstain_cap_visits_prim = 0;
  std::size_t ge_abstain_cap_visits_win = 0;
  std::size_t ge_abstain_matrix_cap = 0;
};

// Existing entry point, extended (wave 39) with optional derivation of
// short consequences from the consistent prim system's row-echelon basis:
// (a) basis rows of support <= derived_kmax and (b) pairwise XORs of basis
// rows sharing at least one variable (in particular exactly one cancelling
// variable) whose symmetric-difference support is <= derived_kmax, bounded
// by derived_max_pairs examined pairs, deduplicated, shortest-first, and
// truncated to max_derived_equations. Defaults preserve the historical
// behavior exactly: max_derived_equations=0 means DO NOT derive (no basis
// extraction, no pair search, derived_equations empty). When enabled,
// callers typically pass caps such as 4096 equations / kmax 6 / 200000
// pairs.
XorGaussResult analyze_xor_gauss(const CnfFormula& cnf,
                                 std::size_t max_derived_equations = 0,
                                 std::size_t derived_kmax = 6,
                                 std::size_t derived_max_pairs = 200000,
                                 std::chrono::steady_clock::time_point deadline =
                                     std::chrono::steady_clock::time_point::max(),
                                 // Cooperative cancel (detector prologue fix):
                                 // when non-null and set, in-loop deadline
                                 // checks bail exactly as on deadline expiry
                                 // (partial results discarded). Nullptr
                                 // preserves historical behavior.
                                 const std::atomic<bool>* cancel = nullptr);

// Materialize XOR equations as CNF parity clauses appended to out_clauses
// (wave 39). For an equation over k distinct positive vars with
// XOR(vars)=rhs, emits the 2^(k-1) clauses (k>=1) forbidding exactly the
// assignments of parity != rhs, in increasing assignment-mask order over
// the sorted vars: the clause falsified by that assignment. Equations
// are normalized defensively (vars sorted; repeated vars cancel in
// pairs; non-positive vars or empty support skip the equation; rhs is
// taken modulo 2). Equations with k > kmax_materialize (default 4, so at
// most 8 clauses each) are skipped. max_clauses caps the number of
// clauses APPENDED BY THIS CALL (pre-existing out_clauses entries do not
// count); an equation whose full clause block would exceed the remaining
// budget is not emitted at all (no partial parity encoding) and stops
// the call. Counts: k=1 -> 1 unit clause, k=2 -> 2, k=3 -> 4, k=4 -> 8.
void append_equations_as_clauses(const std::vector<XorEquation>& equations,
                                 std::vector<std::vector<int>>& out_clauses,
                                 std::size_t max_clauses = 20000,
                                 std::size_t kmax_materialize = 4);

// Proof-producing prim-affine refutation (wave 25, prim only; the window /
// super-variable system is deliberately not certified here).
//
// build_xor_gauss_prim_proof re-runs prim detection retaining each
// equation's source clause indices, eliminates the prim system over GF(2)
// with sparse sorted provenance (symdiff merges, capped), extracts and
// greedily deletion-minimizes a 0=1 dependency, materializes the exact CNF
// encoding of every dependency equation (reusing input clauses, with a
// bounded resolution saturation over the source cluster for missing
// targets), then Huffman-combines the items by resolution. Every derived
// clause is emitted into an LrupLog as a resolvent of its two parents
// (hints [parent(+v), parent(-v)]), the encoding invariant is asserted
// after each combine, and the finished log is self-checked with
// check_lrup_steps before it is trusted. Any cap violation, missing
// saturation target, invariant mismatch, or failed self-check yields
// proof_available=false (never a bad proof): callers fall back to a
// proof-recording CDCL solve. Counters of analyze_xor_gauss are untouched.
struct XorGaussProofOptions {
  std::size_t max_provenance_per_row = 16384;
  std::size_t max_provenance_work = 20000000;
  std::size_t max_saturation_clauses = 4096;
  std::size_t max_saturation_pair_checks = 2000000;
  std::size_t max_union_width = 20;
  std::size_t max_union_preflight = 1000000;  // sum of 2^|union| over combines
  std::size_t max_resolvents = 1000000;
  std::size_t max_literal_occurrences = 10000000;
  // Cooperative builder deadline (gf2proof wave; check_drup precedent):
  // both builders poll it every ~1024 iterations of their hot loops
  // (detection re-run, bitset/provenance elimination, saturation, Huffman
  // combine/materialization, text rendering) and pass it to the in-core
  // self-check; expiry aborts the build with proof_available=false,
  // deadline_exceeded=true and failure="deadline exceeded" (never a partial
  // proof). The default (time_point::max()) preserves the historical
  // unbounded behaviour exactly, so every pre-existing caller is unchanged.
  // No cancel flag is plumbed: the only deadline consumer (the wrapper
  // slice) is time-based and single-threaded.
  std::chrono::steady_clock::time_point deadline =
      std::chrono::steady_clock::time_point::max();
};

struct XorGaussProofResult {
  bool proof_available = false;     // proof holds a self-checked refutation
  bool deadline_exceeded = false;   // options.deadline expired mid-build
  bool prim_inconsistent = false;   // prim system inconsistent (bitset check)
  std::size_t dependency_size = 0;  // minimized dependency equation count
  std::size_t resolvents = 0;       // emitted LRUP additions
  std::string failure;              // reason when unavailable ("" on success
                                    // and on a consistent prim system)
  LrupLog proof;
};

XorGaussProofResult build_xor_gauss_prim_proof(
    const CnfFormula& cnf, const XorGaussProofOptions& options = {});

// Proof-producing super-affine (window) refutation as a text DEFINE+GAUSS
// certificate (wave 26; text LRUP extension, binary LRUP cannot express it).
//
// build_xor_gauss_super_proof re-runs window detection, eliminates the
// window system over GF(2) with sparse sorted provenance (the same capped
// machinery as the prim builder), extracts and greedily deletion-minimizes
// a 0=1 dependency D, then renders one `define` line per super-variable
// occurring in D (fresh aux ids above every declared/clause variable;
// window supers are ORs of their pair by construction) followed by one
// `gauss` line carrying the dependency equations (unsigned aux literals,
// equation rhs). The rendered text is self-checked with the text
// check_lrup before it is trusted; any provenance cap, count cap
// (equations/supers/primitives/bytes, mirroring the checker's gauss caps),
// or failed self-check yields proof_available=false (never a bad proof):
// callers fall back to a proof-recording CDCL solve. declared_variables is
// the DIMACS header count (0 when unknown); aux ids also stay above the
// largest variable occurring in any clause.
struct XorGaussSuperProofResult {
  bool proof_available = false;     // text holds a self-checked refutation
  bool deadline_exceeded = false;   // options.deadline expired mid-build
  bool super_inconsistent = false;  // window system inconsistent (bitset)
  std::size_t dependency_size = 0;  // minimized dependency equation count
  std::size_t supers = 0;           // emitted define lines (aux variables)
  std::string failure;              // reason when unavailable ("" on success
                                    // and on a consistent window system)
  std::string text;                 // rendered DEFINE+GAUSS certificate
};

XorGaussSuperProofResult build_xor_gauss_super_proof(
    const CnfFormula& cnf, const XorGaussProofOptions& options = {},
    int declared_variables = 0);

// GF(2) Tier-C dependency certificate (integration prototype): producer
// emission from xor_gauss detection provenance + in-process checker gate.
//
// build_gf2_tierc_certificate re-runs detection (prim records, else the
// window/super system) exactly like the builders above, decides
// inconsistency on the SPLIT fields only (prim_inconsistent /
// super_inconsistent via the existing bitset eliminations; never the
// unsplit detector flag -- seat05 K05-4 discipline), extracts a dependency
// D by producer-side tracked elimination transliterating the Tier-C
// prototype semantics (first 0=1 combination by row-order basis insertion,
// then one snapshot-order greedy-deletion pass keeping a removal only
// while the trial system stays inconsistent), renders a GF2DEP1 text
// certificate carrying ONLY the dependency equations with their cited
// clause indices (prim: clause_indices filtered to the exact-varset
// encoding of the equation; super: the retained window range), and then
// self-checks it with synsat::check_gf2_dep -- the SAME checker code path
// as the standalone gf2_dep_check executable. Producer rows are untrusted
// input to that checker: available=true only on checker PASS (ok+refuted),
// with the checker-recomputed work counters copied out. Any cap, missing
// exact cited encoding, unsupported equation shape, or checker rejection
// yields available=false with a tierc_* abstain reason in failure (\"\" on
// success and on a consistent pair of systems). The checker elimination
// stays implementationally independent (certificates/gf2_dep_check.cpp is
// untouched; the producer elimination below lives only on this side).
struct Gf2TierCResult {
  bool available = false;           // checker PASS (ok+refuted) in-process
  bool deadline_exceeded = false;   // options.deadline expired mid-build
  bool prim_inconsistent = false;   // split field: prim system inconsistent
  bool super_inconsistent = false;  // split field: window system inconsistent
  std::string system;               // \"prim\" | \"super\" | \"\" (consistent)
  std::string text;                 // GF2DEP1 cert (only on available)
  std::string failure;              // abstain reason (\"\" on success/consistent)
  std::size_t dependency_size = 0;  // |D| (set once a dependency was extracted)
  std::uint64_t d_used = 0;         // checker-recomputed counters (0 unless checked)
  std::uint64_t d_clauses = 0;
  std::uint64_t w_elim = 0;
  std::uint64_t w_exh = 0;
  std::uint64_t work = 0;           // W = D_used + W_elim + W_exh (checker)
};

Gf2TierCResult build_gf2_tierc_certificate(
    const CnfFormula& cnf, const XorGaussProofOptions& options = {});

// Pair-feature transform preprocessing (the --feature-transform path,
// unverified like --xor-gauss/--symmetry).
//
// Candidates are exact-varset groups of at most 6 variables (order-invariant,
// never windows) with an even variable count n in {4, 6}, i.e. m = n/2 pairs.
// A group is accepted only on exact evidence over all 2^n assignments: its
// truth table must depend only on the m per-pair feature bits for some
// pairing of the variables and per-pair feature types in {XOR, OR, AND}
// (uniform type tried first, then the mixed-type fallback, transliterating
// the verified Python prototype). Groups whose truth table is already
// primitive-affine are left alone (the GF(2) path owns them, exactly as in
// the prototype's greedy preference). An accepted block is rewritten as the
// induced clauses over fresh super-variables s <-> f(a, b) (one per distinct
// (type, a, b) pair), one clause per falsifying feature pattern; for a
// non-affine induced function the block is accepted only when the induced
// clauses are strictly shorter in literals than the block, as in the
// prototype. Soundness never depends on pairing/type order or budgets:
// acceptance is exact factorization, and when no block factors the caller
// falls through to the original clauses unchanged. Detection uses its own
// 2M clause-visit budget (separate from the prim-affine detector's), plus
// group/cluster/combo caps, all fail-open.
struct FeatureTransformResult {
  std::size_t blocks = 0;          // selected feature blocks rewritten
  std::size_t supers = 0;          // distinct super-variables allocated
  std::string feature;             // "xor"/"or"/"and" majority type, "" if none
  std::size_t clauses_before = 0;  // clauses in the input CNF
  std::size_t clauses_after = 0;   // clauses in the transformed CNF
  bool has_transform = false;      // blocks > 0 (transformed is then valid)
  int transformed_vars = 0;        // highest variable id in the transform
  CnfFormula transformed;          // defs + induced clauses + untouched clauses
};

FeatureTransformResult analyze_feature_transform(
    const CnfFormula& cnf, int declared_variables,
    std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::time_point::max(),
    // Cooperative cancel: see analyze_xor_gauss above.
    const std::atomic<bool>* cancel = nullptr);

}  // namespace synsat
