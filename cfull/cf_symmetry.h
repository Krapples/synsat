/* cf_symmetry.h - sequential --symmetry (satsuma fix) support and the
 * shared --dump-transformed-cnf helpers, transliterated from the
 * file-local machinery in cdcl/main.cpp (Phase 10b):
 *   - resolve_satsuma (main.cpp:2782-2789): explicit --satsuma path
 *     as given, else resolve_helper_path (beside-exe, $SYNSAT_SATSUMA,
 *     PATH); unresolved reports the bare helper name for log lines.
 *   - the sequential satsuma run (main.cpp:2815-2858): exclusive-create
 *     temp output, `satsuma fix --file <input> --out-file <temp>`
 *     through cf_external_run (cf_external.h), applied/not-applied
 *     diagnosis with upstream's exact why-strings, and the small-output
 *     empty-clause refutation probe (satsuma writes a lone empty
 *     clause when it refutes the formula itself).
 *   - the dump helpers (main.cpp:2706-2741): overwrite-the-input
 *     guard (filesystem::equivalent), DIMACS clauses dump, and the
 *     verbatim file copy used for the symmetry output. Error strings
 *     are the upstream exception what() texts; the caller prints
 *     "synsat: <err>" and exits 2, as upstream's top-level catch does.
 *   - satsuma model projection (main.cpp:4520-4645, check half): size
 *     by the largest variable occurring in the original clauses or
 *     the model, project, and check every original clause (the
 *     repair solve itself stays in cf_main.c, sharing the bounded
 *     timer/progress machinery with the binary/feature repairs).
 *
 * The satsuma output temp file is caller-owned: cf_run_satsuma_fix
 * pre-creates it exclusive-create (so a pre-planted file/symlink at a
 * guessed name is rejected, as upstream) and the caller removes it
 * when done. The same runner serves --kissat-wrapper slice B
 * (refutation-only, different temp prefix) in cf_main.c.
 */
#ifndef CFULL_CF_SYMMETRY_H
#define CFULL_CF_SYMMETRY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cf_binary_factor.h" /* CfCnfFormula, cf_cnf_project_model */
#include "cf_vec.h"

const char* cf_satsuma_helper_name(void);

/* resolve_satsuma (main.cpp:2782-2789). Writes the resolved path (or,
 * when unresolved, the bare helper name for the log line) into
 * out[0..cap) NUL-terminated. Returns true when a path resolved:
 * an explicit non-empty path resolves as given even when it does not
 * exist; otherwise beside-exe (existing file), then $SYNSAT_SATSUMA
 * as given, then PATH. out/cap must be valid (cap > 0). */
bool cf_resolve_satsuma(const char* explicit_path, const char* argv0, char* out,
                        size_t cap);

/* Outcome of one `satsuma fix` run. applied is derived by
 * cf_satsuma_fix_why() == NULL; refuted is set only for an applied
 * run whose output is < 4096 bytes and contains an empty clause. */
typedef struct {
  bool started;
  bool timed_out;
  int exit_code; /* -1 when not started/timed out (cf_external) */
  double seconds;
  bool size_ok;      /* output_path could be stat'd */
  uint64_t output_size;
  bool refuted;
  char output_path[8192]; /* exclusive-create temp output file */
} CfSatsumaFixResult;

void cf_satsuma_fix_result_init(CfSatsumaFixResult* result);

/* The upstream not-applied reason (main.cpp:2837-2840), in upstream
 * precedence order; NULL when the run applied. */
const char* cf_satsuma_fix_why(const CfSatsumaFixResult* result);
bool cf_satsuma_fix_applied(const CfSatsumaFixResult* result);

/* Pre-create the exclusive temp output (prefix + unique + ".cnf" in
 * the OS temp dir; temp_prefix NULL means "synsat-symmetry-"), then
 * run {satsuma_path, "fix", "--file", input_path, "--out-file",
 * output_path} under cf_external_run with limit_seconds (<= 0 = no
 * timeout), exactly as main.cpp:2823-2833. When resolved is false no
 * process is started (the empty ExternalRun upstream). *result is
 * reinitialized. */
void cf_run_satsuma_fix(const char* satsuma_path, bool resolved,
                        const char* input_path, double limit_seconds,
                        const char* temp_prefix, CfSatsumaFixResult* result);

/* File size via stat; false when the path cannot be stat'd. */
bool cf_file_size_bytes(const char* path, uint64_t* out_size);

/* True when the plain DIMACS file at path parses and contains at
 * least one empty clause (the satsuma self-refutation shape). Any
 * parse failure reads false, as upstream's read_dimacs probe does. */
bool cf_cnf_file_has_empty_clause(const char* path);

/* Canonical formula id of a plain DIMACS file (formula_id_hex over
 * its materialized clauses); false (out_hex untouched content is
 * unspecified aside from a NUL at [0]) when the file cannot be
 * opened/parsed. declared_out (may be NULL) receives the header
 * variable count on success. */
bool cf_cnf_formula_id_from_file(const char* path, int32_t* declared_out,
                                 char out_hex[65]);

/* (declared vars, clause count) of a CNF path opened by magic bytes
 * (cf_open_cnf_input, so .gz originals count decompressed, exactly
 * as upstream's count_cnf at stats emission); false leaves both
 * outputs 0. Used for the satsuma_* stats-json telemetry. */
bool cf_cnf_file_counts(const char* path, uint32_t* vars_out, uint32_t* clauses_out);

/* Symmetry model projection check (main.cpp:4536-4561): used =
 * max(largest variable in the original clauses, largest variable
 * in the model); assignment_out becomes the indexed projection over
 * 1..used (entries are signed literals or 0) via
 * cf_cnf_project_model. Returns 1 when the projection satisfies
 * every original clause, 0 when not, -1 on allocation failure.
 * used_out (may be NULL) receives `used`. */
int cf_symmetry_project_model(const CfCnfFormula* original, const int32_t* model,
                              size_t model_len, CfIntVec* assignment_out,
                              int32_t* used_out);

/* ---- --dump-transformed-cnf shared helpers (main.cpp:2706-2741) ---- */
enum {
  CF_DUMP_OK = 0,
  CF_DUMP_GUARD = 1,  /* would overwrite the input CNF */
  CF_DUMP_READ = 2,   /* cannot read transformed CNF (file copy) */
  CF_DUMP_OPEN = 3,   /* cannot open dump_transformed_cnf output */
  CF_DUMP_FINISH = 4  /* cannot finish dump_transformed_cnf output */
};

/* Writes DIMACS ("p cnf <vars> <clause-count>" + "<lit> ... 0" per
 * clause) exactly as dump_transformed_clauses streams it. False on
 * any write failure. */
bool cf_write_dimacs_formula(FILE* out, int32_t vars_count, const CfCnfFormula* clauses);

/* guard_dump_path: fails with CF_DUMP_GUARD (err = "dump_transformed_cnf
 * would overwrite the input CNF") when dump_path and input_path both
 * exist and denote the same file (std::filesystem::equivalent:
 * device+inode identity, with a canonical-path fallback). A NULL or
 * empty path on either side is never a guard hit, as upstream. */
int cf_dump_guard_overwrite(const char* input_path, const char* dump_path, char* err,
                            size_t err_cap);

/* dump_transformed_clauses: guard, then write the DIMACS text of
 * `clauses` to dump_path (binary). Err texts are upstream's. */
int cf_dump_transformed_clauses(const char* dump_path, const char* input_path,
                                const CfCnfFormula* clauses, int32_t vars_count,
                                char* err, size_t err_cap);

/* dump_transformed_file: guard, then byte-copy source_path to
 * dump_path (the satsuma output, verbatim, comments included). */
int cf_dump_transformed_file(const char* dump_path, const char* input_path,
                             const char* source_path, char* err, size_t err_cap);

#endif /* CFULL_CF_SYMMETRY_H */
