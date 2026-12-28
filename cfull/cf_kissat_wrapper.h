/* cf_kissat_wrapper.h - sequential --kissat-wrapper support pieces
 * transliterated from cdcl/main.cpp (Phase 10b):
 *   - resolve_kissat (main.cpp:2793-2800): explicit --kissat path as
 *     given, else beside-exe, $SYNSAT_KISSAT, PATH; unresolved
 *     reports the bare helper name for log lines.
 *   - slice-budget env parsing (main.cpp:763-790):
 *     SYNSAT_KWRAP_GF2_S (1.0), SYNSAT_KWRAP_SATSUMA_S (0.5),
 *     SYNSAT_KWRAP_FEATURE_S (2.0) as finite nonnegative seconds
 *     (0 disables the slice), and SYNSAT_KWRAP_GF2_PROOF (default
 *     on; "0" restores the unverified slice-A fast accept). Only
 *     consulted when the wrapper is selected; malformed values are
 *     usage errors (fail closed).
 *   - parse_kissat_wrapper_output (main.cpp:814-902): strict parser
 *     for captured stock-kissat `-q` stdout -- exactly one s verdict,
 *     a complete dense model over 1..variables for SAT, no trailing
 *     tokens, no model on a non-SAT verdict.
 *   - kwrap_model_satisfies (main.cpp:904-923) and the main-slice
 *     capture cap (main.cpp:3753-3759).
 * The slice orchestration (A GF(2) / B satsuma / C feature / main
 * kissat / plain fallback) lives in cf_main.c, mirroring upstream
 * where it is also main.cpp-local; the subprocess executions go
 * through cf_external_run{,_capture} and cf_run_satsuma_fix.
 */
#ifndef CFULL_CF_KISSAT_WRAPPER_H
#define CFULL_CF_KISSAT_WRAPPER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cf_binary_factor.h" /* CfCnfFormula */
#include "cf_vec.h"

const char* cf_kissat_helper_name(void);

/* resolve_kissat (main.cpp:2793-2800). Same contract as
 * cf_resolve_satsuma: explicit as given (true even when missing),
 * else beside-exe/$SYNSAT_KISSAT/PATH; unresolved writes the bare
 * helper name and returns false. */
bool cf_resolve_kissat(const char* explicit_path, const char* argv0, char* out,
                       size_t cap);

/* parse_kwrap_slice_env (main.cpp:767-776): unset/empty reads the
 * fallback; a set value must be a finite nonnegative number of
 * seconds consuming the whole string. False is a usage error; the
 * caller prints "synsat: <name> requires a nonnegative number of
 * seconds". */
bool cf_kwrap_parse_slice_env(const char* name, double fallback, double* out);

/* parse_kwrap_gf2_proof_env (main.cpp:785-790): unset/empty/"1" is
 * true, "0" is false, anything else is a usage error (caller prints
 * "synsat: SYNSAT_KWRAP_GF2_PROOF requires 0 or 1"). */
bool cf_kwrap_parse_gf2_proof_env(bool* out);

/* Main-kissat capture cap (main.cpp:3753-3759): 8 MiB plus 16 bytes
 * per declared variable (only for 0 < variables <= 1<<24), capped
 * at 256 MiB. */
size_t cf_kwrap_kissat_capture_cap(int32_t variables);

/* kwrap_model_satisfies (main.cpp:907-923): dense model, entry
 * var-1 holds the signed literal; every clause must contain its
 * literal. An empty clause never satisfies. */
bool cf_kwrap_model_satisfies(const CfCnfFormula* cnf, const int32_t* model,
                              size_t model_len);

/* parse_kissat_wrapper_output (main.cpp:822-902) over a captured
 * byte buffer (output_len bytes; need not hold a NUL inside the
 * first output_len bytes beyond the capture's own terminator).
 * *model_out must be initialized; on success with SAT it holds the
 * dense model (len == variables, entry var-1 = signed literal); on
 * any other success it is empty. status_out (may be NULL) receives
 * CF_RESULT_SAT/UNSAT/UNKNOWN on success. False on any shape
 * violation (no/duplicate verdict, bad verdict word, extra token,
 * incomplete/conflicting/out-of-range model, model on non-SAT,
 * trailing tokens).
 *
 * One upstream quirk preserved: model tokens are accepted before
 * the s line (the parser is a single pass; the SAT completeness
 * checks run at the end). */
bool cf_parse_kissat_wrapper_output(const char* output, size_t output_len,
                                    int32_t variables, int* status_out,
                                    CfIntVec* model_out);

/* ---- vendored-Kissat in-process main slice (IPASIR) ----
 *
 * Compiled in only when the vendored library is linked
 * (SYNSAT_KISSAT_VENDORED=ON, which defines SYNSAT_HAVE_KISSAT_LIB
 * for cfull_lib; see root CMakeLists.txt). When not compiled in,
 * cf_kissat_wrapper_have_inprocess() is false and
 * cf_kissat_wrapper_solve_inprocess() returns false, so callers fall
 * back to the subprocess helper path above unchanged. Proof-emitting
 * lanes never use this API: the IPASIR surface has no proof sink, so
 * they stay on a kissat binary (helper or kissat_vendored exe).
 *
 * cf_kissat_wrapper_have_inprocess: true iff the vendored library is
 * linked into this build.
 *
 * cf_kissat_wrapper_solve_inprocess: the plain sequential main-kissat
 * slice (cf_main.c) solved in-process over a materialized formula.
 * Verdict/model mapping is identical to the subprocess path:
 * *status_out receives CF_RESULT_SAT (10) / CF_RESULT_UNSAT (20) /
 * CF_RESULT_UNKNOWN (0) -- the same values the kissat exit code and
 * the strict parser produce -- and on SAT *model_out holds the dense
 * model (entry var-1 = signed literal, kissat don't-care reads as
 * false, exactly as cf_kwrap_model_satisfies expects; the caller
 * still verifies it with cf_kwrap_model_satisfies and still applies
 * the proof_backed_required discard rule). The model spans
 * max(declared_variables, largest clause variable). A finite
 * timeout_seconds > 0 installs kissat's terminate callback against a
 * cf_now_ns() deadline (expiry reads as UNKNOWN, mirroring the
 * subprocess timeout fall-through); timeout_seconds <= 0 or
 * non-finite means no deadline, mirroring cf_external_run_capture's
 * 0 = unbounded. Returns false (model_out emptied, *status_out =
 * CF_RESULT_UNKNOWN when non-NULL) when the vendored library is not
 * compiled in, on bad arguments, or on allocation failure.
 * *model_out must be initialized. */
bool cf_kissat_wrapper_have_inprocess(void);
bool cf_kissat_wrapper_solve_inprocess(const CfCnfFormula* cnf,
                                       int32_t declared_variables,
                                       double timeout_seconds,
                                       int* status_out, CfIntVec* model_out);

#endif /* CFULL_CF_KISSAT_WRAPPER_H */
