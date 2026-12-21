#pragma once

// Float LP-guidance prototype (env-gated by the caller, SYNSAT_LP_GUIDE):
// builds the detector-template LP over the union of primary ALO-group
// and AMO-clique variables, solves it with a dense bounded two-phase
// float simplex, and (only on a verified-feasible solution) returns
// per-variable phases rounded from x* (x >= 0.5 -> +1). Every cap,
// overflow, or numerical failure is an abstention: no phases are
// returned and the caller solves unguided. LP infeasibility is NEVER
// used as a verdict; it is reported as status "infeasible_float".
//
// Rows are in Farkas val() form converted to x coefficients:
//   ALO: sum val(li) >= 1  (T1),  AMO: sum val(li) <= 1  (T2),
//   val(+v) = x_v, val(-v) = 1 - x_v, plus bounds 0 <= x_v <= 1.
// For all-positive groups this is sum x_i >= 1 / sum x_i <= 1.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace synsat {

struct LpGuideLimits {
  std::size_t max_vars = 2000;
  std::size_t max_template_rows = 2000;
  std::size_t max_cells = 4000000;    // dense tableau cells (rows x cols)
  std::size_t max_pivots = 100000;
  double max_seconds = 20.0;
};

struct LpGuideResult {
  bool attempted = false;
  bool feasible = false;   // float-feasible AND row-verified
  bool engaged = false;    // feasible && phases were produced
  std::string status;      // feasible | infeasible_float | abstain
  std::string reason;
  double seconds = 0.0;
  std::size_t vars = 0;
  std::size_t template_rows = 0;
  std::size_t total_rows = 0;  // template + upper-bound rows
  std::size_t alo_rows = 0;
  std::size_t amo_rows = 0;
  std::size_t pivots = 0;
  std::size_t fractional_count = 0;  // strict: eps < x < 1 - eps
  std::size_t phases_applied = 0;
  std::vector<int> lp_vars;       // sorted variable ids
  std::vector<double> values;     // x* aligned with lp_vars
  // Dense phase array indexed by (var - 1), 0 outside the LP, -1/+1 on
  // LP vars (Solver::set_initial_phases convention).
  std::vector<std::int8_t> phases;
};

LpGuideResult compute_lp_guidance(
    const std::vector<std::vector<int>>& cnf,
    const LpGuideLimits& limits = {});

}  // namespace synsat
