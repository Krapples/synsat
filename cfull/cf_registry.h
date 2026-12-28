/* cf_registry.h - C translation of the synsat CLI option
 * registry (cdcl/synsat_options.hpp kSynsatHelpTable, 93
 * entries, and kSynsatHelpSections, 11 groups). This header
 * is the single source of truth for the C executable's
 * option names, argument kinds, defaults (display), usage
 * synopsis pieces and grouped --help section pieces.
 *
 * The DATA fields (name/order/kind/text) are transliterated
 * mechanically from the C++ registry; the hand-written parser
 * in cf_main.c remains authoritative for parsing, and the
 * extra c_status field records cf_main.c's current
 * accepted/deferred split (81 accepted incl. --strategy for
 * the values "cdcl"/"binary-factor"/"feature-transform"/"xor-gauss"/
 * "symmetry"/"competitive"/"auto" only, --proof/--lrup/--lrup-binary
 * since Phase 5 and --binary-factor flags, --feature-transform and
 * --xor-gauss since Phase 9, --diagnose since Phase 9, the ten
 * --inprocess* lane flags since Phase 9,
 * --symmetry/--satsuma/--symmetry-limit/
 * --dump-transformed-cnf/--kissat/--kissat-wrapper since Phase 10b,
 * --certified/--require-proof/--check-proof since Phase 12,
 * --competitive/--competitive-threads/--specialists/
 * --preprocess-race/--router-shadow since Phase 11A,
 * --sharing-portfolio/--iterative-symmetry since Phase 11B,
 * the cube-and-conquer flags since Phase 11b (1 deferred:
 * --synthesis-branching).
 * "--stats=json"
 * is an alias spelling of --stats-json, not a separate entry
 * (same convention as the C++ table).
 *
 * cf_registry_help_text() assembles --help solely from the
 * pieces below plus the fixed usage trailer and exit-codes
 * line, replicating synsat_options.hpp::synsat_help_text()
 * and synsat_wrap_help_body() (100-column wrap) so the C
 * --help output matches the C++ synsat --help byte-for-byte.
 * tests/test_cf_registry.c re-pins the structural invariants
 * of tests/test_synsat_options.cpp against this table.
 */
#ifndef CFULL_CF_REGISTRY_H
#define CFULL_CF_REGISTRY_H

#include <stdlib.h>
#include <string.h>

typedef enum {
  CF_ARG_NONE = 0, /* boolean/action flag, consumes no argument */
  CF_ARG_FILE = 1, /* next argv is a file/path string value */
  CF_ARG_UNSIGNED = 2, /* next argv is an unsigned integer (N/K/D) */
  CF_ARG_ENUM = 3, /* next argv is one of arg_display alternatives */
  CF_ARG_POSITIVE_SECONDS = 4, /* next argv is a positive number of seconds (S) */
  CF_ARG_NONNEGATIVE_SECONDS = 5, /* next argv is a nonnegative number of seconds (S) */
  CF_ARG_NONNEGATIVE_NUMBER = 6, /* next argv is a nonnegative number (GB) */
  CF_ARG_PERCENT = 7 /* next argv is a percentage (PCT) */
} CfOptionArgKind;

typedef enum {
  CF_OPT_DEFERRED = 0, /* cf_main.c exits 2 unsupported */
  CF_OPT_ACCEPTED = 1  /* cf_main.c accepts (see cf_main.c) */
} CfOptionStatus;

static inline const char* cf_option_arg_kind_name(CfOptionArgKind kind) {
  switch (kind) {
    case CF_ARG_NONE: return "none";
    case CF_ARG_FILE: return "file";
    case CF_ARG_UNSIGNED: return "unsigned";
    case CF_ARG_ENUM: return "enum";
    case CF_ARG_POSITIVE_SECONDS: return "positive-seconds";
    case CF_ARG_NONNEGATIVE_SECONDS: return "nonnegative-seconds";
    case CF_ARG_NONNEGATIVE_NUMBER: return "nonnegative-number";
    case CF_ARG_PERCENT: return "percent";
  }
  return "none";
}

typedef struct {
  const char* name;            /* flag spelling, e.g. "--reduce" */
  CfOptionArgKind arg_kind;     /* how the parser consumes the next argv */
  const char* arg_display;     /* metavariable ("" for CF_ARG_NONE) */
  const char* help;            /* one-line description (no newline) */
  const char* default_display; /* effective value when flag is absent */
  const char* usage_piece;     /* --help synopsis fragment ("" = none) */
  int usage_order;             /* synopsis position (-1 if none) */
  const char* section;         /* --help group id ("" = none) */
  const char* help_piece;      /* fragment in that group ("" = none) */
  int section_order;           /* position within its section (-1) */
  CfOptionStatus status;       /* cf_main.c accepted/deferred split */
} CfOption;

typedef struct {
  const char* id;     /* group id referenced by CfOption.section */
  const char* prefix; /* header text (trailing space trimmed) */
  const char* suffix; /* prose appended to the last piece's line */
} CfHelpSection;

#define CF_REGISTRY_COUNT 93
#define CF_REGISTRY_SECTION_COUNT 11

/* --help groups in output order (kSynsatHelpSections). */
static const CfHelpSection cf_registry_sections[CF_REGISTRY_SECTION_COUNT] = {
    {
        "strategies",
        "optional search strategies: ",
        " (all four)"
    },
    {
        "cubes",
        "cube-and-conquer: ",
        ""
    },
    {
        "symmetry",
        "unverified symmetry breaking: ",
        "; preprocesses with satsuma fix; UNSAT answers then have no proof and print " 
        "'c UNVERIFIED', so a proof request (--proof/--lrup/--lrup-binary/--certified" 
        ") fences the sequential transform off and proof-solves the original CNF inst" 
        "ead (--cube-lrup stays refused); SAT models are checked against the original" 
        " formula; with --competitive (cascade/sharing race) it instead runs concurre" 
        "ntly as the proof-ineligible satsuma-lane, which proof options disable"
    },
    {
        "kissat-lane",
        "external kissat lane (competitive races only): ",
        "; a competitive race runs kissat as the appended kissat-lane on the original" 
        " formula unless SYNSAT_NO_KISSAT_LANE=1; SAT models are verified against the" 
        " original formula, UNSAT answers are unverified (proof options discard and r" 
        "e-solve); a second appended kissat-proof-lane (same binary, unless SYNSAT_NO" 
        "_KISSAT_PROOF_LANE=1) runs --factor=false with a binary DRUP proof, transcod" 
        "es and checks it in-core against the original formula within the remaining b" 
        "udget: verified UNSAT is proof-backed, unchecked UNSAT is unverified like ki" 
        "ssat-lane; when the factored lane wins UNSAT first, the race waits for a sti" 
        "ll-running proof lane whose budget-partitioned finish fits the remaining --t" 
        "ime-limit instead of declaring the unverified verdict (SYNSAT_NO_KISSAT_PROO" 
        "F_PREFERENCE=1 restores immediate wins; never waits without a finite time li" 
        "mit or under proof options); a third appended kissat-seed-lane (same binary," 
        " unless SYNSAT_NO_KISSAT_SEED_LANE=1) runs the factored configuration plus -" 
        "-seed=$SYNSAT_KISSAT_SEED (default 1, an integer in [0,2147483647]; invalid " 
        "disables the lane): SAT model-verified, UNSAT unverified like kissat-lane"
    },
    {
        "kissat-wrapper",
        "sequential one-core kissat wrapper: ",
        ""
    },
    {
        "xor-gauss",
        "unverified OR-pair XOR preprocessing: ",
        ""
    },
    {
        "feature-transform",
        "unverified pair-feature preprocessing: ",
        ""
    },
    {
        "binary-factor",
        "unverified binary-clause factorization: ",
        "; formulas with no factoring blocks fall through to the normal solve"
    },
    {
        "quality-of-life",
        "quality-of-life: ",
        ""
    },
    {
        "initial-phases",
        "initial phases: ",
        ""
    },
    {
        "rephase-kissat",
        "rephasing: ",
        ""
    },
};

/* Every synsat CLI flag, in parser order (kSynsatHelpTable). */
static const CfOption cf_registry_table[CF_REGISTRY_COUNT] = {
    {
        "--reduce", CF_ARG_ENUM,
        "cadical|lbd|size|scope|tiered-lbd|kissat",
        "Clause-database reduction policy",
        "cadical",
        " [--reduce cadical(default)|lbd|size|scope|tiered-lbd|kissat]",
        0,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--reduce-interval", CF_ARG_UNSIGNED,
        "N",
        "Learned-clause reduction interval",
        "0 (solver default)",
        " [--reduce-interval N]",
        1,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--reduce-increment", CF_ARG_UNSIGNED,
        "N",
        "Reduction interval increment",
        "0 (solver default)",
        " [--reduce-increment N]",
        2,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--proof", CF_ARG_FILE,
        "FILE",
        "Write a DRUP proof of unsatisfiability to FILE (disables inprocessing; prefe" 
        "r --lrup for proof runs)",
        "none",
        " [--proof FILE",
        33,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--lrup", CF_ARG_FILE,
        "FILE",
        "Write an ASCII LRUP proof to FILE (keeps inprocessing; preferred over --proo" 
        "f/DRUP for proof runs)",
        "none",
        " | --lrup FILE",
        34,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--lrup-binary", CF_ARG_FILE,
        "FILE",
        "Write a binary LRUP proof to FILE (keeps inprocessing; preferred over --proo" 
        "f/DRUP for proof runs)",
        "none",
        " | --lrup-binary FILE]",
        35,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--restart", CF_ARG_ENUM,
        "geometric|luby|dynamic-lbd",
        "Restart policy",
        "geometric",
        " [--restart geometric|luby|dynamic-lbd]",
        3,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--initial-polarity", CF_ARG_ENUM,
        "positive|negative",
        "Initial variable polarity",
        "positive",
        " [--initial-polarity positive|negative]",
        4,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--initial-phases", CF_ARG_FILE,
        "FILE",
        "Seed per-variable saved phases from a strict Kissat-model file (plain CDCL o" 
        "nly)",
        "none",
        " [--initial-phases FILE]",
        5,
        "initial-phases",
        "--initial-phases FILE (plain CDCL only; strict Kissat-model file seeding per" 
        "-variable saved phases; malformed files and model-vs-CNF size mismatches exi" 
        "t 2 without solving)",
        0, CF_OPT_ACCEPTED},
    {
        "--stats", CF_ARG_NONE,
        "",
        "Print solver statistics",
        "off",
        " [--stats]",
        49,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--stats-json", CF_ARG_NONE,
        "",
        "Emit one JSON statistics line to stderr; implies --stats (also spelled --sta" 
        "ts=json)",
        "off",
        "",
        -1,
        "quality-of-life",
        "--stats-json (emit one JSON stats line to stderr with --stats; implies --sta" 
        "ts, also spelled --stats=json; the JSON carries trust_tier=proof-backed|unve" 
        "rified|unknown)",
        2, CF_OPT_ACCEPTED},
    {
        "--phase-timing", CF_ARG_NONE,
        "",
        "Enable per-phase ns timers (propagate/minimize/reduce/GC) in stats-json (pla" 
        "in CDCL only; default off)",
        "off",
        "",
        -1,
        "quality-of-life",
        "--phase-timing (per-phase ns timers in --stats-json; default off)",
        15, CF_OPT_ACCEPTED},
    {
        "--progress", CF_ARG_NONE,
        "",
        "Force periodic progress updates on stderr",
        "auto (stderr TTY only)",
        " [--progress",
        50,
        "quality-of-life",
        "--progress",
        11, CF_OPT_ACCEPTED},
    {
        "--no-progress", CF_ARG_NONE,
        "",
        "Disable progress updates",
        "auto (stderr TTY only)",
        "|--no-progress]",
        51,
        "quality-of-life",
        "/--no-progress (override progress reporter; default is stderr-TTY only; SYNS" 
        "AT_PROGRESS=force|off|auto also controls it; force-on is not for benchmark t" 
        "iming)",
        12, CF_OPT_ACCEPTED},
    {
        "--certified", CF_ARG_NONE,
        "",
        "Require a proof-backed emitted verdict (fences off unverified lanes; competi" 
        "tive UNSAT is re-solved with proof recording)",
        "off",
        "",
        -1,
        "quality-of-life",
        "--certified (emitted verdict must be proof-backed: unverified specialist lan" 
        "es/transforms are fenced off and a competitive UNSAT is discarded and re-sol" 
        "ved with proof recording even when no proof file is requested; default off; " 
        "also spelled --require-proof; for a proof file prefer --lrup over --proof, s" 
        "ince DRUP disables inprocessing and LRUP keeps it)",
        0, CF_OPT_ACCEPTED},
    {
        "--require-proof", CF_ARG_NONE,
        "",
        "Alias of --certified: require a proof-backed UNSAT verdict (without one, UNK" 
        "NOWN/exit 0; SAT --no-model stays unverified)",
        "off",
        "",
        -1,
        "quality-of-life",
        "--require-proof (alias of --certified: an UNSAT verdict is emitted only with" 
        " a proof-backed tier, otherwise UNKNOWN/exit 0; SAT --no-model/truncated sta" 
        "ys unverified exit 10, so check model_emitted for a witness guarantee; defau" 
        "lt off)",
        1, CF_OPT_ACCEPTED},
    {
        "--print-config", CF_ARG_NONE,
        "",
        "Print effective key=value configuration to stdout and exit 0 without solving",
        "off",
        "",
        -1,
        "quality-of-life",
        "--print-config (print effective key=value configuration to stdout and exit 0" 
        " without solving)",
        3, CF_OPT_ACCEPTED},
    {
        "--diagnose", CF_ARG_NONE,
        "",
        "Load the input and print a scout report (enc_* histogram, router fingerprint" 
        ", AMO/XOR/Farkas detector counts) to stdout and exit 0 without solving",
        "off",
        "",
        -1,
        "quality-of-life",
        "--diagnose (load input and print vars/clauses/length histogram, router finge" 
        "rprint tier label and read-only detector scout counts -- AMO greedy clique c" 
        "over, XOR prim/super blocks, Farkas partition -- to stdout and exit 0 withou" 
        "t solving; symmetry is not probed; --stats-json is ignored in this mode)",
        14, CF_OPT_ACCEPTED},
    {
        "--no-model", CF_ARG_NONE,
        "",
        "Suppress model (v-line) output on satisfiable inputs",
        "model output on",
        "",
        -1,
        "quality-of-life",
        "--no-model (suppress v-lines on SAT)",
        4, CF_OPT_ACCEPTED},
    {
        "--check-proof", CF_ARG_NONE,
        "",
        "Verify a DRUP/LRUP proof (--check-proof CNF PROOF); JSON verdict on stdout",
        "off",
        "",
        -1,
        "quality-of-life",
        "--check-proof CNF PROOF (verify a DRUP/LRUP proof, JSON verdict to stdout; e" 
        "xit 0 verified, 1 rejected, 2 usage/io error)",
        10, CF_OPT_ACCEPTED},
    {
        "--dump-transformed-cnf", CF_ARG_FILE,
        "FILE",
        "Write the transformed CNF (--symmetry/--feature-transform/--binary-factor)",
        "none",
        "",
        -1,
        "quality-of-life",
        "--dump-transformed-cnf FILE (write the transformed CNF for --symmetry/--feat" 
        "ure-transform/--binary-factor)",
        9, CF_OPT_ACCEPTED},
    {
        "--competitive-threads", CF_ARG_UNSIGNED,
        "N",
        "Cap competitive lane threads (0 = auto)",
        "0 (auto)",
        "",
        -1,
        "quality-of-life",
        "--competitive-threads N (cap competitive lane threads; 0=auto)",
        5, CF_OPT_ACCEPTED},
    {
        "--binary-factor-gate", CF_ARG_PERCENT,
        "PCT",
        "Admit binary-factor only if binary-clause reduction is >= PCT percent or it " 
        "introduces >= 100 aux vars (0 = off)",
        "5",
        "",
        -1,
        "quality-of-life",
        "--binary-factor-gate PCT (admit the binary-factor transform only if its bina" 
        "ry-clause reduction is >= PCT%% or it introduces >=100 aux vars; 0=off; CLI " 
        "default 5 (GATEPASS GO: PAR-2 neutral +1.05%%, zero flips); admission is log" 
        "ged)",
        6, CF_OPT_ACCEPTED},
    {
        "--router-shadow", CF_ARG_NONE,
        "",
        "Log the router fingerprint tier label (observability only)",
        "off",
        "",
        -1,
        "quality-of-life",
        "--router-shadow (log the router fingerprint tier label; no behaviour change)",
        8, CF_OPT_ACCEPTED},
    {
        "--strategy", CF_ARG_ENUM,
        "auto|cdcl|competitive|cubes|symmetry|feature-transform|binary-factor|xor-gau" 
        "ss",
        "Select search strategy (auto = competitive race plus router shadow label)",
        "none",
        "",
        -1,
        "quality-of-life",
        "--strategy auto|cdcl|competitive|cubes|symmetry|feature-transform|binary-fac" 
        "tor|xor-gauss (auto = competitive race + router shadow label; shadow is obse" 
        "rvability only, tiers are logged not acted on)",
        7, CF_OPT_ACCEPTED},
    {
        "--no-modes", CF_ARG_NONE,
        "",
        "Turn off focused/stable mode switching",
        "modes on",
        " | --no-modes]",
        40,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--modes", CF_ARG_NONE,
        "",
        "Enable focused/stable mode switching (VSIDS focused variant)",
        "modes on",
        " [--modes (default)",
        36,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--modes-vsids", CF_ARG_NONE,
        "",
        "Enable mode switching with VSIDS focused variant",
        "vsids variant (the default)",
        " | --modes-vsids",
        37,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--modes-vmtf", CF_ARG_NONE,
        "",
        "Enable mode switching with VMTF focused variant",
        "vsids variant (the default)",
        " | --modes-vmtf",
        38,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--modes-stable", CF_ARG_NONE,
        "",
        "Enable stable-mode-only switching",
        "vsids variant (the default)",
        " | --modes-stable",
        39,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--rephase-kissat", CF_ARG_NONE,
        "",
        "Use Kissat-style rephasing inside mode switching",
        "off (legacy B,O,B,I)",
        " [--rephase-kissat",
        41,
        "rephase-kissat",
        "--rephase-kissat (Kissat-style rephasing inside mode switching: stable-only " 
        "B,W,I,B,W,O schedule, 1000*k*log10(k+9)^3 cadence, flush before firing; defa" 
        "ult off = legacy B,O,B,I; inert with --no-modes)",
        0, CF_OPT_ACCEPTED},
    {
        "--no-rephase-kissat", CF_ARG_NONE,
        "",
        "Use legacy rephasing (B,O,B,I)",
        "off (legacy B,O,B,I)",
        " | --no-rephase-kissat (default)]",
        42,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--inprocess-anytime", CF_ARG_NONE,
        "",
        "Run due inprocessing rounds without waiting for a restart",
        "off",
        " [--inprocess-anytime]",
        43,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--seed", CF_ARG_UNSIGNED,
        "N",
        "Random seed (0 = legacy unseeded; needs > 0 for --cold-restart-interval)",
        "0 (legacy)",
        " [--seed N]",
        44,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--conflicts", CF_ARG_UNSIGNED,
        "N",
        "Plain CDCL conflict limit (0 = unlimited)",
        "0 (unlimited)",
        " [--conflicts N]",
        45,
        "quality-of-life",
        "--conflicts N (plain CDCL conflict limit, 0 = unlimited)",
        13, CF_OPT_ACCEPTED},
    {
        "--cold-restart-interval", CF_ARG_UNSIGNED,
        "K",
        "Cold-restart interval (requires --seed > 0)",
        "0 (off)",
        " [--cold-restart-interval K (requires --seed > 0)]",
        46,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--stall-inprocess", CF_ARG_NONE,
        "",
        "Enable stall inprocessing",
        "off",
        " [--stall-inprocess]",
        47,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--time-limit", CF_ARG_POSITIVE_SECONDS,
        "S",
        "Stop after S seconds and report UNKNOWN",
        "0 (none)",
        " [--time-limit S]",
        48,
        "cubes",
        "[--time-limit S]",
        7, CF_OPT_ACCEPTED},
    {
        "--symmetry", CF_ARG_NONE,
        "",
        "Preprocess with satsuma fix symmetry breaking (unverified UNSAT; proof optio" 
        "ns fence it off)",
        "off",
        "",
        -1,
        "symmetry",
        "--symmetry",
        0, CF_OPT_ACCEPTED},
    {
        "--xor-gauss", CF_ARG_NONE,
        "",
        "OR-pair XOR GF(2) preprocessing (unverified except certified LRUP paths)",
        "off",
        "",
        -1,
        "xor-gauss",
        "--xor-gauss detects contiguous blocks equivalent to S1^S2^S3=c over ORs of v" 
        "ariable pairs, eliminates them over GF(2), and refutes the formula if that s" 
        "ystem is inconsistent; UNSAT answers from the elimination then have no proof" 
        " and print 'c UNVERIFIED'; with --lrup/--lrup-binary a prim-affine refutatio" 
        "n is instead certified by a self-checked LRUP resolution proof, and with --l" 
        "rup a super-only refutation by a self-checked DEFINE+GAUSS text certificate " 
        "(--proof/--cube-lrup are refused; --lrup-binary super-only and over-cap refu" 
        "tations fall through to a proof-recording solve); consistent systems fall th" 
        "rough to the normal solve",
        0, CF_OPT_ACCEPTED},
    {
        "--feature-transform", CF_ARG_NONE,
        "",
        "Pair-feature preprocessing rewrite (unverified; proof options fence it off)",
        "off",
        "",
        -1,
        "feature-transform",
        "--feature-transform detects exact-varset blocks (<=6 vars) factoring through" 
        " pair features (XOR/OR/AND of variable pairs), rewrites them over fresh supe" 
        "r-variables, and solves the transformed CNF sequentially; UNSAT answers from" 
        " the transform then have no proof against the original clauses and print 'c " 
        "UNVERIFIED', so a proof request (--proof/--lrup/--lrup-binary/--certified) f" 
        "ences the transform off and proof-solves the original CNF instead (--cube-lr" 
        "up stays refused); formulas with no factoring blocks fall through to the nor" 
        "mal solve",
        0, CF_OPT_ACCEPTED},
    {
        "--binary-factor", CF_ARG_NONE,
        "",
        "Binary-clause biclique factorization preprocessing (unverified; proof option" 
        "s fence it off)",
        "off",
        "",
        -1,
        "binary-factor",
        "--binary-factor detects bicliques K_{k,m} in the binary-clause graph, rewrit" 
        "es each block over a fresh divider variable ((e|fi) + (-e|qj) replacing the " 
        "k*m clauses), and solves the transformed CNF sequentially; UNSAT answers fro" 
        "m the transform then have no proof against the original clauses and print 'c" 
        " UNVERIFIED', so a proof request (--proof/--lrup/--lrup-binary/--certified) " 
        "fences the transform off and proof-solves the original CNF instead (--cube-l" 
        "rup stays refused)",
        0, CF_OPT_ACCEPTED},
    {
        "--binary-factor-bound", CF_ARG_UNSIGNED,
        "N",
        "Apply --binary-factor only to blocks whose reduction (k-1)m-k exceeds N",
        "0",
        "",
        -1,
        "binary-factor",
        "; --binary-factor-bound N applies only blocks whose reduction (k-1)m-k excee" 
        "ds N (default 0, kissat parity)",
        1, CF_OPT_ACCEPTED},
    {
        "--satsuma", CF_ARG_FILE,
        "PATH",
        "Path to the external satsuma helper",
        "beside exe, then $SYNSAT_SATSUMA, then PATH",
        "",
        -1,
        "symmetry",
        "[--satsuma PATH (default: satsuma next to this program, then $SYNSAT_SATSUMA" 
        ", then PATH)]",
        1, CF_OPT_ACCEPTED},
    {
        "--kissat", CF_ARG_FILE,
        "PATH",
        "Path to the external kissat helper (competitive lanes, --kissat-wrapper)",
        "beside exe, then $SYNSAT_KISSAT, then PATH",
        "",
        -1,
        "kissat-lane",
        "--kissat PATH (default: kissat next to this program, then $SYNSAT_KISSAT, th" 
        "en PATH)",
        0, CF_OPT_ACCEPTED},
    {
        "--kissat-wrapper", CF_ARG_NONE,
        "",
        "Sequential one-core kissat wrapper mode",
        "off",
        "",
        -1,
        "kissat-wrapper",
        "--kissat-wrapper runs bounded slices on the single core, then stock kissat o" 
        "n the original CNF: (A) xor-gauss GF(2) attempt (SYNSAT_KWRAP_GF2_S, default" 
        " 1.0s total for analysis plus proof build; a refutation is proof-backed when" 
        " the prim LRUP / super DEFINE+GAUSS builder and its in-core self-check fit t" 
        "he remaining slice budget -- SYNSAT_KWRAP_GF2_PROOF=0 restores the unverifie" 
        "d fast accept -- otherwise slice A yields no verdict and falls through; unde" 
        "r --lrup/--certified builders run unbounded as for --xor-gauss), (B) satsuma" 
        " fix refutation-only attempt (SYNSAT_KWRAP_SATSUMA_S, default 0.5s; success " 
        "iff its output contains an empty clause), (C) pair-feature attempt (SYNSAT_K" 
        "WRAP_FEATURE_S, default 2.0s, analyze deadline + interrupted transformed sol" 
        "ve; SAT models are verified against the original CNF), (main) stock kissat -" 
        "-kissat resolution (explicit, beside exe, $SYNSAT_KISSAT, PATH) with the rem" 
        "aining --time-limit budget; SAT models are verified, UNSAT is unverified. Ki" 
        "ssat unavailable falls through to plain sequential CDCL with the remaining b" 
        "udget. This mode is sequential and one-core: --competitive/--cubes/--strateg" 
        "y/--symmetry/--xor-gauss/--feature-transform/--binary-factor/--conflicts/--i" 
        "nitial-phases are refused with it, as is --proof (DRUP; use --lrup/--lrup-bi" 
        "nary/--certified, under which unverified slice UNSAT verdicts are discarded " 
        "and re-solved with proof recording)",
        0, CF_OPT_ACCEPTED},
    {
        "--symmetry-limit", CF_ARG_POSITIVE_SECONDS,
        "S",
        "Symmetry preprocessing time limit in seconds",
        "0 (auto)",
        "",
        -1,
        "symmetry",
        "[--symmetry-limit S (default: a quarter of --time-limit, capped at 30s, else" 
        " none)]",
        2, CF_OPT_ACCEPTED},
    {
        "--specialists", CF_ARG_NONE,
        "",
        "Run the competitive specialists lane",
        "off",
        "",
        -1,
        "strategies",
        "--specialists",
        0, CF_OPT_ACCEPTED},
    {
        "--iterative-symmetry", CF_ARG_NONE,
        "",
        "Run the competitive iterative-symmetry lane",
        "off",
        "",
        -1,
        "strategies",
        "--iterative-symmetry",
        1, CF_OPT_ACCEPTED},
    {
        "--preprocess-race", CF_ARG_NONE,
        "",
        "Run the competitive preprocess race (cascade)",
        "off",
        "",
        -1,
        "strategies",
        "--preprocess-race",
        2, CF_OPT_ACCEPTED},
    {
        "--sharing-portfolio", CF_ARG_NONE,
        "",
        "Run the competitive sharing portfolio",
        "off",
        "",
        -1,
        "strategies",
        "--sharing-portfolio",
        3, CF_OPT_ACCEPTED},
    {
        "--competitive", CF_ARG_NONE,
        "",
        "Run all competitive strategies (specialists, iterative symmetry, preprocess " 
        "race, sharing portfolio)",
        "off",
        "",
        -1,
        "strategies",
        "or --competitive",
        4, CF_OPT_ACCEPTED},
    {
        "--cubes", CF_ARG_UNSIGNED,
        "N",
        "Cube-and-conquer search with N worker threads",
        "0 (off)",
        "",
        -1,
        "cubes",
        "--cubes N (N worker threads)",
        0, CF_OPT_ACCEPTED},
    {
        "--cube-split-seconds", CF_ARG_NONNEGATIVE_SECONDS,
        "S",
        "Minimum run time before a cube may be split",
        "0.5",
        "",
        -1,
        "cubes",
        "[--cube-split-seconds S]",
        1, CF_OPT_ACCEPTED},
    {
        "--cube-depth", CF_ARG_UNSIGNED,
        "D",
        "Maximum cube depth (1..40)",
        "40",
        "",
        -1,
        "cubes",
        "[--cube-depth D (<= 40)]",
        2, CF_OPT_ACCEPTED},
    {
        "--cube-lookahead", CF_ARG_UNSIGNED,
        "K",
        "Cube lookahead candidates (1..1024)",
        "16",
        "",
        -1,
        "cubes",
        "[--cube-lookahead K]",
        3, CF_OPT_ACCEPTED},
    {
        "--cube-memory", CF_ARG_NONNEGATIVE_NUMBER,
        "GB",
        "Process memory budget in GB (0 = automatic)",
        "0 (auto)",
        "",
        -1,
        "cubes",
        "[--cube-memory GB (process budget; default: 85% of free memory)]",
        8, CF_OPT_ACCEPTED},
    {
        "--no-cube-share", CF_ARG_NONE,
        "",
        "Disable cube worker clause sharing",
        "sharing on",
        "",
        -1,
        "cubes",
        "[--no-cube-share]",
        4, CF_OPT_ACCEPTED},
    {
        "--no-cube-root", CF_ARG_NONE,
        "",
        "All cube workers take cubes (no whole-formula root worker)",
        "root worker on",
        "",
        -1,
        "cubes",
        "[--no-cube-root (all N workers take cubes; by default one solves the whole f" 
        "ormula)]",
        5, CF_OPT_ACCEPTED},
    {
        "--cube-inprocess", CF_ARG_NONE,
        "",
        "Run inprocessing on cube workers too",
        "off",
        "",
        -1,
        "cubes",
        "[--cube-inprocess (cube workers inprocess too; by default only the root work" 
        "er does)]",
        6, CF_OPT_ACCEPTED},
    {
        "--cube-lrup", CF_ARG_FILE,
        "FILE",
        "Write a binary cube LRUP package for UNSAT (needs --cubes)",
        "none",
        "",
        -1,
        "cubes",
        "[--cube-lrup FILE (binary cube LRUP package for UNSAT, check with lrat_isa -" 
        "-cube-lrup)]",
        9, CF_OPT_ACCEPTED},
    {
        "--blocking-literals", CF_ARG_NONE,
        "",
        "Enable blocking literals (kept for old scripts)",
        "blocking literals on",
        "",
        -1,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--no-blocking-literals", CF_ARG_NONE,
        "",
        "Disable blocking literals",
        "blocking literals on",
        " [--no-blocking-literals]",
        6,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--reuse-trail", CF_ARG_NONE,
        "",
        "Reuse the decision trail",
        "off",
        " [--reuse-trail]",
        8,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--no-arena-order", CF_ARG_NONE,
        "",
        "Disable arena (watch) order",
        "arena order on",
        " [--no-arena-order]",
        7,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--inprocess", CF_ARG_NONE,
        "",
        "Enable probing, vivification, subsumption and elimination inprocessing",
        "off",
        " [--inprocess]",
        9,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--inprocess-interval", CF_ARG_UNSIGNED,
        "N",
        "Inprocessing interval",
        "0 (solver default)",
        " [--inprocess-interval N]",
        10,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--probe", CF_ARG_NONE,
        "",
        "Enable probing inprocessing",
        "off",
        " [--probe]",
        11,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--vivify", CF_ARG_NONE,
        "",
        "Enable vivification inprocessing",
        "off",
        " [--vivify]",
        12,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--subsume", CF_ARG_NONE,
        "",
        "Enable subsumption inprocessing",
        "off",
        " [--subsume]",
        13,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--eliminate-per-round", CF_ARG_UNSIGNED,
        "N",
        "Maximum variables eliminated per eliminate round (0 = no cap)",
        "0 (no cap)",
        " [--eliminate-per-round N]",
        15,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--eliminate", CF_ARG_NONE,
        "",
        "Enable bounded variable elimination inprocessing",
        "off",
        " [--eliminate]",
        14,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--substitute", CF_ARG_NONE,
        "",
        "Enable equivalent-literal substitution inprocessing",
        "off",
        " [--substitute]",
        16,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--no-substitute", CF_ARG_NONE,
        "",
        "Disable equivalent-literal substitution",
        "substitute off",
        "",
        -1,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--no-probe", CF_ARG_NONE,
        "",
        "Disable probing inprocessing",
        "probe off",
        " [--no-probe",
        17,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--no-vivify", CF_ARG_NONE,
        "",
        "Disable vivification inprocessing",
        "vivify off",
        "|--no-vivify",
        18,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--no-subsume", CF_ARG_NONE,
        "",
        "Disable subsumption inprocessing",
        "subsume off",
        "|--no-subsume",
        19,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--no-eliminate", CF_ARG_NONE,
        "",
        "Disable variable elimination inprocessing",
        "eliminate off",
        "|--no-eliminate]",
        20,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--vmtf", CF_ARG_NONE,
        "",
        "Use VMTF variable order",
        "off",
        " [--vmtf]",
        21,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--bump-reasons", CF_ARG_NONE,
        "",
        "Bump reason clauses",
        "off",
        " [--bump-reasons]",
        22,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--shrink", CF_ARG_NONE,
        "",
        "Enable learned-clause shrinking",
        "off",
        " [--shrink]",
        23,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--no-shrink", CF_ARG_NONE,
        "",
        "Disable learned-clause shrinking",
        "shrink off",
        "",
        -1,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--synthesis-branching", CF_ARG_NONE,
        "",
        "Enable synthesis branching",
        "off",
        " [--synthesis-branching]",
        30,
        "",
        "",
        -1, CF_OPT_DEFERRED},
    {
        "--clause-subsumption", CF_ARG_NONE,
        "",
        "Enable clause subsumption",
        "off",
        " [--clause-subsumption]",
        31,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--binary-implication-simplification", CF_ARG_NONE,
        "",
        "Enable binary implication simplification",
        "off",
        " [--binary-implication-simplification]",
        32,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--no-binary-strengthen", CF_ARG_NONE,
        "",
        "Disable binary strengthening of learned clauses (CLI default)",
        "binary strengthening off (CLI)",
        " | --no-binary-strengthen (default)]",
        25,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--binary-strengthen", CF_ARG_NONE,
        "",
        "Enable the full binary strengthening pass (no limits)",
        "binary strengthening off (CLI)",
        " [--binary-strengthen",
        24,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--binary-strengthen-glucose", CF_ARG_NONE,
        "",
        "Enable binary strengthening with Glucose limits (size 30, lbd 6)",
        "binary strengthening off (CLI)",
        " [--binary-strengthen-glucose]",
        26,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--binary-strengthen-size", CF_ARG_UNSIGNED,
        "N",
        "Enable binary strengthening skipping clauses larger than N",
        "0 (off, CLI)",
        " [--binary-strengthen-size N]",
        27,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--binary-strengthen-lbd", CF_ARG_UNSIGNED,
        "N",
        "Enable binary strengthening skipping clauses with lbd above N",
        "unlimited (CLI off)",
        " [--binary-strengthen-lbd N]",
        28,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--binary-strengthen-budget", CF_ARG_UNSIGNED,
        "N",
        "Enable binary strengthening with implication-entry scan budget N per conflic" 
        "t",
        "unlimited (CLI off)",
        " [--binary-strengthen-budget N]",
        29,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--version", CF_ARG_NONE,
        "",
        "Print synsat version, git hash and build type, and exit 0",
        "",
        " [--version]",
        52,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
    {
        "--help", CF_ARG_NONE,
        "",
        "Print usage and exit 0",
        "",
        " [--help]",
        53,
        "",
        "",
        -1, CF_OPT_ACCEPTED},
};

/* ---- registry lookup ---- */
static inline const CfOption* cf_registry_find(const char* name) {
  int i;
  if (name == NULL) return NULL;
  for (i = 0; i < CF_REGISTRY_COUNT; i++) {
    if (strcmp(cf_registry_table[i].name, name) == 0) return &cf_registry_table[i];
  }
  return NULL;
}

/* ---- --help assembly (synsat_help_text/synsat_wrap_help_body parity) ---- */
typedef struct {
  char* data;
  size_t len;
  size_t cap;
  int oom;
} CfHelpBuf;

static inline void cf_help_buf_putn(CfHelpBuf* b, const char* text, size_t n) {
  if (b->oom) return;
  if (b->len + n + 1 > b->cap) {
    size_t cap = b->cap != 0 ? b->cap : 1024;
    char* next;
    while (cap < b->len + n + 1) cap *= 2;
    next = (char*)realloc(b->data, cap);
    if (next == NULL) {
      b->oom = 1;
      return;
    }
    b->data = next;
    b->cap = cap;
  }
  memcpy(b->data + b->len, text, n);
  b->len += n;
  b->data[b->len] = '\0';
}

static inline void cf_help_buf_puts(CfHelpBuf* b, const char* text) {
  cf_help_buf_putn(b, text, strlen(text));
}

static inline void cf_help_buf_putc(CfHelpBuf* b, char c) {
  cf_help_buf_putn(b, &c, 1);
}

/* Wrap one help body (already split into lines) at 100 columns: break
 * at the last space within budget, continuation lines get a 4-space
 * indent. Tokens longer than the budget are left intact. */
static inline void cf_help_wrap_body(CfHelpBuf* out, const char* body, size_t body_len) {
  enum { CF_HELP_WIDTH = 100, CF_HELP_INDENT = 4 };
  size_t pos = 0;
  while (pos < body_len) {
    size_t nl = pos;
    size_t rest_off;
    size_t rest_len;
    size_t budget = CF_HELP_WIDTH;
    while (nl < body_len && body[nl] != '\n') nl++;
    rest_off = pos;
    rest_len = nl - pos;
    while (rest_len > budget) {
      size_t limit = budget + 1 <= rest_len ? budget + 1 : rest_len;
      size_t br = limit;
      size_t k;
      int found = 0;
      for (k = limit; k > 0; k--) {
        if (body[rest_off + k - 1] == ' ') {
          br = k - 1;
          found = 1;
          break;
        }
      }
      if (!found || br == 0) break;
      cf_help_buf_putn(out, body + rest_off, br);
      cf_help_buf_putc(out, '\n');
      {
        int s;
        for (s = 0; s < CF_HELP_INDENT; s++) cf_help_buf_putc(out, ' ');
      }
      rest_off += br + 1;
      rest_len -= br + 1;
      budget = CF_HELP_WIDTH - CF_HELP_INDENT;
    }
    cf_help_buf_putn(out, body + rest_off, rest_len);
    if (nl < body_len) cf_help_buf_putc(out, '\n');
    pos = nl + 1;
  }
}

/* Assemble the grouped --help text (LF line endings; the C runtime's
 * stdout text mode applies the platform translation, as the former
 * literals did). Layout: the one-line usage synopsis and the
 * exit-codes line (both unchanged, never wrapped), a blank line,
 * then one headed group per section in cf_registry_sections order.
 * A piece beginning with '/' or ';' continues the previous piece's
 * line instead of starting a new one. Returns a malloc'd string
 * (caller frees), or NULL on allocation failure. */
static inline char* cf_registry_help_text(void) {
  CfHelpBuf out;
  int order;
  int si;
  memset(&out, 0, sizeof(out));
  cf_help_buf_puts(&out, "usage: synsat");
  for (order = 0; order < CF_REGISTRY_COUNT; order++) {
    int i;
    for (i = 0; i < CF_REGISTRY_COUNT; i++) {
      if (cf_registry_table[i].usage_order == order)
        cf_help_buf_puts(&out, cf_registry_table[i].usage_piece);
    }
  }
  cf_help_buf_puts(&out, " [DIMACS.cnf]\n");
  cf_help_buf_puts(&out,
                   "exit codes: 10 SATISFIABLE, 20 UNSATISFIABLE, 0 UNKNOWN, "
                   "--help or --version, 1 --check-proof rejected, 2 on error\n");
  for (si = 0; si < CF_REGISTRY_SECTION_COUNT; si++) {
    const CfHelpSection* section = &cf_registry_sections[si];
    CfHelpBuf body;
    int first_piece = 1;
    cf_help_buf_putc(&out, '\n');
    {
      /* header: prefix, trailing blanks trimmed, first letter upper-cased */
      CfHelpBuf header;
      size_t hlen;
      memset(&header, 0, sizeof(header));
      cf_help_buf_puts(&header, section->prefix);
      hlen = header.len;
      while (hlen > 0 && header.data[hlen - 1] == ' ') hlen--;
      if (hlen > 0 && header.data[0] >= 'a' && header.data[0] <= 'z')
        header.data[0] = (char)(header.data[0] - 'a' + 'A');
      if (hlen > 0) {
        cf_help_buf_putn(&out, header.data, hlen);
        cf_help_buf_putc(&out, '\n');
      }
      free(header.data);
    }
    memset(&body, 0, sizeof(body));
    for (order = 0; order < CF_REGISTRY_COUNT; order++) {
      int i;
      for (i = 0; i < CF_REGISTRY_COUNT; i++) {
        const CfOption* e = &cf_registry_table[i];
        if (strcmp(e->section, section->id) == 0 && e->section_order == order) {
          if (first_piece) {
            cf_help_buf_puts(&body, "  ");
          } else if (e->help_piece[0] != '\0' && e->help_piece[0] != '/' &&
                     e->help_piece[0] != ';') {
            cf_help_buf_puts(&body, "\n  ");
          }
          cf_help_buf_puts(&body, e->help_piece);
          first_piece = 0;
        }
      }
    }
    cf_help_buf_puts(&body, section->suffix);
    if (body.data != NULL && !body.oom) cf_help_wrap_body(&out, body.data, body.len);
    free(body.data);
    cf_help_buf_putc(&out, '\n');
    if (out.oom) {
      free(out.data);
      return NULL;
    }
  }
  if (out.oom || out.data == NULL) {
    free(out.data);
    return NULL;
  }
  return out.data;
}

#endif /* CFULL_CF_REGISTRY_H */

