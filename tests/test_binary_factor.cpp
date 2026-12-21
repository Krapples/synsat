#include "binary_factor.hpp"
#include "synsat.hpp"

#include <cstdint>
#include <iostream>
#include <random>
#include <string>
#include <vector>

namespace {

int failures = 0;

void expect(bool condition, const std::string& what) {
  if (!condition) {
    std::cerr << "FAIL: " << what << '\n';
    ++failures;
  }
}

using Cnf = synsat::CnfFormula;

int max_variable(const Cnf& cnf) {
  int top = 0;
  for (const auto& clause : cnf)
    for (int lit : clause) top = std::max(top, lit < 0 ? -lit : lit);
  return top;
}

// Exhaustive satisfiability over every variable appearing in the CNF
// (variables absent from all clauses cannot affect the verdict).
bool brute_sat(const Cnf& cnf) {
  const int vars = max_variable(cnf);
  if (vars > 24) return false;  // caller guards the enumeration size
  for (std::uint64_t mask = 0; mask < (1ull << vars); ++mask) {
    bool all = true;
    for (const auto& clause : cnf) {
      bool hit = false;
      for (int lit : clause) {
        const bool value = (mask >> (std::abs(lit) - 1)) & 1ull;
        if (value == (lit > 0)) {
          hit = true;
          break;
        }
      }
      if (!hit) {
        all = false;
        break;
      }
    }
    if (all) return true;
  }
  return false;
}

std::size_t binary_count(const Cnf& cnf) {
  std::size_t count = 0;
  for (const auto& clause : cnf)
    if (clause.size() == 2) ++count;
  return count;
}

struct Solved {
  synsat::Result status = synsat::Result::Unknown;
  std::vector<int> model;
};

Solved solve_cnf(const Cnf& cnf, int variables) {
  synsat::Solver solver;
  if (variables > 0) solver.set_variable_scope(variables, {});
  for (const auto& clause : cnf) solver.add_clause(clause);
  Solved solved;
  solved.status = solver.solve();
  solved.model = solver.model();
  return solved;
}

// The projected factored model (aux ids dropped) must satisfy every
// original clause; variables the solver left unset count as false.
bool projection_satisfies(const Cnf& original, const std::vector<int>& model,
                          int orig_limit) {
  std::vector<std::int8_t> value(static_cast<std::size_t>(orig_limit) + 1, 0);
  for (int lit : model) {
    const int var = lit < 0 ? -lit : lit;
    if (var >= 1 && var <= orig_limit)
      value[static_cast<std::size_t>(var)] = lit > 0 ? 1 : -1;
  }
  for (const auto& clause : original) {
    bool hit = false;
    for (int lit : clause) {
      const auto v = value[static_cast<std::size_t>(lit < 0 ? -lit : lit)];
      if ((lit > 0 && v > 0) || (lit < 0 && v < 0)) {
        hit = true;
        break;
      }
    }
    if (!hit) return false;
  }
  return true;
}

// Solver-verdict equivalence plus (for SAT) projected-model verification
// against the original clauses.
void expect_equivalent(const Cnf& cnf, int declared, const std::string& what) {
  const auto factored = synsat::analyze_binary_factor(cnf, declared);
  const auto orig = solve_cnf(cnf, declared);
  const auto trans =
      solve_cnf(factored.transformed, factored.transformed_vars);
  expect(orig.status == trans.status,
         what + ": verdict(transformed) == verdict(original)");
  if (orig.status == synsat::Result::Sat) {
    const int orig_limit = std::max(declared, max_variable(cnf));
    expect(trans.status == synsat::Result::Sat &&
               projection_satisfies(cnf, trans.model, orig_limit),
           what + ": projected factored model satisfies the original");
  }
  if (max_variable(factored.transformed) <= 20)
    expect(brute_sat(cnf) == brute_sat(factored.transformed),
           what + ": brute-force equivalence");
}

Cnf k23() {
  Cnf cnf;
  for (int f : {1, 2})
    for (int q : {3, 4, 5}) cnf.push_back({f, q});
  return cnf;
}

void hand_cases() {
  // K_{2,3}: one block, reduction (2-1)*3-2 = 1 > bound 0, 6 -> 5 binaries.
  const Cnf block = k23();
  const auto factored = synsat::analyze_binary_factor(block, 5);
  expect(factored.has_transform && factored.aux_vars == 1,
         "K23: exactly one divider allocated");
  expect(factored.binary_before == 6 && factored.binary_after == 5,
         "K23: binary clauses 6->5");
  expect(factored.clauses_before == 6 && factored.clauses_after == 5,
         "K23: clauses 6->5");
  expect(factored.transformed_vars == 6, "K23: aux id above original max");
  expect_equivalent(block, 5, "K23 SAT");

  // Same block, UNSAT: units pin f1=f2=true and every q=false.
  Cnf unsat = block;
  unsat.push_back({1});
  unsat.push_back({2});
  unsat.push_back({-3});
  unsat.push_back({-4});
  unsat.push_back({-5});
  expect_equivalent(unsat, 5, "K23 UNSAT");

  // Bound parameter: reduction 1 is not > bound 1, so nothing applies.
  synsat::BinaryFactorOptions bound_one;
  bound_one.bound = 1;
  const auto refused = synsat::analyze_binary_factor(block, 5, bound_one);
  expect(!refused.has_transform && refused.aux_vars == 0 &&
             refused.transformed == block,
         "K23 bound=1: no factorization, clauses unchanged");

  // Declared-but-unused header variables stay below the aux ids.
  const auto wide = synsat::analyze_binary_factor(block, 10);
  expect(wide.has_transform && wide.transformed_vars == 11,
         "K23 declared=10: aux allocated at 11");

  // Duplicate binary edges: the live multiset keeps one copy of the
  // duplicated edge (prototype semantics) and equivalence still holds.
  Cnf dup = block;
  dup.push_back({1, 3});
  const auto dup_factor = synsat::analyze_binary_factor(dup, 5);
  expect(dup_factor.binary_before == 7 && dup_factor.binary_after == 6,
         "K23 duplicate: binary clauses 7->6");
  expect_equivalent(dup, 5, "K23 duplicate");

  // No-factor control: a sparse binary graph (all degrees 1) is a no-op.
  const Cnf sparse{{1, 2}, {3, 4}, {5, 6}, {1, 3, 5}};
  const auto none = synsat::analyze_binary_factor(sparse, 6);
  expect(!none.has_transform && none.aux_vars == 0 && none.transformed == sparse,
         "sparse: 0 aux, clauses unchanged");
}

// Randomized equivalence over small binary CNFs (fixed seed). Verdicts
// must agree (solver and, where the enumeration stays small, brute
// force), and every factored SAT model must project to an original
// model.
void random_cases() {
  std::mt19937 rng(20261210);
  int factored_cases = 0;
  for (int trial = 0; trial < 300; ++trial) {
    const int vars = 6 + static_cast<int>(rng() % 3);  // 6..8 variables
    Cnf cnf;
    const int clauses = 8 + static_cast<int>(rng() % 22);
    for (int i = 0; i < clauses; ++i) {
      const int kind = static_cast<int>(rng() % 10);
      if (kind == 0) {  // occasional unit / ternary clause
        const int v = 1 + static_cast<int>(rng() % vars);
        cnf.push_back({(rng() & 1) ? v : -v});
      } else if (kind == 1) {
        std::vector<int> clause;
        for (int j = 0; j < 3; ++j) {
          const int v = 1 + static_cast<int>(rng() % vars);
          clause.push_back((rng() & 1) ? v : -v);
        }
        cnf.push_back(clause);
      } else {  // binary clause over two distinct variables
        int a = 1 + static_cast<int>(rng() % vars);
        int b = 1 + static_cast<int>(rng() % vars);
        while (b == a) b = 1 + static_cast<int>(rng() % vars);
        const int la = (rng() & 1) ? a : -a;
        const int lb = (rng() & 1) ? b : -b;
        cnf.push_back({la, lb});
      }
    }
    const auto factored = synsat::analyze_binary_factor(cnf, vars);
    if (factored.aux_vars > 0) ++factored_cases;
    const auto orig = solve_cnf(cnf, vars);
    const auto trans = solve_cnf(factored.transformed, factored.transformed_vars);
    const std::string what = "random #" + std::to_string(trial);
    expect(orig.status == trans.status, what + ": verdicts agree");
    if (orig.status == synsat::Result::Sat)
      expect(trans.status == synsat::Result::Sat &&
                 projection_satisfies(cnf, trans.model, factored.transformed_vars < vars ? vars : max_variable(cnf)),
             what + ": projected factored model satisfies the original");
    if (max_variable(factored.transformed) <= 18)
      expect(brute_sat(cnf) == brute_sat(factored.transformed),
             what + ": brute-force equivalence");
    if (failures > 20) return;  // keep the log bounded on systematic failure
  }
  expect(factored_cases >= 20,
         "random suite actually exercised factorization (aux>0 in >=20 cases)");
}

}  // namespace

int main() {
  hand_cases();
  random_cases();
  if (failures != 0) {
    std::cerr << failures << " binary-factor check(s) failed\n";
    return 1;
  }
  std::cout << "all binary-factor checks passed\n";
  return 0;
}
