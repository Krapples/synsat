/* cs_main.c - synsat_synth_c transition executable: the C port of the
 * synsat_synth CLI (SYN-1 solver-free subset + SYN-2A Phase 7
 * single-thread search + SYN-3 single-solver proof wiring).
 *
 * Implemented: --bound-only, --construct-only, --aiger-out, --witness-cache,
 * --trust-archived-bounds, plus the input-spec flags (--n, --tt, --care,
 * --table-file, --max), the constructive tuning flags, and the Phase 7
 * single-thread search flags (--start/--seed/--no-cegar/--cegar-order/
 * --cegar-refine/--cegar-batch/--initial-rows/--trace-cnf/--cardinality
 * sequential|pairwise|hybrid/--pairwise-threshold/--all-steps-used/
 * --colex-fanins/--operator-order/--no-basic-star/--truth-table-ops/
 * --monotone/--first-gate-bounds/--symvar/--symgroup/--symmetry-limit/
 * --conflict-budget/--time-limit prediction/--initial-variable-order/
 * --initial-polarity/--reduce-star/--restart/--blocking-literals/--shrink/
 * --no-clause-minimization/--clause-subsumption/
 * --binary-implication-simplification/--synthesis-branching/
 * --search-profile standard|light|adaptive/--light-conflicts/
 * --clause-order original|short-first|long-first|lexicographic/
 * --dynamic-simulation-vars/--preallocate-simulation-vars/
 * --cegar-replay/--reuse-cegar-rows/
 * --portfolio 1/--cubes N/--cube-depth (Phase 11 static cube split,
 * non-proof search only), the SYN-12A math-certificate wiring
 * (--math-certificate/--math-certificate-db/--certified-enum4: cert
 * generation via cs_bounds, check-on-hit DB reuse via
 * cs_get_math_certificate, cf_math verification, certified floor
 * skipping proof budgets, proof-backed tiers), and (SYN-3) the
 * single-solver proof modes --proof-prefix/--lrup-prefix/
 * --lrup-binary-prefix (per-budget PREFIX.k<budget>.cnf + .drup/.lrat/
 * .lratb artifacts, retained LRUP steps streamed per budget),
 * --check-proofs (in-process cfcert DRUP-forward / LRUP text+binary
 * verification; failure exits 2 before the budget line, as in C++),
 * and --proof-timing, and (Phase 8) the --multi-output mode selected
 * only as argv[1] (pair-consuming sub-parser: --n/--max/--target
 * HEX[/CARE]/--conflict-limit/--component-support-bound true/
 * --quadratic-profile-bound true/--basis free-complement|counted-not;
 * any status exits 0, tier search-conditional/unknown - no proofs).
 * JSON field shapes for the implemented modes match the C++ lines.
 *
 * Refused with a clean usage error (exit 2), never silently
 * accepted-and-ignored: proof output with --cubes > 0 (cube proof
 * packages are Phase 11b; --cube-lrup without a positive cube count
 * and --check-joined-drup keep the exact C++ refusal messages),
 * parallel flags (--portfolio > 1 and
 * --portfolio-diversify-restarts, --fence-topology/--filter-fences/
 * --fence-workers, --auto/--auto-conflicts, Phases 11/12), encoder
 * zoo flags (batch 1 --cofactor-reader-caps/--residual-frontier/
 * --recursive-gate-elimination/--elimination-max-slack/
 * --single-reader-constraints/--reader-subsets/
 * --essential-input-coverage/--signed-paths, batch 2a
 * --prune-output-canalization/--full-noreapply/
 * --signed-reconvergence-noreapply/--prefix-colex/--factored-mux and
 * batch 2b --clause-order/--dynamic-simulation-vars/--cegar-replay/
 * --reuse-cegar-rows/--search-profile light|adaptive/
 * --light-conflicts are implemented),
 * --cardinality native (cfull has no native at-most-one yet), and
 * --inprocess (Phase 9). --auto/--auto-conflicts stay refused: the
 * Levin schedule sizes candidate caps from measured wall time of
 * threaded cube/portfolio slices (synthesis_cli.cpp:1074-1210), so it
 * is not thread-independent and is deferred, not imitated (SYN-12A
 * report). The stderr prefix names this executable
 * (synsat_synth_c), and --table-file rows are decimal-only (the C++
 * implementation's behavior, despite its docs).
 *
 * --help/-h (SYN-12B): byte-parity with the C++ tool from the
 * 118-entry table below; the only difference is the program-name
 * token (synsat_synth_c vs synsat_synth). --version is a C-only
 * addition (synsat_synth_c version 0.10.0, exit 0) that the C++
 * tool rejects as an unknown option (exit 2).
 */
#include "cs_aiger.h"
#include "cs_bounds.h"
#include "cs_constructive.h"
#include "cs_math_store.h" /* cs_get_math_certificate (SYN-12A) */
#include "cs_multi.h"
#include "cs_synth.h"
#include "cs_synthesis.h"

#include "cf_solver.h"
/* cfcert checkers for --check-proofs (SYN-3). cf_cnf.h is used for the
 * CfCnf struct only (built in memory below; cf_cnf.o is never linked -
 * see CMakeLists.txt linkage note). */
#include "cf_cnf.h"
#include "cf_math.h" /* cf_pack/check_math_certificate (SYN-12A) */
/* cf_solver.h (above, via cs_synthesis.h consumers) and cf_drup.h both
 * typedef a CfDrupStep with different layouts (the solver's owned
 * step vs the checker's view). Rename the checker's typedef for this
 * TU only; cf_check_drup's linkage is by function name. */
#define CfDrupStep CfDrupStepCert
#include "cf_drup.h"
#undef CfDrupStep
#include "cf_lrup.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static FILE *cs_fopen(const char *path, const char *mode) {
#if defined(_WIN32)
  FILE *f = NULL;
  if (fopen_s(&f, path, mode) != 0) return NULL;
  return f;
#else
  return fopen(path, mode);
#endif
}

static const char *kProg = "synsat_synth_c";

/* --help assembly (SYN-12B): transliteration of the C++ stage-2
 * option registry in synthesis/synthesis_options.hpp
 * (kSynthesisHelpTable[118] + kSynthesisHelpSections[3], assembled
 * by synthesis_help_text()). The fields below mirror
 * SynthesisOption exactly (name, scope, arg kind, arg display,
 * help, default display, usage pieces/orders, section pieces);
 * print_usage() below drives assembly from this table in the
 * C++ order -- main usage pieces by usage_order, then the
 * cube-share-live section, the multi-output synopsis line,
 * the fixed truth-table line, then the start-note and
 * aiger-note sections. Flags not yet implemented in this C
 * build (parallel/zoo/auto/native-cardinality/inprocess and
 * the like) still appear here exactly as in C++; they refuse
 * at parse time (see the file header). The only intentional
 * difference from the C++ text is the program-name token
 * (kProg, synsat_synth_c vs synsat_synth), twice. */
typedef enum {
  CS_HELP_SCOPE_MAIN = 0,
  CS_HELP_SCOPE_MULTI,
  CS_HELP_SCOPE_BOTH,
  CS_HELP_SCOPE_MODE
} CsHelpScope;

typedef enum {
  CS_HELP_ARG_NONE = 0,
  CS_HELP_ARG_FILE,
  CS_HELP_ARG_SIGNED_INT,
  CS_HELP_ARG_UNSIGNED,
  CS_HELP_ARG_HEX_U64,
  CS_HELP_ARG_ENUM,
  CS_HELP_ARG_INT_LIST,
  CS_HELP_ARG_NONNEG_SECONDS,
  CS_HELP_ARG_NONNEG_NUMBER
} CsHelpArgKind;

typedef struct {
  const char *name;
  CsHelpScope scope;
  CsHelpArgKind arg_kind;
  const char *arg_display;
  const char *help;
  const char *default_display;
  const char *usage_piece;
  int usage_order;
  const char *multi_usage_piece;
  int multi_usage_order;
  const char *section;
  const char *help_piece;
  int section_order;
} CsHelpOption;

typedef struct {
  const char *id;
  const char *prefix;
  const char *suffix;
} CsHelpSection;

static const CsHelpSection kHelpSections[3] = {
    {"cube-share-live", "       ", " enables adaptive clause exchange during reusable cube solves."},
    {"start-note", "", " must be a proved lower bound for nontrivial functions. The search is minimum-only."},
    {"aiger-note", "", " FILE writes a SAT witness as ASCII AIGER (.aag); no file is written without a witness."},
};

static const CsHelpOption kHelpTable[118] = {
    {"--multi-output", CS_HELP_SCOPE_MODE, CS_HELP_ARG_NONE,
     "", "Select the multi-output sub-parser (argv[1] only); see the multi-output synopsis line in --help", "",
     "", -1, " --multi-output", 0,
     "", "", -1},
    {"--help", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Print usage to stderr and exit 0 (also spelled -h)", "",
     "", -1, "", -1,
     "", "", -1},
    {"--n", CS_HELP_SCOPE_BOTH, CS_HELP_ARG_SIGNED_INT,
     "N", "Number of inputs (main: 0..6, or 0..16 with --table-file; multi-output: 0..6)", "required",
     " --n N", 0, " --n N", 1,
     "", "", -1},
    {"--tt", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_HEX_U64,
     "HEX", "Truth table as HEX bits (bit t is the target value at assignment row t; input i is bit i of t)", "required (or --table-file)",
     " (--tt HEX", 1, "", -1,
     "", "", -1},
    {"--care", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_HEX_U64,
     "HEX", "Care mask as HEX bits for --tt rows", "all rows (full mask)",
     " [--care HEX]", 2, "", -1,
     "", "", -1},
    {"--table-file", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_FILE,
     "PATH", "Read one ROW VALUE line per cared row (ROW decimal or hex, VALUE 0/1; unlisted rows are don't-care); replaces --tt and --care", "none",
     " | --table-file PATH)", 3, "", -1,
     "", "", -1},
    {"--start", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_SIGNED_INT,
     "LB", "Proved lower-bound starting gate budget (minimum-only search)", "required (unless --bound-only/--construct-only)",
     " --start LB", 4, "", -1,
     "start-note", "--start", 0},
    {"--max", CS_HELP_SCOPE_BOTH, CS_HELP_ARG_SIGNED_INT,
     "K", "Maximum gate budget", "required (unless --bound-only in main mode)",
     " --max K", 5, " --max K", 3,
     "", "", -1},
    {"--initial-rows", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_SIGNED_INT,
     "N", "Initial CEGAR rows", "4",
     " [--initial-rows N]", 7, "", -1,
     "", "", -1},
    {"--seed", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_UNSIGNED,
     "N", "CEGAR row seed", "0",
     " [--seed N]", 8, "", -1,
     "", "", -1},
    {"--cegar-order", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_ENUM,
     "random|first|diverse|information-gain", "CEGAR row order policy", "random",
     " [--cegar-order random|first|diverse|information-gain]", 9, "", -1,
     "", "", -1},
    {"--reuse-cegar-rows", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Reuse CEGAR rows across budgets", "off",
     " [--reuse-cegar-rows]", 10, "", -1,
     "", "", -1},
    {"--cegar-refine", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_ENUM,
     "single|batch|all|adaptive", "CEGAR refinement policy", "all",
     " [--cegar-refine single|batch|all|adaptive]", 11, "", -1,
     "", "", -1},
    {"--cegar-batch", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_SIGNED_INT,
     "N", "CEGAR batch size", "4",
     " [--cegar-batch N]", 12, "", -1,
     "", "", -1},
    {"--cegar-replay", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_INT_LIST,
     "ROW,ROW,...", "Explicit CEGAR replay rows, inserted in the listed order before heuristic selection", "none",
     " [--cegar-replay ROW,ROW,...]", 87, "", -1,
     "", "", -1},
    {"--trace-cnf", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_FILE,
     "PREFIX", "Trace CEGAR CNFs under this output prefix", "none",
     " [--trace-cnf PREFIX]", 88, "", -1,
     "", "", -1},
    {"--preallocate-simulation-vars", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Preallocate all cared-row simulation variables before the first SAT call", "on",
     " [--preallocate-simulation-vars", 89, "", -1,
     "", "", -1},
    {"--dynamic-simulation-vars", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Do not preallocate simulation variables (allocate dynamically)", "on (preallocate)",
     "|--dynamic-simulation-vars]", 90, "", -1,
     "", "", -1},
    {"--clause-order", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_ENUM,
     "original|short-first|long-first|lexicographic", "Clause insertion order within a formula-construction batch", "original",
     " [--clause-order original|short-first|long-first|lexicographic]", 91, "", -1,
     "", "", -1},
    {"--cardinality", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_ENUM,
     "sequential|pairwise|hybrid|native", "Exactly-one cardinality encoding", "sequential",
     " [--cardinality sequential|pairwise|hybrid|native]", 13, "", -1,
     "", "", -1},
    {"--pairwise-threshold", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_SIGNED_INT,
     "N", "Input count at or above which the pairwise cardinality encoding is used", "8",
     " [--pairwise-threshold N]", 14, "", -1,
     "", "", -1},
    {"--no-cegar", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Disable CEGAR row refinement", "cegar on",
     " [--no-cegar]", 6, "", -1,
     "", "", -1},
    {"--truth-table-ops", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Encode operators by truth-table positions (truth-table operators)", "auto",
     " [--truth-table-ops", 41, "", -1,
     "", "", -1},
    {"--no-truth-table-ops", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Disable truth-table operators", "auto",
     "|--no-truth-table-ops]", 42, "", -1,
     "", "", -1},
    {"--factored-mux", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Factor selector-controlled fanin muxes from shared gate-operator semantics", "off",
     " [--factored-mux]", 15, "", -1,
     "", "", -1},
    {"--prune-output-canalization", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Prune by target-derived restrictions on the final gate and primary-input fanout", "off",
     " [--prune-output-canalization]", 16, "", -1,
     "", "", -1},
    {"--first-gate-bounds", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Apply first-gate bounds", "off",
     " [--first-gate-bounds]", 17, "", -1,
     "", "", -1},
    {"--cofactor-reader-caps", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Apply cofactor reader caps", "off",
     " [--cofactor-reader-caps]", 18, "", -1,
     "", "", -1},
    {"--residual-frontier", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Use the residual-frontier inequality in cofactor reader caps", "off",
     " [--residual-frontier]", 19, "", -1,
     "", "", -1},
    {"--complexity-bounds", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Enable complexity bounds (exhaustive small-function lookup and recursive bounds)", "off",
     " [--complexity-bounds]", 21, "", -1,
     "", "", -1},
    {"--fanout-elimination-bound", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Generalize elimination to every cared opposite-output pair; also strengthens reader caps", "off",
     " [--fanout-elimination-bound]", 22, "", -1,
     "", "", -1},
    {"--trust-archived-bounds", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Trust archived bounds without proof checking; also enables --complexity-bounds", "off",
     " [--trust-archived-bounds]", 26, "", -1,
     "", "", -1},
    {"--constructive", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Run the constructive witness pre-search; also enables --complexity-bounds", "off",
     " [--constructive]", 28, "", -1,
     "", "", -1},
    {"--construct-only", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Run only the constructive search; also enables --constructive and --complexity-bounds", "off",
     " [--construct-only]", 29, "", -1,
     "", "", -1},
    {"--recursive-constructive", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Enable recursive constructive search; also enables --constructive and --complexity-bounds", "off",
     " [--recursive-constructive]", 30, "", -1,
     "", "", -1},
    {"--constructive-attempts", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_UNSIGNED,
     "N", "Constructive pre-search attempt cap (must be positive)", "50000",
     " [--constructive-attempts N]", 31, "", -1,
     "", "", -1},
    {"--constructive-extra-gates", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_SIGNED_INT,
     "0..3", "Extra gates allowed for the constructive search (0..3)", "2",
     " [--constructive-extra-gates 0..3]", 32, "", -1,
     "", "", -1},
    {"--witness-cache", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_FILE,
     "PATH", "Witness cache path; also enables --complexity-bounds", "none",
     " [--witness-cache PATH]", 33, "", -1,
     "", "", -1},
    {"--search-profile", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_ENUM,
     "standard|light|adaptive", "Search profile", "standard",
     " [--search-profile standard|light|adaptive]", 34, "", -1,
     "", "", -1},
    {"--light-conflicts", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_UNSIGNED,
     "N", "Conflict limit for the light search profile (must be positive)", "10000",
     " [--light-conflicts N]", 35, "", -1,
     "", "", -1},
    {"--bound-only", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Print only the mathematical lower bound and exit without budgeted search", "off",
     " [--bound-only]", 27, "", -1,
     "", "", -1},
    {"--recursive-gate-elimination", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Enable recursive gate elimination; also enables --complexity-bounds", "off",
     " [--recursive-gate-elimination]", 36, "", -1,
     "", "", -1},
    {"--elimination-max-slack", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_SIGNED_INT,
     "N", "Maximum elimination slack (must be nonnegative)", "2",
     " [--elimination-max-slack N]", 37, "", -1,
     "", "", -1},
    {"--single-reader-constraints", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Enable single-reader constraints", "off",
     " [--single-reader-constraints]", 38, "", -1,
     "", "", -1},
    {"--reader-subsets", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_SIGNED_INT,
     "N", "Maximum reader subset size", "1",
     " [--reader-subsets N]", 20, "", -1,
     "", "", -1},
    {"--essential-input-coverage", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Require essential-input coverage", "off",
     " [--essential-input-coverage]", 39, "", -1,
     "", "", -1},
    {"--signed-paths", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Enable signed-path constraints", "off",
     " [--signed-paths]", 40, "", -1,
     "", "", -1},
    {"--prefix-colex", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Encode colex order through the sequential fanin selector prefixes", "off",
     " [--prefix-colex]", 43, "", -1,
     "", "", -1},
    {"--all-steps-used", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Require all steps to be used (minimum-search constraint)", "on",
     " [--all-steps-used", 77, "", -1,
     "", "", -1},
    {"--no-all-steps-used", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Do not require all steps to be used", "on",
     "|--no-all-steps-used]", 78, "", -1,
     "", "", -1},
    {"--symvar", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Enable symmetric-input ordering (Percy symvar)", "auto",
     " [--symvar", 63, "", -1,
     "", "", -1},
    {"--no-symvar", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Disable symmetric-input ordering", "auto",
     "|--no-symvar]", 64, "", -1,
     "", "", -1},
    {"--auto", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Interleave several solver configurations per budget, Levin-style (auto mode)", "off",
     " [--auto", 68, "", -1,
     "", "", -1},
    {"--conflict-budget", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_UNSIGNED,
     "N", "Per-budget cumulative conflict budget across incremental SAT calls (0 = none)", "0 (none)",
     " [--conflict-budget N]", 70, "", -1,
     "", "", -1},
    {"--auto-conflicts", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_UNSIGNED,
     "N", "Per-slice conflict budget in --auto mode", "20000",
     " [--auto-conflicts N]]", 69, "", -1,
     "", "", -1},
    {"--time-limit", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONNEG_SECONDS,
     "S", "Overall time limit in seconds (nonnegative; 0 = none); --auto extrapolation stops past it", "0 (none)",
     " [--time-limit S]", 71, "", -1,
     "", "", -1},
    {"--symgroup", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Enable signed-symmetry ordering", "auto",
     " [--symgroup", 65, "", -1,
     "", "", -1},
    {"--no-symgroup", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Disable signed-symmetry ordering", "auto",
     "|--no-symgroup]", 66, "", -1,
     "", "", -1},
    {"--symmetry-limit", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_SIGNED_INT,
     "N", "Maximum symmetries considered in symmetry ordering (smallest support first)", "64",
     " [--symmetry-limit N]", 67, "", -1,
     "", "", -1},
    {"--colex-fanins", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Enforce colex fanin order", "on",
     " [--colex-fanins", 79, "", -1,
     "", "", -1},
    {"--no-colex-fanins", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Disable colex fanin order (also clears --prefix-colex)", "on",
     "|--no-colex-fanins]", 80, "", -1,
     "", "", -1},
    {"--operator-order", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_ENUM,
     "native|percy|none", "Operator order policy", "native",
     " [--operator-order native|percy|none]", 81, "", -1,
     "", "", -1},
    {"--no-operator-order", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Disable operator-order constraints", "native (on)",
     "", -1, "", -1,
     "", "", -1},
    {"--no-basic-noreapply", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Disable basic no-reapplication constraints", "on",
     " [--no-basic-noreapply]", 82, "", -1,
     "", "", -1},
    {"--no-basic-and-absorption", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Disable basic AND-absorption constraints", "on",
     " [--no-basic-and-absorption]", 83, "", -1,
     "", "", -1},
    {"--no-basic-or-absorption", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Disable basic OR-absorption constraints", "on",
     " [--no-basic-or-absorption]", 84, "", -1,
     "", "", -1},
    {"--blocking-literals", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Enable blocking literals (the default; kept for old scripts)", "on",
     "", -1, "", -1,
     "", "", -1},
    {"--no-blocking-literals", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Disable blocking literals", "on",
     " [--no-blocking-literals]", 61, "", -1,
     "", "", -1},
    {"--shrink", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Enable learned-clause shrinking", "off",
     " [--shrink]", 62, "", -1,
     "", "", -1},
    {"--no-shrink", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Disable learned-clause shrinking", "off",
     "", -1, "", -1,
     "", "", -1},
    {"--synthesis-branching", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Enable synthesis branching", "off",
     " [--synthesis-branching]", 105, "", -1,
     "", "", -1},
    {"--clause-subsumption", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Enable clause subsumption", "off",
     " [--clause-subsumption]", 75, "", -1,
     "", "", -1},
    {"--binary-implication-simplification", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Enable binary implication simplification", "off",
     " [--binary-implication-simplification]", 76, "", -1,
     "", "", -1},
    {"--no-clause-minimization", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Disable clause minimization", "on",
     " [--no-clause-minimization]", 74, "", -1,
     "", "", -1},
    {"--fence-topology", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Enable the topology fence", "off",
     " [--fence-topology]", 44, "", -1,
     "", "", -1},
    {"--filter-fences", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Skip fences violating higher-level fanin-slot capacity", "off",
     " [--filter-fences]", 45, "", -1,
     "", "", -1},
    {"--fence-workers", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_SIGNED_INT,
     "N", "Topology fence worker pool size", "1",
     " [--fence-workers N]", 46, "", -1,
     "", "", -1},
    {"--portfolio", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_SIGNED_INT,
     "N", "Portfolio workers per budget (N >= 1)", "1",
     " [--portfolio N]", 47, "", -1,
     "", "", -1},
    {"--portfolio-diversify-restarts", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Rotate CDCL restarts across portfolio workers", "off",
     " [--portfolio-diversify-restarts]", 48, "", -1,
     "", "", -1},
    {"--cubes", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_SIGNED_INT,
     "N", "Cube workers per budget (0 = off; the internal default is auto)", "auto (-1; --cubes 0 = off)",
     " [--cubes N]", 49, "", -1,
     "", "", -1},
    {"--cube-depth", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_SIGNED_INT,
     "d", "Cube split depth in gates (d >= 1)", "2",
     " [--cube-depth d]", 50, "", -1,
     "", "", -1},
    {"--no-cube-reuse", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Disable per-thread encoding reuse across cubes", "on",
     "", -1, "", -1,
     "", "", -1},
    {"--no-cube-split", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Disable splitting long-running cubes", "on",
     " [--no-cube-split]", 51, "", -1,
     "", "", -1},
    {"--cube-hard-first", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Hand out base cubes in reverse index order (hard cubes first)", "off",
     " [--cube-hard-first]", 59, "", -1,
     "", "", -1},
    {"--no-cube-hard-defaults", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Disable the hard-budget cube defaults", "on",
     " [--no-cube-hard-defaults]", 58, "", -1,
     "", "", -1},
    {"--cube-core-skip", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Skip cubes ruled out by a refuting cube's assumption core", "off",
     " [--cube-core-skip]", 55, "", -1,
     "", "", -1},
    {"--cube-share", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Share learned clauses between cube workers", "off",
     " [--cube-share", 56, "", -1,
     "", "", -1},
    {"--cube-share-live", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Exchange cube clauses live, during search, with adaptive LBD filtering", "off",
     "", -1, "", -1,
     "cube-share-live", "--cube-share-live", 0},
    {"--cube-share-size", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_SIGNED_INT,
     "N", "Maximum literals in a shared cube clause (N >= 1; 0 size disables internally)", "2",
     " [--cube-share-size N]]", 57, "", -1,
     "", "", -1},
    {"--cube-split-levels", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_SIGNED_INT,
     "L", "Cube split levels in gates deeper (L >= 1)", "1",
     " [--cube-split-levels L]", 52, "", -1,
     "", "", -1},
    {"--cube-split-factor", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONNEG_NUMBER,
     "F", "Cube split factor times the mean finished cube runtime (F >= 0)", "0",
     " [--cube-split-factor F]", 53, "", -1,
     "", "", -1},
    {"--cube-split-min-seconds", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONNEG_SECONDS,
     "S", "Minimum cube runtime in seconds before it may split (S >= 0)", "1",
     " [--cube-split-min-seconds S]", 54, "", -1,
     "", "", -1},
    {"--full-noreapply", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Enable full no-reapplication constraints", "off",
     " [--full-noreapply]", 85, "", -1,
     "", "", -1},
    {"--signed-reconvergence-noreapply", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Enable signed-reconvergence no-reapplication constraints", "off",
     " [--signed-reconvergence-noreapply]", 86, "", -1,
     "", "", -1},
    {"--initial-variable-order", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_ENUM,
     "creation|reverse|role", "Initial variable order", "creation",
     " [--initial-variable-order creation|reverse|role]", 92, "", -1,
     "", "", -1},
    {"--initial-polarity", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_ENUM,
     "positive|negative", "Initial variable polarity", "positive",
     " [--initial-polarity positive|negative]", 93, "", -1,
     "", "", -1},
    {"--inprocess", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Enable probing, vivification and subsumption inprocessing at solve starts and between rounds", "off",
     " [--inprocess]", 95, "", -1,
     "", "", -1},
    {"--reduce", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_ENUM,
     "lbd|size|scope|tiered-lbd|cadical|kissat", "Learned-clause reduction policy", "lbd",
     " [--reduce lbd|size|scope|tiered-lbd|cadical|kissat]", 94, "", -1,
     "", "", -1},
    {"--reduce-interval", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_UNSIGNED,
     "N", "Learned-clause reduction interval", "2000",
     " [--reduce-interval N]", 96, "", -1,
     "", "", -1},
    {"--reduce-increment", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_UNSIGNED,
     "N", "Learned-clause reduction increment (0 = geometric growth)", "300",
     " [--reduce-increment N]", 97, "", -1,
     "", "", -1},
    {"--restart", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_ENUM,
     "geometric|luby|dynamic-lbd", "Restart policy", "geometric",
     " [--restart geometric|luby|dynamic-lbd]", 98, "", -1,
     "", "", -1},
    {"--proof-prefix", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_FILE,
     "PATH", "Write DRUP proofs under this output prefix; enables proof production", "none",
     " [--proof-prefix PATH", 99, "", -1,
     "", "", -1},
    {"--lrup-prefix", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_FILE,
     "PATH", "Write ASCII LRUP proofs under this output prefix; enables proof production", "none",
     " | --lrup-prefix PATH", 100, "", -1,
     "", "", -1},
    {"--aiger-out", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_FILE,
     "FILE", "Write a SAT witness as ASCII AIGER (.aag); no file is written without a witness", "none",
     " [--aiger-out FILE]", 102, "", -1,
     "aiger-note", "--aiger-out", 0},
    {"--lrup-binary-prefix", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_FILE,
     "PATH", "Write binary LRUP proofs under this output prefix; enables proof production", "none",
     " | --lrup-binary-prefix PATH]", 101, "", -1,
     "", "", -1},
    {"--cube-lrup", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Keep and check the cube LRUP package; enables proof production and proof checking", "off",
     " [--cube-lrup]", 60, "", -1,
     "", "", -1},
    {"--math-certificate", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_FILE,
     "PATH", "Write a textual mathematical certificate to PATH; enables proof production and checking", "none",
     " [--math-certificate PATH", 23, "", -1,
     "", "", -1},
    {"--math-certificate-db", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_FILE,
     "DIR", "Mathematical-certificate database directory; enables proof production and checking", "none",
     " | --math-certificate-db DIR]", 24, "", -1,
     "", "", -1},
    {"--certified-enum4", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Use the certified four-input enumeration bounds", "off",
     " [--certified-enum4]", 25, "", -1,
     "", "", -1},
    {"--check-proofs", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Check every UNSAT budget certificate with the independent checker before reporting it; enables proof production", "off",
     " [--check-proofs]", 73, "", -1,
     "", "", -1},
    {"--check-joined-drup", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Check joined DRUP proofs; also enables --check-proofs and proof production", "off",
     " [--check-joined-drup]", 104, "", -1,
     "", "", -1},
    {"--proof-timing", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Measure hot proof-recording code", "off",
     " [--proof-timing]", 103, "", -1,
     "", "", -1},
    {"--monotone", CS_HELP_SCOPE_MAIN, CS_HELP_ARG_NONE,
     "", "Restrict to the monotone AND/OR basis (no free input or output negation)", "off",
     " [--monotone]", 72, "", -1,
     "", "", -1},
    {"--target", CS_HELP_SCOPE_MULTI, CS_HELP_ARG_HEX_U64,
     "HEX[/CARE]", "Multi-output target truth table with optional /CARE mask (repeatable)", "required",
     "", -1, " --target HEX[/CARE] [--target HEX[/CARE] ...]", 2,
     "", "", -1},
    {"--conflict-limit", CS_HELP_SCOPE_MULTI, CS_HELP_ARG_UNSIGNED,
     "N", "Multi-output conflict limit (0 = none)", "0 (none)",
     "", -1, " [--conflict-limit N]", 7,
     "", "", -1},
    {"--component-support-bound", CS_HELP_SCOPE_MULTI, CS_HELP_ARG_ENUM,
     "true", "Enable the component-support bound in multi-output search (only the value true is accepted)", "off",
     "", -1, " [--component-support-bound true]", 5,
     "", "", -1},
    {"--quadratic-profile-bound", CS_HELP_SCOPE_MULTI, CS_HELP_ARG_ENUM,
     "true", "Enable the quadratic-profile bound in multi-output search (only the value true is accepted)", "off",
     "", -1, " [--quadratic-profile-bound true]", 6,
     "", "", -1},
    {"--basis", CS_HELP_SCOPE_MULTI, CS_HELP_ARG_ENUM,
     "free-complement|counted-not", "Multi-output gate basis", "free-complement",
     "", -1, " [--basis free-complement|counted-not]", 4,
     "", "", -1},
};

static void print_help_section(FILE *out, const char *id) {
  size_t s;
  int order;
  size_t i;
  for (s = 0; s < sizeof(kHelpSections) / sizeof(kHelpSections[0]); ++s) {
    if (strcmp(kHelpSections[s].id, id) != 0) continue;
    fputs(kHelpSections[s].prefix, out);
    for (order = 0; order < (int)(sizeof(kHelpTable) / sizeof(kHelpTable[0]));
         ++order) {
      for (i = 0; i < sizeof(kHelpTable) / sizeof(kHelpTable[0]); ++i) {
        if (strcmp(kHelpTable[i].section, kHelpSections[s].id) == 0 &&
            kHelpTable[i].section_order == order)
          fputs(kHelpTable[i].help_piece, out);
      }
    }
    fputs(kHelpSections[s].suffix, out);
    fputc('\n', out);
  }
}

static void print_usage(FILE *out) {
  int order;
  size_t i;
  fputs("usage: ", out);
  fputs(kProg, out);
  for (order = 0; order < (int)(sizeof(kHelpTable) / sizeof(kHelpTable[0]));
       ++order) {
    for (i = 0; i < sizeof(kHelpTable) / sizeof(kHelpTable[0]); ++i) {
      if (kHelpTable[i].usage_order == order)
        fputs(kHelpTable[i].usage_piece, out);
    }
  }
  fputc('\n', out);
  print_help_section(out, "cube-share-live");
  fputs("       ", out);
  fputs(kProg, out);
  for (order = 0; order < (int)(sizeof(kHelpTable) / sizeof(kHelpTable[0]));
       ++order) {
    for (i = 0; i < sizeof(kHelpTable) / sizeof(kHelpTable[0]); ++i) {
      if (kHelpTable[i].multi_usage_order == order)
        fputs(kHelpTable[i].multi_usage_piece, out);
    }
  }
  fputc('\n', out);
  fputs("truth-table bit t is the target value at assignment row t; "
      "input i is bit i of t.\n", out);
  print_help_section(out, "start-note");
  print_help_section(out, "aiger-note");
}

static int fail2(const char *msg) {
  fprintf(stderr, "%s: %s\n", kProg, msg);
  return 2;
}

/* Strict parsers mirroring synthesis_cli.cpp semantics. */
static int parse_u64_strict(const char *text, uint64_t *out) {
  uint64_t value = 0;
  const char *p;
  if (!text || !*text) return 0;
  for (p = text; *p; ++p) {
    unsigned digit;
    if (*p < '0' || *p > '9') return 0;
    digit = (unsigned)(*p - '0');
    if (value > (UINT64_MAX - digit) / 10) return 0;
    value = value * 10 + digit;
  }
  *out = value;
  return 1;
}

static int parse_int_strict(const char *text, int *out) {
  char *end = NULL;
  long value;
  if (!text || !*text) return 0;
  errno = 0;
  value = strtol(text, &end, 10);
  if (end == text || *end != '\0' || errno == ERANGE) return 0;
  if (value < (long)INT_MIN || value > (long)INT_MAX) return 0;
  *out = (int)value;
  return 1;
}

static int parse_hex_u64(const char *text, uint64_t *out) {
  char *end = NULL;
  unsigned long long value;
  const char *p = text;
  if (!text || !*text) return 0;
  if (*p == '-' || *p == '+') return 0;
  errno = 0;
  value = strtoull(text, &end, 16);
  if (end == text || *end != '\0' || errno == ERANGE) return 0;
  *out = (uint64_t)value;
  return 1;
}

static int parse_double_strict(const char *text, double *out) {
  char *end = NULL;
  double value;
  if (!text || !*text) return 0;
  errno = 0;
  value = strtod(text, &end);
  if (end == text || *end != '\0' || !isfinite(value)) return 0;
  *out = value;
  return 1;
}

/* --cegar-replay list parser (parse_int_list/parse_int transliteration,
 * synthesis_cli.cpp:66-83): comma items via std::stoi semantics - empty
 * item / empty list are their own messages, no-conversion and
 * out-of-range surface the std what() strings (platform-selected, as in
 * parse_multi_int below), trailing garbage is "invalid integer: <item>",
 * and a trailing comma is accepted (std::getline stops at EOF). Returns
 * 0 on success or 2 with the stderr line already printed (fail2). */
static int parse_replay_list(const char *text, int **out, size_t *count) {
  size_t cap = 4, len = 0;
  int *values = (int *)malloc(cap * sizeof(int));
  const char *p = text;
  if (!values) return fail2("out of memory");
  if (!text || !*text) {
    free(values);
    return fail2("integer list must not be empty");
  }
  while (*p) {
    const char *comma = strchr(p, ',');
    const size_t item_len = comma ? (size_t)(comma - p) : strlen(p);
    char *item, *end = NULL;
    long long value;
    if (item_len == 0) {
      free(values);
      return fail2("empty item in comma-separated integer list");
    }
    item = (char *)malloc(item_len + 1);
    if (!item) {
      free(values);
      return fail2("out of memory");
    }
    memcpy(item, p, item_len);
    item[item_len] = '\0';
    errno = 0;
    value = strtoll(item, &end, 10);
    if (end == item) {
      free(item);
      free(values);
#if defined(_WIN32)
      return fail2("invalid stoi argument");
#else
      return fail2("stoi");
#endif
    }
    if (errno == ERANGE || value < (long long)INT_MIN ||
        value > (long long)INT_MAX) {
      free(item);
      free(values);
#if defined(_WIN32)
      return fail2("stoi argument out of range");
#else
      return fail2("stoi");
#endif
    }
    if (end != item + item_len) {
      char buf[1024];
      snprintf(buf, sizeof(buf), "invalid integer: %s", item);
      free(item);
      free(values);
      return fail2(buf);
    }
    free(item);
    if (len == cap) {
      int *next;
      cap *= 2;
      next = (int *)realloc(values, cap * sizeof(int));
      if (!next) {
        free(values);
        return fail2("out of memory");
      }
      values = next;
    }
    values[len++] = (int)value;
    if (!comma) break;
    p = comma + 1;
  }
  *out = values;
  *count = len;
  return 0;
}

static char *fmt_alloc(const char *fmt, ...) {
  va_list ap;
  va_list ap2;
  int need;
  char *buf;
  va_start(ap, fmt);
  va_copy(ap2, ap);
  need = vsnprintf(NULL, 0, fmt, ap);
  va_end(ap);
  if (need < 0) { va_end(ap2); return NULL; }
  buf = (char *)malloc((size_t)need + 1);
  if (!buf) { va_end(ap2); return NULL; }
  vsnprintf(buf, (size_t)need + 1, fmt, ap2);
  va_end(ap2);
  return buf;
}

static void json_escape(FILE *out, const char *text) {
  const unsigned char *p = (const unsigned char *)text;
  for (; *p; ++p) {
    if (*p == '"' || *p == '\\') fprintf(out, "\\%c", *p);
    else if (*p == '\n') fputs("\\n", out);
    else if (*p == '\r') fputs("\\r", out);
    else if (*p == '\t') fputs("\\t", out);
    else fputc(*p, out);
  }
}

static void append_trust_scope_json(int tier, const CsSymmetryScope *scope) {
  fprintf(stdout, ",\"trust_tier\":\"%s\"", cs_synth_trust_tier_name(tier));
  fprintf(stdout, ",\"symmetry_scope\":\"%s\"",
          cs_synth_symmetry_scope_name(scope));
  fprintf(stdout, ",\"symmetry_options_proved_compatible\":%s",
          scope->options_proved_compatible ? "true" : "false");
  fprintf(stdout, ",\"symmetric_input_order_applied\":%s",
          scope->symmetric_input_order_applied ? "true" : "false");
  fprintf(stdout, ",\"signed_symmetry_order_applied\":%s",
          scope->signed_symmetry_order_applied ? "true" : "false");
}

static void append_trust_json(int tier, const CsOptions *options) {
  CsSymmetryScope scope;
  scope.symmetric_input_order_applied = 0;
  scope.signed_symmetry_order_applied = 0;
  scope.options_proved_compatible =
      cs_symmetry_options_proved_compatible(options);
  scope.topology_fence = 0;
  append_trust_scope_json(tier, &scope);
}

/* The report_math_certificate lambda (synthesis_cli.cpp:744-753):
 * "math_certificate":"<path>" plus, for a DB, the hit flag, or for a
 * direct file under --proof-timing, the generation/verification
 * seconds. DB mode never emits timing fields even with --proof-timing. */
static void print_math_certificate_report(int is_db, const char *path,
                                          int reused, int proof_timing,
                                          double generation_seconds,
                                          double verification_seconds) {
  fprintf(stdout, "\"math_certificate\":\"");
  json_escape(stdout, path);
  fprintf(stdout, "\"");
  if (is_db) {
    fprintf(stdout, ",\"math_certificate_db_hit\":%s", reused ? "true" : "false");
  } else if (proof_timing) {
    fprintf(stdout,
            ",\"math_certificate_generation_seconds\":%.8g,"
            "\"math_certificate_verification_seconds\":%.8g",
            generation_seconds, verification_seconds);
  }
}

static int refuse_not_implemented(const char *flag, const char *phase) {
  char buf[512];
  snprintf(buf, sizeof(buf), "%s is not implemented in this build (%s)", flag,
           phase);
  return fail2(buf);
}

/* ---- Phase 7 search-mode JSON + trace output (mirrors synthesis_cli) ---- */

typedef struct {
  const char *trace_prefix;
  const CsSearchOptions *opts;
  double time_limit;
  int max_budget;
  uint64_t total_start_ns;
  double *unsat_seconds;
  size_t unsat_count;
  size_t unsat_cap;
  int searched_any;
  int predicted_stop;
  int io_error;
  char errbuf[1024];
  /* SYN-3 proof wiring: effective proof prefix (NULL = write nothing)
   * and the --check-proofs switch (the produce/LRUP mode bits live in
   * opts, mirroring synthesis_cli.cpp's options). */
  const char *proof_prefix;
  int check_proofs;
} SearchCtx;

/* Per-budget proof emission state (the synthesis_cli.cpp on_budget
 * locals cnf_path/proof_path/proof_output_seconds/check_seconds/
 * proof_actually_checked). Paths are heap-owned by the callback. */
typedef struct {
  char *cnf_path;
  char *proof_path;
  double proof_output_seconds;
  double check_seconds; /* -1 = no checker ran */
  int actually_checked;
} ProofEmit;

/* Build a CfCnf in memory from a stored budget CNF (the checker input
 * database; cf_cnf.o is deliberately not linked - see CMakeLists.txt).
 * Returns 0 on success (arrays owned by cnf), -1 on OOM. */
static int budget_to_cf_cnf(const CsBudgetResult *budget, CfCnf *cnf) {
  size_t i;
  uint64_t total = 0, off = 0;
  memset(cnf, 0, sizeof(*cnf));
  cnf->nclauses = budget->cnf_count;
  cnf->declared_vars = budget->variables;
  if (budget->cnf_count > 0 && !budget->cnf) return -1;
  for (i = 0; i < budget->cnf_count; ++i) total += budget->cnf[i].count;
  cnf->offsets =
      (uint64_t *)malloc(sizeof(uint64_t) * (budget->cnf_count + 1));
  cnf->lits = (int32_t *)malloc(sizeof(int32_t) * (total ? total : 1));
  if (!cnf->offsets || !cnf->lits) {
    free(cnf->offsets);
    free(cnf->lits);
    memset(cnf, 0, sizeof(*cnf));
    return -1;
  }
  cnf->nlits = (size_t)total;
  for (i = 0; i < budget->cnf_count; ++i) {
    cnf->offsets[i] = off;
    if (budget->cnf[i].count > 0)
      memcpy(cnf->lits + (size_t)off, budget->cnf[i].lits,
             budget->cnf[i].count * sizeof(int32_t));
    off += budget->cnf[i].count;
  }
  cnf->offsets[budget->cnf_count] = off;
  return 0;
}

static void cf_cnf_manual_free(CfCnf *cnf) {
  free(cnf->lits);
  free(cnf->offsets);
  memset(cnf, 0, sizeof(*cnf));
}

/* Write a memory proof buffer to a tmpfile and rewind it for a checker
 * (the C++ StringReadBuffer equivalent). NULL on failure. */
static FILE *proof_tmpfile(const char *data, size_t len) {
  FILE *tmp = tmpfile();
  if (!tmp) return NULL;
  if (len > 0 && fwrite(data, 1, len, tmp) != len) {
    fclose(tmp);
    return NULL;
  }
  rewind(tmp);
  return tmp;
}

/* --check-proofs verification for one UNSAT budget, mirroring
 * synthesis_cli.cpp: a streamed (retained-steps) LRUP refutation is
 * checked from the file just written; a formatted proof is checked
 * from its buffer. On failure returns -1 with the C++ runtime_error
 * text in err (exit 2 at the CLI, before the budget line). */
static int check_budget_proof(const SearchCtx *ctx,
                              const CsBudgetResult *budget,
                              const char *proof_path, char *err,
                              size_t err_cap) {
  CfCnf cnf;
  int rc = -1;
  if (budget_to_cf_cnf(budget, &cnf) != 0) {
    snprintf(err, err_cap, "out of memory");
    return -1;
  }
  if (ctx->opts->lrup_proof) {
    CfLrupResult check;
    FILE *file = NULL;
    int close_file = 0;
    cf_lrup_result_init(&check);
    if (budget->lrup_steps) {
      if (!proof_path || !*proof_path) {
        snprintf(err, err_cap, "streamed LRUP refutation has no proof file");
        goto done;
      }
      file = cs_fopen(proof_path, "rb");
      if (!file) {
        snprintf(err, err_cap, "cannot reopen proof output: %s", proof_path);
        goto done;
      }
      close_file = 1;
    } else {
      const char *data =
          ctx->opts->lrup_binary_proof ? budget->lrup_binary : budget->lrup;
      const size_t len = ctx->opts->lrup_binary_proof
                             ? budget->lrup_binary_len
                             : budget->lrup_len;
      file = proof_tmpfile(data ? data : "", len);
      if (!file) {
        snprintf(err, err_cap, "out of memory");
        goto done;
      }
      close_file = 1;
    }
    check = ctx->opts->lrup_binary_proof
                ? cf_check_lrup_binary(&cnf, file, NULL, 0)
                : cf_check_lrup(&cnf, file, NULL, 0, CF_NO_DEADLINE);
    if (close_file) fclose(file);
    if (!check.ok || !check.refuted) {
      snprintf(err, err_cap,
               "LRUP certificate for budget %d failed the check (line %zu): "
               "%s",
               budget->budget, check.failed_line, check.message);
      goto done;
    }
  } else {
    CfDrupResult check;
    FILE *file = proof_tmpfile(budget->drup ? budget->drup : "",
                               budget->drup_len);
    if (!file) {
      snprintf(err, err_cap, "out of memory");
      goto done;
    }
    cf_drup_result_init(&check);
    check = cf_check_drup(&cnf, file, CF_NO_DEADLINE);
    fclose(file);
    if (!check.ok || !check.refuted) {
      snprintf(err, err_cap,
               "DRUP certificate for budget %d failed the check (lemma "
               "%zu): %s",
               budget->budget, check.failed_lemma, check.message);
      goto done;
    }
  }
  rc = 0;
done:
  cf_cnf_manual_free(&cnf);
  return rc;
}

static int write_cnf_prefix_file(const char *path, int variables,
                                 const CsStoredClause *clauses, size_t count,
                                 char *err, size_t err_cap) {
  FILE *out = cs_fopen(path, "wb");
  size_t i;
  if (!out) {
    snprintf(err, err_cap, "cannot open CNF output: %s", path);
    return -1;
  }
  fprintf(out, "p cnf %d %zu\n", variables, count);
  for (i = 0; i < count; ++i) {
    size_t j;
    for (j = 0; j < clauses[i].count; ++j)
      fprintf(out, "%d ", (int)clauses[i].lits[j]);
    fprintf(out, "0\n");
  }
  if (fclose(out) != 0) {
    snprintf(err, err_cap, "cannot finish CNF output: %s", path);
    return -1;
  }
  return 0;
}

static int write_trace_files(const CsBudgetResult *budget, const char *prefix,
                             char *err, size_t err_cap) {
  char *stem = fmt_alloc("%s.k%d", prefix, budget->budget);
  char *path;
  size_t round;
  int rc = 0;
  if (!stem) {
    snprintf(err, err_cap, "out of memory");
    return -1;
  }
  if ((size_t)budget->cegar_base_clause_count > budget->cnf_count) {
    snprintf(err, err_cap, "CEGAR CNF trace offset exceeds stored formula");
    free(stem);
    return -1;
  }
  path = fmt_alloc("%s.round0000.cnf", stem);
  if (!path) rc = -1;
  else {
    rc = write_cnf_prefix_file(path, budget->cegar_base_variables, budget->cnf,
                               (size_t)budget->cegar_base_clause_count, err,
                               err_cap);
    free(path);
  }
  for (round = 0; rc == 0 && round < budget->cegar_row_count; ++round) {
    if (budget->cegar_clause_offsets[round] > budget->cnf_count ||
        !budget->cegar_round_variables) {
      snprintf(err, err_cap, "CEGAR CNF trace metadata is incomplete");
      rc = -1;
      break;
    }
    path = fmt_alloc("%s.round%04d.row%d.cnf", stem, (int)(round + 1),
                     budget->cegar_rows[round]);
    if (!path) {
      snprintf(err, err_cap, "out of memory");
      rc = -1;
      break;
    }
    rc = write_cnf_prefix_file(path, budget->cegar_round_variables[round],
                               budget->cnf,
                               budget->cegar_clause_offsets[round], err,
                               err_cap);
    free(path);
  }
  free(stem);
  return rc;
}

static void print_search_budget_line(const SearchCtx *ctx,
                                     const CsBudgetResult *budget,
                                     double seconds, const ProofEmit *emit) {
  const CfStats *s = &budget->stats;
  CsSymmetryScope scope;
  size_t i;
  fprintf(stdout, "{\"k\":%d,\"status\":\"%s\",\"seconds\":%.8g,\"rows\":%d,"
                  "\"rows_reused\":%d,\"variables\":%d,\"clauses\":%d",
          budget->budget, cs_aig_status_name(budget->status), seconds,
          budget->rows_added, budget->rows_reused, budget->variables,
          budget->clauses);
  fprintf(stdout,
          ",\"conflicts\":%llu,\"decisions\":%llu,\"propagations\":%llu,"
          "\"restarts\":%llu,\"learned\":%llu,\"deleted\":%llu,"
          "\"blocker_hits\":%llu,\"watcher_visits\":%llu,"
          "\"watcher_clause_fetches\":%llu,\"watcher_stale_entries\":%llu,"
          "\"watcher_relocations\":%llu,\"binary_visits\":%llu,"
          "\"binary_propagations\":%llu,\"binary_conflicts\":%llu,"
          "\"learned_literals_before_minimization\":%llu,"
          "\"learned_literals_removed\":%llu,\"learned_literals_shrunk\":%llu,"
          "\"garbage_collections\":%llu,\"clauses_relocated\":%llu,"
          "\"watcher_clause_remaps\":%llu,\"binary_clause_remaps\":%llu,"
          "\"long_clause_literal_scans\":%llu,\"learned_lbd_updates\":%llu,"
          "\"subsumed_clauses\":%llu,\"exported_clauses\":%llu,"
          "\"imported_clauses\":%llu,\"binary_clauses_simplified\":%llu,"
          "\"native_cardinality_propagations\":%llu,"
          "\"native_cardinality_conflicts\":%llu",
          (unsigned long long)s->conflicts, (unsigned long long)s->decisions,
          (unsigned long long)s->propagations,
          (unsigned long long)s->restarts, (unsigned long long)s->learned,
          (unsigned long long)s->deleted,
          (unsigned long long)s->watcher_blocker_hits,
          (unsigned long long)s->watcher_visits,
          (unsigned long long)s->watcher_clause_fetches,
          (unsigned long long)s->watcher_stale_entries,
          (unsigned long long)s->watcher_relocations,
          (unsigned long long)s->binary_visits,
          (unsigned long long)s->binary_propagations,
          (unsigned long long)s->binary_conflicts,
          (unsigned long long)s->learned_literals_before_minimization,
          (unsigned long long)s->learned_literals_removed,
          (unsigned long long)s->learned_literals_shrunk,
          (unsigned long long)s->garbage_collections,
          (unsigned long long)s->clauses_relocated,
          (unsigned long long)s->watcher_clause_remaps,
          (unsigned long long)s->binary_clause_remaps,
          (unsigned long long)s->long_clause_literal_scans,
          (unsigned long long)s->learned_lbd_updates,
          (unsigned long long)s->subsumed_clauses,
          (unsigned long long)s->exported_clauses,
          (unsigned long long)s->imported_clauses,
          (unsigned long long)s->binary_clauses_simplified,
          (unsigned long long)s->native_cardinality_propagations,
          (unsigned long long)s->native_cardinality_conflicts);
  /* SD0 block (synthesis_cli.cpp:946-961): present iff the census ran
   * (sd0_census_enabled latch), field order exact. */
  if (s->sd0_census_enabled > 0)
    fprintf(stdout,
            ",\"sd0_learned_n_struct\":%llu,\"sd0_learned_n_sim\":%llu,"
            "\"sd0_learned_n_other\":%llu,\"sd0_lbd_sum_struct\":%llu,"
            "\"sd0_lbd_sum_sim\":%llu,\"sd0_lbd_sum_other\":%llu,"
            "\"sd0_lbd_le6_n_struct\":%llu,\"sd0_lbd_le6_n_sim\":%llu,"
            "\"sd0_lbd_le6_n_other\":%llu,\"sd0_size_sum_struct\":%llu,"
            "\"sd0_size_sum_sim\":%llu,\"sd0_size_sum_other\":%llu,"
            "\"sd0_trail_n_struct\":%llu,\"sd0_trail_n_sim\":%llu,"
            "\"sd0_trail_n_other\":%llu,\"sd0_conf_n_struct\":%llu,"
            "\"sd0_conf_n_sim\":%llu,\"sd0_conf_n_other\":%llu,"
            "\"sd0_btlevel_sum_struct\":%llu,\"sd0_btlevel_sum_sim\":%llu,"
            "\"sd0_btlevel_sum_other\":%llu,\"sd0_margin_n\":%llu,"
            "\"sd0_margin_hist0\":%llu,\"sd0_margin_hist1\":%llu,"
            "\"sd0_margin_hist2\":%llu,\"sd0_margin_hist3\":%llu,"
            "\"sd0_margin_hist4\":%llu,\"sd0_anomaly_learned_mismatch\":%llu,"
            "\"sd0_anomaly_margin_zero\":%llu,\"sd0_census_enabled\":%llu",
            (unsigned long long)s->sd0_learned_n_struct,
            (unsigned long long)s->sd0_learned_n_sim,
            (unsigned long long)s->sd0_learned_n_other,
            (unsigned long long)s->sd0_lbd_sum_struct,
            (unsigned long long)s->sd0_lbd_sum_sim,
            (unsigned long long)s->sd0_lbd_sum_other,
            (unsigned long long)s->sd0_lbd_le6_n_struct,
            (unsigned long long)s->sd0_lbd_le6_n_sim,
            (unsigned long long)s->sd0_lbd_le6_n_other,
            (unsigned long long)s->sd0_size_sum_struct,
            (unsigned long long)s->sd0_size_sum_sim,
            (unsigned long long)s->sd0_size_sum_other,
            (unsigned long long)s->sd0_trail_n_struct,
            (unsigned long long)s->sd0_trail_n_sim,
            (unsigned long long)s->sd0_trail_n_other,
            (unsigned long long)s->sd0_conf_n_struct,
            (unsigned long long)s->sd0_conf_n_sim,
            (unsigned long long)s->sd0_conf_n_other,
            (unsigned long long)s->sd0_btlevel_sum_struct,
            (unsigned long long)s->sd0_btlevel_sum_sim,
            (unsigned long long)s->sd0_btlevel_sum_other,
            (unsigned long long)s->sd0_margin_n,
            (unsigned long long)s->sd0_margin_hist0,
            (unsigned long long)s->sd0_margin_hist1,
            (unsigned long long)s->sd0_margin_hist2,
            (unsigned long long)s->sd0_margin_hist3,
            (unsigned long long)s->sd0_margin_hist4,
            (unsigned long long)s->sd0_anomaly_learned_mismatch,
            (unsigned long long)s->sd0_anomaly_margin_zero,
            (unsigned long long)s->sd0_census_enabled);
  /* GE block (synthesis_cli.cpp:963-967): present iff any GE counter
   * recorded work (detector visits / rows touched / wordops / caps). */
  if (s->ge_det_visits_prim || s->ge_det_visits_win || s->ge_rows_touched ||
      s->ge_wordops || s->ge_abstain_matrix_cap)
    fprintf(stdout,
            ",\"ge_rows_touched\":%llu,\"ge_row_entries_scanned\":%llu,"
            "\"ge_wordops\":%llu,\"ge_det_visits_prim\":%llu,"
            "\"ge_det_visits_win\":%llu,\"ge_abstain_cap_visits_prim\":%llu,"
            "\"ge_abstain_cap_visits_win\":%llu,\"ge_abstain_matrix_cap\":%llu",
            (unsigned long long)s->ge_rows_touched,
            (unsigned long long)s->ge_row_entries_scanned,
            (unsigned long long)s->ge_wordops,
            (unsigned long long)s->ge_det_visits_prim,
            (unsigned long long)s->ge_det_visits_win,
            (unsigned long long)s->ge_abstain_cap_visits_prim,
            (unsigned long long)s->ge_abstain_cap_visits_win,
            (unsigned long long)s->ge_abstain_matrix_cap);
  if (budget->native_cardinality_used)
    fprintf(stdout, ",\"native_cardinality\":true");
  if (strcmp(budget->method, "sat") != 0) {
    fprintf(stdout, ",\"method\":\"");
    json_escape(stdout, budget->method);
    fprintf(stdout, "\"");
  }
  if (budget->light_attempted)
    fprintf(stdout,
            ",\"light_attempted\":true,\"light_fallback\":%s,"
            "\"light_seconds\":%.8g,\"light_conflicts\":%llu",
            budget->light_fallback ? "true" : "false",
            budget->light_seconds,
            (unsigned long long)budget->light_conflicts);
  if (budget->cegar_row_count > 0) {
    fprintf(stdout, ",\"cegar_rows\":[");
    for (i = 0; i < budget->cegar_row_count; ++i)
      fprintf(stdout, "%s%d", i ? "," : "", budget->cegar_rows[i]);
    fprintf(stdout, "],\"counterexample_rows\":[");
    for (i = 0; i < budget->counterexample_count; ++i)
      fprintf(stdout, "%s%d", i ? "," : "",
              budget->counterexample_rows[i]);
    fprintf(stdout, "]");
  }
  if (ctx->trace_prefix) {
    char *stem = fmt_alloc("%s.k%d", ctx->trace_prefix, budget->budget);
    fprintf(stdout, ",\"cnf_trace_prefix\":\"");
    if (stem) json_escape(stdout, stem);
    fprintf(stdout, "\"");
    free(stem);
  }
  /* Proof fields in synthesis_cli.cpp order: proof_checked(+seconds),
   * proof_output_seconds, first-gate bounds, proof-timing block, then
   * proof_cnf/proof_* paths (cube/worker blocks absent on this path). */
  if (emit && emit->actually_checked)
    fprintf(stdout, ",\"proof_checked\":true,\"proof_check_seconds\":%.8g",
            emit->check_seconds);
  if (emit && emit->proof_output_seconds > 0.0)
    fprintf(stdout, ",\"proof_output_seconds\":%.8g",
            emit->proof_output_seconds);
  /* Cube-split block (synthesis_cli.cpp order/names; the v1 static
   * split never splits/skips/shares, so those counters are 0). */
  if (budget->cubes_solved > 0)
    fprintf(stdout,
            ",\"cubes_solved\":%d,\"cube_solve_sum_seconds\":%.8g,"
            "\"cube_solve_max_seconds\":%.8g,\"cube_tail_seconds\":%.8g,"
            "\"cube_splits\":%d,\"cube_sub_exclusions\":%d,"
            "\"cube_core_skips\":%d,\"cube_shared_clauses\":%d",
            budget->cubes_solved, budget->cube_solve_sum_seconds,
            budget->cube_solve_max_seconds, budget->cube_tail_seconds,
            budget->cube_splits, budget->cube_sub_exclusions,
            budget->cube_core_skips, budget->cube_shared_clauses);
  if (ctx->opts->first_gate_bounds)
    fprintf(stdout,
            ",\"first_gate_choices_excluded\":%d,"
            "\"first_gate_bounds_seconds\":%.8g",
            budget->first_gate_choices_excluded,
            budget->first_gate_bounds_seconds);
  if (ctx->opts->proof_timing)
    fprintf(stdout,
            ",\"solver_search_sum_seconds\":%.8g,"
            "\"proof_record_sum_seconds\":%.8g,"
            "\"proof_format_seconds\":%.8g",
            (double)s->search_ns * 1e-9, (double)s->proof_record_ns * 1e-9,
            budget->proof_format_seconds);
  if (emit && emit->cnf_path && emit->proof_path) {
    fprintf(stdout, ",\"proof_cnf\":\"");
    json_escape(stdout, emit->cnf_path);
    fprintf(stdout, "\",\"%s\":\"",
            ctx->opts->lrup_binary_proof
                ? "proof_lrat_binary"
                : (ctx->opts->lrup_proof ? "proof_lrat" : "proof_drup"));
    json_escape(stdout, emit->proof_path);
    fprintf(stdout, "\"");
  }
  scope.symmetric_input_order_applied =
      budget->symmetric_input_order_applied;
  scope.signed_symmetry_order_applied =
      budget->signed_symmetry_order_applied;
  scope.options_proved_compatible =
      budget->symmetry_options_proved_compatible;
  scope.topology_fence = 0;
  append_trust_scope_json(
      cs_search_budget_trust_tier(budget->status, ctx->opts->produce_proof),
      &scope);
  fprintf(stdout, "}\n");
  fflush(stdout);
}

static int search_budget_callback(const CsBudgetResult *budget, double seconds,
                                  void *ctx_value) {
  SearchCtx *ctx = (SearchCtx *)ctx_value;
  ProofEmit emit;
  ctx->searched_any = 1;
  memset(&emit, 0, sizeof(emit));
  emit.check_seconds = -1.0;
  /* Proof emission + checking (synthesis_cli.cpp on_budget, before the
   * budget line prints): per-budget PREFIX.k<K>.cnf + proof file for
   * UNSAT budgets under a proof prefix, then --check-proofs verifies
   * the emitted proof in-process. Any failure is fatal (exit 2) with
   * no budget line, exactly as the C++ throws. */
  if (ctx->proof_prefix && budget->status == CS_AIG_UNSAT) {
    const uint64_t output_begin = cf_now_ns();
    char *stem = fmt_alloc("%s.k%d", ctx->proof_prefix, budget->budget);
    FILE *proof_file;
    int write_rc = 0;
    char write_err[512];
    write_err[0] = '\0';
    if (!stem) {
      snprintf(ctx->errbuf, sizeof(ctx->errbuf), "out of memory");
      ctx->io_error = 1;
      return 1;
    }
    emit.cnf_path = fmt_alloc("%s.cnf", stem);
    emit.proof_path =
        fmt_alloc("%s.%s", stem,
                  ctx->opts->lrup_binary_proof
                      ? "lratb"
                      : (ctx->opts->lrup_proof ? "lrat" : "drup"));
    free(stem);
    if (!emit.cnf_path || !emit.proof_path) {
      snprintf(ctx->errbuf, sizeof(ctx->errbuf), "out of memory");
      ctx->io_error = 1;
      free(emit.cnf_path);
      free(emit.proof_path);
      return 1;
    }
    if (write_cnf_prefix_file(emit.cnf_path, budget->variables, budget->cnf,
                              budget->cnf_count, ctx->errbuf,
                              sizeof(ctx->errbuf)) != 0) {
      ctx->io_error = 1;
      free(emit.cnf_path);
      free(emit.proof_path);
      return 1;
    }
    proof_file = cs_fopen(emit.proof_path, "wb");
    if (!proof_file) {
      snprintf(ctx->errbuf, sizeof(ctx->errbuf),
               "cannot open proof output: %s", emit.proof_path);
      ctx->io_error = 1;
      free(emit.cnf_path);
      free(emit.proof_path);
      return 1;
    }
    if (ctx->opts->lrup_proof) {
      if (budget->lrup_steps) {
        write_rc = ctx->opts->lrup_binary_proof
                       ? cs_budget_lrup_write_binary(budget, proof_file,
                                                     write_err,
                                                     sizeof(write_err))
                       : cs_budget_lrup_write_text(budget, proof_file,
                                                   write_err,
                                                   sizeof(write_err));
      } else if (ctx->opts->lrup_binary_proof) {
        if (budget->lrup_binary_len > 0 &&
            fwrite(budget->lrup_binary, 1, budget->lrup_binary_len,
                   proof_file) != budget->lrup_binary_len)
          write_rc = -1;
      } else if (budget->lrup_len > 0 &&
                 fwrite(budget->lrup, 1, budget->lrup_len, proof_file) !=
                     budget->lrup_len) {
        write_rc = -1;
      }
    } else if (budget->drup_len > 0 &&
               fwrite(budget->drup, 1, budget->drup_len, proof_file) !=
                   budget->drup_len) {
      write_rc = -1;
    }
    if (fclose(proof_file) != 0 && write_rc == 0) write_rc = -1;
    if (write_rc != 0) {
      if (write_err[0])
        snprintf(ctx->errbuf, sizeof(ctx->errbuf), "%s", write_err);
      else
        snprintf(ctx->errbuf, sizeof(ctx->errbuf),
                 "cannot finish proof output: %s", emit.proof_path);
      ctx->io_error = 1;
      free(emit.cnf_path);
      free(emit.proof_path);
      return 1;
    }
    emit.proof_output_seconds =
        (double)(cf_now_ns() - output_begin) / 1000000000.0;
  }
  if (ctx->check_proofs && budget->status == CS_AIG_UNSAT) {
    const uint64_t check_begin = cf_now_ns();
    if (check_budget_proof(ctx, budget, emit.proof_path, ctx->errbuf,
                           sizeof(ctx->errbuf)) != 0) {
      ctx->io_error = 1;
      free(emit.cnf_path);
      free(emit.proof_path);
      return 1;
    }
    emit.check_seconds =
        (double)(cf_now_ns() - check_begin) / 1000000000.0;
    emit.actually_checked = 1;
  }
  if (ctx->trace_prefix) {
    if (write_trace_files(budget, ctx->trace_prefix, ctx->errbuf,
                          sizeof(ctx->errbuf)) != 0) {
      ctx->io_error = 1;
      free(emit.cnf_path);
      free(emit.proof_path);
      return 1;
    }
  }
  print_search_budget_line(ctx, budget, seconds, &emit);
  free(emit.cnf_path);
  free(emit.proof_path);
  if (ctx->time_limit > 0.0 && budget->status == CS_AIG_UNSAT) {
    double growth = 1.0;
    double predicted;
    double elapsed;
    size_t m;
    if (ctx->unsat_count == ctx->unsat_cap) {
      const size_t cap = ctx->unsat_cap ? ctx->unsat_cap * 2 : 8;
      double *next =
          (double *)realloc(ctx->unsat_seconds, cap * sizeof(double));
      if (!next) {
        snprintf(ctx->errbuf, sizeof(ctx->errbuf), "out of memory");
        ctx->io_error = 1;
        return 1;
      }
      ctx->unsat_seconds = next;
      ctx->unsat_cap = cap;
    }
    ctx->unsat_seconds[ctx->unsat_count++] = seconds;
    m = ctx->unsat_count;
    if (m >= 2 && ctx->unsat_seconds[m - 2] >= 0.05) {
      const double ratio = ctx->unsat_seconds[m - 1] /
                           ctx->unsat_seconds[m - 2];
      growth = ratio > 1.0 ? ratio : 1.0;
    }
    predicted = ctx->unsat_seconds[m - 1] * growth;
    elapsed = (double)(cf_now_ns() - ctx->total_start_ns) / 1000000000.0;
    if (budget->budget < ctx->max_budget &&
        elapsed + predicted > ctx->time_limit) {
      const CsSymmetryScope scope =
          cs_synth_symmetry_scope(&ctx->opts->base, 0);
      fprintf(stdout,
              "{\"predicted_stop\":true,\"next_k\":%d,"
              "\"predicted_seconds\":%.8g,\"elapsed\":%.8g,\"time_limit\":%.8g",
              budget->budget + 1, predicted, elapsed, ctx->time_limit);
      append_trust_scope_json(CS_TRUST_UNKNOWN, &scope);
      fprintf(stdout, "}\n");
      fflush(stdout);
      ctx->predicted_stop = 1;
      return 1;
    }
  }
  return 0;
}

/* Whitespace token reader for --table-file (malloc'd; NULL at EOF). */
static char *read_token(FILE *in) {
  int ch;
  size_t len = 0, cap = 64;
  char *buf;
  do {
    ch = fgetc(in);
  } while (ch != EOF && isspace((unsigned char)ch));
  if (ch == EOF) return NULL;
  buf = (char *)malloc(cap);
  if (!buf) return NULL;
  while (ch != EOF && !isspace((unsigned char)ch)) {
    if (len + 2 > cap) {
      char *next;
      cap *= 2;
      next = (char *)realloc(buf, cap);
      if (!next) { free(buf); return NULL; }
      buf = next;
    }
    buf[len++] = (char)ch;
    ch = fgetc(in);
  }
  buf[len] = '\0';
  return buf;
}

/* ---- Phase 8 --multi-output sub-parser (run_multi_output) ---- */

/* Multi-mode integer parsing mirrors the C++ stoi/stoull messages
 * (parse_int / parse_hex_u64 in synthesis_cli.cpp): no conversion and
 * out-of-range are the std exceptions' own what() strings, trailing
 * garbage is the parser's "invalid ..." message. The std what()
 * strings differ by standard library (MSVC: "invalid stoi argument" /
 * "stoi argument out of range"; libstdc++: just "stoi" for both -
 * verified against both oracle builds), so they are selected per
 * platform. Returns 0 on success or 2 with the stderr line already
 * printed (fail2). */
static int parse_multi_int(const char *text, int *out) {
  char *end = NULL;
  long long value;
  char buf[1024];
  errno = 0;
  value = strtoll(text, &end, 10);
  if (end == text) {
#if defined(_WIN32)
    return fail2("invalid stoi argument");
#else
    return fail2("stoi");
#endif
  }
  if (errno == ERANGE || value < (long long)INT_MIN ||
      value > (long long)INT_MAX) {
#if defined(_WIN32)
    return fail2("stoi argument out of range");
#else
    return fail2("stoi");
#endif
  }
  if (end == NULL || *end != '\0') {
    snprintf(buf, sizeof(buf), "invalid integer: %s", text);
    return fail2(buf);
  }
  *out = (int)value;
  return 0;
}

static int parse_multi_hex(const char *text, uint64_t *out) {
  char *end = NULL;
  unsigned long long value;
  char buf[1024];
  errno = 0;
  value = strtoull(text, &end, 16);
  if (end == text) {
#if defined(_WIN32)
    return fail2("invalid stoull argument");
#else
    return fail2("stoull");
#endif
  }
  if (errno == ERANGE) {
#if defined(_WIN32)
    return fail2("stoull argument out of range");
#else
    return fail2("stoull");
#endif
  }
  if (end == NULL || *end != '\0') {
    snprintf(buf, sizeof(buf), "invalid hex integer: %s", text);
    return fail2(buf);
  }
  *out = (uint64_t)value;
  return 0;
}

static char *dup_range(const char *start, size_t len) {
  char *copy = (char *)malloc(len + 1);
  if (!copy) return NULL;
  memcpy(copy, start, len);
  copy[len] = '\0';
  return copy;
}

/* Pair-consuming sub-parser, transliterated from run_multi_output in
 * synthesis_cli.cpp: every token after --multi-output consumes the
 * next argv element as its value (so --help there is an option name,
 * never help text), and anything outside the multi flag set -
 * including proof flags - is "unsupported multi-output option: ...".
 * Any completed status (SAT / UNSAT_WITHIN_RANGE / UNKNOWN) exits 0;
 * the trust tier is search-conditional/unknown and no symmetry
 * fields are emitted, exactly as the C++ line. */
static int run_multi_output(int argc, char **argv) {
  int inputs = -1;
  int budget = -1;
  uint64_t conflict_limit = 0;
  int component_support_bound = 0;
  int quadratic_profile_bound = 0;
  int basis = CS_MULTI_FREE_COMPLEMENT;
  const char **target_strings = NULL;
  size_t target_len = 0, target_cap = 0;
  CsMultiTarget *targets = NULL;
  CsMultiResult result;
  char errbuf[1024];
  int i;
  uint64_t full;
  size_t t;
  int rc;

  for (i = 2; i < argc; ++i) {
    const char *arg = argv[i];
    const char *value;
    char buf[1024];
    if (++i == argc) {
      snprintf(buf, sizeof(buf), "missing value for %s", arg);
      free(target_strings);
      return fail2(buf);
    }
    value = argv[i];
    if (strcmp(arg, "--n") == 0) {
      int parsed;
      rc = parse_multi_int(value, &parsed);
      if (rc != 0) {
        free(target_strings);
        return rc;
      }
      inputs = parsed;
    } else if (strcmp(arg, "--max") == 0) {
      int parsed;
      rc = parse_multi_int(value, &parsed);
      if (rc != 0) {
        free(target_strings);
        return rc;
      }
      budget = parsed;
    } else if (strcmp(arg, "--target") == 0) {
      if (target_len == target_cap) {
        size_t cap = target_cap ? target_cap * 2 : 8;
        const char **next =
            (const char **)realloc(target_strings, cap * sizeof(char *));
        if (!next) {
          free(target_strings);
          return fail2("out of memory");
        }
        target_strings = next;
        target_cap = cap;
      }
      target_strings[target_len++] = value;
    } else if (strcmp(arg, "--conflict-limit") == 0 && value[0] != '\0' &&
               value[0] != '-') {
      uint64_t parsed;
      if (!parse_u64_strict(value, &parsed)) {
        snprintf(buf, sizeof(buf), "invalid nonnegative integer: %s", value);
        free(target_strings);
        return fail2(buf);
      }
      conflict_limit = parsed;
    } else if (strcmp(arg, "--component-support-bound") == 0 &&
               strcmp(value, "true") == 0) {
      component_support_bound = 1;
    } else if (strcmp(arg, "--quadratic-profile-bound") == 0 &&
               strcmp(value, "true") == 0) {
      quadratic_profile_bound = 1;
    } else if (strcmp(arg, "--basis") == 0 &&
               strcmp(value, "free-complement") == 0) {
      basis = CS_MULTI_FREE_COMPLEMENT;
    } else if (strcmp(arg, "--basis") == 0 &&
               strcmp(value, "counted-not") == 0) {
      basis = CS_MULTI_COUNTED_NOT;
    } else {
      snprintf(buf, sizeof(buf), "unsupported multi-output option: %s %s",
               arg, value);
      free(target_strings);
      return fail2(buf);
    }
  }
  if (inputs < 0 || inputs > 6) {
    free(target_strings);
    return fail2("--n must be between 0 and 6");
  }
  full = inputs == 6 ? UINT64_MAX : (((uint64_t)1 << (1 << inputs)) - 1);
  targets = (CsMultiTarget *)malloc(
      sizeof(CsMultiTarget) * (target_len ? target_len : 1));
  if (!targets) {
    free(target_strings);
    return fail2("out of memory");
  }
  for (t = 0; t < target_len; ++t) {
    const char *text = target_strings[t];
    const char *slash = strchr(text, '/');
    char *truth_text =
        dup_range(text, slash ? (size_t)(slash - text) : strlen(text));
    char *care_text = slash ? dup_range(slash + 1, strlen(slash + 1)) : NULL;
    uint64_t truth_value = 0, care_value = full;
    if (!truth_text || (slash && !care_text)) {
      free(truth_text);
      free(care_text);
      free(targets);
      free(target_strings);
      return fail2("out of memory");
    }
    rc = parse_multi_hex(truth_text, &truth_value);
    if (rc == 0 && slash) rc = parse_multi_hex(care_text, &care_value);
    free(truth_text);
    free(care_text);
    if (rc != 0) {
      free(targets);
      free(target_strings);
      return rc;
    }
    targets[t].truth = truth_value;
    targets[t].care = care_value;
  }
  free(target_strings);
  errbuf[0] = '\0';
  rc = cs_synthesize_multi(inputs, targets, target_len, basis, budget,
                           conflict_limit, component_support_bound,
                           quadratic_profile_bound, &result, errbuf,
                           sizeof(errbuf));
  if (rc != 0) {
    cs_multi_result_clear(&result);
    free(targets);
    return fail2(errbuf[0] ? errbuf : "out of memory");
  }
  /* status mapping + tier mirror C++: synth_minimum_trust_tier of the
   * mapped AigStatus with produce_proof=false, trust_archived=false.
   * CS_MULTI_* values match CS_AIG_* so the result passes through. */
  {
    const char *status_name =
        result.status == CS_MULTI_SAT
            ? "SAT"
            : (result.status == CS_MULTI_UNSAT ? "UNSAT_WITHIN_RANGE"
                                               : "UNKNOWN");
    const int tier =
        cs_search_minimum_trust_tier(result.status, 0, 0);
    printf("{\"final\":\"%s\",\"n\":%d,\"basis\":\"%s\","
           "\"lower_bound\":%d,\"initial_lower_bound\":%d,"
           "\"sat_calls\":%d,\"conflicts\":%llu,"
           "\"component_support_bound\":%s,"
           "\"quadratic_profile_bound\":%s,\"trust_tier\":\"%s\"",
           status_name, inputs,
           basis == CS_MULTI_COUNTED_NOT ? "counted-not"
                                         : "free-complement",
           result.lower_bound, result.initial_lower_bound, result.sat_calls,
           (unsigned long long)result.conflicts,
           component_support_bound ? "true" : "false",
           quadratic_profile_bound ? "true" : "false",
           cs_synth_trust_tier_name(tier));
    if (result.status == CS_MULTI_SAT) {
      size_t gi;
      printf(",\"steps\":%zu,\"gates\":[", result.witness.gate_count);
      for (gi = 0; gi < result.witness.gate_count; ++gi)
        printf("%s[%d,%d]", gi ? "," : "", result.witness.gates[gi].left,
               result.witness.gates[gi].right);
      printf("],\"outputs\":[");
      for (t = 0; t < target_len; ++t)
        printf("%s%d", t ? "," : "", result.witness.outputs[t]);
      printf("],\"targets\":[");
      for (t = 0; t < target_len; ++t)
        printf("%s[\"%llx\",\"%llx\"]", t ? "," : "",
               (unsigned long long)targets[t].truth,
               (unsigned long long)targets[t].care);
      printf("]");
    }
    printf("}\n");
  }
  cs_multi_result_clear(&result);
  free(targets);
  return 0;
}

int main(int argc, char **argv) {
  /* Multi-output is selected only when argv[1] is exactly
   * --multi-output (synthesis_cli.cpp main), nothing else. */
  if (argc > 1 && strcmp(argv[1], "--multi-output") == 0)
    return run_multi_output(argc, argv);
  int n = -1;
  int max_budget = -1;
  int have_tt = 0;
  int have_care = 0;
  uint64_t truth_bits = 0;
  uint64_t care_bits = 0;
  const char *table_file = NULL;
  int bound_only = 0;
  int construct_only = 0;
  const char *aiger_out = NULL;
  CsOptions options;
  int fanout_bound = 0;
  int i;
  uint8_t *truth = NULL, *care = NULL;
  int row_count;
  char errbuf[1024];
  /* Phase 7 search locals (assembled into CsSearchOptions post-parse). */
  int start_budget = -1;
  int opt_initial_rows = 4;
  uint64_t opt_seed = 0;
  int opt_cegar = 1;
  int opt_cegar_row_policy = CS_CEGAR_ROW_RANDOM;
  int opt_cegar_refinement = CS_CEGAR_REFINE_ALL;
  int opt_cegar_batch = 4;
  int opt_exactly_one = CS_EXACTLY_ONE_SEQUENTIAL;
  int opt_pairwise_threshold = 8;
  int opt_all_steps_used = 1;
  int opt_colex_fanins = 1;
  int opt_operator_order = 1;
  int opt_basic_no_reapplication = 1;
  int opt_basic_and_absorption = 1;
  int opt_basic_or_absorption = 1;
  int opt_truth_table_ops = -1;
  int opt_symmetry_limit = 64;
  int opt_preallocate = 1;
  const char *trace_cnf_prefix = NULL;
  int opt_initial_order = CS_INITIAL_ORDER_CREATION;
  int opt_initial_polarity = 1;
  int opt_reduce_policy = CF_RED_LBD;
  int opt_restart_policy = CF_RST_GEOMETRIC;
  uint64_t opt_reduce_interval = 2000;
  uint64_t opt_reduce_increment = 300;
  int opt_blocking = 1;
  int opt_minimization = 1;
  int opt_shrinking = 0;
  int opt_subsumption = 0;
  int opt_binary_simp = 0;
  int opt_synth_branching = 0;
  uint64_t opt_conflict_budget = 0;
  int opt_first_gate_bounds = 0;
  int opt_factored_mux = 0;
  int opt_prefix_colex = 0;
  int opt_elimination_max_slack = 2;
  int opt_max_reader_subset_size = 1;
  int opt_search_profile = CS_SEARCH_PROFILE_STANDARD;
  uint64_t opt_light_conflicts = 10000;
  int opt_clause_insertion_order = CS_CLAUSE_ORDER_ORIGINAL;
  int opt_reuse_cegar_rows = 0;
  int *opt_cegar_replay_rows = NULL;
  size_t opt_cegar_replay_count = 0;
  int opt_portfolio = 1;
  int opt_cube_workers = -1;
  int opt_cube_depth = 2;
  double opt_time_limit = 0.0;
  /* SYN-3 proof-mode locals (synthesis_cli.cpp parser variables). */
  const char *opt_proof_prefix = NULL;
  const char *opt_lrup_prefix = NULL;
  const char *opt_lrup_binary_prefix = NULL;
  int opt_produce_proof = 0;
  int opt_lrup_proof = 0;
  int opt_lrup_binary_proof = 0;
  int opt_cube_lrup = 0;
  int opt_check_proofs = 0;
  int opt_check_joined_drup = 0;
  int opt_proof_timing = 0;
  const char *effective_proof_prefix = NULL;
  /* SYN-12A math-certificate locals (synthesis_cli.cpp parser vars +
   * derived state). math_certificate_text is owned (generated or the
   * DB store's copy); report path is the DB file path when a DB is in
   * use, else the --math-certificate argv path. */
  const char *opt_math_certificate_path = NULL;
  const char *opt_math_certificate_db = NULL;
  int opt_certified_enum4 = 0;
  char *math_certificate_text = NULL;
  char *math_certificate_report_path = NULL;
  int math_certified_lower = 0;
  int math_reused = 0;
  int use_math_certificate = 0;
  double math_generation_seconds = 0.0;
  double math_verification_seconds = 0.0;

  cs_options_init(&options);

  for (i = 1; i < argc; ++i) {
    const char *arg = argv[i];
    const char *value;
#define TAKE_VALUE(name)                                                     \
  do {                                                                       \
    if (i + 1 >= argc) {                                                     \
      snprintf(errbuf, sizeof(errbuf), "missing value after %s", (name));    \
      return fail2(errbuf);                                                  \
    }                                                                        \
    value = argv[++i];                                                       \
  } while (0)
    if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
      print_usage(stderr);
      return 0;
    } else if (strcmp(arg, "--version") == 0) {
      printf("synsat_synth_c version 0.10.0\n");
      return 0;
    } else if (strcmp(arg, "--n") == 0) {
      int v;
      TAKE_VALUE("--n");
      if (!parse_int_strict(value, &v)) {
        snprintf(errbuf, sizeof(errbuf), "invalid integer: %s", value);
        return fail2(errbuf);
      }
      n = v;
    } else if (strcmp(arg, "--tt") == 0) {
      TAKE_VALUE("--tt");
      if (!parse_hex_u64(value, &truth_bits)) {
        snprintf(errbuf, sizeof(errbuf), "invalid hex integer: %s", value);
        return fail2(errbuf);
      }
      have_tt = 1;
    } else if (strcmp(arg, "--care") == 0) {
      TAKE_VALUE("--care");
      if (!parse_hex_u64(value, &care_bits)) {
        snprintf(errbuf, sizeof(errbuf), "invalid hex integer: %s", value);
        return fail2(errbuf);
      }
      have_care = 1;
    } else if (strcmp(arg, "--table-file") == 0) {
      TAKE_VALUE("--table-file");
      table_file = value;
      have_tt = 1;
    } else if (strcmp(arg, "--max") == 0) {
      int v;
      TAKE_VALUE("--max");
      if (!parse_int_strict(value, &v)) {
        snprintf(errbuf, sizeof(errbuf), "invalid integer: %s", value);
        return fail2(errbuf);
      }
      max_budget = v;
    } else if (strcmp(arg, "--bound-only") == 0) {
      bound_only = 1;
    } else if (strcmp(arg, "--construct-only") == 0) {
      construct_only = 1;
      options.constructive = 1;
      options.complexity_bounds = 1;
    } else if (strcmp(arg, "--trust-archived-bounds") == 0) {
      options.complexity_bounds = 1;
      options.trust_archived_bounds = 1;
    } else if (strcmp(arg, "--aiger-out") == 0) {
      TAKE_VALUE("--aiger-out");
      if (!*value) return fail2("--aiger-out needs an output path");
      aiger_out = value;
    } else if (strcmp(arg, "--witness-cache") == 0) {
      TAKE_VALUE("--witness-cache");
      options.witness_cache = value;
      options.complexity_bounds = 1;
    } else if (strcmp(arg, "--constructive") == 0) {
      options.constructive = 1;
      options.complexity_bounds = 1;
    } else if (strcmp(arg, "--recursive-constructive") == 0) {
      options.recursive_constructive = 1;
      options.constructive = 1;
      options.complexity_bounds = 1;
    } else if (strcmp(arg, "--constructive-attempts") == 0) {
      uint64_t v;
      TAKE_VALUE("--constructive-attempts");
      if (!parse_u64_strict(value, &v)) {
        snprintf(errbuf, sizeof(errbuf), "invalid nonnegative integer: %s", value);
        return fail2(errbuf);
      }
      options.constructive_attempts = v;
      if (!v) return fail2("constructive attempts must be positive");
    } else if (strcmp(arg, "--constructive-extra-gates") == 0) {
      int v;
      TAKE_VALUE("--constructive-extra-gates");
      if (!parse_int_strict(value, &v)) {
        snprintf(errbuf, sizeof(errbuf), "invalid integer: %s", value);
        return fail2(errbuf);
      }
      options.constructive_extra_gates = v;
      if (v < 0 || v > 3) return fail2("constructive extra gates must be 0..3");
    } else if (strcmp(arg, "--complexity-bounds") == 0) {
      options.complexity_bounds = 1;
    } else if (strcmp(arg, "--fanout-elimination-bound") == 0) {
      fanout_bound = 1;
      options.fanout_elimination_bound = 1;
    } else if (strcmp(arg, "--start") == 0) {
      int v;
      TAKE_VALUE("--start");
      if (!parse_int_strict(value, &v)) {
        snprintf(errbuf, sizeof(errbuf), "invalid integer: %s", value);
        return fail2(errbuf);
      }
      start_budget = v;
    } else if (strcmp(arg, "--initial-rows") == 0) {
      int v;
      TAKE_VALUE("--initial-rows");
      if (!parse_int_strict(value, &v)) {
        snprintf(errbuf, sizeof(errbuf), "invalid integer: %s", value);
        return fail2(errbuf);
      }
      opt_initial_rows = v;
    } else if (strcmp(arg, "--seed") == 0) {
      TAKE_VALUE("--seed");
      if (!parse_u64_strict(value, &opt_seed)) {
        snprintf(errbuf, sizeof(errbuf),
                 "invalid nonnegative integer: %s", value);
        return fail2(errbuf);
      }
    } else if (strcmp(arg, "--cegar-order") == 0) {
      TAKE_VALUE("--cegar-order");
      if (strcmp(value, "random") == 0)
        opt_cegar_row_policy = CS_CEGAR_ROW_RANDOM;
      else if (strcmp(value, "first") == 0)
        opt_cegar_row_policy = CS_CEGAR_ROW_FIRST;
      else if (strcmp(value, "diverse") == 0)
        opt_cegar_row_policy = CS_CEGAR_ROW_DIVERSE;
      else if (strcmp(value, "information-gain") == 0)
        opt_cegar_row_policy = CS_CEGAR_ROW_INFORMATION_GAIN;
      else {
        snprintf(errbuf, sizeof(errbuf), "unknown CEGAR row order: %s", value);
        return fail2(errbuf);
      }
    } else if (strcmp(arg, "--cegar-refine") == 0) {
      TAKE_VALUE("--cegar-refine");
      if (strcmp(value, "single") == 0)
        opt_cegar_refinement = CS_CEGAR_REFINE_SINGLE;
      else if (strcmp(value, "batch") == 0)
        opt_cegar_refinement = CS_CEGAR_REFINE_BATCH;
      else if (strcmp(value, "all") == 0)
        opt_cegar_refinement = CS_CEGAR_REFINE_ALL;
      else if (strcmp(value, "adaptive") == 0)
        opt_cegar_refinement = CS_CEGAR_REFINE_ADAPTIVE;
      else {
        snprintf(errbuf, sizeof(errbuf),
                 "unknown CEGAR refinement policy: %s", value);
        return fail2(errbuf);
      }
    } else if (strcmp(arg, "--cegar-batch") == 0) {
      int v;
      TAKE_VALUE("--cegar-batch");
      if (!parse_int_strict(value, &v)) {
        snprintf(errbuf, sizeof(errbuf), "invalid integer: %s", value);
        return fail2(errbuf);
      }
      opt_cegar_batch = v;
    } else if (strcmp(arg, "--no-cegar") == 0) {
      opt_cegar = 0;
    } else if (strcmp(arg, "--trace-cnf") == 0) {
      TAKE_VALUE("--trace-cnf");
      trace_cnf_prefix = value;
    } else if (strcmp(arg, "--preallocate-simulation-vars") == 0) {
      opt_preallocate = 1;
    } else if (strcmp(arg, "--dynamic-simulation-vars") == 0) {
      opt_preallocate = 0;
    } else if (strcmp(arg, "--cardinality") == 0) {
      TAKE_VALUE("--cardinality");
      if (strcmp(value, "sequential") == 0)
        opt_exactly_one = CS_EXACTLY_ONE_SEQUENTIAL;
      else if (strcmp(value, "pairwise") == 0)
        opt_exactly_one = CS_EXACTLY_ONE_PAIRWISE;
      else if (strcmp(value, "hybrid") == 0)
        opt_exactly_one = CS_EXACTLY_ONE_HYBRID;
      else if (strcmp(value, "native") == 0)
        return fail2("--cardinality native is not implemented in this "
                     "build: cfull has no native at-most-one constraint "
                     "(refusing rather than silently falling back to "
                     "pairwise)");
      else {
        snprintf(errbuf, sizeof(errbuf),
                 "unknown cardinality encoding: %s", value);
        return fail2(errbuf);
      }
    } else if (strcmp(arg, "--pairwise-threshold") == 0) {
      int v;
      TAKE_VALUE("--pairwise-threshold");
      if (!parse_int_strict(value, &v)) {
        snprintf(errbuf, sizeof(errbuf), "invalid integer: %s", value);
        return fail2(errbuf);
      }
      opt_pairwise_threshold = v;
    } else if (strcmp(arg, "--all-steps-used") == 0) {
      opt_all_steps_used = 1;
    } else if (strcmp(arg, "--no-all-steps-used") == 0) {
      opt_all_steps_used = 0;
    } else if (strcmp(arg, "--colex-fanins") == 0) {
      opt_colex_fanins = 1;
    } else if (strcmp(arg, "--no-colex-fanins") == 0) {
      opt_colex_fanins = 0;
      opt_prefix_colex = 0; /* C++: also clears --prefix-colex */
    } else if (strcmp(arg, "--operator-order") == 0) {
      TAKE_VALUE("--operator-order");
      if (strcmp(value, "native") == 0) {
        opt_operator_order = 1;
        options.operator_order_policy = 0;
      } else if (strcmp(value, "percy") == 0) {
        opt_operator_order = 1;
        options.operator_order_policy = 1;
      } else if (strcmp(value, "none") == 0) {
        opt_operator_order = 0;
      } else {
        snprintf(errbuf, sizeof(errbuf), "unknown operator order: %s", value);
        return fail2(errbuf);
      }
    } else if (strcmp(arg, "--no-operator-order") == 0) {
      opt_operator_order = 0;
    } else if (strcmp(arg, "--no-basic-noreapply") == 0) {
      opt_basic_no_reapplication = 0;
    } else if (strcmp(arg, "--no-basic-and-absorption") == 0) {
      opt_basic_and_absorption = 0;
    } else if (strcmp(arg, "--no-basic-or-absorption") == 0) {
      opt_basic_or_absorption = 0;
    } else if (strcmp(arg, "--truth-table-ops") == 0) {
      opt_truth_table_ops = 1;
    } else if (strcmp(arg, "--no-truth-table-ops") == 0) {
      opt_truth_table_ops = 0;
    } else if (strcmp(arg, "--monotone") == 0) {
      options.monotone = 1;
    } else if (strcmp(arg, "--first-gate-bounds") == 0) {
      opt_first_gate_bounds = 1;
    } else if (strcmp(arg, "--symvar") == 0) {
      options.symmetric_input_order = 1;
    } else if (strcmp(arg, "--no-symvar") == 0) {
      options.symmetric_input_order = 0;
    } else if (strcmp(arg, "--symgroup") == 0) {
      options.signed_symmetry_order = 1;
    } else if (strcmp(arg, "--no-symgroup") == 0) {
      options.signed_symmetry_order = 0;
    } else if (strcmp(arg, "--symmetry-limit") == 0) {
      int v;
      TAKE_VALUE("--symmetry-limit");
      if (!parse_int_strict(value, &v)) {
        snprintf(errbuf, sizeof(errbuf), "invalid integer: %s", value);
        return fail2(errbuf);
      }
      opt_symmetry_limit = v;
    } else if (strcmp(arg, "--conflict-budget") == 0) {
      TAKE_VALUE("--conflict-budget");
      if (!parse_u64_strict(value, &opt_conflict_budget)) {
        snprintf(errbuf, sizeof(errbuf),
                 "invalid nonnegative integer: %s", value);
        return fail2(errbuf);
      }
    } else if (strcmp(arg, "--time-limit") == 0) {
      double v;
      TAKE_VALUE("--time-limit");
      if (!parse_double_strict(value, &v)) {
        snprintf(errbuf, sizeof(errbuf), "invalid number: %s", value);
        return fail2(errbuf);
      }
      if (v < 0.0)
        return fail2("--time-limit needs a nonnegative number of seconds");
      opt_time_limit = v;
    } else if (strcmp(arg, "--initial-variable-order") == 0) {
      TAKE_VALUE("--initial-variable-order");
      if (strcmp(value, "creation") == 0)
        opt_initial_order = CS_INITIAL_ORDER_CREATION;
      else if (strcmp(value, "reverse") == 0)
        opt_initial_order = CS_INITIAL_ORDER_REVERSE;
      else if (strcmp(value, "role") == 0)
        opt_initial_order = CS_INITIAL_ORDER_ROLE;
      else {
        snprintf(errbuf, sizeof(errbuf),
                 "unknown initial variable order: %s", value);
        return fail2(errbuf);
      }
    } else if (strcmp(arg, "--initial-polarity") == 0) {
      TAKE_VALUE("--initial-polarity");
      if (strcmp(value, "positive") == 0)
        opt_initial_polarity = 1;
      else if (strcmp(value, "negative") == 0)
        opt_initial_polarity = 0;
      else {
        snprintf(errbuf, sizeof(errbuf), "unknown initial polarity: %s",
                 value);
        return fail2(errbuf);
      }
    } else if (strcmp(arg, "--reduce") == 0) {
      TAKE_VALUE("--reduce");
      if (strcmp(value, "lbd") == 0)
        opt_reduce_policy = CF_RED_LBD;
      else if (strcmp(value, "size") == 0)
        opt_reduce_policy = CF_RED_SIZE;
      else if (strcmp(value, "scope") == 0)
        opt_reduce_policy = CF_RED_SCOPE;
      else if (strcmp(value, "tiered-lbd") == 0)
        opt_reduce_policy = CF_RED_TIERED_LBD;
      else if (strcmp(value, "cadical") == 0)
        opt_reduce_policy = CF_RED_CADICAL;
      else if (strcmp(value, "kissat") == 0)
        opt_reduce_policy = CF_RED_KISSAT;
      else {
        snprintf(errbuf, sizeof(errbuf),
                 "unknown clause-reduction policy: %s", value);
        return fail2(errbuf);
      }
    } else if (strcmp(arg, "--reduce-interval") == 0) {
      TAKE_VALUE("--reduce-interval");
      if (!parse_u64_strict(value, &opt_reduce_interval)) {
        snprintf(errbuf, sizeof(errbuf),
                 "invalid nonnegative integer: %s", value);
        return fail2(errbuf);
      }
    } else if (strcmp(arg, "--reduce-increment") == 0) {
      TAKE_VALUE("--reduce-increment");
      if (!parse_u64_strict(value, &opt_reduce_increment)) {
        snprintf(errbuf, sizeof(errbuf),
                 "invalid nonnegative integer: %s", value);
        return fail2(errbuf);
      }
    } else if (strcmp(arg, "--restart") == 0) {
      TAKE_VALUE("--restart");
      if (strcmp(value, "geometric") == 0)
        opt_restart_policy = CF_RST_GEOMETRIC;
      else if (strcmp(value, "luby") == 0)
        opt_restart_policy = CF_RST_LUBY;
      else if (strcmp(value, "dynamic-lbd") == 0)
        opt_restart_policy = CF_RST_DYNAMIC_LBD;
      else {
        snprintf(errbuf, sizeof(errbuf), "unknown restart policy: %s", value);
        return fail2(errbuf);
      }
    } else if (strcmp(arg, "--blocking-literals") == 0) {
      opt_blocking = 1;
    } else if (strcmp(arg, "--no-blocking-literals") == 0) {
      opt_blocking = 0;
    } else if (strcmp(arg, "--shrink") == 0) {
      opt_shrinking = 1;
    } else if (strcmp(arg, "--no-shrink") == 0) {
      opt_shrinking = 0;
    } else if (strcmp(arg, "--no-clause-minimization") == 0) {
      opt_minimization = 0;
    } else if (strcmp(arg, "--clause-subsumption") == 0) {
      opt_subsumption = 1;
    } else if (strcmp(arg, "--binary-implication-simplification") == 0) {
      opt_binary_simp = 1;
    } else if (strcmp(arg, "--synthesis-branching") == 0) {
      opt_synth_branching = 1;
    } else if (strcmp(arg, "--search-profile") == 0) {
      TAKE_VALUE("--search-profile");
      if (strcmp(value, "standard") == 0) {
        opt_search_profile = CS_SEARCH_PROFILE_STANDARD;
      } else if (strcmp(value, "light") == 0) {
        opt_search_profile = CS_SEARCH_PROFILE_LIGHT;
      } else if (strcmp(value, "adaptive") == 0) {
        opt_search_profile = CS_SEARCH_PROFILE_ADAPTIVE;
      } else {
        snprintf(errbuf, sizeof(errbuf), "unknown search profile: %s", value);
        return fail2(errbuf);
      }
    } else if (strcmp(arg, "--portfolio") == 0) {
      int v;
      TAKE_VALUE("--portfolio");
      if (!parse_int_strict(value, &v)) {
        snprintf(errbuf, sizeof(errbuf), "invalid integer: %s", value);
        return fail2(errbuf);
      }
      if (v < 1) return fail2("--portfolio needs N >= 1");
      if (v > 1)
        return fail2("--portfolio with more than one worker is not "
                     "implemented in this build (parallel search is "
                     "Phase 11)");
      opt_portfolio = v;
    } else if (strcmp(arg, "--cubes") == 0) {
      int v;
      TAKE_VALUE("--cubes");
      if (!parse_int_strict(value, &v)) {
        snprintf(errbuf, sizeof(errbuf), "invalid integer: %s", value);
        return fail2(errbuf);
      }
      if (v < 0) return fail2("--cubes needs N >= 0 (0 = off)");
      /* Positive counts run the Phase 11 static cube split
       * (non-proof search only; the post-parse check below refuses
       * proof combinations with exit 2). */
      opt_cube_workers = v;
    } else if (strcmp(arg, "--proof-prefix") == 0) {
      TAKE_VALUE(arg);
      opt_proof_prefix = value;
      opt_produce_proof = 1;
    } else if (strcmp(arg, "--lrup-prefix") == 0) {
      TAKE_VALUE(arg);
      opt_lrup_prefix = value;
      if (!*value) return fail2("--lrup-prefix needs an output path");
      opt_produce_proof = 1;
      opt_lrup_proof = 1;
    } else if (strcmp(arg, "--lrup-binary-prefix") == 0) {
      TAKE_VALUE(arg);
      opt_lrup_binary_prefix = value;
      if (!*value) return fail2("--lrup-binary-prefix needs an output path");
      opt_produce_proof = 1;
      opt_lrup_proof = 1;
      opt_lrup_binary_proof = 1;
    } else if (strcmp(arg, "--cube-lrup") == 0) {
      /* Sets produce+LRUP+check like synthesis_cli.cpp. Without a
       * positive cube count the post-parse check below refuses with
       * the C++ message; with cubes > 0 the cube-LRUP package is
       * Phase 11b, so the cubes+proof refusal below refuses it too. */
      opt_cube_lrup = 1;
      opt_produce_proof = 1;
      opt_lrup_proof = 1;
      opt_check_proofs = 1;
    } else if (strcmp(arg, "--check-proofs") == 0) {
      opt_check_proofs = 1;
      opt_produce_proof = 1;
    } else if (strcmp(arg, "--check-joined-drup") == 0) {
      opt_check_joined_drup = 1;
      opt_check_proofs = 1;
      opt_produce_proof = 1;
    } else if (strcmp(arg, "--proof-timing") == 0) {
      opt_proof_timing = 1;
    } else if (strcmp(arg, "--math-certificate") == 0) {
      /* synthesis_cli.cpp:591-596: sets produce_proof + check_proofs. */
      TAKE_VALUE(arg);
      if (!*value)
        return fail2("--math-certificate needs an output path");
      opt_math_certificate_path = value;
      opt_produce_proof = 1;
      opt_check_proofs = 1;
    } else if (strcmp(arg, "--math-certificate-db") == 0) {
      TAKE_VALUE(arg);
      if (!*value) return fail2("--math-certificate-db needs a directory");
      opt_math_certificate_db = value;
      opt_produce_proof = 1;
      opt_check_proofs = 1;
    } else if (strcmp(arg, "--certified-enum4") == 0) {
      opt_certified_enum4 = 1;
    } else if (strcmp(arg, "--cofactor-reader-caps") == 0) {
      options.cofactor_reader_caps = 1;
    } else if (strcmp(arg, "--residual-frontier") == 0) {
      options.residual_frontier = 1;
    } else if (strcmp(arg, "--recursive-gate-elimination") == 0) {
      options.recursive_gate_elimination = 1;
      options.complexity_bounds = 1;
    } else if (strcmp(arg, "--elimination-max-slack") == 0) {
      int v;
      TAKE_VALUE(arg);
      if (!parse_int_strict(value, &v)) {
        snprintf(errbuf, sizeof(errbuf), "invalid integer: %s", value);
        return fail2(errbuf);
      }
      if (v < 0) return fail2("negative elimination slack");
      opt_elimination_max_slack = v;
    } else if (strcmp(arg, "--single-reader-constraints") == 0) {
      options.single_reader_constraints = 1;
    } else if (strcmp(arg, "--reader-subsets") == 0) {
      int v;
      TAKE_VALUE(arg);
      if (!parse_int_strict(value, &v)) {
        snprintf(errbuf, sizeof(errbuf), "invalid integer: %s", value);
        return fail2(errbuf);
      }
      opt_max_reader_subset_size = v;
    } else if (strcmp(arg, "--essential-input-coverage") == 0) {
      options.essential_input_coverage = 1;
    } else if (strcmp(arg, "--signed-paths") == 0) {
      options.signed_path_constraints = 1;
    } else if (strcmp(arg, "--factored-mux") == 0) {
      opt_factored_mux = 1;
    } else if (strcmp(arg, "--prune-output-canalization") == 0) {
      options.prune_output_canalization = 1;
    } else if (strcmp(arg, "--prefix-colex") == 0) {
      opt_prefix_colex = 1;
    } else if (strcmp(arg, "--full-noreapply") == 0) {
      options.full_no_reapplication = 1;
    } else if (strcmp(arg, "--signed-reconvergence-noreapply") == 0) {
      options.signed_reconvergence_no_reapplication = 1;
    } else if (strcmp(arg, "--reuse-cegar-rows") == 0) {
      opt_reuse_cegar_rows = 1;
    } else if (strcmp(arg, "--light-conflicts") == 0) {
      uint64_t v;
      TAKE_VALUE(arg);
      if (!parse_u64_strict(value, &v)) {
        snprintf(errbuf, sizeof(errbuf),
                 "invalid nonnegative integer: %s", value);
        return fail2(errbuf);
      }
      if (!v) return fail2("light conflicts must be positive");
      opt_light_conflicts = v;
    } else if (strcmp(arg, "--cegar-replay") == 0) {
      int *rows = NULL;
      size_t row_count_parsed = 0;
      TAKE_VALUE(arg);
      {
        const int parse_rc =
            parse_replay_list(value, &rows, &row_count_parsed);
        if (parse_rc != 0) return parse_rc;
      }
      /* A repeated --cegar-replay replaces the list, as in C++. */
      free(opt_cegar_replay_rows);
      opt_cegar_replay_rows = rows;
      opt_cegar_replay_count = row_count_parsed;
    } else if (strcmp(arg, "--clause-order") == 0) {
      TAKE_VALUE(arg);
      if (strcmp(value, "original") == 0) {
        opt_clause_insertion_order = CS_CLAUSE_ORDER_ORIGINAL;
      } else if (strcmp(value, "short-first") == 0) {
        opt_clause_insertion_order = CS_CLAUSE_ORDER_SHORT_FIRST;
      } else if (strcmp(value, "long-first") == 0) {
        opt_clause_insertion_order = CS_CLAUSE_ORDER_LONG_FIRST;
      } else if (strcmp(value, "lexicographic") == 0) {
        opt_clause_insertion_order = CS_CLAUSE_ORDER_LEXICOGRAPHIC;
      } else {
        snprintf(errbuf, sizeof(errbuf), "unknown clause order: %s", value);
        return fail2(errbuf);
      }
    } else if (strcmp(arg, "--cube-depth") == 0) {
      int v;
      TAKE_VALUE(arg);
      if (!parse_int_strict(value, &v)) {
        snprintf(errbuf, sizeof(errbuf), "invalid integer: %s", value);
        return fail2(errbuf);
      }
      if (v < 1) return fail2("--cube-depth needs d >= 1");
      opt_cube_depth = v;
    } else if (strcmp(arg, "--cube-share-size") == 0) {
      int v;
      TAKE_VALUE(arg);
      if (!parse_int_strict(value, &v)) {
        snprintf(errbuf, sizeof(errbuf), "invalid integer: %s", value);
        return fail2(errbuf);
      }
      if (v < 1) return fail2("--cube-share-size needs N >= 1");
      return refuse_not_implemented(arg, "parallel search is Phase 11");
    } else if (strcmp(arg, "--cube-split-levels") == 0) {
      int v;
      TAKE_VALUE(arg);
      if (!parse_int_strict(value, &v)) {
        snprintf(errbuf, sizeof(errbuf), "invalid integer: %s", value);
        return fail2(errbuf);
      }
      if (v < 1) return fail2("--cube-split-levels needs L >= 1");
      return refuse_not_implemented(arg, "parallel search is Phase 11");
    } else if (strcmp(arg, "--cube-split-factor") == 0 ||
               strcmp(arg, "--cube-split-min-seconds") == 0) {
      double v;
      TAKE_VALUE(arg);
      if (!parse_double_strict(value, &v)) {
        snprintf(errbuf, sizeof(errbuf), "invalid number: %s", value);
        return fail2(errbuf);
      }
      if (!(v >= 0.0)) {
        snprintf(errbuf, sizeof(errbuf), "%s needs F >= 0", arg);
        if (strcmp(arg, "--cube-split-min-seconds") == 0)
          snprintf(errbuf, sizeof(errbuf), "%s needs S >= 0", arg);
        return fail2(errbuf);
      }
      return refuse_not_implemented(arg, "parallel search is Phase 11");
    } else if (strcmp(arg, "--no-cube-reuse") == 0 ||
               strcmp(arg, "--no-cube-split") == 0 ||
               strcmp(arg, "--cube-hard-first") == 0 ||
               strcmp(arg, "--no-cube-hard-defaults") == 0 ||
               strcmp(arg, "--cube-core-skip") == 0 ||
               strcmp(arg, "--cube-share") == 0 ||
               strcmp(arg, "--cube-share-live") == 0 ||
               strcmp(arg, "--portfolio-diversify-restarts") == 0 ||
               strcmp(arg, "--fence-topology") == 0 ||
               strcmp(arg, "--filter-fences") == 0) {
      return refuse_not_implemented(arg, "parallel search is Phase 11");
    } else if (strcmp(arg, "--fence-workers") == 0) {
      int v;
      TAKE_VALUE(arg);
      if (!parse_int_strict(value, &v)) {
        snprintf(errbuf, sizeof(errbuf), "invalid integer: %s", value);
        return fail2(errbuf);
      }
      (void)v;
      return refuse_not_implemented(arg, "parallel search is Phase 11");
    } else if (strcmp(arg, "--auto") == 0) {
      return refuse_not_implemented(arg,
                                    "Levin auto mode is Phase 11/12");
    } else if (strcmp(arg, "--auto-conflicts") == 0) {
      uint64_t v;
      TAKE_VALUE(arg);
      if (!parse_u64_strict(value, &v)) {
        snprintf(errbuf, sizeof(errbuf),
                 "invalid nonnegative integer: %s", value);
        return fail2(errbuf);
      }
      (void)v;
      return refuse_not_implemented(arg,
                                    "Levin auto mode is Phase 11/12");
    } else if (strcmp(arg, "--inprocess") == 0) {
      return refuse_not_implemented(arg, "inprocessing is Phase 9");
    } else {
      snprintf(errbuf, sizeof(errbuf), "unknown option: %s", arg);
      return fail2(errbuf);
    }
#undef TAKE_VALUE
  }

  {
    const int max_inputs = table_file ? 16 : 6;
    if (n < 0 || n > max_inputs || !have_tt ||
        (!bound_only &&
         (max_budget < 0 || (!construct_only && start_budget < 0)))) {
      print_usage(stderr);
      return 2;
    }
  }
  if (table_file && (truth_bits != 0 || have_care))
    return fail2("--table-file replaces --tt and --care");

  row_count = 1 << n;
  truth = (uint8_t *)calloc((size_t)row_count, 1);
  care = (uint8_t *)calloc((size_t)row_count, 1);
  if (!truth || !care) {
    free(truth); free(care);
    return fail2("out of memory");
  }

  if (table_file) {
    FILE *in = cs_fopen(table_file, "r");
    if (!in) {
      snprintf(errbuf, sizeof(errbuf), "cannot open --table-file %s", table_file);
      free(truth); free(care);
      return fail2(errbuf);
    }
    for (;;) {
      char *row_text = read_token(in);
      char *value_text;
      char *end = NULL;
      long row;
      int value, rc = 0;
      if (!row_text) break;
      value_text = read_token(in);
      if (!value_text) {
        snprintf(errbuf, sizeof(errbuf),
                 "malformed --table-file %s: row %s has no value",
                 table_file, row_text);
        free(row_text);
        fclose(in);
        free(truth); free(care);
        return fail2(errbuf);
      }
      errno = 0;
      row = strtol(row_text, &end, 10);
      if (end == row_text || *end != '\0' || errno == ERANGE ||
          row < 0 || row >= row_count ||
          (strcmp(value_text, "0") != 0 && strcmp(value_text, "1") != 0)) {
        snprintf(errbuf, sizeof(errbuf), "bad --table-file line: %s", row_text);
        rc = 2;
      } else {
        value = value_text[0] - '0';
        if (care[row] && truth[row] != (uint8_t)value) {
          snprintf(errbuf, sizeof(errbuf),
                   "conflicting values in --table-file for row %s", row_text);
          rc = 2;
        } else {
          care[row] = 1;
          truth[row] = (uint8_t)value;
        }
      }
      free(row_text);
      free(value_text);
      if (rc != 0) {
        fclose(in);
        free(truth); free(care);
        return fail2(errbuf);
      }
    }
    fclose(in);
  } else {
    const uint64_t full_mask =
        row_count == 64 ? UINT64_MAX : (((uint64_t)1 << row_count) - 1);
    int row;
    if ((truth_bits & ~full_mask) != 0) {
      free(truth); free(care);
      return fail2("truth table has bits outside its 2^n rows");
    }
    if (!have_care) care_bits = full_mask;
    if ((care_bits & ~full_mask) != 0) {
      free(truth); free(care);
      return fail2("care mask has bits outside its 2^n rows");
    }
    for (row = 0; row < row_count; ++row) {
      truth[row] = (uint8_t)((truth_bits >> row) & 1u);
      care[row] = (uint8_t)((care_bits >> row) & 1u);
    }
  }

  if (options.trust_archived_bounds)
    fprintf(stderr, "WARNING: archived four-input bounds are conditional on "
                    "historical solver verdicts, not checked proofs.\n");

  /* Proof-mode cross-validation (synthesis_cli.cpp): DRUP vs LRUP,
   * ASCII vs binary LRUP, cube-LRUP needs a positive cube count,
   * joined-DRUP needs fixed DRUP cube splitting. The --auto and
   * --fence-topology arms are unreachable here (refused at parse) and
   * --portfolio > 1 likewise, so they need no branch. */
  if (opt_lrup_proof) {
    if (opt_lrup_prefix && opt_lrup_binary_prefix) {
      free(truth); free(care);
      return fail2("choose ASCII or binary LRUP output");
    }
    if (opt_proof_prefix && *opt_proof_prefix) {
      free(truth); free(care);
      return fail2("choose DRUP or LRUP output");
    }
    if (opt_cube_lrup && opt_cube_workers <= 0) {
      free(truth); free(care);
      return fail2("--cube-lrup requires --cubes with a positive worker "
                   "count");
    }
    effective_proof_prefix =
        opt_lrup_binary_prefix && *opt_lrup_binary_prefix
            ? opt_lrup_binary_prefix
            : (opt_lrup_prefix && *opt_lrup_prefix ? opt_lrup_prefix : NULL);
  } else if (opt_proof_prefix && *opt_proof_prefix) {
    effective_proof_prefix = opt_proof_prefix;
  }
  if (opt_check_joined_drup && (opt_lrup_proof || opt_cube_workers <= 0)) {
    free(truth); free(care);
    return fail2("--check-joined-drup requires fixed DRUP cube splitting");
  }
  /* Phase 11 synth slice: the explicit cube split is non-proof only.
   * opt_produce_proof covers proof prefixes, LRUP/binary, --cube-lrup,
   * --check-proofs/--check-joined-drup and the math-certificate flags
   * (all set it at parse, as in synthesis_cli.cpp). Refusing here -
   * before the math-certificate phase - keeps exit 2 with no output
   * files; the library repeats the refusal for API callers. */
  if (opt_cube_workers > 0 && opt_produce_proof) {
    free(truth); free(care);
    return fail2("--cubes with a positive worker count is not "
                 "implemented with proof output in this build (cube "
                 "proof packages are Phase 11b)");
  }

  /* Math-certificate phase (synthesis_cli.cpp:700-764, in C++ order):
   * the fence+proof check (705) is unreachable here (--fence-topology
   * is refused at parse), then choose-either / enum4 / construct-only
   * refusals, then DB get-or-generate or direct generate+check+write,
   * then the search prelude line. Both flags set produce_proof and
   * check_proofs at parse (591-603), so the certified floor is the only
   * floor that may skip proof budgets and every tier follows the C++
   * produce_proof rules below. A corrupt/poisoned DB entry is silently
   * regenerated by the store check-on-hit (no warning, as in C++). */
  use_math_certificate =
      opt_math_certificate_path != NULL || opt_math_certificate_db != NULL;
  if (opt_math_certificate_path && opt_math_certificate_db) {
    free(truth); free(care);
    return fail2("choose either --math-certificate or "
                 "--math-certificate-db");
  }
  if (opt_certified_enum4 && !use_math_certificate) {
    free(truth); free(care);
    return fail2("--certified-enum4 requires mathematical certificate "
                 "output");
  }
  if (!bound_only && construct_only && use_math_certificate) {
    free(truth); free(care);
    return fail2("--construct-only does not run certified minimum search");
  }
  if (use_math_certificate) {
    CfMathTarget math_target;
    if (cf_pack_math_target(n, truth, care, (size_t)row_count,
                            &math_target) != 0) {
      free(truth); free(care);
      return fail2("mathematical certificates need 0 to 6 inputs and "
                   "complete table dimensions");
    }
    if (opt_math_certificate_db) {
      CsStoredMathCertificate stored;
      char store_err[512];
      store_err[0] = '\0';
      if (cs_get_math_certificate(opt_math_certificate_db, n, truth, care,
                                  (size_t)row_count, opt_certified_enum4,
                                  &stored, store_err,
                                  sizeof(store_err)) != 0) {
        free(truth); free(care);
        return fail2(store_err[0] ? store_err
                                  : "cannot generate mathematical "
                                    "certificate");
      }
      /* Transfer the store's malloc-owned strings to the locals. */
      math_certificate_text = stored.text;
      math_certificate_report_path = stored.path;
      math_certified_lower = stored.lower;
      math_reused = stored.reused;
    } else {
      const uint64_t math_begin = cf_now_ns();
      CfMathBound math_bound;
      char math_check_err[256];
      FILE *math_out;
      size_t math_len;
      math_check_err[0] = '\0';
      math_certificate_text = cs_format_math_certificate(
          n, truth, care, (size_t)row_count, opt_certified_enum4);
      if (!math_certificate_text) {
        free(truth); free(care);
        return fail2("out of memory");
      }
      {
        const uint64_t verify_begin = cf_now_ns();
        if (cf_check_math_certificate_text(math_certificate_text,
                                           strlen(math_certificate_text),
                                           &math_target, &math_bound,
                                           math_check_err,
                                           sizeof(math_check_err)) != 0) {
          free(math_certificate_text);
          math_certificate_text = NULL;
          free(truth); free(care);
          return fail2(math_check_err[0] ? math_check_err
                                         : "invalid mathematical "
                                           "certificate");
        }
        math_certified_lower = math_bound.lower;
        if (opt_proof_timing) {
          math_generation_seconds =
              (double)(verify_begin - math_begin) / 1000000000.0;
          math_verification_seconds =
              (double)(cf_now_ns() - verify_begin) / 1000000000.0;
        }
      }
      math_out = cs_fopen(opt_math_certificate_path, "wb");
      if (!math_out) {
        snprintf(errbuf, sizeof(errbuf),
                 "cannot open mathematical certificate: %s",
                 opt_math_certificate_path);
        free(math_certificate_text);
        math_certificate_text = NULL;
        free(truth); free(care);
        return fail2(errbuf);
      }
      math_len = strlen(math_certificate_text);
      {
        int write_ok =
            math_len == 0 ||
            fwrite(math_certificate_text, 1, math_len, math_out) == math_len;
        if (fclose(math_out) != 0) write_ok = 0;
        if (!write_ok) {
          snprintf(errbuf, sizeof(errbuf),
                   "cannot finish mathematical certificate: %s",
                   opt_math_certificate_path);
          free(math_certificate_text);
          math_certificate_text = NULL;
          free(truth); free(care);
          return fail2(errbuf);
        }
      }
      math_certificate_report_path = (char *)opt_math_certificate_path;
    }
    if (!bound_only) {
      CsSymmetryScope math_scope;
      const int proved_through =
          max_budget < math_certified_lower - 1
              ? max_budget
              : math_certified_lower - 1;
      printf("{");
      print_math_certificate_report(opt_math_certificate_db != NULL,
                                    math_certificate_report_path, math_reused,
                                    opt_proof_timing,
                                    math_generation_seconds,
                                    math_verification_seconds);
      printf(",\"certified_math_lower_bound\":%d,\"proved_through\":%d",
             math_certified_lower, proved_through);
      math_scope.symmetric_input_order_applied = 0;
      math_scope.signed_symmetry_order_applied = 0;
      math_scope.options_proved_compatible =
          cs_symmetry_options_proved_compatible(&options);
      math_scope.topology_fence = 0;
      append_trust_scope_json(CS_TRUST_PROOF_BACKED, &math_scope);
      printf("}\n");
      fflush(stdout);
    }
  }

  if (bound_only) {
    const int lower =
        use_math_certificate
            ? math_certified_lower
            : cs_circuit_lower_bound(n, truth, care, (size_t)row_count,
                                     options.trust_archived_bounds,
                                     fanout_bound);
    if (lower < 0) {
      free(math_certificate_text);
      if (opt_math_certificate_db) free(math_certificate_report_path);
      free(truth); free(care);
      return fail2("invalid Boolean tables for complexity bound");
    }
    printf("{\"lower_bound\":%d", lower);
    if (use_math_certificate) {
      printf(",");
      print_math_certificate_report(opt_math_certificate_db != NULL,
                                    math_certificate_report_path, math_reused,
                                    opt_proof_timing,
                                    math_generation_seconds,
                                    math_verification_seconds);
    }
    printf(",\"archived_bounds_enabled\":%s",
           options.trust_archived_bounds ? "true" : "false");
    append_trust_json(
        cs_synth_bound_trust_tier(use_math_certificate,
                                  options.trust_archived_bounds),
        &options);
    printf("}\n");
    free(opt_cegar_replay_rows);
    free(math_certificate_text);
    if (opt_math_certificate_db) free(math_certificate_report_path);
    free(truth); free(care);
    return 0;
  }

  if (!bound_only && !construct_only) {
    /* Single-thread minimum search (Phase 7 non-proof subset). Budget
     * lines print from the callback during the search; the mathematical
     * bound and constructive lines follow, then the final line. */
    CsSearchOptions sopts;
    CsMinimumResult result;
    SearchCtx ctx;
    char search_err[1024];
    int rc;
    int exit_code = 0;
    CsSymmetryScope final_scope;
    int final_tier;
    cs_search_options_init(&sopts);
    sopts.base = options;
    sopts.cegar = opt_cegar;
    sopts.initial_rows = opt_initial_rows;
    sopts.seed = opt_seed;
    sopts.cegar_row_policy = opt_cegar_row_policy;
    sopts.cegar_refinement = opt_cegar_refinement;
    sopts.cegar_batch_size = opt_cegar_batch;
    sopts.exactly_one = opt_exactly_one;
    sopts.pairwise_threshold = opt_pairwise_threshold;
    sopts.all_steps_used = opt_all_steps_used;
    sopts.colex_fanins = opt_colex_fanins;
    sopts.operator_order = opt_operator_order;
    sopts.basic_no_reapplication = opt_basic_no_reapplication;
    sopts.basic_and_absorption = opt_basic_and_absorption;
    sopts.basic_or_absorption = opt_basic_or_absorption;
    sopts.truth_table_operators = opt_truth_table_ops;
    sopts.symmetry_limit = opt_symmetry_limit;
    sopts.preallocate_simulation_variables = opt_preallocate;
    sopts.trace_cegar_cnf = trace_cnf_prefix != NULL;
    sopts.initial_variable_order = opt_initial_order;
    sopts.initial_polarity_positive = opt_initial_polarity;
    sopts.reduce_policy = opt_reduce_policy;
    sopts.restart_policy = opt_restart_policy;
    sopts.reduce_interval = opt_reduce_interval;
    sopts.reduce_increment = opt_reduce_increment;
    sopts.blocking_literals = opt_blocking;
    sopts.clause_minimization = opt_minimization;
    sopts.clause_shrinking = opt_shrinking;
    sopts.clause_subsumption = opt_subsumption;
    sopts.binary_implication_simplification = opt_binary_simp;
    sopts.synthesis_branching = opt_synth_branching;
    sopts.conflict_budget = opt_conflict_budget;
    sopts.first_gate_bounds = opt_first_gate_bounds;
    sopts.factored_mux = opt_factored_mux;
    sopts.prefix_colex = opt_prefix_colex;
    sopts.elimination_max_slack = opt_elimination_max_slack;
    sopts.max_reader_subset_size = opt_max_reader_subset_size;
    sopts.search_profile = opt_search_profile;
    sopts.light_conflicts = opt_light_conflicts;
    sopts.clause_insertion_order = opt_clause_insertion_order;
    sopts.cegar_replay_rows = opt_cegar_replay_rows;
    sopts.cegar_replay_count = opt_cegar_replay_count;
    sopts.reuse_cegar_rows_across_budgets = opt_reuse_cegar_rows;
    sopts.portfolio_workers = opt_portfolio;
    sopts.cube_workers = opt_cube_workers;
    sopts.cube_depth = opt_cube_depth;
    sopts.produce_proof = opt_produce_proof;
    sopts.lrup_proof = opt_lrup_proof;
    sopts.lrup_binary_proof = opt_lrup_binary_proof;
    /* Stream single-solver refutations to the proof file from the
     * solver's retained steps (portfolio_workers <= 1 here). */
    sopts.lrup_retain_steps = opt_lrup_proof && opt_portfolio <= 1;
    sopts.proof_timing = opt_proof_timing;
    /* Borrowed: owned by this main() and freed on every exit below. */
    sopts.math_certificate = math_certificate_text;
    memset(&ctx, 0, sizeof(ctx));
    ctx.proof_prefix = effective_proof_prefix;
    ctx.check_proofs = opt_check_proofs;
    ctx.trace_prefix = trace_cnf_prefix;
    ctx.opts = &sopts;
    ctx.time_limit = opt_time_limit;
    ctx.max_budget = max_budget;
    ctx.total_start_ns = cf_now_ns();
    search_err[0] = '\0';
    rc = cs_minimum_aig(n, truth, care, (size_t)row_count, start_budget,
                        max_budget, &sopts, search_budget_callback, &ctx,
                        &result, search_err, sizeof(search_err));
    free(opt_cegar_replay_rows);
    opt_cegar_replay_rows = NULL;
    free(ctx.unsat_seconds);
    if (ctx.io_error) {
      cs_minimum_result_clear(&result);
      free(math_certificate_text);
      if (opt_math_certificate_db) free(math_certificate_report_path);
      free(truth);
      free(care);
      return fail2(ctx.errbuf[0] ? ctx.errbuf : "out of memory");
    }
    if (rc != 0) {
      free(math_certificate_text);
      if (opt_math_certificate_db) free(math_certificate_report_path);
      free(truth);
      free(care);
      return fail2(search_err[0] ? search_err : "synthesis search failed");
    }
    if (ctx.predicted_stop) {
      const CsSymmetryScope scope =
          cs_synth_symmetry_scope(&sopts.base, 0);
      printf("{\"final\":\"UNKNOWN\",\"reason\":\"predicted_time_limit\"");
      append_trust_scope_json(CS_TRUST_UNKNOWN, &scope);
      printf("}\n");
      cs_minimum_result_clear(&result);
      free(math_certificate_text);
      if (opt_math_certificate_db) free(math_certificate_report_path);
      free(truth);
      free(care);
      return 1;
    }
    if (sopts.base.complexity_bounds || sopts.base.trust_archived_bounds) {
      /* Proof mode reports the certified floor as first_budget (the
       * heuristic/archived floor must not skip proof budgets). */
      const int floor_budget = sopts.produce_proof
                                   ? result.certified_math_lower_bound
                                   : result.mathematical_lower_bound;
      int first_budget = 1;
      CsSymmetryScope scope;
      if (start_budget > first_budget) first_budget = start_budget;
      if (floor_budget > first_budget) first_budget = floor_budget;
      printf("{\"mathematical_lower_bound\":%d,\"archived_bounds_enabled\":%s,"
             "\"first_budget\":%d",
             result.mathematical_lower_bound,
             sopts.base.trust_archived_bounds ? "true" : "false",
             first_budget);
      scope.symmetric_input_order_applied = 0;
      scope.signed_symmetry_order_applied = 0;
      scope.options_proved_compatible =
          cs_symmetry_options_proved_compatible(&sopts.base);
      scope.topology_fence = 0;
      append_trust_scope_json(
          cs_synth_bound_trust_tier(0, sopts.base.trust_archived_bounds),
          &scope);
      printf("}\n");
    }
    if (sopts.base.constructive || sopts.base.witness_cache) {
      CsSymmetryScope scope;
      printf("{\"constructive_attempts\":%llu,\"constructive_seconds\":%.8g,"
             "\"constructive_upper_bound\":%d,\"constructive_method\":\"",
             (unsigned long long)result.constructive_attempts,
             result.constructive_seconds, result.constructive_upper_bound);
      json_escape(stdout, result.constructive_method);
      printf("\"");
      scope.symmetric_input_order_applied = 0;
      scope.signed_symmetry_order_applied = 0;
      scope.options_proved_compatible =
          cs_symmetry_options_proved_compatible(&sopts.base);
      scope.topology_fence = 0;
      append_trust_scope_json(CS_TRUST_SEARCH_CONDITIONAL, &scope);
      printf("}\n");
    }
    final_scope = cs_synth_symmetry_scope(&sopts.base, 0);
    if (!ctx.searched_any) {
      final_scope.symmetric_input_order_applied = 0;
      final_scope.signed_symmetry_order_applied = 0;
    }
    final_tier = cs_search_minimum_trust_tier(result.status,
                                              sopts.produce_proof,
                                              sopts.base.trust_archived_bounds);
    if (result.status == CS_AIG_SAT) {
      if (aiger_out) {
        char *text = NULL;
        int fmt_rc;
        if (result.output_is_constant)
          fmt_rc = cs_format_aiger_aag_constant(n, result.constant_value,
                                                &text);
        else
          fmt_rc = cs_format_aiger_aag(n, result.gates, result.gate_count,
                                       result.output_node,
                                       result.output_inverted, &text);
        if (fmt_rc != 0) {
          cs_minimum_result_clear(&result);
          free(math_certificate_text);
          if (opt_math_certificate_db) free(math_certificate_report_path);
          free(truth);
          free(care);
          return fail2(fmt_rc == 2 ? "out of memory"
                                   : "AAG export: malformed AIG gate");
        }
        {
          const int write_rc = cs_write_aiger_aag(aiger_out, text);
          free(text);
          if (write_rc != 0) {
            snprintf(errbuf, sizeof(errbuf), "cannot open AAG output: %s",
                     aiger_out);
            cs_minimum_result_clear(&result);
            free(math_certificate_text);
            if (opt_math_certificate_db) free(math_certificate_report_path);
            free(truth);
            free(care);
            return fail2(errbuf);
          }
        }
      }
      if (sopts.base.witness_cache && sopts.base.witness_cache[0]) {
        CsConstructiveResult witness;
        int arc;
        memset(&witness, 0, sizeof(witness));
        witness.found = 1;
        witness.output_node = result.output_node;
        witness.output_inverted = result.output_inverted;
        witness.output_is_constant = result.output_is_constant;
        witness.constant_value = result.constant_value;
        witness.gates = result.gates;
        witness.gate_count = result.gate_count;
        snprintf(witness.method, sizeof(witness.method), "%s",
                 result.witness_method);
        arc = cs_append_witness_cache(sopts.base.witness_cache, n, truth,
                                      care, (size_t)row_count, &witness, 1);
        if (arc != 0) {
          const char *msg = arc == -2 ? "witness cache: invalid witness"
                                      : "invalid Boolean tables for witness "
                                        "cache";
          if (arc == -3) {
            snprintf(errbuf, sizeof(errbuf), "cannot open witness cache: %s",
                     sopts.base.witness_cache);
            msg = errbuf;
          }
          cs_minimum_result_clear(&result);
          free(math_certificate_text);
          if (opt_math_certificate_db) free(math_certificate_report_path);
          free(truth);
          free(care);
          return fail2(msg);
        }
      }
      printf("{\"final\":\"SAT\",\"steps\":%d", result.steps);
      if (strcmp(result.witness_method, "sat") != 0) {
        printf(",\"method\":\"");
        json_escape(stdout, result.witness_method);
        printf("\"");
      }
      if (result.output_is_constant) {
        printf(",\"constant\":%d", result.constant_value);
      } else {
        printf(",\"out\":[%d,%d]", result.output_node,
               result.output_inverted ? 1 : 0);
      }
      printf(",\"gates\":[");
      {
        size_t gi;
        for (gi = 0; gi < result.gate_count; ++gi) {
          if (gi) printf(",");
          printf("[%d,%d,%d]", result.gates[gi].truth_table,
                 result.gates[gi].fanin0, result.gates[gi].fanin1);
        }
      }
      printf("]");
      if (aiger_out) {
        printf(",\"aiger_out\":\"");
        json_escape(stdout, aiger_out);
        printf("\"");
      }
      append_trust_scope_json(final_tier, &final_scope);
      printf("}\n");
      exit_code = 0;
    } else if (result.status == CS_AIG_UNSAT) {
      printf("{\"final\":\"UNSAT_WITHIN_RANGE\",\"start\":%d,\"max\":%d",
             start_budget, max_budget);
      append_trust_scope_json(final_tier, &final_scope);
      printf("}\n");
      exit_code = 0;
    } else {
      printf("{\"final\":\"UNKNOWN\"");
      append_trust_scope_json(final_tier, &final_scope);
      printf("}\n");
      exit_code = 1;
    }
    cs_minimum_result_clear(&result);
    free(math_certificate_text);
    if (opt_math_certificate_db) free(math_certificate_report_path);
    free(truth);
    free(care);
    return exit_code;
  }

  /* --construct-only */
  {
    free(opt_cegar_replay_rows);
    opt_cegar_replay_rows = NULL;
    if (effective_proof_prefix) {
      free(truth);
      free(care);
      return fail2("construct-only cannot generate fence or UNSAT proofs");
    }
    const int lower = cs_circuit_lower_bound(
        n, truth, care, (size_t)row_count, options.trust_archived_bounds, 0);
    CsConstructiveResult w;
    int rc;
    if (lower < 0) {
      free(truth); free(care);
      return fail2("invalid Boolean tables for complexity bound");
    }
    rc = cs_construct_aig(n, truth, care, (size_t)row_count, max_budget, lower,
                          &options, &w);
    if (rc < 0) {
      const char *msg = "constructive truth/care size mismatch";
      if (rc == -2) msg = "constructive tables must be Boolean";
      else if (rc == -3) msg = "invalid constructive search limits";
      else if (rc == -4) msg = "unsimplified unary gate";
      else if (rc == -5) msg = "non-AIG constructive gate";
      else if (rc == -6) msg = "out of memory";
      free(truth); free(care);
      return fail2(msg);
    }
    if (!w.found) {
      printf("{\"final\":\"NO_WITNESS\",\"attempts\":%llu",
             (unsigned long long)w.attempts);
      append_trust_json(CS_TRUST_UNKNOWN, &options);
      printf("}\n");
      cs_constructive_result_clear(&w);
      free(truth); free(care);
      return 1;
    }
    if (aiger_out) {
      char *text = NULL;
      int fmt_rc;
      if (w.output_is_constant)
        fmt_rc = cs_format_aiger_aag_constant(n, w.constant_value, &text);
      else
        fmt_rc = cs_format_aiger_aag(n, w.gates, w.gate_count, w.output_node,
                                     w.output_inverted, &text);
      if (fmt_rc != 0) {
        cs_constructive_result_clear(&w);
        free(truth); free(care);
        return fail2(fmt_rc == 2 ? "out of memory"
                                 : "AAG export: malformed AIG gate");
      }
      {
        const int write_rc = cs_write_aiger_aag(aiger_out, text);
        free(text);
        if (write_rc != 0) {
          snprintf(errbuf, sizeof(errbuf), "cannot open AAG output: %s", aiger_out);
          cs_constructive_result_clear(&w);
          free(truth); free(care);
          return fail2(errbuf);
        }
      }
    }
    printf("{\"final\":\"WITNESS\",\"steps\":%zu,\"lower_bound\":%d,"
           "\"attempts\":%llu,\"method\":\"",
           w.gate_count, lower, (unsigned long long)w.attempts);
    json_escape(stdout, w.method);
    printf("\"");
    if (w.output_is_constant) {
      printf(",\"constant\":%d", w.constant_value);
    } else {
      printf(",\"out\":[%d,%d]", w.output_node, w.output_inverted ? 1 : 0);
    }
    printf(",\"gates\":[");
    {
      size_t gi;
      for (gi = 0; gi < w.gate_count; ++gi) {
        if (gi) printf(",");
        printf("[%d,%d,%d]", w.gates[gi].truth_table, w.gates[gi].fanin0,
               w.gates[gi].fanin1);
      }
    }
    printf("]");
    if (aiger_out) {
      printf(",\"aiger_out\":\"");
      json_escape(stdout, aiger_out);
      printf("\"");
    }
    append_trust_json(
        cs_synth_bound_trust_tier(0, options.trust_archived_bounds), &options);
    printf("}\n");
    cs_constructive_result_clear(&w);
    free(truth); free(care);
    return 0;
  }
}
