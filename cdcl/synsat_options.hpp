// synsat_options.hpp -- single-source option registry for the `synsat` CLI
// (stage 1: documentation source; the hand-written parser in cdcl/main.cpp
// is unchanged and remains authoritative for parsing. Stage 2 may derive
// the parser, man page and completions from this table.)
//
// Inventory: every `--name` accepted by the `arg == "--..."` chain in
// cdcl/main.cpp (90 names at eb02f0d, 91 with --diagnose, 92 with
// --require-proof), plus the
// `--stats=json` alias noted
// on --stats-json. External-helper spellings passed to satsuma
// (--file/--out-file) are not synsat CLI flags and are excluded.
//
// Field conventions:
//   name            the flag spelling, e.g. "--reduce"
//   arg_kind        how the parser consumes the following argument
//   arg_display     metavariable shown where a value is taken ("" for kNone)
//   help            one-line description (no newline); curated from the
//                   parser branch and --print-config defaults
//   default_display effective value when the flag is absent ("" only for
//                   --help/--version, which carry no setting)
//   usage_piece     exact fragment this flag contributes to the one-line
//                   usage synopsis ("" = not shown there); includes its
//                   leading separator and any brackets
//   usage_order     position of usage_piece in the synopsis (-1 if none)
//   section         id of the --help paragraph this flag is a piece of
//                   ("" = not a piece in any paragraph)
//   help_piece      exact fragment this flag contributes to that paragraph
//                   (includes its leading separator/punctuation)
//   section_order   position of help_piece within its section (-1 if none)
//
// synsat_help_text() assembles --help solely from the pieces below plus
// the fixed section prefixes/suffixes in kSynsatHelpSections and two fixed
// non-option lines (the usage trailer and the exit-codes line). The
// output is grouped: after the unchanged usage/exit-codes lines, each
// section prints as a headed group (prefix as a capitalized header
// line, one help_piece per indented line, suffix appended to the last
// piece's line), with body lines wrapped at 100 columns. Changing
// a piece here changes --help; tests/test_synsat_options.cpp pins the
// structural invariants (no duplicates, contiguous orders, parser-name set).
#pragma once

#include <array>
#include <string>
#include <string_view>

enum class SynsatOptionArgKind {
  kNone,                // boolean/action flag, consumes no argument
  kFile,                // next argv is a file/path string value
  kUnsigned,            // next argv is an unsigned integer (N/K/D)
  kEnum,                // next argv is one of arg_display alternatives
  kPositiveSeconds,     // next argv is a positive number of seconds (S)
  kNonnegativeSeconds,  // next argv is a nonnegative number of seconds (S)
  kNonnegativeNumber,   // next argv is a nonnegative number (GB)
  kPercent,             // next argv is a percentage (PCT)
};

inline constexpr std::string_view synsat_option_arg_kind_name(
    SynsatOptionArgKind kind) {
  switch (kind) {
    case SynsatOptionArgKind::kNone: return "none";
    case SynsatOptionArgKind::kFile: return "file";
    case SynsatOptionArgKind::kUnsigned: return "unsigned";
    case SynsatOptionArgKind::kEnum: return "enum";
    case SynsatOptionArgKind::kPositiveSeconds: return "positive-seconds";
    case SynsatOptionArgKind::kNonnegativeSeconds: return "nonnegative-seconds";
    case SynsatOptionArgKind::kNonnegativeNumber: return "nonnegative-number";
    case SynsatOptionArgKind::kPercent: return "percent";
  }
  return "none";
}

struct SynsatOption {
  std::string_view name;
  SynsatOptionArgKind arg_kind;
  std::string_view arg_display;
  std::string_view help;
  std::string_view default_display;
  std::string_view usage_piece;
  int usage_order;
  std::string_view section;
  std::string_view help_piece;
  int section_order;
};

struct SynsatHelpSection {
  std::string_view id;
  std::string_view prefix;  // text before the first piece (no newline)
  std::string_view suffix;  // text after the last piece (no newline)
};

// --help groups in output order. Prefixes become the group header
// lines; suffixes carry the prose that belongs to no single flag
// (e.g. the kissat-lane consequences) and are appended to the last
// piece's line; every flag-specific fragment is a help_piece in
// kSynsatHelpTable.
inline constexpr std::array<SynsatHelpSection, 11> kSynsatHelpSections{{
    {"strategies", "optional search strategies: ", " (all four)"},
    {"cubes", "cube-and-conquer: ", ""},
    {"symmetry", "unverified symmetry breaking: ", "; preprocesses with satsuma fix; UNSAT answers then have no proof and print 'c UNVERIFIED', so a proof "
        "request (--proof/--lrup/--lrup-binary/--certified) fences the sequential transform off and proof-solves the original CNF instead (--cube-lrup stays refused); SAT models are checked against the original formula; with --competitive "
        "(cascade/sharing race) it instead runs concurrently as the proof-ineligible satsuma-lane, which "
        "proof options disable"},
    {"kissat-lane", "external kissat lane (competitive races only): ", "; a competitive race runs kissat as the appended kissat-lane on the original formula unless "
        "SYNSAT_NO_KISSAT_LANE=1; SAT models are verified against the original formula, UNSAT answers are "
        "unverified (proof options discard and re-solve); a second appended kissat-proof-lane (same binary, "
        "unless SYNSAT_NO_KISSAT_PROOF_LANE=1) runs --factor=false with a binary DRUP proof, transcodes and "
        "checks it in-core against the original formula within the remaining budget: verified UNSAT is "
        "proof-backed, unchecked UNSAT is unverified like kissat-lane; when the factored lane wins UNSAT "
        "first, the race waits for a still-running proof lane whose budget-partitioned finish fits the "
        "remaining --time-limit instead of declaring the unverified verdict "
        "(SYNSAT_NO_KISSAT_PROOF_PREFERENCE=1 restores immediate wins; never waits without a finite time "
        "limit or under proof options); a third appended kissat-seed-lane (same binary, unless "
        "SYNSAT_NO_KISSAT_SEED_LANE=1) runs the factored configuration plus --seed=$SYNSAT_KISSAT_SEED "
        "(default 1, an integer in [0,2147483647]; invalid disables the lane): SAT model-verified, UNSAT "
        "unverified like kissat-lane"},
    {"kissat-wrapper", "sequential one-core kissat wrapper: ", ""},
    {"xor-gauss", "unverified OR-pair XOR preprocessing: ", ""},
    {"feature-transform", "unverified pair-feature preprocessing: ", ""},
    {"binary-factor", "unverified binary-clause factorization: ", "; formulas with no factoring blocks fall through to the normal solve"},
    {"quality-of-life", "quality-of-life: ", ""},
    {"initial-phases", "initial phases: ", ""},
    {"rephase-kissat", "rephasing: ", ""},
}};

// Every synsat CLI flag, in parser order in cdcl/main.cpp.
inline constexpr std::array<SynsatOption, 93> kSynsatHelpTable{{
    {
        "--reduce", SynsatOptionArgKind::kEnum, "cadical|lbd|size|scope|tiered-lbd|kissat",
        "Clause-database reduction policy",
        "cadical",
        " [--reduce cadical(default)|lbd|size|scope|tiered-lbd|kissat]", 0, "", "", -1},
    {
        "--reduce-interval", SynsatOptionArgKind::kUnsigned, "N",
        "Learned-clause reduction interval",
        "0 (solver default)",
        " [--reduce-interval N]", 1, "", "", -1},
    {
        "--reduce-increment", SynsatOptionArgKind::kUnsigned, "N",
        "Reduction interval increment",
        "0 (solver default)",
        " [--reduce-increment N]", 2, "", "", -1},
    {
        "--proof", SynsatOptionArgKind::kFile, "FILE",
        "Write a DRUP proof of unsatisfiability to FILE (disables inprocessing; prefer --lrup for proof runs)",
        "none",
        " [--proof FILE", 33, "", "", -1},
    {
        "--lrup", SynsatOptionArgKind::kFile, "FILE",
        "Write an ASCII LRUP proof to FILE (keeps inprocessing; preferred over --proof/DRUP for proof runs)",
        "none",
        " | --lrup FILE", 34, "", "", -1},
    {
        "--lrup-binary", SynsatOptionArgKind::kFile, "FILE",
        "Write a binary LRUP proof to FILE (keeps inprocessing; preferred over --proof/DRUP for proof runs)",
        "none",
        " | --lrup-binary FILE]", 35, "", "", -1},
    {
        "--restart", SynsatOptionArgKind::kEnum, "geometric|luby|dynamic-lbd",
        "Restart policy",
        "geometric",
        " [--restart geometric|luby|dynamic-lbd]", 3, "", "", -1},
    {
        "--initial-polarity", SynsatOptionArgKind::kEnum, "positive|negative",
        "Initial variable polarity",
        "positive",
        " [--initial-polarity positive|negative]", 4, "", "", -1},
    {
        "--initial-phases", SynsatOptionArgKind::kFile, "FILE",
        "Seed per-variable saved phases from a strict Kissat-model file (plain CDCL only)",
        "none",
        " [--initial-phases FILE]", 5, "initial-phases", "--initial-phases FILE (plain CDCL only; strict Kissat-model file seeding per-variable saved phases; "
        "malformed files and model-vs-CNF size mismatches exit 2 without solving)", 0},
    {
        "--stats", SynsatOptionArgKind::kNone, "",
        "Print solver statistics",
        "off",
        " [--stats]", 49, "", "", -1},
    {
        "--stats-json", SynsatOptionArgKind::kNone, "",
        "Emit one JSON statistics line to stderr; implies --stats (also spelled --stats=json)",
        "off",
        "", -1, "quality-of-life", "--stats-json (emit one JSON stats line to stderr with --stats; implies --stats, also spelled "
        "--stats=json; the JSON carries trust_tier=proof-backed|unverified|unknown)", 2},
    {
        "--phase-timing", SynsatOptionArgKind::kNone, "",
        "Enable per-phase ns timers (propagate/minimize/reduce/GC) in stats-json (plain CDCL only; default off)",
        "off",
        "", -1, "quality-of-life", "--phase-timing (per-phase ns timers in --stats-json; default off)", 15},
    {
        "--progress", SynsatOptionArgKind::kNone, "",
        "Force periodic progress updates on stderr",
        "auto (stderr TTY only)",
        " [--progress", 50, "quality-of-life", "--progress", 11},
    {
        "--no-progress", SynsatOptionArgKind::kNone, "",
        "Disable progress updates",
        "auto (stderr TTY only)",
        "|--no-progress]", 51, "quality-of-life", "/--no-progress (override progress reporter; default is stderr-TTY only; "
        "SYNSAT_PROGRESS=force|off|auto also controls it; force-on is not for benchmark timing)", 12},
    {
        "--certified", SynsatOptionArgKind::kNone, "",
        "Require a proof-backed emitted verdict (fences off unverified lanes; competitive UNSAT is re-solved "
        "with proof recording)",
        "off",
        "", -1, "quality-of-life", "--certified (emitted verdict must be proof-backed: unverified specialist lanes/transforms are fenced "
        "off and a competitive UNSAT is discarded and re-solved with proof recording even when no proof file "
        "is requested; default off; also spelled --require-proof; for a proof file prefer --lrup over --proof, "
        "since DRUP disables inprocessing and LRUP keeps it)", 0},
    {
        "--require-proof", SynsatOptionArgKind::kNone, "",
        "Alias of --certified: require a proof-backed UNSAT verdict (without one, UNKNOWN/exit 0; SAT --no-model stays unverified)",
        "off",
        "", -1, "quality-of-life", "--require-proof (alias of --certified: an UNSAT verdict is emitted only with a "
        "proof-backed tier, otherwise UNKNOWN/exit 0; SAT --no-model/truncated stays unverified exit 10, "
        "so check model_emitted for a witness guarantee; default off)", 1},
    {
        "--print-config", SynsatOptionArgKind::kNone, "",
        "Print effective key=value configuration to stdout and exit 0 without solving",
        "off",
        "", -1, "quality-of-life", "--print-config (print effective key=value configuration to stdout and exit 0 without solving)", 3},
    {
        "--diagnose", SynsatOptionArgKind::kNone, "",
        "Load the input and print a scout report (enc_* histogram, router fingerprint, AMO/XOR/Farkas detector counts) to stdout and exit 0 without solving",
        "off",
        "", -1, "quality-of-life", "--diagnose (load input and print vars/clauses/length histogram, router fingerprint tier label and "
        "read-only detector scout counts -- AMO greedy clique cover, XOR prim/super blocks, Farkas partition -- to stdout and exit 0 without solving; "
        "symmetry is not probed; --stats-json is ignored in this mode)", 14},
    {
        "--no-model", SynsatOptionArgKind::kNone, "",
        "Suppress model (v-line) output on satisfiable inputs",
        "model output on",
        "", -1, "quality-of-life", "--no-model (suppress v-lines on SAT)", 4},
    {
        "--check-proof", SynsatOptionArgKind::kNone, "",
        "Verify a DRUP/LRUP proof (--check-proof CNF PROOF); JSON verdict on stdout",
        "off",
        "", -1, "quality-of-life", "--check-proof CNF PROOF (verify a DRUP/LRUP proof, JSON verdict to stdout; exit 0 verified, 1 "
        "rejected, 2 usage/io error)", 10},
    {
        "--dump-transformed-cnf", SynsatOptionArgKind::kFile, "FILE",
        "Write the transformed CNF (--symmetry/--feature-transform/--binary-factor)",
        "none",
        "", -1, "quality-of-life", "--dump-transformed-cnf FILE (write the transformed CNF for "
        "--symmetry/--feature-transform/--binary-factor)", 9},
    {
        "--competitive-threads", SynsatOptionArgKind::kUnsigned, "N",
        "Cap competitive lane threads (0 = auto)",
        "0 (auto)",
        "", -1, "quality-of-life", "--competitive-threads N (cap competitive lane threads; 0=auto)", 5},
    {
        "--binary-factor-gate", SynsatOptionArgKind::kPercent, "PCT",
        "Admit binary-factor only if binary-clause reduction is >= PCT percent or it introduces >= 100 aux "
        "vars (0 = off)",
        "5",
        "", -1, "quality-of-life", "--binary-factor-gate PCT (admit the binary-factor transform only if its binary-clause reduction is "
        ">= PCT%% or it introduces >=100 aux vars; 0=off; CLI default 5 (GATEPASS GO: PAR-2 neutral +1.05%%, "
        "zero flips); admission is logged)", 6},
    {
        "--router-shadow", SynsatOptionArgKind::kNone, "",
        "Log the router fingerprint tier label (observability only)",
        "off",
        "", -1, "quality-of-life", "--router-shadow (log the router fingerprint tier label; no behaviour change)", 8},
    {
        "--strategy", SynsatOptionArgKind::kEnum, "auto|cdcl|competitive|cubes|symmetry|feature-transform|binary-factor|xor-gauss",
        "Select search strategy (auto = competitive race plus router shadow label)",
        "none",
        "", -1, "quality-of-life", "--strategy auto|cdcl|competitive|cubes|symmetry|feature-transform|binary-factor|xor-gauss (auto = "
        "competitive race + router shadow label; shadow is observability only, tiers are logged not acted on)", 7},
    {
        "--no-modes", SynsatOptionArgKind::kNone, "",
        "Turn off focused/stable mode switching",
        "modes on",
        " | --no-modes]", 40, "", "", -1},
    {
        "--modes", SynsatOptionArgKind::kNone, "",
        "Enable focused/stable mode switching (VSIDS focused variant)",
        "modes on",
        " [--modes (default)", 36, "", "", -1},
    {
        "--modes-vsids", SynsatOptionArgKind::kNone, "",
        "Enable mode switching with VSIDS focused variant",
        "vsids variant (the default)",
        " | --modes-vsids", 37, "", "", -1},
    {
        "--modes-vmtf", SynsatOptionArgKind::kNone, "",
        "Enable mode switching with VMTF focused variant",
        "vsids variant (the default)",
        " | --modes-vmtf", 38, "", "", -1},
    {
        "--modes-stable", SynsatOptionArgKind::kNone, "",
        "Enable stable-mode-only switching",
        "vsids variant (the default)",
        " | --modes-stable", 39, "", "", -1},
    {
        "--rephase-kissat", SynsatOptionArgKind::kNone, "",
        "Use Kissat-style rephasing inside mode switching",
        "off (legacy B,O,B,I)",
        " [--rephase-kissat", 41, "rephase-kissat", "--rephase-kissat (Kissat-style rephasing inside mode switching: stable-only B,W,I,B,W,O schedule, "
        "1000*k*log10(k+9)^3 cadence, flush before firing; default off = legacy B,O,B,I; inert with "
        "--no-modes)", 0},
    {
        "--no-rephase-kissat", SynsatOptionArgKind::kNone, "",
        "Use legacy rephasing (B,O,B,I)",
        "off (legacy B,O,B,I)",
        " | --no-rephase-kissat (default)]", 42, "", "", -1},
    {
        "--inprocess-anytime", SynsatOptionArgKind::kNone, "",
        "Run due inprocessing rounds without waiting for a restart",
        "off",
        " [--inprocess-anytime]", 43, "", "", -1},
    {
        "--seed", SynsatOptionArgKind::kUnsigned, "N",
        "Random seed (0 = legacy unseeded; needs > 0 for --cold-restart-interval)",
        "0 (legacy)",
        " [--seed N]", 44, "", "", -1},
    {
        "--conflicts", SynsatOptionArgKind::kUnsigned, "N",
        "Plain CDCL conflict limit (0 = unlimited)",
        "0 (unlimited)",
        " [--conflicts N]", 45, "quality-of-life", "--conflicts N (plain CDCL conflict limit, 0 = unlimited)", 13},
    {
        "--cold-restart-interval", SynsatOptionArgKind::kUnsigned, "K",
        "Cold-restart interval (requires --seed > 0)",
        "0 (off)",
        " [--cold-restart-interval K (requires --seed > 0)]", 46, "", "", -1},
    {
        "--stall-inprocess", SynsatOptionArgKind::kNone, "",
        "Enable stall inprocessing",
        "off",
        " [--stall-inprocess]", 47, "", "", -1},
    {
        "--time-limit", SynsatOptionArgKind::kPositiveSeconds, "S",
        "Stop after S seconds and report UNKNOWN",
        "0 (none)",
        " [--time-limit S]", 48, "cubes", "[--time-limit S]", 7},
    {
        "--symmetry", SynsatOptionArgKind::kNone, "",
        "Preprocess with satsuma fix symmetry breaking (unverified UNSAT; proof options fence it off)",
        "off",
        "", -1, "symmetry", "--symmetry", 0},
    {
        "--xor-gauss", SynsatOptionArgKind::kNone, "",
        "OR-pair XOR GF(2) preprocessing (unverified except certified LRUP paths)",
        "off",
        "", -1, "xor-gauss", "--xor-gauss detects contiguous blocks equivalent to S1^S2^S3=c over ORs of variable pairs, "
        "eliminates them over GF(2), and refutes the formula if that system is inconsistent; UNSAT answers "
        "from the elimination then have no proof and print 'c UNVERIFIED'; with --lrup/--lrup-binary a "
        "prim-affine refutation is instead certified by a self-checked LRUP resolution proof, and with --lrup "
        "a super-only refutation by a self-checked DEFINE+GAUSS text certificate (--proof/--cube-lrup are "
        "refused; --lrup-binary super-only and over-cap refutations fall through to a proof-recording solve); "
        "consistent systems fall through to the normal solve", 0},
    {
        "--feature-transform", SynsatOptionArgKind::kNone, "",
        "Pair-feature preprocessing rewrite (unverified; proof options fence it off)",
        "off",
        "", -1, "feature-transform", "--feature-transform detects exact-varset blocks (<=6 vars) factoring through pair features "
        "(XOR/OR/AND of variable pairs), rewrites them over fresh super-variables, and solves the transformed "
        "CNF sequentially; UNSAT answers from the transform then have no proof against the original clauses "
        "and print 'c UNVERIFIED', so a proof request (--proof/--lrup/--lrup-binary/--certified) fences the "
        "transform off and proof-solves the original CNF instead (--cube-lrup stays refused); formulas with "
        "no factoring blocks fall through to the normal solve", 0},
    {
        "--binary-factor", SynsatOptionArgKind::kNone, "",
        "Binary-clause biclique factorization preprocessing (unverified; proof options fence it off)",
        "off",
        "", -1, "binary-factor", "--binary-factor detects bicliques K_{k,m} in the binary-clause graph, rewrites each block over a "
        "fresh divider variable ((e|fi) + (-e|qj) replacing the k*m clauses), and solves the transformed CNF "
        "sequentially; UNSAT answers from the transform then have no proof against the original clauses and "
        "print 'c UNVERIFIED', so a proof request (--proof/--lrup/--lrup-binary/--certified) fences the "
        "transform off and proof-solves the original CNF instead (--cube-lrup stays refused)", 0},
    {
        "--binary-factor-bound", SynsatOptionArgKind::kUnsigned, "N",
        "Apply --binary-factor only to blocks whose reduction (k-1)m-k exceeds N",
        "0",
        "", -1, "binary-factor", "; --binary-factor-bound N applies only blocks whose reduction (k-1)m-k exceeds N (default 0, kissat "
        "parity)", 1},
    {
        "--satsuma", SynsatOptionArgKind::kFile, "PATH",
        "Path to the external satsuma helper",
        "beside exe, then $SYNSAT_SATSUMA, then PATH",
        "", -1, "symmetry", "[--satsuma PATH (default: satsuma next to this program, then $SYNSAT_SATSUMA, then PATH)]", 1},
    {
        "--kissat", SynsatOptionArgKind::kFile, "PATH",
        "Path to the external kissat helper (competitive lanes, --kissat-wrapper)",
        "beside exe, then $SYNSAT_KISSAT, then PATH",
        "", -1, "kissat-lane", "--kissat PATH (default: kissat next to this program, then $SYNSAT_KISSAT, then PATH)", 0},
    {
        "--kissat-wrapper", SynsatOptionArgKind::kNone, "",
        "Sequential one-core kissat wrapper mode",
        "off",
        "", -1, "kissat-wrapper", "--kissat-wrapper runs bounded slices on the single core, then stock kissat on the original CNF: (A) "
        "xor-gauss GF(2) attempt (SYNSAT_KWRAP_GF2_S, default 1.0s total for analysis plus proof build; a "
        "refutation is proof-backed when the prim LRUP / super DEFINE+GAUSS builder and its in-core "
        "self-check fit the remaining slice budget -- SYNSAT_KWRAP_GF2_PROOF=0 restores the unverified fast "
        "accept -- otherwise slice A yields no verdict and falls through; under --lrup/--certified builders "
        "run unbounded as for --xor-gauss), (B) satsuma fix refutation-only attempt (SYNSAT_KWRAP_SATSUMA_S, "
        "default 0.5s; success iff its output contains an empty clause), (C) pair-feature attempt "
        "(SYNSAT_KWRAP_FEATURE_S, default 2.0s, analyze deadline + interrupted transformed solve; SAT models "
        "are verified against the original CNF), (main) stock kissat --kissat resolution (explicit, beside "
        "exe, $SYNSAT_KISSAT, PATH) with the remaining --time-limit budget; SAT models are verified, UNSAT is "
        "unverified. Kissat unavailable falls through to plain sequential CDCL with the remaining budget. "
        "This mode is sequential and one-core: "
        "--competitive/--cubes/--strategy/--symmetry/--xor-gauss/--feature-transform/--binary-factor/--confli"
        "cts/--initial-phases are refused with it, as is --proof (DRUP; use --lrup/--lrup-binary/--certified, "
        "under which unverified slice UNSAT verdicts are discarded and re-solved with proof recording)", 0},
    {
        "--symmetry-limit", SynsatOptionArgKind::kPositiveSeconds, "S",
        "Symmetry preprocessing time limit in seconds",
        "0 (auto)",
        "", -1, "symmetry", "[--symmetry-limit S (default: a quarter of --time-limit, capped at 30s, else none)]", 2},
    {
        "--specialists", SynsatOptionArgKind::kNone, "",
        "Run the competitive specialists lane",
        "off",
        "", -1, "strategies", "--specialists", 0},
    {
        "--iterative-symmetry", SynsatOptionArgKind::kNone, "",
        "Run the competitive iterative-symmetry lane",
        "off",
        "", -1, "strategies", "--iterative-symmetry", 1},
    {
        "--preprocess-race", SynsatOptionArgKind::kNone, "",
        "Run the competitive preprocess race (cascade)",
        "off",
        "", -1, "strategies", "--preprocess-race", 2},
    {
        "--sharing-portfolio", SynsatOptionArgKind::kNone, "",
        "Run the competitive sharing portfolio",
        "off",
        "", -1, "strategies", "--sharing-portfolio", 3},
    {
        "--competitive", SynsatOptionArgKind::kNone, "",
        "Run all competitive strategies (specialists, iterative symmetry, preprocess race, sharing portfolio)",
        "off",
        "", -1, "strategies", "or --competitive", 4},
    {
        "--cubes", SynsatOptionArgKind::kUnsigned, "N",
        "Cube-and-conquer search with N worker threads",
        "0 (off)",
        "", -1, "cubes", "--cubes N (N worker threads)", 0},
    {
        "--cube-split-seconds", SynsatOptionArgKind::kNonnegativeSeconds, "S",
        "Minimum run time before a cube may be split",
        "0.5",
        "", -1, "cubes", "[--cube-split-seconds S]", 1},
    {
        "--cube-depth", SynsatOptionArgKind::kUnsigned, "D",
        "Maximum cube depth (1..40)",
        "40",
        "", -1, "cubes", "[--cube-depth D (<= 40)]", 2},
    {
        "--cube-lookahead", SynsatOptionArgKind::kUnsigned, "K",
        "Cube lookahead candidates (1..1024)",
        "16",
        "", -1, "cubes", "[--cube-lookahead K]", 3},
    {
        "--cube-memory", SynsatOptionArgKind::kNonnegativeNumber, "GB",
        "Process memory budget in GB (0 = automatic)",
        "0 (auto)",
        "", -1, "cubes", "[--cube-memory GB (process budget; default: 85% of free memory)]", 8},
    {
        "--no-cube-share", SynsatOptionArgKind::kNone, "",
        "Disable cube worker clause sharing",
        "sharing on",
        "", -1, "cubes", "[--no-cube-share]", 4},
    {
        "--no-cube-root", SynsatOptionArgKind::kNone, "",
        "All cube workers take cubes (no whole-formula root worker)",
        "root worker on",
        "", -1, "cubes", "[--no-cube-root (all N workers take cubes; by default one solves the whole formula)]", 5},
    {
        "--cube-inprocess", SynsatOptionArgKind::kNone, "",
        "Run inprocessing on cube workers too",
        "off",
        "", -1, "cubes", "[--cube-inprocess (cube workers inprocess too; by default only the root worker does)]", 6},
    {
        "--cube-lrup", SynsatOptionArgKind::kFile, "FILE",
        "Write a binary cube LRUP package for UNSAT (needs --cubes)",
        "none",
        "", -1, "cubes", "[--cube-lrup FILE (binary cube LRUP package for UNSAT, check with lrat_isa --cube-lrup)]", 9},
    {
        "--blocking-literals", SynsatOptionArgKind::kNone, "",
        "Enable blocking literals (kept for old scripts)",
        "blocking literals on",
        "", -1, "", "", -1},
    {
        "--no-blocking-literals", SynsatOptionArgKind::kNone, "",
        "Disable blocking literals",
        "blocking literals on",
        " [--no-blocking-literals]", 6, "", "", -1},
    {
        "--reuse-trail", SynsatOptionArgKind::kNone, "",
        "Reuse the decision trail",
        "off",
        " [--reuse-trail]", 8, "", "", -1},
    {
        "--no-arena-order", SynsatOptionArgKind::kNone, "",
        "Disable arena (watch) order",
        "arena order on",
        " [--no-arena-order]", 7, "", "", -1},
    {
        "--inprocess", SynsatOptionArgKind::kNone, "",
        "Enable probing, vivification, subsumption and elimination inprocessing",
        "off",
        " [--inprocess]", 9, "", "", -1},
    {
        "--inprocess-interval", SynsatOptionArgKind::kUnsigned, "N",
        "Inprocessing interval",
        "0 (solver default)",
        " [--inprocess-interval N]", 10, "", "", -1},
    {
        "--probe", SynsatOptionArgKind::kNone, "",
        "Enable probing inprocessing",
        "off",
        " [--probe]", 11, "", "", -1},
    {
        "--vivify", SynsatOptionArgKind::kNone, "",
        "Enable vivification inprocessing",
        "off",
        " [--vivify]", 12, "", "", -1},
    {
        "--subsume", SynsatOptionArgKind::kNone, "",
        "Enable subsumption inprocessing",
        "off",
        " [--subsume]", 13, "", "", -1},
    {
        "--eliminate-per-round", SynsatOptionArgKind::kUnsigned, "N",
        "Maximum variables eliminated per eliminate round (0 = no cap)",
        "0 (no cap)",
        " [--eliminate-per-round N]", 15, "", "", -1},
    {
        "--eliminate", SynsatOptionArgKind::kNone, "",
        "Enable bounded variable elimination inprocessing",
        "off",
        " [--eliminate]", 14, "", "", -1},
    {
        "--substitute", SynsatOptionArgKind::kNone, "",
        "Enable equivalent-literal substitution inprocessing",
        "off",
        " [--substitute]", 16, "", "", -1},
    {
        "--no-substitute", SynsatOptionArgKind::kNone, "",
        "Disable equivalent-literal substitution",
        "substitute off",
        "", -1, "", "", -1},
    {
        "--no-probe", SynsatOptionArgKind::kNone, "",
        "Disable probing inprocessing",
        "probe off",
        " [--no-probe", 17, "", "", -1},
    {
        "--no-vivify", SynsatOptionArgKind::kNone, "",
        "Disable vivification inprocessing",
        "vivify off",
        "|--no-vivify", 18, "", "", -1},
    {
        "--no-subsume", SynsatOptionArgKind::kNone, "",
        "Disable subsumption inprocessing",
        "subsume off",
        "|--no-subsume", 19, "", "", -1},
    {
        "--no-eliminate", SynsatOptionArgKind::kNone, "",
        "Disable variable elimination inprocessing",
        "eliminate off",
        "|--no-eliminate]", 20, "", "", -1},
    {
        "--vmtf", SynsatOptionArgKind::kNone, "",
        "Use VMTF variable order",
        "off",
        " [--vmtf]", 21, "", "", -1},
    {
        "--bump-reasons", SynsatOptionArgKind::kNone, "",
        "Bump reason clauses",
        "off",
        " [--bump-reasons]", 22, "", "", -1},
    {
        "--shrink", SynsatOptionArgKind::kNone, "",
        "Enable learned-clause shrinking",
        "off",
        " [--shrink]", 23, "", "", -1},
    {
        "--no-shrink", SynsatOptionArgKind::kNone, "",
        "Disable learned-clause shrinking",
        "shrink off",
        "", -1, "", "", -1},
    {
        "--synthesis-branching", SynsatOptionArgKind::kNone, "",
        "Enable synthesis branching",
        "off",
        " [--synthesis-branching]", 30, "", "", -1},
    {
        "--clause-subsumption", SynsatOptionArgKind::kNone, "",
        "Enable clause subsumption",
        "off",
        " [--clause-subsumption]", 31, "", "", -1},
    {
        "--binary-implication-simplification", SynsatOptionArgKind::kNone, "",
        "Enable binary implication simplification",
        "off",
        " [--binary-implication-simplification]", 32, "", "", -1},
    {
        "--no-binary-strengthen", SynsatOptionArgKind::kNone, "",
        "Disable binary strengthening of learned clauses (CLI default)",
        "binary strengthening off (CLI)",
        " | --no-binary-strengthen (default)]", 25, "", "", -1},
    {
        "--binary-strengthen", SynsatOptionArgKind::kNone, "",
        "Enable the full binary strengthening pass (no limits)",
        "binary strengthening off (CLI)",
        " [--binary-strengthen", 24, "", "", -1},
    {
        "--binary-strengthen-glucose", SynsatOptionArgKind::kNone, "",
        "Enable binary strengthening with Glucose limits (size 30, lbd 6)",
        "binary strengthening off (CLI)",
        " [--binary-strengthen-glucose]", 26, "", "", -1},
    {
        "--binary-strengthen-size", SynsatOptionArgKind::kUnsigned, "N",
        "Enable binary strengthening skipping clauses larger than N",
        "0 (off, CLI)",
        " [--binary-strengthen-size N]", 27, "", "", -1},
    {
        "--binary-strengthen-lbd", SynsatOptionArgKind::kUnsigned, "N",
        "Enable binary strengthening skipping clauses with lbd above N",
        "unlimited (CLI off)",
        " [--binary-strengthen-lbd N]", 28, "", "", -1},
    {
        "--binary-strengthen-budget", SynsatOptionArgKind::kUnsigned, "N",
        "Enable binary strengthening with implication-entry scan budget N per conflict",
        "unlimited (CLI off)",
        " [--binary-strengthen-budget N]", 29, "", "", -1},
    {
        "--version", SynsatOptionArgKind::kNone, "",
        "Print synsat version, git hash and build type, and exit 0",
        "",
        " [--version]", 52, "", "", -1},
    {
        "--help", SynsatOptionArgKind::kNone, "",
        "Print usage and exit 0",
        "",
        " [--help]", 53, "", "", -1},
}};

// Wrap one help body (already split into lines) at kWidth columns:
// break at the last space within budget, continuation lines get a
// 4-space indent. Tokens longer than the budget are left intact.
inline std::string synsat_wrap_help_body(std::string_view body) {
  constexpr std::size_t kWidth = 100;
  constexpr std::size_t kContinuationIndent = 4;
  std::string out;
  std::size_t pos = 0;
  while (pos < body.size()) {
    std::size_t nl = body.find('\n', pos);
    if (nl == std::string_view::npos) nl = body.size();
    std::string_view rest = body.substr(pos, nl - pos);
    std::size_t budget = kWidth;
    while (rest.size() > budget) {
      const std::size_t br = rest.substr(0, budget + 1).find_last_of(' ');
      if (br == std::string_view::npos || br == 0) break;
      out.append(rest.substr(0, br));
      out += '\n';
      out.append(kContinuationIndent, ' ');
      rest = rest.substr(br + 1);
      budget = kWidth - kContinuationIndent;
    }
    out.append(rest);
    if (nl < body.size()) out += '\n';
    pos = nl + 1;
  }
  return out;
}

// Assemble the grouped --help text (LF line endings; std::cout applies
// the platform text-mode translation, as the former hand-written
// literals did). Layout: the one-line usage synopsis and the
// exit-codes line (both unchanged, never wrapped), a blank line, then
// one headed group per section in kSynsatHelpSections order. A piece
// beginning with '/' or ';' continues the previous piece's line
// instead of starting a new one.
inline std::string synsat_help_text() {
  std::string out = "usage: synsat";
  for (int order = 0; order < static_cast<int>(kSynsatHelpTable.size()); ++order) {
    for (const auto& entry : kSynsatHelpTable) {
      if (entry.usage_order == order) out += entry.usage_piece;
    }
  }
  out += " [DIMACS.cnf]\n";
  out += "exit codes: 10 SATISFIABLE, 20 UNSATISFIABLE, 0 UNKNOWN, "
           "--help or --version, 1 --check-proof rejected, 2 on error\n";
  for (const auto& section : kSynsatHelpSections) {
    out += '\n';
    std::string header(section.prefix);
    while (!header.empty() && header.back() == ' ') header.pop_back();
    if (!header.empty() && header.front() >= 'a' && header.front() <= 'z')
      header.front() = static_cast<char>(header.front() - 'a' + 'A');
    if (!header.empty()) {
      out += header;
      out += '\n';
    }
    std::string body;
    bool first_piece = true;
    for (int order = 0; order < static_cast<int>(kSynsatHelpTable.size()); ++order) {
      for (const auto& entry : kSynsatHelpTable) {
        if (entry.section == section.id && entry.section_order == order) {
          if (first_piece) {
            body += "  ";
          } else if (!entry.help_piece.empty() &&
                     entry.help_piece.front() != '/' &&
                     entry.help_piece.front() != ';') {
            body += "\n  ";
          }
          body += entry.help_piece;
          first_piece = false;
        }
      }
    }
    body += section.suffix;
    out += synsat_wrap_help_body(body);
    out += '\n';
  }
  return out;
}
