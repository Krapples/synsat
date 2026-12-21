#include "competitive_search.hpp"
#include "cube_search.hpp"
#include "lrup_check.hpp"
#include "synsat.hpp"
#include "synsat_c_api.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <memory>
#include <new>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
using Clause = std::vector<int>;
using Cnf = std::vector<Clause>;
using synsat::Result;
using synsat::Solver;

void require(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

template <class Error, class Action>
void rejects_without_growth(Solver& solver, Action action) {
  const int before = solver.variable_count();
  try {
    action();
  } catch (const Error&) {
    require(solver.variable_count() == before, "rejected input grew the model");
    return;
  }
  throw std::runtime_error("invalid incremental input was accepted");
}

void elimination_guards() {
  Solver s;
  rejects_without_growth<std::invalid_argument>(s, [&] { s.add_native_at_most_one({5, 0}); });
  s.set_inprocessing({false, false, false, true});
  s.freeze_variable(2);
  s.add_clause({1, 2});
  require(s.solve() == Result::Sat && s.variable_eliminated(1),
          "expected elimination of the pure variable");
  rejects_without_growth<std::logic_error>(s, [&] { s.add_native_at_most_one({5, 1}); });
  rejects_without_growth<std::logic_error>(s, [&] { s.add_clause({5, -1}); });
  rejects_without_growth<std::logic_error>(s, [&] { s.import_clause({5, 1}); });
  s.add_native_at_most_one({2, 3});
  require(s.solve({2, 3}) == Result::Unsat && s.solve({-2, 3}) == Result::Sat &&
              s.model()[0] == 1,
          "rejected constraint damaged incremental solving or model reconstruction");
}

void exchange_reapplies_assumptions() {
  Solver s;
  for (const auto& clause : Cnf{{-1, -2, 3}, {-1, -2, -3}, {-1, -4, 3}, {-1, -4, -3}})
    s.add_clause(clause);
  bool imported = false;
  s.set_clause_exchange([&] { return !imported; }, [&] {
    // This resolvent is entailed by the last two input clauses.
    s.import_clause({-1, -4});
    imported = true;
  }, 1);
  require(s.solve({1}) == Result::Sat && imported &&
              s.model()[0] == 1 && s.model()[1] == -2 && s.model()[3] == -4,
          "live import dropped an assumption or missed an imported implication");
  require(s.solve({-1, 4}) == Result::Sat && s.model()[3] == 4,
          "the previous cube leaked into the next solve");
}

bool satisfies(const Cnf& cnf, const Clause& assumptions, unsigned mask) {
  const auto holds = [mask](int lit) {
    return ((mask >> (std::abs(lit) - 1)) & 1u) == static_cast<unsigned>(lit > 0);
  };
  return std::all_of(assumptions.begin(), assumptions.end(), holds) &&
         std::all_of(cnf.begin(), cnf.end(), [&](const Clause& clause) {
           return std::any_of(clause.begin(), clause.end(), holds);
         });
}

// Gradual-elimination cap smoke test (InprocessOptions::
// eliminate_per_round). Core variables 1,2 are frozen; variables
// 3..9 occur only positively (pure, zero-cost candidates), so an
// uncapped preprocessing elimination removes all seven, while cap=1
// stops the single preprocessing eliminate call after one variable.
// Slack reasoning: eliminated_variables is incremented only inside
// eliminate_variables, which inprocess() calls at most once per
// round and which itself stops at the cap, so the tight bound
// eliminated <= rounds * cap already holds today (observed 1 <= 1).
// The +1 slack keeps this smoke bound robust if a future
// elimination pass runs outside a counted inprocessing round; it
// does not weaken the cap check below (capped < uncapped).
void eliminate_per_round_cap() {
  Cnf cnf{{1, 2}, {-1, -2}, {1, -2}};
  for (int v = 3; v <= 9; ++v) {
    cnf.push_back({v, 1});
    cnf.push_back({v, -2});
  }
  bool brute_sat = false;
  for (unsigned mask = 0; mask < (1u << 9); ++mask)
    brute_sat |= satisfies(cnf, {}, mask);

  const auto run = [&](std::uint64_t cap, std::uint64_t& eliminated,
                       std::uint64_t& rounds, Clause& model) {
    Solver s;
    synsat::InprocessOptions options;
    options.eliminate = true;  // substitute stays off: its counter is separate
    options.eliminate_per_round = cap;
    s.set_inprocessing(options);
    s.freeze_variable(1);
    s.freeze_variable(2);
    for (const auto& clause : cnf) s.add_clause(clause);
    const Result result = s.solve();
    const auto stats = s.stats();
    eliminated = stats.eliminated_variables;
    rounds = stats.inprocess_rounds;
    require(result == (brute_sat ? Result::Sat : Result::Unsat),
            "eliminate-cap run disagrees with exhaustive enumeration");
    model = s.model();
  };
  const auto model_satisfies = [&](const Clause& model) {
    require(model.size() >= 9, "eliminate-cap model is incomplete");
    unsigned mask = 0;
    for (int v = 0; v < 9; ++v)
      if (model.at(static_cast<std::size_t>(v)) > 0) mask |= 1u << v;
    return satisfies(cnf, {}, mask);
  };

  std::uint64_t uncapped_eliminated = 0, uncapped_rounds = 0;
  std::uint64_t capped_eliminated = 0, capped_rounds = 0;
  Clause model;
  run(0, uncapped_eliminated, uncapped_rounds, model);
  require(uncapped_eliminated >= 5,
          "test premise: uncapped elimination removes at least 5 variables");
  require(model_satisfies(model), "uncapped elimination reconstructed a bad model");

  run(1, capped_eliminated, capped_rounds, model);
  constexpr std::uint64_t slack = 1;  // see header comment
  require(capped_eliminated <= capped_rounds * 1 + slack,
          "cap=1 eliminated more than rounds*1 + slack");
  require(capped_eliminated >= 1 && capped_eliminated < uncapped_eliminated,
          "cap=1 must eliminate some, but strictly fewer, variables");
  require(model_satisfies(model), "capped elimination reconstructed a bad model");
}

void competitive_paths() {
  const auto configure = [](Solver&) {};
  const auto check = [&](const Cnf& cnf, int variables, synsat::CompetitiveSearchOptions options) {
    bool sat = false;
    for (unsigned mask = 0; mask < (1u << variables); ++mask)
      sat |= satisfies(cnf, {}, mask);
    const auto result = synsat::competitive_search(cnf, variables, options, configure);
    require(result.status == (sat ? Result::Sat : Result::Unsat),
            "competitive path disagrees with exhaustive enumeration");
    if (sat) {
      unsigned mask = 0;
      require(result.model.size() == static_cast<std::size_t>(variables),
              "competitive path returned an incomplete model");
      for (int v = 0; v < variables; ++v)
        if (result.model[v] > 0) mask |= 1u << v;
      require(satisfies(cnf, {}, mask), "competitive model violates the original formula");
    }
    // method is a const char* (default "cdcl"); guard the conversion
    // because constructing std::string from a null pointer throws a
    // cryptic libstdc++ logic_error ("basic_string: construction from
    // null is not valid") instead of failing the method assertions
    // below with a readable message. competitive_search.cpp applies
    // the same guard to this field when summarizing lanes.
    return result.method ? std::string(result.method) : std::string{};
  };
  require(check({{1}, {-1, 2}}, 2, {true}) == "2-sat", "2-SAT specialist was bypassed");
  require(check({{1}, {2}, {-1, -2, 3}, {-3}}, 3, {true}) == "horn",
          "Horn specialist was bypassed");
  const Cnf symmetric{{1, 2, 3}, {-1, -2, -3}, {1, -2, -3}, {2, -1, -3}};
  check(symmetric, 3, {false, true});
  Cnf unsat;
  for (unsigned mask = 0; mask < 8; ++mask) {
    Clause forbids;
    for (int v = 0; v < 3; ++v) forbids.push_back(mask & (1u << v) ? -(v + 1) : v + 1);
    unsat.push_back(std::move(forbids));
  }
  check(unsat, 3, {false, true});
  check(symmetric, 3, {false, true, true, true});
  check(unsat, 3, {false, true, true, true});

  // Larger symmetry cases (12 variables each, not the 3-variable
  // toys above). Both must take the iterative-symmetry lane
  // (symmetry_preprocess + solve of the reduced formula), and the
  // verdict/model are checked against exhaustive enumeration by
  // check() above.
  {
    // Ring graph colouring: cycle C4 (vertices 0..3 in a ring)
    // with 3 colours, variable v*3+c+1. Automorphism group is the
    // dihedral group D4 of the ring (rotations/reflections, 8)
    // times colour permutations S3 (6): order 48, moving all 12
    // variables. SAT.
    Cnf ring;
    const auto ring_var = [](int vertex, int colour) {
      return vertex * 3 + colour + 1;
    };
    for (int v = 0; v < 4; ++v) {
      ring.push_back({ring_var(v, 0), ring_var(v, 1), ring_var(v, 2)});
      for (int a = 0; a < 3; ++a)
        for (int b = a + 1; b < 3; ++b)
          ring.push_back({-ring_var(v, a), -ring_var(v, b)});
    }
    for (int e = 0; e < 4; ++e) {
      const int u = e, w = (e + 1) % 4;
      for (int c = 0; c < 3; ++c)
        ring.push_back({-ring_var(u, c), -ring_var(w, c)});
    }
    require(check(ring, 12, {false, true}) == "iterative-symmetry",
            "ring colouring did not take the iterative-symmetry lane");
  }
  {
    // Pigeonhole PHP(4,3): 4 pigeons, 3 holes, variable p*3+h+1.
    // Automorphism group is S4 (pigeons) x S3 (holes): order 144,
    // moving all 12 variables. UNSAT.
    Cnf php;
    const auto php_var = [](int pigeon, int hole) {
      return pigeon * 3 + hole + 1;
    };
    for (int p = 0; p < 4; ++p)
      php.push_back({php_var(p, 0), php_var(p, 1), php_var(p, 2)});
    for (int h = 0; h < 3; ++h)
      for (int p = 0; p < 4; ++p)
        for (int q = p + 1; q < 4; ++q)
          php.push_back({-php_var(p, h), -php_var(q, h)});
    require(check(php, 12, {false, true}) == "iterative-symmetry",
            "PHP(4,3) did not take the iterative-symmetry lane");
  }
  // Lane-stats preservation on UNKNOWN (wave 45): a limit-stopped
  // binary-factor lane must report its work in the race aggregate
  // instead of binary-factor:0. Deterministic, no wall-clock deadline:
  // configure() gives every lane solver a 5-conflict limit, so no lane
  // can finish the PHP(8,7) core, and max_threads=3 admits binary-factor
  // (third launch) regardless of hardware concurrency. The K_{3,3}
  // block on variables 1..6 guarantees the binary-factor detector fires.
  {
    Cnf cnf;
    for (int f = 1; f <= 3; ++f)
      for (int q = 4; q <= 6; ++q) cnf.push_back({f, q});
    const auto php_var = [](int pigeon, int hole) { return 7 + pigeon * 7 + hole; };
    for (int p = 0; p < 8; ++p) {
      Clause clause;
      for (int h = 0; h < 7; ++h) clause.push_back(php_var(p, h));
      cnf.push_back(std::move(clause));
    }
    for (int h = 0; h < 7; ++h)
      for (int a = 0; a < 8; ++a)
        for (int b = a + 1; b < 8; ++b) cnf.push_back({-php_var(a, h), -php_var(b, h)});
    synsat::CompetitiveSearchOptions options;
    options.sharing_portfolio = true;  // race path: binary lane as a worker
    options.binary_factor = true;
    options.max_threads = 3;
    const auto result =
        synsat::competitive_search(cnf, 7 + 8 * 7 - 1, options,
                                   [](Solver& solver) { solver.set_limits(5, 0); });
    require(result.status == Result::Unknown,
            "conflict-limited race unexpectedly produced a verdict");
    bool binary_lane_reported_work = false;
    for (const auto& lane : result.lanes)
      if (lane.method == "binary-factor") binary_lane_reported_work = lane.conflicts > 0;
    require(binary_lane_reported_work,
            "binary-factor lane stats dropped on UNKNOWN (binary-factor:0)");
    // Per-lane observability (laneobs): every collected lane carries a
    // wall time and a valid outcome. Conflict-limited finished lanes are
    // "unknown"; a lane that never got an admission slot is
    // "aborted_queued" with wall 0. Deterministic under the 5-conflict
    // limit above (no wall-clock deadline involved).
    require(!result.lanes.empty(), "UNKNOWN race reported no lane summaries");
    bool any_positive_wall = false;
    for (const auto& lane : result.lanes) {
      require(lane.wall_s >= 0, "lane wall_s is negative");
      require(lane.outcome == "sat" || lane.outcome == "unsat" ||
                  lane.outcome == "unknown" ||
                  lane.outcome == "aborted_queued" ||
                  lane.outcome == "exception",
              "lane outcome is not a valid lane outcome");
      if (lane.outcome == "aborted_queued")
        require(lane.wall_s == 0, "queued-aborted lane reported nonzero wall");
      any_positive_wall = any_positive_wall || lane.wall_s > 0;
    }
    require(any_positive_wall, "no lane reported a positive wall_s");
  }
  // Elimsub race lane (experiment): verdicts/models stay correct with
  // the lane enabled (the winner may be any lane -- check() verifies
  // the verdict exhaustively and the SAT model), and admission/stats
  // are deterministic under the wave-45 conflict-limit pattern:
  // max_threads=3 admits seqbest (1), default-clone (2) and
  // elimsub-cdcl (3), every lane stops at the 5-conflict limit, and
  // the UNKNOWN result must report elimsub-cdcl work. With the lane
  // disabled (the default) it must not appear at all.
  {
    synsat::CompetitiveSearchOptions elimsub_options;
    elimsub_options.cascade = true;  // race path
    elimsub_options.elimsub_lane = true;
    check(symmetric, 3, elimsub_options);
    check(unsat, 3, elimsub_options);

    Cnf cnf;
    for (int f = 1; f <= 3; ++f)
      for (int q = 4; q <= 6; ++q) cnf.push_back({f, q});
    const auto php_var = [](int pigeon, int hole) { return 7 + pigeon * 7 + hole; };
    for (int p = 0; p < 8; ++p) {
      Clause clause;
      for (int h = 0; h < 7; ++h) clause.push_back(php_var(p, h));
      cnf.push_back(std::move(clause));
    }
    for (int h = 0; h < 7; ++h)
      for (int a = 0; a < 8; ++a)
        for (int b = a + 1; b < 8; ++b) cnf.push_back({-php_var(a, h), -php_var(b, h)});
    const int variables = 7 + 8 * 7 - 1;
    const auto limited = [](Solver& solver) { solver.set_limits(5, 0); };
    const auto lane_seen = [](const synsat::CnfSearchResult& result, bool reported_work) {
      for (const auto& lane : result.lanes)
        if (lane.method == "elimsub-cdcl")
          return !reported_work || lane.conflicts > 0;
      return false;
    };
    {
      synsat::CompetitiveSearchOptions options;
      options.sharing_portfolio = true;  // race path: elimsub as a worker
      options.elimsub_lane = true;
      options.max_threads = 3;  // admits seqbest, default-clone, elimsub-cdcl
      const auto result = synsat::competitive_search(cnf, variables, options, limited);
      require(result.status == Result::Unknown,
              "elimsub conflict-limited race unexpectedly produced a verdict");
      require(lane_seen(result, true),
              "elimsub-cdcl lane missing/no work in UNKNOWN lane stats");
    }
    {
      synsat::CompetitiveSearchOptions options;
      options.sharing_portfolio = true;
      options.max_threads = 3;
      const auto result = synsat::competitive_search(cnf, variables, options, limited);
      require(result.status == Result::Unknown,
              "elimsub-off conflict-limited race unexpectedly produced a verdict");
      require(!lane_seen(result, false),
              "elimsub-cdcl lane appeared with elimsub_lane disabled (default off)");
    }
  }
}

void cnf_cube_proof() {
  const Cnf original{{1, 2}, {1, -2}, {-1, 2}, {-1, -2}};
  synsat::CubeSearchOptions options;
  options.workers = 2;
  options.split_seconds = 0;
  options.max_depth = 4;
  options.lrup = true;
  auto result = synsat::cube_search(original, 2, options, [](Solver&) {});
  require(result.status == Result::Unsat && result.certificate,
          "DIMACS cube search failed to produce a refutation");
  std::stringstream generated;
  synsat::write_cube_lrup_binary(generated, *result.certificate);
  require(synsat::check_cnf_cube_lrup(generated, original, 2) > 0,
          "generated cube proof failed against the input CNF");

  synsat::CubeLrupCertificate split;
  split.base_variables = 4;
  split.base = original;
  split.base.insert(split.base.end(), {{3, 4}, {-3, -4}});
  split.selectors = {{3, 4}};
  auto& part = split.parts.emplace_back();
  part.cubes = {0, 1};
  part.extension = {{-3, 1}, {-4, -1}};
  part.proof.add(Clause{-3}, std::vector<synsat::LrupReference>{7, 3, 4});
  part.proof.add(Clause{-4}, std::vector<synsat::LrupReference>{8, 1, 2});
  std::stringstream explicit_split;
  synsat::write_cube_lrup_binary(explicit_split, split);
  require(synsat::check_cnf_cube_lrup(explicit_split, original, 2) == 2,
          "valid path-conditioned cube definitions were rejected");

  // This refutes the package's own formula, but its extension contradicts
  // the supplied satisfiable CNF and is not a selector definition.
  synsat::CubeLrupCertificate unrelated;
  unrelated.base_variables = 3;
  unrelated.selectors = {{2, 3}};
  unrelated.base = {{1}, {2, 3}, {-2, -3}};
  auto& bad = unrelated.parts.emplace_back();
  bad.cubes = {0, 1};
  bad.extension = {{-1}};
  bad.proof.add(Clause{}, std::vector<synsat::LrupReference>{1, 4});
  std::stringstream unbound;
  synsat::write_cube_lrup_binary(unbound, unrelated);
  require(synsat::check_cube_lrup(unbound) == 2, "exercise an internally valid package");
  std::istringstream bound(unbound.str());
  try {
    (void)synsat::check_cnf_cube_lrup(bound, {{1}}, 1);
  } catch (const std::invalid_argument&) {
    return;
  }
  throw std::runtime_error("accepted a cube proof that does not refute the original input");
}

void split_lookahead_validation() {
  Solver s;
  s.add_clause({1, 2});
  const int split = s.select_split_variable({50}, 2, 16);
  require(split >= 1 && split <= 2 && s.variable_count() == 50,
          "lookahead failed to register a fresh assumption or returned it as a split");
  rejects_without_growth<std::invalid_argument>(s, [&] {
    s.select_split_variable({60, std::numeric_limits<int>::min()}, 2, 16);
  });
  require(s.solve({-1, 2, -50}) == Result::Sat, "split lookahead leaked an assumption");
}

void cube_respects_solver_limits() {
  synsat::CubeSearchOptions options;
  options.share = false;
  options.memory_limit_bytes = std::numeric_limits<std::uint64_t>::max();
  for (int workers : {1, 2}) {
    options.workers = workers;
    const auto result = synsat::cube_search({{-1, 2}}, 2, options,
                                            [](Solver& s) { s.set_limits(0, 1); });
    require(result.status == Result::Unknown, "cube search retried an exhausted solver limit");
  }
}

void cube_recovers_from_worker_startup_failure() {
  const Cnf cnf{{1, 2}, {1, -2}, {-1, 2}, {-1, -2}};
  synsat::CubeSearchOptions options;
  options.workers = 3;
  options.root_worker = false;
  options.share = false;
  options.memory_limit_bytes = std::numeric_limits<std::uint64_t>::max();
  std::atomic<int> configured{0};
  const auto result = synsat::cube_search(cnf, 2, options, [&](Solver& s) {
    switch (++configured) {
      case 1:
        // Hold the first solver in search until startup has worked past the
        // second worker's failure. Keep a deadline if startup regresses.
        s.set_clause_exchange([&] {
          const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
          while (configured.load() < 3 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
          return false;
        }, [] {}, 1);
        break;
      case 2:
        throw std::bad_alloc();
    }
  });
  require(result.status == Result::Unsat && configured.load() == 3 &&
              result.cube.workers_retired == 1,
          "worker allocation failure stranded cube scheduler startup");
}

// C API edge (ADV-3 F1): a count==0 or all-zero-literal clause is rejected
// as a clean no-op. It must not install an (empty) clause, must not poison
// the handle, and must leave clause_count unchanged; a genuinely non-empty
// clause carrying an embedded zero keeps the solver's strip-zero behaviour.
void c_api_empty_clause_is_clean_noop() {
  using Handle = std::unique_ptr<SynsatHandle, decltype(&synsat_destroy)>;
  {
    Handle handle(synsat_create(0), synsat_destroy);
    require(handle != nullptr, "C API create returned no handle");
    SynsatHandle* s = handle.get();
    const int dummy[] = {1, 2};
    const int zero[] = {0};
    const int zeros[] = {0, 0, 0};
    require(synsat_clause_count(s) == 0, "fresh C API handle already has clauses");
    require(synsat_add_clause(s, dummy, 0) == 0,
            "C API count=0 add (buffer) must be rejected");
    require(synsat_add_clause(s, nullptr, 0) == 0,
            "C API count=0 add (nullptr) must be rejected");
    require(synsat_clause_count(s) == 0,
            "C API count=0 add must not install a clause");
    require(synsat_add_clause(s, zero, 1) == 0,
            "C API all-zero add ({0}) must be rejected");
    require(synsat_add_clause(s, zeros, 3) == 0,
            "C API all-zero add ({0,0,0}) must be rejected");
    require(synsat_clause_count(s) == 0,
            "C API all-zero add must not install a clause");

    // The handle must stay fully usable: valid adds succeed and solve SAT.
    const int first[] = {1, 2};
    const int second[] = {-1, 2};
    require(synsat_add_clause(s, first, 2) == 1,
            "C API valid add after rejected empty adds must succeed");
    require(synsat_clause_count(s) == 1, "C API valid add did not install one clause");
    require(synsat_add_clause(s, second, 2) == 1,
            "C API second valid add after rejected empty adds must succeed");
    require(synsat_clause_count(s) == 2, "C API valid adds did not install two clauses");

    // Rejected adds interleaved with real clauses still change nothing.
    require(synsat_add_clause(s, nullptr, 0) == 0 && synsat_clause_count(s) == 2,
            "C API interleaved count=0 add changed the clause count");
    require(synsat_add_clause(s, zero, 1) == 0 && synsat_clause_count(s) == 2,
            "C API interleaved all-zero add changed the clause count");

    require(synsat_solve(s, nullptr, 0) == SYNSAT_SAT,
            "C API rejected empty adds poisoned the handle (expected SAT)");
    int model[2] = {};
    require(synsat_copy_model(s, model, 2) == 2, "C API SAT solve returned no model");
    unsigned mask = 0;
    for (int v = 0; v < 2; ++v)
      if (model[v] > 0) mask |= 1u << v;
    require(satisfies(Cnf{{1, 2}, {-1, 2}}, {}, mask),
            "C API model after rejected empty adds does not satisfy the clauses");
  }
  {
    // Embedded zero in a non-empty clause still works as {1, 2}.
    Handle handle(synsat_create(0), synsat_destroy);
    require(handle != nullptr, "C API create returned no handle (embedded zero)");
    SynsatHandle* s = handle.get();
    const int embedded[] = {1, 0, 2};
    require(synsat_add_clause(s, embedded, 3) == 1,
            "C API embedded-zero clause {1,0,2} must be accepted");
    require(synsat_clause_count(s) == 1,
            "C API embedded-zero clause must install exactly one clause");
    const int both_false[] = {-1, -2};
    require(synsat_solve(s, both_false, 2) == SYNSAT_UNSAT,
            "C API embedded-zero clause does not behave as {1,2} under {-1,-2}");
    const int one_false[] = {-1};
    require(synsat_solve(s, one_false, 1) == SYNSAT_SAT,
            "C API embedded-zero clause unexpectedly UNSAT under {-1}");
    int model[2] = {};
    require(synsat_copy_model(s, model, 2) == 2 && model[0] == -1 && model[1] == 2,
            "C API embedded-zero clause gave the wrong model under {-1}");
  }
}

// Check both the answer and the witness against the original formula, including
// clauses removed by inprocessing. Only variables 1 and 2 recur after solving.
void compare_with_enumeration() {
  std::mt19937 rng(0x5a7u);
  constexpr int variables = 6;
  for (int trial = 0; trial < 128; ++trial) {
    Solver s;
    s.enable_lrup();
    s.set_inprocessing({true, true, true, true});
    s.freeze_variable(1);
    s.freeze_variable(2);
    s.set_variable_scope(variables, {});
    Cnf cnf;
    for (int i = 0; i < 18; ++i) {
      Clause clause;
      const int width = 2 + rng() % 2;
      for (int j = 0; j < width; ++j) {
        const int v = 1 + rng() % variables;
        clause.push_back(rng() & 1u ? v : -v);
      }
      cnf.push_back(clause);
      s.add_clause(clause);
    }
    for (const auto& assumptions : Cnf{{1, 2}, {-1, 2}, {1, -2}, {-1, -2}, {}}) {
      bool sat = false;
      for (unsigned mask = 0; mask < (1u << variables) && !sat; ++mask)
        sat = satisfies(cnf, assumptions, mask);
      require(s.solve(assumptions) == (sat ? Result::Sat : Result::Unsat),
              "solver disagrees with exhaustive enumeration");
      if (sat) {
        unsigned mask = 0;
        for (int i = 0; i < variables; ++i)
          if (s.model().at(i) > 0) mask |= 1u << i;
        require(satisfies(cnf, assumptions, mask), "invalid reconstructed SAT model");
      } else {
        std::stringstream proof;
        s.write_lrup(proof);
        Clause exclusion;
        for (int lit : assumptions) exclusion.push_back(-lit);
        const auto check = synsat::check_lrup(cnf, proof, {exclusion});
        require(check.ok, "invalid incremental LRUP proof");
      }
    }
  }
}
}  // namespace

int main() try {
  elimination_guards();
  eliminate_per_round_cap();
  exchange_reapplies_assumptions();
  competitive_paths();
  cnf_cube_proof();
  split_lookahead_validation();
  cube_respects_solver_limits();
  cube_recovers_from_worker_startup_failure();
  c_api_empty_clause_is_clean_noop();
  compare_with_enumeration();
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
