#pragma once

// GF(2) dependency-certificate checker (Tier-C skeleton).
//
// Certificate (text, v1; clause ids are 0-based in CNF file order):
//   GF2DEP1
//   system prim|super
//   eq <id> prim <rhs> <k> <var...> cite <cid...>
//   eq <id> super <rhs> <a1> <b1> <a2> <b2> <a3> <b3> cite <cid...>
//   dep <eqid...>
//   end
//
// The checker trusts nothing in the certificate: it re-derives every
// cited equation from the cited CNF clauses only (prim: syntactic
// exact-encoding test; super: exhaustive test over the 6 pair prims
// restricted to cited clauses), then runs its own sparse
// symmetric-difference GF(2) elimination over the dep equations and
// verifies the dep combination sums to 0 = 1. The elimination here is
// deliberately independent of the producer elimination in
// cdcl/xor_gauss.cpp (dense bitset): sparse sorted-vector rows,
// smallest-column pivots, per-examination visit counters.
//
// Work accounting (mirrors the Python prototype counters):
//   D_used  = sum of widths of distinct cited clauses
//   D_clauses = number of distinct cited clauses
//   W_elim  = sparse elimination examinations (initial row elements
//             + pivot lookups + basis-row sizes summed over reductions)
//   W_exh   = (assignment, clause) evaluations for super equations,
//             charged Tier-B style (stop at first unsatisfied clause);
//             0 for prim (syntactic re-derivation is charged in D_used)
//   W       = D_used + W_elim + W_exh

#include <cstdint>
#include <string>
#include <vector>

namespace synsat {

inline constexpr std::size_t kMaxGf2DepEquations = 100000;
inline constexpr std::size_t kMaxGf2DepPrimsPerEq = 12;
inline constexpr std::size_t kMaxGf2DepCitedPerEq = 4096;

struct Gf2DepResult {
  bool ok = false;        // certificate parsed and every check passed
  bool refuted = false;   // dep system verified inconsistent (0 = 1)
  std::string reason;     // fail-closed reason when !ok
  std::string system;     // "prim" or "super"
  std::uint64_t equations = 0;
  std::uint64_t dep_size = 0;
  std::uint64_t rank = 0;  // rank of the dep system
  std::uint64_t d_used = 0;
  std::uint64_t d_clauses = 0;
  std::uint64_t w_elim = 0;
  std::uint64_t w_exh = 0;
  std::uint64_t exh_assignments = 0;
  std::uint64_t combo_visits = 0;
  std::uint64_t work = 0;  // W = D_used + W_elim + W_exh
};

// In-memory entry point (unit tests, in-process self-check).
Gf2DepResult check_gf2_dep(
    const std::vector<std::vector<int>>& clauses,
    const std::string& cert_text);

// Trust-tier predicate (mirror of farkas_backs_proof_backed_tier in
// farkas.hpp): a verified GF(2) Tier-C result backs a proof-backed tier
// only when bound to the ORIGINAL formula id. Header-inline so the
// checker elimination TU above stays untouched (T3 independence);
// cdcl/main.cpp's VerdictInputs carries these fields and its
// derive_trust_tier delegates to this tested predicate.
inline bool gf2_backs_proof_backed_tier(bool gf2_verified,
                                        const std::string& gf2_formula_id,
                                        const std::string& formula_id_original) {
  return gf2_verified && !gf2_formula_id.empty() &&
         gf2_formula_id == formula_id_original;
}

// File entry points: read DIMACS CNF / cert text from disk.
bool read_dimacs_text(const std::string& text,
                      std::vector<std::vector<int>>& clauses,
                      std::string& error);
Gf2DepResult check_gf2_dep_files(const std::string& cnf_path,
                                 const std::string& cert_path);

}  // namespace synsat
