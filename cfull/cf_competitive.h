/* cf_competitive.h - C port of cdcl/competitive_search.{hpp,cpp}
 * Phase 11 parts A+B: lane threads on cf_thread, thread-budget
 * admission, atomic cancel (stop-all/interrupt, first-finish-wins),
 * per-lane CfSolver instances, detector prologue ordering (baseline
 * lanes launch BEFORE the synchronous detectors; detector_seconds
 * logged after them), 2-SAT/Horn specialists, xor-gauss prologue
 * verdict (with Tier-C / LRUP-builder retain, part B), feature/
 * binary-factor prologue detects feeding race LANES (part B), router
 * fingerprint/shadow (observability only), cascade lanes
 * (preprocessed-cdcl, original-cdcl, symmetry-preprocessed-cdcl,
 * reassigned-cdcl via local search + reduced formula).
 *
 * Part B adds: the sharing portfolio (portfolio-stable/original +
 * portfolio-focused/alternate peers with live clause exchange through
 * the cf_solver export/exchange hooks), the binary-factor (+inprocess
 * experiment) and feature-transform race lanes with the upstream
 * *_finish projection/repair semantics, the external satsuma lane,
 * the kissat factored / seed / proof lanes (subprocess binary path;
 * the factored lane additionally uses the vendored-IPASIR in-process
 * path when compiled in and a finite deadline bounds it -- the seed
 * and proof lanes always use the binary path, the proof lane because
 * IPASIR has no proof sink) with the proof preference wait, and the
 * partition/staged/weighted Farkas lane (present upstream; launched
 * with the baselines, proof-eligible). Cube sharing / cube search
 * remain Phase 11b, not this header.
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
  bool sharing_portfolio;    /* portfolio peers + live exchange */
  double time_limit_seconds; /* 0: none; <0 or >=1e9 is invalid */
  bool xor_gauss;            /* OR-pair XOR prologue specialist */
  bool feature_transform;    /* pair-feature transform lane */
  bool binary_factor;        /* binary-factor transform lane */
  int max_threads;           /* 0/negative: auto (hardware, else 4) */
  bool router_shadow;        /* fingerprint tier label only */
  bool proof_requested;      /* fences specialists + router ABSTAIN */
  bool certified;            /* same fencing as proof_requested */
  uint64_t seed;             /* 0 preserves legacy (unseeded) streams */
  double binary_factor_gate_pct; /* CLI default 5; 0 admits all */
  bool elimsub_lane;         /* SYNSAT_EXPERIMENT_ELIMSUB_LANE */
  bool combo_lane;           /* SYNSAT_EXPERIMENT_COMBO_LANE */
  /* Part B: external/helper lane wiring (all pointer fields may be
   * NULL = unset; empty string == NULL). kissat_proof_preference is
   * caller-set (upstream library default ON when both kissat lanes
   * are enabled; the CLI wires it from the env kill switches). */
  const char* satsuma_path;
  bool satsuma_lane;
  const char* kissat_path;
  bool kissat_lane;
  bool kissat_proof_lane;
  const char* kissat_input_path; /* passthrough (see upstream contract) */
  bool kissat_proof_preference;
  bool kissat_seed_lane;
  int64_t kissat_seed;           /* kissat range [0, 2147483647] */
  bool kissat_proof_retain_text; /* caller-emission mode (256 MiB cap) */
  bool kissat_proof_emit_eligible;
  bool binary_factor_inprocess_lane; /* SYNSAT_EXPERIMENT_FACTOR_ELIM */
  bool farkas_lane;
  const char* farkas_formula_id_original; /* race-CNF id (65-byte hex) */
  const char* gf2_formula_id_original;    /* race-CNF id for Tier-C */
  bool farkas_retain_cert_text;
  int gf2_proof_mode; /* 0 none, 1 LRUP text, 2 LRUP binary (builder retain) */
} CfCompetitiveOptions;

/* Per-lane work summary (upstream CompetitiveLaneSummary): outcome is
 * "sat"/"unsat"/"unknown"/"aborted_queued"/"exception". */
typedef struct {
  char method[40];
  uint64_t conflicts;
  double wall_s;
  char outcome[16];
  /* Satsuma telemetry (0 unless the satsuma lane loaded a formula). */
  uint64_t satsuma_vars_before;
  uint64_t satsuma_vars_after;
  uint64_t satsuma_clauses_before;
  uint64_t satsuma_clauses_after;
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
  /* feature/binary lane values (set only when that lane won) */
  size_t feature_blocks, feature_supers;
  size_t binary_factor_aux, binary_factor_binary_before,
      binary_factor_binary_after;
  /* Part B lane outcomes (set only on the corresponding win). */
  bool proof_verified;        /* kissat-proof-lane verified UNSAT */
  char* proof_text;           /* retained transcoded DRUP (owned) */
  size_t proof_text_len;
  bool kissat_pref_waited, kissat_pref_converted, kissat_pref_fell_back;
  double kissat_pref_wait_seconds, kissat_pref_estimated_seconds;
  char formula_id_solved[65]; /* transformed-CNF id of a transform lane */
  int64_t kissat_seed;        /* set only for kissat-seed-lane wins */
  bool farkas_verified, farkas_staged, farkas_weighted;
  char farkas_formula_id[65];
  char farkas_formula_id_original[65];
  uint64_t farkas_cited, farkas_nnz;
  int64_t farkas_margin;
  double farkas_seconds;
  char farkas_abstain_reason[256];
  uint64_t farkas_abstain_n;
  uint64_t farkas_rows, farkas_bits, farkas_eff_nnz, farkas_work;
  char farkas_weighted_reason[256];
  size_t farkas_weighted_coordinates;
  uint64_t farkas_weighted_work;
  char* farkas_cert_text;     /* retained certificate (owned) */
  size_t farkas_cert_text_len;
  char farkas_cert_format[16];
  bool gf2_verified;
  char gf2_formula_id[65];
  char gf2_formula_id_original[65];
  char gf2_system[8];
  size_t gf2_dependency_size;
  uint64_t gf2_work;
  char gf2_abstain_reason[256];
  bool gf2_proof_retained;
  char gf2_proof_kind[8];     /* "prim" | "super" */
  void* gf2_proof_log;        /* owned CfLrupLog* for prim retains */
  size_t gf2_proof_inputs;
  char* gf2_super_text;       /* owned DEFINE+GAUSS text for super */
  size_t gf2_super_text_len;
  char gf2_proof_failure[256];
  uint64_t satsuma_vars_before, satsuma_vars_after;
  uint64_t satsuma_clauses_before, satsuma_clauses_after;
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
