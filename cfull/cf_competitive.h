/* cf_competitive.h - C port of cdcl/competitive_search.{hpp,cpp}
 * Phase 11 part A (framework + baseline/specialist/cascade lanes):
 * lane threads on cf_thread, thread-budget admission, atomic cancel
 * (stop-all/interrupt, first-finish-wins), per-lane CfSolver instances,
 * detector prologue ordering (baseline lanes launch BEFORE the
 * synchronous detectors; detector_seconds logged after them), 2-SAT/
 * Horn specialists, xor-gauss prologue verdict, feature/binary-factor
 * prologue DETECTS (transform lanes are Phase 11B), router
 * fingerprint/shadow (observability only), cascade lanes
 * (preprocessed-cdcl, original-cdcl, symmetry-preprocessed-cdcl,
 * reassigned-cdcl via local search + reduced formula).
 *
 * Deferred to Phase 11B (this header deliberately carries no fields
 * for them): sharing-portfolio live clause exchange, xor/feature/
 * binary-factor race LANES, satsuma lane, kissat factored/proof/seed
 * lanes + proof preference, farkas lane. Callers keep those flags
 * refused/documented at the CLI layer (cf_main.c).
 *
 * Concurrency contract: lanes run on cf_thread threads, each owning
 * one private CfSolver created and configured on the calling thread
 * (the cf_solver.h Phase 11 contract: independent solvers may solve
 * concurrently; the sanctioned cross-thread touches are the atomic
 * interrupted flag via cf_solver_interrupt and the race-local atomics
 * here). The input formula is read-only during the race. Log lines are
 * emitted only on the calling thread (baseline_lanes_started,
 * detector_seconds, router_strategy, memory guard, binary-factor
 * admission), so their relative order is deterministic.
 */
#ifndef CFULL_CF_COMPETITIVE_H
#define CFULL_CF_COMPETITIVE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "cf_binary_factor.h" /* CfCnfFormula */
#include "cf_options.h"
#include "cf_stats.h"
#include "cf_vec.h"

typedef struct {
  bool specialists;          /* 2-SAT/Horn prologue specialist */
  bool iterative_symmetry;   /* sequential symmetry-preprocess path */
  bool cascade;              /* preprocess race (preprocessed lanes) */
  bool sharing_portfolio;    /* Phase 11B: ignored in part A */
  double time_limit_seconds; /* 0: none; <0 or >=1e9 is invalid */
  bool xor_gauss;            /* OR-pair XOR prologue specialist */
  bool feature_transform;    /* pair-feature prologue detect (A) */
  bool binary_factor;        /* binary-factor prologue detect (A) */
  int max_threads;           /* 0/negative: auto (hardware, else 4) */
  bool router_shadow;        /* fingerprint tier label only */
  bool proof_requested;      /* fences specialists + router ABSTAIN */
  bool certified;            /* same fencing as proof_requested */
  uint64_t seed;             /* 0 preserves legacy (unseeded) streams */
  double binary_factor_gate_pct; /* CLI default 5; 0 admits all */
  bool elimsub_lane;         /* SYNSAT_EXPERIMENT_ELIMSUB_LANE */
  bool combo_lane;           /* SYNSAT_EXPERIMENT_COMBO_LANE */
} CfCompetitiveOptions;

/* Per-lane work summary (upstream CompetitiveLaneSummary): outcome is
 * "sat"/"unsat"/"unknown"/"aborted_queued"/"exception". */
typedef struct {
  char method[40];
  uint64_t conflicts;
  double wall_s;
  char outcome[16];
} CfCompetitiveLaneSummary;

typedef struct {
  int status;       /* CF_RESULT_* */
  CfIntVec model;   /* declared-length signed model on SAT (padded) */
  CfStats stats;    /* winner stats, or sum across lanes on UNKNOWN */
  char method[40];  /* winning lane method, e.g. "seqbest-cdcl" */
  CfCompetitiveLaneSummary* lanes;
  size_t lanes_len; /* non-empty only on UNKNOWN race results */
  /* xor-gauss specialist outcome (method == "xor-gauss" only) */
  size_t xor_blocks, xor_super_vars, xor_rank;
  size_t xor_prim_blocks, xor_prim_vars, xor_prim_rank;
  /* feature/binary detect values (winner-method fields upstream:
   * set only when that lane won; part A reports the prologue detect
   * only through the router aux/feat values and stderr logging) */
  size_t feature_blocks, feature_supers;
  size_t binary_factor_aux, binary_factor_binary_before,
      binary_factor_binary_after;
  /* Router shadow label + fingerprint (empty/zero unless requested) */
  bool has_router;
  char router_strategy[16];
  char router_tier[16];
  char router_reason[32];
  uint64_t fp_vars, fp_clauses, fp_lits;
  double fp_avglen, fp_fracbin;
  uint64_t fp_xor3, fp_xor2, fp_occmax, fp_occmed, fp_pairmax;
  bool fp_paircapped, fp_small, fp_prim_inconsistent;
  double fp_seconds;
  /* Failure channels: oom = allocation failure somewhere critical
   * (no verdict); failed+error = invalid argument or a lane failure
   * with no winner (upstream rethrows). Both return false. */
  bool oom;
  bool failed;
  char error[160];
} CfCompetitiveResult;

void cf_competitive_result_init(CfCompetitiveResult* r);
void cf_competitive_result_free(CfCompetitiveResult* r);

/* Hardware lane budget derivation (upstream: max_threads > 0 wins,
 * else hardware_concurrency, else 4). */
unsigned cf_competitive_hardware_threads(void);
size_t cf_competitive_thread_budget(int max_threads);

/* Model-vs-original check (upstream valid_model): model holds signed
 * literals indexed by variable-1, exactly `variables` entries. */
bool cf_competitive_valid_model(const CfCnfFormula* cnf,
                                const int32_t* model, size_t model_len,
                                int32_t variables);

/* competitive_search transliteration (part A surface). `cnf` is
 * read-only; `declared_variables` is the DIMACS header count.
 * `base_options` is the CLI configure() options every lane starts
 * from (configure_lane). `log` receives the calling-thread log lines
 * (stderr in the CLI; a tmpfile in tests). Returns true with a result
 * (SAT/UNSAT/UNKNOWN); false only on oom/failed (see result). */
bool cf_competitive_search(const CfCnfFormula* cnf,
                           int32_t declared_variables,
                           const CfCompetitiveOptions* options,
                           const CfOptions* base_options, FILE* log,
                           CfCompetitiveResult* result);

#endif /* CFULL_CF_COMPETITIVE_H */
