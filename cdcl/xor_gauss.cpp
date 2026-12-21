#include "xor_gauss.hpp"
#include "gf2_dep_check.hpp"  // Tier-C checker (in-process self-check below)
#include "lrup_check.hpp"  // check_lrup_steps self-check for the prim proof
#include "progress_output.hpp"  // SynchronizedStderrLine (GF(2) cap-skip log)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <queue>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace synsat {
namespace {

// Hard detector deadline (wave 47/48) plus the cooperative cancel flag
// (detector prologue fix): with the default max deadline and no cancel
// flag this is always false and behaviour is identical to the unbounded
// analysis. With a finite deadline, expiry discards ALL partial
// detection results (callers return the empty/no-transform result),
// mirroring binary_factor.cpp. A set cancel flag (e.g. the race `stop`
// atomic, set when a concurrently running baseline lane has already
// produced a verdict) bails at exactly the same in-loop checks; the
// implicit time_point conversion keeps every existing internal call
// site (which passes a plain time_point) source-compatible.
struct DetectorDeadline {
  std::chrono::steady_clock::time_point at =
      std::chrono::steady_clock::time_point::max();
  const std::atomic<bool>* cancel = nullptr;
  DetectorDeadline() = default;
  DetectorDeadline(std::chrono::steady_clock::time_point t) : at(t) {}
  DetectorDeadline(std::chrono::steady_clock::time_point t,
                   const std::atomic<bool>* c)
      : at(t), cancel(c) {}
};

inline bool detector_past_deadline(DetectorDeadline deadline) {
  if (deadline.cancel != nullptr &&
      deadline.cancel->load(std::memory_order_relaxed))
    return true;
  return deadline.at != std::chrono::steady_clock::time_point::max() &&
         std::chrono::steady_clock::now() >= deadline.at;
}

// Dense GF(2) matrix cap (complexity audit H2): every elimination below
// materializes a rows x words bitset matrix in one uncancellable
// allocation. Adversarial many-independent-3-XOR inputs could size that
// at many GB (rows ~2.5e5, cols ~3*rows). Fail open instead: when the
// payload rows*words*8 exceeds the cap, skip that GF(2) step and report
// unavailable (returning false / leaving the inconsistency flag clear,
// exactly the existing deadline-bail fallthrough), never a wrong verdict.
// Cap default 1 GiB; SYNSAT_GF2_MATRIX_MAX_BYTES (positive decimal byte
// count) overrides it for tests; unset/invalid/zero keeps the default.
constexpr std::size_t kGf2MatrixMaxBytes = std::size_t{1} << 30;  // 1 GiB

inline std::string gf2_env_value(const char* name) {
#ifdef _WIN32
  char* value = nullptr;
  std::size_t size = 0;
  if (_dupenv_s(&value, &size, name) != 0 || !value) return {};
  const std::string text(value);
  std::free(value);
  return text;
#else
  const char* value = std::getenv(name);
  return value ? std::string(value) : std::string{};
#endif
}

inline std::size_t gf2_matrix_max_bytes() {
  const std::string text = gf2_env_value("SYNSAT_GF2_MATRIX_MAX_BYTES");
  const char* text_ptr = text.c_str();
  if (!text.empty()) {
    char* end = nullptr;
    const unsigned long long value = std::strtoull(text_ptr, &end, 10);
    if (end != text_ptr && *end == '\0' && value > 0 &&
        value <= (std::numeric_limits<std::size_t>::max)() / 4) {
      return static_cast<std::size_t>(value);
    }
  }
  return kGf2MatrixMaxBytes;
}

inline std::size_t gf2_saturating_mul(std::size_t a, std::size_t b) {
  if (b != 0 && a > (std::numeric_limits<std::size_t>::max)() / b)
    return (std::numeric_limits<std::size_t>::max)();
  return a * b;
}

// True (with one log line) when a rows x words uint64 matrix would exceed
// the cap. Division form: overflow-safe for any rows/words.
inline bool gf2_matrix_skip_logged(const char* site, std::size_t rows,
                                   std::size_t cols) {
  const std::size_t words = (cols + 63) / 64;
  if (rows == 0 || words == 0) return false;
  const std::size_t cap = gf2_matrix_max_bytes();
  const std::size_t max_words = cap / sizeof(std::uint64_t);
  if (rows <= max_words / words) return false;
  const std::size_t estimated =
      gf2_saturating_mul(gf2_saturating_mul(rows, words), sizeof(std::uint64_t));
  SynchronizedStderrLine()
      << "c xor-gauss gf2 matrix cap: " << site << " skipped (rows=" << rows
      << " cols=" << cols << " estimated_bytes=" << estimated
      << " cap_bytes=" << cap << "; GF(2) step reports unavailable)\n";
  return true;
}

struct XorGaussEquation {
  std::array<std::pair<int, int>, 3> supers;  // each pair sorted ascending
  int rhs = 0;
  // Source clause indices of the verified window, retained struct-wise for
  // completeness; the prim proof builder does not use window equations.
  std::shared_ptr<const std::vector<std::size_t>> clause_indices;
};

// ---------------------------------------------------------------------------
// Primitive-affine detection (transliteration of the verified Python
// prototype's varset/subset + affine-subspace parts, capped at 6 variables
// so truth tables fit in one uint64_t). Sound by construction: a cluster is
// accepted only when its exact truth table is an affine subspace, checked
// over every assignment of the conceivably <= 64 assignments of its vars.
// ---------------------------------------------------------------------------

struct PrimEquation {
  std::vector<int> vars;  // primitive variables, sorted-cluster order
  int rhs = 0;
  // Clause indices of the source cluster (shared with the other equations
  // of the same record), retained for the prim proof builder.
  std::shared_ptr<const std::vector<std::size_t>> clause_indices;
};

struct PrimRecord {
  std::vector<std::size_t> indices;  // sorted clause indices of the cluster
  std::vector<PrimEquation> equations;
};

inline int popcount64(std::uint64_t x) {
  x = x - ((x >> 1) & 0x5555555555555555ULL);
  x = (x & 0x3333333333333333ULL) + ((x >> 2) & 0x3333333333333333ULL);
  x = (x + (x >> 4)) & 0x0F0F0F0F0F0F0F0FULL;
  return static_cast<int>((x * 0x0101010101010101ULL) >> 56);
}

inline int parity64(std::uint64_t x) { return popcount64(x) & 1; }

inline int highest_bit(int v) {  // v > 0
  int p = 0;
  while ((v >>= 1) != 0) ++p;
  return p;
}

// Nullspace equations of an affine subspace given by a truth-table mask over
// assignments of n variables (bit a set <=> assignment a satisfies). Mirrors
// the prototype's affine_subspace_eqs: popcount must be a power of two, the
// translated satisfying set must be a linear subspace (basis insertion), and
// the RREF nullspace equations are re-verified against the mask. On success
// fills eqs with (local bitmask over var positions, rhs) pairs, one per free
// column (codimension >= 1 because the mask is not all-ones).
inline bool affine_subspace_eqs(std::uint64_t mask, int n,
                                std::vector<std::pair<std::uint32_t, int>>& eqs) {
  const int pop = popcount64(mask);
  if (pop == 0 || (pop & (pop - 1)) != 0) return false;
  std::vector<int> sat;
  sat.reserve(static_cast<std::size_t>(pop));
  for (int a = 0; a < (1 << n); ++a)
    if ((mask >> a) & 1ULL) sat.push_back(a);
  const int c0 = sat[0];
  std::array<int, 6> pivots{};
  std::array<bool, 6> has_pivot{};
  int basis_rank = 0;
  for (const int a : sat) {
    int v = a ^ c0;
    while (v != 0) {
      const int p = highest_bit(v);
      if (!has_pivot[static_cast<std::size_t>(p)]) {
        pivots[static_cast<std::size_t>(p)] = v;
        has_pivot[static_cast<std::size_t>(p)] = true;
        ++basis_rank;
        break;
      }
      v ^= pivots[static_cast<std::size_t>(p)];
    }
  }
  if ((1 << basis_rank) != pop) return false;  // translated set not a subspace
  std::vector<int> mat;
  for (int p = 0; p < n; ++p)
    if (has_pivot[static_cast<std::size_t>(p)])
      mat.push_back(pivots[static_cast<std::size_t>(p)]);
  std::array<int, 6> where{};
  where.fill(-1);
  std::size_t r = 0;
  for (int col = n - 1; col >= 0; --col) {
    std::size_t sel = mat.size();
    for (std::size_t i = r; i < mat.size(); ++i) {
      if ((mat[i] >> col) & 1) {
        sel = i;
        break;
      }
    }
    if (sel == mat.size()) continue;
    std::swap(mat[sel], mat[r]);
    where[static_cast<std::size_t>(col)] = static_cast<int>(r);
    for (std::size_t i = 0; i < mat.size(); ++i) {
      if (i != r && (((mat[i] >> col) & 1) != 0)) mat[i] ^= mat[r];
    }
    ++r;
    if (r >= mat.size()) break;
  }
  eqs.clear();
  for (int fc = 0; fc < n; ++fc) {
    if (where[static_cast<std::size_t>(fc)] != -1) continue;
    std::uint32_t w = std::uint32_t{1} << fc;
    for (int col = 0; col < n; ++col) {
      const int row = where[static_cast<std::size_t>(col)];
      if (row != -1 && (((mat[static_cast<std::size_t>(row)] >> fc) & 1) != 0))
        w |= std::uint32_t{1} << col;
    }
    eqs.emplace_back(w, parity64(static_cast<std::uint64_t>(w) &
                                 static_cast<std::uint64_t>(c0)));
  }
  // Exact re-verification over every assignment (defensive; the construction
  // already guarantees it, but soundness must not depend on the algebra).
  for (int a = 0; a < (1 << n); ++a) {
    bool want = true;
    for (const auto& [w, rhs] : eqs) {
      if (parity64(static_cast<std::uint64_t>(w) & static_cast<std::uint64_t>(a)) != rhs) {
        want = false;
        break;
      }
    }
    if (want != (((mask >> a) & 1ULL) != 0)) return false;
  }
  return true;
}

struct PrimLiteralMasks {
  std::uint64_t pos[7][6]{};
  std::uint64_t neg[7][6]{};
  std::uint64_t all[7]{};
  PrimLiteralMasks() {
    for (int n = 2; n <= 6; ++n) {
      const int count = 1 << n;
      all[n] = (n == 6) ? ~std::uint64_t{0}
                        : ((std::uint64_t{1} << (1 << n)) - std::uint64_t{1});
      for (int i = 0; i < n; ++i) {
        for (int a = 0; a < count; ++a) {
          if ((a >> i) & 1) {
            pos[n][i] |= std::uint64_t{1} << a;
          } else {
            neg[n][i] |= std::uint64_t{1} << a;
          }
        }
      }
    }
  }
};

// Exact truth table of the conjunction of the cluster clauses over vars[0..n).
// Returns true (filling record) iff the cluster is primitive-affine, with the
// prototype's unsatisfiable-cluster case (empty satisfying set) emitted as
// the single equation 0 = 1. visits counts clauses fed to the truth table.
inline bool process_prim_cluster(const CnfFormula& cnf, const int* vars, int n,
                                 const std::vector<std::size_t>& indices,
                                 const PrimLiteralMasks& masks, std::size_t& visits,
                                 std::size_t visit_budget, PrimRecord& record) {
  if (n < 2 || n > 6 || indices.size() < 2) return false;
  const std::uint64_t all = masks.all[n];
  std::uint64_t bm = all;
  for (const std::size_t idx : indices) {
    if (++visits > visit_budget) return false;
    std::uint64_t cm = 0;
    for (const int literal : cnf[idx]) {
      const int variable = literal < 0 ? -literal : literal;
      int pos = -1;
      for (int i = 0; i < n; ++i) {
        if (vars[i] == variable) {
          pos = i;
          break;
        }
      }
      if (pos < 0) return false;  // cannot happen for varset/subset clusters
      cm |= (literal > 0) ? masks.pos[n][pos] : masks.neg[n][pos];
      if (cm == all) break;
    }
    bm &= cm;
    if (bm == 0) break;
  }
  if (bm == all) return false;  // tautological cluster: no constraint
  record.indices = indices;
  record.equations.clear();
  if (bm == 0) {
    record.equations.push_back(PrimEquation{{}, 1, {}});
    return true;
  }
  std::vector<std::pair<std::uint32_t, int>> eqs;
  if (!affine_subspace_eqs(bm, n, eqs)) return false;
  for (const auto& [w, rhs] : eqs) {
    PrimEquation equation;
    equation.rhs = rhs;
    for (int j = 0; j < n; ++j)
      if ((w >> j) & 1U) equation.vars.push_back(vars[j]);
    record.equations.push_back(std::move(equation));
  }
  return true;
}

struct VarsetKey {
  std::array<int, 6> vars{};
  int n = 0;
  bool operator==(const VarsetKey& other) const {
    return n == other.n &&
           std::equal(vars.begin(), vars.begin() + n, other.vars.begin());
  }
};

struct VarsetKeyHash {
  std::size_t operator()(const VarsetKey& key) const noexcept {
    std::size_t h = 1469598103934665603ULL;
    for (int i = 0; i < key.n; ++i) {
      h ^= static_cast<std::size_t>(static_cast<std::uint32_t>(key.vars[static_cast<std::size_t>(i)]));
      h *= 1099511628211ULL;
    }
    h ^= static_cast<std::size_t>(key.n + 1) * 1099511628211ULL;
    return h;
  }
};

// Sort the <=6 collected variables of a VarsetKey with a hand
// insertion sort. std::sort on this variable-length prefix of a
// 6-element array trips GCC 12 -Warray-bounds (a false positive at
// the 16-element insertion-sort threshold in libstdc++ sort) which
// SYNSAT_WERROR=ON turns into a build failure when IPO is off. The
// collected variables are distinct, so this ascending order is
// identical to the std::sort order it replaces.
inline void sort_varset_prefix(VarsetKey& key) {
  for (int i = 1; i < key.n; ++i) {
    const int value = key.vars[static_cast<std::size_t>(i)];
    int j = i - 1;
    while (j >= 0 && key.vars[static_cast<std::size_t>(j)] > value) {
      key.vars[static_cast<std::size_t>(j + 1)] =
          key.vars[static_cast<std::size_t>(j)];
      --j;
    }
    key.vars[static_cast<std::size_t>(j + 1)] = value;
  }
}

inline std::string indices_key(const std::vector<std::size_t>& indices) {
  std::string key;
  key.resize(indices.size() * sizeof(std::size_t));
  if (!indices.empty()) std::memcpy(key.data(), indices.data(), key.size());
  return key;
}

// Varset + subset candidate clusters, prim-affine test only, greedy
// non-overlapping selection (larger clusters first, stable in generation
// order) exactly as in the prototype. Fail-open: the visit/cluster/group
// budgets bound total work; clusters verified before a budget stop remain
// usable (in generation/sorted order) and everything after is absent.
inline std::vector<PrimRecord> detect_prim_records(
    const CnfFormula& cnf,
    DetectorDeadline deadline = std::chrono::steady_clock::time_point::max(),
    std::size_t* visits_out = nullptr, bool* cap_visits_out = nullptr) {
  constexpr std::size_t kPrimVisitBudget = 2000000;
  constexpr std::size_t kPrimMaxClusters = 250000;
  constexpr std::size_t kPrimMaxGroups = 250000;
  const PrimLiteralMasks masks;
  std::size_t visits = 0;

  struct Group {
    VarsetKey key;
    std::vector<std::size_t> clauses;
  };
  std::vector<Group> groups;
  std::unordered_map<VarsetKey, int, VarsetKeyHash> group_of;
  for (std::size_t ci = 0; ci < cnf.size(); ++ci) {
    if ((ci & 1023) == 0 && detector_past_deadline(deadline)) return {};
    if (++visits > kPrimVisitBudget) break;
    VarsetKey key;
    bool over = false;
    for (const int literal : cnf[ci]) {
      const int variable = literal < 0 ? -literal : literal;
      bool known = false;
      for (int i = 0; i < key.n; ++i)
        known = known || key.vars[static_cast<std::size_t>(i)] == variable;
      if (known) continue;
      if (key.n >= 6) {
        over = true;  // >6 distinct vars: never a candidate in this version
        break;
      }
      key.vars[static_cast<std::size_t>(key.n++)] = variable;
    }
    if (over || key.n == 0) continue;
    sort_varset_prefix(key);
    const auto [it, inserted] = group_of.try_emplace(
        key, static_cast<int>(groups.size()));
    if (inserted) {
      if (groups.size() >= kPrimMaxGroups) {
        group_of.erase(it);
        continue;
      }
      groups.push_back(Group{key, {}});
    }
    groups[static_cast<std::size_t>(it->second)].clauses.push_back(ci);
  }

  std::vector<PrimRecord> records;
  std::unordered_set<std::string> seen_indices;
  const auto add_record = [&](PrimRecord&& record) {
    if (seen_indices.insert(indices_key(record.indices)).second)
      records.push_back(std::move(record));
  };

  std::size_t clusters = 0;
  for (const Group& group : groups) {
    if ((clusters & 1023) == 0 && detector_past_deadline(deadline)) return {};
    if (visits > kPrimVisitBudget || clusters >= kPrimMaxClusters) break;
    ++clusters;
    PrimRecord record;
    if (process_prim_cluster(cnf, group.key.vars.data(), group.key.n, group.clauses,
                             masks, visits, kPrimVisitBudget, record))
      add_record(std::move(record));
  }

  std::unordered_set<std::string> subset_seen;
  for (const Group& group : groups) {
    if ((clusters & 1023) == 0 && detector_past_deadline(deadline)) return {};
    if (visits > kPrimVisitBudget || clusters >= kPrimMaxClusters) break;
    const int n = group.key.n;
    if (n < 2 || n > 6) continue;
    ++clusters;
    std::vector<std::size_t> pairs;
    for (int sub = 1; sub < (1 << n); ++sub) {
      VarsetKey subkey;
      for (int j = 0; j < n; ++j)
        if ((sub >> j) & 1)
          subkey.vars[static_cast<std::size_t>(subkey.n++)] =
              group.key.vars[static_cast<std::size_t>(j)];
      const auto it = group_of.find(subkey);
      if (it != group_of.end())
        pairs.insert(pairs.end(),
                     groups[static_cast<std::size_t>(it->second)].clauses.begin(),
                     groups[static_cast<std::size_t>(it->second)].clauses.end());
    }
    if (pairs.size() < 2) continue;
    std::sort(pairs.begin(), pairs.end());
    if (!subset_seen.insert(indices_key(pairs)).second) continue;
    PrimRecord record;
    if (process_prim_cluster(cnf, group.key.vars.data(), n, pairs, masks, visits,
                             kPrimVisitBudget, record))
      add_record(std::move(record));
  }

  std::stable_sort(records.begin(), records.end(),
                   [](const PrimRecord& a, const PrimRecord& b) {
                     return a.indices.size() > b.indices.size();
                   });
  std::vector<char> used(cnf.size(), 0);
  std::vector<PrimRecord> selected;
  for (std::size_t ri = 0; ri < records.size(); ++ri) {
    if ((ri & 1023) == 0 && detector_past_deadline(deadline)) return {};
    PrimRecord& record = records[ri];
    bool overlap = false;
    for (const std::size_t idx : record.indices)
      overlap = overlap || used[idx] != 0;
    if (overlap) continue;
    for (const std::size_t idx : record.indices) used[idx] = 1;
    // Retain the cluster indices on every equation of the record (one
    // shared vector per record) for the prim proof builder.
    auto shared_indices =
        std::make_shared<const std::vector<std::size_t>>(record.indices);
    for (PrimEquation& equation : record.equations)
      equation.clause_indices = shared_indices;
    selected.push_back(std::move(record));
  }
  // GE harvest (observational): promote the internal visits counter.
  // Deadline-abort returns above discard the whole detector result, so
  // visits are only reported on the completed path.
  if (visits_out != nullptr) *visits_out = visits;
  if (cap_visits_out != nullptr) *cap_visits_out = visits > kPrimVisitBudget;
  return selected;
}

// ---------------------------------------------------------------------------
// Pair-feature transform detection (transliteration of the verified Python
// prototype's factorization test, capped at 6 variables so truth tables fit
// in one uint64_t). Candidates are exact-varset groups only (no windows, no
// subset clusters in this path); groups are clause-disjoint by construction,
// so no greedy selection is needed. A group is accepted only when its exact
// truth table depends solely on the per-pair feature bits of some pairing
// and per-pair feature types in {XOR, OR, AND} (uniform first, mixed-type
// fallback), and the induced function over the feature bits either is affine
// or forbids few enough patterns to shrink the block in literals. Primitive-
// affine groups are skipped: they belong to the GF(2) path (prototype
// preference), and rewriting them over supers would only lose the prim
// structure. Budgets are fail-open and counted separately from the prim
// detector's 2M visit budget: clauses verified before a budget stop remain
// usable, everything after is absent (the caller then solves the
// original clauses, or a transform over a subset of the blocks).
// ---------------------------------------------------------------------------

enum FeatureKind : int { kFeatureXor = 0, kFeatureOr = 1, kFeatureAnd = 2 };

inline const char* feature_kind_name(int kind) {
  switch (kind) {
    case kFeatureXor: return "xor";
    case kFeatureOr: return "or";
    default: return "and";
  }
}

struct FeatureTables {
  std::uint64_t all[7]{};
  std::uint64_t pos[7][6][6][3]{};
  explicit FeatureTables(const PrimLiteralMasks& prim) {
    for (int n = 2; n <= 6; ++n) all[n] = prim.all[n];
    for (int n = 2; n <= 6; ++n) {
      for (int i = 0; i < n; ++i) {
        for (int j = i + 1; j < n; ++j) {
          for (int t = 0; t < 3; ++t) {
            std::uint64_t mask = 0;
            for (int a = 0; a < (1 << n); ++a) {
              const int x = (a >> i) & 1;
              const int y = (a >> j) & 1;
              const int v = (t == kFeatureXor) ? (x ^ y)
                          : (t == kFeatureOr)  ? (x | y)
                                               : (x & y);
              if (v) mask |= std::uint64_t{1} << a;
            }
            pos[n][i][j][t] = mask;
            pos[n][j][i][t] = mask;
          }
        }
      }
    }
  }
};

inline void gen_pairings_rec(std::vector<int> rest,
                             std::vector<std::pair<int, int>>& current,
                             std::vector<std::vector<std::pair<int, int>>>& out) {
  if (rest.empty()) {
    out.push_back(current);
    return;
  }
  const int first = rest[0];
  for (std::size_t k = 1; k < rest.size(); ++k) {
    std::vector<int> tail;
    tail.reserve(rest.size() - 2);
    for (std::size_t t = 1; t < rest.size(); ++t)
      if (t != k) tail.push_back(rest[t]);
    current.push_back({first, rest[k]});
    gen_pairings_rec(std::move(tail), current, out);
    current.pop_back();
  }
}

// Exact factorization test via feature-cell masks: the cells are the 2^m
// preimages of the feature vectors under (pairing, types); the block factors
// iff every cell is either fully inside or fully outside the truth table.
inline bool feature_factorize(std::uint64_t bm, int n,
                              const std::vector<std::pair<int, int>>& pairing,
                              const int* types, int m,
                              const FeatureTables& tables,
                              std::uint32_t& induced_out) {
  std::array<std::uint64_t, 8> cells{};
  cells[0] = tables.all[n];
  int ncells = 1;
  for (int k = 0; k < m; ++k) {
    const int i = pairing[static_cast<std::size_t>(k)].first;
    const int j = pairing[static_cast<std::size_t>(k)].second;
    const std::uint64_t pos = tables.pos[n][i][j][types[k]];
    const std::uint64_t neg = tables.all[n] ^ pos;
    // Feature k is bit k of the cell code: the neg child keeps the existing
    // code, the pos child sets bit k (ncells == 2^k at this step).
    const std::array<std::uint64_t, 8> old_cells = cells;
    for (int c = 0; c < ncells; ++c) {
      const std::uint64_t cell = old_cells[static_cast<std::size_t>(c)];
      cells[static_cast<std::size_t>(c)] = cell & neg;
      cells[static_cast<std::size_t>(c + ncells)] = cell & pos;
    }
    ncells *= 2;
  }
  std::uint32_t induced = 0;
  for (int code = 0; code < ncells; ++code) {
    const std::uint64_t cell = cells[static_cast<std::size_t>(code)];
    if (cell == 0) continue;
    const std::uint64_t inter = bm & cell;
    if (inter == cell) {
      induced |= std::uint32_t{1} << code;
    } else if (inter != 0) {
      return false;
    }
  }
  induced_out = induced;
  return true;
}

inline bool feature_classify(std::uint32_t induced, int m, std::size_t orig_lits) {
  if (m <= 0) return false;
  const std::uint32_t allmask = (std::uint32_t{1} << (1 << m)) - 1;
  if (induced == 0 || induced == allmask) return false;
  std::vector<std::pair<std::uint32_t, int>> eqs;
  if (affine_subspace_eqs(induced, m, eqs)) return true;
  const int forb = (1 << m) - popcount64(induced);
  return forb > 0 &&
         static_cast<std::size_t>(forb) * static_cast<std::size_t>(m) < orig_lits;
}

struct FeatureSuperKey {
  int kind = 0;
  int a = 0;
  int b = 0;
  bool operator==(const FeatureSuperKey& other) const {
    return kind == other.kind && a == other.a && b == other.b;
  }
};

struct FeatureSuperKeyHash {
  std::size_t operator()(const FeatureSuperKey& key) const noexcept {
    std::size_t h = 1469598103934665603ULL;
    const auto mix = [&h](std::size_t v) {
      h ^= v;
      h *= 1099511628211ULL;
    };
    mix(static_cast<std::size_t>(static_cast<std::uint32_t>(key.kind + 1)));
    mix(static_cast<std::size_t>(static_cast<std::uint32_t>(key.a)));
    mix(static_cast<std::size_t>(static_cast<std::uint32_t>(key.b)));
    return h;
  }
};

struct FeatureBlockRecord {
  std::vector<std::size_t> indices;
  std::vector<std::pair<int, int>> pair_vars;  // (a, b) with a < b, per feature
  std::array<int, 3> types{0, 0, 0};           // FeatureKind per pair
  int m = 0;
  std::uint32_t induced = 0;  // bit code set <=> feature pattern code allowed
};

// Definitional clauses for s <-> f(a, b): XOR 4 clauses, OR/AND 3 each.
inline void append_feature_definitions(CnfFormula& out, int kind, int a, int b, int s) {
  if (kind == kFeatureXor) {
    out.push_back({a, b, -s});
    out.push_back({a, -b, s});
    out.push_back({-a, b, s});
    out.push_back({-a, -b, -s});
  } else if (kind == kFeatureOr) {
    out.push_back({-s, a, b});
    out.push_back({s, -a});
    out.push_back({s, -b});
  } else {
    out.push_back({-s, a});
    out.push_back({-s, b});
    out.push_back({s, -a, -b});
  }
}

inline FeatureTransformResult build_feature_transform(
    const CnfFormula& cnf, int declared_variables,
    DetectorDeadline deadline = std::chrono::steady_clock::time_point::max()) {
  FeatureTransformResult result;
  result.clauses_before = cnf.size();
  result.clauses_after = cnf.size();
  // Separate visit budget from the prim-affine detector (noted choice): the
  // two paths are alternative CLI modes, and sharing would let one starve
  // the other when both flags are given.
  constexpr std::size_t kFeatureVisitBudget = 2000000;
  constexpr std::size_t kFeatureMaxGroups = 250000;
  constexpr std::size_t kFeatureMaxClusters = 250000;
  constexpr std::size_t kFeatureComboBudget = 4000000;
  const PrimLiteralMasks prim_masks;
  const FeatureTables tables(prim_masks);
  std::size_t visits = 0;
  std::size_t combos = 0;
  bool stop = false;

  int clause_max = 0;
  for (std::size_t ci0 = 0; ci0 < cnf.size(); ++ci0) {
    if ((ci0 & 1023) == 0 && detector_past_deadline(deadline)) return result;
    const auto& clause = cnf[ci0];
    for (const int literal : clause) {
      const int variable = literal < 0 ? -literal : literal;
      if (variable > clause_max) clause_max = variable;
    }
  }

  struct Group {
    VarsetKey key;
    std::vector<std::size_t> clauses;
  };
  std::vector<Group> groups;
  groups.reserve(1024);
  std::unordered_map<VarsetKey, int, VarsetKeyHash> group_of;
  for (std::size_t ci = 0; ci < cnf.size(); ++ci) {
    if ((ci & 1023) == 0 && detector_past_deadline(deadline)) return result;
    if (++visits > kFeatureVisitBudget) break;
    VarsetKey key;
    bool over = false;
    for (const int literal : cnf[ci]) {
      const int variable = literal < 0 ? -literal : literal;
      bool known = false;
      for (int i = 0; i < key.n; ++i)
        known = known || key.vars[static_cast<std::size_t>(i)] == variable;
      if (known) continue;
      if (key.n >= 6) {
        over = true;
        break;
      }
      key.vars[static_cast<std::size_t>(key.n++)] = variable;
    }
    if (over || key.n == 0) continue;
    sort_varset_prefix(key);
    const auto [it, inserted] = group_of.try_emplace(
        key, static_cast<int>(groups.size()));
    if (inserted) {
      if (groups.size() >= kFeatureMaxGroups) {
        group_of.erase(it);
        continue;
      }
      groups.push_back(Group{key, {}});
    }
    groups[static_cast<std::size_t>(it->second)].clauses.push_back(ci);
  }

  std::vector<std::vector<std::pair<int, int>>> pairings4;
  std::vector<std::vector<std::pair<int, int>>> pairings6;
  {
    std::vector<std::pair<int, int>> current;
    gen_pairings_rec({0, 1, 2, 3}, current, pairings4);
    current.clear();
    gen_pairings_rec({0, 1, 2, 3, 4, 5}, current, pairings6);
  }

  std::vector<FeatureBlockRecord> records;
  std::size_t clusters = 0;
  std::size_t group_seen = 0;
  for (const Group& group : groups) {
    if ((++group_seen & 1023) == 0 && detector_past_deadline(deadline)) return result;
    if (stop || visits > kFeatureVisitBudget || clusters >= kFeatureMaxClusters) break;
    const int n = group.key.n;
    if ((n != 4 && n != 6) || group.clauses.size() < 2) continue;
    ++clusters;
    const std::uint64_t all = prim_masks.all[n];
    std::uint64_t bm = all;
    std::size_t orig_lits = 0;
    bool aborted = false;
    for (const std::size_t idx : group.clauses) {
      if (++visits > kFeatureVisitBudget) {
        aborted = true;
        stop = true;
        break;
      }
      if ((visits & 1023) == 0 && detector_past_deadline(deadline)) {
        aborted = true;
        stop = true;
        break;
      }
      orig_lits += cnf[idx].size();
      std::uint64_t cm = 0;
      for (const int literal : cnf[idx]) {
        const int variable = literal < 0 ? -literal : literal;
        int pos = -1;
        for (int i = 0; i < n; ++i)
          if (group.key.vars[static_cast<std::size_t>(i)] == variable) pos = i;
        if (pos < 0) {  // cannot happen for exact-varset groups
          aborted = true;
          break;
        }
        cm |= (literal > 0) ? prim_masks.pos[n][pos] : prim_masks.neg[n][pos];
        if (cm == all) break;
      }
      if (aborted) break;
      bm &= cm;
      if (bm == 0) break;
    }
    if (aborted || bm == all || bm == 0) continue;
    {
      std::vector<std::pair<std::uint32_t, int>> prim_eqs;
      if (affine_subspace_eqs(bm, n, prim_eqs)) continue;  // prim-affine: leave to GF(2)
    }
    const int m = n / 2;
    const auto& pairings = (n == 6) ? pairings6 : pairings4;
    FeatureBlockRecord record;
    record.indices = group.clauses;
    record.m = m;
    bool found = false;
    const auto try_types = [&](const std::array<int, 3>& types) {
      for (const auto& pairing : pairings) {
        if (++combos > kFeatureComboBudget) {
          stop = true;
          return;
        }
        if ((combos & 1023) == 0 && detector_past_deadline(deadline)) {
          stop = true;
          return;
        }
        std::uint32_t induced = 0;
        if (!feature_factorize(bm, n, pairing, types.data(), m, tables, induced)) continue;
        if (!feature_classify(induced, m, orig_lits)) continue;
        record.types = types;
        record.induced = induced;
        record.pair_vars.clear();
        for (const auto& [i, j] : pairing)
          record.pair_vars.push_back({group.key.vars[static_cast<std::size_t>(i)],
                                      group.key.vars[static_cast<std::size_t>(j)]});
        found = true;
        return;
      }
    };
    // Uniform feature type across all pairs first (XOR preferred), then the
    // mixed-type fallback for n <= 6 (first exact factorization wins; the
    // prototype's best-ranked choice differs only in clause economy).
    for (int t = 0; t < 3 && !found && !stop; ++t)
      try_types(std::array<int, 3>{t, t, t});
    if (!found && !stop) {
      int total = 1;
      for (int k = 0; k < m; ++k) total *= 3;
      for (int code = 0; code < total && !found && !stop; ++code) {
        std::array<int, 3> types{0, 0, 0};
        int tmp = code;
        bool uniform = true;
        for (int k = 0; k < m; ++k) {
          types[static_cast<std::size_t>(k)] = tmp % 3;
          tmp /= 3;
          if (types[static_cast<std::size_t>(k)] != types[0]) uniform = false;
        }
        if (uniform) continue;
        try_types(types);
      }
    }
    if (found) records.push_back(std::move(record));
  }

  if (detector_past_deadline(deadline)) return result;
  result.blocks = records.size();
  if (records.empty()) {
    result.transformed_vars = std::max(declared_variables, clause_max);
    return result;
  }

  const int base = std::max(declared_variables, clause_max);
  std::unordered_map<FeatureSuperKey, int, FeatureSuperKeyHash> super_aux;
  std::vector<FeatureSuperKey> supers;
  std::vector<char> replaced(cnf.size(), 0);
  CnfFormula transformed;
  transformed.reserve(cnf.size() + records.size() * 4);
  std::size_t type_counts[3] = {0, 0, 0};
  std::size_t record_seen = 0;
  for (const FeatureBlockRecord& record : records) {
    if ((++record_seen & 1023) == 0 && detector_past_deadline(deadline)) {
      result.blocks = 0;
      return result;
    }
    std::array<int, 3> aux{0, 0, 0};
    for (int k = 0; k < record.m; ++k) {
      const auto [a, b] = record.pair_vars[static_cast<std::size_t>(k)];
      const int kind = record.types[static_cast<std::size_t>(k)];
      ++type_counts[kind];
      const FeatureSuperKey skey{kind, a, b};
      const auto [it, inserted] = super_aux.try_emplace(
          skey, base + 1 + static_cast<int>(supers.size()));
      if (inserted) {
        supers.push_back(skey);
        append_feature_definitions(transformed, kind, a, b, it->second);
      }
      aux[static_cast<std::size_t>(k)] = it->second;
    }
    for (int code = 0; code < (1 << record.m); ++code) {
      if ((record.induced >> code) & 1U) continue;
      std::vector<int> clause;
      clause.reserve(static_cast<std::size_t>(record.m));
      for (int k = 0; k < record.m; ++k) {
        const int s = aux[static_cast<std::size_t>(k)];
        clause.push_back(((code >> k) & 1) ? -s : s);
      }
      transformed.push_back(std::move(clause));
    }
    for (const std::size_t idx : record.indices) replaced[idx] = 1;
  }
  for (std::size_t i = 0; i < cnf.size(); ++i) {
    if ((i & 1023) == 0 && detector_past_deadline(deadline)) {
      result.blocks = 0;
      return result;
    }
    if (!replaced[i]) transformed.push_back(cnf[i]);
  }

  result.supers = supers.size();
  result.clauses_after = transformed.size();
  result.has_transform = true;
  result.transformed_vars = base + static_cast<int>(supers.size());
  int best = 0;
  for (int t = 1; t < 3; ++t)
    if (type_counts[t] > type_counts[best]) best = t;
  result.feature = feature_kind_name(best);
  result.transformed = std::move(transformed);
  return result;
}

// ---------------------------------------------------------------------------
// Prim-affine proof builder (wave 25): provenance elimination, exact
// encoding items with bounded saturation, Huffman combine, LRUP emission.
// Transliteration of the verified gaussproof/gen_gauss_proof.py prototype
// restricted to the prim system. Caps come from XorGaussProofOptions; every
// failure path reports proof_available=false so callers fall back to a
// proof-recording CDCL solve. Clauses are normalized exactly as the LRUP
// checker does (sort + unique, lrup_check.cpp remove_duplicates); taut
// input clauses stay in the input numbering (references are original
// clause ordinals) but are excluded from the proof clause map.
// ---------------------------------------------------------------------------

using ProofClause = std::vector<int>;

inline ProofClause proof_sorted_unique(ProofClause values) {
  std::sort(values.begin(), values.end());
  values.erase(std::unique(values.begin(), values.end()), values.end());
  return values;
}

inline bool proof_clause_is_taut(const ProofClause& clause) {
  for (const int literal : clause)
    if (literal != 0 &&
        std::binary_search(clause.begin(), clause.end(), -literal))
      return true;
  return false;
}

inline ProofClause normalize_proof_clause(const ProofClause& input, bool& taut) {
  ProofClause out = proof_sorted_unique(input);
  taut = proof_clause_is_taut(out);
  return out;
}

inline bool proof_contains(const ProofClause& clause, int literal) {
  return std::binary_search(clause.begin(), clause.end(), literal);
}

// Symmetric difference of two sorted-unique vectors.
inline ProofClause proof_symdiff(const ProofClause& a, const ProofClause& b) {
  ProofClause out;
  out.reserve(a.size() + b.size());
  std::size_t i = 0, j = 0;
  while (i < a.size() && j < b.size()) {
    if (a[i] < b[j]) {
      out.push_back(a[i++]);
    } else if (b[j] < a[i]) {
      out.push_back(b[j++]);
    } else {
      ++i;
      ++j;
    }
  }
  while (i < a.size()) out.push_back(a[i++]);
  while (j < b.size()) out.push_back(b[j++]);
  return out;
}

inline ProofClause proof_intersection(const ProofClause& a, const ProofClause& b) {
  ProofClause out;
  std::size_t i = 0, j = 0;
  while (i < a.size() && j < b.size()) {
    if (a[i] < b[j]) {
      ++i;
    } else if (b[j] < a[i]) {
      ++j;
    } else {
      out.push_back(a[i]);
      ++i;
      ++j;
    }
  }
  return out;
}

// (a union b) \ {pivot, -pivot} for sorted-unique a and b.
inline ProofClause proof_resolvent(const ProofClause& a, const ProofClause& b,
                                   int pivot) {
  ProofClause out;
  out.reserve(a.size() + b.size());
  std::size_t i = 0, j = 0;
  const auto push = [&](int literal) {
    if (literal == pivot || literal == -pivot) return;
    if (!out.empty() && out.back() == literal) return;
    out.push_back(literal);
  };
  while (i < a.size() && j < b.size()) {
    if (a[i] < b[j]) {
      push(a[i++]);
    } else if (b[j] < a[i]) {
      push(b[j++]);
    } else {
      push(a[i]);
      ++i;
      ++j;
    }
  }
  while (i < a.size()) push(a[i++]);
  while (j < b.size()) push(b[j++]);
  return out;
}

// Exact CNF encoding of (xor of support == rhs): one clause per assignment
// of the support whose parity differs from rhs. The empty support with
// rhs 1 encodes as the single empty clause; rhs 0 as no clauses.
inline std::vector<ProofClause> proof_expected_encoding(const ProofClause& support,
                                                        int rhs) {
  std::vector<ProofClause> out;
  const std::size_t w = support.size();
  if (w == 0) {
    if (rhs) out.emplace_back();
    return out;
  }
  const std::size_t total = std::size_t{1} << w;  // callers keep w <= 20
  out.reserve(total / 2);
  for (std::size_t mask = 0; mask < total; ++mask) {
    if (parity64(static_cast<std::uint64_t>(mask)) == rhs) continue;
    ProofClause clause;
    clause.reserve(w);
    for (std::size_t p = 0; p < w; ++p)
      clause.push_back(((mask >> p) & 1) ? -support[p] : support[p]);
    out.push_back(proof_sorted_unique(std::move(clause)));
  }
  return out;
}

struct SaturationNode {
  ProofClause clause;
  int parent_pos = -1;  // node holding +pivot (derived nodes only)
  int parent_neg = -1;  // node holding -pivot (derived nodes only)
  int pivot = 0;
  int input_db = -1;    // original clause index for input nodes, else -1
};

struct SaturationResult {
  bool failed = false;
  std::string failure;
  std::vector<SaturationNode> nodes;
  std::map<ProofClause, int> by_clause;
};

// Bounded resolution saturation over one source cluster's clauses. The
// clause universe over <= 6 variables has at most 3^6 non-taut clauses, so
// the caps only fire on pathological pair counts. Nodes are stored in
// creation order (parents always precede children) for topo emission.
inline SaturationResult build_saturation(
    const std::vector<ProofClause>& norm, const std::vector<char>& taut,
    const std::vector<std::size_t>& cluster_indices,
    const XorGaussProofOptions& opt,
    DetectorDeadline deadline = std::chrono::steady_clock::time_point::max()) {
  SaturationResult sat;
  const auto fail = [&sat](const char* message) {
    sat.failed = true;
    sat.failure = message;
  };
  std::vector<int> queue;
  for (const std::size_t idx : cluster_indices) {
    if (taut[idx]) continue;  // taut inputs never enter the proof database
    const ProofClause& clause = norm[idx];
    if (sat.by_clause.count(clause) != 0) continue;
    const int id = static_cast<int>(sat.nodes.size());
    sat.nodes.push_back(SaturationNode{clause, -1, -1, 0, static_cast<int>(idx)});
    sat.by_clause.emplace(clause, id);
    queue.push_back(id);
  }
  std::size_t pair_checks = 0;
  for (std::size_t head = 0; head < queue.size() && !sat.failed; ++head) {
    if ((head & 1023) == 0 && detector_past_deadline(deadline)) {
      fail("deadline exceeded");
      break;
    }
    const int x = queue[head];
    const std::size_t existing = sat.nodes.size();
    for (std::size_t y = 0; y < existing && !sat.failed; ++y) {
      if (static_cast<int>(y) == x) continue;
      const ProofClause a = sat.nodes[static_cast<std::size_t>(x)].clause;
      const ProofClause b = sat.nodes[y].clause;
      struct PivotInfo {
        int var;
        int pos;
        int neg;
      };
      std::vector<PivotInfo> pivots;
      for (const int literal : a) {
        if (!proof_contains(b, -literal)) continue;
        const int var = literal > 0 ? literal : -literal;
        if (literal > 0) {
          pivots.push_back(PivotInfo{var, x, static_cast<int>(y)});
        } else {
          pivots.push_back(PivotInfo{var, static_cast<int>(y), x});
        }
      }
      std::sort(pivots.begin(), pivots.end(),
                [](const PivotInfo& p, const PivotInfo& q) { return p.var < q.var; });
      for (const PivotInfo& pivot : pivots) {
        if (++pair_checks > opt.max_saturation_pair_checks) {
          fail("saturation pair-check cap exceeded");
          break;
        }
        if ((pair_checks & 1023) == 0 && detector_past_deadline(deadline)) {
          fail("deadline exceeded");
          break;
        }
        ProofClause resolvent = proof_resolvent(a, b, pivot.var);
        if (proof_clause_is_taut(resolvent)) continue;
        if (sat.by_clause.count(resolvent) != 0) continue;
        if (sat.nodes.size() >= opt.max_saturation_clauses) {
          fail("saturation clause cap exceeded");
          break;
        }
        const int id = static_cast<int>(sat.nodes.size());
        sat.nodes.push_back(SaturationNode{resolvent, pivot.pos, pivot.neg,
                                           pivot.var, -1});
        sat.by_clause.emplace(std::move(resolvent), id);
        queue.push_back(id);
      }
    }
  }
  return sat;
}

struct ProofEmission {
  explicit ProofEmission(const XorGaussProofOptions& options) : opt(options) {}

  const XorGaussProofOptions& opt;
  std::size_t input_clauses = 0;
  std::vector<ProofClause> db;  // by db index; inputs first, then derived
  std::map<ProofClause, int> clause_to_db;  // non-taut inputs + emitted
  LrupLog log;
  std::size_t resolvents = 0;
  std::size_t literal_occurrences = 0;
  bool failed = false;
  std::string failure;

  // Input clause i -> +(i+1); k-th derived (0-based) -> -(k+1).
  LrupReference reference_for(int db_index) const {
    if (db_index < static_cast<int>(input_clauses)) return db_index + 1;
    return -static_cast<LrupReference>(db_index -
                                       static_cast<int>(input_clauses) + 1);
  }

  int emit(const ProofClause& content, int pos_db, int neg_db) {
    if (failed) return -1;
    if (resolvents + 1 > opt.max_resolvents) {
      failed = true;
      failure = "resolvent cap exceeded";
      return -1;
    }
    if (literal_occurrences + content.size() > opt.max_literal_occurrences) {
      failed = true;
      failure = "literal occurrence cap exceeded";
      return -1;
    }
    log.add(content,
            std::vector<LrupReference>{reference_for(pos_db), reference_for(neg_db)});
    const int id = static_cast<int>(db.size());
    db.push_back(content);
    clause_to_db.emplace(content, id);
    ++resolvents;
    literal_occurrences += content.size();
    return id;
  }
};

// Bitset prim inconsistency over the flattened equations, mirroring the
// elimination in analyze_xor_gauss (first-appearance column order).
inline bool prim_inconsistent_bitset(
    const std::vector<PrimEquation>& eqs,
    DetectorDeadline deadline = std::chrono::steady_clock::time_point::max()) {
  std::unordered_map<int, int> column_of;
  column_of.reserve(eqs.size() * 2);
  const auto column_for = [&](int variable) {
    const auto [it, inserted] = column_of.try_emplace(
        variable, static_cast<int>(column_of.size()));
    (void)inserted;
    return it->second;
  };
  for (const auto& equation : eqs)
    for (const int variable : equation.vars) (void)column_for(variable);
  const std::size_t cols = column_of.size();
  const std::size_t words = (cols + 63) / 64;
  if (gf2_matrix_skip_logged("prim_inconsistent_bitset", eqs.size(), cols))
    return false;  // over cap: fail open (unavailable), as on deadline bail
  std::vector<std::vector<std::uint64_t>> rows(eqs.size(),
                                               std::vector<std::uint64_t>(words, 0));
  std::vector<char> rhs(eqs.size(), 0);
  for (std::size_t i = 0; i < eqs.size(); ++i) {
    if ((i & 1023) == 0 && detector_past_deadline(deadline)) return false;
    for (const int variable : eqs[i].vars) {
      const std::size_t col = static_cast<std::size_t>(column_for(variable));
      rows[i][col / 64] ^= std::uint64_t{1} << (col % 64);
    }
    rhs[i] = eqs[i].rhs ? 1 : 0;
  }
  std::size_t rank = 0;
  for (std::size_t col = 0; col < cols && rank < rows.size(); ++col) {
    if ((col & 1023) == 0 && detector_past_deadline(deadline)) return false;
    std::size_t pivot = rows.size();
    for (std::size_t i = rank; i < rows.size(); ++i) {
      if ((rows[i][col / 64] >> (col % 64)) & 1) {
        pivot = i;
        break;
      }
    }
    if (pivot == rows.size()) continue;
    std::swap(rows[pivot], rows[rank]);
    std::swap(rhs[pivot], rhs[rank]);
    for (std::size_t i = rank + 1; i < rows.size(); ++i) {
      if (!((rows[i][col / 64] >> (col % 64)) & 1)) continue;
      for (std::size_t w = 0; w < words; ++w) rows[i][w] ^= rows[rank][w];
      rhs[i] ^= rhs[rank];
    }
    ++rank;
  }
  for (std::size_t i = 0; i < rows.size(); ++i) {
    if ((i & 1023) == 0 && detector_past_deadline(deadline)) return false;
    bool all_zero = true;
    for (const std::uint64_t w : rows[i]) all_zero = all_zero && w == 0;
    if (all_zero && rhs[i]) return true;
  }
  return false;
}

// Bitset inconsistency over pre-columned supports (the window system's
// super-variables, already mapped to column ids), mirroring the elimination
// above. Used to report super_inconsistent even when a provenance cap
// blocks certificate construction.
inline bool supports_inconsistent_bitset(
    const std::vector<ProofClause>& supports,
    const std::vector<int>& rhs_values,
    DetectorDeadline deadline = std::chrono::steady_clock::time_point::max()) {
  std::unordered_map<int, int> column_of;
  column_of.reserve(supports.size() * 3);
  const auto column_for = [&](int variable) {
    const auto [it, inserted] = column_of.try_emplace(
        variable, static_cast<int>(column_of.size()));
    (void)inserted;
    return it->second;
  };
  for (const ProofClause& support : supports)
    for (const int variable : support) (void)column_for(variable);
  const std::size_t cols = column_of.size();
  const std::size_t words = (cols + 63) / 64;
  if (gf2_matrix_skip_logged("supports_inconsistent_bitset", supports.size(), cols))
    return false;  // over cap: fail open (unavailable), as on deadline bail
  std::vector<std::vector<std::uint64_t>> rows(supports.size(),
                                               std::vector<std::uint64_t>(words, 0));
  std::vector<char> rhs(supports.size(), 0);
  for (std::size_t i = 0; i < supports.size(); ++i) {
    if ((i & 1023) == 0 && detector_past_deadline(deadline)) return false;
    for (const int variable : supports[i]) {
      const std::size_t col = static_cast<std::size_t>(column_for(variable));
      rows[i][col / 64] ^= std::uint64_t{1} << (col % 64);
    }
    rhs[i] = rhs_values[i] ? 1 : 0;
  }
  std::size_t rank = 0;
  for (std::size_t col = 0; col < cols && rank < rows.size(); ++col) {
    if ((col & 1023) == 0 && detector_past_deadline(deadline)) return false;
    std::size_t pivot = rows.size();
    for (std::size_t i = rank; i < rows.size(); ++i) {
      if ((rows[i][col / 64] >> (col % 64)) & 1) {
        pivot = i;
        break;
      }
    }
    if (pivot == rows.size()) continue;
    std::swap(rows[pivot], rows[rank]);
    std::swap(rhs[pivot], rhs[rank]);
    for (std::size_t i = rank + 1; i < rows.size(); ++i) {
      if (!((rows[i][col / 64] >> (col % 64)) & 1)) continue;
      for (std::size_t w = 0; w < words; ++w) rows[i][w] ^= rows[rank][w];
      rhs[i] ^= rhs[rank];
    }
    ++rank;
  }
  for (std::size_t i = 0; i < rows.size(); ++i) {
    if ((i & 1023) == 0 && detector_past_deadline(deadline)) return false;
    bool all_zero = true;
    for (const std::uint64_t w : rows[i]) all_zero = all_zero && w == 0;
    if (all_zero && rhs[i]) return true;
  }
  return false;
}

// Sparse provenance elimination: every row carries the sorted set of
// original equation ids XORed into it. Returns a greedy-deletion-minimal
// dependency D (xor of supports empty, xor of rhs 1) on success.
inline bool provenance_dependency(const std::vector<ProofClause>& supports,
                                  const std::vector<int>& rhs_values,
                                  const XorGaussProofOptions& opt,
                                  std::vector<int>& dependency,
                                  std::string& failure,
                                  DetectorDeadline deadline =
                                      std::chrono::steady_clock::time_point::max()) {
  std::vector<int> col_vars;
  std::unordered_map<int, int> col_of;
  for (const ProofClause& support : supports) {
    for (const int variable : support) {
      if (col_of.try_emplace(variable, static_cast<int>(col_vars.size())).second)
        col_vars.push_back(variable);
    }
  }
  struct Row {
    ProofClause support;
    int rhs = 0;
    std::vector<int> prov;
  };
  std::vector<Row> rows(supports.size());
  for (std::size_t i = 0; i < supports.size(); ++i) {
    rows[i].support = supports[i];
    rows[i].rhs = rhs_values[i] ? 1 : 0;
    rows[i].prov = {static_cast<int>(i)};
  }
  std::size_t work = 0;
  const auto merge_work = [&](std::size_t a_size, std::size_t b_size) {
    work += a_size + b_size;
    return work <= opt.max_provenance_work;
  };
  std::size_t rank = 0;
  std::size_t inner_polls = 0;
  for (std::size_t col = 0; col < col_vars.size() && rank < rows.size(); ++col) {
    if ((col & 1023) == 0 && detector_past_deadline(deadline)) {
      failure = "deadline exceeded";
      return false;
    }
    const int variable = col_vars[col];
    std::size_t pivot = rows.size();
    for (std::size_t i = rank; i < rows.size(); ++i) {
      if (proof_contains(rows[i].support, variable)) {
        pivot = i;
        break;
      }
    }
    if (pivot == rows.size()) continue;
    std::swap(rows[pivot], rows[rank]);
    for (std::size_t i = rank + 1; i < rows.size(); ++i) {
      if ((++inner_polls & 1023) == 0 && detector_past_deadline(deadline)) {
        failure = "deadline exceeded";
        return false;
      }
      if (!proof_contains(rows[i].support, variable)) continue;
      if (!merge_work(rows[i].support.size(), rows[rank].support.size())) {
        failure = "provenance merge work cap exceeded";
        return false;
      }
      rows[i].support = proof_symdiff(rows[i].support, rows[rank].support);
      rows[i].rhs ^= rows[rank].rhs;
      if (!merge_work(rows[i].prov.size(), rows[rank].prov.size())) {
        failure = "provenance merge work cap exceeded";
        return false;
      }
      rows[i].prov = proof_symdiff(rows[i].prov, rows[rank].prov);
      if (rows[i].prov.size() > opt.max_provenance_per_row) {
        failure = "provenance row cap exceeded";
        return false;
      }
    }
    ++rank;
  }
  const auto check = [&](const std::vector<int>& trial) {
    ProofClause acc;
    int rhs = 0;
    for (const int j : trial) {
      acc = proof_symdiff(acc, supports[static_cast<std::size_t>(j)]);
      rhs ^= rhs_values[static_cast<std::size_t>(j)] ? 1 : 0;
    }
    return acc.empty() && rhs == 1;
  };
  for (const Row& row : rows) {
    if ((++inner_polls & 1023) == 0 && detector_past_deadline(deadline)) {
      failure = "deadline exceeded";
      return false;
    }
    if (!row.support.empty() || row.rhs != 1) continue;
    dependency = row.prov;
    if (detector_past_deadline(deadline)) {
      failure = "deadline exceeded";
      dependency.clear();
      return false;
    }
    if (!check(dependency)) {
      failure = "provenance dependency parity check failed";
      dependency.clear();
      return false;
    }
    bool changed = true;
    while (changed) {
      changed = false;
      for (const int j : std::vector<int>(dependency)) {
        if (detector_past_deadline(deadline)) {
          failure = "deadline exceeded";
          dependency.clear();
          return false;
        }
        std::vector<int> trial;
        for (const int x : dependency)
          if (x != j) trial.push_back(x);
        if (check(trial)) {
          dependency = std::move(trial);
          changed = true;
        }
      }
    }
    return true;
  }
  failure = "no provenance dependency (prim system consistent)";
  dependency.clear();
  return false;
}

// ---------------------------------------------------------------------------
// GF(2) Tier-C producer (integration prototype): tracked dependency
// extraction transliterating the Python prototype's producer semantics
// (gf2_tierc_prototype.py: sparse_eliminate(track_prov=True) FIRST 0=1
// combination by row-order basis insertion with smallest-column pivots,
// then minimize_dep's single snapshot-order greedy-deletion pass). This is
// PRODUCER-side code only and lives solely in this TU: every row it emits
// is untrusted input to certificates/gf2_dep_check.cpp, whose sparse
// elimination is a separate implementation sharing no code with this
// section (seat02 T3). Work charges reuse the XorGaussProofOptions
// provenance caps.
// ---------------------------------------------------------------------------
struct TiercRow {
  ProofClause cols;  // sorted unique column keys (prim: var ids;
                     // super: first-appearance super-variable ids)
  int rhs = 0;
};

// Producer-side inconsistency test over TiercRows (basis insertion, no
// provenance). Sets failure only on deadline/cap aborts.
inline bool tierc_rows_inconsistent(const std::vector<TiercRow>& rows,
                                    const XorGaussProofOptions& opt,
                                    std::uint64_t& work,
                                    DetectorDeadline deadline,
                                    std::string& failure) {
  std::map<int, std::pair<ProofClause, int>> basis;
  for (const TiercRow& row : rows) {
    if (detector_past_deadline(deadline)) {
      failure = "deadline exceeded";
      return false;
    }
    ProofClause cur = row.cols;
    int rhs = row.rhs ? 1 : 0;
    bool inserted = false;
    while (!cur.empty()) {
      work += cur.size();
      if (work > opt.max_provenance_work) {
        failure = "tierc_cap_work_elim";
        return false;
      }
      const int pivot = cur.front();
      const auto it = basis.find(pivot);
      if (it == basis.end()) {
        basis.emplace(pivot, std::make_pair(std::move(cur), rhs));
        inserted = true;
        break;
      }
      work += it->second.first.size();
      if (work > opt.max_provenance_work) {
        failure = "tierc_cap_work_elim";
        return false;
      }
      cur = proof_symdiff(cur, it->second.first);
      rhs ^= it->second.second;
    }
    if (!inserted && cur.empty() && rhs) return true;
  }
  return false;
}

// First 0=1 combination by tracked basis insertion (prototype semantics):
// rows are inserted in order, smallest remaining column is the pivot, and
// the provenance (sorted original row ids) of the FIRST row reducing to
// 0=1 is the dependency candidate, verified by direct symmetric difference.
inline bool tierc_first_dependency(const std::vector<TiercRow>& rows,
                                   const XorGaussProofOptions& opt,
                                   std::uint64_t& work,
                                   DetectorDeadline deadline,
                                   std::vector<int>& dependency,
                                   std::string& failure) {
  struct TiercBasisRow {
    ProofClause cols;
    int rhs = 0;
    std::vector<int> prov;
  };
  std::map<int, TiercBasisRow> basis;
  for (std::size_t i = 0; i < rows.size(); ++i) {
    if ((i & 255) == 0 && detector_past_deadline(deadline)) {
      failure = "deadline exceeded";
      dependency.clear();
      return false;
    }
    ProofClause cur = rows[i].cols;
    int rhs = rows[i].rhs ? 1 : 0;
    std::vector<int> prov{static_cast<int>(i)};
    bool inserted = false;
    while (!cur.empty()) {
      work += cur.size() + prov.size();
      if (work > opt.max_provenance_work) {
        failure = "tierc_cap_work_elim";
        dependency.clear();
        return false;
      }
      const int pivot = cur.front();
      const auto it = basis.find(pivot);
      if (it == basis.end()) {
        basis.emplace(pivot, TiercBasisRow{std::move(cur), rhs, std::move(prov)});
        inserted = true;
        break;
      }
      work += it->second.cols.size() + it->second.prov.size();
      if (work > opt.max_provenance_work) {
        failure = "tierc_cap_work_elim";
        dependency.clear();
        return false;
      }
      cur = proof_symdiff(cur, it->second.cols);
      rhs ^= it->second.rhs;
      prov = proof_symdiff(prov, it->second.prov);
      if (prov.size() > opt.max_provenance_per_row) {
        failure = "tierc_cap_provenance_row";
        dependency.clear();
        return false;
      }
    }
    if (!inserted && cur.empty() && rhs) {
      dependency = prov;
      ProofClause acc;
      int acc_rhs = 0;
      for (const int j : dependency) {
        acc = proof_symdiff(acc, rows[static_cast<std::size_t>(j)].cols);
        acc_rhs ^= rows[static_cast<std::size_t>(j)].rhs ? 1 : 0;
      }
      if (!acc.empty() || acc_rhs != 1) {
        failure = "tierc_dependency_parity_check_failed";
        dependency.clear();
        return false;
      }
      return true;
    }
  }
  failure = "tierc_no_dependency";
  dependency.clear();
  return false;
}

// Prototype minimize_dep semantics: one pass over a snapshot of the combo
// in order; idx is dropped from the current dependency iff the trial
// system (dependency without idx) is still inconsistent.
inline bool tierc_minimize_dependency(const std::vector<TiercRow>& rows,
                                      const XorGaussProofOptions& opt,
                                      std::uint64_t& work,
                                      DetectorDeadline deadline,
                                      const std::vector<int>& combo,
                                      std::vector<int>& dependency,
                                      std::string& failure) {
  dependency = combo;
  for (const int idx : combo) {
    if (detector_past_deadline(deadline)) {
      failure = "deadline exceeded";
      dependency.clear();
      return false;
    }
    if (!std::binary_search(dependency.begin(), dependency.end(), idx)) continue;
    std::vector<int> trial_idx;
    std::vector<TiercRow> trial_rows;
    for (const int j : dependency) {
      if (j == idx) continue;
      trial_idx.push_back(j);
      trial_rows.push_back(rows[static_cast<std::size_t>(j)]);
    }
    std::string trial_failure;
    if (tierc_rows_inconsistent(trial_rows, opt, work, deadline, trial_failure)) {
      dependency = std::move(trial_idx);
    } else if (!trial_failure.empty()) {
      failure = trial_failure;
      dependency.clear();
      return false;
    }
  }
  return true;
}

// Exact cited encoding for one prim equation, selected from its retained
// cluster clause indices: clauses over exactly the equation's (sorted,
// distinct) vars, one per falsifying mask of the single parity class with
// 2^(k-1) distinct masks, first clause id per mask. This is producer-side
// SELECTION only; check_gf2_dep re-derives the equation from the cited
// clauses and rejects anything else.
inline bool tierc_prim_cited(const CnfFormula& cnf, const PrimEquation& eq,
                             std::vector<int>& vars_out,
                             std::vector<int>& cited_out,
                             std::string& failure) {
  vars_out = proof_sorted_unique(eq.vars);
  const std::size_t k = vars_out.size();
  if (k < 2 || k > 12 || vars_out.size() != eq.vars.size() ||
      !eq.clause_indices) {
    failure = "tierc_prim_eq_unsupported";
    return false;
  }
  const std::size_t need = std::size_t{1} << (k - 1);
  std::map<std::uint64_t, int> first_cid_by_mask;
  for (const std::size_t idx : *eq.clause_indices) {
    if (idx >= cnf.size()) continue;
    const std::vector<int>& clause = cnf[idx];
    if (clause.size() != k) continue;
    std::uint64_t mask = 0;
    bool ok = true;
    std::vector<int> cvars;
    cvars.reserve(k);
    for (const int lit : clause) {
      const int v = lit < 0 ? -lit : lit;
      const auto it = std::lower_bound(vars_out.begin(), vars_out.end(), v);
      if (it == vars_out.end() || *it != v) {
        ok = false;
        break;
      }
      cvars.push_back(v);
      if (lit < 0) {
        mask |= std::uint64_t{1} << static_cast<unsigned>(it - vars_out.begin());
      }
    }
    if (!ok) continue;
    std::sort(cvars.begin(), cvars.end());
    if (cvars != vars_out) continue;
    first_cid_by_mask.try_emplace(mask, static_cast<int>(idx));
  }
  std::size_t cnt[2] = {0, 0};
  for (const auto& [mask, cid] : first_cid_by_mask) {
    (void)cid;
    cnt[std::popcount(mask) & 1]++;
  }
  int chosen_parity = -1;
  if (cnt[0] == need && cnt[1] != need) {
    chosen_parity = 0;
  } else if (cnt[1] == need && cnt[0] != need) {
    chosen_parity = 1;
  }
  if (chosen_parity < 0 || (eq.rhs ? 1 : 0) != 1 - chosen_parity) {
    failure = "tierc_prim_no_exact_cited_encoding";
    return false;
  }
  for (const auto& [mask, cid] : first_cid_by_mask) {
    if ((static_cast<int>(std::popcount(mask)) & 1) == chosen_parity) {
      cited_out.push_back(cid);
    }
  }
  std::sort(cited_out.begin(), cited_out.end());
  return true;
}

// Preflight Huffman simulation on supports only: same greedy pair order as
// the real combine (min symdiff, then seq ids), restricted to pairs sharing
// a variable. Fails before any emission when a union exceeds the width cap
// or the sum of 2^|union| over combines exceeds its cap.
inline bool proof_preflight(const std::vector<ProofClause>& supports,
                            const XorGaussProofOptions& opt, std::string& failure,
                            DetectorDeadline deadline =
                                std::chrono::steady_clock::time_point::max()) {
  std::vector<ProofClause> by_seq = supports;
  std::vector<char> alive(by_seq.size(), 1);
  std::size_t alive_count = by_seq.size();
  using Key = std::tuple<std::size_t, std::uint64_t, std::uint64_t>;
  std::set<Key> pq;
  const auto push_pair = [&](std::size_t a, std::size_t b) {
    if (!proof_intersection(by_seq[a], by_seq[b]).empty())
      pq.insert(Key{proof_symdiff(by_seq[a], by_seq[b]).size(),
                static_cast<std::uint64_t>(a), static_cast<std::uint64_t>(b)});
  };
  std::size_t pair_polls = 0;
  for (std::size_t a = 0; a < by_seq.size(); ++a) {
    for (std::size_t b = a + 1; b < by_seq.size(); ++b) {
      if ((++pair_polls & 1023) == 0 && detector_past_deadline(deadline)) {
        failure = "deadline exceeded";
        return false;
      }
      push_pair(a, b);
    }
  }
  std::size_t sum_pow2 = 0;
  while (alive_count > 1) {
    if (detector_past_deadline(deadline)) {
      failure = "deadline exceeded";
      return false;
    }
    bool found = false;
    std::size_t lo = 0, hi = 0;
    while (!pq.empty()) {
      const Key key = *pq.begin();
      pq.erase(pq.begin());
      lo = static_cast<std::size_t>(std::get<1>(key));
      hi = static_cast<std::size_t>(std::get<2>(key));
      if (alive[lo] && alive[hi]) {
        found = true;
        break;
      }
    }
    if (!found) {
      failure = "huffman preflight: no sharing pair remains";
      return false;
    }
    const ProofClause uni =
        proof_sorted_unique([&] {
          ProofClause both = by_seq[lo];
          both.insert(both.end(), by_seq[hi].begin(), by_seq[hi].end());
          return both;
        }());
    if (uni.size() > opt.max_union_width) {
      failure = "huffman preflight: union width cap exceeded";
      return false;
    }
    sum_pow2 += std::size_t{1} << uni.size();
    if (sum_pow2 > opt.max_union_preflight) {
      failure = "huffman preflight: union preflight cap exceeded";
      return false;
    }
    ProofClause newsup = proof_symdiff(by_seq[lo], by_seq[hi]);
    alive[lo] = 0;
    alive[hi] = 0;
    --alive_count;
    by_seq.push_back(std::move(newsup));
    alive.push_back(1);
    const std::size_t fresh = by_seq.size() - 1;
    for (std::size_t k = 0; k + 1 < by_seq.size(); ++k) {
      if ((++pair_polls & 1023) == 0 && detector_past_deadline(deadline)) {
        failure = "deadline exceeded";
        return false;
      }
      if (k == fresh || !alive[k]) continue;
      push_pair(k < fresh ? k : fresh, fresh);
    }
  }
  return true;
}

struct ProofItem {
  ProofClause support;
  int rhs = 0;
  std::vector<int> clauses;  // db indices, distinct contents
};

// Emit the DAG-needed saturation resolvents for the missing targets of one
// item (topo order = saturation creation order) and record each target's
// db index. Already-known clauses (inputs or previously emitted) are reused
// and their ancestors are not emitted.
inline bool materialize_saturation_targets(
    ProofEmission& state, const SaturationResult& sat,
    const std::vector<std::pair<std::size_t, ProofClause>>& missing,
    std::vector<int>& item_dbs, std::string& failure,
    DetectorDeadline deadline = std::chrono::steady_clock::time_point::max()) {
  std::vector<int> materialized(sat.nodes.size(), -1);
  std::size_t node_polls = 0;
  for (std::size_t i = 0; i < sat.nodes.size(); ++i) {
    if ((++node_polls & 1023) == 0 && detector_past_deadline(deadline)) {
      failure = "deadline exceeded";
      return false;
    }
    if (sat.nodes[i].input_db >= 0) {
      materialized[i] = sat.nodes[i].input_db;
    } else {
      const auto it = state.clause_to_db.find(sat.nodes[i].clause);
      if (it != state.clause_to_db.end()) materialized[i] = it->second;
    }
  }
  std::vector<char> needed(sat.nodes.size(), 0);
  std::vector<int> stack;
  for (const auto& entry : missing) {
    const auto it = sat.by_clause.find(entry.second);
    if (it == sat.by_clause.end()) {
      failure = "saturation did not derive a target clause";
      return false;
    }
    if (materialized[static_cast<std::size_t>(it->second)] < 0)
      stack.push_back(it->second);
  }
  while (!stack.empty()) {
    if ((++node_polls & 1023) == 0 && detector_past_deadline(deadline)) {
      failure = "deadline exceeded";
      return false;
    }
    const int id = stack.back();
    stack.pop_back();
    const std::size_t at = static_cast<std::size_t>(id);
    if (needed[at] || materialized[at] >= 0) continue;
    needed[at] = 1;
    if (sat.nodes[at].parent_pos >= 0)
      stack.push_back(sat.nodes[at].parent_pos);
    if (sat.nodes[at].parent_neg >= 0)
      stack.push_back(sat.nodes[at].parent_neg);
  }
  for (std::size_t i = 0; i < sat.nodes.size(); ++i) {
    if ((++node_polls & 1023) == 0 && detector_past_deadline(deadline)) {
      failure = "deadline exceeded";
      return false;
    }
    if (!needed[i] && materialized[i] < 0) continue;
    if (needed[i] && materialized[i] < 0) {
      const SaturationNode& node = sat.nodes[i];
      if (node.parent_pos < 0 || node.parent_neg < 0 ||
          materialized[static_cast<std::size_t>(node.parent_pos)] < 0 ||
          materialized[static_cast<std::size_t>(node.parent_neg)] < 0) {
        failure = "saturation parent not materialized";
        return false;
      }
      const auto it = state.clause_to_db.find(node.clause);
      if (it != state.clause_to_db.end()) {
        materialized[i] = it->second;
        continue;
      }
      const int db = state.emit(node.clause, materialized[static_cast<std::size_t>(
                                                 node.parent_pos)],
                                materialized[static_cast<std::size_t>(
                                    node.parent_neg)]);
      if (state.failed) {
        failure = state.failure;
        return false;
      }
      materialized[i] = db;
    }
  }
  for (const auto& entry : missing) {
    const int node = sat.by_clause.at(entry.second);
    const int db = materialized[static_cast<std::size_t>(node)];
    if (db < 0) {
      failure = "saturation target not materialized";
      return false;
    }
    item_dbs[entry.first] = db;
  }
  return true;
}

// Huffman combine of exact-encoding items by binary resolution. After each
// combine the clause set must equal the expected encoding of the combined
// equation (the invariant from the prototype); a mismatch aborts the proof.
inline bool huffman_combine(ProofEmission& state, std::vector<ProofItem> items,
                            const XorGaussProofOptions& opt, ProofItem& final_item,
                            std::string& failure,
                            DetectorDeadline deadline =
                                std::chrono::steady_clock::time_point::max()) {
  std::vector<ProofItem> by_seq = std::move(items);
  std::vector<char> alive(by_seq.size(), 1);
  std::size_t alive_count = by_seq.size();
  using Key = std::tuple<std::size_t, std::uint64_t, std::uint64_t>;
  std::set<Key> pq;
  const auto push_pair = [&](std::size_t a, std::size_t b) {
    if (!proof_intersection(by_seq[a].support, by_seq[b].support).empty())
      pq.insert(Key{proof_symdiff(by_seq[a].support, by_seq[b].support).size(),
                static_cast<std::uint64_t>(a), static_cast<std::uint64_t>(b)});
  };
  std::size_t pair_polls = 0;
  for (std::size_t a = 0; a < by_seq.size(); ++a) {
    for (std::size_t b = a + 1; b < by_seq.size(); ++b) {
      if ((++pair_polls & 1023) == 0 && detector_past_deadline(deadline)) {
        failure = "deadline exceeded";
        return false;
      }
      push_pair(a, b);
    }
  }
  while (alive_count > 1) {
    if (detector_past_deadline(deadline)) {
      failure = "deadline exceeded";
      return false;
    }
    bool found = false;
    std::size_t lo = 0, hi = 0;
    while (!pq.empty()) {
      const Key key = *pq.begin();
      pq.erase(pq.begin());
      lo = static_cast<std::size_t>(std::get<1>(key));
      hi = static_cast<std::size_t>(std::get<2>(key));
      if (alive[lo] && alive[hi]) {
        found = true;
        break;
      }
    }
    if (!found) {
      failure = "huffman combine: no sharing pair remains";
      return false;
    }
    const ProofItem item_a = by_seq[lo];
    const ProofItem item_b = by_seq[hi];
    const ProofClause shared =
        proof_intersection(item_a.support, item_b.support);
    if (shared.empty()) {
      failure = "huffman combine: disjoint pair selected";
      return false;
    }
    if (proof_sorted_unique(ProofClause(
            [&] {
              ProofClause both = item_a.support;
              both.insert(both.end(), item_b.support.begin(),
                          item_b.support.end());
              return both;
            }()))
            .size() > opt.max_union_width) {
      failure = "huffman combine: union width cap exceeded";
      return false;
    }
    // Dedupe A+B clauses by content, preserving first-occurrence order.
    std::vector<int> cur;
    {
      std::set<ProofClause> seen;
      for (const int db : item_a.clauses) {
        if (seen.insert(state.db[static_cast<std::size_t>(db)]).second)
          cur.push_back(db);
      }
      for (const int db : item_b.clauses) {
        if (seen.insert(state.db[static_cast<std::size_t>(db)]).second)
          cur.push_back(db);
      }
    }
    for (const int var : shared) {
      std::vector<int> pos, neg, rest;
      for (const int db : cur) {
        const ProofClause& clause = state.db[static_cast<std::size_t>(db)];
        if (proof_contains(clause, var)) {
          pos.push_back(db);
        } else if (proof_contains(clause, -var)) {
          neg.push_back(db);
        } else {
          rest.push_back(db);
        }
      }
      std::vector<int> next = rest;
      std::set<ProofClause> next_contents;
      for (const int db : rest)
        next_contents.insert(state.db[static_cast<std::size_t>(db)]);
      for (const int p : pos) {
        for (const int n : neg) {
          if ((++pair_polls & 1023) == 0 && detector_past_deadline(deadline)) {
            failure = "deadline exceeded";
            return false;
          }
          ProofClause resolvent =
              proof_resolvent(state.db[static_cast<std::size_t>(p)],
                              state.db[static_cast<std::size_t>(n)], var);
          if (proof_clause_is_taut(resolvent)) continue;
          if (next_contents.count(resolvent) != 0) continue;
          const auto it = state.clause_to_db.find(resolvent);
          int db = -1;
          if (it != state.clause_to_db.end()) {
            db = it->second;
          } else {
            db = state.emit(resolvent, p, n);
            if (state.failed) {
              failure = state.failure;
              return false;
            }
          }
          next.push_back(db);
          next_contents.insert(std::move(resolvent));
        }
      }
      cur = std::move(next);
    }
    const ProofClause newsup = proof_symdiff(item_a.support, item_b.support);
    const int newrhs = (item_a.rhs ^ item_b.rhs) ? 1 : 0;
    std::set<ProofClause> got;
    for (const int db : cur) got.insert(state.db[static_cast<std::size_t>(db)]);
    const auto expected = proof_expected_encoding(newsup, newrhs);
    const std::set<ProofClause> want(expected.begin(), expected.end());
    if (got != want) {
      failure = "huffman combine: encoding invariant mismatch";
      return false;
    }
    alive[lo] = 0;
    alive[hi] = 0;
    --alive_count;
    by_seq.push_back(ProofItem{newsup, newrhs, cur});
    alive.push_back(1);
    const std::size_t fresh = by_seq.size() - 1;
    for (std::size_t k = 0; k + 1 < by_seq.size(); ++k) {
      if ((++pair_polls & 1023) == 0 && detector_past_deadline(deadline)) {
        failure = "deadline exceeded";
        return false;
      }
      if (k == fresh || !alive[k]) continue;
      push_pair(k, fresh);
    }
  }
  for (std::size_t i = 0; i < by_seq.size(); ++i) {
    if (alive[i]) {
      final_item = by_seq[i];
      return true;
    }
  }
  failure = "huffman combine: no final item";
  return false;
}

}  // namespace

namespace {

inline bool xor_equation_less(const XorEquation& a, const XorEquation& b) {
  if (a.vars.size() != b.vars.size()) return a.vars.size() < b.vars.size();
  if (a.vars != b.vars) return a.vars < b.vars;
  return a.rhs < b.rhs;
}

// Wave 39 derivation from the prim system's row-echelon basis rows (the
// elimination result in analyze_xor_gauss_impl; no new eliminator here).
// Emits (a) basis rows of support <= kmax and (b) pairwise XORs of basis
// rows sharing at least one variable -- so at least one variable cancels,
// exactly one in the common case -- with symmetric-difference support
// <= kmax. Each emitted equation is a GF(2) combination of verified
// prim equations (a basis row, or the XOR of two basis rows, rhs XORed
// likewise), hence a logical consequence of the CNF. Basis rows are
// considered shortest-first; at most max_pairs pairs are examined
// (counted in *pairs_examined_out when non-null), results are deduplicated
// by (sorted vars, rhs), ordered shortest-first, and truncated to
// max_equations.
inline std::vector<XorEquation> derive_equations_from_basis(
    const std::vector<XorEquation>& basis_rows, std::size_t max_equations,
    std::size_t kmax, std::size_t max_pairs,
    std::size_t* pairs_examined_out,
    DetectorDeadline deadline = std::chrono::steady_clock::time_point::max()) {
  if (pairs_examined_out != nullptr) *pairs_examined_out = 0;
  if (max_equations == 0 || kmax == 0 || basis_rows.empty()) return {};

  std::vector<XorEquation> basis;
  basis.reserve(basis_rows.size());
  for (const XorEquation& row : basis_rows) {
    XorEquation normalized;
    normalized.vars = row.vars;
    normalized.rhs = row.rhs ? 1 : 0;
    std::sort(normalized.vars.begin(), normalized.vars.end());
    normalized.vars.erase(
        std::unique(normalized.vars.begin(), normalized.vars.end()),
        normalized.vars.end());
    if (!normalized.vars.empty()) basis.push_back(std::move(normalized));
  }
  std::sort(basis.begin(), basis.end(), xor_equation_less);

  std::vector<XorEquation> candidates;
  std::set<std::pair<std::vector<int>, int>> seen;
  const auto try_add = [&](std::vector<int> vars, int rhs) {
    if (vars.empty() || vars.size() > kmax) return;
    if (seen.emplace(vars, rhs).second)
      candidates.push_back(XorEquation{std::move(vars), rhs});
  };

  for (const XorEquation& row : basis) try_add(row.vars, row.rhs);

  std::size_t examined = 0;
  for (std::size_t i = 0; i < basis.size() && examined < max_pairs; ++i) {
    for (std::size_t j = i + 1; j < basis.size() && examined < max_pairs;
         ++j) {
      ++examined;
      if ((examined & 1023) == 0 && detector_past_deadline(deadline)) return {};
      const XorEquation& a = basis[i];
      const XorEquation& b = basis[j];
      const std::size_t size_diff =
          a.vars.size() > b.vars.size() ? a.vars.size() - b.vars.size()
                                        : b.vars.size() - a.vars.size();
      if (size_diff > kmax) continue;  // symdiff is at least | |a|-|b| |
      std::vector<int> result;
      result.reserve(std::min(kmax, a.vars.size() + b.vars.size()));
      std::size_t x = 0;
      std::size_t y = 0;
      std::size_t common = 0;
      bool too_big = false;
      while (x < a.vars.size() && y < b.vars.size()) {
        if (a.vars[x] < b.vars[y]) {
          result.push_back(a.vars[x++]);
        } else if (b.vars[y] < a.vars[x]) {
          result.push_back(b.vars[y++]);
        } else {
          ++common;
          ++x;
          ++y;
        }
        if (result.size() > kmax) {
          too_big = true;
          break;
        }
      }
      if (too_big) continue;
      while (!too_big && x < a.vars.size()) {
        result.push_back(a.vars[x++]);
        if (result.size() > kmax) too_big = true;
      }
      while (!too_big && y < b.vars.size()) {
        result.push_back(b.vars[y++]);
        if (result.size() > kmax) too_big = true;
      }
      if (too_big || common == 0) continue;
      try_add(std::move(result), (a.rhs ? 1 : 0) ^ (b.rhs ? 1 : 0));
    }
  }
  if (pairs_examined_out != nullptr) *pairs_examined_out = examined;

  std::sort(candidates.begin(), candidates.end(), xor_equation_less);
  if (candidates.size() > max_equations) candidates.resize(max_equations);
  return candidates;
}

// Shared implementation of analyze_xor_gauss; optionally also returns the
// verified window equations (used by the DEFINE+GAUSS super proof builder).
// Detection/elimination logic is unchanged from the pre-wave-26 analyze.
// Derivation (wave 39) is opt-in: max_derived_equations=0 (the default at
// every existing call site) skips basis extraction and pair search, so
// the historical behavior -- including both proof paths -- is unchanged.
XorGaussResult analyze_xor_gauss_impl(const synsat::CnfFormula& cnf,
                                      std::vector<XorGaussEquation>* window_out,
                                      std::size_t max_derived_equations = 0,
                                      std::size_t derived_kmax = 6,
                                      std::size_t derived_max_pairs = 200000,
                                      DetectorDeadline deadline =
                                          std::chrono::steady_clock::time_point::max()) {
  XorGaussResult result;
  std::vector<XorGaussEquation> equations;
  constexpr std::size_t kMaxWindowClauses = 24;
  constexpr std::size_t kClauseVisitBudget = 2000000;
  // Cap windows tried at the visit budget when 8*|cnf| would exceed it on
  // huge inputs (P2-3); charging-only, acceptance semantics unchanged.
  const std::size_t window_budget =
      std::min(cnf.size() * 8, kClauseVisitBudget);
  std::size_t clause_visits = 0;
  std::size_t windows_tried = 0;

  for (std::size_t l = 0; l < cnf.size();) {
    if ((windows_tried & 63) == 0 && detector_past_deadline(deadline))
      return XorGaussResult{};
    if (clause_visits > kClauseVisitBudget || windows_tried > window_budget) break;
    ++windows_tried;
    // Grow the maximal window [l, r) with at most 6 distinct variables and at
    // most 24 clauses. A clause that would introduce a 7th variable ends it.
    std::array<int, 6> vars{};
    int nvars = 0;
    std::size_t r = l;
    bool budget_exceeded = false;
    while (r < cnf.size() && r - l < kMaxWindowClauses) {
      if (++clause_visits > kClauseVisitBudget) {
        budget_exceeded = true;
        break;
      }
      std::array<int, 6> added{};
      int nadded = 0;
      bool fits = true;
      for (const int literal : cnf[r]) {
        const int variable = literal < 0 ? -literal : literal;
        bool known = false;
        for (int i = 0; i < nvars && !known; ++i) known = vars[static_cast<std::size_t>(i)] == variable;
        for (int i = 0; i < nadded && !known; ++i)
          known = added[static_cast<std::size_t>(i)] == variable;
        if (known) continue;
        if (nvars + nadded >= 6) {
          fits = false;
          break;
        }
        added[static_cast<std::size_t>(nadded++)] = variable;
      }
      if (!fits) break;
      for (int i = 0; i < nadded; ++i)
        vars[static_cast<std::size_t>(nvars++)] = added[static_cast<std::size_t>(i)];
      ++r;
    }
    if (budget_exceeded) break;

    bool verified = false;
    if (nvars == 6 && r > l) {
      const auto position_of = [&](int variable) {
        for (int i = 0; i < 6; ++i)
          if (vars[static_cast<std::size_t>(i)] == variable) return i;
        return -1;
      };
      // Lazily cached block truth table over the 64 assignments of vars[0..5]:
      // assignment bit i is the value of variable vars[i]. The block is the
      // conjunction of its clauses: every clause must be satisfied.
      std::array<signed char, 64> block_sat{};
      block_sat.fill(-1);
      // P2-3: window verification literal-checks are charged to the same
      // clause_visits budget as window growing. A computation that crosses
      // the budget still completes (and caches) correctly; the pairing
      // search then abandons this window without accepting an equation, so
      // partial coverage stays fail-open exactly as before.
      bool verification_budget_exceeded = false;
      const auto block_satisfied = [&](int assignment) {
        signed char& cached = block_sat[static_cast<std::size_t>(assignment)];
        if (cached != -1) return cached != 0;
        bool satisfied = true;
        for (std::size_t ci = l; ci < r && satisfied; ++ci) {
          bool clause_sat = false;
          for (const int literal : cnf[ci]) {
            ++clause_visits;  // P2-3: charge each verification literal-check
            const int pos = position_of(literal < 0 ? -literal : literal);
            const bool value = ((assignment >> pos) & 1) != 0;
            if ((literal > 0 && value) || (literal < 0 && !value)) {
              clause_sat = true;
              break;
            }
          }
          satisfied = clause_sat;
        }
        cached = satisfied ? 1 : 0;
        return satisfied;
      };

      // All 15 pairings of indices {0..5} into 3 unordered pairs: fix the
      // partner of 0, then the partner of the smallest remaining index.
      for (int partner0 = 1; partner0 < 6 && !verified &&
           !verification_budget_exceeded; ++partner0) {
        std::array<int, 4> rest{};
        int nrest = 0;
        for (int i = 0; i < 6; ++i)
          if (i != 0 && i != partner0) rest[static_cast<std::size_t>(nrest++)] = i;
        for (int partner1 = 1; partner1 < 4 && !verified &&
             !verification_budget_exceeded; ++partner1) {
          std::array<int, 2> last{};
          int nlast = 0;
          for (int i = 0; i < 4; ++i)
            if (i != 0 && i != partner1)
              last[static_cast<std::size_t>(nlast++)] = rest[static_cast<std::size_t>(i)];
          const std::array<std::pair<int, int>, 3> pairs{
              {{0, partner0}, {rest[0], rest[static_cast<std::size_t>(partner1)]}, {last[0], last[1]}}};
          bool match0 = true;  // block_sat <=> (xor == 0)
          bool match1 = true;  // block_sat <=> (xor == 1)
          for (int assignment = 0; assignment < 64; ++assignment) {
            int xorsum = 0;
            for (const auto& [pi, pj] : pairs) {
              const int ori = ((assignment >> pi) & 1) | ((assignment >> pj) & 1);
              xorsum ^= ori;
            }
            const bool sat = block_satisfied(assignment);
            if (clause_visits > kClauseVisitBudget) {
              verification_budget_exceeded = true;
              break;  // abandon pairing; acceptance below is guarded by the flag
            }
            if (sat != (xorsum == 0)) match0 = false;
            if (sat != (xorsum != 0)) match1 = false;
            if (!match0 && !match1) break;
          }
          if ((match0 || match1) && !verification_budget_exceeded) {
            XorGaussEquation equation;
            equation.rhs = match1 ? 1 : 0;
            for (std::size_t k = 0; k < 3; ++k) {
              int a = vars[static_cast<std::size_t>(pairs[k].first)];
              int b = vars[static_cast<std::size_t>(pairs[k].second)];
              if (a > b) std::swap(a, b);
              equation.supers[k] = {a, b};
            }
            std::sort(equation.supers.begin(), equation.supers.end());
            std::vector<std::size_t> window_indices;
            for (std::size_t ci = l; ci < r; ++ci) window_indices.push_back(ci);
            equation.clause_indices =
                std::make_shared<const std::vector<std::size_t>>(
                    std::move(window_indices));
            equations.push_back(equation);
            verified = true;
          }
        }
      }
    }
    // Verified: jump past the block. Otherwise slide by one clause; l reaches
    // every block boundary eventually, so a missed alignment only loses that
    // block, never soundness.
    l = verified ? r : l + 1;
  }

  result.ge_det_visits_win = clause_visits;
  if (clause_visits > kClauseVisitBudget) ++result.ge_abstain_cap_visits_win;
  if (window_out != nullptr) *window_out = equations;
  result.blocks = equations.size();
  bool window_inconsistent = false;
  if (detector_past_deadline(deadline)) return XorGaussResult{};
  if (!equations.empty()) {
  // GF(2) elimination over the distinct super-variables of verified equations.
  std::unordered_map<std::uint64_t, int> column_of;
  column_of.reserve(equations.size() * 3);
  const auto column_for = [&](const std::pair<int, int>& super) {
    const std::uint64_t key = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(super.first)) << 32) |
                              static_cast<std::uint32_t>(super.second);
    const auto [it, inserted] = column_of.try_emplace(
        key, static_cast<int>(column_of.size()));
    (void)inserted;
    return it->second;
  };
  for (std::size_t ei = 0; ei < equations.size(); ++ei) {
    if ((ei & 1023) == 0 && detector_past_deadline(deadline)) return XorGaussResult{};
    const auto& equation = equations[ei];
    for (const auto& super : equation.supers) (void)column_for(super);
  }
  const std::size_t cols = column_of.size();
  const std::size_t words = (cols + 63) / 64;
  result.super_vars = cols;
  if (gf2_matrix_skip_logged("window system", equations.size(), cols)) {
    ++result.ge_abstain_matrix_cap;
    // Dense matrix over cap: skip window GF(2); window_inconsistent stays
    // false (unavailable, fail-open -- the prim system below still runs).
  } else {
  std::vector<std::vector<std::uint64_t>> rows(equations.size(),
                                               std::vector<std::uint64_t>(words, 0));
  std::vector<char> rhs(equations.size(), 0);
  for (std::size_t i = 0; i < equations.size(); ++i) {
    if ((i & 1023) == 0 && detector_past_deadline(deadline)) return XorGaussResult{};
    for (const auto& super : equations[i].supers) {
      const std::size_t col = static_cast<std::size_t>(column_for(super));
      rows[i][col / 64] ^= std::uint64_t{1} << (col % 64);
    }
    rhs[i] = equations[i].rhs ? 1 : 0;
  }
  result.super_vars = cols;
  std::size_t rank = 0;
  for (std::size_t col = 0; col < cols && rank < rows.size(); ++col) {
    if ((col & 1023) == 0 && detector_past_deadline(deadline)) return XorGaussResult{};
    std::size_t pivot = rows.size();
    for (std::size_t i = rank; i < rows.size(); ++i) {
      ++result.ge_rows_touched;  // pivot-scan examination
      if ((rows[i][col / 64] >> (col % 64)) & 1) {
        pivot = i;
        break;
      }
    }
    if (pivot == rows.size()) continue;
    std::swap(rows[pivot], rows[rank]);
    std::swap(rhs[pivot], rhs[rank]);
    for (std::size_t i = rank + 1; i < rows.size(); ++i) {
      if (!((rows[i][col / 64] >> (col % 64)) & 1)) continue;
      ++result.ge_rows_touched;  // XOR-eliminated row
      for (std::size_t w = 0; w < words; ++w) {
        ++result.ge_wordops;
        result.ge_row_entries_scanned +=
            static_cast<std::size_t>(std::popcount(rows[i][w]));
        rows[i][w] ^= rows[rank][w];
      }
      rhs[i] ^= rhs[rank];
    }
    ++rank;
  }
  result.rank = rank;
  for (std::size_t i = 0; i < rows.size(); ++i) {
    if ((i & 1023) == 0 && detector_past_deadline(deadline)) return XorGaussResult{};
    bool all_zero = true;
    for (const std::uint64_t w : rows[i]) {
      ++result.ge_wordops;
      all_zero = all_zero && w == 0;
    }
    if (all_zero && rhs[i]) window_inconsistent = true;
  }
  }  // else (window matrix within cap)
  }  // if (!equations.empty())

  // Primitive-affine system: order-invariant varset/subset clusters over the
  // same clause list, eliminated over GF(2) with primitive-variable columns.
  // Runs even when the window system found nothing (e.g. shuffled encodings).
  if (detector_past_deadline(deadline)) return XorGaussResult{};
  bool prim_cap_visits = false;
  std::vector<PrimRecord> prim_records =
      detect_prim_records(cnf, deadline, &result.ge_det_visits_prim, &prim_cap_visits);
  if (prim_cap_visits) ++result.ge_abstain_cap_visits_prim;
  if (detector_past_deadline(deadline)) return XorGaussResult{};
  std::vector<PrimEquation> prim_equations;
  for (PrimRecord& record : prim_records)
    for (PrimEquation& equation : record.equations)
      prim_equations.push_back(std::move(equation));
  result.prim_blocks = prim_equations.size();
  bool prim_inconsistent = false;
  std::vector<XorEquation> prim_basis_rows;  // wave 39, only when enabled
  if (!prim_equations.empty()) {
    std::unordered_map<int, int> prim_column_of;
    prim_column_of.reserve(prim_equations.size() * 2);
    const auto prim_column_for = [&](int variable) {
      const auto [it, inserted] = prim_column_of.try_emplace(
          variable, static_cast<int>(prim_column_of.size()));
      (void)inserted;
      return it->second;
    };
    for (std::size_t ei = 0; ei < prim_equations.size(); ++ei) {
      if ((ei & 1023) == 0 && detector_past_deadline(deadline)) return XorGaussResult{};
      const auto& equation = prim_equations[ei];
      for (const int variable : equation.vars) (void)prim_column_for(variable);
    }
    const std::size_t prim_cols = prim_column_of.size();
    const std::size_t prim_words = (prim_cols + 63) / 64;
    result.prim_vars = prim_cols;
    if (gf2_matrix_skip_logged("prim system", prim_equations.size(), prim_cols)) {
      ++result.ge_abstain_matrix_cap;
      // Dense matrix over cap: skip prim GF(2); prim_inconsistent stays
      // false and prim_basis_rows stays empty (unavailable, fail-open:
      // no derivation is claimed from an uneliminated system).
    } else {
    std::vector<std::vector<std::uint64_t>> prim_rows(
        prim_equations.size(), std::vector<std::uint64_t>(prim_words, 0));
    std::vector<char> prim_rhs(prim_equations.size(), 0);
    for (std::size_t i = 0; i < prim_equations.size(); ++i) {
      if ((i & 1023) == 0 && detector_past_deadline(deadline)) return XorGaussResult{};
      for (const int variable : prim_equations[i].vars) {
        const std::size_t col = static_cast<std::size_t>(prim_column_for(variable));
        prim_rows[i][col / 64] ^= std::uint64_t{1} << (col % 64);
      }
      prim_rhs[i] = prim_equations[i].rhs ? 1 : 0;
    }
    result.prim_vars = prim_cols;
    std::size_t prim_rank = 0;
    for (std::size_t col = 0; col < prim_cols && prim_rank < prim_rows.size(); ++col) {
      if ((col & 1023) == 0 && detector_past_deadline(deadline)) return XorGaussResult{};
      std::size_t pivot = prim_rows.size();
      for (std::size_t i = prim_rank; i < prim_rows.size(); ++i) {
        ++result.ge_rows_touched;  // pivot-scan examination
        if ((prim_rows[i][col / 64] >> (col % 64)) & 1) {
          pivot = i;
          break;
        }
      }
      if (pivot == prim_rows.size()) continue;
      std::swap(prim_rows[pivot], prim_rows[prim_rank]);
      std::swap(prim_rhs[pivot], prim_rhs[prim_rank]);
      for (std::size_t i = prim_rank + 1; i < prim_rows.size(); ++i) {
        if (!((prim_rows[i][col / 64] >> (col % 64)) & 1)) continue;
        ++result.ge_rows_touched;  // XOR-eliminated row
        for (std::size_t w = 0; w < prim_words; ++w) {
          ++result.ge_wordops;
          result.ge_row_entries_scanned +=
              static_cast<std::size_t>(std::popcount(prim_rows[i][w]));
          prim_rows[i][w] ^= prim_rows[prim_rank][w];
        }
        prim_rhs[i] ^= prim_rhs[prim_rank];
      }
      ++prim_rank;
    }
    result.prim_rank = prim_rank;
    for (std::size_t i = 0; i < prim_rows.size(); ++i) {
      if ((i & 1023) == 0 && detector_past_deadline(deadline)) return XorGaussResult{};
      bool all_zero = true;
      for (const std::uint64_t w : prim_rows[i]) {
        ++result.ge_wordops;
        all_zero = all_zero && w == 0;
      }
      if (all_zero && prim_rhs[i]) prim_inconsistent = true;
    }
    // Wave 39: retain the row-echelon basis rows (the first prim_rank
    // rows after the elimination above) for derivation. Only when the
    // caller enabled derivation and this system is consistent; the
    // window system must also be consistent for anything to be emitted
    // (checked again at the end, where overall consistency is known).
    if (max_derived_equations > 0 && !prim_inconsistent &&
        !window_inconsistent) {
      std::vector<int> column_var(prim_cols, 0);
      for (const auto& [variable, col] : prim_column_of)
        column_var[static_cast<std::size_t>(col)] = variable;
      prim_basis_rows.reserve(prim_rank);
      for (std::size_t i = 0; i < prim_rank; ++i) {
        if ((i & 1023) == 0 && detector_past_deadline(deadline)) return XorGaussResult{};
        XorEquation equation;
        equation.rhs = prim_rhs[i] ? 1 : 0;
        for (std::size_t w = 0; w < prim_words; ++w) {
          std::uint64_t word = prim_rows[i][w];
          while (word != 0) {
            const int bit = std::countr_zero(word);
            equation.vars.push_back(
                column_var[w * 64 + static_cast<std::size_t>(bit)]);
            word &= word - 1;
          }
        }
        std::sort(equation.vars.begin(), equation.vars.end());
        if (!equation.vars.empty())
          prim_basis_rows.push_back(std::move(equation));
      }
    }
    }  // else (prim matrix within cap)
  }
  if (detector_past_deadline(deadline)) return XorGaussResult{};
  result.prim_inconsistent = prim_inconsistent;
  result.inconsistent = window_inconsistent || prim_inconsistent;
  if (!result.inconsistent && max_derived_equations > 0 &&
      !prim_basis_rows.empty()) {
    result.derived_equations = derive_equations_from_basis(
        prim_basis_rows, max_derived_equations, derived_kmax,
        derived_max_pairs, &result.derived_pairs_examined, deadline);
  }
  if (detector_past_deadline(deadline)) return XorGaussResult{};
  return result;
}

}  // namespace

XorGaussResult analyze_xor_gauss(const synsat::CnfFormula& cnf,
                                 std::size_t max_derived_equations,
                                 std::size_t derived_kmax,
                                 std::size_t derived_max_pairs,
                                 std::chrono::steady_clock::time_point deadline,
                                 const std::atomic<bool>* cancel) {
  return analyze_xor_gauss_impl(cnf, nullptr, max_derived_equations,
                                derived_kmax, derived_max_pairs,
                                DetectorDeadline(deadline, cancel));
}

void append_equations_as_clauses(const std::vector<XorEquation>& equations,
                                 std::vector<std::vector<int>>& out_clauses,
                                 std::size_t max_clauses,
                                 std::size_t kmax_materialize) {
  std::size_t appended = 0;
  for (const XorEquation& equation : equations) {
    // Normalize: positive vars only, sorted, repeated vars cancel pairs.
    std::vector<int> sorted;
    sorted.reserve(equation.vars.size());
    for (const int variable : equation.vars)
      if (variable > 0) sorted.push_back(variable);
    std::sort(sorted.begin(), sorted.end());
    std::vector<int> vars;
    vars.reserve(sorted.size());
    for (const int variable : sorted) {
      if (!vars.empty() && vars.back() == variable) {
        vars.pop_back();
      } else {
        vars.push_back(variable);
      }
    }
    const std::size_t k = vars.size();
    if (k == 0 || k > kmax_materialize || k >= 63) continue;
    const std::size_t block = std::size_t{1} << (k - 1);  // 2^(k-1)
    if (block > max_clauses - appended) break;  // no partial encoding
    const int rhs = (equation.rhs & 1) != 0 ? 1 : 0;
    const unsigned long long total = 1ULL << k;
    for (unsigned long long mask = 0; mask < total; ++mask) {
      if ((std::popcount(mask) & 1) == rhs) continue;  // parity holds
      std::vector<int> clause;
      clause.reserve(k);
      for (std::size_t i = 0; i < k; ++i) {
        const bool value = ((mask >> i) & 1ULL) != 0ULL;
        clause.push_back(value ? -vars[i] : vars[i]);
      }
      out_clauses.push_back(std::move(clause));
      ++appended;
    }
  }
}

FeatureTransformResult analyze_feature_transform(
    const CnfFormula& cnf, int declared_variables,
    std::chrono::steady_clock::time_point deadline,
    const std::atomic<bool>* cancel) {
  return build_feature_transform(cnf, declared_variables,
                                DetectorDeadline(deadline, cancel));
}

XorGaussProofResult build_xor_gauss_prim_proof(
    const CnfFormula& cnf, const XorGaussProofOptions& options) {
  XorGaussProofResult result;
  const DetectorDeadline deadline(options.deadline);
  try {
    // Entry poll: an already-past deadline aborts before any work (the
    // tiny-deadline unit smoke relies on this being deterministic).
    if (detector_past_deadline(deadline)) {
      result.deadline_exceeded = true;
      result.failure = "deadline exceeded";
      return result;
    }
    std::vector<PrimRecord> records = detect_prim_records(cnf, deadline);
    if (detector_past_deadline(deadline)) {
      result.deadline_exceeded = true;
      result.failure = "deadline exceeded";
      return result;
    }
    std::vector<PrimEquation> eqs;
    for (PrimRecord& record : records)
      for (PrimEquation& equation : record.equations)
        eqs.push_back(std::move(equation));
    if (eqs.empty()) return result;
    result.prim_inconsistent = prim_inconsistent_bitset(eqs, deadline);
    if (detector_past_deadline(deadline)) {
      result.deadline_exceeded = true;
      result.failure = "deadline exceeded";
      return result;
    }
    if (!result.prim_inconsistent) return result;

    std::vector<ProofClause> supports;
    std::vector<int> rhs_values;
    supports.reserve(eqs.size());
    rhs_values.reserve(eqs.size());
    std::size_t built = 0;
    for (const PrimEquation& equation : eqs) {
      if ((++built & 1023) == 0 && detector_past_deadline(deadline)) {
        result.deadline_exceeded = true;
        result.failure = "deadline exceeded";
        return result;
      }
      supports.push_back(proof_sorted_unique(equation.vars));
      rhs_values.push_back(equation.rhs ? 1 : 0);
    }

    std::vector<int> dependency;
    if (!provenance_dependency(supports, rhs_values, options, dependency,
                               result.failure, deadline)) {
      if (detector_past_deadline(deadline)) result.deadline_exceeded = true;
      return result;
    }
    result.dependency_size = dependency.size();

    std::vector<ProofClause> dep_supports;
    for (const int j : dependency)
      dep_supports.push_back(supports[static_cast<std::size_t>(j)]);
    if (!proof_preflight(dep_supports, options, result.failure, deadline)) {
      if (detector_past_deadline(deadline)) result.deadline_exceeded = true;
      return result;
    }

    ProofEmission state(options);
    state.input_clauses = cnf.size();
    state.db.reserve(cnf.size());
    std::vector<ProofClause> norm(cnf.size());
    std::vector<char> taut(cnf.size(), 0);
    for (std::size_t i = 0; i < cnf.size(); ++i) {
      if ((i & 1023) == 0 && detector_past_deadline(deadline)) {
        result.deadline_exceeded = true;
        result.failure = "deadline exceeded";
        return result;
      }
      bool is_taut = false;
      norm[i] = normalize_proof_clause(cnf[i], is_taut);
      taut[i] = is_taut ? 1 : 0;
      state.db.push_back(norm[i]);
      // Tautological inputs are excluded from the proof database map; their
      // ordinals remain reserved in the numbering.
      if (!is_taut) state.clause_to_db.emplace(norm[i], static_cast<int>(i));
    }

    std::map<const std::vector<std::size_t>*, SaturationResult> sat_cache;
    std::vector<ProofItem> items;
    items.reserve(dependency.size());
    for (const int j : dependency) {
      if (detector_past_deadline(deadline)) {
        result.deadline_exceeded = true;
        result.failure = "deadline exceeded";
        return result;
      }
      const PrimEquation& equation = eqs[static_cast<std::size_t>(j)];
      if (!equation.clause_indices) {
        result.failure = "prim equation without retained clause indices";
        return result;
      }
      const ProofClause& support = supports[static_cast<std::size_t>(j)];
      const int rhs = rhs_values[static_cast<std::size_t>(j)];
      if (support.size() > 20) {  // prim supports are <= 6; 2^w guard
        result.failure = "dependency equation support exceeds proof width cap";
        return result;
      }
      const std::vector<ProofClause> targets =
          proof_expected_encoding(support, rhs);
      std::map<ProofClause, int> cluster_map;
      for (const std::size_t idx : *equation.clause_indices) {
        if (taut[idx] || cluster_map.count(norm[idx]) != 0) continue;
        cluster_map.emplace(norm[idx], static_cast<int>(idx));
      }
      std::vector<int> item_dbs(targets.size(), -1);
      std::vector<std::pair<std::size_t, ProofClause>> missing;
      for (std::size_t t = 0; t < targets.size(); ++t) {
        const auto cit = cluster_map.find(targets[t]);
        if (cit != cluster_map.end()) {
          item_dbs[t] = cit->second;
          continue;
        }
        const auto git = state.clause_to_db.find(targets[t]);
        if (git != state.clause_to_db.end()) {
          item_dbs[t] = git->second;
          continue;
        }
        missing.emplace_back(t, targets[t]);
      }
      if (!missing.empty()) {
        const auto key = equation.clause_indices.get();
        auto cached = sat_cache.find(key);
        if (cached == sat_cache.end()) {
          cached = sat_cache
                         .emplace(key, build_saturation(norm, taut,
                                                        *equation.clause_indices,
                                                        options, deadline))
                         .first;
        }
        if (cached->second.failed) {
          result.failure = cached->second.failure;
          if (cached->second.failure == "deadline exceeded")
            result.deadline_exceeded = true;
          return result;
        }
        if (!materialize_saturation_targets(state, cached->second, missing,
                                            item_dbs, result.failure, deadline)) {
          if (detector_past_deadline(deadline)) result.deadline_exceeded = true;
          return result;
        }
      }
      // Exact-encoding invariant for the initial item.
      {
        std::set<ProofClause> got;
        for (const int db : item_dbs) {
          if (db < 0 || static_cast<std::size_t>(db) >= state.db.size() ||
              !got.insert(state.db[static_cast<std::size_t>(db)]).second) {
            result.failure = "initial item invariant mismatch";
            return result;
          }
        }
        const std::set<ProofClause> want(targets.begin(), targets.end());
        if (got != want) {
          result.failure = "initial item invariant mismatch";
          return result;
        }
      }
      items.push_back(ProofItem{support, rhs, item_dbs});
    }

    ProofItem final_item;
    if (!huffman_combine(state, std::move(items), options, final_item,
                         result.failure, deadline)) {
      if (detector_past_deadline(deadline)) result.deadline_exceeded = true;
      return result;
    }
    if (!final_item.support.empty() || final_item.rhs != 1 ||
        final_item.clauses.size() != 1 ||
        !state.db[static_cast<std::size_t>(final_item.clauses[0])].empty()) {
      result.failure = "final item is not the empty clause";
      return result;
    }
    if (detector_past_deadline(deadline)) {
      result.deadline_exceeded = true;
      result.failure = "deadline exceeded";
      return result;
    }
    // Self-check inside the same deadline (check_lrup_steps polls it every
    // 1024 steps): the builder+check total stays within the caller's slice.
    const LrupCheckResult check =
        check_lrup_steps(cnf, state.log, {}, options.deadline);
    if (!check.ok || !check.refuted) {
      if (check.message == "deadline exceeded") {
        result.deadline_exceeded = true;
        result.failure = "deadline exceeded";
        return result;
      }
      result.failure = "LRUP self-check failed: " +
                       (check.message.empty() ? std::string("not refuted")
                                              : check.message);
      return result;
    }
    result.proof_available = true;
    result.proof = std::move(state.log);
    result.resolvents = state.resolvents;
    result.failure.clear();
    return result;
  } catch (const std::exception& error) {
    result.proof_available = false;
    result.proof.clear();
    result.failure = std::string("exception: ") + error.what();
    return result;
  }
}

XorGaussSuperProofResult build_xor_gauss_super_proof(
    const CnfFormula& cnf, const XorGaussProofOptions& options,
    int declared_variables) {
  XorGaussSuperProofResult result;
  // Caps mirroring the checker's gauss grammar (Replay::add_gauss); the
  // provenance caps come from XorGaussProofOptions. The checker's
  // proof-wide aggregate budgets (kMaxGaussAggregateScannedClauses /
  // kMaxGaussAggregateEvaluatedAssignments in lrup_check.hpp) are
  // single-sourced there and enforced by the self-check below; the
  // builder's own per-equation caps here are unchanged.
  constexpr std::size_t kMaxGaussEquations = 100000;
  constexpr std::size_t kMaxGaussSupersPerEquation = 64;
  constexpr std::size_t kMaxGaussPrims = 12;
  constexpr std::size_t kMaxSuperDefines = 1000000;
  constexpr std::size_t kMaxSuperTextBytes = 67108864;
  const DetectorDeadline deadline(options.deadline);
  try {
    // Entry poll (see the prim builder): deterministic tiny-deadline abort.
    if (detector_past_deadline(deadline)) {
      result.deadline_exceeded = true;
      result.failure = "deadline exceeded";
      return result;
    }
    std::vector<XorGaussEquation> equations;
    (void)analyze_xor_gauss_impl(cnf, &equations, 0, 6, 200000, deadline);
    if (detector_past_deadline(deadline)) {
      result.deadline_exceeded = true;
      result.failure = "deadline exceeded";
      return result;
    }
    if (equations.empty()) return result;

    // Column ids for distinct super-variables, in first-appearance order
    // (the same order analyze_xor_gauss eliminates in). Each support is
    // the toggle-accumulated set of its supers' columns.
    std::map<std::pair<int, int>, int> column_of_super;
    const auto column_for = [&](const std::pair<int, int>& super) {
      const auto [it, inserted] = column_of_super.try_emplace(
          super, static_cast<int>(column_of_super.size()));
      (void)inserted;
      return it->second;
    };
    std::vector<ProofClause> supports;
    std::vector<int> rhs_values;
    supports.reserve(equations.size());
    rhs_values.reserve(equations.size());
    std::size_t built = 0;
    for (const XorGaussEquation& equation : equations) {
      if ((++built & 1023) == 0 && detector_past_deadline(deadline)) {
        result.deadline_exceeded = true;
        result.failure = "deadline exceeded";
        return result;
      }
      ProofClause support;
      for (const auto& super : equation.supers)
        support = proof_symdiff(support, ProofClause{column_for(super)});
      supports.push_back(std::move(support));
      rhs_values.push_back(equation.rhs ? 1 : 0);
    }

    result.super_inconsistent =
        supports_inconsistent_bitset(supports, rhs_values, deadline);
    if (detector_past_deadline(deadline)) {
      result.deadline_exceeded = true;
      result.failure = "deadline exceeded";
      return result;
    }
    if (!result.super_inconsistent) return result;  // consistent: no failure

    std::vector<int> dependency;
    if (!provenance_dependency(supports, rhs_values, options, dependency,
                               result.failure, deadline)) {
      if (detector_past_deadline(deadline)) result.deadline_exceeded = true;
      result.text.clear();
      return result;
    }
    result.dependency_size = dependency.size();
    if (dependency.size() > kMaxGaussEquations) {
      result.failure = "super dependency exceeds gauss equation cap";
      return result;
    }

    // Fresh aux ids above max(declared vars, max clause var), allocated in
    // dependency order for supers occurring in D only.
    long long base = declared_variables > 0 ? declared_variables : 0;
    std::size_t scanned = 0;
    for (const auto& clause : cnf) {
      if ((++scanned & 1023) == 0 && detector_past_deadline(deadline)) {
        result.deadline_exceeded = true;
        result.failure = "deadline exceeded";
        return result;
      }
      for (const int literal : clause) {
        const long long variable =
            literal > 0 ? literal : -(static_cast<long long>(literal));
        if (variable > base) base = variable;
      }
    }
    std::map<std::pair<int, int>, int> aux_of_super;
    struct SuperDefine {
      int aux = 0;
      int a = 0;
      int b = 0;
    };
    std::vector<SuperDefine> defines;
    std::size_t allocated = 0;
    for (const int j : dependency) {
      if ((++allocated & 1023) == 0 && detector_past_deadline(deadline)) {
        result.deadline_exceeded = true;
        result.failure = "deadline exceeded";
        return result;
      }
      const XorGaussEquation& equation = equations[static_cast<std::size_t>(j)];
      if (equation.supers.size() > kMaxGaussSupersPerEquation) {
        result.failure = "super dependency equation exceeds supers cap";
        return result;
      }
      // Primitive variables of this equation (its supers' pairs): the
      // checker rejects more than kMaxGaussPrims per equation.
      std::set<int> prims;
      for (const auto& super : equation.supers) {
        prims.insert(super.first);
        prims.insert(super.second);
      }
      if (prims.size() > kMaxGaussPrims) {
        result.failure = "super dependency equation exceeds primitive cap";
        return result;
      }
      for (const auto& super : equation.supers) {
        if (aux_of_super.count(super) != 0) continue;
        if (base >= std::numeric_limits<int>::max() ||
            defines.size() >= kMaxSuperDefines) {
          result.failure = "super aux variable cap exceeded";
          return result;
        }
        const int aux = static_cast<int>(++base);
        aux_of_super.emplace(super, aux);
        defines.push_back(SuperDefine{aux, super.first, super.second});
      }
    }
    result.supers = defines.size();

    // Render the text certificate exactly as the prototype emitter does:
    // a comment line, one OR define per aux in allocation order, then a
    // single gauss line with unsigned aux literals and equation rhs values
    // (window supers are ORs of their pairs by construction, and each
    // GF(2) coefficient is 1, i.e. a positive literal).
    std::string text = "c gauss-certificate 1\n";
    std::size_t rendered = 0;
    for (const SuperDefine& def : defines) {
      if ((++rendered & 1023) == 0 && detector_past_deadline(deadline)) {
        result.deadline_exceeded = true;
        result.failure = "deadline exceeded";
        result.text.clear();
        return result;
      }
      text += "define ";
      text += std::to_string(def.aux);
      text += " or ";
      text += std::to_string(def.a);
      text += " ";
      text += std::to_string(def.b);
      text += "\n";
    }
    text += "gauss ";
    text += std::to_string(dependency.size());
    for (const int j : dependency) {
      if ((++rendered & 1023) == 0 && detector_past_deadline(deadline)) {
        result.deadline_exceeded = true;
        result.failure = "deadline exceeded";
        result.text.clear();
        return result;
      }
      const XorGaussEquation& equation = equations[static_cast<std::size_t>(j)];
      text += " ";
      text += std::to_string(equation.rhs ? 1 : 0);
      text += " ";
      text += std::to_string(equation.supers.size());
      for (const auto& super : equation.supers) {
        text += " ";
        text += std::to_string(aux_of_super.at(super));
      }
    }
    text += " 0\n";
    if (text.size() > kMaxSuperTextBytes) {
      result.failure = "super certificate exceeds text byte cap";
      return result;
    }

    if (detector_past_deadline(deadline)) {
      result.deadline_exceeded = true;
      result.failure = "deadline exceeded";
      result.text.clear();
      return result;
    }
    // Self-check with the extended text checker before trusting the text:
    // a failed self-check is reported as unavailable, never emitted. The
    // check runs inside the same deadline (check_lrup polls it in its
    // line loop and inside DEFINE+GAUSS evaluation), so builder+check
    // stays within the caller's slice.
    std::istringstream proof_input(text);
    const LrupCheckResult check = check_lrup(cnf, proof_input, {}, options.deadline);
    if (!check.ok || !check.refuted) {
      if (check.message == "deadline exceeded") {
        result.deadline_exceeded = true;
        result.failure = "deadline exceeded";
        result.text.clear();
        return result;
      }
      result.failure = "DEFINE+GAUSS self-check failed: " +
                       (check.message.empty() ? std::string("not refuted")
                                              : check.message);
      result.text.clear();
      return result;
    }
    result.proof_available = true;
    result.text = std::move(text);
    result.failure.clear();
    return result;
  } catch (const std::exception& error) {
    result.proof_available = false;
    result.text.clear();
    result.failure = std::string("exception: ") + error.what();
    return result;
  }
}

// GF(2) Tier-C certificate builder (integration prototype; see the header
// comment). Split-field gating: prim system first (mirroring the callers'
// prim-before-super preference), super/window only when the prim system
// is consistent. The rendered GF2DEP1 text carries only dependency
// equations; availability requires the in-process check_gf2_dep PASS.
Gf2TierCResult build_gf2_tierc_certificate(const CnfFormula& cnf,
                                           const XorGaussProofOptions& options) {
  Gf2TierCResult result;
  const DetectorDeadline deadline(options.deadline);
  try {
    if (detector_past_deadline(deadline)) {
      result.deadline_exceeded = true;
      result.failure = "deadline exceeded";
      return result;
    }
    std::vector<PrimRecord> records = detect_prim_records(cnf, deadline);
    if (detector_past_deadline(deadline)) {
      result.deadline_exceeded = true;
      result.failure = "deadline exceeded";
      return result;
    }
    std::vector<PrimEquation> eqs;
    for (PrimRecord& record : records) {
      for (PrimEquation& equation : record.equations) {
        eqs.push_back(std::move(equation));
      }
    }
    result.prim_inconsistent =
        !eqs.empty() && prim_inconsistent_bitset(eqs, deadline);
    if (detector_past_deadline(deadline)) {
      result.deadline_exceeded = true;
      result.failure = "deadline exceeded";
      return result;
    }

    std::vector<TiercRow> rows;
    std::vector<int> dependency;  // row indices into rows (sorted-row space)
    std::uint64_t work = 0;
    if (result.prim_inconsistent) {
      result.system = "prim";
      // Producer row order: lexicographic by sorted varset (the Python
      // prototype's sorted(groups) order), rhs then detector order as
      // tie-breaks. This is an untrusted producer choice; the checker
      // re-derives every cited equation regardless of order.
      std::vector<ProofClause> sorted_vars(eqs.size());
      for (std::size_t i = 0; i < eqs.size(); ++i) {
        sorted_vars[i] = proof_sorted_unique(eqs[i].vars);
      }
      std::vector<std::size_t> order(eqs.size());
      std::iota(order.begin(), order.end(), std::size_t{0});
      std::stable_sort(order.begin(), order.end(),
                       [&](std::size_t a, std::size_t b) {
                         if (sorted_vars[a] != sorted_vars[b]) {
                           return sorted_vars[a] < sorted_vars[b];
                         }
                         const int ra = eqs[a].rhs ? 1 : 0;
                         const int rb = eqs[b].rhs ? 1 : 0;
                         return ra < rb;
                       });
      rows.reserve(eqs.size());
      for (const std::size_t idx : order) {
        rows.push_back(TiercRow{sorted_vars[idx], eqs[idx].rhs ? 1 : 0});
      }
      std::string dep_failure;
      std::vector<int> combo;
      if (!tierc_first_dependency(rows, options, work, deadline, combo,
                                  dep_failure) ||
          !tierc_minimize_dependency(rows, options, work, deadline, combo,
                                     dependency, dep_failure)) {
        result.failure = dep_failure;
        result.deadline_exceeded = dep_failure == "deadline exceeded";
        return result;
      }
      result.dependency_size = dependency.size();
      std::string text = "GF2DEP1\nsystem prim\n";
      for (std::size_t local = 0; local < dependency.size(); ++local) {
        const std::size_t src = order[static_cast<std::size_t>(dependency[local])];
        std::vector<int> vars;
        std::vector<int> cited;
        std::string cite_failure;
        if (!tierc_prim_cited(cnf, eqs[src], vars, cited, cite_failure)) {
          result.failure = cite_failure;
          return result;
        }
        text += "eq ";
        text += std::to_string(local);
        text += " prim ";
        text += std::to_string(eqs[src].rhs ? 1 : 0);
        text += " ";
        text += std::to_string(vars.size());
        for (const int v : vars) {
          text += " ";
          text += std::to_string(v);
        }
        text += " cite";
        for (const int c : cited) {
          text += " ";
          text += std::to_string(c);
        }
        text += "\n";
      }
      text += "dep";
      for (std::size_t local = 0; local < dependency.size(); ++local) {
        text += " ";
        text += std::to_string(local);
      }
      text += "\nend\n";
      const Gf2DepResult check = check_gf2_dep(cnf, text);
      if (!check.ok || !check.refuted) {
        result.failure = "tierc_checker_reject:" + check.reason;
        return result;
      }
      result.available = true;
      result.text = std::move(text);
      result.d_used = check.d_used;
      result.d_clauses = check.d_clauses;
      result.w_elim = check.w_elim;
      result.w_exh = check.w_exh;
      result.work = check.work;
      result.failure.clear();
      return result;
    }

    // Prim system consistent: the window/super system (same split-field
    // discipline; analyze_xor_gauss_impl also re-runs prim detection,
    // exactly as the super proof builder above accepts).
    std::vector<XorGaussEquation> equations;
    (void)analyze_xor_gauss_impl(cnf, &equations, 0, 6, 200000, deadline);
    if (detector_past_deadline(deadline)) {
      result.deadline_exceeded = true;
      result.failure = "deadline exceeded";
      return result;
    }
    if (equations.empty()) return result;  // both systems consistent
    std::map<std::pair<int, int>, int> column_of_super;
    const auto column_for = [&](const std::pair<int, int>& super) {
      const auto [it, inserted] = column_of_super.try_emplace(
          super, static_cast<int>(column_of_super.size()));
      (void)inserted;
      return it->second;
    };
    std::vector<ProofClause> supports;
    std::vector<int> rhs_values;
    supports.reserve(equations.size());
    rhs_values.reserve(equations.size());
    for (const XorGaussEquation& equation : equations) {
      ProofClause support;
      for (const auto& super : equation.supers) {
        support = proof_symdiff(support, ProofClause{column_for(super)});
      }
      supports.push_back(std::move(support));
      rhs_values.push_back(equation.rhs ? 1 : 0);
    }
    result.super_inconsistent =
        supports_inconsistent_bitset(supports, rhs_values, deadline);
    if (detector_past_deadline(deadline)) {
      result.deadline_exceeded = true;
      result.failure = "deadline exceeded";
      return result;
    }
    if (!result.super_inconsistent) return result;  // consistent: no cert
    result.system = "super";
    rows.reserve(supports.size());
    for (std::size_t i = 0; i < supports.size(); ++i) {
      rows.push_back(TiercRow{supports[i], rhs_values[i]});
    }
    std::string dep_failure;
    std::vector<int> combo;
    if (!tierc_first_dependency(rows, options, work, deadline, combo,
                                dep_failure) ||
        !tierc_minimize_dependency(rows, options, work, deadline, combo,
                                   dependency, dep_failure)) {
      result.failure = dep_failure;
      result.deadline_exceeded = dep_failure == "deadline exceeded";
      return result;
    }
    result.dependency_size = dependency.size();
    std::string text = "GF2DEP1\nsystem super\n";
    for (std::size_t local = 0; local < dependency.size(); ++local) {
      const XorGaussEquation& equation =
          equations[static_cast<std::size_t>(dependency[local])];
      std::set<int> prims;
      bool shape_ok = equation.supers.size() == 3 && equation.clause_indices;
      for (const auto& super : equation.supers) {
        if (super.first >= super.second ||
            !prims.insert(super.first).second ||
            !prims.insert(super.second).second) {
          shape_ok = false;
        }
      }
      if (!shape_ok) {
        result.failure = "tierc_super_eq_unsupported";
        return result;
      }
      text += "eq ";
      text += std::to_string(local);
      text += " super ";
      text += std::to_string(equation.rhs ? 1 : 0);
      for (const auto& super : equation.supers) {
        text += " ";
        text += std::to_string(super.first);
        text += " ";
        text += std::to_string(super.second);
      }
      text += " cite";
      for (const std::size_t cid : *equation.clause_indices) {
        text += " ";
        text += std::to_string(cid);
      }
      text += "\n";
    }
    text += "dep";
    for (std::size_t local = 0; local < dependency.size(); ++local) {
      text += " ";
      text += std::to_string(local);
    }
    text += "\nend\n";
    const Gf2DepResult check = check_gf2_dep(cnf, text);
    if (!check.ok || !check.refuted) {
      result.failure = "tierc_checker_reject:" + check.reason;
      return result;
    }
    result.available = true;
    result.text = std::move(text);
    result.d_used = check.d_used;
    result.d_clauses = check.d_clauses;
    result.w_elim = check.w_elim;
    result.w_exh = check.w_exh;
    result.work = check.work;
    result.failure.clear();
    return result;
  } catch (const std::exception& error) {
    result.available = false;
    result.text.clear();
    result.failure = std::string("tierc_exception: ") + error.what();
    return result;
  }
}

}  // namespace synsat

