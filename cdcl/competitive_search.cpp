#include "binary_factor.hpp"
#include "competitive_search.hpp"
#include "farkas.hpp"
#include "formula_id.hpp"
#include "drup_check.hpp"
#include "external_process.hpp"
#include "memory_info.hpp"  // process/available memory (lane memory guard)
#include "progress_output.hpp"
#include "temp_file.hpp"
#include "worker_seed.hpp"
#include "xor_gauss.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <iostream>
#include <iterator>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace synsat {
namespace {

using Clause = std::vector<int>;
constexpr int kSpecialistVariableLimit = 250000;
// Mirrors kMaxDenseVariable in synsat.cpp/main.cpp (kissat capture cap).
constexpr int kMaxDenseVariable = 1 << 24;
constexpr std::size_t kPreprocessLiteralLimit = 250000;
constexpr auto kUnseen = std::numeric_limits<std::size_t>::max();
// ProbSAT selection base: a candidate literal is sampled with probability
// proportional to pow(kProbSatBase, -weighted_break) (the standard ProbSAT
// break-only term; the PAWS-lite make term below multiplies it by
// pow(kProbSatBase, weighted_make), i.e. a softmax over the PAWS
// make-break score). 2.3 is the usual ProbSAT base for random SAT.
constexpr double kProbSatBase = 2.3;
// PAWS-lite clause weights: start at 1.0, +1.0 (capped) on smoothing, and
// halved wholesale (rescaled) whenever the cap is hit, which bounds growth
// while preserving relative weights.
constexpr double kPawsClauseWeightCap = 100.0;
constexpr std::size_t kPawsSmoothIntervalFlips = 1000;  // flips without improvement
constexpr unsigned kPawsSmoothPercent = 30;              // 0.3 probability, per 1000 draws

struct LaneAdmissionTicket {
  bool admitted = false;  // guarded by the race's admission_mutex
};

// RAII lane-slot guard: releasing (on every lane-thread exit path) hands
// the slot to the highest-priority queued lane, or frees it if the race is
// over. Takes admission_mutex WITHOUT the race mutex; stop_all() takes it
// while holding the race mutex, so the only lock order ever taken is
// race-mutex -> admission_mutex.
struct LaneSlotGuard {
  std::mutex* admission_mutex_ptr = nullptr;
  std::condition_variable* admission_cv_ptr = nullptr;
  std::deque<std::shared_ptr<LaneAdmissionTicket>>* admission_queue_ptr = nullptr;
  std::size_t* admission_running_ptr = nullptr;
  const std::atomic<bool>* stop_ptr = nullptr;
  bool holds_slot = false;
  ~LaneSlotGuard() {
    if (!holds_slot) return;
    std::lock_guard<std::mutex> lock(*admission_mutex_ptr);
    if (!stop_ptr->load(std::memory_order_relaxed) && !admission_queue_ptr->empty()) {
      auto next = admission_queue_ptr->front();
      admission_queue_ptr->pop_front();
      next->admitted = true;  // slot transfers; running count unchanged
    } else if (*admission_running_ptr > 0) {
      --*admission_running_ptr;
    }
    admission_cv_ptr->notify_all();
  }
};

// Liveness/budget snapshot of the kissat-proof lane, published by the
// lane itself (own leaf mutex: never held while taking the race mutex;
// readers take it only briefly to copy the fields). The factored
// lane's winner thread reads it at decision time to estimate whether
// waiting for the proof lane fits the race budget (preference logic in
// launch() below). Phase 3 is published by the launch wrapper when the
// lane's search returns, whatever the outcome.
struct KissatProofProgress {
  std::mutex mutex;
  int phase = 0;  // 0 = not solving yet, 1 = solve subprocess running,
                  // 2 = transcode/check phase, 3 = search returned
  bool solve_deadline_finite = false;
  std::chrono::steady_clock::time_point solve_deadline{};
  double check_estimate_seconds = 0;  // lane's records/20000 estimate (phase 2)
};

// Environment value lookup (empty when unset / unreadable), shared by
// the kissat lane env gates below.
std::string kissat_lane_env_value(const char* name) {
#ifdef _WIN32
  char* value = nullptr;
  std::size_t size = 0;
  if (_dupenv_s(&value, &size, name) != 0 || !value) return {};
  const std::string text(value);
  std::free(value);
  return text;
#else
  const char* value = std::getenv(name);
  return value ? std::string(value) : std::string{};
#endif
}

// Env kill-switch for the proof-lane preference (same any-process A/B
// pattern as the lane kill switches in main.cpp; checked here too so
// direct library callers honour it without CLI wiring).
bool kissat_proof_preference_env_killed() {
  return kissat_lane_env_value("SYNSAT_NO_KISSAT_PROOF_PREFERENCE") == "1" ||
         kissat_lane_env_value("SYNSAT_EXPERIMENT_NO_KISSAT_PROOF_PREFERENCE") == "1";
}

// Minimum remaining race budget (seconds) for admitting the kissat
// proof lane. Default 0 = admit whenever any budget remains.
// Derivation: the old >=90s gate guaranteed solve (capped at 70% of
// remaining at lane start, kissat_lane_search_impl) + transcode + check
// fit the reserved tail, but it was derived for the ~60s-solve class
// (constraints_16: 60 / 0.7 ~= 86s, rounded up to 90s) and instance-
// blindly declines fast-solve/long-check instances (factorize @60:
// unfactored solve ~19s, transcode ~3.4s, check ~29-31s at the measured
// ~26-27k records/s, total ~52s -- yet 60s < 90s, so the lane never
// launched and preference could not fire). Since Wave 91 the DRUP
// check is deadline-cancellable (poll every 1024 records; abort returns
// the UNSAT unverified), the 70% solve cap still bounds the solve, and
// the preference wrapper keeps the factored verdict on fell_back, so
// no phase overruns the race deadline by more than one poll batch and
// a hopeless lane costs at most the remaining budget (one core to its
// solve cap, a waiting preference to the deadline), never the verdict.
// SYNSAT_KISSAT_PROOF_MIN_BUDGET_S overrides for A/B (e.g. =90 restores
// the old guarantee gate); unparsable or negative values fall back to
// the default. Unlimited races (no finite deadline) always admit:
// remaining budget is unbounded.
constexpr double kKissatProofLaneMinBudgetSeconds = 0.0;
double kissat_proof_lane_min_budget_seconds() {
  const std::string text =
      kissat_lane_env_value("SYNSAT_KISSAT_PROOF_MIN_BUDGET_S");
  if (text.empty()) return kKissatProofLaneMinBudgetSeconds;
  try {
    std::size_t consumed = 0;
    const double value = std::stod(text, &consumed);
    if (consumed != text.size() || !std::isfinite(value) || value < 0.0)
      return kKissatProofLaneMinBudgetSeconds;
    return value;
  } catch (...) {
    return kKissatProofLaneMinBudgetSeconds;
  }
}

// Fraction of the remaining race budget granted to the kissat-proof
// lane's solve subprocess (the rest is left for transcode+check).
// Default 0.7 (unchanged). SYNSAT_KISSAT_PROOF_FRACTION overrides for
// A/B; finite values outside [0.05, 1.0] are clamped to that range and
// unparsable/non-finite values are ignored, both with a stderr note.
constexpr double kKissatProofLaneSolveFraction = 0.7;
double kissat_proof_lane_solve_fraction() {
  const std::string text =
      kissat_lane_env_value("SYNSAT_KISSAT_PROOF_FRACTION");
  if (text.empty()) return kKissatProofLaneSolveFraction;
  try {
    std::size_t consumed = 0;
    const double value = std::stod(text, &consumed);
    if (consumed != text.size() || !std::isfinite(value)) {
      SynchronizedStderrLine()
          << "c kissat-proof-lane fraction env SYNSAT_KISSAT_PROOF_FRACTION="
          << text << " invalid; ignoring, using "
          << kKissatProofLaneSolveFraction << "\n";
      return kKissatProofLaneSolveFraction;
    }
    if (value < 0.05 || value > 1.0) {
      const double clamped = value < 0.05 ? 0.05 : 1.0;
      SynchronizedStderrLine()
          << "c kissat-proof-lane fraction env SYNSAT_KISSAT_PROOF_FRACTION="
          << text << " out of range [0.05, 1.0]; clamping to " << clamped
          << "\n";
      return clamped;
    }
    return value;
  } catch (...) {
    SynchronizedStderrLine()
        << "c kissat-proof-lane fraction env SYNSAT_KISSAT_PROOF_FRACTION="
        << text << " invalid; ignoring, using "
        << kKissatProofLaneSolveFraction << "\n";
    return kKissatProofLaneSolveFraction;
  }
}

// Preference-wait bound (see the decision in launch()): a preference
// wait is entered only when the factored win itself took at least
// kKissatProofPreferenceMinFactoredWinSeconds of wall time
// (race-entry -> decision), and is then capped at
//   min(remaining budget to the race deadline,
//       max(kKissatProofPreferenceWaitFloorSeconds,
//           kKissatProofPreferenceWaitFactor * factored-win-wall)).
// Derivation (recapture6 evidence at the Wave-98 HEAD): with the
// proof-lane admission gate at 0, adv_gc_n100_k10's factored lane won
// in 0.615s but the preference then waited 41.4s for a proof lane
// that could only fell back (its 70% solve cap at a 60s limit),
// turning a 0.615s unverified win into 42.057s total. A sub-5s win is
// already cheap; the proof lane's remaining solve+transcode+check
// tail is never worth an unbounded-relative wait, so cheap wins
// never wait. For a win that expensive in wall time, the proof lane
// (same instance, unfactored solve plus transcode+check tail) gets
// a wait proportional to the win it is being traded against: 2.0x
// the factored wall, floored at 5s (the floor is non-binding while
// the >=5s win gate stands -- 2.0*5s = 10s -- and is kept so the
// formula stays sane if the gate is ever lowered), and never past
// the race deadline. factorize @60s: win ~23s, cap =
// min(~37s remaining, ~46s) = ~37s against an actual
// transcode+check wait of ~26-34s, so it still converts; @120s:
// cap ~44s against a ~34s wait, still converts. At the cap the
// factored worker sets the proof lane's dedicated stop token
// (kissat_proof_stop): the external solve is killed, and the
// transcode/check phases poll the same token, so the lane returns
// promptly and the wrapper resolves fell_back on the factored
// verdict, recording the actual wait_seconds. No env override: the
// SYNSAT_NO_KISSAT_PROOF_PREFERENCE kill-switch (preference fully
// off) is the opt-out, unchanged.
constexpr double kKissatProofPreferenceMinFactoredWinSeconds = 5.0;
constexpr double kKissatProofPreferenceWaitFloorSeconds = 5.0;
constexpr double kKissatProofPreferenceWaitFactor = 2.0;

int variable(int literal) { return std::abs(literal) - 1; }
std::size_t index(int literal) { return 2 * static_cast<std::size_t>(variable(literal)) + (literal < 0); }

bool valid_model(const CnfFormula& cnf, const std::vector<int>& model, int variables) {
  if (model.size() != static_cast<std::size_t>(variables)) return false;
  for (int v = 0; v < variables; ++v)
    if (model[v] != v + 1 && model[v] != -(v + 1)) return false;
  return std::all_of(cnf.begin(), cnf.end(), [&](const Clause& clause) {
    return std::any_of(clause.begin(), clause.end(), [&](int lit) {
      return model[variable(lit)] == lit;
    });
  });
}

CnfSearchResult two_sat(const CnfFormula& cnf, int variables) {
  const auto size = 2 * static_cast<std::size_t>(variables);
  std::vector<std::vector<std::size_t>> edges(size), reverse(size);
  const auto add = [&](std::size_t from, std::size_t to) {
    edges[from].push_back(to);
    reverse[to].push_back(from);
  };
  for (const auto& clause : cnf) {
    if (clause.empty()) {
      CnfSearchResult out;
      out.status = Result::Unsat;
      out.method = "2-sat";
      return out;
    }
    const auto a = index(clause.front()), b = index(clause.back());
    add(a ^ 1, b);
    if (a != b) add(b ^ 1, a);
  }

  std::vector<std::uint8_t> seen(size);
  std::vector<std::size_t> order;
  std::vector<std::pair<std::size_t, std::size_t>> stack;
  order.reserve(size);
  for (std::size_t start = 0; start < size; ++start) {
    if (seen[start]) continue;
    seen[start] = 1;
    stack.emplace_back(start, 0);
    while (!stack.empty()) {
      auto& [node, next] = stack.back();
      if (next == edges[node].size()) {
        order.push_back(node);
        stack.pop_back();
      } else {
        const auto to = edges[node][next++];
        if (!seen[to]) {
          seen[to] = 1;
          stack.emplace_back(to, 0);
        }
      }
    }
  }
  std::vector<std::size_t> component(size, kUnseen), pending;
  std::size_t current = 0;
  for (auto at = order.rbegin(); at != order.rend(); ++at) {
    if (component[*at] != kUnseen) continue;
    component[*at] = current;
    pending.push_back(*at);
    while (!pending.empty()) {
      const auto node = pending.back();
      pending.pop_back();
      for (auto to : reverse[node])
        if (component[to] == kUnseen) {
          component[to] = current;
          pending.push_back(to);
        }
    }
    ++current;
  }
  CnfSearchResult result;
  result.status = Result::Sat;
  result.method = "2-sat";
  for (int v = 0; v < variables; ++v) {
    const auto pos = component[2 * v], neg = component[2 * v + 1];
    if (pos == neg) {
      CnfSearchResult out;
      out.status = Result::Unsat;
      out.method = "2-sat";
      return out;
    }
    result.model.push_back(pos > neg ? v + 1 : -(v + 1));
  }
  return result;
}

CnfSearchResult horn_sat(const CnfFormula& cnf, int variables) {
  std::vector<std::vector<std::size_t>> when_true(variables);
  std::vector<std::size_t> remaining(cnf.size(), 0), queue;
  std::vector<int> head(cnf.size(), 0);
  CnfSearchResult result;
  result.status = Result::Sat;
  result.model.assign(static_cast<std::size_t>(variables), 0);
  result.method = "horn";
  for (int v = 0; v < variables; ++v) result.model[v] = -(v + 1);
  for (std::size_t id = 0; id < cnf.size(); ++id) {
    for (int lit : cnf[id]) {
      if (lit > 0) head[id] = lit;
      else {
        when_true[variable(lit)].push_back(id);
        ++remaining[id];
      }
    }
    if (!remaining[id]) queue.push_back(id);
  }
  for (std::size_t i = 0; i < queue.size(); ++i) {
    const int lit = head[queue[i]];
    if (!lit) {
      CnfSearchResult out;
      out.status = Result::Unsat;
      out.method = "horn";
      return out;
    }
    if (result.model[variable(lit)] == lit) continue;
    result.model[variable(lit)] = lit;
    for (auto id : when_true[variable(lit)])
      if (--remaining[id] == 0) queue.push_back(id);
  }
  return result;
}

CnfSearchResult specialize(const CnfFormula& cnf, int variables,
                           std::chrono::steady_clock::time_point deadline =
                               std::chrono::steady_clock::time_point::max(),
                           const std::atomic<bool>* cancel = nullptr) {
  if (variables > kSpecialistVariableLimit) return {};
  const bool has_deadline =
      deadline != std::chrono::steady_clock::time_point::max();
  // Cooperative cancel (detector prologue fix): rides the same bail as
  // deadline expiry -- a set flag discards the partial scan.
  const auto past_limit = [&] {
    return (cancel != nullptr && cancel->load(std::memory_order_relaxed)) ||
           (has_deadline && std::chrono::steady_clock::now() >= deadline);
  };
  bool binary = true, horn = true;
  std::size_t seen = 0;
  for (const auto& clause : cnf) {
    if ((++seen & 1023) == 0 && past_limit()) return {};
    binary &= clause.size() <= 2;
    if (horn)
      horn = std::count_if(clause.begin(), clause.end(), [](int lit) { return lit > 0; }) <= 1;
    if (!binary && !horn) return {};
  }
  if (past_limit()) return {};
  if (binary) return two_sat(cnf, variables);
  return horn_sat(cnf, variables);
}

// OR-pair XOR specialist: an inconsistent GF(2) system refutes the formula.
// That UNSAT is UNVERIFIED (the equations have no RUP derivation), exactly as
// on main's sequential --xor-gauss path; a consistent or equation-free system
// yields no verdict and the remaining search proceeds undisturbed. The
// detector's own visit budget bounds this pre-check's cost (~2M clause visits
// worst case, ms-scale on OR-pair instances), so no small_formula gate is
// needed to bound the waste on huge inputs. Callers that need a proof must
// discard this verdict and re-solve with proof recording (main does that via
// its existing competitive fallback).
// GE harvest (round2-05 s2): copy detector work counters into Stats.
void add_ge_to_stats(Stats& s, const XorGaussResult& g) {
  s.ge_rows_touched += g.ge_rows_touched;
  s.ge_row_entries_scanned += g.ge_row_entries_scanned;
  s.ge_wordops += g.ge_wordops;
  s.ge_det_visits_prim += g.ge_det_visits_prim;
  s.ge_det_visits_win += g.ge_det_visits_win;
  s.ge_abstain_cap_visits_prim += g.ge_abstain_cap_visits_prim;
  s.ge_abstain_cap_visits_win += g.ge_abstain_cap_visits_win;
  s.ge_abstain_matrix_cap += g.ge_abstain_matrix_cap;
}

CnfSearchResult xor_gauss_specialist(const CnfFormula& cnf,
                                     XorGaussResult* byproduct = nullptr,
                                     std::chrono::steady_clock::time_point deadline =
                                         std::chrono::steady_clock::time_point::max(),
                                     const std::atomic<bool>* cancel = nullptr,
                                     std::string_view gf2_expected_formula_id = {},
                                     CompetitiveSearchOptions::Gf2ProofMode gf2_mode =
                                         CompetitiveSearchOptions::Gf2ProofMode::kNone,
                                     int declared_variables = 0,
                                     std::chrono::steady_clock::time_point builder_deadline =
                                         std::chrono::steady_clock::time_point::max()) {
  const auto gauss = analyze_xor_gauss(cnf, 0, 6, 200000, deadline, cancel);
  if (byproduct != nullptr) *byproduct = gauss;
  if (!gauss.inconsistent) return {};
  CnfSearchResult result;
  result.status = Result::Unsat;
  result.method = "xor-gauss";
  result.xor_blocks = gauss.blocks;
  result.xor_super_vars = gauss.super_vars;
  result.xor_rank = gauss.rank;
  result.xor_prim_blocks = gauss.prim_blocks;
  result.xor_prim_vars = gauss.prim_vars;
  result.xor_prim_rank = gauss.prim_rank;
  add_ge_to_stats(result.stats, gauss);
  // Step-1 GF(2) builder retain: when the caller requested an LRUP proof
  // (--lrup text or binary), run the existing self-checked sequential
  // builders here under the RACE deadline (not the detector deadline) and
  // return a verdict only on builder success. Any builder failure, cap,
  // deadline expiry, or cancel abstains ({}), so the stage falls through
  // to the race / sequential CDCL exactly as a consistent system does --
  // never an unverified verdict dressed as proof-backed. Format matrix
  // mirrors the sequential precedent (main.cpp): prim -> LRUP text or
  // binary; super-only -> DEFINE+GAUSS text only (binary abstains).
  if (gf2_mode != CompetitiveSearchOptions::Gf2ProofMode::kNone) {
    const bool cancelled =
        cancel != nullptr && cancel->load(std::memory_order_relaxed);
    if (cancelled) return {};
    XorGaussProofOptions builder_options;
    builder_options.deadline = builder_deadline;
    if (gauss.prim_inconsistent) {
      XorGaussProofResult built =
          build_xor_gauss_prim_proof(cnf, builder_options);
      const bool cancelled_after =
          cancel != nullptr && cancel->load(std::memory_order_relaxed);
      if (!built.proof_available || cancelled_after) {
        result.gf2_proof_failure =
            built.failure.empty() ? "prim_builder_unavailable" : built.failure;
        return {};
      }
      result.gf2_proof_retained = true;
      result.gf2_proof_kind = "prim";
      result.gf2_proof_log = std::move(built.proof);
      result.gf2_proof_inputs = cnf.size();
      result.gf2_system = "prim";
      result.gf2_dependency_size = built.dependency_size;
      return result;
    }
    if (gf2_mode == CompetitiveSearchOptions::Gf2ProofMode::kLrupBinary) {
      result.gf2_proof_failure = "super_binary_unavailable";
      return {};
    }
    XorGaussSuperProofResult built =
        build_xor_gauss_super_proof(cnf, builder_options, declared_variables);
    const bool cancelled_after =
        cancel != nullptr && cancel->load(std::memory_order_relaxed);
    if (!built.proof_available || cancelled_after) {
      result.gf2_proof_failure =
          built.failure.empty() ? "super_builder_unavailable" : built.failure;
      return {};
    }
    result.gf2_proof_retained = true;
    result.gf2_proof_kind = "super";
    result.gf2_super_text = std::move(built.text);
    result.gf2_proof_inputs = cnf.size();
    result.gf2_system = "super";
    result.gf2_dependency_size = built.dependency_size;
    return result;
  }
  // GF(2) Tier-C (integration prototype): only when the caller bound this
  // race CNF to an expected formula id. The producer re-runs detection
  // and the in-process checker re-derives every cited equation from the
  // race clauses; gf2_verified is set ONLY on checker PASS bound to that
  // id (the sole proof-backed path for this lane, gated again in main).
  // Any abstention/rejection leaves the historical unverified verdict
  // untouched. A cancel arriving during the build voids the verification
  // (the caller also re-checks the stop token before accepting).
  if (!gf2_expected_formula_id.empty()) {
    XorGaussProofOptions tierc_options;
    tierc_options.deadline = deadline;
    const Gf2TierCResult tierc = build_gf2_tierc_certificate(cnf, tierc_options);
    const bool cancelled =
        cancel != nullptr && cancel->load(std::memory_order_relaxed);
    if (tierc.available && !cancelled) {
      result.gf2_verified = true;
      result.gf2_formula_id = std::string(gf2_expected_formula_id);
      result.gf2_formula_id_original = std::string(gf2_expected_formula_id);
      result.gf2_system = tierc.system;
      result.gf2_dependency_size = tierc.dependency_size;
      result.gf2_work = tierc.work;
    } else if (!tierc.failure.empty()) {
      result.gf2_abstain_reason = tierc.failure;
    } else {
      result.gf2_abstain_reason = "tierc_unavailable";
    }
  }
  return result;
}

// Partition-Farkas lane: detector (producer) + native exact checker
// over the ORIGINAL cnf handed to competitive_search. Soundness never
// depends on the detector: a verdict is returned ONLY on a checker
// PASS (ok+refuted) whose certificate is bound to expected_id (the
// caller's formula_id_hex over this exact cnf); every other outcome --
// detector ABSTAIN (any FarkasLimits overflow), checker reject, empty
// expected id, oversized input -- yields UNKNOWN (no verdict), exactly
// like xor-gauss abstention. Hard caps: a cheap total-literal pre-gate
// bounds the detector's graph scans, then FarkasLimits defaults bound
// primary literals (20000), Bron-Kerbosch cliques (5000) and BK word
// work (1e8); cap overflow inside the detector abstains wholesale.
// The detector has no internal cancel token, so this runs as a lane
// thread (race) or a detector-budget stage (sequential), never as a
// synchronous prologue ahead of the baseline lanes.
// Staged fallback (same lane, same farkas_lane gate -- no separate
// flag/env): when the v1 partition detector abstains, run
// detect_staged_farkas under the identical pre-gate and FarkasLimits{}
// caps, bind its certificate to expected_id, and gate the verdict on
// check_farkas_staged (segments re-derived exactly, T-EQ1 premises
// enumerated from the CNF, caps fail closed). A staged PASS fills the
// SAME trust fields as v1 (farkas_verified/ids/D/Z/margin) plus the
// staged audit fields (R/B/Zeff/W); main.cpp's construction site is
// therefore unchanged.
// Weighted fallback (same lane, same farkas_lane gate -- no separate
// flag/env; SYNSAT_NO_FARKAS_LANE kills all three channels): when v1
// AND staged both abstain, run detect_weighted_farkas under the
// identical 2M-literal pre-gate and FarkasLimits{} caps. Weighted
// certs are ordinary v1 certs, so the verdict gates on the existing
// check_farkas PASS bound to expected_id (exact race CNF); a PASS
// fills the SAME trust fields as v1 plus the weighted audit fields.
CnfSearchResult farkas_lane_search(const CnfFormula& cnf,
                                   const std::string& expected_id,
                                   bool retain_cert_text = false) {
  const auto started = std::chrono::steady_clock::now();
  CnfSearchResult result;
  result.method = "farkas-lane";
  const auto finish = [&](const std::string& outcome) {
    if (outcome.rfind("abstain_", 0) == 0) {
      result.farkas_abstain_reason = outcome.substr(8);
      result.farkas_abstain_n = 1;
    }
    result.farkas_seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started)
            .count();
    SynchronizedStderrLine()
        << "c farkas-lane outcome=" << outcome
        << " verified=" << (result.farkas_verified ? 1 : 0)
        << " staged=" << (result.farkas_staged ? 1 : 0)
        << " weighted=" << (result.farkas_weighted ? 1 : 0)
        << " wcoords=" << result.farkas_weighted_coordinates
        << " wwork=" << result.farkas_weighted_work
        << " wreason="
        << (result.farkas_weighted_reason.empty() ? "-" : result.farkas_weighted_reason)
        << " D=" << result.farkas_cited << " Z=" << result.farkas_nnz
        << " R=" << result.farkas_rows << " B=" << result.farkas_bits
        << " Zeff=" << result.farkas_eff_nnz << " W=" << result.farkas_work
        << " margin=" << result.farkas_margin
        << " seconds=" << result.farkas_seconds << '\n';
    return result;
  };
  // Step-1 cert-text retain (gated on the caller option): serialize the
  // checker-PASS certificate only when retention was requested, failing
  // closed above the kissat-lane 256 MiB retain cap (empty text then
  // discards in main.cpp exactly as before this wiring). Serialization
  // is pure formatting of an already checker-verified certificate;
  // main.cpp re-checks the written bytes bound to the race CNF id.
  constexpr std::size_t kFarkasCertRetainCapBytes = 256u * 1024u * 1024u;
  const auto retain_cert = [&](std::string text, const char* format) {
    if (!retain_cert_text || text.size() > kFarkasCertRetainCapBytes) return;
    result.farkas_cert_text = std::move(text);
    result.farkas_cert_format = format;
  };
  if (expected_id.empty()) return finish("abstain_no_expected_id");
  std::uint64_t total_lits = 0;
  for (const auto& clause : cnf) {
    total_lits += clause.size();
    if (total_lits > 2000000ULL) return finish("abstain_cap_literals");
  }
  const FarkasDetection det = detect_partition_farkas(cnf, FarkasLimits{});
  if (det.kind != FarkasDetectionKind::kRefuted) {
    // Staged fallback: identical caps discipline above (2M-literal
    // pre-gate already passed, same FarkasLimits{}), ABSTAIN on any
    // detector overflow/missing piece, verdict only on a staged
    // checker PASS bound to expected_id (exact race CNF id).
    const FarkasStagedDetection sdet =
        detect_staged_farkas(cnf, FarkasLimits{});
    if (sdet.kind != FarkasStagedDetectionKind::kRefuted) {
      // Weighted fallback: only when v1+staged both abstained, under
      // the identical pre-gate/caps; verdict only on check_farkas PASS.
      const FarkasDetection wdet =
          detect_weighted_farkas(cnf, FarkasLimits{});
      result.farkas_weighted_reason = wdet.reason;
      result.farkas_weighted_coordinates = wdet.weighted_coordinates;
      result.farkas_weighted_work = wdet.weighted_work;
      if (wdet.kind != FarkasDetectionKind::kRefuted)
        return finish("abstain_" + det.reason + "_staged_" + sdet.reason +
                      "_weighted_" + wdet.reason);
      FarkasCertificate wcert = wdet.certificate;
      wcert.has_formula_id = true;
      wcert.formula_id_original = expected_id;
      const FarkasCheckResult wchk = check_farkas(cnf, wcert, expected_id);
      if (!wchk.ok || !wchk.refuted)
        return finish("checker_reject_weighted_" + wchk.message);
      result.status = Result::Unsat;
      result.farkas_verified = true;
      result.farkas_weighted = true;
      result.farkas_formula_id = wchk.formula_id_original;
      result.farkas_formula_id_original = expected_id;
      result.farkas_cited = wchk.cited;
      result.farkas_nnz = wchk.nnz;
      result.farkas_margin = wchk.margin;
      retain_cert(write_farkas_certificate(wcert), "farkas-v1");
      return finish("refuted_verified_weighted");
    }
    FarkasStagedCertificate scert = sdet.certificate;
    scert.has_formula_id = true;
    scert.formula_id_original = expected_id;
    const FarkasStagedCheckResult schk =
        check_farkas_staged(cnf, scert, expected_id);
    if (!schk.ok || !schk.refuted)
      return finish("checker_reject_staged_" + schk.message);
    result.status = Result::Unsat;
    result.farkas_verified = true;
    result.farkas_staged = true;
    result.farkas_formula_id = schk.formula_id_original;
    result.farkas_formula_id_original = expected_id;
    result.farkas_cited = schk.cited;
    result.farkas_nnz = schk.nnz;
    result.farkas_margin = schk.margin;
    result.farkas_rows = schk.rows;
    result.farkas_bits = schk.bits;
    result.farkas_eff_nnz = schk.eff_nnz;
    result.farkas_work = schk.work;
    retain_cert(write_farkas_staged_certificate(scert), "farkas-staged");
    return finish("refuted_verified_staged");
  }
  FarkasCertificate cert = det.certificate;
  cert.has_formula_id = true;
  cert.formula_id_original = expected_id;
  const FarkasCheckResult chk = check_farkas(cnf, cert, expected_id);
  if (!chk.ok || !chk.refuted) return finish("checker_reject_" + chk.message);
  result.status = Result::Unsat;
  result.farkas_verified = true;
  result.farkas_formula_id = chk.formula_id_original;
  result.farkas_formula_id_original = expected_id;
  result.farkas_cited = chk.cited;
  result.farkas_nnz = chk.nnz;
  result.farkas_margin = chk.margin;
  retain_cert(write_farkas_certificate(cert), "farkas-v1");
  return finish("refuted_verified");
}

bool small_formula(const CnfFormula& cnf, int variables) {
  if (variables > kSpecialistVariableLimit || cnf.size() > kPreprocessLiteralLimit) return false;
  std::size_t literals = 0;
  for (const auto& clause : cnf) {
    if (clause.size() > kPreprocessLiteralLimit - literals) return false;
    literals += clause.size();
  }
  return true;
}

// ---------------------------------------------------------------------------
// Router shadow fingerprint (wave 41): a fused O(literals) scan labeling the
// instance with the W41-C prototype tiers (prototype.py route(), ported
// verbatim). OBSERVABILITY ONLY in this wave: the label is logged and
// carried on the result; no lane admission or ordering depends on it yet.
// Definitions mirror the prototype exactly:
//   occ_med: median occurrence count over occurring variables only;
//   dom_len/dom_frac: most frequent clause length (ties -> smallest);
//   xor2/xor3: census groups -- clauses of length 2/3 with distinct
//     variables, grouped by exact sorted variable set, qualifying when
//     exactly 2^(k-1) distinct sign masks appear and every forbidden
//     assignment has the same parity (one XOR equation per group);
//   gf2_inconsistent: sparse GF(2) elimination over the census equations
//     (skipped -> false when >30000 equations or >30000 variables, as in
//     the prototype's None case);
//   pair_max: max co-occurrence count of an unordered variable pair --
//     positional pairs for length 2/3 clauses, all pairs over distinct
//     variables for length 4..12, sorted-adjacent pairs beyond that;
//     emission-capped at 4M (paircapped: pair_max is then a lower bound
//     and pair-based rules abstain).
// ---------------------------------------------------------------------------
struct RouterFingerprint {
  std::uint64_t vars = 0;
  std::uint64_t clauses = 0;
  std::uint64_t lits = 0;
  double avglen = 0;
  double fracbin = 0;
  std::uint64_t xor2 = 0;
  std::uint64_t xor3 = 0;
  std::uint64_t occmax = 0;
  std::uint64_t occmed = 0;
  std::uint64_t dom_len = 0;
  double dom_frac = 0;
  std::uint64_t pairmax = 0;
  bool paircapped = false;
  bool small = false;
  bool gf2_inconsistent = false;
  // H1: true when the census GF(2) elimination bailed on its work cap or
  // deadline/cancel poll; gf2_inconsistent is then "unavailable" (false),
  // exactly like the >30000-equation/variable prototype skips.
  bool gf2_capped = false;
  double seconds = 0;
};

struct RouterTier {
  const char* rule;
  const char* tier;
  const char* reason;
};

// Tier rules in prototype order. `prim_inconsistent` is the census GF(2)
// result OR the xor-gauss detector's prim inconsistency (byproduct); a
// proof request forces ABSTAIN before any rule is consulted.
RouterTier eval_router_tier(const RouterFingerprint& f, bool prim_inconsistent,
                            bool proof_requested) {
  if (proof_requested) return {"R-PLAIN", "ABSTAIN", "proof_request"};
  if (prim_inconsistent) return {"R-XOR-REFUTE", "COMMIT", "gf2_inconsistent_census"};
  if (f.clauses >= 2'000'000 ||
      (f.avglen >= 2.9 && f.fracbin >= 0.98 && f.occmed >= 500))
    return {"R-EASY-DECLINE", "SLICE", "easy_class"};
  if (f.clauses != 0 && 4.0 * static_cast<double>(f.xor3) / static_cast<double>(f.clauses) >= 0.20 &&
      f.lits > 250'000)
    return {"R-XOR-DENSE", "LOG", "xor3_dense_logonly"};
  const std::uint64_t med = std::max<std::uint64_t>(1, f.occmed);
  if (f.dom_frac >= 0.90 && f.dom_len >= 4 && f.dom_len <= 8 && f.occmed >= 100 &&
      static_cast<double>(f.occmax) <= 1.05 * static_cast<double>(med) && f.fracbin < 0.05)
    return {"R-FEATURE", "SLICE", "dominant_len_proxy"};
  if (f.small && f.fracbin >= 0.90 &&
      static_cast<double>(f.occmax) <= 1.5 * static_cast<double>(med) && f.vars <= 2000)
    return {"R-SYM", "SLICE", "php_amo_shape"};
  if (f.fracbin >= 0.90 && f.vars >= 1000)
    return {"R-BINFACT", "SLICE", "binary_dense_proxy"};
  if (!f.paircapped && f.pairmax >= 1000 && f.avglen >= 10)
    return {"R-PAIRHUB", "LOG", "pair_hub_logonly"};
  return {"R-PLAIN", "ABSTAIN", "no_rule"};
}

RouterFingerprint compute_router_fingerprint(
    const CnfFormula& cnf, int variables,
    std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::time_point::max(),
    const std::atomic<bool>* cancel = nullptr) {
  const auto started = std::chrono::steady_clock::now();
  RouterFingerprint f;
  f.vars = static_cast<std::uint64_t>(variables);
  f.clauses = cnf.size();
  std::unordered_map<int, std::uint64_t> occ;
  std::unordered_map<std::size_t, std::uint64_t> lenhist;
  std::unordered_map<std::uint64_t, std::uint64_t> pairs;
  std::uint64_t emissions = 0;
  constexpr std::uint64_t kPairEmissionCap = 4'000'000;
  struct CensusEntry {
    int v[3];
    std::uint8_t mask;
    std::uint8_t k;
  };
  std::vector<CensusEntry> census;
  const auto add_pair = [&](int a, int b) {
    if (a == b || f.paircapped) return;
    if (++emissions > kPairEmissionCap) {
      f.paircapped = true;
      return;
    }
    const std::uint64_t key =
        (static_cast<std::uint64_t>(static_cast<std::uint32_t>(a)) << 32) |
        static_cast<std::uint32_t>(b);
    const std::uint64_t count = ++pairs[key];
    if (count > f.pairmax) f.pairmax = count;
  };
  std::vector<int> distinct;
  for (const auto& clause : cnf) {
    const std::size_t len = clause.size();
    f.lits += len;
    ++lenhist[len];
    if (len == 2) ++f.fracbin;  // temporarily counts binary clauses
    for (int lit : clause) ++occ[lit < 0 ? -lit : lit];
    // Pair co-occurrence.
    if (len >= 2 && !f.paircapped) {
      if (len == 2) {
        int a = clause[0] < 0 ? -clause[0] : clause[0];
        int b = clause[1] < 0 ? -clause[1] : clause[1];
        if (a > b) std::swap(a, b);
        add_pair(a, b);
      } else if (len == 3) {
        int a[3];
        for (int i = 0; i < 3; ++i) a[i] = clause[i] < 0 ? -clause[i] : clause[i];
        for (int i = 0; i < 2; ++i)
          for (int j = i + 1; j < 3; ++j) {
            int x = a[i], y = a[j];
            if (x > y) std::swap(x, y);
            add_pair(x, y);
          }
      } else {
        distinct.clear();
        distinct.reserve(len);
        for (int lit : clause) distinct.push_back(lit < 0 ? -lit : lit);
        std::sort(distinct.begin(), distinct.end());
        distinct.erase(std::unique(distinct.begin(), distinct.end()), distinct.end());
        if (len <= 12) {
          for (std::size_t i = 0; i + 1 < distinct.size() && !f.paircapped; ++i)
            for (std::size_t j = i + 1; j < distinct.size() && !f.paircapped; ++j)
              add_pair(distinct[i], distinct[j]);
        } else {
          for (std::size_t i = 0; i + 1 < distinct.size() && !f.paircapped; ++i)
            add_pair(distinct[i], distinct[i + 1]);
        }
      }
    }
    // XOR census (length 2/3, distinct variables only).
    if (len == 2 || len == 3) {
      std::array<std::pair<int, int>, 3> items{};  // (|var|, bit: lit > 0)
      bool duplicate = false;
      for (std::size_t i = 0; i < len; ++i) {
        const int lit = clause[i];
        items[i] = {lit < 0 ? -lit : lit, lit > 0 ? 1 : 0};
        for (std::size_t j = 0; j < i; ++j)
          if (items[j].first == items[i].first) duplicate = true;
      }
      if (!duplicate) {
        std::sort(items.begin(), items.begin() + static_cast<std::ptrdiff_t>(len));
        CensusEntry entry{};
        entry.k = static_cast<std::uint8_t>(len);
        entry.mask = 0;
        for (std::size_t i = 0; i < len; ++i) {
          entry.v[i] = items[i].first;
          if (items[i].second) entry.mask = static_cast<std::uint8_t>(entry.mask | (1u << i));
        }
        census.push_back(entry);
      }
    }
  }
  f.fracbin = f.clauses != 0 ? static_cast<double>(f.fracbin) / static_cast<double>(f.clauses) : 0;
  f.avglen = f.clauses != 0 ? static_cast<double>(f.lits) / static_cast<double>(f.clauses) : 0;
  f.small = variables <= 250000 && f.lits <= 250000;
  // Dominant clause length (ties -> smallest length).
  std::uint64_t dom_count = 0;
  for (const auto& [len, count] : lenhist) {
    if (count > dom_count || (count == dom_count && len < f.dom_len)) {
      dom_count = count;
      f.dom_len = len;
    }
  }
  f.dom_frac = f.clauses != 0 ? static_cast<double>(dom_count) / static_cast<double>(f.clauses) : 0;
  // Occurrence max/median over occurring variables.
  if (!occ.empty()) {
    std::vector<std::uint64_t> values;
    values.reserve(occ.size());
    for (const auto& [var, count] : occ) {
      (void)var;
      values.push_back(count);
      if (count > f.occmax) f.occmax = count;
    }
    std::sort(values.begin(), values.end());
    const std::size_t n = values.size();
    f.occmed = n % 2 != 0 ? values[n / 2] : (values[n / 2 - 1] + values[n / 2]) / 2;
  }
  // Census groups -> XOR equations.
  struct Equation {
    std::array<int, 3> vars;
    std::uint8_t k;
    int rhs;
  };
  std::vector<Equation> equations;
  if (!census.empty()) {
    std::sort(census.begin(), census.end(), [](const CensusEntry& a, const CensusEntry& b) {
      if (a.k != b.k) return a.k < b.k;
      for (int i = 0; i < a.k; ++i)
        if (a.v[i] != b.v[i]) return a.v[i] < b.v[i];
      return a.mask < b.mask;
    });
    census.erase(std::unique(census.begin(), census.end(),
                             [](const CensusEntry& a, const CensusEntry& b) {
                               if (a.k != b.k || a.mask != b.mask) return false;
                               for (int i = 0; i < a.k; ++i)
                                 if (a.v[i] != b.v[i]) return false;
                               return true;
                             }),
                 census.end());
    for (std::size_t i = 0; i < census.size();) {
      std::size_t j = i + 1;
      while (j < census.size()) {
        const auto& a = census[i];
        const auto& b = census[j];
        bool same = a.k == b.k;
        for (int t = 0; same && t < a.k; ++t) same = a.v[t] == b.v[t];
        if (!same) break;
        ++j;
      }
      const CensusEntry& group = census[i];
      const std::size_t need = std::size_t{1} << (group.k - 1);
      if (j - i == need) {
        int parity = -1;
        bool constant = true;
        for (std::size_t t = i; t < j; ++t) {
          int p = 0;
          for (int bit = 0; bit < group.k; ++bit)
            p ^= 1 - ((census[t].mask >> bit) & 1);
          if (parity < 0) parity = p;
          else if (p != parity) constant = false;
        }
        if (constant) {
          Equation eq{};
          eq.k = group.k;
          eq.rhs = 1 ^ parity;
          for (int t = 0; t < group.k; ++t) eq.vars[static_cast<std::size_t>(t)] = group.v[t];
          equations.push_back(eq);
          if (group.k == 2) ++f.xor2;
          else ++f.xor3;
        }
      }
      i = j;
    }
  }
  // Sparse GF(2) elimination over the census equations (prototype caps).
  if (!equations.empty() && equations.size() <= 30000) {
    std::vector<int> all_vars;
    all_vars.reserve(equations.size() * 2);
    for (const auto& eq : equations)
      for (int t = 0; t < eq.k; ++t) all_vars.push_back(eq.vars[static_cast<std::size_t>(t)]);
    std::sort(all_vars.begin(), all_vars.end());
    all_vars.erase(std::unique(all_vars.begin(), all_vars.end()), all_vars.end());
    if (all_vars.size() <= 30000) {
      std::unordered_map<int, std::pair<std::vector<int>, int>> pivots;
      const auto symdiff = [](const std::vector<int>& a, const std::vector<int>& b) {
        std::vector<int> out;
        out.reserve(a.size() + b.size());
        std::size_t i = 0, j = 0;
        while (i < a.size() && j < b.size()) {
          if (a[i] < b[j]) out.push_back(a[i++]);
          else if (b[j] < a[i]) out.push_back(b[j++]);
          else { ++i; ++j; }
        }
        while (i < a.size()) out.push_back(a[i++]);
        while (j < b.size()) out.push_back(b[j++]);
        return out;
      };
      // H1 work/deadline cap: the 30000-equation/variable gate bounds size,
      // not work -- symdiff fill-in is worst-case cubic. Charge every
      // symdiff's literal moves (a.size()+b.size(), charged BEFORE running
      // it, so overshoot is at most one symdiff) against a hard work cap,
      // and poll the caller's deadline/cancel token every ~8192 charged
      // moves. Bail = fingerprint reports GF(2) unavailable
      // (gf2_inconsistent stays false, gf2_capped set), the same fail-open
      // path as the size gates above. The router is shadow observability
      // only (no lane/verdict selection reads gf2_inconsistent except the
      // logged tier label), so a bail degrades fingerprint quality at
      // worst; it can never flip a routing verdict to a wrong answer.
      constexpr std::uint64_t kGf2MaxWork = 50'000'000;
      constexpr std::uint64_t kGf2PollWork = 8192;
      std::uint64_t gf2_work = 0;
      std::uint64_t gf2_since_poll = 0;
      bool gf2_capped = false;
      const auto gf2_expired = [&] {
        if (cancel != nullptr && cancel->load(std::memory_order_relaxed))
          return true;
        return deadline != std::chrono::steady_clock::time_point::max() &&
               std::chrono::steady_clock::now() >= deadline;
      };
      for (const auto& eq : equations) {
        if (gf2_capped) break;
        std::vector<int> cur(eq.vars.begin(), eq.vars.begin() + eq.k);
        int rhs = eq.rhs;
        while (!cur.empty()) {
          const int pivot_var = cur.back();
          const auto it = pivots.find(pivot_var);
          if (it == pivots.end()) {
            pivots.emplace(pivot_var, std::make_pair(std::move(cur), rhs));
            break;
          }
          const std::uint64_t step =
              static_cast<std::uint64_t>(cur.size() + it->second.first.size());
          gf2_work += step;
          gf2_since_poll += step;
          bool over = gf2_work > kGf2MaxWork;
          if (!over && gf2_since_poll >= kGf2PollWork) {
            gf2_since_poll = 0;
            over = gf2_expired();
          }
          if (over) {
            gf2_capped = true;
            break;
          }
          cur = symdiff(cur, it->second.first);
          rhs ^= it->second.second;
        }
        if (gf2_capped) break;
        if (cur.empty() && rhs != 0) {
          f.gf2_inconsistent = true;
          break;
        }
      }
      f.gf2_capped = gf2_capped;
    }
  }
  f.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
  return f;
}

struct ClauseHash {
  std::size_t operator()(const Clause& clause) const {
    std::size_t hash = clause.size();
    for (int lit : clause)
      hash ^= std::hash<int>{}(lit) + 0x9e3779b9u + (hash << 6) + (hash >> 2);
    return hash;
  }
};

// Shrink the working formula while retaining fixed values for model recovery.
bool simplify(CnfFormula& cnf, std::vector<int>& fixed) {
  std::vector<std::vector<std::size_t>> occurrences(fixed.size() * 2);
  std::vector<std::size_t> remaining(cnf.size());
  std::vector<std::uint8_t> satisfied(cnf.size());
  std::vector<int> units;
  for (std::size_t id = 0; id < cnf.size(); ++id) {
    if (cnf[id].empty()) return false;
    for (int lit : cnf[id]) {
      if (fixed[variable(lit)] == lit) {
        satisfied[id] = 1;
        break;
      }
      if (!fixed[variable(lit)]) {
        occurrences[index(lit)].push_back(id);
        ++remaining[id];
      }
    }
    if (satisfied[id]) continue;
    if (!remaining[id]) return false;
    if (remaining[id] == 1)
      for (int lit : cnf[id])
        if (!fixed[variable(lit)]) { units.push_back(lit); break; }
  }
  for (std::size_t i = 0; i < units.size(); ++i) {
    const int lit = units[i];
    auto& value = fixed[variable(lit)];
    if (value == -lit) return false;
    if (value == lit) continue;
    value = lit;
    for (auto id : occurrences[index(lit)]) satisfied[id] = 1;
    for (auto id : occurrences[index(-lit)]) {
      if (satisfied[id]) continue;
      if (--remaining[id] == 0) return false;
      if (remaining[id] == 1)
        for (int other : cnf[id])
          if (!fixed[variable(other)]) { units.push_back(other); break; }
    }
  }
  std::vector<std::uint8_t> signs(fixed.size());
  for (std::size_t id = 0; id < cnf.size(); ++id)
    if (!satisfied[id])
      for (int lit : cnf[id])
        if (!fixed[variable(lit)]) signs[variable(lit)] |= lit < 0 ? 2 : 1;
  for (std::size_t v = 0; v < fixed.size(); ++v) {
    const int lit = static_cast<int>(v + 1);
    if (signs[v] == 1) fixed[v] = lit;
    if (signs[v] == 2) fixed[v] = -lit;
  }
  std::size_t write = 0;
  for (std::size_t id = 0; id < cnf.size(); ++id) {
    if (satisfied[id]) continue;
    auto& clause = cnf[id];
    if (std::any_of(clause.begin(), clause.end(), [&](int lit) {
          return fixed[variable(lit)] == lit;
        })) continue;
    std::erase_if(clause, [&](int lit) { return fixed[variable(lit)] != 0; });
    if (write != id) cnf[write] = std::move(clause);
    ++write;
  }
  cnf.resize(write);
  return true;
}

// Use inexpensive occurrence counts to propose swaps. Verify each proposed
// automorphism against the actual reduced clause set before adding a cut.
Clause find_symmetry_cut(const CnfFormula& cnf, int variables, std::size_t& effort,
                         const std::atomic<bool>& stop) {
  std::vector<std::array<int, 2>> counts(variables);
  std::unordered_set<Clause, ClauseHash> clauses(cnf.begin(), cnf.end());
  std::size_t work = 0;
  for (const auto& c : cnf) {
    work += c.size();
    for (int lit : c) ++counts[variable(lit)][lit < 0];
  }
  if (!work) return {};
  std::map<std::array<int, 2>, std::vector<int>> by_counts;
  Clause image, candidate;
  const auto verifies = [&](int a, int b, bool negate) {
    if (stop.load(std::memory_order_relaxed) || effort < work) return false;
    effort -= work;
    for (const auto& clause : cnf) {
      image.clear();
      bool changed = false;
      for (int lit : clause) {
        const int v = std::abs(lit);
        if (v != a && v != b) {
          image.push_back(lit);
          continue;
        }
        changed = true;
        int replacement = v == a ? b : a;
        if ((lit < 0) != negate) replacement = -replacement;
        image.push_back(replacement);
      }
      if (changed) {
        std::sort(image.begin(), image.end());
        if (!clauses.contains(image)) return false;
      }
    }
    return true;
  };
  for (int v = 0; v < variables && effort >= work; ++v) {
    if (stop.load(std::memory_order_relaxed)) break;
    const auto signature = counts[v];
    if (signature[0] + signature[1] == 0) continue;
    const int a = v + 1;
    candidate.assign({-a});
    if (signature[0] == signature[1] && !clauses.contains(candidate) && verifies(a, a, true))
      return candidate;
    const auto ordinary = by_counts.find(signature);
    if (ordinary != by_counts.end())
      for (int b : ordinary->second) {
        if (effort < work || stop.load(std::memory_order_relaxed)) return {};
        candidate.assign({-a, b});
        if (!clauses.contains(candidate) && verifies(a, b, false)) return candidate;
      }
    const auto opposite = by_counts.find({signature[1], signature[0]});
    if (opposite != by_counts.end())
      for (int b : opposite->second) {
        if (effort < work || stop.load(std::memory_order_relaxed)) return {};
        candidate.assign({-a, -b});
        if (!clauses.contains(candidate) && verifies(a, b, true)) return candidate;
      }
    by_counts[signature].push_back(a);
  }
  return {};
}

CnfFormula symmetry_preprocess(const CnfFormula& original, int variables,
                               const std::atomic<bool>& stop) {
  CnfFormula cnf;
  cnf.reserve(original.size());
  for (auto clause : original) {
    std::sort(clause.begin(), clause.end());
    clause.erase(std::unique(clause.begin(), clause.end()), clause.end());
    if (std::none_of(clause.begin(), clause.end(), [&](int lit) {
          return lit < 0 && std::binary_search(clause.begin(), clause.end(), -lit);
        })) cnf.push_back(std::move(clause));
  }
  std::sort(cnf.begin(), cnf.end());
  cnf.erase(std::unique(cnf.begin(), cnf.end()), cnf.end());
  std::vector<int> fixed(variables);
  std::size_t effort = 2'000'000;
  for (int round = 0; round < 24 && !stop.load(std::memory_order_relaxed); ++round) {
    if (!simplify(cnf, fixed)) return {{}};
    if (round == 23) break;
    Clause cut = find_symmetry_cut(cnf, variables, effort, stop);
    if (cut.empty()) break;
    cnf.push_back(std::move(cut));
  }
  for (int lit : fixed) if (lit) cnf.push_back({lit});
  return cnf;
}

// ProbSAT+PAWS-lite local search (replaces the former blind uniform flip).
//
// Each iteration picks a uniformly random unsatisfied clause, evaluates its
// distinct variables on the fly by scanning the occurrence lists, and flips
// one of them sampled with probability proportional to
// pow(kProbSatBase, make_weight - break_weight): the ProbSAT break term
// pow(base, -break_weight) times the PAWS make term pow(base, make_weight)
// (with all makes equal this is exactly pure ProbSAT). break_weight is the
// sum of PAWS clause weights over clauses that flipping would make
// unsatisfied (currently satisfied only by the opposite literal, and not
// also containing this literal -- tautologies never break); make_weight is
// the sum over currently-unsatisfied clauses flipping would satisfy.
// Weights start at 1.0; PAWS smoothing (see below) raises unsatisfied
// clauses' weights, which biases later picks away from repeatedly broken
// clauses. The best assignment seen (fewest unsatisfied clauses) is kept;
// after a long stagnation the search restores it and perturbs ~1% of
// variables. The legacy seed 0x59414c53 is kept when no seed is requested, as are
// the small_formula gate, the 1M effort budget (cost units now also charge
// the candidate scans and the best-assignment copy/rebuild, so the budget
// stays comparable), and the stop/reduced_ready early exits.
CnfSearchResult local_search(const CnfFormula& cnf, int variables,
                             const std::atomic<bool>& stop,
                             const std::atomic<bool>& reduced_ready,
                             std::uint64_t seed) {
  if (!small_formula(cnf, variables)) return {};
  std::mt19937 rng(0x59414c53);
  if (seed) {
    std::seed_seq material{static_cast<std::uint32_t>(seed),
                           static_cast<std::uint32_t>(seed >> 32)};
    rng.seed(material);
  }
  std::vector<int> model(variables);
  for (int v = 0; v < variables; ++v) model[v] = (rng() & 1) ? v + 1 : -(v + 1);
  std::vector<std::vector<std::size_t>> occurs(model.size() * 2);
  std::vector<std::size_t> count(cnf.size()), position(cnf.size(), kUnseen), unsatisfied;
  std::vector<double> clause_weight(cnf.size(), 1.0);
  const auto add_unsatisfied = [&](std::size_t id) {
    position[id] = unsatisfied.size();
    unsatisfied.push_back(id);
  };
  std::size_t total_literals = 0;
  for (std::size_t id = 0; id < cnf.size(); ++id) {
    if (cnf[id].empty()) return {};
    total_literals += cnf[id].size();
    for (int lit : cnf[id]) {
      occurs[index(lit)].push_back(id);
      count[id] += model[variable(lit)] == lit;
    }
    if (!count[id]) add_unsatisfied(id);
  }
  std::size_t effort = 1'000'000;
  std::vector<int> best_model = model;
  std::size_t best_unsatisfied = unsatisfied.size();
  std::size_t flips_since_improvement = 0;
  const std::size_t stagnation_limit =
      std::max<std::size_t>(10000, 10 * model.size());
  const std::size_t rebuild_cost = total_literals + model.size() + 1;
  struct Candidate {
    int literal = 0;
    double break_weight = 0.0;  // weighted break (PAWS clause weights)
    double make_weight = 0.0;   // weighted make
    std::size_t break_count = 0;  // unweighted break (same scans)
    std::size_t make_count = 0;   // unweighted make
  };
  while (!unsatisfied.empty() && !stop.load(std::memory_order_relaxed) &&
         !reduced_ready.load(std::memory_order_relaxed)) {
    const auto& clause = cnf[unsatisfied[rng() % unsatisfied.size()]];
    // Distinct variables of the chosen clause (duplicates carry no extra
    // candidate: flipping the variable flips all copies at once). Linear
    // dedupe for ordinary clause widths, sort+unique for wide clauses.
    std::vector<int> candidate_literals;
    candidate_literals.reserve(clause.size());
    if (clause.size() > 32) {
      candidate_literals = clause;
      std::sort(candidate_literals.begin(), candidate_literals.end(),
                [](int a, int b) {
                  const int va = std::abs(a), vb = std::abs(b);
                  return va != vb ? va < vb : a < b;
                });
      candidate_literals.erase(
          std::unique(candidate_literals.begin(), candidate_literals.end(),
                      [](int a, int b) { return std::abs(a) == std::abs(b); }),
          candidate_literals.end());
    } else {
      for (int lit : clause) {
        const int var = std::abs(lit);
        if (std::none_of(candidate_literals.begin(), candidate_literals.end(),
                         [var](int other) { return std::abs(other) == var; }))
          candidate_literals.push_back(lit);
      }
    }
    // Break/make per candidate by scanning occurrence lists. Occurrence
    // lists are in increasing clause-id order (built clause by clause), so
    // runs of one clause id are the duplicate literals of that clause:
    // a clause breaks iff its true-literal count equals the run length of
    // the opposite literal and it does not also contain this literal
    // (tautology check via binary search in the other occurrence list).
    std::vector<Candidate> candidates;
    candidates.reserve(candidate_literals.size());
    std::size_t scan_cost = 1;
    for (int lit : candidate_literals) {
      Candidate candidate;
      candidate.literal = lit;
      const auto& breaking = occurs[index(-lit)];
      const auto& making = occurs[index(lit)];
      scan_cost += breaking.size() + making.size();
      for (std::size_t i = 0; i < breaking.size();) {
        std::size_t j = i + 1;
        while (j < breaking.size() && breaking[j] == breaking[i]) ++j;
        const auto id = breaking[i];
        if (count[id] == j - i &&
            !std::binary_search(making.begin(), making.end(), id)) {
          candidate.break_weight += clause_weight[id];
          ++candidate.break_count;
        }
        i = j;
      }
      for (std::size_t i = 0; i < making.size();) {
        std::size_t j = i + 1;
        while (j < making.size() && making[j] == making[i]) ++j;
        const auto id = making[i];
        if (!count[id]) {
          candidate.make_weight += clause_weight[id];
          ++candidate.make_count;
        }
        i = j;
      }
      candidates.push_back(candidate);
    }
    // Sampling weights, normalized by the maximum score so the largest
    // weight is 1.0 and pow() can neither overflow nor underflow to all 0.
    double max_score = -std::numeric_limits<double>::infinity();
    for (const auto& candidate : candidates)
      max_score = std::max(max_score, candidate.make_weight - candidate.break_weight);
    std::vector<double> weights;
    weights.reserve(candidates.size());
    double total_weight = 0.0;
    for (const auto& candidate : candidates) {
      const double weight =
          std::pow(kProbSatBase, candidate.make_weight - candidate.break_weight - max_score);
      weights.push_back(weight);
      total_weight += weight;
    }
    int literal = candidates.front().literal;
    {
      const double draw =
          std::uniform_real_distribution<double>(0.0, total_weight)(rng);
      double cumulative = 0.0;
      for (std::size_t i = 0; i < candidates.size(); ++i) {
        cumulative += weights[i];
        if (draw < cumulative) {
          literal = candidates[i].literal;
          break;
        }
      }
    }
    const auto& now_false = occurs[index(-literal)];
    const auto& now_true = occurs[index(literal)];
    const auto cost = scan_cost + now_false.size() + now_true.size();
    if (cost > effort) break;
    effort -= cost;
    model[variable(literal)] = literal;
    for (auto id : now_false)
      if (--count[id] == 0) add_unsatisfied(id);
    for (auto id : now_true)
      if (count[id]++ == 0) {
        const auto at = position[id];
        unsatisfied[at] = unsatisfied.back();
        position[unsatisfied[at]] = at;
        unsatisfied.pop_back();
        position[id] = kUnseen;
      }
    if (unsatisfied.size() < best_unsatisfied) {
      best_unsatisfied = unsatisfied.size();
      best_model = model;
      flips_since_improvement = 0;
      effort -= std::min(effort, model.size());  // charge the assignment copy
    } else {
      ++flips_since_improvement;
    }
    if (unsatisfied.empty()) break;
    // PAWS smoothing: after every kPawsSmoothInterval flips with no
    // improvement, with probability 0.3 raise every currently-unsatisfied
    // clause's weight by 1 (capped; hitting the cap rescales -- halves --
    // all weights). Clause weights otherwise persist across restarts.
    if (flips_since_improvement >= kPawsSmoothIntervalFlips &&
        flips_since_improvement % kPawsSmoothIntervalFlips == 0 &&
        rng() % 1000 < kPawsSmoothPercent) {
      bool capped = false;
      for (auto id : unsatisfied) {
        clause_weight[id] = std::min(clause_weight[id] + 1.0, kPawsClauseWeightCap);
        capped |= clause_weight[id] >= kPawsClauseWeightCap;
      }
      if (capped)
        for (double& weight : clause_weight) weight *= 0.5;
    }
    // Stagnation restart: restore the best assignment and perturb ~1% of
    // variables, then rebuild the satisfaction counts from scratch.
    if (flips_since_improvement >= stagnation_limit) {
      if (effort < rebuild_cost) break;
      effort -= rebuild_cost;
      model = best_model;
      if (!model.empty()) {
        const std::size_t perturb = std::max<std::size_t>(1, model.size() / 100);
        for (std::size_t i = 0; i < perturb; ++i) {
          int& lit = model[rng() % model.size()];
          lit = -lit;
        }
      }
      std::fill(count.begin(), count.end(), 0);
      unsatisfied.clear();
      std::fill(position.begin(), position.end(), kUnseen);
      for (std::size_t id = 0; id < cnf.size(); ++id) {
        for (int lit : cnf[id]) count[id] += model[variable(lit)] == lit;
        if (!count[id]) add_unsatisfied(id);
      }
      flips_since_improvement = 0;
      if (unsatisfied.size() < best_unsatisfied) {
        best_unsatisfied = unsatisfied.size();
        best_model = model;
      }
    }
  }
  if (unsatisfied.empty()) {
    CnfSearchResult out;
    out.status = Result::Sat;
    out.model = std::move(model);
    out.method = "local-search";
    return out;
  }
  return {};
}

CnfSearchResult solve_formula(Solver& solver, const CnfFormula& cnf, int variables,
                             const char* method, const std::atomic<bool>& stop) {
  if (stop.load(std::memory_order_relaxed)) return {};
  if (variables) solver.set_variable_scope(variables, {});
  for (const auto& clause : cnf) {
    if (stop.load(std::memory_order_relaxed)) return {};
    if (!solver.add_clause(clause)) break;
  }
  const auto result = solver.solve();
  CnfSearchResult out;
  out.status = result;
  out.model = solver.model();
  out.stats = solver.stats();
  out.method = method;
  return out;
}

// Solve with a pre-check bound: a finite deadline interrupts the solver at
// expiry (the caller then applies the usual deadline-discard rule); with no
// deadline an optional conflict limit bounds the solve (0 = unbounded,
// mirroring the sequential solve it stands in for).
CnfSearchResult solve_bounded(Solver& solver, const CnfFormula& clauses, int vars,
                              const char* method,
                              std::chrono::steady_clock::time_point deadline,
                              std::uint64_t conflict_limit,
                              const ProgressCallback& progress_callback = {}) {
  if (progress_callback) solver.set_progress_callback(progress_callback);
  const std::atomic<bool> no_stop{false};
  std::mutex timer_mutex;
  std::condition_variable timer_wake;
  bool timer_done = false;
  std::thread timer;
  if (deadline != std::chrono::steady_clock::time_point::max()) {
    timer = std::thread([&] {
      std::unique_lock<std::mutex> lock(timer_mutex);
      if (!timer_wake.wait_until(lock, deadline, [&] { return timer_done; }))
        solver.interrupt();
    });
  } else if (conflict_limit) {
    solver.set_limits(conflict_limit, 0);
  }
  auto result = solve_formula(solver, clauses, vars, method, no_stop);
  {
    std::lock_guard<std::mutex> lock(timer_mutex);
    timer_done = true;
  }
  timer_wake.notify_all();
  if (timer.joinable()) timer.join();
  return result;
}

// Project a model onto vars 1..variables (dropping super-variables and
// any other id above the declared range), filling
// variables the source model left unset with the negative literal. Also
// reports which declared variables the source model actually assigned.
std::vector<int> project_model(const std::vector<int>& model, int variables,
                               std::vector<char>* assigned) {
  std::vector<int> projected(static_cast<std::size_t>(variables));
  if (assigned) assigned->assign(static_cast<std::size_t>(variables) + 1, 0);
  for (int v = 0; v < variables; ++v) projected[static_cast<std::size_t>(v)] = -(v + 1);
  for (int lit : model) {
    const int var = lit < 0 ? -lit : lit;
    if (var < 1 || var > variables) continue;
    projected[static_cast<std::size_t>(var - 1)] = lit;
    if (assigned) (*assigned)[static_cast<std::size_t>(var)] = 1;
  }
  return projected;
}

// Pair-feature transform lane: mirror of main's sequential
// --feature-transform path and of binary_factor_finish below. An exact
// pair-feature factorization rewrites detected blocks over fresh
// super-variables; the transformed CNF is solved with a dedicated Solver
// through the same configure() callback a portfolio worker gets (parity
// with the sequential path, which uses configure() alone). Transformed
// UNSAT is a sound but UNVERIFIED verdict (method "feature-transform"),
// exactly like xor-gauss; transformed SAT is only returned once the
// projected model verifies against the original CNF (repair-solving with
// the projected assignments as units when the projection alone does not
// verify). Anything else -- an interrupted/limit-stopped solve, or an
// unrepairable projection -- yields no verdict and the remaining search
// proceeds undisturbed, but the UNKNOWN result carries the lane's stats
// (satsuma_lane_finish parity) so race aggregates report the work done
// instead of a feature-transform:0 lane.
// `stop`, when given, is the portfolio stop flag: checked before the
// repair solve so a losing lane goes quiet promptly (the main solve in
// the portfolio lane runs on a solver stop_all() interrupts).
CnfSearchResult feature_transform_finish(
    const CnfFormula& cnf, int variables,
    std::chrono::steady_clock::time_point deadline,
    const FeatureTransformResult& feature, CnfSearchResult result,
    const std::atomic<bool>* stop = nullptr,
    const ProgressCallback& progress_callback = {}) {
  result.method = "feature-transform";
  result.feature_blocks = feature.blocks;
  result.feature_supers = feature.supers;
  result.formula_id_solved =
      formula_id_hex(feature.transformed_vars, feature.transformed);
  // No-verdict exits preserve the lane's stats on an UNKNOWN result
  // (satsuma_lane_finish parity): the launch wrapper records stats from
  // UNKNOWN results without claiming a win or ending the race, and the
  // sequential callers discard UNKNOWN results either way.
  const auto no_verdict = [&]() {
    CnfSearchResult unknown;
    unknown.status = Result::Unknown;
    unknown.stats = result.stats;
    unknown.method = "feature-transform";
    unknown.feature_blocks = feature.blocks;
    unknown.feature_supers = feature.supers;
    return unknown;
  };
  if (result.status == Result::Unsat) {
    result.model.clear();
    return result;
  }
  if (result.status != Result::Sat) return no_verdict();
  std::vector<char> assigned;
  auto projected = project_model(result.model, variables, &assigned);
  if (valid_model(cnf, projected, variables)) {
    result.model = std::move(projected);
    return result;
  }
  if (stop && stop->load(std::memory_order_relaxed)) return no_verdict();
  // Repair: original clauses plus unit clauses for the projected variables
  // that occur in the original formula (the sequential path's repair, with
  // an unconfigured Solver). Bounded by the deadline, or by a conflict
  // limit when the search has none.
  std::vector<char> present(static_cast<std::size_t>(variables) + 1, 0);
  for (const auto& clause : cnf)
    for (int lit : clause) {
      const int var = lit < 0 ? -lit : lit;
      if (var >= 1 && var <= variables) present[static_cast<std::size_t>(var)] = 1;
    }
  CnfFormula repair_clauses = cnf;
  for (int v = 1; v <= variables; ++v)
    if (assigned[static_cast<std::size_t>(v)] && present[static_cast<std::size_t>(v)])
      repair_clauses.push_back({projected[static_cast<std::size_t>(v - 1)]});
  Solver repair;
  constexpr std::uint64_t kRepairConflictLimit = 1000000;
  auto repaired = solve_bounded(repair, repair_clauses, variables, "feature-transform",
                                deadline, kRepairConflictLimit, progress_callback);
  result.stats.add_stats(repaired.stats);
  if (repaired.status != Result::Sat) return no_verdict();
  projected = project_model(repaired.model, variables, nullptr);
  if (!valid_model(cnf, projected, variables)) return no_verdict();
  result.model = std::move(projected);
  return result;
}

// Sequential form of the lane, used when no portfolio/cascade race is
// running (the pre-check detection in competitive_search has already
// run, so the transform is passed in rather than recomputed).
CnfSearchResult feature_transform_specialist(
    const CnfFormula& cnf, int variables, const std::function<void(Solver&)>& configure,
    std::chrono::steady_clock::time_point deadline,
    const FeatureTransformResult& feature,
    const ProgressCallback& progress_callback) {
  Solver solver;
  configure(solver);
  auto result = solve_bounded(solver, feature.transformed, feature.transformed_vars,
                              "feature-transform", deadline, 0);
  return feature_transform_finish(cnf, variables, deadline, feature, std::move(result),
                                  nullptr, progress_callback);
}

// Binary-clause factorization lane: mirror of main's sequential
// --binary-factor path and of feature_transform_specialist above. The
// transformed CNF (K_k,m blocks rewritten over fresh divider variables)
// is solved with a plain configure() solver -- sequential parity, no
// seqbest variant tweaks. Transformed UNSAT is sound but UNVERIFIED
// (method "binary-factor"); transformed SAT is returned only once the
// projected model verifies against the original CNF (repair-solving
// with the projected assignments as units when the projection alone
// does not verify). No transform, an interrupted solve, or an
// unrepairable projection yields no verdict, but the UNKNOWN result
// carries the lane's stats (satsuma_lane_finish parity) so race
// aggregates report the work done instead of a binary-factor:0 lane.
// `stop`, when given, is the portfolio stop flag: checked before the
// repair solve so a losing lane goes quiet promptly (the main solve in
// the portfolio lane runs on a solver stop_all() interrupts).
CnfSearchResult binary_factor_finish(const CnfFormula& cnf, int variables,
                                     std::chrono::steady_clock::time_point deadline,
                                     const BinaryFactorResult& factor,
                                     CnfSearchResult result,
                                     const std::atomic<bool>* stop = nullptr,
                                     const ProgressCallback& progress_callback = {},
                                     const char* method = "binary-factor") {
  // `method` defaults to the stock lane name; the binary-factor-inprocess
  // lane passes its own (main.cpp's proof handling is keyed on method).
  result.method = method;
  result.binary_factor_aux = factor.aux_vars;
  result.binary_factor_binary_before = factor.binary_before;
  result.binary_factor_binary_after = factor.binary_after;
  result.formula_id_solved =
      formula_id_hex(factor.transformed_vars, factor.transformed);
  // No-verdict exits preserve the lane's stats on an UNKNOWN result
  // (satsuma_lane_finish parity): the launch wrapper records stats from
  // UNKNOWN results without claiming a win or ending the race, and the
  // sequential callers discard UNKNOWN results either way.
  const auto no_verdict = [&]() {
    CnfSearchResult unknown;
    unknown.status = Result::Unknown;
    unknown.stats = result.stats;
    unknown.method = method;
    unknown.binary_factor_aux = factor.aux_vars;
    unknown.binary_factor_binary_before = factor.binary_before;
    unknown.binary_factor_binary_after = factor.binary_after;
    return unknown;
  };
  if (result.status == Result::Unsat) {
    result.model.clear();
    return result;
  }
  if (result.status != Result::Sat) return no_verdict();
  std::vector<char> assigned;
  auto projected = project_model(result.model, variables, &assigned);
  if (valid_model(cnf, projected, variables)) {
    result.model = std::move(projected);
    return result;
  }
  if (stop && stop->load(std::memory_order_relaxed)) return no_verdict();
  std::vector<char> present(static_cast<std::size_t>(variables) + 1, 0);
  for (const auto& clause : cnf)
    for (int lit : clause) {
      const int var = lit < 0 ? -lit : lit;
      if (var >= 1 && var <= variables) present[static_cast<std::size_t>(var)] = 1;
    }
  CnfFormula repair_clauses = cnf;
  for (int v = 1; v <= variables; ++v)
    if (assigned[static_cast<std::size_t>(v)] && present[static_cast<std::size_t>(v)])
      repair_clauses.push_back({projected[static_cast<std::size_t>(v - 1)]});
  Solver repair;
  constexpr std::uint64_t kRepairConflictLimit = 1000000;
  auto repaired = solve_bounded(repair, repair_clauses, variables, method,
                                deadline, kRepairConflictLimit, progress_callback);
  result.stats.add_stats(repaired.stats);
  if (repaired.status != Result::Sat) return no_verdict();
  projected = project_model(repaired.model, variables, nullptr);
  if (!valid_model(cnf, projected, variables)) return no_verdict();
  result.model = std::move(projected);
  return result;
}

// Sequential form of the lane, used when no portfolio/cascade race is
// running (mirrors feature_transform_specialist's bounded solve).
CnfSearchResult binary_factor_specialist(
    const CnfFormula& cnf, int variables, const std::function<void(Solver&)>& configure,
    std::chrono::steady_clock::time_point deadline, const BinaryFactorResult& factor,
    const ProgressCallback& progress_callback) {
  Solver solver;
  configure(solver);
  auto result = solve_bounded(solver, factor.transformed, factor.transformed_vars,
                              "binary-factor", deadline, 0);
  return binary_factor_finish(cnf, variables, deadline, factor, std::move(result),
                              nullptr, progress_callback);
}

// External satsuma lane: mirror of main's sequential --symmetry path, run
// concurrently as one race lane instead of preprocessing the whole input.
// satsuma `fix` adds symmetry-breaking clauses (and may assign/simplify
// variables out), so transformed UNSAT preserves satisfiability exactly
// (UNSAT transformed => UNSAT original) but is UNVERIFIED -- no LRUP proof
// can certify the added clauses (method "satsuma-lane"), exactly like the
// sequential path's "c UNVERIFIED" line. Callers that need a proof must
// discard this verdict and re-solve with proof recording. Transformed SAT
// is only returned once the projected model verifies against the original
// CNF (repair-solving with the projected assignments as units for the
// variables still present in the transformed formula when the projection
// alone does not verify, mirroring the sequential repair). Anything else
// yields an UNKNOWN result carrying the lane's stats (never a verdict),
// so a satsuma failure never ends the race for the other lanes.
CnfSearchResult satsuma_lane_finish(
    const CnfFormula& cnf, int variables,
    std::chrono::steady_clock::time_point deadline, const CnfFormula& transformed,
    int transformed_variables, CnfSearchResult result,
    const std::atomic<bool>* stop = nullptr,
    const ProgressCallback& progress_callback = {}) {
  result.method = "satsuma-lane";
  result.formula_id_solved =
      formula_id_hex(transformed_variables, transformed);
  if (result.status == Result::Unsat) {
    result.model.clear();
    return result;
  }
  // Preserve the UNKNOWN lane's stats/conflicts for the race aggregate
  // (the feature/binary finishes do the same via their no_verdict paths);
  // the launch wrapper records and discards UNKNOWN results without
  // claiming a win.
  if (result.status != Result::Sat) return result;
  const auto discarded = [&] {
    SynchronizedStderrLine()
        << "c satsuma-lane error: SAT model did not verify against the "
           "original CNF; lane verdict discarded\n";
    CnfSearchResult out;
    out.status = Result::Unknown;
    out.stats = result.stats;
    out.method = "satsuma-lane";
    return out;
  };
  std::vector<char> assigned;
  auto projected = project_model(result.model, variables, &assigned);
  if (valid_model(cnf, projected, variables)) {
    result.model = std::move(projected);
    return result;
  }
  if (stop && stop->load(std::memory_order_relaxed)) return discarded();
  // Repair: original clauses plus unit clauses for the projected variables
  // that still occur in the transformed formula (the sequential
  // --symmetry repair in main.cpp). Bounded by the deadline, or by a
  // conflict limit when the search has none.
  std::vector<char> present(static_cast<std::size_t>(variables) + 1, 0);
  for (const auto& clause : transformed)
    for (int lit : clause) {
      const int var = lit < 0 ? -lit : lit;
      if (var >= 1 && var <= variables) present[static_cast<std::size_t>(var)] = 1;
    }
  CnfFormula repair_clauses = cnf;
  for (int v = 1; v <= variables; ++v)
    if (assigned[static_cast<std::size_t>(v)] && present[static_cast<std::size_t>(v)])
      repair_clauses.push_back({projected[static_cast<std::size_t>(v - 1)]});
  Solver repair;
  constexpr std::uint64_t kRepairConflictLimit = 1000000;
  auto repaired = solve_bounded(repair, repair_clauses, variables, "satsuma-lane",
                                deadline, kRepairConflictLimit, progress_callback);
  result.stats.add_stats(repaired.stats);
  if (repaired.status != Result::Sat) return discarded();
  projected = project_model(repaired.model, variables, nullptr);
  if (!valid_model(cnf, projected, variables)) return discarded();
  result.model = std::move(projected);
  return result;
}

// RAII temp-file guard (TempFileGuard, cdcl/temp_file.hpp): removes the
// file on every exit path of the lane. Shared by the satsuma and kissat
// external lanes; guards are only pointed at paths created exclusively
// via fopen_binary_exclusive_create/create_exclusive_empty_file below, so
// a pre-planted file at a guessed lane name is never followed, truncated,
// or deleted by the guard.

// Runs satsuma `fix` on a temp DIMACS copy of (cnf, variables) and solves
// the transformed CNF with the lane's preconfigured solver (plain
// configure() parity with the binary/feature lanes and with main's
// sequential --symmetry solve). Bounded by the race stop/deadline through
// solve_formula + stop_all()'s interrupt of that solver. run_external has
// no cancellation token -- its timeout is the only kill mechanism -- so
// this thread blocks until satsuma exits or that timeout fires, then
// checks `stop` before solving; a race that ends meanwhile discards the
// lane's result. External timeout: min(remaining race budget * 0.5, 60s)
// with a 5s floor when the race limit is finite; a 60s cap when unlimited.
// Every failure (start/timeout/exit/parse/verify) is logged to stderr and
// returned as UNKNOWN: this function never throws into the launch wrapper,
// whose catch would stop the whole race.
CnfSearchResult satsuma_lane_search(
    const CnfFormula& cnf, int variables, Solver& solver,
    const std::string& satsuma_path,
    std::chrono::steady_clock::time_point deadline, const std::atomic<bool>& stop,
    const ProgressCallback& progress_callback) {
  try {
    if (stop.load(std::memory_order_relaxed)) return {};
    double timeout_seconds = 60.0;
    if (deadline != std::chrono::steady_clock::time_point::max()) {
      const double remaining =
          std::chrono::duration<double>(deadline - std::chrono::steady_clock::now()).count();
      if (remaining <= 0) return {};
      timeout_seconds = std::min(60.0, std::max(5.0, remaining * 0.5));
    }
    static std::atomic<std::uint64_t> temp_counter{0};
    TempFileGuard input_file;
    TempFileGuard output_file;
    {
      // Exclusive-create both lane temps (temp_file.hpp, generalized
      // Wave-66 helper): the input CNF is opened CREATE_NEW/O_EXCL and
      // written through that handle; the output file is pre-created
      // empty-exclusive so satsuma's `--out-file` truncation lands on a
      // file we created. Any collision (pre-planted file/symlink at the
      // guessed token name) retries with a fresh token, bounded at 100
      // attempts like the decompressor loop. Guards are pointed only at
      // successfully created paths, so a planted name is never removed
      // by this lane either.
      bool written = false;
      std::filesystem::path last_input;
      for (int attempt = 0; attempt < 100 && !written; ++attempt) {
        std::random_device entropy;
        const std::string token =
            std::to_string(entropy()) + "-" +
            std::to_string(std::chrono::steady_clock::now()
                               .time_since_epoch()
                               .count()) +
            "-" + std::to_string(
                      temp_counter.fetch_add(1, std::memory_order_relaxed));
        const auto base = std::filesystem::temp_directory_path() /
                          ("synsat-satsuma-lane-" + token);
        last_input = base.string() + "-in.cnf";
        std::FILE* raw_input = nullptr;
        if (fopen_binary_exclusive_create(last_input, raw_input) !=
            ExclusiveCreateStatus::Created)
          continue;
        input_file.path = last_input;
        const std::filesystem::path output_candidate =
            base.string() + "-out.cnf";
        if (create_exclusive_empty_file(output_candidate) !=
            ExclusiveCreateStatus::Created) {
          input_file.reset();
          continue;
        }
        output_file.path = output_candidate;
        const bool wrote = write_dimacs_to_file(raw_input, variables, cnf);
        const bool closed = std::fclose(raw_input) == 0;
        if (!wrote) {
          SynchronizedStderrLine()
              << "c satsuma-lane error: cannot write temp CNF in "
              << input_file.path << '\n';
          return {};
        }
        if (!closed) {
          SynchronizedStderrLine()
              << "c satsuma-lane error: cannot finish temp CNF\n";
          return {};
        }
        written = true;
      }
      if (!written) {
        SynchronizedStderrLine()
            << "c satsuma-lane error: cannot write temp CNF in " << last_input
            << '\n';
        return {};
      }
    }
    if (stop.load(std::memory_order_relaxed)) return {};
    const ExternalRun run = run_external(
        {satsuma_path, "fix", "--file", input_file.path.string(), "--out-file",
         output_file.path.string()},
        timeout_seconds);
    // Log external failures even if the race ended meanwhile (a fast
    // winner must not silently hide a bogus satsuma path); a successful
    // run that finishes after `stop` is discarded silently below.
    const char* why = nullptr;
    if (!run.started) why = "could not start satsuma";
    else if (run.timed_out) why = "satsuma hit its time limit";
    else if (run.exit_code != 0) why = "satsuma failed";
    if (why != nullptr) {
      SynchronizedStderrLine() << "c satsuma-lane error: " << why
                               << " satsuma=" << satsuma_path
                               << " seconds " << run.seconds << '\n';
      return {};
    }
    if (stop.load(std::memory_order_relaxed)) return {};
    CnfFormula transformed;
    int declared_variables = -1;
    {
      std::ifstream in(output_file.path, std::ios::binary);
      if (!in) {
        SynchronizedStderrLine() << "c satsuma-lane error: satsuma wrote no formula\n";
        return {};
      }
      // read_dimacs (synsat_certificates, linked PUBLIC into synsat_core)
      // enforces exact header clause/variable counts and terminated
      // clauses, throwing on any anomaly; require a header as well.
      try {
        transformed = read_dimacs(in, declared_variables);
      } catch (const std::exception& error) {
        SynchronizedStderrLine() << "c satsuma-lane error: cannot parse satsuma output: "
                                 << error.what() << '\n';
        return {};
      }
    }
    if (declared_variables < 0 ||
        static_cast<std::int64_t>(declared_variables) >
            static_cast<std::int64_t>(variables) + 1000000 ||
        transformed.size() > cnf.size() * 8 + 100000) {
      SynchronizedStderrLine() << "c satsuma-lane error: satsuma output shape out of bounds\n";
      return {};
    }
    if (stop.load(std::memory_order_relaxed)) return {};
    auto solved = solve_formula(solver, transformed, declared_variables,
                                "satsuma-lane", stop);
    auto finished = satsuma_lane_finish(cnf, variables, deadline, transformed,
                                        declared_variables, std::move(solved),
                                        &stop, progress_callback);
    // Satsuma telemetry (observability): input CNF vs the loaded output
    // formula sizes. Set here, after `fix` loaded and the finish ran, so
    // every finish return (including a discarded bad-model UNKNOWN) carries
    // it; never parsed from satsuma stdout.
    finished.satsuma_vars_before = static_cast<std::uint64_t>(variables);
    finished.satsuma_vars_after =
        static_cast<std::uint64_t>(declared_variables);
    finished.satsuma_clauses_before =
        static_cast<std::uint64_t>(cnf.size());
    finished.satsuma_clauses_after =
        static_cast<std::uint64_t>(transformed.size());
    return finished;
  } catch (const std::exception& error) {
    SynchronizedStderrLine() << "c satsuma-lane error: " << error.what() << '\n';
    return {};
  } catch (...) {
    SynchronizedStderrLine() << "c satsuma-lane error: unknown failure\n";
    return {};
  }
}

// Parses captured kissat stdout (`-q` output, verified empirically against
// the MinGW kissat 4.0.4 build: SAT is `s SATISFIABLE` followed by `v ... 0`
// model lines and exit 10, UNSAT is `s UNSATISFIABLE` and exit 20, a limit
// hit is `s UNKNOWN` and exit 0). The model may wrap over several `v`
// lines and is terminated by a 0 literal; every declared variable must be
// assigned exactly once (consistently) for a SAT parse to succeed. Returns
// false (parse failure) on anything else: no/duplicated/conflicting `s`
// verdict, a malformed or out-of-range literal, a conflicted or
// incomplete model, a model on an UNSAT/UNKNOWN verdict, or trailing
// model literals after the terminating 0. The caller still verifies a
// parsed SAT model against the original CNF with valid_model.
bool parse_kissat_output(const std::string& output, int variables,
                         Result& status, std::vector<int>& model) {
  status = Result::Unknown;
  model.clear();
  bool have_verdict = false;
  bool model_started = false;
  bool model_done = false;
  std::vector<int> parsed_model;
  const auto parse_literal = [](const std::string& token, int& literal) {
    try {
      std::size_t consumed = 0;
      const long long value = std::stoll(token, &consumed);
      if (consumed != token.size() || value < std::numeric_limits<int>::min() ||
          value > std::numeric_limits<int>::max())
        return false;
      literal = static_cast<int>(value);
      return true;
    } catch (...) {
      return false;
    }
  };
  std::istringstream lines(output);
  std::string line;
  while (std::getline(lines, line)) {
    std::istringstream tokens(line);
    std::string tag;
    if (!(tokens >> tag)) continue;  // blank line
    if (tag == "c") continue;        // comment banner line (not with -q)
    if (tag == "s") {
      if (have_verdict) return false;
      have_verdict = true;
      std::string verdict;
      if (!(tokens >> verdict)) return false;
      if (verdict == "SATISFIABLE") status = Result::Sat;
      else if (verdict == "UNSATISFIABLE") status = Result::Unsat;
      else if (verdict == "UNKNOWN") status = Result::Unknown;
      else return false;
      std::string extra;
      if (tokens >> extra) return false;
      continue;
    }
    if (tag == "v") {
      if (model_done) return false;
      model_started = true;
      std::string token;
      while (tokens >> token) {
        int literal = 0;
        if (!parse_literal(token, literal)) return false;
        if (literal == 0) {
          model_done = true;
          std::string trailing;
          if (tokens >> trailing) return false;
          break;
        }
        const long long var = literal < 0 ? -static_cast<long long>(literal) : literal;
        if (var < 1 || var > variables) return false;
        if (parsed_model.empty())
          parsed_model.assign(static_cast<std::size_t>(variables), 0);
        int& slot = parsed_model[static_cast<std::size_t>(var - 1)];
        if (slot != 0 && slot != literal) return false;
        slot = literal;
      }
      continue;
    }
    return false;  // any other line shape is not kissat -q output
  }
  if (!have_verdict) return false;
  if (status == Result::Sat) {
    if (!model_started || !model_done) return false;
    if (parsed_model.size() != static_cast<std::size_t>(variables)) return false;
    if (std::any_of(parsed_model.begin(), parsed_model.end(),
                    [](int lit) { return lit == 0; }))
      return false;  // incomplete (partial) model
    model = std::move(parsed_model);
  } else if (model_started) {
    return false;  // model lines on an UNSAT/UNKNOWN verdict
  }
  return true;
}

// External kissat lanes (shared implementation): runs the kissat
// binary on the ORIGINAL CNF -- a temp DIMACS copy by default, or the
// caller's original file path directly when passthrough was wired
// (CompetitiveSearchOptions::kissat_input_path; main.cpp guarantees
// that file is exactly this CNF, plain DIMACS, unmodified) -- with no
// transformation (so no projection/repair like the satsuma lane), and
// captures its stdout verdict. SAT is only returned after the captured model
// verifies against the original CNF (valid_model); an
// invalid/incomplete model is discarded to UNKNOWN with a log line.
//
// proof_lane=false with seeded_seed<0 is the v1 factored lane
// (method "kissat-lane"): plain `kissat -q <cnf>`, UNSAT returned
// unverified (no proof requested). proof_lane=false with
// seeded_seed>=0 is the appended seed lane (method
// "kissat-seed-lane"): `kissat -q --seed=<seeded_seed> <cnf>`, the
// factored lane's exact configuration plus the seed argument, so
// its trust shape is identical (SAT model-verified, UNSAT
// unverified) and it records kissat_seed on the result.
// proof_lane=true is the appended proof lane (method
// "kissat-proof-lane"): `kissat -q --factor=false <cnf> <binary-proof>`
// -- the factored lane's proof would mention aux variables and could
// never verify against the original CNF, while --factor=false keeps
// every proof literal in range (measured: factorize/gus proofs verify,
// stock proofs fail at the first aux lemma). On UNSAT the binary
// proof is transcoded to text and verified in-core (check_drup)
// against the original CNF within the remaining race budget; success
// sets proof_verified. The solve subprocess gets at most 70% of the
// budget remaining at lane start (finite deadlines) so a check phase
// is not starved a priori; after transcoding, the check is attempted
// whenever any budget remains, with the lane deadline passed to
// check_drup (which polls it every 1024 records and aborts distinctly
// on expiry). The mid-band records/20000 s throughput estimate is
// retained only as a published log/decision input (measured rates:
// 13.1k lines/s on gus, 27.8k on factorize): with a cancellable
// checker the deadline, not the estimate, is the budget enforcement,
// so an aborted check returns the UNSAT unverified (the preference
// wrapper's fell_back path) instead of skipping a check that would
// have fit. A check that finishes past the deadline anyway
// (poll overshoot) is still discarded after the fact, never claimed.
// A proof that fails transcoding or RUP checking discards the lane
// verdict to UNKNOWN.
// main.cpp accepts an unverified UNSAT as-is only when no proof is
// required and otherwise discards any competitive UNSAT via its
// method-agnostic fallback and re-solves with proof recording. The
// one exception is a verified win here with retention requested
// (retain_proof_text): main.cpp may then emit proof_text as a DRUP
// --proof artifact (re-checked on the written bytes) or accept it
// under --certified; LRUP requests still discard + re-solve.
//
// The subprocess runs through run_external_capture with its timeout
// as above (0 = unlimited when the race has no deadline) and the race
// `stop` flag as the cancel token, so a race won by another lane
// kills the external kissat promptly instead of leaving this thread
// blocked until the timeout (the MinGW kissat build's own --time= is
// a no-op there, see the feasibility report, so the external kill is
// the enforcement). The proof lane is launched with its own dedicated
// token instead (set by every race-ending stop_all(), including the
// deadline watchdog, but NOT by the selective stop that implements
// the proof preference -- see competitive_search), so a factored
// kissat-lane win can stop every other lane without cancelling the
// proof lane it is waiting for. Every failure (start/cancel/timeout/exit/parse/
// verify) is logged to stderr and returned as UNKNOWN carrying the
// lane's method: this function never throws into the launch wrapper,
// whose catch would stop the whole race. External failures are
// logged even if the race ended meanwhile (fast winner must not hide
// a bogus kissat path); a successful run that finishes after `stop`
// is discarded silently.
CnfSearchResult kissat_lane_search_impl(
    const CnfFormula& cnf, int variables, const std::string& kissat_path,
    std::chrono::steady_clock::time_point deadline, const std::atomic<bool>& stop,
    bool proof_lane, KissatProofProgress* proof_progress = nullptr,
    const std::string& original_input_path = {},
    std::int64_t seeded_seed = -1, bool retain_proof_text = false) {
  const char* const lane_method =
      proof_lane ? "kissat-proof-lane"
                 : seeded_seed >= 0 ? "kissat-seed-lane" : "kissat-lane";
  const std::string lane_log = lane_method;
  const auto unknown = [&] {
    CnfSearchResult result;
    result.method = lane_method;
    if (!proof_lane && seeded_seed >= 0) result.kissat_seed = seeded_seed;
    return result;
  };
  try {
    if (stop.load(std::memory_order_relaxed)) return unknown();
    // Proof-lane budget admission (see
    // kissat_proof_lane_min_budget_seconds): with less than the minimum
    // remaining the lane cannot finish solve (70% cap) + transcode +
    // check, so decline immediately (the slot frees to a portfolio
    // lane) instead of burning a core to its cap. Re-checked here, at
    // lane-thread start, because a queued lane may start long after
    // its launch() call; competitive_search applies the same gate at
    // enablement so the common case never launches. Unlimited races
    // (deadline == max) always admit.
    if (proof_lane &&
        deadline != std::chrono::steady_clock::time_point::max()) {
      const double remaining =
          std::chrono::duration<double>(deadline - std::chrono::steady_clock::now())
              .count();
      const double minimum = kissat_proof_lane_min_budget_seconds();
      if (remaining < minimum) {
        SynchronizedStderrLine()
            << "c " << lane_log << " disabled (remaining budget " << remaining
            << "s < minimum " << minimum
            << "s; env SYNSAT_KISSAT_PROOF_MIN_BUDGET_S overrides)\n";
        return unknown();
      }
    }
    static std::atomic<std::uint64_t> temp_counter{0};
    // Input selection: original-path passthrough when the caller
    // guarantees the file at original_input_path is exactly this CNF
    // (see CompetitiveSearchOptions::kissat_input_path); otherwise a
    // temp DIMACS copy. Empty guard path = inactive guard (the
    // passthrough file is the caller's, never deleted). The proof
    // lane's proof outputs stay temp files either way; kissat only
    // reads its input.
    //
    // Exclusive-create (temp_file.hpp, generalized Wave-66 helper):
    // every lane-owned temp file is created CREATE_NEW/O_EXCL -- the
    // input CNF through its open handle, the proof outputs pre-created
    // empty so kissat's binary-proof write and the transcode's text
    // write truncate files we created. A collision at the guessed token
    // name (pre-planted file/symlink) retries with a fresh token,
    // bounded at 100 attempts like the decompressor loop. Guards are
    // pointed only at successfully created paths, so a planted name is
    // never followed, truncated, or deleted by this lane.
    TempFileGuard input_file;
    // Proof lane only (empty path = inactive guard for the factored
    // lane): kissat writes its default BINARY DRUP proof here; the
    // lane transcodes it to text (proof_file_text) for check_drup.
    TempFileGuard proof_file;
    TempFileGuard proof_file_text;
    {
      bool secured = false;
      std::filesystem::path last_input;
      std::filesystem::path last_proof;
      for (int attempt = 0; attempt < 100 && !secured; ++attempt) {
        std::random_device entropy;
        const std::string token =
            std::to_string(entropy()) + "-" +
            std::to_string(std::chrono::steady_clock::now()
                               .time_since_epoch()
                               .count()) +
            "-" + std::to_string(
                      temp_counter.fetch_add(1, std::memory_order_relaxed));
        const auto base = std::filesystem::temp_directory_path() /
                          (("synsat-" + std::string(lane_method) + "-") + token);
        last_input = base.string() + "-in.cnf";
        last_proof = base.string() + "-proof.bin";
        std::FILE* raw_input = nullptr;
        bool attempt_ok = true;
        if (original_input_path.empty()) {
          if (fopen_binary_exclusive_create(last_input, raw_input) !=
              ExclusiveCreateStatus::Created)
            attempt_ok = false;
          else
            input_file.path = last_input;
        }
        if (attempt_ok && proof_lane) {
          if (create_exclusive_empty_file(last_proof) !=
              ExclusiveCreateStatus::Created)
            attempt_ok = false;
          else
            proof_file.path = last_proof;
        }
        if (attempt_ok && proof_lane) {
          const std::filesystem::path proof_text_candidate =
              base.string() + "-proof.txt";
          if (create_exclusive_empty_file(proof_text_candidate) !=
              ExclusiveCreateStatus::Created)
            attempt_ok = false;
          else
            proof_file_text.path = proof_text_candidate;
        }
        if (!attempt_ok) {
          if (raw_input != nullptr) std::fclose(raw_input);
          input_file.reset();
          proof_file.reset();
          proof_file_text.reset();
          continue;
        }
        if (!original_input_path.empty()) {
          secured = true;
        } else {
          const bool wrote =
              write_dimacs_to_file(raw_input, variables, cnf);
          const bool closed = std::fclose(raw_input) == 0;
          if (!wrote) {
            SynchronizedStderrLine()
                << "c " << lane_log
                << " error: cannot write temp CNF in " << input_file.path
                << '\n';
            return unknown();
          }
          if (!closed) {
            SynchronizedStderrLine()
                << "c " << lane_log << " error: cannot finish temp CNF\n";
            return unknown();
          }
          secured = true;
        }
      }
      if (!secured) {
        SynchronizedStderrLine()
            << "c " << lane_log << " error: cannot write temp CNF in "
            << (original_input_path.empty() ? last_input : last_proof)
            << '\n';
        return unknown();
      }
    }
    const std::filesystem::path kissat_input_path =
        original_input_path.empty() ? input_file.path
                                    : std::filesystem::path(original_input_path);
    if (!original_input_path.empty()) {
      SynchronizedStderrLine() << "c " << lane_log
                               << " input passthrough: original CNF path "
                               << kissat_input_path << " (no temp copy)\n";
    }
    if (stop.load(std::memory_order_relaxed)) return unknown();
    // Remaining lane budget: the race deadline minus what the temp write
    // already consumed. Unlimited races pass 0 (no timeout; the cancel
    // token above still bounds the lane by the race stop/deadline).
    // The proof lane caps its solve at a fraction (default 70%,
    // SYNSAT_KISSAT_PROOF_FRACTION) of that remainder so the
    // transcode+check phase still has budget to be attempted (the
    // post-solve estimate gate below decides for real; finishing the
    // solve early leaves the check the whole actual remainder).
    double timeout_seconds = 0;
    if (deadline != std::chrono::steady_clock::time_point::max()) {
      const double remaining =
          std::chrono::duration<double>(deadline - std::chrono::steady_clock::now()).count();
      if (remaining <= 0) return unknown();
      timeout_seconds =
          proof_lane ? remaining * kissat_proof_lane_solve_fraction() : remaining;
    }
    // Capture cap: 8 MiB base (the `-q` verdict alone is tiny), scaled
    // by the declared variable count (a complete model is ~a dozen
    // bytes per variable in text), hard-capped at 256 MiB. Exceeding
    // the cap truncates and the lane discards the verdict below.
    std::size_t capture_cap = std::size_t{8} * 1024 * 1024;
    if (variables > 0 && variables <= kMaxDenseVariable)
      capture_cap += static_cast<std::size_t>(variables) * 16;
    const std::size_t kCaptureCapMax = std::size_t{256} * 1024 * 1024;
    if (capture_cap > kCaptureCapMax) capture_cap = kCaptureCapMax;
    // Publish the solve-phase budget for the preference estimator
    // (proof lane only): the subprocess cap that bounds this phase.
    if (proof_lane && proof_progress) {
      std::lock_guard<std::mutex> progress_lock(proof_progress->mutex);
      proof_progress->phase = 1;
      proof_progress->solve_deadline_finite =
          deadline != std::chrono::steady_clock::time_point::max();
      proof_progress->solve_deadline =
          proof_progress->solve_deadline_finite
              ? std::chrono::steady_clock::now() +
                    std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                        std::chrono::duration<double>(timeout_seconds))
              : std::chrono::steady_clock::time_point::max();
    }
    // Kissat proof form (verified empirically): positional
    // `kissat [opts] <cnf> <proof>`; a real proof path defaults to the
    // BINARY DRUP format (no --no-binary). The factored lane passes no
    // proof path at all (v1 behavior, unchanged). The seed lane is
    // the factored form plus exactly one `--seed=<N>` option before
    // the input (verified against the Windows kissat 4.0.4 build:
    // option range 0..2147483647, default 0); the factored and proof
    // argv are unchanged byte-for-byte.
    std::vector<std::string> kissat_argv;
    if (proof_lane) {
      kissat_argv = {kissat_path, "-q", "--factor=false",
                     kissat_input_path.string(), proof_file.path.string()};
    } else if (seeded_seed >= 0) {
      kissat_argv = {kissat_path, "-q",
                     "--seed=" + std::to_string(seeded_seed),
                     kissat_input_path.string()};
    } else {
      kissat_argv = {kissat_path, "-q", kissat_input_path.string()};
    }
    const ExternalRun run =
        run_external_capture(kissat_argv, timeout_seconds, capture_cap, &stop);
    if (!run.started) {
      SynchronizedStderrLine() << "c " << lane_log << " error: could not start kissat"
                               << " kissat=" << kissat_path
                               << " seconds " << run.seconds << '\n';
      return unknown();
    }
    if (run.cancelled) return unknown();  // race over; discard silently
    if (run.timed_out) {
      SynchronizedStderrLine() << "c " << lane_log << " error: kissat hit its time limit"
                               << " kissat=" << kissat_path
                               << " seconds " << run.seconds << '\n';
      return unknown();
    }
    if (stop.load(std::memory_order_relaxed)) return unknown();
    if (run.stdout_truncated) {
      SynchronizedStderrLine()
          << "c " << lane_log << " error: kissat output exceeded the capture cap; "
             "lane verdict discarded kissat="
          << kissat_path << '\n';
      return unknown();
    }
    Result status = Result::Unknown;
    std::vector<int> model;
    if (!parse_kissat_output(run.stdout_text, variables, status, model)) {
      SynchronizedStderrLine()
          << "c " << lane_log << " error: cannot parse kissat output (exit "
          << run.exit_code << ") kissat=" << kissat_path
          << " seconds " << run.seconds << '\n';
      return unknown();
    }
    // Cross-check the stdout verdict against the documented kissat exit
    // codes (10 SAT / 20 UNSAT / 0 UNKNOWN); a mismatch is a bogus or
    // foreign binary, not a verdict.
    const int expected_exit = status == Result::Sat ? 10 : status == Result::Unsat ? 20 : 0;
    if (run.exit_code != expected_exit) {
      SynchronizedStderrLine()
          << "c " << lane_log << " error: kissat exit code " << run.exit_code
          << " disagrees with its verdict; lane verdict discarded kissat="
          << kissat_path << '\n';
      return unknown();
    }
    if (status == Result::Unknown) {
      SynchronizedStderrLine() << "c " << lane_log << " error: kissat returned UNKNOWN"
                               << " kissat=" << kissat_path
                               << " seconds " << run.seconds << '\n';
      return unknown();
    }
    CnfSearchResult result;
    result.method = lane_method;
    result.status = status;
    if (!proof_lane && seeded_seed >= 0) result.kissat_seed = seeded_seed;
    if (status == Result::Sat) {
      if (!valid_model(cnf, model, variables)) {
        SynchronizedStderrLine()
            << "c " << lane_log << " error: SAT model did not verify against the "
               "original CNF; lane verdict discarded\n";
        return unknown();
      }
      result.model = std::move(model);
      return result;  // SAT needs no proof (the proof file stays empty)
    }
    if (!proof_lane) return result;  // factored/seeded UNSAT: unverified, as before

    // Proof lane UNSAT: transcode binary -> text DRUP, then verify
    // in-core against the ORIGINAL cnf. Budget discipline: everything
    // here counts against the same race deadline -- the solve already
    // consumed its capped share, transcoding is fast but checked
    // against `stop`, and the check itself is only attempted when a
    // conservative estimate fits in the remaining budget (below).
    if (stop.load(std::memory_order_relaxed)) return unknown();
    const auto transcode_started = std::chrono::steady_clock::now();
    const KissatProofTranscodeResult transcoded = transcode_kissat_binary_proof(
        proof_file.path.string(), proof_file_text.path.string(), variables, &stop);
    const double transcode_seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - transcode_started)
            .count();
    if (!transcoded.ok) {
      SynchronizedStderrLine()
          << "c kissat-proof-lane error: binary proof transcode failed ("
          << transcoded.message
          << "); lane verdict discarded kissat=" << kissat_path << '\n';
      return unknown();
    }
    if (stop.load(std::memory_order_relaxed)) return unknown();  // race over; silent
    // Caller-emission mode (retain_proof_text): retain the transcoded
    // text (256 MiB cap) and defer verification to the caller's check
    // of the written artifact, instead of checking here and again
    // there. The win returns UNSAT with proof_verified=false and
    // proof_text set (empty when over cap); the preference converter
    // treats retained text as convertible only under emit-eligibility,
    // and the caller falls back to discard+re-solve if its check of
    // the written bytes fails. Non-retain runs check in-lane below,
    // unchanged.
    if (retain_proof_text) {
      constexpr std::uint64_t kRetainCapBytes = std::uint64_t{256} * 1024 * 1024;
      std::error_code size_error;
      const auto text_size =
          std::filesystem::file_size(proof_file_text.path, size_error);
      if (!size_error && text_size <= kRetainCapBytes) {
        std::ifstream retained(proof_file_text.path, std::ios::binary);
        if (retained) {
          result.proof_text.assign(std::istreambuf_iterator<char>(retained),
                                   std::istreambuf_iterator<char>());
          if (retained.bad()) result.proof_text.clear();
        }
        if (result.proof_text.empty())
          SynchronizedStderrLine()
              << "c kissat-proof-lane proof text retention failed (unreadable "
                 "transcoded proof); UNSAT carries no artifact\n";
      } else {
        SynchronizedStderrLine()
            << "c kissat-proof-lane proof text retention skipped (transcoded "
               "proof "
            << (size_error ? std::string{"size unknown"} : std::to_string(text_size))
            << " bytes exceeds 256 MiB cap); UNSAT carries no artifact\n";
      }
      SynchronizedStderrLine()
          << "c kissat-proof-lane proof retained for caller emission records="
          << transcoded.records << " bytes " << result.proof_text.size()
          << " transcode_seconds " << transcode_seconds
          << "; in-lane check deferred to caller\n";
      return result;  // proof_verified stays false; caller checks
    }
    const bool finite_deadline = deadline != std::chrono::steady_clock::time_point::max();
    double remaining_seconds = std::numeric_limits<double>::infinity();
    if (finite_deadline) {
      remaining_seconds =
          std::chrono::duration<double>(deadline - std::chrono::steady_clock::now()).count();
    }
    // Mid-band check-cost estimate: 20k proof records/s, between the
    // measured rates (gus 13.1k lines/s; factorize 26-28k). It is only
    // a published log/decision input, not a gate: check_drup is
    // cancellable (deadline poll every 1024 records), so the check is
    // attempted whenever budget remains and the lane deadline -- passed
    // straight to the checker -- bounds it, aborting to the unverified
    // UNSAT (preference fell_back) when the true rate is slower than
    // the estimate. The old estimate gate is what declined factorize
    // @60 pre-Wave-91 (800044 records est. 80.0s vs 35.0s remaining,
    // true rate ~26k/s would have fit in ~31s); at 20k the same proof
    // estimates 40.0s -- still a prediction, now backstopped by abort
    // instead of by declining a check that would have fit.
    const double estimated_check_seconds =
        static_cast<double>(transcoded.records) / 20000.0;
    // Publish the checking-phase estimate for the preference estimator.
    if (proof_progress) {
      std::lock_guard<std::mutex> progress_lock(proof_progress->mutex);
      proof_progress->phase = 2;
      proof_progress->check_estimate_seconds = estimated_check_seconds;
    }
    if (finite_deadline && remaining_seconds <= 0) {
      SynchronizedStderrLine()
          << "c kissat-proof-lane proof check skipped (no remaining "
             "budget: records="
          << transcoded.records << " estimated_seconds " << estimated_check_seconds
          << " remaining_seconds " << remaining_seconds
          << "); UNSAT returned unverified\n";
      return result;  // proof_verified stays false
    }
    std::ifstream proof_in(proof_file_text.path, std::ios::binary);
    if (!proof_in) {
      SynchronizedStderrLine()
          << "c kissat-proof-lane error: cannot reopen transcoded proof in "
          << proof_file_text.path << "; lane verdict discarded\n";
      return unknown();
    }
    const auto check_started = std::chrono::steady_clock::now();
    const DrupCheckResult check =
        check_drup(cnf, proof_in,
                   finite_deadline ? deadline : std::chrono::steady_clock::time_point::max(),
                   &stop);
    const double check_seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - check_started)
            .count();
    // Token abort (race over, or the preference wait bound expired):
    // discard silently as UNKNOWN, exactly like a cancelled external
    // solve above -- the wrapper resolves a pending preference as
    // fell_back either way, and an unverified UNSAT must never claim
    // a race whose stop token is already set. Checked before the
    // deadline-abort return below.
    if (check.aborted && check.cancelled) return unknown();
    // Deadline abort: not a bad proof. Return the UNSAT unverified, like
    // the old skipped check, so a pending preference resolves fell_back
    // with the factored verdict kept. Checked before the stop/deadline
    // discards below, which would otherwise turn this into UNKNOWN.
    if (check.aborted) {
      SynchronizedStderrLine()
          << "c kissat-proof-lane proof check aborted (deadline exceeded: records="
          << transcoded.records << " lemmas_checked=" << check.lemmas
          << " estimated_seconds " << estimated_check_seconds << " remaining_seconds "
          << remaining_seconds << " transcode_seconds " << transcode_seconds
          << " check_seconds " << check_seconds
          << "); UNSAT returned unverified\n";
      return result;  // proof_verified stays false
    }
    // A check that finished only after the race ended (or past the
    // deadline, if the poll batch overshot it) must not claim the win.
    if (stop.load(std::memory_order_relaxed)) return unknown();
    if (finite_deadline && std::chrono::steady_clock::now() >= deadline) return unknown();
    if (!check.ok || !check.refuted) {
      SynchronizedStderrLine()
          << "c kissat-proof-lane error: binary proof did not verify against the "
             "original CNF (lemmas="
          << check.lemmas << " failed_lemma=" << check.failed_lemma
          << " message=" << check.message
          << "); lane verdict discarded kissat=" << kissat_path << '\n';
      return unknown();
    }
    SynchronizedStderrLine()
        << "c kissat-proof-lane proof verified records=" << transcoded.records
        << " lemmas=" << check.lemmas << " deletions=" << check.deletions
        << " rat_steps=" << check.rat_steps
        << " transcode_seconds " << transcode_seconds << " check_seconds " << check_seconds
        << '\n';
    result.proof_verified = true;
    return result;
  } catch (const std::exception& error) {
    SynchronizedStderrLine() << "c " << lane_log << " error: " << error.what() << '\n';
    return unknown();
  } catch (...) {
    SynchronizedStderrLine() << "c " << lane_log << " error: unknown failure\n";
    return unknown();
  }
}

CnfSearchResult kissat_lane_search(
    const CnfFormula& cnf, int variables, const std::string& kissat_path,
    std::chrono::steady_clock::time_point deadline, const std::atomic<bool>& stop,
    const std::string& original_input_path = {}) {
  return kissat_lane_search_impl(cnf, variables, kissat_path, deadline, stop, false,
                                 nullptr, original_input_path);
}

CnfSearchResult kissat_proof_lane_search(
    const CnfFormula& cnf, int variables, const std::string& kissat_path,
    std::chrono::steady_clock::time_point deadline, const std::atomic<bool>& stop,
    KissatProofProgress* proof_progress = nullptr,
    const std::string& original_input_path = {},
    bool retain_proof_text = false) {
  return kissat_lane_search_impl(cnf, variables, kissat_path, deadline, stop, true,
                                 proof_progress, original_input_path, -1,
                                 retain_proof_text);
}

CnfSearchResult kissat_seed_lane_search(
    const CnfFormula& cnf, int variables, const std::string& kissat_path,
    std::chrono::steady_clock::time_point deadline, const std::atomic<bool>& stop,
    std::int64_t seed, const std::string& original_input_path = {}) {
  return kissat_lane_search_impl(cnf, variables, kissat_path, deadline, stop, false,
                                 nullptr, original_input_path, seed);
}

}  // namespace

KissatProofTranscodeResult transcode_kissat_binary_proof(
    const std::string& binary_path, const std::string& text_path, int variables,
    const std::atomic<bool>* cancel) {
  KissatProofTranscodeResult result;
  std::ifstream in(binary_path, std::ios::binary);
  if (!in) {
    result.message = "cannot open binary proof " + binary_path;
    return result;
  }
  std::ofstream out(text_path, std::ios::binary | std::ios::trunc);
  if (!out) {
    result.message = "cannot open text proof " + text_path;
    return result;
  }
  const auto fail = [&](const std::string& message) {
    result.ok = false;
    result.message = message;
    return result;
  };
  // One zigzag varint: 7-bit little-endian groups, 0x80 continuation.
  // Returns false on EOF mid-varint or a >64-bit encoding.
  const auto read_varint = [&](std::uint64_t& value) {
    value = 0;
    unsigned shift = 0;
    for (;;) {
      const int byte = in.get();
      if (byte == std::char_traits<char>::eof()) return false;
      const auto bits = static_cast<std::uint64_t>(byte & 0x7f);
      if (shift >= 64 || (shift == 63 && bits > 1)) return false;
      value |= bits << shift;
      if ((byte & 0x80) == 0) return true;
      shift += 7;
      if (shift >= 70) return false;  // overlong: more groups than 64 bits hold
    }
  };
  std::size_t records_since_poll = 0;
  for (;;) {
    const int opcode = in.get();
    if (opcode == std::char_traits<char>::eof()) break;
    if (opcode != 'a' && opcode != 'd')
      return fail("bad opcode in binary proof at record " +
                  std::to_string(result.records));
    const bool deletion = opcode == 'd';
    if (deletion) out << "d ";
    bool first_literal = true;
    for (;;) {
      std::uint64_t encoded = 0;
      if (!read_varint(encoded)) return fail("truncated varint in binary proof");
      if (encoded == 0) break;  // record terminator
      // Zigzag decode: even x -> x/2 (positive), odd x -> -((x-1)/2).
      const std::uint64_t magnitude =
          (encoded % 2 == 0) ? encoded / 2 : (encoded - 1) / 2;
      if (magnitude == 0)  // encoded==1: "negative zero" is not a literal
        return fail("invalid literal encoding in binary proof");
      if (variables < 0 ||
          magnitude > static_cast<std::uint64_t>(variables))
        return fail("proof literal outside the original variable range");
      const int literal = encoded % 2 == 0
                              ? static_cast<int>(magnitude)
                              : -static_cast<int>(magnitude);
      ++result.literals;
      if (!first_literal) out << ' ';
      first_literal = false;
      out << literal;
    }
    if (!first_literal) out << ' ';
    out << "0\n";
    ++result.records;
    // Cancel poll (proof-lane stop token): every 1024 records, so a
    // preference-wait bound or a race-ending stop aborts a long
    // transcode promptly instead of only at the phase boundary.
    // Short-circuits untouched when no token was supplied.
    if (cancel != nullptr) {
      if (++records_since_poll >= 1024) {
        records_since_poll = 0;
        if (cancel->load(std::memory_order_relaxed))
          return fail("cancelled");
      }
    }
  }
  out.flush();
  if (!out) return fail("cannot finish text proof " + text_path);
  result.ok = true;
  return result;
}

CnfSearchResult competitive_search(const CnfFormula& cnf, int variables,
                                   const CompetitiveSearchOptions& options,
                                   const std::function<void(Solver&)>& configure) {
  if (!(options.time_limit_seconds >= 0.0 && options.time_limit_seconds < 1e9))
    throw std::invalid_argument("invalid competitive search time limit");
  // Proof-backed runs (explicit proof request, or --certified which main.cpp
  // mirrors into proof_requested and also sets `certified`): fence off the
  // specialist lanes whose UNSAT has no RUP derivation against the original
  // clauses. Plain CDCL lanes still race; main.cpp discards any competitive
  // UNSAT winner in such a run and re-solves with proof recording, so the
  // emitted verdict stays checkable even when no proof file was requested.
  const bool proof_backed_required = options.proof_requested || options.certified;
  const bool fence_specialists = proof_backed_required;
  // Step-1 GF(2) builder retain unfences ONLY the xor-gauss specialist,
  // and only for an --lrup request wired by main.cpp
  // (options.gf2_proof_mode != kNone): the specialist then returns a
  // verdict solely on a self-checked builder PASS (see
  // xor_gauss_specialist). Every other specialist stays fenced under a
  // proof-backed run, and --proof/--certified runs keep kNone (fenced).
  const bool gf2_builder_retain =
      options.gf2_proof_mode != CompetitiveSearchOptions::Gf2ProofMode::kNone;
  const bool fence_xor_gauss = proof_backed_required && !gf2_builder_retain;
  if (fence_specialists &&
      ((options.xor_gauss && fence_xor_gauss) || options.feature_transform ||
       options.binary_factor || options.satsuma_lane || options.specialists ||
       options.iterative_symmetry))
    SynchronizedStderrLine()
        << "c proof-backed: specialist lanes fenced off (no RUP derivation "
           "against original clauses)\n";
  // IDs identify strategies, independent of which lanes the detectors admit.
  enum LaneStream : std::uint64_t {
    Original, Fallback, Preprocessed, Symmetry, Reassigned, Alternate,
    Seqbest, DefaultClone, BinaryFactor, FeatureTransform, Satsuma, LocalSearch,
    BinaryFactorInprocess, Elimsub, Kissat, KissatProof
  };
  const auto configure_lane = [&](Solver& solver, LaneStream stream) {
    configure(solver);
    if (options.seed) solver.set_seed(worker_seed(options.seed, stream));
    if (options.progress_callback)
      solver.set_progress_callback(options.progress_callback);
  };
  // Overall deadline at function entry (RB-B): the limit clock starts
  // here -- validation scans included -- and detector stages are gated
  // against detector_deadline, reserving the tail of the budget for the
  // actual race. (The deadline watchdog itself is declared in the race
  // scaffolding hoisted above the detector stages; see there.)
  const auto entry = std::chrono::steady_clock::now();
  auto deadline = std::chrono::steady_clock::time_point::max();
  if (options.time_limit_seconds > 0)
    deadline = entry +
               std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                   std::chrono::duration<double>(options.time_limit_seconds));
  // Detector budget (finite limits only; unlimited stays unbounded as
  // before): detectors may consume at most
  //   min(limit * 0.5, limit - reserve, 2.0s),  reserve = max(1s, 10% of limit)
  // so the race always keeps at least `reserve`. The 2.0s absolute cap comes
  // from the wave-46 detector-latency audit (detbudget): on the frozen30
  // re-baseline the four genuine specialist-lane wins each needed <=0.67s of
  // detection, while sembuster-class scans burned up to 28.4s (budget was
  // min(0.5*limit, ...) = 30s at a 60s cap) for aux<=46 transforms the
  // admission gate then mostly discards. Each detector stage re-checks
  // detectors_open() before starting; once closed, every remaining detector
  // is skipped (treated as not detected) and the race proceeds. Every
  // stage also receives detector_deadline as a hard in-loop deadline
  // (below; time_point::max() when unlimited, so the in-loop checks are
  // clock-free no-ops then): xor-gauss, feature-transform, specialize and
  // binary-factor bail at periodic in-loop checks (typically every 1024
  // units, every 64 windows for xor-gauss) and a bail discards the stage
  // result entirely (false-negative only -- no verdict or transform is
  // claimed). Residual: binary-factor bail still tears down its
  // adj/final_bin hash maps, an uninterruptible cost proportional to the
  // nodes built before the deadline at multi-million-edge scale (plus the
  // single rebuild map copy guarded by the post-copy check); a stage
  // admitted just before the deadline can still overrun by at most one
  // check interval plus that teardown (see the audit, idx23).
  const auto detector_deadline = [&] {
    if (deadline == std::chrono::steady_clock::time_point::max())
      return std::chrono::steady_clock::time_point::max();
    const double reserve_seconds =
        std::max(1.0, options.time_limit_seconds * 0.1);
    const double budget_seconds =
        std::min({options.time_limit_seconds * 0.5,
                  std::max(0.0, options.time_limit_seconds - reserve_seconds), 2.0});
    return entry + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                       std::chrono::duration<double>(budget_seconds));
  }();
  const auto detectors_open = [&] {
    return std::chrono::steady_clock::now() < detector_deadline;
  };
  if (variables < 0 || variables > std::numeric_limits<int>::max() / 2 + 1)
    throw std::invalid_argument("invalid CNF variable count");
  for (const auto& clause : cnf)
    for (int lit : clause)
      if (lit == 0 || lit < -variables || lit > variables)
        throw std::invalid_argument("CNF literal outside the declared variable range");
  // Router shadow (observability only): fingerprint once, then attach the
  // tier label to every return path below. No-op when disabled. The
  // computation itself is deferred to just after the deadline watchdog
  // starts (below, H1), so --time-limit bounds it via the watchdog's stop
  // token plus the detector_deadline passed in; attach_router (defined
  // next) only captures the optional by reference and runs on return
  // paths after that point.
  std::optional<RouterFingerprint> router_fp;
  std::size_t router_aux_value = 0;
  std::size_t router_feat_value = 0;
  bool router_prim_value = false;
  // Observational harvests attached on every return path below (the
  // xor-gauss specialist's GE work, and the farkas lane's abstain code).
  // Written only by the farkas lane thread under the mutex, and by the
  // main thread in the sequential detector stages.
  Stats xor_ge_pending;
  std::mutex farkas_abstain_mutex;
  std::string farkas_abstain_reason;
  std::uint64_t farkas_abstain_n = 0;
  const auto attach_router = [&](CnfSearchResult& result) {
    if (result.method == nullptr || std::string_view(result.method) != "xor-gauss") {
      result.stats.ge_rows_touched += xor_ge_pending.ge_rows_touched;
      result.stats.ge_row_entries_scanned += xor_ge_pending.ge_row_entries_scanned;
      result.stats.ge_wordops += xor_ge_pending.ge_wordops;
      result.stats.ge_det_visits_prim += xor_ge_pending.ge_det_visits_prim;
      result.stats.ge_det_visits_win += xor_ge_pending.ge_det_visits_win;
      result.stats.ge_abstain_cap_visits_prim += xor_ge_pending.ge_abstain_cap_visits_prim;
      result.stats.ge_abstain_cap_visits_win += xor_ge_pending.ge_abstain_cap_visits_win;
      result.stats.ge_abstain_matrix_cap += xor_ge_pending.ge_abstain_matrix_cap;
    }
    if (result.farkas_abstain_n == 0) {
      std::lock_guard<std::mutex> lock(farkas_abstain_mutex);
      if (farkas_abstain_n > 0) {
        result.farkas_abstain_reason = farkas_abstain_reason;
        result.farkas_abstain_n = farkas_abstain_n;
      }
    }
    if (!router_fp) return;
    const bool prim_inc = router_fp->gf2_inconsistent || router_prim_value;
    const auto tier = eval_router_tier(*router_fp, prim_inc, proof_backed_required);
    result.router_strategy = tier.rule;
    result.router_tier = tier.tier;
    result.router_reason = tier.reason;
    result.fp_vars = router_fp->vars;
    result.fp_clauses = router_fp->clauses;
    result.fp_lits = router_fp->lits;
    result.fp_avglen = router_fp->avglen;
    result.fp_fracbin = router_fp->fracbin;
    result.fp_xor3 = router_fp->xor3;
    result.fp_xor2 = router_fp->xor2;
    result.fp_occmax = router_fp->occmax;
    result.fp_occmed = router_fp->occmed;
    result.fp_pairmax = router_fp->pairmax;
    result.fp_paircapped = router_fp->paircapped;
    result.fp_small = router_fp->small;
    result.fp_prim_inconsistent = prim_inc;
    result.fp_seconds = router_fp->seconds;
    SynchronizedStderrLine()
        << "c router_strategy rule=" << tier.rule << " tier=" << tier.tier
        << " reason=" << tier.reason << " vars=" << router_fp->vars
        << " clauses=" << router_fp->clauses << " lits=" << router_fp->lits
        << " avglen=" << router_fp->avglen << " fracbin=" << router_fp->fracbin
        << " xor3=" << router_fp->xor3 << " xor2=" << router_fp->xor2
        << " occmax=" << router_fp->occmax << " occmed=" << router_fp->occmed
        << " pairmax=" << router_fp->pairmax
        << " paircapped=" << (router_fp->paircapped ? 1 : 0)
        << " small=" << (router_fp->small ? 1 : 0)
        << " prim_inconsistent=" << (prim_inc ? 1 : 0)
        << " gf2capped=" << (router_fp->gf2_capped ? 1 : 0)
        << " aux=" << router_aux_value << " featblocks=" << router_feat_value
        << " fps=" << router_fp->seconds << '\n';
  };
  // ---------------------------------------------------------------------------
  // Race scaffolding, hoisted above the detector stages (detector
  // prologue fix, P1 debate #1): thread budget + admission, all lane
  // solvers, stop_all(), the deadline watchdog, the seqbest/default-clone
  // configuration, race result state, and the launch() lambda are declared
  // HERE, before the synchronous detector stages below, so the two
  // baseline lanes can launch immediately (see baseline_lanes_started)
  // and the detectors run on this thread concurrently with them. The
  // detectors observe `stop` through their cancel flag and bail with the
  // usual deadline-discard result when a baseline lane wins, the watchdog
  // fires, or a lane errors. Everything from the detector stages onward
  // is unchanged: specialist lanes launch after the detectors finish, in
  // the original priority order, so admission priorities, detector
  // budget/deadline semantics, admission logging, the binary-factor gate,
  // proof-discard logic, and lane stats are all preserved. In sequential
  // (non-race) mode no baseline workers are launched here and the flow
  // below is exactly as before.
  // ---------------------------------------------------------------------------
  // Thread budget + priority admission for the parallel race below (the
  // sequential paths further down and the early sequential return run on
  // the calling thread and need no slot; the detector stages also run on
  // the calling thread, concurrently with the baseline lanes launched
  // under this scaffolding, and are not lane threads -- like
  // solve_bounded()'s timers they are not counted against the lane
  // budget, so peak runnable threads during the detector window are
  // thread_budget lanes + the calling thread). At most thread_budget lane jthreads
  // SOLVE at once; the rest queue. Admission priority is the launch order
  // in the race block below: (1) seqbest, (2) default-clone, (2b)
  // elimsub-cdcl (only if enabled; detector-independent, launched with
  // the baselines), (3) binary-factor (only if detected),
  // (3b) binary-factor-inprocess (only
  // if enabled and the binary-factor transform was gate-admitted), (4) feature-transform (only if
  // detected), (5) satsuma-lane (only if enabled and small_formula),
  // (5b) kissat-lane (only if enabled; appended after satsuma-lane, no
  // small_formula gate), (5c) kissat-seed-lane then kissat-proof-lane
  // (only if enabled; appended after kissat-lane / kissat-seed-lane
  // respectively, no small_formula gate), (6) portfolio-focused, (7) preprocessed-cdcl, (8) portfolio-stable
  // (the original solver playing that role; launched as "original-cdcl"
  // when clause sharing is off), (9) symmetry (only if small_formula),
  // (10) reassigned-cdcl. Reservation happens synchronously
  // in launch() on this thread, in launch order, so the first
  // thread_budget lanes hold slots deterministically regardless of thread
  // scheduling; later lanes queue FIFO (= priority order) and a finishing
  // lane hands its slot to the queue front. Winner-stop / deadline /
  // error all set `stop` and notify the admission CV: queued lanes abort
  // with a zero-work UNKNOWN lane summary and never start solving.
  // solve_bounded()'s short-lived timer threads are not lane threads and
  // are not counted. Budget: options.max_threads > 0 wins, else
  // hardware_concurrency(), else 4 (hardware_concurrency may return 0).
  std::size_t thread_budget = [&] {
    if (options.max_threads > 0) return static_cast<std::size_t>(options.max_threads);
    const unsigned hardware = std::thread::hardware_concurrency();
    return hardware ? static_cast<std::size_t>(hardware) : std::size_t{4};
  }();
  // Lane memory admission (complexity audit H3): every admitted lane
  // loads its own Solver, whose dense per-variable arrays (synsat.cpp
  // ensure_variable; ~150 B/var by the code's own estimate at
  // synsat.cpp:104-107, watch lists dominating) scale with the DECLARED
  // variable count, so a single literal near 2^24 multiplies into GBs
  // per lane x thread_budget lanes. Mirror cube search's budget
  // semantics (cube_search.cpp run(): baseline process memory +
  // memory_fraction of the physical memory then available;
  // cube_search.hpp default fraction 0.85): estimate per-lane bytes
  // conservatively as 256 B/declared variable (the ~150 B/var dense
  // arrays plus headroom for growth/learned clauses) + 4 B/input
  // literal (clause arena copy), and admit only as many lanes as fit.
  // A reduction keeps at least 1 admitted lane (lanes then serialize in
  // admission priority order; the seqbest/default-clone baselines still
  // run). If ONE lane alone exceeds the budget, the parallel race is
  // refused: the effective cascade/sharing modes below are forced off,
  // so the existing sequential competitive path (one in-memory solver
  // at a time, identical single-solver footprint to plain sequential
  // mode) runs instead of amplifying it x lanes. Unknown available
  // memory (available_memory_bytes()==0) leaves the budget unchanged,
  // as in cube search.
  bool memory_guard_sequential = false;
  {
    std::uint64_t total_lits = 0;
    for (const auto& clause : cnf) total_lits += clause.size();
    const auto sat_mul = [](std::uint64_t a, std::uint64_t b) {
      return (b != 0 && a > (std::numeric_limits<std::uint64_t>::max)() / b)
                 ? (std::numeric_limits<std::uint64_t>::max)()
                 : a * b;
    };
    const auto sat_add = [](std::uint64_t a, std::uint64_t b) {
      return (std::numeric_limits<std::uint64_t>::max)() - a < b
                 ? (std::numeric_limits<std::uint64_t>::max)()
                 : a + b;
    };
    const std::uint64_t per_lane = sat_add(
        sat_mul(static_cast<std::uint64_t>(variables), 256), sat_mul(total_lits, 4));
    const std::uint64_t baseline = process_memory_bytes();
    const std::uint64_t available = available_memory_bytes();
    if (available > 0 && per_lane > 0) {
      const auto extra = static_cast<std::uint64_t>(
          static_cast<long double>(available) * 0.85L);
      const std::uint64_t budget =
          baseline > (std::numeric_limits<std::uint64_t>::max)() - extra
              ? (std::numeric_limits<std::uint64_t>::max)()
              : baseline + extra;
      const std::uint64_t admitted = budget / per_lane;
      if (admitted == 0) {
        memory_guard_sequential = true;
        thread_budget = 1;
        SynchronizedStderrLine()
            << "c competitive memory guard: per-lane estimate " << per_lane
            << " bytes exceeds budget " << budget << " bytes (baseline "
            << baseline << " + 0.85*available " << available
            << ", vars=" << variables << " lits=" << total_lits
            << "); parallel race refused, sequential competitive path used\n";
      } else if (admitted < thread_budget) {
        const std::size_t before = thread_budget;
        thread_budget = static_cast<std::size_t>(admitted);
        SynchronizedStderrLine()
            << "c competitive memory guard: lane budget reduced " << before
            << " -> " << thread_budget << " (per-lane estimate " << per_lane
            << " bytes, budget " << budget << " bytes, vars=" << variables
            << " lits=" << total_lits << ")\n";
      }
    }
  }
  const bool cascade_effective = options.cascade && !memory_guard_sequential;
  const bool sharing_effective =
      options.sharing_portfolio && !memory_guard_sequential;
  std::mutex admission_mutex;
  std::condition_variable admission_cv;
  std::size_t admission_running = 0;  // slots held or reserved, guarded by admission_mutex
  std::deque<std::shared_ptr<LaneAdmissionTicket>> admission_queue;
  std::atomic<bool> stop{false};
  // Dedicated cancel token for the kissat-proof lane only (see
  // kissat_lane_search_impl): set by every race-ending stop_all(), but
  // deliberately not by the selective stop used while a factored UNSAT
  // win waits for the proof lane (proof preference).
  std::atomic<bool> kissat_proof_stop{false};
  KissatProofProgress kissat_proof_progress;
  Solver original, alternate, simplified, symmetric, reassigned, fallback, seqbest,
      clone, binary_factored, binary_factored_inprocess, feature_transformed,
      satsuma_transformed, elimsub;
  std::mutex mutex;
  std::condition_variable preprocessing_done;
  bool preprocessing_finished = false;
  // Selective stop for the proof preference: interrupts every solver
  // lane and wakes the admission queue exactly like stop_all(), but
  // leaves kissat_proof_stop clear so the proof lane keeps running.
  const auto stop_all_except_kissat_proof = [&] {
    stop.store(true, std::memory_order_relaxed);
    original.interrupt();
    alternate.interrupt();
    simplified.interrupt();
    symmetric.interrupt();
    reassigned.interrupt();
    fallback.interrupt();
    seqbest.interrupt();
    clone.interrupt();
    binary_factored.interrupt();
    binary_factored_inprocess.interrupt();
    feature_transformed.interrupt();
    satsuma_transformed.interrupt();
    elimsub.interrupt();
    preprocessing_done.notify_all();
    // Wake queued lanes so they can observe `stop` and abort unsolved.
    // Locking first closes the missed-wakeup race between a waiter's
    // predicate check and its sleep on admission_cv.
    {
      std::lock_guard<std::mutex> admission_lock(admission_mutex);
    }
    admission_cv.notify_all();
  };
  // Race-ending stop (any winner, deadline watchdog, fatal error):
  // additionally cancels the kissat-proof lane through its dedicated
  // token, exactly as the shared `stop` flag cancelled it before the
  // preference existed. The watchdog's deadline therefore bounds a
  // preference wait too: at expiry the proof lane is killed/discarded
  // and the wrapper falls back to the factored verdict in hand.
  const auto stop_all = [&] {
    kissat_proof_stop.store(true, std::memory_order_relaxed);
    stop_all_except_kissat_proof();
  };
  // Deadline watchdog (as in main.cpp): at expiry stop_all() interrupts
  // every solver this search may be running, including on the sequential
  // path, which has no worker threads. Declared after the solvers, so it
  // is halted and joined before they are destroyed.
  // RB-B note: this watchdog used to start only after the detector
  // stages; the detector-prologue fix hoists the whole race scaffolding
  // (solvers, admission state, stop_all, this watchdog) above the
  // detectors, so it now starts before them. That buys cooperative
  // cancellation: at deadline expiry stop_all() sets `stop`, which the
  // detector stages poll through their cancel flag (threaded into the
  // wave-47/48 deadline checks) and bail with the usual discard result
  // instead of running on to detector_deadline. The sequential
  // specialist solves still run under solve_bounded()'s own deadline
  // timer, and detector_deadline gating is unchanged.
  struct DeadlineWatchdog {
    std::mutex mutex;
    std::condition_variable wake;
    bool halted = false;
    std::thread thread;
    void halt() {
      { std::lock_guard<std::mutex> lock(mutex); halted = true; }
      wake.notify_all();
      if (thread.joinable()) thread.join();
    }
    ~DeadlineWatchdog() { halt(); }
  } watchdog;
  if (options.time_limit_seconds > 0) {
    watchdog.thread = std::thread([&] {
      std::unique_lock<std::mutex> lock(watchdog.mutex);
      if (!watchdog.wake.wait_until(lock, deadline, [&] { return watchdog.halted; })) {
        lock.unlock();
        // Hold mutex so a waiter cannot miss the notification between
        // checking the stop flag and sleeping on the condition variable.
        std::lock_guard<std::mutex> guard(mutex);
        stop_all();
      }
    });
  }
  // Router fingerprint (H1): computed only AFTER the deadline watchdog
  // above is running, with detector_deadline and the race stop token, so
  // the census GF(2) elimination is bounded by --time-limit even though
  // it runs on this (calling) thread. Previously it ran before the
  // watchdog existed and ignored the limit entirely.
  if (options.router_shadow)
    router_fp = compute_router_fingerprint(cnf, variables, detector_deadline, &stop);
  configure_lane(original, Original);
  const bool can_symmetry = small_formula(cnf, variables);
  // External satsuma lane gate: option on, path present, and the formula
  // small enough that a temp DIMACS copy + external fix is bounded waste
  // (the same small_formula gate as the internal symmetry lane). Proof
  // eligibility is the caller's concern: this lane's UNSAT is unverified,
  // and main.cpp never enables it when a proof is requested.
  const bool satsuma_lane_enabled =
      options.satsuma_lane && !fence_specialists && !options.satsuma_path.empty() &&
      can_symmetry;
  if (options.satsuma_lane && !options.satsuma_path.empty() && !can_symmetry) {
    std::size_t total_literals = 0;
    for (const auto& clause : cnf) total_literals += clause.size();
    SynchronizedStderrLine()
        << "c satsuma-lane disabled (small_formula gate: vars=" << variables
        << " clauses=" << cnf.size() << " literals=" << total_literals << ")\n";
  }
  // External kissat lane gate: option on + path present. Deliberately NO
  // small_formula gate (kissat's value is on large/hard formulas; the
  // temp DIMACS copy cost is borne by the lane thread itself, after it
  // wins a thread-budget slot) and NO proof-backed fencing: the lane's
  // SAT is verified against the original CNF, and its unverified UNSAT
  // is handled by the caller's method-agnostic competitive discard
  // (discard + proof-recording re-solve under proof_backed_required),
  // exactly like the elimsub lane. Thread-budget admission (slot only
  // if budget allows, clean abort while queued) is launch()'s.
  const bool kissat_lane_enabled =
      options.kissat_lane && !options.kissat_path.empty();
  if (options.kissat_lane && options.kissat_path.empty())
    SynchronizedStderrLine()
        << "c kissat-lane disabled (no kissat path resolved)\n";
  // Proof lane gate: same resolved binary (kissat_path), its own kill
  // switch in main.cpp. No small_formula gate and no proof-backed
  // fencing, exactly like the factored lane (its UNSAT is verified
  // in-lane when budget allows, unverified otherwise, and main.cpp's
  // discard handles proof-requested runs uniformly).
  // Budget admission (see kissat_proof_lane_min_budget_seconds for the
  // threshold derivation): with a finite deadline and less than the
  // minimum remaining now, the proof lane could never solve within its
  // 70% cap + transcode/check tail, so do not launch it at all -- its
  // slot goes to a portfolio lane instead of a core burned duplicating
  // the factored lane. The lane re-checks at thread start (queue delay
  // can erode the budget after launch). Unlimited races always admit.
  const bool kissat_proof_lane_requested =
      options.kissat_proof_lane && !options.kissat_path.empty();
  const double kissat_proof_min_budget = kissat_proof_lane_min_budget_seconds();
  const bool kissat_proof_deadline_finite =
      deadline != std::chrono::steady_clock::time_point::max();
  const double kissat_proof_remaining =
      kissat_proof_deadline_finite
          ? std::chrono::duration<double>(deadline - std::chrono::steady_clock::now())
                .count()
          : 0.0;
  const bool kissat_proof_lane_budget_ok =
      !kissat_proof_deadline_finite ||
      kissat_proof_remaining >= kissat_proof_min_budget;
  const bool kissat_proof_lane_enabled =
      kissat_proof_lane_requested && kissat_proof_lane_budget_ok;
  if (options.kissat_proof_lane && options.kissat_path.empty())
    SynchronizedStderrLine()
        << "c kissat-proof-lane disabled (no kissat path resolved)\n";
  if (kissat_proof_lane_requested && !kissat_proof_lane_budget_ok)
    SynchronizedStderrLine()
        << "c kissat-proof-lane disabled (remaining budget "
        << kissat_proof_remaining << "s < minimum " << kissat_proof_min_budget
        << "s; env SYNSAT_KISSAT_PROOF_MIN_BUDGET_S overrides)\n";
  // Seed lane gate: same resolved binary, its own kill switch in
  // main.cpp, no small_formula/budget-partition gate (it is the
  // factored lane plus --seed, so it gets the full remaining budget
  // like the factored lane). Only the seed range is validated here
  // (kissat's documented [0, 2147483647]); main.cpp already rejects
  // an invalid SYNSAT_KISSAT_SEED before wiring, this catches direct
  // library callers. Thread-budget admission is launch()'s.
  const bool kissat_seed_in_range =
      options.kissat_seed >= 0 && options.kissat_seed <= 2147483647LL;
  const bool kissat_seed_lane_enabled = options.kissat_seed_lane &&
                                        !options.kissat_path.empty() &&
                                        kissat_seed_in_range;
  if (options.kissat_seed_lane && options.kissat_path.empty())
    SynchronizedStderrLine()
        << "c kissat-seed-lane disabled (no kissat path resolved)\n";
  else if (options.kissat_seed_lane && !options.kissat_path.empty() &&
           !kissat_seed_in_range)
    SynchronizedStderrLine()
        << "c kissat-seed-lane disabled (seed " << options.kissat_seed
        << " outside kissat range [0, 2147483647])\n";
  // Proof-preference enablement (see CompetitiveSearchOptions): a
  // deferrable kissat lane (factored, or the Wave-107 seeded lane --
  // same unverified-UNSAT trust shape) and the proof lane must actually
  // be enabled (a win to defer and a proof lane to wait for), the env
  // kill-switch must be off, and
  // either the run is not proof-backed-required or the caller marked
  // it emit-eligible (kissat_proof_emit_eligible: a verified proof-lane
  // win will be emitted to --proof or accepted under --certified, so
  // converting the factored win saves the sequential re-solve instead
  // of merely burning budget it needs). Other proof-backed runs
  // (LRUP formats) keep the pre-preference race bit-identical.
  // Evaluated once here; the finite-deadline / lane-phase conditions
  // are checked at decision time in launch().
  const bool kissat_proof_preference_enabled =
      options.kissat_proof_preference &&
      (kissat_lane_enabled || kissat_seed_lane_enabled) &&
      kissat_proof_lane_enabled &&
      (!proof_backed_required || options.kissat_proof_emit_eligible) &&
      !kissat_proof_preference_env_killed();
  // Sequential-best worker: the configuration that wins sequentially
  // (--modes-vmtf --reduce cadical, no inprocessing unless the CLI asked
  // for it via configure()). The variant must precede set_mode_switching,
  // which recomputes vmtf_ from it; a bare set_decision_heuristic(Vmtf)
  // would be transient and undone at the first mode switch.
  configure_lane(seqbest, Seqbest);
  seqbest.set_mode_variant(true, false);
  seqbest.set_mode_switching(true);
  // configure() sets the CLI's 5000-conflict first phase, which measurably
  // slows the VMTF-focused trajectory (mrpp 5.2s at 1000 vs 10.6s at 5000);
  // seqbest replicates the sequential --modes-vmtf configuration exactly.
  seqbest.set_first_mode_phase_conflicts(1000);
  // Default-clone lane: configure() ONLY -- no mode/heuristic/inprocessing
  // overrides and no sharing callbacks -- so its trajectory is identical
  // to the sequential default under the same CLI flags (including the
  // 5000-conflict first phase configure() applies to the VSIDS-focused
  // variant). Competitive mode is then never much worse than sequential
  // default: this lane replicates the default trajectory.
  configure_lane(clone, DefaultClone);
  // Elimsub lane (only when explicitly enabled): the same sequential
  // configuration as default-clone (plain configure() only -- no
  // mode/heuristic/inprocessing overrides beyond the one below), plus
  // exactly the sequential `--eliminate --subsume` inprocessing:
  // subsume+eliminate on, probe/vivify/substitute off and
  // eliminate_per_round uncapped (0), regardless of any --inprocess
  // flags the CLI configure() applied. This replicates the measured
  // sequential ELIMSUB arm (default CLI config + --eliminate
  // --subsume; SDP_106 identity 35.6s) without inheriting the
  // preprocessed lane's probe/vivify or VMTF variant. No proof
  // recording is enabled on any lane solver.
  if (options.elimsub_lane) {
    configure_lane(elimsub, Elimsub);
    InprocessOptions elimsub_inprocess;
    elimsub_inprocess.subsume = elimsub_inprocess.eliminate = true;
    elimsub.set_inprocessing(elimsub_inprocess);
  }
  std::shared_ptr<const CnfFormula> reduced_formula;
  std::atomic<bool> reduced_ready{false};
  CnfSearchResult winner;
  std::exception_ptr error;
  std::vector<std::jthread> workers;
  // Per-lane results, collected before UNKNOWN results are discarded so a
  // deadline/stop UNKNOWN can report the work actually done (see below).
  // Guarded by mutex; next_lane is bumped only on this (launching) thread.
  std::vector<std::pair<std::size_t, CompetitiveLaneSummary>> collected_lanes;
  Stats lane_aggregate;
  std::size_t next_lane = 0;
  // Kissat proof-preference state (guarded by mutex): while pending,
  // `winner` holds the factored kissat-lane UNSAT verdict already in
  // hand and every lane except the proof lane has been stopped; the
  // proof lane's wrapper resolves the wait when its search returns
  // (converted -> winner becomes the proof result; anything else ->
  // fell_back on the factored winner). kissat_proof_finished_result
  // is the proof lane's returned result once finished (published by
  // its wrapper under mutex before any winner logic), so a factored
  // decision that loses the lock race to a just-finished verified
  // proof lane can adopt it without waiting.
  bool kissat_proof_preference_pending = false;
  std::chrono::steady_clock::time_point kissat_proof_preference_started{};
  double kissat_proof_preference_estimated_seconds = 0;
  // Wait-bound state (guarded by mutex; meaningful only while
  // pending): expiry = started + bound seconds, where the bound is
  // min(remaining-to-deadline, max(5s, 2.0 * factored-win-wall)) --
  // see kKissatProofPreferenceMinFactoredWinSeconds. At expiry the
  // factored worker's poll loop (in launch()) sets
  // kissat_proof_preference_bound_hit and the proof lane's stop
  // token; the resolver reports the hit so the fell-back log line
  // can say "(preference wait bound expired)".
  std::chrono::steady_clock::time_point kissat_proof_preference_expiry{};
  double kissat_proof_preference_bound_seconds = 0;
  bool kissat_proof_preference_bound_hit = false;
  std::shared_ptr<const CnfSearchResult> kissat_proof_finished_result;
  // Remaining-budget estimate for the still-running proof lane, from
  // the lane's own budget logic (kissat_lane_search_impl): with a
  // finite race deadline its solve is capped at 70% of the budget
  // remaining at lane start and its check is deadline-cancellable, so
  // while it is solving (phase 1, now < its solve cap) its worst-case
  // finish is bounded by the race deadline itself (solve cap + the
  // reserved check window); while checking (phase 2) the advertised
  // records/20000 check estimate is returned as the (mid-band)
  // estimate but no longer hard-rejects: the checker aborts at the
  // deadline and the wrapper resolves fell_back, so the worst-case
  // finish is likewise the deadline and an underestimated-rate check
  // can still convert. Returns seconds-from-now (phase 1: the bound
  // itself; phase 2: the advertised estimate), or -1 when no wait is
  // justified (no finite deadline -- no budget partition to estimate
  // against -- lane idle/queued/finished, solve cap already
  // exhausted, or no budget remains). Assumes mutex held; takes the
  // progress leaf mutex briefly.
  const auto kissat_proof_preference_estimate_locked =
      [&](std::chrono::steady_clock::time_point now) -> double {
    if (!kissat_proof_preference_enabled || kissat_proof_finished_result)
      return -1;
    if (deadline == std::chrono::steady_clock::time_point::max()) return -1;
    int phase = 0;
    bool solve_finite = false;
    std::chrono::steady_clock::time_point solve_deadline{};
    double check_estimate = 0;
    {
      std::lock_guard<std::mutex> progress_lock(kissat_proof_progress.mutex);
      phase = kissat_proof_progress.phase;
      solve_finite = kissat_proof_progress.solve_deadline_finite;
      solve_deadline = kissat_proof_progress.solve_deadline;
      check_estimate = kissat_proof_progress.check_estimate_seconds;
    }
    if (phase == 1) {
      if (!solve_finite || now >= solve_deadline || solve_deadline >= deadline)
        return -1;
      // Lane budget partition: solve ends by its cap, check window is
      // the reserved remainder; worst-case finish is the deadline.
      return std::chrono::duration<double>(deadline - now).count();
    }
    if (phase == 2) {
      // Optimistic admission (cancellable check): wait while any budget
      // remains even if the records/20000 estimate overruns it; the
      // estimate is returned unchanged as the recorded/logged estimate.
      // The deadline watchdog + checker poll bound the wait itself.
      return now < deadline ? check_estimate : -1;
    }
    return -1;  // queued/idle/finished: not a running proof lane
  };
  // Resolves a pending preference wait from the proof lane's outcome
  // (mutex held). `usable` is false for outcomes that must never be
  // adopted (invalid SAT model, UNKNOWN, exception). Converted means
  // a verified UNSAT or a (wrapper-validated) SAT replaced the
  // factored winner; anything else records fell_back on it. Returns
  // true when a wait was resolved; callers log after unlocking.
  // bound_hit_out reports whether the wait bound had expired by
  // resolution (the factored worker's flag, or the expiry itself
  // already reached when the proof lane resolved first) so callers
  // can log a bound-expiry fell-back distinctly from a checker
  // deadline abort or a proof-lane verdict failure.
  const auto resolve_kissat_proof_preference_locked =
      [&](const CnfSearchResult& proof_result, bool usable, bool& converted_out,
          double& waited_out, bool& bound_hit_out) -> bool {
    if (!kissat_proof_preference_pending) return false;
    const auto resolved_at = std::chrono::steady_clock::now();
    const double waited = std::chrono::duration<double>(
                              resolved_at -
                              kissat_proof_preference_started)
                              .count();
    const bool bound_hit =
        kissat_proof_preference_bound_hit ||
        (kissat_proof_preference_bound_seconds > 0 &&
         resolved_at >= kissat_proof_preference_expiry);
    // Retained-text UNSAT (caller-emission mode: in-lane check deferred
    // to the caller's check of the written artifact) also converts;
    // proof_text is non-empty only under kissat_proof_retain_text, so
    // non-emit runs are unchanged. A bogus retained text converts here
    // but fails the caller's check, which falls back to re-solve.
    const bool converted =
        usable && (proof_result.status == Result::Sat ||
                   (proof_result.status == Result::Unsat &&
                    (proof_result.proof_verified ||
                     !proof_result.proof_text.empty())));
    if (converted) {
      CnfSearchResult converted_result = proof_result;
      converted_result.kissat_proof_preference_waited = true;
      converted_result.kissat_proof_preference_converted = true;
      converted_result.kissat_proof_preference_fell_back = false;
      converted_result.kissat_proof_preference_wait_seconds = waited;
      converted_result.kissat_proof_preference_estimated_seconds =
          kissat_proof_preference_estimated_seconds;
      winner = std::move(converted_result);
    } else {
      winner.kissat_proof_preference_waited = true;
      winner.kissat_proof_preference_fell_back = true;
      winner.kissat_proof_preference_wait_seconds = waited;
      winner.kissat_proof_preference_estimated_seconds =
          kissat_proof_preference_estimated_seconds;
    }
    kissat_proof_preference_pending = false;
    kissat_proof_preference_bound_hit = false;
    // Decided: cancel token for the (already finishing) proof thread.
    kissat_proof_stop.store(true, std::memory_order_relaxed);
    converted_out = converted;
    waited_out = waited;
    bound_hit_out = bound_hit;
    return true;
  };
  const auto launch = [&](const char* lane_name, auto search) {
    const std::size_t lane_index = next_lane++;
    // Synchronous priority reservation on the launching thread (launches
    // happen in admission-priority order): the first thread_budget lanes
    // reserve a slot here; later lanes queue FIFO behind them. The queue
    // -empty check forbids leapfrogging a queued lane.
    auto ticket = std::make_shared<LaneAdmissionTicket>();
    {
      std::lock_guard<std::mutex> lock(admission_mutex);
      if (admission_running < thread_budget && admission_queue.empty()) {
        ticket->admitted = true;
        ++admission_running;
      } else {
        admission_queue.push_back(ticket);
      }
    }
    workers.emplace_back([&, search, lane_name, lane_index, ticket] {
      LaneSlotGuard slot_guard{&admission_mutex, &admission_cv, &admission_queue,
                               &admission_running, &stop, false};
      {
        bool may_solve = false;
        {
          std::unique_lock<std::mutex> lock(admission_mutex);
          admission_cv.wait(lock, [&] {
            return ticket->admitted || stop.load(std::memory_order_relaxed);
          });
          slot_guard.holds_slot = ticket->admitted;
          may_solve = ticket->admitted && !stop.load(std::memory_order_relaxed);
          if (!ticket->admitted) {
            std::erase(admission_queue, ticket);
          }
        }
        if (!may_solve) {
          // Stopped while queued (or granted just as the race ended): the
          // lane never solves. Report it exactly like a lane whose search
          // returned an empty UNKNOWN -- zero conflicts, no stats, no error.
          bool pref_resolved = false;
          {
            std::lock_guard<std::mutex> lock(mutex);
            collected_lanes.emplace_back(
                lane_index,
                CompetitiveLaneSummary{lane_name, 0, 0.0, "aborted_queued"});
            // Defensive: a preference wait requires the proof lane to
            // be solving, so it cannot be pending here -- but never
            // leave a wait unresolved if scheduling ever says otherwise.
            if (std::string_view(lane_name) == "kissat-proof-lane") {
              bool converted = false;
              double waited = 0;
              bool bound_hit = false;
              pref_resolved = resolve_kissat_proof_preference_locked(
                  CnfSearchResult{}, false, converted, waited, bound_hit);
            }
          }
          if (pref_resolved)
            SynchronizedStderrLine()
                << "c kissat-proof-preference fell-back: factored kissat-lane "
                   "UNSAT kept (proof lane never started)\n";
          return;
        }
      }
      const auto lane_started = std::chrono::steady_clock::now();
      try {
        auto result = search();
        const double lane_wall_s = std::chrono::duration<double>(
                                       std::chrono::steady_clock::now() -
                                       lane_started)
                                       .count();
        const char* lane_outcome =
            result.status == Result::Sat ? "sat"
            : result.status == Result::Unsat
                ? "unsat"
                : "unknown";
        {
          std::lock_guard<std::mutex> lock(mutex);
          const char* effective =
              (result.method && std::string(result.method) != "cdcl") ? result.method : lane_name;
          collected_lanes.emplace_back(
              lane_index,
              CompetitiveLaneSummary{effective, result.stats.conflicts,
                                     lane_wall_s, lane_outcome,
                                     result.satsuma_vars_before,
                                     result.satsuma_vars_after,
                                     result.satsuma_clauses_before,
                                     result.satsuma_clauses_after});
          // Sum every counter: on UNKNOWN the returned stats are an
          // aggregate across lanes (see CnfSearchResult::lanes), not one
          // solver's trajectory.
          lane_aggregate.add_stats(result.stats);
        }
        const bool is_kissat_proof_lane =
            std::string_view(lane_name) == "kissat-proof-lane";
        if (is_kissat_proof_lane) {
          // Publish completion before any winner logic: phase 3 for
          // the estimator, and the finished result (under mutex) so a
          // factored decision racing this return can adopt a verified
          // proof outcome instead of discarding it.
          {
            std::lock_guard<std::mutex> progress_lock(kissat_proof_progress.mutex);
            kissat_proof_progress.phase = 3;
          }
          std::lock_guard<std::mutex> lock(mutex);
          kissat_proof_finished_result =
              std::make_shared<const CnfSearchResult>(result);
        }
        // Preference resolution logging is deferred until after the
        // race mutex is released (stderr lock is never nested under it
        // by this wrapper); the stop itself is issued before the log
        // line so other lanes yield CPU promptly.
        bool pref_resolved = false;
        bool pref_converted = false;
        double pref_waited = 0;
        bool pref_bound_hit = false;
        if (result.status == Result::Sat && !valid_model(cnf, result.model, variables)) {
          // An invalid SAT model is a lane failure, not a silent discard:
          // record the first such failure in the shared error slot so it
          // surfaces (rethrown below) only if no other lane wins.
          {
            std::lock_guard<std::mutex> lock(mutex);
            if (is_kissat_proof_lane)
              pref_resolved = resolve_kissat_proof_preference_locked(
                  result, false, pref_converted, pref_waited, pref_bound_hit);
            if (!error)
              error = std::make_exception_ptr(std::logic_error(
                  "competitive lane returned a SAT model that does not satisfy the original CNF"));
          }
          if (pref_resolved)
            SynchronizedStderrLine()
                << "c kissat-proof-preference fell-back: factored kissat-lane "
                   "UNSAT kept after waiting "
                << pref_waited << "s (proof lane SAT model did not verify)\n";
          return;
        }
        if (result.status == Result::Unknown) {
          if (is_kissat_proof_lane) {
            std::lock_guard<std::mutex> lock(mutex);
            pref_resolved = resolve_kissat_proof_preference_locked(
                result, false, pref_converted, pref_waited, pref_bound_hit);
          }
          if (pref_resolved)
            SynchronizedStderrLine()
                << "c kissat-proof-preference fell-back: factored kissat-lane "
                   "UNSAT kept after waiting "
                << pref_waited << "s"
                << (pref_bound_hit
                        ? " (preference wait bound expired)\n"
                        : " (proof lane finished without a verdict)\n");
          return;
        }
        bool stop_others_after = false;  // selective stop: proof lane survives
        bool stop_all_after = false;     // race-ending stop (incl. proof token)
        bool pref_log_wait = false;
        bool pref_log_adopt_finished = false;
        bool pref_log_cheap_decline = false;
        bool pref_entered_wait = false;
        double pref_estimated = 0;
        double pref_remaining = 0;
        double pref_win_wall = 0;
        double pref_wait_bound = 0;
        std::chrono::steady_clock::time_point pref_wait_expiry{};
        {
          std::lock_guard<std::mutex> lock(mutex);
          if (is_kissat_proof_lane && kissat_proof_preference_pending) {
            pref_resolved = resolve_kissat_proof_preference_locked(
                result, true, pref_converted, pref_waited, pref_bound_hit);
          } else if (winner.status == Result::Unknown) {
            // Wave-107 seed lane: same factored configuration plus
            // --seed, same unverified-UNSAT trust shape, so its win
            // defers to the proof lane exactly like a factored win
            // (without this, a seed win ends the race and cancels the
            // proof lane before any caller emission can happen).
            const bool factored_kissat_unsat =
                (std::string_view(lane_name) == "kissat-lane" ||
                 std::string_view(lane_name) == "kissat-seed-lane") &&
                result.status == Result::Unsat && !result.proof_verified;
            const auto now = std::chrono::steady_clock::now();
            const double estimated =
                (factored_kissat_unsat && kissat_proof_preference_enabled)
                    ? kissat_proof_preference_estimate_locked(now) : -1;
            if (factored_kissat_unsat && kissat_proof_preference_enabled &&
                kissat_proof_finished_result) {
              // The proof lane finished first but lost the lock race:
              // adopt a verified/SAT outcome outright (no wait), else
              // the factored verdict stands immediately.
              const CnfSearchResult& finished = *kissat_proof_finished_result;
              const bool finished_converted =
                  finished.status == Result::Sat ||
                  (finished.status == Result::Unsat &&
                   (finished.proof_verified || !finished.proof_text.empty()));
              if (finished_converted) {
                winner = finished;
                winner.kissat_proof_preference_waited = false;
                winner.kissat_proof_preference_converted = true;
                winner.kissat_proof_preference_fell_back = false;
                winner.kissat_proof_preference_wait_seconds = 0;
                pref_log_adopt_finished = true;
              } else {
                winner = std::move(result);
              }
              stop_all_after = true;
            } else if (estimated >= 0) {
              // Wait-bound gates (in addition to the estimate gates
              // above, unchanged): factored-win wall is race-entry
              // (`entry`, the deadline's clock origin) -> decision.
              // Cheap wins (<5s) never wait; otherwise the wait is
              // capped at min(remaining-to-deadline,
              // max(5s, 2.0 * factored-win-wall)) -- derivation at
              // kKissatProofPreferenceMinFactoredWinSeconds above.
              const double factored_win_wall =
                  std::chrono::duration<double>(now - entry).count();
              const double remaining =
                  std::chrono::duration<double>(deadline - now).count();
              const double wait_bound =
                  std::min(remaining,
                           std::max(kKissatProofPreferenceWaitFloorSeconds,
                                    kKissatProofPreferenceWaitFactor *
                                        factored_win_wall));
              if (factored_win_wall >=
                      kKissatProofPreferenceMinFactoredWinSeconds &&
                  wait_bound > 0) {
                // Defer: factored verdict in hand, every other lane is
                // stopped below, the proof lane keeps its dedicated
                // token. This worker then polls the pending flag
                // below and sets that token at the bound expiry, so
                // the deadline watchdog is no longer the only bound
                // on the wait. The proof wrapper resolves pending
                // on return (converted, or fell_back -- including
                // the bound-expiry cancel).
                winner = std::move(result);
                kissat_proof_preference_pending = true;
                kissat_proof_preference_started = now;
                kissat_proof_preference_estimated_seconds = estimated;
                kissat_proof_preference_expiry =
                    now + std::chrono::duration_cast<
                                std::chrono::steady_clock::duration>(
                                std::chrono::duration<double>(wait_bound));
                kissat_proof_preference_bound_seconds = wait_bound;
                kissat_proof_preference_bound_hit = false;
                winner.kissat_proof_preference_waited = true;
                winner.kissat_proof_preference_estimated_seconds = estimated;
                stop_others_after = true;
                pref_log_wait = true;
                pref_entered_wait = true;
                pref_estimated = estimated;
                pref_remaining = remaining;
                pref_win_wall = factored_win_wall;
                pref_wait_bound = wait_bound;
                pref_wait_expiry = kissat_proof_preference_expiry;
              } else {
                // Cheap factored win: keep the unverified verdict
                // immediately (the proof lane had not already
                // finished -- that adoption is above and stays,
                // being a zero-wait path).
                winner = std::move(result);
                stop_all_after = true;
                pref_log_cheap_decline = true;
                pref_win_wall = factored_win_wall;
              }
            } else {
              winner = std::move(result);
              stop_all_after = true;
            }
          }
        }
        if (stop_others_after) stop_all_except_kissat_proof();
        else if (stop_all_after) stop_all();
        if (pref_log_wait)
          SynchronizedStderrLine()
              << "c kissat-proof-preference wait: " << lane_name
              << " UNSAT unverified; "
                 "awaiting kissat-proof-lane estimated_seconds "
              << pref_estimated << " remaining_seconds " << pref_remaining
              << " factored_win_seconds " << pref_win_wall
              << " wait_bound_seconds " << pref_wait_bound << "\n";
        if (pref_log_cheap_decline)
          SynchronizedStderrLine()
              << "c kissat-proof-preference no-wait: factored win "
              << pref_win_wall << "s below "
              << kKissatProofPreferenceMinFactoredWinSeconds
              << "s floor; unverified verdict kept\n";
        if (pref_log_adopt_finished)
          SynchronizedStderrLine()
              << "c kissat-proof-preference converted: proof lane had already "
                 "finished verified; adopted without waiting\n";
        if (pref_resolved)
          SynchronizedStderrLine()
              << (pref_converted
                      ? "c kissat-proof-preference converted: proof-backed "
                        "kissat-proof-lane win after waiting "
                      : "c kissat-proof-preference fell-back: factored "
                        "kissat-lane UNSAT kept after waiting ")
              << pref_waited << "s"
              << (!pref_converted && pref_bound_hit
                      ? " (preference wait bound expired)"
                      : "")
              << "\n";
        if (pref_entered_wait) {
          // Wait-bound poll: this (factored) worker waits out the
          // bound it just computed, polling the pending flag every
          // 10ms. On resolution (converted or fell_back) it exits at
          // once; at expiry it stamps the bound hit and sets the
          // proof lane's stop token, so the lane aborts at its next
          // poll (external-solve kill, transcode/check token polls)
          // and its wrapper resolves fell_back with wait_seconds
          // ~= the bound (plus that poll latency, recorded honestly
          // by the resolver). Holding this worker's admission slot
          // during the poll is inert: the selective stop already set
          // `stop`, so queued lanes abort regardless, and the proof
          // lane holds its own slot. No new thread is created, so
          // there is no detached-thread lifetime to manage.
          for (;;) {
            bool still_pending = false;
            bool expired = false;
            {
              std::lock_guard<std::mutex> lock(mutex);
              still_pending = kissat_proof_preference_pending;
              if (still_pending &&
                  std::chrono::steady_clock::now() >= pref_wait_expiry) {
                kissat_proof_preference_bound_hit = true;
                kissat_proof_stop.store(true, std::memory_order_relaxed);
                expired = true;
              }
            }
            if (!still_pending || expired) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
          }
        }
      } catch (...) {
        bool pref_resolved = false;
        bool pref_converted = false;
        double pref_waited = 0;
        bool pref_bound_hit = false;
        {
          std::lock_guard<std::mutex> lock(mutex);
          const double lane_wall_s = std::chrono::duration<double>(
                                         std::chrono::steady_clock::now() -
                                         lane_started)
                                         .count();
          collected_lanes.emplace_back(
              lane_index,
              CompetitiveLaneSummary{lane_name, 0, lane_wall_s, "exception"});
          // A dying proof-lane thread resolves its wait as a fallback
          // (winner already holds the factored verdict, so the error
          // below stays latent exactly as for any lane error after a
          // winner). A dying other lane stops the race via stop_all();
          // the proof lane then returns UNKNOWN and resolves likewise.
          if (std::string_view(lane_name) == "kissat-proof-lane")
            pref_resolved = resolve_kissat_proof_preference_locked(
                CnfSearchResult{}, false, pref_converted, pref_waited,
                pref_bound_hit);
          if (!error) error = std::current_exception();
        }
        stop_all();  // a fatal worker error ends the race, like a winner
        if (pref_resolved)
          SynchronizedStderrLine()
              << "c kissat-proof-preference fell-back: factored kissat-lane "
                 "UNSAT kept after waiting "
              << pref_waited << "s (proof lane failed)\n";
      }
    });
  };
  // Join every launched lane worker. Used on the detector early-return
  // paths below, where baseline workers may still be solving: stop_all()
  // is called there first, so the joins return promptly. On the
  // sequential (non-race) paths no workers exist yet and this is a no-op.
  const auto join_workers = [&] {
    for (auto& worker : workers)
      if (worker.joinable()) worker.join();
  };
  // Unwind guard: if a detector stage throws (e.g. bad_alloc) while race
  // baseline workers are solving, stop and join them before the jthread
  // destructors would otherwise block in join() on a solve that nobody
  // interrupted. No-op on every normal path (including early returns).
  struct RaceUnwindGuard {
    std::function<void()> stop_and_join;
    ~RaceUnwindGuard() {
      if (std::uncaught_exceptions() > 0 && stop_and_join) stop_and_join();
    }
  } race_unwind_guard{[&] {
    stop_all();
    join_workers();
  }};
  // Baseline lanes first (detector prologue fix): in race mode seqbest
  // and the default-clone launch HERE, before any detector runs, holding
  // admission slots 1-2 exactly as in the original launch order. Easy
  // instances therefore pay no detector latency on the baseline
  // trajectory; the detectors below overlap the baseline solve and are
  // cancelled through `stop` if a baseline lane wins first.
  const bool race_will_run = cascade_effective || sharing_effective;
  if (race_will_run) {
    launch("seqbest-cdcl",
           [&] { return solve_formula(seqbest, cnf, variables, "seqbest-cdcl", stop); });
    launch("default-clone",
           [&] { return solve_formula(clone, cnf, variables, "default-clone", stop); });
    // Elimsub lane (priority 3, detector-independent): launched here
    // with the baselines, before any detector stage, so it holds the
    // third admission slot whenever the thread budget allows and its
    // solve overlaps the detector window instead of paying it as
    // prologue tax. Placing it after the two proven baseline lanes
    // keeps those trajectories guaranteed slots; placing it first
    // among the remaining lanes is what lets a ~36s-class sequential
    // ELIMSUB solve land inside a 60s competitive cap on machines
    // with only a handful of cores (a last-place lane would sit in
    // the admission queue behind lanes that never finish on their
    // own, and would effectively never run). On a budget below 3 it
    // queues FIFO like every other lane and aborts cleanly (zero-work
    // UNKNOWN summary) if no slot frees before stop. SAT is verified
    // against the original CNF by launch()'s existing check; UNSAT
    // carries no proof (see CompetitiveSearchOptions::elimsub_lane).
    if (options.elimsub_lane) {
      launch("elimsub-cdcl",
             [&] { return solve_formula(elimsub, cnf, variables, "elimsub-cdcl", stop); });
    }
    // Farkas lane (detector+checker, appended last in the options/result
    // structs): launched HERE with the baselines, before any detector
    // stage, so the detector runs on its own lane thread concurrently
    // with seqbest/default-clone and can never delay them (W67
    // detector-prologue lesson; elimsub precedent). Admission slots 1-2
    // are unaffected: it queues behind the two baselines (and elimsub
    // when enabled) and, subject to the thread budget, starts promptly
    // -- a last-place launch would sit queued behind lanes that never
    // finish alone while fast baselines end the race unverified.
    // Proof-eligible, so NOT fenced under proof_backed_required; the
    // lane returns UNKNOWN unless the checker passes bound to the
    // caller-computed id of this exact cnf.
    if (options.farkas_lane && !options.farkas_formula_id_original.empty()) {
      launch("farkas-lane", [&] {
        auto lane_result = farkas_lane_search(cnf, options.farkas_formula_id_original,
                                              options.farkas_retain_cert_text);
        if (lane_result.farkas_abstain_n > 0) {
          std::lock_guard<std::mutex> lock(farkas_abstain_mutex);
          farkas_abstain_reason = lane_result.farkas_abstain_reason;
          farkas_abstain_n = lane_result.farkas_abstain_n;
        }
        return lane_result;
      });
    }
    SynchronizedStderrLine()
        << "c baseline_lanes_started seqbest-cdcl default-clone elapsed="
        << std::chrono::duration<double>(std::chrono::steady_clock::now() - entry).count()
        << '\n';
  }
  if (options.xor_gauss && !fence_xor_gauss && detectors_open() &&
      !stop.load(std::memory_order_relaxed)) {
    XorGaussResult xor_byproduct;
    auto result =
        xor_gauss_specialist(cnf, &xor_byproduct, detector_deadline, &stop,
                             options.gf2_formula_id_original,
                             options.gf2_proof_mode, variables, deadline);
    router_prim_value = xor_byproduct.prim_inconsistent;
    add_ge_to_stats(xor_ge_pending, xor_byproduct);
    // Same deadline rule as the other specialists below: a verdict reached
    // after the deadline is discarded.
    if (result.status == Result::Unsat &&
        std::chrono::steady_clock::now() < deadline &&
        !stop.load(std::memory_order_relaxed)) {
      // Race mode may have baseline lanes solving concurrently: stop and
      // join them before returning, and let an already-decided baseline
      // verdict take precedence over this detector verdict. (Sequential
      // mode has no workers; stop_all()/join_workers() are no-ops there
      // beyond setting the stop flag on the way out.)
      stop_all();
      join_workers();
      {
        std::lock_guard<std::mutex> lock(mutex);
        if (winner.status != Result::Unknown) {
          attach_router(winner);
          return winner;
        }
      }
      attach_router(result);
      return result;
    }
  }
  // Farkas detector stage (sequential competitive paths only): in race
  // mode the farkas lane thread launched with the baselines above does
  // this work concurrently, so it must not also run here. Sequential
  // paths have no baseline workers to delay; the stage is bounded by
  // detectors_open()/detector_deadline like the other specialists and
  // returns a verdict only on a checker PASS bound to the cnf id.
  if (!race_will_run && options.farkas_lane && detectors_open() &&
      !options.farkas_formula_id_original.empty() &&
      !stop.load(std::memory_order_relaxed)) {
    auto result =
        farkas_lane_search(cnf, options.farkas_formula_id_original,
                           options.farkas_retain_cert_text);
    if (result.farkas_abstain_n > 0) {
      std::lock_guard<std::mutex> lock(farkas_abstain_mutex);
      farkas_abstain_reason = result.farkas_abstain_reason;
      farkas_abstain_n = result.farkas_abstain_n;
    }
    if (result.status == Result::Unsat &&
        std::chrono::steady_clock::now() < deadline &&
        !stop.load(std::memory_order_relaxed)) {
      attach_router(result);
      return result;
    }
  }
  // Feature-transform pre-check (before the binary-factor pre-check,
  // same deadline-discard rule): detection is ms-scale, so run it now;
  // when blocks exist the transformed CNF is raced as a portfolio worker
  // below (it must not block the portfolio -- on toughsat_22bits_0 the
  // transformed solve takes ~24s while the default-clone lane wins in
  // ~13s). Only when no race is running does the lane solve sequentially
  // here, exactly like binary_factor_specialist below.
  FeatureTransformResult feature_transform;
  bool feature_transform_ready = false;
  if (options.feature_transform && !fence_specialists && detectors_open() &&
      !stop.load(std::memory_order_relaxed)) {
    auto feature =
        analyze_feature_transform(cnf, variables, detector_deadline, &stop);
    if (feature.has_transform && std::chrono::steady_clock::now() < deadline) {
      router_feat_value = feature.blocks;
      if (!cascade_effective && !sharing_effective) {
        auto result =
            feature_transform_specialist(cnf, variables,
                                         [&](Solver& solver) { configure_lane(solver, FeatureTransform); },
                                         deadline, feature,
                                         options.progress_callback);
        if ((result.status == Result::Sat || result.status == Result::Unsat) &&
            std::chrono::steady_clock::now() < deadline) {
          attach_router(result);
          return result;
        }
      } else {
        feature_transform = std::move(feature);
        feature_transform_ready = true;
      }
    }
  }
  // Binary-factor pre-check (after the xor-gauss/feature-transform
  // pre-checks, same deadline-discard rule): the analyze scan budget alone
  // is effectively unbounded on dense instances (RB-B: >10s on
  // sembuster_7500 under an 8s limit), so it receives detector_deadline as
  // a hard in-loop deadline and a deadline-truncated result
  // (deadline_exceeded, possibly a sound partial factorization) is treated
  // as not detected here -- the race gets the reserved tail either way.
  // When blocks exist (aux > 0) the transformed CNF is raced as a portfolio
  // worker below (it must not block the portfolio -- on SAT instances the
  // factored trajectory can be slower than seqbest, which has to stay free
  // to win). Only when no race is running does the lane solve sequentially
  // here, exactly like feature_transform_specialist.
  BinaryFactorResult binary_factor;
  bool binary_factor_ready = false;
  if (options.binary_factor && !fence_specialists && detectors_open() &&
      !stop.load(std::memory_order_relaxed)) {
    auto factor = analyze_binary_factor(cnf, variables, BinaryFactorOptions{},
                                        detector_deadline, &stop);
    if (factor.has_transform && !factor.deadline_exceeded &&
        std::chrono::steady_clock::now() < deadline) {
      router_aux_value = factor.aux_vars;
      const double reduction_pct =
          factor.binary_before > 0
              ? 100.0 * static_cast<double>(factor.binary_before - factor.binary_after) /
                    static_cast<double>(factor.binary_before)
              : 0.0;
      const bool bf_admitted = options.binary_factor_gate_pct <= 0 ||
                               reduction_pct >= options.binary_factor_gate_pct ||
                               factor.aux_vars >= 100;
      {
        std::ostringstream pct;
        pct << std::fixed << std::setprecision(1) << reduction_pct;
        std::ostringstream gate;
        gate << options.binary_factor_gate_pct;
        SynchronizedStderrLine()
            << "c binary-factor admission aux=" << factor.aux_vars
            << " binary_before=" << factor.binary_before
            << " binary_after=" << factor.binary_after
            << " reduction_pct=" << pct.str()
            << " admitted=" << (bf_admitted ? 1 : 0) << " gate=" << gate.str() << '\n';
      }
      if (bf_admitted) {
      if (!cascade_effective && !sharing_effective) {
        auto result = binary_factor_specialist(cnf, variables,
                                               [&](Solver& solver) { configure_lane(solver, BinaryFactor); },
                                               deadline, factor,
                                               options.progress_callback);
        if ((result.status == Result::Sat || result.status == Result::Unsat) &&
            std::chrono::steady_clock::now() < deadline) {
          attach_router(result);
          return result;
        }
        } else {
          binary_factor = std::move(factor);
          binary_factor_ready = true;
        }
      }
    }
  }
  if (options.specialists && !fence_specialists && detectors_open() &&
      !stop.load(std::memory_order_relaxed)) {
    auto result = specialize(cnf, variables, detector_deadline, &stop);
    // A verdict reached after the deadline is discarded; the watchdog
    // below then stops the general search at once.
    if ((result.status == Result::Unsat ||
         (result.status == Result::Sat && valid_model(cnf, result.model, variables))) &&
        std::chrono::steady_clock::now() < deadline &&
        !stop.load(std::memory_order_relaxed)) {
      // Same concurrent-baseline handling as the xor-gauss return above:
      // stop and join any running baseline lanes, and let an
      // already-decided baseline verdict take precedence.
      stop_all();
      join_workers();
      {
        std::lock_guard<std::mutex> lock(mutex);
        if (winner.status != Result::Unknown) {
          attach_router(winner);
          return winner;
        }
      }
      attach_router(result);
      return result;
    }
  }
  // Detector latency visibility (RB-B): wall time from entry until the
  // detector stages complete (validation scans + synchronous detector
  // stages), so a slow detector stage is attributable from the log
  // alone. In race mode the baseline lanes overlapped this window (see
  // baseline_lanes_started above); a baseline win cancels the remaining
  // detector work via `stop`, so this value is no longer pure prologue
  // tax on the baseline trajectory.
  SynchronizedStderrLine()
      << "c detector_seconds "
      << std::chrono::duration<double>(std::chrono::steady_clock::now() - entry).count()
      << '\n';
  // Thread budget, admission state, lane solvers, stop_all(), the
  // deadline watchdog, and the original-solver configuration are declared
  // in the hoisted race scaffolding above the detector stages (detector
  // prologue fix), where the baseline lanes launch before any detector.
  const auto solve_original = [&](Solver& solver) {
    auto result = solve_formula(solver, cnf, variables, "cdcl", stop);
    if (result.status == Result::Sat && !valid_model(cnf, result.model, variables))
      throw std::logic_error("CDCL model does not satisfy the original CNF");
    return result;
  };
  // UNKNOWN (e.g. deadline) results carry a one-lane summary so callers do
  // not lose this solver's work to a follow-up fallback's zero counters.
  // Winner results are returned untouched (lanes stays empty).
  const auto with_unknown_lane =
      [](CnfSearchResult result, double wall_s = 0) {
        if (result.status == Result::Unknown)
          result.lanes.push_back({result.method ? result.method : "cdcl",
                                  result.stats.conflicts, wall_s, "unknown"});
        return result;
      };
  if (!cascade_effective && !sharing_effective) {
    if (options.iterative_symmetry && can_symmetry && !fence_specialists) {
      const auto reduced = symmetry_preprocess(cnf, variables, stop);
      const auto iter_started = std::chrono::steady_clock::now();
      auto result = solve_formula(original, reduced, variables, "iterative-symmetry", stop);
      const double iter_wall_s = std::chrono::duration<double>(
                                     std::chrono::steady_clock::now() -
                                     iter_started)
                                     .count();
      if (result.status != Result::Sat || valid_model(cnf, result.model, variables)) {
        auto done = with_unknown_lane(std::move(result), iter_wall_s);
        attach_router(done);
        return done;
      }
      configure_lane(fallback, Fallback);
      const auto fb_started = std::chrono::steady_clock::now();
      auto fb_result = solve_original(fallback);
      const double fb_wall_s = std::chrono::duration<double>(
                                   std::chrono::steady_clock::now() -
                                   fb_started)
                                   .count();
      auto recovered =
          with_unknown_lane(std::move(fb_result), fb_wall_s);
      attach_router(recovered);
      return recovered;
    }
    const auto plain_started = std::chrono::steady_clock::now();
    auto plain_result = solve_original(original);
    const double plain_wall_s = std::chrono::duration<double>(
                                    std::chrono::steady_clock::now() -
                                    plain_started)
                                    .count();
    auto plain = with_unknown_lane(std::move(plain_result), plain_wall_s);
    attach_router(plain);
    return plain;
  }

  if (cascade_effective) {
    configure_lane(simplified, Preprocessed);
    if (options.combo_lane) {
      // Wave-46 combo lane: FLAG-ABL R2c's kissat-shaped combo mapped
      // onto this lane -- `--modes-vmtf --reuse-trail --bump-reasons
      // --inprocess --substitute`, WITHOUT `--shrink` (R2c: shrink was
      // dominated on both solves, 26.8s vs 19.5s and 33.9s vs 19.4s, so
      // it is forced off here rather than inherited from the CLI).
      // --inprocess sets probe/vivify/subsume/eliminate (main.cpp); the
      // combo adds --substitute on top, which the stock lane's
      // {true,true,true,true} aggregate leaves false. Trail reuse is
      // included for argv fidelity: R2a/E1 measured it a no-op under
      // VMTF (reuse_trail_level ignores the flag while vmtf_), but in
      // stable VSIDS phases it is the combo's setting. Ordering and
      // the 1000-conflict first phase follow seqbest below, which
      // replicates sequential --modes-vmtf exactly (configure() set
      // 5000 for the VSIDS-focused variant).
      InprocessOptions combo_inprocess;
      combo_inprocess.probe = combo_inprocess.vivify = combo_inprocess.subsume =
          combo_inprocess.eliminate = combo_inprocess.substitute = true;
      simplified.set_inprocessing(combo_inprocess);
      simplified.set_reason_bumping(true);
      simplified.set_trail_reuse(true);
      simplified.set_clause_shrinking(false);
      // Variant BEFORE set_mode_switching: switching recomputes vmtf_
      // from mode_focused_vmtf_, so a bare Vmtf call after it would be
      // undone at the next mode switch.
      simplified.set_mode_variant(true, false);
      simplified.set_mode_switching(true);
      simplified.set_first_mode_phase_conflicts(1000);
    } else {
      simplified.set_inprocessing({true, true, true, true});
      // Variant before the bare heuristic call: a bare Vmtf call is undone at
      // the next mode switch (vmtf_ is recomputed from mode_focused_vmtf_).
      // Inert when CLI switching is off; effective at every switch when on.
      simplified.set_mode_variant(true, false);
      simplified.set_decision_heuristic(DecisionHeuristic::Vmtf);
    }
  }
  if (can_symmetry && (cascade_effective || options.iterative_symmetry)) {
    configure_lane(symmetric, Symmetry);
    symmetric.set_inprocessing({true, true, true, true});
    symmetric.set_restart_policy(RestartPolicy::DynamicLbd);
  }
  if (can_symmetry && cascade_effective) {
    configure_lane(reassigned, Reassigned);
    reassigned.set_inprocessing({true, true, true, true});
    reassigned.set_mode_variant(true, false);  // see simplified lane note above
    reassigned.set_decision_heuristic(DecisionHeuristic::Vmtf);
  }
  if (sharing_effective) {
    configure_lane(alternate, Alternate);
    // The two peers use identical original variable IDs so imported clauses
    // can be enforced directly. Keep all IDs available to future imports.
    original.set_inprocessing({true, true, true, false});
    alternate.set_inprocessing({true, true, true, false});
    original.set_variable_reorder(VariableReorder::RootUnits);
    alternate.set_variable_reorder(VariableReorder::Trail);
    alternate.set_mode_variant(true, false);  // see simplified lane note above
    alternate.set_decision_heuristic(DecisionHeuristic::Vmtf);
    alternate.set_initial_polarity(InitialPolarity::Negative);
    alternate.set_initial_variable_order(InitialVariableOrder::ReverseCreation);
    alternate.set_reduce_policy(ReducePolicy::Kissat);
  }
  // seqbest/default-clone configuration: hoisted with the race
  // scaffolding above the detectors (those lanes launch there).
  // Binary-factor lane: plain configure() parity with the sequential
  // --binary-factor solve (no seqbest-style variant tweaks). stop_all()
  // above interrupts it like every other lane, and the deadline watchdog
  // bounds it through stop_all as well.
  if (binary_factor_ready) configure_lane(binary_factored, BinaryFactor);
  // Binary-factor-inprocess lane (only when explicitly enabled): same
  // configured base as the stock lane, plus the preprocessed lane's
  // inprocessing (probe/vivify/subsume/eliminate; substitute stays OFF,
  // matching sequential --inprocess) and the VMTF variant the
  // preprocessed lane uses. stop_all() interrupts it like every lane.
  if (binary_factor_ready && options.binary_factor_inprocess_lane) {
    configure_lane(binary_factored_inprocess, BinaryFactorInprocess);
    binary_factored_inprocess.set_inprocessing({true, true, true, true});
    binary_factored_inprocess.set_mode_variant(true, false);
    binary_factored_inprocess.set_decision_heuristic(DecisionHeuristic::Vmtf);
  }
  // Feature-transform lane: plain configure() parity with the sequential
  // --feature-transform solve (no seqbest-style variant tweaks).
  // stop_all() above interrupts it like every other lane, and the
  // deadline watchdog bounds it through stop_all as well.
  if (feature_transform_ready) configure_lane(feature_transformed, FeatureTransform);
  // Satsuma lane: plain configure() parity with the sequential
  // --symmetry solve (no seqbest-style variant tweaks). stop_all()
  // interrupts its transformed solve like every other lane; the external
  // satsuma phase itself is bounded only by run_external's timeout.
  if (satsuma_lane_enabled) configure_lane(satsuma_transformed, Satsuma);

  std::mutex exchange_mutex;
  std::deque<std::pair<int, Clause>> shared;
  std::unordered_set<Clause, ClauseHash> shared_clauses;
  const auto solve_peer = [&](Solver& solver, int peer) {
    constexpr std::size_t budget = 1500;
    constexpr int width = 8;
    int max_lbd = 2;
    std::size_t cursor = 0;
    std::vector<const Clause*> incoming;
    std::chrono::steady_clock::time_point last{};
    solver.set_clause_export(variables, width);
    solver.set_clause_export_window(max_lbd, budget);
    solver.set_clause_exchange([&] {
      const auto now = std::chrono::steady_clock::now();
      if (now - last < std::chrono::milliseconds(100) ||
          stop.load(std::memory_order_relaxed)) return false;
      last = now;
      auto batch = solver.take_exported_clauses();
      std::size_t sent = 0, received = 0;
      for (const auto& packet : batch) sent += packet.literals.size();
      if (sent * 4 < budget * 3 && max_lbd < width) ++max_lbd;
      if (sent * 100 > budget * 98 && max_lbd > 2) --max_lbd;
      solver.set_clause_export_window(max_lbd, budget);
      std::lock_guard<std::mutex> lock(exchange_mutex);
      for (auto& packet : batch) {
        if (shared.size() >= 32'768) break;
        auto key = packet.literals;
        std::sort(key.begin(), key.end());
        if (shared_clauses.insert(std::move(key)).second)
          shared.emplace_back(peer, std::move(packet.literals));
      }
      for (; cursor < shared.size(); ++cursor) {
        const auto& [source, clause] = shared[cursor];
        if (source == peer) continue;
        if (received + clause.size() > budget) break;
        incoming.push_back(&clause);
        received += clause.size();
      }
      return !incoming.empty();
    }, [&] {
      for (const auto* clause : incoming) solver.import_clause(*clause);
      incoming.clear();
    });
    auto result = solve_formula(solver, cnf, variables,
                                peer == 0 ? "portfolio-stable" : "portfolio-focused", stop);
    solver.set_clause_exchange({}, {});
    return result;
  };
  // Race result state (winner/error/collected lanes, lane aggregate) and
  // the launch() lambda are declared in the hoisted scaffolding above the
  // detectors; the remaining lanes launch below in the original priority
  // order (seqbest/default-clone already launched pre-detector).
  try {
    // Launch order IS the admission priority (see thread_budget above):
    // seqbest and the default-clone are the two trajectories proven to
    // carry sequential/competitive runs, so they always get first slots;
    // the detector-independent elimsub-cdcl lane (when enabled) launched
    // with them above the detector stages holds slot 3; detected
    // transform lanes (and the satsuma specialist) come next;
    // only then the portfolio pair,
    // preprocessed-cdcl, the symmetry lane and finally reassigned-cdcl
    // (whose local_search half is also the natural spare-slot consumer).
    // seqbest-cdcl and default-clone already launched above the detector
    // stages (detector prologue fix); they hold admission slots 1-2
    // (slot 3 is elimsub-cdcl when enabled).
    if (binary_factor_ready) {
      launch("binary-factor", [&] {
        auto solved = solve_formula(binary_factored, binary_factor.transformed,
                                    binary_factor.transformed_vars, "binary-factor", stop);
        return binary_factor_finish(cnf, variables, deadline, binary_factor,
                                    std::move(solved), &stop, options.progress_callback);
      });
    }
    if (binary_factor_ready && options.binary_factor_inprocess_lane) {
      launch("binary-factor-inprocess", [&] {
        auto solved = solve_formula(binary_factored_inprocess, binary_factor.transformed,
                                    binary_factor.transformed_vars,
                                    "binary-factor-inprocess", stop);
        return binary_factor_finish(cnf, variables, deadline, binary_factor,
                                    std::move(solved), &stop, options.progress_callback,
                                    "binary-factor-inprocess");
      });
    }
    if (feature_transform_ready) {
      launch("feature-transform", [&] {
        auto solved = solve_formula(feature_transformed, feature_transform.transformed,
                                    feature_transform.transformed_vars, "feature-transform",
                                    stop);
        return feature_transform_finish(cnf, variables, deadline, feature_transform,
                                        std::move(solved), &stop, options.progress_callback);
      });
    }
    // Satsuma lane (specialist priority, right after the detected
    // transform lanes): external fix on a temp copy, then the transformed
    // solve on its own solver. Counts against the admission budget like
    // every other lane via launch().
    if (satsuma_lane_enabled) {
      launch("satsuma-lane", [&] {
        return satsuma_lane_search(cnf, variables, satsuma_transformed,
                                   options.satsuma_path, deadline, stop,
                                   options.progress_callback);
      });
    }
    // Kissat lane (appended after the satsuma lane): external kissat on
    // the original CNF (temp copy, or the original path directly when
    // passthrough was wired), stdout verdict captured, SAT
    // verified against the original CNF, UNSAT unverified (main.cpp's
    // competitive discard re-solves it when a proof is required). Counts
    // against the admission budget like every other lane via launch():
    // queued behind the lanes above, it starts only when a slot frees
    // and aborts cleanly if the race ends while queued -- the lane gets
    // a slot only if the budget allows.
    if (kissat_lane_enabled) {
      launch("kissat-lane", [&] {
        return kissat_lane_search(cnf, variables, options.kissat_path,
                                  deadline, stop, options.kissat_input_path);
      });
    }
    // Kissat seed lane (appended after the factored kissat lane, BEFORE
    // the proof lane): same resolved binary and shared lane runner as
    // the factored lane (including Wave-93 original-path passthrough
    // via options.kissat_input_path), plus --seed=<options.kissat_seed>.
    // Admission order rationale (lane-delay analysis): at binding thread
    // budgets the seed lane is the demonstrated winner lane (factorize)
    // yet FIFO-last of the kissat trio starved it to 27.9% of cap behind
    // the proof lane's 70% partition expiry; seed ahead of proof removes
    // that starvation (auto budget: all lanes launch either way). Uses
    // the regular `stop` token, not kissat_proof_stop: during a
    // proof-preference wait the selective stop cancels it like every
    // non-proof lane, and the preference wrapper only adopts
    // proof-lane outcomes while pending, so surviving the selective
    // stop could not produce a verdict the race would take.
    if (kissat_seed_lane_enabled) {
      launch("kissat-seed-lane", [&] {
        return kissat_seed_lane_search(cnf, variables, options.kissat_path,
                                       deadline, stop, options.kissat_seed,
                                       options.kissat_input_path);
      });
    }
    // Kissat proof lane (appended after the factored and seed kissat
    // lanes): same resolved binary, --factor=false with a binary DRUP
    // proof that is transcoded and check_drup-verified against the
    // original CNF within the remaining budget (see
    // kissat_lane_search_impl). Same launch() thread-budget admission:
    // queued behind the lanes above, starts only when a slot frees,
    // aborts cleanly if the race ends while queued.
    if (kissat_proof_lane_enabled) {
      // Dedicated cancel token + progress publication (see
      // kissat_proof_stop): the selective stop during a preference
      // wait must not cancel this lane, while every race-ending
      // stop_all() (winner/deadline/error) still does.
      launch("kissat-proof-lane", [&] {
        return kissat_proof_lane_search(cnf, variables, options.kissat_path,
                                        deadline, kissat_proof_stop,
                                        &kissat_proof_progress,
                                        options.kissat_input_path,
                                        options.kissat_proof_retain_text);
      });
    }
    if (sharing_effective) {
      launch("portfolio-focused", [&] { return solve_peer(alternate, 1); });
    }
    if (cascade_effective)
      launch("preprocessed-cdcl",
             [&] { return solve_formula(simplified, cnf, variables, "preprocessed-cdcl", stop); });
    if (sharing_effective) {
      launch("portfolio-stable", [&] { return solve_peer(original, 0); });
    } else {
      launch("original-cdcl",
             [&] { return solve_formula(original, cnf, variables, "original-cdcl", stop); });
    }
    // Symmetry lane gate (deliberately minimal): the launch condition is
    // unchanged (small_formula-gated via can_symmetry below). The TB-2
    // mitigation for its weak/eager launches is purely its near-last
    // admission priority (9 of 10) under the thread budget above -- it no
    // longer displaces the proven lanes on oversubscribed machines -- not
    // a new detection condition.
    if (can_symmetry && !fence_specialists &&
        (cascade_effective || options.iterative_symmetry)) {
      launch("symmetry-preprocessed-cdcl", [&] {
        std::shared_ptr<const CnfFormula> reduced;
        try {
          reduced = std::make_shared<const CnfFormula>(symmetry_preprocess(cnf, variables, stop));
          const auto size = [](const CnfFormula& formula) {
            std::size_t literals = 0;
            for (const auto& clause : formula) literals += clause.size();
            return literals;
          };
          // Hand the spare lane to the reduced formula when preprocessing
          // removed a substantial part of the work.
          {
            std::lock_guard<std::mutex> lock(mutex);
            if (cascade_effective && !stop.load(std::memory_order_relaxed) &&
                size(*reduced) * 4 < size(cnf) * 3) {
              reduced_formula = reduced;
              reduced_ready.store(true, std::memory_order_relaxed);
            }
            preprocessing_finished = true;
          }
          preprocessing_done.notify_all();
        } catch (...) {
          {
            std::lock_guard<std::mutex> lock(mutex);
            preprocessing_finished = true;
          }
          preprocessing_done.notify_all();
          throw;
        }
        return solve_formula(symmetric, *reduced, variables, "symmetry-preprocessed-cdcl", stop);
      });
    }
    if (cascade_effective && can_symmetry && !fence_specialists) {
      launch("reassigned-cdcl", [&] {
        auto local = local_search(cnf, variables, stop, reduced_ready,
                                  worker_seed(options.seed, LocalSearch));
        if (local.status == Result::Sat) return local;
        std::unique_lock<std::mutex> lock(mutex);
        preprocessing_done.wait(lock, [&] {
          return preprocessing_finished || stop.load(std::memory_order_relaxed);
        });
        const auto reduced = reduced_formula;
        lock.unlock();
        if (!reduced) return CnfSearchResult{};
        return solve_formula(reassigned, *reduced, variables, "reassigned-cdcl", stop);
      });
    }
  } catch (...) {
    {
      std::lock_guard<std::mutex> lock(mutex);
      stop_all();
    }
    throw;
  }
  for (auto& worker : workers) worker.join();
  if (winner.status == Result::Unknown && error) std::rethrow_exception(error);
  if (winner.status == Result::Unknown && !collected_lanes.empty()) {
    // No winner (deadline/stop): report the lanes' summed work instead of
    // the default all-zero stats. winner.stats is an aggregate across
    // workers, not a single trajectory; winner.lanes is in launch order.
    // Winner paths never reach here, so their reporting is unchanged.
    std::sort(collected_lanes.begin(), collected_lanes.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    winner.lanes.reserve(collected_lanes.size());
    for (auto& [lane_index, summary] : collected_lanes) {
      (void)lane_index;
      winner.lanes.push_back(std::move(summary));
    }
    winner.stats = lane_aggregate;
  }
  attach_router(winner);
  return winner;
}

}  // namespace synsat
