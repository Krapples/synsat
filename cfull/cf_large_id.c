/* cf_large_id.c - opt-in direct external admission for over-cap DIMACS.
 *
 * Contract: the supplied engine is invoked on the ORIGINAL CNF bytes only,
 * with an explicitly supplied absolute engine path (no PATH lookup). A SAT
 * verdict is accepted only after an independent streaming check of the
 * emitted model against every clause of the original CNF. An external
 * UNSAT verdict is never certified here: it is refused cleanly so the
 * CLI reports UNKNOWN (exit 0), never exit 20. */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L /* access/fileno under -std=c17 */
#endif
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include "cf_large_id.h"
#include "cf_dimacs.h"
#include "cf_external.h"
#include "cf_solver.h" /* cf_now_ns */

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <io.h>
#include <Windows.h>
#else
#include <unistd.h>
#endif

/* ------------------------------------------------------------------ */
/* path validation                                                     */

bool cf_large_id_is_absolute(const char* path) {
  if (path == NULL || path[0] == '\0') return false;
#if defined(_WIN32)
  /* Drive-rooted (C:\..., C:/...) or UNC (\\server\share). */
  if (path[0] == '\\' && path[1] == '\\') return true;
  return ((path[0] >= 'A' && path[0] <= 'Z') ||
          (path[0] >= 'a' && path[0] <= 'z')) &&
         path[1] == ':' && (path[2] == '\\' || path[2] == '/');
#else
  return path[0] == '/';
#endif
}

bool cf_large_id_is_executable(const char* path) {
  if (!cf_large_id_is_absolute(path)) return false;
#if defined(_WIN32)
  {
    DWORD attr = GetFileAttributesA(path);
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) != 0)
      return false;
    return _access(path, 0) == 0;
  }
#else
  return access(path, X_OK) == 0;
#endif
}

void cf_large_id_result_free(CfLargeIdResult* result) {
  if (result == NULL) return;
  free(result->model);
  result->model = NULL;
}

/* ------------------------------------------------------------------ */
/* line reader for arbitrarily long engine stdout lines                 */

static bool cf_lid_read_line(FILE* in, char** line, size_t* cap) {
  size_t len = 0;
  if (*cap < 4096) {
    size_t grown = 4096;
    char* next = (char*)realloc(*line, grown);
    if (next == NULL) return false;
    *line = next;
    *cap = grown;
  }
  for (;;) {
    if (fgets(*line + len, (int)(*cap - len), in) == NULL) return len > 0;
    len += strlen(*line + len);
    if (len > 0 && (*line)[len - 1] == '\n') return true;
    if (feof(in)) return true;
    if (*cap > (size_t)INT_MAX / 2) return false;
    {
      size_t grown = *cap * 2;
      char* next = (char*)realloc(*line, grown);
      if (next == NULL) return false;
      *line = next;
      *cap = grown;
    }
  }
}

/* ------------------------------------------------------------------ */
/* model parse from `s SATISFIABLE` + `v ... 0` stdout                  */

typedef struct {
  int8_t* values; /* 0 = unassigned, +1 = true, -1 = false */
  int32_t declared;
  uint64_t model_vars;
  uint64_t conflicts;
  int sat_lines;
  int unsat_lines;
  int other_s_lines;
  bool saw_zero;
  bool after_zero;
  bool read_error;
  char diag[256];
} CfLidModel;

static bool cf_lid_is_word_end(char c) {
  return c == '\0' || c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static void cf_lid_set_diag(CfLidModel* m, const char* text) {
  if (m->diag[0] == '\0') snprintf(m->diag, sizeof(m->diag), "%s", text);
}

static void cf_lid_parse_v(CfLidModel* m, const char* p) {
  while (*p != '\0') {
    char* end = NULL;
    long long lit;
    int32_t var;
    int8_t sign;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p == '\0') break;
    errno = 0;
    lit = strtoll(p, &end, 10);
    if (end == p || !cf_lid_is_word_end(*end) || errno == ERANGE ||
        lit < INT32_MIN || lit > INT32_MAX) {
      cf_lid_set_diag(m, "malformed v-line literal");
      m->read_error = true;
      return;
    }
    p = end;
    if (lit == 0) {
      if (m->saw_zero) {
        /* A second terminator with no assignments between is harmless;
         * any assignment after the first terminator is rejected below. */
        continue;
      }
      m->saw_zero = true;
      continue;
    }
    if (m->saw_zero) {
      m->after_zero = true;
      cf_lid_set_diag(m, "assignment after model terminator");
      m->read_error = true;
      return;
    }
    var = lit < 0 ? (int32_t)(-lit) : (int32_t)lit;
    if (var < 1 || var > m->declared) {
      cf_lid_set_diag(m, "model variable outside declared range");
      m->read_error = true;
      return;
    }
    sign = lit > 0 ? 1 : -1;
    if (m->values[var] != 0 && m->values[var] != sign) {
      m->conflicts++;
      cf_lid_set_diag(m, "conflicting duplicate model assignment");
      m->read_error = true;
      return;
    }
    m->values[var] = sign;
    m->model_vars++;
  }
}

static void cf_lid_parse_s(CfLidModel* m, const char* p) {
  char word[32];
  size_t n = 0;
  while (*p == ' ' || *p == '\t') p++;
  while (*p != '\0' && !cf_lid_is_word_end(*p) && n + 1 < sizeof(word))
    word[n++] = *p++;
  word[n] = '\0';
  if (strcmp(word, "SATISFIABLE") == 0) m->sat_lines++;
  else if (strcmp(word, "UNSATISFIABLE") == 0) m->unsat_lines++;
  else m->other_s_lines++;
}

static bool cf_lid_parse_model_file(FILE* out, CfLidModel* m) {
  char* line = NULL;
  size_t cap = 0;
  bool ok;
  while (cf_lid_read_line(out, &line, &cap)) {
    const char* p = line;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == 's' && (p[1] == ' ' || p[1] == '\t' || p[1] == '\r' || p[1] == '\n'))
      cf_lid_parse_s(m, p + 1);
    else if (*p == 'v' &&
             (p[1] == ' ' || p[1] == '\t' || p[1] == '\r' || p[1] == '\n'))
      cf_lid_parse_v(m, p + 1);
    /* 'c' comment lines and blank lines are ignored. */
    if (m->read_error) break;
  }
  ok = !m->read_error && !ferror(out);
  free(line);
  return ok;
}

/* ------------------------------------------------------------------ */
/* independent all-clause check of the ORIGINAL CNF                     */

typedef struct {
  int8_t* values;
  int32_t expected_declared;
  uint64_t clauses;
  uint64_t literals;
  uint64_t first_failed_clause;
} CfLidClauseCtx;

static bool cf_lid_check_header(void* ctx, int32_t declared) {
  CfLidClauseCtx* c = (CfLidClauseCtx*)ctx;
  return declared == c->expected_declared && declared > 0;
}

static bool cf_lid_check_clause(void* ctx, const int32_t* clause, size_t n) {
  CfLidClauseCtx* c = (CfLidClauseCtx*)ctx;
  size_t i;
  bool satisfied = false;
  for (i = 0; i < n; i++) {
    int32_t lit = clause[i];
    int32_t var = lit < 0 ? -lit : lit;
    int8_t value;
    if (var < 1 || var > c->expected_declared) return false;
    value = c->values[var];
    if ((lit > 0 && value > 0) || (lit < 0 && value < 0)) {
      satisfied = true;
      break;
    }
  }
  if (!satisfied) {
    c->first_failed_clause = c->clauses + 1;
    return false;
  }
  c->clauses++;
  c->literals += (uint64_t)n;
  return true;
}

/* reason_out: 0 on success, 1 when a clause is falsified, 2 when the
 * original CNF itself cannot be parsed/closed. */
static bool cf_lid_validate_all_clauses(const char* cnf_path, CfLidModel* m,
                                        uint64_t* clauses_out,
                                        uint64_t* literals_out, int* reason_out,
                                        char* diag, size_t diag_cap) {
  if (reason_out != NULL) *reason_out = 0;
  FILE* cnf = NULL;
  CfDimacsCallbacks cb;
  CfLidClauseCtx ctx;
  bool ok;
#if defined(_WIN32)
  if (fopen_s(&cnf, cnf_path, "rb") != 0) cnf = NULL;
#else
  cnf = fopen(cnf_path, "rb");
#endif
  if (cnf == NULL) {
    if (reason_out != NULL) *reason_out = 2;
    snprintf(diag, diag_cap, "cannot reopen original CNF for model check");
    return false;
  }
  memset(&ctx, 0, sizeof(ctx));
  ctx.values = m->values;
  ctx.expected_declared = m->declared;
  cb.ctx = &ctx;
  cb.on_header = cf_lid_check_header;
  cb.on_clause = cf_lid_check_clause;
  ok = cf_read_dimacs(cnf, NULL, &cb);
  fclose(cnf);
  *clauses_out = ctx.clauses;
  *literals_out = ctx.literals;
  if (!ok) {
    if (ctx.first_failed_clause != 0) {
      if (reason_out != NULL) *reason_out = 1;
      snprintf(diag, diag_cap,
               "model falsifies clause %" PRIu64 " of original CNF",
               ctx.first_failed_clause);
    } else {
      if (reason_out != NULL) *reason_out = 2;
      snprintf(diag, diag_cap,
               "invalid or incomplete original CNF during model check");
    }
  }
  return ok;
}

static bool cf_lid_read_header_declared(const char* cnf_path, int32_t* declared_out) {
  FILE* cnf = NULL;
  char line[4096];
  bool found = false;
#if defined(_WIN32)
  if (fopen_s(&cnf, cnf_path, "rb") != 0) cnf = NULL;
#else
  cnf = fopen(cnf_path, "rb");
#endif
  if (cnf == NULL) return false;
  while (fgets(line, sizeof(line), cnf) != NULL) {
    const char* p;
    long long variables = 0, clauses = 0;
    int n = 0;
    if (strncmp(line, "p cnf", 5) != 0) continue;
    p = line + 5;
    while (n < 2) {
      char* end = NULL;
      long long value;
      while (*p == ' ' || *p == '\t') p++;
      if (*p < '0' || *p > '9') break;
      errno = 0;
      value = strtoll(p, &end, 10);
      if (errno == ERANGE || end == p) break;
      p = end;
      if (n == 0) variables = value;
      else clauses = value;
      n++;
    }
    if (n == 2 && variables > 0 && variables <= INT32_MAX && clauses >= 0) {
      *declared_out = (int32_t)variables;
      found = true;
    }
    break;
  }
  fclose(cnf);
  return found;
}

/* ------------------------------------------------------------------ */
/* admission entry point                                                */

void cf_large_id_admit(const char* engine_path, const char* cnf_path,
                       int32_t declared, double time_limit_seconds,
                       const char* stdout_path, CfLargeIdResult* result) {
  const char* argv[3];
  CfExternalRun run;
  FILE* out = NULL;
  CfLidModel m;
  uint64_t check_start;
  memset(result, 0, sizeof(*result));
  result->status = CF_LARGE_ID_ENGINE_ERROR;
  result->declared = declared;
  snprintf(result->diag, sizeof(result->diag), "large-id-engine admission failed");

  if (declared <= 0 || cnf_path == NULL || stdout_path == NULL ||
      !cf_large_id_is_executable(engine_path)) {
    snprintf(result->diag, sizeof(result->diag),
             "large-id-engine path is missing, not executable, or not absolute");
    return;
  }
  argv[0] = engine_path;
  argv[1] = cnf_path;
  argv[2] = NULL;
  run = cf_external_run_to_file(argv, time_limit_seconds, stdout_path);
  result->engine_seconds = run.seconds;
  result->engine_exit_code = run.exit_code;
  if (run.timed_out) {
    result->status = CF_LARGE_ID_TIMEOUT;
    snprintf(result->diag, sizeof(result->diag), "large-id-engine timed out");
    return;
  }
  if (!run.started) {
    result->status = CF_LARGE_ID_ENGINE_ERROR;
    snprintf(result->diag, sizeof(result->diag), "cannot start large-id-engine");
    return;
  }
  /* Refuse a certified-less UNSAT outcome immediately (exit 20 or an
   * `s UNSATISFIABLE` line); UNKNOWN semantics, never exit 20. */
  if (run.exit_code == 20) {
    result->status = CF_LARGE_ID_UNSAT_REFUSED;
    snprintf(result->diag, sizeof(result->diag),
             "external UNSAT is not a contracted proof");
    return;
  }
  if (run.exit_code != 0 && run.exit_code != 10) {
    result->status = CF_LARGE_ID_ENGINE_ERROR;
    snprintf(result->diag, sizeof(result->diag),
             "large-id-engine exited with code %d", run.exit_code);
    return;
  }

#if defined(_WIN32)
  if (fopen_s(&out, stdout_path, "rb") != 0) out = NULL;
#else
  out = fopen(stdout_path, "rb");
#endif
  if (out == NULL) {
    snprintf(result->diag, sizeof(result->diag),
             "cannot read large-id-engine stdout");
    return;
  }
  memset(&m, 0, sizeof(m));
  m.declared = declared;
  m.values = (int8_t*)malloc((size_t)declared + 1);
  if (m.values == NULL) {
    fclose(out);
    snprintf(result->diag, sizeof(result->diag),
             "out of memory allocating model for %d variables", declared);
    return;
  }
  memset(m.values, 0, (size_t)declared + 1);
  if (!cf_lid_parse_model_file(out, &m)) {
    free(m.values);
    fclose(out);
    result->status = m.unsat_lines > 0 ? CF_LARGE_ID_UNSAT_REFUSED
                                       : CF_LARGE_ID_INVALID_MODEL;
    snprintf(result->diag, sizeof(result->diag), "%s",
             m.diag[0] != '\0'
                 ? m.diag
                 : (m.unsat_lines > 0 ? "external UNSAT is not a contracted proof"
                                      : "malformed engine model output"));
    return;
  }
  fclose(out);
  result->model_vars = m.model_vars;
  if (m.unsat_lines > 0 || m.other_s_lines > 0 || m.sat_lines != 1 ||
      !m.saw_zero || m.after_zero || m.conflicts != 0) {
    free(m.values);
    result->status = m.unsat_lines > 0 ? CF_LARGE_ID_UNSAT_REFUSED
                                       : CF_LARGE_ID_INVALID_MODEL;
    if (m.unsat_lines > 0)
      snprintf(result->diag, sizeof(result->diag),
               "external UNSAT is not a contracted proof");
    else if (!m.saw_zero || m.after_zero)
      snprintf(result->diag, sizeof(result->diag),
               "engine model output is truncated or has trailing assignments");
    else
      snprintf(result->diag, sizeof(result->diag), "%s",
               m.diag[0] != '\0' ? m.diag : "invalid engine SAT verdict");
    return;
  }

  /* Existing solver semantics use -variable for any unassigned declared
   * variable, so complete the partial model before clause checking. */
  {
    int32_t v;
    for (v = 1; v <= declared; v++)
      if (m.values[v] == 0) m.values[v] = -1;
  }
  check_start = cf_now_ns();
  {
    int reason = 0;
    if (!cf_lid_validate_all_clauses(cnf_path, &m, &result->clauses_checked,
                                     &result->literals_checked, &reason,
                                     result->diag, sizeof(result->diag))) {
      free(m.values);
      result->status = reason == 1 ? CF_LARGE_ID_INVALID_MODEL
                                   : CF_LARGE_ID_BAD_INPUT;
      return;
    }
  }
  result->check_seconds =
      (double)(cf_now_ns() - check_start) / 1000000000.0;
  result->model = m.values;
  result->status = CF_LARGE_ID_OK;
  snprintf(result->diag, sizeof(result->diag),
           "checked OK: %" PRIu64 " clauses, %" PRIu64 " literals, %" PRIu64
           " explicit model vars",
           result->clauses_checked, result->literals_checked, result->model_vars);
}

bool cf_large_id_check_emitted_model(const char* cnf_path, const char* output_path,
                                     char* diag, size_t diag_cap,
                                     uint64_t* clauses_checked_out) {
  int32_t declared = 0;
  FILE* out = NULL;
  CfLidModel m;
  uint64_t literals = 0;
  bool ok;
  if (diag != NULL && diag_cap > 0) diag[0] = '\0';
  if (clauses_checked_out != NULL) *clauses_checked_out = 0;
  if (!cf_lid_read_header_declared(cnf_path, &declared)) {
    if (diag != NULL && diag_cap > 0)
      snprintf(diag, diag_cap, "cannot read CNF header");
    return false;
  }
#if defined(_WIN32)
  if (fopen_s(&out, output_path, "rb") != 0) out = NULL;
#else
  out = fopen(output_path, "rb");
#endif
  if (out == NULL) {
    if (diag != NULL && diag_cap > 0)
      snprintf(diag, diag_cap, "cannot read emitted model file");
    return false;
  }
  memset(&m, 0, sizeof(m));
  m.declared = declared;
  m.values = (int8_t*)malloc((size_t)declared + 1);
  if (m.values == NULL) {
    fclose(out);
    if (diag != NULL && diag_cap > 0)
      snprintf(diag, diag_cap, "model allocation failed");
    return false;
  }
  memset(m.values, 0, (size_t)declared + 1);
  ok = cf_lid_parse_model_file(out, &m);
  fclose(out);
  if (!ok || m.sat_lines != 1 || m.unsat_lines != 0 || m.other_s_lines != 0 ||
      !m.saw_zero || m.after_zero || m.conflicts != 0) {
    free(m.values);
    if (diag != NULL && diag_cap > 0)
      snprintf(diag, diag_cap, "%s",
               m.diag[0] != '\0' ? m.diag : "invalid emitted SAT model");
    return false;
  }
  {
    int32_t v;
    for (v = 1; v <= declared; v++)
      if (m.values[v] == 0) m.values[v] = -1;
  }
  ok = cf_lid_validate_all_clauses(cnf_path, &m, clauses_checked_out, &literals,
                                   NULL,
                                   diag != NULL && diag_cap > 0 ? diag : m.diag,
                                   diag != NULL && diag_cap > 0 ? diag_cap
                                                                : sizeof(m.diag));
  free(m.values);
  return ok;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
