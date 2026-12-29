/* cf_large_id.h - opt-in direct external admission for DIMACS inputs
 * exceeding CF_KMAX_DENSE_VAR (1<<24). Invoked before dense internal
 * state is allocated; only SAT models that independently validate
 * against every clause of the ORIGINAL CNF are admitted. An external
 * UNSAT verdict is never certified here and is refused cleanly. */
#ifndef CFULL_CF_LARGE_ID_H
#define CFULL_CF_LARGE_ID_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
  CF_LARGE_ID_OK = 0,
  CF_LARGE_ID_UNSAT_REFUSED, /* external UNSAT without contracted proof */
  CF_LARGE_ID_INVALID_MODEL, /* malformed, conflicting or falsifying model */
  CF_LARGE_ID_ENGINE_ERROR,  /* missing/non-executable/spawn/abnormal exit */
  CF_LARGE_ID_TIMEOUT,       /* engine exceeded the wall-clock limit */
  CF_LARGE_ID_BAD_INPUT      /* original CNF unreadable or header mismatch */
};

typedef struct {
  int status;
  int8_t* model; /* size declared+1: +1 true, -1 false; caller frees */
  int32_t declared;
  uint64_t clauses_checked;
  uint64_t literals_checked;
  uint64_t model_vars; /* explicit assignments read from engine stdout */
  double engine_seconds;
  double check_seconds;
  int engine_exit_code;
  char diag[256];
} CfLargeIdResult;

void cf_large_id_result_free(CfLargeIdResult* result);

/* Strict absolute-path test (drive-rooted or UNC on Windows, '/'-rooted
 * on POSIX) and existence/executability check. Never consults PATH. */
bool cf_large_id_is_absolute(const char* path);
bool cf_large_id_is_executable(const char* path);

/* Run engine_path with exactly one positional argument, cnf_path,
 * redirecting its stdout into the caller-created temp file stdout_path.
 * On CF_LARGE_ID_OK, result->model is a complete assignment for
 * 1..declared (unassigned declared variables expanded to false, matching
 * the internal solver's emission semantics) that satisfies every clause
 * of cnf_path. */
void cf_large_id_admit(const char* engine_path, const char* cnf_path,
                       int32_t declared, double time_limit_seconds,
                       const char* stdout_path, CfLargeIdResult* result);

/* Independently validate a solver stdout file's emitted model against
 * all clauses of cnf_path; used by the CLI test helper to check emitted
 * bytes. */
bool cf_large_id_check_emitted_model(const char* cnf_path, const char* output_path,
                                     char* diag, size_t diag_cap,
                                     uint64_t* clauses_checked_out);

#endif /* CFULL_CF_LARGE_ID_H */
