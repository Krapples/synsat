/* cf_lp_guide.h - C port of the Phase 9 small slices:
 *  (1) the dense-simplex LP guide (cdcl/lp_guide.{hpp,cpp} plus the
 *      lp_template extraction in certificates/farkas.cpp), and
 *  (2) the --diagnose scout computations that live file-locally in
 *      cdcl/main.cpp (router fingerprint replica, AMO greedy clique
 *      cover) plus the Farkas partition scout wrapper over the
 *      cfcert detector (cf_detect_partition_farkas, compiled into
 *      cfull_lib directly like cf_gf2dep.c; see CMakeLists.txt).
 *
 * LP-guide semantics (lp_guide.hpp): the caller gates on the env
 * SYNSAT_LP_GUIDE == "1" (no CLI flag exists upstream). The guide
 * builds the detector-template LP over the union of primary
 * ALO-group and AMO-clique variables, solves it with a dense bounded
 * two-phase float simplex (Bland entering/leaving), and only on a
 * verified-feasible solution returns per-variable phases rounded
 * from x* (x >= 0.5 -> +1). Every cap, overflow, or numerical
 * failure is an abstention ({status="abstain"}): no phases are
 * returned and the caller solves unguided with cf_set_initial_phases
 * skipped. LP infeasibility is NEVER a verdict; it is reported as
 * status "infeasible_float" and the caller still solves normally.
 *
 * Rows are in Farkas val() form converted to x coefficients:
 *   ALO: sum val(li) >= 1,  AMO: sum val(li) <= 1,
 *   val(+v) = x_v, val(-v) = 1 - x_v, plus bounds 0 <= x_v <= 1.
 *
 * Template extraction (farkas.cpp extract_lp_template_rows): the
 * primary ALO family is the max-width clauses (all-positive
 * preferred, else mixed, else all-negative), sorted/deduped; AMO
 * groups are the size>=2 maximal cliques of the capped
 * Bron-Kerbosch channel over the primary literal graph (edges from
 * binary clauses (-a v -b)), each re-verified by the exact
 * missing-pair test. No partition is required. Any cap or
 * repeated-variable failure abstains fail-closed with empty groups.
 *
 * --diagnose scouts: read-only detector counts mirroring main.cpp's
 * file-local Diag* replicas (router fingerprint incl. the XOR
 * census GF(2) elimination with its 30000-equation/variable and
 * 50M-work caps, and the greedy binary-clique-cover AMO scout with
 * its clause/literal/work caps), plus the Farkas partition scout.
 * The fingerprint is computed with no deadline and no cancel token,
 * exactly as run_diagnose calls it (time_point::max / nullptr), so
 * the GF(2) work-cap bail is the only capped path. Allocation
 * failures return false from every entry point; no verdict is ever
 * produced here.
 */
#ifndef CFULL_CF_LP_GUIDE_H
#define CFULL_CF_LP_GUIDE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cf_binary_factor.h" /* CfCnfFormula */

typedef struct {
  size_t max_vars;           /* 2000 */
  size_t max_template_rows;  /* 2000 */
  size_t max_cells;          /* 4000000 (dense tableau cells) */
  size_t max_pivots;         /* 100000 */
  double max_seconds;        /* 20.0 */
} CfLpGuideLimits;

typedef struct {
  bool attempted;   /* compute was entered (always true on return) */
  bool feasible;    /* float-feasible AND row-verified */
  bool engaged;     /* feasible && phases were produced */
  char status[24];  /* "feasible" | "infeasible_float" | "abstain" */
  char reason[256];
  double seconds;
  size_t vars;
  size_t template_rows;
  size_t total_rows; /* template + upper-bound rows */
  size_t alo_rows;
  size_t amo_rows;
  size_t pivots;
  size_t fractional_count; /* strict: 1e-7 < x < 1 - 1e-7 */
  size_t phases_applied;
  CfIntVec lp_vars;     /* sorted variable ids, owned */
  CfDoubleVec values;   /* x* aligned with lp_vars */
  /* Dense phase array indexed by (var - 1), 0 outside the LP,
   * -1/+1 on LP vars (cf_set_initial_phases convention). */
  CfI8Vec phases;
} CfLpGuideResult;

CfLpGuideLimits cf_lp_guide_limits_default(void);
void cf_lp_guide_result_init(CfLpGuideResult* r);
void cf_lp_guide_result_free(CfLpGuideResult* r);

/* compute_lp_guidance transliteration. `limits` may be NULL for the
 * defaults. `result` must be initialized (init or zeroed). Returns
 * false only on allocation failure (result contents then hold no
 * values the caller must keep, but result_free is still safe). */
bool cf_compute_lp_guidance(const CfCnfFormula* cnf,
                            const CfLpGuideLimits* limits,
                            CfLpGuideResult* result);

/* SYNSAT_LP_GUIDE env-value parse: enabled iff the value is exactly
 * "1" (main.cpp environment_string(...) == "1"; unset/empty/other
 * values all mean disabled). */
bool cf_lp_guide_env_enabled(const char* value);

/* ---- --diagnose scouts (main.cpp Diag* replicas) ---- */

typedef struct {
  uint64_t vars;
  uint64_t clauses;
  uint64_t lits;
  double avglen;
  double fracbin;
  uint64_t xor2;
  uint64_t xor3;
  uint64_t occmax;
  uint64_t occmed;
  uint64_t dom_len;
  double dom_frac;
  uint64_t pairmax;
  bool paircapped;
  bool is_small; /* (named to avoid the Windows `small` macro) */
  bool gf2_inconsistent;
  bool gf2_capped;
} CfDiagFingerprint;

typedef struct {
  const char* rule;
  const char* tier;
  const char* reason;
} CfDiagTier;

/* diag_compute_router_fingerprint replica (no deadline/cancel, as
 * in run_diagnose). False only on allocation failure. */
bool cf_diag_compute_fingerprint(const CfCnfFormula* cnf,
                                 int32_t declared_variables,
                                 CfDiagFingerprint* out);

/* diag_eval_router_tier replica (prototype rule order). */
CfDiagTier cf_diag_eval_tier(const CfDiagFingerprint* f,
                             bool prim_inconsistent, bool proof_requested);

typedef struct {
  uint64_t groups_ge3; /* greedy cliques of size >= 3 */
  uint64_t groups_ge2; /* greedy cliques of size >= 2 */
  uint64_t max_size;
  uint64_t literals; /* distinct literals incident to a binary clause */
  uint64_t edges;    /* deduplicated undirected binary-graph edges */
  bool capped;
  char abstain[32]; /* "none" | "cap_binary_clauses" | "cap_literals" |
                       "cap_work" */
} CfDiagAmoScout;

/* diag_amo_scout replica (greedy binary-clique cover). False only
 * on allocation failure. */
bool cf_diag_amo_scout(const CfCnfFormula* cnf, CfDiagAmoScout* out);

typedef struct {
  bool refuted; /* FarkasDetectionKind::kRefuted candidate */
  char reason[256];
  uint64_t primary_groups;
  uint64_t primary_literals;
  uint64_t alo_groups;
  uint64_t amo_groups;
  int64_t rhs_diff;
  bool bk_truncated;
} CfDiagFarkasScout;

/* detect_partition_farkas scout wrapper with the default
 * FarkasLimits caps (the cfcert C detector, identical counters).
 * False only on allocation failure. */
bool cf_diag_farkas_scout(const CfCnfFormula* cnf, CfDiagFarkasScout* out);

#endif /* CFULL_CF_LP_GUIDE_H */
