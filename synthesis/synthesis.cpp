#include "synthesis.hpp"
#include "complexity_bounds.hpp"
#include "constructive.hpp"
#include "cube_certificate.hpp"
#include "drup_check.hpp"
#include "lrup_check.hpp"
#include "math_certificate.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <set>
#include <exception>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace synsat {
namespace {

// getenv without the MSVC C4996 deprecation (and without leaking the buffer
// _dupenv_s allocates). Empty means unset or set-but-empty.
std::string environment_string(const char* name) {
#ifdef _WIN32
  char* value = nullptr;
  std::size_t size = 0;
  if (_dupenv_s(&value, &size, name) != 0 || !value) return {};
  std::string result(value);
  std::free(value);
  return result;
#else
  const char* value = std::getenv(name);
  return value ? std::string(value) : std::string{};
#endif
}

// The option part of the symvar / signed-symmetry proof scope is defined at
// namespace scope below (symmetry_options_proved_compatible).

// --symvar / --symgroup force the symmetry orders on even outside that scope.
// That is a research knob for solver verdicts; a certificate would then rest on
// an unproved combination, so proof mode refuses it.
void require_certified_symmetry_scope(const AigOptions& options) {
  if (!options.produce_proof) return;
  if ((options.symmetric_input_order == 1 || options.signed_symmetry_order == 1) &&
      !symmetry_options_proved_compatible(options))
    throw std::invalid_argument(
        "proofs with --symvar/--symgroup need the symvar proof scope: native operator "
        "order, no monotone basis and no opt-in pruning rule outside that proof");
}

struct PairSelector {
  int first = -1;
  int second = -1;
  int variable = 0;
  int rank = -1;
};

// Node-major, 64 assignments per word. The input columns depend only on n,
// so a refinement loop can reuse them and overwrite just the gate columns.
class PackedAig {
public:
  std::span<const std::uint64_t> evaluate(int n, const std::vector<AigGate>& gates,
                                          int output_node) {
    if (n < 0 || n > 16) throw std::invalid_argument("invalid input count");
    const std::size_t words = std::size_t{1} << std::max(0, n - 6);
    const std::size_t nodes = static_cast<std::size_t>(n) + gates.size();
    if (nodes > values_.max_size() / words) throw std::length_error("AIG too large");
    values_.resize(nodes * words);
    if (inputs_ != n) {
      constexpr std::uint64_t patterns[] = {
          0xAAAAAAAAAAAAAAAAULL, 0xCCCCCCCCCCCCCCCCULL, 0xF0F0F0F0F0F0F0F0ULL,
          0xFF00FF00FF00FF00ULL, 0xFFFF0000FFFF0000ULL, 0xFFFFFFFF00000000ULL};
      for (int input = 0; input < n; ++input) {
        auto* column = values_.data() + input * words;
        if (input < 6) std::fill_n(column, words, patterns[input]);
        else for (std::size_t w = 0; w < words; ++w)
          column[w] = ((w >> (input - 6)) & 1U) ? UINT64_MAX : 0;
      }
      inputs_ = n;
    }
    for (std::size_t index = 0; index < gates.size(); ++index) {
      const auto& gate = gates[index];
      const std::size_t node = n + index;
      if (gate.fanin0 < 0 || gate.fanin1 < 0 ||
          static_cast<std::size_t>(gate.fanin0) >= node ||
          static_cast<std::size_t>(gate.fanin1) >= node ||
          gate.truth_table < 0 || gate.truth_table > 15)
        throw std::invalid_argument("malformed AIG gate");
      const auto* a = values_.data() + gate.fanin0 * words;
      const auto* b = values_.data() + gate.fanin1 * words;
      auto* out = values_.data() + node * words;
      // The four normal AIG operators need only one or two bitwise operations.
      switch (gate.truth_table) {
        case 8:
          for (std::size_t w = 0; w < words; ++w) out[w] = a[w] & b[w];
          break;
        case 2:
          for (std::size_t w = 0; w < words; ++w) out[w] = a[w] & ~b[w];
          break;
        case 4:
          for (std::size_t w = 0; w < words; ++w) out[w] = ~a[w] & b[w];
          break;
        case 14:
          for (std::size_t w = 0; w < words; ++w) out[w] = a[w] | b[w];
          break;
        default: {
          const std::uint64_t m0 = (gate.truth_table & 1) ? UINT64_MAX : 0;
          const std::uint64_t m1 = (gate.truth_table & 2) ? UINT64_MAX : 0;
          const std::uint64_t m2 = (gate.truth_table & 4) ? UINT64_MAX : 0;
          const std::uint64_t m3 = (gate.truth_table & 8) ? UINT64_MAX : 0;
          for (std::size_t w = 0; w < words; ++w) {
            const auto x = a[w], y = b[w];
            out[w] = (m0 & ~x & ~y) | (m1 & x & ~y) | (m2 & ~x & y) | (m3 & x & y);
          }
        }
      }
    }
    if (output_node < 0 || static_cast<std::size_t>(output_node) >= nodes)
      throw std::invalid_argument("output node is outside the circuit");
    // Bits beyond the last assignment are ignored by the caller's care mask.
    return {values_.data() + output_node * words, words};
  }

private:
  int inputs_ = -1;
  std::vector<std::uint64_t> values_;
};

bool visit_fence_prefixes(int remaining, std::vector<int>& prefix,
                          const std::function<bool(const std::vector<int>&)>& visit,
                          bool filter_impossible_fences) {
  if (remaining == 0) {
    // Every gate in a minimum circuit is in the output cone. Gates in the
    // level immediately below the unique root must therefore feed the root
    // directly, so that level can contain at most two gates.
    if (filter_impossible_fences) {
      int above = 1; // unique root
      for (auto it = prefix.rbegin(); it != prefix.rend(); ++it) {
        if (*it > above + 1) return true;
        above += *it;
      }
    }
    prefix.push_back(1);
    const bool keep_going = visit(prefix);
    prefix.pop_back();
    return keep_going;
  }
  for (int first_level_size = remaining; first_level_size >= 1;
       --first_level_size) {
    prefix.push_back(first_level_size);
    const bool keep_going =
        visit_fence_prefixes(remaining - first_level_size, prefix, visit,
                             filter_impossible_fences);
    prefix.pop_back();
    if (!keep_going) return false;
  }
  return true;
}

void visit_topology_fences(
    int budget,
    const std::function<bool(const std::vector<int>&)>& visit,
    bool filter_impossible_fences) {
  if (budget == 1) {
    visit(std::vector<int>{1});
    return;
  }
  std::vector<int> prefix;
  visit_fence_prefixes(budget - 1, prefix, visit, filter_impossible_fences);
}

bool op_value(int op, bool a, bool b) {
  switch (op) {
    case 0: return a && b;
    case 1: return a && !b;
    case 2: return !a && b;
    case 3: return a || b;
    default: throw std::invalid_argument("invalid normal AIG operator");
  }
}

int gate_truth_table(int op) {
  int result = 0;
  for (int a = 0; a <= 1; ++a) {
    for (int b = 0; b <= 1; ++b) {
      const int assignment = a | (b << 1);
      if (op_value(op, a != 0, b != 0)) result |= 1 << assignment;
    }
  }
  return result;
}

void validate_tables(int n, const std::vector<std::uint8_t>& truth,
                     const std::vector<std::uint8_t>& care) {
  if (n < 0 || n > 16) {
    throw std::invalid_argument("the exact AIG frontend supports 0 <= n <= 16");
  }
  const std::size_t rows = std::size_t{1} << n;
  if (truth.size() != rows || care.size() != rows) {
    throw std::invalid_argument("truth and care vectors must each have 2^n entries");
  }
  for (std::size_t row = 0; row < rows; ++row) {
    if (truth[row] > 1 || care[row] > 1) {
      throw std::invalid_argument("truth and care entries must be Boolean");
    }
  }
}

// Signed input symmetry tau: tau(x)_i = x_{map[i]} xor bit i of negate. It is a
// symmetry of the specification when every cared row x maps to a cared row
// tau(x) with the same target value. If C agrees with the specification, so
// does C' = C o tau, which reads input map[i] wherever C read input i.
struct InputSymmetry {
  std::vector<int> map;
  std::uint32_t negate = 0;
};

std::size_t apply_symmetry(const InputSymmetry& symmetry, std::size_t row) {
  std::size_t out = 0;
  for (std::size_t i = 0; i < symmetry.map.size(); ++i)
    out |= (((row >> symmetry.map[i]) ^ (symmetry.negate >> i)) & 1U) << i;
  return out;
}

bool preserves_specification(const InputSymmetry& symmetry,
                             const std::vector<std::uint8_t>& truth,
                             const std::vector<std::uint8_t>& care,
                             const std::vector<std::size_t>& cared_rows) {
  for (std::size_t row : cared_rows) {
    const std::size_t image = apply_symmetry(symmetry, row);
    if (!care[image] || truth[image] != truth[row]) return false;
  }
  return true;
}

int symmetry_support_size(const InputSymmetry& symmetry) {
  int size = 0;
  for (std::size_t i = 0; i < symmetry.map.size(); ++i)
    if (symmetry.map[i] != static_cast<int>(i) || ((symmetry.negate >> i) & 1U)) ++size;
  return size;
}

// Non-identity input symmetries of the specification, smallest support first.
// n <= 6: every signed permutation is tested (permutations with a non-identity
// map only; a pure negation never changes a fanin pair). n > 6: unsigned
// permutations by backtracking with per-input signature pruning and a node cap.
// Any subset of the true symmetries is a sound input to the ordering constraints.
std::vector<InputSymmetry> find_input_symmetries_uncached(
    int n, const std::vector<std::uint8_t>& truth,
    const std::vector<std::uint8_t>& care, std::size_t limit) {
  std::vector<std::size_t> cared_rows;
  for (std::size_t row = 0; row < care.size(); ++row)
    if (care[row]) cared_rows.push_back(row);
  std::vector<InputSymmetry> found;
  if (n <= 1 || cared_rows.empty()) return found;
  if (n > 6 && cared_rows.size() > 4096) return found;  // keep the search cheap
  if (n <= 6) {
    InputSymmetry symmetry;
    symmetry.map.resize(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) symmetry.map[static_cast<std::size_t>(i)] = i;
    while (std::next_permutation(symmetry.map.begin(), symmetry.map.end())) {
      for (std::uint32_t negate = 0; negate < (1U << n); ++negate) {
        symmetry.negate = negate;
        if (preserves_specification(symmetry, truth, care, cared_rows))
          found.push_back(symmetry);
      }
    }
  } else {
    // A symmetry is a bijection on cared rows, so input i and map[i] are set
    // in equally many cared rows, and in equally many cared one-rows.
    std::vector<std::pair<int, int>> signature(static_cast<std::size_t>(n));
    for (std::size_t row : cared_rows)
      for (int i = 0; i < n; ++i)
        if ((row >> i) & 1U) {
          ++signature[static_cast<std::size_t>(i)].first;
          signature[static_cast<std::size_t>(i)].second += truth[row];
        }
    std::vector<std::vector<std::size_t>> rows_with(static_cast<std::size_t>(n));
    for (std::size_t row : cared_rows)
      for (int i = 0; i < n; ++i)
        if ((row >> i) & 1U) rows_with[static_cast<std::size_t>(i)].push_back(row);
    std::vector<int> map(static_cast<std::size_t>(n), -1), inverse(static_cast<std::size_t>(n), -1);
    std::size_t image_mask = 0, nodes = 0;
    const std::size_t node_cap = 2000000, collect_cap = std::max<std::size_t>(limit, 1) * 8;
    // Row x is checkable once all inputs set in x are in the image; then
    // tau(x) sets exactly the inputs i with map[i] set in x.
    const auto rows_ok = [&](int value) {
      for (std::size_t row : rows_with[static_cast<std::size_t>(value)]) {
        if ((row & ~image_mask) != 0) continue;
        std::size_t image = 0;
        for (std::size_t bits = row; bits; bits &= bits - 1) {
          int bit = 0;
          while (((bits >> bit) & 1U) == 0) ++bit;
          image |= std::size_t{1} << inverse[static_cast<std::size_t>(bit)];
        }
        if (!care[image] || truth[image] != truth[row]) return false;
      }
      return true;
    };
    std::function<void(int)> extend = [&](int i) {
      if (++nodes > node_cap || found.size() >= collect_cap) return;
      if (i == n) {
        bool identity = true;
        for (int k = 0; k < n; ++k) identity = identity && map[static_cast<std::size_t>(k)] == k;
        if (!identity) {
          InputSymmetry symmetry{map, 0};
          if (preserves_specification(symmetry, truth, care, cared_rows))
            found.push_back(std::move(symmetry));
        }
        return;
      }
      for (int value = 0; value < n; ++value) {
        if ((image_mask >> value) & 1U) continue;
        if (signature[static_cast<std::size_t>(value)] != signature[static_cast<std::size_t>(i)]) continue;
        map[static_cast<std::size_t>(i)] = value;
        inverse[static_cast<std::size_t>(value)] = i;
        image_mask |= std::size_t{1} << value;
        if (rows_ok(value)) extend(i + 1);
        image_mask &= ~(std::size_t{1} << value);
        inverse[static_cast<std::size_t>(value)] = -1;
        map[static_cast<std::size_t>(i)] = -1;
      }
    };
    extend(0);
  }
  std::stable_sort(found.begin(), found.end(),
                   [](const InputSymmetry& a, const InputSymmetry& b) {
                     return symmetry_support_size(a) < symmetry_support_size(b);
                   });
  if (found.size() > limit) found.resize(limit);
  return found;
}

// Encodings are built per budget and per cube thread; the search runs once
// per specification.
std::shared_ptr<const std::vector<InputSymmetry>> find_input_symmetries(
    int n, const std::vector<std::uint8_t>& truth,
    const std::vector<std::uint8_t>& care, std::size_t limit) {
  static std::mutex mutex;
  static std::vector<std::pair<std::vector<std::uint8_t>,
                               std::shared_ptr<const std::vector<InputSymmetry>>>> cache;
  std::vector<std::uint8_t> key;
  key.reserve(2 * truth.size() + 9);
  key.push_back(static_cast<std::uint8_t>(n));
  for (int shift = 0; shift < 64; shift += 8)
    key.push_back(static_cast<std::uint8_t>(limit >> shift));
  key.insert(key.end(), truth.begin(), truth.end());
  key.insert(key.end(), care.begin(), care.end());
  std::lock_guard<std::mutex> lock(mutex);
  for (const auto& entry : cache)
    if (entry.first == key) return entry.second;
  if (cache.size() >= 16) cache.erase(cache.begin());
  cache.emplace_back(std::move(key), std::make_shared<const std::vector<InputSymmetry>>(
                                         find_input_symmetries_uncached(n, truth, care, limit)));
  return cache.back().second;
}

// The certified first-gate floors depend only on the specification, not on
// the budget. Every encoding (each budget, the cube probe, each cube worker)
// used to rebuild and re-check the 2n restriction certificates. The first
// caller for a specification computes them under the lock, so concurrent
// cube workers wait for that result instead of duplicating the work.
using FirstGateFloors = std::vector<std::array<int, 4>>;
std::shared_ptr<const FirstGateFloors> cached_first_gate_floors(
    int n, const std::vector<std::uint8_t>& truth,
    const std::vector<std::uint8_t>& care) {
  static std::mutex mutex;
  static std::vector<std::pair<std::vector<std::uint8_t>,
                               std::shared_ptr<const FirstGateFloors>>> cache;
  std::vector<std::uint8_t> key;
  key.reserve(2 * truth.size() + 1);
  key.push_back(static_cast<std::uint8_t>(n));
  key.insert(key.end(), truth.begin(), truth.end());
  key.insert(key.end(), care.begin(), care.end());
  std::lock_guard<std::mutex> lock(mutex);
  for (const auto& entry : cache)
    if (entry.first == key) return entry.second;
  auto floors = std::make_shared<const FirstGateFloors>(
      certified_first_gate_floors(n, truth, care));
  if (cache.size() >= 16) cache.erase(cache.begin());
  cache.emplace_back(std::move(key), floors);
  return floors;
}

struct CubeCertificatePart {
  std::vector<std::vector<int>> cnf;
  std::vector<DrupStep> proof;
  std::vector<int> rows;
  std::vector<std::size_t> clause_ends;
  std::vector<int> variable_ends;
  int base_clauses = 0;
  int base_variables = 0;
};

class SsvAigEncoding {
public:
  SsvAigEncoding(int n, int budget, const std::vector<std::uint8_t>& truth,
                 const std::vector<std::uint8_t>& care, const AigOptions& options,
                 const std::vector<int>& topology_fence,
                 bool structure_only = false)
      : n_(n), budget_(budget), truth_(truth), care_(care), options_(options),
        topology_fence_(topology_fence), rng_(options.seed) {
    if (budget_ <= 0) throw std::invalid_argument("positive gate budget required");
    if (options_.lrup_binary_proof && !options_.lrup_proof)
      throw std::invalid_argument("binary LRUP output requires LRUP proof logging");
    // A cube split exports a cube-LRUP package (lrat_isa --cube-lrup), and its
    // per-cube encodings run with cube_workers = 0.
    if (options_.lrup_binary_proof && options_.portfolio_workers > 1)
      throw std::invalid_argument("binary LRUP output requires a single solver worker");
    if (options_.signed_reconvergence_no_reapplication && has_topology_fence())
      throw std::invalid_argument(
          "signed reconvergence no-reapplication is incompatible with topology-fence search");
    if (options_.first_gate_bounds &&
        (n_ > 6 || !options_.all_steps_used || options_.produce_proof || options_.monotone))
      throw std::invalid_argument(
          "first-gate bounds require a live-gate free-complement search with at most six inputs; "
          "portable proof export for its selector exclusions is still unavailable");
    initialize_topology_fence();
    solver_.set_reduce_policy(options_.reduce_policy);
    solver_.set_reduce_interval(options_.reduce_interval);
    solver_.set_reduce_increment(options_.reduce_increment);
    solver_.set_restart_policy(options_.restart_policy);
    solver_.set_synthesis_branching(options_.synthesis_branching);
    {  // Opt-in decision census (default off, bit-identical when off).
      std::string census_env = environment_string("SYNSAT_DECISION_CENSUS");
      for (char& ch : census_env)
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
      if (census_env == "1" || census_env == "on" || census_env == "true") {
        std::uint64_t eval_limit = ~0ULL;
        const std::string limit_env = environment_string("SYNSAT_CENSUS_EVAL_LIMIT");
        if (!limit_env.empty()) {
          try { eval_limit = std::stoull(limit_env); } catch (...) {}
        }
        std::uint64_t eval_stride = 1;
        const std::string stride_env = environment_string("SYNSAT_CENSUS_EVAL_STRIDE");
        if (!stride_env.empty()) {
          try { eval_stride = std::stoull(stride_env); } catch (...) {}
        }
        solver_.set_decision_census(true, eval_limit, eval_stride);
      }
    }
    {  // SOB scratch A/B (default off / arm 0 = control, bit-identical).
      const std::string sob_env = environment_string("SYNSAT_SOB_ARM");
      if (!sob_env.empty()) {
        int sob_arm = 0;
        try { sob_arm = std::stoi(sob_env); }
        catch (...) { throw std::invalid_argument("SYNSAT_SOB_ARM must be an integer in [0,3]"); }
        solver_.set_sob_arm(sob_arm);
      }
    }
    solver_.set_clause_subsumption(options_.clause_subsumption);
    solver_.set_binary_implication_simplification(options_.binary_implication_simplification);
    solver_.set_blocking_literals(options_.blocking_literals);
    solver_.set_clause_minimization(options_.clause_minimization);
    solver_.set_clause_shrinking(options_.clause_shrinking);
    if (options_.inprocess) {
      InprocessOptions inprocess;
      inprocess.probe = inprocess.vivify = inprocess.subsume = true;
      solver_.set_inprocessing(inprocess);
    }
    if (options_.lrup_proof) solver_.enable_lrup();
    else solver_.set_proof_enabled(options_.produce_proof);
    solver_.set_proof_timing(options_.proof_timing);
    solver_.set_initial_variable_order(options_.initial_variable_order);
    solver_.set_initial_polarity(options_.initial_polarity);
    if (!options_.cegar && !options_.cegar_replay_rows.empty())
      throw std::invalid_argument("CEGAR row replay requires CEGAR to be enabled");
    if (!care_.empty() && care_[0]) {
      fixed_output_phase_ = truth_[0] != 0;
    } else {
      inverter_ = new_variable({VarRole::Auxiliary, -1, -1});
      solver_.mark_sob_extra_structural(inverter_);  // SOB arm structural tier
      if (options_.monotone) add_clause({-inverter_});
    }
    create_structural_variables();
    if (options_.first_gate_bounds) exclude_first_gate_choices();
    // A structure-only encoding (the cube probe) stops here: the selector
    // variables and first-gate exclusions are fixed, and nothing below creates
    // a selector or renumbers one, so cube_count and cube_selectors match the
    // full encodings. It skips the per-row simulation variables (2^n x budget)
    // and the search constraints, and must not be run() or used for LRUP base
    // counts.
    if (structure_only) {
      structure_only_ = true;
      return;
    }
    row_active_.resize(care_.size(), 0);
    // Row zero is already satisfied by the fixed output phase when cared.
    for (std::size_t row = 0; row < care_.size(); ++row)
      if (care_[row] && (row != 0 || inverter_ != 0))
        eligible_rows_.push_back(static_cast<int>(row));
    preallocate_simulation_variables();
    add_minimum_search_constraints();
    flush_clauses();
    base_clause_count_ = static_cast<int>(clause_count_);
    base_variable_count_ = solver_.variable_count();
  }

  // Thread-safe and sticky: the solver never clears the flag itself, so an
  // interrupt sent before or during run() makes it return UNKNOWN.
  void interrupt() { solver_.interrupt(); }
  void clear_interrupt() { solver_.clear_interrupt(); }
  int first_gate_choices_excluded() const { return first_gate_choices_excluded_; }
  double first_gate_bounds_seconds() const { return first_gate_bounds_seconds_; }

  // Cube split on the last gate's fanin pair. The gate's at-least-one clause
  // over these selectors makes the cubes exhaustive, so the budget is UNSAT
  // iff every cube is UNSAT. The cube is a solver assumption; the CNF is unchanged.
  // With depth d the cubes are the product of the fanin-pair selectors of the
  // last d gates; each gate's at-least-one clause keeps the product exhaustive.
  // Exact product, saturating at limit + 1 (callers must never truncate the
  // cube range: a skipped cube would make an UNSAT verdict unsound).
  // Pair counts of the last d gates, last gate first (restrict_to_cube's digits).
  std::vector<int> cube_group_sizes(int depth) const {
    std::vector<int> sizes;
    for (int gate = budget_ - 1; gate >= std::max(0, budget_ - depth); --gate)
      sizes.push_back(static_cast<int>(pairs_[static_cast<std::size_t>(gate)].size()));
    return sizes;
  }
  long long cube_count(int depth, long long limit) const {
    long long count = 1;
    for (int gate = budget_ - 1; gate >= std::max(0, budget_ - depth); --gate) {
      count *= static_cast<long long>(pairs_[static_cast<std::size_t>(gate)].size());
      if (count > limit) return limit + 1;
    }
    return count;
  }
  void restrict_to_cube(int depth, long long index) {
    assumptions_.clear();
    for (int gate = budget_ - 1; gate >= std::max(0, budget_ - depth); --gate) {
      const auto& pairs = pairs_[static_cast<std::size_t>(gate)];
      const auto size = static_cast<long long>(pairs.size());
      assumptions_.push_back(pairs[static_cast<std::size_t>(index % size)].variable);
      index /= size;
    }
  }

  // The selector variables of the last d gates, last gate first, in the digit
  // order restrict_to_cube uses.
  std::vector<std::vector<int>> cube_selectors(int depth) const {
    std::vector<std::vector<int>> selectors;
    for (int gate = budget_ - 1; gate >= std::max(0, budget_ - depth); --gate) {
      selectors.emplace_back();
      for (const auto& pair : pairs_[static_cast<std::size_t>(gate)])
        selectors.back().push_back(pair.variable);
    }
    return selectors;
  }

  // Keep the clauses across run() calls (the cube split reuses one encoding)
  // and hand them over once with take_certificate().
  void defer_certificate() { defer_certificate_ = true; }
  CubeCertificatePart take_certificate() {
    return {std::move(clauses_), std::move(solver_).take_drup_steps(),
            std::move(row_order_), std::move(cegar_clause_offsets_),
            std::move(cegar_round_variables_), base_clause_count_, base_variable_count_};
  }
  // Hands over the LRUP log and the clauses after the common base; throws if
  // this encoding's base differs from the certificate's.
  // After an UNSAT run: the cube assumptions its refutation used, and under
  // LRUP the proof reference of their negation (0 if none was recorded).
  std::vector<int> last_cube_core() const { return solver_.assumption_core(); }
  // Debugging: the clauses handed to the solver so far plus the current cube
  // as units, as DIMACS (needs keep_clauses_, so a proof mode).
  bool write_cube_dimacs(std::ostream& out) const {
    if (!keep_clauses_) return false;
    out << "p cnf " << solver_.variable_count() << ' '
        << clauses_.size() + assumptions_.size() << '\n';
    for (const auto& clause : clauses_) {
      for (int literal : clause) out << literal << ' ';
      out << "0\n";
    }
    for (int literal : assumptions_) out << literal << " 0\n";
    return static_cast<bool>(out);
  }
  // Clause sharing over the common base variables (see Solver::import_clause).
  void enable_clause_export(int max_size) {
    solver_.set_clause_export(base_variable_count_, max_size);
  }
  std::vector<Solver::ExportedClause> take_exported_clauses() {
    return solver_.take_exported_clauses();
  }
  void set_clause_export_window(int max_lbd, std::size_t literal_budget) {
    solver_.set_clause_export_window(max_lbd, literal_budget);
  }
  void set_clause_exchange(std::function<bool()> poll, std::function<void()> import) {
    solver_.set_clause_exchange(std::move(poll), std::move(import));
  }
  void set_variable_reorder(VariableReorder mode) { solver_.set_variable_reorder(mode); }
  std::uint64_t import_clause(const std::vector<int>& clause) {
    return solver_.import_clause(clause);
  }
  LrupReference last_core_reference() const { return solver_.last_core_reference(); }
  // Derives cube (depth, index)'s exclusion from a clause whose literals it
  // contains (one hint).
  void add_cube_weakening(int depth, long long index, LrupReference from) {
    restrict_to_cube(depth, index);
    std::vector<int> clause;
    clause.reserve(assumptions_.size());
    for (int assumption : assumptions_) clause.push_back(-assumption);
    solver_.add_lrup_weakening(std::move(clause), from);
  }
  CubeLrupPart take_lrup_certificate(const std::vector<std::vector<int>>& base,
                                     std::vector<std::size_t> cubes,
                                     std::vector<std::size_t> cube_depths) {
    return make_cube_lrup_part(base, std::move(clauses_), std::move(solver_).take_lrup_steps(),
                               std::move(cubes), std::move(cube_depths));
  }
  // A copy of the common base clauses (LRUP keeps the encoder's clause list).
  std::vector<std::vector<int>> base_clauses() const {
    if (structure_only_ || clauses_.size() < static_cast<std::size_t>(base_clause_count_))
      throw std::logic_error("base clauses need the full encoding with clause logging");
    return {clauses_.begin(), clauses_.begin() + base_clause_count_};
  }
  int base_variable_count() const {
    if (structure_only_) throw std::logic_error("base counts need the full encoding");
    return base_variable_count_;
  }

  AigBudgetResult run(const std::vector<int>& seed_rows = {}, bool cube_worker = false) {
    if (structure_only_) throw std::logic_error("a structure-only encoding cannot be solved");
    const auto previous_rows = row_order_.size();
    const auto previous_failures = counterexample_rows_.size();
    AigBudgetResult result;
    result.first_gate_choices_excluded = first_gate_choices_excluded_;
    result.first_gate_bounds_seconds = first_gate_bounds_seconds_;
    result.budget = budget_;
    result.topology_fence = topology_fence_;
    {
      const bool in_proved_scope = symvar_proved_compatible();
      result.symmetric_input_order_applied =
          options_.symmetric_input_order > 0 ||
          (options_.symmetric_input_order < 0 && in_proved_scope);
      result.signed_symmetry_order_applied =
          options_.signed_symmetry_order > 0 ||
          (options_.signed_symmetry_order < 0 && in_proved_scope);
      result.symmetry_options_proved_compatible =
          symmetry_options_proved_compatible(options_);
    }

    int reused_rows = 0;
    if (options_.cegar) {
      for (int row : seed_rows) {
        if (row < 0 || static_cast<std::size_t>(row) >= care_.size() ||
            !care_[static_cast<std::size_t>(row)] || (row == 0 && inverter_ == 0))
          continue;
        if (!row_active_[row]) {
          add_row(row);
          ++reused_rows;
        }
      }
    }
    auto& cared_rows = available_rows_;
    cared_rows.clear();
    if (row_order_.size() != eligible_rows_.size()) {
      cared_rows.reserve(eligible_rows_.size() - row_order_.size());
      for (int row : eligible_rows_)
        if (!row_active_[row]) cared_rows.push_back(row);
    }

    if (!options_.cegar_replay_rows.empty()) {
      std::vector<int> ordered;
      std::unordered_set<int> replay_seen;
      replay_rows_.clear();
      for (int row : options_.cegar_replay_rows) {
        if (row < 0 || static_cast<std::size_t>(row) >= care_.size() ||
            !care_[static_cast<std::size_t>(row)] ||
            (row == 0 && inverter_ == 0))
          throw std::invalid_argument("CEGAR replay rows must be cared, nonredundant assignments");
        if (!replay_seen.insert(row).second)
          throw std::invalid_argument("CEGAR replay sequence contains a duplicate row");
        if (!row_active_[row]) {
          replay_rows_.push_back(row);
          ordered.push_back(row);
        }
      }
      for (int row : cared_rows)
        if (!replay_seen.count(row)) ordered.push_back(row);
      cared_rows.swap(ordered);
    }

    if (options_.cegar && options_.cegar_replay_rows.empty() &&
        options_.cegar_row_policy == CegarRowPolicy::SeededRandom) {
      std::shuffle(cared_rows.begin(), cared_rows.end(), rng_);
    }
    const int requested_initial_rows =
        options_.cegar_row_policy == CegarRowPolicy::FirstCounterexample
            ? 1
            : options_.initial_rows;
    const int initial_count = options_.cegar
        ? std::max(0, std::min(requested_initial_rows - reused_rows,
                               static_cast<int>(cared_rows.size())))
        : static_cast<int>(cared_rows.size());
    if (options_.cegar && options_.cegar_replay_rows.empty() &&
        options_.cegar_row_policy == CegarRowPolicy::Diverse)
      diversify_rows(cared_rows, static_cast<std::size_t>(initial_count));
    if (options_.cegar && options_.cegar_replay_rows.empty() &&
        options_.cegar_row_policy == CegarRowPolicy::InformationGain)
      select_information_gain_rows(cared_rows, static_cast<std::size_t>(initial_count));
    for (int index = 0; index < initial_count; ++index) {
      add_row(cared_rows[static_cast<std::size_t>(index)]);
    }
    replay_position_ = std::min(static_cast<std::size_t>(initial_count),
                                replay_rows_.size());

    while (true) {
      if (options_.conflict_budget) {
        const auto used = solver_.stats().conflicts;
        if (used >= options_.conflict_budget) { result.status = AigStatus::Unknown; break; }
        solver_.set_limits(options_.conflict_budget - used, 0);
      }
      const Result solve_result = solver_.solve(assumptions_);
      if (solve_result == Result::Unknown) {
        result.status = AigStatus::Unknown;
        break;
      }
      if (solve_result == Result::Unsat) {
        result.status = AigStatus::Unsat;
        break;
      }

      decode_model(result.gates, result.output_node, result.output_inverted);
      const auto output = simulation_.evaluate(n_, result.gates, result.output_node);
      if (care_words_.empty()) {
        care_words_.resize(output.size());
        truth_words_.resize(output.size());
        for (std::size_t row = 0; row < care_.size(); ++row) {
          const auto bit = std::uint64_t{1} << (row & 63);
          if (care_[row]) care_words_[row >> 6] |= bit;
          if (truth_[row]) truth_words_[row >> 6] |= bit;
        }
      }
      auto& counterexamples = failing_rows_;
      counterexamples.clear();
      const std::uint64_t flip = result.output_inverted ? UINT64_MAX : 0;
      for (std::size_t w = 0; w < output.size(); ++w) {
        auto failures = (output[w] ^ flip ^ truth_words_[w]) & care_words_[w];
        // Low bits first preserves the row order before seeded shuffling.
        while (failures) {
          counterexamples.push_back(static_cast<int>(64 * w + std::countr_zero(failures)));
          failures &= failures - 1;
        }
      }
      if (counterexamples.empty()) {
        result.status = AigStatus::Sat;
        break;
      }
      if (options_.cegar_row_policy == CegarRowPolicy::SeededRandom)
        std::shuffle(counterexamples.begin(), counterexamples.end(), rng_);
      std::size_t batch = 1;
      if (options_.cegar_refinement == CegarRefinement::Batch)
        batch = static_cast<std::size_t>(std::max(1, options_.cegar_batch_size));
      else if (options_.cegar_refinement == CegarRefinement::AllFailing)
        batch = counterexamples.size();
      else if (options_.cegar_refinement == CegarRefinement::Adaptive)
        batch = static_cast<std::size_t>(std::max(1, std::min(options_.cegar_batch_size,
                                                               1 + cegar_iterations_ / 2)));
      batch = std::min(batch, counterexamples.size());
      auto& selected_rows = selected_rows_;
      selected_rows.clear();
      selected_rows.reserve(batch);
      // Counterexamples are unique. Only replay rows can overlap them.
      const bool replay = replay_position_ < replay_rows_.size();
      if (replay) replay_selected_.resize(care_.size(), 0);
      while (replay_position_ < replay_rows_.size() &&
             selected_rows.size() < batch) {
        const int row = replay_rows_[replay_position_++];
        if (!row_active_[row]) {
          selected_rows.push_back(row);
          replay_selected_[row] = 1;
        }
      }
      if (selected_rows.size() < batch &&
          options_.cegar_row_policy == CegarRowPolicy::Diverse)
        diversify_rows(counterexamples, batch);
      if (selected_rows.size() < batch &&
          options_.cegar_row_policy == CegarRowPolicy::InformationGain)
        select_information_gain_rows(counterexamples, batch);
      for (int row : counterexamples) {
        if (selected_rows.size() >= batch) break;
        if (!row_active_[row] && (!replay || !replay_selected_[row])) {
          selected_rows.push_back(row);
        }
      }
      for (int chosen : selected_rows) {
        if (row_active_[chosen])
          throw std::logic_error("CEGAR selected a row already in the encoding");
        if (replay) replay_selected_[chosen] = 0;
        if (!replay || (((output[chosen >> 6] ^ flip ^ truth_words_[chosen >> 6]) >>
                         (chosen & 63)) & 1U))
          counterexample_rows_.push_back(chosen);
        add_row(chosen);
      }
      ++cegar_iterations_;
    }

    result.rows_added = static_cast<int>(row_order_.size());
    result.rows_reused = reused_rows;
    result.cegar_base_clause_count = base_clause_count_;
    result.cegar_base_variables = base_variable_count_;
    if (cube_worker && result.status != AigStatus::Sat) {
      // Earlier cubes from this encoding have already contributed their rows
      // to the merged result. The certificate still owns the complete trace.
      result.cegar_rows.assign(row_order_.begin() + previous_rows, row_order_.end());
      result.counterexample_rows.assign(counterexample_rows_.begin() + previous_failures,
                                        counterexample_rows_.end());
    } else {
      result.cegar_rows = row_order_;
      result.cegar_clause_offsets = cegar_clause_offsets_;
      result.cegar_round_variables = cegar_round_variables_;
      result.counterexample_rows = counterexample_rows_;
    }
    result.native_cardinality_used = native_cardinality_used_;
    result.variables = solver_.variable_count();
    result.clauses = static_cast<int>(clause_count_);
    result.stats = solver_.stats();
    if ((options_.produce_proof || options_.trace_cegar_cnf) && !defer_certificate_) {
      result.cnf = std::move(clauses_);
      const auto format_begin = options_.proof_timing ? std::chrono::steady_clock::now()
                                                     : std::chrono::steady_clock::time_point{};
      if (options_.lrup_proof && options_.lrup_retain_steps &&
          result.status == AigStatus::Unsat) {
        if (solver_.input_clause_count() != result.cnf.size())
          throw std::logic_error("LRUP input clauses differ from the exported CNF");
        result.lrup_steps = std::make_shared<const LrupLog>(
            std::move(solver_).take_lrup_refutation());
      } else if (options_.lrup_proof && result.status == AigStatus::Unsat) {
        std::ostringstream proof;
        if (options_.lrup_binary_proof) solver_.write_lrup_binary(proof);
        else solver_.write_lrup(proof);
        if (!proof) throw std::runtime_error("cannot finish encoding LRUP proof");
        // C++20 rvalue str() moves the buffer out instead of copying the proof.
        (options_.lrup_binary_proof ? result.lrup_binary : result.lrup) =
            std::move(proof).str();
      } else if (options_.produce_proof && !options_.lrup_proof) {
        result.drup = solver_.drup_proof();
      }
      if (options_.proof_timing && options_.produce_proof && result.status == AigStatus::Unsat)
        result.proof_format_seconds = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - format_begin).count();
    }
    return result;
  }

private:
  // Deterministic farthest-first selection, balancing cared output classes.
  // Only the requested prefix is ordered; ties use assignment index.
  void diversify_rows(std::vector<int>& rows, std::size_t count) {
    const std::size_t limit = std::min(count, rows.size());
    if (!limit) return;
    int classes[2] = {};
    for (int row : row_order_) ++classes[truth_[row]];
    // Keep each candidate's minimum Hamming distance. After choosing a row
    // only its distance can improve the minimum, even for a whole-table batch.
    nearest_.resize(care_.size());
    for (int row : rows) {
      int distance = n_ + 1;
      for (int old : row_order_) {
        distance = std::min(distance, std::popcount(static_cast<unsigned>(row ^ old)));
        if (distance == 1) break;  // candidates are absent from row_order_
      }
      nearest_[row] = static_cast<std::uint8_t>(distance);
    }
    for (std::size_t i = 0; i < limit; ++i) {
      std::size_t best = i;
      int best_score = -1;
      for (std::size_t j = i; j < rows.size(); ++j) {
        const int row = rows[j];
        auto& distance = nearest_[row];
        if (i && distance > 1) {
          const int d = std::popcount(static_cast<unsigned>(row ^ rows[i - 1]));
          if (d < distance) distance = static_cast<std::uint8_t>(d);
        }
        const int label = truth_[row];
        const int score = 2 * distance + (classes[label] <= classes[1 - label]);
        if (score > best_score || (score == best_score && row < rows[best])) {
          best = j;
          best_score = score;
        }
      }
      std::swap(rows[i], rows[best]);
      ++classes[truth_[rows[i]]];
    }
  }

  // Greedy entropy gain over target output, input-bit, and local
  // Boolean-derivative features. This is a row-ordering heuristic only: every
  // selected row is still checked and added as an exact truth-table clause.
  void select_information_gain_rows(std::vector<int>& rows, std::size_t count) {
    if (!count || rows.empty()) return;
    const std::size_t feature_count = static_cast<std::size_t>(1 + 2 * n_);
    // The tables never change during a search. Cache features once, using
    // value 2 for a derivative whose neighbor is outside the care set.
    if (row_features_.empty()) {
      row_features_.resize(care_.size() * feature_count, 2);
      for (int row : eligible_rows_) {
        auto* values = row_features_.data() + row * feature_count;
        values[0] = truth_[row];
        for (int input = 0; input < n_; ++input) {
          values[1 + input] = (row >> input) & 1;
          const int neighbor = row ^ (1 << input);
          if (care_[neighbor])
            values[1 + n_ + input] = truth_[row] != truth_[neighbor];
        }
      }
    }
    // At most 16 inputs, with one input bit and one derivative per input.
    std::array<std::array<int, 3>, 33> counts{};
    std::array<std::array<double, 3>, 33> gains{};
    auto entropy = [](int zero, int one) {
      const int total = zero + one;
      if (total == 0) return 0.0;
      double value = 0.0;
      for (int count : {zero, one}) {
        if (!count) continue;
        const double p = static_cast<double>(count) / total;
        value -= p * std::log2(p);
      }
      return value;
    };
    auto observe = [&](int row) {
      const auto* values = row_features_.data() + row * feature_count;
      for (std::size_t f = 0; f < feature_count; ++f) ++counts[f][values[f]];
    };
    for (int row : row_order_) observe(row);

    const std::size_t limit = std::min(count, rows.size());
    for (std::size_t i = 0; i < limit; ++i) {
      // Every candidate sees the same counts until this choice is made.
      // Compute each possible gain once, keeping the summation order intact.
      for (std::size_t f = 0; f < feature_count; ++f) {
        const auto& c = counts[f];
        const double before = entropy(c[0], c[1]);
        gains[f][0] = entropy(c[0] + 1, c[1]) - before;
        gains[f][1] = entropy(c[0], c[1] + 1) - before;
      }
      std::size_t best = i;
      double best_gain = -std::numeric_limits<double>::infinity();
      std::size_t ties = 0;
      for (std::size_t j = i; j < rows.size(); ++j) {
        const auto* values = row_features_.data() + rows[j] * feature_count;
        double gain = 0.0;
        for (std::size_t f = 0; f < feature_count; ++f) gain += gains[f][values[f]];
        if (gain > best_gain) {
          best = j;
          best_gain = gain;
          ties = 1;
        } else if (gain == best_gain) {
          ++ties;
          if ((rng_() % ties) == 0) best = j;
        }
      }
      std::swap(rows[i], rows[best]);
      observe(rows[i]);
    }
  }
  void initialize_topology_fence() {
    if (topology_fence_.empty()) return;
    int total = 0;
    for (int count : topology_fence_) {
      if (count <= 0) throw std::invalid_argument("topology fence levels must be positive");
      total += count;
    }
    if (total != budget_ || topology_fence_.back() != 1) {
      throw std::invalid_argument(
          "a single-output topology fence must sum to the budget and end in one gate");
    }

    node_levels_.assign(static_cast<std::size_t>(n_ + budget_), 0);
    gate_levels_.resize(static_cast<std::size_t>(budget_));
    int gate = 0;
    for (std::size_t level = 0; level < topology_fence_.size(); ++level) {
      for (int offset = 0; offset < topology_fence_[level]; ++offset) {
        const int depth = static_cast<int>(level) + 1;
        gate_levels_[static_cast<std::size_t>(gate)] = depth;
        node_levels_[static_cast<std::size_t>(n_ + gate)] = depth;
        ++gate;
      }
    }
  }

  bool has_topology_fence() const { return !topology_fence_.empty(); }

  bool adjacent_gates_share_level(int gate) const {
    return !has_topology_fence() ||
           gate_levels_[static_cast<std::size_t>(gate)] ==
               gate_levels_[static_cast<std::size_t>(gate + 1)];
  }

  int new_variable(VariableScope scope) {
    const int variable = ++next_variable_;
    solver_.set_variable_scope(variable, scope);
    return variable;
  }

  // The encoder's own CNF copy feeds proofs, CEGAR CNF traces and cube
  // certificates only; without them just the clause count is needed.
  void add_clause(std::initializer_list<int> clause) {
    if (options_.clause_insertion_order == ClauseInsertionOrder::Original) {
      solver_.add_clause(clause);
      ++clause_count_;
      if (keep_clauses_) clauses_.emplace_back(clause);
    } else {
      pending_clauses_.emplace_back(clause);
    }
  }
  void add_clause(const std::vector<int>& clause) {
    if (options_.clause_insertion_order == ClauseInsertionOrder::Original) {
      solver_.add_clause(clause);
      ++clause_count_;
      if (keep_clauses_) clauses_.push_back(clause);
    } else {
      pending_clauses_.push_back(clause);
    }
  }
  void add_clause(std::vector<int>&& clause) {
    if (options_.clause_insertion_order == ClauseInsertionOrder::Original) {
      solver_.add_clause(clause);
      ++clause_count_;
      if (keep_clauses_) clauses_.push_back(std::move(clause));
      else clause.clear();  // callers see the same empty moved-from state as before
    } else {
      pending_clauses_.push_back(std::move(clause));
    }
  }

  void flush_clauses() {
    if (pending_clauses_.empty()) return;
    const auto order = options_.clause_insertion_order;
    if (order == ClauseInsertionOrder::ShortFirst) {
      std::stable_sort(pending_clauses_.begin(), pending_clauses_.end(),
          [](const auto& left, const auto& right) {
            return left.size() < right.size();
          });
    } else if (order == ClauseInsertionOrder::LongFirst) {
      std::stable_sort(pending_clauses_.begin(), pending_clauses_.end(),
          [](const auto& left, const auto& right) {
            return left.size() > right.size();
          });
    } else if (order == ClauseInsertionOrder::Lexicographic) {
      std::stable_sort(pending_clauses_.begin(), pending_clauses_.end());
    }
    for (auto& clause : pending_clauses_) {
      solver_.add_clause(clause);
      ++clause_count_;
      if (keep_clauses_) clauses_.push_back(std::move(clause));
    }
    pending_clauses_.clear();
  }

  void preallocate_simulation_variables() {
    if (!options_.preallocate_simulation_variables) return;
    const auto count = static_cast<std::int64_t>(eligible_rows_.size()) * budget_ *
                       (options_.factored_mux ? 3 : 1);
    if (count > std::numeric_limits<int>::max() - next_variable_)
      throw std::length_error("simulation variables exceed SAT variable range");
    solver_.reserve_inactive_variables(next_variable_ + static_cast<int>(count));
    // IDs for a row are consecutive: all gate values, then each argument pair.
    // Only the first ID is needed to recover them when the row is activated.
    row_first_variable_.resize(care_.size());
    for (int row : eligible_rows_) {
      row_first_variable_[row] = next_variable_ + 1;
      for (int gate = 0; gate < budget_; ++gate) {
        new_variable({VarRole::TruthValue, gate, row});
      }
      if (options_.factored_mux) {
        for (int gate = 0; gate < budget_; ++gate)
          for (int side = 0; side < 2; ++side)
            new_variable({VarRole::GateArgument, gate, row});
      }
    }
  }

  std::vector<int> add_exactly_one(const std::vector<int>& variables, int gate,
                                   bool require_prefix = false) {
    const bool native = !require_prefix &&
        options_.exactly_one == ExactlyOnePolicy::Native &&
        !options_.produce_proof && !options_.trace_cegar_cnf;
    if (native) {
      solver_.add_native_at_most_one(variables);
      native_cardinality_used_ = true;
      add_clause(variables);
      return {};
    }
    add_clause(variables);
    if (variables.size() <= 1) return {};
    const bool pairwise = !require_prefix &&
        (options_.exactly_one == ExactlyOnePolicy::Pairwise ||
         options_.exactly_one == ExactlyOnePolicy::Native ||
         (options_.exactly_one == ExactlyOnePolicy::Hybrid &&
          variables.size() <= static_cast<std::size_t>(std::max(2, options_.pairwise_threshold))));
    if (pairwise) {
      for (std::size_t left = 0; left < variables.size(); ++left)
        for (std::size_t right = left + 1; right < variables.size(); ++right)
          add_clause({-variables[left], -variables[right]});
      return {};
    }
    std::vector<int> prefix;
    prefix.reserve(variables.size() - 1);
    for (std::size_t index = 0; index + 1 < variables.size(); ++index) {
      prefix.push_back(new_variable(
          {VarRole::Auxiliary, gate, -1}));
    }
    add_clause({-variables[0], prefix[0]});
    for (std::size_t index = 1; index + 1 < variables.size(); ++index) {
      add_clause({-variables[index], prefix[index]});
      add_clause({-prefix[index - 1], prefix[index]});
      add_clause({-variables[index], -prefix[index - 1]});
    }
    add_clause({-variables.back(), -prefix.back()});
    return prefix;
  }

  void exclude_first_gate_choices() {
    const auto begin = std::chrono::steady_clock::now();
    const auto cached_floors = cached_first_gate_floors(n_, truth_, care_);
    const FirstGateFloors& floors = *cached_floors;
    const auto& ops = operations_.front();
    for (const auto& pair : pairs_.front()) {
      const auto index = static_cast<std::size_t>(pair.second * (pair.second - 1) / 2 + pair.first);
      const auto& lower = floors.at(index);
      if (*std::min_element(lower.begin(), lower.end()) > budget_) {
        add_clause({-pair.variable});
        first_gate_choices_excluded_ += 4;
        continue;
      }
      for (int op = 0; op < 4; ++op) {
        if (lower[op] <= budget_) continue;
        ++first_gate_choices_excluded_;
        if (truth_table_operators_) {
          add_clause({-pair.variable, (op & 1) ? -ops[0] : ops[0],
                                      (op & 2) ? -ops[1] : ops[1]});
        } else {
          add_clause({-pair.variable, -ops[op]});
        }
      }
    }
    first_gate_bounds_seconds_ = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - begin).count();
  }

  void create_structural_variables() {
    const int operation_variable_count = truth_table_operators_ ? 3 : 4;
    // Overflow-checked upper bound before any allocation or pair loop: a
    // topology fence only prunes pairs, so the full pair domain per gate is
    // conservative. Per gate count one selector per pair, at most one
    // exactly-one prefix auxiliary per pair, and at most twice the operation
    // variables (the operations plus their exactly-one auxiliaries). This
    // uses the same int-range budget as the simulation-variable guard, which
    // runs only after these variables have been created.
    const std::uint64_t limit = static_cast<std::uint64_t>(
        std::numeric_limits<int>::max() - next_variable_);
    std::uint64_t estimate = 0;
    const auto add_estimate = [&](std::uint64_t term) {
      if (term > limit - estimate)
        throw std::length_error("structural variables exceed SAT variable range");
      estimate += term;
    };
    for (int gate = 0; gate < budget_; ++gate) {
      const std::int64_t node = static_cast<std::int64_t>(n_) + gate;
      if (node > 1) {
        const auto unwrapped = static_cast<std::uint64_t>(node);
        const std::uint64_t left = unwrapped % 2 == 0 ? unwrapped / 2 : unwrapped;
        const std::uint64_t right =
            unwrapped % 2 == 0 ? unwrapped - 1 : (unwrapped - 1) / 2;
        if (left != 0 && right > std::numeric_limits<std::uint64_t>::max() / left)
          throw std::length_error("structural variables exceed SAT variable range");
        const std::uint64_t pairs = left * right;
        add_estimate(pairs);
        add_estimate(pairs);
      }
      add_estimate(static_cast<std::uint64_t>(operation_variable_count));
      add_estimate(static_cast<std::uint64_t>(operation_variable_count));
    }
    pairs_.resize(static_cast<std::size_t>(budget_));
    operations_.resize(static_cast<std::size_t>(budget_));
    std::vector<int> previous_pair_prefix;

    for (int gate = 0; gate < budget_; ++gate) {
      const int node = n_ + gate;
      const int gate_level = has_topology_fence()
          ? gate_levels_[static_cast<std::size_t>(gate)]
          : -1;
      if (has_topology_fence() && gate > 0 &&
          gate_level != gate_levels_[static_cast<std::size_t>(gate - 1)]) {
        previous_pair_prefix.clear();
      }
      auto& pairs = pairs_[static_cast<std::size_t>(gate)];
      int full_domain_rank = 0;
      for (int second = 0; second < node; ++second) {
        for (int first = 0; first < second; ++first) {
          if (has_topology_fence()) {
            const int first_level = node_levels_[static_cast<std::size_t>(first)];
            const int second_level = node_levels_[static_cast<std::size_t>(second)];
            if (first_level >= gate_level || second_level >= gate_level ||
                (first_level != gate_level - 1 &&
                 second_level != gate_level - 1)) {
              continue;
            }
          }
          const int pair_rank = full_domain_rank++;
          bool prune_pair = false;
          if (options_.prune_output_canalization && gate + 1 == budget_) {
            bool impossible_output_fanin = false;
            for (int input : {first, second}) {
              if (input < n_ && !target_can_be_canalizing(input))
                impossible_output_fanin = true;
            }
            prune_pair = impossible_output_fanin;
          }
          const int selector = new_variable({VarRole::FaninSelector, gate, -1});
          pairs.push_back({first, second, selector, pair_rank});
          if (prune_pair) add_clause({-selector});
        }
      }
      std::vector<int> pair_variables;
      pair_variables.reserve(pairs.size());
      for (const PairSelector& pair : pairs) pair_variables.push_back(pair.variable);
      const bool prefix_colex_here = options_.colex_fanins &&
          options_.prefix_colex;
      auto prefix = add_exactly_one(pair_variables, gate, prefix_colex_here);
      if (prefix_colex_here) {
        // With exactly one selector, prefix[i] iff the selected rank is <= i.
        // In a fence, each level has the same pair domain; reset at level
        // boundaries and order selectors only within their own level.
        // Enforce previous rank <= current rank at shared thresholds.
        for (std::size_t i = 0; i < previous_pair_prefix.size(); ++i) {
          add_clause({-prefix[i], previous_pair_prefix[i]});
        }
        previous_pair_prefix = std::move(prefix);
      } else {
        previous_pair_prefix.clear();
      }

      auto& ops = operations_[static_cast<std::size_t>(gate)];
      for (int op = 0; op < operation_variable_count; ++op) {
        ops[static_cast<std::size_t>(op)] =
            new_variable({VarRole::GateOperation, gate, -1});
      }
      if (truth_table_operators_) {
        // The value on row 3 is true exactly when rows 1 and 2 agree.
        const int low = ops[0];
        const int high = ops[1];
        const int both = ops[2];
        add_clause({low, high, both});
        add_clause({-low, -high, both});
        add_clause({-low, high, -both});
        add_clause({low, -high, -both});
      } else {
        add_exactly_one(std::vector<int>(ops.begin(), ops.end()), gate);
      }
      if (options_.monotone) {
        // op_value: 0 = a&b, 1 = a&!b, 2 = !a&b, 3 = a|b. Keep AND and OR.
        if (truth_table_operators_)
          throw std::invalid_argument("--monotone needs the one-hot operator encoding");
        add_clause({-ops[1]});
        add_clause({-ops[2]});
      }
    }
  }

  void add_operator_order(int current_pair, int next_pair,
                          const std::array<int, 4>& current,
                          const std::array<int, 4>& next) {
    if (truth_table_operators_ &&
        options_.operator_order_policy == OperatorOrderPolicy::Native) {
      // The original operator indices are the two-bit numbers high:low.
      // The high bits cannot decrease. Unless they strictly increase, the
      // current low bit must be false and the next low bit must be true.
      add_clause({-current_pair, -next_pair, -current[1], next[1]});
      add_clause({-current_pair, -next_pair, -current[0], -current[1]});
      add_clause({-current_pair, -next_pair, -current[0], next[1]});
      add_clause({-current_pair, -next_pair, next[0], -current[1]});
      add_clause({-current_pair, -next_pair, next[0], next[1]});
      return;
    }
    const auto rank = [this](int op) {
      if (options_.operator_order_policy == OperatorOrderPolicy::PercyAig) {
        if (op == 1) return 2;
        if (op == 2) return 1;
      }
      return op;
    };
    if (truth_table_operators_) {
      // The two low-row truth variables are the binary operator code: bit 0
      // is row 01 and bit 1 is row 10. Forbid every pair not strictly ordered
      // under the selected convention.
      for (int current_op = 0; current_op < 4; ++current_op) {
        for (int next_op = 0; next_op < 4; ++next_op) {
          if (rank(current_op) < rank(next_op)) continue;
          std::vector<int> clause{-current_pair, -next_pair};
          clause.push_back((current_op & 1) ? -current[0] : current[0]);
          clause.push_back((current_op & 2) ? -current[1] : current[1]);
          clause.push_back((next_op & 1) ? -next[0] : next[0]);
          clause.push_back((next_op & 2) ? -next[1] : next[1]);
          add_clause(std::move(clause));
        }
      }
      return;
    }
    for (int current_op = 0; current_op < 4; ++current_op) {
      for (int next_op = 0; next_op < 4; ++next_op) {
        if (rank(current_op) < rank(next_op)) continue;
        add_clause({-current_pair, -next_pair,
                    -current[static_cast<std::size_t>(current_op)],
                    -next[static_cast<std::size_t>(next_op)]});
      }
    }
  }

  void add_minimum_search_constraints() {
    if (options_.essential_input_coverage) {
      for (int input = 0; input < n_; ++input) {
        bool essential = false;
        for (std::size_t row = 0; row < care_.size() && !essential; ++row) {
          if (((row >> input) & 1U) != 0) continue;
          const std::size_t other = row | (std::size_t{1} << input);
          essential = care_[row] && care_[other] && truth_[row] != truth_[other];
        }
        if (!essential) continue;
        std::vector<int> readers;
        for (const auto& gate_pairs : pairs_)
          for (const PairSelector& pair : gate_pairs)
            if (pair.first == input || pair.second == input)
              readers.push_back(pair.variable);
        add_clause(std::move(readers));
      }
    }
    if (options_.all_steps_used) {
      for (int gate = 0; gate + 1 < budget_; ++gate) {
        const int node = n_ + gate;
        std::vector<int> readers;
        for (int later = gate + 1; later < budget_; ++later) {
          for (const PairSelector& pair : pairs_[static_cast<std::size_t>(later)]) {
            if (pair.first == node || pair.second == node) {
              readers.push_back(pair.variable);
            }
          }
        }
        add_clause(std::move(readers));
      }
    }

    for (int gate = 0; gate + 1 < budget_; ++gate) {
      const auto& current_pairs = pairs_[static_cast<std::size_t>(gate)];
      const auto& next_pairs = pairs_[static_cast<std::size_t>(gate + 1)];
      const auto& current_ops = operations_[static_cast<std::size_t>(gate)];
      const auto& next_ops = operations_[static_cast<std::size_t>(gate + 1)];
      const bool same_level = adjacent_gates_share_level(gate);

      for (const PairSelector& current : current_pairs) {
        if (same_level && options_.colex_fanins &&
            !options_.prefix_colex) {
          for (const PairSelector& next : next_pairs)
            if (next.rank < current.rank)
              add_clause({-current.variable, -next.variable});
        }
        if (same_level && options_.operator_order) {
          const auto next = std::find_if(next_pairs.begin(), next_pairs.end(),
              [&current](const PairSelector& candidate) {
                return candidate.rank == current.rank;
              });
          if (next != next_pairs.end())
            add_operator_order(current.variable, next->variable, current_ops, next_ops);
        }
      }
    }

    if (options_.full_no_reapplication) {
      add_full_no_reapplication();
    } else if (options_.basic_no_reapplication) {
      add_basic_no_reapplication();
    }
    if (options_.signed_reconvergence_no_reapplication)
      add_signed_reconvergence_no_reapplication();
    const bool symvar_on = options_.symmetric_input_order > 0 ||
        (options_.symmetric_input_order < 0 && symvar_proved_compatible());
    if (symvar_on) add_symmetric_input_order();
    if (options_.signed_symmetry_order > 0 ||
        (options_.signed_symmetry_order < 0 && symvar_proved_compatible()))
      add_signed_symmetry_order(symvar_on);
    if (options_.cofactor_reader_caps || options_.residual_frontier)
      add_cofactor_reader_caps();
    if (options_.single_reader_constraints) add_single_reader_constraints();
    if (options_.recursive_gate_elimination) add_recursive_gate_elimination();
    if (options_.signed_path_constraints) add_signed_path_constraints();
  }

  bool input_is_binate(int input) const {
    bool positive_sensitivity = false;
    bool negative_sensitivity = false;
    for (std::size_t row = 0; row < care_.size(); ++row) {
      if (((row >> input) & 1U) != 0) continue;
      const std::size_t one_row = row | (std::size_t{1} << input);
      if (!care_[row] || !care_[one_row]) continue;
      positive_sensitivity |= !truth_[row] && truth_[one_row];
      negative_sensitivity |= truth_[row] && !truth_[one_row];
    }
    return positive_sensitivity && negative_sensitivity;
  }

  void add_signed_path_constraints() {
    bool any_binate = false;
    for (int i = 0; i < n_; ++i) any_binate |= input_is_binate(i);
    if (!any_binate) return;
    const int node_count = n_ + budget_;
    std::vector<int> positive(static_cast<std::size_t>(node_count));
    std::vector<int> negative(static_cast<std::size_t>(node_count));
    for (int node = 0; node < node_count; ++node) {
      positive[static_cast<std::size_t>(node)] =
          new_variable({VarRole::Auxiliary, node >= n_ ? node - n_ : -1, -1});
      negative[static_cast<std::size_t>(node)] =
          new_variable({VarRole::Auxiliary, node >= n_ ? node - n_ : -1, -1});
    }
    const int output_node = node_count - 1;
    if (inverter_ == 0) {
      add_clause({fixed_output_phase_ ? -positive[static_cast<std::size_t>(output_node)]
                                      : positive[static_cast<std::size_t>(output_node)]});
      add_clause({fixed_output_phase_ ? negative[static_cast<std::size_t>(output_node)]
                                      : -negative[static_cast<std::size_t>(output_node)]});
    } else {
      add_clause({inverter_, positive[static_cast<std::size_t>(output_node)]});
      add_clause({-inverter_, -positive[static_cast<std::size_t>(output_node)]});
      add_clause({-inverter_, negative[static_cast<std::size_t>(output_node)]});
      add_clause({inverter_, -negative[static_cast<std::size_t>(output_node)]});
    }

    std::vector<std::array<std::vector<int>, 2>> supports(node_count);
    for (int gate = budget_ - 1; gate >= 0; --gate) {
      const int node = n_ + gate;
      const auto& ops = operations_[gate];
      for (int side = 0; side < 2; ++side) {
        int neg = ops[side == 0 ? 2 : 1];
        if (truth_table_operators_) {
          neg = new_variable({VarRole::Auxiliary, gate, -1});
          int a = side == 0 ? -ops[0] : ops[0];
          int b = side == 0 ? ops[1] : -ops[1];
          add_clause({-neg, a}); add_clause({-neg, b}); add_clause({-a, -b, neg});
        }
        std::array<int, 2> paths{};
        for (int pol = 0; pol < 2; ++pol) {
          int normal = pol ? negative[node] : positive[node];
          int reversed = pol ? positive[node] : negative[node];
          int v = paths[pol] = new_variable({VarRole::Auxiliary, gate, -1});
          add_clause({neg, -v, normal}); add_clause({neg, v, -normal});
          add_clause({-neg, -v, reversed}); add_clause({-neg, v, -reversed});
        }
        // Group all pair selectors that choose the same source on this side.
        std::vector<std::vector<int>> select(node);
        for (const auto& pair : pairs_[gate])
          select[side ? pair.second : pair.first].push_back(pair.variable);
        for (int source = 0; source < node; ++source) {
          auto& choices = select[source];
          if (choices.empty()) continue;
          int selected = choices[0];
          if (choices.size() > 1) {
            selected = new_variable({VarRole::ReadOrUse, gate, -1});
            for (int choice : choices) add_clause({-choice, selected});
            choices.push_back(-selected); add_clause(std::move(choices));
          }
          for (int pol = 0; pol < 2; ++pol) {
            int term = new_variable({VarRole::Auxiliary, gate, -1});
            int path = pol ? negative[source] : positive[source];
            add_clause({-term, selected}); add_clause({-term, paths[pol]});
            add_clause({-selected, -paths[pol], term}); add_clause({-term, path});
            supports[source][pol].push_back(term);
          }
        }
      }
    }

    for (int node = 0; node < output_node; ++node) {
      std::vector<int> positive_support{-positive[static_cast<std::size_t>(node)]};
      positive_support.insert(positive_support.end(),
          supports[static_cast<std::size_t>(node)][0].begin(),
          supports[static_cast<std::size_t>(node)][0].end());
      add_clause(std::move(positive_support));
      std::vector<int> negative_support{-negative[static_cast<std::size_t>(node)]};
      negative_support.insert(negative_support.end(),
          supports[static_cast<std::size_t>(node)][1].begin(),
          supports[static_cast<std::size_t>(node)][1].end());
      add_clause(std::move(negative_support));
    }
    for (int input = 0; input < n_; ++input) {
      if (!input_is_binate(input)) continue;
      add_clause({positive[static_cast<std::size_t>(input)]});
      add_clause({negative[static_cast<std::size_t>(input)]});
    }
  }

  bool target_can_be_canalizing(int input) const {
    std::array<int, 2> fixed_value{{-1, -1}};
    std::array<bool, 2> conflicting{{false, false}};
    for (std::size_t row = 0; row < care_.size(); ++row) {
      if (!care_[row]) continue;
      const int input_value = static_cast<int>((row >> input) & 1U);
      const int output_value = static_cast<int>(truth_[row]);
      if (fixed_value[static_cast<std::size_t>(input_value)] < 0)
        fixed_value[static_cast<std::size_t>(input_value)] = output_value;
      else if (fixed_value[static_cast<std::size_t>(input_value)] != output_value)
        conflicting[static_cast<std::size_t>(input_value)] = true;
    }
    // A restriction with no cared rows is compatible with either constant.
    return !conflicting[0] || !conflicting[1];
  }

  int restricted_support_lower_bound(const std::vector<int>& inputs,
                                     int assignment) const {
    if (options_.residual_frontier || options_.complexity_bounds ||
        options_.fanout_elimination_bound ||
        options_.trust_archived_bounds ||
        options_.recursive_gate_elimination)
      // Archived bounds are not proof-checked, so they must not feed clauses
      // of a proof-mode CNF; the checker only sees the exported CNF.
      return restricted_circuit_lower_bound(n_, truth_, care_, inputs, assignment,
                                            options_.trust_archived_bounds &&
                                                !options_.produce_proof,
                                            options_.fanout_elimination_bound);
    std::vector<int> fixed(static_cast<std::size_t>(n_), -1);
    for (std::size_t index = 0; index < inputs.size(); ++index)
      fixed[static_cast<std::size_t>(inputs[index])] =
          (assignment >> index) & 1;

    int support = 0;
    for (int input = 0; input < n_; ++input) {
      if (fixed[static_cast<std::size_t>(input)] >= 0) continue;
      bool essential = false;
      for (std::size_t row = 0; row < care_.size() && !essential; ++row) {
        if (((row >> input) & 1U) != 0) continue;
        bool matches = true;
        for (int restricted = 0; restricted < n_; ++restricted) {
          if (fixed[static_cast<std::size_t>(restricted)] >= 0 &&
              static_cast<int>((row >> restricted) & 1U) !=
                  fixed[static_cast<std::size_t>(restricted)]) {
            matches = false;
            break;
          }
        }
        const std::size_t other = row | (std::size_t{1} << input);
        if (matches && care_[row] && care_[other] && truth_[row] != truth_[other])
          essential = true;
      }
      if (essential) ++support;
    }
    // Any two-input circuit for a function with s essential variables needs
    // at least s-1 gates: its output cone must connect those s inputs.
    return std::max(0, support - 1);
  }

  std::uint64_t binomial_capped(int n, int k, std::uint64_t cap) const {
    if (k < 0 || k > n) return 0;
    k = std::min(k, n - k);
    std::uint64_t value = 1;
    for (int index = 1; index <= k; ++index) {
      const std::uint64_t numerator = static_cast<std::uint64_t>(n - k + index);
      if (value > cap / numerator) return cap + 1;
      value = value * numerator / static_cast<std::uint64_t>(index);
      if (value > cap) return cap + 1;
    }
    return value;
  }

  void add_at_most(const std::vector<int>& variables, int limit) {
    if (limit < 0) {
      add_clause({});
      return;
    }
    if (limit >= static_cast<int>(variables.size())) return;
    constexpr std::uint64_t kClauseBudget = 20000;
    if (binomial_capped(static_cast<int>(variables.size()), limit + 1,
                        kClauseBudget) > kClauseBudget) {
      // Sequential threshold counter: prefix[i][j] means >= j+1 of the
      // first i+1 inputs are true. Only forward implications are necessary.
      std::vector<int> prev;
      for (int v : variables) {
        if (limit == 0) { add_clause({-v}); continue; }
        std::vector<int> curr;
        for (int j = 0; j < std::min(limit, static_cast<int>(prev.size()) + 1); ++j)
          curr.push_back(new_variable({VarRole::Auxiliary, -1, -1}));
        add_clause({-v, curr[0]});
        for (std::size_t j = 0; j < prev.size(); ++j) {
          add_clause({-prev[j], curr[j]});
          if (j + 1 < curr.size()) add_clause({-prev[j], -v, curr[j+1]});
          else add_clause({-prev[j], -v});
        }
        prev = std::move(curr);
      }
      return;
    }
    std::vector<int> selected;
    selected.reserve(static_cast<std::size_t>(limit + 1));
    const auto emit = [&](auto&& self, int start, int remaining) -> void {
      if (remaining == 0) {
        std::vector<int> clause;
        clause.reserve(selected.size());
        for (int variable : selected) clause.push_back(-variable);
        add_clause(std::move(clause));
        return;
      }
      const int stop = static_cast<int>(variables.size()) - remaining;
      for (int index = start; index <= stop; ++index) {
        selected.push_back(variables[static_cast<std::size_t>(index)]);
        self(self, index + 1, remaining - 1);
        selected.pop_back();
      }
    };
    emit(emit, 0, limit + 1);
  }

  void add_cofactor_reader_caps() {
    const int maximum_subset = std::min(std::max(1, options_.max_reader_subset_size), n_);
    for (int subset_size = 1; subset_size <= maximum_subset; ++subset_size) {
      std::vector<int> subset;
      const auto visit_subsets = [&](auto&& self, int next) -> void {
        if (static_cast<int>(subset.size()) == subset_size) {
          int residual_lb = 0;
          const int assignments = 1 << subset_size;
          for (int assignment = 0; assignment < assignments; ++assignment)
            residual_lb = std::max(residual_lb,
                restricted_support_lower_bound(subset, assignment));
          const int reader_limit = budget_ - residual_lb;
          if (reader_limit < 0) { add_clause({}); return; }
          if (reader_limit >= budget_) return;
          std::vector<int> readers;
          readers.reserve(static_cast<std::size_t>(budget_));
          for (int gate = 0; gate < budget_; ++gate) {
            std::vector<int> relevant_selectors;
            for (const PairSelector& pair : pairs_[static_cast<std::size_t>(gate)]) {
              const bool reads_restricted_input =
                  (pair.first < n_ && std::find(subset.begin(), subset.end(), pair.first) != subset.end()) ||
                  (pair.second < n_ && std::find(subset.begin(), subset.end(), pair.second) != subset.end());
              if (reads_restricted_input) relevant_selectors.push_back(pair.variable);
            }
            if (relevant_selectors.empty()) continue;
            if (reader_limit == 0) {
              for (int selector : relevant_selectors) add_clause({-selector});
              continue;
            }
            if (relevant_selectors.size() == 1) {
              readers.push_back(relevant_selectors.front());
              continue;
            }
            const int reader = new_variable({VarRole::Auxiliary, gate, -1});
            for (int selector : relevant_selectors) add_clause({-selector, reader});
            std::vector<int> reader_definition{-reader};
            reader_definition.insert(reader_definition.end(), relevant_selectors.begin(),
                                     relevant_selectors.end());
            add_clause(std::move(reader_definition));
            readers.push_back(reader);
          }
          add_at_most(readers, reader_limit);
          return;
        }
        const int needed = subset_size - static_cast<int>(subset.size());
        for (int input = next; input <= n_ - needed; ++input) {
          subset.push_back(input);
          self(self, input + 1);
          subset.pop_back();
        }
      };
      visit_subsets(visit_subsets, 0);
    }
  }

  // If the target depends on input i for both values of j, a gate
  // combining those inputs cannot be the only direct reader of i.
  bool depends_under(int i, int j, int a) const {
    for (std::size_t r = 0; r < care_.size(); ++r) {
      if (((r >> i) & 1U) || static_cast<int>((r >> j) & 1U) != a) continue;
      const auto other = r | (std::size_t{1} << i);
      if (care_[r] && care_[other] && truth_[r] != truth_[other]) return true;
    }
    return false;
  }

  void add_single_reader_constraints() {
    std::vector<std::vector<bool>> needs_other(n_, std::vector<bool>(n_, false));
    for (int i = 0; i < n_; ++i) for (int j = 0; j < n_; ++j)
      if (i != j) needs_other[i][j] = depends_under(i,j,0) && depends_under(i,j,1);
    std::vector<std::vector<int>> uses(n_, std::vector<int>(budget_, 0));
    for (int gate = 0; gate < budget_; ++gate) for (int i = 0; i < n_; ++i) {
      std::vector<int> read;
      for (const auto& pair : pairs_[gate])
        if (pair.first == i || pair.second == i) read.push_back(pair.variable);
      if (read.empty()) continue;
      if (read.size() == 1) { uses[i][gate] = read[0]; continue; }
      int v = new_variable({VarRole::ReadOrUse, gate, -1});
      uses[i][gate] = v;
      for (int s : read) add_clause({-s,v});
      read.push_back(-v); add_clause(std::move(read));
    }
    for (int gate = 0; gate < budget_; ++gate) for (const auto& pair : pairs_[gate]) {
      if (pair.second >= n_) continue;
      for (int i : {pair.first, pair.second}) {
        int j = i == pair.first ? pair.second : pair.first;
        if (!needs_other[i][j]) continue;
        std::vector<int> clause{-pair.variable};
        for (int other=0; other<budget_; ++other)
          if (other != gate && uses[i][other]) clause.push_back(uses[i][other]);
        add_clause(std::move(clause));
      }
    }
  }

  // Sufficient (not exhaustive) symbolic constant propagation under a
  // restriction. A gate with a constant operand disappears; a controlling
  // operand additionally makes its output constant. Each gate is counted once.
  // Nonconstant aliases are not tracked: that only weakens the bound.
  void add_elimination_for_restriction(const std::vector<int>& inputs,
                                       int assignment, int limit) {
    if (limit < 0) { add_clause({}); return; }
    if (limit >= budget_) return;
    // 0 = unavailable constant flag; -1 is not used as a sentinel here.
    // Primary fixed signals use a shared true literal.
    const int yes = new_variable({VarRole::Auxiliary, -1, -1});
    add_clause({yes});
    std::vector<std::array<int,2>> constants(n_+budget_, {{0,0}});
    for (std::size_t i=0;i<inputs.size();++i)
      constants[inputs[i]][(assignment>>i)&1]=yes;
    std::vector<int> eliminated;
    for (int gate=0;gate<budget_;++gate) {
      const int node=n_+gate;
      auto& out=constants[node];
      out[0]=new_variable({VarRole::Auxiliary,gate,-1});
      out[1]=new_variable({VarRole::Auxiliary,gate,-1});
      add_clause({-out[0],-out[1]});
      int gone=new_variable({VarRole::Auxiliary,gate,-1});
      eliminated.push_back(gone);
      // Factor constant-input detection by fanin position, then evaluate the
      // four operator possibilities only once per gate.
      std::array<std::array<int,2>,2> arg{};
      for (int side=0;side<2;++side) for(int a=0;a<2;++a)
        arg[side][a]=new_variable({VarRole::Auxiliary,gate,-1});
      for (const auto& pair:pairs_[gate]) for(int side=0;side<2;++side) {
        int source=side?pair.second:pair.first;
        for(int a=0;a<2;++a) if(constants[source][a])
          add_clause({-pair.variable,-constants[source][a],arg[side][a]});
      }
      for(int side=0;side<2;++side) for(int a=0;a<2;++a)
        add_clause({-arg[side][a],gone});
      const auto& ops=operations_[gate];
      for(int op=0;op<4;++op) {
        std::vector<int> not_op;
        if(truth_table_operators_) {
          not_op={(op&1)?-ops[0]:ops[0],(op&2)?-ops[1]:ops[1]};
        } else not_op={-ops[op]};
        for(int side=0;side<2;++side) for(int a=0;a<2;++a) {
          bool v0=side?op_value(op,0,a):op_value(op,a,0);
          bool v1=side?op_value(op,1,a):op_value(op,a,1);
          if(v0==v1) { auto c=not_op; c.push_back(-arg[side][a]);
            c.push_back(out[v0]); add_clause(std::move(c)); }
        }
        for(int a=0;a<2;++a) for(int b=0;b<2;++b) {
          auto c=not_op; c.push_back(-arg[0][a]); c.push_back(-arg[1][b]);
          c.push_back(out[op_value(op,a,b)]); add_clause(std::move(c));
        }
      }
    }
    add_at_most(eliminated,limit);
  }

  void add_recursive_gate_elimination() {
    // The threshold avoids paying for large encodings on loose restrictions.
    const int max_subset=std::min(n_,std::max(1,options_.max_reader_subset_size));
    for(int size=1;size<=max_subset;++size) {
      std::vector<int> subset;
      const auto visit=[&](auto&& self,int next)->void {
        if(static_cast<int>(subset.size())==size) {
          for(int a=0;a<(1<<size);++a) {
            int lb=restricted_support_lower_bound(subset,a);
            int limit=budget_-lb;
            if(limit<=options_.elimination_max_slack)
              add_elimination_for_restriction(subset,a,limit);
          }
          return;
        }
        for(int i=next;i<=n_-(size-static_cast<int>(subset.size()));++i) {
          subset.push_back(i); self(self,i+1); subset.pop_back();
        }
      }; visit(visit,0);
    }
  }

  // Swapping inputs i and j preserves the specification: the care set is
  // closed under the swap and the target agrees on swapped care rows.
  bool inputs_symmetric(int i, int j) const {
    for (std::size_t row = 0; row < care_.size(); ++row) {
      if (!care_[row]) continue;
      const std::size_t bi = (row >> i) & 1U, bj = (row >> j) & 1U;
      if (bi == bj) continue;
      const std::size_t swapped = row ^ ((std::size_t{1} << i) | (std::size_t{1} << j));
      if (!care_[swapped] || truth_[swapped] != truth_[row]) return false;
    }
    return true;
  }

  // For symmetric inputs i < j: a gate reading j but not i needs an earlier
  // gate reading i. used[g] means "some gate <= g reads i"; only its
  // forward direction (used[g] -> a reader at <= g) is needed, so any model
  // of the original constraints extends by setting used[g] to the truth.
  // The symvar proof shows a minimum circuit meeting
  // symvar together with all-steps-used, output-last, colex fanins, the
  // native operator order and basic no-reapplication/absorption, and hence
  // with any subset of them. Encoding-only choices (operator encoding,
  // cardinality, prefix colex, branching, cubes) do not change the solution
  // set. Every other pruning rule is outside the proof, so auto mode skips symvar.
  bool symvar_proved_compatible() const {
    // A DRUP certificate refutes the CNF including its symmetry breaks, so it
    // rests on the symvar argument exactly as on colex and the operator order.
    // The monotone basis is outside that argument's proof.
    return topology_fence_.empty() && symmetry_options_proved_compatible(options_);
  }

  void add_symmetric_input_order() {
    if (budget_ < 1) return;
    for (int i = 0; i < n_; ++i) {
      std::vector<int> partners;
      for (int j = i + 1; j < n_; ++j)
        if (inputs_symmetric(i, j)) partners.push_back(j);
      if (partners.empty()) continue;
      std::vector<int> used(static_cast<std::size_t>(budget_), 0);
      for (int gate = 0; gate + 1 < budget_; ++gate) {
        used[static_cast<std::size_t>(gate)] = new_variable({VarRole::Auxiliary, gate, -1});
        std::vector<int> clause{-used[static_cast<std::size_t>(gate)]};
        if (gate > 0) clause.push_back(used[static_cast<std::size_t>(gate - 1)]);
        for (const PairSelector& pair : pairs_[static_cast<std::size_t>(gate)])
          if (pair.first == i || pair.second == i) clause.push_back(pair.variable);
        add_clause(std::move(clause));
      }
      for (int j : partners) {
        for (int gate = 0; gate < budget_; ++gate) {
          for (const PairSelector& pair : pairs_[static_cast<std::size_t>(gate)]) {
            const bool reads_j = pair.first == j || pair.second == j;
            const bool reads_i = pair.first == i || pair.second == i;
            if (!reads_j || reads_i) continue;
            if (gate == 0) add_clause({-pair.variable});
            else add_clause({-pair.variable, used[static_cast<std::size_t>(gate - 1)]});
          }
        }
      }
    }
  }

  // Signed-symmetry order (generalizes symvar). For a specification symmetry
  // tau with moved set S = {i : map[i] != i or i negated}, let u be the first
  // gate reading S. Forbid u's pair p when colex(map(p)) < colex(p). Proof
  // Proof sketch: C o tau has the same pairs
  // except inputs renamed by map, gates before u are unchanged, and input
  // negations are absorbed by renormalizing ops downstream of S (pairs fixed).
  // So a violating K-minimal circuit would have a K-smaller image in M.
  static int colex_rank(int a, int b) {
    if (a > b) std::swap(a, b);
    return b * (b - 1) / 2 + a;
  }
  void add_signed_symmetry_order(bool skip_plain_swaps) {
    if (budget_ < 1) return;
    const auto symmetries = find_input_symmetries(
        n_, truth_, care_, static_cast<std::size_t>(std::max(0, options_.symmetry_limit)));
    for (const InputSymmetry& symmetry : *symmetries) {
      std::vector<char> moved(static_cast<std::size_t>(n_), 0);
      int moved_count = 0;
      for (int i = 0; i < n_; ++i) {
        moved[static_cast<std::size_t>(i)] =
            symmetry.map[static_cast<std::size_t>(i)] != i || ((symmetry.negate >> i) & 1U);
        moved_count += moved[static_cast<std::size_t>(i)];
      }
      if (skip_plain_swaps && symmetry.negate == 0 && moved_count == 2) continue;
      const auto reads_moved = [&](const PairSelector& pair) {
        return (pair.first < n_ && moved[static_cast<std::size_t>(pair.first)]) ||
               (pair.second < n_ && moved[static_cast<std::size_t>(pair.second)]);
      };
      const auto mapped = [&](int node) {
        return node < n_ ? symmetry.map[static_cast<std::size_t>(node)] : node;
      };
      std::vector<int> used(static_cast<std::size_t>(budget_), 0);
      bool any_forbidden = false;
      for (int gate = 0; gate < budget_ && !any_forbidden; ++gate)
        for (const PairSelector& pair : pairs_[static_cast<std::size_t>(gate)])
          if (colex_rank(mapped(pair.first), mapped(pair.second)) <
              colex_rank(pair.first, pair.second)) { any_forbidden = true; break; }
      if (!any_forbidden) continue;
      for (int gate = 0; gate + 1 < budget_; ++gate) {
        used[static_cast<std::size_t>(gate)] = new_variable({VarRole::Auxiliary, gate, -1});
        std::vector<int> clause{-used[static_cast<std::size_t>(gate)]};
        if (gate > 0) clause.push_back(used[static_cast<std::size_t>(gate - 1)]);
        for (const PairSelector& pair : pairs_[static_cast<std::size_t>(gate)])
          if (reads_moved(pair)) clause.push_back(pair.variable);
        add_clause(std::move(clause));
      }
      for (int gate = 0; gate < budget_; ++gate) {
        for (const PairSelector& pair : pairs_[static_cast<std::size_t>(gate)]) {
          if (colex_rank(mapped(pair.first), mapped(pair.second)) >=
              colex_rank(pair.first, pair.second)) continue;
          if (gate == 0) add_clause({-pair.variable});
          else add_clause({-pair.variable, used[static_cast<std::size_t>(gate - 1)]});
        }
      }
    }
  }

  void add_basic_no_reapplication() {
    // The adjacent-step absorption cases are exact-preserving: AND-after-AND
    // and OR-after-OR can be rewired to the earlier gate's other input.
    for (int gate = 0; gate + 1 < budget_; ++gate) {
      const int node = n_ + gate;
      const auto& current_pairs = pairs_[static_cast<std::size_t>(gate)];
      const auto& next_pairs = pairs_[static_cast<std::size_t>(gate + 1)];
      const auto& current_ops = operations_[static_cast<std::size_t>(gate)];
      const auto& next_ops = operations_[static_cast<std::size_t>(gate + 1)];
      for (const PairSelector& current : current_pairs) {
        for (int other : {current.first, current.second}) {
          const int lo = std::min(other, node);
          const int hi = std::max(other, node);
          for (const PairSelector& next : next_pairs) {
            if (next.first != lo || next.second != hi) continue;
            for (int op : {0, 3}) {
              if ((op == 0 && !options_.basic_and_absorption) ||
                  (op == 3 && !options_.basic_or_absorption)) continue;
              if (truth_table_operators_) {
                // AND has low bits 00 and OR has low bits 11.
                const int sign = op == 0 ? 1 : -1;
                add_clause({-current.variable, -next.variable,
                            sign * current_ops[0], sign * current_ops[1],
                            sign * next_ops[0], sign * next_ops[1]});
              } else {
                add_clause({-current.variable, -next.variable,
                            -current_ops[static_cast<std::size_t>(op)],
                            -next_ops[static_cast<std::size_t>(op)]});
              }
            }
          }
        }
      }
    }
  }

  void add_full_no_reapplication() {
    // Minimum-preserving only: a later gate reading g and one of g's own
    // fanins can be rewired to the earlier fanins without increasing size.
    for (int gate = 0; gate < budget_; ++gate) {
      const int node = n_ + gate;
      const auto& current_pairs = pairs_[static_cast<std::size_t>(gate)];
      for (int later = gate + 1; later < budget_; ++later) {
        const auto& later_pairs = pairs_[static_cast<std::size_t>(later)];
        for (const PairSelector& current : current_pairs) {
          for (int other : {current.first, current.second}) {
            const int lo = std::min(other, node);
            const int hi = std::max(other, node);
            for (const PairSelector& next : later_pairs) {
              if (next.first == lo && next.second == hi) {
                add_clause({-current.variable, -next.variable});
              }
            }
          }
        }
      }
    }
  }

  void add_signed_reconvergence_no_reapplication() {
    // Normalized operators are signed products: 0=(+,+), 1=(+,-),
    // 2=(-,+), 3=NOT((-,-)). The consumer's code gives the effective
    // literal phases on its two selected inputs; a producer coded 3 adds
    // one more phase flip to every read of its output.
    constexpr std::array<std::array<int, 2>, 4> phase{{
        {{0, 0}}, {{0, 1}}, {{1, 0}}, {{1, 1}}}};
    // truth_table_operators stores (row 1, row 2, row 3), i.e. low, high,
    // and their equality bit. These are the exact codewords for ops 0..3.
    constexpr std::array<std::array<int, 3>, 4> truth_code{{
        {{0, 0, 1}}, {{1, 0, 0}}, {{0, 1, 0}}, {{1, 1, 1}}}};
    const auto add_operator_mismatch = [&](std::vector<int>& clause,
                                           int gate, int op) {
      const auto& vars = operations_[static_cast<std::size_t>(gate)];
      if (truth_table_operators_) {
        for (int bit = 0; bit < 3; ++bit) {
          const int variable = vars[static_cast<std::size_t>(bit)];
          clause.push_back(truth_code[static_cast<std::size_t>(op)]
                                      [static_cast<std::size_t>(bit)]
                               ? -variable : variable);
        }
      } else {
        clause.push_back(-vars[static_cast<std::size_t>(op)]);
      }
    };

    for (int first_gate = 0; first_gate < budget_; ++first_gate) {
      const int first_node = n_ + first_gate;
      for (int second_gate = first_gate + 1; second_gate < budget_; ++second_gate) {
        const int second_node = n_ + second_gate;
        for (int consumer_gate = second_gate + 1; consumer_gate < budget_; ++consumer_gate) {
          const auto& first_pairs = pairs_[static_cast<std::size_t>(first_gate)];
          const auto& second_pairs = pairs_[static_cast<std::size_t>(second_gate)];
          const auto& consumer_pairs = pairs_[static_cast<std::size_t>(consumer_gate)];
          for (const PairSelector& a : first_pairs) {
            for (const PairSelector& b : second_pairs) {
              int shared = -1;
              int other_a = -1, other_b = -1;
              for (int x : {a.first, a.second}) {
                for (int y : {b.first, b.second}) {
                  if (x == y) {
                    if (shared != -1) { shared = -2; break; }
                    shared = x;
                  }
                }
                if (shared == -2) break;
              }
              if (shared < 0) continue;
              other_a = a.first == shared ? a.second : a.first;
              other_b = b.first == shared ? b.second : b.first;
              if (other_a == other_b) continue;
              const int lo = std::min(first_node, second_node);
              const int hi = std::max(first_node, second_node);
              for (const PairSelector& c : consumer_pairs) {
                if (c.first != lo || c.second != hi) continue;
                for (int op_a = 0; op_a < 4; ++op_a) {
                  for (int op_b = 0; op_b < 4; ++op_b) {
                    // Sign of the shared literal in each producer's product.
                    const int shared_a = (a.first == shared ? phase[op_a][0] : phase[op_a][1]);
                    const int shared_b = (b.first == shared ? phase[op_b][0] : phase[op_b][1]);
                    const bool same_shared_literal = shared_a == shared_b;
                    if (!same_shared_literal && truth_table_operators_) {
                      // Opposite producer phases allow only the consumer
                      // operator whose two effective reads are both negative.
                      // The truth-table encoding's parity constraints make
                      // the third operator bit a function of the first two,
                      // so two implications select that one codeword instead
                      // of excluding the other three codewords individually.
                      int allowed_op = -1;
                      for (int op_c = 0; op_c < 4; ++op_c) {
                        int read_a = (c.first == first_node ? phase[op_c][0] : phase[op_c][1]);
                        int read_b = (c.first == second_node ? phase[op_c][0] : phase[op_c][1]);
                        read_a ^= (op_a == 3);
                        read_b ^= (op_b == 3);
                        if (read_a == 1 && read_b == 1) {
                          allowed_op = op_c;
                          break;
                        }
                      }
                      if (allowed_op < 0)
                        throw std::logic_error("no allowed signed reconvergence consumer operator");
                      std::vector<int> common{-a.variable, -b.variable, -c.variable};
                      add_operator_mismatch(common, first_gate, op_a);
                      add_operator_mismatch(common, second_gate, op_b);
                      const auto& consumer_ops = operations_[static_cast<std::size_t>(consumer_gate)];
                      for (int bit = 0; bit < 2; ++bit) {
                        std::vector<int> clause = common;
                        const int variable = consumer_ops[static_cast<std::size_t>(bit)];
                        clause.push_back(truth_code[static_cast<std::size_t>(allowed_op)]
                                                    [static_cast<std::size_t>(bit)]
                                             ? variable : -variable);
                        add_clause(std::move(clause));
                      }
                      continue;
                    }
                    for (int op_c = 0; op_c < 4; ++op_c) {
                      // op 3 physically complements its product output.
                      int read_a = (c.first == first_node ? phase[op_c][0] : phase[op_c][1]);
                      int read_b = (c.first == second_node ? phase[op_c][0] : phase[op_c][1]);
                      read_a ^= (op_a == 3);
                      read_b ^= (op_b == 3);
                      // Each of the six Sol-reviewed rewrites strictly
                      // reduces unfolded formula gate occurrences.
                      if (same_shared_literal ? (read_a == 0 && read_b == 0)
                                              : (read_a == 0 || read_b == 0)) {
                        std::vector<int> clause{-a.variable, -b.variable, -c.variable};
                        add_operator_mismatch(clause, first_gate, op_a);
                        add_operator_mismatch(clause, second_gate, op_b);
                        if (same_shared_literal && truth_table_operators_) {
                          // Forbid this one consumer codeword with its first
                          // two bits; the odd-parity encoding makes that
                          // prefix unique among all four legal operators.
                          const auto& consumer_ops =
                              operations_[static_cast<std::size_t>(consumer_gate)];
                          for (int bit = 0; bit < 2; ++bit) {
                            const int variable = consumer_ops[static_cast<std::size_t>(bit)];
                            clause.push_back(truth_code[static_cast<std::size_t>(op_c)]
                                                        [static_cast<std::size_t>(bit)]
                                                 ? -variable : variable);
                          }
                        } else {
                          add_operator_mismatch(clause, consumer_gate, op_c);
                        }
                        add_clause(std::move(clause));
                      }
                    }
                  }
                }
              }
            }
          }
        }
      }
    }
  }

  bool op_value(int op, bool a, bool b) const {
    return synsat::op_value(op, a, b);
  }

  void add_row(int row) {
    if (row_active_[row]) return;
    row_active_[row] = 1;
    row_order_.push_back(row);
    auto& values = row_values_;
    auto& arguments = row_arguments_;
    values.resize(static_cast<std::size_t>(budget_));
    if (options_.factored_mux) arguments.resize(static_cast<std::size_t>(budget_));
    if (options_.preallocate_simulation_variables) {
      int next = row_first_variable_[row];
      for (int& variable : values) {
        variable = next++;
        solver_.set_variable_active(variable, true);
      }
      if (options_.factored_mux) {
        for (auto& args : arguments)
          for (int& variable : args) {
            variable = next++;
            solver_.set_variable_active(variable, true);
          }
      }
    } else {
      for (int gate = 0; gate < budget_; ++gate)
        values[static_cast<std::size_t>(gate)] =
            new_variable({VarRole::TruthValue, gate, row});
      if (options_.factored_mux) {
        for (int gate = 0; gate < budget_; ++gate)
          for (int side = 0; side < 2; ++side)
            arguments[static_cast<std::size_t>(gate)][static_cast<std::size_t>(side)] =
                new_variable({VarRole::GateArgument, gate, row});
      }
    }
    if (options_.factored_mux) {
      add_factored_row(row, values, arguments);
      finish_row();
      return;
    }

    // One reused buffer: add_clause(const&) hands it to the solver (and copies
    // it only when the CNF is kept), instead of 2-3 fresh vectors per clause.
    std::vector<int> condition;
    condition.reserve(5);
    for (int gate = 0; gate < budget_; ++gate) {
      const auto& pairs = pairs_[static_cast<std::size_t>(gate)];
      const auto& ops = operations_[static_cast<std::size_t>(gate)];
      const int output = values[static_cast<std::size_t>(gate)];
      for (const PairSelector& pair : pairs) {
        // Primary inputs have a fixed value on this row. Enumerate only
        // feasible combinations, in the same order as the full truth table.
        const bool fixed_a = pair.first < n_, fixed_b = pair.second < n_;
        const int first_a = fixed_a ? (row >> pair.first) & 1 : 0;
        const int first_b = fixed_b ? (row >> pair.second) & 1 : 0;
        const int last_a = fixed_a ? first_a : 1;
        const int last_b = fixed_b ? first_b : 1;
        const int wire_a = fixed_a ? 0 : values[static_cast<std::size_t>(pair.first - n_)];
        const int wire_b = fixed_b ? 0 : values[static_cast<std::size_t>(pair.second - n_)];
        for (int a = first_a; a <= last_a; ++a) {
          for (int b = first_b; b <= last_b; ++b) {
            condition.clear();
            condition.push_back(-pair.variable);
            if (!fixed_a) condition.push_back(a ? -wire_a : wire_a);
            if (!fixed_b) condition.push_back(b ? -wire_b : wire_b);

            if (a == 0 && b == 0) {
              condition.push_back(-output);
              add_clause(condition);
              continue;
            }

            if (truth_table_operators_) {
              const int value = ops[static_cast<std::size_t>((a | (b << 1)) - 1)];
              condition.push_back(-value);
              condition.push_back(output);
              add_clause(condition);
              condition[condition.size() - 2] = value;
              condition.back() = -output;
              add_clause(condition);
              continue;
            }

            const std::size_t prefix = condition.size();
            for (int op = 0; op < 4; ++op) {
              condition.resize(prefix);
              condition.push_back(-ops[static_cast<std::size_t>(op)]);
              condition.push_back(op_value(op, a != 0, b != 0) ? output : -output);
              add_clause(condition);
            }
          }
        }
      }
    }

    // The output inverter is free. Encode output(row) XOR inverter = target(row).
    const int output = values.back();
    const bool target = truth_[static_cast<std::size_t>(row)] != 0;
    if (inverter_ == 0) {
      const bool normalized_target = target != fixed_output_phase_;
      add_clause({normalized_target ? output : -output});
    } else {
      if (target) {
        add_clause({output, inverter_});
        add_clause({-output, -inverter_});
      } else {
        add_clause({-output, inverter_});
        add_clause({output, -inverter_});
      }
    }
    finish_row();
  }

  void finish_row() {
    flush_clauses();
    cegar_clause_offsets_.push_back(clause_count_);
    cegar_round_variables_.push_back(solver_.variable_count());
  }

  void add_factored_row(int row, const std::vector<int>& values,
                        const std::vector<std::array<int, 2>>& arguments) {
    std::vector<int> pattern;  // reused for every operator clause in the row
    pattern.reserve(4);
    for (int gate = 0; gate < budget_; ++gate) {
      const int lhs = arguments[static_cast<std::size_t>(gate)][0];
      const int rhs = arguments[static_cast<std::size_t>(gate)][1];
      const auto& pairs = pairs_[static_cast<std::size_t>(gate)];
      for (const PairSelector& pair : pairs) {
        const std::array<std::pair<int, int>, 2> inputs{{
            {pair.first, lhs}, {pair.second, rhs}}};
        for (const auto& input : inputs) {
          const int source = input.first;
          const int argument = input.second;
          if (source < n_) {
            const bool bit = ((row >> source) & 1) != 0;
            add_clause({-pair.variable, bit ? argument : -argument});
          } else {
            const int signal = values[static_cast<std::size_t>(source - n_)];
            add_clause({-pair.variable, -signal, argument});
            add_clause({-pair.variable, signal, -argument});
          }
        }
      }

      const int output = values[static_cast<std::size_t>(gate)];
      const auto& ops = operations_[static_cast<std::size_t>(gate)];
      for (int a = 0; a <= 1; ++a) {
        for (int b = 0; b <= 1; ++b) {
          pattern.assign({a ? -lhs : lhs, b ? -rhs : rhs});
          if (a == 0 && b == 0) {
            pattern.push_back(-output);
            add_clause(pattern);
            continue;
          }
          if (truth_table_operators_) {
            const int value = ops[static_cast<std::size_t>((a | (b << 1)) - 1)];
            pattern.push_back(-value);
            pattern.push_back(output);
            add_clause(pattern);
            pattern[pattern.size() - 2] = value;
            pattern.back() = -output;
            add_clause(pattern);
          } else {
            for (int op = 0; op < 4; ++op) {
              pattern.resize(2);
              pattern.push_back(-ops[static_cast<std::size_t>(op)]);
              pattern.push_back(op_value(op, a != 0, b != 0) ? output : -output);
              add_clause(pattern);
            }
          }
        }
      }
    }

    const int output = values.back();
    const bool target = truth_[static_cast<std::size_t>(row)] != 0;
    if (inverter_ == 0) {
      const bool normalized_target = target != fixed_output_phase_;
      add_clause({normalized_target ? output : -output});
    } else if (target) {
      add_clause({output, inverter_});
      add_clause({-output, -inverter_});
    } else {
      add_clause({-output, inverter_});
      add_clause({output, -inverter_});
    }
  }

  void decode_model(std::vector<AigGate>& gates, int& output_node,
                    bool& output_inverted) const {
    const std::vector<int>& model = solver_.model();
    auto is_true = [&model](int variable) {
      if (variable <= 0 || static_cast<std::size_t>(variable) > model.size()) {
        throw std::logic_error("model omits an SSV selector");
      }
      return model[static_cast<std::size_t>(variable - 1)] > 0;
    };

    gates.clear();
    gates.reserve(static_cast<std::size_t>(budget_));
    for (int gate = 0; gate < budget_; ++gate) {
      const PairSelector* selected_pair = nullptr;
      for (const PairSelector& pair : pairs_[static_cast<std::size_t>(gate)]) {
        if (is_true(pair.variable)) {
          if (selected_pair) throw std::logic_error("multiple fanin pairs selected");
          selected_pair = &pair;
        }
      }
      int selected_op = -1;
      const auto& ops = operations_[static_cast<std::size_t>(gate)];
      if (truth_table_operators_) {
        selected_op = static_cast<int>(is_true(ops[0])) +
                      2 * static_cast<int>(is_true(ops[1]));
      } else {
        for (int op = 0; op < 4; ++op) {
          if (is_true(ops[static_cast<std::size_t>(op)])) {
            if (selected_op >= 0) throw std::logic_error("multiple operators selected");
            selected_op = op;
          }
        }
      }
      if (!selected_pair || selected_op < 0) {
        throw std::logic_error("model violates the exactly-one SSV constraints");
      }
      gates.push_back({gate_truth_table(selected_op), selected_pair->first,
                       selected_pair->second});
    }
    output_node = n_ + budget_ - 1;
    output_inverted = inverter_ == 0 ? fixed_output_phase_ : is_true(inverter_);
  }

  int n_;
  int budget_;
  const std::vector<std::uint8_t>& truth_;
  const std::vector<std::uint8_t>& care_;
  const AigOptions& options_;
  // Auto (-1) uses the truth-table operator encoding except on the monotone
  // basis, whose operator restriction needs the one-hot encoding.
  const bool truth_table_operators_ =
      options_.truth_table_operators > 0 ||
      (options_.truth_table_operators < 0 && !options_.monotone);
  const std::vector<int>& topology_fence_;
  std::mt19937_64 rng_;
  Solver solver_;
  int next_variable_ = 0;
  int inverter_ = 0;
  bool fixed_output_phase_ = false;
  int cegar_iterations_ = 0;
  std::vector<std::vector<PairSelector>> pairs_;
  int first_gate_choices_excluded_ = 0;
  double first_gate_bounds_seconds_ = 0.0;
  std::vector<int> assumptions_;  // cube restriction; empty outside the cube split
  // One-hot selectors, or three truth bits in row order (last slot unused).
  std::vector<std::array<int, 4>> operations_;
  std::vector<int> gate_levels_;
  std::vector<int> node_levels_;
  std::vector<std::uint8_t> row_active_;
  std::vector<std::uint8_t> nearest_, row_features_;
  PackedAig simulation_;
  std::vector<std::uint64_t> care_words_, truth_words_;
  std::vector<int> failing_rows_, selected_rows_;
  std::vector<std::uint8_t> replay_selected_;
  std::vector<int> eligible_rows_, available_rows_;
  std::vector<int> row_order_;
  std::vector<int> counterexample_rows_;
  std::vector<int> replay_rows_;
  std::size_t replay_position_ = 0;
  std::vector<int> row_first_variable_, row_values_;
  std::vector<std::array<int, 2>> row_arguments_;
  std::vector<std::size_t> cegar_clause_offsets_;
  std::vector<int> cegar_round_variables_;
  int base_clause_count_ = 0;
  int base_variable_count_ = 0;
  bool structure_only_ = false;
  bool defer_certificate_ = false;
  bool native_cardinality_used_ = false;
  // Clauses handed to the solver; clauses_ holds them only when keep_clauses_.
  std::size_t clause_count_ = 0;
  const bool keep_clauses_ =
      options_.produce_proof || options_.lrup_proof || options_.trace_cegar_cnf;
  std::vector<std::vector<int>> clauses_;
  std::vector<std::vector<int>> pending_clauses_;
};

// Encodings that a caller may need to stop mid-solve (the topology-fence
// workers). stop_all() is sticky: an encoding registered afterwards is
// interrupted at once, and an interrupted run() returns UNKNOWN.
class LiveEncodings {
public:
  void add(SsvAigEncoding* encoding) {
    std::lock_guard<std::mutex> lock(mutex_);
    live_.push_back(encoding);
    if (stop_) encoding->interrupt();
  }
  void remove(SsvAigEncoding* encoding) {
    std::lock_guard<std::mutex> lock(mutex_);
    live_.erase(std::find(live_.begin(), live_.end(), encoding));
  }
  void stop_all() {
    std::lock_guard<std::mutex> lock(mutex_);
    stop_ = true;
    for (SsvAigEncoding* encoding : live_) encoding->interrupt();
  }

private:
  std::mutex mutex_;
  std::vector<SsvAigEncoding*> live_;
  bool stop_ = false;
};

bool matches_zero_gate(int n, const std::vector<std::uint8_t>& truth,
                       const std::vector<std::uint8_t>& care,
                       bool constant, int constant_value, int node, bool inv) {
  for (std::size_t row = 0; row < care.size(); ++row) {
    if (!care[row]) continue;
    bool output = constant ? (constant_value != 0)
                           : (((row >> node) & 1U) != 0) != inv;
    if (output != (truth[row] != 0)) return false;
  }
  (void)n;
  return true;
}

void verify_portfolio_refutation(AigBudgetResult& result, bool use_lrup) {
  const auto begin = std::chrono::steady_clock::now();
  if (use_lrup) {
    StringReadBuffer buffer(result.lrup);
    std::istream proof(&buffer);
    const auto check = check_lrup(result.cnf, proof);
    if (!check.ok || !check.refuted)
      throw std::runtime_error("portfolio LRUP proof failed at line " +
                               std::to_string(check.failed_line) + ": " + check.message);
  } else {
    const auto check = check_drup(result.cnf, result.drup);
    if (!check.ok || !check.refuted)
      throw std::runtime_error("portfolio DRUP proof failed at lemma " +
                               std::to_string(check.failed_lemma) + ": " + check.message);
  }
  result.worker_certificates_checked = 1;
  result.proof_check_seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
}

// Explicit worker counts are clamped to the hardware thread count (64 when
// hardware_concurrency() reports 0), mirroring the automatic cube policy's
// hardware cap in solve_budget_internal. Counts already under the cap are
// unchanged.
int clamped_worker_count(int requested) {
  const unsigned hardware = std::thread::hardware_concurrency();
  const int cap = hardware == 0
      ? 64
      : static_cast<int>(std::min<unsigned>(
            hardware, static_cast<unsigned>(std::numeric_limits<int>::max())));
  return std::max(1, std::min(requested, cap));
}

// Seed portfolio for one budget. Every worker runs the complete, sound search
// with its own CEGAR row seed, so whichever worker first returns SAT or UNSAT
// gives a valid verdict; the others are interrupted. Worker 0 keeps the base
// seed. The returned stats are the sum over all workers (total work).
AigBudgetResult solve_budget_portfolio(
    int n, const std::vector<std::uint8_t>& truth,
    const std::vector<std::uint8_t>& care, int budget,
    const AigOptions& options, const std::vector<int>& seed_rows) {
  const int workers = clamped_worker_count(options.portfolio_workers);
  std::mutex mutex;
  bool stop = false;
  int winner = -1;
  std::exception_ptr error;
  std::vector<SsvAigEncoding*> live;
  // SsvAigEncoding may keep references to its constructor arguments, so the
  // fence must outlive every worker (a temporary {} dangles).
  const std::vector<int> no_fence;
  std::vector<AigBudgetResult> results(static_cast<std::size_t>(workers));
  const auto stop_all = [&]() {  // caller holds mutex
    stop = true;
    for (SsvAigEncoding* encoding : live) encoding->interrupt();
  };
  const auto restart_for_worker = [](RestartPolicy baseline, int worker) {
    constexpr RestartPolicy policies[] = {
        RestartPolicy::Geometric, RestartPolicy::Luby, RestartPolicy::DynamicLbd};
    int baseline_index = 0;
    while (baseline_index < 3 && policies[baseline_index] != baseline) ++baseline_index;
    if (baseline_index == 3) return baseline;
    return policies[(baseline_index + worker) % 3];
  };
  std::vector<std::thread> threads;
  threads.reserve(static_cast<std::size_t>(workers));
  const auto run_worker = [&](int worker) {
      try {
        AigOptions own = options;
        own.portfolio_workers = 1;
        own.seed = options.seed + 0x9E3779B97F4A7C15ULL * static_cast<std::uint64_t>(worker);
        if (own.diversify_portfolio_restarts)
          own.restart_policy = restart_for_worker(options.restart_policy, worker);
        SsvAigEncoding encoding(n, budget, truth, care, own, no_fence);
        struct Registration {
          std::mutex& mutex; std::vector<SsvAigEncoding*>& live; SsvAigEncoding* self;
          ~Registration() {
            std::lock_guard<std::mutex> lock(mutex);
            live.erase(std::find(live.begin(), live.end(), self));
          }
        };
        {
          std::lock_guard<std::mutex> lock(mutex);
          live.push_back(&encoding);
          if (stop) encoding.interrupt();
        }
        Registration registration{mutex, live, &encoding};
        AigBudgetResult result = encoding.run(seed_rows);
        // Claim the verdict and stop the other workers before checking the
        // proof, so they do not keep searching during the check. Only the
        // winner's result is returned, so only the winner is checked.
        bool won = false;
        {
          std::lock_guard<std::mutex> lock(mutex);
          if (result.status != AigStatus::Unknown && winner < 0) {
            winner = worker;
            won = true;
            stop_all();
          }
        }
        if (won && own.verify_worker_proofs && result.status == AigStatus::Unsat)
          verify_portfolio_refutation(result, own.lrup_proof);
        std::lock_guard<std::mutex> lock(mutex);
        results[static_cast<std::size_t>(worker)] = std::move(result);
      } catch (...) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!error) error = std::current_exception();
        stop_all();
      }
  };
  try {
    for (int worker = 0; worker < workers; ++worker)
      threads.emplace_back(run_worker, worker);
  } catch (...) {
    {
      std::lock_guard<std::mutex> lock(mutex);
      stop_all();
    }
    for (std::thread& thread : threads) thread.join();
    throw;
  }
  for (std::thread& thread : threads) thread.join();
  if (error) std::rethrow_exception(error);
  AigBudgetResult out = std::move(results[static_cast<std::size_t>(winner >= 0 ? winner : 0)]);
  for (int worker = 0; worker < workers; ++worker)
    if (worker != (winner >= 0 ? winner : 0))
      out.stats.add_stats(results[static_cast<std::size_t>(worker)].stats);
  return out;
}

// Automatic cube-worker policy: six generally; the measured hard-NPN4 screen
// selected 16 workers from budget 8 onward. Keep its narrow evidence scope
// in mind before generalizing these counts.
constexpr int kAutoCubeWorkers = 6;
constexpr int kAutoHardNpn4CubeWorkers = 16;
constexpr int kAutoHardNpn4Budget = 8;
// Cube runs from this budget on take the hard-budget defaults (see
// AigOptions::cube_hard_defaults).
constexpr int kHardCubeBudget = 9;
// With LRUP the split is the certified cube-LRUP package. On the 12 hardest
// NPN4 refutations (2026-12-04) it gave 2.69x / 3.45x / 3.42x / 3.18x over one
// solver at 4 / 8 / 16 / 22 workers, and 9.6x at 8 workers on SAT budgets.
// Without splitting, past 8 workers the wall time was the single hardest cube
// (the tail after the queue empties was 34-54% of wall at 8 workers): those
// cubes are handed out first, and warm idle workers racing them won 0 of 40
// races. Adaptive splitting (cube_splitting) removes that tail: on 167e:8,
// 1796:8 and 1669:9 (median of 2) it gave 1.53x at 16 workers and 0.90-1.33x
// at 8, and SAT budgets did not slow down (2026-12-04).
constexpr int kAutoLrupCubeWorkers = 8;
constexpr long long kMaxCubes = static_cast<long long>(kMaxCertificateCubes);

// `seen` mirrors `into`. It runs under the cube driver's shared mutex, where
// a linear scan per row made every finished cube O(rows^2) for all workers.
// Appends "literal " without the temporary std::to_string makes.
void append_literal(std::string& text, int literal) {
  char digits[16];
  const auto end = std::to_chars(digits, digits + sizeof(digits), literal).ptr;
  text.append(digits, end);
  text.push_back(' ');
}

void append_unique(std::vector<int>& into, std::unordered_set<int>& seen,
                   const std::vector<int>& rows) {
  for (int row : rows)
    if (seen.insert(row).second) into.push_back(row);
}

// Joins the parts into one CNF and one DRUP proof of its refutation.
// Each CEGAR row has a private block of variables with fixed meanings within
// that row. Rename blocks to share identical rows across workers. The merged
// CNF is a subset of the full encoding up to renaming. After the parts' lemmas, the
// cube lemmas are folded one gate at a time: assuming selectors for gates
// 1..d-1, every lemma (-s0 v -s1 v ...) propagates -s0 for each selector of
// gate 0, and that gate's at-least-one clause conflicts, so the shorter clause
// is RUP. The last fold is the empty clause.
void assemble_cube_certificate(std::vector<CubeCertificatePart>& parts,
                               const std::vector<std::vector<int>>& selectors,
                               AigBudgetResult& out) {
  if (parts.empty()) throw std::logic_error("cube certificate: no parts");
  const CubeCertificatePart& first = parts.front();
  const int base_variables = first.base_variables;
  for (const auto& part : parts) {
    if (part.base_clauses != first.base_clauses || part.base_variables != base_variables ||
        static_cast<int>(part.cnf.size()) < part.base_clauses ||
        !std::equal(first.cnf.begin(), first.cnf.begin() + first.base_clauses, part.cnf.begin()))
      throw std::logic_error("cube certificate: threads built different base encodings");
  }
  out.cnf.assign(first.cnf.begin(), first.cnf.begin() + first.base_clauses);
  struct JoinedRow {
    int first_variable;
    int variable_count;
    std::size_t first_clause;
    std::size_t clause_count;
  };
  std::unordered_map<int, JoinedRow> rows;
  std::string proof;
  int max_variable = base_variables;
  for (auto& part : parts) {
    if (part.rows.size() != part.clause_ends.size() ||
        part.rows.size() != part.variable_ends.size())
      throw std::logic_error("cube certificate: missing simulation row metadata");
    std::vector<int> rename_row_variable;
    const auto rename = [&](int literal) {
      const int variable = std::abs(literal);
      if (variable <= base_variables) return literal;
      const auto offset = static_cast<std::size_t>(variable - base_variables - 1);
      if (offset >= rename_row_variable.size())
        throw std::logic_error("cube certificate: unknown simulation variable");
      const int renamed = rename_row_variable[offset];
      return literal > 0 ? renamed : -renamed;
    };
    int first_variable = base_variables + 1;
    std::size_t first_clause = static_cast<std::size_t>(part.base_clauses);
    for (std::size_t row = 0; row < part.rows.size(); ++row) {
      const int end_variable = part.variable_ends[row] + 1;
      const auto end_clause = part.clause_ends[row];
      if (end_variable < first_variable || end_clause < first_clause ||
          end_clause > part.cnf.size())
        throw std::logic_error("cube certificate: invalid simulation row boundaries");
      const int variable_count = end_variable - first_variable;
      const auto clause_count = end_clause - first_clause;
      const auto [entry, inserted] = rows.try_emplace(
          part.rows[row], JoinedRow{max_variable + 1, variable_count, out.cnf.size(), clause_count});
      const JoinedRow& joined = entry->second;
      if (joined.variable_count != variable_count || joined.clause_count != clause_count)
        throw std::logic_error("cube certificate: threads built different simulation rows");
      if (inserted) max_variable += variable_count;
      for (int j = 0; j < variable_count; ++j)
        rename_row_variable.push_back(joined.first_variable + j);
      for (std::size_t c = first_clause; c < end_clause; ++c) {
        auto& clause = part.cnf[c];
        for (int& literal : clause) literal = rename(literal);
        if (inserted) out.cnf.push_back(std::move(clause));
        else if (clause != out.cnf[joined.first_clause + c - first_clause])
          throw std::logic_error("cube certificate: threads built different simulation clauses");
      }
      first_variable = end_variable;
      first_clause = end_clause;
    }
    if (first_clause != part.cnf.size())
      throw std::logic_error("cube certificate: clauses outside the simulation rows");
    for (const auto& step : part.proof) {
      if (step.deletion) proof += "d ";
      for (int literal : step.literals) append_literal(proof, rename(literal));
      proof += "0\n";
    }
    part.cnf.clear();
    part.proof.clear();
  }
  const int depth = static_cast<int>(selectors.size());
  for (int level = 1; level <= depth; ++level) {
    // Every combination of selectors for gates level..depth-1.
    std::vector<std::size_t> digit(static_cast<std::size_t>(depth), 0);
    while (true) {
      for (int g = level; g < depth; ++g)
        append_literal(proof, -selectors[static_cast<std::size_t>(g)]
                                        [digit[static_cast<std::size_t>(g)]]);
      proof += "0\n";
      int g = level;
      while (g < depth && ++digit[static_cast<std::size_t>(g)] ==
                              selectors[static_cast<std::size_t>(g)].size()) {
        digit[static_cast<std::size_t>(g)] = 0;
        ++g;
      }
      if (g >= depth) break;
    }
  }
  out.drup = std::move(proof);
  out.variables = max_variable;
  out.clauses = static_cast<int>(out.cnf.size());
}

// Cube split for one budget: one cube per fanin pair of the last gate, taken
// from a shared queue by cube_workers threads. SAT in any cube is a witness
// for the budget (the cube only adds an assumption); UNSAT needs every cube
// UNSAT, which is complete because the last gate selects at least one pair.
// Any UNKNOWN cube (conflict budget) leaves the budget UNKNOWN.
AigBudgetResult solve_budget_cubes(
    int n, const std::vector<std::uint8_t>& truth,
    const std::vector<std::uint8_t>& care, int budget,
    const AigOptions& requested, const std::vector<int>& seed_rows) {
  const std::vector<int> no_fence;  // outlives every encoding (held by reference)
  AigOptions options = requested;
  // Hard-budget defaults (budget >= kHardCubeBudget, every option still at
  // its basic value): split 3 levels deep after 10x the mean cube, core
  // skipping and clause sharing. On six n=5 refutations at k=9-10 (17-131 s,
  // 16 threads, LRUP, two rounds) this was 0.94x base (geometric mean), 0.88x
  // on the slowest-but-one; easier budgets keep the basic split.
  if (options.cube_hard_defaults && budget >= kHardCubeBudget &&
      options.cube_split_levels == 1 && options.cube_split_factor == 0.0 &&
      !options.cube_core_skip && !options.cube_share) {
    options.cube_split_levels = 3;
    options.cube_split_factor = 10.0;
    options.cube_core_skip = true;
    options.cube_share = true;
  }
  AigOptions own = options;
  own.cube_workers = 0;
  own.portfolio_workers = 1;
  own.lrup_retain_steps = false;  // parts come from take_lrup_certificate
  // own.cube_workers = 0 below keeps every per-cube encoding on the plain path.
  // Lower the depth until the cube product fits kMaxCubes (depth-2 products
  // reach ~10^5 at 16 inputs); depth 1 always fits for supported sizes.
  int depth = std::max(1, options.cube_depth);
  long long count = 0;
  AigBudgetResult merged;  // stats and rows over all finished cubes
  merged.budget = budget;
  std::unordered_set<int> merged_cegar_rows_seen, merged_counterexample_rows_seen;
  std::vector<std::vector<int>> selectors;
  std::vector<int> group_sizes;
  CubeLrupCertificate lrup_certificate;
  // Adaptive splitting (with CEGAR reuse; not for DRUP certificates): a cube
  // of depth t (fixing the last t gates) splits into the depth-(t + 1) cubes
  // under it, down to max_depth. A worker looking for work first takes a
  // queued sub-cube; otherwise it splits the longest-running cube once that
  // has run cube_split_factor times the mean finished cube (so a hard cube
  // gets help while easy base cubes are still queued), or with nothing left
  // to take. Sub-cubes go ahead of the base queue, and a split cube's owner is
  // interrupted. The LRUP package has max_depth selector groups and lists each
  // refuted cube at its own depth (a cube under a refuted cube is covered
  // twice, which is harmless); its coverage fold walks that tree. The package
  // is trimmed to the deepest listed cube, and to the uniform depth-d split
  // when no sub-cube was refuted.
  bool splitting = options.cube_splitting && options.cegar && options.cube_reuse &&
                   (!options.produce_proof || options.lrup_proof);
  int max_depth = 0;
  std::vector<int> split_group_sizes;  // pair counts of the last max_depth gates
  // Core skipping: each cube selector's (group, digit), and the group sizes.
  std::unordered_map<int, std::pair<int, int>> selector_place;
  std::vector<int> place_sizes;
  std::vector<std::vector<int>> split_selectors;
  {
    // Only LRUP needs the probe's full base clause and variable counts.
    const SsvAigEncoding probe(n, budget, truth, care, own, no_fence,
                               /*structure_only=*/!options.lrup_proof);
    merged.first_gate_choices_excluded = probe.first_gate_choices_excluded();
    merged.first_gate_bounds_seconds = probe.first_gate_bounds_seconds();
    for (;; --depth) {
      count = probe.cube_count(depth, kMaxCubes);
      if (count <= kMaxCubes || depth == 1) break;
    }
    group_sizes = probe.cube_group_sizes(depth);
    max_depth = depth;
    if (splitting) {
      const auto product_limit = static_cast<long long>(kMaxCertificateProduct);
      const int deepest = std::min(budget, depth + std::max(1, options.cube_split_levels));
      while (max_depth < deepest &&
             probe.cube_count(max_depth + 1, product_limit) <= product_limit)
        ++max_depth;
    }
    if (max_depth == depth) splitting = false;
    if (splitting) split_group_sizes = probe.cube_group_sizes(max_depth);
    if (options.cube_core_skip) {
      const auto groups = probe.cube_selectors(max_depth);
      for (std::size_t group = 0; group < groups.size(); ++group)
        for (std::size_t digit = 0; digit < groups[group].size(); ++digit)
          selector_place.emplace(groups[group][digit],
                                 std::make_pair(static_cast<int>(group), static_cast<int>(digit)));
      place_sizes = probe.cube_group_sizes(max_depth);
    }
    if (options.produce_proof) selectors = probe.cube_selectors(depth);
    if (options.produce_proof && splitting) split_selectors = probe.cube_selectors(max_depth);
    if (options.lrup_proof) {
      lrup_certificate.base = probe.base_clauses();
      lrup_certificate.base_variables = probe.base_variable_count();
      lrup_certificate.selectors = splitting ? split_selectors : selectors;
    }
  }
  std::vector<CubeCertificatePart> certificate_parts;
  if (count > kMaxCubes)
    throw std::runtime_error("cube split: depth-1 cube count exceeds the limit");
  const int cubes = static_cast<int>(count);
  const int workers =
      std::max(1, std::min(clamped_worker_count(options.cube_workers), cubes));
  // Queue order: the last two gates' digits as in the cube index (last gate
  // fastest), but every deeper gate's digits faster still, so the cubes under
  // one depth-2 prefix are handed out together. A SAT prefix is then reached
  // after the same work as with depth 2, and its sub-cubes run in parallel;
  // index order would revisit every depth-2 prefix once per deeper choice.
  // (Depth 3 in index order took 4-10 s instead of 0.2 s on NPN4 SAT budgets.)
  // With cube_hard_first the order is reversed: the high digits (gates reading
  // the newest gates) hold the slowest cubes, which then start first instead
  // of forming the tail.
  const auto cube_at = [&](int position) {
    if (options.cube_hard_first) position = cubes - 1 - position;
    if (group_sizes.size() <= 2) return position;
    // Fold the deeper digits directly, avoiding scratch allocation under
    // the scheduler lock. The remaining position is the depth-two prefix.
    int suffix = 0;
    for (std::size_t group = group_sizes.size(); group-- > 2;) {
      suffix = suffix * group_sizes[group] + position % group_sizes[group];
      position /= group_sizes[group];
    }
    return position + suffix * group_sizes[0] * group_sizes[1];
  };
  std::mutex mutex;
  bool stop = false, unknown = false;
  int next_cube = 0;
  std::chrono::steady_clock::time_point queue_empty{};
  // A depth-t cube's index is the mixed-radix number of its t digits (last
  // gate fastest), so its children are index + radix[t] * child and its
  // depth-s ancestor is index % radix[s].
  std::vector<long long> radix{1};
  for (int size : split_group_sizes.empty() ? place_sizes : split_group_sizes)
    radix.push_back(radix.back() * size);
  // Base cubes by index: 0 untaken, 1 taken, 2 ruled out by another cube's core.
  std::vector<std::uint8_t> base_state(options.cube_core_skip ? static_cast<std::size_t>(cubes) : 0, 0);
  struct OpenCube {
    int depth;
    long long index;
    SsvAigEncoding* owner;
    std::chrono::steady_clock::time_point start;
    bool split;
  };
  std::vector<OpenCube> running;  // taken and unfinished (splitting only)
  std::deque<std::pair<int, long long>> split_queue;  // ahead of the base queue
  std::set<std::pair<int, long long>> refuted_splits;  // split cubes refuted anyway
  // Clause sharing: the pool of exported clauses with their encoding's serial
  // and LRUP addition. Under LRUP every encoding's part is kept, with imports
  // naming source serials until they are renumbered to part indices.
  const bool sharing = (options.cube_share || options.cube_share_live) &&
                       options.cube_share_size > 0 && options.cegar &&
                       options.cube_reuse && (!options.produce_proof || options.lrup_proof);
  const bool live_sharing = sharing && options.cube_share_live;
  constexpr std::size_t exchange_budget = 1500;
  struct PooledClause {
    std::vector<int> literals;
    int serial;
    std::uint64_t addition;
  };
  // Append-only until every worker has joined. A deque keeps addresses
  // stable so readers can import immutable clauses outside the mutex.
  std::deque<PooledClause> shared_pool;
  std::unordered_set<std::uint64_t> shared_short_seen;
  std::set<std::vector<int>> shared_seen;
  // Called with the scheduler mutex held. Clauses retain their learned
  // literal order and the source's proof addition number.
  const auto publish = [&](std::vector<Solver::ExportedClause> batch, int serial) {
    for (auto& exported : batch) {
      if (shared_pool.size() >= static_cast<std::size_t>(options.cube_share_limit)) break;
      const auto& literals = exported.literals;
      if (literals.size() == 1 || literals.size() == 2) {
        int a = literals.front(), b = 0;
        if (literals.size() == 2) {
          b = literals.back();
          if (a > b) std::swap(a, b);
        }
        const auto key = (std::uint64_t{static_cast<std::uint32_t>(a)} << 32) |
                         static_cast<std::uint32_t>(b);
        if (!shared_short_seen.insert(key).second) continue;
      } else {
        auto key = literals;
        std::sort(key.begin(), key.end());
        if (!shared_seen.insert(std::move(key)).second) continue;
      }
      shared_pool.push_back({std::move(exported.literals), serial, exported.addition});
    }
    merged.cube_shared_clauses = static_cast<int>(shared_pool.size());
  };
  int next_serial = 0;
  std::vector<int> part_serials;  // by lrup_certificate.parts index
  long long cubes_created = cubes;  // bounds the cubes a package can list
  double finished_seconds = 0.0;   // cubes that ran to completion
  int finished_cubes = 0;
  std::size_t deepest_refuted = static_cast<std::size_t>(depth);
  // Whether a refuted split cube covers this one (its queued sub-cubes need no solve).
  const auto covered = [&](int cube_depth, long long index) {
    for (int ancestor = depth; ancestor < cube_depth; ++ancestor)
      if (refuted_splits.count({ancestor, index % radix[static_cast<std::size_t>(ancestor)]}))
        return true;
    return false;
  };
  const auto find_open = [&](int cube_depth, long long index) {
    return std::find_if(running.begin(), running.end(), [&](const OpenCube& open) {
      return open.depth == cube_depth && open.index == index;
    });
  };
  std::exception_ptr error;
  std::vector<SsvAigEncoding*> live;
  AigBudgetResult winner;
  bool have_winner = false;
  const auto stop_all = [&]() {  // caller holds mutex
    stop = true;
    for (SsvAigEncoding* encoding : live) encoding->interrupt();
  };
  // With CEGAR, a thread keeps one encoding across its cubes: learned clauses
  // and added rows are consequences of the uncubed formula, so they stay valid
  // when only the assumption changes, and run() skips rows already present.
  // Without CEGAR run() would re-add every row, so each cube gets a fresh encoding.
  const bool reuse = options.cegar && options.cube_reuse;
  struct Registration {
    std::mutex& mutex; std::vector<SsvAigEncoding*>& live; SsvAigEncoding* self;
    Registration(std::mutex& mutex, std::vector<SsvAigEncoding*>& live,
                 SsvAigEncoding* self) noexcept : mutex(mutex), live(live), self(self) {}
    ~Registration() {
      std::lock_guard<std::mutex> lock(mutex);
      live.erase(std::find(live.begin(), live.end(), self));
    }
  };
  std::vector<std::thread> threads;
  threads.reserve(static_cast<std::size_t>(workers));
  const auto run_worker = [&]() {
      try {
        std::unique_ptr<SsvAigEncoding> encoding;
        std::optional<Registration> registration;
        // Solver stats are cumulative per encoding: merge the last snapshot
        // once, when the encoding is retired.
        Stats latest{};
        // Refuted cubes and, while splitting, their depths (d or d + 1).
        std::vector<std::size_t> required_cubes, required_depths;
        double own_check_seconds = 0.0;
        // Sharing: this encoding's serial, pool position and imports.
        int serial = -1;
        std::size_t pool_cursor = 0;
        std::vector<const PooledClause*> incoming;
        std::vector<CubeLrupImport> imports;
        int share_lbd = 2;
        const int share_width = live_sharing ? std::max(8, options.cube_share_size)
                                             : options.cube_share_size;
        std::chrono::steady_clock::time_point last_exchange{};
        const auto collect_incoming = [&] {
          incoming.clear();
          std::size_t literals = 0;
          for (; pool_cursor < shared_pool.size(); ++pool_cursor) {
            const auto& entry = shared_pool[pool_cursor];
            if (entry.serial == serial) continue;
            if (live_sharing && !incoming.empty() &&
                literals + entry.literals.size() > exchange_budget) break;
            incoming.push_back(&entry);
            literals += entry.literals.size();
          }
        };
        const auto import_incoming = [&] {
          for (const auto* clause : incoming) {
            const std::uint64_t addition = encoding->import_clause(clause->literals);
            if (own.lrup_proof && addition != 0)
              imports.push_back({addition, static_cast<std::size_t>(clause->serial),
                                 clause->addition});
          }
          incoming.clear();
        };
        const auto exchange_during_search = [&] {
          const auto now = std::chrono::steady_clock::now();
          if (now - last_exchange < std::chrono::milliseconds(100)) return false;
          last_exchange = now;
          auto batch = encoding->take_exported_clauses();
          std::size_t literals = 0;
          for (const auto& entry : batch) literals += entry.literals.size();
          if (literals * 4 < exchange_budget * 3 && share_lbd < share_width) ++share_lbd;
          if (literals * 100 > exchange_budget * 98 && share_lbd > 2) --share_lbd;
          encoding->set_clause_export_window(share_lbd, exchange_budget);
          std::lock_guard<std::mutex> lock(mutex);
          if (stop) return false;
          publish(std::move(batch), serial);
          collect_incoming();
          return !incoming.empty();
        };
        const auto retire = [&]() {
          if (!encoding) return;
          CubeCertificatePart part;
          CubeLrupPart lrup_part;
          const bool needs_check = !required_cubes.empty();
          // With sharing, other parts may import this one's clauses.
          const bool keep_lrup = own.lrup_proof && (needs_check || sharing);
          const auto check_begin = needs_check ? std::chrono::steady_clock::now()
                                               : std::chrono::steady_clock::time_point{};
          if (keep_lrup) {
            // lrup_certificate.base and .selectors are fixed before any worker starts.
            lrup_part = encoding->take_lrup_certificate(lrup_certificate.base,
                                                        std::move(required_cubes),
                                                        std::move(required_depths));
            lrup_part.imports = std::move(imports);
            if (needs_check) {
              const auto check = check_cube_lrup_part(lrup_certificate, lrup_part);
              if (!check.ok)
                throw std::runtime_error("cube worker LRUP proof failed at step " +
                                         std::to_string(check.failed_line) + ": " +
                                         check.message);
            }
          } else if (own.produce_proof && !own.lrup_proof) {
            part = encoding->take_certificate();
            if (needs_check) {
              const auto required = cube_exclusions(selectors, required_cubes);
              const auto check = check_drup_steps(part.cnf, part.proof, required);
              if (!check.ok)
                throw std::runtime_error("cube worker DRUP proof failed at lemma " +
                                         std::to_string(check.failed_lemma) + ": " + check.message);
            }
          }
          required_cubes.clear();
          required_depths.clear();
          imports.clear();
          double elapsed = 0.0;
          if (needs_check) {
            elapsed = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - check_begin).count();
            own_check_seconds += elapsed;
          }
          std::lock_guard<std::mutex> lock(mutex);
          merged.stats.add_stats(latest);
          latest = Stats{};
          if (needs_check) {
            ++merged.worker_certificates_checked;
            merged.worker_check_sum_seconds += elapsed;
            merged.worker_check_max_seconds = std::max(merged.worker_check_max_seconds, own_check_seconds);
          }
          if (keep_lrup) {
            lrup_certificate.parts.push_back(std::move(lrup_part));
            part_serials.push_back(serial);
          }
          else if (own.produce_proof && !own.lrup_proof)
            certificate_parts.push_back(std::move(part));
        };
        const auto ensure_encoding = [&]() {
          if (encoding && reuse) return;
          retire();
          registration.reset();
          encoding = std::make_unique<SsvAigEncoding>(n, budget, truth, care, own, no_fence);
          if (own.produce_proof) encoding->defer_certificate();
          if (sharing) encoding->enable_clause_export(share_width);
          if (live_sharing) {
            encoding->set_clause_export_window(share_lbd, exchange_budget);
            encoding->set_clause_exchange(exchange_during_search, import_incoming);
          }
          pool_cursor = 0;
          std::lock_guard<std::mutex> lock(mutex);
          serial = next_serial++;
          if (live_sharing)
            encoding->set_variable_reorder((serial % 2) == 0 ? VariableReorder::RootUnits
                                                             : VariableReorder::Trail);
          merged.first_gate_bounds_seconds += encoding->first_gate_bounds_seconds();
          live.push_back(encoding.get());
          if (stop) encoding->interrupt();
          registration.emplace(mutex, live, encoding.get());
        };
        // Solves one cube; merges its statistics under the lock the caller
        // then keeps for the status decision.
        const auto run_cube = [&](int solve_depth, long long index, double& seconds) {
          encoding->restrict_to_cube(solve_depth, index);
          const auto cube_begin = std::chrono::steady_clock::now();
          AigBudgetResult result = encoding->run(seed_rows, /*cube_worker=*/true);
          seconds = std::chrono::duration<double>(
              std::chrono::steady_clock::now() - cube_begin).count();
          // Debugging: SYNSAT_DUMP_CUBES=DIR[;SECONDS] writes every UNSAT cube
          // that took at least SECONDS (default 5) as DIR/cube-D-INDEX.cnf.
          static const std::string dump = environment_string("SYNSAT_DUMP_CUBES");
          if (!dump.empty() && result.status == AigStatus::Unsat) {
            std::string spec = dump;
            double at_least = 5.0;
            if (const auto semi = spec.find(';'); semi != std::string::npos) {
              try {
                at_least = std::stod(spec.substr(semi + 1));
              } catch (const std::exception&) {
                at_least = 5.0;  // a malformed suffix keeps the default threshold
              }
              spec.resize(semi);
            }
            if (seconds >= at_least) {
              std::ofstream file(spec + "/cube-" + std::to_string(solve_depth) + "-" +
                                 std::to_string(index) + ".cnf");
              if (file) encoding->write_cube_dimacs(file);
            }
          }
          latest = result.stats;
          return result;
        };
        const auto merge_cube = [&](const AigBudgetResult& result, double seconds) {
          ++merged.cubes_solved;
          merged.cube_solve_sum_seconds += seconds;
          merged.cube_solve_max_seconds = std::max(merged.cube_solve_max_seconds, seconds);
          merged.rows_added = std::max(merged.rows_added, result.rows_added);
          merged.rows_reused = std::max(merged.rows_reused, result.rows_reused);
          merged.variables = std::max(merged.variables, result.variables);
          merged.clauses = std::max(merged.clauses, result.clauses);
          merged.symmetric_input_order_applied = result.symmetric_input_order_applied;
          merged.signed_symmetry_order_applied = result.signed_symmetry_order_applied;
          merged.symmetry_options_proved_compatible =
              result.symmetry_options_proved_compatible;
          append_unique(merged.cegar_rows, merged_cegar_rows_seen, result.cegar_rows);
          append_unique(merged.counterexample_rows, merged_counterexample_rows_seen,
                        result.counterexample_rows);
        };
        const bool record_cubes = own.verify_worker_proofs || own.lrup_proof;
        // Caller holds the mutex. Interrupts the owner; the sub-cubes go to
        // the split queue, ahead of the base cubes.
        const auto split_cube = [&](OpenCube& cube) {
          cube.split = true;
          ++merged.cube_splits;
          if (cube.owner) cube.owner->interrupt();
          const long long children = split_group_sizes[static_cast<std::size_t>(cube.depth)];
          cubes_created += children;
          for (long long child = 0; child < children; ++child)
            split_queue.emplace_back(cube.depth + 1,
                                     cube.index + radix[static_cast<std::size_t>(cube.depth)] * child);
        };
        // The longest-running cube that may still be split, or null.
        const auto split_candidate = [&]() -> OpenCube* {
          OpenCube* oldest = nullptr;
          for (OpenCube& entry : running)
            if (!entry.split && entry.depth < max_depth && (!oldest || entry.start < oldest->start))
              oldest = &entry;
          if (oldest && cubes_created + split_group_sizes[static_cast<std::size_t>(oldest->depth)] >
                            kMaxCubes)
            return nullptr;
          return oldest;
        };
        // Cubes this worker must list because its last core rules them out.
        std::vector<std::pair<int, long long>> core_claims;
        LrupReference core_reference = 0;
        // Caller holds the mutex, right after this worker refuted a cube of
        // depth cube_depth. If the refutation's core fixes fewer gates, every
        // untaken base cube and queued sub-cube with those digits is refuted too.
        const auto claim_core_matches = [&](int cube_depth) {
          const auto core = encoding->last_cube_core();
          core_reference = own.lrup_proof ? encoding->last_core_reference() : 0;
          // An empty core rules out everything, but only with a proof clause to
          // weaken from; without proofs, use only nonempty cores.
          if (own.lrup_proof ? core_reference == 0 : core.empty()) return;
          std::vector<std::pair<int, int>> fixed;  // (group, digit)
          int core_depth = 0;
          for (int literal : core) {
            const auto place = selector_place.find(literal);
            if (literal <= 0 || place == selector_place.end()) return;
            fixed.push_back(place->second);
            core_depth = std::max(core_depth, place->second.first + 1);
          }
          if (static_cast<int>(fixed.size()) >= cube_depth) return;  // nothing beyond this cube
          const auto matches = [&](long long cube_index) {
            for (const auto& [group, digit] : fixed)
              if ((cube_index / radix[static_cast<std::size_t>(group)]) %
                      place_sizes[static_cast<std::size_t>(group)] != digit)
                return false;
            return true;
          };
          if (core_depth <= depth) {
            // Enumerate the base cubes with these digits (free digits as an odometer).
            std::vector<char> is_fixed(static_cast<std::size_t>(depth), 0);
            long long first = 0;
            for (const auto& [group, digit] : fixed) {
              is_fixed[static_cast<std::size_t>(group)] = 1;
              first += digit * radix[static_cast<std::size_t>(group)];
            }
            std::vector<int> digits(static_cast<std::size_t>(depth), 0);
            while (true) {
              long long cube_index = first;
              for (int group = 0; group < depth; ++group)
                cube_index += digits[static_cast<std::size_t>(group)] *
                              radix[static_cast<std::size_t>(group)];
              auto& state = base_state[static_cast<std::size_t>(cube_index)];
              if (state == 0) {
                state = 2;
                core_claims.emplace_back(depth, cube_index);
              }
              int group = 0;
              for (; group < depth; ++group) {
                if (is_fixed[static_cast<std::size_t>(group)]) continue;
                if (++digits[static_cast<std::size_t>(group)] <
                    place_sizes[static_cast<std::size_t>(group)])
                  break;
                digits[static_cast<std::size_t>(group)] = 0;
              }
              if (group == depth) break;
            }
          }
          for (auto& queued : split_queue) {
            if (queued.first >= core_depth && matches(queued.second)) {
              core_claims.push_back(queued);
              ++merged.cube_sub_exclusions;
              deepest_refuted = std::max(deepest_refuted, static_cast<std::size_t>(queued.first));
              queued.first = -1;  // tombstone: the pop loop skips it
            }
          }
          merged.cube_core_skips += static_cast<int>(core_claims.size());
        };
        while (true) {
          long long index = 0;
          int cube_depth = depth;
          bool have = false;
          {
            std::lock_guard<std::mutex> lock(mutex);
            while (!stop && !have) {
              while (!split_queue.empty()) {
                const auto [queued_depth, queued_index] = split_queue.front();
                split_queue.pop_front();
                if (queued_depth < 0 || covered(queued_depth, queued_index)) continue;
                cube_depth = queued_depth;
                index = queued_index;
                have = true;
                break;
              }
              if (have) break;
              OpenCube* const candidate = splitting ? split_candidate() : nullptr;
              const bool base_left = next_cube < cubes;
              if (candidate && base_left && options.cube_split_factor > 0.0 &&
                  finished_cubes >= workers) {
                // Help a hard cube now rather than after every easy one.
                const double threshold = std::max(
                    options.cube_split_min_seconds,
                    options.cube_split_factor * finished_seconds / finished_cubes);
                const double elapsed = std::chrono::duration<double>(
                    std::chrono::steady_clock::now() - candidate->start).count();
                if (elapsed > threshold) {
                  split_cube(*candidate);
                  continue;
                }
              }
              if (base_left) {
                index = cube_at(next_cube++);
                if (next_cube == cubes) queue_empty = std::chrono::steady_clock::now();
                if (!base_state.empty()) {
                  auto& state = base_state[static_cast<std::size_t>(index)];
                  if (state == 2) continue;  // already ruled out by a core
                  state = 1;
                }
                have = true;
                break;
              }
              // Nothing left to take: split the longest-running cube.
              if (!candidate) break;
              split_cube(*candidate);
            }
            if (have && splitting)
              running.push_back({cube_depth, index, nullptr, std::chrono::steady_clock::now(), false});
          }
          if (!have) { retire(); return; }
          ensure_encoding();
          {
            std::lock_guard<std::mutex> lock(mutex);
            if (splitting) {
              const auto entry = find_open(cube_depth, index);
              // Split before it started (its sub-cubes cover it), or covered
              // by a refuted split cube since it was queued.
              if (entry->split || covered(cube_depth, index)) {
                running.erase(entry);
                continue;
              }
              entry->owner = encoding.get();
            }
            // A worker interrupted by a split runs on; stop is checked under this lock.
            if (!stop) encoding->clear_interrupt();
            if (sharing) collect_incoming();
          }
          if (sharing) import_incoming();
          double seconds = 0.0;
          AigBudgetResult result = run_cube(cube_depth, index, seconds);
          {
            std::lock_guard<std::mutex> lock(mutex);
            merge_cube(result, seconds);
            if (sharing) publish(encoding->take_exported_clauses(), serial);
            bool split = false;
            if (splitting) {
              const auto entry = find_open(cube_depth, index);
              split = entry->split;
              running.erase(entry);
            }
            if (!split && result.status != AigStatus::Unknown) {
              finished_seconds += seconds;
              ++finished_cubes;
            }
            if (result.status == AigStatus::Sat && !have_winner) {
              winner = std::move(result);
              have_winner = true;
              stop_all();
            } else if (result.status == AigStatus::Unsat) {
              // Use the queue's cube ID, independently of the solver's assumptions.
              if (record_cubes) {
                required_cubes.push_back(static_cast<std::size_t>(index));
                if (splitting) required_depths.push_back(static_cast<std::size_t>(cube_depth));
              }
              if (cube_depth > depth) {
                ++merged.cube_sub_exclusions;
                deepest_refuted = std::max(deepest_refuted, static_cast<std::size_t>(cube_depth));
              }
              // A split cube refuted anyway covers its sub-cubes: skip the queued ones.
              if (split) refuted_splits.insert({cube_depth, index});
              if (options.cube_core_skip) claim_core_matches(cube_depth);
            } else if (result.status == AigStatus::Unknown && !stop && !split) {
              unknown = true;
            }
          }
          // Outside the lock: only this worker's solver changes.
          if (!core_claims.empty()) {
            for (const auto& [claim_depth, claim_index] : core_claims) {
              if (own.lrup_proof) encoding->add_cube_weakening(claim_depth, claim_index, core_reference);
              if (record_cubes) {
                required_cubes.push_back(static_cast<std::size_t>(claim_index));
                if (splitting) required_depths.push_back(static_cast<std::size_t>(claim_depth));
              }
            }
            core_claims.clear();
          }
        }
      } catch (...) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!error) error = std::current_exception();
        stop_all();
      }
  };
  try {
    for (int worker = 0; worker < workers; ++worker)
      threads.emplace_back(run_worker);
  } catch (...) {
    {
      std::lock_guard<std::mutex> lock(mutex);
      stop_all();
    }
    for (std::thread& thread : threads) thread.join();
    throw;
  }
  for (std::thread& thread : threads) thread.join();
  if (error) std::rethrow_exception(error);
  if (queue_empty != std::chrono::steady_clock::time_point{})
    merged.cube_tail_seconds = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - queue_empty).count();
  if (have_winner) {
    winner.stats = merged.stats;
    winner.cubes_solved = merged.cubes_solved;
    winner.cube_solve_sum_seconds = merged.cube_solve_sum_seconds;
    winner.cube_solve_max_seconds = merged.cube_solve_max_seconds;
    winner.cube_tail_seconds = merged.cube_tail_seconds;
    winner.cube_splits = merged.cube_splits;
    winner.cube_sub_exclusions = merged.cube_sub_exclusions;
    winner.cube_core_skips = merged.cube_core_skips;
    winner.cube_shared_clauses = merged.cube_shared_clauses;
    winner.first_gate_bounds_seconds = merged.first_gate_bounds_seconds;
    return winner;
  }
  merged.status = unknown ? AigStatus::Unknown : AigStatus::Unsat;
  if (merged.status == AigStatus::Unsat && options.produce_proof) {
    const auto begin = std::chrono::steady_clock::now();
    if (options.lrup_proof) {
      if (sharing) {
        // Keep parts that list cubes and, transitively, the parts they import
        // from; then renumber import sources from serials to part indices.
        auto& parts = lrup_certificate.parts;
        std::vector<long long> part_of_serial(static_cast<std::size_t>(next_serial), -1);
        for (std::size_t at = 0; at < parts.size(); ++at)
          part_of_serial[static_cast<std::size_t>(part_serials[at])] = static_cast<long long>(at);
        std::vector<char> keep(parts.size(), 0);
        std::vector<std::size_t> pending;
        for (std::size_t at = 0; at < parts.size(); ++at)
          if (!parts[at].cubes.empty()) { keep[at] = 1; pending.push_back(at); }
        while (!pending.empty()) {
          const std::size_t at = pending.back();
          pending.pop_back();
          for (const auto& import : parts[at].imports) {
            const long long source = part_of_serial[import.source_part];
            if (source < 0) throw std::logic_error("cube share: import from a missing part");
            if (!keep[static_cast<std::size_t>(source)]) {
              keep[static_cast<std::size_t>(source)] = 1;
              pending.push_back(static_cast<std::size_t>(source));
            }
          }
        }
        std::vector<long long> new_index(parts.size(), -1);
        std::vector<CubeLrupPart> kept;
        for (std::size_t at = 0; at < parts.size(); ++at)
          if (keep[at]) {
            new_index[at] = static_cast<long long>(kept.size());
            kept.push_back(std::move(parts[at]));
          }
        for (auto& part : kept)
          for (auto& import : part.imports)
            import.source_part = static_cast<std::size_t>(
                new_index[static_cast<std::size_t>(part_of_serial[import.source_part])]);
        parts = std::move(kept);
      }
      if (splitting && merged.cube_sub_exclusions == 0) {
        // No sub-cube was refuted: certify the uniform depth-d split.
        lrup_certificate.selectors = selectors;
        for (auto& part : lrup_certificate.parts) part.cube_depths.clear();
      } else if (splitting) {
        // Groups below the deepest listed cube are unused.
        lrup_certificate.selectors.resize(deepest_refuted);
      }
      merged.covered_cubes = check_cube_coverage(lrup_certificate);
      merged.cube_coverage_check_seconds = std::chrono::duration<double>(
          std::chrono::steady_clock::now() - begin).count();
      // Legacy plumbing: coverage-check timing rides in proof_check_seconds.
      // synthesis_cli must not present this as a proof check (see emit site).
      merged.proof_check_seconds = merged.cube_coverage_check_seconds;
      if (options.retain_cube_lrup)
        merged.cube_lrup = std::make_shared<CubeLrupCertificate>(std::move(lrup_certificate));
    } else {
      assemble_cube_certificate(certificate_parts, selectors, merged);
      merged.cube_assembly_seconds = std::chrono::duration<double>(
          std::chrono::steady_clock::now() - begin).count();
    }
  }
  return merged;
}

AigBudgetResult solve_budget_internal(
    int n, const std::vector<std::uint8_t>& truth,
    const std::vector<std::uint8_t>& care, int budget,
    const AigOptions& options, const std::vector<int>& topology_fence,
    const std::vector<int>& seed_rows = {}, LiveEncodings* live = nullptr) {
  validate_tables(n, truth, care);
  if (budget <= 0) {
    throw std::invalid_argument("positive gate budget required; zero-gate functions are handled by minimum_aig");
  }
  if (options.lrup_proof && !options.produce_proof)
    throw std::invalid_argument("LRUP requires proof generation");
  if (options.verify_worker_proofs && !options.produce_proof)
    throw std::invalid_argument("worker proof checks require proof generation");
  if (options.cube_share_live &&
      (!options.cegar || !options.cube_reuse || options.cube_workers == 0 ||
       !topology_fence.empty() || options.portfolio_workers > 1 || options.trace_cegar_cnf ||
       (options.produce_proof && !options.lrup_proof) ||
       (options.cube_workers < 0 &&
        (options.search_profile != SearchProfile::Standard ||
         (options.lrup_proof && !options.retain_cube_lrup)))))
    throw std::invalid_argument("live clause sharing requires reusable CEGAR cubes with LRUP or no proof");
  if (options.diversify_portfolio_restarts &&
      (options.portfolio_workers < 2 || !topology_fence.empty()))
    throw std::invalid_argument(
        "restart diversification requires at least two seed-portfolio workers without a topology fence");
  // The cube split and the seed portfolio produce proofs (the cube split joins
  // its threads' refutations, the portfolio keeps the winner's) but not the
  // CEGAR CNF trace, so the automatic cube default steps aside for that. It also
  // stays out of the light and adaptive profiles, whose conflict budgets are
  // cumulative over one solver (a per-cube cap would multiply them). With LRUP
  // it applies when the caller keeps the cube-LRUP package (retain_cube_lrup),
  // which is then the budget's certificate.
  if (options.cube_workers < 0 && topology_fence.empty() && options.cegar &&
      !options.trace_cegar_cnf && options.portfolio_workers <= 1 &&
      (!options.lrup_proof || options.retain_cube_lrup) &&
      options.search_profile == SearchProfile::Standard) {
    AigOptions automatic = options;
    const int policy_workers =
        options.lrup_proof ? kAutoLrupCubeWorkers
        : (n == 4 && budget >= kAutoHardNpn4Budget)
            ? kAutoHardNpn4CubeWorkers
            : kAutoCubeWorkers;
    // Never start more workers than hardware threads: the measured counts
    // assumed a machine with at least that many, and oversubscription only
    // time-slices the same work. hardware_concurrency() may report 0.
    const unsigned hardware = std::thread::hardware_concurrency();
    automatic.cube_workers = hardware == 0
        ? policy_workers
        : std::min(policy_workers, static_cast<int>(hardware));
    return solve_budget_cubes(n, truth, care, budget, automatic, seed_rows);
  }
  if (options.cube_workers >= 1 && topology_fence.empty()) {
    if (options.trace_cegar_cnf)
      throw std::invalid_argument("the cube split does not record the CEGAR CNF trace");
    if (options.portfolio_workers > 1)
      throw std::invalid_argument("choose either the seed portfolio or the cube split");
    return solve_budget_cubes(n, truth, care, budget, options, seed_rows);
  }
  if (options.portfolio_workers > 1 && topology_fence.empty()) {
    if (options.trace_cegar_cnf)
      throw std::invalid_argument("the seed portfolio does not record the CEGAR CNF trace");
    return solve_budget_portfolio(n, truth, care, budget, options, seed_rows);
  }
  SsvAigEncoding encoding(n, budget, truth, care, options, topology_fence);
  if (!live) return encoding.run(seed_rows);
  live->add(&encoding);
  struct Unregister {
    LiveEncodings* live;
    SsvAigEncoding* encoding;
    ~Unregister() { live->remove(encoding); }
  } unregister{live, &encoding};
  return encoding.run(seed_rows);
}

// Lightweight SAT attempt has fewer necessary constraints, not a weaker
// correctness standard. Its definitive result is valid; UNKNOWN triggers the
// configured full search. Never change the original options object.
AigOptions light_options(const AigOptions& source) {
  AigOptions o=source;
  o.cofactor_reader_caps=false;
  o.residual_frontier=false;
  o.recursive_gate_elimination=false;
  o.single_reader_constraints=false;
  o.signed_path_constraints=false;
  o.full_no_reapplication=false;
  return o;
}
AigBudgetResult solve_profile(int n,const std::vector<std::uint8_t>& truth,
    const std::vector<std::uint8_t>& care,int k,const AigOptions& options,
    const std::vector<int>& seed_rows = {}) {
  if(options.search_profile==SearchProfile::Standard)
    return solve_budget_internal(n,truth,care,k,options,{},seed_rows);
  AigOptions light=light_options(options);
  if(options.search_profile==SearchProfile::Light) {
    auto r=solve_budget_internal(n,truth,care,k,light,{},seed_rows);r.method="light-sat";return r;
  }
  light.conflict_budget=options.light_conflicts;
  if(options.conflict_budget) light.conflict_budget=std::min(light.conflict_budget,options.conflict_budget);
  if(!light.conflict_budget) throw std::invalid_argument("adaptive light conflict budget must be positive");
  auto begin=std::chrono::steady_clock::now();
  auto r=solve_budget_internal(n,truth,care,k,light,{},seed_rows);
  double seconds=std::chrono::duration<double>(std::chrono::steady_clock::now()-begin).count();
  const auto stats=r.stats;
  bool fallback=r.status==AigStatus::Unknown;
  if(fallback) {
    AigOptions strong=options;
    if(strong.conflict_budget) {
      if(stats.conflicts>=strong.conflict_budget) fallback=false;
      else strong.conflict_budget-=stats.conflicts;
    }
    if(fallback) {
      std::vector<int> fallback_rows = seed_rows;
      fallback_rows.insert(fallback_rows.end(), r.counterexample_rows.begin(),
                           r.counterexample_rows.end());
      r=solve_budget_internal(n,truth,care,k,strong,{},fallback_rows);
      r.stats.add_stats(stats);
    }
  }
  r.light_attempted=true;r.light_fallback=fallback;r.light_seconds=seconds;r.light_conflicts=stats.conflicts;
  r.method=fallback?"strong-fallback":"light-sat";
  return r;
}
} // namespace

// The option part of the symvar / signed-symmetry proof scope: native
// operator order, the
// default breaks, and none of the opt-in pruning rules the proof does not
// cover, signed-reconvergence no-reapplication included. Not the monotone
// basis. One definition for the search, the CLI auto-candidate selection,
// and tests; the lists previously duplicated here and in the CLI had drifted.
bool symmetry_options_proved_compatible(const AigOptions& options) {
  return !options.monotone && options.operator_order_policy == OperatorOrderPolicy::Native &&
         !options.full_no_reapplication && !options.prune_output_canalization &&
         !options.cofactor_reader_caps && !options.residual_frontier &&
         !options.recursive_gate_elimination && !options.single_reader_constraints &&
         !options.essential_input_coverage && !options.signed_path_constraints &&
         !options.signed_reconvergence_no_reapplication;
}

const char* synth_trust_tier_name(SynthTrustTier tier) {
  switch (tier) {
    case SynthTrustTier::ProofBacked: return "proof-backed";
    case SynthTrustTier::BoundConditional: return "bound-conditional";
    case SynthTrustTier::SearchConditional: return "search-conditional";
    case SynthTrustTier::Unknown: return "unknown";
  }
  return "unknown";
}

SynthTrustTier synth_budget_trust_tier(AigStatus status, bool proof_recorded) {
  if (status == AigStatus::Unknown) return SynthTrustTier::Unknown;
  if (status == AigStatus::Sat) return SynthTrustTier::ProofBacked;
  return proof_recorded ? SynthTrustTier::ProofBacked : SynthTrustTier::SearchConditional;
}

SynthTrustTier synth_minimum_trust_tier(AigStatus status, bool proof_recorded,
                                        bool trust_archived_bounds) {
  if (status == AigStatus::Unknown) return SynthTrustTier::Unknown;
  // Proof mode skips budgets only on the certified floor, so an archived
  // floor cannot be what a proof-backed verdict rests on.
  if (trust_archived_bounds && !proof_recorded) return SynthTrustTier::BoundConditional;
  if (proof_recorded) return SynthTrustTier::ProofBacked;
  return SynthTrustTier::SearchConditional;
}

SynthTrustTier synth_bound_trust_tier(bool certified_math_bound,
                                      bool trust_archived_bounds) {
  if (certified_math_bound) return SynthTrustTier::ProofBacked;
  if (trust_archived_bounds) return SynthTrustTier::BoundConditional;
  return SynthTrustTier::SearchConditional;
}

SynthSymmetryScope synth_symmetry_scope(const AigOptions& options, bool topology_fence) {
  const bool proved = symmetry_options_proved_compatible(options);
  const bool in_scope = proved && !topology_fence;
  return {options.symmetric_input_order > 0 ||
              (options.symmetric_input_order < 0 && in_scope),
          options.signed_symmetry_order > 0 ||
              (options.signed_symmetry_order < 0 && in_scope),
          proved, topology_fence};
}

const char* synth_symmetry_scope_name(const SynthSymmetryScope& scope) {
  if (!scope.symmetric_input_order_applied && !scope.signed_symmetry_order_applied)
    return "off";
  if (scope.options_proved_compatible && !scope.topology_fence)
    return "proved-compatible";
  return "unproved";
}

// A partial function extends to a monotone one iff no cared 1 lies below a
// cared 0. below[x] marks the rows x that are above some cared 1 (subset sums
// over the input bits, O(n 2^n)).
void require_monotone_extension(int n, const std::vector<std::uint8_t>& truth,
                                const std::vector<std::uint8_t>& care) {
  std::vector<std::uint8_t> above_one(care.size(), 0);
  for (std::size_t row = 0; row < care.size(); ++row)
    above_one[row] = care[row] && truth[row] ? 1 : 0;
  for (int bit = 0; bit < n; ++bit)
    for (std::size_t row = 0; row < care.size(); ++row)
      if ((row >> bit) & 1U) above_one[row] |= above_one[row ^ (std::size_t{1} << bit)];
  for (std::size_t row = 0; row < care.size(); ++row)
    if (care[row] && !truth[row] && above_one[row])
      throw std::invalid_argument("--monotone: the cared function has no monotone extension");
  // The default breaks (colex, operator order, all-steps-used, absorption) only
  // reorder gates or rewire AND-after-AND / OR-after-OR, which keeps a circuit
  // in the AND/OR basis, so they stay exact there. The opt-in rules and the
  // symmetry orders were proved for the full basis only.
}

void require_monotone_scope(const AigOptions& options) {
  if (options.constructive || !options.witness_cache.empty() || options.truth_table_operators > 0 ||
      options.signed_symmetry_order == 1 || options.symmetric_input_order == 1 ||
      options.prune_output_canalization || options.cofactor_reader_caps ||
      options.residual_frontier || options.recursive_gate_elimination ||
      options.single_reader_constraints || options.essential_input_coverage ||
      options.signed_path_constraints)
    throw std::invalid_argument(
        "--monotone combines only with the default breaks: no constructive witnesses, "
        "witness cache, truth-table operators, symmetry orders or opt-in pruning rules");
}

AigBudgetResult solve_aig_minimum_budget(
    int n, const std::vector<std::uint8_t>& truth,
    const std::vector<std::uint8_t>& care, int budget,
    const AigOptions& options) {
  require_certified_symmetry_scope(options);
  if (options.monotone) {
    validate_tables(n, truth, care);
    require_monotone_extension(n, truth, care);
    require_monotone_scope(options);
  }
  if (options.full_no_reapplication) {
    throw std::invalid_argument(
        "full no-reapplication is valid only in increasing minimum_aig search");
  }
  if (options.signed_reconvergence_no_reapplication) {
    throw std::invalid_argument(
        "signed reconvergence no-reapplication is valid only in increasing minimum_aig search");
  }
  return solve_budget_internal(n, truth, care, budget, options, {});
}

AigMinimumResult minimum_aig(
    int n, const std::vector<std::uint8_t>& truth,
    const std::vector<std::uint8_t>& care, int start, int max_budget,
    const AigOptions& options, const AigBudgetCallback& on_budget) {
  validate_tables(n, truth, care);
  require_certified_symmetry_scope(options);
  if (options.monotone) {
    require_monotone_extension(n, truth, care);
    require_monotone_scope(options);
  }

  AigMinimumResult result;
  if (!options.math_certificate.empty()) {
    const auto target = pack_math_target(n, truth, care);
    std::istringstream certificate(options.math_certificate);
    result.certified_math_lower_bound = check_math_certificate(certificate, &target).lower;
  }
  for (int value = 0; value <= 1; ++value) {
    if (matches_zero_gate(n, truth, care, true, value, -1, false)) {
      result.status = AigStatus::Sat;
      result.steps = 0;
      result.output_is_constant = true;
      result.constant_value = value;
      return result;
    }
  }
  for (int node = 0; node < n; ++node) {
    for (int inv = 0; inv <= (options.monotone ? 0 : 1); ++inv) {
      if (matches_zero_gate(n, truth, care, false, 0, node, inv != 0)) {
        result.status = AigStatus::Sat;
        result.steps = 0;
        result.output_node = node;
        result.output_inverted = inv != 0;
        return result;
      }
    }
  }

  result.archived_bounds_enabled = options.trust_archived_bounds;
  if (options.complexity_bounds || options.trust_archived_bounds ||
      options.fanout_elimination_bound)
    result.mathematical_lower_bound = circuit_lower_bound(
        n, truth, care, options.trust_archived_bounds, options.fanout_elimination_bound);
  else  // always sound and cheap (see complexity_bounds.hpp)
    result.mathematical_lower_bound = read_set_lower_bound(n, truth, care);
  // Only the checked mathematical floor can replace individual DRUP
  // refutations. Heuristic/lookup floors are still reported.
  const int floor = options.produce_proof ? result.certified_math_lower_bound
      : std::max(result.mathematical_lower_bound, result.certified_math_lower_bound);
  const int first = std::max({1, start, floor});
  if (first > max_budget) {
    result.status = floor > max_budget && start <= max_budget
        ? AigStatus::Unsat : AigStatus::Unknown;
    return result;
  }
  ConstructiveResult candidate;
  if(options.constructive || !options.witness_cache.empty()) {
    auto begin=std::chrono::steady_clock::now();
    candidate=construct_aig(n,truth,care,max_budget,first,options);
    result.constructive_seconds=std::chrono::duration<double>(std::chrono::steady_clock::now()-begin).count();
    result.constructive_attempts=candidate.attempts;
    if(candidate.found) {
      result.constructive_upper_bound=static_cast<int>(candidate.gates.size());
      result.constructive_method=candidate.method;
      if(result.constructive_upper_bound<first)
        throw std::logic_error("validated witness contradicts supplied lower bound");
      if(!satisfies_aig(n,truth,care,candidate.gates,candidate.output_node,candidate.output_inverted))
        throw std::logic_error("constructive witness failed AIG verification");
      max_budget=std::min(max_budget,result.constructive_upper_bound);
    }
  }
  std::vector<int> reusable_cegar_rows;
  std::unordered_set<int> reusable_row_set;
  for (int budget = first; budget <= max_budget; ++budget) {
    const auto begin = std::chrono::steady_clock::now();
    AigBudgetResult current;
    if(candidate.found && budget==result.constructive_upper_bound) {
      current.status=AigStatus::Sat;current.budget=budget;current.gates=std::move(candidate.gates);
      current.output_node=candidate.output_node;current.output_inverted=candidate.output_inverted;
      current.method=candidate.method;
      const auto scope = synth_symmetry_scope(options, false);
      current.symmetric_input_order_applied = scope.symmetric_input_order_applied;
      current.signed_symmetry_order_applied = scope.signed_symmetry_order_applied;
      current.symmetry_options_proved_compatible = scope.options_proved_compatible;
    } else current=solve_profile(n,truth,care,budget,options,
        options.reuse_cegar_rows_across_budgets ? reusable_cegar_rows : std::vector<int>{});
    if (options.reuse_cegar_rows_across_budgets) {
      for (int row : current.counterexample_rows)
        if (reusable_row_set.insert(row).second) reusable_cegar_rows.push_back(row);
    }
    const double seconds = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - begin).count();
    result.budgets.push_back({current.status, current.budget,
                              current.rows_added, current.rows_reused, current.variables,
                              current.clauses, seconds, current.stats});
    if (on_budget) on_budget(current, seconds);
    if (current.status == AigStatus::Sat) {
      result.status = AigStatus::Sat;
      result.steps = budget;
      result.output_node = current.output_node;
      result.output_inverted = current.output_inverted;
      result.gates = std::move(current.gates);
      result.witness_method=current.method;
      return result;
    }
    if (current.status == AigStatus::Unknown) {
      result.status = AigStatus::Unknown;
      return result;
    }
  }
  result.status = result.budgets.empty() ? AigStatus::Unknown : AigStatus::Unsat;
  return result;
}

AigMinimumResult minimum_aig_topology_fences(
    int n, const std::vector<std::uint8_t>& truth,
    const std::vector<std::uint8_t>& care, int start, int max_budget,
    const AigOptions& options, const AigBudgetCallback& on_fence) {
  if (options.signed_reconvergence_no_reapplication)
    throw std::invalid_argument(
        "signed reconvergence no-reapplication is incompatible with topology-fence search");
  validate_tables(n, truth, care);
  require_certified_symmetry_scope(options);
  if (options.monotone) {
    require_monotone_extension(n, truth, care);
    require_monotone_scope(options);
  }
  if(options.constructive || !options.witness_cache.empty() || options.search_profile!=SearchProfile::Standard)
    throw std::invalid_argument("constructive/cache/search profiles are currently monolithic-only");
  if (options.topology_workers <= 0) {
    throw std::invalid_argument("topology worker count must be positive");
  }

  AigMinimumResult result;
  for (int value = 0; value <= 1; ++value) {
    if (matches_zero_gate(n, truth, care, true, value, -1, false)) {
      result.status = AigStatus::Sat;
      result.steps = 0;
      result.output_is_constant = true;
      result.constant_value = value;
      return result;
    }
  }
  for (int node = 0; node < n; ++node) {
    for (int inv = 0; inv <= (options.monotone ? 0 : 1); ++inv) {
      if (matches_zero_gate(n, truth, care, false, 0, node, inv != 0)) {
        result.status = AigStatus::Sat;
        result.steps = 0;
        result.output_node = node;
        result.output_inverted = inv != 0;
        return result;
      }
    }
  }

  result.archived_bounds_enabled = options.trust_archived_bounds;
  if (options.complexity_bounds || options.trust_archived_bounds ||
      options.fanout_elimination_bound)
    result.mathematical_lower_bound = circuit_lower_bound(
        n, truth, care, options.trust_archived_bounds, options.fanout_elimination_bound);
  else  // always sound and cheap (see complexity_bounds.hpp)
    result.mathematical_lower_bound = read_set_lower_bound(n, truth, care);
  // As in minimum_aig: only the certified floor may skip budgets (and yield
  // an UNSAT verdict) in proof mode; heuristic/archived floors are reported
  // but must not decide budgets without refutations.
  const int floor = options.produce_proof ? result.certified_math_lower_bound
      : std::max(result.mathematical_lower_bound, result.certified_math_lower_bound);
  const int first = std::max({1, start, floor});
  if (first > max_budget) {
    result.status = floor > max_budget && start <= max_budget
        ? AigStatus::Unsat : AigStatus::Unknown;
    return result;
  }
  std::vector<int> reusable_cegar_rows;
  std::unordered_set<int> reusable_row_set;
  for (int budget = first; budget <= max_budget; ++budget) {
    const auto budget_begin = std::chrono::steady_clock::now();
    std::vector<std::vector<int>> fences;
    visit_topology_fences(budget, [&](const std::vector<int>& fence) {
      fences.push_back(fence);
      return true;
    }, options.filter_impossible_fences);

    std::vector<AigBudgetResult> outcomes(fences.size());
    std::vector<double> fence_seconds(fences.size(), 0.0);
    std::vector<std::uint8_t> attempted_fences(fences.size(), 0);
    std::atomic_size_t next_fence{0};
    std::atomic_bool found_sat{false};
    const std::size_t worker_count = std::min<std::size_t>(
        static_cast<std::size_t>(clamped_worker_count(options.topology_workers)),
        fences.size());
    std::vector<std::thread> workers;
    workers.reserve(worker_count);
    std::exception_ptr worker_exception;
    std::mutex worker_exception_mutex;
    // A SAT fence (or an error) interrupts the fences still solving instead
    // of letting each run to completion; they report UNKNOWN, which a SAT
    // budget verdict overrides.
    LiveEncodings live;
    const std::vector<int> no_seed_rows;
    auto solve_fences = [&]() {
      try {
        while (!found_sat.load(std::memory_order_relaxed)) {
          const std::size_t index = next_fence.fetch_add(1, std::memory_order_relaxed);
          if (index >= fences.size()) return;
          if (found_sat.load(std::memory_order_relaxed)) return;

          const auto fence_begin = std::chrono::steady_clock::now();
          AigBudgetResult current = solve_budget_internal(
              n, truth, care, budget, options, fences[index],
              options.reuse_cegar_rows_across_budgets ? reusable_cegar_rows : no_seed_rows,
              &live);
          fence_seconds[index] = std::chrono::duration<double>(
              std::chrono::steady_clock::now() - fence_begin).count();
          current.topology_fence = fences[index];
          if (current.status == AigStatus::Sat) {
            found_sat.store(true, std::memory_order_relaxed);
            live.stop_all();
          }
          outcomes[index] = std::move(current);
          attempted_fences[index] = 1;
        }
      } catch (...) {
        {
          std::lock_guard<std::mutex> lock(worker_exception_mutex);
          if (!worker_exception) worker_exception = std::current_exception();
        }
        found_sat.store(true, std::memory_order_relaxed);
        live.stop_all();
      }
    };

    try {
      for (std::size_t worker = 0; worker < worker_count; ++worker) {
        workers.emplace_back(solve_fences);
      }
    } catch (...) {
      found_sat.store(true, std::memory_order_relaxed);
      live.stop_all();
      for (std::thread& worker : workers) {
        if (worker.joinable()) worker.join();
      }
      throw;
    }
    for (std::thread& worker : workers) worker.join();
    if (worker_exception) std::rethrow_exception(worker_exception);

    Stats total_stats;
    int total_rows = 0;
    int total_rows_reused = 0;
    int total_variables = 0;
    int total_clauses = 0;
    int attempted = 0;
    bool saw_unknown = false;
    AigBudgetResult winning_fence;
    for (std::size_t index = 0; index < fences.size(); ++index) {
      if (!attempted_fences[index]) continue;
      AigBudgetResult& current = outcomes[index];
      ++attempted;
      total_rows += current.rows_added;
      total_rows_reused += current.rows_reused;
      if (options.reuse_cegar_rows_across_budgets) {
        for (int row : current.counterexample_rows)
          if (reusable_row_set.insert(row).second) reusable_cegar_rows.push_back(row);
      }
      total_variables += current.variables;
      total_clauses += current.clauses;
      // Stats::add_stats covers every Stats field, including the
      // native-cardinality and timing counters.
      total_stats.add_stats(current.stats);
      if (on_fence) on_fence(current, fence_seconds[index]);

      if (current.status == AigStatus::Sat) {
        winning_fence = std::move(current);
      }
      if (current.status == AigStatus::Unknown) saw_unknown = true;
    }

    const double total_seconds = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - budget_begin).count();
    const AigStatus budget_status = winning_fence.status == AigStatus::Sat
        ? AigStatus::Sat
        : (saw_unknown ? AigStatus::Unknown : AigStatus::Unsat);
    result.budgets.push_back({budget_status, budget, total_rows, total_rows_reused,
                              total_variables, total_clauses, total_seconds,
                              total_stats, attempted,
                              static_cast<int>(worker_count)});

    if (budget_status == AigStatus::Sat) {
      result.status = AigStatus::Sat;
      result.steps = budget;
      result.output_node = winning_fence.output_node;
      result.output_inverted = winning_fence.output_inverted;
      result.gates = std::move(winning_fence.gates);
      result.topology_fence = std::move(winning_fence.topology_fence);
      return result;
    }
    if (budget_status == AigStatus::Unknown) {
      result.status = AigStatus::Unknown;
      return result;
    }
  }
  result.status = result.budgets.empty() ? AigStatus::Unknown : AigStatus::Unsat;
  return result;
}

std::vector<std::uint8_t> evaluate_aig(
    int n, const std::vector<AigGate>& gates, int output_node,
    bool output_inverted) {
  PackedAig simulation;
  const auto words = simulation.evaluate(n, gates, output_node);
  const std::uint64_t flip = output_inverted ? UINT64_MAX : 0;
  std::vector<std::uint8_t> output(std::size_t{1} << n);
  for (std::size_t row = 0; row < output.size(); ++row)
    output[row] = static_cast<std::uint8_t>(((words[row >> 6] ^ flip) >> (row & 63)) & 1U);
  return output;
}

bool satisfies_aig(
    int n, const std::vector<std::uint8_t>& truth,
    const std::vector<std::uint8_t>& care, const std::vector<AigGate>& gates,
    int output_node, bool output_inverted) {
  validate_tables(n, truth, care);
  PackedAig simulation;
  const auto words = simulation.evaluate(n, gates, output_node);
  const std::uint64_t flip = output_inverted ? UINT64_MAX : 0;
  for (std::size_t row = 0; row < care.size(); ++row)
    if (care[row] && (((words[row >> 6] ^ flip) >> (row & 63)) & 1U) != truth[row])
      return false;
  return true;
}

const char* aig_status_name(AigStatus status) {
  switch (status) {
    case AigStatus::Sat: return "SAT";
    case AigStatus::Unsat: return "UNSAT";
    case AigStatus::Unknown: return "UNKNOWN";
  }
  return "UNKNOWN";
}

} // namespace synsat
