/* cf_exploratory.h - opt-in exploratory symmetry probe.
 *
 * Runs a user-supplied, absolute-path Satsuma-compatible helper on the
 * ORIGINAL CNF before internal CDCL (`fix --file <cnf> --out-file <temp>`),
 * with helper stdout streamed to a caller-tracked temp file via
 * cf_external_run_to_file. Only a helper that starts cleanly, exits 0 and
 * writes a valid DIMACS rewrite containing an empty clause counts as an
 * unverified refutation. Nothing here emits an UNSAT verdict or a proof
 * artifact: the caller reports `s UNKNOWN` / exit 0 with an explicit
 * UNVERIFIED REFUTATION diagnostic on that outcome, and otherwise falls
 * through to the unchanged internal solve. */
#ifndef CFULL_CF_EXPLORATORY_H
#define CFULL_CF_EXPLORATORY_H

#include <stdbool.h>
#include <stdint.h>

enum {
  CF_EXPLORATORY_OK = 0,          /* helper ran, no empty-clause rewrite */
  CF_EXPLORATORY_REFUTED = 1,     /* success + verified empty-clause rewrite */
  CF_EXPLORATORY_HELPER_ERROR = 2 /* missing/spawn/timeout/nonzero exit */
};

typedef struct {
  int status;
  bool started;
  bool timed_out;
  int exit_code;
  double seconds;
  bool empty_clause_detected;
  uint32_t vars_before;
  uint32_t vars_after;
  uint32_t clauses_before;
  uint32_t clauses_after;
  char rewrite_path[8192]; /* exclusive temp file, tracked by caller */
  char stdout_path[8192];  /* exclusive temp file, tracked by caller */
  char diag[256];          /* short reason for helper-error outcomes */
} CfExploratoryResult;

void cf_exploratory_result_init(CfExploratoryResult* result);

/* Pre-create the two exclusive temp files and run the helper. The caller
 * copies rewrite_path/stdout_path into its atexit temp-cleanup registry
 * after this returns so every path (including non-refuting/error runs) is
 * removed. time_limit_seconds <= 0 means no external timeout. */
void cf_exploratory_probe(const char* engine_path, const char* cnf_path,
                          double time_limit_seconds, CfExploratoryResult* result);

/* Write one structured JSON line to report_path with helper path, outcome,
 * transform stats, proof-file status (none: SR/VeriPB only) and elapsed
 * seconds. Returns false on open/write/close failure. */
bool cf_exploratory_write_report(const char* report_path, const char* engine_path,
                                 const CfExploratoryResult* result);

#endif /* CFULL_CF_EXPLORATORY_H */
