/* cf_options.h - CfOptions: configure() surface (plan 3.1). One struct,
 * no function-pointer setters. Defaults here are solver-library defaults;
 * cf_main fills CLI defaults (Cadical reduce, mode switching ON with
 * 5000-conflict first phase, binary strengthening OFF, etc.). */
#ifndef CFULL_CF_OPTIONS_H
#define CFULL_CF_OPTIONS_H

#include <stdint.h>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wpadded"
#endif

typedef enum { CF_RED_LBD = 0, CF_RED_SIZE = 1, CF_RED_SCOPE = 2,
               CF_RED_TIERED_LBD = 3, CF_RED_CADICAL = 4, CF_RED_KISSAT = 5 } CfReducePolicy;
typedef enum { CF_RST_GEOMETRIC = 0, CF_RST_LUBY = 1, CF_RST_DYNAMIC_LBD = 2 } CfRestartPolicy;

typedef struct {
  uint32_t max_size;   /* 0 turns strengthening off (size > max_size returns) */
  uint32_t max_lbd;
  uint64_t max_scans;
} CfBinaryStrengtheningLimits;

typedef struct {
  CfReducePolicy reduce_policy;
  CfRestartPolicy restart_policy;
  int initial_polarity_positive; /* 1 positive (default), 0 negative */
  int vmtf;                      /* --vmtf decision heuristic */
  int reason_bumping;
  int blocking_literals;
  int clause_minimization;
  int clause_shrinking;
  CfBinaryStrengtheningLimits binary_strengthening;
  int arena_watch_order;
  int trail_reuse;
  uint64_t reduce_interval;  /* 0: solver default (setter not called) */
  uint64_t reduce_increment; /* 0: solver default (setter called with 0) */
  int mode_switching;
  int mode_focused_vmtf;
  int mode_stable_only;
  uint64_t first_mode_phase_conflicts; /* 0: solver default 1000 (setter not called) */
  int rephase_kissat;                  /* Kissat B,W,I,B,W,O rephasing (P1b) */
  int clause_subsumption;              /* reject add_clause when subsumed (P3) */
  int binary_implication_simplification; /* solve-start binary simplification */
  uint64_t seed;                       /* 0: legacy unseeded path (P3 seeded) */
  uint64_t cold_restart_interval;      /* conflicts; 0 = off */
  uint64_t conflict_limit;
  uint64_t propagation_limit;
  int phase_timing;
} CfOptions;

/* Library defaults (Solver member initializers / synsat.hpp). */
static inline CfOptions cf_options_library_default(void) {
  CfOptions o;
  o.reduce_policy = CF_RED_LBD;
  o.restart_policy = CF_RST_GEOMETRIC;
  o.initial_polarity_positive = 1;
  o.vmtf = 0;
  o.reason_bumping = 0;
  o.blocking_literals = 1;
  o.clause_minimization = 1;
  o.clause_shrinking = 0;
  o.binary_strengthening.max_size = 0xFFFFFFFFu;
  o.binary_strengthening.max_lbd = 0xFFFFFFFFu;
  o.binary_strengthening.max_scans = 0xFFFFFFFFFFFFFFFFull;
  o.arena_watch_order = 1;
  o.trail_reuse = 0;
  o.reduce_interval = 0;
  o.reduce_increment = 0;
  o.mode_switching = 0;
  o.mode_focused_vmtf = 1;
  o.mode_stable_only = 0;
  o.first_mode_phase_conflicts = 0;
  o.rephase_kissat = 0;
  o.clause_subsumption = 0;
  o.binary_implication_simplification = 0;
  o.seed = 0;
  o.cold_restart_interval = 0;
  o.conflict_limit = 0;
  o.propagation_limit = 0;
  o.phase_timing = 0;
  return o;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#endif /* CFULL_CF_OPTIONS_H */
