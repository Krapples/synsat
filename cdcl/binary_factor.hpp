#pragma once

#include "competitive_search.hpp"  // synsat::CnfFormula

#include <atomic>
#include <chrono>
#include <cstddef>

namespace synsat {

// Kissat-style binary-clause factorization (binary bounded variable
// addition), transliterated from the verified Python prototype
// (factorize.py / FINDINGS.md, derived from Kissat 4.0.4 src/factor.c).
//
// Choose factor literals F = {f0..f_{k-1}} (k >= 2, original variables
// only) and quotient literals Q = {q1..qm} such that every binary clause
// (fi OR qj) is present. Replace those k*m binary clauses by
//     (e OR fi)   for every i        [dividers]
//     (-e OR qj)  for every j        [quotients]
// with e a fresh variable allocated above max(declared_variables, max
// clause variable). Net binary clauses: k*m -> k+m; reduction
// r(k, m) = (k-1)*m - k. A block is applied only when its best prefix
// has r > bound (Kissat parity: bound = 0 by default).
//
// Soundness: this is a conservative extension, not a gate equivalence.
// The canonical extension e := AND_i (not fi) extends every model of the
// original formula to the transformed one, and every model of the
// transformed formula projects to a model of the original: resolving
// (e|fi) with (-e|qj) gives (fi|qj) back. Hence transformed UNSAT
// implies original UNSAT (unverified: the transformed clauses carry no
// proof against the original), and transformed SAT is accepted only
// after projection/repair verifies against the original clauses.
// No factorization records are needed for repair for exactly that reason.
//
// Heuristic (exact prototype logic): binary-clause adjacency over
// literals (edge multiplicities collapsed in the adjacency sets but
// tracked in a live multiset, see below); first factors scheduled by
// descending binary degree; the chain greedily appends the literal
// maximising the number of surviving quotients it is adjacent to
// (tie-break: larger degree, then smaller literal); every prefix length
// is evaluated and the largest-reduction prefix wins. Passes repeat to a
// fixpoint, at most `passes` of them. The final clause list is rebuilt
// from the LIVE binary multiset, so an edge added by an earlier
// factorization and removed by a later one never reappears (the staged
// multiset discipline; rebuilding as original-minus-removed plus
// all-added would resurrect such edges).
//
// Budgets: a per-pass neighbor-scan budget of
// max(2M, 20 * B) neighbor visits (B = binary clause count; 0 selects
// this default). Exhaustion fails open: the current chain is abandoned
// and the rest of the pass stops, but factorizations already applied
// stay applied -- a partial factorization is still a conservative
// extension, so soundness never depends on the budget.
//
// Optional deadline (default: none = time_point::max, behavior identical
// to the unbounded analysis): checked every 1024 neighbor scans, at
// every schedule candidate and every 1024 schedule-build entries, after
// the schedule sort, at each pass/setup boundary, and every 1024 emitted
// clauses in the rebuild. On expiry the current chain is abandoned
// (never mid-block-application, where the live adjacency/multiset would
// be inconsistent), all remaining passes stop, and NO factorization is
// returned (aux_vars/applications reset, has_transform false,
// deadline_exceeded set; transformed is left EMPTY on a deadline bail --
// copying the input CNF cost ~1s on sembuster_4200-class inputs, blowing
// the deadline being honoured. transformed is valid only when
// has_transform, as every caller checks; without a deadline expiry the
// no-transform path still returns transformed == input):
// materializing the blocks applied so far via the staged rebuild costs
// seconds on dense multi-million-clause inputs (live-multiset copy +
// per-clause hash emits) and would blow through the very deadline being
// enforced, and deadline-truncated transforms are discarded by callers
// anyway. (The scan-budget path below is unchanged: without a deadline,
// budget exhaustion still returns the partial factorization, which is
// sound for exactly the reason above.) The setup scan needs the same
// bail for a second reason: if the deadline expires while the
// adjacency/multiset are still being built from the input, they are
// incomplete and rebuilding from them would drop clauses.
struct BinaryFactorOptions {
  long long bound = 0;                 // apply only blocks with reduction > bound
  int passes = 3;                      // schedule passes to fixpoint (<= this many)
  int max_factors = 12;                // chain length cap (prototype default)
  bool factors_original_only = true;   // chain factors: original variables only
  int min_degree_first = 2;            // schedule literals with binary degree >= this
  std::size_t neighbor_scan_budget = 0;  // 0: max(2M, 20*B) per pass
};

struct BinaryFactorResult {
  std::size_t aux_vars = 0;              // divider variables allocated
  std::size_t applications = 0;          // blocks rewritten (== aux_vars)
  std::size_t binary_before = 0;         // binary clauses in the input CNF
  std::size_t binary_after = 0;          // binary clauses in the transformed CNF
  std::size_t clauses_before = 0;        // clauses in the input CNF
  std::size_t clauses_after = 0;         // clauses in the transformed CNF
  bool has_transform = false;            // aux_vars > 0 (transformed is then valid)
  bool budget_exhausted = false;         // a pass stopped early on the scan budget
  bool deadline_exceeded = false;        // stopped early on the optional deadline
  int transformed_vars = 0;              // highest variable id in the transform
  double seconds = 0;                    // wall time of this analysis
  CnfFormula transformed;                // rebuilt CNF (valid when has_transform;
                                         // == input when no transform without a
                                         // deadline bail, empty on deadline bail)
};

BinaryFactorResult analyze_binary_factor(
    const CnfFormula& cnf, int declared_variables,
    const BinaryFactorOptions& options = {},
    std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::time_point::max(),
    // Cooperative cancel (detector prologue fix): when non-null and set,
    // in-loop deadline checks bail exactly as on deadline expiry
    // (deadline_exceeded set, partial transform discarded). Nullptr
    // preserves historical behavior.
    const std::atomic<bool>* cancel = nullptr);

}  // namespace synsat
