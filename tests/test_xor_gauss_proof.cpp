#include "farkas.hpp"
#include "formula_id.hpp"
#include "gf2_dep_check.hpp"
#include "lrup_binary.hpp"
#include "lrup_check.hpp"
#include "xor_gauss.hpp"

#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

int failures = 0;

void expect(bool condition, const std::string& what) {
  if (!condition) {
    std::cerr << "FAIL: " << what << '\n';
    ++failures;
  }
}

void expect_checked_proof(const synsat::CnfFormula& cnf,
                          const synsat::XorGaussProofResult& built,
                          const std::string& what) {
  expect(built.proof_available, what + ": proof available (" + built.failure + ")");
  if (!built.proof_available) return;
  const auto check = synsat::check_lrup_steps(cnf, built.proof, {});
  expect(check.ok && check.refuted,
         what + ": lrup_check steps ok/refuted (" + check.message + ")");
  expect(check.lemmas == built.resolvents, what + ": lemma count matches");
  // Binary roundtrip: the same steps must check in binary LRUP form.
  std::ostringstream binary;
  synsat::write_lrup_binary_steps(binary, cnf.size(), built.proof);
  std::istringstream binary_in(binary.str());
  const auto bcheck = synsat::check_lrup_binary(cnf, binary_in);
  expect(bcheck.ok && bcheck.refuted,
         what + ": binary lrup ok/refuted (" + bcheck.message + ")");
}

// One randxor-style window block: clauses over the three OR pairs
// s1,s2,s3 (each a pair of primitive variables) whose conjunction is
// exactly S1^S2^S3 == rhs (13 clauses for rhs=1, 14 for rhs=0; the same
// encoding shape as the randxor generator's blocks).
void append_window_block(synsat::CnfFormula& cnf, const std::pair<int, int>& s1,
                         const std::pair<int, int>& s2,
                         const std::pair<int, int>& s3, int rhs) {
  const int super[3][2] = {{s1.first, s1.second},
                           {s2.first, s2.second},
                           {s3.first, s3.second}};
  if (rhs == 1) {
    // Forbid S=000 with the full positive clause, and each weight-2
    // pattern with four clauses naming one member of two pairs and the
    // full remaining pair.
    cnf.push_back({super[0][0], super[0][1], super[1][0],
                   super[1][1], super[2][0], super[2][1]});
    for (int j = 0; j < 2; ++j)
      for (int k = 0; k < 2; ++k)
        cnf.push_back({super[0][0], super[0][1], -super[1][j], -super[2][k]});
    for (int i = 0; i < 2; ++i)
      for (int k = 0; k < 2; ++k)
        cnf.push_back({-super[0][i], super[1][0], super[1][1], -super[2][k]});
    for (int i = 0; i < 2; ++i)
      for (int j = 0; j < 2; ++j)
        cnf.push_back({-super[0][i], -super[1][j], super[2][0], super[2][1]});
  } else {
    // Forbid each weight-1 pattern with two clauses naming one member of
    // the 1-pair and the full other pairs, and S=111 with eight clauses
    // naming one member of every pair.
    for (int i = 0; i < 2; ++i)
      cnf.push_back({-super[0][i], super[1][0], super[1][1],
                     super[2][0], super[2][1]});
    for (int j = 0; j < 2; ++j)
      cnf.push_back({super[0][0], super[0][1], -super[1][j],
                     super[2][0], super[2][1]});
    for (int k = 0; k < 2; ++k)
      cnf.push_back({super[0][0], super[0][1], super[1][0],
                     super[1][1], -super[2][k]});
    for (int i = 0; i < 2; ++i)
      for (int j = 0; j < 2; ++j)
        for (int k = 0; k < 2; ++k)
          cnf.push_back({-super[0][i], -super[1][j], -super[2][k]});
  }
}

synsat::LrupCheckResult check_text_proof(const synsat::CnfFormula& cnf,
                                         const std::string& text) {
  std::istringstream input(text);
  return synsat::check_lrup(cnf, input);
}

std::vector<std::string> proof_lines(const std::string& text) {
  std::vector<std::string> lines;
  std::istringstream input(text);
  std::string line;
  while (std::getline(input, line)) lines.push_back(line);
  return lines;
}

std::string join_proof_lines(const std::vector<std::string>& lines) {
  std::string text;
  for (const std::string& line : lines) {
    text += line;
    text += "\n";
  }
  return text;
}

std::vector<std::string> proof_tokens(const std::string& line) {
  std::vector<std::string> tokens;
  std::istringstream input(line);
  std::string token;
  while (input >> token) tokens.push_back(token);
  return tokens;
}

std::string join_tokens(const std::vector<std::string>& tokens) {
  std::string line;
  for (std::size_t i = 0; i < tokens.size(); ++i) {
    if (i != 0) line += " ";
    line += tokens[i];
  }
  return line;
}

// `copies` disjoint copies of the super synthetic below (six OR supers
// A..F over prims 1..12, equations A^B^C=0, A^D^E=0, B^D^F=0, C^E^F=1),
// with fresh prims and auxes per copy and every equation in a single
// gauss step. Each copy's equations cancel to rhs 1, so the combined
// proof refutes iff `copies` is odd. The copies serve both as a valid
// under-cap control (few copies) and as an over-cap input (enough copies
// that the gauss relevant-clause scans exceed the aggregate
// scanned-clause budget: every equation has a distinct prim set, so each
// is a cache miss scanning the whole clause database).
std::pair<synsat::CnfFormula, std::string> make_scaled_super_proof(int copies) {
  synsat::CnfFormula cnf;
  std::string text;
  const int kAuxBase = 1000000;
  for (int copy = 0; copy < copies; ++copy) {
    const int base = copy * 12;
    const std::pair<int, int> pairs[6] = {{base + 1, base + 2}, {base + 3, base + 4},
                                          {base + 5, base + 6}, {base + 7, base + 8},
                                          {base + 9, base + 10}, {base + 11, base + 12}};
    append_window_block(cnf, pairs[0], pairs[1], pairs[2], 0);  // A^B^C=0
    append_window_block(cnf, pairs[0], pairs[3], pairs[4], 0);  // A^D^E=0
    append_window_block(cnf, pairs[1], pairs[3], pairs[5], 0);  // B^D^F=0
    append_window_block(cnf, pairs[2], pairs[4], pairs[5], 1);  // C^E^F=1
    for (int s = 0; s < 6; ++s) {
      text += "define " + std::to_string(kAuxBase + copy * 6 + s + 1) + " or " +
              std::to_string(pairs[s].first) + " " +
              std::to_string(pairs[s].second) + "\n";
    }
  }
  text += "gauss " + std::to_string(copies * 4);
  for (int copy = 0; copy < copies; ++copy) {
    const int aux = kAuxBase + copy * 6;
    const int equations[4][3] = {{1, 2, 3}, {1, 4, 5}, {2, 4, 6}, {3, 5, 6}};
    const int rhs[4] = {0, 0, 0, 1};
    for (int e = 0; e < 4; ++e) {
      text += " " + std::to_string(rhs[e]) + " 3";
      for (int s = 0; s < 3; ++s)
        text += " " + std::to_string(aux + equations[e][s]);
    }
  }
  text += " 0\n";
  return {cnf, text};
}

}  // namespace

int main() {
  using Cnf = synsat::CnfFormula;

  // 0=1 cluster: encodings of x^y=0 and x^y=1 over {1,2} in one varset
  // cluster (empty satisfying set).
  const Cnf zero_cluster{{1, -2}, {-1, 2}, {1, 2}, {-1, -2}};
  {
    const auto gauss = synsat::analyze_xor_gauss(zero_cluster);
    expect(gauss.prim_inconsistent, "0=1 cluster: analyze prim_inconsistent");
    const auto built = synsat::build_xor_gauss_prim_proof(zero_cluster);
    expect(built.prim_inconsistent, "0=1 cluster: builder prim_inconsistent");
    expect_checked_proof(zero_cluster, built, "0=1 cluster");
  }

  // Same cluster plus a tautological input clause {1,-1,2}: it keeps its
  // ordinal in the checker numbering but must not enter the proof database.
  {
    Cnf with_taut = zero_cluster;
    with_taut.push_back({1, -1, 2});
    const auto built = synsat::build_xor_gauss_prim_proof(with_taut);
    expect_checked_proof(with_taut, built, "0=1 cluster with taut input");
  }

  // Codim-2 cluster x=y=z (vars 1,2,3; six width-3 clauses forbidding every
  // non-constant assignment) plus z!=w over {3,4} and y==w over {2,4}: the
  // dependency needs a codim-2 equation, whose width-2 targets are not
  // input clauses and must come from bounded saturation over the cluster.
  // (The coupling goes through fresh var 4 so no single detected cluster
  // already contains the whole contradiction as a 0=1 equation.)
  const Cnf codim2{{1, 2, -3}, {1, -2, 3}, {1, -2, -3},
                   {-1, 2, 3}, {-1, 2, -3}, {-1, -2, 3},
                   {3, 4}, {-3, -4}, {2, -4}, {-2, 4}};
  {
    const auto gauss = synsat::analyze_xor_gauss(codim2);
    expect(gauss.prim_inconsistent, "codim2: analyze prim_inconsistent");
    const auto built = synsat::build_xor_gauss_prim_proof(codim2);
    expect(built.prim_inconsistent, "codim2: builder prim_inconsistent");
    expect(built.dependency_size >= 2, "codim2: nontrivial dependency");
    expect_checked_proof(codim2, built, "codim2 x=y=z with z!=w, y==w");
  }

  // Cap path: with a zero resolvent budget the same codim-2 instance must
  // report the proof unavailable (the fallback signal), not a bad proof.
  {
    synsat::XorGaussProofOptions capped;
    capped.max_resolvents = 0;
    const auto built = synsat::build_xor_gauss_prim_proof(codim2, capped);
    expect(!built.proof_available, "codim2 capped: proof unavailable");
    expect(!built.failure.empty(), "codim2 capped: failure reason recorded");
  }

  // Deadline path (gf2proof): an already-past builder deadline aborts
  // deterministically with no proof (never a partial/bad proof), while a
  // generous future deadline leaves the build unchanged.
  {
    synsat::XorGaussProofOptions past;
    past.deadline = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    const auto built = synsat::build_xor_gauss_prim_proof(codim2, past);
    expect(!built.proof_available, "codim2 past-deadline: proof unavailable");
    expect(built.deadline_exceeded, "codim2 past-deadline: deadline_exceeded");
    expect(built.failure == "deadline exceeded",
           "codim2 past-deadline: failure reason");
    expect(built.resolvents == 0, "codim2 past-deadline: no partial proof");
  }
  {
    synsat::XorGaussProofOptions generous;
    generous.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    const auto built = synsat::build_xor_gauss_prim_proof(codim2, generous);
    expect_checked_proof(codim2, built, "codim2 generous-deadline");
    expect(!built.deadline_exceeded, "codim2 generous-deadline: not exceeded");
  }

  // Consistent prim system (x=y=z alone): no proof attempted, and the
  // builder reports a consistent system rather than a cap failure.
  {
    const Cnf consistent(codim2.begin(), codim2.begin() + 6);
    const auto gauss = synsat::analyze_xor_gauss(consistent);
    expect(!gauss.inconsistent, "consistent: analyze not inconsistent");
    const auto built = synsat::build_xor_gauss_prim_proof(consistent);
    expect(!built.proof_available, "consistent: no proof available");
    expect(!built.prim_inconsistent, "consistent: builder prim consistent");
  }

  // Super-affine DEFINE+GAUSS synthetic (wave 26): four window blocks over
  // six OR pairs A..F with equations A^B^C=0, A^D^E=0, B^D^F=0, C^E^F=1.
  // Every super occurs twice, so the four equations XOR to 0=1: a
  // super-only refutation in the randxor style (small scale).
  Cnf super_sys;
  append_window_block(super_sys, {1, 2}, {3, 4}, {5, 6}, 0);
  append_window_block(super_sys, {1, 2}, {7, 8}, {9, 10}, 0);
  append_window_block(super_sys, {3, 4}, {7, 8}, {11, 12}, 0);
  append_window_block(super_sys, {5, 6}, {9, 10}, {11, 12}, 1);
  {
    const auto gauss = synsat::analyze_xor_gauss(super_sys);
    expect(gauss.blocks == 4, "super synthetic: four window blocks detected");
    expect(gauss.inconsistent, "super synthetic: analyze inconsistent");
    expect(!gauss.prim_inconsistent, "super synthetic: super-only (no prim refutation)");
    const auto built = synsat::build_xor_gauss_super_proof(super_sys);
    expect(built.proof_available, "super synthetic: proof available (" + built.failure + ")");
    expect(built.super_inconsistent, "super synthetic: builder super_inconsistent");
    expect(built.dependency_size == 4, "super synthetic: dependency covers all equations");
    expect(built.supers == 6, "super synthetic: one define per super in D");
    if (built.proof_available) {
      const auto check = check_text_proof(super_sys, built.text);
      expect(check.ok && check.refuted,
             "super synthetic: text check_lrup ok/refuted (" + check.message + ")");

      const std::vector<std::string> lines = proof_lines(built.text);
      std::size_t gauss_line = lines.size();
      std::size_t first_define = lines.size();
      for (std::size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].rfind("gauss ", 0) == 0) gauss_line = i;
        if (lines[i].rfind("define ", 0) == 0 && first_define == lines.size())
          first_define = i;
      }
      expect(gauss_line < lines.size() && first_define < lines.size(),
             "super synthetic: cert has define and gauss lines");

      // Mutant: flipped rhs of the first gauss equation.
      if (gauss_line < lines.size()) {
        std::vector<std::string> mutant = lines;
        std::vector<std::string> tokens = proof_tokens(mutant[gauss_line]);
        tokens[2] = tokens[2] == "0" ? "1" : "0";
        mutant[gauss_line] = join_tokens(tokens);
        const auto mut = check_text_proof(super_sys, join_proof_lines(mutant));
        expect(!mut.ok, "super mutant flipped rhs: rejected");
      }
      // Mutant: wrong define pair (second operand replaced by another CNF var).
      if (first_define < lines.size()) {
        std::vector<std::string> mutant = lines;
        std::vector<std::string> tokens = proof_tokens(mutant[first_define]);
        tokens[4] = "12";
        mutant[first_define] = join_tokens(tokens);
        const auto mut = check_text_proof(super_sys, join_proof_lines(mutant));
        expect(!mut.ok, "super mutant wrong define pair: rejected");
      }
      // Mutant: duplicate define (aux reuse).
      if (first_define < lines.size()) {
        std::vector<std::string> mutant = lines;
        mutant.insert(mutant.begin() + static_cast<std::ptrdiff_t>(first_define),
                      lines[first_define]);
        const auto mut = check_text_proof(super_sys, join_proof_lines(mutant));
        expect(!mut.ok, "super mutant duplicate define: rejected");
      }
      // Mutant: gauss line dropped (defines alone must not refute).
      if (gauss_line < lines.size()) {
        std::vector<std::string> mutant = lines;
        mutant.erase(mutant.begin() + static_cast<std::ptrdiff_t>(gauss_line));
        const auto mut = check_text_proof(super_sys, join_proof_lines(mutant));
        expect(!mut.refuted, "super mutant missing gauss: not refuted");
      }
      // read_lrup_steps cannot express define/gauss: must fail closed.
      bool threw = false;
      try {
        std::istringstream input(built.text);
        (void)synsat::read_lrup_steps(input, super_sys.size());
      } catch (const std::exception&) {
        threw = true;
      }
      expect(threw, "super synthetic: read_lrup_steps rejects define/gauss");
    }
  }

  // Aggregate-cap visibility (R11 first half): the scaled super proof
  // below is valid (odd copy count, checked as the control), but at 271
  // copies the single gauss step's relevant-clause collection scans the
  // whole database once per distinct prim set (73 database slots per
  // copy, 4 cache misses per copy), passing the 20M scanned-clause
  // aggregate budget before the step completes. The rejection must name
  // that cap (message + cap_exceeded/cap_name), not read as an invalid
  // proof; a flipped-rhs mutant of the valid control must still be an
  // invalid-proof rejection with no cap diagnostic.
  {
    const auto control = make_scaled_super_proof(3);
    const auto control_check = check_text_proof(control.first, control.second);
    expect(control_check.ok && control_check.refuted && !control_check.cap_exceeded &&
               control_check.cap_name.empty(),
           "scaled super control (3 copies): valid proof checks (" +
               control_check.message + ")");

    std::vector<std::string> mutant = proof_lines(control.second);
    std::vector<std::string> tokens = proof_tokens(mutant.back());
    tokens[2] = tokens[2] == "0" ? "1" : "0";  // first gauss equation rhs
    mutant.back() = join_tokens(tokens);
    const auto mutant_check =
        check_text_proof(control.first, join_proof_lines(mutant));
    expect(!mutant_check.ok && !mutant_check.refuted &&
               !mutant_check.cap_exceeded && mutant_check.cap_name.empty() &&
               mutant_check.message.find("not implied") != std::string::npos,
           "scaled super mutant flipped rhs: invalid-proof rejection, no cap "
           "diagnostic (" +
               mutant_check.message + ")");

    constexpr int kOverCapCopies = 271;
    const auto over_cap = make_scaled_super_proof(kOverCapCopies);
    const auto over_cap_check = check_text_proof(over_cap.first, over_cap.second);
    expect(!over_cap_check.ok && !over_cap_check.refuted,
           "scaled super over-cap: fail-closed (not ok/refuted)");
    expect(over_cap_check.cap_exceeded &&
               over_cap_check.cap_name == "gauss aggregate scanned clauses",
           "scaled super over-cap: cap_exceeded names the scanned-clause cap");
    expect(over_cap_check.message.find(
               "gauss aggregate scanned-clause budget exceeded") !=
               std::string::npos &&
               over_cap_check.message.find(std::to_string(
                   synsat::kMaxGaussAggregateScannedClauses)) != std::string::npos,
           "scaled super over-cap: message names cap and limit (" +
               over_cap_check.message + ")");
    expect(over_cap_check.failed_line ==
               static_cast<std::size_t>(kOverCapCopies * 6 + 1),
           "scaled super over-cap: failure reported on the gauss line");
  }

  // Consistent window system (one block alone): no proof, no inconsistency.
  {
    Cnf one_block;
    append_window_block(one_block, {1, 2}, {3, 4}, {5, 6}, 0);
    const auto built = synsat::build_xor_gauss_super_proof(one_block);
    expect(!built.proof_available, "super consistent: no proof available");
    expect(!built.super_inconsistent, "super consistent: builder super consistent");
  }

  // Cap path: with a zero provenance-work budget the super builder must
  // report the proof unavailable (not a bad proof) while still reporting
  // the window system inconsistent.
  {
    synsat::XorGaussProofOptions capped;
    capped.max_provenance_work = 0;
    const auto built = synsat::build_xor_gauss_super_proof(super_sys, capped);
    expect(!built.proof_available, "super capped: proof unavailable");
    expect(built.super_inconsistent, "super capped: still super_inconsistent");
    expect(!built.failure.empty(), "super capped: failure reason recorded");
    expect(built.text.empty(), "super capped: no text emitted");
  }

  // Deadline path (gf2proof): past deadline aborts with no text; a
  // generous future deadline leaves the build unchanged.
  {
    synsat::XorGaussProofOptions past;
    past.deadline = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    const auto built = synsat::build_xor_gauss_super_proof(super_sys, past);
    expect(!built.proof_available, "super past-deadline: proof unavailable");
    expect(built.deadline_exceeded, "super past-deadline: deadline_exceeded");
    expect(built.failure == "deadline exceeded",
           "super past-deadline: failure reason");
    expect(built.text.empty(), "super past-deadline: no text emitted");
  }
  {
    synsat::XorGaussProofOptions generous;
    generous.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    const auto built = synsat::build_xor_gauss_super_proof(super_sys, generous);
    expect(built.proof_available, "super generous-deadline: proof available");
    expect(!built.deadline_exceeded, "super generous-deadline: not exceeded");
  }

  // XOR/AND/OR define semantics in gauss evaluation (the emitter only
  // produces OR defines, so exercise the other operators directly):
  // pairwise blocks X^Y=1, X^Z=0, Y^Z=0 for X=xor(1,2), Y=and(3,4),
  // Z=or(5,6), encoded as the width-4 clauses forbidding every prim
  // assignment whose feature parity differs. The three equations XOR to
  // 0=1 (each aux twice, rhs sum 1).
  {
    Cnf cnf;
    const auto feature = [](int op, bool a, bool b) {
      return op == 0 ? (a != b) : (op == 1 ? (a && b) : (a || b));
    };
    const auto add_pair_block = [&](int v1, int v2, int op1, int v3, int v4,
                                    int op2, int rhs) {
      for (int mask = 0; mask < 16; ++mask) {
        const bool val[4] = {(mask & 1) != 0, (mask & 2) != 0,
                             (mask & 4) != 0, (mask & 8) != 0};
        const int parity = (feature(op1, val[0], val[1]) ? 1 : 0) ^
                           (feature(op2, val[2], val[3]) ? 1 : 0);
        if (parity == rhs) continue;
        const int vars[4] = {v1, v2, v3, v4};
        Cnf::value_type clause;
        for (int i = 0; i < 4; ++i) clause.push_back(val[i] ? -vars[i] : vars[i]);
        cnf.push_back(std::move(clause));
      }
    };
    add_pair_block(1, 2, 0, 3, 4, 1, 1);  // xor(1,2) ^ and(3,4) = 1
    add_pair_block(1, 2, 0, 5, 6, 2, 0);  // xor(1,2) ^ or(5,6) = 0
    add_pair_block(3, 4, 1, 5, 6, 2, 0);  // and(3,4) ^ or(5,6) = 0
    const std::string text =
        "define 7 xor 1 2\n"
        "define 8 and 3 4\n"
        "define 9 or 5 6\n"
        "gauss 3 1 2 7 8 0 2 7 9 0 2 8 9 0\n";
    const auto check = check_text_proof(cnf, text);
    expect(check.ok && check.refuted,
           "xor/and/or gauss: ok/refuted (" + check.message + ")");
  }

  // XOR define clause encoding pinned through numeric LRUP hints: the
  // definitional clauses sit in the database (ids 4..7 after the three CNF
  // clauses) and are hintable in ordinary steps; gauss relevance excludes
  // them, so only this path verifies the encoding clauses themselves.
  // CNF units {1},{-2} force xor(1,2)=1; step 8 derives {3} via clause 5
  // {3,-1,2} (all false under ~3, 1, ~2), step 9 derives the empty clause
  // from {3} and the CNF units plus {-1,2}. With the XNOR clause set the
  // hinted clause would be satisfied instead of conflicting, and step 8
  // would be rejected.
  {
    const Cnf cnf{{1}, {-2}, {-1, 2}};
    const std::string text =
        "define 3 xor 1 2\n"
        "8 3 0 1 2 5 0\n"
        "9 0 8 1 2 3 0\n";
    const auto check = check_text_proof(cnf, text);
    expect(check.ok && check.refuted,
           "xor define encoding: hinted derivation refutes (" + check.message + ")");
  }

  // GF(2) Tier-C producer (integration prototype): prim pass. Three
  // disjoint exact parity groups x^y=1, x^z=1, y^z=1 XOR to 0=1; each
  // equation's cited clauses are its own group's two clauses.
  {
    const Cnf tri{{1, 2}, {-1, -2}, {1, 3}, {-1, -3}, {2, 3}, {-2, -3}};
    const auto built = synsat::build_gf2_tierc_certificate(tri);
    expect(built.available, "tierc prim: available (" + built.failure + ")");
    expect(built.prim_inconsistent && !built.super_inconsistent,
           "tierc prim: split inconsistency fields");
    expect(built.system == "prim", "tierc prim: system prim");
    expect(built.dependency_size == 3, "tierc prim: dependency covers all eqs");
    expect(built.work > 0 &&
               built.work == built.d_used + built.w_elim + built.w_exh,
           "tierc prim: checker W accounting");
    if (built.available) {
      const auto chk = synsat::check_gf2_dep(tri, built.text);
      expect(chk.ok && chk.refuted,
             "tierc prim: emitted text passes check_gf2_dep (" + chk.reason + ")");
      // Tamper: corrupt one cited clause id -> checker reject; the trust
      // predicate then cannot back a proof-backed tier (verdict fallback).
      std::string tampered = built.text;
      const std::size_t at = tampered.find("cite ");
      expect(at != std::string::npos, "tierc prim tamper: cert carries cites");
      if (at != std::string::npos) {
        const std::size_t dpos = at + 5;
        tampered[dpos] = tampered[dpos] == '0' ? '2' : '0';
      }
      const auto bad = synsat::check_gf2_dep(tri, tampered);
      expect(!bad.ok && !bad.refuted,
             "tierc prim tamper: corrupted cited id rejected");
    }
    expect(!synsat::gf2_backs_proof_backed_tier(false, "id", "id"),
           "tierc predicate: unverified never backs tier");
    expect(!synsat::gf2_backs_proof_backed_tier(true, "id", "other"),
           "tierc predicate: wrong formula id never backs tier");
    expect(synsat::gf2_backs_proof_backed_tier(true, "id", "id"),
           "tierc predicate: PASS + matching id backs tier");
    expect(!synsat::gf2_backs_proof_backed_tier(true, "", ""),
           "tierc predicate: empty id never backs tier");
  }

  // Tier-C super pass on the randxor-style synthetic above (prim system
  // consistent there, so the window system is the certified one).
  {
    const auto built = synsat::build_gf2_tierc_certificate(super_sys);
    expect(built.available, "tierc super: available (" + built.failure + ")");
    expect(built.super_inconsistent && !built.prim_inconsistent,
           "tierc super: split inconsistency fields");
    expect(built.system == "super" && built.dependency_size == 4,
           "tierc super: system/dependency");
    expect(built.w_exh > 0, "tierc super: exhaustive work charged");
    if (built.available) {
      const auto chk = synsat::check_gf2_dep(super_sys, built.text);
      expect(chk.ok && chk.refuted,
             "tierc super: emitted text passes check_gf2_dep (" + chk.reason + ")");
      std::string tampered = built.text;
      const std::size_t at = tampered.find("cite ");
      expect(at != std::string::npos, "tierc super tamper: cert carries cites");
      if (at != std::string::npos) {
        const std::size_t dpos = at + 5;
        tampered[dpos] = tampered[dpos] == '0' ? '2' : '0';
      }
      const auto bad = synsat::check_gf2_dep(super_sys, tampered);
      expect(!bad.ok && !bad.refuted,
             "tierc super tamper: corrupted cited id rejected");
    }
  }

  // Tier-C consistent control (SAT-side anomaly guard): a consistent
  // prim system emits no certificate and no failure.
  {
    const Cnf consistent(codim2.begin(), codim2.begin() + 6);
    const auto built = synsat::build_gf2_tierc_certificate(consistent);
    expect(!built.available, "tierc consistent: no certificate");
    expect(!built.prim_inconsistent && !built.super_inconsistent,
           "tierc consistent: both split fields consistent");
    expect(built.failure.empty() && built.text.empty(),
           "tierc consistent: silent abstention");
  }

  // Tier-C abstentions stay honest (split field set, no certificate):
  // the 0=1 cluster equation has empty support (unsupported shape), and
  // the codim2 dependency equations have no exact cited encoding among
  // the input clauses (the LRUP builder's saturation route is not
  // Tier-C's; Tier-C abstains where it cannot cite exactly).
  {
    const auto built = synsat::build_gf2_tierc_certificate(zero_cluster);
    expect(!built.available && built.prim_inconsistent,
           "tierc zero-cluster: abstains, prim_inconsistent set");
    expect(built.failure == "tierc_prim_eq_unsupported" && built.text.empty(),
           "tierc zero-cluster: unsupported-shape abstain reason");
  }
  {
    const auto built = synsat::build_gf2_tierc_certificate(codim2);
    expect(!built.available && built.prim_inconsistent,
           "tierc codim2: abstains, prim_inconsistent set");
    expect(!built.failure.empty() && built.text.empty(),
           "tierc codim2: abstain reason recorded, no text");
  }
  {
    synsat::XorGaussProofOptions capped;
    capped.max_provenance_work = 0;
    const Cnf tri{{1, 2}, {-1, -2}, {1, 3}, {-1, -3}, {2, 3}, {-2, -3}};
    const auto built = synsat::build_gf2_tierc_certificate(tri, capped);
    expect(!built.available && built.prim_inconsistent,
           "tierc capped: abstains, prim_inconsistent set");
    expect(built.failure == "tierc_cap_work_elim",
           "tierc capped: work-cap abstain reason");
  }

  // Step-1 competitive retain (sequential competitive_search path: no
  // cascade/sharing, so the detector stages run synchronously on the
  // calling thread and the winner is deterministic -- unlike the race,
  // where a CDCL lane win can cancel the builder via the stop token).
  {
    const auto no_configure = [](synsat::Solver&) {};
    using Mode = synsat::CompetitiveSearchOptions::Gf2ProofMode;
    // Prim builder retain, text and binary modes (same retained log).
    for (const Mode mode : {Mode::kLrupText, Mode::kLrupBinary}) {
      synsat::CompetitiveSearchOptions options;
      options.xor_gauss = true;
      options.gf2_proof_mode = mode;
      const auto result =
          synsat::competitive_search(codim2, 4, options, no_configure);
      expect(result.status == synsat::Result::Unsat &&
                 result.gf2_proof_retained && result.gf2_proof_kind == "prim" &&
                 result.gf2_proof_inputs == codim2.size(),
             "competitive GF2 prim retain (text/binary mode)");
      if (result.gf2_proof_retained) {
        const auto check =
            synsat::check_lrup_steps(codim2, result.gf2_proof_log, {});
        expect(check.ok && check.refuted,
               "competitive GF2 prim retained log checks (" + check.message +
                   ")");
        std::ostringstream binary;
        synsat::write_lrup_binary_steps(binary, codim2.size(),
                                        result.gf2_proof_log);
        std::istringstream binary_in(binary.str());
        const auto bcheck = synsat::check_lrup_binary(codim2, binary_in);
        expect(bcheck.ok && bcheck.refuted,
               "competitive GF2 prim retained log binary-checks (" +
                   bcheck.message + ")");
      }
    }
    // Super builder retain, text mode: DEFINE+GAUSS text retained.
    {
      synsat::CompetitiveSearchOptions options;
      options.xor_gauss = true;
      options.gf2_proof_mode = Mode::kLrupText;
      const auto result =
          synsat::competitive_search(super_sys, 12, options, no_configure);
      expect(result.status == synsat::Result::Unsat &&
                 result.gf2_proof_retained && result.gf2_proof_kind == "super" &&
                 !result.gf2_super_text.empty(),
             "competitive GF2 super retain (text mode)");
      if (result.gf2_proof_retained) {
        const auto check = check_text_proof(super_sys, result.gf2_super_text);
        expect(check.ok && check.refuted,
               "competitive GF2 super retained text checks (" + check.message +
                   ")");
      }
    }
    // Super builder in binary mode abstains (binary cannot express
    // DEFINE+GAUSS): the sequential fallback still solves UNSAT, but no
    // retained GF(2) proof is claimed.
    {
      synsat::CompetitiveSearchOptions options;
      options.xor_gauss = true;
      options.gf2_proof_mode = Mode::kLrupBinary;
      const auto result =
          synsat::competitive_search(super_sys, 12, options, no_configure);
      expect(result.status == synsat::Result::Unsat &&
                 !result.gf2_proof_retained,
             "competitive GF2 super binary mode abstains");
    }
    // No proof mode under a proof-backed run: the specialist stays
    // fenced (today's behavior) and no builder proof is claimed.
    {
      synsat::CompetitiveSearchOptions options;
      options.xor_gauss = true;
      options.proof_requested = true;
      const auto result =
          synsat::competitive_search(super_sys, 12, options, no_configure);
      expect(result.status == synsat::Result::Unsat &&
                 !result.gf2_proof_retained,
             "competitive GF2 fenced under proof_requested (mode none)");
    }
    // Farkas cert-text retain on PHP(3,2): retained text re-parses and
    // re-checks bound to the race CNF id; without the retain option the
    // win is still verified but carries no text.
    {
      Cnf php32;
      for (int p = 0; p < 3; ++p) php32.push_back({p * 2 + 1, p * 2 + 2});
      for (int h = 0; h < 2; ++h)
        for (int a = 0; a < 3; ++a)
          for (int b = a + 1; b < 3; ++b)
            php32.push_back({-(a * 2 + h + 1), -(b * 2 + h + 1)});
      const std::string php_id = synsat::formula_id_hex(6, php32);
      synsat::CompetitiveSearchOptions options;
      options.farkas_lane = true;
      options.farkas_formula_id_original = php_id;
      options.farkas_retain_cert_text = true;
      const auto result =
          synsat::competitive_search(php32, 6, options, no_configure);
      expect(result.status == synsat::Result::Unsat && result.farkas_verified &&
                 result.farkas_cert_format == "farkas-v1" &&
                 !result.farkas_cert_text.empty(),
             "competitive Farkas cert retain (php32)");
      if (!result.farkas_cert_text.empty()) {
        std::istringstream cert_in(result.farkas_cert_text);
        const auto check = synsat::check_farkas(php32, cert_in, php_id);
        expect(check.ok && check.refuted,
               "competitive Farkas retained text re-checks bound (" +
                   check.message + ")");
      }
      options.farkas_retain_cert_text = false;
      const auto plain =
          synsat::competitive_search(php32, 6, options, no_configure);
      expect(plain.status == synsat::Result::Unsat && plain.farkas_verified &&
                 plain.farkas_cert_text.empty(),
             "competitive Farkas win without retain carries no text");
    }
  }

  if (failures != 0) {
    std::cerr << failures << " xor-gauss proof expectation(s) failed\n";
    return 1;
  }
  std::cout << "test_xor_gauss_proof: all expectations passed\n";
  return 0;
}
