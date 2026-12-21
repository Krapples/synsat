#include "synsat.hpp"
#include "xor_gauss.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <random>
#include <string>
#include <vector>

// Tests for analyze_feature_transform (cdcl/xor_gauss.cpp), the
// --feature-transform preprocessing. The equivalence harness pattern
// (solver-verdict agreement + projected-model satisfaction + brute
// force on small enumerations) follows tests/test_binary_factor.cpp.
//
// Soundness claim under test: the transformed CNF (definitional clauses
// for the fresh super-variables plus induced clauses over them, plus
// untouched clauses) is equisatisfiable with the original, and a model
// of the transformed CNF projects to a model of the original by
// dropping every variable above the largest original clause variable
// (the same projection main.cpp applies with feature_original_maxvar).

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

std::size_t total_literals(const Cnf& cnf) {
  std::size_t total = 0;
  for (const auto& clause : cnf) total += clause.size();
  return total;
}

// Exhaustive satisfiability by enumerating every assignment of the
// variables occurring in the CNF. Callers keep max_variable <= 20.
// Clauses are precompiled to positive/negative literal masks so each
// assignment costs a few word operations per clause.
bool brute_sat(const Cnf& cnf) {
  const int vars = max_variable(cnf);
  if (vars > 20) return false;  // caller guards the enumeration size
  struct MaskClause {
    std::uint32_t pos = 0;
    std::uint32_t neg = 0;
  };
  std::vector<MaskClause> masks;
  masks.reserve(cnf.size());
  for (const auto& clause : cnf) {
    MaskClause mask;
    for (int lit : clause) {
      const std::uint32_t bit = 1u << (std::abs(lit) - 1);
      if (lit > 0)
        mask.pos |= bit;
      else
        mask.neg |= bit;
    }
    masks.push_back(mask);
  }
  const std::uint32_t assignments = vars == 0 ? 1u : (1u << vars);
  for (std::uint32_t assignment = 0; assignment < assignments; ++assignment) {
    bool all = true;
    for (const MaskClause& clause : masks) {
      if (!(assignment & clause.pos) && !(~assignment & clause.neg)) {
        all = false;
        break;
      }
    }
    if (all) return true;
  }
  return false;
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

// The projected transformed model (super-variables dropped) must
// satisfy every original clause; variables the solver left unset
// count as false. orig_limit is the largest variable occurring in an
// original clause, matching main.cpp's feature projection.
bool projection_satisfies(const Cnf& original, const std::vector<int>& model,
                          int orig_limit) {
  std::vector<std::int8_t> value(static_cast<std::size_t>(orig_limit) + 1, 0);
  for (int lit : model) {
    const int var = lit < 0 ? -lit : lit;
    if (lit != 0 && var >= 1 && var <= orig_limit)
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

// When no block factors, analyze_feature_transform leaves
// `transformed` empty and the production caller solves the original
// CNF unchanged; mirror that here.
Cnf effective_transformed(const synsat::FeatureTransformResult& result,
                          const Cnf& original) {
  return result.has_transform ? result.transformed : original;
}

// Solver-verdict equivalence plus (for SAT) projected-model
// verification against the original clauses, plus brute-force
// equivalence whenever both enumerations stay within 20 variables.
synsat::FeatureTransformResult expect_equivalent(const Cnf& cnf, int declared,
                                                 const std::string& what) {
  const auto result = synsat::analyze_feature_transform(cnf, declared);
  const Cnf transformed = effective_transformed(result, cnf);
  const int transformed_vars =
      result.has_transform ? result.transformed_vars : declared;
  const auto orig = solve_cnf(cnf, declared);
  const auto trans = solve_cnf(transformed, transformed_vars);
  expect(orig.status == trans.status,
         what + ": verdict(transformed) == verdict(original)");
  if (orig.status == synsat::Result::Sat) {
    expect(trans.status == synsat::Result::Sat &&
               projection_satisfies(cnf, trans.model, max_variable(cnf)),
           what + ": projected transformed model satisfies the original");
  }
  expect(max_variable(cnf) <= 20 && max_variable(transformed) <= 20,
         what + ": brute-force enumeration stays within 20 variables");
  if (max_variable(cnf) <= 20 && max_variable(transformed) <= 20)
    expect(brute_sat(cnf) == brute_sat(transformed),
           what + ": brute-force equivalence");
  return result;
}

int feature_value(int bit_a, int bit_b, int type) {
  // FeatureKind in xor_gauss.cpp: 0 = XOR, 1 = OR, 2 = AND.
  return type == 0 ? (bit_a ^ bit_b) : type == 1 ? (bit_a | bit_b) : (bit_a & bit_b);
}

// Clauses over variables base..base+n-1 (consecutive pairs) forbidding
// exactly the assignments whose per-pair feature code is not allowed.
// Every clause has the full block variable set, so the clauses form
// one exact-varset group for the detector.
Cnf planted_block(int base, int n, int type,
                  const std::vector<char>& allowed) {
  const int m = n / 2;
  Cnf cnf;
  for (int assignment = 0; assignment < (1 << n); ++assignment) {
    int code = 0;
    for (int k = 0; k < m; ++k) {
      const int a = (assignment >> (2 * k)) & 1;
      const int b = (assignment >> (2 * k + 1)) & 1;
      if (feature_value(a, b, type)) code |= 1 << k;
    }
    if (allowed[static_cast<std::size_t>(code)]) continue;
    std::vector<int> clause;
    for (int i = 0; i < n; ++i) {
      const int var = base + i;
      clause.push_back(((assignment >> i) & 1) ? -var : var);
    }
    cnf.push_back(std::move(clause));
  }
  return cnf;
}

void hand_cases() {
  // XOR features over (1,2)(3,4)(5,6) forbidding the single feature
  // pattern 111: 8 assignments are forbidden, one 6-clause each.
  // The induced form is the single clause (-s1 -s2 -s3) plus three
  // 4-clause XOR definitions. Clause count therefore rises 8 -> 13
  // (the definitions dominate at this block size) while literals fall
  // 48 -> 39; the affine cases below show the clause reduction.
  {
    std::vector<char> allowed(8, 1);
    allowed[7] = 0;
    const Cnf cnf = planted_block(1, 6, 0, allowed);
    const auto result = expect_equivalent(cnf, 6, "hand XOR forbids 111");
    expect(result.blocks == 1 && result.supers == 3 && result.feature == "xor",
           "hand XOR: one block, three supers, xor feature");
    expect(result.clauses_before == 8 && result.clauses_after == 13 &&
               result.transformed_vars == 9,
           "hand XOR: clauses 8->13 (12 definitions + 1 induced)");
    expect(total_literals(result.transformed) <
               total_literals(cnf),
           "hand XOR: literal count reduces (48->39)");
    expect(brute_sat(cnf), "hand XOR: original is SAT (brute force)");

    // UNSAT variant: units force every pair unequal (feature 111).
    Cnf unsat = cnf;
    for (int lit : {1, -2, 3, -4, 5, -6}) unsat.push_back({lit});
    const auto unsat_result =
        expect_equivalent(unsat, 6, "hand XOR forbids 111, forced 111");
    expect(unsat_result.blocks == 1 && unsat_result.supers == 3,
           "hand XOR UNSAT: block still detected");
    expect(!brute_sat(unsat), "hand XOR UNSAT: brute force refutes");
  }

  // OR features with the affine induced function s1^s2^s3 = 0
  // (even parity patterns {0,3,5,6} allowed). 36 assignments are
  // forbidden in the primitive encoding; the transform is 9
  // definition clauses + 4 induced clauses.
  {
    std::vector<char> allowed(8, 0);
    for (int code : {0, 3, 5, 6}) allowed[static_cast<std::size_t>(code)] = 1;
    const Cnf cnf = planted_block(1, 6, 1, allowed);
    const auto result = expect_equivalent(cnf, 6, "hand OR parity-even");
    expect(result.blocks == 1 && result.supers == 3 && result.feature == "or",
           "hand OR: one block, three supers, or feature");
    expect(result.clauses_before == 36 && result.clauses_after == 13 &&
               result.clauses_after < result.clauses_before &&
               result.transformed_vars == 9,
           "hand OR: clauses 36->13");
    expect(brute_sat(cnf), "hand OR: original is SAT (brute force)");
  }

  // AND features with the affine induced function s1^s2^s3 = 1
  // (odd parity patterns {1,2,4,7} allowed): same clause arithmetic
  // (36 primitive clauses -> 9 definitions + 4 induced).
  {
    std::vector<char> allowed(8, 0);
    for (int code : {1, 2, 4, 7}) allowed[static_cast<std::size_t>(code)] = 1;
    const Cnf cnf = planted_block(1, 6, 2, allowed);
    const auto result = expect_equivalent(cnf, 6, "hand AND parity-odd");
    expect(result.blocks == 1 && result.supers == 3 && result.feature == "and",
           "hand AND: one block, three supers, and feature");
    expect(result.clauses_before == 36 && result.clauses_after == 13 &&
               result.clauses_after < result.clauses_before &&
               result.transformed_vars == 9,
           "hand AND: clauses 36->13");
    expect(brute_sat(cnf), "hand AND: original is SAT (brute force)");
  }
}

// Randomized equivalence: planted pair-feature blocks over disjoint
// variable sets plus filler clauses (each filler clause contains a
// filler variable, so no filler clause joins a planted block's
// exact-varset group) and occasional units. Block sizes keep the
// transformed variable count <= 17, inside the brute-force budget.
void random_cases() {
  std::mt19937 rng(20261210);
  int with_blocks = 0;
  for (int trial = 0; trial < 200; ++trial) {
    struct Spec {
      int base;
      int n;
      int type;
      std::vector<char> allowed;
    };
    std::vector<Spec> specs;
    const int block_count = 1 + static_cast<int>(rng() % 2);
    int total = 0;
    int supers_total = 0;
    for (int b = 0; b < block_count; ++b) {
      int n = (rng() & 1u) ? 6 : 4;
      // Keep a second 6-block out: original + supers stays <= 17.
      if (b == 1 && specs.front().n == 6 && n == 6) n = 4;
      const int type = static_cast<int>(rng() % 3);
      const int patterns = 1 << (n / 2);
      std::uint32_t allowed_mask = 0;
      do {
        allowed_mask = rng() & ((1u << patterns) - 1u);
      } while (allowed_mask == 0 ||
               allowed_mask == (1u << patterns) - 1u);
      std::vector<char> allowed(static_cast<std::size_t>(patterns), 0);
      for (int code = 0; code < patterns; ++code)
        allowed[static_cast<std::size_t>(code)] =
            static_cast<char>((allowed_mask >> code) & 1u);
      specs.push_back(Spec{total + 1, n, type, allowed});
      total += n;
      supers_total += n / 2;
    }
    const int filler = 2;
    const int declared = total + filler;
    expect(declared + supers_total <= 17,
           "random generation stays inside the brute-force budget");

    Cnf cnf;
    for (const auto& spec : specs) {
      Cnf block = planted_block(spec.base, spec.n, spec.type, spec.allowed);
      cnf.insert(cnf.end(), block.begin(), block.end());
    }
    const int filler_clauses = 4 + static_cast<int>(rng() % 4);
    for (int i = 0; i < filler_clauses; ++i) {
      const int first = total + 1 + (i % filler);
      std::vector<int> clause{(rng() & 1u) ? first : -first};
      const int extra = 1 + static_cast<int>(rng() % 2);
      while (static_cast<int>(clause.size()) < 1 + extra) {
        const int var = 1 + static_cast<int>(rng() % declared);
        bool duplicate = false;
        for (int lit : clause) duplicate = duplicate || std::abs(lit) == var;
        if (!duplicate) clause.push_back((rng() & 1u) ? var : -var);
      }
      cnf.push_back(std::move(clause));
    }
    if (rng() % 4 == 0) {  // occasional units, sometimes refuting
      const int units = 1 + static_cast<int>(rng() % 3);
      for (int i = 0; i < units; ++i) {
        const int var = 1 + static_cast<int>(rng() % declared);
        cnf.push_back({(rng() & 1u) ? var : -var});
      }
    }
    for (std::size_t i = cnf.size(); i > 1; --i) {
      const std::size_t j = rng() % i;
      std::swap(cnf[i - 1], cnf[j]);
    }

    const auto result = expect_equivalent(
        cnf, declared, "random #" + std::to_string(trial));
    if (result.blocks > 0) ++with_blocks;
    if (failures > 20) return;  // keep the log bounded on systematic failure
  }
  std::cout << "feature-transform randomized: 200 trials, " << with_blocks
            << " with blocks > 0\n";
  expect(with_blocks >= 30,
         "random suite actually exercised the transform (blocks>0 often)");
}

// No-factor control: random width-4/6 clauses over 8 variables with
// no planted structure. Detection is not asserted (0 blocks is
// acceptable); soundness is: any block the detector does accept must
// still give an equisatisfiable transform.
void no_factor_cases() {
  std::mt19937 rng(0x5eed1234u);
  int with_blocks = 0;
  for (int trial = 0; trial < 50; ++trial) {
    Cnf cnf;
    for (int i = 0; i < 24; ++i) {
      const int width = (rng() & 1u) ? 6 : 4;
      std::vector<int> vars;
      while (static_cast<int>(vars.size()) < width) {
        const int var = 1 + static_cast<int>(rng() % 8);
        if (std::find(vars.begin(), vars.end(), var) == vars.end())
          vars.push_back(var);
      }
      std::vector<int> clause;
      for (int var : vars) clause.push_back((rng() & 1u) ? var : -var);
      cnf.push_back(std::move(clause));
    }
    const auto result = expect_equivalent(
        cnf, 8, "no-factor #" + std::to_string(trial));
    if (result.blocks > 0) ++with_blocks;
    if (failures > 20) return;
  }
  std::cout << "feature-transform no-factor control: 50 trials, "
            << with_blocks << " with blocks > 0 (equivalence asserted either way)\n";
}

}  // namespace

int main() {
  hand_cases();
  random_cases();
  no_factor_cases();
  if (failures != 0) {
    std::cerr << failures << " feature-transform check(s) failed\n";
    return 1;
  }
  std::cout << "all feature-transform checks passed\n";
  return 0;
}
