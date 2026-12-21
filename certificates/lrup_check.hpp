#pragma once

#include "lrup_proof.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <limits>
#include <streambuf>
#include <string>
#include <vector>

namespace synsat {

// Read-only stream buffer over an existing string, for handing an in-memory
// proof to the checkers without the full copy std::istringstream makes.
// The string must outlive the buffer and stay unmodified while it is read.
// Contract: the buffer is read-only. Callers must not putback/unget through
// it -- that would write through the const_cast below and is undefined
// behavior; the checkers using this buffer do not do so.
class StringReadBuffer : public std::streambuf {
public:
  explicit StringReadBuffer(const std::string& text) {
    char* const begin = const_cast<char*>(text.data());  // never written through
    setg(begin, begin, begin + text.size());
  }
};

// Aggregate DEFINE+GAUSS checker budgets (P2-4), single-sourced here: the
// relevant-clause cache in Replay::add_gauss is step-local (the clause
// database grows between gauss steps, so a proof-wide cache would need
// invalidation), so the total work across a whole proof is bounded instead.
// Scanned clauses are charged once per database clause examined while
// collecting relevant clauses for a distinct primitive set; evaluated
// assignments are charged once per (assignment, relevant clause) evaluation
// in the exhaustive mask loop. Exceeding either cap rejects the proof
// (fail-closed) and is reported distinctly from an invalid proof: the
// result has cap_exceeded=true, cap_name naming the budget hit, and a
// message naming the cap and its limit (see LrupCheckResult). The builder
// in xor_gauss.cpp mirrors the per-equation caps and relies on this
// checker's self-check for these aggregate caps; its own cap semantics are
// unchanged.
inline constexpr std::uint64_t kMaxGaussAggregateScannedClauses = 20000000;
inline constexpr std::uint64_t kMaxGaussAggregateEvaluatedAssignments = 200000000;

struct LrupCheckResult {
  bool ok = false;
  bool refuted = false;
  std::size_t lemmas = 0;
  std::size_t deletions = 0;
  std::size_t failed_line = 0;
  std::string message;
  // True only when a DEFINE+GAUSS aggregate budget stopped the check before
  // a verdict (kMaxGaussAggregateScannedClauses or
  // kMaxGaussAggregateEvaluatedAssignments above): ok/refuted are false and
  // message names the cap hit and its limit. Distinguishes "the checker
  // budget ran out; the proof is neither accepted nor shown invalid" from
  // an invalid proof (cap_exceeded=false, e.g. "gauss equation is not
  // implied by the relevant clauses"). Fail-closed either way: a
  // cap_exceeded result is never ok.
  bool cap_exceeded = false;
  // Which aggregate cap stopped the check when cap_exceeded is true:
  // "gauss aggregate scanned clauses" or "gauss aggregate evaluated
  // assignments"; empty otherwise.
  std::string cap_name;
  // Observational phi/lambda counters (construct3 seat07 spec, canonical
  // kept fractions). These fields NEVER influence ok/refuted/failed_line
  // or any other verdict field, including the DEFINE+GAUSS aggregate caps;
  // accept/reject behaviour is bit-identical with or without them.
  // The phi set is every accepted non-definitional Replay::add (assumed
  // additions and the empty refuting addition included; a failed addition
  // is excluded, so on failure the sums cover the accepted prefix). Per
  // accepted lemma: lits = literals as presented to add(), bytes =
  // canonical text bytes of those literals (see canonical_clause_bytes in
  // the .cpp), work = expanded hint work sum over the hint walk of
  // |C_h| over hinted clauses (stored clause sizes), encoded words =
  // lits + hints + 3 logical LRAT-line tokens (step id, lemma-list 0,
  // hint-list 0; deletions and DEFINE/GAUSS records are not counted in
  // the lambda denominator). Kept sums cover the refutation cone: exact
  // backward marking from the empty addition over the retained per-step
  // hint lists (input clause ids are leaves). phi_P/phi_S/phi_c are
  // kept/total ratios (phi_c, the work-weighted kept fraction, is the
  // headline); they are NaN (non-diagnostic) unless the proof refutes
  // via an empty addition, so a GAUSS-only refutation, a non-refuting
  // ok result, and any early-return failure report counts with NaN
  // fractions -- a zero denominator is never reported as 0 or 1.
  // phi_undefined counts phi-set lemmas with work == 0 (no expanded hint
  // work; per-lemma fractions are never formed or averaged).
  // lambda_expansion = sum_work_total / encoded_proof_words (expanded
  // hint words per encoded proof word), set by finish() and otherwise
  // NaN (also NaN when encoded_proof_words is zero); it is proof-wide
  // and does not depend on the cone.
  std::size_t phi_lemmas_total = 0;  // accepted non-definitional additions
  std::size_t lemmas_kept = 0;       // cone-marked phi-set lemmas
  std::uint64_t sum_lits_total = 0;
  std::uint64_t sum_lits_kept = 0;
  std::uint64_t sum_bytes_total = 0;
  std::uint64_t sum_bytes_kept = 0;
  std::uint64_t sum_work_total = 0;
  std::uint64_t sum_work_kept = 0;
  std::size_t phi_undefined = 0;  // phi-set lemmas with hint work == 0
  std::uint64_t encoded_proof_words = 0;
  double phi_P = std::numeric_limits<double>::quiet_NaN();
  double phi_S = std::numeric_limits<double>::quiet_NaN();
  double phi_c = std::numeric_limits<double>::quiet_NaN();
  double lambda_expansion = std::numeric_limits<double>::quiet_NaN();
};

// Checks the ordered positive-hint subset of ASCII LRAT. A checked empty
// clause covers all requirements. Otherwise each required clause must occur
// among the checked additions, up to literal order and duplicates.
//
// Optional deadline (steady_clock), mirroring check_drup: the checker polls
// it every 1024 proof steps/lines (and inside DEFINE+GAUSS evaluation on
// the existing aggregate counters); expiry fails closed with message
// "deadline exceeded" (ok=false, refuted=false). The default
// (time_point::max()) is no deadline: behaviour, counts and messages are
// then identical to the pre-deadline checker.
LrupCheckResult check_lrup(const std::vector<std::vector<int>>& cnf, std::istream& proof,
                          const std::vector<std::vector<int>>& required = {},
                          std::chrono::steady_clock::time_point deadline =
                              std::chrono::steady_clock::time_point::max());
LrupCheckResult check_lrup_binary(const std::vector<std::vector<int>>& cnf,
                                 std::istream& proof,
                                 const std::vector<std::vector<int>>& required = {});
LrupCheckResult check_lrup_steps(const std::vector<std::vector<int>>& cnf,
                                const std::vector<LrupStep>& proof,
                                const std::vector<std::vector<int>>& required);
LrupCheckResult check_lrup_steps(const std::vector<std::vector<int>>& cnf, const LrupLog& proof,
                                const std::vector<std::vector<int>>& required,
                                std::chrono::steady_clock::time_point deadline =
                                    std::chrono::steady_clock::time_point::max());
// The same check over the input CNF base followed by extension (clause IDs
// count through both), without building the concatenated CNF.
LrupCheckResult check_lrup_steps(const std::vector<std::vector<int>>& base,
                                const std::vector<std::vector<int>>& extension,
                                const std::vector<LrupStep>& proof,
                                const std::vector<std::vector<int>>& required);
LrupCheckResult check_lrup_steps(const std::vector<std::vector<int>>& base,
                                const std::vector<std::vector<int>>& extension,
                                const LrupLog& proof,
                                const std::vector<std::vector<int>>& required,
                                const std::vector<std::uint64_t>& assumed = {});

// Parses an ASCII LRUP trace and translates absolute clause IDs to the
// relative references used by LrupStep. The returned steps are not checked.
std::vector<LrupStep> read_lrup_steps(std::istream& proof, std::size_t input_clauses);

// Parses exactly line_count records from a containing stream, leaving the next
// record available to the caller. Used by the multi-part cube certificate reader.
std::vector<LrupStep> read_lrup_steps(std::istream& proof, std::size_t input_clauses,
                                     std::size_t line_count);

}  // namespace synsat
