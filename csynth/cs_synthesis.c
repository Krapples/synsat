/* cs_synthesis.c - single-thread single-output synthesis search (SYN-2A):
 * mechanical C port of the baseline (non-proof, non-parallel) parts of
 * synthesis/synthesis.cpp. See cs_synthesis.h for the consumed solver-API
 * subset and the explicit refusal list. Deliberate divergences from the
 * C++ tool in this slice, all verdict-preserving:
 *   - CEGAR shuffling is Fisher-Yates over cf_mt64 draws instead of
 *     std::shuffle over std::mt19937_64 (std::shuffle is
 *     implementation-defined; cf_mt64 reproduces the mt19937_64 draw
 *     sequence exactly, but the permutation differs -> row order and
 *     solver trajectory may differ when a shuffle path is taken);
 *   - --cubes auto (-1) runs the single-thread path; explicit
 *     --cubes > 0 runs the static cube split (Phase 11 synth slice,
 *     non-proof modes only, see the cube section below);
 *   - the SD0 decision census and SOB arms are implemented (Phase 12
 *     census slice): env knobs SYNSAT_DECISION_CENSUS /
 *     SYNSAT_CENSUS_EVAL_LIMIT / SYNSAT_CENSUS_EVAL_STRIDE /
 *     SYNSAT_SOB_ARM are applied per encoder exactly as in
 *     synthesis.cpp:440-466, and the SD0/GE JSON blocks are emitted by
 *     cs_main when the counters say the census/detector ran;
 *   - circuit-guided SAT assumptions (Astra B3): in the sequential
 *     exact-encoding path a simulated ESOP candidate is tried as
 *     temporary assumptions over the unaltered CNF, with exact
 *     unrestricted fallback on any conditional conflict (Level B:
 *     search stats and witness identity may differ when engaged;
 *     verdicts, optimal budget, CNF bytes and witness validity do
 *     not - see enc_guide_assumptions and cs_synthesis.h);
 *   - the math-certificate text supplied in CsSearchOptions is checked
 *     in cs_minimum_aig and its certified floor skips budgets (SYN-12A,
 *     synthesis.cpp:3682); --auto remains deferred at the CLI;
 *   - topology fences, portfolios, cubes and the remaining encoder
 *     zoo (Phase 8 batches 1, 2a and 2b are implemented) are refused at the
 *     CLI/library boundary (Phases 8/11). Single-solver
 *     proof modes (DRUP/LRUP text/binary, retained LRUP steps,
 *     --proof-timing) are implemented (SYN-3); cube proof packages are
 *     Phase 11.
 * Encoding identity (variable creation order, clause order/content) is
 * otherwise transliterated from SsvAigEncoding so the --no-cegar golden
 * configuration matches the C++ tool clause for clause. */
#if !defined(_WIN32)
#define _GNU_SOURCE 1 /* sched_getaffinity/CPU_COUNT for the cube worker
                         clamp, under -std=c17 strict */
#endif
#include "cs_synthesis.h"

#include "cs_bounds.h"
#include "cs_constructive.h"
#include "cs_math_store.h"

#include "cf_math.h" /* math-certificate check for cs_minimum_aig (SYN-12A) */
#include "cf_solver.h"
#include "cf_mt64.h"
#include "cf_options.h"
/* Retained LRUP log + step writers (SYN-3 retained-steps streaming). */
#include "cf_lrup.h"
#include "cf_lrup_binary.h"
#include "cf_lrup_log.h"
#include "cf_thread.h" /* Phase 11 cube-split worker threads */

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h> /* GetSystemInfo: cube worker hardware clamp */
#else
#include <sched.h> /* sched_getaffinity/CPU_COUNT (cube worker clamp) */
#include <unistd.h> /* sysconf(_SC_NPROCESSORS_ONLN) fallback */
#endif

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wpadded"
#endif

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

static int set_err(char *err, size_t err_cap, const char *msg) {
  if (err && err_cap > 0) snprintf(err, err_cap, "%s", msg);
  return -1;
}

static int set_err_oom(char *err, size_t err_cap) {
  return set_err(err, err_cap, "out of memory");
}

static int popcount_u32(uint32_t x) {
  int k = 0;
  while (x) { x &= x - 1; ++k; }
  return k;
}

static int ctz_u32(uint32_t x) {
  int k = 0;
  while ((x & 1u) == 0) { x >>= 1; ++k; }
  return k;
}

/* std::next_permutation for an int array. Returns 0 when wrapped. */
static int next_permutation_int(int *a, size_t n) {
  size_t pivot = n, k, swap_idx, lo, hi;
  int tmp;
  if (n < 2) return 0;
  for (k = n - 1; k > 0; --k) {
    if (a[k - 1] < a[k]) { pivot = k - 1; break; }
  }
  if (pivot == n) return 0;
  swap_idx = n - 1;
  while (swap_idx > pivot && a[swap_idx] <= a[pivot]) --swap_idx;
  tmp = a[pivot]; a[pivot] = a[swap_idx]; a[swap_idx] = tmp;
  for (lo = pivot + 1, hi = n - 1; lo < hi; ++lo, --hi) {
    tmp = a[lo]; a[lo] = a[hi]; a[hi] = tmp;
  }
  return 1;
}

static char *env_string_dup(const char *name) {
#if defined(_WIN32)
  char *value = NULL;
  size_t size = 0;
  if (_dupenv_s(&value, &size, name) != 0 || !value) return NULL;
  return value;
#else
  const char *value = getenv(name);
  if (!value) return NULL;
  {
    size_t len = strlen(value) + 1;
    char *copy = (char *)malloc(len);
    if (copy) memcpy(copy, value, len);
    return copy;
  }
#endif
}

static void copy_method(char *dst, size_t cap, const char *src) {
  if (!src) src = "";
  snprintf(dst, cap, "%s", src);
}

/* Dynamic int vector used by the encoder internals. */
typedef struct {
  int *data;
  size_t len;
  size_t cap;
} IntVec;

static int intvec_reserve(IntVec *v, size_t need) {
  size_t cap;
  int *next;
  if (need <= v->cap) return 0;
  cap = v->cap ? v->cap : 16;
  while (cap < need) cap *= 2;
  next = (int *)realloc(v->data, cap * sizeof(int));
  if (!next) return -2;
  v->data = next;
  v->cap = cap;
  return 0;
}

static int intvec_push(IntVec *v, int value) {
  int rc = intvec_reserve(v, v->len + 1);
  if (rc != 0) return rc;
  v->data[v->len++] = value;
  return 0;
}

static void intvec_free(IntVec *v) {
  free(v->data);
  v->data = NULL;
  v->len = v->cap = 0;
}

/* ------------------------------------------------------------------ */
/* options, status, trust tiers, result cleanup                        */
/* ------------------------------------------------------------------ */

void cs_search_options_init(CsSearchOptions *options) {
  memset(options, 0, sizeof(*options));
  cs_options_init(&options->base);
  options->cegar = 1;
  options->initial_rows = 4;
  options->seed = 0;
  options->cegar_row_policy = CS_CEGAR_ROW_RANDOM;
  options->cegar_refinement = CS_CEGAR_REFINE_ALL;
  options->cegar_batch_size = 4;
  options->cegar_replay_rows = NULL;
  options->cegar_replay_count = 0;
  options->reuse_cegar_rows_across_budgets = 0;
  options->exactly_one = CS_EXACTLY_ONE_SEQUENTIAL;
  options->pairwise_threshold = 8;
  options->all_steps_used = 1;
  options->colex_fanins = 1;
  options->operator_order = 1;
  options->basic_no_reapplication = 1;
  options->basic_and_absorption = 1;
  options->basic_or_absorption = 1;
  options->truth_table_operators = -1;
  options->symmetry_limit = 64;
  options->preallocate_simulation_variables = 1;
  options->trace_cegar_cnf = 0;
  options->initial_variable_order = CS_INITIAL_ORDER_CREATION;
  options->initial_polarity_positive = 1;
  options->reduce_policy = CF_RED_LBD;
  options->restart_policy = CF_RST_GEOMETRIC;
  options->reduce_interval = 2000;
  options->reduce_increment = 300;
  options->blocking_literals = 1;
  options->clause_minimization = 1;
  options->clause_shrinking = 0;
  options->clause_subsumption = 0;
  options->binary_implication_simplification = 0;
  options->synthesis_branching = 0;
  options->conflict_budget = 0;
  options->first_gate_bounds = 0;
  options->search_profile = CS_SEARCH_PROFILE_STANDARD;
  options->light_conflicts = 10000;
  options->portfolio_workers = 1;
  options->cube_workers = -1;
  options->cube_depth = 2;
  options->produce_proof = 0;
  options->lrup_proof = 0;
  options->lrup_binary_proof = 0;
  options->lrup_retain_steps = 0;
  options->proof_timing = 0;
  options->factored_mux = 0;
  options->prefix_colex = 0;
  options->clause_insertion_order = CS_CLAUSE_ORDER_ORIGINAL;
  options->elimination_max_slack = 2;
  options->max_reader_subset_size = 1;
  options->math_certificate = NULL;
}

const char *cs_aig_status_name(int status) {
  switch (status) {
    case CS_AIG_SAT: return "SAT";
    case CS_AIG_UNSAT: return "UNSAT";
    default: return "UNKNOWN";
  }
}

/* synth_budget_trust_tier: SAT is simulation-checked -> proof-backed;
 * UNSAT is proof-backed only when proof recording is on. */
int cs_search_budget_trust_tier(int status, int produce_proof) {
  if (status == CS_AIG_UNKNOWN) return CS_TRUST_UNKNOWN;
  if (status == CS_AIG_SAT) return CS_TRUST_PROOF_BACKED;
  return produce_proof ? CS_TRUST_PROOF_BACKED : CS_TRUST_SEARCH_CONDITIONAL;
}

/* synth_minimum_trust_tier: proof mode skips budgets only on the
 * certified floor, so an archived floor cannot downgrade it. */
int cs_search_minimum_trust_tier(int status, int produce_proof,
                                 int trust_archived_bounds) {
  if (status == CS_AIG_UNKNOWN) return CS_TRUST_UNKNOWN;
  if (trust_archived_bounds && !produce_proof)
    return CS_TRUST_BOUND_CONDITIONAL;
  if (produce_proof) return CS_TRUST_PROOF_BACKED;
  return CS_TRUST_SEARCH_CONDITIONAL;
}

void cs_budget_result_clear(CsBudgetResult *result) {
  size_t i;
  if (!result) return;
  free(result->gates);
  result->gates = NULL;
  result->gate_count = 0;
  for (i = 0; i < result->cnf_count; ++i) free(result->cnf[i].lits);
  free(result->cnf);
  result->cnf = NULL;
  result->cnf_count = 0;
  free(result->cegar_rows);
  result->cegar_rows = NULL;
  result->cegar_row_count = 0;
  free(result->counterexample_rows);
  result->counterexample_rows = NULL;
  result->counterexample_count = 0;
  free(result->cegar_clause_offsets);
  result->cegar_clause_offsets = NULL;
  free(result->cegar_round_variables);
  result->cegar_round_variables = NULL;
  free(result->drup);
  result->drup = NULL;
  result->drup_len = 0;
  free(result->lrup);
  result->lrup = NULL;
  result->lrup_len = 0;
  free(result->lrup_binary);
  result->lrup_binary = NULL;
  result->lrup_binary_len = 0;
  if (result->lrup_steps) {
    cf_lrup_log_free((CfLrupLog *)result->lrup_steps);
    free(result->lrup_steps);
    result->lrup_steps = NULL;
  }
}

/* Stream a retained refutation (write_lrup_steps/write_lrup_binary_steps
 * forms). The text form consumes the chunked log directly; the binary
 * form materializes the step array for cf_write_lrup_binary_steps
 * (per-budget only, freed before returning - the retained log itself is
 * the streamed carrier, exactly as the C++ CLI streams it). */
int cs_budget_lrup_write_text(const CsBudgetResult *result, FILE *out,
                              char *err, size_t err_cap) {
  if (!result || !out || !result->lrup_steps)
    return set_err(err, err_cap, "no retained LRUP steps in budget result");
  if (!cf_lrup_log_write_text(out, (uint64_t)result->cnf_count,
                              (const CfLrupLog *)result->lrup_steps, err,
                              err_cap))
    return -1;
  return 0;
}

int cs_budget_lrup_write_binary(const CsBudgetResult *result, FILE *out,
                                char *err, size_t err_cap) {
  const CfLrupLog *log;
  CfLrupLogIter iter;
  CfLrupStep *steps = NULL;
  size_t len = 0, cap = 0;
  int ok = 0;
  int materialized = 1;
  if (!result || !out || !result->lrup_steps)
    return set_err(err, err_cap, "no retained LRUP steps in budget result");
  log = (const CfLrupLog *)result->lrup_steps;
  cf_lrup_log_iter_init(&iter, log);
  for (;;) {
    CfLrupStep step;
    CfLrupStep copy;
    if (!cf_lrup_log_iter_next(&iter, &step)) break;
    if (len == cap) {
      size_t next_cap = cap ? cap * 2 : 1024;
      CfLrupStep *next =
          (CfLrupStep *)realloc(steps, next_cap * sizeof(CfLrupStep));
      if (!next) { materialized = 0; break; }
      steps = next;
      cap = next_cap;
    }
    memset(&copy, 0, sizeof(copy));
    if (step.deletion == 0) {
      if (step.n_literals > 0) {
        copy.literals = (const int32_t *)malloc(step.n_literals *
                                                sizeof(int32_t));
        if (!copy.literals) { materialized = 0; break; }
        memcpy((void *)copy.literals, step.literals,
               step.n_literals * sizeof(int32_t));
      }
      if (step.n_hints > 0) {
        copy.hints =
            (const int64_t *)malloc(step.n_hints * sizeof(int64_t));
        if (!copy.hints) {
          free((void *)copy.literals);
          materialized = 0;
          break;
        }
        memcpy((void *)copy.hints, step.hints,
               step.n_hints * sizeof(int64_t));
      }
      copy.n_literals = step.n_literals;
      copy.n_hints = step.n_hints;
    } else {
      copy.deletion = step.deletion;
    }
    steps[len++] = copy;
  }
  ok = materialized && !iter.error &&
       cf_write_lrup_binary_steps(out, (uint64_t)result->cnf_count, steps, len,
                                  err, err_cap);
  {
    size_t i;
    for (i = 0; i < len; ++i) {
      free((void *)steps[i].literals);
      free((void *)steps[i].hints);
    }
  }
  free(steps);
  {
    const int iter_error = iter.error;
    cf_lrup_log_iter_free(&iter);
    if (!ok && err && err_cap > 0 && err[0] == '\0')
      set_err(err, err_cap, iter_error ? "failed reading LRUP log"
                                       : "out of memory");
  }
  return ok ? 0 : -1;
}

void cs_minimum_result_clear(CsMinimumResult *result) {
  if (!result) return;
  free(result->gates);
  result->gates = NULL;
  result->gate_count = 0;
  free(result->budgets);
  result->budgets = NULL;
  result->budget_count = 0;
}

/* ------------------------------------------------------------------ */
/* gate evaluation (scalar transliteration of PackedAig semantics)     */
/* ------------------------------------------------------------------ */

static int gate_output_value(int truth_table, int a, int b) {
  return (truth_table >> (a | (b << 1))) & 1;
}

static int gates_well_formed(int n, const CsGate *gates, size_t count,
                             int output_node) {
  size_t i;
  if (n < 0 || n > 16) return 0;
  if (count > 0 && !gates) return 0;
  for (i = 0; i < count; ++i) {
    const int node = n + (int)i;
    if (gates[i].truth_table < 0 || gates[i].truth_table > 15 ||
        gates[i].fanin0 < 0 || gates[i].fanin1 < 0 ||
        gates[i].fanin0 >= node || gates[i].fanin1 >= node)
      return 0;
  }
  if (output_node < 0 || output_node >= n + (int)count) return 0;
  return 1;
}

/* Evaluate the circuit for one assignment row. Caller validated gates. */
static int evaluate_row(int n, const CsGate *gates, size_t count,
                        int output_node, int output_inverted, int *values,
                        unsigned row) {
  size_t i;
  int input;
  for (input = 0; input < n; ++input)
    values[input] = (int)((row >> input) & 1u);
  for (i = 0; i < count; ++i) {
    const int a = values[gates[i].fanin0];
    const int b = values[gates[i].fanin1];
    values[n + (int)i] = gate_output_value(gates[i].truth_table, a, b);
  }
  return values[output_node] ^ (output_inverted ? 1 : 0);
}

int cs_satisfies_aig(int n, const uint8_t *truth, const uint8_t *care,
                     size_t rows, const CsGate *gates, size_t gate_count,
                     int output_node, int output_inverted,
                     int output_is_constant, int constant_value) {
  size_t row;
  int *values = NULL;
  int result = 1;
  if (n < 0 || n > 16) return -1;
  if (!truth || !care || rows != (size_t)(1u << n)) return -1;
  for (row = 0; row < rows; ++row)
    if (truth[row] > 1 || care[row] > 1) return -1;
  if (output_is_constant) {
    if (constant_value != 0 && constant_value != 1) return -1;
    for (row = 0; row < rows; ++row)
      if (care[row] && truth[row] != (uint8_t)constant_value) return 0;
    return 1;
  }
  if (!gates_well_formed(n, gates, gate_count, output_node)) return -1;
  values = (int *)malloc(sizeof(int) * ((size_t)n + gate_count + 1));
  if (!values) return -1;
  for (row = 0; row < rows; ++row) {
    if (!care[row]) continue;
    if (evaluate_row(n, gates, gate_count, output_node, output_inverted,
                     values, (unsigned)row) != truth[row]) {
      result = 0;
      break;
    }
  }
  free(values);
  return result;
}

/* ------------------------------------------------------------------ */
/* validation (mirrors the C++ throw sites' messages)                  */
/* ------------------------------------------------------------------ */

static int validate_tables(int n, const uint8_t *truth, const uint8_t *care,
                           size_t rows, char *err, size_t err_cap) {
  size_t row;
  if (n < 0 || n > 16)
    return set_err(err, err_cap,
                   "the exact AIG frontend supports 0 <= n <= 16");
  if (!truth || !care || rows != (size_t)(1u << n))
    return set_err(err, err_cap,
                   "truth and care vectors must each have 2^n entries");
  for (row = 0; row < rows; ++row) {
    if (truth[row] > 1 || care[row] > 1)
      return set_err(err, err_cap, "truth and care entries must be Boolean");
  }
  return 0;
}

static int require_monotone_extension(int n, const uint8_t *truth,
                                      const uint8_t *care, size_t rows,
                                      char *err, size_t err_cap) {
  uint8_t *above = (uint8_t *)calloc(rows ? rows : 1, 1);
  size_t row;
  int bit;
  if (!above) return set_err_oom(err, err_cap);
  for (row = 0; row < rows; ++row)
    above[row] = (care[row] && truth[row]) ? 1 : 0;
  for (bit = 0; bit < n; ++bit)
    for (row = 0; row < rows; ++row)
      if ((row >> bit) & 1u) above[row] |= above[row ^ ((size_t)1 << bit)];
  for (row = 0; row < rows; ++row) {
    if (care[row] && !truth[row] && above[row]) {
      free(above);
      return set_err(err, err_cap,
                     "--monotone: the cared function has no monotone extension");
    }
  }
  free(above);
  return 0;
}

static int require_monotone_scope(const CsSearchOptions *options, char *err,
                                  size_t err_cap) {
  const CsOptions *b = &options->base;
  if (b->constructive || b->witness_cache ||
      options->truth_table_operators > 0 || b->signed_symmetry_order == 1 ||
      b->symmetric_input_order == 1 || b->prune_output_canalization ||
      b->cofactor_reader_caps || b->residual_frontier ||
      b->recursive_gate_elimination || b->single_reader_constraints ||
      b->essential_input_coverage || b->signed_path_constraints) {
    return set_err(err, err_cap,
                   "--monotone combines only with the default breaks: no "
                   "constructive witnesses, witness cache, truth-table "
                   "operators, symmetry orders or opt-in pruning rules");
  }
  return 0;
}

/* Proof option relations (SsvAigEncoding constructor +
 * solve_budget_internal throws). */
static int validate_proof_options(const CsSearchOptions *options, char *err,
                                  size_t err_cap) {
  if (options->lrup_binary_proof && !options->lrup_proof)
    return set_err(err, err_cap,
                   "binary LRUP output requires LRUP proof logging");
  if (options->lrup_proof && !options->produce_proof)
    return set_err(err, err_cap, "LRUP requires proof generation");
  if (options->lrup_binary_proof && options->portfolio_workers > 1)
    return set_err(err, err_cap,
                   "binary LRUP output requires a single solver worker");
  return 0;
}

/* require_certified_symmetry_scope: forced symvar/symgroup orders in
 * proof mode need the proved scope. Checked before the monotone scope
 * rules, mirroring the C++ minimum_aig entry order. */
static int require_certified_symmetry_scope(const CsSearchOptions *options,
                                            char *err, size_t err_cap) {
  const CsOptions *b = &options->base;
  if (!options->produce_proof) return 0;
  if ((b->symmetric_input_order == 1 || b->signed_symmetry_order == 1) &&
      !cs_symmetry_options_proved_compatible(b))
    return set_err(err, err_cap,
                   "proofs with --symvar/--symgroup need the symvar proof "
                   "scope: native operator order, no monotone basis and no "
                   "opt-in pruning rule outside that proof");
  return 0;
}

/* Zoo / parallel / profile refusals. cube_workers must already be
 * normalized (-1 auto -> 0) by the caller. The first_gate_bounds
 * precondition mirrors the C++ encoder throw. */
static int validate_search_options(const CsSearchOptions *options, int n,
                                   char *err, size_t err_cap) {
  const CsOptions *b = &options->base;
  int proof_rc = validate_proof_options(options, err, err_cap);
  if (proof_rc != 0) return proof_rc;
  if (options->exactly_one == CS_EXACTLY_ONE_NATIVE)
    return set_err(err, err_cap,
                   "--cardinality native is not implemented in this build: "
                   "cfull has no native at-most-one constraint (refusing "
                   "rather than silently falling back to pairwise)");
  if (options->exactly_one < 0 || options->exactly_one > 3)
    return set_err(err, err_cap, "unknown cardinality encoding");
  if (options->clause_insertion_order < 0 ||
      options->clause_insertion_order > CS_CLAUSE_ORDER_LEXICOGRAPHIC)
    return set_err(err, err_cap, "unknown clause order");
  if (options->search_profile < 0 ||
      options->search_profile > CS_SEARCH_PROFILE_ADAPTIVE)
    return set_err(err, err_cap, "unknown search profile");
  if (options->portfolio_workers < 1)
    return set_err(err, err_cap, "--portfolio needs N >= 1");
  if (options->portfolio_workers > 1)
    return set_err(err, err_cap,
                   "--portfolio with more than one worker is not "
                   "implemented in this build (parallel search is Phase 11)");
  if (options->cube_workers > 0) {
    /* Explicit cube split (Phase 11 synth slice): non-proof search
     * only. Cube proof packages (joined DRUP / cube-LRUP) are Phase
     * 11b; the CEGAR CNF trace cannot be recorded by a cube split
     * (upstream solve_budget_internal throw, synthesis.cpp:3479-3480).
     * --proof-timing alone is allowed: it only reports the merged
     * solver stats (proof_format_seconds stays 0). */
    if (options->produce_proof || options->lrup_proof ||
        options->lrup_binary_proof || options->lrup_retain_steps)
      return set_err(err, err_cap,
                     "--cubes with a positive worker count is not "
                     "implemented with proof output in this build (cube "
                     "proof packages are Phase 11b)");
    if (options->trace_cegar_cnf)
      return set_err(err, err_cap,
                     "the cube split does not record the CEGAR CNF trace");
  }
  /* Batch-1 zoo flags (cofactor_reader_caps, residual_frontier,
   * recursive_gate_elimination, single_reader_constraints,
   * essential_input_coverage, signed_path_constraints) and batch-2a
   * flags (prune_output_canalization, full_no_reapplication,
   * signed_reconvergence_no_reapplication, prefix_colex,
   * factored_mux) and batch-2b flags (clause_insertion_order,
   * dynamic simulation variables, cegar_replay_rows /
   * reuse_cegar_rows_across_budgets, light/adaptive profiles) are
   * implemented in the encoder; the remaining refusals above stay.
   * elimination_max_slack < 0 is refused at the
   * CLI parse (C++ "negative elimination slack"); the encoder only
   * reads values the CLI/library caller supplied. The full/signed
   * rules are minimum-search-only: cs_solve_aig_minimum_budget
   * rejects them with the C++ messages (synthesis.cpp:3659-3666). */
  if (options->cegar_row_policy < 0 || options->cegar_row_policy > 3)
    return set_err(err, err_cap, "unknown CEGAR row order");
  if (options->cegar_refinement < 0 || options->cegar_refinement > 3)
    return set_err(err, err_cap, "unknown CEGAR refinement policy");
  if (options->initial_variable_order < 0 ||
      options->initial_variable_order > 2)
    return set_err(err, err_cap, "unknown initial variable order");
  if (options->reduce_policy < 0 || options->reduce_policy > 5)
    return set_err(err, err_cap, "unknown clause-reduction policy");
  if (options->restart_policy < 0 || options->restart_policy > 2)
    return set_err(err, err_cap, "unknown restart policy");
  if (options->first_gate_bounds &&
      (n > 6 || !options->all_steps_used || options->produce_proof ||
       b->monotone))
    return set_err(err, err_cap,
                   "first-gate bounds require a live-gate free-complement "
                   "search with at most six inputs; portable proof export "
                   "for its selector exclusions is still unavailable");
  return 0;
}

static void normalize_options(CsSearchOptions *options) {
  if (options->cube_workers < 0) options->cube_workers = 0;
}

static int validate_spec_and_options(int n, const uint8_t *truth,
                                     const uint8_t *care, size_t rows,
                                     const CsSearchOptions *options,
                                     char *err, size_t err_cap) {
  int rc = validate_tables(n, truth, care, rows, err, err_cap);
  if (rc != 0) return rc;
  rc = require_certified_symmetry_scope(options, err, err_cap);
  if (rc != 0) return rc;
  if (options->base.monotone) {
    rc = require_monotone_extension(n, truth, care, rows, err, err_cap);
    if (rc != 0) return rc;
    rc = require_monotone_scope(options, err, err_cap);
    if (rc != 0) return rc;
  }
  return validate_search_options(options, n, err, err_cap);
}

/* Census/SOB env knobs (synthesis.cpp:440-466, read per encoder):
 * SYNSAT_DECISION_CENSUS (case-insensitive "1"/"on"/"true") enables the
 * decision census with SYNSAT_CENSUS_EVAL_LIMIT /
 * SYNSAT_CENSUS_EVAL_STRIDE parsed by std::stoull (prefix parse;
 * garbage or overflow is swallowed and the default kept);
 * SYNSAT_SOB_ARM is parsed by std::stoi (prefix parse; no digits or
 * overflow -> "SYNSAT_SOB_ARM must be an integer in [0,3]") and then
 * range-checked by set_sob_arm ("SOB arm must be in [0,3]"). Unset /
 * empty / disabled values leave the solver defaults (bit-identical). */
static int parse_env_stoi(const char *s, int *out) {
  char *end = NULL;
  long value;
  errno = 0;
  value = strtol(s, &end, 10);
  if (end == s || errno == ERANGE || value > INT_MAX || value < INT_MIN)
    return 0;
  *out = (int)value;
  return 1;
}

static int parse_env_stoull(const char *s, uint64_t *out) {
  char *end = NULL;
  unsigned long long value;
  errno = 0;
  value = strtoull(s, &end, 10);
  if (end == s || errno == ERANGE) return 0;
  *out = (uint64_t)value;
  return 1;
}

static int apply_census_sob_env(CfSolver *solver, char *err, size_t err_cap) {
  char *census = env_string_dup("SYNSAT_DECISION_CENSUS");
  char *sob;
  if (census) {
    char *p;
    for (p = census; *p; ++p)
      if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
    if (strcmp(census, "1") == 0 || strcmp(census, "on") == 0 ||
        strcmp(census, "true") == 0) {
      uint64_t eval_limit = UINT64_MAX;
      uint64_t eval_stride = 1;
      char *limit_env = env_string_dup("SYNSAT_CENSUS_EVAL_LIMIT");
      char *stride_env;
      uint64_t parsed;
      if (limit_env && *limit_env && parse_env_stoull(limit_env, &parsed))
        eval_limit = parsed;
      free(limit_env);
      stride_env = env_string_dup("SYNSAT_CENSUS_EVAL_STRIDE");
      if (stride_env && *stride_env && parse_env_stoull(stride_env, &parsed))
        eval_stride = parsed;
      free(stride_env);
      cf_set_decision_census(solver, true, eval_limit, eval_stride);
    }
    free(census);
  }
  sob = env_string_dup("SYNSAT_SOB_ARM");
  if (sob && *sob) {
    int arm = 0;
    if (!parse_env_stoi(sob, &arm)) {
      free(sob);
      return set_err(err, err_cap,
                     "SYNSAT_SOB_ARM must be an integer in [0,3]");
    }
    if (cf_set_sob_arm(solver, arm) != CF_OK) {
      free(sob);
      return set_err(err, err_cap, "SOB arm must be in [0,3]");
    }
  }
  free(sob);
  return 0;
}

/* ------------------------------------------------------------------ */
/* input symmetries (find_input_symmetries transliteration)            */
/* ------------------------------------------------------------------ */

typedef struct {
  int *map;
  uint32_t negate;
  size_t seq;
} InputSymmetry;

typedef struct {
  InputSymmetry *data;
  size_t len;
  size_t cap;
} SymList;

static int symlist_push(SymList *list, const int *map, int n, uint32_t negate) {
  InputSymmetry *sym;
  if (list->len == list->cap) {
    size_t cap = list->cap ? list->cap * 2 : 16;
    InputSymmetry *next =
        (InputSymmetry *)realloc(list->data, cap * sizeof(InputSymmetry));
    if (!next) return -2;
    list->data = next;
    list->cap = cap;
  }
  sym = &list->data[list->len];
  sym->map = (int *)malloc(sizeof(int) * (size_t)(n > 0 ? n : 1));
  if (!sym->map) return -2;
  memcpy(sym->map, map, sizeof(int) * (size_t)n);
  sym->negate = negate;
  sym->seq = list->len;
  list->len += 1;
  return 0;
}

static void symlist_free(SymList *list) {
  size_t i;
  for (i = 0; i < list->len; ++i) free(list->data[i].map);
  free(list->data);
  list->data = NULL;
  list->len = list->cap = 0;
}

static size_t apply_symmetry(const InputSymmetry *sym, unsigned row, int n) {
  size_t out = 0;
  int i;
  for (i = 0; i < n; ++i)
    out |= (size_t)(((row >> sym->map[i]) ^ (sym->negate >> i)) & 1u) << i;
  return out;
}

static int symmetry_support_size(const InputSymmetry *sym, int n) {
  int size = 0;
  int i;
  for (i = 0; i < n; ++i)
    if (sym->map[i] != i || ((sym->negate >> i) & 1u)) ++size;
  return size;
}

static int preserves_specification(const InputSymmetry *sym, int n,
                                   const uint8_t *truth, const uint8_t *care,
                                   const int *cared_rows, size_t cared_count) {
  size_t i;
  for (i = 0; i < cared_count; ++i) {
    const size_t image = apply_symmetry(sym, (unsigned)cared_rows[i], n);
    if (!care[image] || truth[image] != truth[cared_rows[i]]) return 0;
  }
  return 1;
}

/* Stable sort by support size: decorate with the original index through
 * a temporary (support, index, symmetry) array sorted by qsort. */
typedef struct {
  InputSymmetry sym;
  int support;
} SymDecorated;

static int cmp_sym_decorated(const void *a, const void *b) {
  const SymDecorated *x = (const SymDecorated *)a;
  const SymDecorated *y = (const SymDecorated *)b;
  if (x->support != y->support) return x->support < y->support ? -1 : 1;
  if (x->sym.seq != y->sym.seq) return x->sym.seq < y->sym.seq ? -1 : 1;
  return 0;
}

static int symlist_stable_sort_by_support(SymList *list, int n) {
  SymDecorated *dec;
  size_t i;
  if (list->len < 2) return 0;
  dec = (SymDecorated *)malloc(list->len * sizeof(SymDecorated));
  if (!dec) return -2;
  for (i = 0; i < list->len; ++i) {
    dec[i].sym = list->data[i];
    dec[i].support = symmetry_support_size(&list->data[i], n);
  }
  qsort(dec, list->len, sizeof(SymDecorated), cmp_sym_decorated);
  for (i = 0; i < list->len; ++i) list->data[i] = dec[i].sym;
  free(dec);
  return 0;
}

/* n > 6 unsigned-permutation backtracking search. */
typedef struct {
  int n;
  const uint8_t *truth;
  const uint8_t *care;
  const int *cared_rows;
  size_t cared_count;
  int *sig_count;
  int *sig_ones;
  IntVec *rows_with;
  int *map;
  int *inverse;
  uint64_t image_mask;
  size_t nodes;
  size_t node_cap;
  size_t collect_cap;
  SymList *out;
  int oom;
} SymSearch;

static int symsearch_rows_ok(const SymSearch *ctx, int value) {
  const IntVec *rows = &ctx->rows_with[value];
  size_t i;
  for (i = 0; i < rows->len; ++i) {
    const unsigned row = (unsigned)rows->data[i];
    size_t image = 0;
    uint32_t bits;
    if (((uint64_t)row & ~ctx->image_mask) != 0) continue;
    for (bits = (uint32_t)row; bits; bits &= bits - 1) {
      const int bit = ctz_u32(bits);
      image |= (size_t)1 << ctx->inverse[bit];
    }
    if (!ctx->care[image] || ctx->truth[image] != ctx->truth[row]) return 0;
  }
  return 1;
}

static void symsearch_extend(SymSearch *ctx, int i) {
  int value;
  if (ctx->oom) return;
  if (++ctx->nodes > ctx->node_cap || ctx->out->len >= ctx->collect_cap)
    return;
  if (i == ctx->n) {
    int identity = 1;
    int k;
    for (k = 0; k < ctx->n; ++k) identity = identity && ctx->map[k] == k;
    if (!identity) {
      InputSymmetry sym;
      sym.map = ctx->map;
      sym.negate = 0;
      sym.seq = 0;
      if (preserves_specification(&sym, ctx->n, ctx->truth, ctx->care,
                                  ctx->cared_rows, ctx->cared_count)) {
        if (symlist_push(ctx->out, ctx->map, ctx->n, 0) != 0) ctx->oom = 1;
      }
    }
    return;
  }
  for (value = 0; value < ctx->n; ++value) {
    if (((ctx->image_mask >> value) & 1u) != 0) continue;
    if (ctx->sig_count[value] != ctx->sig_count[i] ||
        ctx->sig_ones[value] != ctx->sig_ones[i])
      continue;
    ctx->map[i] = value;
    ctx->inverse[value] = i;
    ctx->image_mask |= ((uint64_t)1) << value;
    if (symsearch_rows_ok(ctx, value)) symsearch_extend(ctx, i + 1);
    ctx->image_mask &= ~(((uint64_t)1) << value);
    ctx->inverse[value] = -1;
    ctx->map[i] = -1;
  }
}

static int find_input_symmetries(int n, const uint8_t *truth,
                                 const uint8_t *care, size_t rows,
                                 size_t limit, SymList *out) {
  IntVec cared;
  size_t row;
  int rc = 0;
  memset(&cared, 0, sizeof(cared));
  memset(out, 0, sizeof(*out));
  for (row = 0; row < rows; ++row)
    if (care[row]) {
      rc = intvec_push(&cared, (int)row);
      if (rc != 0) { intvec_free(&cared); return rc; }
    }
  if (n <= 1 || cared.len == 0) { intvec_free(&cared); return 0; }
  if (n > 6 && cared.len > 4096) { intvec_free(&cared); return 0; }
  if (n <= 6) {
    int *map = (int *)malloc(sizeof(int) * (size_t)n);
    InputSymmetry sym;
    if (!map) { intvec_free(&cared); return -2; }
    sym.map = map;
    sym.negate = 0;
    sym.seq = 0;
    {
      int i;
      for (i = 0; i < n; ++i) map[i] = i;
    }
    while (next_permutation_int(map, (size_t)n)) {
      uint32_t negate;
      for (negate = 0; negate < (1u << n); ++negate) {
        sym.negate = negate;
        if (preserves_specification(&sym, n, truth, care, cared.data,
                                    cared.len)) {
          rc = symlist_push(out, map, n, negate);
          if (rc != 0) break;
        }
      }
      if (rc != 0) break;
    }
    free(map);
  } else {
    SymSearch ctx;
    int i;
    memset(&ctx, 0, sizeof(ctx));
    ctx.n = n;
    ctx.truth = truth;
    ctx.care = care;
    ctx.cared_rows = cared.data;
    ctx.cared_count = cared.len;
    ctx.sig_count = (int *)calloc((size_t)n, sizeof(int));
    ctx.sig_ones = (int *)calloc((size_t)n, sizeof(int));
    ctx.rows_with = (IntVec *)calloc((size_t)n, sizeof(IntVec));
    ctx.map = (int *)malloc(sizeof(int) * (size_t)n);
    ctx.inverse = (int *)malloc(sizeof(int) * (size_t)n);
    ctx.node_cap = 2000000;
    ctx.collect_cap = (limit > 1 ? limit : 1) * 8;
    ctx.out = out;
    if (!ctx.sig_count || !ctx.sig_ones || !ctx.rows_with || !ctx.map ||
        !ctx.inverse) {
      rc = -2;
    } else {
      size_t r;
      for (i = 0; i < n; ++i) { ctx.map[i] = -1; ctx.inverse[i] = -1; }
      for (r = 0; r < cared.len; ++r) {
        const unsigned crow = (unsigned)cared.data[r];
        for (i = 0; i < n; ++i) {
          if (((crow >> i) & 1u) != 0) {
            ctx.sig_count[i] += 1;
            ctx.sig_ones[i] += truth[crow];
            rc = intvec_push(&ctx.rows_with[i], (int)crow);
            if (rc != 0) break;
          }
        }
        if (rc != 0) break;
      }
      if (rc == 0) symsearch_extend(&ctx, 0);
      if (ctx.oom) rc = -2;
    }
    if (ctx.rows_with) {
      for (i = 0; i < n; ++i) intvec_free(&ctx.rows_with[i]);
      free(ctx.rows_with);
    }
    free(ctx.sig_count);
    free(ctx.sig_ones);
    free(ctx.map);
    free(ctx.inverse);
  }
  intvec_free(&cared);
  if (rc != 0) { symlist_free(out); return rc; }
  rc = symlist_stable_sort_by_support(out, n);
  if (rc != 0) { symlist_free(out); return rc; }
  if (out->len > limit) {
    size_t i;
    for (i = limit; i < out->len; ++i) free(out->data[i].map);
    out->len = limit;
  }
  return 0;
}

/* ------------------------------------------------------------------ */
/* encoder                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
  int first;
  int second;
  int variable;
  int rank;
} PairSelector;

typedef struct {
  PairSelector *data;
  size_t len;
  size_t cap;
} PairVec;

static int pairvec_push(PairVec *v, PairSelector pair) {
  if (v->len == v->cap) {
    size_t cap = v->cap ? v->cap * 2 : 16;
    PairSelector *next =
        (PairSelector *)realloc(v->data, cap * sizeof(PairSelector));
    if (!next) return -2;
    v->data = next;
    v->cap = cap;
  }
  v->data[v->len++] = pair;
  return 0;
}

/* One buffered clause for non-original clause-insertion orders
 * (synthesis.cpp pending_clauses_): flushed (stably reordered) at the
 * end of construction and after every added row (finish_row). */
typedef struct {
  int32_t *lits;
  size_t count;
} PendingClause;

typedef struct {
  int n;
  int budget;
  const uint8_t *truth;
  const uint8_t *care;
  size_t rows;
  const CsSearchOptions *opts;
  int truth_table_ops;
  CfSolver *solver;
  CfMt64 rng;
  int next_variable;
  int inverter;
  int fixed_output_phase;
  int cegar_iterations;
  PairVec *pairs; /* [budget] */
  int *ops;       /* [budget * 4] */
  int *eligible;
  size_t eligible_count;
  uint8_t *row_active;
  int *row_first_variable;
  IntVec row_order;
  IntVec counterexample_rows;
  IntVec clause_offsets; /* size_t values stored as int (counts fit int) */
  IntVec round_variables;
  CsStoredClause *cnf;
  size_t cnf_count;
  size_t cnf_cap;
  PendingClause *pending;
  size_t pending_count;
  size_t pending_cap;
  IntVec replay_rows;
  size_t replay_position;
  uint8_t *replay_selected;
  size_t clause_count;
  int keep_clauses;
  int base_clause_count;
  int base_variable_count;
  int first_gate_excluded;
  double first_gate_seconds;
  uint8_t *nearest;
  uint8_t *row_features;
  size_t feature_count;
  int features_built;
  int *row_values;
  int *row_arguments; /* [budget * 2] factored-mux gate arguments */
  int *prev_pair_prefix;
  size_t prev_pair_prefix_len;
  /* Cube-split assumptions for the current cube run (borrowed array
   * owned by the cube worker; NULL/0 = uncubed solve, the sequential
   * path). Set by solve_budget_cubes before each enc_run. */
  int *cube_assumptions;
  size_t cube_assumption_count;
  char errmsg[512];
} Enc;

static int enc_fail(Enc *e, int rc, const char *msg) {
  if (rc == 0) rc = -1;
  if (msg && e->errmsg[0] == '\0') snprintf(e->errmsg, sizeof(e->errmsg),
                                            "%s", msg);
  return rc;
}

static int enc_new_variable(Enc *e, int role, int gate, int row) {
  int variable = ++e->next_variable;
  if (variable <= 0) {
    enc_fail(e, -2, "structural variables exceed SAT variable range");
    return -1;
  }
  if (cf_set_variable_scope(e->solver, variable, role, gate, row) != CF_OK) {
    enc_fail(e, -2, "out of memory");
    return -1;
  }
  return variable;
}

/* Pending-clause order comparison (synthesis.cpp:1043-1065): short/long
 * first compare only clause length; lexicographic compares the literal
 * vectors elementwise (shorter shared prefix first). Ties keep the
 * original (stable) order via the merge sort below. */
static int enc_pending_cmp(const PendingClause *a, const PendingClause *b,
                           int order) {
  size_t i, common;
  if (order == CS_CLAUSE_ORDER_SHORT_FIRST) {
    if (a->count != b->count) return a->count < b->count ? -1 : 1;
    return 0;
  }
  if (order == CS_CLAUSE_ORDER_LONG_FIRST) {
    if (a->count != b->count) return a->count > b->count ? -1 : 1;
    return 0;
  }
  common = a->count < b->count ? a->count : b->count;
  for (i = 0; i < common; ++i) {
    if (a->lits[i] != b->lits[i])
      return a->lits[i] < b->lits[i] ? -1 : 1;
  }
  if (a->count != b->count) return a->count < b->count ? -1 : 1;
  return 0;
}

static int enc_pending_store(Enc *e, const int *lits, size_t count) {
  int32_t *copy;
  if (e->pending_count == e->pending_cap) {
    size_t cap = e->pending_cap ? e->pending_cap * 2 : 4096;
    PendingClause *next =
        (PendingClause *)realloc(e->pending, cap * sizeof(PendingClause));
    if (!next) return enc_fail(e, -2, "out of memory");
    e->pending = next;
    e->pending_cap = cap;
  }
  copy = (int32_t *)malloc(sizeof(int32_t) * (count ? count : 1));
  if (!copy) return enc_fail(e, -2, "out of memory");
  if (count) memcpy(copy, lits, count * sizeof(int));
  e->pending[e->pending_count].lits = copy;
  e->pending[e->pending_count].count = count;
  e->pending_count += 1;
  return 0;
}

/* flush_clauses transliteration: stably reorder the pending batch,
 * then hand each clause to the solver (and the retained CNF, in the
 * same order) exactly as the original-order path would. */
static int enc_flush_clauses(Enc *e) {
  const int order = e->opts->clause_insertion_order;
  size_t i, width;
  PendingClause *tmp;
  if (order == CS_CLAUSE_ORDER_ORIGINAL || e->pending_count == 0) return 0;
  tmp = (PendingClause *)malloc(sizeof(PendingClause) * e->pending_count);
  if (!tmp) return enc_fail(e, -2, "out of memory");
  for (width = 1; width < e->pending_count; width *= 2) {
    size_t lo;
    for (lo = 0; lo < e->pending_count; lo += 2 * width) {
      size_t mid = lo + width < e->pending_count ? lo + width
                                                  : e->pending_count;
      size_t hi = lo + 2 * width < e->pending_count ? lo + 2 * width
                                                     : e->pending_count;
      size_t a = lo, b = mid, k = lo;
      while (a < mid && b < hi) {
        if (enc_pending_cmp(&e->pending[a], &e->pending[b], order) <= 0)
          tmp[k++] = e->pending[a++];
        else
          tmp[k++] = e->pending[b++];
      }
      while (a < mid) tmp[k++] = e->pending[a++];
      while (b < hi) tmp[k++] = e->pending[b++];
    }
    memcpy(e->pending, tmp, sizeof(PendingClause) * e->pending_count);
    if (width > (size_t)-1 / 2) break;
  }
  free(tmp);
  for (i = 0; i < e->pending_count; ++i) {
    int32_t *lits = e->pending[i].lits;
    const size_t count = e->pending[i].count;
    const int ret = cf_add_clause(e->solver, lits, (int)count);
    e->pending[i].lits = NULL;
    if (ret == -2) {
      free(lits);
      return enc_fail(e, -2, "out of memory");
    }
    if (ret == -1) {
      free(lits);
      return enc_fail(e, -1, "invalid literal in generated clause");
    }
    e->clause_count += 1;
    if (e->keep_clauses) {
      if (e->cnf_count == e->cnf_cap) {
        size_t cap = e->cnf_cap ? e->cnf_cap * 2 : 4096;
        CsStoredClause *next = (CsStoredClause *)realloc(
            e->cnf, cap * sizeof(CsStoredClause));
        if (!next) {
          free(lits);
          return enc_fail(e, -2, "out of memory");
        }
        e->cnf = next;
        e->cnf_cap = cap;
      }
      e->cnf[e->cnf_count].lits = lits;
      e->cnf[e->cnf_count].count = count;
      e->cnf_count += 1;
    } else {
      free(lits);
    }
  }
  e->pending_count = 0;
  return 0;
}

static int enc_clause(Enc *e, const int *lits, size_t count) {
  int ret;
  if (e->opts->clause_insertion_order != CS_CLAUSE_ORDER_ORIGINAL)
    return enc_pending_store(e, lits, count);
  if (e->keep_clauses) {
    if (e->cnf_count == e->cnf_cap) {
      size_t cap = e->cnf_cap ? e->cnf_cap * 2 : 4096;
      CsStoredClause *next = (CsStoredClause *)realloc(
          e->cnf, cap * sizeof(CsStoredClause));
      if (!next) return enc_fail(e, -2, "out of memory");
      e->cnf = next;
      e->cnf_cap = cap;
    }
    e->cnf[e->cnf_count].lits =
        (int32_t *)malloc(sizeof(int32_t) * (count ? count : 1));
    if (!e->cnf[e->cnf_count].lits)
      return enc_fail(e, -2, "out of memory");
    if (count) memcpy(e->cnf[e->cnf_count].lits, lits,
                      count * sizeof(int));
    e->cnf[e->cnf_count].count = count;
    e->cnf_count += 1;
  }
  ret = cf_add_clause(e->solver, lits, count);
  if (ret == -2) return enc_fail(e, -2, "out of memory");
  if (ret == -1)
    return enc_fail(e, -1, "invalid literal in generated clause");
  e->clause_count += 1;
  return 0;
}

static int enc_clause1(Enc *e, int a) {
  int lit[1];
  lit[0] = a;
  return enc_clause(e, lit, 1);
}

static int enc_clause2(Enc *e, int a, int b) {
  int lit[2];
  lit[0] = a;
  lit[1] = b;
  return enc_clause(e, lit, 2);
}

static int enc_clause3(Enc *e, int a, int b, int c) {
  int lit[3];
  lit[0] = a;
  lit[1] = b;
  lit[2] = c;
  return enc_clause(e, lit, 3);
}

static int enc_clause4(Enc *e, int a, int b, int c, int d) {
  int lit[4];
  lit[0] = a;
  lit[1] = b;
  lit[2] = c;
  lit[3] = d;
  return enc_clause(e, lit, 4);
}

static int enc_clause6(Enc *e, int a, int b, int c, int d, int f, int g) {
  int lit[6];
  lit[0] = a;
  lit[1] = b;
  lit[2] = c;
  lit[3] = d;
  lit[4] = f;
  lit[5] = g;
  return enc_clause(e, lit, 6);
}

/* add_exactly_one transliteration (Sequential/Pairwise/Hybrid only;
 * Native is refused upstream). require_prefix is the C++ prefix-colex
 * path: it forces the sequential branch (native/pairwise are skipped)
 * and returns the sequential prefix variables (count-1 of them) in
 * *prefix_out / *prefix_len_out for the caller to chain across gates;
 * in every other branch the prefix is empty. The caller owns the
 * returned prefix array. */
static int enc_add_exactly_one(Enc *e, const int *variables, size_t count,
                               int gate, int require_prefix,
                               int **prefix_out, size_t *prefix_len_out) {
  int rc;
  size_t i, j;
  int pairwise;
  *prefix_out = NULL;
  if (prefix_len_out) *prefix_len_out = 0;
  rc = enc_clause(e, variables, count);
  if (rc != 0) return rc;
  if (count <= 1) return 0;
  pairwise = !require_prefix &&
             (e->opts->exactly_one == CS_EXACTLY_ONE_PAIRWISE ||
              (e->opts->exactly_one == CS_EXACTLY_ONE_HYBRID &&
               count <= (size_t)(e->opts->pairwise_threshold > 2
                                     ? e->opts->pairwise_threshold
                                     : 2)));
  if (pairwise) {
    for (i = 0; i < count; ++i)
      for (j = i + 1; j < count; ++j) {
        rc = enc_clause2(e, -variables[i], -variables[j]);
        if (rc != 0) return rc;
      }
    return 0;
  }
  {
    int *prefix = (int *)malloc(sizeof(int) * (count - 1));
    if (!prefix) return enc_fail(e, -2, "out of memory");
    for (i = 0; i + 1 < count; ++i) {
      prefix[i] = enc_new_variable(e, CF_ROLE_AUXILIARY, gate, -1);
      if (prefix[i] < 0) { free(prefix); return -1; }
    }
    *prefix_out = prefix;
    if (prefix_len_out) *prefix_len_out = count - 1;
    rc = enc_clause2(e, -variables[0], prefix[0]);
    if (rc != 0) return rc;
    for (i = 1; i + 1 < count; ++i) {
      rc = enc_clause2(e, -variables[i], prefix[i]);
      if (rc != 0) return rc;
      rc = enc_clause2(e, -prefix[i - 1], prefix[i]);
      if (rc != 0) return rc;
      rc = enc_clause2(e, -variables[i], -prefix[i - 1]);
      if (rc != 0) return rc;
    }
    return enc_clause2(e, -variables[count - 1], -prefix[count - 2]);
  }
}

static int op_value_of(int op, int a, int b) {
  switch (op) {
    case 0: return a && b;
    case 1: return a && !b;
    case 2: return !a && b;
    default: return a || b;
  }
}

static int gate_truth_table_of(int op) {
  int result = 0;
  int a, b;
  for (a = 0; a <= 1; ++a)
    for (b = 0; b <= 1; ++b) {
      const int assignment = a | (b << 1);
      if (op_value_of(op, a, b)) result |= 1 << assignment;
    }
  return result;
}

/* target_can_be_canalizing transliteration (synthesis.cpp:1507-1521):
 * a restriction with no cared rows is compatible with either constant,
 * so the input can canalize iff at least one of its two values does not
 * see conflicting cared outputs. */
static int enc_target_can_be_canalizing(const Enc *e, int input) {
  int fixed_value[2] = {-1, -1};
  int conflicting[2] = {0, 0};
  size_t row;
  for (row = 0; row < e->rows; ++row) {
    const int input_value = (int)((row >> input) & 1u);
    const int output_value = e->truth[row] != 0;
    if (!e->care[row]) continue;
    if (fixed_value[input_value] < 0)
      fixed_value[input_value] = output_value;
    else if (fixed_value[input_value] != output_value)
      conflicting[input_value] = 1;
  }
  return !conflicting[0] || !conflicting[1];
}

static int enc_create_structural_variables(Enc *e) {
  const int op_count = e->truth_table_ops ? 3 : 4;
  int gate;
  for (gate = 0; gate < e->budget; ++gate) {
    const int node = e->n + gate;
    PairVec *pairs = &e->pairs[gate];
    int second, first, rank = 0;
    int *pair_variables;
    int *prefix = NULL;
    int op;
    int rc;
    for (second = 0; second < node; ++second) {
      for (first = 0; first < second; ++first) {
        PairSelector pair;
        int prune_pair = 0;
        /* Output-canalization pruning (synthesis.cpp:1219-1229): only
         * the final gate can be the output, and a pair reading a
         * primary input that cannot canalize the target is pruned.
         * The {-selector} clause is emitted here, interleaved with
         * selector creation and before this gate's exactly-one. */
        if (e->opts->base.prune_output_canalization &&
            gate + 1 == e->budget) {
          const int inputs[2] = {first, second};
          int ii;
          for (ii = 0; ii < 2; ++ii) {
            const int input = inputs[ii];
            if (input < e->n && !enc_target_can_be_canalizing(e, input))
              prune_pair = 1;
          }
        }
        pair.first = first;
        pair.second = second;
        pair.rank = rank++;
        pair.variable = enc_new_variable(e, CF_ROLE_FANIN_SELECTOR, gate, -1);
        if (pair.variable < 0) return -1;
        rc = pairvec_push(pairs, pair);
        if (rc != 0) return enc_fail(e, rc, "out of memory");
        if (prune_pair) {
          rc = enc_clause1(e, -pair.variable);
          if (rc != 0) return rc;
        }
      }
    }
    pair_variables =
        (int *)malloc(sizeof(int) * (pairs->len ? pairs->len : 1));
    if (!pair_variables) return enc_fail(e, -2, "out of memory");
    {
      size_t i;
      for (i = 0; i < pairs->len; ++i) pair_variables[i] = pairs->data[i].variable;
    }
    {
      /* Prefix-colex (synthesis.cpp:1235-1249): with exactly one
       * selector, prefix[i] iff the selected rank is <= i, so chaining
       * consecutive gates' prefixes enforces non-decreasing pair rank
       * (the colex order) at shared thresholds. There are no topology
       * fences in this slice, so the previous-gate prefix simply
       * carries across gates until a gate without prefix-colex. */
      const int prefix_colex_here = e->opts->colex_fanins &&
                                    e->opts->prefix_colex;
      size_t prefix_len = 0;
      rc = enc_add_exactly_one(e, pair_variables, pairs->len, gate,
                               prefix_colex_here, &prefix, &prefix_len);
      free(pair_variables);
      if (rc != 0) {
        free(prefix);
        return rc;
      }
      if (prefix_colex_here) {
        size_t i;
        for (i = 0; i < e->prev_pair_prefix_len; ++i) {
          rc = enc_clause2(e, -prefix[i], e->prev_pair_prefix[i]);
          if (rc != 0) {
            free(prefix);
            return rc;
          }
        }
        free(e->prev_pair_prefix);
        e->prev_pair_prefix = prefix;
        e->prev_pair_prefix_len = prefix_len;
      } else {
        free(prefix);
        free(e->prev_pair_prefix);
        e->prev_pair_prefix = NULL;
        e->prev_pair_prefix_len = 0;
      }
    }
    for (op = 0; op < op_count; ++op) {
      const int variable =
          enc_new_variable(e, CF_ROLE_GATE_OPERATION, gate, -1);
      if (variable < 0) return -1;
      e->ops[gate * 4 + op] = variable;
    }
    if (e->truth_table_ops) {
      const int low = e->ops[gate * 4 + 0];
      const int high = e->ops[gate * 4 + 1];
      const int both = e->ops[gate * 4 + 2];
      rc = enc_clause3(e, low, high, both);
      if (rc != 0) return rc;
      rc = enc_clause3(e, -low, -high, both);
      if (rc != 0) return rc;
      rc = enc_clause3(e, -low, high, -both);
      if (rc != 0) return rc;
      rc = enc_clause3(e, low, -high, -both);
      if (rc != 0) return rc;
    } else {
      int tmp[4];
      int *op_prefix = NULL;
      for (op = 0; op < 4; ++op) tmp[op] = e->ops[gate * 4 + op];
      rc = enc_add_exactly_one(e, tmp, 4, gate, 0, &op_prefix, NULL);
      free(op_prefix);
      if (rc != 0) return rc;
    }
    if (e->opts->base.monotone) {
      if (e->truth_table_ops)
        return enc_fail(e, -1,
                        "--monotone needs the one-hot operator encoding");
      rc = enc_clause1(e, -e->ops[gate * 4 + 1]);
      if (rc != 0) return rc;
      rc = enc_clause1(e, -e->ops[gate * 4 + 2]);
      if (rc != 0) return rc;
    }
  }
  return 0;
}

static int enc_exclude_first_gate_choices(Enc *e) {
  const uint64_t begin = cf_now_ns();
  const size_t pair_count = e->n >= 2 ? (size_t)(e->n * (e->n - 1) / 2) : 0;
  int *floors = NULL;
  size_t got_pairs = 0;
  size_t i;
  int rc;
  const int *ops = &e->ops[0];
  if (pair_count > 0) {
    floors = (int *)malloc(sizeof(int) * pair_count * 4);
    if (!floors) return enc_fail(e, -2, "out of memory");
    if (cs_certified_first_gate_floors(e->n, e->truth, e->care, e->rows,
                                       floors, pair_count * 4,
                                       &got_pairs) != 0 ||
        got_pairs != pair_count) {
      free(floors);
      return enc_fail(e, -1,
                      "first-gate bounds: certified floor generation failed");
    }
  }
  for (i = 0; i < e->pairs[0].len; ++i) {
    const PairSelector *pair = &e->pairs[0].data[i];
    const size_t index =
        (size_t)(pair->second * (pair->second - 1) / 2 + pair->first);
    const int *lower = &floors[index * 4];
    int mn = lower[0];
    int op;
    for (op = 1; op < 4; ++op) if (lower[op] < mn) mn = lower[op];
    if (mn > e->budget) {
      rc = enc_clause1(e, -pair->variable);
      if (rc != 0) { free(floors); return rc; }
      e->first_gate_excluded += 4;
      continue;
    }
    for (op = 0; op < 4; ++op) {
      if (lower[op] <= e->budget) continue;
      e->first_gate_excluded += 1;
      if (e->truth_table_ops) {
        rc = enc_clause3(e, -pair->variable, (op & 1) ? -ops[0] : ops[0],
                         (op & 2) ? -ops[1] : ops[1]);
      } else {
        rc = enc_clause2(e, -pair->variable, -ops[op]);
      }
      if (rc != 0) { free(floors); return rc; }
    }
  }
  free(floors);
  e->first_gate_seconds =
      (double)(cf_now_ns() - begin) / 1000000000.0;
  return 0;
}

static int enc_preallocate_simulation_variables(Enc *e) {
  /* Dynamic simulation variables (synthesis.cpp:1067-1068): with
   * preallocation off nothing is reserved up front; enc_add_row creates
   * the row's variables on activation instead. */
  if (!e->opts->preallocate_simulation_variables) {
    size_t r;
    e->row_first_variable =
        (int *)malloc(sizeof(int) * (e->rows ? e->rows : 1));
    if (!e->row_first_variable) return enc_fail(e, -2, "out of memory");
    for (r = 0; r < e->rows; ++r) e->row_first_variable[r] = -1;
    return 0;
  }
  /* Factored mux (synthesis.cpp:1067-1088): each row reserves its
   * budget truth values plus, per gate, two gate-argument variables
   * (3x variables per row), created after that row's truth values. */
  const size_t count = e->eligible_count * (size_t)e->budget *
                       (e->opts->factored_mux ? 3u : 1u);
  size_t i;
  int gate;
  if (count > (size_t)(INT_MAX - e->next_variable))
    return enc_fail(e, -1,
                    "simulation variables exceed SAT variable range");
  if (count > 0 &&
      cf_ensure_variable(e->solver, e->next_variable + (int)count, false) !=
          CF_OK)
    return enc_fail(e, -2, "out of memory");
  e->row_first_variable = (int *)malloc(sizeof(int) * (e->rows ? e->rows : 1));
  if (!e->row_first_variable) return enc_fail(e, -2, "out of memory");
  {
    size_t r;
    for (r = 0; r < e->rows; ++r) e->row_first_variable[r] = -1;
  }
  for (i = 0; i < e->eligible_count; ++i) {
    const int row = e->eligible[i];
    e->row_first_variable[row] = e->next_variable + 1;
    for (gate = 0; gate < e->budget; ++gate) {
      if (enc_new_variable(e, CF_ROLE_TRUTH_VALUE, gate, row) < 0) return -1;
    }
    if (e->opts->factored_mux) {
      int side;
      for (gate = 0; gate < e->budget; ++gate)
        for (side = 0; side < 2; ++side)
          if (enc_new_variable(e, CF_ROLE_GATE_ARGUMENT, gate, row) < 0)
            return -1;
    }
  }
  return 0;
}

static int enc_add_operator_order(Enc *e, int current_pair, int next_pair,
                                  const int *current, const int *next) {
  int cur_op, next_op, rc;
  if (e->truth_table_ops &&
      e->opts->base.operator_order_policy == 0) { /* Native */
    rc = enc_clause4(e, -current_pair, -next_pair, -current[1], next[1]);
    if (rc != 0) return rc;
    rc = enc_clause4(e, -current_pair, -next_pair, -current[0], -current[1]);
    if (rc != 0) return rc;
    rc = enc_clause4(e, -current_pair, -next_pair, -current[0], next[1]);
    if (rc != 0) return rc;
    rc = enc_clause4(e, -current_pair, -next_pair, next[0], -current[1]);
    if (rc != 0) return rc;
    return enc_clause4(e, -current_pair, -next_pair, next[0], next[1]);
  }
  if (e->truth_table_ops) {
    for (cur_op = 0; cur_op < 4; ++cur_op) {
      for (next_op = 0; next_op < 4; ++next_op) {
        int crank = cur_op, nrank = next_op;
        int clause[6];
        if (e->opts->base.operator_order_policy == 1) { /* PercyAig */
          if (cur_op == 1) crank = 2;
          if (cur_op == 2) crank = 1;
          if (next_op == 1) nrank = 2;
          if (next_op == 2) nrank = 1;
        }
        if (crank < nrank) continue;
        clause[0] = -current_pair;
        clause[1] = -next_pair;
        clause[2] = (cur_op & 1) ? -current[0] : current[0];
        clause[3] = (cur_op & 2) ? -current[1] : current[1];
        clause[4] = (next_op & 1) ? -next[0] : next[0];
        clause[5] = (next_op & 2) ? -next[1] : next[1];
        rc = enc_clause(e, clause, 6);
        if (rc != 0) return rc;
      }
    }
    return 0;
  }
  for (cur_op = 0; cur_op < 4; ++cur_op) {
    for (next_op = 0; next_op < 4; ++next_op) {
      int crank = cur_op, nrank = next_op;
      if (e->opts->base.operator_order_policy == 1) {
        if (cur_op == 1) crank = 2;
        if (cur_op == 2) crank = 1;
        if (next_op == 1) nrank = 2;
        if (next_op == 2) nrank = 1;
      }
      if (crank < nrank) continue;
      rc = enc_clause4(e, -current_pair, -next_pair, -current[cur_op],
                       -next[next_op]);
      if (rc != 0) return rc;
    }
  }
  return 0;
}

static int enc_add_basic_no_reapplication(Enc *e) {
  int gate;
  for (gate = 0; gate + 1 < e->budget; ++gate) {
    const int node = e->n + gate;
    const PairVec *current_pairs = &e->pairs[gate];
    const PairVec *next_pairs = &e->pairs[gate + 1];
    const int *current_ops = &e->ops[gate * 4];
    const int *next_ops = &e->ops[(gate + 1) * 4];
    size_t ci, ni;
    int approach;
    for (ci = 0; ci < current_pairs->len; ++ci) {
      const PairSelector *current = &current_pairs->data[ci];
      const int others[2] = {current->first, current->second};
      for (approach = 0; approach < 2; ++approach) {
        const int other = others[approach];
        const int lo = other < node ? other : node;
        const int hi = other < node ? node : other;
        for (ni = 0; ni < next_pairs->len; ++ni) {
          const PairSelector *next = &next_pairs->data[ni];
          int oi;
          if (next->first != lo || next->second != hi) continue;
          for (oi = 0; oi < 2; ++oi) {
            const int op = oi == 0 ? 0 : 3;
            int rc;
            if ((op == 0 && !e->opts->basic_and_absorption) ||
                (op == 3 && !e->opts->basic_or_absorption))
              continue;
            if (e->truth_table_ops) {
              const int sign = op == 0 ? 1 : -1;
              rc = enc_clause6(e, -current->variable, -next->variable,
                               sign * current_ops[0], sign * current_ops[1],
                               sign * next_ops[0], sign * next_ops[1]);
            } else {
              rc = enc_clause4(e, -current->variable, -next->variable,
                               -current_ops[op], -next_ops[op]);
            }
            if (rc != 0) return rc;
          }
        }
      }
    }
  }
  return 0;
}

/* add_full_no_reapplication transliteration (synthesis.cpp:1953-1974):
 * a later gate reading g and one of g's own fanins can be rewired to
 * the earlier fanins without increasing size, so forbid that pair
 * combination at every later gate. */
static int enc_add_full_no_reapplication(Enc *e) {
  int gate;
  for (gate = 0; gate < e->budget; ++gate) {
    const int node = e->n + gate;
    const PairVec *current_pairs = &e->pairs[gate];
    int later;
    for (later = gate + 1; later < e->budget; ++later) {
      const PairVec *later_pairs = &e->pairs[later];
      size_t ci;
      for (ci = 0; ci < current_pairs->len; ++ci) {
        const PairSelector *current = &current_pairs->data[ci];
        const int others[2] = {current->first, current->second};
        int approach;
        for (approach = 0; approach < 2; ++approach) {
          const int other = others[approach];
          const int lo = other < node ? other : node;
          const int hi = other < node ? node : other;
          size_t ni;
          for (ni = 0; ni < later_pairs->len; ++ni) {
            const PairSelector *next = &later_pairs->data[ni];
            int rc;
            if (next->first != lo || next->second != hi) continue;
            rc = enc_clause2(e, -current->variable, -next->variable);
            if (rc != 0) return rc;
          }
        }
      }
    }
  }
  return 0;
}

/* Append the literals excluding operator `op` at `gate` to a clause
 * under construction (add_operator_mismatch, synthesis.cpp:1987-2000):
 * three truth-code literals in truth-table mode, one one-hot literal
 * otherwise. */
static int enc_operator_mismatch(IntVec *clause, Enc *e, int gate, int op) {
  static const int truth_code[4][3] = {
      {0, 0, 1}, {1, 0, 0}, {0, 1, 0}, {1, 1, 1}};
  const int *vars = &e->ops[gate * 4];
  int bit;
  if (e->truth_table_ops) {
    for (bit = 0; bit < 3; ++bit) {
      const int rc = intvec_push(
          clause, truth_code[op][bit] ? -vars[bit] : vars[bit]);
      if (rc != 0) return rc;
    }
  } else {
    const int rc = intvec_push(clause, -vars[op]);
    if (rc != 0) return rc;
  }
  return 0;
}

/* add_signed_reconvergence_no_reapplication transliteration
 * (synthesis.cpp:1976-2110). Normalized operators are signed
 * products: 0=(+,+), 1=(+,-), 2=(-,+), 3=NOT((-,-)); the consumer's
 * code gives effective literal phases on its two inputs, and a
 * producer coded 3 flips every read of its output once more. Clauses
 * forbid exactly the operator combinations whose reconvergence
 * rewrites to a strictly smaller unfolded formula. */
static int enc_add_signed_reconvergence_no_reapplication(Enc *e) {
  static const int phase[4][2] = {{0, 0}, {0, 1}, {1, 0}, {1, 1}};
  static const int truth_code[4][3] = {
      {0, 0, 1}, {1, 0, 0}, {0, 1, 0}, {1, 1, 1}};
  IntVec clause;
  int first_gate;
  memset(&clause, 0, sizeof(clause));
  for (first_gate = 0; first_gate < e->budget; ++first_gate) {
    const int first_node = e->n + first_gate;
    int second_gate;
    for (second_gate = first_gate + 1; second_gate < e->budget;
         ++second_gate) {
      const int second_node = e->n + second_gate;
      int consumer_gate;
      for (consumer_gate = second_gate + 1; consumer_gate < e->budget;
           ++consumer_gate) {
        const PairVec *first_pairs = &e->pairs[first_gate];
        const PairVec *second_pairs = &e->pairs[second_gate];
        const PairVec *consumer_pairs = &e->pairs[consumer_gate];
        size_t ai, bi;
        for (ai = 0; ai < first_pairs->len; ++ai) {
          const PairSelector *a = &first_pairs->data[ai];
          for (bi = 0; bi < second_pairs->len; ++bi) {
            const PairSelector *b = &second_pairs->data[bi];
            int shared = -1;
            int other_a, other_b;
            const int xs[2] = {a->first, a->second};
            const int ys[2] = {b->first, b->second};
            int xi, yi, ci, op_a, op_b;
            const int lo = first_node < second_node ? first_node : second_node;
            const int hi = first_node < second_node ? second_node : first_node;
            for (xi = 0; xi < 2; ++xi) {
              for (yi = 0; yi < 2; ++yi) {
                if (xs[xi] == ys[yi]) {
                  if (shared != -1) { shared = -2; break; }
                  shared = xs[xi];
                }
              }
              if (shared == -2) break;
            }
            if (shared < 0) continue;
            other_a = a->first == shared ? a->second : a->first;
            other_b = b->first == shared ? b->second : b->first;
            if (other_a == other_b) continue;
            for (ci = 0; ci < (int)consumer_pairs->len; ++ci) {
              const PairSelector *c = &consumer_pairs->data[ci];
              if (c->first != lo || c->second != hi) continue;
              for (op_a = 0; op_a < 4; ++op_a) {
                for (op_b = 0; op_b < 4; ++op_b) {
                  const int shared_a =
                      a->first == shared ? phase[op_a][0] : phase[op_a][1];
                  const int shared_b =
                      b->first == shared ? phase[op_b][0] : phase[op_b][1];
                  const int same_shared_literal = shared_a == shared_b;
                  int rc;
                  if (!same_shared_literal && e->truth_table_ops) {
                    /* Opposite producer phases allow only the consumer
                     * operator whose two effective reads are both
                     * negative; two implications over the first two
                     * truth bits select that codeword (the third bit
                     * is fixed by the odd-parity encoding). */
                    int allowed_op = -1;
                    int op_c;
                    const int *consumer_ops = &e->ops[consumer_gate * 4];
                    int bit;
                    size_t common_len;
                    for (op_c = 0; op_c < 4; ++op_c) {
                      int read_a = c->first == first_node
                                       ? phase[op_c][0]
                                       : phase[op_c][1];
                      int read_b = c->first == second_node
                                       ? phase[op_c][0]
                                       : phase[op_c][1];
                      read_a ^= op_a == 3;
                      read_b ^= op_b == 3;
                      if (read_a == 1 && read_b == 1) {
                        allowed_op = op_c;
                        break;
                      }
                    }
                    if (allowed_op < 0) {
                      intvec_free(&clause);
                      return enc_fail(
                          e, -1,
                          "no allowed signed reconvergence consumer operator");
                    }
                    clause.len = 0;
                    rc = intvec_push(&clause, -a->variable);
                    if (rc == 0) rc = intvec_push(&clause, -b->variable);
                    if (rc == 0) rc = intvec_push(&clause, -c->variable);
                    if (rc == 0)
                      rc = enc_operator_mismatch(&clause, e, first_gate, op_a);
                    if (rc == 0)
                      rc = enc_operator_mismatch(&clause, e, second_gate, op_b);
                    if (rc != 0) {
                      intvec_free(&clause);
                      return enc_fail(e, rc, "out of memory");
                    }
                    common_len = clause.len;
                    for (bit = 0; bit < 2; ++bit) {
                      const int variable = consumer_ops[bit];
                      clause.len = common_len;
                      rc = intvec_push(
                          &clause,
                          truth_code[allowed_op][bit] ? variable : -variable);
                      if (rc != 0) {
                        intvec_free(&clause);
                        return enc_fail(e, rc, "out of memory");
                      }
                      rc = enc_clause(e, clause.data, clause.len);
                      if (rc != 0) { intvec_free(&clause); return rc; }
                    }
                    continue;
                  }
                  {
                    int op_c;
                    for (op_c = 0; op_c < 4; ++op_c) {
                      int read_a = c->first == first_node
                                       ? phase[op_c][0]
                                       : phase[op_c][1];
                      int read_b = c->first == second_node
                                       ? phase[op_c][0]
                                       : phase[op_c][1];
                      read_a ^= op_a == 3;
                      read_b ^= op_b == 3;
                      if (same_shared_literal ? (read_a == 0 && read_b == 0)
                                              : (read_a == 0 || read_b == 0)) {
                        clause.len = 0;
                        rc = intvec_push(&clause, -a->variable);
                        if (rc == 0) rc = intvec_push(&clause, -b->variable);
                        if (rc == 0) rc = intvec_push(&clause, -c->variable);
                        if (rc == 0)
                          rc = enc_operator_mismatch(&clause, e, first_gate,
                                                     op_a);
                        if (rc == 0)
                          rc = enc_operator_mismatch(&clause, e, second_gate,
                                                     op_b);
                        if (rc == 0 && same_shared_literal &&
                            e->truth_table_ops) {
                          /* Forbid this one consumer codeword by its
                           * first two bits (unique under odd parity). */
                          const int *consumer_ops =
                              &e->ops[consumer_gate * 4];
                          int bit;
                          for (bit = 0; bit < 2; ++bit) {
                            const int variable = consumer_ops[bit];
                            rc = intvec_push(
                                &clause,
                                truth_code[op_c][bit] ? -variable : variable);
                            if (rc != 0) break;
                          }
                        } else if (rc == 0) {
                          rc = enc_operator_mismatch(&clause, e, consumer_gate,
                                                     op_c);
                        }
                        if (rc != 0) {
                          intvec_free(&clause);
                          return enc_fail(e, rc, "out of memory");
                        }
                        rc = enc_clause(e, clause.data, clause.len);
                        if (rc != 0) { intvec_free(&clause); return rc; }
                      }
                    }
                  }
                }
              }
            }
          }
        }
      }
    }
  }
  intvec_free(&clause);
  return 0;
}

static int enc_inputs_symmetric(const Enc *e, int i, int j) {
  size_t row;
  for (row = 0; row < e->rows; ++row) {
    size_t bi, bj, swapped;
    if (!e->care[row]) continue;
    bi = (row >> i) & 1u;
    bj = (row >> j) & 1u;
    if (bi == bj) continue;
    swapped = row ^ (((size_t)1 << i) | ((size_t)1 << j));
    if (!e->care[swapped] || e->truth[swapped] != e->truth[row]) return 0;
  }
  return 1;
}

static int enc_add_symmetric_input_order(Enc *e) {
  int i, j, gate;
  if (e->budget < 1) return 0;
  for (i = 0; i < e->n; ++i) {
    IntVec partners;
    int *used;
    size_t pi;
    int rc = 0;
    memset(&partners, 0, sizeof(partners));
    for (j = i + 1; j < e->n; ++j)
      if (enc_inputs_symmetric(e, i, j)) {
        rc = intvec_push(&partners, j);
        if (rc != 0) { intvec_free(&partners); return enc_fail(e, rc, "out of memory"); }
      }
    if (partners.len == 0) { intvec_free(&partners); continue; }
    used = (int *)calloc((size_t)e->budget, sizeof(int));
    if (!used) { intvec_free(&partners); return enc_fail(e, -2, "out of memory"); }
    for (gate = 0; gate + 1 < e->budget && rc == 0; ++gate) {
      IntVec clause;
      size_t k;
      memset(&clause, 0, sizeof(clause));
      used[gate] = enc_new_variable(e, CF_ROLE_AUXILIARY, gate, -1);
      if (used[gate] < 0) { free(used); intvec_free(&partners); return -1; }
      rc = intvec_push(&clause, -used[gate]);
      if (rc == 0 && gate > 0) rc = intvec_push(&clause, used[gate - 1]);
      for (k = 0; rc == 0 && k < e->pairs[gate].len; ++k) {
        const PairSelector *pair = &e->pairs[gate].data[k];
        if (pair->first == i || pair->second == i)
          rc = intvec_push(&clause, pair->variable);
      }
      if (rc == 0) rc = enc_clause(e, clause.data, clause.len);
      intvec_free(&clause);
      if (rc != 0) break;
    }
    for (pi = 0; rc == 0 && pi < partners.len; ++pi) {
      const int partner = partners.data[pi];
      for (gate = 0; gate < e->budget && rc == 0; ++gate) {
        size_t k;
        for (k = 0; k < e->pairs[gate].len; ++k) {
          const PairSelector *pair = &e->pairs[gate].data[k];
          const int reads_j = pair->first == partner || pair->second == partner;
          const int reads_i = pair->first == i || pair->second == i;
          if (!reads_j || reads_i) continue;
          if (gate == 0)
            rc = enc_clause1(e, -pair->variable);
          else
            rc = enc_clause2(e, -pair->variable, used[gate - 1]);
          if (rc != 0) break;
        }
      }
    }
    free(used);
    intvec_free(&partners);
    if (rc != 0) return rc;
  }
  return 0;
}

static int colex_rank_of(int a, int b) {
  int tmp;
  if (a > b) { tmp = a; a = b; b = tmp; }
  return b * (b - 1) / 2 + a;
}

static int enc_add_signed_symmetry_order(Enc *e, int skip_plain_swaps) {
  SymList symmetries;
  size_t si;
  int rc;
  if (e->budget < 1) return 0;
  rc = find_input_symmetries(e->n, e->truth, e->care, e->rows,
                             (size_t)(e->opts->symmetry_limit > 0
                                          ? e->opts->symmetry_limit
                                          : 0),
                             &symmetries);
  if (rc != 0) return enc_fail(e, rc, "out of memory");
  for (si = 0; si < symmetries.len; ++si) {
    const InputSymmetry *symmetry = &symmetries.data[si];
    uint8_t *moved = (uint8_t *)calloc((size_t)(e->n > 0 ? e->n : 1), 1);
    int moved_count = 0;
    int i, gate;
    int *used;
    int any_forbidden = 0;
    if (!moved) { symlist_free(&symmetries); return enc_fail(e, -2, "out of memory"); }
    for (i = 0; i < e->n; ++i) {
      moved[i] = (uint8_t)(symmetry->map[i] != i ||
                           ((symmetry->negate >> i) & 1u));
      moved_count += moved[i];
    }
    if (skip_plain_swaps && symmetry->negate == 0 && moved_count == 2) {
      free(moved);
      continue;
    }
    for (gate = 0; gate < e->budget && !any_forbidden; ++gate) {
      size_t k;
      for (k = 0; k < e->pairs[gate].len; ++k) {
        const PairSelector *pair = &e->pairs[gate].data[k];
        const int mf = pair->first < e->n ? symmetry->map[pair->first]
                                          : pair->first;
        const int ms = pair->second < e->n ? symmetry->map[pair->second]
                                           : pair->second;
        if (colex_rank_of(mf, ms) < colex_rank_of(pair->first, pair->second)) {
          any_forbidden = 1;
          break;
        }
      }
    }
    if (!any_forbidden) { free(moved); continue; }
    used = (int *)calloc((size_t)e->budget, sizeof(int));
    if (!used) { free(moved); symlist_free(&symmetries); return enc_fail(e, -2, "out of memory"); }
    rc = 0;
    for (gate = 0; gate + 1 < e->budget && rc == 0; ++gate) {
      IntVec clause;
      size_t k;
      memset(&clause, 0, sizeof(clause));
      used[gate] = enc_new_variable(e, CF_ROLE_AUXILIARY, gate, -1);
      if (used[gate] < 0) { free(used); free(moved); symlist_free(&symmetries); return -1; }
      rc = intvec_push(&clause, -used[gate]);
      if (rc == 0 && gate > 0) rc = intvec_push(&clause, used[gate - 1]);
      for (k = 0; rc == 0 && k < e->pairs[gate].len; ++k) {
        const PairSelector *pair = &e->pairs[gate].data[k];
        const int reads = (pair->first < e->n && moved[pair->first]) ||
                          (pair->second < e->n && moved[pair->second]);
        if (reads) rc = intvec_push(&clause, pair->variable);
      }
      if (rc == 0) rc = enc_clause(e, clause.data, clause.len);
      intvec_free(&clause);
    }
    for (gate = 0; gate < e->budget && rc == 0; ++gate) {
      size_t k;
      for (k = 0; k < e->pairs[gate].len; ++k) {
        const PairSelector *pair = &e->pairs[gate].data[k];
        const int mf = pair->first < e->n ? symmetry->map[pair->first]
                                          : pair->first;
        const int ms = pair->second < e->n ? symmetry->map[pair->second]
                                           : pair->second;
        if (colex_rank_of(mf, ms) >= colex_rank_of(pair->first, pair->second))
          continue;
        if (gate == 0)
          rc = enc_clause1(e, -pair->variable);
        else
          rc = enc_clause2(e, -pair->variable, used[gate - 1]);
        if (rc != 0) break;
      }
    }
    free(used);
    free(moved);
    if (rc != 0) { symlist_free(&symmetries); return rc; }
  }
  symlist_free(&symmetries);
  return 0;
}

static int enc_symvar_proved_compatible(const Enc *e) {
  return cs_symmetry_options_proved_compatible(&e->opts->base);
}

/* Result symmetry-scope fields for an encoding (the computation inline
 * in enc_run, shared with the cube-split probe's merged UNSAT result). */
static void enc_symmetry_flags(const Enc *e, int *sym_applied,
                               int *signed_applied, int *compatible) {
  const int in_proved = enc_symvar_proved_compatible(e);
  *sym_applied = e->opts->base.symmetric_input_order > 0 ||
                 (e->opts->base.symmetric_input_order < 0 && in_proved);
  *signed_applied = e->opts->base.signed_symmetry_order > 0 ||
                    (e->opts->base.signed_symmetry_order < 0 && in_proved);
  *compatible = cs_symmetry_options_proved_compatible(&e->opts->base);
}

/* --- Phase 8 batch-1 zoo helpers (transliterated from
 * synthesis.cpp: binomial_capped/add_at_most 1566-1624,
 * restricted_support_lower_bound 1523-1564, add_cofactor_reader_caps
 * 1626-1679, add_single_reader_constraints (+depends_under)
 * 1681-1719, add_elimination_for_restriction/
 * add_recursive_gate_elimination 1721-1798, input_is_binate/
 * add_signed_path_constraints 1405-1505). Clause/variable order is
 * the C++ order, so flag-on encodings are clause-identical. --- */

static uint64_t enc_binomial_capped(int n, int k, uint64_t cap) {
  uint64_t value = 1;
  int index;
  if (k < 0 || k > n) return 0;
  if (k > n - k) k = n - k;
  for (index = 1; index <= k; ++index) {
    const uint64_t numerator = (uint64_t)(n - k + index);
    if (value > cap / numerator) return cap + 1;
    value = value * numerator / (uint64_t)index;
    if (value > cap) return cap + 1;
  }
  return value;
}

typedef struct {
  Enc *e;
  const int *variables;
  size_t count;
  int *selected;
  size_t selected_len;
} AtMostComb;

static int enc_at_most_comb_visit(AtMostComb *ctx, size_t start,
                                  int remaining) {
  int rc = 0;
  if (remaining == 0) {
    int *clause =
        (int *)malloc(sizeof(int) * (ctx->selected_len ? ctx->selected_len : 1));
    size_t i;
    if (!clause) return enc_fail(ctx->e, -2, "out of memory");
    for (i = 0; i < ctx->selected_len; ++i)
      clause[i] = -ctx->selected[i];
    rc = enc_clause(ctx->e, clause, ctx->selected_len);
    free(clause);
    return rc;
  }
  {
    const size_t stop = ctx->count - (size_t)remaining;
    size_t index;
    for (index = start; index <= stop && rc == 0; ++index) {
      ctx->selected[ctx->selected_len++] = ctx->variables[index];
      rc = enc_at_most_comb_visit(ctx, index + 1, remaining - 1);
      ctx->selected_len -= 1;
    }
  }
  return rc;
}

static int enc_add_at_most(Enc *e, const int *variables, size_t count,
                           int limit) {
  if (limit < 0) {
    int dummy = 0;
    return enc_clause(e, &dummy, 0);
  }
  if (limit >= (int)count) return 0;
  if (enc_binomial_capped((int)count, limit + 1, 20000) > 20000) {
    IntVec prev;
    size_t vi;
    int rc = 0;
    memset(&prev, 0, sizeof(prev));
    for (vi = 0; vi < count && rc == 0; ++vi) {
      const int v = variables[vi];
      IntVec curr;
      int j, want;
      memset(&curr, 0, sizeof(curr));
      if (limit == 0) {
        rc = enc_clause1(e, -v);
        continue;
      }
      want = limit < (int)prev.len + 1 ? limit : (int)prev.len + 1;
      for (j = 0; j < want && rc == 0; ++j) {
        const int var = enc_new_variable(e, CF_ROLE_AUXILIARY, -1, -1);
        if (var < 0) rc = -1;
        else rc = intvec_push(&curr, var);
        if (rc == -2) rc = enc_fail(e, -2, "out of memory");
      }
      if (rc == 0) rc = enc_clause2(e, -v, curr.data[0]);
      for (j = 0; j < (int)prev.len && rc == 0; ++j) {
        rc = enc_clause2(e, -prev.data[j], curr.data[j]);
        if (rc != 0) break;
        if (j + 1 < (int)curr.len)
          rc = enc_clause3(e, -prev.data[j], -v, curr.data[j + 1]);
        else
          rc = enc_clause2(e, -prev.data[j], -v);
      }
      intvec_free(&prev);
      prev = curr;
    }
    intvec_free(&prev);
    return rc;
  }
  {
    AtMostComb ctx;
    int rc;
    memset(&ctx, 0, sizeof(ctx));
    ctx.e = e;
    ctx.variables = variables;
    ctx.count = count;
    ctx.selected =
        (int *)malloc(sizeof(int) * (size_t)(limit + 1 > 0 ? limit + 1 : 1));
    if (!ctx.selected) return enc_fail(e, -2, "out of memory");
    rc = enc_at_most_comb_visit(&ctx, 0, limit + 1);
    free(ctx.selected);
    return rc;
  }
}

static int subset_contains(const int *subset, int count, int value) {
  int i;
  for (i = 0; i < count; ++i)
    if (subset[i] == value) return 1;
  return 0;
}

static int enc_restricted_support_lb(const Enc *e, const int *inputs,
                                     size_t input_count, int assignment) {
  const CsOptions *b = &e->opts->base;
  if (b->residual_frontier || b->complexity_bounds ||
      b->fanout_elimination_bound || b->trust_archived_bounds ||
      b->recursive_gate_elimination) {
    const int r = cs_restricted_circuit_lower_bound(
        e->n, e->truth, e->care, e->rows, inputs, input_count, assignment,
        b->trust_archived_bounds && !e->opts->produce_proof,
        b->fanout_elimination_bound);
    return r < 0 ? 0 : r;
  }
  {
    int *fixed = (int *)malloc(sizeof(int) * (size_t)(e->n > 0 ? e->n : 1));
    int support = 0;
    int input, restricted;
    size_t index, row;
    if (!fixed) return 0;
    for (input = 0; input < e->n; ++input) fixed[input] = -1;
    for (index = 0; index < input_count; ++index)
      fixed[inputs[index]] = (assignment >> (int)index) & 1;
    for (input = 0; input < e->n; ++input) {
      int essential = 0;
      if (fixed[input] >= 0) continue;
      for (row = 0; row < e->rows && !essential; ++row) {
        int matches = 1;
        size_t other;
        if (((row >> input) & 1u) != 0) continue;
        for (restricted = 0; restricted < e->n; ++restricted) {
          if (fixed[restricted] >= 0 &&
              (int)((row >> restricted) & 1u) != fixed[restricted]) {
            matches = 0;
            break;
          }
        }
        other = row | ((size_t)1 << input);
        if (matches && e->care[row] && e->care[other] &&
            e->truth[row] != e->truth[other])
          essential = 1;
      }
      if (essential) ++support;
    }
    free(fixed);
    return support - 1 > 0 ? support - 1 : 0;
  }
}

static int enc_cofactor_for_subset(Enc *e, const int *subset,
                                   int subset_size) {
  int residual_lb = 0;
  const int assignments = 1 << subset_size;
  int assignment, gate, rc = 0;
  int reader_limit;
  IntVec readers;
  for (assignment = 0; assignment < assignments; ++assignment) {
    const int lb = enc_restricted_support_lb(
        e, subset, (size_t)subset_size, assignment);
    if (lb > residual_lb) residual_lb = lb;
  }
  reader_limit = e->budget - residual_lb;
  if (reader_limit < 0) {
    int dummy = 0;
    return enc_clause(e, &dummy, 0);
  }
  if (reader_limit >= e->budget) return 0;
  memset(&readers, 0, sizeof(readers));
  for (gate = 0; gate < e->budget && rc == 0; ++gate) {
    IntVec relevant;
    size_t k;
    memset(&relevant, 0, sizeof(relevant));
    for (k = 0; k < e->pairs[gate].len && rc == 0; ++k) {
      const PairSelector *pair = &e->pairs[gate].data[k];
      const int reads =
          (pair->first < e->n && subset_contains(subset, subset_size, pair->first)) ||
          (pair->second < e->n &&
           subset_contains(subset, subset_size, pair->second));
      if (reads) {
        rc = intvec_push(&relevant, pair->variable);
        if (rc == -2) rc = enc_fail(e, -2, "out of memory");
      }
    }
    if (relevant.len == 0) {
      intvec_free(&relevant);
      continue;
    }
    if (reader_limit == 0) {
      for (k = 0; k < relevant.len && rc == 0; ++k)
        rc = enc_clause1(e, -relevant.data[k]);
      intvec_free(&relevant);
      continue;
    }
    if (relevant.len == 1) {
      rc = intvec_push(&readers, relevant.data[0]);
      if (rc == -2) rc = enc_fail(e, -2, "out of memory");
      intvec_free(&relevant);
      continue;
    }
    {
      const int reader = enc_new_variable(e, CF_ROLE_AUXILIARY, gate, -1);
      IntVec def;
      if (reader < 0) rc = -1;
      memset(&def, 0, sizeof(def));
      for (k = 0; k < relevant.len && rc == 0; ++k) {
        rc = enc_clause2(e, -relevant.data[k], reader);
        if (rc == 0) {
          rc = intvec_push(&def, relevant.data[k]);
          if (rc == -2) rc = enc_fail(e, -2, "out of memory");
        }
      }
      if (rc == 0) {
        IntVec clause;
        memset(&clause, 0, sizeof(clause));
        rc = intvec_push(&clause, -reader);
        for (k = 0; rc == 0 && k < def.len; ++k)
          rc = intvec_push(&clause, def.data[k]);
        if (rc == -2) rc = enc_fail(e, -2, "out of memory");
        if (rc == 0) rc = enc_clause(e, clause.data, clause.len);
        intvec_free(&clause);
      }
      intvec_free(&def);
      if (rc == 0) {
        rc = intvec_push(&readers, reader);
        if (rc == -2) rc = enc_fail(e, -2, "out of memory");
      }
    }
    intvec_free(&relevant);
  }
  if (rc == 0) rc = enc_add_at_most(e, readers.data, readers.len, reader_limit);
  intvec_free(&readers);
  return rc;
}

static int enc_cofactor_visit(Enc *e, int *subset, int filled, int target,
                              int next) {
  int input, rc = 0;
  if (filled == target) return enc_cofactor_for_subset(e, subset, target);
  for (input = next;
       input <= e->n - (target - filled) && rc == 0; ++input) {
    subset[filled] = input;
    rc = enc_cofactor_visit(e, subset, filled + 1, target, input + 1);
  }
  return rc;
}

static int enc_add_cofactor_reader_caps(Enc *e) {
  const int maximum_subset =
      e->opts->max_reader_subset_size > 1 ? e->opts->max_reader_subset_size : 1;
  const int capped = maximum_subset < e->n ? maximum_subset : e->n;
  int subset_size, rc = 0;
  int *subset = (int *)malloc(sizeof(int) * (size_t)(e->n > 0 ? e->n : 1));
  if (!subset) return enc_fail(e, -2, "out of memory");
  for (subset_size = 1; subset_size <= capped && rc == 0; ++subset_size)
    rc = enc_cofactor_visit(e, subset, 0, subset_size, 0);
  free(subset);
  return rc;
}

static int enc_depends_under(const Enc *e, int i, int j, int a) {
  size_t r;
  for (r = 0; r < e->rows; ++r) {
    size_t other;
    if (((r >> i) & 1u) != 0 || (int)((r >> j) & 1u) != a) continue;
    other = r | ((size_t)1 << i);
    if (e->care[r] && e->care[other] && e->truth[r] != e->truth[other])
      return 1;
  }
  return 0;
}

static int enc_add_single_reader_constraints(Enc *e) {
  const int n = e->n;
  const int budget = e->budget;
  uint8_t *needs_other =
      (uint8_t *)calloc((size_t)(n > 0 ? n : 1) * (size_t)(n > 0 ? n : 1), 1);
  int *uses = (int *)calloc((size_t)(n > 0 ? n : 1) *
                                (size_t)(budget > 0 ? budget : 1),
                            sizeof(int));
  int gate, i, j, rc = 0;
  if (!needs_other || !uses) {
    free(needs_other);
    free(uses);
    return enc_fail(e, -2, "out of memory");
  }
  for (i = 0; i < n; ++i)
    for (j = 0; j < n; ++j)
      if (i != j)
        needs_other[i * n + j] =
            (uint8_t)(enc_depends_under(e, i, j, 0) &&
                      enc_depends_under(e, i, j, 1));
  for (gate = 0; gate < budget && rc == 0; ++gate) {
    for (i = 0; i < n && rc == 0; ++i) {
      IntVec read;
      size_t k;
      memset(&read, 0, sizeof(read));
      for (k = 0; k < e->pairs[gate].len && rc == 0; ++k) {
        const PairSelector *pair = &e->pairs[gate].data[k];
        if (pair->first == i || pair->second == i) {
          rc = intvec_push(&read, pair->variable);
          if (rc == -2) rc = enc_fail(e, -2, "out of memory");
        }
      }
      if (read.len == 0) {
        intvec_free(&read);
        continue;
      }
      if (read.len == 1) {
        uses[i * budget + gate] = read.data[0];
        intvec_free(&read);
        continue;
      }
      {
        const int v = enc_new_variable(e, CF_ROLE_READ_OR_USE, gate, -1);
        if (v < 0) rc = -1;
        else {
          uses[i * budget + gate] = v;
          for (k = 0; k < read.len && rc == 0; ++k)
            rc = enc_clause2(e, -read.data[k], v);
          if (rc == 0) {
            rc = intvec_push(&read, -v);
            if (rc == -2) rc = enc_fail(e, -2, "out of memory");
          }
          if (rc == 0) rc = enc_clause(e, read.data, read.len);
        }
      }
      intvec_free(&read);
    }
  }
  for (gate = 0; gate < budget && rc == 0; ++gate) {
    size_t k;
    for (k = 0; k < e->pairs[gate].len && rc == 0; ++k) {
      const PairSelector *pair = &e->pairs[gate].data[k];
      int side;
      if (pair->second >= n) continue;
      for (side = 0; side < 2 && rc == 0; ++side) {
        const int input = side == 0 ? pair->first : pair->second;
        const int other_input = side == 0 ? pair->second : pair->first;
        IntVec clause;
        int other_gate;
        if (!needs_other[input * n + other_input]) continue;
        memset(&clause, 0, sizeof(clause));
        rc = intvec_push(&clause, -pair->variable);
        for (other_gate = 0; other_gate < budget && rc == 0; ++other_gate) {
          if (other_gate != gate && uses[input * budget + other_gate]) {
            rc = intvec_push(&clause, uses[input * budget + other_gate]);
            if (rc == -2) rc = enc_fail(e, -2, "out of memory");
          }
        }
        if (rc == 0) rc = enc_clause(e, clause.data, clause.len);
        intvec_free(&clause);
      }
    }
  }
  free(needs_other);
  free(uses);
  return rc;
}

static int enc_add_elimination_for_restriction(Enc *e,
                                               const int *inputs,
                                               size_t input_count,
                                               int assignment, int limit) {
  int *constants;
  int *eliminated_data = NULL;
  size_t eliminated_len = 0, eliminated_cap = 0;
  int yes, gate, rc = 0;
  size_t idx;
  if (limit < 0) {
    int dummy = 0;
    return enc_clause(e, &dummy, 0);
  }
  if (limit >= e->budget) return 0;
  constants = (int *)calloc((size_t)(e->n + e->budget > 0 ? e->n + e->budget : 1) * 2,
                            sizeof(int));
  if (!constants) return enc_fail(e, -2, "out of memory");
  yes = enc_new_variable(e, CF_ROLE_AUXILIARY, -1, -1);
  if (yes < 0) rc = -1;
  if (rc == 0) rc = enc_clause1(e, yes);
  for (idx = 0; idx < input_count && rc == 0; ++idx)
    constants[inputs[idx] * 2 + ((assignment >> (int)idx) & 1)] = yes;
  for (gate = 0; gate < e->budget && rc == 0; ++gate) {
    const int node = e->n + gate;
    int *out = &constants[node * 2];
    int gone, arg[2][2], side, a, b, op;
    size_t k;
    out[0] = enc_new_variable(e, CF_ROLE_AUXILIARY, gate, -1);
    if (out[0] < 0) { rc = -1; break; }
    out[1] = enc_new_variable(e, CF_ROLE_AUXILIARY, gate, -1);
    if (out[1] < 0) { rc = -1; break; }
    rc = enc_clause2(e, -out[0], -out[1]);
    if (rc != 0) break;
    gone = enc_new_variable(e, CF_ROLE_AUXILIARY, gate, -1);
    if (gone < 0) { rc = -1; break; }
    if (eliminated_len == eliminated_cap) {
      size_t cap = eliminated_cap ? eliminated_cap * 2 : 16;
      int *next = (int *)realloc(eliminated_data, cap * sizeof(int));
      if (!next) { rc = enc_fail(e, -2, "out of memory"); break; }
      eliminated_data = next;
      eliminated_cap = cap;
    }
    eliminated_data[eliminated_len++] = gone;
    for (side = 0; side < 2 && rc == 0; ++side)
      for (a = 0; a < 2 && rc == 0; ++a) {
        arg[side][a] = enc_new_variable(e, CF_ROLE_AUXILIARY, gate, -1);
        if (arg[side][a] < 0) rc = -1;
      }
    if (rc != 0) break;
    for (k = 0; k < e->pairs[gate].len && rc == 0; ++k) {
      const PairSelector *pair = &e->pairs[gate].data[k];
      for (side = 0; side < 2 && rc == 0; ++side) {
        const int source = side ? pair->second : pair->first;
        for (a = 0; a < 2; ++a)
          if (constants[source * 2 + a])
            rc = enc_clause3(e, -pair->variable,
                             -constants[source * 2 + a], arg[side][a]);
      }
    }
    for (side = 0; side < 2 && rc == 0; ++side)
      for (a = 0; a < 2 && rc == 0; ++a)
        rc = enc_clause2(e, -arg[side][a], gone);
    {
      const int *ops = &e->ops[gate * 4];
      for (op = 0; op < 4 && rc == 0; ++op) {
        int not_op[2];
        int not_op_len = 0;
        if (e->truth_table_ops) {
          not_op[0] = (op & 1) ? -ops[0] : ops[0];
          not_op[1] = (op & 2) ? -ops[1] : ops[1];
          not_op_len = 2;
        } else {
          not_op[0] = -ops[op];
          not_op_len = 1;
        }
        for (side = 0; side < 2 && rc == 0; ++side) {
          for (a = 0; a < 2 && rc == 0; ++a) {
            const int v0 = side ? op_value_of(op, 0, a) : op_value_of(op, a, 0);
            const int v1 = side ? op_value_of(op, 1, a) : op_value_of(op, a, 1);
            if (v0 == v1) {
              int clause[4];
              int clen = 0, t;
              for (t = 0; t < not_op_len; ++t) clause[clen++] = not_op[t];
              clause[clen++] = -arg[side][a];
              clause[clen++] = out[v0];
              rc = enc_clause(e, clause, (size_t)clen);
            }
          }
        }
        for (a = 0; a < 2 && rc == 0; ++a) {
          for (b = 0; b < 2 && rc == 0; ++b) {
            int clause[5];
            int clen = 0, t;
            for (t = 0; t < not_op_len; ++t) clause[clen++] = not_op[t];
            clause[clen++] = -arg[0][a];
            clause[clen++] = -arg[1][b];
            clause[clen++] = out[op_value_of(op, a, b)];
            rc = enc_clause(e, clause, (size_t)clen);
          }
        }
      }
    }
  }
  if (rc == 0)
    rc = enc_add_at_most(e, eliminated_data, eliminated_len, limit);
  free(eliminated_data);
  free(constants);
  return rc;
}

static int enc_elimination_for_subset(Enc *e, const int *subset,
                                      int subset_size) {
  const int assignments = 1 << subset_size;
  int a, rc = 0;
  for (a = 0; a < assignments && rc == 0; ++a) {
    const int lb = enc_restricted_support_lb(e, subset, (size_t)subset_size, a);
    const int limit = e->budget - lb;
    if (limit <= e->opts->elimination_max_slack)
      rc = enc_add_elimination_for_restriction(e, subset,
                                               (size_t)subset_size, a, limit);
  }
  return rc;
}

static int enc_elimination_visit(Enc *e, int *subset, int filled, int target,
                                 int next) {
  int input, rc = 0;
  if (filled == target) return enc_elimination_for_subset(e, subset, target);
  for (input = next;
       input <= e->n - (target - filled) && rc == 0; ++input) {
    subset[filled] = input;
    rc = enc_elimination_visit(e, subset, filled + 1, target, input + 1);
  }
  return rc;
}

static int enc_add_recursive_gate_elimination(Enc *e) {
  const int maximum_subset =
      e->opts->max_reader_subset_size > 1 ? e->opts->max_reader_subset_size : 1;
  const int capped = maximum_subset < e->n ? maximum_subset : e->n;
  int subset_size, rc = 0;
  int *subset = (int *)malloc(sizeof(int) * (size_t)(e->n > 0 ? e->n : 1));
  if (!subset) return enc_fail(e, -2, "out of memory");
  for (subset_size = 1; subset_size <= capped && rc == 0; ++subset_size)
    rc = enc_elimination_visit(e, subset, 0, subset_size, 0);
  free(subset);
  return rc;
}

static int enc_input_is_binate(const Enc *e, int input) {
  int positive = 0, negative = 0;
  size_t row;
  for (row = 0; row < e->rows; ++row) {
    size_t one_row;
    if (((row >> input) & 1u) != 0) continue;
    one_row = row | ((size_t)1 << input);
    if (!e->care[row] || !e->care[one_row]) continue;
    positive |= !e->truth[row] && e->truth[one_row];
    negative |= e->truth[row] && !e->truth[one_row];
  }
  return positive && negative;
}

static int enc_add_signed_path_constraints(Enc *e) {
  int any_binate = 0;
  int i, node_count, output_node, gate, node, rc = 0;
  int *positive = NULL, *negative = NULL;
  IntVec *supports = NULL;
  for (i = 0; i < e->n; ++i) any_binate |= enc_input_is_binate(e, i);
  if (!any_binate) return 0;
  node_count = e->n + e->budget;
  positive = (int *)malloc(sizeof(int) * (size_t)(node_count > 0 ? node_count : 1));
  negative = (int *)malloc(sizeof(int) * (size_t)(node_count > 0 ? node_count : 1));
  supports = (IntVec *)calloc(
      (size_t)(node_count > 0 ? node_count : 1) * 2, sizeof(IntVec));
  if (!positive || !negative || !supports) {
    free(positive);
    free(negative);
    free(supports);
    return enc_fail(e, -2, "out of memory");
  }
  for (node = 0; node < node_count && rc == 0; ++node) {
    const int gate_no = node >= e->n ? node - e->n : -1;
    positive[node] = enc_new_variable(e, CF_ROLE_AUXILIARY, gate_no, -1);
    if (positive[node] < 0) rc = -1;
    else {
      negative[node] = enc_new_variable(e, CF_ROLE_AUXILIARY, gate_no, -1);
      if (negative[node] < 0) rc = -1;
    }
  }
  output_node = node_count - 1;
  if (rc == 0) {
    if (e->inverter == 0) {
      rc = enc_clause1(e, e->fixed_output_phase ? -positive[output_node]
                                                : positive[output_node]);
      if (rc == 0)
        rc = enc_clause1(e, e->fixed_output_phase ? negative[output_node]
                                                  : -negative[output_node]);
    } else {
      rc = enc_clause2(e, e->inverter, positive[output_node]);
      if (rc == 0) rc = enc_clause2(e, -e->inverter, -positive[output_node]);
      if (rc == 0) rc = enc_clause2(e, -e->inverter, negative[output_node]);
      if (rc == 0) rc = enc_clause2(e, e->inverter, -negative[output_node]);
    }
  }
  for (gate = e->budget - 1; gate >= 0 && rc == 0; --gate) {
    const int gate_node = e->n + gate;
    const int *ops = &e->ops[gate * 4];
    int side;
    for (side = 0; side < 2 && rc == 0; ++side) {
      int neg = ops[side == 0 ? 2 : 1];
      int paths[2];
      IntVec *select;
      int pol, source;
      if (e->truth_table_ops) {
        const int a = side == 0 ? -ops[0] : ops[0];
        const int b = side == 0 ? ops[1] : -ops[1];
        neg = enc_new_variable(e, CF_ROLE_AUXILIARY, gate, -1);
        if (neg < 0) { rc = -1; break; }
        rc = enc_clause2(e, -neg, a);
        if (rc == 0) rc = enc_clause2(e, -neg, b);
        if (rc == 0) rc = enc_clause3(e, -a, -b, neg);
        if (rc != 0) break;
      }
      for (pol = 0; pol < 2 && rc == 0; ++pol) {
        const int normal = pol ? negative[gate_node] : positive[gate_node];
        const int reversed = pol ? positive[gate_node] : negative[gate_node];
        const int v = enc_new_variable(e, CF_ROLE_AUXILIARY, gate, -1);
        if (v < 0) { rc = -1; break; }
        paths[pol] = v;
        rc = enc_clause3(e, neg, -v, normal);
        if (rc == 0) rc = enc_clause3(e, neg, v, -normal);
        if (rc == 0) rc = enc_clause3(e, -neg, -v, reversed);
        if (rc == 0) rc = enc_clause3(e, -neg, v, -reversed);
      }
      if (rc != 0) break;
      select = (IntVec *)calloc((size_t)(gate_node > 0 ? gate_node : 1),
                                sizeof(IntVec));
      if (!select) { rc = enc_fail(e, -2, "out of memory"); break; }
      {
        size_t k;
        for (k = 0; k < e->pairs[gate].len && rc == 0; ++k) {
          const PairSelector *pair = &e->pairs[gate].data[k];
          rc = intvec_push(&select[side ? pair->second : pair->first],
                           pair->variable);
          if (rc == -2) rc = enc_fail(e, -2, "out of memory");
        }
      }
      for (source = 0; source < gate_node && rc == 0; ++source) {
        IntVec *choices = &select[source];
        int selected;
        if (choices->len == 0) continue;
        selected = choices->data[0];
        if (choices->len > 1) {
          size_t k;
          selected = enc_new_variable(e, CF_ROLE_READ_OR_USE, gate, -1);
          if (selected < 0) { rc = -1; break; }
          for (k = 0; k < choices->len && rc == 0; ++k)
            rc = enc_clause2(e, -choices->data[k], selected);
          if (rc == 0) {
            rc = intvec_push(choices, -selected);
            if (rc == -2) rc = enc_fail(e, -2, "out of memory");
          }
          if (rc == 0) rc = enc_clause(e, choices->data, choices->len);
          if (rc != 0) break;
        }
        for (pol = 0; pol < 2 && rc == 0; ++pol) {
          const int term = enc_new_variable(e, CF_ROLE_AUXILIARY, gate, -1);
          const int path = pol ? negative[source] : positive[source];
          if (term < 0) { rc = -1; break; }
          rc = enc_clause2(e, -term, selected);
          if (rc == 0) rc = enc_clause2(e, -term, paths[pol]);
          if (rc == 0) rc = enc_clause3(e, -selected, -paths[pol], term);
          if (rc == 0) rc = enc_clause2(e, -term, path);
          if (rc == 0) {
            rc = intvec_push(&supports[source * 2 + pol], term);
            if (rc == -2) rc = enc_fail(e, -2, "out of memory");
          }
        }
      }
      {
        int s;
        for (s = 0; s < gate_node; ++s) intvec_free(&select[s]);
        free(select);
      }
    }
  }
  for (node = 0; node < output_node && rc == 0; ++node) {
    int pol;
    for (pol = 0; pol < 2 && rc == 0; ++pol) {
      IntVec clause;
      size_t k;
      memset(&clause, 0, sizeof(clause));
      rc = intvec_push(&clause, pol ? -negative[node] : -positive[node]);
      for (k = 0; k < supports[node * 2 + pol].len && rc == 0; ++k) {
        rc = intvec_push(&clause, supports[node * 2 + pol].data[k]);
        if (rc == -2) rc = enc_fail(e, -2, "out of memory");
      }
      if (rc == 0) rc = enc_clause(e, clause.data, clause.len);
      intvec_free(&clause);
    }
  }
  for (i = 0; i < e->n && rc == 0; ++i) {
    if (!enc_input_is_binate(e, i)) continue;
    rc = enc_clause1(e, positive[i]);
    if (rc == 0) rc = enc_clause1(e, negative[i]);
  }
  if (supports) {
    int s;
    for (s = 0; s < node_count * 2; ++s) intvec_free(&supports[s]);
  }
  free(supports);
  free(positive);
  free(negative);
  return rc;
}

static int enc_add_minimum_search_constraints(Enc *e) {
  int gate, rc;
  if (e->opts->base.essential_input_coverage) {
    int input;
    for (input = 0; input < e->n; ++input) {
      int essential = 0;
      size_t row;
      IntVec readers;
      int later_gate;
      for (row = 0; row < e->rows && !essential; ++row) {
        size_t other;
        if (((row >> input) & 1u) != 0) continue;
        other = row | ((size_t)1 << input);
        essential = e->care[row] && e->care[other] &&
                    e->truth[row] != e->truth[other];
      }
      if (!essential) continue;
      memset(&readers, 0, sizeof(readers));
      for (later_gate = 0; later_gate < e->budget; ++later_gate) {
        size_t k;
        for (k = 0; k < e->pairs[later_gate].len; ++k) {
          const PairSelector *pair = &e->pairs[later_gate].data[k];
          if (pair->first == input || pair->second == input) {
            rc = intvec_push(&readers, pair->variable);
            if (rc != 0) {
              intvec_free(&readers);
              return enc_fail(e, rc, "out of memory");
            }
          }
        }
      }
      rc = enc_clause(e, readers.data, readers.len);
      intvec_free(&readers);
      if (rc != 0) return rc;
    }
  }
  if (e->opts->all_steps_used) {
    for (gate = 0; gate + 1 < e->budget; ++gate) {
      const int node = e->n + gate;
      IntVec readers;
      int later;
      memset(&readers, 0, sizeof(readers));
      for (later = gate + 1; later < e->budget; ++later) {
        size_t k;
        for (k = 0; k < e->pairs[later].len; ++k) {
          const PairSelector *pair = &e->pairs[later].data[k];
          if (pair->first == node || pair->second == node) {
            rc = intvec_push(&readers, pair->variable);
            if (rc != 0) { intvec_free(&readers); return enc_fail(e, rc, "out of memory"); }
          }
        }
      }
      rc = enc_clause(e, readers.data, readers.len);
      intvec_free(&readers);
      if (rc != 0) return rc;
    }
  }
  for (gate = 0; gate + 1 < e->budget; ++gate) {
    const PairVec *current_pairs = &e->pairs[gate];
    const PairVec *next_pairs = &e->pairs[gate + 1];
    const int *current_ops = &e->ops[gate * 4];
    const int *next_ops = &e->ops[(gate + 1) * 4];
    size_t ci;
    for (ci = 0; ci < current_pairs->len; ++ci) {
      const PairSelector *current = &current_pairs->data[ci];
      if (e->opts->colex_fanins && !e->opts->prefix_colex) {
        size_t ni;
        for (ni = 0; ni < next_pairs->len; ++ni) {
          const PairSelector *next = &next_pairs->data[ni];
          if (next->rank < current->rank) {
            rc = enc_clause2(e, -current->variable, -next->variable);
            if (rc != 0) return rc;
          }
        }
      }
      if (e->opts->operator_order) {
        size_t ni;
        for (ni = 0; ni < next_pairs->len; ++ni) {
          if (next_pairs->data[ni].rank == current->rank) {
            rc = enc_add_operator_order(e, current->variable,
                                        next_pairs->data[ni].variable,
                                        current_ops, next_ops);
            if (rc != 0) return rc;
            break;
          }
        }
      }
    }
  }
  /* Full no-reapplication replaces (not augments) the basic rule
   * (synthesis.cpp:1385-1389); signed reconvergence follows it,
   * before the symmetry orders. */
  if (e->opts->base.full_no_reapplication) {
    rc = enc_add_full_no_reapplication(e);
    if (rc != 0) return rc;
  } else if (e->opts->basic_no_reapplication) {
    rc = enc_add_basic_no_reapplication(e);
    if (rc != 0) return rc;
  }
  if (e->opts->base.signed_reconvergence_no_reapplication) {
    rc = enc_add_signed_reconvergence_no_reapplication(e);
    if (rc != 0) return rc;
  }
  {
    const int symvar_on = e->opts->base.symmetric_input_order > 0 ||
                          (e->opts->base.symmetric_input_order < 0 &&
                           enc_symvar_proved_compatible(e));
    if (symvar_on) {
      rc = enc_add_symmetric_input_order(e);
      if (rc != 0) return rc;
    }
    if (e->opts->base.signed_symmetry_order > 0 ||
        (e->opts->base.signed_symmetry_order < 0 &&
         enc_symvar_proved_compatible(e))) {
      rc = enc_add_signed_symmetry_order(e, symvar_on);
      if (rc != 0) return rc;
    }
  }
  if (e->opts->base.cofactor_reader_caps || e->opts->base.residual_frontier) {
    rc = enc_add_cofactor_reader_caps(e);
    if (rc != 0) return rc;
  }
  if (e->opts->base.single_reader_constraints) {
    rc = enc_add_single_reader_constraints(e);
    if (rc != 0) return rc;
  }
  if (e->opts->base.recursive_gate_elimination) {
    rc = enc_add_recursive_gate_elimination(e);
    if (rc != 0) return rc;
  }
  if (e->opts->base.signed_path_constraints) {
    rc = enc_add_signed_path_constraints(e);
    if (rc != 0) return rc;
  }
  return 0;
}

/* add_factored_row gate clauses (synthesis.cpp:2232-2285; the shared
 * output-inverter tail and finish_row live in enc_add_row). Each
 * gate's two argument variables are muxed from the selected fanin
 * pair (a constant bit for primary inputs, an equality with the
 * source gate value otherwise), then the shared operator semantics
 * over the four argument combinations drive the gate truth value. */
static int enc_add_factored_row_clauses(Enc *e, int row) {
  int gate;
  int pattern[5];
  for (gate = 0; gate < e->budget; ++gate) {
    const int lhs = e->row_arguments[gate * 2 + 0];
    const int rhs = e->row_arguments[gate * 2 + 1];
    const PairVec *pairs = &e->pairs[gate];
    const int *ops = &e->ops[gate * 4];
    const int output = e->row_values[gate];
    size_t pi;
    int a, b;
    for (pi = 0; pi < pairs->len; ++pi) {
      const PairSelector *pair = &pairs->data[pi];
      const int inputs[2][2] = {{pair->first, lhs}, {pair->second, rhs}};
      int side;
      for (side = 0; side < 2; ++side) {
        const int source = inputs[side][0];
        const int argument = inputs[side][1];
        int rc;
        if (source < e->n) {
          const int bit = (int)((row >> source) & 1u);
          rc = enc_clause2(e, -pair->variable, bit ? argument : -argument);
          if (rc != 0) return rc;
        } else {
          const int signal = e->row_values[source - e->n];
          rc = enc_clause3(e, -pair->variable, -signal, argument);
          if (rc != 0) return rc;
          rc = enc_clause3(e, -pair->variable, signal, -argument);
          if (rc != 0) return rc;
        }
      }
    }
    for (a = 0; a <= 1; ++a) {
      for (b = 0; b <= 1; ++b) {
        int plen = 0;
        int rc;
        pattern[plen++] = a ? -lhs : lhs;
        pattern[plen++] = b ? -rhs : rhs;
        if (a == 0 && b == 0) {
          pattern[plen++] = -output;
          rc = enc_clause(e, pattern, (size_t)plen);
          if (rc != 0) return rc;
          continue;
        }
        if (e->truth_table_ops) {
          const int value = ops[(a | (b << 1)) - 1];
          pattern[plen++] = -value;
          pattern[plen++] = output;
          rc = enc_clause(e, pattern, (size_t)plen);
          if (rc != 0) return rc;
          pattern[plen - 2] = value;
          pattern[plen - 1] = -output;
          rc = enc_clause(e, pattern, (size_t)plen);
          if (rc != 0) return rc;
        } else {
          int op;
          for (op = 0; op < 4; ++op) {
            pattern[2] = -ops[op];
            pattern[3] = op_value_of(op, a, b) ? output : -output;
            rc = enc_clause(e, pattern, 4);
            if (rc != 0) return rc;
          }
        }
      }
    }
  }
  return 0;
}

static int enc_add_row(Enc *e, int row) {
  int gate, rc = 0;
  int next;
  if (e->row_active[row]) return 0;
  e->row_active[row] = 1;
  rc = intvec_push(&e->row_order, row);
  if (rc != 0) return enc_fail(e, rc, "out of memory");
  /* Row simulation variables (synthesis.cpp:2124-2147): preallocated
   * rows activate their reserved consecutive ids; dynamic rows create
   * fresh variables now (truth values first, then factored arguments
   * gate by gate, side by side). */
  if (e->opts->preallocate_simulation_variables) {
    next = e->row_first_variable[row];
    for (gate = 0; gate < e->budget; ++gate) {
      e->row_values[gate] = next++;
      if (cf_set_variable_active(e->solver, e->row_values[gate], true) !=
          CF_OK)
        return enc_fail(e, -2, "out of memory");
    }
    if (e->opts->factored_mux) {
      int side;
      for (gate = 0; gate < e->budget; ++gate)
        for (side = 0; side < 2; ++side) {
          e->row_arguments[gate * 2 + side] = next++;
          if (cf_set_variable_active(e->solver,
                                     e->row_arguments[gate * 2 + side],
                                     true) != CF_OK)
            return enc_fail(e, -2, "out of memory");
        }
    }
  } else {
    for (gate = 0; gate < e->budget; ++gate) {
      e->row_values[gate] =
          enc_new_variable(e, CF_ROLE_TRUTH_VALUE, gate, row);
      if (e->row_values[gate] < 0) return -1;
    }
    if (e->opts->factored_mux) {
      int side;
      for (gate = 0; gate < e->budget; ++gate)
        for (side = 0; side < 2; ++side) {
          e->row_arguments[gate * 2 + side] =
              enc_new_variable(e, CF_ROLE_GATE_ARGUMENT, gate, row);
          if (e->row_arguments[gate * 2 + side] < 0) return -1;
        }
    }
  }
  /* Factored mux (synthesis.cpp:2148-2152): the factored clauses
   * replace the per-pair direct encoding below (the shared output
   * tail and finish_row live after it). */
  if (e->opts->factored_mux) {
    rc = enc_add_factored_row_clauses(e, row);
    if (rc != 0) return rc;
  } else
  for (gate = 0; gate < e->budget; ++gate) {
    const PairVec *pairs = &e->pairs[gate];
    const int *ops = &e->ops[gate * 4];
    const int output = e->row_values[gate];
    size_t pi;
    for (pi = 0; pi < pairs->len; ++pi) {
      const PairSelector *pair = &pairs->data[pi];
      const int fixed_a = pair->first < e->n;
      const int fixed_b = pair->second < e->n;
      const int first_a = fixed_a ? (int)((row >> pair->first) & 1u) : 0;
      const int first_b = fixed_b ? (int)((row >> pair->second) & 1u) : 0;
      const int last_a = fixed_a ? first_a : 1;
      const int last_b = fixed_b ? first_b : 1;
      const int wire_a =
          fixed_a ? 0 : e->row_values[pair->first - e->n];
      const int wire_b =
          fixed_b ? 0 : e->row_values[pair->second - e->n];
      int a, b;
      for (a = first_a; a <= last_a; ++a) {
        for (b = first_b; b <= last_b; ++b) {
          int condition[5];
          int clen = 0;
          condition[clen++] = -pair->variable;
          if (!fixed_a) condition[clen++] = a ? -wire_a : wire_a;
          if (!fixed_b) condition[clen++] = b ? -wire_b : wire_b;
          if (a == 0 && b == 0) {
            condition[clen++] = -output;
            rc = enc_clause(e, condition, (size_t)clen);
            if (rc != 0) return rc;
            continue;
          }
          if (e->truth_table_ops) {
            const int value = ops[(a | (b << 1)) - 1];
            condition[clen++] = -value;
            condition[clen++] = output;
            rc = enc_clause(e, condition, (size_t)clen);
            if (rc != 0) return rc;
            condition[clen - 2] = value;
            condition[clen - 1] = -output;
            rc = enc_clause(e, condition, (size_t)clen);
            if (rc != 0) return rc;
            continue;
          }
          {
            const int prefix = clen;
            int op;
            for (op = 0; op < 4; ++op) {
              clen = prefix;
              condition[clen++] = -ops[op];
              condition[clen++] =
                  op_value_of(op, a, b) ? output : -output;
              rc = enc_clause(e, condition, (size_t)clen);
              if (rc != 0) return rc;
            }
          }
        }
      }
    }
  }
  {
    const int output = e->row_values[e->budget - 1];
    const int target = e->truth[row] != 0;
    if (e->inverter == 0) {
      const int normalized = target != e->fixed_output_phase;
      rc = enc_clause1(e, normalized ? output : -output);
      if (rc != 0) return rc;
    } else if (target) {
      rc = enc_clause2(e, output, e->inverter);
      if (rc != 0) return rc;
      rc = enc_clause2(e, -output, -e->inverter);
      if (rc != 0) return rc;
    } else {
      rc = enc_clause2(e, -output, e->inverter);
      if (rc != 0) return rc;
      rc = enc_clause2(e, output, -e->inverter);
      if (rc != 0) return rc;
    }
  }
  /* finish_row (synthesis.cpp:2226-2230): flush the pending batch
   * before recording this row's clause offset / variable count. */
  rc = enc_flush_clauses(e);
  if (rc != 0) return rc;
  rc = intvec_push(&e->clause_offsets, (int)e->clause_count);
  if (rc != 0) return enc_fail(e, rc, "out of memory");
  rc = intvec_push(&e->round_variables, e->solver->variable_count);
  if (rc != 0) return enc_fail(e, rc, "out of memory");
  return 0;
}

static void enc_shuffle(Enc *e, int *rows, size_t count) {
  size_t i;
  if (count < 2) return;
  for (i = count - 1; i > 0; --i) {
    const size_t j = (size_t)(cf_mt64_next(&e->rng) % (uint64_t)(i + 1));
    const int tmp = rows[i];
    rows[i] = rows[j];
    rows[j] = tmp;
  }
}

static int enc_diversify_rows(Enc *e, int *rows, size_t count,
                              size_t limit_in) {
  const size_t limit = limit_in < count ? limit_in : count;
  int classes[2] = {0, 0};
  size_t i, j;
  if (limit == 0) return 0;
  for (i = 0; i < e->row_order.len; ++i) classes[e->truth[e->row_order.data[i]]]++;
  if (!e->nearest) {
    e->nearest = (uint8_t *)malloc(e->rows ? e->rows : 1);
    if (!e->nearest) return enc_fail(e, -2, "out of memory");
  }
  for (i = 0; i < count; ++i) {
    const int row = rows[i];
    int distance = e->n + 1;
    for (j = 0; j < e->row_order.len; ++j) {
      const int d =
          popcount_u32((uint32_t)(row ^ e->row_order.data[j]));
      if (d < distance) distance = d;
      if (distance == 1) break;
    }
    e->nearest[row] = (uint8_t)distance;
  }
  for (i = 0; i < limit; ++i) {
    size_t best = i;
    int best_score = -1;
    for (j = i; j < count; ++j) {
      const int row = rows[j];
      int distance = e->nearest[row];
      int label, score;
      if (i > 0 && distance > 1) {
        const int d = popcount_u32((uint32_t)(row ^ rows[i - 1]));
        if (d < distance) distance = d;
        e->nearest[row] = (uint8_t)distance;
      }
      label = e->truth[row];
      score = 2 * distance + (classes[label] <= classes[1 - label] ? 1 : 0);
      if (score > best_score || (score == best_score && row < rows[best])) {
        best = j;
        best_score = score;
      }
    }
    {
      const int tmp = rows[i];
      rows[i] = rows[best];
      rows[best] = tmp;
    }
    classes[e->truth[rows[i]]]++;
  }
  return 0;
}

static double entropy_of(int zero, int one) {
  const int total = zero + one;
  double value = 0.0;
  int counts[2];
  int k;
  if (total == 0) return 0.0;
  counts[0] = zero;
  counts[1] = one;
  for (k = 0; k < 2; ++k) {
    double p;
    if (!counts[k]) continue;
    p = (double)counts[k] / (double)total;
    value -= p * log2(p);
  }
  return value;
}

static int enc_build_row_features(Enc *e) {
  size_t i, r;
  int input;
  if (e->features_built) return 0;
  e->feature_count = (size_t)(1 + 2 * e->n);
  e->row_features =
      (uint8_t *)malloc((e->rows ? e->rows : 1) * e->feature_count);
  if (!e->row_features) return enc_fail(e, -2, "out of memory");
  for (r = 0; r < e->rows * e->feature_count; ++r) e->row_features[r] = 2;
  for (i = 0; i < e->eligible_count; ++i) {
    const int row = e->eligible[i];
    uint8_t *values = e->row_features + (size_t)row * e->feature_count;
    values[0] = e->truth[row];
    for (input = 0; input < e->n; ++input) {
      const int neighbor = row ^ (1 << input);
      values[1 + input] = (uint8_t)((row >> input) & 1u);
      if (e->care[neighbor])
        values[1 + e->n + input] =
            (uint8_t)(e->truth[row] != e->truth[neighbor]);
    }
  }
  e->features_built = 1;
  return 0;
}

static int enc_observe_row(const Enc *e, int counts[33][3], int row) {
  const uint8_t *values = e->row_features + (size_t)row * e->feature_count;
  size_t f;
  for (f = 0; f < e->feature_count; ++f) counts[f][values[f]]++;
  return 0;
}

static int enc_select_information_gain_rows(Enc *e, int *rows, size_t count,
                                            size_t limit_in) {
  const size_t limit = limit_in < count ? limit_in : count;
  int counts[33][3];
  double gains[33][3];
  size_t i, j, f;
  int rc;
  if (limit == 0 || count == 0) return 0;
  rc = enc_build_row_features(e);
  if (rc != 0) return rc;
  memset(counts, 0, sizeof(counts));
  for (i = 0; i < e->row_order.len; ++i)
    enc_observe_row(e, counts, e->row_order.data[i]);
  for (i = 0; i < limit; ++i) {
    size_t best = i;
    double best_gain = -HUGE_VAL;
    size_t ties = 0;
    for (f = 0; f < e->feature_count; ++f) {
      const double before = entropy_of(counts[f][0], counts[f][1]);
      gains[f][0] = entropy_of(counts[f][0] + 1, counts[f][1]) - before;
      gains[f][1] = entropy_of(counts[f][0], counts[f][1] + 1) - before;
      gains[f][2] = 0.0;
    }
    for (j = i; j < count; ++j) {
      const uint8_t *values =
          e->row_features + (size_t)rows[j] * e->feature_count;
      double gain = 0.0;
      for (f = 0; f < e->feature_count; ++f) gain += gains[f][values[f]];
      if (gain > best_gain) {
        best = j;
        best_gain = gain;
        ties = 1;
      } else if (gain == best_gain) {
        ++ties;
        if ((cf_mt64_next(&e->rng) % (uint64_t)ties) == 0) best = j;
      }
    }
    {
      const int tmp = rows[i];
      rows[i] = rows[best];
      rows[best] = tmp;
    }
    enc_observe_row(e, counts, rows[i]);
  }
  return 0;
}

static int enc_model_true(Enc *e, const int32_t *model, size_t len,
                          int variable) {
  if (variable <= 0 || (size_t)variable > len) {
    enc_fail(e, -1, "model omits an SSV selector");
    return -1;
  }
  return model[variable - 1] > 0;
}

static int enc_decode_model(Enc *e, CsGate **gates_out, int *output_node,
                            int *output_inverted) {
  size_t model_len = 0;
  const int32_t *model = cf_model(e->solver, &model_len);
  CsGate *gates;
  int gate;
  if (!model && model_len == 0) {
    /* model accessor returns the (possibly empty) buffer; an SAT solve
     * always sizes it, so emptiness here is an internal failure. */
    return enc_fail(e, -1, "model omits an SSV selector");
  }
  gates = (CsGate *)malloc(sizeof(CsGate) * (size_t)e->budget);
  if (!gates) return enc_fail(e, -2, "out of memory");
  for (gate = 0; gate < e->budget; ++gate) {
    const PairVec *pairs = &e->pairs[gate];
    const int *ops = &e->ops[gate * 4];
    const PairSelector *selected_pair = NULL;
    int selected_op = -1;
    size_t k;
    int rc;
    for (k = 0; k < pairs->len; ++k) {
      rc = enc_model_true(e, model, model_len, pairs->data[k].variable);
      if (rc < 0) { free(gates); return -1; }
      if (rc) {
        if (selected_pair) {
          free(gates);
          return enc_fail(e, -1, "multiple fanin pairs selected");
        }
        selected_pair = &pairs->data[k];
      }
    }
    if (e->truth_table_ops) {
      const int b0 = enc_model_true(e, model, model_len, ops[0]);
      const int b1 = enc_model_true(e, model, model_len, ops[1]);
      if (b0 < 0 || b1 < 0) { free(gates); return -1; }
      selected_op = b0 + 2 * b1;
    } else {
      int op;
      for (op = 0; op < 4; ++op) {
        rc = enc_model_true(e, model, model_len, ops[op]);
        if (rc < 0) { free(gates); return -1; }
        if (rc) {
          if (selected_op >= 0) {
            free(gates);
            return enc_fail(e, -1, "multiple operators selected");
          }
          selected_op = op;
        }
      }
    }
    if (!selected_pair || selected_op < 0) {
      free(gates);
      return enc_fail(e, -1,
                      "model violates the exactly-one SSV constraints");
    }
    gates[gate].truth_table = gate_truth_table_of(selected_op);
    gates[gate].fanin0 = selected_pair->first;
    gates[gate].fanin1 = selected_pair->second;
  }
  if (e->inverter == 0) {
    *output_inverted = e->fixed_output_phase;
  } else {
    const int inverted =
        enc_model_true(e, model, model_len, e->inverter);
    if (inverted < 0) { free(gates); return -1; }
    *output_inverted = inverted;
  }
  *output_node = e->n + e->budget - 1;
  *gates_out = gates;
  return 0;
}

static void enc_free(Enc *e) {
  int gate;
  size_t i;
  if (e->pairs) {
    for (gate = 0; gate < e->budget; ++gate) free(e->pairs[gate].data);
    free(e->pairs);
  }
  free(e->ops);
  free(e->eligible);
  free(e->row_active);
  free(e->row_first_variable);
  intvec_free(&e->row_order);
  intvec_free(&e->counterexample_rows);
  intvec_free(&e->clause_offsets);
  intvec_free(&e->round_variables);
  for (i = 0; i < e->cnf_count; ++i) free(e->cnf[i].lits);
  free(e->cnf);
  for (i = 0; i < e->pending_count; ++i) free(e->pending[i].lits);
  free(e->pending);
  intvec_free(&e->replay_rows);
  free(e->replay_selected);
  free(e->nearest);
  free(e->row_features);
  free(e->row_values);
  free(e->row_arguments);
  free(e->prev_pair_prefix);
  cf_free(e->solver);
  e->solver = NULL;
}

static int enc_configure_solver(Enc *e) {
  CfOptions o = cf_options_library_default();
  const CsSearchOptions *opts = e->opts;
  int rc;
  o.reduce_policy = (CfReducePolicy)opts->reduce_policy;
  o.restart_policy = (CfRestartPolicy)opts->restart_policy;
  o.initial_polarity_positive = opts->initial_polarity_positive;
  o.vmtf = 0;
  o.reason_bumping = 0;
  o.blocking_literals = opts->blocking_literals;
  o.clause_minimization = opts->clause_minimization;
  o.clause_shrinking = opts->clause_shrinking;
  o.binary_strengthening = cf_options_library_default().binary_strengthening;
  o.arena_watch_order = 1;
  o.trail_reuse = 0;
  o.reduce_interval = opts->reduce_interval;
  o.reduce_increment = opts->reduce_increment;
  o.mode_switching = 0;
  o.mode_focused_vmtf = 1;
  o.mode_stable_only = 0;
  o.first_mode_phase_conflicts = 0;
  o.rephase_kissat = 0;
  o.clause_subsumption = opts->clause_subsumption;
  o.binary_implication_simplification =
      opts->binary_implication_simplification;
  o.seed = 0; /* the C++ encoder never seeds the solver RNG from --seed;
                 that seed drives CEGAR row shuffling only */
  o.cold_restart_interval = 0;
  o.conflict_limit = 0;
  o.propagation_limit = 0;
  o.phase_timing = 0;
  if (cf_configure(e->solver, &o) != CF_OK)
    return enc_fail(e, -2, "out of memory");
  cf_set_synthesis_branching(e->solver, opts->synthesis_branching != 0);
  /* Census/SOB env knobs (synthesis.cpp:440-466, after the synthesis-
   * branching setter in the C++ constructor). */
  rc = apply_census_sob_env(e->solver, e->errmsg, sizeof(e->errmsg));
  if (rc != 0) return rc;
  /* Proof recording (SYN-3): LRUP must be enabled before any clause,
   * DRUP likewise needs a complete (here: fresh) log; proof timing
   * gates the proof_record_ns scopes. Mirrors the C++ constructor
   * order (configure setters, then enable_lrup/set_proof_enabled,
   * then set_proof_timing). */
  if (opts->lrup_proof) {
    if (cf_enable_lrup(e->solver) != CF_OK)
      return enc_fail(e, -1,
                      "enable LRUP before adding clauses, without DRUP");
  } else if (cf_set_proof_enabled(e->solver, opts->produce_proof) != CF_OK) {
    return enc_fail(e, -1,
                    "cannot enable DRUP after learning or inprocessing "
                    "without a complete proof log");
  }
  cf_set_proof_timing(e->solver, opts->proof_timing != 0);
  /* cf_configure has no initial-order setter; the field is set before
   * any variable exists, mirroring Solver::set_initial_variable_order
   * call order in the C++ encoder constructor. */
  e->solver->initial_order = opts->initial_variable_order;
  return 0;
}

static int enc_init(Enc *e, int n, int budget, const uint8_t *truth,
                    const uint8_t *care, size_t rows,
                    const CsSearchOptions *opts) {
  int rc;
  size_t row;
  memset(e, 0, sizeof(*e));
  e->n = n;
  e->budget = budget;
  e->truth = truth;
  e->care = care;
  e->rows = rows;
  e->opts = opts;
  e->truth_table_ops = opts->truth_table_operators > 0 ||
                       (opts->truth_table_operators < 0 &&
                        !opts->base.monotone);
  e->keep_clauses = (opts->trace_cegar_cnf || opts->produce_proof) != 0;
  cf_mt64_seed(&e->rng, opts->seed);
  e->solver = cf_new();
  if (!e->solver) return enc_fail(e, -2, "out of memory");
  rc = enc_configure_solver(e);
  if (rc != 0) return rc;
  /* Constructor replay gate (synthesis.cpp:482-483), at the C++
   * insertion point so zero-gate minimum shortcuts never reach it. */
  if (!opts->cegar && opts->cegar_replay_count > 0)
    return enc_fail(e, -1, "CEGAR row replay requires CEGAR to be enabled");
  e->pairs = (PairVec *)calloc((size_t)budget, sizeof(PairVec));
  e->ops = (int *)calloc((size_t)budget * 4, sizeof(int));
  e->row_active = (uint8_t *)calloc(rows ? rows : 1, 1);
  e->replay_selected = (uint8_t *)calloc(rows ? rows : 1, 1);
  e->row_values = (int *)malloc(sizeof(int) * (size_t)budget);
  e->row_arguments = (int *)malloc(sizeof(int) * (size_t)budget * 2u);
  if (!e->pairs || !e->ops || !e->row_active || !e->replay_selected ||
      !e->row_values || !e->row_arguments)
    return enc_fail(e, -2, "out of memory");
  if (!care[0]) {
    e->inverter = enc_new_variable(e, CF_ROLE_AUXILIARY, -1, -1);
    if (e->inverter < 0) return -1;
    cf_mark_sob_extra_structural(e->solver, e->inverter); /* synthesis.cpp:488 */
    if (opts->base.monotone) {
      rc = enc_clause1(e, -e->inverter);
      if (rc != 0) return rc;
    }
  } else {
    e->fixed_output_phase = truth[0] != 0;
  }
  rc = enc_create_structural_variables(e);
  if (rc != 0) return rc;
  if (opts->first_gate_bounds) {
    rc = enc_exclude_first_gate_choices(e);
    if (rc != 0) return rc;
  }
  e->eligible = (int *)malloc(sizeof(int) * (rows ? rows : 1));
  if (!e->eligible) return enc_fail(e, -2, "out of memory");
  for (row = 0; row < rows; ++row) {
    if (care[row] && (row != 0 || e->inverter != 0))
      e->eligible[e->eligible_count++] = (int)row;
  }
  rc = enc_preallocate_simulation_variables(e);
  if (rc != 0) return rc;
  rc = enc_add_minimum_search_constraints(e);
  if (rc != 0) return rc;
  /* flush_clauses before the base counts freeze (synthesis.cpp:510). */
  rc = enc_flush_clauses(e);
  if (rc != 0) return rc;
  e->base_clause_count = (int)e->clause_count;
  e->base_variable_count = e->solver->variable_count;
  return 0;
}

static int copy_int_array(const int *src, size_t count, int **out) {
  int *copy = (int *)malloc(sizeof(int) * (count ? count : 1));
  if (!copy) return -2;
  if (count) memcpy(copy, src, count * sizeof(int));
  *out = copy;
  return 0;
}

/* Format a proof with the solver writers into a memory buffer (the
 * C++ non-retained path formats into a std::string; a tmpfile is the
 * portable FILE* equivalent). kind: 0 DRUP text, 1 LRUP text,
 * 2 LRUP binary. */
static int enc_capture_proof(Enc *e, int kind, char **out, size_t *out_len) {
  FILE *tmp = tmpfile();
  char perr[256];
  long size;
  char *buf;
  int ok;
  perr[0] = '\0';
  if (!tmp) return enc_fail(e, -2, "out of memory");
  if (kind == 0)
    ok = cf_write_drup(tmp, e->solver);
  else if (kind == 1)
    ok = cf_write_lrup(tmp, e->solver, perr, sizeof(perr));
  else
    ok = cf_write_lrup_binary(tmp, e->solver, perr, sizeof(perr));
  if (!ok) {
    fclose(tmp);
    return enc_fail(e, -1, perr[0]
                               ? perr
                               : (kind == 0 ? "cannot finish encoding proof"
                                            : "cannot finish encoding LRUP "
                                              "proof"));
  }
  if (fseek(tmp, 0, SEEK_END) != 0 || (size = ftell(tmp)) < 0 ||
      fseek(tmp, 0, SEEK_SET) != 0) {
    fclose(tmp);
    return enc_fail(e, -2, "out of memory");
  }
  buf = (char *)malloc((size_t)size + 1);
  if (!buf) {
    fclose(tmp);
    return enc_fail(e, -2, "out of memory");
  }
  if (size > 0 && fread(buf, 1, (size_t)size, tmp) != (size_t)size) {
    free(buf);
    fclose(tmp);
    return enc_fail(e, -2, "out of memory");
  }
  fclose(tmp);
  buf[size] = '\0';
  *out = buf;
  *out_len = (size_t)size;
  return 0;
}

/* Circuit-guided SAT assumptions (Astra B3): propose a candidate
 * circuit as temporary assumptions over the EXISTING encoding and
 * solve that unaltered CNF. No clause is added, removed or reordered,
 * so the budget CNF bytes/hash are unchanged; only solver trajectory
 * (search stats) and therefore the SAT witness identity may differ
 * from the sequential search (the Level-B divergence documented in
 * cs_synthesis.h). Verdicts, the optimal budget and witness validity
 * are invariant: a guided SAT model goes through the ordinary
 * decode + per-row simulation in enc_run, and a guided conditional
 * UNSAT is never reported - the caller reruns unrestricted.
 *
 * Candidate: an exclusive sum of disjoint degree-1/degree-2 monomials
 * (ANF coefficients by subset differences over the complete table;
 * the constant term stays with the encoder's fixed output phase,
 * which for a cared row 0 is exactly truth[0] == coeff[0]). Product
 * gates come first (op 0, AND), then XOR merges
 * (a & !b) | (!a & b) (ops 1, 2, 3), for a total of quadratic terms +
 * 3*(nonconstant terms - 1) gates; decline unless that equals the
 * budget exactly. The merge accumulator starts at the highest term
 * signal; for a pure parity (no products) it starts at input 1 so
 * later inputs enter in symmetry order (starting from the highest
 * input instead is symmetry-incompatible and timed out in the
 * prototype). Pair/operator literals are read back from the
 * encoder's own tables and verified against the candidate fanins, so
 * a remapped encoding declines rather than assuming wrong variables,
 * and the candidate itself is simulated over every row (encoder
 * gate semantics via gate_truth_table_of) before any literal is
 * emitted.
 *
 * Engagement - decline (today's search, unchanged) unless ALL hold:
 * sequential path (no cube split, no cube assumptions), exact
 * encoding (!cegar), full care on a complete 2..6-input table,
 * uncapped (conflict_budget == 0, so cap-sensitive UNKNOWN semantics
 * are preserved), no proof recording, native operator order
 * (operator_order_policy == 0), non-monotone basis, colex fanins,
 * no prefix-colex and no factored-mux gate semantics, and
 * budget <= 15 (at most 3 assumption literals per gate -> 45).
 * Declining is always safe; engaging is only a trajectory change. */
static size_t enc_guide_assumptions(const Enc *e, int32_t *out,
                                    size_t out_cap) {
  unsigned char coeff[64];
  int a[15], b[15], op[15], signals[6];
  CsGate candidate[15];
  int values[22]; /* n <= 6, budget <= 15 */
  unsigned used = 0;
  int gates = 0, count = 0, g;
  size_t len = 0, row;

  if (e->opts->cube_workers > 0 || e->cube_assumption_count != 0 ||
      e->n < 2 || e->n > 6 || e->rows != (size_t)(1u << e->n) ||
      e->opts->conflict_budget != 0 || e->opts->cegar != 0 ||
      e->opts->produce_proof != 0 || e->opts->base.monotone != 0 ||
      e->opts->base.operator_order_policy != 0 ||
      e->opts->colex_fanins == 0 || e->opts->prefix_colex != 0 ||
      e->opts->factored_mux != 0 || e->budget > 15 || e->budget < 1)
    return 0;
  for (row = 0; row < e->rows; ++row) {
    if (!e->care[row]) return 0; /* full care only */
    coeff[row] = e->truth[row] != 0;
  }
  /* Mobius inversion over GF(2): coeff = ANF coefficients. */
  {
    unsigned bit;
    for (bit = 1; bit < e->rows; bit <<= 1)
      for (row = 0; row < e->rows; ++row)
        if (row & bit) coeff[row] ^= coeff[row ^ bit];
  }
  for (row = 1; row < e->rows; ++row) {
    if (!coeff[row]) continue;
    if (used & row) return 0; /* overlapping supports: decline */
    used |= row;
    {
      int lo = -1, hi = -1, k;
      for (k = 0; k < e->n; ++k) {
        if (!(row & ((size_t)1 << k))) continue;
        if (lo < 0)
          lo = k;
        else if (hi < 0)
          hi = k;
        else
          return 0; /* degree > 2: decline */
      }
      if (hi < 0) {
        signals[count++] = lo;
      } else {
        if (gates >= 15) return 0;
        a[gates] = lo;
        b[gates] = hi;
        op[gates] = 0; /* AND */
        signals[count++] = e->n + gates++;
      }
    }
  }
  if (count < 2 || gates + 3 * (count - 1) != e->budget) return 0;
  {
    int high = 0, acc, i;
    for (i = 1; i < count; ++i)
      if (signals[i] > signals[high]) high = i;
    if (gates == 0) high = 1; /* pure parity: symmetry order */
    acc = signals[high];
    for (i = 0; i < count; ++i) {
      int t;
      if (i == high) continue;
      for (t = 1; t <= 2; ++t) { /* a&!b, then !a&b */
        if (gates >= 15) return 0;
        a[gates] = signals[i];
        b[gates] = acc;
        op[gates++] = t;
      }
      if (gates >= 15) return 0;
      a[gates] = e->n + gates - 2;
      b[gates] = e->n + gates - 1;
      op[gates] = 3; /* OR */
      acc = e->n + gates++;
    }
  }
  if (gates != e->budget) return 0;
  /* Self-check: simulate the candidate under encoder semantics with
   * the fixed output phase (output_inverted == coeff[0] == truth[0]
   * here, since row 0 is cared). Any mismatch declines. */
  for (g = 0; g < gates; ++g) {
    candidate[g].truth_table = gate_truth_table_of(op[g]);
    candidate[g].fanin0 = a[g];
    candidate[g].fanin1 = b[g];
  }
  for (row = 0; row < e->rows; ++row) {
    if (evaluate_row(e->n, candidate, (size_t)gates, e->n + gates - 1,
                     coeff[0], values, (unsigned)row) != e->truth[row])
      return 0;
  }
  /* Map to existing selector variables (colex index b*(b-1)/2 + a,
   * verified against the pair table) and operator variables. */
  for (g = 0; g < gates; ++g) {
    const size_t ix = (size_t)(b[g] * (b[g] - 1) / 2 + a[g]);
    PairSelector p;
    const int *vars;
    if (ix >= e->pairs[g].len) return 0;
    p = e->pairs[g].data[ix];
    if (p.first != a[g] || p.second != b[g]) return 0;
    if (p.variable < 1 || p.variable > e->solver->variable_count) return 0;
    vars = e->ops + g * 4;
    if (len + 3 > out_cap) return 0;
    out[len++] = p.variable;
    if (e->truth_table_ops) {
      const int lit0 = vars[0], lit1 = vars[1];
      if (lit0 < 1 || lit0 > e->solver->variable_count || lit1 < 1 ||
          lit1 > e->solver->variable_count)
        return 0;
      out[len++] = (op[g] & 1) ? lit0 : -lit0;
      out[len++] = (op[g] & 2) ? lit1 : -lit1;
    } else {
      const int lit = vars[op[g]];
      if (lit < 1 || lit > e->solver->variable_count) return 0;
      out[len++] = lit;
    }
  }
  return len;
}

static int enc_run(Enc *e, const int *seed_rows, size_t seed_count,
                   CsBudgetResult *result) {
  int reused_rows = 0;
  IntVec cared;
  IntVec failing;
  int *values = NULL;
  int rc = 0;
  size_t i;
  memset(&cared, 0, sizeof(cared));
  memset(&failing, 0, sizeof(failing));
  result->budget = e->budget;
  result->first_gate_choices_excluded = e->first_gate_excluded;
  result->first_gate_bounds_seconds = e->first_gate_seconds;
  enc_symmetry_flags(e, &result->symmetric_input_order_applied,
                     &result->signed_symmetry_order_applied,
                     &result->symmetry_options_proved_compatible);
  copy_method(result->method, sizeof(result->method), "sat");
  if (e->opts->cegar) {
    for (i = 0; i < seed_count; ++i) {
      const int row = seed_rows[i];
      if (row < 0 || (size_t)row >= e->rows || !e->care[row] ||
          (row == 0 && e->inverter == 0))
        continue;
      if (!e->row_active[row]) {
        rc = enc_add_row(e, row);
        if (rc != 0) goto done;
        ++reused_rows;
      }
    }
  }
  for (i = 0; i < e->eligible_count; ++i) {
    const int row = e->eligible[i];
    if (!e->row_active[row]) {
      rc = intvec_push(&cared, row);
      if (rc != 0) { rc = enc_fail(e, rc, "out of memory"); goto done; }
    }
  }
  /* CEGAR replay (synthesis.cpp:677-696): validate the explicit rows,
   * put the still-inactive ones first in listed order, then the rest
   * of the cared rows; replay_rows_ drives refinement priority below.
   * The shuffle/diverse/information-gain initial orderings all stand
   * aside while a replay list is present. */
  e->replay_rows.len = 0;
  e->replay_position = 0;
  if (e->opts->cegar_replay_count > 0) {
    IntVec ordered;
    uint8_t *seen;
    size_t ri;
    memset(&ordered, 0, sizeof(ordered));
    if (!e->opts->cegar_replay_rows) {
      rc = enc_fail(e, -1,
                    "CEGAR replay rows must be cared, nonredundant "
                    "assignments");
      goto done;
    }
    seen = (uint8_t *)calloc(e->rows ? e->rows : 1, 1);
    if (!seen) {
      rc = enc_fail(e, -2, "out of memory");
      goto done;
    }
    for (ri = 0; ri < e->opts->cegar_replay_count; ++ri) {
      const int row = e->opts->cegar_replay_rows[ri];
      if (row < 0 || (size_t)row >= e->rows || !e->care[row] ||
          (row == 0 && e->inverter == 0)) {
        free(seen);
        intvec_free(&ordered);
        rc = enc_fail(e, -1,
                      "CEGAR replay rows must be cared, nonredundant "
                      "assignments");
        goto done;
      }
      if (seen[row]) {
        free(seen);
        intvec_free(&ordered);
        rc = enc_fail(e, -1,
                      "CEGAR replay sequence contains a duplicate row");
        goto done;
      }
      seen[row] = 1;
      if (!e->row_active[row]) {
        rc = intvec_push(&e->replay_rows, row);
        if (rc == 0) rc = intvec_push(&ordered, row);
        if (rc != 0) {
          free(seen);
          intvec_free(&ordered);
          rc = enc_fail(e, rc, "out of memory");
          goto done;
        }
      }
    }
    for (i = 0; i < cared.len; ++i) {
      if (!seen[cared.data[i]]) {
        rc = intvec_push(&ordered, cared.data[i]);
        if (rc != 0) {
          free(seen);
          intvec_free(&ordered);
          rc = enc_fail(e, rc, "out of memory");
          goto done;
        }
      }
    }
    free(seen);
    free(cared.data);
    cared = ordered;
  }
  if (e->opts->cegar && e->opts->cegar_replay_count == 0 &&
      e->opts->cegar_row_policy == CS_CEGAR_ROW_RANDOM) {
    enc_shuffle(e, cared.data, cared.len);
  }
  {
    const int requested =
        e->opts->cegar_row_policy == CS_CEGAR_ROW_FIRST
            ? 1
            : e->opts->initial_rows;
    int initial_count;
    int idx;
    if (e->opts->cegar) {
      int want = requested - reused_rows;
      if (want < 0) want = 0;
      initial_count =
          want < (int)cared.len ? want : (int)cared.len;
    } else {
      initial_count = (int)cared.len;
    }
    if (e->opts->cegar && e->opts->cegar_replay_count == 0 &&
        e->opts->cegar_row_policy == CS_CEGAR_ROW_DIVERSE) {
      rc = enc_diversify_rows(e, cared.data, cared.len,
                              (size_t)initial_count);
      if (rc != 0) goto done;
    }
    if (e->opts->cegar && e->opts->cegar_replay_count == 0 &&
        e->opts->cegar_row_policy == CS_CEGAR_ROW_INFORMATION_GAIN) {
      rc = enc_select_information_gain_rows(e, cared.data, cared.len,
                                            (size_t)initial_count);
      if (rc != 0) goto done;
    }
    for (idx = 0; idx < initial_count; ++idx) {
      rc = enc_add_row(e, cared.data[idx]);
      if (rc != 0) goto done;
    }
    /* The first initial_count cared rows are the replay prefix. */
    e->replay_position =
        (size_t)initial_count < e->replay_rows.len
            ? (size_t)initial_count
            : e->replay_rows.len;
  }
  values = (int *)malloc(sizeof(int) * ((size_t)e->n + (size_t)e->budget + 1));
  if (!values) { rc = enc_fail(e, -2, "out of memory"); goto done; }
  for (;;) {
    int solve_result;
    CsGate *gates = NULL;
    int output_node = -1;
    int output_inverted = 0;
    size_t row;
    if (e->opts->conflict_budget) {
      const uint64_t used = e->solver->stats.conflicts;
      if (used >= e->opts->conflict_budget) {
        result->status = CS_AIG_UNKNOWN;
        break;
      }
      cf_set_limits(e->solver, e->opts->conflict_budget - used, 0);
    }
    {
      int32_t guide[45]; /* budget <= 15 gates, <= 3 literals each */
      const size_t guide_count =
          enc_guide_assumptions(e, guide, sizeof(guide) / sizeof(guide[0]));
      if (guide_count > 0) {
        /* Guided trial over the unaltered encoding. A UNSAT here is
         * conditional on the assumptions only (pruning clauses may
         * exclude the candidate) and never proves the budget
         * infeasible, so it reruns unrestricted - the exact fallback,
         * mirroring the Astra prototype. The assumption core is
         * deliberately not used for refinement or pruning: a core
         * subset is just a smaller conditional conflict, and the
         * unrestricted rerun decides with the existing solver state
         * (trial learned clauses are sound consequences; stats are
         * cumulative across trial + rerun, Level B). UNKNOWN is
         * rerun too (uncapped, this is an interrupt; the rerun
         * reports the same UNKNOWN). An invalid guide literal also
         * falls back rather than failing the search. A terminal
         * solver failure (< 0) propagates as before. CEGAR is
         * excluded by the guide guards, so refinement interaction is
         * nil: after a guided SAT the ordinary simulation decides,
         * and on the !cegar path every cared row is already encoded. */
        solve_result = cf_solve_with_assumptions(e->solver, guide,
                                                 guide_count);
        if (solve_result == CF_RESULT_UNSAT ||
            solve_result == CF_RESULT_UNKNOWN ||
            solve_result == CF_SOLVE_INVALID) {
          solve_result = cf_solve_with_assumptions(
              e->solver, (const int32_t *)e->cube_assumptions,
              e->cube_assumption_count);
        }
      } else {
        solve_result = cf_solve_with_assumptions(
            e->solver, (const int32_t *)e->cube_assumptions,
            e->cube_assumption_count);
      }
    }
    if (solve_result == CF_SOLVE_INVALID) {
      rc = enc_fail(e, -1, "solver rejected the (empty) assumption list");
      goto done;
    }
    if (solve_result < 0) {
      rc = enc_fail(e, -2, "out of memory");
      goto done;
    }
    if (solve_result == CF_RESULT_UNKNOWN) {
      result->status = CS_AIG_UNKNOWN;
      break;
    }
    if (solve_result == CF_RESULT_UNSAT) {
      result->status = CS_AIG_UNSAT;
      break;
    }
    rc = enc_decode_model(e, &gates, &output_node, &output_inverted);
    if (rc != 0) goto done;
    free(result->gates);
    result->gates = gates;
    result->gate_count = (size_t)e->budget;
    result->output_node = output_node;
    result->output_inverted = output_inverted;
    failing.len = 0;
    for (row = 0; row < e->rows; ++row) {
      int out_value;
      if (!e->care[row]) continue;
      out_value = evaluate_row(e->n, gates, (size_t)e->budget, output_node,
                               output_inverted, values, (unsigned)row);
      if (out_value != e->truth[row]) {
        rc = intvec_push(&failing, (int)row);
        if (rc != 0) { rc = enc_fail(e, rc, "out of memory"); goto done; }
      }
    }
    if (failing.len == 0) {
      result->status = CS_AIG_SAT;
      break;
    }
    if (!e->opts->cegar) {
      /* Unreachable when every cared row is encoded, but the C++ loop
       * would keep refining with the same policies; mirror it rather
       * than inventing a verdict. */
    }
    if (e->opts->cegar_row_policy == CS_CEGAR_ROW_RANDOM)
      enc_shuffle(e, failing.data, failing.len);
    {
      size_t batch = 1;
      IntVec selected;
      size_t chosen_count;
      const int replay = e->replay_position < e->replay_rows.len;
      memset(&selected, 0, sizeof(selected));
      if (e->opts->cegar_refinement == CS_CEGAR_REFINE_BATCH)
        batch = (size_t)(e->opts->cegar_batch_size > 1
                             ? e->opts->cegar_batch_size
                             : 1);
      else if (e->opts->cegar_refinement == CS_CEGAR_REFINE_ALL)
        batch = failing.len;
      else if (e->opts->cegar_refinement == CS_CEGAR_REFINE_ADAPTIVE) {
        const int adaptive = 1 + e->cegar_iterations / 2;
        const int capped = e->opts->cegar_batch_size < adaptive
                               ? e->opts->cegar_batch_size
                               : adaptive;
        batch = (size_t)(capped > 1 ? capped : 1);
      }
      if (batch > failing.len) batch = failing.len;
      /* Replay priority (synthesis.cpp:778-788): remaining replay rows
       * fill the batch first; counterexamples are then chosen from
       * rows not already replay-selected. */
      {
        if (replay)
          memset(e->replay_selected, 0, e->rows ? e->rows : 1);
        while (e->replay_position < e->replay_rows.len &&
               selected.len < batch) {
          const int replay_row = e->replay_rows.data[e->replay_position++];
          if (!e->row_active[replay_row]) {
            rc = intvec_push(&selected, replay_row);
            if (rc != 0) {
              rc = enc_fail(e, rc, "out of memory");
              intvec_free(&selected);
              goto done;
            }
            e->replay_selected[replay_row] = 1;
          }
        }
      }
      if (selected.len < batch &&
          e->opts->cegar_row_policy == CS_CEGAR_ROW_DIVERSE) {
        rc = enc_diversify_rows(e, failing.data, failing.len, batch);
        if (rc != 0) { intvec_free(&selected); goto done; }
      }
      if (selected.len < batch &&
          e->opts->cegar_row_policy ==
              CS_CEGAR_ROW_INFORMATION_GAIN) {
        rc = enc_select_information_gain_rows(e, failing.data, failing.len,
                                              batch);
        if (rc != 0) { intvec_free(&selected); goto done; }
      }
      for (i = 0; i < failing.len && selected.len < batch; ++i) {
        const int failing_row = failing.data[i];
        if (!e->row_active[failing_row] &&
            (!replay || !e->replay_selected[failing_row])) {
          rc = intvec_push(&selected, failing_row);
          if (rc != 0) {
            rc = enc_fail(e, rc, "out of memory");
            intvec_free(&selected);
            goto done;
          }
        }
      }
      chosen_count = selected.len;
      if (chosen_count == 0) {
        /* Defensive: every failing row is already active, which a
         * correct SAT model cannot produce. Fail instead of looping. */
        rc = enc_fail(e, -1, "CEGAR selected no new row");
        intvec_free(&selected);
        goto done;
      }
      for (i = 0; i < chosen_count; ++i) {
        const int chosen = selected.data[i];
        if (e->row_active[chosen]) {
          rc = enc_fail(e, -1,
                        "CEGAR selected a row already in the encoding");
          intvec_free(&selected);
          goto done;
        }
        if (replay) e->replay_selected[chosen] = 0;
        /* Replay-chosen rows are recorded as counterexamples only when
         * the model actually fails them (synthesis.cpp:801-807). */
        if (!replay ||
            evaluate_row(e->n, gates, (size_t)e->budget, output_node,
                         output_inverted, values, (unsigned)chosen) !=
                e->truth[chosen]) {
          rc = intvec_push(&e->counterexample_rows, chosen);
          if (rc != 0) {
            rc = enc_fail(e, rc, "out of memory");
            intvec_free(&selected);
            goto done;
          }
        }
        rc = enc_add_row(e, chosen);
        if (rc != 0) { intvec_free(&selected); goto done; }
      }
      intvec_free(&selected);
    }
    ++e->cegar_iterations;
  }
done:
  free(values);
  intvec_free(&cared);
  intvec_free(&failing);
  if (rc != 0) return rc;
  result->rows_added = (int)e->row_order.len;
  result->rows_reused = reused_rows;
  result->cegar_base_clause_count = e->base_clause_count;
  result->cegar_base_variables = e->base_variable_count;
  rc = copy_int_array(e->row_order.data, e->row_order.len,
                      &result->cegar_rows);
  if (rc != 0) return enc_fail(e, rc, "out of memory");
  result->cegar_row_count = e->row_order.len;
  rc = copy_int_array(e->counterexample_rows.data,
                      e->counterexample_rows.len,
                      &result->counterexample_rows);
  if (rc != 0) return enc_fail(e, rc, "out of memory");
  result->counterexample_count = e->counterexample_rows.len;
  result->cegar_clause_offsets = (size_t *)malloc(
      sizeof(size_t) * (e->clause_offsets.len ? e->clause_offsets.len : 1));
  if (!result->cegar_clause_offsets)
    return enc_fail(e, -2, "out of memory");
  for (i = 0; i < e->clause_offsets.len; ++i)
    result->cegar_clause_offsets[i] = (size_t)e->clause_offsets.data[i];
  rc = copy_int_array(e->round_variables.data, e->round_variables.len,
                      &result->cegar_round_variables);
  if (rc != 0) return enc_fail(e, rc, "out of memory");
  result->native_cardinality_used = 0;
  result->variables = e->solver->variable_count;
  result->clauses = (int)e->clause_count;
  result->stats = cf_stats_snapshot(e->solver); /* Solver::stats() copy */
  if (e->keep_clauses) {
    result->cnf = e->cnf;
    result->cnf_count = e->cnf_count;
    e->cnf = NULL;
    e->cnf_count = 0;
    e->cnf_cap = 0;
  }
  /* Proof artifacts (SYN-3): mirror synthesis.cpp run() - retained
   * LRUP refutation when requested, else formatted LRUP/DRUP text;
   * proof_format_seconds only under proof_timing + produce + UNSAT. */
  if (e->opts->produce_proof || e->opts->trace_cegar_cnf) {
    const uint64_t format_begin = e->opts->proof_timing ? cf_now_ns() : 0;
    if (e->opts->lrup_proof && e->opts->lrup_retain_steps &&
        result->status == CS_AIG_UNSAT) {
      CfLrupLog *log;
      char perr[256];
      if (e->solver->input_clause_count != (uint64_t)result->cnf_count)
        return enc_fail(e, -1,
                        "LRUP input clauses differ from the exported CNF");
      log = (CfLrupLog *)malloc(sizeof(CfLrupLog));
      if (!log) return enc_fail(e, -2, "out of memory");
      cf_lrup_log_init(log);
      perr[0] = '\0';
      if (!cf_take_lrup_refutation(e->solver, log, perr, sizeof(perr))) {
        cf_lrup_log_free(log);
        free(log);
        return enc_fail(e, -1, perr[0] ? perr
                                       : "no complete LRUP refutation is "
                                         "available");
      }
      result->lrup_steps = log;
    } else if (e->opts->lrup_proof && result->status == CS_AIG_UNSAT) {
      if (e->opts->lrup_binary_proof) {
        rc = enc_capture_proof(e, 2, &result->lrup_binary,
                               &result->lrup_binary_len);
      } else {
        rc = enc_capture_proof(e, 1, &result->lrup, &result->lrup_len);
      }
      if (rc != 0) return rc;
    } else if (e->opts->produce_proof && !e->opts->lrup_proof) {
      rc = enc_capture_proof(e, 0, &result->drup, &result->drup_len);
      if (rc != 0) return rc;
    }
    if (e->opts->proof_timing && e->opts->produce_proof &&
        result->status == CS_AIG_UNSAT)
      result->proof_format_seconds =
          (double)(cf_now_ns() - format_begin) / 1000000000.0;
  }
  return 0;
}

/* ------------------------------------------------------------------ */
/* Explicit cube split (Phase 11 synth slice, v1 static partition).    */
/* Mirrors upstream solve_budget_cubes (synthesis.cpp:2712) stripped   */
/* to the static core: depth-d product over the LAST d gates' fanin-   */
/* pair selectors (upstream cube_depth semantics; restrict_to_cube,    */
/* synthesis.cpp:544-552), a shared atomic next-cube queue (cube_at    */
/* order, synthesis.cpp:2818-2829 - identity for depth <= 2, deeper    */
/* digits folded first beyond that; cube_hard_first reversal omitted), */
/* one reused Enc (own CfSolver via cf_new) per cf_thread worker,      */
/* first SAT wins (live solvers interrupted via cf_solver_interrupt),  */
/* all cubes UNSAT => budget UNSAT. Deliberately absent vs upstream:   */
/* adaptive splitting, core-skip, clause sharing, certificates/proof  */
/* modes (refused in validate_search_options). Stats merge mirrors    */
/* upstream merge_cube (synthesis.cpp:3101-3116): cubes_solved and     */
/* sum/max cube seconds per finished cube, rows/variables/clauses =   */
/* max, CEGAR/counterexample rows = union, solver stats = sum of       */
/* per-worker cumulative stats added once at retire (upstream          */
/* `latest`, synthesis.cpp:2992-3034); the SAT winner keeps its own    */
/* rows/variables/clauses but takes the merged stats                   */
/* (synthesis.cpp:3349-3360). With no core-skip and no adaptive        */
/* splitting every cube must finish for an UNSAT verdict, so           */
/* cubes_solved is exactly the cube product on UNSAT budgets; on SAT   */
/* budgets it (and the witness identity) is schedule-dependent.        */
/* A conflict budget, when set, applies per reused worker encoding     */
/* cumulatively through enc_run (the upstream reuse accounting); an    */
/* UNKNOWN cube leaves the budget UNKNOWN unless another cube wins.    */
/* ------------------------------------------------------------------ */

/* Cube product cap: upstream kMaxCubes = kMaxCertificateCubes = 2^18
 * (certificates/cube_certificate.hpp:17, synthesis.cpp:2584). */
#define CS_CUBE_PRODUCT_LIMIT 262144LL

/* Hardware thread count for the cube worker clamp (upstream
 * clamped_worker_count, synthesis.cpp:2460-2467: hardware report,
 * 64 when it reports 0). csynth-local query because cf_thread has no
 * hardware helper: sched_getaffinity on Linux (affinity-aware, so
 * taskset/cgroup limits are honored), GetSystemInfo on Windows
 * (system-wide logical processors; process affinity is not consulted
 * there). A failed/zero query falls back to sysconf(_SC_NPROCESSORS_ONLN)
 * (POSIX) and finally to the upstream 64 cap. */
static int cube_hardware_workers(void) {
  unsigned count = 0;
#if defined(_WIN32)
  {
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    count = info.dwNumberOfProcessors;
  }
#else
  {
    cpu_set_t set;
    if (sched_getaffinity(0, sizeof(set), &set) == 0) {
      int n = CPU_COUNT(&set);
      if (n > 0) count = (unsigned)n;
    }
    if (count == 0) {
      long online = sysconf(_SC_NPROCESSORS_ONLN);
      if (online > 0) count = (unsigned)online;
    }
  }
#endif
  if (count == 0) count = 64; /* upstream hardware==0 cap */
  if (count > (unsigned)INT_MAX) count = (unsigned)INT_MAX;
  return (int)count;
}

typedef struct {
  int n;
  int budget;
  const uint8_t *truth;
  const uint8_t *care;
  size_t rows;
  const CsSearchOptions *options;
  const int *seed_rows;
  size_t seed_count;
  int depth;
  long long total;
  int *group_sizes;      /* [depth], last gate first */
  int **group_selectors; /* [depth][group_sizes[g]] */
  CfMutex *mutex;
  CfAtomicFlag stop;
  CfAtomicI64 next_cube;
  CfSolver **live; /* under mutex */
  size_t live_count;
  size_t live_cap;
  long long cubes_solved; /* under mutex */
  double sum_seconds;
  double max_seconds;
  uint64_t queue_empty_ns; /* under mutex; 0 = not stamped yet */
  int rows_added;
  int rows_reused;
  int variables;
  int clauses;
  CfStats stats; /* under mutex */
  IntVec cegar_rows;
  uint8_t *cegar_seen;
  IntVec counter_rows;
  uint8_t *counter_seen;
  int have_winner;
  CsBudgetResult winner;
  int unknown;
  int have_error;
  int error_rc;
  char error_msg[512];
} CubeShared;

typedef struct {
  CubeShared *shared;
} CubeWorkerArg;

/* Caller holds shared->mutex. */
static void cube_stop_locked(CubeShared *sh) {
  size_t i;
  cf_atomic_flag_store(&sh->stop, true);
  if (sh->queue_empty_ns == 0) sh->queue_empty_ns = cf_now_ns();
  for (i = 0; i < sh->live_count; ++i) cf_solver_interrupt(sh->live[i]);
}

/* Caller holds shared->mutex. */
static void cube_record_error_locked(CubeShared *sh, int rc, const char *msg) {
  if (!sh->have_error) {
    sh->have_error = 1;
    sh->error_rc = rc;
    snprintf(sh->error_msg, sizeof(sh->error_msg), "%s",
             msg && msg[0] ? msg : "out of memory");
  }
  cube_stop_locked(sh);
}

static long long cube_product_capped(const int *sizes, int depth,
                                     long long limit) {
  long long product = 1;
  int g;
  for (g = 0; g < depth; ++g) {
    product *= (long long)sizes[g];
    if (product > limit) return limit + 1;
  }
  return product;
}

/* Upstream cube_at (synthesis.cpp:2818): identity for depth <= 2; for
 * deeper splits fold deeper digits fastest so depth-2 prefixes stay
 * together. (cube_hard_first reversal omitted in v1.) */
static long long cube_at_position(const CubeShared *sh, long long position) {
  long long suffix = 0;
  int g;
  if (sh->depth <= 2) return position;
  for (g = sh->depth; g-- > 2;) {
    suffix = suffix * (long long)sh->group_sizes[g] +
             position % (long long)sh->group_sizes[g];
    position /= (long long)sh->group_sizes[g];
  }
  return position + suffix * (long long)sh->group_sizes[0] *
                          (long long)sh->group_sizes[1];
}

static void *cube_worker_main(void *argp) {
  CubeWorkerArg *arg = (CubeWorkerArg *)argp;
  CubeShared *sh = arg->shared;
  Enc enc;
  int *assumptions = NULL;
  int rc;
  size_t i;
  memset(&enc, 0, sizeof(enc));
  rc = enc_init(&enc, sh->n, sh->budget, sh->truth, sh->care, sh->rows,
                sh->options);
  if (rc != 0) {
    (void)cf_mutex_lock(sh->mutex);
    cube_record_error_locked(sh, rc,
                             enc.errmsg[0] ? enc.errmsg : "out of memory");
    (void)cf_mutex_unlock(sh->mutex);
    enc_free(&enc);
    return NULL;
  }
  assumptions =
      (int *)malloc(sizeof(int) * (size_t)(sh->depth > 0 ? sh->depth : 1));
  (void)cf_mutex_lock(sh->mutex);
  if (!assumptions) {
    cube_record_error_locked(sh, -2, "out of memory");
  } else if (cf_atomic_flag_load(&sh->stop)) {
    /* Stopped before registration: nothing to interrupt. */
  } else {
    if (sh->live_count == sh->live_cap) {
      size_t cap = sh->live_cap ? sh->live_cap * 2 : 16;
      CfSolver **next =
          (CfSolver **)realloc(sh->live, cap * sizeof(CfSolver *));
      if (!next) {
        cube_record_error_locked(sh, -2, "out of memory");
      } else {
        sh->live = next;
        sh->live_cap = cap;
      }
    }
    if (!sh->have_error) sh->live[sh->live_count++] = enc.solver;
  }
  (void)cf_mutex_unlock(sh->mutex);
  if (assumptions && !cf_atomic_flag_load(&sh->stop)) {
    for (;;) {
      long long position, index;
      CsBudgetResult cres;
      uint64_t begin;
      double seconds;
      int alloc_failed = 0;
      if (cf_atomic_flag_load(&sh->stop)) break;
      position = (long long)cf_atomic_i64_fetch_add(&sh->next_cube, 1);
      if (position >= sh->total) {
        (void)cf_mutex_lock(sh->mutex);
        if (sh->queue_empty_ns == 0) sh->queue_empty_ns = cf_now_ns();
        (void)cf_mutex_unlock(sh->mutex);
        break;
      }
      index = cube_at_position(sh, position);
      for (i = 0; i < (size_t)sh->depth; ++i) {
        const long long size = (long long)sh->group_sizes[i];
        assumptions[i] = sh->group_selectors[i][(size_t)(index % size)];
        index /= size;
      }
      enc.cube_assumptions = assumptions;
      enc.cube_assumption_count = (size_t)sh->depth;
      cf_clear_interrupt(enc.solver);
      memset(&cres, 0, sizeof(cres));
      cres.output_node = -1;
      copy_method(cres.method, sizeof(cres.method), "sat");
      begin = cf_now_ns();
      rc = enc_run(&enc, sh->seed_rows, sh->seed_count, &cres);
      seconds = (double)(cf_now_ns() - begin) / 1000000000.0;
      if (rc != 0) {
        (void)cf_mutex_lock(sh->mutex);
        cube_record_error_locked(sh, rc,
                                 enc.errmsg[0] ? enc.errmsg : "out of memory");
        (void)cf_mutex_unlock(sh->mutex);
        cs_budget_result_clear(&cres);
        break;
      }
      (void)cf_mutex_lock(sh->mutex);
      ++sh->cubes_solved;
      sh->sum_seconds += seconds;
      if (seconds > sh->max_seconds) sh->max_seconds = seconds;
      if (cres.rows_added > sh->rows_added) sh->rows_added = cres.rows_added;
      if (cres.rows_reused > sh->rows_reused)
        sh->rows_reused = cres.rows_reused;
      if (cres.variables > sh->variables) sh->variables = cres.variables;
      if (cres.clauses > sh->clauses) sh->clauses = cres.clauses;
      for (i = 0; i < cres.cegar_row_count && !alloc_failed; ++i) {
        const int row = cres.cegar_rows[i];
        if (row >= 0 && (size_t)row < sh->rows && !sh->cegar_seen[row]) {
          sh->cegar_seen[row] = 1;
          if (intvec_push(&sh->cegar_rows, row) != 0) alloc_failed = 1;
        }
      }
      for (i = 0; i < cres.counterexample_count && !alloc_failed; ++i) {
        const int row = cres.counterexample_rows[i];
        if (row >= 0 && (size_t)row < sh->rows && !sh->counter_seen[row]) {
          sh->counter_seen[row] = 1;
          if (intvec_push(&sh->counter_rows, row) != 0) alloc_failed = 1;
        }
      }
      if (alloc_failed) {
        cube_record_error_locked(sh, -2, "out of memory");
        cs_budget_result_clear(&cres);
      } else if (cres.status == CS_AIG_SAT && !sh->have_winner) {
        sh->winner = cres;
        memset(&cres, 0, sizeof(cres));
        sh->have_winner = 1;
        cube_stop_locked(sh);
      } else {
        if (cres.status == CS_AIG_UNKNOWN &&
            !cf_atomic_flag_load(&sh->stop))
          sh->unknown = 1;
        cs_budget_result_clear(&cres);
      }
      (void)cf_mutex_unlock(sh->mutex);
      if (alloc_failed) break;
    }
  }
  /* Retire: add this worker's cumulative solver stats once (upstream
   * `latest` at retire), mirroring per-cube stats of the result copy. */
  (void)cf_mutex_lock(sh->mutex);
  if (enc.solver) {
    CfStats snap = cf_stats_snapshot(enc.solver);
    cf_stats_add(&sh->stats, &snap);
  }
  for (i = 0; i < sh->live_count; ++i) {
    if (sh->live[i] == enc.solver) {
      sh->live[i] = sh->live[sh->live_count - 1];
      --sh->live_count;
      break;
    }
  }
  (void)cf_mutex_unlock(sh->mutex);
  free(assumptions);
  enc.cube_assumptions = NULL;
  enc.cube_assumption_count = 0;
  enc_free(&enc);
  return NULL;
}

static int solve_budget_cubes(int n, const uint8_t *truth,
                              const uint8_t *care, size_t rows, int budget,
                              const CsSearchOptions *options,
                              const int *seed_rows, size_t seed_count,
                              CsBudgetResult *out, char *err,
                              size_t err_cap) {
  CubeShared sh;
  Enc probe;
  int rc = 0;
  int depth;
  int alloc_depth = 0;
  long long workers_ll;
  int workers, created = 0, w;
  CfThread **threads = NULL;
  CubeWorkerArg *args = NULL;
  int sym_applied = 0, signed_applied = 0, sym_compatible = 0;
  int first_gate_excluded = 0;
  double first_gate_seconds = 0.0;
  int base_clauses = 0;
  int base_variables = 0;
  double tail_seconds = 0.0;

  if (budget <= 0) {
    rc = set_err(err, err_cap, "positive gate budget required");
    return rc;
  }

  memset(&sh, 0, sizeof(sh));
  memset(&probe, 0, sizeof(probe));
  sh.n = n;
  sh.budget = budget;
  sh.truth = truth;
  sh.care = care;
  sh.rows = rows;
  sh.options = options;
  sh.seed_rows = seed_rows;
  sh.seed_count = seed_count;
  sh.winner.output_node = -1;
  copy_method(sh.winner.method, sizeof(sh.winner.method), "sat");

  rc = enc_init(&probe, n, budget, truth, care, rows, options);
  if (rc != 0) {
    set_err(err, err_cap, probe.errmsg[0] ? probe.errmsg : "out of memory");
    enc_free(&probe);
    return rc == -1 ? -1 : -2;
  }
  enc_symmetry_flags(&probe, &sym_applied, &signed_applied, &sym_compatible);
  first_gate_excluded = probe.first_gate_excluded;
  first_gate_seconds = probe.first_gate_seconds;
  base_clauses = probe.base_clause_count;
  base_variables = probe.base_variable_count;
  /* Upstream depth policy: max(1, cube_depth), lowered until the cube
   * product fits kMaxCubes (synthesis.cpp:2738,2772-2775). Gates are
   * taken last-first; a depth past the budget covers every gate. */
  depth = options->cube_depth < 1 ? 1 : options->cube_depth;
  if (depth > budget) depth = budget;
  alloc_depth = depth;
  sh.depth = depth;
  sh.group_sizes = (int *)calloc((size_t)depth, sizeof(int));
  sh.group_selectors = (int **)calloc((size_t)depth, sizeof(int *));
  if (!sh.group_sizes || !sh.group_selectors) rc = -2;
  for (w = 0; rc == 0 && w < depth; ++w) {
    const PairVec *pv = &probe.pairs[budget - 1 - w];
    size_t k;
    sh.group_sizes[w] = (int)pv->len;
    sh.group_selectors[w] =
        (int *)malloc(sizeof(int) * (pv->len ? pv->len : 1));
    if (!sh.group_selectors[w]) {
      rc = -2;
      break;
    }
    for (k = 0; k < pv->len; ++k)
      sh.group_selectors[w][k] = pv->data[k].variable;
  }
  while (rc == 0 && depth > 1 &&
         cube_product_capped(sh.group_sizes, depth,
                             CS_CUBE_PRODUCT_LIMIT) > CS_CUBE_PRODUCT_LIMIT)
    --depth;
  if (rc == 0 && cube_product_capped(sh.group_sizes, depth,
                                     CS_CUBE_PRODUCT_LIMIT) >
                    CS_CUBE_PRODUCT_LIMIT) {
    /* Depth-1 product alone exceeds the cap (upstream throw,
     * synthesis.cpp:2804-2805); the probe is freed just below. */
    set_err(err, err_cap,
            "cube split: depth-1 cube count exceeds the limit");
    rc = -1;
  }
  if (rc == 0 && cube_product_capped(sh.group_sizes, depth,
                                     CS_CUBE_PRODUCT_LIMIT) == 0) {
    /* Degenerate split (a split gate with no fanin pairs, e.g. n < 2
     * budgets whose first gates have empty exactly-one clauses): the
     * uncubed encoding already decides the budget, so run the probe
     * sequentially - exactly solve_budget_single's path. */
    rc = enc_run(&probe, seed_rows, seed_count, out);
    if (rc != 0) {
      if (probe.errmsg[0] == '\0')
        snprintf(probe.errmsg, sizeof(probe.errmsg), "%s", "out of memory");
      set_err(err, err_cap, probe.errmsg);
      rc = rc == -1 ? -1 : -2;
    }
    if (sh.group_selectors) {
      for (w = 0; w < alloc_depth; ++w) free(sh.group_selectors[w]);
      free(sh.group_selectors);
    }
    free(sh.group_sizes);
    enc_free(&probe);
    return rc;
  }
  enc_free(&probe);
  if (rc == 0) {
    sh.depth = depth;
    sh.total = cube_product_capped(sh.group_sizes, depth,
                                   CS_CUBE_PRODUCT_LIMIT);
    if (sh.total <= 0) rc = -1;
  }
  if (rc == 0) {
    sh.cegar_seen = (uint8_t *)calloc(rows ? rows : 1, 1);
    sh.counter_seen = (uint8_t *)calloc(rows ? rows : 1, 1);
    if (!sh.cegar_seen || !sh.counter_seen) rc = -2;
  }
  if (rc == 0 && !cf_mutex_create(&sh.mutex)) rc = -2;
  if (rc == 0) {
    cf_atomic_flag_init(&sh.stop);
    cf_atomic_i64_init(&sh.next_cube, 0);
    /* Workers: explicit request clamped to the hardware thread count
     * and to the cube count (upstream clamped_worker_count +
     * min(cubes), synthesis.cpp:2460-2467,2807-2808). */
    workers_ll = (long long)options->cube_workers;
    {
      const long long hw = (long long)cube_hardware_workers();
      if (workers_ll > hw) workers_ll = hw;
    }
    if (workers_ll > sh.total) workers_ll = sh.total;
    workers = workers_ll < 1 ? 1 : (int)workers_ll;
    threads = (CfThread **)calloc((size_t)workers, sizeof(CfThread *));
    args = (CubeWorkerArg *)calloc((size_t)workers, sizeof(CubeWorkerArg));
    if (!threads || !args) rc = -2;
    for (w = 0; rc == 0 && w < workers; ++w) {
      args[w].shared = &sh;
      if (!cf_thread_create(&threads[w], cube_worker_main, &args[w]))
        break;
      ++created;
    }
    if (rc == 0 && created == 0) rc = -2;
    for (w = 0; w < created; ++w) {
      void *joined = NULL;
      (void)cf_thread_join(threads[w], &joined);
    }
    if (sh.queue_empty_ns != 0) {
      const uint64_t tail_ns = cf_now_ns() - sh.queue_empty_ns;
      tail_seconds = (double)tail_ns / 1000000000.0;
    }
  }
  if (rc == 0 && sh.have_error) {
    set_err(err, err_cap, sh.error_msg);
    rc = sh.error_rc == -1 ? -1 : -2;
  }
  if (rc == 0) {
    memset(out, 0, sizeof(*out));
    out->budget = budget;
    out->stats = sh.stats;
    out->cubes_solved = (int)sh.cubes_solved;
    out->cube_solve_sum_seconds = sh.sum_seconds;
    out->cube_solve_max_seconds = sh.max_seconds;
    out->cube_tail_seconds = tail_seconds;
    out->first_gate_choices_excluded = first_gate_excluded;
    out->first_gate_bounds_seconds = first_gate_seconds;
    if (sh.have_winner) {
      CsBudgetResult winner = sh.winner;
      memset(&sh.winner, 0, sizeof(sh.winner));
      *out = winner;
      out->stats = sh.stats;
      out->cubes_solved = (int)sh.cubes_solved;
      out->cube_solve_sum_seconds = sh.sum_seconds;
      out->cube_solve_max_seconds = sh.max_seconds;
      out->cube_tail_seconds = tail_seconds;
      out->first_gate_choices_excluded = first_gate_excluded;
      out->first_gate_bounds_seconds = first_gate_seconds;
    } else {
      out->status = sh.unknown ? CS_AIG_UNKNOWN : CS_AIG_UNSAT;
      out->rows_added = sh.rows_added;
      out->rows_reused = sh.rows_reused;
      out->variables = sh.variables;
      out->clauses = sh.clauses;
      copy_method(out->method, sizeof(out->method), "sat");
      rc = copy_int_array(sh.cegar_rows.data, sh.cegar_rows.len,
                          &out->cegar_rows);
      if (rc == 0)
        rc = copy_int_array(sh.counter_rows.data, sh.counter_rows.len,
                            &out->counterexample_rows);
      if (rc == 0) {
        out->cegar_row_count = sh.cegar_rows.len;
        out->counterexample_count = sh.counter_rows.len;
        out->cegar_base_clause_count = base_clauses;
        out->cegar_base_variables = base_variables;
      }
      out->symmetric_input_order_applied = sym_applied;
      out->signed_symmetry_order_applied = signed_applied;
      out->symmetry_options_proved_compatible = sym_compatible;
      if (rc != 0) {
        cs_budget_result_clear(out);
        memset(out, 0, sizeof(*out));
        set_err(err, err_cap, "out of memory");
      }
    }
  } else {
    if (sh.have_winner) cs_budget_result_clear(&sh.winner);
    if (rc == -2 && !(err && err_cap > 0 && err[0] != '\0'))
      set_err(err, err_cap, "out of memory");
  }
  if (sh.group_selectors) {
    for (w = 0; w < alloc_depth; ++w) free(sh.group_selectors[w]);
    free(sh.group_selectors);
  }
  free(sh.group_sizes);
  free(sh.cegar_seen);
  free(sh.counter_seen);
  intvec_free(&sh.cegar_rows);
  intvec_free(&sh.counter_rows);
  free(sh.live);
  cf_mutex_destroy(sh.mutex);
  free(threads);
  free(args);
  return rc;
}

/* Single-thread solve_budget_internal (no fences/portfolio/proof;
 * those dispatch paths are refused in validate_search_options). The
 * explicit cube split dispatches first, mirroring upstream
 * solve_budget_internal order (synthesis.cpp:3478-3484). */
static int solve_budget_single(int n, const uint8_t *truth,
                               const uint8_t *care, size_t rows, int budget,
                               const CsSearchOptions *options,
                               const int *seed_rows, size_t seed_count,
                               CsBudgetResult *out, char *err,
                               size_t err_cap) {
  Enc enc;
  int rc;
  if (budget <= 0) {
    rc = set_err(err, err_cap, "positive gate budget required");
    return rc;
  }
  if (options->cube_workers > 0)
    return solve_budget_cubes(n, truth, care, rows, budget, options,
                              seed_rows, seed_count, out, err, err_cap);
  rc = enc_init(&enc, n, budget, truth, care, rows, options);
  if (rc == 0) rc = enc_run(&enc, seed_rows, seed_count, out);
  if (rc != 0) {
    if (enc.errmsg[0] == '\0') snprintf(enc.errmsg, sizeof(enc.errmsg),
                                        "%s", "out of memory");
    set_err(err, err_cap, enc.errmsg);
    if (rc == -1) { /* keep -1 for invalid */ } else rc = -2;
  }
  enc_free(&enc);
  return rc;
}

/* light_options + solve_profile transliteration
 * (synthesis.cpp:3504-3548), minimum-search only: the public
 * single-budget entry goes straight to solve_budget_single
 * (solve_budget_internal) exactly as C++ solve_aig_minimum_budget does.
 * Light strips the six opt-in pruning switches (complexity_bounds and
 * everything else carry over); a definitive light result stands with
 * method "light-sat" and no light_* fields. Adaptive caps the light
 * attempt at light_conflicts (further capped by any overall conflict
 * budget); an UNKNOWN light attempt falls back to the full options
 * seeded with the original seeds plus the light counterexample rows,
 * with stats merged (strong + light) and the light_* fields set. */
static CsSearchOptions light_options_of(const CsSearchOptions *source) {
  CsSearchOptions light = *source;
  light.base.cofactor_reader_caps = 0;
  light.base.residual_frontier = 0;
  light.base.recursive_gate_elimination = 0;
  light.base.single_reader_constraints = 0;
  light.base.signed_path_constraints = 0;
  light.base.full_no_reapplication = 0;
  return light;
}

static int solve_budget_profile(int n, const uint8_t *truth,
                                const uint8_t *care, size_t rows, int budget,
                                const CsSearchOptions *options,
                                const int *seed_rows, size_t seed_count,
                                CsBudgetResult *out, char *err,
                                size_t err_cap) {
  CsSearchOptions light;
  if (options->search_profile != CS_SEARCH_PROFILE_ADAPTIVE &&
      options->search_profile != CS_SEARCH_PROFILE_LIGHT)
    return solve_budget_single(n, truth, care, rows, budget, options,
                               seed_rows, seed_count, out, err, err_cap);
  light = light_options_of(options);
  if (options->search_profile == CS_SEARCH_PROFILE_LIGHT) {
    int rc = solve_budget_single(n, truth, care, rows, budget, &light,
                                 seed_rows, seed_count, out, err, err_cap);
    if (rc == 0) copy_method(out->method, sizeof(out->method), "light-sat");
    return rc;
  }
  /* Adaptive. */
  light.conflict_budget = options->light_conflicts;
  if (options->conflict_budget &&
      light.conflict_budget > options->conflict_budget)
    light.conflict_budget = options->conflict_budget;
  if (!light.conflict_budget)
    return set_err(err, err_cap,
                   "adaptive light conflict budget must be positive");
  {
    CsBudgetResult light_result;
    CfStats light_stats;
    double light_seconds;
    int fallback;
    int rc;
    uint64_t begin;
    memset(&light_result, 0, sizeof(light_result));
    light_result.output_node = -1;
    copy_method(light_result.method, sizeof(light_result.method), "sat");
    begin = cf_now_ns();
    rc = solve_budget_single(n, truth, care, rows, budget, &light, seed_rows,
                             seed_count, &light_result, err, err_cap);
    if (rc != 0) {
      cs_budget_result_clear(&light_result);
      return rc;
    }
    light_seconds = (double)(cf_now_ns() - begin) / 1000000000.0;
    light_stats = light_result.stats;
    fallback = light_result.status == CS_AIG_UNKNOWN;
    if (fallback) {
      CsSearchOptions strong = *options;
      if (strong.conflict_budget) {
        if (light_stats.conflicts >= strong.conflict_budget)
          fallback = 0;
        else
          strong.conflict_budget -= light_stats.conflicts;
      }
      if (fallback) {
        IntVec fallback_rows;
        size_t i;
        memset(&fallback_rows, 0, sizeof(fallback_rows));
        for (i = 0; i < seed_count; ++i) {
          rc = intvec_push(&fallback_rows, seed_rows[i]);
          if (rc != 0) break;
        }
        for (i = 0; rc == 0 && i < light_result.counterexample_count; ++i) {
          rc = intvec_push(&fallback_rows,
                           light_result.counterexample_rows[i]);
        }
        if (rc != 0) {
          intvec_free(&fallback_rows);
          cs_budget_result_clear(&light_result);
          return set_err_oom(err, err_cap);
        }
        rc = solve_budget_single(n, truth, care, rows, budget, &strong,
                                 fallback_rows.data, fallback_rows.len, out,
                                 err, err_cap);
        intvec_free(&fallback_rows);
        if (rc != 0) {
          cs_budget_result_clear(&light_result);
          return rc;
        }
        cf_stats_add(&out->stats, &light_stats);
      }
    }
    if (!fallback) {
      /* The light result stands (ownership moves to *out). */
      *out = light_result;
      memset(&light_result, 0, sizeof(light_result));
    }
    cs_budget_result_clear(&light_result);
    out->light_attempted = 1;
    out->light_fallback = fallback;
    out->light_seconds = light_seconds;
    out->light_conflicts = light_stats.conflicts;
    copy_method(out->method, sizeof(out->method),
                fallback ? "strong-fallback" : "light-sat");
    return 0;
  }
}

int cs_solve_aig_minimum_budget(int n, const uint8_t *truth,
                                const uint8_t *care, size_t rows, int budget,
                                const CsSearchOptions *options,
                                const int *seed_rows, size_t seed_count,
                                CsBudgetResult *out, char *err,
                                size_t err_cap) {
  CsSearchOptions local;
  int rc;
  if (!options || !out) return set_err(err, err_cap, "null argument");
  memset(out, 0, sizeof(*out));
  local = *options;
  normalize_options(&local);
  rc = validate_spec_and_options(n, truth, care, rows, &local, err, err_cap);
  if (rc != 0) return rc;
  /* Minimum-search-only rules (synthesis.cpp:3659-3666), in C++
   * order: certified-scope/monotone gates above fire first. */
  if (local.base.full_no_reapplication)
    return set_err(err, err_cap,
                   "full no-reapplication is valid only in increasing "
                   "minimum_aig search");
  if (local.base.signed_reconvergence_no_reapplication)
    return set_err(err, err_cap,
                   "signed reconvergence no-reapplication is valid only "
                   "in increasing minimum_aig search");
  if (budget <= 0)
    return set_err(err, err_cap,
                   "positive gate budget required; zero-gate functions are "
                   "handled by minimum_aig");
  rc = solve_budget_single(n, truth, care, rows, budget, &local, seed_rows,
                           seed_count, out, err, err_cap);
  if (rc != 0) {
    cs_budget_result_clear(out);
    memset(out, 0, sizeof(*out));
  }
  return rc;
}

static int matches_zero_gate(int n, const uint8_t *truth,
                             const uint8_t *care, size_t rows, int is_constant,
                             int constant_value, int node, int inverted) {
  size_t row;
  (void)n;
  for (row = 0; row < rows; ++row) {
    int output;
    if (!care[row]) continue;
    output = is_constant ? constant_value
                         : (int)(((row >> node) & 1u) != 0) ^ (inverted ? 1 : 0);
    if (output != truth[row]) return 0;
  }
  return 1;
}

static const char *constructive_error_message(int rc) {
  switch (rc) {
    case -1: return "constructive truth/care size mismatch";
    case -2: return "constructive tables must be Boolean";
    case -3: return "invalid constructive search limits";
    case -4: return "unsimplified unary gate";
    case -5: return "non-AIG constructive gate";
    default: return "out of memory";
  }
}

int cs_minimum_aig(int n, const uint8_t *truth, const uint8_t *care,
                   size_t rows, int start, int max_budget,
                   const CsSearchOptions *options, CsBudgetCallback on_budget,
                   void *callback_ctx, CsMinimumResult *out, char *err,
                   size_t err_cap) {
  CsSearchOptions local;
  int rc;
  int value, node, inv;
  int floor_budget, first, budget;
  CsConstructiveResult candidate;
  int have_candidate = 0;
  int candidate_upper = -1;
  int aborted = 0;
  /* reuse-cegar-rows across budgets (synthesis.cpp:3741-3742,3754-3759). */
  IntVec reusable_rows;
  uint8_t *reusable_seen = NULL;
  if (!options || !out) return set_err(err, err_cap, "null argument");
  memset(out, 0, sizeof(*out));
  out->steps = -1;
  out->output_node = -1;
  out->constructive_upper_bound = -1;
  copy_method(out->witness_method, sizeof(out->witness_method), "sat");
  copy_method(out->constructive_method, sizeof(out->constructive_method), "");
  memset(&candidate, 0, sizeof(candidate));
  candidate.output_node = -1;
  memset(&reusable_rows, 0, sizeof(reusable_rows));
  local = *options;
  normalize_options(&local);
  rc = validate_spec_and_options(n, truth, care, rows, &local, err, err_cap);
  if (rc != 0) return rc;
  /* Certified math floor (synthesis.cpp:3682-3686): a supplied
   * certificate is checked against the packed target before the
   * zero-gate shortcuts, and a check failure is a hard error with the
   * checker message (the C++ invalid_argument text), never a fallback. */
  if (local.math_certificate && local.math_certificate[0]) {
    CfMathTarget target;
    CfMathBound bound;
    char check_err[256];
    check_err[0] = '\0';
    if (cf_pack_math_target(n, truth, care, rows, &target) != 0) {
      rc = set_err(err, err_cap,
                   "mathematical certificates need 0 to 6 inputs and "
                   "complete table dimensions");
      goto fail;
    }
    if (cf_check_math_certificate_text(local.math_certificate,
                                       strlen(local.math_certificate),
                                       &target, &bound, check_err,
                                       sizeof(check_err)) != 0) {
      rc = set_err(err, err_cap,
                   check_err[0] ? check_err
                                : "invalid mathematical certificate");
      goto fail;
    }
    out->certified_math_lower_bound = bound.lower;
  }
  for (value = 0; value <= 1; ++value) {
    if (matches_zero_gate(n, truth, care, rows, 1, value, -1, 0)) {
      out->status = CS_AIG_SAT;
      out->steps = 0;
      out->output_is_constant = 1;
      out->constant_value = value;
      return 0;
    }
  }
  for (node = 0; node < n; ++node) {
    for (inv = 0; inv <= (local.base.monotone ? 0 : 1); ++inv) {
      if (matches_zero_gate(n, truth, care, rows, 0, 0, node, inv != 0)) {
        out->status = CS_AIG_SAT;
        out->steps = 0;
        out->output_node = node;
        out->output_inverted = inv;
        return 0;
      }
    }
  }
  out->archived_bounds_enabled = local.base.trust_archived_bounds;
  if (local.base.complexity_bounds || local.base.trust_archived_bounds ||
      local.base.fanout_elimination_bound) {
    out->mathematical_lower_bound = cs_circuit_lower_bound(
        n, truth, care, rows, local.base.trust_archived_bounds,
        local.base.fanout_elimination_bound);
  } else {
    out->mathematical_lower_bound =
        cs_read_set_lower_bound(n, truth, care, rows);
  }
  if (out->mathematical_lower_bound < 0) {
    rc = set_err_oom(err, err_cap);
    goto fail;
  }
  /* Only the checked mathematical floor can replace individual proof
   * refutations: in proof mode heuristic/archived floors are reported
   * but must not skip budgets (synthesis.cpp minimum_aig). */
  floor_budget = local.produce_proof
                     ? out->certified_math_lower_bound
                     : (out->mathematical_lower_bound >
                                out->certified_math_lower_bound
                            ? out->mathematical_lower_bound
                            : out->certified_math_lower_bound);
  first = 1;
  if (start > first) first = start;
  if (floor_budget > first) first = floor_budget;
  if (first > max_budget) {
    out->status = (floor_budget > max_budget && start <= max_budget)
                      ? CS_AIG_UNSAT
                      : CS_AIG_UNKNOWN;
    return 0;
  }
  if (local.base.constructive || local.base.witness_cache) {
    const uint64_t begin = cf_now_ns();
    rc = cs_construct_aig(n, truth, care, rows, max_budget, first,
                          &local.base, &candidate);
    out->constructive_seconds =
        (double)(cf_now_ns() - begin) / 1000000000.0;
    if (rc != 0) {
      set_err(err, err_cap, constructive_error_message(rc));
      rc = rc == -6 ? -2 : -1;
      goto fail;
    }
    out->constructive_attempts = candidate.attempts;
    if (candidate.found) {
      candidate_upper = (int)candidate.gate_count;
      out->constructive_upper_bound = candidate_upper;
      copy_method(out->constructive_method,
                  sizeof(out->constructive_method), candidate.method);
      if (candidate_upper < first) {
        rc = set_err(err, err_cap,
                     "validated witness contradicts supplied lower bound");
        goto fail;
      }
      if (cs_satisfies_aig(n, truth, care, rows, candidate.gates,
                           candidate.gate_count, candidate.output_node,
                           candidate.output_inverted,
                           candidate.output_is_constant,
                           candidate.constant_value) != 1) {
        rc = set_err(err, err_cap,
                     "constructive witness failed AIG verification");
        goto fail;
      }
      if (candidate_upper < max_budget) max_budget = candidate_upper;
      have_candidate = 1;
    }
  }
  if (local.reuse_cegar_rows_across_budgets) {
    reusable_seen = (uint8_t *)calloc(rows ? rows : 1, 1);
    if (!reusable_seen) {
      rc = set_err_oom(err, err_cap);
      goto fail;
    }
  }
  for (budget = first; budget <= max_budget; ++budget) {
    const uint64_t begin = cf_now_ns();
    CsBudgetResult current;
    double seconds;
    CsBudgetSummary *summary;
    memset(&current, 0, sizeof(current));
    current.output_node = -1;
    copy_method(current.method, sizeof(current.method), "sat");
    if (have_candidate && budget == candidate_upper) {
      const CsSymmetryScope scope =
          cs_synth_symmetry_scope(&local.base, 0);
      current.status = CS_AIG_SAT;
      current.budget = budget;
      current.gates = candidate.gates;
      candidate.gates = NULL;
      current.gate_count = candidate.gate_count;
      current.output_node = candidate.output_node;
      current.output_inverted = candidate.output_inverted;
      copy_method(current.method, sizeof(current.method), candidate.method);
      current.symmetric_input_order_applied =
          scope.symmetric_input_order_applied;
      current.signed_symmetry_order_applied =
          scope.signed_symmetry_order_applied;
      current.symmetry_options_proved_compatible =
          scope.options_proved_compatible;
    } else {
      rc = solve_budget_profile(
          n, truth, care, rows, budget, &local,
          local.reuse_cegar_rows_across_budgets ? reusable_rows.data : NULL,
          local.reuse_cegar_rows_across_budgets ? reusable_rows.len : 0,
          &current, err, err_cap);
      if (rc != 0) {
        cs_budget_result_clear(&current);
        goto fail;
      }
    }
    if (local.reuse_cegar_rows_across_budgets) {
      size_t ri;
      for (ri = 0; ri < current.counterexample_count; ++ri) {
        const int row = current.counterexample_rows[ri];
        if (row < 0 || (size_t)row >= rows || reusable_seen[row]) continue;
        reusable_seen[row] = 1;
        rc = intvec_push(&reusable_rows, row);
        if (rc != 0) {
          cs_budget_result_clear(&current);
          rc = set_err_oom(err, err_cap);
          goto fail;
        }
      }
    }
    seconds = (double)(cf_now_ns() - begin) / 1000000000.0;
    summary = (CsBudgetSummary *)realloc(
        out->budgets, sizeof(CsBudgetSummary) * (out->budget_count + 1));
    if (!summary) {
      cs_budget_result_clear(&current);
      rc = set_err_oom(err, err_cap);
      goto fail;
    }
    out->budgets = summary;
    summary = &out->budgets[out->budget_count++];
    memset(summary, 0, sizeof(*summary));
    summary->status = current.status;
    summary->budget = current.budget;
    summary->rows_added = current.rows_added;
    summary->rows_reused = current.rows_reused;
    summary->variables = current.variables;
    summary->clauses = current.clauses;
    summary->seconds = seconds;
    summary->stats = current.stats;
    summary->cubes_solved = current.cubes_solved;
    summary->cube_solve_sum_seconds = current.cube_solve_sum_seconds;
    summary->cube_solve_max_seconds = current.cube_solve_max_seconds;
    summary->cube_tail_seconds = current.cube_tail_seconds;
    if (on_budget && on_budget(&current, seconds, callback_ctx) != 0)
      aborted = 1;
    if (current.status == CS_AIG_SAT) {
      out->status = CS_AIG_SAT;
      out->steps = budget;
      out->output_node = current.output_node;
      out->output_inverted = current.output_inverted;
      out->gates = current.gates;
      out->gate_count = current.gate_count;
      current.gates = NULL;
      current.gate_count = 0;
      copy_method(out->witness_method, sizeof(out->witness_method),
                  current.method);
      cs_budget_result_clear(&current);
      cs_constructive_result_clear(&candidate);
      intvec_free(&reusable_rows);
      free(reusable_seen);
      return 0;
    }
    {
      const int status = current.status;
      cs_budget_result_clear(&current);
      if (aborted || status == CS_AIG_UNKNOWN) {
        out->status = CS_AIG_UNKNOWN;
        cs_constructive_result_clear(&candidate);
        intvec_free(&reusable_rows);
        free(reusable_seen);
        return 0;
      }
    }
  }
  out->status = out->budget_count == 0 ? CS_AIG_UNKNOWN : CS_AIG_UNSAT;
  cs_constructive_result_clear(&candidate);
  intvec_free(&reusable_rows);
  free(reusable_seen);
  return 0;
fail:
  intvec_free(&reusable_rows);
  free(reusable_seen);
  cs_constructive_result_clear(&candidate);
  cs_minimum_result_clear(out);
  memset(out, 0, sizeof(*out));
  out->steps = -1;
  out->output_node = -1;
  out->constructive_upper_bound = -1;
  copy_method(out->witness_method, sizeof(out->witness_method), "sat");
  return rc;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
