/* cs_main.c - synsat_synth_c transition executable: the solver-free CLI
 * subset of synsat_synth (SYN-1 slice).
 *
 * Implemented: --bound-only, --construct-only, --aiger-out, --witness-cache,
 * --trust-archived-bounds, plus the input-spec flags they need (--n, --tt,
 * --care, --table-file, --max), the constructive tuning flags that only
 * affect the solver-free search (--constructive-attempts,
 * --constructive-extra-gates, --recursive-constructive), --complexity-bounds
 * / --fanout-elimination-bound (the latter feeds --bound-only), and
 * --help/--version for this subset.
 *
 * Everything else (SAT search modes such as --start/--seed/--cubes/proofs/
 * --multi-output/--auto, Phase 7+) is refused with a clean usage error
 * (exit 2), never silently accepted-and-ignored. JSON field shapes for the
 * implemented modes match the C++ synsat_synth lines exactly; the stderr
 * prefix names this executable (synsat_synth_c), and --table-file rows are
 * decimal-only (the C++ implementation's behavior, despite its docs).
 */
#include "cs_aiger.h"
#include "cs_bounds.h"
#include "cs_constructive.h"
#include "cs_synth.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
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
      "(--bound-only | --construct-only --max K) [--aiger-out FILE] "
      "[--witness-cache PATH] [--trust-archived-bounds] "
      "[--fanout-elimination-bound] [--complexity-bounds] "
      "[--constructive-attempts N] [--constructive-extra-gates 0..3] "
      "[--recursive-constructive]\n"
      "truth-table bit t is the target value at assignment row t; input i is "
      "bit i of t.\n"
      "This build implements the solver-free subset only (--bound-only / "
      "--construct-only);\n"
      "SAT search modes are not implemented yet and are rejected with exit 2.\n");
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

static void append_trust_json(int tier, const CsOptions *options) {
  CsSymmetryScope scope;
  scope.symmetric_input_order_applied = 0;
  scope.signed_symmetry_order_applied = 0;
  scope.options_proved_compatible = cs_symmetry_options_proved_compatible(options);
  scope.topology_fence = 0;
  fprintf(stdout, ",\"trust_tier\":\"%s\"", cs_synth_trust_tier_name(tier));
  fprintf(stdout, ",\"symmetry_scope\":\"%s\"", cs_synth_symmetry_scope_name(&scope));
  fprintf(stdout, ",\"symmetry_options_proved_compatible\":%s",
          scope.options_proved_compatible ? "true" : "false");
  fprintf(stdout, ",\"symmetric_input_order_applied\":false");
  fprintf(stdout, ",\"signed_symmetry_order_applied\":false");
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
    } else {
      snprintf(errbuf, sizeof(errbuf),
               "unsupported option: %s (SAT-search modes are not implemented "
               "in this build; use --bound-only or --construct-only)",
               arg);
      return fail2(errbuf);
    }
#undef TAKE_VALUE
  }

  {
    const int max_inputs = table_file ? 16 : 6;
    if (n < 0 || n > max_inputs || !have_tt) {
      print_usage(stderr);
      return 2;
    }
  }
  if (!bound_only && construct_only && max_budget < 0) {
    print_usage(stderr);
    return 2;
  }
  if (!bound_only && !construct_only) {
    return fail2("SAT search mode is not implemented in this build "
                 "(use --bound-only or --construct-only)");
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
