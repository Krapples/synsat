/* cf_exploratory.c - opt-in exploratory symmetry probe (see header).
 *
 * Contract safeguards:
 * - No PATH lookup: cf_main validates strict absoluteness before calling
 *   here, and this module additionally requires an executable file.
 * - The helper sees the ORIGINAL CNF path (plain bytes), never an internal
 *   or transformed temp rewrite.
 * - cf_external_run_to_file streams helper stdout to an exclusive temp so
 *   verbose helpers cannot accumulate in RAM; stderr goes to the null
 *   device; timeouts kill the whole process tree.
 * - A refutation requires BOTH helper success (started, not timed out,
 *   exit 0) AND a parseable DIMACS rewrite containing an empty clause
 *   (cf_cnf_file_has_empty_clause). A SAT rewrite, non-empty rewrite,
 *   helper error, timeout or missing engine never counts as a refutation.
 * - No proof file is requested or produced: Satsuma's optional proof is
 *   SR/VeriPB, not the contracted DRUP/LRUP replayable format.
 */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include "cf_exploratory.h"
#include "cf_external.h"
#include "cf_large_id.h"
#include "cf_symmetry.h"
#include "cf_tempfile.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

void cf_exploratory_result_init(CfExploratoryResult* result) {
  if (result == NULL) return;
  memset(result, 0, sizeof(*result));
  result->exit_code = -1;
}

static void cf_exploratory_set_diag(CfExploratoryResult* result, const char* text) {
  snprintf(result->diag, sizeof(result->diag), "%s", text);
}

static bool cf_exploratory_create_temp(const char* prefix, const char* suffix,
                                       char* path_out, size_t path_cap) {
  FILE* created = NULL;
  bool ok;
  path_out[0] = '\0';
  ok = cf_create_exclusive_temp_file(prefix, suffix, path_out, path_cap, &created);
  if (created != NULL) fclose(created);
  return ok;
}

void cf_exploratory_probe(const char* engine_path, const char* cnf_path,
                          double time_limit_seconds, CfExploratoryResult* result) {
  CfExternalRun run;
  const char* argv[8];
  cf_exploratory_result_init(result);
  if (engine_path == NULL || cnf_path == NULL) {
    cf_exploratory_set_diag(result, "missing engine or input path");
    result->status = CF_EXPLORATORY_HELPER_ERROR;
    return;
  }
  if (!cf_large_id_is_executable(engine_path)) {
    cf_exploratory_set_diag(result, "helper path is missing or not executable");
    result->status = CF_EXPLORATORY_HELPER_ERROR;
    return;
  }
  if (!cf_exploratory_create_temp("synsat-exploratory-", ".cnf",
                                  result->rewrite_path, sizeof(result->rewrite_path)) ||
      !cf_exploratory_create_temp("synsat-exploratory-out-", ".txt",
                                  result->stdout_path, sizeof(result->stdout_path))) {
    cf_exploratory_set_diag(result, "cannot create temporary files");
    result->status = CF_EXPLORATORY_HELPER_ERROR;
    return;
  }
  (void)cf_cnf_file_counts(cnf_path, &result->vars_before, &result->clauses_before);

  argv[0] = engine_path;
  argv[1] = "fix";
  argv[2] = "--file";
  argv[3] = cnf_path;
  argv[4] = "--out-file";
  argv[5] = result->rewrite_path;
  argv[6] = NULL;
  cf_external_run_init(&run);
  run = cf_external_run_to_file(argv, time_limit_seconds, result->stdout_path);
  result->started = run.started;
  result->timed_out = run.timed_out;
  result->exit_code = run.exit_code;
  result->seconds = run.seconds;
  cf_external_run_free(&run);

  if (!result->started) {
    cf_exploratory_set_diag(result, "could not start helper");
    result->status = CF_EXPLORATORY_HELPER_ERROR;
    return;
  }
  if (result->timed_out) {
    cf_exploratory_set_diag(result, "helper timed out");
    result->status = CF_EXPLORATORY_HELPER_ERROR;
    return;
  }
  if (result->exit_code != 0) {
    cf_exploratory_set_diag(result, "helper exited nonzero");
    result->status = CF_EXPLORATORY_HELPER_ERROR;
    return;
  }
  (void)cf_cnf_file_counts(result->rewrite_path, &result->vars_after,
                           &result->clauses_after);
  /* Unmistakable empty-clause rewrite, verified by parsing DIMACS. */
  result->empty_clause_detected = cf_cnf_file_has_empty_clause(result->rewrite_path);
  result->status = result->empty_clause_detected ? CF_EXPLORATORY_REFUTED
                                                 : CF_EXPLORATORY_OK;
  if (!result->empty_clause_detected)
    cf_exploratory_set_diag(result, "no empty-clause rewrite");
}

/* Minimal JSON string escaping (control chars, quote, backslash) so
 * absolute Windows paths with backslashes are valid JSON. */
static bool cf_exploratory_write_json_string(FILE* out, const char* text) {
  const unsigned char* p = (const unsigned char*)text;
  if (fputc('"', out) == EOF) return false;
  for (; *p != '\0'; p++) {
    int ch = *p;
    if (ch == '"' || ch == '\\') {
      if (fputc('\\', out) == EOF || fputc(ch, out) == EOF) return false;
    } else if (ch < 0x20) {
      char buf[8];
      snprintf(buf, sizeof(buf), "\\u%04x", (unsigned)ch);
      if (fputs(buf, out) == EOF) return false;
    } else {
      if (fputc(ch, out) == EOF) return false;
    }
  }
  return fputc('"', out) != EOF;
}

bool cf_exploratory_write_report(const char* report_path, const char* engine_path,
                                 const CfExploratoryResult* result) {
  FILE* out = NULL;
  const char* outcome;
  bool ok = true;
  if (report_path == NULL || report_path[0] == '\0' || result == NULL) return false;
  outcome = result->status == CF_EXPLORATORY_REFUTED
                ? "unverified_refutation"
                : (result->status == CF_EXPLORATORY_OK ? "no_refutation" : "helper_error");
#if defined(_WIN32)
  if (fopen_s(&out, report_path, "wb") != 0) return false;
#else
  out = fopen(report_path, "wb");
  if (out == NULL) return false;
#endif
  ok &= fputs("{\"helper_path\":", out) != EOF;
  ok &= cf_exploratory_write_json_string(out, engine_path != NULL ? engine_path : "");
  ok &= fprintf(out,
                ",\"outcome\":\"%s\",\"started\":%s,\"exit_code\":%d,"
                "\"timed_out\":%s,\"elapsed_s\":%.15g,"
                "\"vars_before\":%" PRIu32 ",\"vars_after\":%" PRIu32 ","
                "\"clauses_before\":%" PRIu32 ",\"clauses_after\":%" PRIu32 ","
                "\"empty_clause_rewrite\":%s,\"proof_file\":null,"
                "\"proof_status\":\"SR/VeriPB only; no contracted DRUP/LRUP replay\","
                "\"certified\":false}\n",
                outcome, result->started ? "true" : "false", result->exit_code,
                result->timed_out ? "true" : "false", result->seconds,
                result->vars_before, result->vars_after, result->clauses_before,
                result->clauses_after,
                result->empty_clause_detected ? "true" : "false") > 0;
  if (fclose(out) != 0) ok = false;
  return ok;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
