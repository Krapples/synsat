// Deadline behaviour of the forward DRUP checker: an already-past
// deadline aborts distinctly (aborted=true, ok=false, failed_lemma=0,
// message "deadline exceeded"), quickly, on both overloads; a future
// deadline and the legacy no-deadline call are unchanged; a genuinely
// non-RUP proof under a future deadline is a refutation failure, not
// an abort; and a deadline expiring mid-proof (poll every 1024
// records) stops the parse early instead of scanning the whole proof.
// Cancel-token behaviour: a pre-set token aborts distinctly
// (cancelled=true, message "cancelled") ahead of a future deadline on
// both overloads, an unset token verifies exactly like no token, and
// a past deadline still wins over an unset token.
#include "drup_check.hpp"

#include <atomic>
#include <chrono>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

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
         !result.refuted && result.failed_lemma == 0 &&
         result.message.find("cancelled") != std::string::npos;
}

}  // namespace

int main() {
  using namespace std::chrono_literals;
  using Clock = std::chrono::steady_clock;

  const std::vector<std::vector<int>> cnf{
      {1, 2}, {1, -2}, {-1, 2}, {-1, -2}, {1, 2, 3}};
  const std::string valid_proof = "1 0\n0\n";

  bool ok = true;

  // Tiny proof + already-past deadline: aborted, distinct from failure,
  // and prompt (the entry poll fires before any parsing).
  {
    const auto started = Clock::now();
    const auto result = synsat::check_drup(cnf, valid_proof, started - 1s);
    const auto elapsed = Clock::now() - started;
    ok &= require(is_abort(result), "past-deadline string check did not abort distinctly");
    ok &= require(elapsed < 2s, "past-deadline string check was not prompt");
  }
  {
    std::istringstream streamed(valid_proof);
    const auto result =
        synsat::check_drup(cnf, streamed, Clock::now() - 1s);
    ok &= require(is_abort(result), "past-deadline stream check did not abort distinctly");
  }

  // Future deadline: the same proof verifies, not aborted.
  {
    const auto result = synsat::check_drup(cnf, valid_proof, Clock::now() + 60s);
    ok &= require(result.ok && result.refuted && !result.aborted,
                  "future-deadline valid proof did not verify");
  }

  // Legacy no-deadline call: identical verdict, aborted stays false.
  {
    const auto result = synsat::check_drup(cnf, valid_proof);
    ok &= require(result.ok && result.refuted && !result.aborted && result.message.empty(),
                  "legacy no-deadline valid proof changed");
  }

  // Neither-RUP-nor-RAT proof under a future deadline: refutation failure,
  // not abort. (The lemma {-2} against {{1,2},{-1,2}} fails RUP, and RAT on
  // -2 meets resolvents {1} and {-1}, neither RUP. A fresh unit such as {3}
  // would now be RAT-accepted by the fallback and is covered by
  // test_drup_rat instead.)
  {
    const std::vector<std::vector<int>> non_rat{{1, 2}, {-1, 2}};
    const auto result =
        synsat::check_drup(non_rat, std::string("-2 0\n"), Clock::now() + 60s);
    ok &= require(!result.ok && !result.refuted && !result.aborted &&
                      result.failed_lemma == 1 && result.rat_steps == 0 &&
                      result.message.find("deadline exceeded") == std::string::npos,
                  "non-RUP proof misreported as deadline abort");
  }
  {
    const std::vector<std::vector<int>> non_rat{{1, 2}, {-1, 2}};
    const auto result = synsat::check_drup(non_rat, std::string("-2 0\n"));
    ok &= require(!result.ok && !result.aborted && result.failed_lemma == 1 &&
                      result.rat_steps == 0,
                  "legacy non-RUP proof changed");
  }

  // Pre-set cancel token + future deadline: cancelled abort, distinct
  // from a deadline abort, on both overloads (entry poll fires).
  {
    std::atomic<bool> cancel{true};
    const auto result =
        synsat::check_drup(cnf, valid_proof, Clock::now() + 60s, &cancel);
    ok &= require(is_cancelled(result),
                  "pre-set cancel token did not cancel distinctly");
  }
  {
    std::istringstream streamed(valid_proof);
    std::atomic<bool> cancel{true};
    const auto result =
        synsat::check_drup(cnf, streamed, Clock::now() + 60s, &cancel);
    ok &= require(is_cancelled(result),
                  "pre-set cancel token (stream) did not cancel distinctly");
  }

  // Unset cancel token + future deadline: verifies exactly like the
  // no-token call (cancelled stays false, message empty).
  {
    std::atomic<bool> cancel{false};
    const auto result =
        synsat::check_drup(cnf, valid_proof, Clock::now() + 60s, &cancel);
    ok &= require(result.ok && result.refuted && !result.aborted &&
                      !result.cancelled && result.message.empty(),
                  "unset cancel token changed the verdict");
  }

  // Past deadline + unset token: the deadline abort stands (not a
  // cancellation), preserving the pre-token reporting.
  {
    std::atomic<bool> cancel{false};
    const auto result = synsat::check_drup(cnf, valid_proof, Clock::now() - 1s,
                                           &cancel);
    ok &= require(is_abort(result),
                  "past deadline with unset token misreported");
  }

  // Mid-proof expiry: 250k add/delete pairs of the RUP clause {1,2}
  // ahead of the refutation, deadline 2ms out. The 1024-record poll
  // must abort long before the proof is scanned to its end (counts
  // stay far below the totals); without it this proof would verify.
  {
    std::string long_proof;
    long_proof.reserve(4'000'000);
    for (int i = 0; i < 250000; ++i) long_proof += "1 2 0\nd 1 2 0\n";
    long_proof += valid_proof;
    const auto started = Clock::now();
    const auto result = synsat::check_drup(cnf, long_proof, started + 2ms);
    const auto elapsed = Clock::now() - started;
    ok &= require(is_abort(result), "mid-proof deadline did not abort");
    ok &= require(result.lemmas < 250000 && result.deletions < 250000 &&
                      elapsed < 1s,
                  "mid-proof abort scanned the whole proof anyway");
  }

  return ok ? 0 : 1;
}
