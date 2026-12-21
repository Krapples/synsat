#include "synthesis.hpp"
#include "aiger_export.hpp"
#include "complexity_bounds.hpp"
#include "constructive.hpp"
#include "cube_certificate.hpp"
#include "drup_check.hpp"
#include "lrup_binary.hpp"
#include "lrup_check.hpp"
#include "lrup_proof.hpp"
#include "math_certificate.hpp"
#include "math_certificate_store.hpp"
#include "multi_synthesis.hpp"
#include "synthesis_options.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <optional>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

// Strict decimal: digits only, full consumption. (stoull accepted a leading
// '-' by wraparound and trailing garbage was only caught by the used check;
// callers that skipped the check inherited both.)
std::uint64_t parse_u64(const std::string& text) {
  if (text.empty() ||
      !std::all_of(text.begin(), text.end(), [](unsigned char c) { return c >= '0' && c <= '9'; }))
    throw std::invalid_argument("invalid nonnegative integer: " + text);
  unsigned long long value = 0;
  const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
  if (parsed.ec != std::errc{})
    throw std::invalid_argument("invalid nonnegative integer: " + text);
  return static_cast<std::uint64_t>(value);
}

// Strict finite double: full consumption, no inf/nan spellings.
double parse_double(const std::string& text) {
  double value = 0.0;
  const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
  if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() ||
      !std::isfinite(value))
    throw std::invalid_argument("invalid number: " + text);
  return value;
}

// Truth tables and care masks are documented as HEX. Base 0 parsed "10" as
// decimal (a different function, silently) and rejected "ff"; base 16 still
// accepts an optional 0x prefix.
std::uint64_t parse_hex_u64(const std::string& text) {
  std::size_t used = 0;
  const unsigned long long value = std::stoull(text, &used, 16);
  if (used != text.size()) throw std::invalid_argument("invalid hex integer: " + text);
  return static_cast<std::uint64_t>(value);
}

int parse_int(const std::string& text) {
  std::size_t used = 0;
  const int value = std::stoi(text, &used, 10);
  if (used != text.size()) throw std::invalid_argument("invalid integer: " + text);
  return value;
}

std::vector<int> parse_int_list(const std::string& text) {
  std::vector<int> values;
  std::stringstream input(text);
  std::string item;
  while (std::getline(input, item, ',')) {
    if (item.empty()) throw std::invalid_argument("empty item in comma-separated integer list");
    values.push_back(parse_int(item));
  }
  if (values.empty()) throw std::invalid_argument("integer list must not be empty");
  return values;
}

std::string json_escape(const std::string& text) {
  std::ostringstream out;
  for (unsigned char ch : text) {
    if (ch == '"' || ch == '\\') out << '\\' << ch;
    else if (ch == '\n') out << "\\n";
    else if (ch == '\r') out << "\\r";
    else if (ch == '\t') out << "\\t";
    else out << ch;
  }
  return out.str();
}

// R9 (F8+F9): additive trust-tier + applied-symmetry fields on synth JSON.
// Appended at the end of each JSON object so existing fields keep their
// positions. Symmetry scope is reported for the main search mode; lines
// that do not run the symmetry-ordered encoding (bounds, constructive)
// pass applied=false scopes built from the options predicate.
void append_trust_tier_json(synsat::SynthTrustTier tier) {
  std::cout << ",\"trust_tier\":\"" << synsat::synth_trust_tier_name(tier) << '"';
}

void append_symmetry_scope_json(const synsat::SynthSymmetryScope& scope) {
  std::cout << ",\"symmetry_scope\":\"" << synsat::synth_symmetry_scope_name(scope)
            << "\",\"symmetry_options_proved_compatible\":"
            << (scope.options_proved_compatible ? "true" : "false")
            << ",\"symmetric_input_order_applied\":"
            << (scope.symmetric_input_order_applied ? "true" : "false")
            << ",\"signed_symmetry_order_applied\":"
            << (scope.signed_symmetry_order_applied ? "true" : "false");
}

void append_synth_trust_json(synsat::SynthTrustTier tier,
                             const synsat::SynthSymmetryScope& scope) {
  append_trust_tier_json(tier);
  append_symmetry_scope_json(scope);
}

void write_cnf(const std::string& path, int variables,
               const std::vector<std::vector<int>>& clauses) {
  // Binary mode: CNF bytes (LF line endings) must be platform-identical;
  // text mode would emit CRLF on Windows and break encoding-identity hashes.
  std::ofstream output(path, std::ios::binary);
  if (!output) throw std::runtime_error("cannot open CNF output: " + path);
  output << "p cnf " << variables << ' ' << clauses.size() << '\n';
  for (const auto& clause : clauses) {
    for (int literal : clause) output << literal << ' ';
    output << "0\n";
  }
  output.close();
  if (!output) throw std::runtime_error("cannot finish CNF output: " + path);
}

// --aiger-out: write a SAT/constructive witness as ASCII AIGER (.aag).
// Constant witnesses carry output_node == -1 and use the constant form.
void write_witness_aiger(const std::string& path, int n,
                         const std::vector<synsat::AigGate>& gates,
                         bool output_is_constant, int constant_value,
                         int output_node, bool output_inverted) {
  const std::string text = output_is_constant
      ? synsat::format_aiger_aag_constant(n, constant_value)
      : synsat::format_aiger_aag(n, gates, output_node, output_inverted);
  synsat::write_aiger_aag(path, text);
}

void print_usage() {
  // Stage-2 option registry: --help is assembled from kSynthesisHelpTable
  // in synthesis/synthesis_options.hpp (byte-identical to the former
  // literals; the parsers below remain authoritative and unchanged).
  std::cerr << synthesis_help_text();
}

int run_multi_output(int argc, char** argv) {
  int inputs = -1;
  int budget = -1;
  std::uint64_t conflict_limit = 0;
  bool component_support_bound = false;
  bool quadratic_profile_bound = false;
  auto basis = synsat::MultiBasis::FreeComplement;
  std::vector<std::string> target_strings;
  for (int i = 2; i < argc; ++i) {
    const std::string arg = argv[i];
    if (++i == argc) throw std::invalid_argument("missing value for " + arg);
    const std::string value = argv[i];
    if (arg == "--n") inputs = parse_int(value);
    else if (arg == "--max") budget = parse_int(value);
    else if (arg == "--target") target_strings.push_back(value);
    else if (arg == "--conflict-limit" && !value.empty() && value.front() != '-')
      conflict_limit = parse_u64(value);
    else if (arg == "--component-support-bound" && value == "true")
      component_support_bound = true;
    else if (arg == "--quadratic-profile-bound" && value == "true")
      quadratic_profile_bound = true;
    else if (arg == "--basis" && value == "free-complement")
      basis = synsat::MultiBasis::FreeComplement;
    else if (arg == "--basis" && value == "counted-not")
      basis = synsat::MultiBasis::CountedNot;
    else throw std::invalid_argument("unsupported multi-output option: " + arg + " " + value);
  }
  if (inputs < 0 || inputs > 6) throw std::invalid_argument("--n must be between 0 and 6");
  const auto full = inputs == 6 ? ~std::uint64_t(0) : (std::uint64_t(1) << (1 << inputs)) - 1;
  std::vector<synsat::MultiTarget> targets;
  for (const auto& target : target_strings) {
    const auto slash = target.find('/');
    targets.push_back({parse_hex_u64(target.substr(0, slash)),
        slash == std::string::npos ? full : parse_hex_u64(target.substr(slash + 1))});
  }
  const auto result = synsat::synthesize_multi(inputs, targets, basis, budget, conflict_limit,
                                               component_support_bound,
                                               quadratic_profile_bound);
  const char* status = result.status == synsat::Result::Sat ? "SAT" :
                       result.status == synsat::Result::Unsat ? "UNSAT_WITHIN_RANGE" : "UNKNOWN";
  // Multi-output search emits no certificates and trusts no archived
  // bounds: decided verdicts are search-conditional, undecided unknown.
  const auto multi_tier = synsat::synth_minimum_trust_tier(
      result.status == synsat::Result::Sat ? synsat::AigStatus::Sat
      : result.status == synsat::Result::Unsat ? synsat::AigStatus::Unsat
                                               : synsat::AigStatus::Unknown,
      false, false);
  std::cout << "{\"final\":\"" << status << "\",\"n\":" << inputs
            << ",\"basis\":\"" << (basis == synsat::MultiBasis::CountedNot ?
                                      "counted-not" : "free-complement")
            << "\",\"lower_bound\":" << result.lower_bound
            << ",\"initial_lower_bound\":" << result.initial_lower_bound
            << ",\"sat_calls\":" << result.sat_calls
            << ",\"conflicts\":" << result.conflicts
            << ",\"component_support_bound\":" << (component_support_bound ? "true" : "false")
            << ",\"quadratic_profile_bound\":" << (quadratic_profile_bound ? "true" : "false");
  append_trust_tier_json(multi_tier);
  if (result.status == synsat::Result::Sat) {
    std::cout << ",\"steps\":" << result.witness.gates.size() << ",\"gates\":[";
    bool comma = false;
    for (const auto& gate : result.witness.gates) {
      if (comma) std::cout << ',';
      std::cout << '[' << gate.left << ',' << gate.right << ']';
      comma = true;
    }
    std::cout << "],\"outputs\":[";
    for (std::size_t i = 0; i < targets.size(); ++i) {
      if (i) std::cout << ',';
      std::cout << result.witness.outputs[i];
    }
    std::cout << "],\"targets\":[";
    for (std::size_t i = 0; i < targets.size(); ++i) {
      if (i) std::cout << ',';
      std::cout << "[\"" << std::hex << targets[i].truth << "\",\"" << targets[i].care
                << std::dec << "\"]";
    }
    std::cout << ']';
  }
  std::cout << "}\n";
  return 0;
}

} // namespace

int main(int argc, char** argv) {
  try {
    if (argc > 1 && std::string(argv[1]) == "--multi-output")
      return run_multi_output(argc, argv);
    int n = -1;
    int start = -1;
    int max_budget = -1;
    int initial_rows = 4;
    std::uint64_t seed = 0;
    bool have_tt = false;
    std::uint64_t truth_bits = 0;
    std::uint64_t care_bits = 0;
    // Alternative to --tt/--care for up to 16 inputs: one "ROW VALUE" line per
    // cared row (ROW decimal or 0x-hex, VALUE 0/1); unlisted rows are don't-care.
    std::string table_file;
    bool have_care = false;
    bool fence_topology = false;
    bool bound_only = false;
    bool construct_only = false;
    // --auto: interleave several solver configurations Levin-style on each
    // budget (doubling time slices), so no early ranking has to be trusted.
    bool auto_mode = false;
    std::uint64_t auto_conflicts = 20000;
    // --time-limit S: after each UNSAT budget, extrapolate the next budget's
    // time from the growth of the last two and stop early if it would end past S.
    double time_limit = 0.0;
    std::string proof_prefix;
    std::string lrup_prefix;
    std::string lrup_binary_prefix;
    std::string aiger_out_path;
    std::string math_certificate_path;
    std::string math_certificate_db;
    bool certified_enum4 = false;
    // --check-proofs: check every UNSAT budget's certificate with the
    // independent checker (drup_check.cpp) before reporting it. Implied by
    // --auto with proofs: a budget counts as decided only once its certificate checks.
    bool check_proofs = false;
    bool cube_lrup = false;
    bool check_joined_drup = false;
    std::string trace_cnf_prefix;
    synsat::AigOptions options;

    for (int index = 1; index < argc; ++index) {
      const std::string arg = argv[index];
      auto take_value = [&](const char* name) -> std::string {
        if (index + 1 >= argc) {
          throw std::invalid_argument(std::string("missing value after ") + name);
        }
        return argv[++index];
      };
      if (arg == "--help" || arg == "-h") {
        print_usage();
        return 0;
      } else if (arg == "--n") {
        n = parse_int(take_value("--n"));
      } else if (arg == "--tt") {
        truth_bits = parse_hex_u64(take_value("--tt"));
        have_tt = true;
      } else if (arg == "--care") {
        care_bits = parse_hex_u64(take_value("--care"));
        have_care = true;
      } else if (arg == "--table-file") {
        table_file = take_value("--table-file");
        have_tt = true;
      } else if (arg == "--start") {
        start = parse_int(take_value("--start"));
      } else if (arg == "--max") {
        max_budget = parse_int(take_value("--max"));
      } else if (arg == "--initial-rows") {
        initial_rows = parse_int(take_value("--initial-rows"));
      } else if (arg == "--seed") {
        seed = parse_u64(take_value("--seed"));
      } else if (arg == "--cegar-order") {
        const std::string order = take_value("--cegar-order");
        if (order == "random") options.cegar_row_policy = synsat::CegarRowPolicy::SeededRandom;
        else if (order == "first") options.cegar_row_policy = synsat::CegarRowPolicy::FirstCounterexample;
        else if (order == "diverse") options.cegar_row_policy = synsat::CegarRowPolicy::Diverse;
        else if (order == "information-gain") options.cegar_row_policy = synsat::CegarRowPolicy::InformationGain;
        else throw std::invalid_argument("unknown CEGAR row order: " + order);
      } else if (arg == "--reuse-cegar-rows") {
        options.reuse_cegar_rows_across_budgets = true;
      } else if (arg == "--cegar-refine") {
        const std::string policy = take_value("--cegar-refine");
        if (policy == "single") options.cegar_refinement = synsat::CegarRefinement::Single;
        else if (policy == "batch") options.cegar_refinement = synsat::CegarRefinement::Batch;
        else if (policy == "all") options.cegar_refinement = synsat::CegarRefinement::AllFailing;
        else if (policy == "adaptive") options.cegar_refinement = synsat::CegarRefinement::Adaptive;
        else throw std::invalid_argument("unknown CEGAR refinement policy: " + policy);
      } else if (arg == "--cegar-batch") {
        options.cegar_batch_size = parse_int(take_value("--cegar-batch"));
      } else if (arg == "--cegar-replay") {
        options.cegar_replay_rows = parse_int_list(take_value("--cegar-replay"));
      } else if (arg == "--trace-cnf") {
        trace_cnf_prefix = take_value("--trace-cnf");
        options.trace_cegar_cnf = true;
      } else if (arg == "--preallocate-simulation-vars") {
        options.preallocate_simulation_variables = true;
      } else if (arg == "--dynamic-simulation-vars") {
        options.preallocate_simulation_variables = false;
      } else if (arg == "--clause-order") {
        const std::string order = take_value("--clause-order");
        if (order == "original") options.clause_insertion_order = synsat::ClauseInsertionOrder::Original;
        else if (order == "short-first") options.clause_insertion_order = synsat::ClauseInsertionOrder::ShortFirst;
        else if (order == "long-first") options.clause_insertion_order = synsat::ClauseInsertionOrder::LongFirst;
        else if (order == "lexicographic") options.clause_insertion_order = synsat::ClauseInsertionOrder::Lexicographic;
        else throw std::invalid_argument("unknown clause order: " + order);
      } else if (arg == "--cardinality") {
        const std::string policy = take_value("--cardinality");
        if (policy == "sequential") options.exactly_one = synsat::ExactlyOnePolicy::Sequential;
        else if (policy == "pairwise") options.exactly_one = synsat::ExactlyOnePolicy::Pairwise;
        else if (policy == "hybrid") options.exactly_one = synsat::ExactlyOnePolicy::Hybrid;
        else if (policy == "native") options.exactly_one = synsat::ExactlyOnePolicy::Native;
        else throw std::invalid_argument("unknown cardinality encoding: " + policy);
      } else if (arg == "--pairwise-threshold") {
        options.pairwise_threshold = parse_int(take_value("--pairwise-threshold"));
      } else if (arg == "--no-cegar") {
        options.cegar = false;
      } else if (arg == "--truth-table-ops") {
        options.truth_table_operators = 1;
      } else if (arg == "--no-truth-table-ops") {
        options.truth_table_operators = 0;
      } else if (arg == "--factored-mux") {
        options.factored_mux = true;
      } else if (arg == "--prune-output-canalization") {
        options.prune_output_canalization = true;
      } else if (arg == "--first-gate-bounds") {
        options.first_gate_bounds = true;
      } else if (arg == "--cofactor-reader-caps") {
        options.cofactor_reader_caps = true;
      } else if (arg == "--residual-frontier") {
        options.residual_frontier = true;
      } else if (arg == "--complexity-bounds") {
        options.complexity_bounds = true;
      } else if (arg == "--fanout-elimination-bound") {
        options.fanout_elimination_bound = true;
      } else if (arg == "--trust-archived-bounds") {
        options.complexity_bounds = true;
        options.trust_archived_bounds = true;
      } else if (arg == "--constructive") {
        options.constructive=true; options.complexity_bounds=true;
      } else if (arg == "--construct-only") {
        construct_only=true;options.constructive=true;options.complexity_bounds=true;
      } else if (arg == "--recursive-constructive") {
        options.recursive_constructive = true;
        options.constructive = true;
        options.complexity_bounds = true;
      } else if (arg == "--constructive-attempts") {
        options.constructive_attempts=parse_u64(take_value("--constructive-attempts"));
        if(!options.constructive_attempts) throw std::invalid_argument("constructive attempts must be positive");
      } else if (arg == "--constructive-extra-gates") {
        options.constructive_extra_gates=parse_int(take_value("--constructive-extra-gates"));
        if(options.constructive_extra_gates<0||options.constructive_extra_gates>3) throw std::invalid_argument("constructive extra gates must be 0..3");
      } else if (arg == "--witness-cache") {
        options.witness_cache=take_value("--witness-cache"); options.complexity_bounds=true;
      } else if (arg == "--search-profile") {
        auto profile=take_value("--search-profile");
        if(profile=="standard")options.search_profile=synsat::SearchProfile::Standard;
        else if(profile=="light")options.search_profile=synsat::SearchProfile::Light;
        else if(profile=="adaptive")options.search_profile=synsat::SearchProfile::Adaptive;
        else throw std::invalid_argument("unknown search profile: "+profile);
      } else if (arg == "--light-conflicts") {
        options.light_conflicts=parse_u64(take_value("--light-conflicts"));
        if(!options.light_conflicts)throw std::invalid_argument("light conflicts must be positive");
      } else if (arg == "--bound-only") {
        bound_only = true;
      } else if (arg == "--recursive-gate-elimination") {
        options.recursive_gate_elimination = true;
        options.complexity_bounds = true;
      } else if (arg == "--elimination-max-slack") {
        options.elimination_max_slack = parse_int(take_value("--elimination-max-slack"));
        if (options.elimination_max_slack < 0) throw std::invalid_argument("negative elimination slack");
      } else if (arg == "--single-reader-constraints") {
        options.single_reader_constraints = true;
      } else if (arg == "--reader-subsets") {
        options.max_reader_subset_size = parse_int(take_value("--reader-subsets"));
      } else if (arg == "--essential-input-coverage") {
        options.essential_input_coverage = true;
      } else if (arg == "--signed-paths") {
        options.signed_path_constraints = true;
      } else if (arg == "--prefix-colex") {
        options.prefix_colex = true;
      } else if (arg == "--all-steps-used") {
        options.all_steps_used = true;
      } else if (arg == "--no-all-steps-used") {
        options.all_steps_used = false;
      } else if (arg == "--symvar") {
        options.symmetric_input_order = 1;
      } else if (arg == "--no-symvar") {
        options.symmetric_input_order = 0;
      } else if (arg == "--auto") {
        auto_mode = true;
      } else if (arg == "--conflict-budget") {
        options.conflict_budget = parse_u64(take_value("--conflict-budget"));
      } else if (arg == "--auto-conflicts") {
        auto_conflicts = parse_u64(take_value("--auto-conflicts"));
      } else if (arg == "--time-limit") {
        time_limit = parse_double(take_value("--time-limit"));
        if (time_limit < 0.0)
          throw std::invalid_argument("--time-limit needs a nonnegative number of seconds");
      } else if (arg == "--symgroup") {
        options.signed_symmetry_order = 1;
      } else if (arg == "--no-symgroup") {
        options.signed_symmetry_order = 0;
      } else if (arg == "--symmetry-limit") {
        options.symmetry_limit = parse_int(take_value("--symmetry-limit"));
      } else if (arg == "--colex-fanins") {
        options.colex_fanins = true;
      } else if (arg == "--no-colex-fanins") {
        options.colex_fanins = false;
        options.prefix_colex = false;
      } else if (arg == "--operator-order") {
        const std::string order = take_value("--operator-order");
        if (order == "native") {
          options.operator_order = true;
          options.operator_order_policy = synsat::OperatorOrderPolicy::Native;
        } else if (order == "percy") {
          options.operator_order = true;
          options.operator_order_policy = synsat::OperatorOrderPolicy::PercyAig;
        } else if (order == "none") options.operator_order = false;
        else throw std::invalid_argument("unknown operator order: " + order);
      } else if (arg == "--no-operator-order") {
        options.operator_order = false;
      } else if (arg == "--no-basic-noreapply") {
        options.basic_no_reapplication = false;
      } else if (arg == "--no-basic-and-absorption") {
        options.basic_and_absorption = false;
      } else if (arg == "--no-basic-or-absorption") {
        options.basic_or_absorption = false;
      } else if (arg == "--blocking-literals") {
        options.blocking_literals = true;  // the default; kept for old scripts
      } else if (arg == "--no-blocking-literals") {
        options.blocking_literals = false;
      } else if (arg == "--shrink") {
        options.clause_shrinking = true;
      } else if (arg == "--no-shrink") {
        options.clause_shrinking = false;
      } else if (arg == "--synthesis-branching") {
        options.synthesis_branching = true;
      } else if (arg == "--clause-subsumption") {
        options.clause_subsumption = true;
      } else if (arg == "--binary-implication-simplification") {
        options.binary_implication_simplification = true;
      } else if (arg == "--no-clause-minimization") {
        options.clause_minimization = false;
      } else if (arg == "--fence-topology") {
        fence_topology = true;
      } else if (arg == "--filter-fences") {
        options.filter_impossible_fences = true;
      } else if (arg == "--fence-workers") {
        options.topology_workers = parse_int(take_value("--fence-workers"));
      } else if (arg == "--portfolio") {
        options.portfolio_workers = parse_int(take_value("--portfolio"));
        if (options.portfolio_workers < 1) throw std::invalid_argument("--portfolio needs N >= 1");
      } else if (arg == "--portfolio-diversify-restarts") {
        options.diversify_portfolio_restarts = true;
      } else if (arg == "--cubes") {
        options.cube_workers = parse_int(take_value("--cubes"));
        if (options.cube_workers < 0) throw std::invalid_argument("--cubes needs N >= 0 (0 = off)");
      } else if (arg == "--cube-depth") {
        options.cube_depth = parse_int(take_value("--cube-depth"));
        if (options.cube_depth < 1) throw std::invalid_argument("--cube-depth needs d >= 1");
      } else if (arg == "--no-cube-reuse") {
        options.cube_reuse = false;
      } else if (arg == "--no-cube-split") {
        options.cube_splitting = false;
      } else if (arg == "--cube-hard-first") {
        options.cube_hard_first = true;
      } else if (arg == "--no-cube-hard-defaults") {
        options.cube_hard_defaults = false;
      } else if (arg == "--cube-core-skip") {
        options.cube_core_skip = true;
      } else if (arg == "--cube-share") {
        options.cube_share = true;
      } else if (arg == "--cube-share-live") {
        options.cube_share_live = true;
      } else if (arg == "--cube-share-size") {
        options.cube_share_size = parse_int(take_value("--cube-share-size"));
        if (options.cube_share_size < 1)
          throw std::invalid_argument("--cube-share-size needs N >= 1");
      } else if (arg == "--cube-split-levels") {
        options.cube_split_levels = parse_int(take_value("--cube-split-levels"));
        if (options.cube_split_levels < 1)
          throw std::invalid_argument("--cube-split-levels needs L >= 1");
      } else if (arg == "--cube-split-factor") {
        options.cube_split_factor = parse_double(take_value("--cube-split-factor"));
        if (!(options.cube_split_factor >= 0.0))
          throw std::invalid_argument("--cube-split-factor needs F >= 0");
      } else if (arg == "--cube-split-min-seconds") {
        options.cube_split_min_seconds = parse_double(take_value("--cube-split-min-seconds"));
        if (!(options.cube_split_min_seconds >= 0.0))
          throw std::invalid_argument("--cube-split-min-seconds needs S >= 0");
      } else if (arg == "--full-noreapply") {
        options.full_no_reapplication = true;
      } else if (arg == "--signed-reconvergence-noreapply") {
        options.signed_reconvergence_no_reapplication = true;
      } else if (arg == "--initial-variable-order") {
        const std::string order = take_value("--initial-variable-order");
        if (order == "creation") options.initial_variable_order = synsat::InitialVariableOrder::Creation;
        else if (order == "reverse") options.initial_variable_order = synsat::InitialVariableOrder::ReverseCreation;
        else if (order == "role") options.initial_variable_order = synsat::InitialVariableOrder::RolePriority;
        else throw std::invalid_argument("unknown initial variable order: " + order);
      } else if (arg == "--initial-polarity") {
        const std::string polarity = take_value("--initial-polarity");
        if (polarity == "positive") options.initial_polarity = synsat::InitialPolarity::Positive;
        else if (polarity == "negative") options.initial_polarity = synsat::InitialPolarity::Negative;
        else throw std::invalid_argument("unknown initial polarity: " + polarity);
      } else if (arg == "--inprocess") {
        options.inprocess = true;
      } else if (arg == "--reduce") {
        const std::string policy = take_value("--reduce");
        if (policy == "lbd") options.reduce_policy = synsat::ReducePolicy::Lbd;
        else if (policy == "size") options.reduce_policy = synsat::ReducePolicy::Size;
        else if (policy == "scope") options.reduce_policy = synsat::ReducePolicy::Scope;
        else if (policy == "tiered-lbd") options.reduce_policy = synsat::ReducePolicy::TieredLbd;
        else if (policy == "cadical") options.reduce_policy = synsat::ReducePolicy::Cadical;
        else if (policy == "kissat") options.reduce_policy = synsat::ReducePolicy::Kissat;
        else throw std::invalid_argument("unknown clause-reduction policy: " + policy);
      } else if (arg == "--reduce-interval") {
        options.reduce_interval = parse_u64(take_value("--reduce-interval"));
      } else if (arg == "--reduce-increment") {
        options.reduce_increment = parse_u64(take_value("--reduce-increment"));
      } else if (arg == "--restart") {
        const std::string policy = take_value("--restart");
        if (policy == "geometric") options.restart_policy = synsat::RestartPolicy::Geometric;
        else if (policy == "luby") options.restart_policy = synsat::RestartPolicy::Luby;
        else if (policy == "dynamic-lbd") options.restart_policy = synsat::RestartPolicy::DynamicLbd;
        else throw std::invalid_argument("unknown restart policy: " + policy);
      } else if (arg == "--proof-prefix") {
        proof_prefix = take_value("--proof-prefix");
        options.produce_proof = true;
      } else if (arg == "--lrup-prefix") {
        lrup_prefix = take_value("--lrup-prefix");
        if (lrup_prefix.empty()) throw std::invalid_argument("--lrup-prefix needs an output path");
        options.produce_proof = true;
        options.lrup_proof = true;
      } else if (arg == "--aiger-out") {
        aiger_out_path = take_value("--aiger-out");
        if (aiger_out_path.empty())
          throw std::invalid_argument("--aiger-out needs an output path");
      } else if (arg == "--lrup-binary-prefix") {
        lrup_binary_prefix = take_value("--lrup-binary-prefix");
        if (lrup_binary_prefix.empty())
          throw std::invalid_argument("--lrup-binary-prefix needs an output path");
        options.produce_proof = true;
        options.lrup_proof = true;
        options.lrup_binary_proof = true;
      } else if (arg == "--cube-lrup") {
        cube_lrup = true;
        options.produce_proof = true;
        options.lrup_proof = true;
        check_proofs = true;
      } else if (arg == "--math-certificate") {
        math_certificate_path = take_value("--math-certificate");
        if (math_certificate_path.empty())
          throw std::invalid_argument("--math-certificate needs an output path");
        options.produce_proof = true;
        check_proofs = true;
      } else if (arg == "--math-certificate-db") {
        math_certificate_db = take_value("--math-certificate-db");
        if (math_certificate_db.empty())
          throw std::invalid_argument("--math-certificate-db needs a directory");
        options.produce_proof = true;
        check_proofs = true;
      } else if (arg == "--certified-enum4") {
        certified_enum4 = true;
      } else if (arg == "--check-proofs") {
        check_proofs = true;
        options.produce_proof = true;
      } else if (arg == "--check-joined-drup") {
        check_joined_drup = true;
        check_proofs = true;
        options.produce_proof = true;
      } else if (arg == "--proof-timing") {
        options.proof_timing = true;
      } else if (arg == "--monotone") {
        options.monotone = true;
      } else {
        throw std::invalid_argument("unknown option: " + arg);
      }
    }

    const int max_inputs = table_file.empty() ? 6 : 16;
    if (n < 0 || n > max_inputs || !have_tt || (!bound_only && (max_budget < 0 || (!construct_only && start < 0)))) {
      print_usage();
      return 2;
    }
    if (!table_file.empty() && (truth_bits != 0 || have_care))
      throw std::invalid_argument("--table-file replaces --tt and --care");
    const int row_count = 1 << n;
    options.initial_rows = initial_rows;
    options.seed = seed;

    std::vector<std::uint8_t> truth(static_cast<std::size_t>(row_count));
    std::vector<std::uint8_t> care(static_cast<std::size_t>(row_count));
    if (!table_file.empty()) {
      std::ifstream in(table_file);
      if (!in) throw std::invalid_argument("cannot open --table-file " + table_file);
      // Token pairs, strictly parsed: a trailing token, an incomplete final
      // pair, or a partial row token ("1x") must fail loudly instead of
      // silently synthesizing a different function.
      std::string row_text, value_text;
      while (in >> row_text) {
        if (!(in >> value_text))
          throw std::invalid_argument("malformed --table-file " + table_file +
                                      ": row " + row_text + " has no value");
        long long row = 0;
        const auto parsed =
            std::from_chars(row_text.data(), row_text.data() + row_text.size(), row);
        if (parsed.ec != std::errc{} || parsed.ptr != row_text.data() + row_text.size() ||
            row < 0 || row >= row_count || (value_text != "0" && value_text != "1"))
          throw std::invalid_argument("bad --table-file line: " + row_text);
        const int value = value_text[0] - '0';
        if (care[static_cast<std::size_t>(row)] &&
            truth[static_cast<std::size_t>(row)] != static_cast<std::uint8_t>(value))
          throw std::invalid_argument("conflicting values in --table-file for row " + row_text);
        care[static_cast<std::size_t>(row)] = 1;
        truth[static_cast<std::size_t>(row)] = static_cast<std::uint8_t>(value);
      }
      if (!in.eof()) throw std::invalid_argument("malformed --table-file " + table_file);
    } else {
      const std::uint64_t full_mask =
          row_count == 64 ? UINT64_MAX : ((std::uint64_t{1} << row_count) - 1);
      if ((truth_bits & ~full_mask) != 0) {
        throw std::invalid_argument("truth table has bits outside its 2^n rows");
      }
      if (!have_care) care_bits = full_mask;
      if ((care_bits & ~full_mask) != 0) {
        throw std::invalid_argument("care mask has bits outside its 2^n rows");
      }
      for (int row = 0; row < row_count; ++row) {
        truth[static_cast<std::size_t>(row)] =
            static_cast<std::uint8_t>((truth_bits >> row) & 1U);
        care[static_cast<std::size_t>(row)] =
            static_cast<std::uint8_t>((care_bits >> row) & 1U);
      }
    }

    if (options.diversify_portfolio_restarts && options.portfolio_workers < 2)
      throw std::invalid_argument("--portfolio-diversify-restarts requires --portfolio N with N >= 2");
    if (options.trust_archived_bounds)
      std::cerr << "WARNING: archived four-input bounds are conditional on historical solver verdicts, not checked proofs.\n";
    if (options.lrup_proof) {
      if (!lrup_prefix.empty() && !lrup_binary_prefix.empty())
        throw std::invalid_argument("choose ASCII or binary LRUP output");
      if (!proof_prefix.empty())
        throw std::invalid_argument("choose DRUP or LRUP output");
      if (auto_mode)
        throw std::invalid_argument("LRUP currently requires a fixed profile");
      if (cube_lrup && options.cube_workers <= 0)
        throw std::invalid_argument("--cube-lrup requires --cubes with a positive worker count");
      if (options.lrup_binary_proof && options.portfolio_workers > 1)
        throw std::invalid_argument("binary LRUP output currently requires a single solver worker");
      proof_prefix = lrup_binary_prefix.empty() ? lrup_prefix : lrup_binary_prefix;
      // A cube-split budget (explicit, or the automatic split) is certified by a
      // cube-LRUP package for lrat_isa --cube-lrup: PREFIX.kK.cube-lrup, or the
      // binary PREFIX.kK.cube-lrupb under --lrup-binary-prefix.
      options.retain_cube_lrup = options.cube_workers != 0 && !proof_prefix.empty();
      // Stream single-solver refutations to the proof file from the solver's steps.
      options.lrup_retain_steps = options.portfolio_workers <= 1;
    }
    if (auto_mode && options.produce_proof) check_proofs = true;
    if (check_joined_drup && (options.lrup_proof || options.cube_workers <= 0 || auto_mode))
      throw std::invalid_argument("--check-joined-drup requires fixed DRUP cube splitting");
    options.verify_worker_proofs = check_proofs && !check_joined_drup;
    // A fence run refutes each fenced CNF separately and has no combined proof.
    if (!bound_only && fence_topology && options.produce_proof)
      throw std::invalid_argument("--fence-topology does not produce budget certificates; drop the proof options");
    if (!math_certificate_path.empty() && !math_certificate_db.empty())
      throw std::invalid_argument("choose either --math-certificate or --math-certificate-db");
    const bool use_math_certificate = !math_certificate_path.empty() || !math_certificate_db.empty();
    if (certified_enum4 && !use_math_certificate)
      throw std::invalid_argument("--certified-enum4 requires mathematical certificate output");
    if (!bound_only && construct_only && use_math_certificate)
      throw std::invalid_argument("--construct-only does not run certified minimum search");
    int certified_lower = 0;
    bool reused_math_certificate = false;
    double math_generation_seconds = 0.0;
    double math_verification_seconds = 0.0;
    if (!math_certificate_db.empty()) {
      auto stored = synsat::get_math_certificate(math_certificate_db, n, truth, care, certified_enum4);
      math_certificate_path = stored.path.string();
      options.math_certificate = std::move(stored.text);
      certified_lower = stored.lower;
      reused_math_certificate = stored.reused;
    } else if (!math_certificate_path.empty()) {
      const auto begin = std::chrono::steady_clock::now();
      std::ostringstream generated;
      synsat::write_math_certificate(generated, n, truth, care, certified_enum4);
      options.math_certificate = generated.str();
      const auto target = synsat::pack_math_target(n, truth, care);
      const auto verify_begin = std::chrono::steady_clock::now();
      std::istringstream input(options.math_certificate);
      certified_lower = synsat::check_math_certificate(input, &target).lower;
      if (options.proof_timing) {
        math_generation_seconds = std::chrono::duration<double>(verify_begin - begin).count();
        math_verification_seconds = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - verify_begin).count();
      }
      std::ofstream output(math_certificate_path);
      if (!output) throw std::runtime_error("cannot open mathematical certificate: " + math_certificate_path);
      output << options.math_certificate;
      output.close();
      if (!output) throw std::runtime_error("cannot finish mathematical certificate: " + math_certificate_path);
    }
    const auto report_math_certificate = [&]() {
      std::cout << "\"math_certificate\":\"" << json_escape(math_certificate_path) << "\"";
      if (!math_certificate_db.empty()) {
        std::cout << ",\"math_certificate_db_hit\":"
                  << (reused_math_certificate ? "true" : "false");
      } else if (options.proof_timing) {
        std::cout << ",\"math_certificate_generation_seconds\":" << math_generation_seconds
                  << ",\"math_certificate_verification_seconds\":" << math_verification_seconds;
      }
    };
    if (use_math_certificate && !bound_only) {
      std::cout << '{';
      report_math_certificate();
      std::cout << ",\"certified_math_lower_bound\":" << certified_lower
                << ",\"proved_through\":" << std::min(max_budget, certified_lower - 1);
      // The certified floor was checked against the target above.
      append_synth_trust_json(
          synsat::SynthTrustTier::ProofBacked,
          {false, false, synsat::symmetry_options_proved_compatible(options), false});
      std::cout << "}\n";
    }
    if (bound_only) {
      const int lower = !use_math_certificate
          ? synsat::circuit_lower_bound(n, truth, care, options.trust_archived_bounds,
                                        options.fanout_elimination_bound)
          : certified_lower;
      std::cout << "{\"lower_bound\":" << lower;
      if (use_math_certificate) {
        std::cout << ',';
        report_math_certificate();
      }
      std::cout
                << ",\"archived_bounds_enabled\":" << (options.trust_archived_bounds ? "true" : "false");
      append_synth_trust_json(
          synsat::synth_bound_trust_tier(use_math_certificate,
                                         options.trust_archived_bounds),
          {false, false, synsat::symmetry_options_proved_compatible(options), false});
      std::cout << "}\n";
      return 0;
    }
    if (construct_only) {
      if(fence_topology || !proof_prefix.empty()) throw std::invalid_argument("construct-only cannot generate fence or UNSAT proofs");
      int lower=synsat::circuit_lower_bound(n,truth,care,options.trust_archived_bounds);
      auto w=synsat::construct_aig(n,truth,care,max_budget,lower,options);
      if(!w.found) {std::cout<<"{\"final\":\"NO_WITNESS\",\"attempts\":"<<w.attempts;append_synth_trust_json(synsat::SynthTrustTier::Unknown,{false,false,synsat::symmetry_options_proved_compatible(options),false});std::cout<<"}\n";return 1;}
      if(!aiger_out_path.empty()) write_witness_aiger(aiger_out_path,n,w.gates,w.output_is_constant,w.constant_value,w.output_node,w.output_inverted);
      std::cout<<"{\"final\":\"WITNESS\",\"steps\":"<<w.gates.size()<<",\"lower_bound\":"<<lower
        <<",\"attempts\":"<<w.attempts<<",\"method\":\""<<json_escape(w.method)<<"\"";
      if(w.output_is_constant)std::cout<<",\"constant\":"<<w.constant_value;
      else std::cout<<",\"out\":["<<w.output_node<<','<<int(w.output_inverted)<<']';
      std::cout<<",\"gates\":[";for(std::size_t i=0;i<w.gates.size();++i){if(i)std::cout<<',';auto g=w.gates[i];std::cout<<'['<<g.truth_table<<','<<g.fanin0<<','<<g.fanin1<<']';}
      std::cout<<"]";
      if(!aiger_out_path.empty())std::cout<<",\"aiger_out\":\""<<json_escape(aiger_out_path)<<"\"";
      append_synth_trust_json(synsat::synth_bound_trust_tier(false,options.trust_archived_bounds),{false,false,synsat::symmetry_options_proved_compatible(options),false});
      std::cout<<"}\n";return 0;
    }
    bool searched_any_budget = false;
    const auto on_budget = [&](const synsat::AigBudgetResult& budget,
                               double seconds) {
      searched_any_budget = true;
      std::string cnf_path;
      std::string proof_path;
      double proof_output_seconds = 0.0;
      if (!proof_prefix.empty() && budget.status == synsat::AigStatus::Unsat) {
        const auto output_begin = std::chrono::steady_clock::now();
        std::string stem = proof_prefix + ".k" + std::to_string(budget.budget);
        if (!budget.topology_fence.empty()) {
          stem += ".f";
          for (std::size_t index = 0; index < budget.topology_fence.size(); ++index) {
            if (index) stem += '_';
            stem += std::to_string(budget.topology_fence[index]);
          }
        }
        if (budget.cube_lrup) {
          proof_path = stem + (options.lrup_binary_proof ? ".cube-lrupb" : ".cube-lrup");
        } else {
          cnf_path = stem + ".cnf";
          proof_path = stem + (options.lrup_binary_proof ? ".lratb" :
                               options.lrup_proof ? ".lrat" : ".drup");
          write_cnf(cnf_path, budget.variables, budget.cnf);
        }
        std::vector<char> proof_buffer(std::size_t{1} << 20);
        std::ofstream proof;
        proof.rdbuf()->pubsetbuf(proof_buffer.data(),
                                 static_cast<std::streamsize>(proof_buffer.size()));
        proof.open(proof_path, std::ios::binary);
        if (!proof) throw std::runtime_error("cannot open proof output: " + proof_path);
        if (budget.cube_lrup && options.lrup_binary_proof)
          synsat::write_cube_lrup_binary(proof, *budget.cube_lrup);
        else if (budget.cube_lrup) synsat::write_cube_lrup(proof, *budget.cube_lrup);
        else if (budget.lrup_steps && options.lrup_binary_proof)
          synsat::write_lrup_binary_steps(proof, budget.cnf.size(), *budget.lrup_steps);
        else if (budget.lrup_steps)
          synsat::write_lrup_steps(proof, budget.cnf.size(), *budget.lrup_steps);
        else if (options.lrup_binary_proof) proof << budget.lrup_binary;
        else proof << (options.lrup_proof ? budget.lrup : budget.drup);
        proof.close();
        if (!proof) throw std::runtime_error("cannot finish proof output: " + proof_path);
        proof_output_seconds = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - output_begin).count();
      }
      double check_seconds = budget.proof_check_seconds;
      bool proof_actually_checked = false;
      if (check_proofs && budget.status == synsat::AigStatus::Unsat && check_seconds < 0.0) {
        const auto check_begin = std::chrono::steady_clock::now();
        if (options.lrup_proof) {
          // A streamed refutation is checked from the file just written.
          if (budget.lrup_steps && proof_path.empty())
            throw std::logic_error("streamed LRUP refutation has no proof file");
          synsat::StringReadBuffer buffer(options.lrup_binary_proof ? budget.lrup_binary
                                                                    : budget.lrup);
          std::ifstream file;
          if (budget.lrup_steps) {
            file.open(proof_path, std::ios::binary);
            if (!file) throw std::runtime_error("cannot reopen proof output: " + proof_path);
          }
          std::istream memory(&buffer);
          std::istream& proof = budget.lrup_steps ? static_cast<std::istream&>(file) : memory;
          const auto check = options.lrup_binary_proof
              ? synsat::check_lrup_binary(budget.cnf, proof)
              : synsat::check_lrup(budget.cnf, proof);
          if (!check.ok || !check.refuted)
            throw std::runtime_error("LRUP certificate for budget " + std::to_string(budget.budget) +
                                     " failed the check (line " +
                                     std::to_string(check.failed_line) + "): " + check.message);
        } else {
          const auto check = synsat::check_drup(budget.cnf, budget.drup);
          if (!check.ok || !check.refuted)
            throw std::runtime_error("DRUP certificate for budget " + std::to_string(budget.budget) +
                                     " failed the check (lemma " +
                                     std::to_string(check.failed_lemma) + "): " + check.message);
        }
        check_seconds = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - check_begin).count();
        proof_actually_checked = true;
      }

      if (!trace_cnf_prefix.empty()) {
        const std::string stem = trace_cnf_prefix + ".k" + std::to_string(budget.budget);
        const auto write_prefix = [&](const std::string& path, int variables,
                                      std::size_t clause_count) {
          if (clause_count > budget.cnf.size())
            throw std::logic_error("CEGAR CNF trace offset exceeds stored formula");
          std::vector<std::vector<int>> prefix(
              budget.cnf.begin(), budget.cnf.begin() +
                  static_cast<std::ptrdiff_t>(clause_count));
          write_cnf(path, variables, prefix);
        };
        write_prefix(stem + ".round0000.cnf", budget.cegar_base_variables,
                     static_cast<std::size_t>(budget.cegar_base_clause_count));
        for (std::size_t round = 0; round < budget.cegar_rows.size(); ++round) {
          if (round >= budget.cegar_clause_offsets.size() ||
              round >= budget.cegar_round_variables.size())
            throw std::logic_error("CEGAR CNF trace metadata is incomplete");
          std::ostringstream suffix;
          suffix << ".round" << std::setw(4) << std::setfill('0') << (round + 1)
                 << ".row" << budget.cegar_rows[round] << ".cnf";
          write_prefix(stem + suffix.str(), budget.cegar_round_variables[round],
                       budget.cegar_clause_offsets[round]);
        }
      }

      std::cout << "{\"k\":" << budget.budget
                << ",\"status\":\"" << synsat::aig_status_name(budget.status)
                << "\",\"seconds\":" << std::setprecision(8) << seconds
                << ",\"rows\":" << budget.rows_added
                << ",\"rows_reused\":" << budget.rows_reused
                << ",\"variables\":" << budget.variables
                << ",\"clauses\":" << budget.clauses
                << ",\"conflicts\":" << budget.stats.conflicts
                << ",\"decisions\":" << budget.stats.decisions
                << ",\"propagations\":" << budget.stats.propagations
                << ",\"restarts\":" << budget.stats.restarts
                << ",\"learned\":" << budget.stats.learned
                << ",\"deleted\":" << budget.stats.deleted
                << ",\"blocker_hits\":" << budget.stats.watcher_blocker_hits
                << ",\"watcher_visits\":" << budget.stats.watcher_visits
                << ",\"watcher_clause_fetches\":" << budget.stats.watcher_clause_fetches
                << ",\"watcher_stale_entries\":" << budget.stats.watcher_stale_entries
                << ",\"watcher_relocations\":" << budget.stats.watcher_relocations
                << ",\"binary_visits\":" << budget.stats.binary_visits
                << ",\"binary_propagations\":" << budget.stats.binary_propagations
                << ",\"binary_conflicts\":" << budget.stats.binary_conflicts
                << ",\"learned_literals_before_minimization\":"
                << budget.stats.learned_literals_before_minimization
                << ",\"learned_literals_removed\":" << budget.stats.learned_literals_removed
                << ",\"learned_literals_shrunk\":" << budget.stats.learned_literals_shrunk
                << ",\"garbage_collections\":" << budget.stats.garbage_collections
                << ",\"clauses_relocated\":" << budget.stats.clauses_relocated
                << ",\"watcher_clause_remaps\":" << budget.stats.watcher_clause_remaps
                << ",\"binary_clause_remaps\":" << budget.stats.binary_clause_remaps
                << ",\"long_clause_literal_scans\":" << budget.stats.long_clause_literal_scans
                << ",\"learned_lbd_updates\":" << budget.stats.learned_lbd_updates
                << ",\"subsumed_clauses\":" << budget.stats.subsumed_clauses
                << ",\"exported_clauses\":" << budget.stats.exported_clauses
                << ",\"imported_clauses\":" << budget.stats.imported_clauses
                << ",\"binary_clauses_simplified\":" << budget.stats.binary_clauses_simplified
                << ",\"native_cardinality_propagations\":"
                << budget.stats.native_cardinality_propagations
                << ",\"native_cardinality_conflicts\":"
                << budget.stats.native_cardinality_conflicts;
      // SD0 block (round2-04 s2): present iff census ran (flag in Stats).
      if (budget.stats.sd0_census_enabled > 0)
        std::cout << ",\"sd0_learned_n_struct\":" << budget.stats.sd0_learned_n_struct << ",\"sd0_learned_n_sim\":" << budget.stats.sd0_learned_n_sim
                  << ",\"sd0_learned_n_other\":" << budget.stats.sd0_learned_n_other << ",\"sd0_lbd_sum_struct\":" << budget.stats.sd0_lbd_sum_struct
                  << ",\"sd0_lbd_sum_sim\":" << budget.stats.sd0_lbd_sum_sim << ",\"sd0_lbd_sum_other\":" << budget.stats.sd0_lbd_sum_other
                  << ",\"sd0_lbd_le6_n_struct\":" << budget.stats.sd0_lbd_le6_n_struct << ",\"sd0_lbd_le6_n_sim\":" << budget.stats.sd0_lbd_le6_n_sim
                  << ",\"sd0_lbd_le6_n_other\":" << budget.stats.sd0_lbd_le6_n_other << ",\"sd0_size_sum_struct\":" << budget.stats.sd0_size_sum_struct
                  << ",\"sd0_size_sum_sim\":" << budget.stats.sd0_size_sum_sim << ",\"sd0_size_sum_other\":" << budget.stats.sd0_size_sum_other
                  << ",\"sd0_trail_n_struct\":" << budget.stats.sd0_trail_n_struct << ",\"sd0_trail_n_sim\":" << budget.stats.sd0_trail_n_sim
                  << ",\"sd0_trail_n_other\":" << budget.stats.sd0_trail_n_other << ",\"sd0_conf_n_struct\":" << budget.stats.sd0_conf_n_struct
                  << ",\"sd0_conf_n_sim\":" << budget.stats.sd0_conf_n_sim << ",\"sd0_conf_n_other\":" << budget.stats.sd0_conf_n_other
                  << ",\"sd0_btlevel_sum_struct\":" << budget.stats.sd0_btlevel_sum_struct << ",\"sd0_btlevel_sum_sim\":" << budget.stats.sd0_btlevel_sum_sim
                  << ",\"sd0_btlevel_sum_other\":" << budget.stats.sd0_btlevel_sum_other << ",\"sd0_margin_n\":" << budget.stats.sd0_margin_n
                  << ",\"sd0_margin_hist0\":" << budget.stats.sd0_margin_hist0 << ",\"sd0_margin_hist1\":" << budget.stats.sd0_margin_hist1
                  << ",\"sd0_margin_hist2\":" << budget.stats.sd0_margin_hist2 << ",\"sd0_margin_hist3\":" << budget.stats.sd0_margin_hist3
                  << ",\"sd0_margin_hist4\":" << budget.stats.sd0_margin_hist4 << ",\"sd0_anomaly_learned_mismatch\":" << budget.stats.sd0_anomaly_learned_mismatch
                  << ",\"sd0_anomaly_margin_zero\":" << budget.stats.sd0_anomaly_margin_zero << ",\"sd0_census_enabled\":" << budget.stats.sd0_census_enabled;
      // GE block (round2-05 s2): present iff any GE counter recorded work.
      if (budget.stats.ge_det_visits_prim || budget.stats.ge_det_visits_win || budget.stats.ge_rows_touched || budget.stats.ge_wordops || budget.stats.ge_abstain_matrix_cap)
        std::cout << ",\"ge_rows_touched\":" << budget.stats.ge_rows_touched << ",\"ge_row_entries_scanned\":" << budget.stats.ge_row_entries_scanned
                  << ",\"ge_wordops\":" << budget.stats.ge_wordops << ",\"ge_det_visits_prim\":" << budget.stats.ge_det_visits_prim
                  << ",\"ge_det_visits_win\":" << budget.stats.ge_det_visits_win << ",\"ge_abstain_cap_visits_prim\":" << budget.stats.ge_abstain_cap_visits_prim
                  << ",\"ge_abstain_cap_visits_win\":" << budget.stats.ge_abstain_cap_visits_win << ",\"ge_abstain_matrix_cap\":" << budget.stats.ge_abstain_matrix_cap;
      if (budget.native_cardinality_used) std::cout << ",\"native_cardinality\":true";
      if (budget.method!="sat") std::cout << ",\"method\":\"" << json_escape(budget.method) << "\"";
      if (budget.light_attempted) std::cout << ",\"light_attempted\":true,\"light_fallback\":" << (budget.light_fallback?"true":"false")
        << ",\"light_seconds\":" << budget.light_seconds << ",\"light_conflicts\":" << budget.light_conflicts;
      if (!budget.topology_fence.empty()) {
        std::cout << ",\"fence\":[";
        for (std::size_t index = 0; index < budget.topology_fence.size(); ++index) {
          if (index) std::cout << ',';
          std::cout << budget.topology_fence[index];
        }
        std::cout << ']';
      }
      if (!budget.cegar_rows.empty()) {
        std::cout << ",\"cegar_rows\":[";
        for (std::size_t index = 0; index < budget.cegar_rows.size(); ++index) {
          if (index) std::cout << ',';
          std::cout << budget.cegar_rows[index];
        }
        std::cout << "],\"counterexample_rows\":[";
        for (std::size_t index = 0; index < budget.counterexample_rows.size(); ++index) {
          if (index) std::cout << ',';
          std::cout << budget.counterexample_rows[index];
        }
        std::cout << ']';
      }
      if (!trace_cnf_prefix.empty())
        std::cout << ",\"cnf_trace_prefix\":\""
                  << json_escape(trace_cnf_prefix + ".k" + std::to_string(budget.budget))
                  << "\"";
      if (proof_actually_checked)
        std::cout << ",\"proof_checked\":true,\"proof_check_seconds\":" << check_seconds;
      else if (check_seconds >= 0.0)
        // Preset seconds here are cube-coverage timing borrowed through
        // proof_check_seconds (synthesis.cpp merge); no proof checker ran.
        std::cout << ",\"proof_checked\":false,\"cube_coverage_check_seconds\":"
                  << check_seconds;
      if (budget.worker_certificates_checked > 0)
        std::cout << ",\"worker_certificates_checked\":" << budget.worker_certificates_checked
                  << ",\"worker_check_sum_seconds\":" << budget.worker_check_sum_seconds
                  << ",\"worker_check_max_seconds\":" << budget.worker_check_max_seconds;
      if (budget.cubes_solved > 0)
        std::cout << ",\"cubes_solved\":" << budget.cubes_solved
                  << ",\"cube_solve_sum_seconds\":" << budget.cube_solve_sum_seconds
                  << ",\"cube_solve_max_seconds\":" << budget.cube_solve_max_seconds
                  << ",\"cube_tail_seconds\":" << budget.cube_tail_seconds
                  << ",\"cube_splits\":" << budget.cube_splits
                  << ",\"cube_sub_exclusions\":" << budget.cube_sub_exclusions
                  << ",\"cube_core_skips\":" << budget.cube_core_skips
                  << ",\"cube_shared_clauses\":" << budget.cube_shared_clauses;
      if (budget.covered_cubes > 0)
        std::cout << ",\"covered_cubes\":" << budget.covered_cubes
                  << ",\"cube_coverage_check_seconds\":" << budget.cube_coverage_check_seconds;
      if (budget.cube_assembly_seconds > 0.0)
        std::cout << ",\"cube_assembly_seconds\":" << budget.cube_assembly_seconds;
      if (proof_output_seconds > 0.0)
        std::cout << ",\"proof_output_seconds\":" << proof_output_seconds;
      if (options.first_gate_bounds)
        std::cout << ",\"first_gate_choices_excluded\":" << budget.first_gate_choices_excluded
                  << ",\"first_gate_bounds_seconds\":" << budget.first_gate_bounds_seconds;
      if (options.proof_timing) {
        std::cout << ",\"solver_search_sum_seconds\":" << static_cast<double>(budget.stats.search_ns) * 1e-9
                  << ",\"proof_record_sum_seconds\":" << static_cast<double>(budget.stats.proof_record_ns) * 1e-9
                  << ",\"proof_format_seconds\":" << budget.proof_format_seconds;
      }
      if (budget.cube_lrup)
        std::cout << ",\"proof_cube_lrup\":\"" << json_escape(proof_path) << "\"";
      if (!cnf_path.empty()) {
        std::cout << ",\"proof_cnf\":\"" << json_escape(cnf_path)
                  << (options.lrup_binary_proof ? "\",\"proof_lrat_binary\":\"" :
                      options.lrup_proof ? "\",\"proof_lrat\":\"" : "\",\"proof_drup\":\"")
                  << json_escape(proof_path) << "\"";
      }
      append_synth_trust_json(
          synsat::synth_budget_trust_tier(budget.status, options.produce_proof),
          {budget.symmetric_input_order_applied, budget.signed_symmetry_order_applied,
           budget.symmetry_options_proved_compatible, !budget.topology_fence.empty()});
      std::cout << "}\n";
      std::cout.flush();
      // Freeing a retained package (millions of small allocations) took 7 s of
      // the 31 s maj5 k9 run on the caller's thread. The written package is no
      // longer needed: a detached thread waits until the search drops its own
      // reference, then frees it, so the next budget starts at once; process
      // exit reclaims it if still pending.
      if (budget.cube_lrup)
        std::thread([package = budget.cube_lrup]() mutable {
          while (package.use_count() > 1)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
          package.reset();
        }).detach();
    };

    // --time-limit covers the --auto probes and the full search.
    const auto total_start = std::chrono::steady_clock::now();
    std::optional<synsat::AigMinimumResult> decided;
    bool have_auto_winner = false;
    synsat::AigOptions auto_winner_options = options;
    if (auto_mode) {
      if (fence_topology || options.trace_cegar_cnf)
        throw std::invalid_argument("--auto does not combine with --fence-topology or --trace-cnf");
      // Proof mode checks each DRUP refutation above the certified floor and
      // simulates SAT witnesses on the full table.
      struct Candidate {
        std::string name;
        synsat::AigOptions options;
      };
      std::vector<Candidate> candidates;
      const auto add = [&](const std::string& name, int cubes, int depth, int portfolio,
                           bool symgroup) {
        synsat::AigOptions o = options;
        o.cube_workers = cubes;
        o.cube_depth = depth;
        o.portfolio_workers = portfolio;
        // Under the auto default, --auto keeps its measured candidate set: the
        // plain candidates without symgroup and one candidate with it.
        if (symgroup) o.signed_symmetry_order = 1;
        else if (options.signed_symmetry_order < 0) o.signed_symmetry_order = 0;
        o.conflict_budget = auto_conflicts;
        candidates.push_back({name, o});
      };
      add("cubes6-d2", 6, 2, 1, false);
      add("cubes6-d1", 6, 1, 1, false);
      add("cubes11-d2", 11, 2, 1, false);
      add("portfolio6", 0, 2, 6, false);
      add("single", 0, 2, 1, false);
      // Signed-symmetry order has the symvar proof scope (synthesis.hpp);
      // the shared helper also excludes the monotone basis.
      if (synsat::symmetry_options_proved_compatible(options) &&
          options.signed_symmetry_order < 0)
        add("cubes6-d2-symgroup", 6, 2, 1, true);
      // Levin-style interleaving: no early ranking is trusted. Every candidate
      // takes turns on the first undecided budget k, in slices whose time target
      // doubles after each round in which no candidate decided a budget. Each
      // slice restarts from k with a conflict cap sized from that candidate's
      // measured seconds per conflict, so slices take about equal wall time.
      // If the best candidate decides budget k in time t from scratch, the round
      // whose target reaches t decides it, and the total for that budget is at
      // most about 2 * candidates * 2t (geometric rounds, one slice each).
      // Soundness: slices search consecutive budgets from k, so each UNSAT is a
      // solver verdict for its budget, and the first SAT is the minimum.
      struct Slot {
        std::uint64_t cap = 0;
        double rate = 0.0;  // seconds per conflict, from its last slice
        int failed_k = -1;  // budget its last slice left undecided ...
        int failed_round = -1;  // ... and the round it happened in
      };
      std::vector<Slot> slots(candidates.size());
      for (Slot& slot : slots) slot.cap = auto_conflicts;
      const std::uint64_t user_cap = options.conflict_budget;
      int k = start, round = 0;
      double target = 0.0;  // slice time target; 0 until round 0 is measured
      while (!decided) {
        double round_max_wall = 0.0;
        for (std::size_t c = 0; c < candidates.size() && !decided; ++c) {
          Slot& slot = slots[c];
          // Already left budget k undecided in this round: wait for the next one.
          if (slot.failed_k == k && slot.failed_round == round) continue;
          std::uint64_t cap = slot.cap;
          if (target > 0.0 && slot.rate > 0.0)
            cap = std::max<std::uint64_t>(cap, static_cast<std::uint64_t>(target / slot.rate));
          // A retry of the same budget at least doubles the cap.
          if (slot.failed_k == k) cap = std::max<std::uint64_t>(cap, 2 * slot.cap);
          if (user_cap) cap = std::min(cap, user_cap);
          const double elapsed = std::chrono::duration<double>(
              std::chrono::steady_clock::now() - total_start).count();
          if (time_limit > 0.0 && elapsed + target > time_limit) {
            std::cout << "{\"predicted_stop\":true,\"next_k\":" << k << ",\"round\":" << round
                      << ",\"predicted_seconds\":" << target << ",\"elapsed\":" << elapsed
                      << ",\"time_limit\":" << time_limit;
            append_synth_trust_json(synsat::SynthTrustTier::Unknown,
                                    synsat::synth_symmetry_scope(options, false));
            std::cout << "}\n"
                      << "{\"final\":\"UNKNOWN\",\"reason\":\"predicted_time_limit\",\"proved_through\":"
                      << k - 1;
            append_synth_trust_json(synsat::SynthTrustTier::Unknown,
                                    synsat::synth_symmetry_scope(options, false));
            std::cout << "}\n";
            return 1;
          }
          synsat::AigOptions o = candidates[c].options;
          o.conflict_budget = cap;
          int through = k - 1;
          const auto t0 = std::chrono::steady_clock::now();
          const auto slice = synsat::minimum_aig(
              n, truth, care, k, max_budget, o,
              [&](const synsat::AigBudgetResult& b, double s) {
                if (b.status == synsat::AigStatus::Unknown) return;
                on_budget(b, s);
                if (b.status == synsat::AigStatus::Unsat) through = b.budget;
              });
          const double wall =
              std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
          const int slice_floor = options.produce_proof
              ? slice.certified_math_lower_bound : slice.mathematical_lower_bound;
          through = std::max(through, std::min(max_budget, slice_floor - 1));
          std::cout << "{\"auto_slice\":\"" << candidates[c].name << "\",\"round\":" << round
                    << ",\"from_k\":" << k << ",\"conflicts\":" << cap << ",\"status\":\""
                    << synsat::aig_status_name(slice.status) << "\",\"proved_through\":"
                    << through << ",\"wall\":" << std::setprecision(6) << wall;
          append_synth_trust_json(
              synsat::synth_minimum_trust_tier(slice.status, o.produce_proof,
                                               o.trust_archived_bounds),
              synsat::synth_symmetry_scope(o, false));
          std::cout << "}\n";
          std::cout.flush();
          if (slice.status != synsat::AigStatus::Unknown) {
            decided = slice;
            auto_winner_options = candidates[c].options;
            have_auto_winner = true;
            std::cout << "{\"auto_winner\":\"" << candidates[c].name << '"';
            append_synth_trust_json(
                synsat::synth_minimum_trust_tier(slice.status, o.produce_proof,
                                                 o.trust_archived_bounds),
                synsat::synth_symmetry_scope(o, false));
            std::cout << "}\n";
            break;
          }
          // The slice stopped undecided on budget through + 1. Its rate counts the
          // easier budgets it decided first too, which only makes caps smaller.
          k = through + 1;
          slot.cap = cap;
          slot.rate = std::max(wall, 1e-4) / static_cast<double>(cap);
          slot.failed_k = k;
          slot.failed_round = round;
          round_max_wall = std::max(round_max_wall, wall);
        }
        if (decided) break;
        // The round ends once every candidate has left the current k undecided.
        bool round_done = true;
        for (const Slot& slot : slots)
          if (slot.failed_k != k || slot.failed_round != round) round_done = false;
        if (!round_done) continue;
        bool all_at_user_cap = user_cap != 0;
        for (const Slot& slot : slots)
          if (slot.cap < user_cap) all_at_user_cap = false;
        if (all_at_user_cap) {
          std::cout << "{\"final\":\"UNKNOWN\",\"reason\":\"conflict_budget\",\"proved_through\":"
                    << k - 1;
          append_synth_trust_json(synsat::SynthTrustTier::Unknown,
                                  synsat::synth_symmetry_scope(options, false));
          std::cout << "}\n";
          return 1;
        }
        target = 2.0 * (target > 0.0 ? target : std::max(round_max_wall, 0.01));
        ++round;
      }
    }
    struct PredictedStop {};
    std::vector<double> unsat_seconds;
    const auto on_budget_limited = [&](const synsat::AigBudgetResult& budget, double seconds) {
      on_budget(budget, seconds);
      if (time_limit <= 0.0 || budget.status != synsat::AigStatus::Unsat) return;
      unsat_seconds.push_back(seconds);
      double growth = 1.0;
      const std::size_t m = unsat_seconds.size();
      if (m >= 2 && unsat_seconds[m - 2] >= 0.05)
        growth = std::max(1.0, unsat_seconds[m - 1] / unsat_seconds[m - 2]);
      const double predicted = unsat_seconds[m - 1] * growth;
      const double elapsed = std::chrono::duration<double>(
          std::chrono::steady_clock::now() - total_start).count();
      if (budget.budget < max_budget && elapsed + predicted > time_limit) {
        std::cout << "{\"predicted_stop\":true,\"next_k\":" << budget.budget + 1
                  << ",\"predicted_seconds\":" << predicted << ",\"elapsed\":" << elapsed
                  << ",\"time_limit\":" << time_limit;
        append_synth_trust_json(synsat::SynthTrustTier::Unknown,
                                synsat::synth_symmetry_scope(options, fence_topology));
        std::cout << "}\n";
        throw PredictedStop{};
      }
    };
    synsat::AigMinimumResult result;
    if (decided) {
      result = *decided;
    } else {
      try {
        result = fence_topology
            ? synsat::minimum_aig_topology_fences(n, truth, care, start, max_budget,
                                                  options, on_budget_limited)
            : synsat::minimum_aig(n, truth, care, start, max_budget, options,
                                  on_budget_limited);
      } catch (const PredictedStop&) {
        std::cout << "{\"final\":\"UNKNOWN\",\"reason\":\"predicted_time_limit\"";
        append_synth_trust_json(synsat::SynthTrustTier::Unknown,
                                synsat::synth_symmetry_scope(options, fence_topology));
        std::cout << "}\n";
        return 1;
      }
    }
    if (options.complexity_bounds || options.trust_archived_bounds) {
      const int floor = options.produce_proof
          ? result.certified_math_lower_bound : result.mathematical_lower_bound;
      std::cout << "{\"mathematical_lower_bound\":" << result.mathematical_lower_bound
                << ",\"archived_bounds_enabled\":" << (options.trust_archived_bounds ? "true" : "false")
                << ",\"first_budget\":" << std::max({1,start,floor});
      append_synth_trust_json(
          synsat::synth_bound_trust_tier(false, options.trust_archived_bounds),
          {false, false, synsat::symmetry_options_proved_compatible(options), fence_topology});
      std::cout << "}\n";
    }
    if (options.constructive || !options.witness_cache.empty()) {
      std::cout << "{\"constructive_attempts\":" << result.constructive_attempts
                << ",\"constructive_seconds\":" << result.constructive_seconds
                << ",\"constructive_upper_bound\":" << result.constructive_upper_bound
                << ",\"constructive_method\":\"" << json_escape(result.constructive_method) << '"';
      append_synth_trust_json(
          synsat::SynthTrustTier::SearchConditional,
          {false, false, synsat::symmetry_options_proved_compatible(options), fence_topology});
      std::cout << "}\n";
    }
    if (fence_topology) {
      for (const auto& budget : result.budgets) {
        std::cout << "{\"budget_summary\":true,\"k\":" << budget.budget
                  << ",\"status\":\"" << synsat::aig_status_name(budget.status)
                  << "\",\"seconds\":" << std::setprecision(8) << budget.seconds
                  << ",\"fences_attempted\":" << budget.topology_fences_attempted
                  << ",\"workers\":" << budget.topology_workers_used
                  << ",\"rows\":" << budget.rows_added
                  << ",\"rows_reused\":" << budget.rows_reused
                  << ",\"variables\":" << budget.variables
                  << ",\"clauses\":" << budget.clauses
                  << ",\"conflicts\":" << budget.stats.conflicts;
        append_synth_trust_json(
            synsat::synth_budget_trust_tier(budget.status, options.produce_proof),
            synsat::synth_symmetry_scope(options, true));
        std::cout << "}\n";
      }
      std::cout.flush();
    }
    const synsat::AigOptions& effective_options =
        have_auto_winner ? auto_winner_options : options;
    synsat::SynthSymmetryScope final_scope =
        synsat::synth_symmetry_scope(effective_options, fence_topology);
    if (!searched_any_budget) {
      // Zero-gate verdicts decide without running the encoding.
      final_scope.symmetric_input_order_applied = false;
      final_scope.signed_symmetry_order_applied = false;
    }
    const auto final_tier = synsat::synth_minimum_trust_tier(
        result.status, effective_options.produce_proof,
        effective_options.trust_archived_bounds);
    if (result.status == synsat::AigStatus::Sat) {
      if (!aiger_out_path.empty())
        write_witness_aiger(aiger_out_path, n, result.gates, result.output_is_constant,
                            result.constant_value, result.output_node, result.output_inverted);
      synsat::append_witness_cache(options.witness_cache,n,truth,care,result);
      std::cout << "{\"final\":\"SAT\",\"steps\":" << result.steps;
      if(result.witness_method!="sat") std::cout << ",\"method\":\"" << json_escape(result.witness_method) << "\"";
      if (result.output_is_constant) {
        std::cout << ",\"constant\":" << result.constant_value;
      } else {
        std::cout << ",\"out\":[" << result.output_node << ','
                  << (result.output_inverted ? 1 : 0) << ']';
      }
      if (!result.topology_fence.empty()) {
        std::cout << ",\"fence\":[";
        for (std::size_t index = 0; index < result.topology_fence.size(); ++index) {
          if (index) std::cout << ',';
          std::cout << result.topology_fence[index];
        }
        std::cout << ']';
      }
      std::cout << ",\"gates\":[";
      for (std::size_t index = 0; index < result.gates.size(); ++index) {
        if (index) std::cout << ',';
        const synsat::AigGate& gate = result.gates[index];
        std::cout << '[' << gate.truth_table << ',' << gate.fanin0 << ','
                  << gate.fanin1 << ']';
      }
      std::cout << "]";
      if (!aiger_out_path.empty())
        std::cout << ",\"aiger_out\":\"" << json_escape(aiger_out_path) << '"';
      append_synth_trust_json(final_tier, final_scope);
      std::cout << "}\n";
    } else if (result.status == synsat::AigStatus::Unsat) {
      std::cout << "{\"final\":\"UNSAT_WITHIN_RANGE\",\"start\":" << start
                << ",\"max\":" << max_budget;
      append_synth_trust_json(final_tier, final_scope);
      std::cout << "}\n";
    } else {
      std::cout << "{\"final\":\"UNKNOWN\"";
      append_synth_trust_json(final_tier, final_scope);
      std::cout << "}\n";
      return 1;
    }
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "synsat_synth: " << error.what() << '\n';
    return 2;
  }
}
