/* cs_main.c - synsat_synth_c transition executable: the C port of the
 * synsat_synth CLI (SYN-1 solver-free subset + SYN-2A Phase 7 non-proof
 * single-thread search subset).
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
 * --search-profile standard/--portfolio 1/--cubes 0). JSON field shapes
 * for the implemented modes match the C++ synsat_synth lines.
 *
 * Refused with a clean usage error (exit 2), never silently
 * accepted-and-ignored: proof flags (--proof-prefix/--lrup-star/--cube-lrup/
 * --check-proofs/--check-joined-drup/--proof-timing, Phases 5/12),
 * parallel flags (--cubes > 0 and cube subflags, --portfolio > 1 and
 * --portfolio-diversify-restarts, --fence-topology/--filter-fences/
 * --fence-workers, --auto/--auto-conflicts, Phases 11/12), multi-output
 * (--multi-output/--target/--conflict-limit/--basis/
 * --component-support-bound/--quadratic-profile-bound, Phase 8), encoder
 * zoo flags (--prune-output-canalization/--cofactor-reader-caps/
 * --residual-frontier/--recursive-gate-elimination/--elimination-max-slack/
 * --single-reader-constraints/--reader-subsets/--essential-input-coverage/
 * --signed-paths/--full-noreapply/--signed-reconvergence-noreapply/
 * --prefix-colex/--factored-mux/--clause-order non-original/
 * --dynamic-simulation-vars/--cegar-replay/--reuse-cegar-rows/
 * --search-profile light|adaptive/--light-conflicts, Phase 8),
 * --cardinality native (cfull has no native at-most-one yet),
 * --math-certificate/-db/--certified-enum4 (Phase 12 wiring), and
 * --inprocess (Phase 9). The stderr prefix names this executable
 * (synsat_synth_c), and --table-file rows are decimal-only (the C++
 * implementation's behavior, despite its docs).
 */
#include "cs_aiger.h"
#include "cs_bounds.h"
#include "cs_constructive.h"
#include "cs_synth.h"
#include "cs_synthesis.h"

#include "cf_solver.h"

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

static void print_usage(FILE *out) {
  fprintf(out,
      "usage: synsat_synth_c --n N (--tt HEX [--care HEX] | --table-file PATH) "
      "[--bound-only | --construct-only --max K | --start LB --max K] "
      "[--no-cegar] [--initial-rows N] [--seed N] "
      "[--cegar-order random|first|diverse|information-gain] "
      "[--cegar-refine single|batch|all|adaptive] [--cegar-batch N] "
      "[--trace-cnf PREFIX] [--preallocate-simulation-vars] "
      "[--cardinality sequential|pairwise|hybrid] [--pairwise-threshold N] "
      "[--all-steps-used|--no-all-steps-used] "
      "[--colex-fanins|--no-colex-fanins] "
      "[--operator-order native|percy|none|--no-operator-order] "
      "[--no-basic-noreapply] [--no-basic-and-absorption] "
      "[--no-basic-or-absorption] "
      "[--truth-table-ops|--no-truth-table-ops] [--monotone] "
      "[--first-gate-bounds] [--symvar|--no-symvar] "
      "[--symgroup|--no-symgroup] [--symmetry-limit N] "
      "[--conflict-budget N] [--time-limit S] "
      "[--initial-variable-order creation|reverse|role] "
      "[--initial-polarity positive|negative] "
      "[--reduce lbd|size|scope|tiered-lbd|cadical|kissat] "
      "[--reduce-interval N] [--reduce-increment N] "
      "[--restart geometric|luby|dynamic-lbd] "
      "[--blocking-literals|--no-blocking-literals] [--shrink|--no-shrink] "
      "[--no-clause-minimization] [--clause-subsumption] "
      "[--binary-implication-simplification] [--synthesis-branching] "
      "[--search-profile standard] [--portfolio 1] [--cubes 0] "
      "[--aiger-out FILE] [--witness-cache PATH] [--trust-archived-bounds] "
      "[--fanout-elimination-bound] [--complexity-bounds] [--constructive] "
      "[--constructive-attempts N] [--constructive-extra-gates 0..3] "
      "[--recursive-constructive]\n"
      "truth-table bit t is the target value at assignment row t; input i is "
      "bit i of t.\n"
      "--start must be a proved lower bound for nontrivial functions. The "
      "search is minimum-only.\n"
      "This build implements the solver-free subset plus single-thread "
      "non-proof search;\n"
      "proof, parallel, multi-output and encoder-zoo flags are rejected "
      "with exit 2.\n");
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

/* Strict comma-separated int list (mirrors parse_int_list: non-empty
 * items, each a full-consumption int). Returns 1 on success. */
static int parse_int_list_strict(const char *text, int **out, size_t *count) {
  size_t cap = 4, len = 0;
  int *values = (int *)malloc(cap * sizeof(int));
  const char *p = text;
  if (!text || !values) return 0;
  for (;;) {
    const char *comma = strchr(p, ',');
    size_t item_len = comma ? (size_t)(comma - p) : strlen(p);
    char *end = NULL;
    long value;
    if (item_len == 0) { free(values); return 0; }
    errno = 0;
    value = strtol(p, &end, 10);
    if (end != p + item_len || errno == ERANGE || value < INT_MIN ||
        value > INT_MAX) {
      free(values);
      return 0;
    }
    if (len == cap) {
      int *next;
      cap *= 2;
      next = (int *)realloc(values, cap * sizeof(int));
      if (!next) { free(values); return 0; }
      values = next;
    }
    values[len++] = (int)value;
    if (!comma) break;
    p = comma + 1;
  }
  if (len == 0) { free(values); return 0; }
  *out = values;
  *count = len;
  return 1;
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
} SearchCtx;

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
                                     double seconds) {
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
  /* SD0/GE blocks omitted in this slice: the cfull counters stay zero
   * and the C++ tool omits these blocks unless the census ran (Phase 12
   * D6; enabling the env knobs is refused in cs_synthesis). */
  if (budget->native_cardinality_used)
    fprintf(stdout, ",\"native_cardinality\":true");
  if (strcmp(budget->method, "sat") != 0) {
    fprintf(stdout, ",\"method\":\"");
    json_escape(stdout, budget->method);
    fprintf(stdout, "\"");
  }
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
  if (ctx->opts->first_gate_bounds)
    fprintf(stdout,
            ",\"first_gate_choices_excluded\":%d,"
            "\"first_gate_bounds_seconds\":%.8g",
            budget->first_gate_choices_excluded,
            budget->first_gate_bounds_seconds);
  scope.symmetric_input_order_applied =
      budget->symmetric_input_order_applied;
  scope.signed_symmetry_order_applied =
      budget->signed_symmetry_order_applied;
  scope.options_proved_compatible =
      budget->symmetry_options_proved_compatible;
  scope.topology_fence = 0;
  append_trust_scope_json(cs_search_budget_trust_tier(budget->status), &scope);
  fprintf(stdout, "}\n");
  fflush(stdout);
}

static int search_budget_callback(const CsBudgetResult *budget, double seconds,
                                  void *ctx_value) {
  SearchCtx *ctx = (SearchCtx *)ctx_value;
  ctx->searched_any = 1;
  if (ctx->trace_prefix) {
    if (write_trace_files(budget, ctx->trace_prefix, ctx->errbuf,
                          sizeof(ctx->errbuf)) != 0) {
      ctx->io_error = 1;
      return 1;
    }
  }
  print_search_budget_line(ctx, budget, seconds);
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

int main(int argc, char **argv) {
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
  int opt_search_profile = CS_SEARCH_PROFILE_STANDARD;
  int opt_portfolio = 1;
  int opt_cube_workers = -1;
  double opt_time_limit = 0.0;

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
      } else if (strcmp(value, "light") == 0 ||
                 strcmp(value, "adaptive") == 0) {
        return fail2("--search-profile light/adaptive is not implemented "
                     "in this build (Phase 8)");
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
      if (v > 0)
        return fail2("--cubes with a positive worker count is not "
                     "implemented in this build (parallel search is "
                     "Phase 11)");
      opt_cube_workers = v;
    } else if (strcmp(arg, "--proof-prefix") == 0 || strcmp(arg, "--lrup-prefix") == 0 ||
               strcmp(arg, "--lrup-binary-prefix") == 0) {
      TAKE_VALUE(arg);
      if (strcmp(arg, "--lrup-prefix") == 0 && !*value)
        return fail2("--lrup-prefix needs an output path");
      if (strcmp(arg, "--lrup-binary-prefix") == 0 && !*value)
        return fail2("--lrup-binary-prefix needs an output path");
      return refuse_not_implemented(arg,
                                    "proof recording is Phase 5/12");
    } else if (strcmp(arg, "--cube-lrup") == 0) {
      return refuse_not_implemented(arg, "proof recording is Phase 5/12");
    } else if (strcmp(arg, "--check-proofs") == 0 ||
               strcmp(arg, "--check-joined-drup") == 0 ||
               strcmp(arg, "--proof-timing") == 0) {
      return refuse_not_implemented(arg, "proof recording is Phase 5/12");
    } else if (strcmp(arg, "--math-certificate") == 0) {
      TAKE_VALUE(arg);
      if (!*value)
        return fail2("--math-certificate needs an output path");
      return refuse_not_implemented(arg,
                                    "math-certificate wiring is Phase 12");
    } else if (strcmp(arg, "--math-certificate-db") == 0) {
      TAKE_VALUE(arg);
      if (!*value) return fail2("--math-certificate-db needs a directory");
      return refuse_not_implemented(arg,
                                    "math-certificate wiring is Phase 12");
    } else if (strcmp(arg, "--certified-enum4") == 0) {
      return refuse_not_implemented(arg,
                                    "math-certificate wiring is Phase 12");
    } else if (strcmp(arg, "--multi-output") == 0) {
      return refuse_not_implemented(arg, "multi-output search is Phase 8");
    } else if (strcmp(arg, "--target") == 0 ||
               strcmp(arg, "--conflict-limit") == 0 ||
               strcmp(arg, "--component-support-bound") == 0 ||
               strcmp(arg, "--quadratic-profile-bound") == 0 ||
               strcmp(arg, "--basis") == 0) {
      TAKE_VALUE(arg);
      return refuse_not_implemented(arg, "multi-output search is Phase 8");
    } else if (strcmp(arg, "--prune-output-canalization") == 0 ||
               strcmp(arg, "--cofactor-reader-caps") == 0 ||
               strcmp(arg, "--residual-frontier") == 0 ||
               strcmp(arg, "--recursive-gate-elimination") == 0 ||
               strcmp(arg, "--single-reader-constraints") == 0 ||
               strcmp(arg, "--essential-input-coverage") == 0 ||
               strcmp(arg, "--signed-paths") == 0 ||
               strcmp(arg, "--full-noreapply") == 0 ||
               strcmp(arg, "--signed-reconvergence-noreapply") == 0 ||
               strcmp(arg, "--prefix-colex") == 0 ||
               strcmp(arg, "--factored-mux") == 0 ||
               strcmp(arg, "--dynamic-simulation-vars") == 0 ||
               strcmp(arg, "--reuse-cegar-rows") == 0) {
      return refuse_not_implemented(arg, "encoder zoo is Phase 8");
    } else if (strcmp(arg, "--elimination-max-slack") == 0 ||
               strcmp(arg, "--reader-subsets") == 0) {
      int v;
      TAKE_VALUE(arg);
      if (!parse_int_strict(value, &v)) {
        snprintf(errbuf, sizeof(errbuf), "invalid integer: %s", value);
        return fail2(errbuf);
      }
      if (strcmp(arg, "--elimination-max-slack") == 0 && v < 0)
        return fail2("negative elimination slack");
      return refuse_not_implemented(arg, "encoder zoo is Phase 8");
    } else if (strcmp(arg, "--light-conflicts") == 0) {
      uint64_t v;
      TAKE_VALUE(arg);
      if (!parse_u64_strict(value, &v)) {
        snprintf(errbuf, sizeof(errbuf),
                 "invalid nonnegative integer: %s", value);
        return fail2(errbuf);
      }
      if (!v) return fail2("light conflicts must be positive");
      return refuse_not_implemented(arg, "encoder zoo is Phase 8");
    } else if (strcmp(arg, "--cegar-replay") == 0) {
      int *rows = NULL;
      size_t row_count_parsed = 0;
      TAKE_VALUE(arg);
      if (!parse_int_list_strict(value, &rows, &row_count_parsed)) {
        snprintf(errbuf, sizeof(errbuf), "invalid integer list: %s", value);
        return fail2(errbuf);
      }
      free(rows);
      return refuse_not_implemented(arg, "encoder zoo is Phase 8");
    } else if (strcmp(arg, "--clause-order") == 0) {
      TAKE_VALUE(arg);
      if (strcmp(value, "original") == 0) {
        /* the implemented order */
      } else if (strcmp(value, "short-first") == 0 ||
                 strcmp(value, "long-first") == 0 ||
                 strcmp(value, "lexicographic") == 0) {
        return refuse_not_implemented(arg, "encoder zoo is Phase 8");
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
      return refuse_not_implemented(arg, "parallel search is Phase 11");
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

  if (bound_only) {
    const int lower = cs_circuit_lower_bound(
        n, truth, care, (size_t)row_count, options.trust_archived_bounds,
        fanout_bound);
    if (lower < 0) {
      free(truth); free(care);
      return fail2("invalid Boolean tables for complexity bound");
    }
    printf("{\"lower_bound\":%d", lower);
    printf(",\"archived_bounds_enabled\":%s",
           options.trust_archived_bounds ? "true" : "false");
    append_trust_json(
        cs_synth_bound_trust_tier(0, options.trust_archived_bounds), &options);
    printf("}\n");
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
    sopts.search_profile = opt_search_profile;
    sopts.portfolio_workers = opt_portfolio;
    sopts.cube_workers = opt_cube_workers;
    memset(&ctx, 0, sizeof(ctx));
    ctx.trace_prefix = trace_cnf_prefix;
    ctx.opts = &sopts;
    ctx.time_limit = opt_time_limit;
    ctx.max_budget = max_budget;
    ctx.total_start_ns = cf_now_ns();
    search_err[0] = '\0';
    rc = cs_minimum_aig(n, truth, care, (size_t)row_count, start_budget,
                        max_budget, &sopts, search_budget_callback, &ctx,
                        &result, search_err, sizeof(search_err));
    free(ctx.unsat_seconds);
    if (ctx.io_error) {
      cs_minimum_result_clear(&result);
      free(truth);
      free(care);
      return fail2(ctx.errbuf[0] ? ctx.errbuf : "out of memory");
    }
    if (rc != 0) {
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
      free(truth);
      free(care);
      return 1;
    }
    if (sopts.base.complexity_bounds || sopts.base.trust_archived_bounds) {
      const int floor_budget = result.mathematical_lower_bound;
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
    final_tier = cs_search_minimum_trust_tier(
        result.status, sopts.base.trust_archived_bounds);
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
    free(truth);
    free(care);
    return exit_code;
  }

  /* --construct-only */
  {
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
