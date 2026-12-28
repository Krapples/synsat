/* cf_kissat_wrapper.c - see cf_kissat_wrapper.h. */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L /* getenv under -std=c17 is C99-common to both */
#endif
#include "cf_kissat_wrapper.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cf_external.h"

#if defined(SYNSAT_HAVE_KISSAT_LIB)
#include "kissat.h"      /* vendored IPASIR surface (third_party/kissat/src) */
#include "cf_solver.h"   /* cf_now_ns + CF_RESULT_* */
#endif

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif

/* environment_string without leaking (main.cpp:108-120): empty when
 * unset or set-but-empty. Caller frees. */
static char* cfkw_env_dup(const char* name) {
#if defined(_WIN32)
  char* value = NULL;
  size_t size = 0;
  if (_dupenv_s(&value, &size, name) != 0 || value == NULL) return NULL;
  (void)size;
  return value;
#else
  const char* value = getenv(name);
  char* copy;
  size_t len;
  if (value == NULL) return NULL;
  len = strlen(value) + 1;
  copy = (char*)malloc(len);
  if (copy != NULL) memcpy(copy, value, len);
  return copy;
#endif
}

const char* cf_kissat_helper_name(void) {
#if defined(_WIN32)
  return "kissat.exe";
#else
  return "kissat";
#endif
}

bool cf_resolve_kissat(const char* explicit_path, const char* argv0, char* out,
                       size_t cap) {
  /* cf_external's resolver is declared in cf_external.h; include it
   * here rather than duplicating PATH semantics. */
  const char* name = cf_kissat_helper_name();
  if (out == NULL || cap == 0) return false;
  out[0] = '\0';
  if (explicit_path != NULL && explicit_path[0] != '\0') {
    snprintf(out, cap, "%s", explicit_path);
    return true;
  }
  cf_resolve_helper_path("", "SYNSAT_KISSAT", name, argv0, out, cap);
  if (out[0] != '\0') return true;
  snprintf(out, cap, "%s", name);
  return false;
}

bool cf_kwrap_parse_slice_env(const char* name, double fallback, double* out) {
  char* raw;
  char* end = NULL;
  double value;
  if (out == NULL) return false;
  *out = fallback;
  raw = cfkw_env_dup(name);
  if (raw == NULL || raw[0] == '\0') {
    free(raw);
    return true;
  }
  value = strtod(raw, &end);
  if (end == raw || *end != '\0' || !isfinite(value) || value < 0) {
    free(raw);
    return false;
  }
  free(raw);
  *out = value;
  return true;
}

bool cf_kwrap_parse_gf2_proof_env(bool* out) {
  char* raw;
  if (out == NULL) return false;
  *out = true;
  raw = cfkw_env_dup("SYNSAT_KWRAP_GF2_PROOF");
  if (raw == NULL || raw[0] == '\0' || strcmp(raw, "1") == 0) {
    free(raw);
    return true;
  }
  if (strcmp(raw, "0") == 0) {
    free(raw);
    *out = false;
    return true;
  }
  free(raw);
  return false;
}

size_t cf_kwrap_kissat_capture_cap(int32_t variables) {
  size_t cap = (size_t)8 * 1024 * 1024;
  const size_t cap_max = (size_t)256 * 1024 * 1024;
  if (variables > 0 && variables <= (1 << 24))
    cap += (size_t)variables * 16;
  if (cap > cap_max) cap = cap_max;
  return cap;
}

bool cf_kwrap_model_satisfies(const CfCnfFormula* cnf, const int32_t* model,
                              size_t model_len) {
  size_t i;
  if (cnf == NULL) return false;
  for (i = 0; i < cnf->len; i++) {
    size_t j;
    bool hit = false;
    for (j = 0; j < cnf->clauses[i].len; j++) {
      int32_t lit = cnf->clauses[i].data[j];
      int64_t var64 = lit < 0 ? -(int64_t)lit : (int64_t)lit;
      if (var64 >= 1 && var64 <= (int64_t)model_len && model != NULL &&
          model[(size_t)var64 - 1] == lit) {
        hit = true;
        break;
      }
    }
    if (!hit) return false;
  }
  return true;
}

/* ---- strict kissat -q output parser ---- */

static bool cfkw_is_space(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
}

/* std::stoll full-token parse (main.cpp parse_literal): optional
 * sign, digits, must fit int. Overflow/out-of-range fails. */
static bool cfkw_parse_int_token(const char* begin, const char* end, int32_t* out) {
  const char* p = begin;
  bool negative = false;
  uint64_t magnitude = 0;
  uint64_t limit;
  if (p >= end) return false;
  if (*p == '+' || *p == '-') {
    negative = *p == '-';
    p++;
  }
  if (p >= end) return false;
  limit = negative ? (uint64_t)INT32_MAX + 1 : (uint64_t)INT32_MAX;
  for (; p < end; p++) {
    unsigned digit;
    if (*p < '0' || *p > '9') return false;
    digit = (unsigned)(*p - '0');
    if (magnitude > (limit - digit) / 10) return false;
    magnitude = magnitude * 10 + digit;
  }
  if (negative) {
    *out = magnitude == (uint64_t)INT32_MAX + 1 ? INT32_MIN : -(int32_t)magnitude;
  } else {
    *out = (int32_t)magnitude;
  }
  return true;
}

typedef struct {
  const char* begin;
  const char* end;
} CfkwToken;

/* Next whitespace-delimited token in [pos, line_end); returns false
 * at line end. */
static bool cfkw_next_token(const char* pos, const char* line_end, const char** next_pos,
                            CfkwToken* token) {
  while (pos < line_end && cfkw_is_space(*pos)) pos++;
  if (pos >= line_end) return false;
  token->begin = pos;
  while (pos < line_end && !cfkw_is_space(*pos)) pos++;
  token->end = pos;
  *next_pos = pos;
  return true;
}

static bool cfkw_token_equals(const CfkwToken* token, const char* text) {
  size_t len = strlen(text);
  return (size_t)(token->end - token->begin) == len &&
         memcmp(token->begin, text, len) == 0;
}

bool cf_parse_kissat_wrapper_output(const char* output, size_t output_len,
                                    int32_t variables, int* status_out,
                                    CfIntVec* model_out) {
  int status = 0; /* CF_RESULT_UNKNOWN */
  bool have_verdict = false;
  bool model_started = false;
  bool model_done = false;
  bool dense_ready = false;
  CfIntVec parsed_model;
  const char* pos;
  const char* end;
  bool ok = false;

  if (model_out == NULL) return false;
  model_out->len = 0;
  if (output == NULL) output_len = 0;
  if (variables < 0) variables = 0;
  memset(&parsed_model, 0, sizeof(parsed_model));

  pos = output;
  end = output + output_len;
  while (pos < end) {
    const char* line_end = pos;
    const char* cursor;
    CfkwToken tag;
    while (line_end < end && *line_end != '\n') line_end++;
    cursor = pos;
    if (!cfkw_next_token(cursor, line_end, &cursor, &tag)) {
      /* blank line: upstream's `tokens >> tag` fails and it continues */
    } else if (cfkw_token_equals(&tag, "c")) {
      /* whole-line comment skip */
    } else if (cfkw_token_equals(&tag, "s")) {
      CfkwToken verdict;
      CfkwToken extra;
      const char* after;
      if (have_verdict) goto done;
      have_verdict = true;
      if (!cfkw_next_token(cursor, line_end, &after, &verdict)) goto done;
      cursor = after;
      if (cfkw_token_equals(&verdict, "SATISFIABLE")) {
        status = 10;
      } else if (cfkw_token_equals(&verdict, "UNSATISFIABLE")) {
        status = 20;
      } else if (cfkw_token_equals(&verdict, "UNKNOWN")) {
        status = 0;
      } else {
        goto done;
      }
      if (cfkw_next_token(cursor, line_end, &after, &extra)) goto done;
    } else if (cfkw_token_equals(&tag, "v")) {
      CfkwToken token;
      const char* after;
      if (model_done) goto done;
      model_started = true;
      cursor = tag.end;
      while (cfkw_next_token(cursor, line_end, &after, &token)) {
        int32_t literal;
        cursor = after;
        if (!cfkw_parse_int_token(token.begin, token.end, &literal)) goto done;
        if (literal == 0) {
          CfkwToken trailing;
          const char* after_trailing;
          model_done = true;
          if (cfkw_next_token(cursor, line_end, &after_trailing, &trailing)) goto done;
          break;
        }
        {
          int64_t var64 = literal < 0 ? -(int64_t)literal : (int64_t)literal;
          size_t slot;
          if (var64 < 1 || var64 > (int64_t)variables) goto done;
          if (!dense_ready) {
            if (!cf_intvec_resize(&parsed_model, (size_t)variables)) goto done;
            dense_ready = true;
          }
          slot = (size_t)var64 - 1;
          if (parsed_model.data[slot] != 0 && parsed_model.data[slot] != literal)
            goto done;
          parsed_model.data[slot] = literal;
        }
      }
    } else {
      goto done;
    }
    pos = line_end < end ? line_end + 1 : line_end;
  }

  if (!have_verdict) goto done;
  if (status == 10) {
    size_t i;
    if (!model_started || !model_done) goto done;
    if (parsed_model.len != (size_t)variables) goto done;
    for (i = 0; i < parsed_model.len; i++) {
      if (parsed_model.data[i] == 0) goto done;
    }
    /* variables == 0 with an empty (never allocated) dense model is
     * the upstream corner too: len 0 == variables passes. */
    CfIntVec_free(model_out);
    *model_out = parsed_model;
    memset(&parsed_model, 0, sizeof(parsed_model));
  } else if (model_started) {
    goto done;
  }
  if (status_out != NULL) *status_out = status;
  ok = true;
done:
  CfIntVec_free(&parsed_model);
  if (!ok) model_out->len = 0;
  return ok;
}

/* ---- vendored-Kissat in-process main slice (IPASIR) ---- */

bool cf_kissat_wrapper_have_inprocess(void) {
#if defined(SYNSAT_HAVE_KISSAT_LIB)
  return true;
#else
  return false;
#endif
}

#if defined(SYNSAT_HAVE_KISSAT_LIB)
typedef struct {
  uint64_t deadline_ns;
} CfkwDeadline;

/* kissat terminate callback: nonzero asks the solver to stop, which
 * reads back as UNKNOWN (10/20/0 are the only kissat_solve results),
 * mirroring the subprocess path's timeout fall-through. */
static int cfkw_terminate(void* state) {
  const CfkwDeadline* deadline = (const CfkwDeadline*)state;
  return deadline != NULL && cf_now_ns() >= deadline->deadline_ns;
}
#endif

bool cf_kissat_wrapper_solve_inprocess(const CfCnfFormula* cnf,
                                       int32_t declared_variables,
                                       double timeout_seconds,
                                       int* status_out, CfIntVec* model_out) {
  if (status_out != NULL) *status_out = 0; /* CF_RESULT_UNKNOWN (cf_solver.h) */
  if (model_out != NULL) model_out->len = 0;
  if (cnf == NULL || model_out == NULL) return false;
#if !defined(SYNSAT_HAVE_KISSAT_LIB)
  (void)declared_variables;
  (void)timeout_seconds;
  return false;
#else
  {
    int32_t max_var = cf_cnf_max_variable(cnf);
    int32_t nvars = declared_variables > 0 ? declared_variables : 0;
    kissat* solver;
    CfkwDeadline deadline;
    bool have_deadline = false;
    size_t ci;
    int res;
    int status;

    if (max_var > nvars) nvars = max_var;
    solver = kissat_init();
    if (solver == NULL) return false;
    /* Stdout purity, mirroring the helper's -q: "quiet" (not
     * "verbose", whose 0 is still a printing level) drives
     * kissat_verbosity() to -1, suppressing progress reports. */
    (void)kissat_set_option(solver, "quiet", 1);
    (void)kissat_set_option(solver, "verbose", 0);
    if (nvars > 0) kissat_reserve(solver, (int)nvars);
    if (isfinite(timeout_seconds) && timeout_seconds > 0) {
      uint64_t budget_ns;
      uint64_t now_ns = cf_now_ns();
      if (timeout_seconds >= 1.8e19 / 1000000000.0) {
        budget_ns = UINT64_MAX / 2;
      } else {
        budget_ns = (uint64_t)(timeout_seconds * 1000000000.0);
      }
      deadline.deadline_ns =
          budget_ns > UINT64_MAX - now_ns ? UINT64_MAX : now_ns + budget_ns;
      have_deadline = true;
    }
    if (have_deadline)
      kissat_set_terminate(solver, &deadline, cfkw_terminate);
    for (ci = 0; ci < cnf->len; ci++) {
      size_t j;
      for (j = 0; j < cnf->clauses[ci].len; j++)
        kissat_add(solver, (int)cnf->clauses[ci].data[j]);
      kissat_add(solver, 0);
    }
    res = kissat_solve(solver);
    status = (res == CF_RESULT_SAT || res == CF_RESULT_UNSAT)
                 ? res
                 : CF_RESULT_UNKNOWN;
    if (status == CF_RESULT_SAT) {
      int32_t var;
      if (nvars > 0 && !cf_intvec_resize(model_out, (size_t)nvars)) {
        kissat_release(solver);
        model_out->len = 0;
        return false;
      }
      /* Dense model over 1..nvars like the strict parser's: entry
       * var-1 = signed literal. kissat_value 0 (don't-care, e.g. a
       * declared variable in no clause) reads as false. */
      for (var = 1; var <= nvars; var++) {
        model_out->data[var - 1] =
            kissat_value(solver, (int)var) > 0 ? var : -var;
      }
    }
    kissat_release(solver);
    if (status_out != NULL) *status_out = status;
    return true;
  }
#endif
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
