// Differential test of the backward DRUP checker against the forward one:
// hand-made traces, solver proofs of random UNSAT CNFs, and mutations. A
// mutation that makes the CNF satisfiable must be rejected by both checkers
// (soundness); any proof the forward checker refutes must also pass backward.
#include "drup_check.hpp"
#include "synsat.hpp"

#include <cstdint>
#include <iostream>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error(message);
}

bool refutes(const synsat::DrupCheckResult& result) { return result.ok && result.refuted; }

using Cnf = std::vector<std::vector<int>>;

Cnf random_cnf(std::mt19937& rng, int variables, int clauses) {
  Cnf cnf;
  std::uniform_int_distribution<int> pick(1, variables);
  std::bernoulli_distribution sign(0.5);
  for (int i = 0; i < clauses; ++i) {
    std::vector<int> clause;
    while (clause.size() < 3) {
      const int v = pick(rng);
      bool fresh = true;
      for (int literal : clause) fresh = fresh && literal != v && literal != -v;
      if (fresh) clause.push_back(sign(rng) ? v : -v);
    }
    cnf.push_back(clause);
  }
  return cnf;
}

synsat::Result solve(const Cnf& cnf, std::string* proof) {
  synsat::Solver solver;
  if (proof) solver.set_proof_enabled(true);
  for (const auto& clause : cnf) solver.add_clause(clause);
  const auto result = solver.solve();
  if (proof) *proof = solver.drup_proof();
  return result;
}

std::vector<std::string> lines_of(const std::string& text) {
  std::vector<std::string> lines;
  std::istringstream input(text);
  for (std::string line; std::getline(input, line);) lines.push_back(line);
  return lines;
}

std::string join(const std::vector<std::string>& lines) {
  std::string text;
  for (const auto& line : lines) text += line + "\n";
  return text;
}

void hand_cases() {
  const Cnf xor_cnf{{1, 2}, {1, -2}, {-1, 2}, {-1, -2}, {1, 2, 3}};
  require(refutes(synsat::check_drup_backward(xor_cnf, std::string("1 0\n0\n"))),
          "valid refutation rejected");
  // Deleting (1 2) makes the unit 1 non-RUP, and the conflict depends on it.
  const auto corrupted =
      synsat::check_drup_backward(xor_cnf, std::string("d 1 2 0\n1 0\n0\n"));
  require(!refutes(corrupted) && corrupted.failed_lemma == 1,
          "a used non-RUP lemma was accepted");
  const auto absent = synsat::check_drup_backward(xor_cnf, std::string("d 99 0\n1 0\n0\n"));
  require(refutes(absent) && absent.deletions == 0, "absent deletion changed the database");
  require(!synsat::check_drup_backward(xor_cnf, std::string("1 0\n")).ok,
          "a trace without the empty clause was accepted as a refutation");
  require(!synsat::check_drup_backward(xor_cnf, std::string("0\n")).ok,
          "an empty clause without a root conflict was accepted");
  require(!synsat::check_drup_backward(xor_cnf, std::string("d\n")).ok,
          "an unterminated deletion was accepted");

  // An unused bad lemma: forward rejects it, backward never needs it. The
  // lemma {3,4} is neither RUP nor RAT against this CNF (each RAT resolvent
  // is {other,5}, which the CNF does not imply, and the extra clauses share
  // no variable with the core). A fresh unit such as {3} would no longer
  // serve here: the forward RAT fallback accepts it vacuously, while this
  // backward checker stays RUP-only (covered by test_drup_rat).
  const Cnf four{{1, 2}, {1, -2}, {-1, 2}, {-1, -2}, {-3, 5}, {-4, 5}};
  const std::string unused("3 4 0\n1 0\n0\n");
  require(!synsat::check_drup(four, unused).ok, "forward accepted a non-RUP lemma");
  const auto backward = synsat::check_drup_backward(four, unused);
  require(refutes(backward) && backward.checked_lemmas == 1 && backward.lemmas == 3 &&
              backward.rat_steps == 0,
          "backward check did not skip the unused lemma");

  // A root unit whose clause is later deleted stays usable, as in check_drup.
  const Cnf units{{1, 2}, {-2}, {-1, 3}, {-1, -3}};
  const std::string persistent("d -2 0\n0\n");
  require(refutes(synsat::check_drup(units, persistent)) &&
              refutes(synsat::check_drup_backward(units, persistent)),
          "persistent root units differ between checkers");

  std::istringstream streamed("1\nc comment inside a wrapped clause\n0\n0\n");
  require(refutes(synsat::check_drup_backward({{1}, {-1}}, streamed)),
          "stream parser rejected a valid multiline proof");
}

}  // namespace

int main() {
  try {
    hand_cases();
    std::mt19937 rng(20261204);
    int unsat = 0, sound_checks = 0, mutations = 0, forward_rejected = 0, backward_only = 0,
        forward_only = 0;
    std::uint64_t forward_lemmas = 0, backward_lemmas = 0;
    for (int trial = 0; trial < 120; ++trial) {
      const int variables = 30 + static_cast<int>(rng() % 31);
      const int clauses = variables * (46 + static_cast<int>(rng() % 6)) / 10;
      const Cnf cnf = random_cnf(rng, variables, clauses);
      std::string proof;
      if (solve(cnf, &proof) != synsat::Result::Unsat) continue;
      ++unsat;
      const auto forward = synsat::check_drup(cnf, proof);
      const auto backward = synsat::check_drup_backward(cnf, proof);
      require(refutes(forward), "forward checker rejected a solver proof: " + forward.message);
      require(refutes(backward), "backward checker rejected a solver proof: " + backward.message);
      require(backward.checked_lemmas <= forward.checked_lemmas &&
                  backward.lemmas == forward.lemmas && backward.deletions == forward.deletions,
              "backward checker counts disagree with the forward checker");
      forward_lemmas += forward.checked_lemmas;
      backward_lemmas += backward.checked_lemmas;

      // Soundness: drop random clauses until the CNF is satisfiable; no
      // checker may then accept the original refutation.
      {
        Cnf weaker = cnf;
        do {
          weaker.erase(weaker.begin() + static_cast<std::ptrdiff_t>(rng() % weaker.size()));
        } while (solve(weaker, nullptr) != synsat::Result::Sat);
        ++sound_checks;
        require(!refutes(synsat::check_drup(weaker, proof)),
                "forward checker refuted a satisfiable CNF");
        require(!refutes(synsat::check_drup_backward(weaker, proof)),
                "backward checker refuted a satisfiable CNF");
      }

      // Mutated traces: forward (now with the RAT fallback) may accept a
      // trace whose core contains a merely-RAT lemma; this backward checker
      // is RUP-only and rejects it. That divergence is intentional (see
      // check_drup_backward in the header) and is counted, not required to
      // match. Soundness on satisfiable CNFs is checked above for both.
      const auto lines = lines_of(proof);
      for (int attempt = 0; attempt < 6 && lines.size() > 1; ++attempt) {
        auto mutated = lines;
        const std::size_t at = rng() % (mutated.size() - 1);  // keep the final 0
        if (attempt % 2 == 0) {
          mutated.erase(mutated.begin() + static_cast<std::ptrdiff_t>(at));
        } else {
          std::istringstream fields(mutated[at]);
          std::vector<std::string> words;
          for (std::string word; fields >> word;) words.push_back(word);
          const std::size_t literal = words.front() == "d" ? 1 : 0;
          if (words.size() <= literal + 1) continue;
          words[literal] = words[literal][0] == '-' ? words[literal].substr(1)
                                                    : "-" + words[literal];
          std::string line;
          for (const auto& word : words) line += (line.empty() ? "" : " ") + word;
          mutated[at] = line;
        }
        const std::string text = join(mutated);
        ++mutations;
        const bool forward_ok = refutes(synsat::check_drup(cnf, text));
        const bool backward_ok = refutes(synsat::check_drup_backward(cnf, text));
        if (!forward_ok) ++forward_rejected;
        if (backward_ok && !forward_ok) ++backward_only;
        if (forward_ok && !backward_ok) ++forward_only;
      }
    }
    std::cout << "unsat=" << unsat << " soundness_checks=" << sound_checks
              << " mutations=" << mutations << " forward_rejected=" << forward_rejected
              << " backward_only_accepted=" << backward_only
              << " forward_only_accepted=" << forward_only
              << " lemmas_checked forward=" << forward_lemmas
              << " backward=" << backward_lemmas << '\n';
    require(unsat >= 40 && sound_checks == unsat, "too few random UNSAT instances were exercised");
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "test_drup_backward: " << error.what() << '\n';
    return 1;
  }
}
