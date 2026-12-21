#include "competitive_search.hpp"
#include "cube_certificate.hpp"
#include "drup_check.hpp"
#include "lrup_check.hpp"
#include "synsat.hpp"
#include "synthesis.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <random>
#include <sstream>
#include <stdexcept>
#include <vector>

using synsat::InitialPolarity;
using synsat::InitialVariableOrder;
using synsat::Result;
using synsat::Solver;

static void require(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

static bool same_set(std::vector<int> left, std::vector<int> right) {
  std::sort(left.begin(), left.end());
  std::sort(right.begin(), right.end());
  return left == right;
}

// Mode-switching lifecycle (set_mode_switching +
// set_first_mode_phase_conflicts, Stats::mode_switches). PHP(8,7) is
// UNSAT and, with mode switching on, takes ~6.8k conflicts (default
// 1000-conflict first phase: 2 switches), far past the default first
// phase while still solving in well under a second. The bounded runs
// make the mechanism assertions trajectory-robust rather than
// dependent on the exact total conflict count:
//  - tiny first phase (1 conflict): the switch condition is checked
//    at focused-mode restarts, which fire every few conflicts on
//    PHP, so at least one switch occurs well inside a 5000-conflict
//    budget;
//  - huge first phase (10^6 conflicts) under the same 5000-conflict
//    budget: the switch condition (conflicts since phase start >=
//    10^6) is unreachable whatever the trajectory, so exactly zero
//    switches occur and the run stops Unknown at the budget (the
//    unbounded huge-phase solve needs ~7.3k conflicts > budget).
static void mode_switching_lifecycle() {
  const auto make_php = [](int pigeons, int holes) {
    const auto var = [&](int pigeon, int hole) {
      return pigeon * holes + hole + 1;
    };
    std::vector<std::vector<int>> cnf;
    for (int p = 0; p < pigeons; ++p) {
      std::vector<int> clause;
      for (int h = 0; h < holes; ++h) clause.push_back(var(p, h));
      cnf.push_back(clause);
    }
    for (int h = 0; h < holes; ++h)
      for (int p = 0; p < pigeons; ++p)
        for (int q = p + 1; q < pigeons; ++q)
          cnf.push_back({-var(p, h), -var(q, h)});
    return cnf;
  };
  const auto php87 = make_php(8, 7);

  std::uint64_t tiny_switches = 0;
  {
    Solver solver;
    solver.set_mode_switching(true);  // library default first phase: 1000
    for (const auto& clause : php87) solver.add_clause(clause);
    require(solver.solve() == Result::Unsat, "PHP(8,7) must be UNSAT");
    const auto stats = solver.stats();
    require(stats.conflicts > 1000,
            "PHP(8,7) mode run must pass the default first phase");
    require(stats.mode_switches >= 1,
            "default first phase must switch modes on PHP(8,7)");
    require(stats.focused_vmtf_conflicts ==
                stats.conflicts - stats.stable_conflicts - 1 ||
            stats.focused_vmtf_conflicts ==
                stats.conflicts - stats.stable_conflicts,
            "library-default VMTF variant must cover every focused conflict");
  }
  {
    // VSIDS-focused variant (the CLI default): no focused conflict is VMTF.
    Solver solver;
    solver.set_mode_variant(false, false);
    solver.set_mode_switching(true);
    for (const auto& clause : php87) solver.add_clause(clause);
    require(solver.solve() == Result::Unsat, "PHP(8,7) VSIDS run must be UNSAT");
    require(solver.stats().focused_vmtf_conflicts == 0 &&
                solver.stats().mode_switches >= 1,
            "VSIDS variant must not count VMTF conflicts across switches");
  }
  {
    // VMTF-focused variant: every focused (non-stable) conflict is searched
    // with the VMTF queue, across mode switches. This is the invariant the
    // competitive VMTF lanes broke when they set the heuristic without the
    // variant (vmtf_ is recomputed from the variant at each switch).
    Solver solver;
    solver.set_mode_variant(true, false);
    solver.set_mode_switching(true);
    for (const auto& clause : php87) solver.add_clause(clause);
    require(solver.solve() == Result::Unsat, "PHP(8,7) VMTF run must be UNSAT");
    const auto stats = solver.stats();
    require(stats.mode_switches >= 1,
            "VMTF variant run must switch modes on PHP(8,7)");
    require(stats.focused_vmtf_conflicts > 0 &&
                stats.conflicts - stats.stable_conflicts -
                        stats.focused_vmtf_conflicts <=
                    1,
            "VMTF variant must cover every focused conflict after switches");
  }
  {
    Solver solver;
    solver.set_first_mode_phase_conflicts(1);
    solver.set_mode_switching(true);
    solver.set_limits(5000, 0);
    for (const auto& clause : php87) solver.add_clause(clause);
    (void)solver.solve();  // Unsat within budget, or Unknown at the cap
    tiny_switches = solver.stats().mode_switches;
    require(tiny_switches >= 1,
            "1-conflict first phase must switch almost immediately");
  }
  {
    Solver solver;
    solver.set_first_mode_phase_conflicts(1000000);
    solver.set_mode_switching(true);
    solver.set_limits(5000, 0);
    for (const auto& clause : php87) solver.add_clause(clause);
    require(solver.solve() == Result::Unknown,
            "huge first phase must still be running at the 5000 budget");
    const auto stats = solver.stats();
    require(stats.mode_switches == 0,
            "10^6-conflict first phase cannot switch within 5000 conflicts");
    require(stats.conflicts == 5000,
            "bounded run must stop exactly at the conflict budget");
  }
  require(tiny_switches > 0,
          "tiny first phase switches strictly earlier than huge phase");
}

static void progress_callback_lifecycle() {
  const auto make_php = [](int pigeons, int holes) {
    const auto var = [&](int pigeon, int hole) {
      return pigeon * holes + hole + 1;
    };
    std::vector<std::vector<int>> cnf;
    for (int p = 0; p < pigeons; ++p) {
      std::vector<int> clause;
      for (int h = 0; h < holes; ++h) clause.push_back(var(p, h));
      cnf.push_back(std::move(clause));
    }
    for (int h = 0; h < holes; ++h)
      for (int p = 0; p < pigeons; ++p)
        for (int q = p + 1; q < pigeons; ++q)
          cnf.push_back({-var(p, h), -var(q, h)});
    return cnf;
  };
  const auto php87 = make_php(8, 7);
  Solver baseline;
  baseline.set_mode_switching(true);
  for (const auto& clause : php87) baseline.add_clause(clause);
  const Result baseline_result = baseline.solve();
  const auto baseline_conflicts = baseline.stats().conflicts;

  Solver observed;
  std::uint64_t callback_calls = 0;
  bool saw_conflict_snapshot = false;
  observed.set_mode_switching(true);
  observed.set_progress_callback([&](const synsat::Stats& stats) {
    ++callback_calls;
    saw_conflict_snapshot = saw_conflict_snapshot || stats.conflicts >= 4096;
    // Re-entry must be rejected and swallowed at the callback boundary,
    // without changing the outer solve or leaving the guard stuck.
    (void)observed.solve();
  });
  for (const auto& clause : php87) observed.add_clause(clause);
  require(observed.solve() == baseline_result && baseline_result == Result::Unsat,
          "progress callback changed the PHP(8,7) verdict");
  require(observed.stats().conflicts == baseline_conflicts,
          "progress callback changed the PHP(8,7) search trajectory");
  require(callback_calls > 0 && saw_conflict_snapshot,
          "progress callback did not receive a conflict snapshot");
  require(observed.solve() == Result::Unsat,
          "progress callback re-entry guard remained set after solve");
}

// Kissat binary-DRUP transcoder (kissat-proof-lane): hand-encoded
// zigzag-varint records must decode to the exact text DRUP lines, the
// transcoded text must refute the CNF under check_drup, and malformed
// inputs (truncated varint, aux variable) must fail cleanly. Encoding
// reference (kissatlane report section 2): 'a'/'d' + zigzag literals
// (v>0 -> 2v, v<0 -> -2v+1) + 0x00. Records below: add (1), delete
// (1), add (-2), add (2), add (-1), add () -- a RUP refutation of
// (1 2)(-1)(-2) (the deletion targets no live stored copy and is a
// checker no-op, exercising 'd' framing only).
static void kissat_binary_proof_transcoder() {
  const auto dir = std::filesystem::temp_directory_path() / "synsat-kproof-test";
  std::filesystem::create_directories(dir);
  const auto write_bin = [&](const char* name, const std::vector<std::uint8_t>& bytes) {
    const auto path = (dir / name).string();
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    require(static_cast<bool>(out), "cannot write test binary proof");
    for (const std::uint8_t byte : bytes) out.put(static_cast<char>(byte));
    out.close();
    require(static_cast<bool>(out), "cannot finish test binary proof");
    return path;
  };
  const std::string bin = write_bin("proof.bin",
                                    {0x61, 0x02, 0x00,        // a 1 0
                                     0x64, 0x02, 0x00,        // d 1 0
                                     0x61, 0x05, 0x00,        // a -2 0
                                     0x61, 0x04, 0x00,        // a 2 0
                                     0x61, 0x03, 0x00,        // a -1 0
                                     0x61, 0x00});            // a 0
  const std::string text = (dir / "proof.txt").string();
  const auto transcoded = synsat::transcode_kissat_binary_proof(bin, text, 2);
  require(transcoded.ok, "kissat binary proof transcode failed");
  require(transcoded.records == 6 && transcoded.literals == 5,
          "kissat binary proof transcode counts wrong");
  std::ifstream in(text, std::ios::binary);
  require(static_cast<bool>(in), "cannot reopen transcoded proof");
  const std::string body{std::istreambuf_iterator<char>(in),
                         std::istreambuf_iterator<char>()};
  require(body == "1 0\nd 1 0\n-2 0\n2 0\n-1 0\n0\n",
          "transcoded text DRUP differs from the expected lines");
  const std::vector<std::vector<int>> cnf{{1, 2}, {-1}, {-2}};
  const auto checked = synsat::check_drup(cnf, body);
  require(checked.ok && checked.refuted,
          "transcoded proof does not refute its CNF under check_drup");
  // Multi-byte varint + larger literal: zigzag(300)=600 -> 0xD8 0x04.
  const std::string wide_bin = write_bin("wide.bin", {0x61, 0xd8, 0x04, 0x00, 0x61, 0x00});
  const auto wide = synsat::transcode_kissat_binary_proof(
      wide_bin, (dir / "wide.txt").string(), 300);
  require(wide.ok && wide.records == 2 && wide.literals == 1,
          "multi-byte varint transcode failed");
  // Failures: truncated varint (continuation then EOF), bad opcode,
  // and an aux variable beyond the CNF range (zigzag(99)=198).
  require(!synsat::transcode_kissat_binary_proof(
               write_bin("trunc.bin", {0x61, 0x80}), (dir / "t.txt").string(), 2)
               .ok,
          "truncated varint must fail transcoding");
  require(!synsat::transcode_kissat_binary_proof(
               write_bin("opcode.bin", {0x62, 0x02, 0x00}), (dir / "o.txt").string(), 2)
               .ok,
          "bad opcode must fail transcoding");
  require(!synsat::transcode_kissat_binary_proof(
               write_bin("aux.bin", {0x61, 0xc6, 0x01, 0x00}), (dir / "a.txt").string(), 2)
               .ok,
          "aux-variable literal must fail transcoding");
  std::error_code ignored;
  std::filesystem::remove_all(dir, ignored);
}

int main() try {
  mode_switching_lifecycle();
  progress_callback_lifecycle();
  kissat_binary_proof_transcoder();
  {
    const std::vector<std::uint8_t> conjunction{0, 0, 0, 1};
    const std::vector<std::uint8_t> parity{0, 1, 1, 0};
    const std::vector<std::uint8_t> care(4, 1);
    synsat::AigOptions options;
    options.monotone = true;
    const auto rejected = [&](const auto& truth) {
      try {
        (void)synsat::solve_aig_minimum_budget(2, truth, care, 1, options);
        return false;
      } catch (const std::invalid_argument&) {
        return true;
      }
    };
    require(rejected(parity), "direct monotone budget search accepted an invalid target");
    options.recursive_gate_elimination = true;
    require(rejected(conjunction), "direct budget search bypassed monotone option guards");
    options.monotone = false;
    options.produce_proof = true;
    options.signed_symmetry_order = 1;
    require(rejected(conjunction), "direct budget search bypassed certified symmetry scope");
    // Signed-reconvergence no-reapplication is also outside the symvar proof
    // scope (it was missing from the scope list, in both the search and the
    // CLI): forced symmetry order in proof mode must be refused.
    options.recursive_gate_elimination = false;
    options.signed_reconvergence_no_reapplication = true;
    require(rejected(conjunction),
            "signed reconvergence bypassed certified symmetry scope");
    require(!synsat::symmetry_options_proved_compatible(options),
            "signed reconvergence reported inside the symvar proof scope");
    options.signed_reconvergence_no_reapplication = false;
    require(synsat::symmetry_options_proved_compatible(options),
            "default options reported outside the symvar proof scope");
  }
  {
    Solver solver;
    solver.set_variable_active(1, false);
    solver.set_variable_active(2, false);
    solver.add_clause({1, 2});
    solver.set_variable_active(1, false);
    solver.set_variable_active(2, false);
    require(solver.solve() == Result::Sat &&
                (solver.model()[0] > 0 || solver.model()[1] > 0),
            "solver omitted branching on variables needed for a valid model");
    solver.add_clause({1, -2});
    solver.add_clause({-1, 2});
    solver.add_clause({-1, -2});
    require(solver.solve() == Result::Unsat,
            "referenced variables must remain eligible for branching");
  }
  {
    Solver solver;
    solver.enable_lrup();
    bool rejected = false;
    try {
      solver.add_clause({5, std::numeric_limits<int>::min()});
    } catch (const std::invalid_argument&) {
      rejected = true;
    }
    require(rejected && solver.variable_count() == 0,
            "invalid clause must not change the formula or model variables");
    solver.add_clause({1});
    solver.add_clause({-1});
    require(solver.solve() == Result::Unsat, "contradictory units should refute");
    std::stringstream proof;
    solver.write_lrup(proof);
    require(synsat::check_lrup({{1}, {-1}}, proof).refuted,
            "rejected clause shifted subsequent LRUP clause IDs");
  }
  {
    Solver solver;
    solver.add_native_at_most_one({1, 2});
    bool rejected = false;
    try {
      solver.set_proof_enabled(true);
    } catch (const std::logic_error&) {
      rejected = true;
    }
    require(rejected, "DRUP must reject an existing native constraint");
    require(solver.solve({1, 2}) == Result::Unsat && solver.drup_proof().empty(),
            "native constraint must still work without a DRUP proof");
  }
  {
    // R10 guard, LRUP side: a native-only solver (no clauses added, so
    // only the native check can fire) must be refused by enable_lrup()
    // with the native-cardinality message, and the refusal must not
    // enable recording: the UNSAT that follows still has no LRUP
    // refutation to write, i.e. no proof-backed claim.
    Solver solver;
    solver.add_native_at_most_one({1, 2, 3});
    bool rejected = false;
    try {
      solver.enable_lrup();
    } catch (const std::logic_error& error) {
      rejected = std::string(error.what()).find("native cardinality") !=
                 std::string::npos;
    }
    require(rejected, "LRUP must reject an existing native constraint");
    require(solver.solve({1, 2}) == Result::Unsat && solver.drup_proof().empty(),
            "rejected LRUP enablement must leave the native solver proof-free");
    bool lrup_written = false;
    try {
      std::stringstream proof;
      solver.write_lrup(proof);
      lrup_written = true;
    } catch (const std::logic_error&) {
    }
    require(!lrup_written,
            "rejected LRUP enablement must not yield a writable LRUP refutation");
  }
  {
    // R10 guard, reverse order: native after proof recording is on is
    // rejected in both modes, and the already-enabled recording still
    // produces a checker-verified refutation on the plain clauses
    // (normal proof paths unchanged).
    Solver drup;
    drup.set_proof_enabled(true);
    bool rejected = false;
    try {
      drup.add_native_at_most_one({1, 2, 3});
    } catch (const std::logic_error& error) {
      rejected = std::string(error.what()).find("native cardinality") !=
                 std::string::npos;
    }
    require(rejected, "native constraint must be rejected under DRUP recording");
    require(drup.variable_count() == 0,
            "rejected native constraint must not grow the DRUP solver");
    drup.add_clause({1});
    drup.add_clause({-1});
    require(drup.solve() == Result::Unsat, "DRUP solver must still refute {1,-1}");
    const auto drup_check = synsat::check_drup({{1}, {-1}}, drup.drup_proof());
    require(drup_check.ok && drup_check.refuted,
            "DRUP proof after rejected native constraint must still check");

    Solver lrup;
    lrup.enable_lrup();
    rejected = false;
    try {
      lrup.add_native_at_most_one({1, 2, 3});
    } catch (const std::logic_error& error) {
      rejected = std::string(error.what()).find("native cardinality") !=
                 std::string::npos;
    }
    require(rejected, "native constraint must be rejected under LRUP recording");
    require(lrup.variable_count() == 0,
            "rejected native constraint must not grow the LRUP solver");
    lrup.add_clause({1});
    lrup.add_clause({-1});
    require(lrup.solve() == Result::Unsat, "LRUP solver must still refute {1,-1}");
    std::stringstream proof;
    lrup.write_lrup(proof);
    require(synsat::check_lrup({{1}, {-1}}, proof).refuted,
            "LRUP proof after rejected native constraint must still check");
  }
  {
    // A 0/1-variable native call stores no constraint (at-most-one over
    // one variable is vacuous), so it must not block proof recording,
    // and the pairwise-expansion proof path is unaffected.
    Solver solver;
    solver.add_native_at_most_one({1});
    solver.set_proof_enabled(true);
    solver.add_clause({1});
    solver.add_clause({-1});
    require(solver.solve() == Result::Unsat,
            "vacuous native constraint must not block a DRUP refutation");
    const auto check = synsat::check_drup({{1}, {-1}}, solver.drup_proof());
    require(check.ok && check.refuted,
            "proof after vacuous native constraint must check");
  }
  {
    const int invalid = std::numeric_limits<int>::min();
    require(!synsat::check_drup_steps({{invalid}}, {}, {}).ok,
            "DRUP accepted an invalid CNF literal");
    require(!synsat::check_drup_steps({}, {{{0}, false}}, {}).ok,
            "DRUP accepted a zero in a structured lemma");
    require(!synsat::check_drup_steps({{}}, {}, {{invalid}}).ok,
            "DRUP accepted an invalid required exclusion");
    std::istringstream malformed_proof("1-1 0\n");
    require(!synsat::check_drup({}, malformed_proof).ok &&
                !synsat::check_drup({}, "1-1 0\n").ok,
            "DRUP parsed adjacent signed integers as distinct literals");
  }
  {
    // Exhaustively validate the six scalar signed-product rewrites.
    const auto product = [](int shared_phase, int side_phase, bool x, bool y) {
      return (shared_phase ? !x : x) && (side_phase ? !y : y);
    };
    for (int opposite = 0; opposite < 2; ++opposite)
      for (int phase_a = 0; phase_a < 2; ++phase_a)
        for (int phase_bside = 0; phase_bside < 2; ++phase_bside)
          for (int phase_aside = 0; phase_aside < 2; ++phase_aside)
            for (int consumer = 0; consumer < 4; ++consumer) {
              const int ra = consumer & 1, rb = (consumer >> 1) & 1;
              const bool same_shared_literal = opposite == 0;
              if (same_shared_literal ? (ra != 0 || rb != 0) : (ra && rb)) continue;
              const int phase_b = phase_a ^ opposite;
              for (int assignment = 0; assignment < 8; ++assignment) {
                const bool x = assignment & 1, a = assignment & 2, b = assignment & 4;
                const bool g = product(phase_a, phase_aside, x, a);
                const bool h = product(phase_b, phase_bside, x, b);
                const bool lhs = (ra ? !g : g) && (rb ? !h : h);
                bool rhs = false;
                if (same_shared_literal) {
                  rhs = g && (phase_bside ? !b : b);
                } else if (!ra && !rb) {
                  rhs = false;
                } else if (!ra) {
                  rhs = g;
                } else {
                  rhs = h;
                }
                require(lhs == rhs, "signed reconvergence scalar rewrite changed truth table");
              }
            }
  }
  {
    // The truth-table operator encoding has four odd-parity codewords. For
    // each requested consumer, forcing its first two bits must select that
    // operator uniquely and leave the third bit determined by parity.
    constexpr int code[4][3] = {{0, 0, 1}, {1, 0, 0}, {0, 1, 0}, {1, 1, 1}};
    for (int wanted = 0; wanted < 4; ++wanted) {
      require((code[wanted][0] ^ code[wanted][1] ^ code[wanted][2]) == 1,
              "truth-table operator codeword must satisfy odd parity");
      for (int candidate = 0; candidate < 4; ++candidate) {
        const bool matches_forced_bits = code[candidate][0] == code[wanted][0] &&
                                         code[candidate][1] == code[wanted][1];
        require(matches_forced_bits == (candidate == wanted),
                "two operator bits must uniquely select the allowed codeword");
        const bool two_bit_exclusion = code[candidate][0] != code[wanted][0] ||
                                       code[candidate][1] != code[wanted][1];
        require(two_bit_exclusion == (candidate != wanted),
                "two-bit mismatch must exclude exactly one legal operator codeword");
      }
    }
  }
  {
    std::vector<std::uint8_t> truth(8), care(8, 1);
    for (int row = 0; row < 8; ++row)
      truth[row] = (row ^ (row >> 1) ^ (row >> 2)) & 1;
    synsat::AigOptions options;
    options.signed_reconvergence_no_reapplication = true;
    options.cegar = false;
    options.cube_workers = 0;
    const auto minimum = synsat::minimum_aig(3, truth, care, 0, 6, options);
    require(minimum.status == synsat::AigStatus::Sat,
            "signed reconvergence must preserve increasing-minimum synthesis");
    bool rejected = false;
    try { (void)synsat::solve_aig_minimum_budget(3, truth, care, 5, options); }
    catch (const std::invalid_argument&) { rejected = true; }
    require(rejected, "signed reconvergence must reject fixed-budget synthesis");
    options.truth_table_operators = true;
    const auto truth_ops = synsat::minimum_aig(3, truth, care, 0, 6, options);
    require(truth_ops.status == synsat::AigStatus::Sat,
            "signed reconvergence must preserve truth-table operator synthesis");
  }
  {
    const std::vector<std::uint8_t> xor2{0, 1, 1, 0};
    const std::vector<std::uint8_t> care(4, 1);
    synsat::AigOptions options;
    options.cegar = false;
    options.cube_workers = 0;
    options.portfolio_workers = 3;
    options.diversify_portfolio_restarts = true;
    const auto diversified = synsat::minimum_aig(2, xor2, care, 0, 3, options);
    require(diversified.status == synsat::AigStatus::Sat && diversified.steps == 3,
            "restart-diverse seed portfolio must preserve the XOR2 minimum");
    options.portfolio_workers = 1;
    bool rejected = false;
    try { (void)synsat::solve_aig_minimum_budget(2, xor2, care, 2, options); }
    catch (const std::invalid_argument&) { rejected = true; }
    require(rejected, "restart diversification must reject a single-worker portfolio");

  }
  {
    const std::vector<std::vector<int>> cnf{{-1, 2}, {-1, -2}, {4}};
    Solver solver;
    solver.enable_lrup();
    for (const auto& clause : cnf) solver.add_clause(clause);
    require(solver.solve({1, -2, 9}) == Result::Unsat,
            "conflict before the full assumption tuple should refute that tuple");
    require(solver.solve({-1}) == Result::Sat, "assumption conflict must preserve SAT at the root");
    require(solver.solve({-4, 0, -4}) == Result::Unsat,
            "a root implication should refute the opposite assumption");
    require(solver.solve({-1, 7, -7}) == Result::Unsat,
            "opposite assumptions should refute their tuple");
    std::ostringstream output;
    solver.write_lrup(output);
    std::istringstream proof(output.str());
    const auto check = synsat::check_lrup(cnf, proof, {{-1, 2, -9}, {4}, {1, -7, 7}});
    require(check.ok && !check.refuted, "the checked exclusions should leave the base CNF SAT");
    std::istringstream missing(output.str());
    require(!synsat::check_lrup(cnf, missing, {{-4}}).ok,
            "a checked LRUP log must contain the requested exclusion");
  }
  {
    // Unit propagation on the assumption succeeds until search learns a clause.
    const std::vector<std::vector<int>> cnf{
        {-1, 2, 3}, {-1, 2, -3}, {-1, -2, 3}, {-1, -2, -3}};
    Solver solver;
    solver.enable_lrup();
    for (const auto& clause : cnf) solver.add_clause(clause);
    require(solver.solve({1}) == Result::Unsat && solver.stats().learned > 0,
            "LRUP should record learning during an assumption solve");
    std::ostringstream output;
    solver.write_lrup(output);
    std::istringstream proof(output.str());
    require(synsat::check_lrup(cnf, proof, {{-1}}).ok,
            "the learned proof must exclude the assumption from the base formula");
    require(solver.solve({-1}) == Result::Sat, "learned clauses must remain valid across cubes");
  }
  {
    // Learn after the initial input, then add clauses that simplify against
    // the learned root unit. Input IDs must still match the final CNF order.
    const std::vector<std::vector<int>> cnf{{-1, 2}, {-1, -2}, {3, -3}, {1, 4, 4}, {-4}, {5}};
    Solver solver;
    solver.enable_lrup();
    for (std::size_t i = 0; i < 3; ++i) solver.add_clause(cnf[i]);
    require(solver.solve() == Result::Sat && solver.stats().learned > 0,
            "incremental LRUP fixture should learn its root unit");
    for (std::size_t i = 3; i < cnf.size(); ++i) solver.add_clause(cnf[i]);
    require(solver.solve() == Result::Unsat, "incremental LRUP fixture should refute");
    std::ostringstream output;
    solver.write_lrup(output);
    std::istringstream proof(output.str());
    const auto check = synsat::check_lrup(cnf, proof);
    require(check.ok && check.refuted, "incremental LRUP proof must check");
  }
  {
    const std::vector<std::vector<int>> cnf{{1}, {-1, 2}, {-2}};
    std::istringstream good("4 0 1 2 3 0\n");
    require(synsat::check_lrup(cnf, good).refuted, "ordered LRUP chain must refute");
    for (const char* text : {"4 0 2 1 3 0\n", "4 0 1 2 4 0\n", "4 0 1 2 0\n",
                             "3 d 2 0\n4 0 1 2 3 0\n", "4 0 1 2 3 0 extra\n"}) {
      std::istringstream bad(text);
      require(!synsat::check_lrup(cnf, bad).ok, "checker must reject invalid LRUP chains");
    }
    std::istringstream sparse("900000000 0 1 2 0\n");
    const auto sparse_check = synsat::check_lrup({{2000000000}, {-2000000000}}, sparse);
    require(sparse_check.ok && sparse_check.refuted, "LRUP should accept sparse IDs");
  }
  {
    const std::vector<std::uint8_t> parity{0, 1, 1, 0, 1, 0, 0, 1};
    const std::vector<std::uint8_t> care(8, 1);
    synsat::AigOptions options;
    options.produce_proof = true;
    options.lrup_proof = true;
    options.reduce_interval = 4;
    // The one-hot encoding without symgroup and with single-row refinement
    // keeps this budget hard enough to learn and minimize clauses with
    // recorded deletions. Do not assert garbage_collections here:
    // collection is threshold-driven (dead payload >= total/4 in
    // Solver::maybe_garbage_collect), and whether this small fixture
    // crosses that threshold is trajectory-dependent -- the GCC/libstdc++
    // search resolves it in ~1k conflicts, under the threshold for the
    // 3197-clause base encoding, while the MSVC trajectory crosses it.
    // The deterministic GC-through-LRUP check is the PHP fixture
    // immediately below; this fixture deterministically exercises
    // minimization plus deletion recording (deletions > 0 below).
    options.truth_table_operators = 0;
    options.signed_symmetry_order = 0;
    options.cegar_refinement = synsat::CegarRefinement::Single;
    const auto budget = synsat::solve_aig_minimum_budget(3, parity, care, 5, options);
    require(budget.status == synsat::AigStatus::Unsat && !budget.counterexample_rows.empty() &&
                budget.stats.learned_literals_removed > 0,
            "LRUP fixture should refine the CNF and minimize clauses");
    std::istringstream proof(budget.lrup);
    const auto check = synsat::check_lrup(budget.cnf, proof);
    require(check.ok && check.refuted && check.deletions > 0,
            "LRUP must preserve references through minimization and deletion");
  }
  {
    // Deterministic garbage-collection fixture (see the note above):
    // PHP(8,7) has only 204 base clauses, so the thousands of learned
    // clauses deleted during search inevitably push the dead payload
    // past the collection threshold on either trajectory (8 collections
    // observed under GCC). The LRUP proof must still check and refute:
    // collection remaps clause IDs/LRUP references, so a valid proof
    // here proves references survive compaction, not just deletion.
    const auto php_var = [](int pigeon, int hole) { return pigeon * 7 + hole + 1; };
    std::vector<std::vector<int>> php;
    for (int pigeon = 0; pigeon < 8; ++pigeon) {
      std::vector<int> clause;
      for (int hole = 0; hole < 7; ++hole) clause.push_back(php_var(pigeon, hole));
      php.push_back(std::move(clause));
    }
    for (int hole = 0; hole < 7; ++hole)
      for (int a = 0; a < 8; ++a)
        for (int b = a + 1; b < 8; ++b)
          php.push_back({-php_var(a, hole), -php_var(b, hole)});
    Solver solver;
    solver.enable_lrup();
    solver.set_reduce_interval(4);
    for (const auto& clause : php) solver.add_clause(clause);
    require(solver.solve() == Result::Unsat, "PHP(8,7) GC fixture must be UNSAT");
    require(solver.stats().garbage_collections > 0,
            "PHP(8,7) fixture should compact the solver (garbage collection)");
    std::ostringstream proof;
    solver.write_lrup(proof);
    std::istringstream proof_in(proof.str());
    const auto check = synsat::check_lrup(php, proof_in);
    require(check.ok && check.refuted && check.deletions > 0,
            "LRUP must preserve references through garbage collection");
  }
  {
    const std::vector<std::vector<int>> cnf{{1, 2}, {1, 2}, {1, -2}, {-1, 3}, {-1, -3}};
    const auto proof = synsat::check_drup(cnf, "d 2 1 0\n1 0\n0\n");
    require(proof.ok && proof.refuted && proof.deletions == 1,
            "deleting one duplicate must keep the other live");
    const auto rejected = synsat::check_drup(cnf, "d 2 1 0\nd 1 2 0\nd 1 2 0\n1 0\n0\n");
    require(!rejected.ok && rejected.deletions == 2 && rejected.failed_lemma == 1,
            "stale watches must ignore both deleted clauses and an absent key");
  }
  {
    const std::vector<std::vector<int>> cnf{{1, 2}, {1, -2}};
    const std::vector<synsat::DrupStep> checked{{{1}, false}};
    require(synsat::check_drup_steps(cnf, checked, {{1}}).ok,
            "worker proof must check its cube exclusion");
    require(!synsat::check_drup_steps(cnf, checked, {{1}, {2}}).ok,
            "valid lemmas alone must not certify a missing cube");
    require(!synsat::check_drup_steps(cnf, {{{2}, false}}, {{2}}).ok,
            "an exclusion must be RUP before it counts");
    require(!synsat::check_drup_steps(cnf, {{{1}, true}}, {{1}}).ok,
            "a deletion must not count as a cube exclusion");
    require(synsat::check_drup_steps({{1}, {-1}}, {{{}, false}}, {{2}}).ok,
            "a checked empty clause must cover every cube");
  }
  {
    Solver solver;
    solver.set_proof_enabled(true);
    bool rejected = false;
    try {
      solver.solve({std::numeric_limits<int>::min()});
    } catch (const std::invalid_argument&) {
      rejected = true;
    }
    require(rejected, "out-of-range assumptions must be rejected before negation");
    require(solver.solve({1, -1}) == Result::Unsat,
            "contradictory assumptions should be UNSAT");
    const auto proof = synsat::check_drup({}, solver.drup_proof());
    require(proof.ok && !proof.refuted,
            "a tautological assumption lemma should check without refuting the formula");
    require(!synsat::check_drup({}, solver.drup_proof() + "0\n").ok,
            "a tautology cannot justify an empty clause");
  }
  {
    std::vector<std::uint8_t> truth(8), care(8, 1);
    for (int row = 0; row < 8; ++row)
      truth[row] = (row ^ (row >> 1) ^ (row >> 2)) & 1;
    synsat::AigOptions options;
    options.produce_proof = true;
    options.verify_worker_proofs = true;
    options.cegar = false;
    options.cube_workers = 0;
    const auto full = synsat::solve_aig_minimum_budget(3, truth, care, 5, options);
    require(full.status == synsat::AigStatus::Unsat, "XOR3 requires more than five gates");
    options.cube_workers = 4;
    options.cube_depth = 2;
    const auto merged = synsat::solve_aig_minimum_budget(3, truth, care, 5, options);
    require(merged.status == synsat::AigStatus::Unsat, "cube split must refute XOR3 at five gates");
    require(merged.cnf == full.cnf && merged.variables == full.variables,
            "all-row cube workers should export a single copy of the full CNF");
    require(merged.worker_certificates_checked == 315,
            "each fresh cube solver must check its own proof");
    const auto check = synsat::check_drup(merged.cnf, merged.drup);
    require(check.ok && check.refuted, "shared-row cube proof should check");
    options.cegar = true;
    options.preallocate_simulation_variables = false;
    options.factored_mux = true;
    options.clause_insertion_order = synsat::ClauseInsertionOrder::Lexicographic;
    const auto dynamic = synsat::solve_aig_minimum_budget(3, truth, care, 5, options);
    require(dynamic.status == synsat::AigStatus::Unsat, "dynamic cube split must refute XOR3");
    require(dynamic.worker_certificates_checked > 0 &&
                dynamic.worker_certificates_checked <= options.cube_workers,
            "each reused solver should check one log for all its exclusions");
    const auto dynamic_check = synsat::check_drup(dynamic.cnf, dynamic.drup);
    require(dynamic_check.ok && dynamic_check.refuted, "dynamic shared-row cube proof should check");
    options.cube_workers = 0;
    options.portfolio_workers = 3;
    options.lrup_proof = true;
    const auto portfolio = synsat::solve_aig_minimum_budget(3, truth, care, 5, options);
    require(portfolio.status == synsat::AigStatus::Unsat &&
                portfolio.worker_certificates_checked == 1 && portfolio.proof_check_seconds >= 0.0,
            "the portfolio's winning proof should be checked before the result is returned");
    options.portfolio_workers = 1;
    options.cube_workers = 4;
    options.retain_cube_lrup = true;
    // The package lists the 21 x 15 refuted cubes. After adaptive splits it
    // also lists the refuted sub-cubes (one gate deeper, 10 per split cube),
    // and a split cube only if it was refuted itself. Mode 2 splits up to
    // three gates deeper, also while base cubes are queued (no minimum time,
    // so it splits even on this small budget); mode 3 adds core skipping
    // (cubes ruled out by another cube's core, listed via weakening); mode 4
    // instead shares learned clauses between the workers (import tables).
    for (const int mode : {0, 1, 2, 3, 4}) {
      const bool splitting = mode > 0;
      options.cube_splitting = splitting;
      options.cube_split_levels = mode >= 2 ? 3 : 1;
      options.cube_split_factor = mode >= 2 ? 2.0 : 0.0;
      options.cube_split_min_seconds = mode >= 2 ? 0.0 : 1.0;
      options.cube_core_skip = mode == 3;
      options.cube_share = mode == 4;
      options.cube_share_size = 3;
      const auto cube_lrup = synsat::solve_aig_minimum_budget(3, truth, care, 5, options);
      const auto splits = static_cast<std::size_t>(cube_lrup.cube_splits);
      const auto sub_cubes = static_cast<std::size_t>(cube_lrup.cube_sub_exclusions);
      const std::size_t expected = cube_lrup.covered_cubes;
      require(splitting || cube_lrup.cube_splits == 0, "--no-cube-split must not split");
      require(mode >= 2 || (sub_cubes <= 10 * splits && expected <= 315 + sub_cubes &&
                            expected + splits >= 315 + sub_cubes),
              "the package must list each refuted cube and sub-cube once");
      require(!cube_lrup.cube_lrup || cube_lrup.cube_lrup->selectors.size() <= (mode >= 2 ? 5u : 3u),
              "the package must not use groups past the deepest split");
      require(sub_cubes > 0 || (expected == 315 && cube_lrup.cube_lrup &&
                                cube_lrup.cube_lrup->selectors.size() == 2),
              "without refuted sub-cubes the package keeps the uniform split");
      require(cube_lrup.status == synsat::AigStatus::Unsat && cube_lrup.cube_lrup &&
                  cube_lrup.worker_certificates_checked > 0 &&
                  cube_lrup.cube_assembly_seconds == 0.0 && cube_lrup.drup.empty(),
              "worker LRUP logs and coverage must certify all cubes without a joined proof");
      require(cube_lrup.cube_splits > 0 || cube_lrup.cube_sub_exclusions == 0,
              "only a split makes the certificate one gate deeper");
      std::ostringstream cube_text;
      synsat::write_cube_lrup(cube_text, *cube_lrup.cube_lrup);
      std::istringstream package(cube_text.str());
      require(synsat::check_cube_lrup(package) == expected, "the exported cube package must replay");
      const auto flattened = synsat::flatten_cube_lrup(*cube_lrup.cube_lrup);
      const auto refuted = synsat::check_lrup_steps(flattened.cnf, flattened.proof, {});
      require(refuted.ok && refuted.refuted, "the flattened cube package must refute its CNF");
    }
  }
  {
    synsat::CubeLrupCertificate certificate;
    certificate.base = {{1, 2}};
    certificate.base_variables = 2;
    certificate.selectors = {{1, 2}};
    certificate.parts = {{{{-1}}, {}, {0}}, {{{-2}}, {}, {1}}};
    require(synsat::check_cube_coverage(certificate) == 2, "coverage must use the base clause");
    const auto reject_coverage = [&]() {
      try {
        synsat::check_cube_coverage(certificate);
      } catch (const std::invalid_argument&) {
        return;
      }
      throw std::runtime_error("invalid cube coverage was accepted");
    };
    certificate.parts[1].cubes = {0};
    reject_coverage();
    certificate.parts[1].cubes = {1};
    certificate.base[0] = {1, -2};  // the base no longer requires a selector
    reject_coverage();
    certificate.base[0] = {1, 2};
    certificate.selectors = {{1}};
    reject_coverage();
  }
  {
    Solver solver;
    solver.add_clause({1, 2});
    require(solver.solve({-1, -2}) == Result::Unsat,
            "opposite assumptions should be UNSAT");
    const auto core = solver.assumption_core();
    require(same_set(core, {-1, -2}), "two-literal assumption core is incomplete");
    Solver check;
    check.add_clause({1, 2});
    require(check.solve(core) == Result::Unsat,
            "reported assumption core is not itself UNSAT");
  }
  {
    Solver solver;
    solver.add_clause({1});
    require(solver.solve({-1}) == Result::Unsat,
            "root implication should conflict with assumption");
    require(same_set(solver.assumption_core(), {-1}),
            "root-conflict core should contain the conflicting assumption");
  }
  {
    Solver solver;
    solver.add_clause({-1, 2});
    solver.add_clause({-2});
    require(solver.solve({1}) == Result::Unsat,
            "propagated assumption conflict should be UNSAT");
    require(same_set(solver.assumption_core(), {1}),
            "propagation conflict core should retain its assumption");
  }
  {
    Solver solver;
    solver.add_native_at_most_one({1, 2, 3});
    require(solver.solve({1, 2}) == Result::Unsat,
            "two positive at-most-one assumptions should conflict");
    const auto core = solver.assumption_core();
    require(same_set(core, {1, 2}),
            "native-cardinality conflict core should retain both assumptions");
    Solver check;
    check.add_native_at_most_one({1, 2, 3});
    require(check.solve(core) == Result::Unsat,
            "reported native-cardinality core is not itself UNSAT");
  }
  {
    Solver positive;
    positive.set_initial_variable_order(InitialVariableOrder::ReverseCreation);
    positive.set_initial_polarity(InitialPolarity::Positive);
    require(positive.solve() == Result::Sat, "empty formula should be SAT");
    require(positive.model().size() == 0,
            "variables absent from formula should not be invented");

    positive.add_clause({1, 2});
    require(positive.solve() == Result::Sat, "positive phase formula should be SAT");
    require(positive.model()[0] > 0 && positive.model()[1] > 0,
            "positive initial polarity was not honored");

    Solver negative;
    negative.set_initial_variable_order(InitialVariableOrder::RolePriority);
    negative.set_initial_polarity(InitialPolarity::Negative);
    negative.add_clause({-1, -2});
    require(negative.solve() == Result::Sat, "negative phase formula should be SAT");
    require(negative.model()[0] < 0 && negative.model()[1] < 0,
            "negative initial polarity was not honored");
  }
  {
    // Per-variable phases (stage 1: saved_phase_ only). Setter runs before
    // any clause, so this also exercises the pending-copy path consumed in
    // ensure_variable when the clauses grow the solver. Uniform positive on
    // {-1,-2} would give (+,-); the seeded signs must win for both variables.
    Solver phased;
    phased.set_initial_variable_order(InitialVariableOrder::ReverseCreation);
    phased.set_initial_polarity(InitialPolarity::Positive);
    phased.set_initial_phases({-1, -1});
    phased.add_clause({-1, -2});
    require(phased.solve() == Result::Sat, "phased formula should be SAT");
    require(phased.model()[0] < 0 && phased.model()[1] < 0,
            "negative per-variable initial phases were not honored");

    // Mixed signs on a single 3-clause: var3 is decided first under reverse
    // creation and satisfies the clause, leaving 1/2 free to take {-,-}.
    Solver mixed;
    mixed.set_initial_variable_order(InitialVariableOrder::ReverseCreation);
    mixed.set_initial_polarity(InitialPolarity::Positive);
    mixed.set_initial_phases({-1, -1, 1});
    mixed.add_clause({1, 2, 3});
    require(mixed.solve() == Result::Sat, "mixed-phase formula should be SAT");
    require(mixed.model()[0] < 0 && mixed.model()[1] < 0 && mixed.model()[2] > 0,
            "mixed per-variable initial phases were not honored");

    // All-zero phases are a no-op: the uniform polarity fallback applies.
    Solver unbiased;
    unbiased.set_initial_variable_order(InitialVariableOrder::ReverseCreation);
    unbiased.set_initial_polarity(InitialPolarity::Positive);
    unbiased.set_initial_phases({0, 0});
    unbiased.add_clause({1, 2});
    require(unbiased.solve() == Result::Sat, "zero-phase formula should be SAT");
    require(unbiased.model()[0] > 0 && unbiased.model()[1] > 0,
            "zero initial phases must fall back to the initial polarity");

    // Out-of-contract entries are rejected.
    bool rejected = false;
    try {
      unbiased.set_initial_phases({2});
    } catch (const std::invalid_argument&) {
      rejected = true;
    }
    require(rejected, "initial phase entry 2 must be rejected");
  }
  {
    Solver native;
    native.add_native_at_most_one({1, 2, 3});
    native.add_clause({1});
    require(native.solve() == Result::Sat,
            "native at-most-one propagation should preserve satisfiability");
    require(native.model()[0] > 0 && native.model()[1] < 0 && native.model()[2] < 0,
            "native at-most-one failed to propagate other selectors false");
    require(native.stats().native_cardinality_propagations == 2,
            "native at-most-one propagation count is wrong");
    native.add_clause({2});
    require(native.solve() == Result::Unsat,
            "native at-most-one should reject two selected variables");
  }
  {
    std::mt19937 random(0x5a17u);
    for (int trial = 0; trial < 24; ++trial) {
      Solver native;
      Solver cnf;
      native.add_native_at_most_one({1, 2, 3, 4});
      for (int left = 1; left <= 4; ++left)
        for (int right = left + 1; right <= 4; ++right)
          cnf.add_clause({-left, -right});
      std::vector<std::vector<int>> formula;
      const int clauses = 2 + static_cast<int>(random() % 10);
      for (int ci = 0; ci < clauses; ++ci) {
        std::vector<int> clause;
        std::vector<int> vars{1, 2, 3, 4};
        std::shuffle(vars.begin(), vars.end(), random);
        const int width = 1 + static_cast<int>(random() % 3);
        for (int i = 0; i < width; ++i)
          clause.push_back((random() & 1u) ? vars[i] : -vars[i]);
        formula.push_back(clause);
        native.add_clause(clause);
        cnf.add_clause(clause);
      }
      for (int code = 0; code < 81; ++code) {
        int digits = code;
        std::vector<int> assumptions;
        for (int variable = 1; variable <= 4; ++variable) {
          const int digit = digits % 3;
          digits /= 3;
          if (digit == 1) assumptions.push_back(variable);
          else if (digit == 2) assumptions.push_back(-variable);
        }
        const Result native_result = native.solve(assumptions);
        const Result cnf_result = cnf.solve(assumptions);
        require(native_result == cnf_result,
                "native at-most-one disagrees with pairwise CNF under assumptions");
        if (native_result == Result::Sat) {
          const auto& model = native.model();
          int true_count = 0;
          for (int variable = 1; variable <= 4; ++variable)
            true_count += model[static_cast<std::size_t>(variable - 1)] > 0;
          require(true_count <= 1, "native cardinality model violates at-most-one");
          for (const auto& clause : formula) {
            bool satisfied = false;
            for (int literal : clause)
              satisfied |= (model[static_cast<std::size_t>(std::abs(literal) - 1)] > 0) ==
                           (literal > 0);
            require(satisfied, "native cardinality model violates a base clause");
          }
        }
      }
    }
  }
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
