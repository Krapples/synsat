#include "lrup_check.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <istream>
#include <limits>
#include <map>
#include <optional>
#include <ostream>
#include <set>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace synsat {
namespace {

using ClauseId = std::uint64_t;

ClauseId clause_id(std::size_t originals, LrupReference ref) {
  // Relative learned IDs stay stable as CEGAR appends original clauses.
  if (ref >= 0) return static_cast<ClauseId>(ref);
  return originals + static_cast<ClauseId>(-(ref + 1)) + 1;
}

std::string_view token(std::string_view& fields) {
  const auto start = fields.find_first_not_of(" \t\r");
  if (start == std::string_view::npos) {
    fields = {};
    return {};
  }
  fields.remove_prefix(start);
  const auto word = fields.substr(0, fields.find_first_of(" \t\r"));
  fields.remove_prefix(word.size());
  return word;
}

template<class Integer>
bool parse_integer(std::string_view word, Integer& value) {
  if (word.empty()) return false;
  const auto end = word.data() + word.size();
  const auto parsed = std::from_chars(word.data(), end, value);
  return parsed.ec == std::errc{} && parsed.ptr == end;
}

template<class Integer>
void append_integer(std::string& text, Integer value) {
  char buffer[32];
  const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
  text.append(buffer, result.ptr);
  text.push_back(' ');
}

bool valid_literal(int literal) {
  return literal != 0 && literal != std::numeric_limits<int>::min();
}

// DEFINE+GAUSS text-grammar caps, mirrored by Replay::add_gauss. The parser
// enforces them before allocating so a hostile count cannot force a huge
// reserve.
constexpr std::size_t kMaxGaussEquationsText = 100000;
constexpr std::size_t kMaxGaussSupersText = 64;

void remove_duplicates(std::vector<int>& clause) {
  std::sort(clause.begin(), clause.end());
  clause.erase(std::unique(clause.begin(), clause.end()), clause.end());
}

// Observational phi helpers (see LrupCheckResult). Canonical text bytes of
// a clause as a text proof line: each literal contributes its decimal
// digits, an optional '-', and one trailing space; the terminator is
// "0\n" (2 bytes, also the empty clause's whole encoding). Independent of
// the input stream's whitespace or binary encoding.
std::uint64_t canonical_clause_bytes(const std::vector<int>& clause) {
  std::uint64_t bytes = 2;
  for (const int literal : clause) {
    std::uint64_t magnitude =
        literal < 0 ? static_cast<std::uint64_t>(-static_cast<std::int64_t>(literal))
                    : static_cast<std::uint64_t>(literal);
    std::uint64_t digits = 1;
    while (magnitude >= 10) {
      magnitude /= 10;
      ++digits;
    }
    bytes += digits + (literal < 0 ? 1 : 0) + 1;
  }
  return bytes;
}

double phi_ratio(std::uint64_t kept, std::uint64_t total) {
  return total == 0 ? std::numeric_limits<double>::quiet_NaN()
                    : static_cast<double>(kept) / static_cast<double>(total);
}

class Assignments {
public:
  void start() {
    if (stamp_ == std::numeric_limits<int>::max()) {
      std::fill(dense_.begin(), dense_.end(), 0);
      stamp_ = 0;
    }
    ++stamp_;
    sparse_.clear();
  }

  int value(int variable) const {
    if (static_cast<std::size_t>(variable) < dense_.size()) {
      const int value = dense_[variable];
      return value == stamp_ ? 1 : (value == -stamp_ ? -1 : 0);
    }
    if (variable < kDenseLimit) return 0;
    const auto found = sparse_.find(variable);
    return found == sparse_.end() ? 0 : found->second;
  }

  void assign(int variable, int value) {
    if (variable < kDenseLimit) {
      if (static_cast<std::size_t>(variable) >= dense_.size())
        dense_.resize(static_cast<std::size_t>(variable) + 1);
      dense_[variable] = value * stamp_;
    } else {
      sparse_.emplace(variable, value);
    }
  }

private:
  // Native traces have compact variables; preserve support for sparse DIMACS
  // numbering without allocating memory for an arbitrary literal magnitude.
  static constexpr int kDenseLimit = 1 << 20;
  std::vector<int> dense_;
  std::unordered_map<int, int> sparse_;
  int stamp_ = 0;
};

class Replay {
public:
  // A DEFINE+GAUSS definition (text LRUP extension): aux <-> f(a, b) with
  // op 0=or, 1=and, 2=xor over two original CNF variables.
  struct Define {
    int op = 0;
    int a = 0;
    int b = 0;
  };

  Replay(const std::vector<std::vector<int>>& cnf,
         const std::vector<std::vector<int>>& required,
         std::chrono::steady_clock::time_point deadline =
             std::chrono::steady_clock::time_point::max())
      : Replay(cnf, {}, required, deadline) {}
  Replay(const std::vector<std::vector<int>>& base,
         const std::vector<std::vector<int>>& extension,
         const std::vector<std::vector<int>>& required,
         std::chrono::steady_clock::time_point deadline =
             std::chrono::steady_clock::time_point::max())
      : deadline_(deadline) {
    // Entry poll (check_drup precedent): an already-past deadline aborts
    // before any CNF work; every caller returns on the recorded message.
    if (deadline_expired()) {
      fail("deadline exceeded");
      return;
    }
    dense_.reserve(base.size() + extension.size() + 1);
    for (auto clause : required) {
      if (!std::all_of(clause.begin(), clause.end(), valid_literal)) {
        fail("invalid required exclusion literal");
        return;
      }
      remove_duplicates(clause);
      missing_.insert(std::move(clause));
    }
    for (const auto* part : {&base, &extension}) {
      for (auto clause : *part) {
        if (!std::all_of(clause.begin(), clause.end(), valid_literal)) {
          fail("invalid CNF literal");
          return;
        }
        remove_duplicates(clause);
        for (const int literal : clause) cnf_vars_.insert(std::abs(literal));
        dense_.emplace_back(std::move(clause));
        ++last_id;
      }
    }
    seen_vars_ = cnf_vars_;
  }

  bool fail(const char* message) {
    result.failed_line = line;
    result.message = message;
    return false;
  }

  // Aggregate DEFINE+GAUSS budget rejection: like fail(), plus the
  // structured cap identification (cap_exceeded/cap_name) so callers can
  // distinguish a budget stop from an invalid-proof rejection.
  bool fail_cap(const char* cap_name, const std::string& message) {
    result.cap_exceeded = true;
    result.cap_name = cap_name;
    result.failed_line = line;
    result.message = message;
    return false;
  }

  // Cooperative deadline poll (check_drup precedent): with the default
  // max deadline this is one predictable branch and never reads the clock.
  bool deadline_expired() const {
    return deadline_ != std::chrono::steady_clock::time_point::max() &&
           std::chrono::steady_clock::now() >= deadline_;
  }

  bool erase(ClauseId id) {
    if (id != 0 && id <= dense_.size() && dense_[id - 1]) {
      dense_[id - 1].reset();
    } else if (sparse_.erase(id) != 1) {
      return fail("deletion refers to a missing clause");
    }
    ++result.deletions;
    return true;
  }

  // An assumed addition (a clause imported from another worker's proof) is
  // stored without a RUP check; the caller checks its derivation elsewhere.
  // A definitional addition (one clause of a DEFINE+GAUSS definition) is
  // stored the same way, without counting as a (RUP-checked) lemma: the
  // define step has already validated freshness and operands, and every
  // definitional clause mentions the fresh aux variable, so it can never be
  // a gauss-relevant clause (relevant varsets are subsets of the equation's
  // primitive variables, which exclude aux).
  bool add(ClauseId id, std::vector<int> lemma, const std::vector<ClauseId>& hints,
           bool assumed = false, bool definitional = false) {
    if (id <= last_id) return fail("addition IDs must increase");
    if (!definitional) ++result.lemmas;
    // Observational phi capture (read-only; see LrupCheckResult). Sizes
    // are taken as presented, before any dedup/move below; definitional
    // additions are internal and excluded from every phi sum.
    const std::uint64_t phi_lits = definitional ? 0 : lemma.size();
    const std::uint64_t phi_bytes =
        definitional ? 0 : canonical_clause_bytes(lemma);
    std::uint64_t step_hint_work = 0;
    values_.start();
    bool conflict = assumed || definitional;
    if (assumed || definitional) {
      if (!hints.empty())
        return fail(definitional ? "a definitional addition carries hints"
                                 : "an assumed addition carries hints");
      if (!std::all_of(lemma.begin(), lemma.end(), valid_literal))
        return fail("invalid lemma literal");
      if (lemma.empty())
        return fail(definitional ? "a definitional addition is empty"
                                 : "an assumed addition is empty");
    }
    static const std::vector<int> kNoLiterals;
    for (int literal : (assumed || definitional) ? kNoLiterals : lemma) {
      if (!valid_literal(literal)) return fail("invalid lemma literal");
      const int variable = std::abs(literal);
      const int sign = literal > 0 ? -1 : 1;
      const int old = values_.value(variable);
      if (old == 0) values_.assign(variable, sign);
      else if (old != sign) conflict = true;
    }
    for (const auto hint : hints) {
      if (conflict) return fail("unexpected hint after conflict");
      const auto* clause = lookup(hint);
      if (!clause) return fail("hint refers to a missing clause");
      step_hint_work += clause->size();  // observational expanded hint work
      int unit = 0;
      for (int literal : *clause) {
        const int value = values_.value(std::abs(literal));
        if (value == 0) {
          if (unit != 0) return fail("hint has multiple unassigned literals");
          unit = literal;
        } else if ((value > 0) == (literal > 0)) {
          return fail("hint is already satisfied");
        }
      }
      if (unit != 0) values_.assign(std::abs(unit), unit > 0 ? 1 : -1);
      else conflict = true;
    }
    if (!conflict) return fail("hint chain does not reach a conflict");
    last_id = id;
    if (lemma.empty()) {
      result.refuted = true;
    } else {
      for (const int literal : lemma) seen_vars_.insert(std::abs(literal));
      remove_duplicates(lemma);
      // A definitional clause is a definition over a fresh variable, not a
      // derived CNF consequence, so it must never satisfy a required
      // exclusion.
      if (!definitional && !missing_.empty()) missing_.erase(lemma);
      if (id == dense_.size() + 1) dense_.emplace_back(std::move(lemma));
      else sparse_.emplace(id, std::move(lemma));
    }
    // Observational phi commit for this accepted addition (never affects
    // the verdict). Hint ids are retained flat so finish() can mark the
    // exact refutation cone; encoded words count logical LRAT-line
    // tokens (step id + lemma-list 0 + hint-list 0).
    if (!definitional) {
      PhiRecord record;
      record.id = id;
      record.lits = phi_lits;
      record.bytes = phi_bytes;
      record.work = step_hint_work;
      record.empty_lemma = lemma.empty() && phi_lits == 0;
      record.hint_begin = phi_hints_.size();
      phi_hints_.insert(phi_hints_.end(), hints.begin(), hints.end());
      record.hint_end = phi_hints_.size();
      phi_records_.push_back(record);
      ++result.phi_lemmas_total;
      result.sum_lits_total += record.lits;
      result.sum_bytes_total += record.bytes;
      result.sum_work_total += record.work;
      result.encoded_proof_words += record.lits + hints.size() + 3;
      if (record.work == 0) ++result.phi_undefined;
    }
    return true;
  }

  // DEFINE step: aux must be fresh (not an original CNF variable, not a
  // variable seen in any earlier lemma/definition, not a prior define) and
  // a, b distinct original CNF variables. The definitional clauses are
  // added with sequential ids through the non-RUP path; they are indexed
  // in the clause database like every other addition (and, mentioning aux,
  // are thereby excluded from gauss relevance, whose primitive sets never
  // contain aux).
  bool add_define(int aux, int op, int a, int b) {
    if (aux <= 0 || a <= 0 || b <= 0) return fail("invalid define variable");
    if (a == b) return fail("define operands must differ");
    if (op < 0 || op > 2) return fail("invalid define operator");
    if (cnf_vars_.count(a) == 0 || cnf_vars_.count(b) == 0)
      return fail("define operand is not an original CNF variable");
    if (cnf_vars_.count(aux) != 0 || seen_vars_.count(aux) != 0 ||
        defines_.count(aux) != 0)
      return fail("define aux is not fresh");
    if (defines_.size() >= kMaxDefines) return fail("define cap exceeded");
    std::vector<std::vector<int>> clauses;
    if (op == 0) {  // aux <-> a or b
      clauses = {{-aux, a, b}, {aux, -a}, {aux, -b}};
    } else if (op == 1) {  // aux <-> a and b
      clauses = {{-aux, a}, {-aux, b}, {aux, -a, -b}};
    } else {  // aux <-> a xor b: forbid (0,0,1), (0,1,0), (1,0,0), (1,1,1)
      clauses = {{aux, a, -b}, {aux, -a, b}, {-aux, a, b}, {-aux, -a, -b}};
    }
    for (std::vector<int>& clause : clauses) {
      if (!add(last_id + 1, clause, {}, false, true)) return false;
    }
    defines_.emplace(aux, Define{op, a, b});
    seen_vars_.insert(aux);
    return true;
  }

  // GAUSS step: each equation is (rhs, signed aux lits) meaning the XOR of
  // the unsigned super values equals rhs after folding negative-literal
  // signs into rhs (val(-s) = val(s) ^ 1). Per equation, exhaustively over
  // the primitive variables of its supers' defining pairs, every
  // assignment satisfying all current database clauses whose variable set
  // is a subset of those primitives must satisfy the parity equation.
  // The step refutes iff the XOR-sum of all equations has empty
  // coefficients and rhs 1; any other outcome rejects the step.
  bool add_gauss(const std::vector<std::pair<int, std::vector<int>>>& equations) {
    if (equations.size() > kMaxGaussEquations)
      return fail("gauss equation cap exceeded");
    std::unordered_set<int> coeff;
    int rhs_sum = 0;
    // Step-local relevant-clause cache: the clause database grows between
    // gauss steps (defines/lemmas are added), so hoisting this cache to a
    // Replay member would require invalidation on every mutation. The
    // proof-wide aggregate budgets (lrup_check.hpp) bound the repeated
    // scanning this step-local cache can cause instead.
    std::map<std::vector<int>, std::vector<std::vector<std::pair<int, bool>>>>
        relevant_cache;
    for (const auto& [rhs, lits] : equations) {
      if (deadline_expired()) return fail("deadline exceeded");
      if (rhs != 0 && rhs != 1) return fail("gauss rhs must be 0 or 1");
      if (lits.size() > kMaxGaussSupersPerEquation)
        return fail("gauss supers-per-equation cap exceeded");
      std::vector<int> auxs;
      auxs.reserve(lits.size());
      int rhs_eff = rhs;
      std::vector<int> prims;
      for (const int lit : lits) {
        if (!valid_literal(lit))
          return fail("gauss equation mentions an unknown aux");
        const int aux = std::abs(lit);
        const auto def = defines_.find(aux);
        if (def == defines_.end())
          return fail("gauss equation mentions an unknown aux");
        if (std::find(auxs.begin(), auxs.end(), aux) != auxs.end())
          return fail("gauss equation duplicates an aux");
        auxs.push_back(aux);
        if (lit < 0) rhs_eff ^= 1;
        prims.push_back(def->second.a);
        prims.push_back(def->second.b);
      }
      std::sort(prims.begin(), prims.end());
      prims.erase(std::unique(prims.begin(), prims.end()), prims.end());
      if (prims.size() > kMaxGaussPrims)
        return fail("gauss primitive-per-equation cap exceeded");
      const auto position_of = [&prims](int variable) {
        return static_cast<int>(std::lower_bound(prims.begin(), prims.end(),
                                                 variable) -
                                prims.begin());
      };
      // Relevant clauses: current database clauses (originals, RUP lemmas
      // and definitional clauses alike) with varset a subset of prims,
      // deduplicated, capped. Definitional clauses mention their aux,
      // which is not in prims, so they never qualify -- the soundness
      // invariant the definition step relies on.
      auto cached = relevant_cache.find(prims);
      if (cached == relevant_cache.end()) {
        std::set<std::vector<int>> distinct;
        const auto consider = [&](const std::vector<int>& clause) {
          for (const int lit : clause) {
            if (!std::binary_search(prims.begin(), prims.end(), std::abs(lit)))
              return;
          }
          distinct.insert(clause);
        };
        // Aggregate budget (P2-4): charge every database clause examined
        // on a cache miss, across all gauss steps in this proof.
        const std::string scanned_cap_message =
            "gauss aggregate scanned-clause budget exceeded (limit " +
            std::to_string(kMaxGaussAggregateScannedClauses) +
            " scanned clauses)";
        for (const auto& slot : dense_) {
          if (!slot) continue;
          if (++gauss_scanned_clauses_ > kMaxGaussAggregateScannedClauses)
            return fail_cap("gauss aggregate scanned clauses",
                            scanned_cap_message);
          if ((gauss_scanned_clauses_ & 1023) == 0 && deadline_expired())
            return fail("deadline exceeded");
          consider(*slot);
        }
        for (const auto& entry : sparse_) {
          if (++gauss_scanned_clauses_ > kMaxGaussAggregateScannedClauses)
            return fail_cap("gauss aggregate scanned clauses",
                            scanned_cap_message);
          if ((gauss_scanned_clauses_ & 1023) == 0 && deadline_expired())
            return fail("deadline exceeded");
          consider(entry.second);
        }
        if (distinct.size() > kMaxGaussRelevant)
          return fail("gauss relevant-clause cap exceeded");
        std::vector<std::vector<std::pair<int, bool>>> encoded;
        encoded.reserve(distinct.size());
        for (const std::vector<int>& clause : distinct) {
          std::vector<std::pair<int, bool>> lits_with_pos;
          lits_with_pos.reserve(clause.size());
          for (const int lit : clause)
            lits_with_pos.emplace_back(position_of(std::abs(lit)), lit > 0);
          encoded.push_back(std::move(lits_with_pos));
        }
        cached = relevant_cache.emplace(prims, std::move(encoded)).first;
      }
      const std::vector<std::vector<std::pair<int, bool>>>& relevant =
          cached->second;
      const std::size_t total = prims.size() >= 64
                                    ? std::size_t{0}
                                    : (std::size_t{1} << prims.size());
      for (std::size_t mask = 0; mask < total; ++mask) {
        bool satisfied = true;
        for (const auto& clause : relevant) {
          // Aggregate budget (P2-4): charge one per (assignment, relevant
          // clause) evaluation, across all gauss steps in this proof.
          if (++gauss_evaluated_assignments_ >
              kMaxGaussAggregateEvaluatedAssignments)
            return fail_cap(
                "gauss aggregate evaluated assignments",
                "gauss aggregate evaluated-assignment budget exceeded (limit " +
                    std::to_string(kMaxGaussAggregateEvaluatedAssignments) +
                    " evaluated assignments)");
          if ((gauss_evaluated_assignments_ & 1023) == 0 && deadline_expired())
            return fail("deadline exceeded");
          bool clause_sat = false;
          for (const auto& [pos, positive] : clause) {
            const bool value = ((mask >> pos) & 1) != 0;
            if (value == positive) {
              clause_sat = true;
              break;
            }
          }
          if (!clause_sat) {
            satisfied = false;
            break;
          }
        }
        if (!satisfied) continue;
        int parity = 0;
        for (const int aux : auxs) {
          const Define& def = defines_.at(aux);
          const bool va = ((mask >> position_of(def.a)) & 1) != 0;
          const bool vb = ((mask >> position_of(def.b)) & 1) != 0;
          const bool feature =
              def.op == 0 ? (va || vb) : (def.op == 1 ? (va && vb) : (va != vb));
          parity ^= feature ? 1 : 0;
        }
        if (parity != rhs_eff)
          return fail("gauss equation is not implied by the relevant clauses");
      }
      for (const int aux : auxs) {
        if (!coeff.insert(aux).second) coeff.erase(aux);
      }
      rhs_sum ^= rhs_eff;
    }
    if (!coeff.empty() || rhs_sum != 1)
      return fail("gauss equations do not cancel to 0=1");
    result.refuted = true;
    return true;
  }

  LrupCheckResult finish() {
    // Observational lambda (proof-wide; NaN on a zero denominator).
    result.lambda_expansion =
        phi_ratio(result.sum_work_total, result.encoded_proof_words);
    if (result.refuted) mark_phi_cone();  // observational; see below
    if (!result.refuted && !missing_.empty()) fail("proof is missing a required exclusion");
    else result.ok = true;
    if (result.ok && !result.refuted) result.message = "empty clause was not derived";
    return std::move(result);
  }

  LrupCheckResult result;
  ClauseId last_id = 0;
  std::size_t line = 0;

private:
  // Observational phi record per accepted non-definitional addition.
  // Records stay in strictly increasing id order (add() enforces it), so
  // cone marking finds them by binary search. Hint ids are retained flat.
  struct PhiRecord {
    ClauseId id = 0;
    std::uint64_t lits = 0;
    std::uint64_t bytes = 0;
    std::uint64_t work = 0;
    bool empty_lemma = false;
    std::size_t hint_begin = 0;
    std::size_t hint_end = 0;
  };
  std::vector<PhiRecord> phi_records_;
  std::vector<ClauseId> phi_hints_;

  // Exact backward cone marking from the first empty (refuting) addition
  // over the retained hint lists. Input clause ids are leaves with no
  // record. Observational only: sets lemmas_kept, the kept sums, and
  // phi_P/phi_S/phi_c. Leaves the fractions NaN when no empty record
  // exists (e.g. a GAUSS-only refutation), as documented in the header.
  void mark_phi_cone() {
    const auto find_record = [this](ClauseId id) -> std::size_t {
      const auto it = std::lower_bound(
          phi_records_.begin(), phi_records_.end(), id,
          [](const PhiRecord& record, ClauseId value) { return record.id < value; });
      return it != phi_records_.end() && it->id == id
                 ? static_cast<std::size_t>(it - phi_records_.begin())
                 : phi_records_.size();
    };
    std::size_t root = phi_records_.size();
    for (std::size_t i = 0; i < phi_records_.size(); ++i) {
      if (phi_records_[i].empty_lemma) {
        root = i;
        break;
      }
    }
    if (root == phi_records_.size()) return;  // e.g. GAUSS refutation
    std::vector<std::uint8_t> marked(phi_records_.size(), 0);
    std::vector<ClauseId> stack{phi_records_[root].id};
    while (!stack.empty()) {
      const ClauseId id = stack.back();
      stack.pop_back();
      const std::size_t at = find_record(id);
      if (at == phi_records_.size() || marked[at]) continue;
      marked[at] = 1;
      for (std::size_t h = phi_records_[at].hint_begin; h < phi_records_[at].hint_end; ++h)
        stack.push_back(phi_hints_[h]);
    }
    for (std::size_t i = 0; i < phi_records_.size(); ++i) {
      if (!marked[i]) continue;
      ++result.lemmas_kept;
      result.sum_lits_kept += phi_records_[i].lits;
      result.sum_bytes_kept += phi_records_[i].bytes;
      result.sum_work_kept += phi_records_[i].work;
    }
    result.phi_P = phi_ratio(result.lemmas_kept, result.phi_lemmas_total);
    result.phi_S = phi_ratio(result.sum_bytes_kept, result.sum_bytes_total);
    result.phi_c = phi_ratio(result.sum_work_kept, result.sum_work_total);
  }

  const std::vector<int>* lookup(ClauseId id) const {
    if (id == 0) return nullptr;
    if (id <= dense_.size()) {
      const auto& slot = dense_[id - 1];
      return slot ? &*slot : nullptr;
    }
    const auto found = sparse_.find(id);
    return found == sparse_.end() ? nullptr : &found->second;
  }

  static constexpr std::size_t kMaxDefines = 1000000;
  static constexpr std::size_t kMaxGaussEquations = 100000;
  static constexpr std::size_t kMaxGaussSupersPerEquation = 64;
  static constexpr std::size_t kMaxGaussPrims = 12;
  static constexpr std::size_t kMaxGaussRelevant = 4096;

  std::vector<std::optional<std::vector<int>>> dense_;
  std::unordered_map<ClauseId, std::vector<int>> sparse_;
  std::set<std::vector<int>> missing_;
  Assignments values_;
  std::unordered_set<int> cnf_vars_;   // variables of the original CNF
  std::unordered_set<int> seen_vars_;  // CNF vars + lemma/define vars so far
  std::unordered_map<int, Define> defines_;
  // Aggregate DEFINE+GAUSS work across the whole proof (P2-4); caps are
  // single-sourced in lrup_check.hpp. Counters persist across gauss steps
  // (one Replay per checked proof) even though the relevant cache below is
  // step-local.
  std::uint64_t gauss_scanned_clauses_ = 0;
  std::uint64_t gauss_evaluated_assignments_ = 0;
  std::chrono::steady_clock::time_point deadline_ =
      std::chrono::steady_clock::time_point::max();
};

}  // namespace

namespace {

template <typename Steps>
void write_lrup_steps_impl(std::ostream& output, std::size_t input_clauses, const Steps& steps) {
  ClauseId last_id = input_clauses;
  std::string buffer;
  constexpr std::size_t kBufferBytes = 65536;
  buffer.reserve(kBufferBytes);
  for (const auto& step : steps) {
    if (step.deletion != 0) {
      append_integer(buffer, last_id);
      buffer += "d ";
      append_integer(buffer, clause_id(input_clauses, step.deletion));
    } else {
      append_integer(buffer, ++last_id);
      for (int literal : step.literals) {
        if (literal == 0) throw std::invalid_argument("zero literal in LRUP step");
        append_integer(buffer, literal);
      }
      buffer += "0 ";
      for (auto hint : step.hints) {
        if (hint == 0) throw std::invalid_argument("zero hint in LRUP step");
        append_integer(buffer, clause_id(input_clauses, hint));
      }
    }
    buffer += "0\n";
    if (buffer.size() >= kBufferBytes) {
      output.write(buffer.data(), static_cast<std::streamsize>(buffer.size()));
      buffer.clear();
    }
  }
  output.write(buffer.data(), static_cast<std::streamsize>(buffer.size()));
}

}  // namespace

void write_lrup_steps(std::ostream& output, std::size_t input_clauses,
                      const std::vector<LrupStep>& steps) {
  write_lrup_steps_impl(output, input_clauses, steps);
}

void write_lrup_steps(std::ostream& output, std::size_t input_clauses, const LrupLog& steps) {
  write_lrup_steps_impl(output, input_clauses, steps);
}

LrupCheckResult check_lrup(const std::vector<std::vector<int>>& cnf, std::istream& proof,
                          const std::vector<std::vector<int>>& required,
                          std::chrono::steady_clock::time_point deadline) {
  Replay replay(cnf, required, deadline);
  if (!replay.result.message.empty()) return replay.result;
  std::string line;
  std::vector<ClauseId> hints;
  while (std::getline(proof, line)) {
    ++replay.line;
    if ((replay.line & 1023) == 0 && replay.deadline_expired()) {
      replay.fail("deadline exceeded");
      return replay.result;
    }
    std::string_view fields(line);
    auto word = token(fields);
    if (word.empty() || word == "c") continue;
    // DEFINE+GAUSS extension (text LRUP only): intercepted before the
    // numeric step-ID parse. Binary LRUP cannot express these steps.
    if (word == "define" || word == "gauss") {
      if (replay.result.refuted) {
        replay.fail("unexpected step after the empty clause");
        return replay.result;
      }
      if (word == "define") {
        std::int64_t aux = 0, a = 0, b = 0;
        const auto operand = [&](std::int64_t& value) {
          if (!parse_integer(token(fields), value) ||
              value < std::numeric_limits<int>::min() ||
              value > std::numeric_limits<int>::max())
            return false;
          return true;
        };
        if (!operand(aux)) {
          replay.fail("invalid define aux");
          return replay.result;
        }
        const auto op_word = token(fields);
        int op = -1;
        if (op_word == "or") op = 0;
        else if (op_word == "and") op = 1;
        else if (op_word == "xor") op = 2;
        if (op < 0) {
          replay.fail("invalid define operator");
          return replay.result;
        }
        if (!operand(a) || !operand(b)) {
          replay.fail("invalid define operand");
          return replay.result;
        }
        if (!token(fields).empty()) {
          replay.fail("unexpected field after define step");
          return replay.result;
        }
        if (!replay.add_define(static_cast<int>(aux), op, static_cast<int>(a),
                               static_cast<int>(b)))
          return replay.result;
      } else {
        std::int64_t count = 0;
        if (!parse_integer(token(fields), count) || count < 0 ||
            count > static_cast<std::int64_t>(kMaxGaussEquationsText)) {
          replay.fail("invalid gauss equation count");
          return replay.result;
        }
        std::vector<std::pair<int, std::vector<int>>> equations;
        equations.reserve(static_cast<std::size_t>(count));
        bool bad = false;
        const char* bad_message = "";
        for (std::int64_t i = 0; i < count && !bad; ++i) {
          std::int64_t rhs = 0, m = 0;
          if (!parse_integer(token(fields), rhs)) {
            bad = true;
            bad_message = "invalid gauss rhs";
            break;
          }
          if (rhs != 0 && rhs != 1) {
            bad = true;
            bad_message = "gauss rhs must be 0 or 1";
            break;
          }
          if (!parse_integer(token(fields), m)) {
            bad = true;
            bad_message = "invalid gauss literal count";
            break;
          }
          if (m < 0 || m > static_cast<std::int64_t>(kMaxGaussSupersText)) {
            bad = true;
            bad_message = "gauss supers-per-equation cap exceeded";
            break;
          }
          std::vector<int> lits;
          lits.reserve(static_cast<std::size_t>(m));
          for (std::int64_t j = 0; j < m; ++j) {
            std::int64_t lit = 0;
            if (!parse_integer(token(fields), lit) ||
                lit < std::numeric_limits<int>::min() ||
                lit > std::numeric_limits<int>::max() || lit == 0) {
              bad = true;
              bad_message = "invalid gauss literal";
              break;
            }
            lits.push_back(static_cast<int>(lit));
          }
          if (!bad)
            equations.emplace_back(static_cast<int>(rhs), std::move(lits));
        }
        if (!bad) {
          std::int64_t terminator = -1;
          if (!parse_integer(token(fields), terminator) || terminator != 0) {
            bad = true;
            bad_message = "gauss step must end with 0";
          } else if (!token(fields).empty()) {
            bad = true;
            bad_message = "unexpected field after gauss step";
          }
        }
        if (bad) {
          replay.fail(bad_message);
          return replay.result;
        }
        if (!replay.add_gauss(equations)) return replay.result;
      }
      continue;
    }
    const char* error = nullptr;
    ClauseId id = 0;
    if (replay.result.refuted) error = "unexpected step after the empty clause";
    else if (!parse_integer(word, id)) error = "invalid step ID";
    if (error) {
      replay.fail(error);
      return replay.result;
    }
    word = token(fields);
    if (word == "d") {
      if (id != replay.last_id) error = "deletion is not anchored at the latest clause";
      while (!error) {
        ClauseId deleted = 0;
        if (!parse_integer(token(fields), deleted)) error = "invalid deletion ID";
        else if (deleted == 0) break;
        else if (!replay.erase(deleted)) return replay.result;
      }
    } else {
      std::vector<int> lemma;
      while (true) {
        int literal = 0;
        if (!parse_integer(word, literal)) { error = "invalid lemma literal"; break; }
        if (literal == 0) break;
        lemma.push_back(literal);
        word = token(fields);
      }
      hints.clear();
      while (!error) {
        ClauseId hint = 0;
        if (!parse_integer(token(fields), hint)) error = "expected a positive hint ID or 0";
        else if (hint == 0) break;
        else hints.push_back(hint);
      }
      if (!error && !replay.add(id, std::move(lemma), hints)) return replay.result;
    }
    if (!error && !token(fields).empty()) error = "unexpected field after proof step";
    if (error) {
      replay.fail(error);
      return replay.result;
    }
  }
  if (proof.bad() || !proof.eof()) {
    replay.fail("cannot read proof");
    return replay.result;
  }
  return replay.finish();
}

LrupCheckResult check_lrup_binary(const std::vector<std::vector<int>>& cnf,
                                 std::istream& proof,
                                 const std::vector<std::vector<int>>& required) {
  Replay replay(cnf, required);
  if (!replay.result.message.empty()) return replay.result;
  // Bytes come straight from the stream buffer. istream::get() builds a
  // sentry per byte; this keeps its state behaviour (fail on a bad stream,
  // eof|fail at the end) so the final stream checks are unchanged.
  std::streambuf* const buffer = proof.rdbuf();
  const auto next_byte = [&]() -> int {
    constexpr int eof = std::char_traits<char>::eof();
    if (!proof.good() || !buffer) {
      proof.setstate(std::ios::failbit);
      return eof;
    }
    int raw = eof;
    try {
      raw = buffer->sbumpc();
    } catch (...) {
      proof.setstate(std::ios::badbit);
      return eof;
    }
    if (raw == eof) proof.setstate(std::ios::eofbit | std::ios::failbit);
    return raw;
  };
  const auto read_integer = [&](std::int64_t& value) {
    std::uint64_t encoded = 0;
    unsigned shift = 0;
    for (unsigned byte_index = 0; byte_index < 10; ++byte_index) {
      const int raw = next_byte();
      if (raw == std::char_traits<char>::eof()) return false;
      const auto byte = static_cast<std::uint8_t>(raw);
      if (byte_index == 9 && (byte & 0xfe) != 0) return false;
      encoded |= static_cast<std::uint64_t>(byte & 0x7f) << shift;
      if ((byte & 0x80) == 0) {
        // Canonical LEB128 only: the final group of a multi-byte integer
        // is nonzero (append_varint never pads with zero groups).
        if (byte_index > 0 && (byte & 0x7f) == 0) return false;
        if (encoded & 1) {
          const std::uint64_t magnitude = (encoded - 1) / 2;
          if (magnitude > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
            return false;
          value = -static_cast<std::int64_t>(magnitude);
        } else {
          const std::uint64_t magnitude = encoded / 2;
          if (magnitude > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
            return false;
          value = static_cast<std::int64_t>(magnitude);
        }
        return true;
      }
      shift += 7;
    }
    return false;
  };
  const auto fail = [&](const char* message) {
    replay.fail(message);
    return replay.result;
  };

  std::vector<ClauseId> hints;  // reused across steps
  while (true) {
    const int marker = next_byte();
    if (marker == std::char_traits<char>::eof()) break;
    ++replay.line;
    if (replay.result.refuted) return fail("unexpected step after the empty clause");
    if (marker == 'd') {
      while (true) {
        std::int64_t deleted = 0;
        if (!read_integer(deleted) || deleted < 0)
          return fail("invalid binary LRUP deletion ID");
        if (deleted == 0) break;
        if (!replay.erase(static_cast<ClauseId>(deleted))) return replay.result;
      }
    } else if (marker == 'a') {
      std::int64_t raw_id = 0;
      if (!read_integer(raw_id) || raw_id <= 0) return fail("invalid binary LRUP clause ID");
      std::vector<int> lemma;
      while (true) {
        std::int64_t literal = 0;
        if (!read_integer(literal)) return fail("invalid binary LRUP literal");
        if (literal == 0) break;
        if (literal < std::numeric_limits<int>::min() ||
            literal > std::numeric_limits<int>::max())
          return fail("binary LRUP literal is out of range");
        lemma.push_back(static_cast<int>(literal));
      }
      hints.clear();
      while (true) {
        std::int64_t hint = 0;
        if (!read_integer(hint) || hint < 0) return fail("invalid binary LRUP hint ID");
        if (hint == 0) break;
        hints.push_back(static_cast<ClauseId>(hint));
      }
      if (!replay.add(static_cast<ClauseId>(raw_id), std::move(lemma), hints))
        return replay.result;
    } else {
      return fail("invalid binary LRUP record marker");
    }
  }
  if (proof.bad() || !proof.eof()) return fail("failed reading binary LRUP proof");
  return replay.finish();
}

LrupCheckResult check_lrup_steps(const std::vector<std::vector<int>>& cnf,
                                const std::vector<LrupStep>& proof,
                                const std::vector<std::vector<int>>& required) {
  return check_lrup_steps(cnf, {}, proof, required);
}

namespace {

template <typename Steps>
LrupCheckResult check_lrup_steps_impl(const std::vector<std::vector<int>>& base,
                                      const std::vector<std::vector<int>>& extension,
                                      const Steps& proof,
                                      const std::vector<std::vector<int>>& required,
                                      const std::vector<std::uint64_t>& assumed = {},
                                      std::chrono::steady_clock::time_point deadline =
                                          std::chrono::steady_clock::time_point::max()) {
  Replay replay(base, extension, required, deadline);
  if ((!assumed.empty() && assumed.front() == 0) ||
      std::adjacent_find(assumed.begin(), assumed.end(),
                         [](auto a, auto b) { return a >= b; }) != assumed.end()) {
    replay.fail("assumed additions must be positive and strictly increasing");
    return replay.result;
  }
  std::uint64_t additions = 0;
  auto next_assumed = assumed.begin();
  if (!replay.result.message.empty()) return replay.result;
  const std::size_t input_clauses = base.size() + extension.size();
  std::vector<ClauseId> hints;
  for (const auto& step : proof) {
    ++replay.line;
    if ((replay.line & 1023) == 0 && replay.deadline_expired()) {
      replay.fail("deadline exceeded");
      return replay.result;
    }
    if (replay.result.refuted) {
      replay.fail("unexpected step after the empty clause");
      return replay.result;
    }
    if (step.deletion != 0) {
      if (!step.literals.empty() || !step.hints.empty()) {
        replay.fail("deletion carries unexpected data");
        return replay.result;
      }
      if (!replay.erase(clause_id(input_clauses, step.deletion))) return replay.result;
    } else {
      hints.clear();
      for (auto hint : step.hints) hints.push_back(clause_id(input_clauses, hint));
      ++additions;
      const bool is_assumed = next_assumed != assumed.end() && *next_assumed == additions;
      if (is_assumed) ++next_assumed;
      if (!replay.add(replay.last_id + 1, step.literals, hints, is_assumed))
        return replay.result;
    }
  }
  if (next_assumed != assumed.end()) {
    replay.fail("assumed addition is missing from the proof");
    return replay.result;
  }
  return replay.finish();
}

}  // namespace

LrupCheckResult check_lrup_steps(const std::vector<std::vector<int>>& base,
                                const std::vector<std::vector<int>>& extension,
                                const std::vector<LrupStep>& proof,
                                const std::vector<std::vector<int>>& required) {
  return check_lrup_steps_impl(base, extension, proof, required);
}

LrupCheckResult check_lrup_steps(const std::vector<std::vector<int>>& base,
                                const std::vector<std::vector<int>>& extension,
                                const LrupLog& proof,
                                const std::vector<std::vector<int>>& required,
                                const std::vector<std::uint64_t>& assumed) {
  return check_lrup_steps_impl(base, extension, proof, required, assumed);
}

LrupCheckResult check_lrup_steps(const std::vector<std::vector<int>>& cnf, const LrupLog& proof,
                                const std::vector<std::vector<int>>& required,
                                std::chrono::steady_clock::time_point deadline) {
  return check_lrup_steps_impl(cnf, {}, proof, required, {}, deadline);
}

namespace {

std::vector<LrupStep> read_lrup_steps_impl(std::istream& proof, std::size_t input_clauses,
                                          std::optional<std::size_t> line_count) {
  if (input_clauses > static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max()))
    throw std::runtime_error("too many input clauses for LRUP references");

  std::unordered_map<ClauseId, LrupReference> learned_references;
  std::vector<LrupStep> steps;
  ClauseId last_id = static_cast<ClauseId>(input_clauses);
  std::uint64_t addition_count = 0;
  const auto translate = [&](ClauseId id) -> LrupReference {
    if (id == 0) throw std::runtime_error("invalid zero LRUP reference");
    if (id <= input_clauses) return static_cast<LrupReference>(id);
    const auto found = learned_references.find(id);
    if (found == learned_references.end())
      throw std::runtime_error("LRUP reference precedes its clause addition");
    return found->second;
  };

  std::string line;
  std::size_t line_number = 0;
  while (!line_count || line_number < *line_count) {
    if (!std::getline(proof, line)) {
      if (line_count)
        throw std::runtime_error("truncated LRUP trace after " +
                                 std::to_string(line_number) + " of " +
                                 std::to_string(*line_count) + " lines");
      break;
    }
    ++line_number;
    std::string_view fields(line);
    auto word = token(fields);
    if (word.empty() || word == "c") continue;
    // DEFINE/GAUSS steps are text-grammar only (check_lrup); the in-memory
    // step representation cannot express them, so fail closed here.
    if (word == "define" || word == "gauss")
      throw std::runtime_error("DEFINE/GAUSS steps cannot be read as LRUP "
                               "steps on line " +
                               std::to_string(line_number));

    ClauseId id = 0;
    if (!parse_integer(word, id) || id == 0)
      throw std::runtime_error("invalid LRUP step ID on line " + std::to_string(line_number));
    word = token(fields);
    if (word == "d") {
      if (id != last_id)
        throw std::runtime_error("LRUP deletion is not anchored at the latest clause");
      bool terminated = false;
      while (true) {
        ClauseId deleted = 0;
        if (!parse_integer(token(fields), deleted))
          throw std::runtime_error("invalid LRUP deletion ID on line " +
                                   std::to_string(line_number));
        if (deleted == 0) {
          terminated = true;
          break;
        }
        LrupStep step;
        step.deletion = translate(deleted);
        steps.push_back(std::move(step));
      }
      if (!terminated || !token(fields).empty())
        throw std::runtime_error("malformed LRUP deletion on line " +
                                 std::to_string(line_number));
      continue;
    }

    if (id <= last_id)
      throw std::runtime_error("LRUP addition IDs must increase on line " +
                               std::to_string(line_number));
    LrupStep step;
    bool clause_terminated = false;
    while (true) {
      std::int64_t literal = 0;
      if (!parse_integer(word, literal))
        throw std::runtime_error("invalid LRUP literal on line " +
                                 std::to_string(line_number));
      if (literal == 0) {
        clause_terminated = true;
        break;
      }
      if (literal < std::numeric_limits<int>::min() ||
          literal > std::numeric_limits<int>::max())
        throw std::runtime_error("LRUP literal out of range on line " +
                                 std::to_string(line_number));
      step.literals.push_back(static_cast<int>(literal));
      word = token(fields);
    }
    if (!clause_terminated)
      throw std::runtime_error("unterminated LRUP clause on line " +
                               std::to_string(line_number));

    bool hints_terminated = false;
    while (true) {
      ClauseId hint = 0;
      if (!parse_integer(token(fields), hint))
        throw std::runtime_error("invalid LRUP hint on line " +
                                 std::to_string(line_number));
      if (hint == 0) {
        hints_terminated = true;
        break;
      }
      step.hints.push_back(translate(hint));
    }
    if (!hints_terminated || !token(fields).empty())
      throw std::runtime_error("malformed LRUP addition on line " +
                               std::to_string(line_number));

    if (addition_count == static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
      throw std::runtime_error("too many LRUP additions for relative references");
    ++addition_count;
    learned_references.emplace(id, -static_cast<LrupReference>(addition_count));
    last_id = id;
    steps.push_back(std::move(step));
  }
  if (proof.bad()) throw std::runtime_error("failed reading LRUP proof");
  return steps;
}

}  // namespace

std::vector<LrupStep> read_lrup_steps(std::istream& proof, std::size_t input_clauses) {
  return read_lrup_steps_impl(proof, input_clauses, std::nullopt);
}

std::vector<LrupStep> read_lrup_steps(std::istream& proof, std::size_t input_clauses,
                                     std::size_t line_count) {
  return read_lrup_steps_impl(proof, input_clauses, line_count);
}

}  // namespace synsat
