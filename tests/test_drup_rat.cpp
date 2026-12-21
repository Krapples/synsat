// RAT fallback behaviour of the forward DRUP checker (check_drup):
// a fresh-variable clause that is not RUP is accepted by vacuous RAT, a
// factoring-burst shape ([-a, X] whose resolvents are the still-present
// originals) is accepted by genuine RAT on -a, a tautological resolvent is
// skipped, a lemma failing RAT on every literal is still rejected, a RAT
// step cannot manufacture a refutation of a satisfiable CNF through the
// permanent root trail, the per-lemma RAT work caps fail closed, and the
// deadline/cancel token bound RAT work as they bound the record loop.
// RUP-only paths are covered by the other drup tests; this file pins the
// cases whose verdicts the RAT fallback intentionally changes.
#include "drup_check.hpp"

#include <atomic>
#include <chrono>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

using Cnf = std::vector<std::vector<int>>;

bool require(bool condition, const char* message) {
  if (!condition) std::cerr << "FAIL: " << message << '\n';
  return condition;
}

bool is_abort(const synsat::DrupCheckResult& result) {
  return result.aborted && !result.ok && !result.refuted &&
         result.failed_lemma == 0 && !result.cancelled &&
         result.message.find("deadline exceeded") != std::string::npos;
}

bool is_cancelled(const synsat::DrupCheckResult& result) {
  return result.aborted && result.cancelled && !result.ok &&
         result.failed_lemma == 0 &&
         result.message.find("cancelled") != std::string::npos;
}

}  // namespace

int main() {
  using namespace std::chrono_literals;
  using Clock = std::chrono::steady_clock;

  bool ok = true;

  // Fresh unit: {3} is not RUP over the four binary clauses on {1,2}
  // (assuming -3 propagates nothing), but it is RAT on 3 vacuously - no
  // clause contains -3. The rest of the proof is ordinary RUP.
  {
    const Cnf four{{1, 2}, {1, -2}, {-1, 2}, {-1, -2}};
    const auto result = synsat::check_drup(four, std::string("3 0\n1 0\n0\n"));
    ok &= require(result.ok && result.refuted && result.rat_steps == 1 &&
                      result.lemmas == 3 && result.checked_lemmas == 3,
                  "fresh-unit RAT proof did not verify with one RAT step");
  }

  // Factoring burst miniature. Aux 99 is fresh: {99,34} and {99,23} are
  // vacuous RAT on 99 (the clauses {-34,50} / {-23,51} block the 34/23
  // witnesses first, so ordering is exercised). {-99,-8,35} is not RUP;
  // RAT on -8 and on 35 fail against {8,40} / {-35,41}, and RAT on -99
  // passes because its two resolvents are exactly the still-present
  // original clauses. Deleting those originals afterwards is a no-op for
  // the verdict.
  {
    const Cnf cnf{{-8, 35, 34}, {-8, 35, 23}, {-34, 50}, {-23, 51}, {8, 40}, {-35, 41}};
    const std::string proof =
        "99 34 0\n99 23 0\n-99 -8 35 0\nd -8 35 34 0\nd -8 35 23 0\n";
    const auto result = synsat::check_drup(cnf, proof);
    ok &= require(result.ok && !result.refuted && result.rat_steps == 3 &&
                      result.lemmas == 3 && result.deletions == 2,
                  "factoring-burst RAT proof did not verify");
  }

  // Tautological resolvent skipped: {5,-1} is not RUP. RAT on -1 meets
  // {-5,1} and the resolvent {5,-5} is tautological, so it is skipped and
  // the witness passes.
  {
    const Cnf cnf{{-5, 1}, {-5, 2}, {-1, 2}};
    const auto result = synsat::check_drup(cnf, std::string("5 -1 0\n"));
    ok &= require(result.ok && !result.refuted && result.rat_steps == 1,
                  "tautological-resolvent RAT proof did not verify");
  }

  // Not RAT on its only literal: {-2} against {{1,2},{-1,2}} fails RUP
  // (assuming 2 satisfies both clauses), and RAT on -2 meets resolvents
  // {1} and {-1}, neither of which is RUP.
  {
    const auto result =
        synsat::check_drup(Cnf{{1, 2}, {-1, 2}}, std::string("-2 0\n"));
    ok &= require(!result.ok && !result.refuted && result.failed_lemma == 1 &&
                      result.rat_steps == 0,
                  "non-RAT lemma was accepted");
  }

  // Root-trail soundness regression. {1} is RUP and promotes 1 to the
  // permanent root trail; deleting {1} and both binary clauses must not
  // let a later RAT step manufacture a root conflict (the CNF is
  // satisfiable). The RAT lemma {-1,-2} is accepted (2 is opposing-free
  // once the binaries are gone, and it is satisfiability-preserving), but
  // {2} is then neither RUP nor RAT, so the proof is rejected before the
  // empty clause and nothing is refuted.
  {
    const Cnf cnf{{1, 2}, {1, -2}};
    const std::string proof =
        "1 0\nd 1 0\nd 1 2 0\nd 1 -2 0\n-1 -2 0\n2 0\n0\n";
    const auto result = synsat::check_drup(cnf, proof);
    ok &= require(!result.ok && !result.refuted && result.failed_lemma == 3 &&
                      result.rat_steps == 1 && result.deletions == 2,
                  "RAT step manufactured a refutation through the root trail");
  }

  // Pure RUP proofs keep rat_steps at zero and the identical verdict.
  {
    const Cnf four{{1, 2}, {1, -2}, {-1, 2}, {-1, -2}};
    const auto result = synsat::check_drup(four, std::string("1 0\n0\n"));
    ok &= require(result.ok && result.refuted && result.rat_steps == 0,
                  "RUP proof changed under the RAT fallback");
  }

  // RAT work cap fails closed: {1} against 5000 copies each of {1,2} and
  // {-1,2}. The lemma is not RUP, and RAT on 1 meets 5000 resolvents {2},
  // each genuinely RUP (assuming -2 forces 1 from {1,2} and -1 from
  // {-1,2}). That exceeds the 4096-check cap, so the lemma is rejected
  // with the budget message instead of verified.
  {
    Cnf cnf;
    cnf.reserve(10000);
    for (int i = 0; i < 5000; ++i) cnf.push_back({1, 2});
    for (int i = 0; i < 5000; ++i) cnf.push_back({-1, 2});
    const auto result = synsat::check_drup(cnf, std::string("1 0\n"));
    ok &= require(!result.ok && !result.refuted && result.failed_lemma == 1 &&
                      result.rat_steps == 0 &&
                      result.message.find("budget") != std::string::npos,
                  "over-budget RAT lemma was not rejected fail-closed");
  }

  // Past deadline on a RAT proof: the entry poll aborts distinctly, on
  // both overloads, exactly as for a RUP proof.
  {
    const Cnf four{{1, 2}, {1, -2}, {-1, 2}, {-1, -2}};
    const std::string proof = "3 0\n1 0\n0\n";
    const auto result = synsat::check_drup(four, proof, Clock::now() - 1s);
    ok &= require(is_abort(result), "past-deadline RAT proof did not abort");
    std::istringstream streamed(proof);
    const auto streamed_result =
        synsat::check_drup(four, streamed, Clock::now() - 1s);
    ok &= require(is_abort(streamed_result),
                  "past-deadline streamed RAT proof did not abort");
  }

  // Future deadline: the RAT proof verifies normally.
  {
    const Cnf four{{1, 2}, {1, -2}, {-1, 2}, {-1, -2}};
    const auto result =
        synsat::check_drup(four, std::string("3 0\n1 0\n0\n"), Clock::now() + 60s);
    ok &= require(result.ok && result.refuted && !result.aborted &&
                      result.rat_steps == 1,
                  "future-deadline RAT proof did not verify");
  }

  // Cancel token fires during an oversized RAT attempt: {1} against
  // 200000 copies each of {1,2} and {-1,2} needs 200000 resolvent checks
  // (capped at 4096, each scanning a 400000-entry watch list), which takes
  // far longer than the 100ms after which the token is set, on any host
  // speed; without RAT polling the attempt would run to its budget
  // verdict instead. (On a very slow host the token may instead fire
  // during CNF loading, which is the same distinct abort - lemmas is
  // then 0 rather than 1.)
  {
    Cnf cnf;
    cnf.reserve(400000);
    for (int i = 0; i < 200000; ++i) cnf.push_back({1, 2});
    for (int i = 0; i < 200000; ++i) cnf.push_back({-1, 2});
    std::atomic<bool> cancel{false};
    std::thread setter([&]() {
      std::this_thread::sleep_for(100ms);
      cancel.store(true, std::memory_order_relaxed);
    });
    const auto started = Clock::now();
    const auto result = synsat::check_drup(cnf, std::string("1 0\n"),
                                           Clock::now() + 60s, &cancel);
    const auto elapsed = Clock::now() - started;
    setter.join();
    ok &= require(is_cancelled(result) && result.lemmas <= 1 && elapsed < 10s,
                  "cancel token did not bound RAT work");
  }

  return ok ? 0 : 1;
}
