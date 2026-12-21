#include "drup_check.hpp"
#include "lrup_check.hpp"

#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using Cnf = std::vector<std::vector<int>>;

void require(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

template <class Input>
void expect_bad_cnf(Input& input) {
  try {
    (void)synsat::read_dimacs(input);
  } catch (const std::invalid_argument&) {
    return;
  }
  throw std::runtime_error("accepted invalid DIMACS input");
}
}  // namespace

int main() try {
  for (const std::string text : {
           "p cnf 1 1\n1 0\n-1 0\n", "p cnf 1 2\n1 0\n", "p cnf 1 1\n-2 0\n",
           "p cnf 0 0\np cnf 0 0\n", "1 0\np cnf 1 1\n", "1\np cnf 1 1\n0\n",
           "p cnf 0 0 junk\n", "p wrong 1 1\n0\n", "p cnf 1-1\n", "p cnf -1 0\n",
           "p cnf 2147483648 0\n", "d 1 0\n"}) {
    std::istringstream input(text);
    expect_bad_cnf(input);
    expect_bad_cnf(text);
  }
  const Cnf cnf{{1, -2}, {}, {2}};
  const std::string body = "1\nc wrapped clause\n-2 0 0\n2 0";
  require(synsat::read_dimacs(body) == cnf &&
              synsat::read_dimacs("c example\r\n p cnf 2 3\r\n" + body) == cnf,
          "valid DIMACS clause lists should still work with or without a header");
  const std::string proof = "p cnf 0 1\n0\n";
  std::istringstream stream(proof);
  require(!synsat::check_drup({{}}, proof).ok && !synsat::check_drup({{}}, stream).ok,
          "unexpected problem line in a proof was ignored");
  for (int invalid : {0, std::numeric_limits<int>::min()}) {
    std::istringstream refutation("2 0 1 0\n");
    require(!synsat::check_lrup({{}}, refutation, {{invalid}}).ok,
            "refutation masked an invalid required literal");
  }
  synsat::LrupLog log;
  log.add(std::vector<int>{1}, std::vector<synsat::LrupReference>{});
  require(synsat::check_lrup_steps({}, {}, log, {}, {1}).ok,
          "valid imported addition rejected");
  for (const auto& ids : std::vector<std::vector<std::uint64_t>>{{0}, {1, 1}, {1, 2}, {2, 1}})
    require(!synsat::check_lrup_steps({}, {}, log, {}, ids).ok,
            "invalid imported addition numbers were accepted");
  // Sparse variable numbering beyond the dense limit (1<<20): a huge literal
  // must neither force a huge allocation nor be rejected for its magnitude,
  // in either DRUP engine.
  constexpr int kSparse = 2000000000;
  const Cnf contradictory{{kSparse}, {-kSparse}};
  const auto forward = synsat::check_drup(contradictory, "0\n");
  require(forward.ok && forward.refuted,
          "forward DRUP rejected sparse contradictory units");
  const auto backward = synsat::check_drup_backward(contradictory, "0\n");
  require(backward.ok && backward.refuted,
          "backward DRUP rejected sparse contradictory units");
  const Cnf sparse_resolvent{{kSparse, 1}, {-kSparse}, {-1}};
  require(synsat::check_drup(sparse_resolvent, "1 0\n0\n").refuted &&
              synsat::check_drup_backward(sparse_resolvent, "1 0\n0\n").refuted,
          "DRUP rejected a sparse resolvent refutation");
  require(!synsat::check_drup({{kSparse}}, "0\n").ok &&
              !synsat::check_drup_backward({{kSparse}}, "0\n").ok,
          "DRUP accepted an empty-clause proof over a satisfiable sparse CNF");
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
