/* cf_xor_gauss.h - C port of cdcl/xor_gauss.{hpp,cpp} excluding the
 * pair-feature transform (already landed as cf_feature_transform.*,
 * Phase 9 second slice): OR-pair window detection, primitive-affine
 * detection, dense GF(2) elimination, derived equations, the prim
 * LRUP proof builder, the super DEFINE+GAUSS text builder, and the
 * GF(2) Tier-C producer (Phase 9 third slice).
 *
 * Semantics (xor_gauss.hpp): a "super-variable" is an unordered pair
 * of primitive variables whose value is their OR. Some instances
 * consist of contiguous blocks of <=24 clauses over exactly 6
 * primitive variables (3 pairs) whose conjunction is equivalent to
 * S1^S2^S3 == c for the three pair-ORs; detection accepts a window
 * only after exhaustive verification over all 64 assignments.
 * Independently, order-invariant candidate clusters are formed from
 * varset groups (clauses sharing their exact sorted variable set)
 * and subset clusters (for each varset V, |V| <= 6, every clause
 * whose variables are a subset of V); a cluster is accepted as
 * primitive-affine only when its exact truth table is an affine
 * subspace, and the nullspace basis gives GF(2) equations directly
 * over the primitive variables. Clusters are selected greedily
 * without clause overlap (larger clusters first). Verified equations
 * of each system are eliminated separately over GF(2) with a dense
 * bitset matrix; an inconsistent system refutes the formula.
 *
 * Independence (cert R5): the producer elimination here is the dense
 * bitset design; it does not share code with the sparse checker in
 * cfcert/cf_gf2dep.c, whose elimination stays a separate
 * implementation. The Tier-C builder renders a GF2DEP1 certificate
 * and self-checks it with that checker (compiled into cfull_lib
 * directly, like cf_lrup_log.c; see cf_xor_gauss.c), so
 * available=true only on checker PASS, exactly as upstream.
 *
 * Allocation failures return false (analyze/builders); builders also
 * record a failure string for every non-OOM unavailable path and
 * never emit a partial/invalid proof. CfCnfFormula is reused
 * read-only from cf_binary_factor.h (Phase 9 first slice). The
 * prim-affine truth-table kernel is ported privately into
 * cf_xor_gauss.c (cf_feature_transform.c holds its own copy for the
 * feature path; neither TU edits the other).
 */
#ifndef CFULL_CF_XOR_GAUSS_H
#define CFULL_CF_XOR_GAUSS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "cf_binary_factor.h" /* CfCnfFormula */

/* One GF(2) equation XOR(vars) == rhs over primitive variables.
 * vars holds positive variable ids (sorted/distinct as produced by
 * cf_analyze_xor_gauss); rhs is normalized to 0 or 1. */
typedef struct {
  CfIntVec vars;
  int32_t rhs;
} CfXorEquation;

/* Owning vector of CfXorEquation (derived-equations output). */
typedef struct {
  CfXorEquation* data;
  size_t len;
  size_t cap;
} CfXorEquationVec;

void cf_xor_equation_vec_init(CfXorEquationVec* v);
void cf_xor_equation_vec_free(CfXorEquationVec* v);

typedef struct {
  size_t blocks;       /* verified window (super-variable) equations */
  size_t super_vars;   /* distinct super-variable columns */
  size_t rank;         /* GF(2) rank over super-variables */
  bool inconsistent;   /* window OR primitive system inconsistent */
  size_t prim_blocks;  /* verified primitive equations emitted */
  size_t prim_vars;    /* distinct primitive-variable columns */
  size_t prim_rank;    /* GF(2) rank over primitive variables */
  bool prim_inconsistent;
  /* Short derived equations retained from a CONSISTENT primitive
   * system (wave 39): always empty unless derivation was enabled
   * (max_derived_equations > 0) and both systems are consistent. */
  CfXorEquationVec derived_equations;
  size_t derived_pairs_examined;
  /* GE work counters (observational only, never read by detector
   * control flow): elimination row touches, entries in XOR-updated
   * rows, dense word ops, detector visit budgets, abstain counts. */
  size_t ge_rows_touched;
  size_t ge_row_entries_scanned;
  size_t ge_wordops;
  size_t ge_det_visits_prim;
  size_t ge_det_visits_win;
  size_t ge_abstain_cap_visits_prim;
  size_t ge_abstain_cap_visits_win;
  size_t ge_abstain_matrix_cap;
  /* Sparse-hybrid diagnostics (internal only: cf_main does not merge
   * these into solver stats; they are not upstream fields). Zero on
   * the dense path. ge_sparse_systems counts eliminations completed
   * by sparse echelon insertion above the dispatch threshold;
   * ge_sparse_aborts counts fill-in aborts that fell back to the
   * dense kernel (whose counters then run exactly as dense-only). */
  size_t ge_sparse_systems;
  size_t ge_sparse_aborts;
} CfXorGaussResult;

/* Sparse GF(2) echelon hybrid (phase 1): eliminations whose work
 * metric n_rows*cols exceeds the threshold dispatch to sparse
 * insertion for the bool inconsistency kernels and the analyze
 * counting path only (rank/inconsistency verdicts; ge_* counters
 * above threshold are parity-B and defined in cf_xor_gauss.c).
 * Below threshold the dense kernel runs byte-identically. Prim/
 * super/Tier-C builders keep their dense basis consumption; the
 * analyze prim system also stays dense when derived-equation
 * extraction is requested (the sparse basis does not feed it).
 * Fill-in beyond the documented row-weight/work caps aborts the
 * sparse attempt and redoes the system densely.
 *
 * Threshold default is 4194304 (2^22) work units: 12.2x the largest
 * measured gated-corpus system (frozen30 or_randxor window
 * 600x572=343200; lightsout prim 529x529=279841; xor test batteries
 * are orders of magnitude smaller), above the >=4x headroom floor.
 * Test hook (single-threaded use only): set an explicit threshold
 * (>=0; 0 forces sparse, INT64_MAX forces dense) or pass -1 to
 * restore the default. */
void cf_xor_gauss_sparse_threshold_override_set(int64_t threshold);
int64_t cf_xor_gauss_sparse_threshold_override_get(void);
size_t cf_xor_gauss_sparse_threshold_default(void);

void cf_xor_gauss_result_init(CfXorGaussResult* r);
void cf_xor_gauss_result_free(CfXorGaussResult* r);

/* analyze_xor_gauss transliteration (xor_gauss.hpp:107-118).
 * deadline_ns == 0 means no deadline (the C++ time_point::max);
 * otherwise it is a cf_now_ns() monotonic deadline. cancel may be
 * NULL; a non-NULL *cancel reads as deadline expiry at the same
 * check points as cdcl (partial results discarded: the result is
 * left empty on any deadline/cancel bail). `result` must be
 * initialized (init or zeroed); on true return it owns
 * result->derived_equations. False only on allocation failure
 * (result holds no equations the caller must keep, but free is
 * still safe to call). */
bool cf_analyze_xor_gauss(const CfCnfFormula* cnf,
                          size_t max_derived_equations, size_t derived_kmax,
                          size_t derived_max_pairs, uint64_t deadline_ns,
                          const bool* cancel, CfXorGaussResult* result);

/* Materialize XOR equations as CNF parity clauses appended to `out`
 * (xor_gauss.hpp append_equations_as_clauses, wave 39): for k
 * distinct positive vars, emits the 2^(k-1) clauses forbidding
 * exactly the assignments of parity != rhs, in increasing
 * assignment-mask order over the sorted vars. Defensive
 * normalization (sorted; repeats cancel in pairs; non-positive or
 * empty support skipped; rhs mod 2); k > kmax_materialize skipped;
 * an equation whose block would exceed the remaining max_clauses
 * budget is not emitted at all and stops the call. Counts: k=1 ->
 * 1 unit, k=2 -> 2, k=3 -> 4, k=4 -> 8. Returns false only on
 * allocation failure (out may hold a partial appended prefix). */
bool cf_append_equations_as_clauses(const CfXorEquation* equations,
                                    size_t n_equations, CfCnfFormula* out,
                                    size_t max_clauses,
                                    size_t kmax_materialize);

/* ---- Proof builders (xor_gauss.hpp XorGaussProofOptions) ---- */
typedef struct {
  size_t max_provenance_per_row;     /* 16384 */
  size_t max_provenance_work;        /* 20000000 */
  size_t max_saturation_clauses;     /* 4096 */
  size_t max_saturation_pair_checks; /* 2000000 */
  size_t max_union_width;            /* 20 */
  size_t max_union_preflight;        /* 1000000 */
  size_t max_resolvents;             /* 1000000 */
  size_t max_literal_occurrences;    /* 10000000 */
  uint64_t deadline_ns;              /* 0 = no deadline (time_point::max) */
} CfXorGaussProofOptions;

CfXorGaussProofOptions cf_xor_gauss_proof_options_default(void);

/* Prim-affine LRUP proof result (XorGaussProofResult). proof_log is
 * an opaque CfLrupLog* (cfcert/cf_lrup_log.h) owned by this struct
 * when proof_available; cast it after including cf_lrup_log.h, or
 * use the write helpers below. */
typedef struct {
  bool proof_available;
  bool deadline_exceeded;
  bool prim_inconsistent;
  size_t dependency_size;
  size_t resolvents;
  char failure[512];
  void* proof_log;
} CfXorGaussPrimProofResult;

void cf_xor_gauss_prim_proof_result_init(CfXorGaussPrimProofResult* r);
void cf_xor_gauss_prim_proof_result_free(CfXorGaussPrimProofResult* r);

/* build_xor_gauss_prim_proof transliteration. `options` may be NULL
 * for the defaults. `result` must be initialized. False only on
 * allocation failure (failure then reads "out of memory"). */
bool cf_build_xor_gauss_prim_proof(const CfCnfFormula* cnf,
                                   const CfXorGaussProofOptions* options,
                                   CfXorGaussPrimProofResult* result);

/* Write a built prim proof exactly as write_lrup_steps /
 * write_lrup_binary_steps do (absolute clause ids over
 * input_clauses). False on I/O or encoding failure with err set
 * (may be NULL). */
bool cf_xor_gauss_prim_proof_write_text(FILE* out,
                                        const CfXorGaussPrimProofResult* result,
                                        uint64_t input_clauses, char* err,
                                        size_t err_cap);
bool cf_xor_gauss_prim_proof_write_binary(FILE* out,
                                          const CfXorGaussPrimProofResult* result,
                                          uint64_t input_clauses, char* err,
                                          size_t err_cap);

/* Super-affine DEFINE+GAUSS text proof result
 * (XorGaussSuperProofResult). text is an owned NUL-terminated
 * certificate (text_len bytes, excl. NUL) when proof_available. */
typedef struct {
  bool proof_available;
  bool deadline_exceeded;
  bool super_inconsistent;
  size_t dependency_size;
  size_t supers;
  char failure[512];
  char* text;
  size_t text_len;
} CfXorGaussSuperProofResult;

void cf_xor_gauss_super_proof_result_init(CfXorGaussSuperProofResult* r);
void cf_xor_gauss_super_proof_result_free(CfXorGaussSuperProofResult* r);

/* build_xor_gauss_super_proof transliteration. declared_variables
 * is the DIMACS header count (0 when unknown). */
bool cf_build_xor_gauss_super_proof(const CfCnfFormula* cnf,
                                    const CfXorGaussProofOptions* options,
                                    int32_t declared_variables,
                                    CfXorGaussSuperProofResult* result);

/* GF(2) Tier-C dependency certificate result (Gf2TierCResult).
 * available is true only on a checker PASS (ok+refuted) from
 * cf_check_gf2_dep; the work counters are the checker's. text is
 * the owned GF2DEP1 certificate (only when available). */
typedef struct {
  bool available;
  bool deadline_exceeded;
  bool prim_inconsistent;
  bool super_inconsistent;
  char system[8]; /* "prim" | "super" | "" */
  char* text;
  size_t text_len;
  char failure[512];
  size_t dependency_size;
  uint64_t d_used;
  uint64_t d_clauses;
  uint64_t w_elim;
  uint64_t w_exh;
  uint64_t work;
} CfGf2TierCResult;

void cf_gf2_tierc_result_init(CfGf2TierCResult* r);
void cf_gf2_tierc_result_free(CfGf2TierCResult* r);

/* build_gf2_tierc_certificate transliteration: prim system first,
 * window/super only when prim is consistent (split fields), first
 * 0=1 dependency by tracked basis insertion, one snapshot-order
 * greedy-deletion pass, GF2DEP1 rendering over only the dependency
 * equations, then the in-process cf_gf2_dep checker gate. */
bool cf_build_gf2_tierc_certificate(const CfCnfFormula* cnf,
                                    const CfXorGaussProofOptions* options,
                                    CfGf2TierCResult* result);

#endif /* CFULL_CF_XOR_GAUSS_H */
