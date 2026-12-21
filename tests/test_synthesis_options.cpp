// test_synthesis_options.cpp -- structural invariants for the stage-2
// synsat_synth_cli option registry (synthesis/synthesis_options.hpp,
// kSynthesisHelpTable), mirroring tests/test_synsat_options.cpp.
//
// The expected-name set below is the inventory of the hand-written
// parsers in synthesis/synthesis_cli.cpp at stage 2: every distinct
// `--name` in an `arg == "--..."` chain (117 spellings: the main parser
// chain in main() plus the multi-output-only spellings in
// run_multi_output()), plus the `--multi-output` argv[1] mode selector
// (118 entries; `-h` is an alias spelling of --help, not a separate
// entry). The parsers are unchanged in stage 2, so this set is the
// drift guard a reviewer checks when a parser flag is added: add the
// name here and in kSynthesisHelpTable together, or this test fails.
// Re-derive the set with, e.g.:
//   grep -o 'arg == "--[^"]*"' synthesis/synthesis_cli.cpp | sort -u
// (plus argv[1] == "--multi-output"). Byte-identity of --help against
// the pre-registry output is verified outside CTest (captured baseline
// diff; see the stage-2 report).
#include "synthesis_options.hpp"
#include "synthesis.hpp"

#include <algorithm>
#include <cstddef>
#include <iostream>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace {

int failures = 0;

void expect(bool condition, const char* message) {
  if (!condition) {
    std::cerr << "test_synthesis_options: FAIL: " << message << '\n';
    ++failures;
  }
}

bool contains(std::string_view haystack, std::string_view needle) {
  return haystack.find(needle) != std::string_view::npos;
}

// Sorted distinct `--name` spellings accepted by the synthesis_cli.cpp
// parsers at stage 2 (117 `arg == "--..."` spellings plus the
// --multi-output mode selector; `-h` is an alias of --help).
constexpr std::string_view kExpectedNames[] = {
      "--aiger-out",
      "--all-steps-used",
      "--auto",
      "--auto-conflicts",
      "--basis",
      "--binary-implication-simplification",
      "--blocking-literals",
      "--bound-only",
      "--cardinality",
      "--care",
      "--cegar-batch",
      "--cegar-order",
      "--cegar-refine",
      "--cegar-replay",
      "--certified-enum4",
      "--check-joined-drup",
      "--check-proofs",
      "--clause-order",
      "--clause-subsumption",
      "--cofactor-reader-caps",
      "--colex-fanins",
      "--complexity-bounds",
      "--component-support-bound",
      "--conflict-budget",
      "--conflict-limit",
      "--construct-only",
      "--constructive",
      "--constructive-attempts",
      "--constructive-extra-gates",
      "--cube-core-skip",
      "--cube-depth",
      "--cube-hard-first",
      "--cube-lrup",
      "--cube-share",
      "--cube-share-live",
      "--cube-share-size",
      "--cube-split-factor",
      "--cube-split-levels",
      "--cube-split-min-seconds",
      "--cubes",
      "--dynamic-simulation-vars",
      "--elimination-max-slack",
      "--essential-input-coverage",
      "--factored-mux",
      "--fanout-elimination-bound",
      "--fence-topology",
      "--fence-workers",
      "--filter-fences",
      "--first-gate-bounds",
      "--full-noreapply",
      "--help",
      "--initial-polarity",
      "--initial-rows",
      "--initial-variable-order",
      "--inprocess",
      "--light-conflicts",
      "--lrup-binary-prefix",
      "--lrup-prefix",
      "--math-certificate",
      "--math-certificate-db",
      "--max",
      "--monotone",
      "--multi-output",
      "--n",
      "--no-all-steps-used",
      "--no-basic-and-absorption",
      "--no-basic-noreapply",
      "--no-basic-or-absorption",
      "--no-blocking-literals",
      "--no-cegar",
      "--no-clause-minimization",
      "--no-colex-fanins",
      "--no-cube-hard-defaults",
      "--no-cube-reuse",
      "--no-cube-split",
      "--no-operator-order",
      "--no-shrink",
      "--no-symgroup",
      "--no-symvar",
      "--no-truth-table-ops",
      "--operator-order",
      "--pairwise-threshold",
      "--portfolio",
      "--portfolio-diversify-restarts",
      "--preallocate-simulation-vars",
      "--prefix-colex",
      "--proof-prefix",
      "--proof-timing",
      "--prune-output-canalization",
      "--quadratic-profile-bound",
      "--reader-subsets",
      "--recursive-constructive",
      "--recursive-gate-elimination",
      "--reduce",
      "--reduce-increment",
      "--reduce-interval",
      "--residual-frontier",
      "--restart",
      "--reuse-cegar-rows",
      "--search-profile",
      "--seed",
      "--shrink",
      "--signed-paths",
      "--signed-reconvergence-noreapply",
      "--single-reader-constraints",
      "--start",
      "--symgroup",
      "--symmetry-limit",
      "--symvar",
      "--synthesis-branching",
      "--table-file",
      "--target",
      "--time-limit",
      "--trace-cnf",
      "--trust-archived-bounds",
      "--truth-table-ops",
      "--tt",
      "--witness-cache",
};

const SynthesisOption* find_entry(std::string_view name) {
  for (const auto& e : kSynthesisHelpTable)
    if (e.name == name) return &e;
  return nullptr;
}

}  // namespace

int main() {
  const auto& table = kSynthesisHelpTable;

  // Exact parser-name inventory, no duplicates.
  std::vector<std::string_view> got;
  got.reserve(table.size());
  for (const auto& e : table) got.push_back(e.name);
  std::sort(got.begin(), got.end());
  expect(std::adjacent_find(got.begin(), got.end()) == got.end(),
         "duplicate names in kSynthesisHelpTable");
  expect(got.size() == std::size(kExpectedNames),
         "kSynthesisHelpTable size differs from the parser inventory");
  for (std::size_t i = 0; i < got.size() && i < std::size(kExpectedNames); ++i)
    expect(got[i] == kExpectedNames[i],
           "kSynthesisHelpTable names differ from the parser inventory");

  // Per-entry field invariants.
  for (const auto& e : table) {
    expect(e.name.size() > 2 && e.name.substr(0, 2) == "--",
           "entry name is not a --flag spelling");
    expect(!e.help.empty(), "entry help text is empty");
    expect(!contains(e.help, "\n"), "entry help text contains a newline");
    expect(!contains(e.default_display, "\n"),
           "default_display contains a newline");
    expect(!contains(e.usage_piece, "\n"), "usage_piece contains a newline");
    expect(!contains(e.multi_usage_piece, "\n"),
           "multi_usage_piece contains a newline");
    expect(!contains(e.help_piece, "\n"), "help_piece contains a newline");
    const bool action_only = (e.name == "--help" || e.name == "--multi-output");
    expect(action_only || !e.default_display.empty(),
           "default_display empty for a non-action flag");
    if (e.arg_kind == SynthesisOptionArgKind::kNone) {
      expect(e.arg_display.empty(), "kNone entry carries an arg_display");
    } else {
      expect(!e.arg_display.empty(), "arg-taking entry has no arg_display");
    }
    expect(!synthesis_option_arg_kind_name(e.arg_kind).empty(),
           "arg kind name is empty");
    expect(!synthesis_option_scope_name(e.scope).empty(),
           "scope name is empty");
    // usage_piece / usage_order and multi pair must be present or absent
    // together (likewise section / help_piece / section_order).
    expect(e.usage_piece.empty() == (e.usage_order < 0),
           "usage_piece and usage_order disagree");
    expect(e.multi_usage_piece.empty() == (e.multi_usage_order < 0),
           "multi_usage_piece and multi_usage_order disagree");
    expect(e.section.empty() == e.help_piece.empty(),
           "section and help_piece disagree");
    expect(e.help_piece.empty() == (e.section_order < 0),
           "help_piece and section_order disagree");
  }

  // Scope inventory: 110 main-only, 5 multi-only, 2 both (--n/--max),
  // 1 mode selector (--multi-output). Multi-only entries all consume a
  // value (the multi-output loop reads a value for every flag).
  {
    int n_main = 0, n_multi = 0, n_both = 0, n_mode = 0;
    for (const auto& e : table) {
      switch (e.scope) {
        case SynthesisOptionScope::kMain: ++n_main; break;
        case SynthesisOptionScope::kMulti: ++n_multi; break;
        case SynthesisOptionScope::kBoth: ++n_both; break;
        case SynthesisOptionScope::kMode: ++n_mode; break;
      }
      if (e.scope == SynthesisOptionScope::kMulti)
        expect(e.arg_kind != SynthesisOptionArgKind::kNone,
               "multi-only entry consumes no argument");
    }
    expect(n_main == 110, "unexpected number of main-only entries");
    expect(n_multi == 5, "unexpected number of multi-only entries");
    expect(n_both == 2, "unexpected number of both-parser entries");
    expect(n_mode == 1, "unexpected number of mode-selector entries");
    const auto* mode = find_entry("--multi-output");
    expect(mode != nullptr && mode->scope == SynthesisOptionScope::kMode,
           "--multi-output is not the mode selector");
    const auto* nn = find_entry("--n");
    const auto* mx = find_entry("--max");
    expect(nn != nullptr && nn->scope == SynthesisOptionScope::kBoth,
           "--n is not a both-parser entry");
    expect(mx != nullptr && mx->scope == SynthesisOptionScope::kBoth,
           "--max is not a both-parser entry");
    // The -h alias is noted on --help (mirroring --stats=json), not a
    // separate entry.
    const auto* help = find_entry("--help");
    expect(help != nullptr && contains(help->help, "-h"),
           "--help entry does not note the -h alias");
  }

  // Main usage orders are a contiguous 0..N-1 range (106 pieces at
  // stage 2); multi-output usage orders likewise (8 pieces).
  {
    std::vector<int> orders;
    for (const auto& e : table)
      if (e.usage_order >= 0) orders.push_back(e.usage_order);
    std::sort(orders.begin(), orders.end());
    expect(orders.size() == 106, "unexpected number of main usage pieces");
    for (std::size_t i = 0; i < orders.size(); ++i)
      expect(orders[i] == static_cast<int>(i), "usage_order is not contiguous");

    std::vector<int> multi_orders;
    for (const auto& e : table)
      if (e.multi_usage_order >= 0) multi_orders.push_back(e.multi_usage_order);
    std::sort(multi_orders.begin(), multi_orders.end());
    expect(multi_orders.size() == 8, "unexpected number of multi usage pieces");
    for (std::size_t i = 0; i < multi_orders.size(); ++i)
      expect(multi_orders[i] == static_cast<int>(i),
             "multi_usage_order is not contiguous");
  }
  expect(!kSynthesisHelpSections.empty(), "no help sections");

  // Each section's piece orders are contiguous and every section is used;
  // every entry section names a defined section.
  {
    std::set<std::string_view> section_ids;
    for (const auto& s : kSynthesisHelpSections) {
      expect(!s.id.empty(), "empty section id");
      expect(section_ids.insert(s.id).second, "duplicate section id");
      expect(!contains(s.prefix, "\n") && !contains(s.suffix, "\n"),
             "section prefix/suffix contains a newline");
      std::vector<int> orders;
      for (const auto& e : table)
        if (e.section == s.id) orders.push_back(e.section_order);
      expect(!orders.empty(), "help section has no pieces");
      std::sort(orders.begin(), orders.end());
      for (std::size_t i = 0; i < orders.size(); ++i)
        expect(orders[i] == static_cast<int>(i),
               "section_order is not contiguous within its section");
    }
    expect(kSynthesisHelpSections.size() == 3, "unexpected section count");
    for (const auto& e : table)
      if (!e.section.empty())
        expect(section_ids.count(e.section) != 0,
               "entry section is not defined in kSynthesisHelpSections");
  }

  // Generated --help shape: the byte-identity check against the
  // pre-registry baseline lives outside this test, but the structural
  // anchors must hold.
  const std::string help = synthesis_help_text();
  expect(help.rfind("usage: synsat_synth --n N (--tt HEX", 0) == 0,
         "--help does not start with the main usage synopsis");
  expect(contains(help, " [--synthesis-branching]\n"),
         "--help lacks the end of the main synopsis");
  expect(contains(help, "       --cube-share-live enables adaptive clause "
                        "exchange during reusable cube solves.\n"),
         "--help lacks the cube-share-live note");
  expect(contains(help, "       synsat_synth --multi-output --n N "
                        "--target HEX[/CARE] [--target HEX[/CARE] ...] --max K"),
         "--help lacks the multi-output synopsis");
  expect(contains(help, "truth-table bit t is the target value at assignment "
                        "row t; input i is bit i of t.\n"),
         "--help lacks the truth-table line");
  expect(contains(help, "--start must be a proved lower bound"),
         "--help lacks the --start note");
  expect(contains(help, "--aiger-out FILE writes a SAT witness"),
         "--help lacks the --aiger-out note");
  expect(!help.empty() && help.back() == '\n', "--help is not newline-terminated");
  expect(std::count(help.begin(), help.end(), '\n') == 6,
         "--help does not have the expected 6 lines");
  for (const auto& e : table) {
    if (!e.usage_piece.empty())
      expect(contains(help, e.usage_piece), "usage_piece missing from --help");
    if (!e.multi_usage_piece.empty())
      expect(contains(help, e.multi_usage_piece),
             "multi_usage_piece missing from --help");
    if (!e.help_piece.empty())
      expect(contains(help, e.help_piece), "help_piece missing from --help");
  }

  // Flags absent from --help text (substring): exactly the five
  // baseline omissions pinned at stage 2 (every other flag appears in
  // a synopsis or a prose section). Adding one of these to --help is a
  // deliberate, reviewed change: update this set (and the
  // captured-baseline diff) together.
  {
    std::vector<std::string_view> absent;
    for (const auto& e : table)
      if (!contains(help, e.name)) absent.push_back(e.name);
    std::sort(absent.begin(), absent.end());
    const std::vector<std::string_view> expected_absent = {
        "--blocking-literals", "--help", "--no-cube-reuse",
        "--no-operator-order", "--no-shrink"};
    expect(absent == expected_absent,
           "set of flags absent from --help differs from the stage-2 baseline");
  }

  // R9 (F8): trust-tier derivation pins. Tier per bound/search condition:
  // archived floor in non-proof mode -> bound-conditional; proof mode ->
  // proof-backed (the archived floor is bypassed there); plain search ->
  // search-conditional; undecided -> unknown.
  {
    using synsat::AigStatus;
    using synsat::SynthTrustTier;
    expect(std::string_view(synsat::synth_trust_tier_name(SynthTrustTier::ProofBacked)) ==
               "proof-backed",
           "proof-backed tier name changed");
    expect(std::string_view(synsat::synth_trust_tier_name(SynthTrustTier::BoundConditional)) ==
               "bound-conditional",
           "bound-conditional tier name changed");
    expect(std::string_view(
               synsat::synth_trust_tier_name(SynthTrustTier::SearchConditional)) ==
               "search-conditional",
           "search-conditional tier name changed");
    expect(std::string_view(synsat::synth_trust_tier_name(SynthTrustTier::Unknown)) ==
               "unknown",
           "unknown tier name changed");
    expect(synsat::synth_budget_trust_tier(AigStatus::Unknown, true) ==
               SynthTrustTier::Unknown,
           "unknown budget not tiered unknown");
    expect(synsat::synth_budget_trust_tier(AigStatus::Sat, false) ==
               SynthTrustTier::ProofBacked,
           "simulation-checked SAT budget not proof-backed");
    expect(synsat::synth_budget_trust_tier(AigStatus::Unsat, true) ==
               SynthTrustTier::ProofBacked,
           "proof-mode UNSAT budget not proof-backed");
    expect(synsat::synth_budget_trust_tier(AigStatus::Unsat, false) ==
               SynthTrustTier::SearchConditional,
           "unchecked UNSAT budget not search-conditional");
    expect(synsat::synth_minimum_trust_tier(AigStatus::Sat, false, false) ==
               SynthTrustTier::SearchConditional,
           "plain minimum not search-conditional");
    expect(synsat::synth_minimum_trust_tier(AigStatus::Sat, false, true) ==
               SynthTrustTier::BoundConditional,
           "archived-floor minimum not bound-conditional");
    expect(synsat::synth_minimum_trust_tier(AigStatus::Unsat, false, true) ==
               SynthTrustTier::BoundConditional,
           "archived-floor UNSAT range not bound-conditional");
    expect(synsat::synth_minimum_trust_tier(AigStatus::Sat, true, true) ==
               SynthTrustTier::ProofBacked,
           "proof mode must bypass the archived floor");
    expect(synsat::synth_minimum_trust_tier(AigStatus::Sat, true, false) ==
               SynthTrustTier::ProofBacked,
           "proof-mode minimum not proof-backed");
    expect(synsat::synth_minimum_trust_tier(AigStatus::Unknown, false, true) ==
               SynthTrustTier::Unknown,
           "undecided minimum not unknown");
    expect(synsat::synth_bound_trust_tier(true, true) == SynthTrustTier::ProofBacked,
           "certified math bound not proof-backed");
    expect(synsat::synth_bound_trust_tier(false, true) ==
               SynthTrustTier::BoundConditional,
           "archived bound not bound-conditional");
    expect(synsat::synth_bound_trust_tier(false, false) ==
               SynthTrustTier::SearchConditional,
           "unchecked structural bound not search-conditional");
  }

  // R9 (F9): fail-closed pin of symmetry_options_proved_compatible against
  // every pruning-related AigOptions field. The sizeof/offsetof asserts
  // make adding ANY field to AigOptions fail here until the new field is
  // classified below (outside the proved scope, or inside with a reason);
  // a future pruning option therefore cannot silently become compatible
  // with the symvar/signed-symmetry proof.
  {
    static_assert(sizeof(synsat::AigOptions) == 360,
                  "AigOptions layout changed: classify the new field in the "
                  "symmetry-scope pin in test_synthesis_options.cpp");
    static_assert(offsetof(synsat::AigOptions, conflict_budget) == 352,
                  "AigOptions layout changed: classify the new field in the "
                  "symmetry-scope pin in test_synthesis_options.cpp");
    const synsat::AigOptions base;
    expect(synsat::symmetry_options_proved_compatible(base),
           "default options reported outside the proved symmetry scope");
    const auto outside = [](const char* name, auto mutate) {
      synsat::AigOptions options;
      mutate(options);
      expect(!synsat::symmetry_options_proved_compatible(options), name);
    };
    const auto inside = [](const char* name, auto mutate) {
      synsat::AigOptions options;
      mutate(options);
      expect(synsat::symmetry_options_proved_compatible(options), name);
    };
    // Opt-in pruning rules the symvar proof does not cover.
    outside("monotone basis outside symvar proof scope",
            [](synsat::AigOptions& o) { o.monotone = true; });
    outside("Percy operator order outside symvar proof scope",
            [](synsat::AigOptions& o) {
              o.operator_order_policy = synsat::OperatorOrderPolicy::PercyAig;
            });
    outside("full no-reapplication outside symvar proof scope",
            [](synsat::AigOptions& o) { o.full_no_reapplication = true; });
    outside("output canalization outside symvar proof scope",
            [](synsat::AigOptions& o) { o.prune_output_canalization = true; });
    outside("cofactor reader caps outside symvar proof scope",
            [](synsat::AigOptions& o) { o.cofactor_reader_caps = true; });
    outside("residual frontier outside symvar proof scope",
            [](synsat::AigOptions& o) { o.residual_frontier = true; });
    outside("recursive gate elimination outside symvar proof scope",
            [](synsat::AigOptions& o) { o.recursive_gate_elimination = true; });
    outside("single-reader constraints outside symvar proof scope",
            [](synsat::AigOptions& o) { o.single_reader_constraints = true; });
    outside("essential-input coverage outside symvar proof scope",
            [](synsat::AigOptions& o) { o.essential_input_coverage = true; });
    outside("signed-path constraints outside symvar proof scope",
            [](synsat::AigOptions& o) { o.signed_path_constraints = true; });
    outside("signed-reconvergence no-reapplication outside symvar proof scope",
            [](synsat::AigOptions& o) {
              o.signed_reconvergence_no_reapplication = true;
            });
    // Inside the proved scope: subsets of the default breaks (the proof
    // covers any subset), encoding-only choices (same solution set),
    // search-strategy knobs, and independently sound floors.
    inside("operator order off is a subset of the proved breaks",
           [](synsat::AigOptions& o) { o.operator_order = false; });
    inside("colex off is a subset of the proved breaks",
           [](synsat::AigOptions& o) { o.colex_fanins = false; });
    inside("all-steps-used off is a subset of the proved breaks",
           [](synsat::AigOptions& o) { o.all_steps_used = false; });
    inside("basic breaks off are a subset of the proved breaks",
           [](synsat::AigOptions& o) {
             o.basic_no_reapplication = false;
             o.basic_and_absorption = false;
             o.basic_or_absorption = false;
           });
    inside("truth-table operators are encoding-only",
           [](synsat::AigOptions& o) { o.truth_table_operators = 1; });
    inside("factored mux is encoding-only",
           [](synsat::AigOptions& o) { o.factored_mux = true; });
    inside("prefix colex is encoding-only",
           [](synsat::AigOptions& o) { o.prefix_colex = true; });
    inside("exactly-one policy is encoding-only",
           [](synsat::AigOptions& o) {
             o.exactly_one = synsat::ExactlyOnePolicy::Native;
           });
    inside("clause insertion order is encoding-only",
           [](synsat::AigOptions& o) {
             o.clause_insertion_order = synsat::ClauseInsertionOrder::ShortFirst;
           });
    inside("first-gate bounds rest on certified floors",
           [](synsat::AigOptions& o) { o.first_gate_bounds = true; });
    inside("fanout elimination bound is a sound floor",
           [](synsat::AigOptions& o) { o.fanout_elimination_bound = true; });
    inside("complexity bounds are a sound floor",
           [](synsat::AigOptions& o) { o.complexity_bounds = true; });
    inside("archived bounds affect only the reported floor",
           [](synsat::AigOptions& o) { o.trust_archived_bounds = true; });
    inside("fence filtering is fence-only (encoder fence gate is separate)",
           [](synsat::AigOptions& o) { o.filter_impossible_fences = true; });
    inside("forced symvar does not change the scope predicate",
           [](synsat::AigOptions& o) { o.symmetric_input_order = 1; });
    inside("forced symgroup does not change the scope predicate",
           [](synsat::AigOptions& o) { o.signed_symmetry_order = 1; });
    inside("solver heuristics do not change the solution set",
           [](synsat::AigOptions& o) {
             o.synthesis_branching = true;
             o.clause_subsumption = true;
             o.binary_implication_simplification = true;
             o.inprocess = true;
             o.clause_shrinking = true;
             o.blocking_literals = false;
             o.clause_minimization = false;
           });
    inside("CEGAR/cube/portfolio knobs are search strategy only",
           [](synsat::AigOptions& o) {
             o.cegar = false;
             o.cube_workers = 4;
             o.portfolio_workers = 2;
             o.search_profile = synsat::SearchProfile::Light;
             o.constructive = true;
           });
    inside("elimination parameters alone enable no restriction",
           [](synsat::AigOptions& o) {
             o.elimination_max_slack = 5;
             o.max_reader_subset_size = 3;
           });

    // Effective application (auto resolution + fence gate) and scope names.
    const auto default_scope = synsat::synth_symmetry_scope(base, false);
    expect(default_scope.symmetric_input_order_applied &&
               default_scope.signed_symmetry_order_applied &&
               default_scope.options_proved_compatible &&
               !default_scope.topology_fence,
           "default symmetry scope not applied inside the proved scope");
    expect(std::string_view(synsat::synth_symmetry_scope_name(default_scope)) ==
               "proved-compatible",
           "default symmetry scope not named proved-compatible");
    {
      synsat::AigOptions forced = base;
      forced.signed_symmetry_order = 1;
      forced.residual_frontier = true;
      const auto scope = synsat::synth_symmetry_scope(forced, false);
      expect(!scope.symmetric_input_order_applied &&
                 scope.signed_symmetry_order_applied &&
                 !scope.options_proved_compatible,
           "forced symgroup outside the proved scope misreported");
      expect(std::string_view(synsat::synth_symmetry_scope_name(scope)) == "unproved",
             "forced outside-scope symmetry not named unproved");
    }
    {
      synsat::AigOptions off = base;
      off.symmetric_input_order = 0;
      off.signed_symmetry_order = 0;
      const auto scope = synsat::synth_symmetry_scope(off, false);
      expect(!scope.symmetric_input_order_applied &&
                 !scope.signed_symmetry_order_applied &&
                 std::string_view(synsat::synth_symmetry_scope_name(scope)) == "off",
           "disabled symmetry not reported off");
    }
    {
      const auto fence_scope = synsat::synth_symmetry_scope(base, true);
      expect(!fence_scope.symmetric_input_order_applied &&
                 !fence_scope.signed_symmetry_order_applied &&
                 fence_scope.options_proved_compatible &&
                 std::string_view(synsat::synth_symmetry_scope_name(fence_scope)) ==
                     "off",
             "auto symmetry under a topology fence not reported off");
      synsat::AigOptions forced = base;
      forced.symmetric_input_order = 1;
      const auto forced_fence = synsat::synth_symmetry_scope(forced, true);
      expect(forced_fence.symmetric_input_order_applied &&
                 std::string_view(synsat::synth_symmetry_scope_name(forced_fence)) ==
                     "unproved",
             "forced symmetry under a topology fence not reported unproved");
    }
  }

  if (failures != 0) {
    std::cerr << "test_synthesis_options: " << failures << " check(s) failed\n";
    return 1;
  }
  std::cout << "test_synthesis_options: ok (" << table.size() << " entries, "
            << kSynthesisHelpSections.size() << " sections)\n";
  return 0;
}
