#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <limits>
#include <string>
#include <vector>

namespace synsat {

struct DrupStep;

// Forward DRUP checker, independent of the solver (it shares no code with
// synsat.cpp). Every lemma must be RUP with respect to the input clauses and
// the lemmas before it: assigning its negation and running unit propagation
// must reach a conflict. If a lemma is not RUP, check_drup falls back to a
// RAT (resolution asymmetric tautology) test and accepts the lemma when some
// literal l of it is a RAT witness: for every clause D in the current formula
// containing -l, the resolvent (lemma \ {l}) u (D \ {-l}) is RUP (tautological
// resolvents are skipped, and a root-true -l counts as an opposing unit
// clause). RAT additions are satisfiability-preserving rather than entailed,
// which is exactly what extension variables introduced by factoring need
// (a fresh auxiliary enters in a clause that no RUP test can derive). RUP is
// always tried first, so every proof accepted before this extension is
// accepted along the identical path; the fallback only widens acceptance,
// and only for lemmas that are genuinely RAT-valid. A deletion line
// ("d ...") drops the most recent live clause with the same normalized
// literal set, in both the propagation database and the RAT clause index.
// Hashing is only an index; exact literal equality resolves collisions so
// deletion replay matches the proof. Root-level units are kept after their
// clauses are deleted because they are implied by the input; a RAT-only
// lemma, by contrast, never promotes a literal to that permanent root trail
// or sets a root conflict, because it is sat-preserving, not entailed, and
// promoting it could manufacture a conflict after the lemma is deleted.
// Deleting a clause that is not present is ignored. A proof refutes the
// input when it derives the empty clause, which is RUP exactly when unit
// propagation at the root conflicts.
struct DrupCheckResult {
  bool ok = false;            // every lemma checked was RUP or RAT (see above)
  bool refuted = false;       // the empty clause was derived
  std::size_t lemmas = 0;     // lemmas read
  std::size_t deletions = 0;  // deletion lines that removed a clause
  std::size_t failed_lemma = 0;  // 1-based first non-RUP/non-RAT lemma, 0 if none
  std::size_t checked_lemmas = 0;  // lemmas checked (backward: the refutation's core)
  std::size_t rat_steps = 0;  // lemmas accepted by the RAT fallback (not RUP)
  std::string message;
  // True only when a deadline was supplied and expired before a verdict:
  // ok/refuted are false, failed_lemma is 0 (an abort is not a refutation
  // failure), and message is "deadline exceeded". Distinguishes "ran out
  // of budget" from "proof is wrong" for callers that fall back to an
  // unverified verdict on abort but discard the lane on a bad proof.
  bool aborted = false;
  // True only when a cancel token was supplied and fired before the
  // deadline: aborted is likewise true, failed_lemma is 0, and message
  // is "cancelled". Distinguishes a caller-requested stop (race over /
  // preference wait bound expired: discard the lane like any cancelled
  // lane) from a deadline abort (budget ran out: keep the unverified
  // verdict a caller may fall back to).
  bool cancelled = false;
  // Observational phi counters (construct3 seat07 spec, canonical kept
  // fractions). These fields NEVER influence ok/refuted/failed_lemma or any
  // other verdict field; accept/reject behaviour is bit-identical with or
  // without them. Definitions are mode-specific and exact (no sampling):
  //  - Forward/RAT (check_drup, check_drup_steps): the phi set is every
  //    lemma record attempted (reaching the lemma counter, empty lemma
  //    included, up to and including a first failure; a deadline abort may
  //    omit the in-flight lemma). Totals sum lits (literals as recorded at
  //    intake), canonical text bytes (see canonical_clause_bytes in the
  //    .cpp), and work = delta of RupChecker propagate_visits_ around the
  //    lemma's RUP/RAT acceptance test (added to the total whether the
  //    lemma was accepted or not). Kept sums cover the accepted subset
  //    only, so on success phi_P = phi_S = phi_c = 1.
  //  - Backward (check_drup_backward): the phi set is the lemma items
  //    replayed into the database before the root conflict (the empty
  //    record and post-conflict records count in `lemmas` but have no
  //    item and are excluded here). Work is the backward checker's own
  //    construction visits attributed to a lemma item during the forward
  //    pass: literal examinations in forward_add's open-literal scan plus
  //    watch entries examined in propagate_literal while adding it (so
  //    every non-empty item has work >= its scan count). This is a named
  //    second work model next to the forward implied() model above, never
  //    merged with it. Kept sums cover the cone-marked lemma items as
  //    marked at return time (check() analysis grows the cone during the
  //    backward loop; on success that set is exactly checked_lemmas, on
  //    a mid-loop failure it is the cone marked up to the failure).
  //    backward_check_work additionally sums watch visits inside check()
  //    for cone lemmas only (kept RUP-check work; no total counterpart
  //    exists without forward checking, so it is reported as a count,
  //    never as a fraction).
  // phi_P/phi_S/phi_c are kept/total ratios of the sums above (phi_c is
  // the headline, work-weighted fraction). A zero denominator yields
  // NaN (non-diagnostic), never 0 or 1; denominators are always reported
  // via phi_lemmas_total and the sum_*_total fields. phi_undefined counts
  // phi-set lemmas whose per-lemma work denominator is zero (work == 0);
  // per-lemma fractions are never formed or averaged. RAT lemmas in
  // backward mode are outside this RUP-only checker by design.
  std::size_t phi_lemmas_total = 0;  // phi-set denominator (records/items)
  std::size_t lemmas_kept = 0;       // cone-kept (backward) / accepted (forward)
  std::uint64_t sum_lits_total = 0;
  std::uint64_t sum_lits_kept = 0;
  std::uint64_t sum_bytes_total = 0;
  std::uint64_t sum_bytes_kept = 0;
  std::uint64_t sum_work_total = 0;
  std::uint64_t sum_work_kept = 0;
  std::size_t phi_undefined = 0;  // phi-set lemmas with work == 0
  double phi_P = std::numeric_limits<double>::quiet_NaN();
  double phi_S = std::numeric_limits<double>::quiet_NaN();
  double phi_c = std::numeric_limits<double>::quiet_NaN();
  std::uint64_t backward_check_work = 0;  // backward mode only; see above
};

// Optional deadline (steady_clock): the checker polls it every 1024 proof
// records (lemmas and deletions), once on entry, and throughout any RAT
// fallback work for a lemma (candidate ordering, opposing-clause scans and
// resolvent RUP checks), and stops promptly on expiry with aborted=true.
// The default (time_point::max()) is no deadline: behaviour, counts and
// messages are then identical to the checkpointed pre-deadline behaviour
// apart from the RAT fallback above, so existing callers (e.g.
// --check-proof) are unchanged in shape.
// Optional cancel token (atomic<bool>): polled on the same cadence; when
// set before the deadline the checker stops promptly with aborted=true
// and cancelled=true (message "cancelled"). The default (nullptr) never
// fires, preserving the deadline-only behaviour above bit-for-bit.
DrupCheckResult check_drup(const std::vector<std::vector<int>>& cnf, const std::string& proof,
                           std::chrono::steady_clock::time_point deadline =
                               std::chrono::steady_clock::time_point::max(),
                           const std::atomic<bool>* cancel = nullptr);
DrupCheckResult check_drup(const std::vector<std::vector<int>>& cnf, std::istream& proof,
                           std::chrono::steady_clock::time_point deadline =
                               std::chrono::steady_clock::time_point::max(),
                           const std::atomic<bool>* cancel = nullptr);

// Backward (core-first) refutation check with the same database semantics as
// check_drup: deletions, duplicate handling and persistent root units match.
// A forward pass replays the proof without checking lemmas up to the first
// root conflict. A backward pass then RUP-checks, against the database as it
// stood when each was added, only the lemmas that the conflict depends on,
// marking each check's antecedents (root-unit reasons included) as it goes.
// Every RUP proof check_drup refutes is accepted; this checker is RUP-only
// (a RAT step in the core is rejected here even though check_drup accepts
// it, and rat_steps stays 0). A lemma that the refutation
// never uses is not checked, so an incorrect but unused lemma is accepted, and
// failed_lemma names the first failing core lemma met walking backwards. The
// whole proof is kept in memory. Without an empty clause the result is not ok:
// this checker only certifies refutations.
DrupCheckResult check_drup_backward(const std::vector<std::vector<int>>& cnf,
                                   const std::string& proof);
DrupCheckResult check_drup_backward(const std::vector<std::vector<int>>& cnf,
                                   std::istream& proof);

// Checks a worker's in-memory proof log with duplicate-free additions.
// Unless it refutes the base CNF, every required clause must appear among
// its verified additions. This entry point is deliberately RUP-only (the
// RAT fallback is disabled here): a required exclusion must be entailed by
// the CNF, whereas a RAT step is only satisfiability-preserving, so counting
// a RAT clause as a verified exclusion would be unsound. rat_steps stays 0.
DrupCheckResult check_drup_steps(const std::vector<std::vector<int>>& cnf,
                                const std::vector<DrupStep>& steps,
                                const std::vector<std::vector<int>>& required_clauses);

// Reads a DIMACS CNF with optional "p cnf" header and "c" comments.
// If supplied, the header must precede all clauses and its counts are enforced.
std::vector<std::vector<int>> read_dimacs(const std::string& text);
std::vector<std::vector<int>> read_dimacs(std::istream& input);
// The declared count is -1 for a headerless clause list.
std::vector<std::vector<int>> read_dimacs(std::istream& input, int& declared_variables);

}  // namespace synsat
