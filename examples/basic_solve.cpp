// basic_solve: PHP(4,3) (4 pigeons, 3 holes) is UNSAT. Load it from
// DIMACS text via the C API, solve it, and show a model-check snippet.
#include <synsat/synsat_c_api.h>
#include <algorithm>
#include <iostream>
#include <memory>
#include <sstream>
#include <vector>
using Clauses = std::vector<std::vector<int>>;
// x(pigeon, hole) = pigeon * 3 + hole + 1 (0-based); clauses kept for checking.
Clauses php43_clauses() {
  Clauses clauses;
  for (int p = 0; p < 4; ++p) clauses.push_back({p * 3 + 1, p * 3 + 2, p * 3 + 3});
  for (int h = 0; h < 3; ++h)  // No hole holds two pigeons.
    for (int p = 0; p < 4; ++p)
      for (int q = p + 1; q < 4; ++q) clauses.push_back({-(p * 3 + h + 1), -(q * 3 + h + 1)});
  return clauses;
}
std::string dimacs_text(const Clauses& clauses) {  // 12 variables: 4 x 3.
  std::ostringstream out;
  out << "p cnf 12 " << clauses.size() << '\n';
  for (const auto& clause : clauses) {
    for (int lit : clause) out << lit << ' ';
    out << "0\n"; }
  return out.str();
}
// Model check: copy_model yields signed variables (+v true, -v false),
// so literal lit holds exactly when model[|lit| - 1] == lit.
bool satisfies_all(const Clauses& clauses, const std::vector<int>& model) {
  return std::all_of(clauses.begin(), clauses.end(), [&](const auto& clause) {
    return std::any_of(clause.begin(), clause.end(), [&](int lit) {
      const int v = lit < 0 ? -lit : lit;
      return v <= static_cast<int>(model.size()) && model[v - 1] == lit;
    });
  });
}
int main() {
  std::unique_ptr<SynsatHandle, decltype(&synsat_destroy)> handle(
      synsat_create(SYNSAT_REDUCE_LBD), &synsat_destroy);
  if (!handle) return 1;
  const Clauses clauses = php43_clauses();
  const std::string text = dimacs_text(clauses);
  if (!synsat_load_dimacs_string(handle.get(), text.c_str())) { std::cerr << "load_dimacs_string failed\n"; return 1; }
  std::cout << "loaded " << synsat_clause_count(handle.get()) << " clauses, "
            << synsat_variable_count(handle.get()) << " variables\n";
  const int result = synsat_solve(handle.get(), nullptr, 0);
  std::cout << "verdict: " << (result == SYNSAT_UNSAT ? "UNSAT" : result == SYNSAT_SAT ? "SAT" : "UNKNOWN") << " (" << result << ")\n";
  if (result != SYNSAT_SAT) {  // UNSAT: there is no model to check.
    std::cout << "model check: skipped (UNSAT has no model)\n";
    return result == SYNSAT_UNSAT ? 0 : 1;
  }
  std::vector<int> model(synsat_copy_model(handle.get(), nullptr, 0));
  synsat_copy_model(handle.get(), model.data(), model.size());
  const bool checked = satisfies_all(clauses, model);
  std::cout << "model check: " << (checked ? "PASS" : "FAIL") << '\n';
  return checked ? 0 : 1;
}
