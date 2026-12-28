/* cf_binary_factor.h - C port of cdcl/binary_factor.{hpp,cpp}
 * (Phase 9, first sub-slice): Kissat-style K_{k,m} binary-clause
 * factorization over a materialized CNF formula.
 *
 * Semantics (binary_factor.hpp): choose factor literals F and
 * quotient literals Q such that every binary clause (fi OR qj) is
 * present; replace those k*m clauses by dividers (e OR fi) and
 * quotients (-e OR qj) with e a fresh variable above
 * max(declared, max clause variable). Net binary clauses k*m -> k+m,
 * reduction r(k,m) = (k-1)*m - k; a block applies only when its best
 * prefix reduction exceeds bound. The transform is a conservative
 * extension (canonical extension e := AND_i (not fi)), so transformed
 * UNSAT implies original UNSAT and transformed SAT projects to an
 * original model (see cf_cnf_project_model). The final clause list is
 * rebuilt from the LIVE binary multiset, so an edge added by an
 * earlier factorization and removed by a later one never reappears.
 *
 * CfCnfFormula is the C counterpart of synsat::CnfFormula
 * (vector<vector<int>> in competitive_search.hpp): an array of
 * CfIntVec clauses. It is exported here, with a DIMACS loader built
 * on the cf_dimacs callbacks, for reuse by the later
 * feature_transform / xor_gauss slices; the detector's adjacency and
 * live-multiset storage stay internal to cf_binary_factor.c.
 *
 * Allocation failures return false (analyze/load) or -1 (project):
 * cold growth goes through the cfp_* allocator indirection like the
 * rest of cfull, so the OOM-injection harness can drive them. No
 * verdict is produced from a failed analysis.
 */
#ifndef CFULL_CF_BINARY_FACTOR_H
#define CFULL_CF_BINARY_FACTOR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "cf_vec.h"

/* ---- CfCnfFormula: materialized CNF (array of clause vectors) ---- */
typedef struct {
  CfIntVec* clauses; /* clauses[i]: literals of clause i */
  size_t len;        /* clause count */
  size_t cap;        /* capacity of clauses[] */
} CfCnfFormula;

void cf_cnf_formula_init(CfCnfFormula* f);
void cf_cnf_formula_free(CfCnfFormula* f);
/* Append a copy of one clause. False on allocation failure (the
 * formula is unchanged apart from a possible capacity growth). */
bool cf_cnf_formula_push(CfCnfFormula* f, const int32_t* lits, size_t n);
/* Deep-copy src into dst (dst is freed first; must be initialized).
 * False on allocation failure (dst contents unspecified/partial). */
bool cf_cnf_formula_clone(CfCnfFormula* dst, const CfCnfFormula* src);
/* Largest variable id occurring in any clause (0 when none). */
int32_t cf_cnf_max_variable(const CfCnfFormula* f);
/* Canonical formula id (cf_sha256.h CfFormulaIdBuilder /
 * formula_id.hpp serialization) over (declared_variables, clauses),
 * written as 65 bytes incl. NUL. This is the id cf_main binds as
 * formula_id_original / formula_id_solved on the transform path. */
void cf_cnf_formula_id_hex(const CfCnfFormula* f, int32_t declared_variables,
                           char out_hex[65]);

/* DIMACS load via the cf_dimacs streaming callbacks. Returns
 * CF_CNF_LOAD_OK (0), CF_CNF_LOAD_PARSE (1: cf_read_dimacs failed),
 * or CF_CNF_LOAD_OOM (2). On any non-OK result *out may hold a
 * partial formula; the caller frees it either way.
 * *declared_out (may be NULL) receives the header variable count. */
enum {
  CF_CNF_LOAD_OK = 0,
  CF_CNF_LOAD_PARSE = 1,
  CF_CNF_LOAD_OOM = 2
};
int cf_cnf_load_dimacs(FILE* input, CfCnfFormula* out, int32_t* declared_out);

/* Project a model of a transformed formula onto the original
 * variables and check the original clauses (cdcl/main.cpp
 * binary-factor model handling): assignment_out becomes an indexed
 * vector of length orig_limit (entry var-1 is the signed literal for
 * that variable, or 0 when the model left it unset); model literals
 * with variable 0 or above orig_limit drop out. Returns 1 when the
 * projected assignment satisfies every clause of `original`
 * (unset = false), 0 when some clause is unsatisfied, -1 on
 * allocation failure. assignment_out must be initialized; on -1 its
 * contents are empty. */
int cf_cnf_project_model(const CfCnfFormula* original, const int32_t* model,
                         size_t model_len, int32_t orig_limit,
                         CfIntVec* assignment_out);

/* ---- Binary-factor analysis (BinaryFactorOptions/Result) ---- */
typedef struct {
  int64_t bound;                  /* apply only blocks reduction > bound */
  int passes;                     /* schedule passes to fixpoint (<= this) */
  int max_factors;                /* chain length cap */
  bool factors_original_only;     /* chain factors: original vars only */
  int min_degree_first;           /* schedule literals with binary degree >= */
  size_t neighbor_scan_budget;    /* 0: max(2M, 20*B) per pass */
} CfBinaryFactorOptions;

typedef struct {
  size_t aux_vars;              /* divider variables allocated */
  size_t applications;          /* blocks rewritten (== aux_vars) */
  size_t binary_before;         /* size-2 clauses in the input */
  size_t binary_after;          /* size-2 clauses in the transform */
  size_t clauses_before;        /* clauses in the input */
  size_t clauses_after;         /* clones in the transform */
  bool has_transform;           /* aux_vars > 0 (transformed valid) */
  bool budget_exhausted;        /* a pass stopped early on the scan budget */
  bool deadline_exceeded;       /* stopped early on deadline/cancel */
  int32_t transformed_vars;     /* highest variable id in the transform */
  double seconds;               /* wall time of this analysis */
  CfCnfFormula transformed;     /* rebuilt CNF, owned by this struct:
                                   valid when has_transform; == input
                                   when no transform without a deadline
                                   bail; EMPTY on deadline bail */
} CfBinaryFactorResult;

CfBinaryFactorOptions cf_binary_factor_options_default(void);
void cf_binary_factor_result_init(CfBinaryFactorResult* r);
void cf_binary_factor_result_free(CfBinaryFactorResult* r);

/* analyze_binary_factor transliteration. `options` may be NULL for
 * the defaults {bound 0, passes 3, max_factors 12,
 * factors_original_only true, min_degree_first 2, budget 0}.
 * deadline_ns == 0 means no deadline (the C++ time_point::max);
 * otherwise it is a cf_now_ns() monotonic deadline. cancel may be
 * NULL; a non-NULL *cancel reads as deadline expiry at the same
 * check points as cdcl (this port's sequential caller passes NULL,
 * as does cdcl/main.cpp). `result` must be initialized (init or
 * zeroed); on true return it owns result->transformed. False only
 * on allocation failure (result contents then hold no formula the
 * caller must keep, but result_free is still safe to call). */
bool cf_analyze_binary_factor(const CfCnfFormula* cnf, int32_t declared_variables,
                              const CfBinaryFactorOptions* options,
                              uint64_t deadline_ns, const bool* cancel,
                              CfBinaryFactorResult* result);

#endif /* CFULL_CF_BINARY_FACTOR_H */
