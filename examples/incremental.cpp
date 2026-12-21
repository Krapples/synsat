// incremental: assumptions + clause addition between solves on one handle.
// Base formula: (1 OR 2). Steps 1-5 below; watch verdicts change at step 5.
#include <synsat/synsat_c_api.h>
#include <iostream>
#include <memory>
#include <vector>
const char* verdict(int r) {
  return r == SYNSAT_SAT ? "SAT" : r == SYNSAT_UNSAT ? "UNSAT" : "UNKNOWN";
}
void print_model(SynsatHandle* s, const char* label) {  // Signed vars: +v/-v.
  std::vector<int> model(synsat_copy_model(s, nullptr, 0));
  synsat_copy_model(s, model.data(), model.size());
  std::cout << label << " model:";
  for (int lit : model) std::cout << ' ' << lit;
  std::cout << '\n';
}
int main() {
  // Step 1: create a handle (destroyed automatically at scope exit).
  std::unique_ptr<SynsatHandle, decltype(&synsat_destroy)> handle(
      synsat_create(SYNSAT_REDUCE_LBD), &synsat_destroy);
  if (!handle) return 1;
  SynsatHandle* s = handle.get();
  bool ok = true;
  // Step 2: load the base clause (1 OR 2) from DIMACS text.
  ok &= synsat_load_dimacs_string(s, "p cnf 2 1\n1 2 0\n") == 1;
  std::cout << "step 2: clauses=" << synsat_clause_count(s) << '\n';
  // Step 3: assume -1; (1 OR 2) then forces 2 true, so SAT with model -1, 2.
  const int minus1[] = {-1};
  int result = synsat_solve(s, minus1, 1);
  std::cout << "step 3 solve {-1}: " << verdict(result) << '\n';
  print_model(s, "step 3");
  ok &= result == SYNSAT_SAT;
  // Step 4: assume {-1, -2}; that contradicts (1 OR 2), so UNSAT.
  const int both_false[] = {-1, -2};
  result = synsat_solve(s, both_false, 2);
  std::cout << "step 4 solve {-1,-2}: " << verdict(result) << '\n';
  ok &= result == SYNSAT_UNSAT;
  // Step 5: add unit (-2) between solves. Now {-1} flips to UNSAT (step 3
  // was SAT), while the plain solve stays SAT with 1 forced true.
  const int unit_minus2[] = {-2};
  ok &= synsat_add_clause(s, unit_minus2, 1) == 1;
  result = synsat_solve(s, minus1, 1);
  std::cout << "step 5a add (-2), solve {-1}: " << verdict(result) << '\n';
  ok &= result == SYNSAT_UNSAT;
  result = synsat_solve(s, nullptr, 0);
  std::cout << "step 5b solve {}: " << verdict(result) << '\n';
  print_model(s, "step 5b");
  ok &= result == SYNSAT_SAT;
  std::cout << (ok ? "incremental example: PASS\n" : "incremental example: FAIL\n");
  return ok ? 0 : 1;
}
