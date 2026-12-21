#include "gf2_dep_check.hpp"

#include <iostream>
#include <string>
#include <vector>

namespace {

int failures = 0;

void expect(bool condition, const std::string& name) {
  if (!condition) {
    std::cerr << "test_gf2_dep_check: FAIL " << name << '\n';
    ++failures;
  }
}

// Prim: x^y=1 (clauses 0,1) and x^y=0 (clauses 2,3) over dep {0,1} sum
// to 0=1. CNF clause ids are 0-based in order below.
std::vector<std::vector<int>> prim_cnf() {
  return {{1, 2}, {-1, -2}, {-1, 2}, {1, -2}};
}

const char* kPrimCert =
    "GF2DEP1\n"
    "system prim\n"
    "eq 0 prim 1 2 1 2 cite 0 1\n"
    "eq 1 prim 0 2 1 2 cite 2 3\n"
    "dep 0 1\n"
    "end\n";

// Super: S1=(1,2), S2=(3,4), S3=(5,6). Unit clauses pin OR values:
// eq0 rhs1: units +1,+3,+5 make every OR 1 regardless of 2,4,6, so the
// parity is constantly 1. eq1 rhs0: units +1,+3,-5,-6 pin the ORs to
// 1,1,0 (free 2,4 cannot drop an already-1 OR), parity constantly 0.
std::vector<std::vector<int>> super_cnf() {
  return {{1}, {3}, {5}, {1}, {3}, {-5}, {-6}};
}
// eq0 cites 0,1,2. eq1 cites 3,4,5,6.

const char* kSuperCert =
    "GF2DEP1\n"
    "system super\n"
    "eq 0 super 1 1 2 3 4 5 6 cite 0 1 2\n"
    "eq 1 super 0 1 2 3 4 5 6 cite 3 4 5 6\n"
    "dep 0 1\n"
    "end\n";

std::string replaced(std::string text, const std::string& from,
                     const std::string& to) {
  const std::size_t at = text.find(from);
  if (at != std::string::npos) text.replace(at, from.size(), to);
  return text;
}

}  // namespace

int main() {
  {  // prim pass + counters
    const auto r = synsat::check_gf2_dep(prim_cnf(), kPrimCert);
    expect(r.ok && r.refuted, "prim cert accepted and refuted");
    expect(r.dep_size == 2 && r.rank == 1, "prim dep/rank counters");
    expect(r.d_clauses == 4 && r.d_used == 8, "prim D counters");
    expect(r.w_exh == 0, "prim syntactic path charges no exhaustive work");
    expect(r.work == r.d_used + r.w_elim + r.w_exh, "prim W accounting adds up");
  }
  {  // prim tamper: flipped rhs must reject
    const auto r = synsat::check_gf2_dep(
        prim_cnf(), replaced(kPrimCert, "eq 0 prim 1", "eq 0 prim 0"));
    expect(!r.ok, "prim flipped rhs rejected");
  }
  {  // prim tamper: dropped dep equation leaves a consistent system
    const auto r = synsat::check_gf2_dep(
        prim_cnf(), replaced(kPrimCert, "dep 0 1", "dep 0"));
    expect(!r.ok, "prim dropped dep equation rejected");
  }
  {  // prim tamper: wrong cited clause id must reject
    const auto r = synsat::check_gf2_dep(
        prim_cnf(), replaced(kPrimCert, "cite 0 1", "cite 0 2"));
    expect(!r.ok, "prim wrong cited clause rejected");
  }
  {  // super pass + counters
    const auto r = synsat::check_gf2_dep(super_cnf(), kSuperCert);
    expect(r.ok && r.refuted, "super cert accepted and refuted");
    expect(r.dep_size == 2 && r.rank == 2 - 1, "super dep/rank counters");
    expect(r.w_exh > 0 && r.exh_assignments == 128,
           "super exhaustive counters (2 eqs x 64 assignments)");
    expect(r.work == r.d_used + r.w_elim + r.w_exh, "super W accounting adds up");
  }
  {  // super tamper: flipped rhs must reject
    const auto r = synsat::check_gf2_dep(
        super_cnf(), replaced(kSuperCert, "eq 0 super 1", "eq 0 super 0"));
    expect(!r.ok, "super flipped rhs rejected");
  }
  {  // super tamper: cited clause outside the 6 prims must reject
    auto cnf = super_cnf();
    cnf.push_back({7});
    const auto r = synsat::check_gf2_dep(
        cnf, replaced(kSuperCert, "cite 0 1 2", "cite 0 1 7"));
    expect(!r.ok, "super cited clause outside prims rejected");
  }
  {  // garbage cert must reject, not crash
    const auto r = synsat::check_gf2_dep(prim_cnf(), "nonsense\n");
    expect(!r.ok, "garbage cert rejected");
  }
  {  // trust-tier predicate (Farkas mirror): PASS + matching original id
     // only; unverified, wrong-id, and empty-id cases never back a tier.
    expect(synsat::gf2_backs_proof_backed_tier(true, "abc", "abc"),
           "predicate: verified + matching id backs tier");
    expect(!synsat::gf2_backs_proof_backed_tier(false, "abc", "abc"),
           "predicate: unverified does not back tier");
    expect(!synsat::gf2_backs_proof_backed_tier(true, "abc", "xyz"),
           "predicate: wrong id does not back tier");
    expect(!synsat::gf2_backs_proof_backed_tier(true, "", ""),
           "predicate: empty id does not back tier");
  }
  if (failures != 0) return 1;
  std::cout << "test_gf2_dep_check: all expectations passed\n";
  return 0;
}
