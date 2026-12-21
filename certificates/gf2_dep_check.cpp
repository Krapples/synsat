#include "gf2_dep_check.hpp"

#include <algorithm>
#include <bit>
#include <cctype>
#include <charconv>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <unordered_map>
#include <utility>

namespace synsat {
namespace {

struct DepEquation {
  bool super = false;
  int rhs = 0;
  // prim: vars (strictly ascending). super: a1 b1 a2 b2 a3 b3 flattened.
  std::vector<int> vars;
  std::vector<int> cited;
};

struct DepCert {
  std::string system;
  std::vector<DepEquation> equations;
  std::vector<int> dep;
};

bool parse_int(const std::string& tok, int& out) {
  if (tok.empty()) return false;
  const char* first = tok.data();
  const char* last = tok.data() + tok.size();
  const auto res = std::from_chars(first, last, out);
  return res.ec == std::errc{} && res.ptr == last;
}

std::vector<std::string> split_ws(const std::string& line) {
  std::vector<std::string> toks;
  std::istringstream in(line);
  std::string tok;
  while (in >> tok) toks.push_back(tok);
  return toks;
}

bool parse_cert(const std::string& text, DepCert& cert, std::string& error) {
  std::istringstream in(text);
  std::string line;
  bool saw_magic = false;
  bool saw_end = false;
  bool saw_dep = false;
  while (std::getline(in, line)) {
    const auto toks = split_ws(line);
    if (toks.empty()) continue;
    if (!saw_magic) {
      if (toks.size() != 1 || toks[0] != "GF2DEP1") {
        error = "missing GF2DEP1 magic";
        return false;
      }
      saw_magic = true;
      continue;
    }
    if (toks[0] == "system") {
      if (toks.size() != 2 || (toks[1] != "prim" && toks[1] != "super")) {
        error = "malformed system line";
        return false;
      }
      cert.system = toks[1];
    } else if (toks[0] == "eq") {
      if (cert.equations.size() >= kMaxGf2DepEquations) {
        error = "equation cap exceeded";
        return false;
      }
      int id = -1;
      int rhs = -1;
      if (toks.size() < 4 || !parse_int(toks[1], id) || !parse_int(toks[3], rhs) ||
          (rhs != 0 && rhs != 1)) {
        error = "malformed eq line";
        return false;
      }
      if (id != static_cast<int>(cert.equations.size())) {
        error = "eq id out of order";
        return false;
      }
      DepEquation eq;
      eq.rhs = rhs;
      std::size_t cite_at = toks.size();
      for (std::size_t i = 4; i < toks.size(); ++i) {
        if (toks[i] == "cite") {
          cite_at = i;
          break;
        }
      }
      if (cite_at == toks.size()) {
        error = "eq line without cite";
        return false;
      }
      if (toks[2] == "prim") {
        int k = -1;
        if (cite_at < 5 || !parse_int(toks[4], k) || k < 1 ||
            static_cast<std::size_t>(k) > kMaxGf2DepPrimsPerEq) {
          error = "prim eq header malformed or over prim cap";
          return false;
        }
        // layout: eq id prim rhs k vars... cite ...
        eq.super = false;
        for (std::size_t i = 5; i < cite_at; ++i) {
          int v = 0;
          if (!parse_int(toks[i], v) || v <= 0) {
            error = "prim eq var malformed";
            return false;
          }
          eq.vars.push_back(v);
        }
        if (static_cast<int>(eq.vars.size()) != k) {
          error = "prim eq var count != k";
          return false;
        }
      } else if (toks[2] == "super") {
        if (cite_at != 10) {
          error = "super eq header malformed";
          return false;
        }
        eq.super = true;
        for (std::size_t i = 4; i < cite_at; ++i) {
          int v = 0;
          if (!parse_int(toks[i], v) || v <= 0) {
            error = "super eq var malformed";
            return false;
          }
          eq.vars.push_back(v);
        }
      } else {
        error = "unknown eq kind";
        return false;
      }
      if (cite_at + 1 >= toks.size() ||
          toks.size() - cite_at - 1 > kMaxGf2DepCitedPerEq) {
        error = "cited clause cap exceeded";
        return false;
      }
      for (std::size_t i = cite_at + 1; i < toks.size(); ++i) {
        int cid = -1;
        if (!parse_int(toks[i], cid) || cid < 0) {
          error = "cited clause id malformed";
          return false;
        }
        eq.cited.push_back(cid);
      }
      cert.equations.push_back(std::move(eq));
    } else if (toks[0] == "dep") {
      saw_dep = true;
      for (std::size_t i = 1; i < toks.size(); ++i) {
        int id = -1;
        if (!parse_int(toks[i], id) || id < 0) {
          error = "dep id malformed";
          return false;
        }
        cert.dep.push_back(id);
      }
    } else if (toks[0] == "end") {
      saw_end = true;
      break;
    } else {
      error = "unknown cert line";
      return false;
    }
  }
  if (!saw_magic || cert.system.empty() || cert.equations.empty() || !saw_dep ||
      !saw_end) {
    error = "incomplete certificate";
    return false;
  }
  for (const DepEquation& eq : cert.equations) {
    if (eq.super != (cert.system == "super")) {
      error = "eq kind does not match system declaration";
      return false;
    }
  }
  return true;
}

// Sorted symmetric difference of two sorted unique vectors.
std::vector<int> symdiff_sorted(const std::vector<int>& a,
                                const std::vector<int>& b) {
  std::vector<int> out;
  out.reserve(a.size() + b.size());
  std::size_t i = 0;
  std::size_t j = 0;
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

struct ElimOutcome {
  std::uint64_t rank = 0;
  bool inconsistent = false;
  std::uint64_t visits = 0;
};

// Sparse elimination over sorted-column rows. Pivot = smallest column.
// Charge convention (prototype-identical): initial row size, +1 per
// pivot lookup, +basis-row size per reduction step. The scan continues
// past the first contradiction so rank is the full row-set rank.
ElimOutcome sparse_eliminate(const std::vector<std::pair<std::vector<int>, int>>& rows) {
  ElimOutcome out;
  std::map<int, std::pair<std::vector<int>, int>> basis;
  for (const auto& [cols, rhs0] : rows) {
    std::vector<int> cur = cols;
    int rhs = rhs0 & 1;
    out.visits += cur.size();
    bool inserted = false;
    while (!cur.empty()) {
      out.visits += 1;
      const int pivot = cur.front();
      const auto found = basis.find(pivot);
      if (found == basis.end()) {
        basis.emplace(pivot, std::make_pair(cur, rhs));
        out.rank += 1;
        inserted = true;
        break;
      }
      out.visits += found->second.first.size();
      cur = symdiff_sorted(cur, found->second.first);
      rhs ^= found->second.second;
    }
    if (!inserted && cur.empty() && rhs) out.inconsistent = true;
  }
  return out;
}

int position_in(const std::vector<int>& sorted_vars, int var) {
  const auto it = std::lower_bound(sorted_vars.begin(), sorted_vars.end(), var);
  if (it == sorted_vars.end() || *it != var) return -1;
  return static_cast<int>(it - sorted_vars.begin());
}

bool check_prim_syntactic(const DepEquation& eq,
                          const std::vector<std::vector<int>>& clauses,
                          std::string& error) {
  const int k = static_cast<int>(eq.vars.size());
  if (k < 2) {
    error = "prim eq with k<2 needs exhaustive path (unsupported here)";
    return false;
  }
  for (std::size_t i = 1; i < eq.vars.size(); ++i) {
    if (eq.vars[i] <= eq.vars[i - 1]) {
      error = "prim eq vars not strictly ascending";
      return false;
    }
  }
  const std::size_t need = std::size_t{1} << (k - 1);
  if (eq.cited.size() != need) {
    error = "prim cited count != 2^(k-1)";
    return false;
  }
  std::set<int> seen_ids;
  std::set<std::uint64_t> masks;
  int parity = -1;
  for (const int cid : eq.cited) {
    if (cid < 0 || static_cast<std::size_t>(cid) >= clauses.size()) {
      error = "cited clause id out of range";
      return false;
    }
    if (!seen_ids.insert(cid).second) {
      error = "duplicate cited clause id";
      return false;
    }
    const std::vector<int>& clause = clauses[static_cast<std::size_t>(cid)];
    if (static_cast<int>(clause.size()) != k) {
      error = "cited clause width mismatch";
      return false;
    }
    std::uint64_t mask = 0;
    std::vector<int> cvars;
    cvars.reserve(clause.size());
    for (const int lit : clause) {
      const int v = std::abs(lit);
      const int p = position_in(eq.vars, v);
      if (p < 0) {
        error = "cited clause varset mismatch";
        return false;
      }
      cvars.push_back(v);
      if (lit < 0) mask |= (std::uint64_t{1} << p);
    }
    std::sort(cvars.begin(), cvars.end());
    if (cvars != eq.vars) {
      error = "cited clause varset mismatch";
      return false;
    }
    masks.insert(mask);
    const int par = static_cast<int>(std::popcount(mask)) & 1;
    if (parity < 0) {
      parity = par;
    } else if (parity != par) {
      error = "falsifying patterns not parity-uniform";
      return false;
    }
  }
  if (masks.size() != need) {
    error = "distinct falsifying patterns != 2^(k-1)";
    return false;
  }
  if (eq.rhs != 1 - parity) {
    error = "rhs mismatch vs forbidden parity";
    return false;
  }
  return true;
}

bool check_super_exhaustive(const DepEquation& eq,
                            const std::vector<std::vector<int>>& clauses,
                            Gf2DepResult& result, std::string& error) {
  // eq.vars = a1 b1 a2 b2 a3 b3; require 3 disjoint pairs, a<b per pair.
  std::set<int> prim_set;
  for (int i = 0; i < 3; ++i) {
    const int a = eq.vars[2 * i];
    const int b = eq.vars[2 * i + 1];
    if (a >= b || !prim_set.insert(a).second || !prim_set.insert(b).second) {
      error = "super eq pairs malformed or overlapping";
      return false;
    }
  }
  const std::vector<int> prims(prim_set.begin(), prim_set.end());
  std::vector<std::vector<std::pair<int, bool>>> encoded;
  encoded.reserve(eq.cited.size());
  std::set<int> seen_ids;
  for (const int cid : eq.cited) {
    if (cid < 0 || static_cast<std::size_t>(cid) >= clauses.size()) {
      error = "cited clause id out of range";
      return false;
    }
    if (!seen_ids.insert(cid).second) {
      error = "duplicate cited clause id";
      return false;
    }
    std::vector<std::pair<int, bool>> enc;
    for (const int lit : clauses[static_cast<std::size_t>(cid)]) {
      const int p = position_in(prims, std::abs(lit));
      if (p < 0) {
        error = "cited clause var outside super prims";
        return false;
      }
      enc.emplace_back(p, lit > 0);
    }
    encoded.push_back(std::move(enc));
  }
  const std::size_t total = std::size_t{1} << prims.size();
  for (std::size_t mask = 0; mask < total; ++mask) {
    result.exh_assignments += 1;
    bool satisfied = true;
    for (const auto& clause : encoded) {
      result.w_exh += 1;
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
    for (int i = 0; i < 3; ++i) {
      const int pa = position_in(prims, eq.vars[2 * i]);
      const int pb = position_in(prims, eq.vars[2 * i + 1]);
      const int va = static_cast<int>((mask >> pa) & 1);
      const int vb = static_cast<int>((mask >> pb) & 1);
      parity ^= (va | vb);
    }
    if (parity != eq.rhs) {
      error = "super equation falsified by cited clauses";
      return false;
    }
  }
  return true;
}

std::string read_file_or_empty(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return {};
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

}  // namespace

bool read_dimacs_text(const std::string& text,
                      std::vector<std::vector<int>>& clauses,
                      std::string& error) {
  clauses.clear();
  std::vector<int> current;
  std::istringstream in(text);
  std::string line;
  while (std::getline(in, line)) {
    const auto toks = split_ws(line);
    if (toks.empty()) continue;
    if (toks[0][0] == 'c') continue;
    if (toks[0][0] == 'p') continue;
    for (const std::string& tok : toks) {
      int v = 0;
      if (!parse_int(tok, v)) {
        error = "non-integer token in CNF";
        return false;
      }
      if (v == 0) {
        clauses.push_back(current);
        current.clear();
      } else {
        current.push_back(v);
      }
    }
  }
  if (!current.empty()) clauses.push_back(current);
  return true;
}

Gf2DepResult check_gf2_dep(const std::vector<std::vector<int>>& clauses,
                           const std::string& cert_text) {
  Gf2DepResult result;
  const auto fail = [&](const std::string& why) {
    result.ok = false;
    result.refuted = false;
    result.reason = why;
    result.work = result.d_used + result.w_elim + result.w_exh;
    return result;
  };
  DepCert cert;
  std::string error;
  if (!parse_cert(cert_text, cert, error)) return fail(error);
  result.system = cert.system;
  result.equations = cert.equations.size();
  if (cert.equations.empty()) return fail("certificate declares no equations");
  const bool is_super = cert.system == "super";

  // Distinct cited-clause accounting (D_used / D_clauses).
  {
    std::set<int> distinct;
    for (const DepEquation& eq : cert.equations) {
      for (const int cid : eq.cited) {
        if (cid < 0 || static_cast<std::size_t>(cid) >= clauses.size()) {
          return fail("cited clause id out of range");
        }
        if (distinct.insert(cid).second) {
          result.d_clauses += 1;
          result.d_used += clauses[static_cast<std::size_t>(cid)].size();
        }
      }
    }
  }

  // Re-derive every equation from cited clauses only.
  for (const DepEquation& eq : cert.equations) {
    if (is_super) {
      if (!check_super_exhaustive(eq, clauses, result, error)) return fail(error);
    } else {
      if (!check_prim_syntactic(eq, clauses, error)) return fail(error);
    }
  }

  // Dep rows over compressed columns.
  std::vector<int> dep_ids = cert.dep;
  if (dep_ids.empty()) return fail("empty dep");
  {
    std::set<int> seen;
    for (const int id : dep_ids) {
      if (id < 0 || static_cast<std::size_t>(id) >= cert.equations.size() ||
          !seen.insert(id).second) {
        return fail("dep id out of range or duplicated");
      }
    }
  }
  result.dep_size = dep_ids.size();
  std::map<std::pair<int, int>, int> super_col;
  std::vector<int> all_prim_vars;
  std::vector<std::pair<std::vector<int>, int>> rows;
  rows.reserve(dep_ids.size());
  if (is_super) {
    for (const int id : dep_ids) {
      const DepEquation& eq = cert.equations[static_cast<std::size_t>(id)];
      std::vector<int> cols;
      for (int i = 0; i < 3; ++i) {
        const auto key = std::make_pair(eq.vars[2 * i], eq.vars[2 * i + 1]);
        const auto [it, inserted] = super_col.try_emplace(
            key, static_cast<int>(super_col.size()));
        (void)inserted;
        cols.push_back(it->second);
      }
      std::sort(cols.begin(), cols.end());
      rows.emplace_back(std::move(cols), eq.rhs);
    }
  } else {
    std::set<int> varset;
    for (const int id : dep_ids) {
      for (const int v : cert.equations[static_cast<std::size_t>(id)].vars) {
        varset.insert(v);
      }
    }
    all_prim_vars.assign(varset.begin(), varset.end());
    for (const int id : dep_ids) {
      const DepEquation& eq = cert.equations[static_cast<std::size_t>(id)];
      std::vector<int> cols;
      cols.reserve(eq.vars.size());
      for (const int v : eq.vars) cols.push_back(position_in(all_prim_vars, v));
      rows.emplace_back(std::move(cols), eq.rhs);
    }
  }

  // Independent elimination over the dep system.
  const ElimOutcome elim = sparse_eliminate(rows);
  result.rank = elim.rank;
  result.w_elim = elim.visits;
  if (!elim.inconsistent) return fail("dep system is consistent (no 0=1 row)");

  // Direct combination check: dep rows must sum to empty vars, rhs 1.
  {
    std::vector<int> acc;
    int rhs = 0;
    for (const auto& [cols, r] : rows) {
      result.combo_visits += cols.size();
      acc = symdiff_sorted(acc, cols);
      rhs ^= (r & 1);
    }
    if (!acc.empty() || rhs != 1) {
      return fail("dep combination does not sum to 0=1");
    }
  }

  result.ok = true;
  result.refuted = true;
  result.reason = "ok";
  result.work = result.d_used + result.w_elim + result.w_exh;
  return result;
}

Gf2DepResult check_gf2_dep_files(const std::string& cnf_path,
                                 const std::string& cert_path) {
  Gf2DepResult result;
  const std::string cnf_text = read_file_or_empty(cnf_path);
  const std::string cert_text = read_file_or_empty(cert_path);
  if (cnf_text.empty()) {
    result.reason = "cannot read CNF file";
    return result;
  }
  if (cert_text.empty()) {
    result.reason = "cannot read cert file";
    return result;
  }
  std::vector<std::vector<int>> clauses;
  std::string error;
  if (!read_dimacs_text(cnf_text, clauses, error)) {
    result.reason = error;
    return result;
  }
  return check_gf2_dep(clauses, cert_text);
}

}  // namespace synsat
