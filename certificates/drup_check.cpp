#include "drup_check.hpp"
#include "synsat.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <istream>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace synsat {
namespace {

bool valid_literal(int literal) {
  return literal != 0 && literal != std::numeric_limits<int>::min();
}

// Observational phi helpers (see DrupCheckResult). Canonical text bytes of
// a clause as a text proof line: each literal contributes its decimal
// digits, an optional '-', and one trailing space; the terminator is
// "0\n" (2 bytes, also the empty clause's whole encoding). This is the
// exact byte length of the canonical emitted form, independent of the
// input stream's whitespace; for in-memory steps it is the canonical
// text-equivalent length of the same literal list.
std::uint64_t canonical_clause_bytes(const int* begin, const int* end) {
  std::uint64_t bytes = 2;
  for (const int* at = begin; at != end; ++at) {
    std::uint64_t magnitude =
        *at < 0 ? static_cast<std::uint64_t>(-static_cast<std::int64_t>(*at))
                : static_cast<std::uint64_t>(*at);
    std::uint64_t digits = 1;
    while (magnitude >= 10) {
      magnitude /= 10;
      ++digits;
    }
    bytes += digits + (*at < 0 ? 1 : 0) + 1;
  }
  return bytes;
}

std::uint64_t canonical_clause_bytes(const std::vector<int>& clause) {
  return canonical_clause_bytes(clause.data(), clause.data() + clause.size());
}

double phi_ratio(std::uint64_t kept, std::uint64_t total) {
  return total == 0 ? std::numeric_limits<double>::quiet_NaN()
                    : static_cast<double>(kept) / static_cast<double>(total);
}

bool literal_separator(char value) {
  return value == ' ' || value == '\t' || value == '\r' || value == '\n';
}

// Root-level unit propagation with two watched literals. Root assignments are
// permanent: a deleted clause's root consequences are still implied by the input.
class RupChecker {
public:
  static void normalize(std::vector<int>& clause) {
    std::sort(clause.begin(), clause.end());
    clause.erase(std::unique(clause.begin(), clause.end()), clause.end());
  }
  static std::uint64_t key(const std::vector<int>& sorted) {
    std::uint64_t h = 0x9E3779B97F4A7C15ULL ^ sorted.size();
    for (int literal : sorted) {
      h ^= static_cast<std::uint64_t>(static_cast<std::uint32_t>(literal)) + 0x9E3779B97F4A7C15ULL +
           (h << 6) + (h >> 2);
      h *= 0xBF58476D1CE4E5B9ULL;
    }
    return h ^ (h >> 31);
  }
  struct ClauseHash {
    std::size_t operator()(const std::vector<int>& sorted) const noexcept {
#ifdef SYNSAT_TEST_CONSTANT_DRUP_HASH
      (void)sorted;
      return 0;
#else
      return static_cast<std::size_t>(RupChecker::key(sorted));
#endif
    }
  };

  // RAT fallback state. Enabled by DrupReplay for check_drup before any
  // clause is added; disabled (the default) for the entailment-checking
  // steps entry point, which must stay RUP-only.
  void enable_rat() { rat_enabled_ = true; }
  bool rat_enabled() const { return rat_enabled_; }

  // Two-pointer complement scan over a sorted unique clause: O(n) instead
  // of a binary search per literal.
  static bool is_tautology(const std::vector<int>& sorted) {
    if (sorted.size() < 2) return false;
    std::size_t lo = 0, hi = sorted.size() - 1;
    while (lo < hi) {
      const std::int64_t first = sorted[lo];
      const std::int64_t last = sorted[hi];
      if (first == -last) return true;
      if (first < -last) ++lo;
      else --hi;
    }
    return false;
  }

  enum class RatOutcome { kAccept, kReject, kBudgetExceeded };
  // Per-lemma RAT work bounds (fail closed): at most this many resolvent RUP
  // checks, and at most this many work units in total, where a unit is an
  // occurrence-scan step, a resolvent literal, or a watch-list visit during
  // a resolvent propagation (plus one per resolvent check). The factoring
  // bursts this fallback exists for need 0-2 resolvent checks of trivial
  // cost; the caps only bite on adversarial or pathological lemmas.
  static constexpr std::size_t kRatMaxResolventChecks = 4096;
  static constexpr std::uint64_t kRatMaxWork = std::uint64_t{1} << 24;

  void add(std::vector<int> clause) {
    if (root_conflict_) return;
    normalize(clause);
    // The RAT index holds the full normalized clause of every non-tautology
    // ever added (CNF clause or accepted lemma), including clauses the
    // propagation database drops as root-satisfied or promotes to a root
    // unit: RAT opposing-clause enumeration is over the full current
    // formula, and dropped clauses still oppose. Tautologies are logically
    // inert and are excluded, as in the audit reference semantics.
    const bool tautology = is_tautology(clause);
    if (rat_enabled_ && !clause.empty() && !tautology) rat_register(clause);
    if (tautology) return;
    std::vector<int> open;
    for (int literal : clause) {
      grow(literal);
      const int v = value(literal);
      if (v > 0) return;  // satisfied at the root forever
      if (v == 0) open.push_back(literal);
    }
    if (open.empty()) {
      root_conflict_ = true;
      return;
    }
    if (open.size() == 1) {
      assign(open[0]);
      if (!propagate()) root_conflict_ = true;
      return;
    }
    store_clause(std::move(open), clause);
  }

  // Adds a lemma that was accepted by RAT but not by RUP. The clause enters
  // the RAT index and (except for the root cases below) the propagation
  // database, so later checks can use it, but it never promotes a literal
  // to the permanent root trail and never sets a root conflict: a RAT lemma
  // is satisfiability-preserving, not entailed, and a promoted literal
  // would survive deletion of the lemma and could manufacture a conflict
  // the original formula does not have.
  void add_rat(const std::vector<int>& sorted_clause) {
    if (root_conflict_) return;
    if (!rat_enabled_) {
      add(sorted_clause);
      return;
    }
    if (!sorted_clause.empty() && !is_tautology(sorted_clause)) {
      rat_register(sorted_clause);
    }
    std::vector<int> open;
    bool any_true = false;
    for (int literal : sorted_clause) {
      grow(literal);
      const int v = value(literal);
      if (v > 0) any_true = true;  // satisfied at the root: inert for propagation
      else if (v == 0) open.push_back(literal);
    }
    if (any_true) return;
    if (open.size() >= 2) {
      store_clause(open, sorted_clause);
      return;
    }
    if (open.size() == 1 && sorted_clause.size() >= 2) {
      // Unit under the root trail, without the promotion: store the full
      // clause watching the sole open literal and a root-false literal.
      // The clause then acts as a lazy unit: falsifying the open literal
      // (against the root-false rest) is a propagation conflict, which is
      // exactly the unit clause's effect on later RUP checks, while the
      // open literal itself stays unassigned at the root.
      std::vector<int> stored;
      stored.reserve(sorted_clause.size());
      stored.push_back(open[0]);
      for (int literal : sorted_clause) {
        if (literal != open[0]) stored.push_back(literal);
      }
      store_clause(std::move(stored), sorted_clause);
      return;
    }
    // Open size 1 with a unit clause, or open size 0 (every literal already
    // false at the root): RAT index only. No propagation-clause effect and
    // no root side effect; deletion removes the index copy (see remove()).
  }

  // Drops the most recent live stored copy; false if none is stored (the
  // clause was satisfied or unit at the root when added, or never added).
  bool remove(std::vector<int> clause) {
    normalize(clause);
    // The RAT index drops its most recent live copy of the same normalized
    // clause independently of the propagation database: a clause dropped
    // there as a root unit or root-satisfied still has an index copy to
    // drop, and a stored clause has one of each. The return value (and the
    // caller's deletion count) keeps its existing meaning: true only when
    // a stored propagation copy was removed.
    if (rat_enabled_) (void)rat_remove(clause);
    // The hash selects a bucket, while vector equality checks the named
    // normalized clause exactly.
    const auto found = by_clause_.find(clause);
    if (found == by_clause_.end()) return false;
    std::vector<int>& ids = found->second;
    const auto id = static_cast<std::size_t>(ids.back());
    ids.pop_back();
    if (ids.empty()) by_clause_.erase(found);
    // Keep the numeric slot for stale watch IDs. Propagation checks this
    // flag before touching the clause, so its literal allocation can go now.
    deleted_[id] = 1;
    std::vector<int>{}.swap(clauses_[id]);
    return true;
  }

  // RUP test: the negated clause propagates to a conflict.
  bool implied(const std::vector<int>& clause) {
    if (root_conflict_) return true;
    if (clause.empty()) return false;  // root propagation is already at a fixpoint
    for (int literal : clause) {
      grow(literal);
      if (value(literal) > 0) return true;
    }
    const std::size_t mark = trail_.size();
    bool conflict = false;
    for (int literal : clause) {
      const int v = value(literal);
      if (v > 0) {
        // An earlier negated literal in this same clause is its complement.
        conflict = true;
        break;
      }
      if (v == 0) assign(-literal);
    }
    if (!conflict) conflict = !propagate();
    while (trail_.size() > mark) {
      clear_value(static_cast<int>(std::abs(trail_.back())));
      trail_.pop_back();
    }
    head_ = mark;
    return conflict;
  }

  bool root_conflict() const { return root_conflict_; }

  // Observational phi work counter (read-only; never affects verdicts).
  std::uint64_t propagate_visits() const { return propagate_visits_; }

  // RAT fallback for one normalized lemma that failed RUP. Candidate
  // witnesses are tried with variables absent from the current formula
  // (fresh) first, then in ascending opposing-clause count (active clauses
  // containing the negated candidate, from the RAT index), ties by clause
  // position. For a witness l, every active clause D containing -l must
  // have a RUP resolvent (lemma \ {l}) u (D \ {-l}); tautological resolvents
  // are skipped. A root-true -l additionally contributes the synthetic
  // opposing unit clause {-l} (its resolvent is lemma \ {l}): root trail
  // assignments are permanent units of the checker formula even when the
  // clause that produced them has been deleted from the index, and omitting
  // them would let a lemma pass vacuously against a formula the checker
  // itself no longer represents. poll(), when given, is called at least
  // per resolvent check and periodically during long scans; it may throw
  // the caller's deadline/cancel unwind. Exceeding either work cap rejects
  // the lemma (fail closed) without trying further witnesses.
  RatOutcome try_rat(const std::vector<int>& sorted_clause,
                     const std::function<void()>& poll) {
    if (!rat_enabled_ || sorted_clause.empty() || root_conflict_) {
      return RatOutcome::kReject;
    }
    if (is_tautology(sorted_clause)) return RatOutcome::kReject;  // RUP path owns tautologies
    std::uint64_t work = 0;
    std::size_t checks = 0;
    const auto charge = [&](std::uint64_t units) {
      work += units;
      return work <= kRatMaxWork;
    };
    struct Candidate {
      int literal;
      bool fresh;
      std::size_t opposing;
      std::size_t order;
    };
    std::vector<Candidate> candidates;
    candidates.reserve(sorted_clause.size());
    for (std::size_t pos = 0; pos < sorted_clause.size(); ++pos) {
      const int literal = sorted_clause[pos];
      std::size_t scanned_opposing = 0, scanned_positive = 0;
      const std::size_t opposing = rat_active_occurrences(-literal, scanned_opposing, poll);
      const std::size_t positive = rat_active_occurrences(literal, scanned_positive, poll);
      if (!charge(static_cast<std::uint64_t>(scanned_opposing + scanned_positive))) {
        return RatOutcome::kBudgetExceeded;
      }
      const bool fresh = opposing == 0 && positive == 0 && value(literal) == 0;
      candidates.push_back({literal, fresh, opposing, pos});
      if (poll) poll();
    }
    std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
      if (a.fresh != b.fresh) return a.fresh;
      if (a.opposing != b.opposing) return a.opposing < b.opposing;
      return a.order < b.order;
    });
    // One resolvent RUP check: 1 = RUP, 0 = not RUP, -1 = budget exceeded.
    const auto check_resolvent = [&](const std::vector<int>& resolvent) -> int {
      ++checks;
      if (checks > kRatMaxResolventChecks) return -1;
      if (poll) poll();
      const std::uint64_t before = propagate_visits_;
      const bool ok = implied(resolvent);
      if (!charge(propagate_visits_ - before + 1)) return -1;
      return ok ? 1 : 0;
    };
    for (const Candidate& candidate : candidates) {
      if (poll) poll();
      const int literal = candidate.literal;
      std::vector<int> base;
      base.reserve(sorted_clause.size());
      for (int other : sorted_clause) {
        if (other != literal) base.push_back(other);
      }
      bool witness_ok = true;
      if (value(-literal) > 0 && !is_tautology(base)) {
        const int outcome = check_resolvent(base);
        if (outcome < 0) return RatOutcome::kBudgetExceeded;
        if (outcome == 0) witness_ok = false;
      }
      if (witness_ok) {
        std::vector<int> opposing_ids;
        std::size_t scanned = 0;
        rat_active_clause_ids(-literal, opposing_ids, scanned, poll);
        if (!charge(static_cast<std::uint64_t>(scanned))) {
          return RatOutcome::kBudgetExceeded;
        }
        for (const int id : opposing_ids) {
          if (poll) poll();
          const std::vector<int>& clause_d = rat_clauses_[static_cast<std::size_t>(id)];
          std::vector<int> rest;
          rest.reserve(clause_d.size());
          for (int other : clause_d) {
            if (other != -literal) rest.push_back(other);
          }
          bool tautological = false;
          for (int other : rest) {
            if (std::binary_search(base.begin(), base.end(), -other)) {
              tautological = true;
              break;
            }
          }
          if (tautological) {
            if (!charge(static_cast<std::uint64_t>(rest.size()))) {
              return RatOutcome::kBudgetExceeded;
            }
            continue;
          }
          std::vector<int> resolvent;
          resolvent.reserve(base.size() + rest.size());
          std::size_t a = 0, b = 0;
          while (a < base.size() || b < rest.size()) {
            int next;
            if (b >= rest.size() || (a < base.size() && base[a] < rest[b])) {
              next = base[a++];
            } else if (a >= base.size() || rest[b] < base[a]) {
              next = rest[b++];
            } else {
              next = base[a];
              ++a;
              ++b;
            }
            if (resolvent.empty() || resolvent.back() != next) resolvent.push_back(next);
          }
          if (!charge(static_cast<std::uint64_t>(resolvent.size()))) {
            return RatOutcome::kBudgetExceeded;
          }
          const int outcome = check_resolvent(resolvent);
          if (outcome < 0) return RatOutcome::kBudgetExceeded;
          if (outcome == 0) {
            witness_ok = false;
            break;
          }
        }
      }
      if (witness_ok) return RatOutcome::kAccept;
    }
    return RatOutcome::kReject;
  }

private:
  static std::size_t index(int literal) {
    return 2 * static_cast<std::size_t>(std::abs(literal)) + (literal < 0 ? 1 : 0);
  }
  // Dense arrays only up to kDenseLimit variables; larger magnitudes use
  // sparse maps, so one untrusted literal cannot force a multi-gigabyte
  // allocation (the LRUP checker already works this way).
  static constexpr std::size_t kDenseLimit = 1 << 20;
  void grow(int literal) {
    const std::size_t v = static_cast<std::size_t>(std::abs(literal));
    if (v < kDenseLimit && v >= values_.size()) {
      // Geometric growth: exact-size resizes on each new maximum variable
      // are quadratic when variables arrive in increasing order (the
      // common case for CNF/proof replay). Larger arrays are semantically
      // identical - unwritten slots read as unassigned/empty.
      values_.resize(std::max(v + 1, values_.size() * 2), 0);
      watches_.resize(std::max(2 * (v + 1), watches_.size() * 2));
    }
  }
  int value(int literal) const {
    const std::size_t v = static_cast<std::size_t>(std::abs(literal));
    std::int8_t raw = 0;
    if (v < kDenseLimit) {
      raw = v < values_.size() ? values_[v] : 0;
    } else {
      const auto found = sparse_values_.find(static_cast<int>(v));
      raw = found == sparse_values_.end() ? 0 : found->second;
    }
    return literal > 0 ? raw : -raw;
  }
  std::vector<int>& watch_list(int literal) {
    if (static_cast<std::size_t>(std::abs(literal)) >= kDenseLimit)
      return sparse_watches_[index(literal)];
    return watches_[index(literal)];
  }
  void store_clause(std::vector<int> clause, const std::vector<int>& full_sorted) {
    const int id = static_cast<int>(clauses_.size());
    watch_list(clause[0]).push_back(id);
    watch_list(clause[1]).push_back(id);
    clauses_.push_back(std::move(clause));
    deleted_.push_back(0);
    by_clause_[full_sorted].push_back(id);
  }
  std::vector<int>& rat_occ_list(int literal) {
    const std::size_t v = static_cast<std::size_t>(std::abs(literal));
    if (v >= kDenseLimit) return rat_sparse_occ_[index(literal)];
    const std::size_t need = index(literal) + 1;
    if (rat_occ_.size() < need) {
      rat_occ_.resize(std::max(need, rat_occ_.size() * 2));
    }
    return rat_occ_[index(literal)];
  }
  const std::vector<int>& rat_occ_list_const(int literal) const {
    static const std::vector<int> empty;
    const std::size_t v = static_cast<std::size_t>(std::abs(literal));
    if (v >= kDenseLimit) {
      const auto found = rat_sparse_occ_.find(index(literal));
      return found == rat_sparse_occ_.end() ? empty : found->second;
    }
    const std::size_t at = index(literal);
    return at < rat_occ_.size() ? rat_occ_[at] : empty;
  }
  void rat_register(const std::vector<int>& sorted) {
    const int id = static_cast<int>(rat_clauses_.size());
    rat_clauses_.push_back(sorted);
    rat_deleted_.push_back(0);
    rat_by_clause_[sorted].push_back(id);
    for (int literal : sorted) rat_occ_list(literal).push_back(id);
  }
  bool rat_remove(const std::vector<int>& sorted) {
    const auto found = rat_by_clause_.find(sorted);
    if (found == rat_by_clause_.end()) return false;
    std::vector<int>& ids = found->second;
    const auto id = static_cast<std::size_t>(ids.back());
    ids.pop_back();
    if (ids.empty()) rat_by_clause_.erase(found);
    rat_deleted_[id] = 1;
    std::vector<int>{}.swap(rat_clauses_[id]);
    return true;
  }
  std::size_t rat_active_occurrences(int literal, std::size_t& scanned,
                                     const std::function<void()>& poll) const {
    scanned = 0;
    std::size_t active = 0;
    for (const int id : rat_occ_list_const(literal)) {
      ++scanned;
      if ((scanned & 0x1FFF) == 0 && poll) poll();
      if (!rat_deleted_[static_cast<std::size_t>(id)]) ++active;
    }
    return active;
  }
  void rat_active_clause_ids(int literal, std::vector<int>& out, std::size_t& scanned,
                             const std::function<void()>& poll) const {
    scanned = 0;
    out.clear();
    const std::vector<int>& occ = rat_occ_list_const(literal);
    out.reserve(occ.size());
    for (const int id : occ) {
      ++scanned;
      if ((scanned & 0x1FFF) == 0 && poll) poll();
      if (!rat_deleted_[static_cast<std::size_t>(id)]) out.push_back(id);
    }
  }
  void assign(int literal) {
    set_value(static_cast<int>(std::abs(literal)), literal > 0 ? 1 : -1);
    trail_.push_back(literal);
  }
  void set_value(int variable, std::int8_t raw) {
    if (static_cast<std::size_t>(variable) < kDenseLimit)
      values_[static_cast<std::size_t>(variable)] = raw;
    else
      sparse_values_[variable] = raw;
  }
  void clear_value(int variable) {
    if (static_cast<std::size_t>(variable) < kDenseLimit) {
      if (static_cast<std::size_t>(variable) < values_.size())
        values_[static_cast<std::size_t>(variable)] = 0;
    } else {
      sparse_values_.erase(variable);
    }
  }
  bool propagate() {
    while (head_ < trail_.size()) {
      const int falsified = -trail_[head_++];
      std::vector<int>& list = watch_list(falsified);
      std::size_t keep = 0;
      for (std::size_t i = 0; i < list.size(); ++i) {
        ++propagate_visits_;
        const int id = list[i];
        if (deleted_[static_cast<std::size_t>(id)]) continue;
        std::vector<int>& c = clauses_[static_cast<std::size_t>(id)];
        if (c[0] == falsified) std::swap(c[0], c[1]);
        if (value(c[0]) > 0) {
          list[keep++] = id;
          continue;
        }
        bool moved = false;
        for (std::size_t k = 2; k < c.size(); ++k) {
          if (value(c[k]) >= 0) {
            std::swap(c[1], c[k]);
            watch_list(c[1]).push_back(id);
            moved = true;
            break;
          }
        }
        if (moved) continue;
        list[keep++] = id;
        if (value(c[0]) < 0) {
          for (std::size_t j = i + 1; j < list.size(); ++j) list[keep++] = list[j];
          list.resize(keep);
          return false;
        }
        assign(c[0]);
      }
      list.resize(keep);
    }
    return true;
  }

  std::vector<std::vector<int>> clauses_;
  std::vector<std::uint8_t> deleted_;
  std::unordered_map<std::vector<int>, std::vector<int>, ClauseHash> by_clause_;
  std::vector<std::vector<int>> watches_;
  std::unordered_map<std::size_t, std::vector<int>> sparse_watches_;
  std::vector<std::int8_t> values_;
  std::unordered_map<int, std::int8_t> sparse_values_;
  std::vector<int> trail_;
  std::size_t head_ = 0;
  bool root_conflict_ = false;
  // RAT index: full normalized clauses by literal occurrence. Deleted
  // copies stay as stale ids in the occurrence lists (skipped via
  // rat_deleted_) until enumeration; their literals are freed on removal.
  std::vector<std::vector<int>> rat_clauses_;
  std::vector<std::uint8_t> rat_deleted_;
  std::unordered_map<std::vector<int>, std::vector<int>, ClauseHash> rat_by_clause_;
  std::vector<std::vector<int>> rat_occ_;
  std::unordered_map<std::size_t, std::vector<int>> rat_sparse_occ_;
  bool rat_enabled_ = false;
  std::uint64_t propagate_visits_ = 0;
};

// Parses whitespace-separated integers into zero-terminated clauses while
// retaining only the current line and clause. Clauses may span lines.
// Headerless clause lists remain valid for the library. Once a problem line
// is present, its bounds apply to the entire formula.
struct DimacsHeader {
  int variables = -1;
  int clauses = -1;
  std::size_t seen = 0;

  static int count(std::string_view word) {
    if (word.starts_with('+')) word.remove_prefix(1);
    int value = 0;
    const auto end = word.data() + word.size();
    const auto parsed = std::from_chars(word.data(), end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end || value < 0)
      throw std::invalid_argument("invalid DIMACS count");
    return value;
  }

  void parse(const std::string& line) {
    std::istringstream fields(line);
    std::string p, format, vars, size, extra;
    if (variables >= 0 || seen != 0 || !(fields >> p >> format >> vars >> size) ||
        p != "p" || format != "cnf" || (fields >> extra))
      throw std::invalid_argument("invalid or misplaced DIMACS header");
    variables = count(vars);
    clauses = count(size);
  }
};

template <typename Visit>
void parse_clauses(std::istream& input, Visit visit, DimacsHeader* header = nullptr) {
  std::string line;
  std::vector<int> clause;
  bool deletion = false;
  while (std::getline(input, line)) {
    std::size_t position = 0;
    bool line_start = true;
    while (position < line.size()) {
      const char ch = line[position];
      if (ch == ' ' || ch == '\t' || ch == '\r') {
        ++position;
        continue;
      }
      if (line_start && ch == 'c') break;
      if (line_start && ch == 'p') {
        if (!header || !clause.empty())
          throw std::invalid_argument("unexpected problem line in clause text");
        header->parse(line);
        break;
      }
      if (line_start && clause.empty() && ch == 'd') {
        if (header) throw std::invalid_argument("deletion line in a CNF");
        deletion = true;
        ++position;
        line_start = false;
        continue;
      }
      line_start = false;
      char* end = nullptr;
      const long long literal = std::strtoll(line.c_str() + position, &end, 10);
      if (end == line.c_str() + position)
        throw std::invalid_argument("unexpected character in clause text");
      if (literal > 2147483647LL || literal < -2147483647LL)
        throw std::invalid_argument("literal out of range");
      position = static_cast<std::size_t>(end - line.c_str());
      if (position < line.size() && !literal_separator(line[position]))
        throw std::invalid_argument("clause integers must be separated by whitespace");
      if (literal == 0) {
        if (header && header->clauses >= 0 &&
            header->seen >= static_cast<std::size_t>(header->clauses))
          throw std::invalid_argument("too many clauses for DIMACS header");
        if (header) ++header->seen;
        visit(clause, deletion);
        clause.clear();
        deletion = false;
      } else {
        if (header && header->variables >= 0 && std::abs(literal) > header->variables)
          throw std::invalid_argument("literal exceeds DIMACS variable count");
        clause.push_back(static_cast<int>(literal));
      }
    }
  }
  if (input.bad() || (!input.eof() && input.fail()))
    throw std::invalid_argument("cannot read clause stream");
  if (header && header->clauses >= 0 &&
      header->seen != static_cast<std::size_t>(header->clauses))
    throw std::invalid_argument("incomplete DIMACS clause list");
  if (deletion) throw std::invalid_argument("deletion line ends without a terminating 0");
  if (!clause.empty()) throw std::invalid_argument("clause text ends without a terminating 0");
}

// Keep the existing flat-string parser for the in-memory solver path. The
// standalone checker uses the stream overload above to avoid a second whole
// proof copy.
template <typename Visit>
void parse_clauses(const std::string& text, Visit visit) {
  std::size_t position = 0;
  std::vector<int> clause;
  bool deletion = false;
  bool line_start = true;
  while (position < text.size()) {
    const char ch = text[position];
    if (ch == '\n' || ch == '\r') {
      line_start = true;
      ++position;
      continue;
    }
    if (ch == ' ' || ch == '\t') {
      ++position;
      continue;
    }
    if (line_start && ch == 'c') {
      while (position < text.size() && text[position] != '\n') ++position;
      continue;
    }
    if (line_start && clause.empty() && ch == 'd') {
      deletion = true;
      ++position;
      line_start = false;
      continue;
    }
    line_start = false;
    char* end = nullptr;
    const long long literal = std::strtoll(text.c_str() + position, &end, 10);
    if (end == text.c_str() + position)
      throw std::invalid_argument("unexpected character in clause text");
    if (literal > 2147483647LL || literal < -2147483647LL)
      throw std::invalid_argument("literal out of range");
    position = static_cast<std::size_t>(end - text.c_str());
    if (position < text.size() && !literal_separator(text[position]))
      throw std::invalid_argument("clause integers must be separated by whitespace");
    if (literal == 0) {
      visit(clause, deletion);
      clause.clear();
      deletion = false;
    } else {
      clause.push_back(static_cast<int>(literal));
    }
  }
  if (deletion) throw std::invalid_argument("deletion line ends without a terminating 0");
  if (!clause.empty()) throw std::invalid_argument("clause text ends without a terminating 0");
}

}  // namespace

std::vector<std::vector<int>> read_dimacs(const std::string& text) {
  std::istringstream input(text);
  return read_dimacs(input);
}

std::vector<std::vector<int>> read_dimacs(std::istream& input) {
  int variables = -1;
  return read_dimacs(input, variables);
}

std::vector<std::vector<int>> read_dimacs(std::istream& input, int& declared_variables) {
  DimacsHeader header;
  std::vector<std::vector<int>> clauses;
  parse_clauses(input, [&](std::vector<int>& clause, bool) {
    clauses.push_back(std::move(clause));
  }, &header);
  declared_variables = header.variables;
  return clauses;
}

namespace {

// Internal unwind for a deadline abort: thrown from DrupReplay::step so the
// parse loop stops at once instead of scanning the rest of a huge proof.
// Caught only by the two check_drup overloads below, which return the
// already-marked aborted result; never escapes this TU.
struct DrupDeadlineExceeded {};

class DrupReplay {
public:
  explicit DrupReplay(const std::vector<std::vector<int>>& cnf,
                      std::chrono::steady_clock::time_point deadline =
                          std::chrono::steady_clock::time_point::max(),
                      const std::atomic<bool>* cancel = nullptr, bool rat_enabled = true)
      : deadline_(deadline), cancel_(cancel), rat_enabled_(rat_enabled) {
    // Entry poll: an already-past deadline (or an already-set cancel
    // token) aborts before any CNF work, so even a tiny proof reports
    // aborted rather than a verdict.
    if (deadline_expired() || cancel_fired()) {
      abort_result(cancel_fired() && !deadline_expired());
      return;
    }
    if (rat_enabled_) checker_.enable_rat();
    std::size_t clauses_since_poll = 0;
    for (const auto& clause : cnf) {
      if (!std::all_of(clause.begin(), clause.end(), valid_literal)) {
        result.message = "invalid CNF literal";
        return;
      }
      checker_.add(clause);
      if ((deadline_ != std::chrono::steady_clock::time_point::max() ||
           cancel_ != nullptr) &&
          ++clauses_since_poll >= kDeadlinePollRecords) {
        clauses_since_poll = 0;
        if (deadline_expired() || cancel_fired()) {
          abort_result(cancel_fired() && !deadline_expired());
          return;
        }
      }
    }
    result.ok = true;
  }

  bool step(const std::vector<int>& clause, bool deletion) {
    if (!result.ok) return false;
    // Periodic poll: every kDeadlinePollRecords proof records (lemmas and
    // deletions alike; deletions are the cheap records, so this only ever
    // polls oftener than a lemma-only cadence). One steady_clock read per
    // batch keeps the no-deadline path to a single predictable branch.
    if ((deadline_ != std::chrono::steady_clock::time_point::max() ||
         cancel_ != nullptr) &&
        ++records_since_poll_ >= kDeadlinePollRecords) {
      records_since_poll_ = 0;
      if (deadline_expired() || cancel_fired()) {
        abort_result(cancel_fired() && !deadline_expired());
        throw DrupDeadlineExceeded{};
      }
    }
    // The empty clause terminates a forward refutation, as in the LRUP
    // checkers: later steps are rejected, not checked against the
    // already-conflicted root. Backward mode differs by design (see
    // BackwardDrup::step): its forward pass stops at the root conflict,
    // so steps after the empty clause lie outside the refutation cone.
    if (result.refuted) {
      result.ok = false;
      result.failed_lemma = result.lemmas + 1;
      result.message = "unexpected step after the empty clause";
      return false;
    }
    if (!std::all_of(clause.begin(), clause.end(), valid_literal)) {
      result.ok = false;
      result.failed_lemma = result.lemmas + 1;
      result.message = "invalid proof literal";
      return false;
    }
    if (deletion) {
      if (checker_.remove(clause)) ++result.deletions;
      return false;
    }
    ++result.lemmas;
    ++result.checked_lemmas;
    // Observational phi snapshot (read-only; see DrupCheckResult). The
    // lits/bytes totals are charged at attempt time; the work total is
    // charged below once the acceptance test (RUP, then RAT fallback,
    // whose resolvent implied() calls also move propagate_visits_) has
    // run, so a deadline throw inside RAT omits only the in-flight lemma.
    const std::uint64_t phi_visits_before = checker_.propagate_visits();
    const std::uint64_t phi_lits = clause.size();
    const std::uint64_t phi_bytes = canonical_clause_bytes(clause);
    ++result.phi_lemmas_total;
    result.sum_lits_total += phi_lits;
    result.sum_bytes_total += phi_bytes;
    bool accepted = false;
    bool rat_accepted = false;
    bool rat_budget_exceeded = false;
    std::vector<int> normalized;
    if (clause.empty()) {
      accepted = checker_.root_conflict();
    } else if (checker_.implied(clause)) {
      accepted = true;
    } else if (rat_enabled_ && checker_.rat_enabled()) {
      // RAT fallback: RUP has just failed, so this path is never taken for
      // a proof the pre-RAT checker accepted. The poll bounds RAT work by
      // the same deadline/cancel token as the record loop (the kissat
      // proof lane passes its race deadline here).
      normalized = clause;
      RupChecker::normalize(normalized);
      const std::function<void()> poll = [&]() {
        if ((deadline_ != std::chrono::steady_clock::time_point::max() ||
             cancel_ != nullptr) &&
            (deadline_expired() || cancel_fired())) {
          abort_result(cancel_fired() && !deadline_expired());
          throw DrupDeadlineExceeded{};
        }
      };
      const auto outcome = checker_.try_rat(normalized, poll);
      if (outcome == RupChecker::RatOutcome::kAccept) {
        accepted = true;
        rat_accepted = true;
      } else if (outcome == RupChecker::RatOutcome::kBudgetExceeded) {
        rat_budget_exceeded = true;
      }
    }
    // Observational phi commit (never influences the verdict above).
    {
      const std::uint64_t phi_work = checker_.propagate_visits() - phi_visits_before;
      result.sum_work_total += phi_work;
      if (phi_work == 0) ++result.phi_undefined;
      if (accepted) {
        ++result.lemmas_kept;
        result.sum_lits_kept += phi_lits;
        result.sum_bytes_kept += phi_bytes;
        result.sum_work_kept += phi_work;
      }
    }
    if (!accepted) {
      result.ok = false;
      result.failed_lemma = result.lemmas;
      result.message = clause.empty() ? "empty clause is not RUP"
                     : rat_budget_exceeded
                         ? "lemma is not RUP or RAT (RAT budget exceeded)"
                         : "lemma is not RUP or RAT";
      return false;
    }
    if (rat_accepted) ++result.rat_steps;
    if (clause.empty()) result.refuted = true;
    else if (rat_accepted) checker_.add_rat(normalized);
    else checker_.add(clause);
    return true;
  }

  // Sets phi_P/phi_S/phi_c from the accumulated sums (NaN on any zero
  // denominator). Observational only; called just before result returns.
  void finalize_phi() {
    result.phi_P = phi_ratio(result.lemmas_kept, result.phi_lemmas_total);
    result.phi_S = phi_ratio(result.sum_bytes_kept, result.sum_bytes_total);
    result.phi_c = phi_ratio(result.sum_work_kept, result.sum_work_total);
  }

  DrupCheckResult result;

private:
  static constexpr std::size_t kDeadlinePollRecords = 1024;

  bool deadline_expired() const {
    return deadline_ != std::chrono::steady_clock::time_point::max() &&
           std::chrono::steady_clock::now() >= deadline_;
  }

  bool cancel_fired() const {
    return cancel_ != nullptr &&
           cancel_->load(std::memory_order_relaxed);
  }

  void abort_result(bool cancelled_flag = false) {
    result.ok = false;
    result.aborted = true;
    result.cancelled = cancelled_flag;
    result.failed_lemma = 0;  // an abort is not a non-RUP lemma
    result.message = cancelled_flag ? "cancelled" : "deadline exceeded";
  }

  RupChecker checker_;
  std::chrono::steady_clock::time_point deadline_;
  const std::atomic<bool>* cancel_ = nullptr;
  bool rat_enabled_ = true;
  std::size_t records_since_poll_ = 0;
};

}  // namespace

DrupCheckResult check_drup(const std::vector<std::vector<int>>& cnf, const std::string& proof,
                           std::chrono::steady_clock::time_point deadline,
                           const std::atomic<bool>* cancel) {
  DrupReplay replay(cnf, deadline, cancel);
  if (replay.result.aborted) return replay.result;  // entry/CNF poll fired
  try {
    parse_clauses(proof, [&](const std::vector<int>& clause, bool deletion) {
      replay.step(clause, deletion);
    });
  } catch (const DrupDeadlineExceeded&) {
    // replay.result already carries the aborted outcome.
  } catch (const std::exception& error) {
    replay.result.ok = false;
    replay.result.message = error.what();
  }
  replay.finalize_phi();
  return replay.result;
}

DrupCheckResult check_drup(const std::vector<std::vector<int>>& cnf, std::istream& proof,
                           std::chrono::steady_clock::time_point deadline,
                           const std::atomic<bool>* cancel) {
  DrupReplay replay(cnf, deadline, cancel);
  if (replay.result.aborted) return replay.result;  // entry/CNF poll fired
  try {
    parse_clauses(proof, [&](const std::vector<int>& clause, bool deletion) {
      replay.step(clause, deletion);
    });
  } catch (const DrupDeadlineExceeded&) {
    // replay.result already carries the aborted outcome.
  } catch (const std::exception& error) {
    replay.result.ok = false;
    replay.result.message = error.what();
  }
  replay.finalize_phi();
  return replay.result;
}

DrupCheckResult check_drup_steps(const std::vector<std::vector<int>>& cnf,
                                const std::vector<DrupStep>& steps,
                                const std::vector<std::vector<int>>& required_clauses) {
  std::set<std::vector<int>> missing;
  std::set<std::size_t> required_widths;
  for (auto clause : required_clauses) {
    if (!std::all_of(clause.begin(), clause.end(), valid_literal)) {
      DrupCheckResult result;
      result.message = "invalid required exclusion literal";
      return result;
    }
    RupChecker::normalize(clause);
    required_widths.insert(clause.size());
    missing.insert(std::move(clause));
  }
  // RUP-only here by design (see the header): a required exclusion must be
  // entailed, and a RAT step is only satisfiability-preserving.
  DrupReplay replay(cnf, std::chrono::steady_clock::time_point::max(), nullptr, false);
  for (const auto& step : steps) {
    if (replay.step(step.literals, step.deletion) && !missing.empty()) {
      auto clause = step.literals;
      RupChecker::normalize(clause);
      if (required_widths.count(clause.size())) missing.erase(clause);
    }
    if (!replay.result.ok) break;
  }
  if (replay.result.ok && !replay.result.refuted && !missing.empty()) {
    replay.result.ok = false;
    replay.result.message = "proof is missing a required cube exclusion";
  }
  replay.finalize_phi();
  return replay.result;
}

namespace {

// Backward checker. "Items" are the input clauses and lemmas, each kept as
// its full normalized literal list (conflict analysis needs every literal,
// including those false at the root when it was added). "Slots" are the
// stored copies used for propagation: as in RupChecker, only the literals
// open at the root when the clause was added, with the first two watched.
// That stripping stays valid for every later check because root assignments
// only grow during the forward pass, and the backward pass only ever checks a
// lemma against the trail as it stood when that lemma was added.
class BackwardDrup {
public:
  void add_input(std::vector<int>& clause) {
    if (!result.ok) return;
    if (!std::all_of(clause.begin(), clause.end(), valid_literal)) {
      result.ok = false;
      result.message = "invalid CNF literal";
      return;
    }
    RupChecker::normalize(clause);
    forward_add(new_item(clause, 0));
  }

  void finish_inputs() { input_trail_ = trail_.size(); }

  void step(std::vector<int>& clause, bool deletion) {
    if (!result.ok) return;
    if (!std::all_of(clause.begin(), clause.end(), valid_literal)) {
      result.ok = false;
      result.failed_lemma = result.lemmas + 1;
      result.message = "invalid proof literal";
      return;
    }
    RupChecker::normalize(clause);
    if (deletion) {
      const auto found = by_clause_.find(clause);
      if (found == by_clause_.end()) return;  // absent: a no-op, as in check_drup
      const int slot = found->second.back();
      found->second.pop_back();
      if (found->second.empty()) by_clause_.erase(found);
      ++result.deletions;
      // After the conflict nothing below it is replayed backwards, so the
      // conflict-time database must stay intact.
      if (conflict_) return;
      slot_active_[static_cast<std::size_t>(slot)] = 0;
      steps_.push_back({-1, slot, trail_.size()});
      return;
    }
    ++result.lemmas;
    if (clause.empty()) {
      if (!conflict_) {
        result.ok = false;
        result.failed_lemma = result.lemmas;
        result.message = "empty clause is not RUP";
        return;
      }
      // Unlike forward mode, steps after the empty clause are accepted
      // here: recording stopped at the root conflict, so they cannot be
      // in the refutation cone this checker certifies (unused-lemma
      // leniency, as for the deleted-lemma case in the header docs).
      result.refuted = true;
      return;
    }
    if (conflict_) return;  // implied by the conflict; never needed
    const auto item = new_item(clause, result.lemmas);
    const std::uint64_t phi_visits_before = backward_visits_;
    const int slot = forward_add(item);
    item_work_[item] = backward_visits_ - phi_visits_before;
    steps_.push_back({static_cast<std::int64_t>(item), slot, trail_.size()});
    if (conflict_) conflict_step_ = static_cast<std::int64_t>(steps_.size()) - 1;
  }

  // Observational phi totals over lemma items (inputs excluded). Resets
  // the phi fields first, so it is idempotent; kept sums stay zero until
  // compute_phi_kept() runs after conflict marking. Never affects verdicts.
  void compute_phi_totals() {
    result.phi_lemmas_total = 0;
    result.lemmas_kept = 0;
    result.sum_lits_total = result.sum_lits_kept = 0;
    result.sum_bytes_total = result.sum_bytes_kept = 0;
    result.sum_work_total = result.sum_work_kept = 0;
    result.phi_undefined = 0;
    result.backward_check_work = 0;
    result.phi_P = result.phi_S = result.phi_c =
        std::numeric_limits<double>::quiet_NaN();
    for (std::size_t item = 0; item < item_begin_.size(); ++item) {
      if (item_lemma_[item] == 0) continue;  // input clause, not a lemma
      ++result.phi_lemmas_total;
      result.sum_lits_total += item_end_[item] - item_begin_[item];
      result.sum_bytes_total += canonical_clause_bytes(
          item_literals_.data() + item_begin_[item],
          item_literals_.data() + item_end_[item]);
      result.sum_work_total += item_work_[item];
      if (item_work_[item] == 0) ++result.phi_undefined;
    }
  }

  // Observational phi kept sums over the cone-marked lemma items, then
  // the kept/total ratios (NaN on a zero denominator). Never affects
  // verdicts; marked_ must hold the marking as it stands at return time:
  // check() analysis grows the cone during the backward loop, so callers
  // invoke this at failure/loop end, not after the initial analyze().
  // On success the marked lemma items are exactly the checked set.
  void compute_phi_kept() {
    result.lemmas_kept = 0;
    result.sum_lits_kept = result.sum_bytes_kept = result.sum_work_kept = 0;
    for (std::size_t item = 0; item < item_begin_.size(); ++item) {
      if (item_lemma_[item] == 0 || item >= marked_.size() || !marked_[item])
        continue;
      ++result.lemmas_kept;
      result.sum_lits_kept += item_end_[item] - item_begin_[item];
      result.sum_bytes_kept += canonical_clause_bytes(
          item_literals_.data() + item_begin_[item],
          item_literals_.data() + item_end_[item]);
      result.sum_work_kept += item_work_[item];
    }
    result.phi_P = phi_ratio(result.lemmas_kept, result.phi_lemmas_total);
    result.phi_S = phi_ratio(result.sum_bytes_kept, result.sum_bytes_total);
    result.phi_c = phi_ratio(result.sum_work_kept, result.sum_work_total);
  }

  DrupCheckResult finish() {
    compute_phi_totals();  // observational; fractions stay NaN without a cone
    if (!result.ok) return result;
    if (!result.refuted) {
      result.ok = false;
      result.message = "proof does not derive the empty clause";
      return result;
    }
    marked_.assign(item_begin_.size(), 0);
    root_done_.assign(values_.size(), 0);
    stamp_.assign(values_.size(), 0);
    sparse_root_done_.clear();
    sparse_stamp_.clear();
    analyze(conflict_item_, trail_.size());
    for (std::int64_t k = conflict_step_; k >= 0; --k) {
      const Step& step = steps_[static_cast<std::size_t>(k)];
      if (step.item < 0) {
        reactivate(step.slot);
        continue;
      }
      if (step.slot >= 0) slot_active_[static_cast<std::size_t>(step.slot)] = 0;
      truncate(k > 0 ? steps_[static_cast<std::size_t>(k - 1)].trail_after : input_trail_);
      const auto item = static_cast<std::size_t>(step.item);
      if (!marked_[item]) continue;
      ++result.checked_lemmas;
      const std::uint64_t phi_visits_before = backward_visits_;
      const bool checked_ok = check(item);
      result.backward_check_work += backward_visits_ - phi_visits_before;
      if (!checked_ok) {
        result.ok = false;
        result.failed_lemma = item_lemma_[item];
        result.message = "lemma is not RUP";
        compute_phi_kept();  // cone as marked up to the failure
        return result;
      }
    }
    compute_phi_kept();
    return result;
  }

  DrupCheckResult result = [] {
    DrupCheckResult initial;
    initial.ok = true;
    return initial;
  }();

private:
  struct Step {
    std::int64_t item;   // -1 for a deletion
    int slot;            // stored copy added or deleted, -1 if none
    std::size_t trail_after;
  };
  struct Watch {
    int slot;
    std::uint32_t epoch;
  };

  std::size_t new_item(const std::vector<int>& normalized, std::size_t lemma) {
    for (int literal : normalized) grow(literal);
    item_begin_.push_back(item_literals_.size());
    item_literals_.insert(item_literals_.end(), normalized.begin(), normalized.end());
    item_end_.push_back(item_literals_.size());
    item_lemma_.push_back(lemma);
    item_work_.push_back(0);
    return item_begin_.size() - 1;
  }

  // RupChecker::add with reasons; returns the stored slot or -1.
  int forward_add(std::size_t item) {
    if (conflict_) return -1;
    const int* begin = item_literals_.data() + item_begin_[item];
    const int* end = item_literals_.data() + item_end_[item];
    open_.clear();
    for (const int* at = begin; at != end; ++at) {
      ++backward_visits_;  // observational phi work; never affects verdicts
      grow(*at);
      if (std::binary_search(begin, end, -*at)) return -1;  // tautology
      const int v = value(*at);
      if (v > 0) return -1;  // satisfied at the root
      if (v == 0) open_.push_back(*at);
    }
    if (open_.empty()) {
      conflict_ = true;
      conflict_item_ = item;
      return -1;
    }
    if (open_.size() == 1) {
      assign(open_[0], static_cast<std::int64_t>(item));
      std::size_t conflict_item = 0;
      if (!propagate(conflict_item)) {
        conflict_ = true;
        conflict_item_ = conflict_item;
      }
      return -1;
    }
    const int slot = static_cast<int>(slot_begin_.size());
    slot_begin_.push_back(slot_literals_.size());
    slot_literals_.insert(slot_literals_.end(), open_.begin(), open_.end());
    slot_size_.push_back(static_cast<int>(open_.size()));
    slot_item_.push_back(item);
    slot_active_.push_back(1);
    slot_epoch_.push_back(0);
    watch_list(open_[0]).push_back({slot, 0});
    watch_list(open_[1]).push_back({slot, 0});
    by_clause_[std::vector<int>(begin, end)].push_back(slot);
    return slot;
  }

  void reactivate(int slot) {
    if (slot < 0) return;
    const auto s = static_cast<std::size_t>(slot);
    slot_active_[s] = 1;
    const std::uint32_t epoch = ++slot_epoch_[s];  // older entries become stale
    const int* c = slot_literals_.data() + slot_begin_[s];
    watch_list(c[0]).push_back({slot, epoch});
    watch_list(c[1]).push_back({slot, epoch});
  }

  // Unit propagation as in RupChecker. Inactive or stale watch entries are
  // dropped, so each active slot keeps exactly one current entry per watch.
  bool propagate(std::size_t& conflict_item) {
    while (head_ < trail_.size())
      if (!propagate_literal(trail_[head_++], false, conflict_item)) return false;
    return true;
  }

  // Core-first propagation for the backward checks: run marked (core)
  // clauses to a fixpoint, then let one literal's other clauses propagate
  // and return to the core. Conflicts then tend to reuse core clauses, which
  // keeps the set of lemmas that need checking small. Same fixpoint as
  // propagate(); head_ tracks the core pass.
  bool propagate_core_first(std::size_t& conflict_item) {
    std::size_t full_head = head_;
    while (true) {
      while (head_ < trail_.size())
        if (!propagate_literal(trail_[head_++], true, conflict_item)) return false;
      bool assigned = false;
      while (full_head < trail_.size()) {
        const std::size_t before = trail_.size();
        if (!propagate_literal(trail_[full_head++], false, conflict_item)) return false;
        if (trail_.size() > before) {
          assigned = true;
          break;
        }
      }
      if (!assigned) return true;
    }
  }

  bool propagate_literal(int assigned, bool core_only, std::size_t& conflict_item) {
    {
      const int falsified = -assigned;
      std::vector<Watch>& list = watch_list(falsified);
      std::size_t keep = 0;
      for (std::size_t i = 0; i < list.size(); ++i) {
        ++backward_visits_;  // observational phi work; never affects verdicts
        const Watch watch = list[i];
        const auto s = static_cast<std::size_t>(watch.slot);
        if (!slot_active_[s] || watch.epoch != slot_epoch_[s]) continue;
        if (core_only && !marked_[slot_item_[s]]) {
          list[keep++] = watch;
          continue;
        }
        int* c = slot_literals_.data() + slot_begin_[s];
        const int size = slot_size_[s];
        if (c[0] == falsified) std::swap(c[0], c[1]);
        if (value(c[0]) > 0) {
          list[keep++] = watch;
          continue;
        }
        bool moved = false;
        for (int k = 2; k < size; ++k) {
          if (value(c[k]) >= 0) {
            std::swap(c[1], c[k]);
            watch_list(c[1]).push_back(watch);
            moved = true;
            break;
          }
        }
        if (moved) continue;
        list[keep++] = watch;
        if (value(c[0]) < 0) {
          for (std::size_t j = i + 1; j < list.size(); ++j) list[keep++] = list[j];
          list.resize(keep);
          conflict_item = slot_item_[s];
          return false;
        }
        assign(c[0], static_cast<std::int64_t>(slot_item_[s]));
      }
      list.resize(keep);
    }
    return true;
  }

  // RUP check of a lemma against the current database and root trail; on
  // success marks everything the derivation used.
  bool check(std::size_t item) {
    const int* begin = item_literals_.data() + item_begin_[item];
    const int* end = item_literals_.data() + item_end_[item];
    for (const int* at = begin; at != end; ++at) {
      if (value(*at) > 0) {  // true at the root: depends on that unit's reasons
        mark_root(variable(*at));
        return true;
      }
    }
    const std::size_t mark = trail_.size();
    bool conflict = false;
    for (const int* at = begin; at != end; ++at) {
      const int v = value(*at);
      if (v > 0) {  // an earlier negated literal is its complement: a tautology
        conflict = true;
        break;
      }
      if (v == 0) assign(-*at, -1);
    }
    if (!conflict) {
      std::size_t conflict_item = 0;
      conflict = !propagate_core_first(conflict_item);
      if (conflict) analyze(conflict_item, mark);
    }
    truncate(mark);
    return conflict;
  }

  // Marks the conflict clause and, transitively, the reasons of its false
  // literals. Assignments below trail position mark are root units.
  void analyze(std::size_t conflict_item, std::size_t mark) {
    if (++current_stamp_ == 0) {
      std::fill(stamp_.begin(), stamp_.end(), 0);
      sparse_stamp_.clear();
      current_stamp_ = 1;
    }
    marked_[conflict_item] = 1;
    stack_.clear();
    push_item(conflict_item);
    while (!stack_.empty()) {
      const int v = stack_.back();
      stack_.pop_back();
      if (position_of(v) < mark) {
        mark_root(v);
        continue;
      }
      if (stamp_of(v) == current_stamp_) continue;
      set_stamp(v, current_stamp_);
      const std::int64_t reason = reason_of(v);
      if (reason < 0) continue;  // a negated lemma literal
      marked_[static_cast<std::size_t>(reason)] = 1;
      push_item(static_cast<std::size_t>(reason));
    }
  }

  // A root unit's reason chain only needs marking once: root reasons never
  // change, so a chain that was walked is fully marked.
  void mark_root(int root_variable) {
    if (root_done_of(root_variable)) return;
    root_stack_.clear();
    root_stack_.push_back(root_variable);
    while (!root_stack_.empty()) {
      const int v = root_stack_.back();
      root_stack_.pop_back();
      if (root_done_of(v)) continue;
      set_root_done(v, true);
      const std::int64_t reason = reason_of(v);
      if (reason < 0 || static_cast<std::size_t>(reason) >= marked_.size())
        throw std::logic_error("backward DRUP root marking found an invalid reason");
      marked_[static_cast<std::size_t>(reason)] = 1;
      for (std::size_t at = item_begin_[static_cast<std::size_t>(reason)];
           at < item_end_[static_cast<std::size_t>(reason)]; ++at) {
        const int u = variable(item_literals_[at]);
        if (!root_done_of(u)) root_stack_.push_back(u);
      }
    }
  }

  void push_item(std::size_t item) {
    for (std::size_t at = item_begin_[item]; at < item_end_[item]; ++at)
      stack_.push_back(variable(item_literals_[at]));
  }

  void truncate(std::size_t size) {
    while (trail_.size() > size) {
      const int v = variable(trail_.back());
      clear_value(v);
      set_reason(v, -1);
      if (!root_done_.empty() || v >= static_cast<int>(kDenseLimit)) set_root_done(v, false);
      trail_.pop_back();
    }
    head_ = std::min(head_, size);
  }

  static int variable(int literal) { return literal < 0 ? -literal : literal; }
  static std::size_t index(int literal) {
    return 2 * static_cast<std::size_t>(variable(literal)) + (literal < 0 ? 1 : 0);
  }
  // Dense arrays only up to kDenseLimit variables; larger magnitudes use
  // sparse maps, so one untrusted literal cannot force a multi-gigabyte
  // allocation (the LRUP checker already works this way).
  static constexpr std::size_t kDenseLimit = 1 << 20;
  void grow(int literal) {
    const auto v = static_cast<std::size_t>(variable(literal));
    if (v < kDenseLimit && v >= values_.size()) {
      values_.resize(v + 1, 0);
      reason_.resize(v + 1, -1);
      position_.resize(v + 1, 0);
      watches_.resize(2 * (v + 1));
    }
  }
  int value(int literal) const {
    const int raw = raw_value(variable(literal));
    return literal > 0 ? raw : -raw;
  }
  void assign(int literal, std::int64_t reason) {
    const int v = variable(literal);
    set_value(v, literal > 0 ? 1 : -1);
    set_reason(v, reason);
    set_position(v, trail_.size());
    trail_.push_back(literal);
  }
  std::vector<Watch>& watch_list(int literal) {
    if (static_cast<std::size_t>(variable(literal)) >= kDenseLimit)
      return sparse_watches_[index(literal)];
    return watches_[index(literal)];
  }
  int raw_value(int variable) const {
    if (static_cast<std::size_t>(variable) < kDenseLimit)
      return static_cast<std::size_t>(variable) < values_.size()
                 ? values_[static_cast<std::size_t>(variable)]
                 : 0;
    const auto found = sparse_values_.find(variable);
    return found == sparse_values_.end() ? 0 : found->second;
  }
  std::int64_t reason_of(int variable) const {
    if (static_cast<std::size_t>(variable) < kDenseLimit)
      return static_cast<std::size_t>(variable) < reason_.size()
                 ? reason_[static_cast<std::size_t>(variable)]
                 : -1;
    const auto found = sparse_reason_.find(variable);
    return found == sparse_reason_.end() ? -1 : found->second;
  }
  std::size_t position_of(int variable) const {
    if (static_cast<std::size_t>(variable) < kDenseLimit)
      return static_cast<std::size_t>(variable) < position_.size()
                 ? position_[static_cast<std::size_t>(variable)]
                 : 0;
    const auto found = sparse_position_.find(variable);
    return found == sparse_position_.end() ? 0 : found->second;
  }
  std::uint32_t stamp_of(int variable) const {
    if (static_cast<std::size_t>(variable) < kDenseLimit)
      return static_cast<std::size_t>(variable) < stamp_.size()
                 ? stamp_[static_cast<std::size_t>(variable)]
                 : 0;
    const auto found = sparse_stamp_.find(variable);
    return found == sparse_stamp_.end() ? 0 : found->second;
  }
  bool root_done_of(int variable) const {
    if (static_cast<std::size_t>(variable) < kDenseLimit)
      return static_cast<std::size_t>(variable) < root_done_.size() &&
             root_done_[static_cast<std::size_t>(variable)] != 0;
    const auto found = sparse_root_done_.find(variable);
    return found != sparse_root_done_.end() && found->second;
  }
  void set_value(int variable, std::int8_t raw) {
    if (static_cast<std::size_t>(variable) < kDenseLimit)
      values_[static_cast<std::size_t>(variable)] = raw;
    else
      sparse_values_[variable] = raw;
  }
  void clear_value(int variable) {
    if (static_cast<std::size_t>(variable) < kDenseLimit) {
      if (static_cast<std::size_t>(variable) < values_.size())
        values_[static_cast<std::size_t>(variable)] = 0;
    } else {
      sparse_values_.erase(variable);
    }
  }
  void set_reason(int variable, std::int64_t reason) {
    if (static_cast<std::size_t>(variable) < kDenseLimit)
      reason_[static_cast<std::size_t>(variable)] = reason;
    else
      sparse_reason_[variable] = reason;
  }
  void set_position(int variable, std::size_t position) {
    if (static_cast<std::size_t>(variable) < kDenseLimit)
      position_[static_cast<std::size_t>(variable)] = position;
    else
      sparse_position_[variable] = position;
  }
  void set_stamp(int variable, std::uint32_t stamp) {
    if (static_cast<std::size_t>(variable) < kDenseLimit)
      stamp_[static_cast<std::size_t>(variable)] = stamp;
    else
      sparse_stamp_[variable] = stamp;
  }
  void set_root_done(int variable, bool done) {
    if (static_cast<std::size_t>(variable) < kDenseLimit) {
      if (static_cast<std::size_t>(variable) < root_done_.size())
        root_done_[static_cast<std::size_t>(variable)] = done ? 1 : 0;
    } else if (done) {
      sparse_root_done_[variable] = true;
    } else {
      sparse_root_done_.erase(variable);
    }
  }

  std::vector<int> item_literals_;
  std::vector<std::size_t> item_begin_, item_end_, item_lemma_;
  std::vector<std::uint64_t> item_work_;  // observational phi work per item
  std::uint64_t backward_visits_ = 0;     // observational phi work counter
  std::vector<int> slot_literals_;
  std::vector<std::size_t> slot_begin_, slot_item_;
  std::vector<int> slot_size_;
  std::vector<std::uint8_t> slot_active_;
  std::vector<std::uint32_t> slot_epoch_;
  std::unordered_map<std::vector<int>, std::vector<int>, RupChecker::ClauseHash> by_clause_;
  std::vector<std::vector<Watch>> watches_;
  std::unordered_map<std::size_t, std::vector<Watch>> sparse_watches_;
  std::vector<std::int8_t> values_;
  std::unordered_map<int, std::int8_t> sparse_values_;
  std::vector<std::int64_t> reason_;
  std::unordered_map<int, std::int64_t> sparse_reason_;
  std::vector<std::size_t> position_;
  std::unordered_map<int, std::size_t> sparse_position_;
  std::unordered_map<int, std::uint32_t> sparse_stamp_;
  std::unordered_map<int, bool> sparse_root_done_;
  std::vector<int> trail_;
  std::size_t head_ = 0;
  std::size_t input_trail_ = 0;
  std::vector<Step> steps_;
  bool conflict_ = false;
  std::size_t conflict_item_ = 0;
  std::int64_t conflict_step_ = -1;  // -1: the inputs alone conflict
  std::vector<std::uint8_t> marked_, root_done_;
  std::vector<std::uint32_t> stamp_;
  std::uint32_t current_stamp_ = 0;
  std::vector<int> open_, stack_, root_stack_;
};

template <typename Proof>
DrupCheckResult check_drup_backward_impl(const std::vector<std::vector<int>>& cnf,
                                         Proof& proof) {
  BackwardDrup checker;
  std::vector<int> scratch;
  for (const auto& clause : cnf) {
    scratch = clause;
    checker.add_input(scratch);
  }
  checker.finish_inputs();
  try {
    parse_clauses(proof, [&](std::vector<int>& clause, bool deletion) {
      checker.step(clause, deletion);
    });
  } catch (const std::exception& error) {
    checker.result.ok = false;
    checker.result.message = error.what();
    checker.compute_phi_totals();  // observational partial totals; no cone
    return checker.result;
  }
  try {
    return checker.finish();
  } catch (const std::exception& error) {
    checker.result.ok = false;
    checker.result.message = error.what();
    checker.compute_phi_kept();  // observational partial cone totals
    return checker.result;
  }
}

}  // namespace

DrupCheckResult check_drup_backward(const std::vector<std::vector<int>>& cnf,
                                   const std::string& proof) {
  return check_drup_backward_impl(cnf, proof);
}

DrupCheckResult check_drup_backward(const std::vector<std::vector<int>>& cnf,
                                   std::istream& proof) {
  return check_drup_backward_impl(cnf, proof);
}

}  // namespace synsat
