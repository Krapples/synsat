// synthesis_options.hpp -- single-source option registry for the
// `synsat_synth` (synsat_synth_cli) -- stage 2: documentation source;
// the hand-written parsers in synthesis/synthesis_cli.cpp are unchanged
// and remain authoritative for parsing. A later stage may derive the
// parsers, man page and completions from this table.
//
// Inventory: every `--name` accepted by an `arg == "--..."` chain in
// synthesis/synthesis_cli.cpp -- the main parser (112 spellings,
// including the shared --n/--max) plus the five multi-output-only
// spellings (--target, --conflict-limit, --component-support-bound,
// --quadratic-profile-bound, --basis) = 117 `arg ==` spellings, plus
// the `--multi-output` mode selector (matched on argv[1] before the
// main loop) = 118 table entries. The `-h` short spelling of --help
// is an alias noted on the --help entry, not a separate entry
// (mirroring --stats=json in cdcl/synsat_options.hpp).
//
// Field conventions (mirroring cdcl/synsat_options.hpp, extended for
// the second parser and second synopsis line):
//   name                the flag spelling, e.g. "--cubes"
//   scope               which parser(s) accept the flag: main, multi
//                       (multi-output only), both, or mode (the
//                       --multi-output argv[1] selector)
//   arg_kind            how the parser consumes the following argument
//   arg_display         metavariable shown where a value is taken
//                       ("" for kNone)
//   help                one-line description (no newline); curated from
//                       the parser branch and AigOptions defaults in
//                       synthesis/synthesis.hpp (there is no
//                       --print-config in this CLI)
//   default_display     effective value when the flag is absent (""
//                       only for the --help/--multi-output actions)
//   usage_piece         exact fragment in the main (single-output)
//                       usage synopsis; includes leading separator
//   usage_order         position in that synopsis (-1 if none)
//   multi_usage_piece   exact fragment in the multi-output synopsis
//                       line (generated from these; shared --n/--max
//                       carry both a main and a multi piece)
//   multi_usage_order   position in the multi-output synopsis
//   section             id of the --help prose section this flag is a
//                       piece of ("" = not a piece in any section)
//   help_piece          exact fragment in that section
//   section_order       position within its section (-1 if none)
//
// synthesis_help_text() assembles --help (to stderr, as before) solely
// from the pieces below, the fixed section prefixes/suffixes in
// kSynthesisHelpSections, the multi-output synopsis prefix, and one
// fixed non-option line (the truth-table-bits line). Table order is
// --multi-output first, then the main parser chain in file order,
// then the multi-output-only spellings in run_multi_output order.
// Changing a piece here changes --help; tests/
// test_synthesis_options.cpp pins the structural invariants (no
// duplicates, contiguous orders, parser-name set).
#pragma once

#include <array>
#include <string>
#include <string_view>

enum class SynthesisOptionArgKind {
  kNone,                  // boolean/action flag, consumes no argument
  kFile,                  // next argv is a file/path/prefix string
  kSignedInt,             // next argv is a signed integer (parse_int)
  kUnsigned,              // next argv is an unsigned integer (parse_u64)
  kHexU64,                // next argv is a hex u64 (parse_hex_u64)
  kEnum,                   // next argv is one of arg_display alternatives
  kIntList,                // next argv is a comma-separated int list
  kNonnegativeSeconds,     // next argv is nonnegative seconds (S)
  kNonnegativeNumber,      // next argv is a nonnegative number (F)
};

inline constexpr std::string_view synthesis_option_arg_kind_name(
    SynthesisOptionArgKind kind) {
  switch (kind) {
    case SynthesisOptionArgKind::kNone: return "none";
    case SynthesisOptionArgKind::kFile: return "file";
    case SynthesisOptionArgKind::kSignedInt: return "signed-int";
    case SynthesisOptionArgKind::kUnsigned: return "unsigned";
    case SynthesisOptionArgKind::kHexU64: return "hex-u64";
    case SynthesisOptionArgKind::kEnum: return "enum";
    case SynthesisOptionArgKind::kIntList: return "int-list";
    case SynthesisOptionArgKind::kNonnegativeSeconds: return "nonnegative-seconds";
    case SynthesisOptionArgKind::kNonnegativeNumber: return "nonnegative-number";
  }
  return "none";
}

enum class SynthesisOptionScope {
  kMain,   // main single-output parser only
  kMulti,  // multi-output sub-parser only
  kBoth,   // accepted by both parsers (--n, --max)
  kMode,   // argv[1] mode selector (--multi-output)
};

inline constexpr std::string_view synthesis_option_scope_name(
    SynthesisOptionScope scope) {
  switch (scope) {
    case SynthesisOptionScope::kMain: return "main";
    case SynthesisOptionScope::kMulti: return "multi";
    case SynthesisOptionScope::kBoth: return "both";
    case SynthesisOptionScope::kMode: return "mode";
  }
  return "main";
}

struct SynthesisOption {
  std::string_view name;
  SynthesisOptionScope scope;
  SynthesisOptionArgKind arg_kind;
  std::string_view arg_display;
  std::string_view help;
  std::string_view default_display;
  std::string_view usage_piece;
  int usage_order;
  std::string_view multi_usage_piece;
  int multi_usage_order;
  std::string_view section;
  std::string_view help_piece;
  int section_order;
};

struct SynthesisHelpSection {
  std::string_view id;
  std::string_view prefix;  // text before the first piece (no newline)
  std::string_view suffix;  // text after the last piece (no newline)
};

// Prose sections of --help in the order synthesis_help_text() emits the
// two that follow the fixed truth-table line, plus the cube-share-live
// note emitted between the two synopsis lines. Prefixes/suffixes carry
// the prose that belongs to no single flag.
inline constexpr std::array<SynthesisHelpSection, 3> kSynthesisHelpSections{{
    {"cube-share-live", "       ",
     " enables adaptive clause exchange during reusable cube solves."},
    {"start-note", "",
     " must be a proved lower bound for nontrivial functions. The search is "
        "minimum-only."},
    {"aiger-note", "",
     " FILE writes a SAT witness as ASCII AIGER (.aag); no file is written "
        "without a witness."},
}};

// Every synsat_synth CLI flag (see the inventory note above).
inline constexpr std::array<SynthesisOption, 118> kSynthesisHelpTable{{
    {
        "--multi-output", SynthesisOptionScope::kMode, SynthesisOptionArgKind::kNone, "",
        "Select the multi-output sub-parser (argv[1] only); see the multi-output "
        "synopsis line in --help",
        "",
        "", -1, " --multi-output", 0, "",
        "", -1},
    {
        "--help", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Print usage to stderr and exit 0 (also spelled -h)",
        "",
        "", -1, "", -1, "",
        "", -1},
    {
        "--n", SynthesisOptionScope::kBoth, SynthesisOptionArgKind::kSignedInt, "N",
        "Number of inputs (main: 0..6, or 0..16 with --table-file; multi-output: "
        "0..6)",
        "required",
        " --n N", 0, " --n N", 1, "",
        "", -1},
    {
        "--tt", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kHexU64, "HEX",
        "Truth table as HEX bits (bit t is the target value at assignment row t; "
        "input i is bit i of t)",
        "required (or --table-file)",
        " (--tt HEX", 1, "", -1, "",
        "", -1},
    {
        "--care", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kHexU64, "HEX",
        "Care mask as HEX bits for --tt rows",
        "all rows (full mask)",
        " [--care HEX]", 2, "", -1, "",
        "", -1},
    {
        "--table-file", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kFile, "PATH",
        "Read one ROW VALUE line per cared row (ROW decimal or hex, VALUE 0/1; "
        "unlisted rows are don't-care); replaces --tt and --care",
        "none",
        " | --table-file PATH)", 3, "", -1, "",
        "", -1},
    {
        "--start", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kSignedInt, "LB",
        "Proved lower-bound starting gate budget (minimum-only search)",
        "required (unless --bound-only/--construct-only)",
        " --start LB", 4, "", -1, "start-note",
        "--start", 0},
    {
        "--max", SynthesisOptionScope::kBoth, SynthesisOptionArgKind::kSignedInt, "K",
        "Maximum gate budget",
        "required (unless --bound-only in main mode)",
        " --max K", 5, " --max K", 3, "",
        "", -1},
    {
        "--initial-rows", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kSignedInt, "N",
        "Initial CEGAR rows",
        "4",
        " [--initial-rows N]", 7, "", -1, "",
        "", -1},
    {
        "--seed", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kUnsigned, "N",
        "CEGAR row seed",
        "0",
        " [--seed N]", 8, "", -1, "",
        "", -1},
    {
        "--cegar-order", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kEnum, "random|first|diverse|information-gain",
        "CEGAR row order policy",
        "random",
        " [--cegar-order random|first|diverse|information-gain]", 9, "", -1, "",
        "", -1},
    {
        "--reuse-cegar-rows", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Reuse CEGAR rows across budgets",
        "off",
        " [--reuse-cegar-rows]", 10, "", -1, "",
        "", -1},
    {
        "--cegar-refine", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kEnum, "single|batch|all|adaptive",
        "CEGAR refinement policy",
        "all",
        " [--cegar-refine single|batch|all|adaptive]", 11, "", -1, "",
        "", -1},
    {
        "--cegar-batch", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kSignedInt, "N",
        "CEGAR batch size",
        "4",
        " [--cegar-batch N]", 12, "", -1, "",
        "", -1},
    {
        "--cegar-replay", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kIntList, "ROW,ROW,...",
        "Explicit CEGAR replay rows, inserted in the listed order before "
        "heuristic selection",
        "none",
        " [--cegar-replay ROW,ROW,...]", 87, "", -1, "",
        "", -1},
    {
        "--trace-cnf", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kFile, "PREFIX",
        "Trace CEGAR CNFs under this output prefix",
        "none",
        " [--trace-cnf PREFIX]", 88, "", -1, "",
        "", -1},
    {
        "--preallocate-simulation-vars", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Preallocate all cared-row simulation variables before the first SAT call",
        "on",
        " [--preallocate-simulation-vars", 89, "", -1, "",
        "", -1},
    {
        "--dynamic-simulation-vars", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Do not preallocate simulation variables (allocate dynamically)",
        "on (preallocate)",
        "|--dynamic-simulation-vars]", 90, "", -1, "",
        "", -1},
    {
        "--clause-order", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kEnum, "original|short-first|long-first|lexicographic",
        "Clause insertion order within a formula-construction batch",
        "original",
        " [--clause-order original|short-first|long-first|lexicographic]", 91, "", -1, "",
        "", -1},
    {
        "--cardinality", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kEnum, "sequential|pairwise|hybrid|native",
        "Exactly-one cardinality encoding",
        "sequential",
        " [--cardinality sequential|pairwise|hybrid|native]", 13, "", -1, "",
        "", -1},
    {
        "--pairwise-threshold", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kSignedInt, "N",
        "Input count at or above which the pairwise cardinality encoding is used",
        "8",
        " [--pairwise-threshold N]", 14, "", -1, "",
        "", -1},
    {
        "--no-cegar", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Disable CEGAR row refinement",
        "cegar on",
        " [--no-cegar]", 6, "", -1, "",
        "", -1},
    {
        "--truth-table-ops", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Encode operators by truth-table positions (truth-table operators)",
        "auto",
        " [--truth-table-ops", 41, "", -1, "",
        "", -1},
    {
        "--no-truth-table-ops", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Disable truth-table operators",
        "auto",
        "|--no-truth-table-ops]", 42, "", -1, "",
        "", -1},
    {
        "--factored-mux", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Factor selector-controlled fanin muxes from shared gate-operator "
        "semantics",
        "off",
        " [--factored-mux]", 15, "", -1, "",
        "", -1},
    {
        "--prune-output-canalization", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Prune by target-derived restrictions on the final gate and "
        "primary-input fanout",
        "off",
        " [--prune-output-canalization]", 16, "", -1, "",
        "", -1},
    {
        "--first-gate-bounds", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Apply first-gate bounds",
        "off",
        " [--first-gate-bounds]", 17, "", -1, "",
        "", -1},
    {
        "--cofactor-reader-caps", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Apply cofactor reader caps",
        "off",
        " [--cofactor-reader-caps]", 18, "", -1, "",
        "", -1},
    {
        "--residual-frontier", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Use the residual-frontier inequality in cofactor reader caps",
        "off",
        " [--residual-frontier]", 19, "", -1, "",
        "", -1},
    {
        "--complexity-bounds", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Enable complexity bounds (exhaustive small-function lookup and "
        "recursive bounds)",
        "off",
        " [--complexity-bounds]", 21, "", -1, "",
        "", -1},
    {
        "--fanout-elimination-bound", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Generalize elimination to every cared opposite-output pair; also "
        "strengthens reader caps",
        "off",
        " [--fanout-elimination-bound]", 22, "", -1, "",
        "", -1},
    {
        "--trust-archived-bounds", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Trust archived bounds without proof checking; also enables "
        "--complexity-bounds",
        "off",
        " [--trust-archived-bounds]", 26, "", -1, "",
        "", -1},
    {
        "--constructive", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Run the constructive witness pre-search; also enables "
        "--complexity-bounds",
        "off",
        " [--constructive]", 28, "", -1, "",
        "", -1},
    {
        "--construct-only", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Run only the constructive search; also enables --constructive and "
        "--complexity-bounds",
        "off",
        " [--construct-only]", 29, "", -1, "",
        "", -1},
    {
        "--recursive-constructive", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Enable recursive constructive search; also enables --constructive and "
        "--complexity-bounds",
        "off",
        " [--recursive-constructive]", 30, "", -1, "",
        "", -1},
    {
        "--constructive-attempts", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kUnsigned, "N",
        "Constructive pre-search attempt cap (must be positive)",
        "50000",
        " [--constructive-attempts N]", 31, "", -1, "",
        "", -1},
    {
        "--constructive-extra-gates", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kSignedInt, "0..3",
        "Extra gates allowed for the constructive search (0..3)",
        "2",
        " [--constructive-extra-gates 0..3]", 32, "", -1, "",
        "", -1},
    {
        "--witness-cache", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kFile, "PATH",
        "Witness cache path; also enables --complexity-bounds",
        "none",
        " [--witness-cache PATH]", 33, "", -1, "",
        "", -1},
    {
        "--search-profile", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kEnum, "standard|light|adaptive",
        "Search profile",
        "standard",
        " [--search-profile standard|light|adaptive]", 34, "", -1, "",
        "", -1},
    {
        "--light-conflicts", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kUnsigned, "N",
        "Conflict limit for the light search profile (must be positive)",
        "10000",
        " [--light-conflicts N]", 35, "", -1, "",
        "", -1},
    {
        "--bound-only", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Print only the mathematical lower bound and exit without budgeted search",
        "off",
        " [--bound-only]", 27, "", -1, "",
        "", -1},
    {
        "--recursive-gate-elimination", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Enable recursive gate elimination; also enables --complexity-bounds",
        "off",
        " [--recursive-gate-elimination]", 36, "", -1, "",
        "", -1},
    {
        "--elimination-max-slack", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kSignedInt, "N",
        "Maximum elimination slack (must be nonnegative)",
        "2",
        " [--elimination-max-slack N]", 37, "", -1, "",
        "", -1},
    {
        "--single-reader-constraints", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Enable single-reader constraints",
        "off",
        " [--single-reader-constraints]", 38, "", -1, "",
        "", -1},
    {
        "--reader-subsets", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kSignedInt, "N",
        "Maximum reader subset size",
        "1",
        " [--reader-subsets N]", 20, "", -1, "",
        "", -1},
    {
        "--essential-input-coverage", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Require essential-input coverage",
        "off",
        " [--essential-input-coverage]", 39, "", -1, "",
        "", -1},
    {
        "--signed-paths", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Enable signed-path constraints",
        "off",
        " [--signed-paths]", 40, "", -1, "",
        "", -1},
    {
        "--prefix-colex", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Encode colex order through the sequential fanin selector prefixes",
        "off",
        " [--prefix-colex]", 43, "", -1, "",
        "", -1},
    {
        "--all-steps-used", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Require all steps to be used (minimum-search constraint)",
        "on",
        " [--all-steps-used", 77, "", -1, "",
        "", -1},
    {
        "--no-all-steps-used", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Do not require all steps to be used",
        "on",
        "|--no-all-steps-used]", 78, "", -1, "",
        "", -1},
    {
        "--symvar", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Enable symmetric-input ordering (Percy symvar)",
        "auto",
        " [--symvar", 63, "", -1, "",
        "", -1},
    {
        "--no-symvar", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Disable symmetric-input ordering",
        "auto",
        "|--no-symvar]", 64, "", -1, "",
        "", -1},
    {
        "--auto", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Interleave several solver configurations per budget, Levin-style (auto "
        "mode)",
        "off",
        " [--auto", 68, "", -1, "",
        "", -1},
    {
        "--conflict-budget", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kUnsigned, "N",
        "Per-budget cumulative conflict budget across incremental SAT calls (0 = "
        "none)",
        "0 (none)",
        " [--conflict-budget N]", 70, "", -1, "",
        "", -1},
    {
        "--auto-conflicts", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kUnsigned, "N",
        "Per-slice conflict budget in --auto mode",
        "20000",
        " [--auto-conflicts N]]", 69, "", -1, "",
        "", -1},
    {
        "--time-limit", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNonnegativeSeconds, "S",
        "Overall time limit in seconds (nonnegative; 0 = none); --auto "
        "extrapolation stops past it",
        "0 (none)",
        " [--time-limit S]", 71, "", -1, "",
        "", -1},
    {
        "--symgroup", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Enable signed-symmetry ordering",
        "auto",
        " [--symgroup", 65, "", -1, "",
        "", -1},
    {
        "--no-symgroup", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Disable signed-symmetry ordering",
        "auto",
        "|--no-symgroup]", 66, "", -1, "",
        "", -1},
    {
        "--symmetry-limit", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kSignedInt, "N",
        "Maximum symmetries considered in symmetry ordering (smallest support "
        "first)",
        "64",
        " [--symmetry-limit N]", 67, "", -1, "",
        "", -1},
    {
        "--colex-fanins", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Enforce colex fanin order",
        "on",
        " [--colex-fanins", 79, "", -1, "",
        "", -1},
    {
        "--no-colex-fanins", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Disable colex fanin order (also clears --prefix-colex)",
        "on",
        "|--no-colex-fanins]", 80, "", -1, "",
        "", -1},
    {
        "--operator-order", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kEnum, "native|percy|none",
        "Operator order policy",
        "native",
        " [--operator-order native|percy|none]", 81, "", -1, "",
        "", -1},
    {
        "--no-operator-order", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Disable operator-order constraints",
        "native (on)",
        "", -1, "", -1, "",
        "", -1},
    {
        "--no-basic-noreapply", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Disable basic no-reapplication constraints",
        "on",
        " [--no-basic-noreapply]", 82, "", -1, "",
        "", -1},
    {
        "--no-basic-and-absorption", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Disable basic AND-absorption constraints",
        "on",
        " [--no-basic-and-absorption]", 83, "", -1, "",
        "", -1},
    {
        "--no-basic-or-absorption", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Disable basic OR-absorption constraints",
        "on",
        " [--no-basic-or-absorption]", 84, "", -1, "",
        "", -1},
    {
        "--blocking-literals", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Enable blocking literals (the default; kept for old scripts)",
        "on",
        "", -1, "", -1, "",
        "", -1},
    {
        "--no-blocking-literals", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Disable blocking literals",
        "on",
        " [--no-blocking-literals]", 61, "", -1, "",
        "", -1},
    {
        "--shrink", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Enable learned-clause shrinking",
        "off",
        " [--shrink]", 62, "", -1, "",
        "", -1},
    {
        "--no-shrink", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Disable learned-clause shrinking",
        "off",
        "", -1, "", -1, "",
        "", -1},
    {
        "--synthesis-branching", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Enable synthesis branching",
        "off",
        " [--synthesis-branching]", 105, "", -1, "",
        "", -1},
    {
        "--clause-subsumption", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Enable clause subsumption",
        "off",
        " [--clause-subsumption]", 75, "", -1, "",
        "", -1},
    {
        "--binary-implication-simplification", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Enable binary implication simplification",
        "off",
        " [--binary-implication-simplification]", 76, "", -1, "",
        "", -1},
    {
        "--no-clause-minimization", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Disable clause minimization",
        "on",
        " [--no-clause-minimization]", 74, "", -1, "",
        "", -1},
    {
        "--fence-topology", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Enable the topology fence",
        "off",
        " [--fence-topology]", 44, "", -1, "",
        "", -1},
    {
        "--filter-fences", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Skip fences violating higher-level fanin-slot capacity",
        "off",
        " [--filter-fences]", 45, "", -1, "",
        "", -1},
    {
        "--fence-workers", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kSignedInt, "N",
        "Topology fence worker pool size",
        "1",
        " [--fence-workers N]", 46, "", -1, "",
        "", -1},
    {
        "--portfolio", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kSignedInt, "N",
        "Portfolio workers per budget (N >= 1)",
        "1",
        " [--portfolio N]", 47, "", -1, "",
        "", -1},
    {
        "--portfolio-diversify-restarts", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Rotate CDCL restarts across portfolio workers",
        "off",
        " [--portfolio-diversify-restarts]", 48, "", -1, "",
        "", -1},
    {
        "--cubes", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kSignedInt, "N",
        "Cube workers per budget (0 = off; the internal default is auto)",
        "auto (-1; --cubes 0 = off)",
        " [--cubes N]", 49, "", -1, "",
        "", -1},
    {
        "--cube-depth", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kSignedInt, "d",
        "Cube split depth in gates (d >= 1)",
        "2",
        " [--cube-depth d]", 50, "", -1, "",
        "", -1},
    {
        "--no-cube-reuse", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Disable per-thread encoding reuse across cubes",
        "on",
        "", -1, "", -1, "",
        "", -1},
    {
        "--no-cube-split", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Disable splitting long-running cubes",
        "on",
        " [--no-cube-split]", 51, "", -1, "",
        "", -1},
    {
        "--cube-hard-first", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Hand out base cubes in reverse index order (hard cubes first)",
        "off",
        " [--cube-hard-first]", 59, "", -1, "",
        "", -1},
    {
        "--no-cube-hard-defaults", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Disable the hard-budget cube defaults",
        "on",
        " [--no-cube-hard-defaults]", 58, "", -1, "",
        "", -1},
    {
        "--cube-core-skip", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Skip cubes ruled out by a refuting cube's assumption core",
        "off",
        " [--cube-core-skip]", 55, "", -1, "",
        "", -1},
    {
        "--cube-share", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Share learned clauses between cube workers",
        "off",
        " [--cube-share", 56, "", -1, "",
        "", -1},
    {
        "--cube-share-live", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Exchange cube clauses live, during search, with adaptive LBD filtering",
        "off",
        "", -1, "", -1, "cube-share-live",
        "--cube-share-live", 0},
    {
        "--cube-share-size", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kSignedInt, "N",
        "Maximum literals in a shared cube clause (N >= 1; 0 size disables "
        "internally)",
        "2",
        " [--cube-share-size N]]", 57, "", -1, "",
        "", -1},
    {
        "--cube-split-levels", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kSignedInt, "L",
        "Cube split levels in gates deeper (L >= 1)",
        "1",
        " [--cube-split-levels L]", 52, "", -1, "",
        "", -1},
    {
        "--cube-split-factor", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNonnegativeNumber, "F",
        "Cube split factor times the mean finished cube runtime (F >= 0)",
        "0",
        " [--cube-split-factor F]", 53, "", -1, "",
        "", -1},
    {
        "--cube-split-min-seconds", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNonnegativeSeconds, "S",
        "Minimum cube runtime in seconds before it may split (S >= 0)",
        "1",
        " [--cube-split-min-seconds S]", 54, "", -1, "",
        "", -1},
    {
        "--full-noreapply", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Enable full no-reapplication constraints",
        "off",
        " [--full-noreapply]", 85, "", -1, "",
        "", -1},
    {
        "--signed-reconvergence-noreapply", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Enable signed-reconvergence no-reapplication constraints",
        "off",
        " [--signed-reconvergence-noreapply]", 86, "", -1, "",
        "", -1},
    {
        "--initial-variable-order", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kEnum, "creation|reverse|role",
        "Initial variable order",
        "creation",
        " [--initial-variable-order creation|reverse|role]", 92, "", -1, "",
        "", -1},
    {
        "--initial-polarity", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kEnum, "positive|negative",
        "Initial variable polarity",
        "positive",
        " [--initial-polarity positive|negative]", 93, "", -1, "",
        "", -1},
    {
        "--inprocess", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Enable probing, vivification and subsumption inprocessing at solve "
        "starts and between rounds",
        "off",
        " [--inprocess]", 95, "", -1, "",
        "", -1},
    {
        "--reduce", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kEnum, "lbd|size|scope|tiered-lbd|cadical|kissat",
        "Learned-clause reduction policy",
        "lbd",
        " [--reduce lbd|size|scope|tiered-lbd|cadical|kissat]", 94, "", -1, "",
        "", -1},
    {
        "--reduce-interval", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kUnsigned, "N",
        "Learned-clause reduction interval",
        "2000",
        " [--reduce-interval N]", 96, "", -1, "",
        "", -1},
    {
        "--reduce-increment", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kUnsigned, "N",
        "Learned-clause reduction increment (0 = geometric growth)",
        "300",
        " [--reduce-increment N]", 97, "", -1, "",
        "", -1},
    {
        "--restart", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kEnum, "geometric|luby|dynamic-lbd",
        "Restart policy",
        "geometric",
        " [--restart geometric|luby|dynamic-lbd]", 98, "", -1, "",
        "", -1},
    {
        "--proof-prefix", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kFile, "PATH",
        "Write DRUP proofs under this output prefix; enables proof production",
        "none",
        " [--proof-prefix PATH", 99, "", -1, "",
        "", -1},
    {
        "--lrup-prefix", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kFile, "PATH",
        "Write ASCII LRUP proofs under this output prefix; enables proof "
        "production",
        "none",
        " | --lrup-prefix PATH", 100, "", -1, "",
        "", -1},
    {
        "--aiger-out", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kFile, "FILE",
        "Write a SAT witness as ASCII AIGER (.aag); no file is written without a "
        "witness",
        "none",
        " [--aiger-out FILE]", 102, "", -1, "aiger-note",
        "--aiger-out", 0},
    {
        "--lrup-binary-prefix", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kFile, "PATH",
        "Write binary LRUP proofs under this output prefix; enables proof "
        "production",
        "none",
        " | --lrup-binary-prefix PATH]", 101, "", -1, "",
        "", -1},
    {
        "--cube-lrup", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Keep and check the cube LRUP package; enables proof production and "
        "proof checking",
        "off",
        " [--cube-lrup]", 60, "", -1, "",
        "", -1},
    {
        "--math-certificate", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kFile, "PATH",
        "Write a textual mathematical certificate to PATH; enables proof "
        "production and checking",
        "none",
        " [--math-certificate PATH", 23, "", -1, "",
        "", -1},
    {
        "--math-certificate-db", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kFile, "DIR",
        "Mathematical-certificate database directory; enables proof production "
        "and checking",
        "none",
        " | --math-certificate-db DIR]", 24, "", -1, "",
        "", -1},
    {
        "--certified-enum4", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Use the certified four-input enumeration bounds",
        "off",
        " [--certified-enum4]", 25, "", -1, "",
        "", -1},
    {
        "--check-proofs", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Check every UNSAT budget certificate with the independent checker "
        "before reporting it; enables proof production",
        "off",
        " [--check-proofs]", 73, "", -1, "",
        "", -1},
    {
        "--check-joined-drup", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Check joined DRUP proofs; also enables --check-proofs and proof "
        "production",
        "off",
        " [--check-joined-drup]", 104, "", -1, "",
        "", -1},
    {
        "--proof-timing", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Measure hot proof-recording code",
        "off",
        " [--proof-timing]", 103, "", -1, "",
        "", -1},
    {
        "--monotone", SynthesisOptionScope::kMain, SynthesisOptionArgKind::kNone, "",
        "Restrict to the monotone AND/OR basis (no free input or output negation)",
        "off",
        " [--monotone]", 72, "", -1, "",
        "", -1},
    {
        "--target", SynthesisOptionScope::kMulti, SynthesisOptionArgKind::kHexU64, "HEX[/CARE]",
        "Multi-output target truth table with optional /CARE mask (repeatable)",
        "required",
        "", -1, " --target HEX[/CARE] [--target HEX[/CARE] ...]", 2, "",
        "", -1},
    {
        "--conflict-limit", SynthesisOptionScope::kMulti, SynthesisOptionArgKind::kUnsigned, "N",
        "Multi-output conflict limit (0 = none)",
        "0 (none)",
        "", -1, " [--conflict-limit N]", 7, "",
        "", -1},
    {
        "--component-support-bound", SynthesisOptionScope::kMulti, SynthesisOptionArgKind::kEnum, "true",
        "Enable the component-support bound in multi-output search (only the "
        "value true is accepted)",
        "off",
        "", -1, " [--component-support-bound true]", 5, "",
        "", -1},
    {
        "--quadratic-profile-bound", SynthesisOptionScope::kMulti, SynthesisOptionArgKind::kEnum, "true",
        "Enable the quadratic-profile bound in multi-output search (only the "
        "value true is accepted)",
        "off",
        "", -1, " [--quadratic-profile-bound true]", 6, "",
        "", -1},
    {
        "--basis", SynthesisOptionScope::kMulti, SynthesisOptionArgKind::kEnum, "free-complement|counted-not",
        "Multi-output gate basis",
        "free-complement",
        "", -1, " [--basis free-complement|counted-not]", 4, "",
        "", -1},
}};

// Assemble the exact --help text (LF line endings; std::cerr applies
// the platform text-mode translation, as the former literals did).
// The cube-share-live section precedes the multi-output synopsis; the
// start-note and aiger-note sections follow the fixed truth-table line.
inline std::string synthesis_help_text() {
  auto append_section = [](std::string& out, std::string_view id) {
    for (const auto& section : kSynthesisHelpSections) {
      if (section.id != id) continue;
      out += section.prefix;
      for (int order = 0; order < static_cast<int>(kSynthesisHelpTable.size()); ++order) {
        for (const auto& entry : kSynthesisHelpTable) {
          if (entry.section == section.id && entry.section_order == order)
            out += entry.help_piece;
        }
      }
      out += section.suffix;
      out += '\n';
    }
  };
  std::string out = "usage: synsat_synth";
  for (int order = 0; order < static_cast<int>(kSynthesisHelpTable.size()); ++order) {
    for (const auto& entry : kSynthesisHelpTable) {
      if (entry.usage_order == order) out += entry.usage_piece;
    }
  }
  out += '\n';
  append_section(out, "cube-share-live");
  out += "       synsat_synth";
  for (int order = 0; order < static_cast<int>(kSynthesisHelpTable.size()); ++order) {
    for (const auto& entry : kSynthesisHelpTable) {
      if (entry.multi_usage_order == order) out += entry.multi_usage_piece;
    }
  }
  out += '\n';
  out += "truth-table bit t is the target value at assignment row t; input i is bit i of t.\n";
  append_section(out, "start-note");
  append_section(out, "aiger-note");
  return out;
}
