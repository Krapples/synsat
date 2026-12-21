#include "lp_guide.hpp"

#include "farkas.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <limits>
#include <sstream>
#include <unordered_map>
#include <utility>

namespace synsat {
namespace {

constexpr double kEps = 1e-9;
constexpr double kPivotEps = 1e-11;
constexpr double kFeasTol = 1e-6;
constexpr double kVerifyTol = 1e-6;

struct Row {
  std::vector<std::pair<int, double>> coeff;  // structural col, coeff
  bool ge = true;
  double rhs = 0.0;
};

// Dense tableau simplex. Structural vars x_j >= 0; one slack/surplus
// column per row; one artificial per 'ge' row (after rhs>=0
// normalization, 'le' rows start on their slack). Bland entering
// (smallest index) and Bland leaving (min ratio, tie smallest basic
// index) throughout. Phase I minimizes artificials; Phase II
// minimizes sum_j x_j with artificials barred from entering (a
// documented prototype tie-break: the LP is a feasibility problem).
class DenseSimplex {
 public:
  bool build(std::vector<Row> rows, int nvars, const LpGuideLimits& limits,
             std::chrono::steady_clock::time_point deadline,
             std::string& reason) {
    limits_ = limits;
    deadline_ = deadline;
    n_ = nvars;
    m_ = static_cast<int>(rows.size());
    int art_count = 0;
    for (auto& row : rows) {
      if (!std::isfinite(row.rhs)) { reason = "numerical_nonfinite_rhs"; return false; }
      if (row.rhs < 0.0) {
        row.rhs = -row.rhs;
        row.ge = !row.ge;
        for (auto& [col, a] : row.coeff) a = -a;
      }
      if (row.ge) ++art_count;
    }
    art_start_ = n_ + m_;
    ncols_ = art_start_ + art_count;
    const std::size_t stride = static_cast<std::size_t>(ncols_) + 1;
    if (m_ > 0 && stride > limits_.max_cells / static_cast<std::size_t>(m_)) {
      reason = "cap_tableau_cells";
      return false;
    }
    stride_ = stride;
    tab_.assign(static_cast<std::size_t>(m_) * stride_, 0.0);
    basis_.assign(static_cast<std::size_t>(m_), -1);
    basic_.assign(static_cast<std::size_t>(ncols_), 0);
    int next_art = art_start_;
    for (int i = 0; i < m_; ++i) {
      double* trow = row(i);
      for (const auto& [col, a] : rows[static_cast<std::size_t>(i)].coeff) {
        if (col < 0 || col >= n_ || !std::isfinite(a)) {
          reason = "numerical_bad_coefficient";
          return false;
        }
        trow[col] += a;
      }
      const int slack = n_ + i;
      if (rows[static_cast<std::size_t>(i)].ge) {
        trow[slack] = -1.0;
        trow[next_art] = 1.0;
        basis_[static_cast<std::size_t>(i)] = next_art;
        ++next_art;
      } else {
        trow[slack] = 1.0;
        basis_[static_cast<std::size_t>(i)] = slack;
      }
      basic_[static_cast<std::size_t>(basis_[static_cast<std::size_t>(i)])] = 1;
      trow[ncols_] = rows[static_cast<std::size_t>(i)].rhs;
    }
    return true;
  }

  // Phase I. Returns false on cap/numerical failure (reason set);
  // on success objective1() holds the artificial sum.
  bool phase_one(std::string& reason) {
    std::vector<double> cost(static_cast<std::size_t>(ncols_), 0.0);
    for (int j = art_start_; j < ncols_; ++j) cost[static_cast<std::size_t>(j)] = 1.0;
    std::vector<double> rc = reduced_costs(cost);
    return pivot_loop(rc, /*ban_artificial=*/false, "phase1", reason);
  }

  double objective1() const {
    double sum = 0.0;
    for (int i = 0; i < m_; ++i)
      if (basis_[static_cast<std::size_t>(i)] >= art_start_)
        sum += row(i)[ncols_];
    return sum;
  }

  bool drive_out_artificials(std::string& reason) {
    for (int i = 0; i < m_; ++i) {
      if (basis_[static_cast<std::size_t>(i)] < art_start_) continue;
      int enter = -1;
      for (int j = 0; j < art_start_; ++j) {
        if (!basic_[static_cast<std::size_t>(j)] &&
            std::abs(row(i)[j]) > kEps) { enter = j; break; }
      }
      if (enter >= 0 && !do_pivot(i, enter, nullptr, reason)) return false;
    }
    return true;
  }

  bool phase_two(std::string& reason) {
    std::vector<double> cost(static_cast<std::size_t>(ncols_), 0.0);
    for (int j = 0; j < n_; ++j) cost[static_cast<std::size_t>(j)] = 1.0;
    std::vector<double> rc = reduced_costs(cost);
    return pivot_loop(rc, /*ban_artificial=*/true, "phase2", reason);
  }

  double structural_value(int col) const {
    if (!basic_[static_cast<std::size_t>(col)]) return 0.0;
    for (int i = 0; i < m_; ++i)
      if (basis_[static_cast<std::size_t>(i)] == col) return row(i)[ncols_];
    return 0.0;
  }

  std::size_t pivots() const { return pivots_; }

 private:
  double* row(int i) {
    return tab_.data() + static_cast<std::size_t>(i) * stride_;
  }
  const double* row(int i) const {
    return tab_.data() + static_cast<std::size_t>(i) * stride_;
  }

  std::vector<double> reduced_costs(const std::vector<double>& cost) const {
    std::vector<double> rc = cost;
    for (int i = 0; i < m_; ++i) {
      const double cb = cost[static_cast<std::size_t>(
          basis_[static_cast<std::size_t>(i)])];
      if (cb == 0.0) continue;
      const double* trow = row(i);
      for (int j = 0; j < ncols_; ++j) rc[static_cast<std::size_t>(j)] -= cb * trow[j];
    }
    return rc;
  }

  bool do_pivot(int leave, int enter, std::vector<double>* rc,
                std::string& reason) {
    double* prow = row(leave);
    const double piv = prow[enter];
    if (!std::isfinite(piv) || std::abs(piv) <= kPivotEps) {
      reason = "numerical_bad_pivot";
      return false;
    }
    if (piv != 1.0) {
      const double inv = 1.0 / piv;
      for (int j = 0; j <= ncols_; ++j) prow[j] *= inv;
    }
    for (int j = 0; j <= ncols_; ++j)
      if (!std::isfinite(prow[j])) { reason = "numerical_nonfinite"; return false; }
    const double rc_factor = rc ? (*rc)[static_cast<std::size_t>(enter)] : 0.0;
    for (int i = 0; i < m_; ++i) {
      if (i == leave) continue;
      double* trow = row(i);
      const double f = trow[enter];
      if (f == 0.0) continue;
      for (int j = 0; j <= ncols_; ++j) trow[j] -= f * prow[j];
      if (!std::isfinite(trow[ncols_])) { reason = "numerical_nonfinite"; return false; }
    }
    if (rc_factor != 0.0)
      for (int j = 0; j < ncols_; ++j)
        (*rc)[static_cast<std::size_t>(j)] -= rc_factor * prow[j];
    basic_[static_cast<std::size_t>(basis_[static_cast<std::size_t>(leave)])] = 0;
    basis_[static_cast<std::size_t>(leave)] = enter;
    basic_[static_cast<std::size_t>(enter)] = 1;
    ++pivots_;
    if (pivots_ > limits_.max_pivots) { reason = "cap_pivots"; return false; }
    return true;
  }

  bool pivot_loop(std::vector<double>& rc, bool ban_artificial,
                  const char* phase, std::string& reason) {
    while (true) {
      if (pivots_ % 32 == 0 &&
          std::chrono::steady_clock::now() > deadline_) {
        reason = "cap_time";
        return false;
      }
      int enter = -1;
      for (int j = 0; j < ncols_; ++j) {
        if (basic_[static_cast<std::size_t>(j)]) continue;
        if (ban_artificial && j >= art_start_) continue;
        const double v = rc[static_cast<std::size_t>(j)];
        if (!std::isfinite(v)) { reason = "numerical_nonfinite_rc"; return false; }
        if (v < -kEps) { enter = j; break; }
      }
      if (enter < 0) return true;
      int leave = -1;
      double best = std::numeric_limits<double>::infinity();
      for (int i = 0; i < m_; ++i) {
        const double a = row(i)[enter];
        if (!(a > kPivotEps)) continue;
        const double rhs = row(i)[ncols_];
        if (!std::isfinite(rhs)) { reason = "numerical_nonfinite_rhs"; return false; }
        if (rhs < -kFeasTol) { reason = "numerical_negative_basic"; return false; }
        const double ratio = rhs / a;
        if (!std::isfinite(ratio)) { reason = "numerical_nonfinite_ratio"; return false; }
        const double tie = 1e-12 * (1.0 + best);
        if (leave < 0 || ratio < best - tie ||
            (std::abs(ratio - best) <= tie &&
             basis_[static_cast<std::size_t>(i)] <
                 basis_[static_cast<std::size_t>(leave)])) {
          leave = i;
          best = ratio;
        }
      }
      if (leave < 0) {
        reason = std::string(phase) + "_unbounded_numerical";
        return false;
      }
      if (!do_pivot(leave, enter, &rc, reason)) return false;
    }
  }

  LpGuideLimits limits_{};
  std::chrono::steady_clock::time_point deadline_{};
  int n_ = 0, m_ = 0, ncols_ = 0, art_start_ = 0;
  std::size_t stride_ = 0, pivots_ = 0;
  std::vector<double> tab_;
  std::vector<int> basis_;
  std::vector<char> basic_;
};

std::string num(double v) {
  std::ostringstream out;
  out << std::setprecision(10) << v;
  return out.str();
}

}  // namespace

LpGuideResult compute_lp_guidance(
    const std::vector<std::vector<int>>& cnf, const LpGuideLimits& limits) {
  const auto started = std::chrono::steady_clock::now();
  LpGuideResult out;
  out.attempted = true;
  out.status = "abstain";
  const auto finish = [&](const std::string& reason) {
    out.reason = reason;
    out.seconds = std::chrono::duration<double>(
                      std::chrono::steady_clock::now() - started)
                      .count();
    return out;
  };

  const LpTemplateExtraction ext =
      extract_lp_template_rows(cnf, FarkasLimits{}, limits.max_vars,
                               limits.max_template_rows);
  out.vars = ext.union_vars;
  out.alo_rows = ext.primary_groups;
  out.amo_rows = ext.amo_groups.size();
  if (!ext.ok) return finish(ext.reason);
  out.alo_rows = ext.alo_groups.size();

  std::vector<int> vars;
  vars.reserve(ext.union_vars);
  {
    std::vector<int> all;
    for (const auto& g : ext.alo_groups)
      for (int lit : g) all.push_back(std::abs(lit));
    for (const auto& g : ext.amo_groups)
      for (int lit : g) all.push_back(std::abs(lit));
    std::sort(all.begin(), all.end());
    all.erase(std::unique(all.begin(), all.end()), all.end());
    vars = std::move(all);
  }
  out.vars = vars.size();
  if (vars.empty() || vars.size() > limits.max_vars) return finish("cap_vars");
  if (static_cast<std::size_t>(vars.back()) > 4000000)
    return finish("cap_var_id_dense");
  std::unordered_map<int, int> col_of;
  col_of.reserve(vars.size() * 2);
  for (std::size_t i = 0; i < vars.size(); ++i)
    col_of[vars[i]] = static_cast<int>(i);

  std::vector<Row> rows;
  const auto add_group = [&](const std::vector<int>& group, bool ge) {
    Row row;
    row.ge = ge;
    int neg = 0;
    for (int lit : group) {
      row.coeff.push_back({col_of[std::abs(lit)], lit > 0 ? 1.0 : -1.0});
      if (lit < 0) ++neg;
    }
    row.rhs = static_cast<double>(1 - neg);
    rows.push_back(std::move(row));
  };
  for (const auto& g : ext.alo_groups) add_group(g, true);
  for (const auto& g : ext.amo_groups) add_group(g, false);
  out.template_rows = rows.size();
  for (std::size_t j = 0; j < vars.size(); ++j) {
    Row bound;
    bound.ge = false;
    bound.rhs = 1.0;
    bound.coeff.push_back({static_cast<int>(j), 1.0});
    rows.push_back(std::move(bound));
  }
  out.total_rows = rows.size();

  DenseSimplex simplex;
  const auto deadline = started + std::chrono::duration_cast<
      std::chrono::steady_clock::duration>(
      std::chrono::duration<double>(limits.max_seconds));
  std::string reason;
  if (!simplex.build(std::move(rows), static_cast<int>(vars.size()), limits,
                     deadline, reason))
    return finish(reason);
  if (!simplex.phase_one(reason)) { out.pivots = simplex.pivots(); return finish(reason); }
  out.pivots = simplex.pivots();
  const double obj1 = simplex.objective1();
  if (!std::isfinite(obj1)) return finish("numerical_nonfinite_objective");
  if (obj1 > kFeasTol) {
    out.status = "infeasible_float";
    return finish("lp_infeasible_float_obj=" + num(obj1));
  }
  if (obj1 < -kFeasTol) return finish("numerical_negative_objective");
  if (!simplex.drive_out_artificials(reason)) {
    out.pivots = simplex.pivots();
    return finish(reason);
  }
  if (!simplex.phase_two(reason)) {
    out.pivots = simplex.pivots();
    return finish(reason);
  }
  out.pivots = simplex.pivots();

  std::vector<double> x(vars.size(), 0.0);
  for (std::size_t j = 0; j < vars.size(); ++j) {
    x[j] = simplex.structural_value(static_cast<int>(j));
    if (!std::isfinite(x[j]) || x[j] < -kFeasTol || x[j] > 1.0 + kFeasTol)
      return finish("numerical_bounds");
    x[j] = std::min(1.0, std::max(0.0, x[j]));
  }
  const auto value_of = [&](int lit) {
    const double xv = x[static_cast<std::size_t>(col_of[std::abs(lit)])];
    return lit > 0 ? xv : 1.0 - xv;
  };
  for (const auto& g : ext.alo_groups) {
    double sum = 0.0;
    for (int lit : g) sum += value_of(lit);
    if (sum < 1.0 - kVerifyTol) return finish("verify_failed_alo");
  }
  for (const auto& g : ext.amo_groups) {
    double sum = 0.0;
    for (int lit : g) sum += value_of(lit);
    if (sum > 1.0 + kVerifyTol) return finish("verify_failed_amo");
  }
  out.phases.assign(static_cast<std::size_t>(vars.back()), 0);
  for (std::size_t j = 0; j < vars.size(); ++j) {
    if (x[j] > 1e-7 && x[j] < 1.0 - 1e-7) ++out.fractional_count;
    out.phases[static_cast<std::size_t>(vars[j] - 1)] =
        x[j] >= 0.5 ? static_cast<std::int8_t>(1) : static_cast<std::int8_t>(-1);
  }
  out.values = x;
  out.lp_vars = vars;
  out.phases_applied = vars.size();
  out.feasible = true;
  out.engaged = true;
  out.status = "feasible";
  return finish("ok");
}

}  // namespace synsat
