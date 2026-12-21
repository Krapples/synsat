#include "farkas.hpp"

#include <algorithm>
#include <charconv>
#include <climits>
#include <cmath>
#include <cstring>
#include <functional>
#include <istream>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#ifdef _MSC_VER
#include <intrin.h>
#endif

namespace synsat {
namespace {

using ClauseSet = std::unordered_set<std::string>;
using BinSet = std::unordered_set<std::uint64_t>;

std::uint64_t pair_key(int a, int b) {
  const auto lo = static_cast<std::uint32_t>(std::min(a, b));
  const auto hi = static_cast<std::uint32_t>(std::max(a, b));
  return (static_cast<std::uint64_t>(hi) << 32) | lo;
}

std::string clause_key(std::vector<int> clause) {
  std::sort(clause.begin(), clause.end());
  std::string key;
  key.resize(clause.size() * sizeof(int));
  if (!clause.empty())
    std::memcpy(key.data(), clause.data(), clause.size() * sizeof(int));
  return key;
}

BinSet binary_clause_set(const std::vector<std::vector<int>>& cnf) {
  BinSet out;
  for (const auto& clause : cnf)
    if (clause.size() == 2) out.insert(pair_key(clause[0], clause[1]));
  return out;
}

// Missing required pair clauses (-li v -lj) for the literal set.
std::uint64_t missing_pairs(const std::vector<int>& lits, const BinSet& binset) {
  std::uint64_t missing = 0;
  for (std::size_t i = 0; i < lits.size(); ++i)
    for (std::size_t j = i + 1; j < lits.size(); ++j)
      if (!binset.count(pair_key(-lits[i], -lits[j]))) ++missing;
  return missing;
}

std::uint64_t bit_length_u64(std::uint64_t value) {
  std::uint64_t bits = 0;
  while (value) {
    ++bits;
    value >>= 1;
  }
  return bits;
}

std::uint64_t abs_bit_length(std::int64_t value) {
  const auto mag = value < 0 ? ~static_cast<std::uint64_t>(value) + 1
                             : static_cast<std::uint64_t>(value);
  return bit_length_u64(mag);
}

// Exact signed 128-bit accumulation, portable: MSVC x64 has no
// __int128 (only ARM64 does), so the checker carries a two-limb
// two's-complement accumulator and rejects on signed overflow
// (fail closed, never wraps).  This is the P-BIT premise of
// farkas/report.md 3.4.3 realised without a bignum library.
struct Int128 {
  std::uint64_t lo = 0;
  std::int64_t hi = 0;  // sign-extended high limb
};

Int128 i128_from_i64(std::int64_t value) {
  return Int128{static_cast<std::uint64_t>(value), value < 0 ? -1 : 0};
}

Int128 i128_neg(Int128 v) {
  std::uint64_t lo = ~v.lo + 1;
  std::uint64_t hi = ~static_cast<std::uint64_t>(v.hi) + (lo == 0 ? 1 : 0);
  return Int128{lo, static_cast<std::int64_t>(hi)};
}

bool add128(Int128& acc, const Int128& delta) {
  const std::uint64_t lo = acc.lo + delta.lo;
  const std::uint64_t carry = lo < acc.lo ? 1 : 0;
  const std::uint64_t hi_bits = static_cast<std::uint64_t>(acc.hi) +
                                static_cast<std::uint64_t>(delta.hi) + carry;
  const bool acc_neg = acc.hi < 0;
  const bool delta_neg = delta.hi < 0;
  const bool result_neg = (hi_bits >> 63) != 0;
  if (acc_neg == delta_neg && result_neg != acc_neg) return false;  // overflow
  acc.lo = lo;
  acc.hi = static_cast<std::int64_t>(hi_bits);
  return true;
}

struct UInt128 {
  std::uint64_t lo = 0;
  std::uint64_t hi = 0;
};

UInt128 mul_u64x64(std::uint64_t a, std::uint64_t b) {
#ifdef _MSC_VER
  UInt128 out;
  out.lo = _umul128(a, b, &out.hi);
  return out;
#else
  const unsigned __int128 product = static_cast<unsigned __int128>(a) * b;
  return UInt128{static_cast<std::uint64_t>(product),
                 static_cast<std::uint64_t>(product >> 64)};
#endif
}

// checked mult * count where mult is int64 and count fits in 64 bits.
bool i128_from_mul_i64_u64(std::int64_t mult, std::uint64_t count, Int128& out) {
  const std::uint64_t mag =
      mult < 0 ? ~static_cast<std::uint64_t>(mult) + 1 : static_cast<std::uint64_t>(mult);
  const UInt128 product = mul_u64x64(mag, count);
  if (product.hi >> 63) return false;  // magnitude beyond signed 128 range
  out = Int128{product.lo, static_cast<std::int64_t>(product.hi)};
  if (mult < 0) out = i128_neg(out);
  return true;
}

bool i128_is_zero(const Int128& v) { return v.lo == 0 && v.hi == 0; }

bool i128_greater(const Int128& a, const Int128& b) {
  if (a.hi != b.hi) return a.hi > b.hi;
  return a.lo > b.lo;
}

bool parse_i64(const std::string& token, std::int64_t& out) {
  if (token.empty()) return false;
  const char* first = token.data();
  const char* last = token.data() + token.size();
  const auto res = std::from_chars(first, last, out);
  return res.ec == std::errc() && res.ptr == last;
}

bool parse_u64_token(const std::string& token, std::uint64_t& out) {
  if (token.empty() || token.front() == '-') return false;
  const char* first = token.data();
  const char* last = token.data() + token.size();
  const auto res = std::from_chars(first, last, out);
  return res.ec == std::errc() && res.ptr == last;
}

std::vector<std::string> split_tokens(const std::string& line) {
  std::vector<std::string> tokens;
  std::istringstream stream(line);
  std::string token;
  while (stream >> token) tokens.push_back(token);
  return tokens;
}

// ---------------------------------------------------------------- BK
// Tomita Bron-Kerbosch with pivot over bitset adjacency.  Work is
// charged per bitset-word operation plus per recursive call; any cap
// overflow sets truncated and unwinds immediately (fail closed).
class BronKerbosch {
public:
  BronKerbosch(int nodes, const std::vector<std::pair<int, int>>& edges,
               const FarkasLimits& limits)
      : n_(nodes),
        words_(static_cast<std::size_t>((nodes + 63) / 64)),
        adj_(static_cast<std::size_t>(nodes) * static_cast<std::size_t>((nodes + 63) / 64), 0),
        limits_(limits) {
    for (const auto& [a, b] : edges) {
      set_bit(a, b);
      set_bit(b, a);
    }
  }

  std::vector<std::vector<int>> run(bool& truncated, std::string& reason) {
    truncated_ = false;
    reason_.clear();
    std::vector<std::uint64_t> p(words_, ~0ULL), x(words_, 0);
    if (n_ % 64) p.back() = ((1ULL << (n_ % 64)) - 1);
    std::vector<int> r;
    expand(r, std::move(p), std::move(x));
    truncated = truncated_;
    reason = reason_;
    return std::move(cliques_);
  }

private:
  bool charge(std::uint64_t amount, const char* what) {
    work_ += amount;
    if (work_ > limits_.max_bk_work) {
      truncated_ = true;
      reason_ = std::string("cap_bk_work");
      (void)what;
      return false;
    }
    return true;
  }

  void set_bit(int row, int col) {
    adj_[static_cast<std::size_t>(row) * words_ + col / 64] |= 1ULL << (col % 64);
  }

  bool test_bit(const std::vector<std::uint64_t>& set, int v) const {
    return (set[v / 64] >> (v % 64)) & 1ULL;
  }

  std::size_t popcount_intersect(const std::vector<std::uint64_t>& p, int v) const {
    std::size_t total = 0;
    const std::uint64_t* row = &adj_[static_cast<std::size_t>(v) * words_];
    for (std::size_t w = 0; w < words_; ++w) {
#ifdef _MSC_VER
      total += __popcnt64(p[w] & row[w]);
#else
      total += __builtin_popcountll(p[w] & row[w]);
#endif
    }
    return total;
  }

  std::vector<std::uint64_t> intersect(const std::vector<std::uint64_t>& set, int v) {
    std::vector<std::uint64_t> out(words_);
    const std::uint64_t* row = &adj_[static_cast<std::size_t>(v) * words_];
    for (std::size_t w = 0; w < words_; ++w) out[w] = set[w] & row[w];
    return out;
  }

  void expand(std::vector<int>& r, std::vector<std::uint64_t> p,
              std::vector<std::uint64_t> x) {
    if (truncated_) return;
    if (!charge(1, "call")) return;
    bool p_empty = true, x_empty = true;
    for (auto w : p) p_empty = p_empty && w == 0;
    for (auto w : x) x_empty = x_empty && w == 0;
    if (p_empty && x_empty) {
      if (r.size() > limits_.max_clique_size) {
        truncated_ = true;
        reason_ = "cap_clique_size";
        return;
      }
      cliques_.push_back(r);
      if (cliques_.size() > limits_.max_bk_cliques) {
        truncated_ = true;
        reason_ = "cap_bk_cliques";
      }
      return;
    }
    // Pivot: u in P|X maximising |P & N(u)|.
    int pivot = -1;
    std::size_t best = 0;
    for (int v = 0; v < n_; ++v) {
      if (!test_bit(p, v) && !test_bit(x, v)) continue;
      const std::size_t deg = popcount_intersect(p, v);
      if (pivot < 0 || deg > best) {
        pivot = v;
        best = deg;
      }
    }
    const std::vector<std::uint64_t> pivot_row = adj_row(pivot);
    std::vector<int> candidates;
    for (int v = 0; v < n_; ++v)
      if (test_bit(p, v) && !test_bit(pivot_row, v)) candidates.push_back(v);
    if (!charge(words_, "scan")) return;
    for (int v : candidates) {
      if (truncated_) return;
      std::vector<std::uint64_t> new_p = intersect(p, v);
      std::vector<std::uint64_t> new_x = intersect(x, v);
      if (!charge(2 * words_, "intersect")) return;
      r.push_back(v);
      expand(r, std::move(new_p), new_x);
      r.pop_back();
      clear_bit(p, v);
      ++work_;
      set_bit_vec(x, v);
      if (truncated_) return;
    }
  }

  const std::vector<std::uint64_t>& adj_row(int v) const {
    // Returns a static-size view via member scratch to keep signatures simple.
    scratch_.assign(adj_.begin() + static_cast<std::size_t>(v) * words_,
                    adj_.begin() + static_cast<std::size_t>(v + 1) * words_);
    return scratch_;
  }

  static void clear_bit(std::vector<std::uint64_t>& set, int v) {
    set[v / 64] &= ~(1ULL << (v % 64));
  }
  static void set_bit_vec(std::vector<std::uint64_t>& set, int v) {
    set[v / 64] |= 1ULL << (v % 64);
  }

  int n_;
  std::size_t words_;
  std::vector<std::uint64_t> adj_;
  FarkasLimits limits_;
  std::uint64_t work_ = 0;
  bool truncated_ = false;
  std::string reason_;
  std::vector<std::vector<int>> cliques_;
  mutable std::vector<std::uint64_t> scratch_;
};

}  // namespace

bool parse_farkas_certificate(std::istream& input, FarkasCertificate& cert,
                              std::string& error) {
  cert = FarkasCertificate{};
  error.clear();
  FarkasCertificate out;
  std::unordered_map<std::int64_t, std::size_t> row_index;
  std::unordered_map<std::int64_t, std::int64_t> mults;
  bool saw_magic = false;
  bool saw_end = false;
  std::string line;
  std::uint64_t lineno = 0;
  while (std::getline(input, line)) {
    ++lineno;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    const auto tokens = split_tokens(line);
    if (tokens.empty()) continue;
    if (tokens[0] == "c") {
      if (tokens.size() >= 3 && tokens[1] == "farkas-cert") {
        if (tokens[2] != "v1") {
          error = "unsupported farkas-cert version at line " + std::to_string(lineno);
          return false;
        }
        saw_magic = true;
      } else if (tokens.size() >= 3 && tokens[1] == "formula_id_original") {
        out.has_formula_id = true;
        out.formula_id_original = tokens[2];
      } else if (tokens.size() >= 2 && tokens[1] == "bounds") {
        std::uint64_t r = 0, z = 0, d = 0, b = 0;
        bool have_r = false, have_z = false, have_d = false, have_b = false;
        for (std::size_t i = 2; i < tokens.size(); ++i) {
          const auto eq = tokens[i].find('=');
          if (eq == std::string::npos) continue;
          std::uint64_t value = 0;
          if (!parse_u64_token(tokens[i].substr(eq + 1), value)) {
            error = "bad bounds value at line " + std::to_string(lineno);
            return false;
          }
          const std::string key = tokens[i].substr(0, eq);
          if (key == "R") { r = value; have_r = true; }
          else if (key == "Z") { z = value; have_z = true; }
          else if (key == "D") { d = value; have_d = true; }
          else if (key == "B") { b = value; have_b = true; }
        }
        if (have_r && have_z && have_d && have_b) {
          out.has_bounds = true;
          out.declared_rows = r;
          out.declared_nnz = z;
          out.declared_cited = d;
          out.declared_bits = b;
        }
      }
      continue;
    }
    if (tokens[0] == "end") {
      saw_end = true;
      break;
    }
    if (!saw_magic) {
      error = "missing 'c farkas-cert v1' header at line " + std::to_string(lineno);
      return false;
    }
    if (tokens[0] == "row") {
      std::int64_t id = 0;
      if (tokens.size() < 5 || !parse_i64(tokens[1], id)) {
        error = "malformed row at line " + std::to_string(lineno);
        return false;
      }
      if (row_index.count(id)) {
        error = "duplicate row id at line " + std::to_string(lineno);
        return false;
      }
      FarkasRow row;
      std::int64_t rhs = 0;
      if (tokens[2] == "T1") {
        row.templ = FarkasTemplate::kAtLeastOne;
        if (tokens[3] != "ge") {
          error = "T1 row must be ge at line " + std::to_string(lineno);
          return false;
        }
      } else if (tokens[2] == "T2") {
        row.templ = FarkasTemplate::kAtMostOne;
        if (tokens[3] != "le") {
          error = "T2 row must be le at line " + std::to_string(lineno);
          return false;
        }
      } else {
        error = "unknown row template at line " + std::to_string(lineno);
        return false;
      }
      if (!parse_i64(tokens[4], rhs) || rhs != 1) {
        error = "v1 rows must have rhs 1 at line " + std::to_string(lineno);
        return false;
      }
      for (std::size_t i = 5; i < tokens.size(); ++i) {
        std::int64_t lit = 0;
        if (!parse_i64(tokens[i], lit) || lit == 0 || lit < INT_MIN || lit > INT_MAX) {
          error = "bad literal at line " + std::to_string(lineno);
          return false;
        }
        row.literals.push_back(static_cast<int>(lit));
      }
      row_index[id] = out.rows.size();
      out.rows.push_back(std::move(row));
      continue;
    }
    if (tokens[0] == "mult") {
      std::int64_t id = 0, mult = 0;
      if (tokens.size() != 3 || !parse_i64(tokens[1], id) || !parse_i64(tokens[2], mult)) {
        error = "malformed mult at line " + std::to_string(lineno);
        return false;
      }
      if (!mults.emplace(id, mult).second) {
        error = "duplicate mult at line " + std::to_string(lineno);
        return false;
      }
      continue;
    }
    error = "unknown directive at line " + std::to_string(lineno);
    return false;
  }
  if (!saw_magic) {
    error = "missing 'c farkas-cert v1' header";
    return false;
  }
  if (!saw_end) {
    error = "missing end terminator";
    return false;
  }
  for (const auto& [id, mult] : mults) {
    const auto it = row_index.find(id);
    if (it == row_index.end()) {
      error = "mult for unknown row";
      return false;
    }
    out.rows[it->second].multiplier = mult;
  }
  // Every row needs exactly one mult (multiplier 0 is rejected by the
  // checker, but a missing mult is a parse error).
  {
    std::unordered_set<std::int64_t> covered;
    for (const auto& [id, mult] : mults) {
      (void)mult;
      covered.insert(id);
    }
    for (const auto& [id, idx] : row_index) {
      (void)idx;
      if (!covered.count(id)) {
        error = "row without mult";
        return false;
      }
    }
  }
  cert = std::move(out);
  return true;
}

std::string write_farkas_certificate(const FarkasCertificate& cert) {
  std::ostringstream out;
  out << "c farkas-cert v1\n";
  if (cert.has_formula_id)
    out << "c formula_id_original " << cert.formula_id_original << "\n";
  if (cert.has_bounds)
    out << "c bounds R=" << cert.declared_rows << " Z=" << cert.declared_nnz
        << " D=" << cert.declared_cited << " B=" << cert.declared_bits << "\n";
  std::int64_t id = 0;
  for (const auto& row : cert.rows) {
    out << "row " << id << (row.templ == FarkasTemplate::kAtLeastOne ? " T1 ge 1" : " T2 le 1");
    for (int lit : row.literals) out << ' ' << lit;
    out << "\nmult " << id << ' ' << row.multiplier << "\n";
    ++id;
  }
  out << "end\n";
  return out.str();
}

FarkasCheckResult check_farkas(const std::vector<std::vector<int>>& cnf,
                               const FarkasCertificate& cert,
                               const std::string& expected_formula_id) {
  FarkasCheckResult result;
  result.formula_id_original = cert.has_formula_id ? cert.formula_id_original : "";
  const auto fail = [&](const std::string& message) {
    result.ok = false;
    result.refuted = false;
    result.message = message;
    return result;
  };
  if (!expected_formula_id.empty()) {
    if (!cert.has_formula_id)
      return fail("certificate has no formula_id_original");
    if (cert.formula_id_original != expected_formula_id)
      return fail("formula_id_original mismatch");
  }
  if (cert.rows.empty()) return fail("empty certificate");
  if (cert.rows.size() > kMaxFarkasRows) return fail("cap_exceeded rows");

  ClauseSet clause_set;
  clause_set.reserve(cnf.size() * 2 + 1);
  for (const auto& clause : cnf) clause_set.insert(clause_key(clause));
  const BinSet binset = binary_clause_set(cnf);

  std::unordered_map<int, Int128> coeff;
  Int128 constant{};
  Int128 rhs_agg{};
  std::uint64_t cited = 0, nnz = 0, bits = 0;

  for (const auto& row : cert.rows) {
    const std::size_t size = row.literals.size();
    if (row.templ == FarkasTemplate::kAtLeastOne && size < 1)
      return fail("T1 row is empty");
    if (row.templ == FarkasTemplate::kAtMostOne && size < 2)
      return fail("T2 row needs at least 2 literals");
    if (row.multiplier == 0) return fail("zero multiplier");
    if (row.templ == FarkasTemplate::kAtLeastOne && row.multiplier < 0)
      return fail("multiplier sign invalid for T1 (ge) row");
    if (row.templ == FarkasTemplate::kAtMostOne && row.multiplier > 0)
      return fail("multiplier sign invalid for T2 (le) row");
    const std::uint64_t row_bits = abs_bit_length(row.multiplier);
    bits = std::max(bits, row_bits);
    if (row_bits > kMaxFarkasMultiplierBits) return fail("cap_exceeded multiplier bits");

    // Distinct variables within the row (fail closed on v and -v).
    {
      std::unordered_set<int> seen;
      seen.reserve(size * 2);
      for (int lit : row.literals) {
        if (lit == 0) return fail("zero literal in row");
        if (!seen.insert(std::abs(lit)).second)
          return fail("repeated variable in row");
      }
    }

    // D accounting BEFORE any quadratic pair enumeration (DoS guard).
    std::uint64_t row_cited = 0;
    if (row.templ == FarkasTemplate::kAtLeastOne) {
      row_cited = size;
    } else {
      if (size > 0 && static_cast<std::uint64_t>(size - 1) >
                          UINT64_MAX / static_cast<std::uint64_t>(size))
        return fail("cap_exceeded D");
      row_cited = static_cast<std::uint64_t>(size) * (size - 1);
    }
    if (row_cited > kMaxFarkasD || cited > kMaxFarkasD - row_cited)
      return fail("cap_exceeded D");
    cited += row_cited;
    nnz += size;
    if (nnz > kMaxFarkasZ) return fail("cap_exceeded Z");
    if (size > kMaxFarkasZ) return fail("cap_exceeded Z");

    if (row.templ == FarkasTemplate::kAtLeastOne) {
      if (!clause_set.count(clause_key(row.literals)))
        return fail("T1 row is not a clause of the CNF");
    } else {
      if (missing_pairs(row.literals, binset) != 0)
        return fail("T2 row has a missing pair clause");
    }

    const Int128 mult = i128_from_i64(row.multiplier);
    std::uint64_t neg_count = 0;
    for (int lit : row.literals) {
      Int128& slot = coeff[std::abs(lit)];
      const Int128 delta = lit > 0 ? mult : i128_neg(mult);
      if (!add128(slot, delta)) return fail("exact accumulation overflow");
      if (lit < 0) ++neg_count;
    }
    Int128 const_delta{};
    if (!i128_from_mul_i64_u64(row.multiplier, neg_count, const_delta) ||
        !add128(constant, const_delta))
      return fail("exact accumulation overflow");
    if (!add128(rhs_agg, mult)) return fail("exact accumulation overflow");
  }

  result.rows = cert.rows.size();
  result.cited = cited;
  result.nnz = nnz;
  result.bits = bits;
  const std::uint64_t words = (bits + 63) / 64;
  result.work = cited + nnz * words;

  if (cert.has_bounds &&
      (cert.declared_rows != result.rows || cert.declared_nnz != nnz ||
       cert.declared_cited != cited || cert.declared_bits != bits))
    return fail("declared bounds mismatch");

  for (const auto& [var, value] : coeff) {
    if (!i128_is_zero(value))
      return fail("nonzero aggregated coefficient for var " + std::to_string(var));
  }
  if (!i128_greater(rhs_agg, constant)) return fail("no contradiction (margin <= 0)");
  {
    // Unsigned difference rhs_agg - constant (positive here), saturated.
    const std::uint64_t lo = rhs_agg.lo - constant.lo;
    const std::uint64_t borrow = lo > rhs_agg.lo ? 1 : 0;
    const std::uint64_t hi = static_cast<std::uint64_t>(rhs_agg.hi) -
                             static_cast<std::uint64_t>(constant.hi) - borrow;
    result.margin =
        (hi != 0 || lo > static_cast<std::uint64_t>(INT64_MAX)) ? INT64_MAX
                                                                : static_cast<std::int64_t>(lo);
  }
  result.ok = true;
  result.refuted = true;
  result.message = "partition Farkas refutation verified";
  return result;
}

FarkasCheckResult check_farkas(const std::vector<std::vector<int>>& cnf,
                               std::istream& cert_text,
                               const std::string& expected_formula_id) {
  FarkasCertificate cert;
  std::string error;
  if (!parse_farkas_certificate(cert_text, cert, error)) {
    FarkasCheckResult result;
    result.ok = false;
    result.refuted = false;
    result.message = "parse error: " + error;
    return result;
  }
  return check_farkas(cnf, cert, expected_formula_id);
}

bool farkas_backs_proof_backed_tier(bool farkas_verified,
                                    const std::string& farkas_formula_id,
                                    const std::string& formula_id_original) {
  return farkas_verified && !farkas_formula_id.empty() &&
         farkas_formula_id == formula_id_original;
}

namespace {

bool is_exact_partition(std::vector<int> concat, const std::vector<int>& universe_sorted) {
  std::sort(concat.begin(), concat.end());
  return concat == universe_sorted;
}

}  // namespace

FarkasDetection detect_partition_farkas(const std::vector<std::vector<int>>& cnf,
                                        const FarkasLimits& limits) {
  FarkasDetection det;
  const auto abstain = [&](const std::string& reason) {
    det.kind = FarkasDetectionKind::kAbstain;
    det.reason = reason;
    return det;
  };
  if (cnf.empty()) return abstain("empty_cnf");

  std::size_t max_width = 0;
  for (const auto& clause : cnf) max_width = std::max(max_width, clause.size());
  if (max_width == 0) return abstain("no_primary_family");

  std::vector<std::vector<int>> fam_allpos, fam_mixed, fam_allneg;
  for (const auto& clause : cnf) {
    if (clause.size() != max_width) continue;
    bool pos = false, neg = false;
    for (int lit : clause) (lit > 0 ? pos : neg) = true;
    if (pos && !neg) fam_allpos.push_back(clause);
    else if (neg && !pos) fam_allneg.push_back(clause);
    else fam_mixed.push_back(clause);
  }
  std::vector<std::vector<int>> primary;
  std::string primary_kind;
  if (!fam_allpos.empty()) { primary = fam_allpos; primary_kind = "allpos"; }
  else if (!fam_mixed.empty()) { primary = fam_mixed; primary_kind = "mixed"; }
  else { primary = fam_allneg; primary_kind = "allneg"; }
  (void)primary_kind;

  std::vector<int> primary_lits;
  for (const auto& group : primary)
    primary_lits.insert(primary_lits.end(), group.begin(), group.end());
  det.primary_groups = primary.size();
  det.primary_literals = primary_lits.size();
  if (primary_lits.size() > limits.max_primary_literals)
    return abstain("cap_primary_literals");

  // ALO groups must partition their literal set (each literal once,
  // distinct variables inside each group for the v1 templates).
  {
    std::vector<int> sorted_lits = primary_lits;
    std::sort(sorted_lits.begin(), sorted_lits.end());
    if (std::adjacent_find(sorted_lits.begin(), sorted_lits.end()) != sorted_lits.end())
      return abstain("alo_not_literal_partition");
  }
  for (const auto& group : primary) {
    std::unordered_set<int> seen;
    for (int lit : group)
      if (!seen.insert(std::abs(lit)).second)
        return abstain("alo_repeated_variable");
  }

  const BinSet binset = binary_clause_set(cnf);
  const std::vector<int> universe_sorted = [&] {
    std::vector<int> v = primary_lits;
    std::sort(v.begin(), v.end());
    return v;
  }();

  std::unordered_map<int, int> lit_index;
  lit_index.reserve(primary_lits.size() * 2);
  for (std::size_t i = 0; i < primary_lits.size(); ++i)
    lit_index[primary_lits[i]] = static_cast<int>(i);

  // Literal graph edges: clause (-li v -lj) present <=> edge li-lj.
  std::vector<std::pair<int, int>> edges;
  std::vector<std::vector<int>> adjacency(primary_lits.size());
  for (const auto& clause : cnf) {
    if (clause.size() != 2) continue;
    const int a = -clause[0], b = -clause[1];
    const auto ia = lit_index.find(a), ib = lit_index.find(b);
    if (ia == lit_index.end() || ib == lit_index.end() || ia->second == ib->second)
      continue;
    edges.emplace_back(ia->second, ib->second);
    adjacency[ia->second].push_back(ib->second);
    adjacency[ib->second].push_back(ia->second);
  }

  const auto complete = [&](const std::vector<int>& lits) {
    return lits.size() >= 2 && missing_pairs(lits, binset) == 0;
  };
  const auto partitions_universe = [&](const std::vector<std::vector<int>>& families) {
    if (families.empty()) return false;
    for (const auto& fam : families)
      if (fam.size() < 2) return false;
    std::vector<int> concat;
    for (const auto& fam : families) concat.insert(concat.end(), fam.begin(), fam.end());
    return is_exact_partition(std::move(concat), universe_sorted);
  };

  struct Candidate {
    std::vector<std::vector<int>> amo;
    std::string source;
    std::int64_t rhs = 0;
  };
  std::vector<Candidate> candidates;
  const auto consider = [&](std::vector<std::vector<int>> families, const std::string& source) {
    if (!partitions_universe(families)) return;
    Candidate cand;
    cand.rhs = static_cast<std::int64_t>(primary.size()) - static_cast<std::int64_t>(families.size());
    cand.source = source;
    cand.amo = std::move(families);
    candidates.push_back(std::move(cand));
  };

  // Channel: same-set complete groups.
  {
    std::vector<std::vector<int>> fam;
    for (const auto& group : primary)
      if (complete(group)) fam.push_back(group);
    if (fam.size() == primary.size()) consider(fam, "same-set");
  }
  // Channel: position-transpose columns (uniform primary width).
  if (!primary.empty() && primary.front().size() == max_width) {
    bool uniform = true;
    for (const auto& group : primary) uniform = uniform && group.size() == max_width;
    if (uniform) {
      std::vector<std::vector<int>> fam;
      for (std::size_t k = 0; k < max_width; ++k) {
        std::vector<int> column;
        for (const auto& group : primary) column.push_back(group[k]);
        if (complete(column)) fam.push_back(std::move(column));
      }
      if (fam.size() == max_width) consider(fam, "position-transpose");
    }
  }
  // Channel: literal-graph components (complete ones only).
  {
    std::vector<char> seen(primary_lits.size(), 0);
    std::vector<std::vector<int>> fam;
    for (std::size_t start = 0; start < primary_lits.size(); ++start) {
      if (seen[start]) continue;
      std::vector<int> stack{static_cast<int>(start)}, comp_idx;
      seen[start] = 1;
      while (!stack.empty()) {
        const int u = stack.back();
        stack.pop_back();
        comp_idx.push_back(u);
        for (int w : adjacency[static_cast<std::size_t>(u)])
          if (!seen[static_cast<std::size_t>(w)]) {
            seen[static_cast<std::size_t>(w)] = 1;
            stack.push_back(w);
          }
      }
      std::vector<int> comp;
      for (int idx : comp_idx) comp.push_back(primary_lits[static_cast<std::size_t>(idx)]);
      if (complete(comp)) fam.push_back(std::move(comp));
    }
    consider(fam, "graph-components");
  }

  // Channel: Bron-Kerbosch maximal cliques (hard caps; overflow abstains).
  {
    BronKerbosch bk(static_cast<int>(primary_lits.size()), edges, limits);
    bool truncated = false;
    std::string bk_reason;
    const auto cliques_idx = bk.run(truncated, bk_reason);
    det.bk_truncated = truncated;
    if (truncated) return abstain(bk_reason.empty() ? "cap_bk" : bk_reason);
    std::vector<std::vector<int>> verified;
    for (const auto& cliq : cliques_idx) {
      std::vector<int> lits;
      for (int idx : cliq) lits.push_back(primary_lits[static_cast<std::size_t>(idx)]);
      if (complete(lits)) verified.push_back(std::move(lits));
    }
    std::unordered_map<std::size_t, std::vector<std::vector<int>>> by_size;
    for (auto& cliq : verified) by_size[cliq.size()].push_back(std::move(cliq));
    for (auto& [size, fam] : by_size) {
      (void)size;
      consider(fam, "BK-maximal");
    }
  }

  const Candidate* best = nullptr;
  for (const auto& cand : candidates) {
    if (cand.rhs <= 0) continue;
    if (!best || cand.rhs > best->rhs ||
        (cand.rhs == best->rhs && cand.amo.size() < best->amo.size()))
      best = &cand;
  }
  if (!best) {
    if (!candidates.empty()) return abstain("rhs_nonpositive");
    return abstain("no_partition");
  }

  det.kind = FarkasDetectionKind::kRefuted;
  det.reason = "partition:" + best->source;
  det.alo_groups = primary;
  det.amo_groups = best->amo;
  det.rhs_diff = best->rhs;
  std::uint64_t cited = 0, nnz = 0;
  for (const auto& group : primary) {
    FarkasRow row;
    row.templ = FarkasTemplate::kAtLeastOne;
    row.literals = group;
    row.multiplier = 1;
    det.certificate.rows.push_back(row);
    cited += group.size();
    nnz += group.size();
  }
  for (const auto& group : best->amo) {
    FarkasRow row;
    row.templ = FarkasTemplate::kAtMostOne;
    row.literals = group;
    row.multiplier = -1;
    det.certificate.rows.push_back(row);
    cited += static_cast<std::uint64_t>(group.size()) * (group.size() - 1);
    nnz += group.size();
  }
  det.cited = cited;
  det.nnz = nnz;
  det.rows = det.certificate.rows.size();
  det.bits = 1;
  det.certificate.has_bounds = true;
  det.certificate.declared_rows = det.rows;
  det.certificate.declared_nnz = nnz;
  det.certificate.declared_cited = cited;
  det.certificate.declared_bits = 1;
  return det;
}

// LP-guidance extraction: reuses the primary-family preference, the
// literal graph, and the capped BronKerbosch channel above.
LpTemplateExtraction extract_lp_template_rows(
    const std::vector<std::vector<int>>& cnf, const FarkasLimits& limits,
    std::size_t max_vars, std::size_t max_template_rows) {
  LpTemplateExtraction out;
  const auto abstain = [&](const std::string& reason) {
    out.ok = false;
    out.reason = reason;
    out.alo_groups.clear();
    out.amo_groups.clear();
    return out;
  };
  if (cnf.empty()) return abstain("lp_empty_cnf");
  std::size_t max_width = 0;
  for (const auto& clause : cnf) max_width = std::max(max_width, clause.size());
  if (max_width == 0) return abstain("lp_no_primary_family");
  std::vector<std::vector<int>> fam_allpos, fam_mixed, fam_allneg;
  for (const auto& clause : cnf) {
    if (clause.size() != max_width) continue;
    bool pos = false, neg = false;
    for (int lit : clause) (lit > 0 ? pos : neg) = true;
    if (pos && !neg) fam_allpos.push_back(clause);
    else if (neg && !pos) fam_allneg.push_back(clause);
    else fam_mixed.push_back(clause);
  }
  std::vector<std::vector<int>> primary;
  if (!fam_allpos.empty()) primary = std::move(fam_allpos);
  else if (!fam_mixed.empty()) primary = std::move(fam_mixed);
  else primary = std::move(fam_allneg);
  std::sort(primary.begin(), primary.end(),
            [](const std::vector<int>& a, const std::vector<int>& b) {
              std::vector<int> sa = a, sb = b;
              std::sort(sa.begin(), sa.end());
              std::sort(sb.begin(), sb.end());
              return sa < sb;
            });
  for (auto& group : primary) std::sort(group.begin(), group.end());
  primary.erase(std::unique(primary.begin(), primary.end()), primary.end());
  out.primary_groups = primary.size();
  std::size_t literal_count = 0;
  std::vector<int> distinct_lits;
  {
    std::unordered_set<int> seen_lit, seen_var;
    for (const auto& group : primary) {
      std::unordered_set<int> seen_in_group;
      for (int lit : group) {
        ++literal_count;
        if (lit == 0 || !seen_in_group.insert(std::abs(lit)).second)
          return abstain("lp_alo_repeated_variable");
        if (seen_lit.insert(lit).second) distinct_lits.push_back(lit);
        seen_var.insert(std::abs(lit));
      }
    }
    out.union_vars = seen_var.size();
  }
  out.primary_literals = literal_count;
  if (literal_count > limits.max_primary_literals)
    return abstain("lp_cap_primary_literals");
  if (out.union_vars > max_vars) return abstain("cap_vars");
  if (primary.size() > max_template_rows) return abstain("cap_rows");
  if (distinct_lits.empty()) return abstain("lp_no_primary_family");
  std::sort(distinct_lits.begin(), distinct_lits.end());
  const BinSet binset = binary_clause_set(cnf);
  std::unordered_map<int, int> lit_index;
  lit_index.reserve(distinct_lits.size() * 2);
  for (std::size_t i = 0; i < distinct_lits.size(); ++i)
    lit_index[distinct_lits[i]] = static_cast<int>(i);
  std::vector<std::pair<int, int>> edges;
  for (const auto& clause : cnf) {
    if (clause.size() != 2) continue;
    const auto ia = lit_index.find(-clause[0]), ib = lit_index.find(-clause[1]);
    if (ia == lit_index.end() || ib == lit_index.end() || ia->second == ib->second)
      continue;
    edges.emplace_back(ia->second, ib->second);
  }
  BronKerbosch bk(static_cast<int>(distinct_lits.size()), edges, limits);
  bool truncated = false;
  std::string bk_reason;
  const auto cliques_idx = bk.run(truncated, bk_reason);
  out.bk_truncated = truncated;
  if (truncated) return abstain(bk_reason.empty() ? "cap_bk" : bk_reason);
  std::vector<std::vector<int>> amo;
  for (const auto& cliq : cliques_idx) {
    if (cliq.size() < 2) continue;
    std::vector<int> lits;
    for (int idx : cliq) lits.push_back(distinct_lits[static_cast<std::size_t>(idx)]);
    if (missing_pairs(lits, binset) != 0) continue;
    std::sort(lits.begin(), lits.end());
    amo.push_back(std::move(lits));
  }
  std::sort(amo.begin(), amo.end());
  amo.erase(std::unique(amo.begin(), amo.end()), amo.end());
  if (primary.size() + amo.size() > max_template_rows)
    return abstain("cap_rows");
  out.alo_groups = std::move(primary);
  out.amo_groups = std::move(amo);
  out.ok = true;
  out.reason = "ok";
  return out;
}

// ---------------------------------------------------------------------------
// Weighted subsystem Farkas (prototype; see farkas.hpp for the pattern).
// Soundness template: selected T1 (+1) and T2 (-1) rows partition the SAME
// literal sub-universe U' (each literal, with its sign, occurs exactly
// once on each side).  Per variable the aggregated coefficient is
// (+1)*sign from the T1 occurrence plus (-1)*sign from the T2 occurrence
// = 0, the negative-literal constants cancel for the same reason, and
// the aggregate reads 0 >= |T1| - |T2| = (f+1) - f = 1 > 0.  The checker
// re-derives every row from the CNF, so this detector only has to FIND
// such a sub-partition; it cannot create an unsound certificate.
FarkasDetection detect_weighted_farkas(const std::vector<std::vector<int>>& cnf,
                                       const FarkasLimits& limits) {
  FarkasDetection det;
  std::uint64_t work = 0;
  bool work_capped = false;
  const auto abstain = [&](const std::string& reason) {
    det.kind = FarkasDetectionKind::kAbstain;
    det.reason = reason;
    det.weighted_work = work;
    return det;
  };
  const auto charge = [&](std::uint64_t amount) {
    if (amount > limits.max_weighted_work ||
        work > limits.max_weighted_work - amount) {
      work_capped = true;
      return false;
    }
    work += amount;
    return true;
  };
  if (cnf.empty()) return abstain("empty_cnf");

  std::size_t max_width = 0;
  for (const auto& clause : cnf) max_width = std::max(max_width, clause.size());
  if (max_width == 0) return abstain("no_primary_family");

  std::vector<std::vector<int>> fam_allpos, fam_mixed, fam_allneg;
  for (const auto& clause : cnf) {
    if (clause.size() != max_width) continue;
    bool pos = false, neg = false;
    for (int lit : clause) (lit > 0 ? pos : neg) = true;
    if (pos && !neg) fam_allpos.push_back(clause);
    else if (neg && !pos) fam_allneg.push_back(clause);
    else fam_mixed.push_back(clause);
  }
  std::vector<std::vector<int>> primary;
  if (!fam_allpos.empty()) primary = fam_allpos;
  else if (!fam_mixed.empty()) primary = fam_mixed;
  else primary = fam_allneg;

  std::vector<int> primary_lits;
  for (const auto& group : primary)
    primary_lits.insert(primary_lits.end(), group.begin(), group.end());
  det.primary_groups = primary.size();
  det.primary_literals = primary_lits.size();
  if (primary_lits.size() > limits.max_primary_literals)
    return abstain("weighted_cap_primary_literals");
  if (primary.size() > limits.max_weighted_groups)
    return abstain("weighted_cap_groups");

  {
    std::vector<int> sorted_lits = primary_lits;
    std::sort(sorted_lits.begin(), sorted_lits.end());
    if (std::adjacent_find(sorted_lits.begin(), sorted_lits.end()) != sorted_lits.end())
      return abstain("weighted_alo_not_literal_partition");
  }
  for (const auto& group : primary) {
    std::unordered_set<int> seen;
    for (int lit : group)
      if (!seen.insert(std::abs(lit)).second)
        return abstain("weighted_alo_repeated_variable");
  }

  const BinSet binset = binary_clause_set(cnf);
  const std::size_t m = primary.size();

  // Literal-graph components over U (for the components alignment).
  std::unordered_map<int, int> lit_index;
  lit_index.reserve(primary_lits.size() * 2);
  for (std::size_t i = 0; i < primary_lits.size(); ++i)
    lit_index[primary_lits[i]] = static_cast<int>(i);
  std::vector<std::vector<int>> lit_adj(primary_lits.size());
  for (const auto& clause : cnf) {
    if (clause.size() != 2) continue;
    const int a = -clause[0], b = -clause[1];
    const auto ia = lit_index.find(a), ib = lit_index.find(b);
    if (ia == lit_index.end() || ib == lit_index.end() || ia->second == ib->second)
      continue;
    lit_adj[ia->second].push_back(ib->second);
    lit_adj[ib->second].push_back(ia->second);
  }
  std::vector<int> comp_of(primary_lits.size(), -1);
  std::size_t comp_count = 0;
  {
    std::vector<char> seen(primary_lits.size(), 0);
    for (std::size_t start = 0; start < primary_lits.size(); ++start) {
      if (seen[start]) continue;
      std::vector<int> stack{static_cast<int>(start)};
      seen[start] = 1;
      while (!stack.empty()) {
        const int u = stack.back();
        stack.pop_back();
        comp_of[static_cast<std::size_t>(u)] = static_cast<int>(comp_count);
        for (int w : lit_adj[static_cast<std::size_t>(u)])
          if (!seen[static_cast<std::size_t>(w)]) {
            seen[static_cast<std::size_t>(w)] = 1;
            stack.push_back(w);
          }
      }
      ++comp_count;
    }
  }
  // Components alignment is applicable iff every ALO group meets every
  // component exactly once (then comp_count == group width).
  bool comp_transversal = comp_count >= 1 && comp_count == max_width;
  std::vector<std::vector<int>> aligned_comp;
  if (comp_transversal) {
    aligned_comp.assign(m, std::vector<int>(comp_count, 0));
    for (std::size_t i = 0; i < m && comp_transversal; ++i) {
      std::vector<char> used(comp_count, 0);
      for (int lit : primary[i]) {
        const int c = comp_of[static_cast<std::size_t>(lit_index[lit])];
        if (c < 0 || used[static_cast<std::size_t>(c)]) {
          comp_transversal = false;
          break;
        }
        used[static_cast<std::size_t>(c)] = 1;
        aligned_comp[i][static_cast<std::size_t>(c)] = lit;
      }
    }
  }

  struct ChannelOutcome {
    enum class Status { kFound, kNotApplicable, kCappedSubsystem, kNoHit, kWorkCap };
    Status status = Status::kNotApplicable;
    std::vector<int> clique;                       // meta-clique, discovery order
    std::string source;
    std::size_t coords = 0;
    std::vector<std::vector<int>> aligned;         // [group][coordinate]
  };

  const auto mul_sat = [](std::uint64_t x, std::uint64_t y, std::uint64_t cap) {
    if (x != 0 && y > cap / x) return cap + 1;
    const std::uint64_t r = x * y;
    return r > cap ? cap + 1 : r;
  };

  // Search one alignment for a meta-clique of size coords+1.
  const auto run_channel = [&](const std::vector<std::vector<int>>& aligned,
                               std::size_t coords,
                               const std::string& source) {
    ChannelOutcome out;
    out.source = source;
    out.coords = coords;
    out.aligned = aligned;
    const std::size_t target = coords + 1;
    if (coords == 0 || m < target) return out;  // kNotApplicable
    if (target > limits.max_clique_size ||
        target > static_cast<std::size_t>(kMaxFarkasRows)) {
      out.status = ChannelOutcome::Status::kCappedSubsystem;
      return out;
    }
    {
      const std::uint64_t a = target, f = coords;
      const std::uint64_t d = mul_sat(mul_sat(f, a, kMaxFarkasD), a, kMaxFarkasD);
      const std::uint64_t z = mul_sat(2 * a, f, kMaxFarkasZ);
      if (d > kMaxFarkasD || z > kMaxFarkasZ) {
        out.status = ChannelOutcome::Status::kCappedSubsystem;
        return out;
      }
    }

    // Meta-adjacency: adjacent iff aligned literals are var-distinct and
    // paired by an AMO binary clause at EVERY coordinate.
    std::vector<std::vector<int>> adj(m);
    for (std::size_t i = 0; i < m; ++i) {
      for (std::size_t j = i + 1; j < m; ++j) {
        bool ok = true;
        for (std::size_t q = 0; q < coords; ++q) {
          if (!charge(1)) {
            out.status = ChannelOutcome::Status::kWorkCap;
            return out;
          }
          const int a = aligned[i][q], b = aligned[j][q];
          if (std::abs(a) == std::abs(b) ||
              !binset.count(pair_key(-a, -b))) {
            ok = false;
            break;
          }
        }
        if (ok) {
          adj[i].push_back(static_cast<int>(j));
          adj[j].push_back(static_cast<int>(i));
        }
      }
    }

    std::vector<int> mark(m, 0);
    int stamp = 0;
    const auto next_stamp = [&]() {
      if (++stamp == INT_MAX) {
        std::fill(mark.begin(), mark.end(), 0);
        stamp = 1;
      }
      return stamp;
    };

    // Seeded greedy meta-cliques (wlpscout greedy_clique parity):
    // repeatedly add the candidate adjacent to the most current
    // candidates (tie: smallest group index); stop at the target size.
    for (std::size_t seed = 0; seed < m; ++seed) {
      std::vector<int> clique{static_cast<int>(seed)};
      std::vector<int> cand = adj[seed];
      while (!cand.empty()) {
        const int csc = next_stamp();
        for (int x : cand) mark[static_cast<std::size_t>(x)] = csc;
        int best = -1;
        std::size_t best_score = 0;
        for (int x : cand) {
          if (!charge(static_cast<std::uint64_t>(adj[static_cast<std::size_t>(x)].size()) + 1)) {
            out.status = ChannelOutcome::Status::kWorkCap;
            return out;
          }
          std::size_t score = 0;
          for (int y : adj[static_cast<std::size_t>(x)])
            if (mark[static_cast<std::size_t>(y)] == csc) ++score;
          if (best < 0 || score > best_score || (score == best_score && x < best)) {
            best = x;
            best_score = score;
          }
        }
        clique.push_back(best);
        if (clique.size() == target) {
          out.status = ChannelOutcome::Status::kFound;
          out.clique = std::move(clique);
          return out;
        }
        if (!charge(static_cast<std::uint64_t>(cand.size()))) {
          out.status = ChannelOutcome::Status::kWorkCap;
          return out;
        }
        const int nsc = next_stamp();
        for (int y : adj[static_cast<std::size_t>(best)])
          mark[static_cast<std::size_t>(y)] = nsc;
        std::vector<int> next;
        next.reserve(cand.size());
        for (int x : cand)
          if (mark[static_cast<std::size_t>(x)] == nsc) next.push_back(x);
        cand = std::move(next);
      }
    }

    // Exact target-clique search (degree-ordered branching, candidate
    // prefix pruning), fail-closed under the same charged work cap.
    std::vector<int> all(m);
    for (std::size_t i = 0; i < m; ++i) all[i] = static_cast<int>(i);
    std::sort(all.begin(), all.end(), [&](int x, int y) {
      if (adj[static_cast<std::size_t>(x)].size() != adj[static_cast<std::size_t>(y)].size())
        return adj[static_cast<std::size_t>(x)].size() > adj[static_cast<std::size_t>(y)].size();
      return x < y;
    });
    std::vector<int> found;
    std::function<bool(std::vector<int>&, const std::vector<int>&)> dfs;
    dfs = [&](std::vector<int>& clique, const std::vector<int>& cand) -> bool {
      if (clique.size() == target) {
        found = clique;
        return true;
      }
      for (int idx = static_cast<int>(cand.size()) - 1; idx >= 0; --idx) {
        if (work_capped) return false;
        if (clique.size() + static_cast<std::size_t>(idx + 1) < target) return false;
        if (!charge(static_cast<std::uint64_t>(idx) + 1)) return false;
        const int v = cand[static_cast<std::size_t>(idx)];
        const int nsc = next_stamp();
        for (int u : adj[static_cast<std::size_t>(v)])
          mark[static_cast<std::size_t>(u)] = nsc;
        std::vector<int> next;
        next.reserve(static_cast<std::size_t>(idx));
        for (int t = 0; t < idx; ++t) {
          const int u = cand[static_cast<std::size_t>(t)];
          if (mark[static_cast<std::size_t>(u)] == nsc) next.push_back(u);
        }
        clique.push_back(v);
        if (dfs(clique, next)) return true;
        clique.pop_back();
      }
      return false;
    };
    std::vector<int> empty;
    dfs(empty, all);
    if (work_capped) {
      out.status = ChannelOutcome::Status::kWorkCap;
      return out;
    }
    if (found.size() == target) {
      out.status = ChannelOutcome::Status::kFound;
      out.clique = std::move(found);
      return out;
    }
    out.status = ChannelOutcome::Status::kNoHit;
    return out;
  };

  const auto emit = [&](const ChannelOutcome& outcome) {
    std::vector<int> selected = outcome.clique;
    std::sort(selected.begin(), selected.end());
    const std::size_t coords = outcome.coords;
    if (selected.size() != coords + 1) return abstain("weighted_row_rederivation_failed");
    det.alo_groups.clear();
    for (int gi : selected)
      det.alo_groups.push_back(primary[static_cast<std::size_t>(gi)]);
    det.amo_groups.clear();
    for (std::size_t q = 0; q < coords; ++q) {
      std::vector<int> row;
      row.reserve(selected.size());
      for (int gi : selected)
        row.push_back(outcome.aligned[static_cast<std::size_t>(gi)][q]);
      std::sort(row.begin(), row.end());
      det.amo_groups.push_back(std::move(row));
    }
    // Self-verify the sub-partition before emitting (defence in depth;
    // the checker re-derives independently regardless).
    std::vector<int> alo_concat, amo_concat;
    for (const auto& g : det.alo_groups)
      alo_concat.insert(alo_concat.end(), g.begin(), g.end());
    for (const auto& g : det.amo_groups)
      amo_concat.insert(amo_concat.end(), g.begin(), g.end());
    std::vector<int> alo_sorted = alo_concat;
    std::sort(alo_sorted.begin(), alo_sorted.end());
    if (!is_exact_partition(amo_concat, alo_sorted)) {
      det.alo_groups.clear();
      det.amo_groups.clear();
      return abstain("weighted_row_rederivation_failed");
    }
    for (const auto& g : det.amo_groups) {
      if (missing_pairs(g, binset) != 0) {
        det.alo_groups.clear();
        det.amo_groups.clear();
        return abstain("weighted_row_rederivation_failed");
      }
    }
    det.kind = FarkasDetectionKind::kRefuted;
    det.reason = "weighted:" + outcome.source;
    det.rhs_diff = 1;
    det.weighted_coordinates = coords;
    det.weighted_work = work;
    std::uint64_t cited = 0, nnz = 0;
    for (const auto& group : det.alo_groups) {
      FarkasRow row;
      row.templ = FarkasTemplate::kAtLeastOne;
      row.literals = group;
      row.multiplier = 1;
      det.certificate.rows.push_back(row);
      cited += group.size();
      nnz += group.size();
    }
    for (const auto& group : det.amo_groups) {
      FarkasRow row;
      row.templ = FarkasTemplate::kAtMostOne;
      row.literals = group;
      row.multiplier = -1;
      det.certificate.rows.push_back(row);
      cited += static_cast<std::uint64_t>(group.size()) * (group.size() - 1);
      nnz += group.size();
    }
    det.cited = cited;
    det.nnz = nnz;
    det.rows = det.certificate.rows.size();
    det.bits = 1;
    det.certificate.has_bounds = true;
    det.certificate.declared_rows = det.rows;
    det.certificate.declared_nnz = nnz;
    det.certificate.declared_cited = cited;
    det.certificate.declared_bits = 1;
    return det;
  };

  bool searched = false;
  bool capped = false;
  {
    const ChannelOutcome pos = run_channel(primary, max_width, "position-transpose");
    if (pos.status == ChannelOutcome::Status::kWorkCap)
      return abstain("weighted_cap_work");
    if (pos.status == ChannelOutcome::Status::kFound) return emit(pos);
    if (pos.status == ChannelOutcome::Status::kNoHit) searched = true;
    if (pos.status == ChannelOutcome::Status::kCappedSubsystem) capped = true;
  }
  if (comp_transversal) {
    const ChannelOutcome comp =
        run_channel(aligned_comp, comp_count, "graph-components-transpose");
    if (comp.status == ChannelOutcome::Status::kWorkCap)
      return abstain("weighted_cap_work");
    if (comp.status == ChannelOutcome::Status::kFound) return emit(comp);
    if (comp.status == ChannelOutcome::Status::kNoHit) searched = true;
    if (comp.status == ChannelOutcome::Status::kCappedSubsystem) capped = true;
  }
  if (searched) return abstain("weighted_no_subsystem");
  if (capped) return abstain("weighted_cap_subsystem");
  return abstain("weighted_no_alignment");
}

// ---------------------------------------------------------------------------
// Staged Farkas v2 (see farkas.hpp).  Everything below is additive: the v1
// parser/checker/detector above are untouched.

namespace {

// Normalised >= form of a val()-form row: SUM coeff[v]*x_v >= rhs.
struct StagedLin {
  std::unordered_map<int, Int128> coeff;
  Int128 rhs{};
};

bool i128_eq(const Int128& a, const Int128& b) { return a.lo == b.lo && a.hi == b.hi; }

StagedLin staged_lin_from_val(bool ge, std::int64_t rhs_val,
                              const std::vector<int>& lits) {
  StagedLin lin;
  std::uint64_t neg = 0;
  for (int lit : lits) {
    const int var = std::abs(lit);
    Int128& slot = lin.coeff[var];
    const Int128 delta = lit > 0 ? i128_from_i64(1) : i128_from_i64(-1);
    add128(slot, delta);  // distinct vars checked by caller; cannot overflow
    if (lit < 0) ++neg;
  }
  // ge: SUM coeff x >= rhs_val - neg.  le: SUM -coeff x >= neg - rhs_val.
  Int128 base = i128_from_i64(rhs_val);
  Int128 neg128 = i128_from_i64(static_cast<std::int64_t>(neg));
  Int128 r{};
  if (ge) {
    // base - neg (neg fits comfortably; use two's-complement via negation)
    r = base;
    Int128 n = i128_neg(neg128);
    add128(r, n);
  } else {
    r = neg128;
    Int128 n = i128_neg(base);
    add128(r, n);
    for (auto& [var, value] : lin.coeff) value = i128_neg(value);
  }
  lin.rhs = r;
  return lin;
}

bool staged_lin_equal(const StagedLin& a, const StagedLin& b) {
  if (!i128_eq(a.rhs, b.rhs)) return false;
  std::size_t na = 0, nb = 0;
  for (const auto& [v, c] : a.coeff)
    if (!i128_is_zero(c)) ++na;
  for (const auto& [v, c] : b.coeff)
    if (!i128_is_zero(c)) ++nb;
  if (na != nb) return false;
  for (const auto& [v, c] : a.coeff) {
    if (i128_is_zero(c)) continue;
    const auto it = b.coeff.find(v);
    if (it == b.coeff.end() || i128_is_zero(it->second) || !i128_eq(c, it->second))
      return false;
  }
  return true;
}

// Premise coefficients are +-1 by construction (every record converts from
// a val() row over distinct vars); anything else fails closed.
bool i128_pm1(const Int128& v, int& sign) {
  const Int128 one = i128_from_i64(1);
  const Int128 mone = i128_from_i64(-1);
  if (i128_eq(v, one)) { sign = 1; return true; }
  if (i128_eq(v, mone)) { sign = -1; return true; }
  return false;
}

bool i128_fits_i64(const Int128& v, std::int64_t& out) {
  const std::int64_t lo = static_cast<std::int64_t>(v.lo);
  if (v.hi != (lo < 0 ? -1 : 0)) return false;
  out = lo;
  return true;
}

struct StagedProc {
  StagedLin lin;  // normalised >= form
  bool ge = true;
  std::uint64_t nnz = 0;
  FarkasStagedKind kind = FarkasStagedKind::kT1;
  int fix_var = 0;  // kFix only
};

bool staged_distinct_vars(const std::vector<int>& lits) {
  std::unordered_set<int> seen;
  seen.reserve(lits.size() * 2 + 1);
  for (int lit : lits) {
    if (lit == 0) return false;
    if (!seen.insert(std::abs(lit)).second) return false;
  }
  return true;
}

// Aggregates one segment.  Terms are (record id, multiplier on the premise
// in its stated sense); sign discipline: ge premises take mult > 0, le
// premises mult < 0 (as v1).  Updates agg (normalised >=), zeff_add and
// bits_max.  Exact 128-bit; overflow rejects.
bool staged_aggregate(const std::vector<std::pair<std::int64_t, std::int64_t>>& terms,
                      const std::unordered_map<std::int64_t, StagedProc>& by_id,
                      StagedLin& agg, std::uint64_t& zeff_add,
                      std::uint64_t& bits_max, std::string& error) {
  if (terms.empty()) { error = "empty segment"; return false; }
  for (const auto& [rec_id, mult] : terms) {
    const auto it = by_id.find(rec_id);
    if (it == by_id.end()) { error = "segment cites unknown/later record"; return false; }
    if (mult == 0) { error = "zero segment multiplier"; return false; }
    if (mult == INT64_MIN) { error = "segment multiplier overflow"; return false; }
    const StagedProc& prem = it->second;
    if (prem.ge && mult < 0) { error = "segment sign invalid for ge premise"; return false; }
    if (!prem.ge && mult > 0) { error = "segment sign invalid for le premise"; return false; }
    const std::int64_t norm_mult = prem.ge ? mult : -mult;  // > 0
    bits_max = std::max(bits_max, abs_bit_length(mult));
    if (abs_bit_length(mult) > kMaxFarkasMultiplierBits) {
      error = "cap_exceeded multiplier bits";
      return false;
    }
    if (prem.nnz > kMaxFarkasStagedZeff ||
        zeff_add > kMaxFarkasStagedZeff - prem.nnz) {
      error = "cap_exceeded Zeff";
      return false;
    }
    zeff_add += prem.nnz;
    for (const auto& [var, coeff] : prem.lin.coeff) {
      if (i128_is_zero(coeff)) continue;
      int sign = 0;
      if (!i128_pm1(coeff, sign)) { error = "premise coefficient not +-1"; return false; }
      Int128 delta = i128_from_i64(norm_mult);
      if (sign < 0) delta = i128_neg(delta);
      Int128& slot = agg.coeff[var];
      if (!add128(slot, delta)) { error = "exact accumulation overflow"; return false; }
    }
    std::int64_t prem_rhs = 0;
    if (!i128_fits_i64(prem.lin.rhs, prem_rhs)) {
      error = "premise rhs out of range";
      return false;
    }
    const std::uint64_t mag = prem_rhs < 0
        ? ~static_cast<std::uint64_t>(prem_rhs) + 1
        : static_cast<std::uint64_t>(prem_rhs);
    Int128 delta{};
    if (!i128_from_mul_i64_u64(norm_mult, mag, delta)) {
      error = "exact accumulation overflow";
      return false;
    }
    if (prem_rhs < 0) delta = i128_neg(delta);
    if (!add128(agg.rhs, delta)) { error = "exact accumulation overflow"; return false; }
  }
  for (auto itc = agg.coeff.begin(); itc != agg.coeff.end();) {
    if (i128_is_zero(itc->second)) itc = agg.coeff.erase(itc);
    else ++itc;
  }
  return true;
}

}  // namespace

bool parse_farkas_staged_certificate(std::istream& input,
                                     FarkasStagedCertificate& cert,
                                     std::string& error) {
  cert = FarkasStagedCertificate{};
  error.clear();
  FarkasStagedCertificate out;
  std::unordered_set<std::int64_t> ids;
  bool saw_magic = false;
  bool saw_staged_flag = false;
  bool saw_end = false;
  bool refute_closed = false;
  bool in_seg = false;
  bool in_refute = false;
  std::string line;
  std::uint64_t lineno = 0;
  const auto perr = [&](const std::string& what) {
    error = what + " at line " + std::to_string(lineno);
    return false;
  };
  while (std::getline(input, line)) {
    ++lineno;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    const auto tokens = split_tokens(line);
    if (tokens.empty()) continue;
    if (tokens[0] == "c") {
      if (tokens.size() >= 3 && tokens[1] == "farkas-cert") {
        if (tokens[2] != "v2-staged") return perr("unsupported farkas-cert version");
        saw_magic = true;
      } else if (tokens.size() >= 3 && tokens[1] == "formula_id_original") {
        out.has_formula_id = true;
        out.formula_id_original = tokens[2];
      } else if (tokens.size() >= 3 && tokens[1] == "farkas_staged") {
        if (tokens[2] != "1") return perr("farkas_staged must be 1");
        saw_staged_flag = true;
      } else if (tokens.size() >= 2 && tokens[1] == "bounds") {
        std::uint64_t r = 0, z = 0, d = 0, b = 0, ze = 0, w = 0;
        bool hr = false, hz = false, hd = false, hb = false, he = false, hw = false;
        for (std::size_t i = 2; i < tokens.size(); ++i) {
          const auto eq = tokens[i].find('=');
          if (eq == std::string::npos) continue;
          std::uint64_t value = 0;
          if (!parse_u64_token(tokens[i].substr(eq + 1), value))
            return perr("bad bounds value");
          const std::string key = tokens[i].substr(0, eq);
          if (key == "R") { r = value; hr = true; }
          else if (key == "Z") { z = value; hz = true; }
          else if (key == "D") { d = value; hd = true; }
          else if (key == "B") { b = value; hb = true; }
          else if (key == "Zeff") { ze = value; he = true; }
          else if (key == "W") { w = value; hw = true; }
        }
        if (hr && hz && hd && hb && he && hw) {
          out.has_bounds = true;
          out.declared_rows = r;
          out.declared_nnz = z;
          out.declared_cited = d;
          out.declared_bits = b;
          out.declared_eff_nnz = ze;
          out.declared_work = w;
        }
      }
      continue;
    }
    if (tokens[0] == "end") { saw_end = true; break; }
    if (!saw_magic) return perr("missing 'c farkas-cert v2-staged' header");
    if (tokens[0] == "endseg") {
      if (!in_seg) return perr("endseg without seg");
      in_seg = false;
      if (in_refute) { in_refute = false; refute_closed = true; }
      continue;
    }
    if (tokens[0] == "term") {
      if (!in_seg) return perr("term outside segment");
      std::int64_t rid = 0, mult = 0;
      if (tokens.size() != 3 || !parse_i64(tokens[1], rid) || !parse_i64(tokens[2], mult))
        return perr("malformed term");
      if (in_refute) out.refute_terms.emplace_back(rid, mult);
      else out.records.back().terms.emplace_back(rid, mult);
      continue;
    }
    if (in_seg) return perr("directive inside segment");
    if (refute_closed) return perr("statement after refute segment");
    if (tokens[0] == "row") {
      std::int64_t id = 0;
      if (tokens.size() < 6 || !parse_i64(tokens[1], id)) return perr("malformed row");
      if (!ids.insert(id).second) return perr("duplicate record id");
      FarkasStagedRecord rec;
      rec.id = id;
      if (tokens[2] == "T1") {
        rec.kind = FarkasStagedKind::kT1;
        if (tokens[3] != "ge") return perr("T1 row must be ge");
      } else if (tokens[2] == "T2" || tokens[2] == "T2D") {
        rec.kind = tokens[2] == "T2" ? FarkasStagedKind::kT2
                                      : FarkasStagedKind::kT2Derived;
        if (tokens[3] != "le") return perr("T2/T2D row must be le");
      } else {
        return perr("unknown row template");
      }
      rec.ge = tokens[3] == "ge";
      if (!parse_i64(tokens[4], rec.rhs)) return perr("bad row rhs");
      for (std::size_t i = 5; i < tokens.size(); ++i) {
        std::int64_t lit = 0;
        if (!parse_i64(tokens[i], lit) || lit == 0 || lit < INT_MIN || lit > INT_MAX)
          return perr("bad literal");
        rec.literals.push_back(static_cast<int>(lit));
      }
      out.records.push_back(std::move(rec));
      continue;
    }
    if (tokens[0] == "seg") {
      if (tokens.size() >= 2 && tokens[1] == "refute") {
        if (tokens.size() != 2) return perr("malformed refute segment");
        if (out.has_refute) return perr("duplicate refute segment");
        out.has_refute = true;
        in_seg = true;
        in_refute = true;
        continue;
      }
      std::int64_t id = 0;
      // seg <id> derive <ge|le> <rhs> <lit>...
      if (tokens.size() < 7 || tokens[2] != "derive" || !parse_i64(tokens[1], id))
        return perr("malformed seg");
      if (!ids.insert(id).second) return perr("duplicate record id");
      if (tokens[3] != "ge" && tokens[3] != "le") return perr("seg sense must be ge/le");
      FarkasStagedRecord rec;
      rec.id = id;
      rec.kind = FarkasStagedKind::kDerived;
      rec.ge = tokens[3] == "ge";
      if (!parse_i64(tokens[4], rec.rhs)) return perr("bad seg rhs");
      for (std::size_t i = 5; i < tokens.size(); ++i) {
        std::int64_t lit = 0;
        if (!parse_i64(tokens[i], lit) || lit == 0 || lit < INT_MIN || lit > INT_MAX)
          return perr("bad literal");
        rec.literals.push_back(static_cast<int>(lit));
      }
      out.records.push_back(std::move(rec));
      in_seg = true;
      in_refute = false;
      continue;
    }
    if (tokens[0] == "fix") {
      // fix <id> <t> eq_ge=<row_id> eq_le=<row_id>
      std::int64_t id = 0, t = 0;
      if (tokens.size() < 4 || !parse_i64(tokens[1], id) || !parse_i64(tokens[2], t) ||
          t <= 0 || t > INT_MAX)
        return perr("malformed fix");
      if (!ids.insert(id).second) return perr("duplicate record id");
      FarkasStagedRecord rec;
      rec.id = id;
      rec.kind = FarkasStagedKind::kFix;
      rec.ge = true;
      rec.rhs = 1;
      rec.literals = {static_cast<int>(t)};
      bool have_ge = false, have_le = false;
      for (std::size_t i = 3; i < tokens.size(); ++i) {
        const auto eq = tokens[i].find('=');
        if (eq == std::string::npos) return perr("malformed fix premise");
        std::int64_t val = 0;
        if (!parse_i64(tokens[i].substr(eq + 1), val)) return perr("malformed fix premise");
        const std::string key = tokens[i].substr(0, eq);
        if (key == "eq_ge") { rec.eq_ge_id = val; have_ge = true; }
        else if (key == "eq_le") { rec.eq_le_id = val; have_le = true; }
      }
      if (!have_ge || !have_le) return perr("fix needs eq_ge and eq_le");
      out.records.push_back(std::move(rec));
      continue;
    }
    if (tokens[0] == "restrict") {
      // restrict <id> ge 1 <out lit>... src <lit>... by <fix_id>...
      std::int64_t id = 0, rhs = 0;
      if (tokens.size() < 4 || !parse_i64(tokens[1], id)) return perr("malformed restrict");
      if (!ids.insert(id).second) return perr("duplicate record id");
      if (tokens[2] != "ge") return perr("restrict must be ge");
      if (!parse_i64(tokens[3], rhs)) return perr("bad restrict rhs");
      std::size_t src_at = tokens.size(), by_at = tokens.size();
      for (std::size_t i = 4; i < tokens.size(); ++i) {
        if (tokens[i] == "src" && src_at == tokens.size()) src_at = i;
        else if (tokens[i] == "by" && src_at != tokens.size() && by_at == tokens.size())
          by_at = i;
      }
      if (src_at == tokens.size() || by_at == tokens.size() || src_at == 4 ||
          by_at == src_at + 1 || by_at + 1 >= tokens.size())
        return perr("malformed restrict sections");
      FarkasStagedRecord rec;
      rec.id = id;
      rec.kind = FarkasStagedKind::kRestrict;
      rec.ge = true;
      rec.rhs = rhs;
      const auto read_lits = [&](std::size_t begin, std::size_t end,
                                 std::vector<int>& dst) {
        for (std::size_t i = begin; i < end; ++i) {
          std::int64_t lit = 0;
          if (!parse_i64(tokens[i], lit) || lit == 0 || lit < INT_MIN || lit > INT_MAX)
            return false;
          dst.push_back(static_cast<int>(lit));
        }
        return true;
      };
      if (!read_lits(4, src_at, rec.literals) ||
          !read_lits(src_at + 1, by_at, rec.src_literals))
        return perr("bad restrict literal");
      for (std::size_t i = by_at + 1; i < tokens.size(); ++i) {
        std::int64_t fid = 0;
        if (!parse_i64(tokens[i], fid)) return perr("bad restrict fix id");
        rec.restrict_fix_ids.push_back(fid);
      }
      out.records.push_back(std::move(rec));
      continue;
    }
    return perr("unknown directive");
  }
  if (!saw_magic) { error = "missing 'c farkas-cert v2-staged' header"; return false; }
  if (!saw_staged_flag) { error = "missing 'c farkas_staged 1' line"; return false; }
  if (in_seg) { error = "unterminated segment"; return false; }
  if (!saw_end) { error = "missing end terminator"; return false; }
  if (!out.has_refute || out.refute_terms.empty()) {
    error = "missing refute segment";
    return false;
  }
  cert = std::move(out);
  return true;
}

std::string write_farkas_staged_certificate(const FarkasStagedCertificate& cert) {
  std::ostringstream out;
  out << "c farkas-cert v2-staged\n";
  if (cert.has_formula_id)
    out << "c formula_id_original " << cert.formula_id_original << "\n";
  out << "c farkas_staged 1\n";
  if (cert.has_bounds)
    out << "c bounds R=" << cert.declared_rows << " Z=" << cert.declared_nnz
        << " D=" << cert.declared_cited << " B=" << cert.declared_bits
        << " Zeff=" << cert.declared_eff_nnz << " W=" << cert.declared_work << "\n";
  const auto lits = [&](const std::vector<int>& ls) {
    for (int lit : ls) out << ' ' << lit;
  };
  for (const auto& rec : cert.records) {
    switch (rec.kind) {
      case FarkasStagedKind::kT1:
        out << "row " << rec.id << " T1 ge " << rec.rhs; lits(rec.literals); out << "\n";
        break;
      case FarkasStagedKind::kT2:
        out << "row " << rec.id << " T2 le " << rec.rhs; lits(rec.literals); out << "\n";
        break;
      case FarkasStagedKind::kT2Derived:
        out << "row " << rec.id << " T2D le " << rec.rhs; lits(rec.literals); out << "\n";
        break;
      case FarkasStagedKind::kDerived:
        out << "seg " << rec.id << " derive " << (rec.ge ? "ge" : "le") << ' ' << rec.rhs;
        lits(rec.literals); out << "\n";
        for (const auto& [rid, mult] : rec.terms) out << "term " << rid << ' ' << mult << "\n";
        out << "endseg\n";
        break;
      case FarkasStagedKind::kFix:
        out << "fix " << rec.id << ' ' << (rec.literals.empty() ? 0 : rec.literals[0])
            << " eq_ge=" << rec.eq_ge_id << " eq_le=" << rec.eq_le_id << "\n";
        break;
      case FarkasStagedKind::kRestrict:
        out << "restrict " << rec.id << " ge " << rec.rhs; lits(rec.literals);
        out << " src"; lits(rec.src_literals); out << " by";
        for (std::int64_t fid : rec.restrict_fix_ids) out << ' ' << fid;
        out << "\n";
        break;
    }
  }
  if (cert.has_refute) {
    out << "seg refute\n";
    for (const auto& [rid, mult] : cert.refute_terms)
      out << "term " << rid << ' ' << mult << "\n";
    out << "endseg\n";
  }
  out << "end\n";
  return out.str();
}

FarkasStagedCheckResult check_farkas_staged(
    const std::vector<std::vector<int>>& cnf, const FarkasStagedCertificate& cert,
    const std::string& expected_formula_id) {
  FarkasStagedCheckResult result;
  result.formula_id_original = cert.has_formula_id ? cert.formula_id_original : "";
  const auto fail = [&](const std::string& message) {
    result.ok = false;
    result.refuted = false;
    result.message = message;
    return result;
  };
  if (!expected_formula_id.empty()) {
    if (!cert.has_formula_id) return fail("certificate has no formula_id_original");
    if (cert.formula_id_original != expected_formula_id)
      return fail("formula_id_original mismatch");
  }
  if (cert.records.empty()) return fail("empty staged certificate");
  if (!cert.has_refute || cert.refute_terms.empty())
    return fail("missing refute segment");
  if (cert.records.size() > kMaxFarkasRows) return fail("cap_exceeded rows");
  {
    std::unordered_set<std::int64_t> seen_ids;
    seen_ids.reserve(cert.records.size() * 2 + 1);
    for (const auto& rec : cert.records)
      if (!seen_ids.insert(rec.id).second) return fail("duplicate record id");
  }

  ClauseSet clause_set;
  clause_set.reserve(cnf.size() * 2 + 1);
  for (const auto& clause : cnf) clause_set.insert(clause_key(clause));
  const BinSet binset = binary_clause_set(cnf);

  std::unordered_set<std::string> cited_clauses;
  std::uint64_t d_scan = 0;
  const auto cite = [&](const std::vector<int>& clause) {
    std::string key = clause_key(clause);
    if (cited_clauses.insert(key).second) {
      if (clause.size() > kMaxFarkasD || d_scan > kMaxFarkasD - clause.size())
        return false;
      d_scan += clause.size();
    }
    return true;
  };
  const auto pair_precheck = [&](std::uint64_t n, std::uint64_t width) {
    if (n < 2) return true;
    const std::uint64_t pairs = n * (n - 1) / 2;
    if (pairs > UINT64_MAX / width) return false;
    const std::uint64_t est = pairs * width;
    return !(est > kMaxFarkasD || d_scan > kMaxFarkasD - est);
  };

  std::unordered_map<std::int64_t, StagedProc> by_id;
  std::unordered_map<std::int64_t, const FarkasStagedRecord*> cert_rec_by_id;
  cert_rec_by_id.reserve(cert.records.size() * 2 + 1);
  for (const auto& cand : cert.records) cert_rec_by_id[cand.id] = &cand;
  std::unordered_map<int, std::int64_t> fixed_var;   // t -> fix record id
  std::unordered_map<int, int> lit_to_s;             // y literal -> s var (restrict)
  std::uint64_t nnz = 0, zeff = 0, bits = 0;

  for (const auto& rec : cert.records) {
    const std::size_t size = rec.literals.size();
    const bool is_t2 = rec.kind == FarkasStagedKind::kT2 ||
                       rec.kind == FarkasStagedKind::kT2Derived;
    if (!is_t2 && size < 1) return fail("staged record is empty");
    if (is_t2 && size < 2) return fail("staged T2/T2D row needs at least 2 literals");
    if (!staged_distinct_vars(rec.literals)) return fail("repeated variable in staged record");
    if (size > kMaxFarkasZ || nnz > kMaxFarkasZ - size) return fail("cap_exceeded Z");
    nnz += size;

    StagedProc proc;
    proc.ge = rec.ge;
    proc.nnz = size;
    proc.kind = rec.kind;

    switch (rec.kind) {
      case FarkasStagedKind::kT1: {
        if (!rec.ge || rec.rhs != 1) return fail("T1 staged row must be ge 1");
        if (!clause_set.count(clause_key(rec.literals)))
          return fail("T1 row is not a clause of the CNF");
        if (!cite(rec.literals)) return fail("cap_exceeded D");
        break;
      }
      case FarkasStagedKind::kT2: {
        if (rec.ge || rec.rhs != 1) return fail("T2 staged row must be le 1");
        if (!pair_precheck(size, 2)) return fail("cap_exceeded D");
        if (missing_pairs(rec.literals, binset) != 0)
          return fail("T2 row has a missing pair clause");
        for (std::size_t i = 0; i < size; ++i)
          for (std::size_t j = i + 1; j < size; ++j)
            if (!cite({-rec.literals[i], -rec.literals[j]})) return fail("cap_exceeded D");
        break;
      }
      case FarkasStagedKind::kT2Derived: {
        if (rec.ge || rec.rhs != 1) return fail("T2D staged row must be le 1");
        if (!pair_precheck(size, 4)) return fail("cap_exceeded D");
        // Every pair must come from a width-4 clause restricted by two
        // distinct earlier fixes: {-s_a, -s_b, -lit_a, -lit_b} in the CNF,
        // with lit -> s taken from earlier single-fix restrict records.
        for (std::size_t i = 0; i < size; ++i) {
          for (std::size_t j = i + 1; j < size; ++j) {
            const int a = rec.literals[i], b = rec.literals[j];
            const auto ia = lit_to_s.find(a), ib = lit_to_s.find(b);
            if (ia == lit_to_s.end() || ib == lit_to_s.end())
              return fail("T2D literal has no restricted source clause");
            if (ia->second == ib->second)
              return fail("T2D pair from same hole");
            if (!fixed_var.count(ia->second) || !fixed_var.count(ib->second))
              return fail("T2D restricting fix missing");
            const std::vector<int> width4{-ia->second, -ib->second, -a, -b};
            if (!clause_set.count(clause_key(width4)))
              return fail("T2D pair has no width-4 source clause");
            if (!cite(width4)) return fail("cap_exceeded D");
          }
        }
        break;
      }
      case FarkasStagedKind::kDerived: {
        StagedLin agg;
        std::string err;
        if (!staged_aggregate(rec.terms, by_id, agg, zeff, bits, err))
          return fail("derive segment: " + err);
        const StagedLin claimed = staged_lin_from_val(rec.ge, rec.rhs, rec.literals);
        if (!staged_lin_equal(agg, claimed))
          return fail("derive segment does not recompute the claimed row");
        proc.lin = std::move(agg);
        break;
      }
      case FarkasStagedKind::kFix: {
        // T-EQ1 (integer template, round1-01 A3): premises are (i) the
        // equality SUM_{i in S} x_i = 1 over booleans -- a derived >= row
        // and a <= row over the same positive support S, both rhs 1 --
        // and (ii) the binary (-x_i v t) for EVERY i in S.  Then t = 1:
        // t = 0 forces every x_i = 0, contradicting (i) over integers.
        // The checker enumerates S and all binaries itself; each premise
        // is necessary (A3 counterexamples), so any absence rejects.
        if (!rec.ge || rec.rhs != 1 || size != 1)
          return fail("fix record must be the unit ge 1 row {+t}");
        const int t = rec.literals[0];
        if (t <= 0) return fail("fix var must be positive");
        const auto ige = by_id.find(rec.eq_ge_id);
        const auto ile = by_id.find(rec.eq_le_id);
        if (ige == by_id.end() || ile == by_id.end())
          return fail("fix cites unknown/later premise row");
        // Recover the cited rows' supports/senses from the certificate.
        const auto itge_rec = cert_rec_by_id.find(rec.eq_ge_id);
        const auto itle_rec = cert_rec_by_id.find(rec.eq_le_id);
        if (itge_rec == cert_rec_by_id.end() || itle_rec == cert_rec_by_id.end())
          return fail("fix premise row not found");
        const FarkasStagedRecord* ge_rec = itge_rec->second;
        const FarkasStagedRecord* le_rec = itle_rec->second;
        if (!ge_rec->ge || ge_rec->rhs != 1 || le_rec->ge || le_rec->rhs != 1)
          return fail("T-EQ1 equality premises must be >=1 and <=1 rows");
        std::vector<int> s_ge = ge_rec->literals, s_le = le_rec->literals;
        std::sort(s_ge.begin(), s_ge.end());
        std::sort(s_le.begin(), s_le.end());
        if (s_ge != s_le) return fail("T-EQ1 premises disagree on support");
        if (s_ge.empty()) return fail("T-EQ1 support is empty");
        for (int lit : s_ge) {
          if (lit <= 0) return fail("T-EQ1 prototype needs positive support literals");
          if (lit == t) return fail("T-EQ1 fix var inside support");
          if (!binset.count(pair_key(-lit, t)))
            return fail("T-EQ1 premise binary missing for a support literal");
        }
        if (!pair_precheck(s_ge.size(), 2)) return fail("cap_exceeded D");
        for (int lit : s_ge)
          if (!cite({-lit, t})) return fail("cap_exceeded D");
        // Premise rows really are SUM_S >= 1 / <= 1 in normalised form.
        {
          StagedLin expect_ge = staged_lin_from_val(true, 1, s_ge);
          StagedLin expect_le = staged_lin_from_val(false, 1, s_le);
          if (!staged_lin_equal(ige->second.lin, expect_ge) ||
              !staged_lin_equal(ile->second.lin, expect_le))
            return fail("T-EQ1 premise rows are not the claimed equalities");
        }
        if (!fixed_var.emplace(t, rec.id).second)
          return fail("duplicate fix for the same var");
        proc.fix_var = t;
        break;
      }
      case FarkasStagedKind::kRestrict: {
        if (!rec.ge || rec.rhs != 1) return fail("restrict row must be ge 1");
        if (rec.src_literals.empty() || rec.restrict_fix_ids.empty())
          return fail("restrict needs a source clause and at least one fix");
        if (!staged_distinct_vars(rec.src_literals))
          return fail("restrict source has a repeated variable");
        if (!clause_set.count(clause_key(rec.src_literals)))
          return fail("restrict source is not a clause of the CNF");
        if (!cite(rec.src_literals)) return fail("cap_exceeded D");
        std::unordered_set<int> removed;
        std::unordered_set<std::int64_t> seen_fix;
        for (std::int64_t fid : rec.restrict_fix_ids) {
          if (!seen_fix.insert(fid).second) return fail("duplicate restrict fix");
          const auto itf = by_id.find(fid);
          if (itf == by_id.end() || itf->second.kind != FarkasStagedKind::kFix)
            return fail("restrict cites unknown/later/non-fix record");
          removed.insert(-itf->second.fix_var);
        }
        for (int lit : removed)
          if (std::find(rec.src_literals.begin(), rec.src_literals.end(), lit) ==
              rec.src_literals.end())
            return fail("restrict fix var does not occur negated in source");
        std::vector<int> remaining;
        for (int lit : rec.src_literals)
          if (!removed.count(lit)) remaining.push_back(lit);
        std::sort(remaining.begin(), remaining.end());
        std::vector<int> out_sorted = rec.literals;
        std::sort(out_sorted.begin(), out_sorted.end());
        if (remaining != out_sorted)
          return fail("restrict output is not source minus fixed literals");
        // Single-fix restricts feed the T2D literal -> s map.
        if (rec.restrict_fix_ids.size() == 1) {
          const int t = by_id.at(rec.restrict_fix_ids[0]).fix_var;
          for (int lit : rec.literals) {
            const auto [itmap, inserted] = lit_to_s.emplace(lit, t);
            if (!inserted && itmap->second != t)
              return fail("literal restricted from two different fixes");
          }
        }
        break;
      }
    }

    if (rec.kind != FarkasStagedKind::kDerived) {
      proc.lin = staged_lin_from_val(rec.ge, rec.rhs, rec.literals);
    }
    proc.ge = rec.ge;
    by_id.emplace(rec.id, std::move(proc));
  }

  // Final refutation segment: must aggregate to 0 >= rhs with rhs > 0.
  StagedLin agg;
  std::string err;
  if (!staged_aggregate(cert.refute_terms, by_id, agg, zeff, bits, err))
    return fail("refute segment: " + err);
  if (!agg.coeff.empty()) return fail("refute segment has nonzero coefficient");
  const Int128 zero128{};
  if (!i128_greater(agg.rhs, zero128)) return fail("no contradiction (margin <= 0)");

  result.rows = cert.records.size();
  result.cited = d_scan;
  result.nnz = nnz;
  result.eff_nnz = zeff;
  result.bits = bits;
  const std::uint64_t words = (bits + 63) / 64;
  if (words != 0 && zeff > (UINT64_MAX - d_scan) / words) return fail("cap_exceeded W");
  result.work = d_scan + zeff * words;
  {
    std::int64_t m = 0;
    if (agg.rhs.hi == 0 && agg.rhs.lo <= static_cast<std::uint64_t>(INT64_MAX))
      m = static_cast<std::int64_t>(agg.rhs.lo);
    else
      m = INT64_MAX;
    result.margin = m;
  }

  if (cert.has_bounds &&
      (cert.declared_rows != result.rows || cert.declared_nnz != nnz ||
       cert.declared_cited != d_scan || cert.declared_bits != bits ||
       cert.declared_eff_nnz != zeff || cert.declared_work != result.work))
    return fail("declared bounds mismatch");

  result.ok = true;
  result.refuted = true;
  result.message = "staged Farkas refutation verified";
  return result;
}

FarkasStagedCheckResult check_farkas_staged(
    const std::vector<std::vector<int>>& cnf, std::istream& cert_text,
    const std::string& expected_formula_id) {
  FarkasStagedCertificate cert;
  std::string error;
  if (!parse_farkas_staged_certificate(cert_text, cert, error)) {
    FarkasStagedCheckResult result;
    result.message = "parse error: " + error;
    return result;
  }
  return check_farkas_staged(cnf, cert, expected_formula_id);
}

FarkasStagedDetection detect_staged_farkas(
    const std::vector<std::vector<int>>& cnf, const FarkasLimits& limits) {
  FarkasStagedDetection det;
  const auto abstain = [&](const std::string& reason) {
    det.kind = FarkasStagedDetectionKind::kAbstain;
    det.reason = reason;
    return det;
  };
  if (cnf.empty()) return abstain("staged_empty_cnf");

  ClauseSet clause_set;
  clause_set.reserve(cnf.size() * 2 + 1);
  for (const auto& clause : cnf) clause_set.insert(clause_key(clause));
  const BinSet binset = binary_clause_set(cnf);
  const auto has_clause = [&](const std::vector<int>& clause) {
    return clause_set.count(clause_key(clause)) != 0;
  };

  // Core: widest all-positive clauses, partitioning their var set X.
  std::size_t max_width = 0;
  for (const auto& clause : cnf) {
    if (clause.size() < 2) continue;
    bool all_pos = true;
    for (int lit : clause)
      if (lit <= 0) { all_pos = false; break; }
    if (all_pos) max_width = std::max(max_width, clause.size());
  }
  if (max_width < 2) return abstain("staged_no_core");
  std::vector<std::vector<int>> alo;
  std::vector<int> x_vars;
  for (const auto& clause : cnf) {
    if (clause.size() != max_width) continue;
    bool all_pos = true;
    for (int lit : clause)
      if (lit <= 0) { all_pos = false; break; }
    if (!all_pos) continue;
    alo.push_back(clause);
    x_vars.insert(x_vars.end(), clause.begin(), clause.end());
  }
  const std::size_t pigeons = alo.size();
  if (pigeons < 2) return abstain("staged_no_core");
  if (x_vars.size() > limits.max_primary_literals)
    return abstain("staged_cap_primary_literals");
  {
    std::vector<int> sorted = x_vars;
    std::sort(sorted.begin(), sorted.end());
    if (std::adjacent_find(sorted.begin(), sorted.end()) != sorted.end())
      return abstain("staged_core_not_partition");
  }
  const std::unordered_set<int> x_set(x_vars.begin(), x_vars.end());

  // Holes: connected components of the AMO graph over X (edge = binary
  // (-a v -b)); each component must be a complete clique of size P.
  std::unordered_map<int, int> x_index;
  x_index.reserve(x_vars.size() * 2);
  for (std::size_t i = 0; i < x_vars.size(); ++i)
    x_index[x_vars[i]] = static_cast<int>(i);
  std::vector<int> parent(x_vars.size());
  for (std::size_t i = 0; i < x_vars.size(); ++i) parent[i] = static_cast<int>(i);
  std::function<int(int)> find_root = [&](int v) {
    int root = v;
    while (parent[static_cast<std::size_t>(root)] != root)
      root = parent[static_cast<std::size_t>(root)];
    while (parent[static_cast<std::size_t>(v)] != v) {
      const int nxt = parent[static_cast<std::size_t>(v)];
      parent[static_cast<std::size_t>(v)] = root;
      v = nxt;
    }
    return root;
  };
  for (const auto& clause : cnf) {
    if (clause.size() != 2) continue;
    const int a = -clause[0], b = -clause[1];
    const auto ia = x_index.find(a), ib = x_index.find(b);
    if (ia == x_index.end() || ib == x_index.end() || ia->second == ib->second)
      continue;
    const int ra = find_root(ia->second), rb = find_root(ib->second);
    if (ra != rb) parent[static_cast<std::size_t>(ra)] = rb;
  }
  std::unordered_map<int, std::vector<int>> comps;
  for (std::size_t i = 0; i < x_vars.size(); ++i)
    comps[find_root(static_cast<int>(i))].push_back(x_vars[i]);
  std::vector<std::vector<int>> holes;
  for (auto& [root, members] : comps) {
    (void)root;
    std::sort(members.begin(), members.end());
    holes.push_back(std::move(members));
  }
  std::sort(holes.begin(), holes.end(),
            [](const std::vector<int>& a, const std::vector<int>& b) {
              return a.front() < b.front();
            });
  if (holes.size() != max_width) return abstain("staged_no_hole_partition");
  for (const auto& hole : holes) {
    if (hole.size() != pigeons) return abstain("staged_no_hole_partition");
    if (missing_pairs(hole, binset) != 0) return abstain("staged_hole_not_clique");
  }
  if (pigeons != holes.size()) return abstain("staged_not_square");
  const std::size_t n = pigeons;  // P = H = N

  // Successors: t with (-x v t) present, t positive outside X.
  std::unordered_map<int, std::vector<int>> succ;
  for (const auto& clause : cnf) {
    if (clause.size() != 2) continue;
    for (int side = 0; side < 2; ++side) {
      const int neg = clause[static_cast<std::size_t>(side)];
      const int other = clause[static_cast<std::size_t>(1 - side)];
      if (neg < 0 && x_set.count(-neg) && other > 0 && !x_set.count(other))
        succ[-neg].push_back(other);
    }
  }
  // Mixed clause for a candidate s: (-s v Y), Y positive outside X, |Y|>=2.
  const auto mixed_candidates = [&](int s_var) {
    std::vector<std::vector<int>> out;
    for (const auto& clause : cnf) {
      if (clause.size() < 3) continue;
      bool has = false, shape = true;
      for (int lit : clause) {
        if (lit == -s_var) has = true;
        else if (lit <= 0 || x_set.count(lit)) shape = false;
      }
      if (has && shape) out.push_back(clause);
    }
    return out;
  };

  std::vector<int> s_vars;
  std::vector<std::vector<int>> y_groups;
  std::vector<std::vector<int>> mixed_clauses;
  std::unordered_set<int> used_s;
  for (const auto& hole : holes) {
    std::unordered_set<int> cand;
    for (int x : hole) {
      const auto it = succ.find(x);
      if (it == succ.end()) return abstain("staged_no_s_link");
      if (cand.empty()) cand.insert(it->second.begin(), it->second.end());
      else {
        std::unordered_set<int> next(it->second.begin(), it->second.end());
        for (auto itr = cand.begin(); itr != cand.end();) {
          if (!next.count(*itr)) itr = cand.erase(itr);
          else ++itr;
        }
      }
    }
    std::vector<int> cand_sorted(cand.begin(), cand.end());
    std::sort(cand_sorted.begin(), cand_sorted.end());
    bool placed = false;
    for (int s_var : cand_sorted) {
      if (used_s.count(s_var)) continue;
      auto mixed = mixed_candidates(s_var);
      if (mixed.size() != 1) continue;  // need a unique (-s v Y) clause
      std::vector<int> y;
      for (int lit : mixed[0])
        if (lit != -s_var) y.push_back(lit);
      s_vars.push_back(s_var);
      used_s.insert(s_var);
      y_groups.push_back(y);
      mixed_clauses.push_back(mixed[0]);
      placed = true;
      break;
    }
    if (!placed) return abstain("staged_no_s_link");
  }
  if (!y_groups.empty()) {
    const std::size_t k_slots = y_groups[0].size();
    std::unordered_set<int> y_seen;
    for (const auto& y : y_groups) {
      if (y.size() != k_slots) return abstain("staged_yalo_shape");
      for (int lit : y) {
        if (x_set.count(lit) || used_s.count(lit) || !y_seen.insert(lit).second)
          return abstain("staged_yalo_shape");
      }
    }
    if (k_slots < 2 || n <= k_slots) return abstain("staged_layer2_not_refuting");
  }

  const std::size_t slots = y_groups.empty() ? 0 : y_groups[0].size();
  std::vector<std::vector<int>> slot_groups;
  for (std::size_t k = 0; k < slots; ++k) {
    std::vector<int> group;
    for (std::size_t h = 0; h < n; ++h) group.push_back(y_groups[h][k]);
    slot_groups.push_back(group);
  }
  for (std::size_t a = 0; a < n; ++a) {
    for (std::size_t b = a + 1; b < n; ++b) {
      for (std::size_t k = 0; k < slots; ++k) {
        if (!has_clause({-s_vars[a], -s_vars[b], -y_groups[a][k],
                         -y_groups[b][k]}))
          return abstain("staged_width4_missing");
      }
    }
  }

  // ---- Build the certificate (topological order) and its pinned bounds.
  FarkasStagedCertificate cert;
  std::int64_t next_id = 0;
  std::vector<std::int64_t> alo_ids, hole_ids, derive_ids, fix_ids, restrict_ids,
      slot_ids;
  const auto push_row = [&](FarkasStagedKind kind, bool ge,
                            const std::vector<int>& lits) {
    FarkasStagedRecord rec;
    rec.id = next_id++;
    rec.kind = kind;
    rec.ge = ge;
    rec.rhs = 1;
    rec.literals = lits;
    cert.records.push_back(rec);
    return rec.id;
  };
  for (const auto& group : alo)
    alo_ids.push_back(push_row(FarkasStagedKind::kT1, true, group));
  for (const auto& hole : holes)
    hole_ids.push_back(push_row(FarkasStagedKind::kT2, false, hole));
  for (std::size_t h = 0; h < n; ++h) {
    FarkasStagedRecord rec;
    rec.id = next_id++;
    rec.kind = FarkasStagedKind::kDerived;
    rec.ge = true;
    rec.rhs = 1;
    rec.literals = holes[h];
    for (std::int64_t id : alo_ids) rec.terms.emplace_back(id, 1);
    for (std::size_t hh = 0; hh < n; ++hh)
      if (hh != h) rec.terms.emplace_back(hole_ids[hh], -1);
    derive_ids.push_back(rec.id);
    cert.records.push_back(rec);
  }
  for (std::size_t h = 0; h < n; ++h) {
    FarkasStagedRecord rec;
    rec.id = next_id++;
    rec.kind = FarkasStagedKind::kFix;
    rec.ge = true;
    rec.rhs = 1;
    rec.literals = {s_vars[h]};
    rec.eq_ge_id = derive_ids[h];
    rec.eq_le_id = hole_ids[h];
    fix_ids.push_back(rec.id);
    cert.records.push_back(std::move(rec));
  }
  for (std::size_t h = 0; h < n; ++h) {
    FarkasStagedRecord rec;
    rec.id = next_id++;
    rec.kind = FarkasStagedKind::kRestrict;
    rec.ge = true;
    rec.rhs = 1;
    rec.literals = y_groups[h];
    rec.src_literals = mixed_clauses[h];
    rec.restrict_fix_ids = {fix_ids[h]};
    restrict_ids.push_back(rec.id);
    cert.records.push_back(std::move(rec));
  }
  for (const auto& group : slot_groups)
    slot_ids.push_back(push_row(FarkasStagedKind::kT2Derived, false, group));
  cert.has_refute = true;
  for (std::int64_t id : restrict_ids) cert.refute_terms.emplace_back(id, 1);
  for (std::int64_t id : slot_ids) cert.refute_terms.emplace_back(id, -1);

  // Pinned accounting (round2-01): distinct cited clauses for D_scan.
  std::unordered_set<std::string> cited;
  std::uint64_t d_scan = 0;
  const auto cite_distinct = [&](const std::vector<int>& clause) {
    if (cited.insert(clause_key(clause)).second) d_scan += clause.size();
  };
  for (const auto& group : alo) cite_distinct(group);
  for (const auto& hole : holes)
    for (std::size_t i = 0; i < hole.size(); ++i)
      for (std::size_t j = i + 1; j < hole.size(); ++j)
        cite_distinct({-hole[i], -hole[j]});
  for (std::size_t h = 0; h < n; ++h)
    for (int x : holes[h]) cite_distinct({-x, s_vars[h]});
  for (const auto& clause : mixed_clauses) cite_distinct(clause);
  for (std::size_t a = 0; a < n; ++a)
    for (std::size_t b = a + 1; b < n; ++b)
      for (std::size_t k = 0; k < slots; ++k)
        cite_distinct({-s_vars[a], -s_vars[b], -y_groups[a][k], -y_groups[b][k]});

  std::unordered_map<std::int64_t, std::uint64_t> rec_nnz;
  std::uint64_t z_total = 0;
  for (const auto& rec : cert.records) {
    rec_nnz[rec.id] = rec.literals.size();
    z_total += rec.literals.size();
  }
  std::uint64_t zeff = 0, bits = 1;
  const auto charge_terms = [&](const std::vector<std::pair<std::int64_t, std::int64_t>>& ts) {
    for (const auto& [rid, mult] : ts) {
      zeff += rec_nnz[rid];
      bits = std::max(bits, abs_bit_length(mult));
    }
  };
  for (const auto& rec : cert.records)
    if (rec.kind == FarkasStagedKind::kDerived) charge_terms(rec.terms);
  charge_terms(cert.refute_terms);
  const std::uint64_t words = (bits + 63) / 64;
  const std::uint64_t work = d_scan + zeff * words;

  cert.has_bounds = true;
  cert.declared_rows = cert.records.size();
  cert.declared_nnz = z_total;
  cert.declared_cited = d_scan;
  cert.declared_bits = bits;
  cert.declared_eff_nnz = zeff;
  cert.declared_work = work;

  det.kind = FarkasStagedDetectionKind::kRefuted;
  det.reason = "staged:rphp_shape";
  det.certificate = std::move(cert);
  det.rows = det.certificate.records.size();
  det.cited = d_scan;
  det.nnz = z_total;
  det.eff_nnz = zeff;
  det.bits = bits;
  det.work = work;
  det.margin = static_cast<std::int64_t>(n) - static_cast<std::int64_t>(slots);
  det.pigeons = pigeons;
  det.holes = n;
  det.slots = slots;
  det.alo_groups = alo;
  det.hole_groups = holes;
  det.s_vars = s_vars;
  det.y_groups = y_groups;
  det.slot_groups = slot_groups;
  return det;
}

}  // namespace synsat
