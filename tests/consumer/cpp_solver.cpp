// Consumer C++ proof: installed <synsat/synsat.hpp> only, linked only
// against synsat::synsat_core via find_package. Mirrors
// examples/cpp_solver.cpp (which uses the in-tree bare include).
#include <synsat/synsat.hpp>
#include <synsat/version.hpp>

#include <cstdio>
#include <cstring>

int main() {
  std::printf("synsat version header: %s (%d.%d.%d)\n", SYNSAT_VERSION_STRING,
              SYNSAT_VERSION_MAJOR, SYNSAT_VERSION_MINOR, SYNSAT_VERSION_PATCH);
  if (std::strcmp(SYNSAT_VERSION_STRING, synsat::kVersionString) != 0) return 1;
  {
    synsat::Solver solver;
    solver.add_clause({1, 2});
    solver.add_clause({-1});
    solver.add_clause({-2});
    const synsat::Result result = solver.solve();
    std::printf("cnf1 (UNSAT expected): %d\n", static_cast<int>(result));
    if (result != synsat::Result::Unsat) return 1;
  }
  {
    synsat::Solver solver;
    solver.add_clause({1, 2});
    const synsat::Result result = solver.solve();
    std::printf("cnf2 (SAT expected): %d\n", static_cast<int>(result));
    if (result != synsat::Result::Sat) return 1;
  }
  std::printf("consumer cpp_solver: PASS\n");
  return 0;
}
