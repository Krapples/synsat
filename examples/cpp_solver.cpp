// cpp_solver: native C++ synsat::Solver example. Builds two tiny CNFs in
// code (no files): (1+2) (-1) (-2) is UNSAT, (1 v 2) is SAT. Prints each
// verdict and returns non-zero on any mismatch, so it can run as a test.
//
// This source uses <synsat/synsat.hpp> both in-tree (the examples build
// stages include/synsat/ in the build tree) and against an installed
// package (see tests/consumer/cpp_solver.cpp and docs/LIBRARY_API.md).
//
// Trust note: a plain Solver UNSAT with no proof/LRUP recording is
// UNVERIFIED (see docs/LIBRARY_API.md); this example only checks verdicts.
#include <synsat/synsat.hpp>

#include <iostream>

int main() {
  {
    synsat::Solver solver;
    solver.add_clause({1, 2});
    solver.add_clause({-1});
    solver.add_clause({-2});
    const synsat::Result result = solver.solve();
    std::cout << "cnf1: " << (result == synsat::Result::Unsat ? "UNSAT" : "not UNSAT") << '\n';
    if (result != synsat::Result::Unsat) return 1;
  }
  {
    synsat::Solver solver;
    solver.add_clause({1, 2});
    const synsat::Result result = solver.solve();
    std::cout << "cnf2: " << (result == synsat::Result::Sat ? "SAT" : "not SAT") << '\n';
    if (result != synsat::Result::Sat) return 1;
    bool model_1_true = false;
    for (int lit : solver.model()) {
      if (lit == 1) model_1_true = true;
      if (lit == 2) { /* either satisfying assignment is fine */ }
    }
    (void)model_1_true;
  }
  std::cout << "cpp_solver: PASS\n";
  return 0;
}
