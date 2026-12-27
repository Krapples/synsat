/* cs_synth.h - common types for the solver-free C synthesis subset (SYN-1).
 *
 * This is the C17 slice of synthesis/synthesis.hpp needed by the solver-free
 * core (aiger_export, complexity_bounds, constructive). The SAT-search
 * portion of the C++ header (AigOptions search knobs, AigMinimumResult,
 * budget results) arrives in later slices and is deliberately absent here.
 */
#ifndef CS_SYNTH_H
#define CS_SYNTH_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
  int truth_table;
  int fanin0;
  int fanin1;
} CsGate;

/* Subset of AigOptions used by the solver-free core plus the fields the
 * symmetry-scope predicate reads. Defaults mirror the C++ AigOptions.
 * witness_cache is a borrowed path (may be NULL); it is not copied. */
typedef struct {
  int constructive;
  int recursive_constructive;
  uint64_t constructive_attempts;
  int constructive_extra_gates;
  const char *witness_cache;
  int complexity_bounds;
  int trust_archived_bounds;
  int fanout_elimination_bound;
  /* symmetry_options_proved_compatible inputs (C++ defaults) */
  int monotone;
  int operator_order_policy; /* 0 = native, 1 = percy */
  int full_no_reapplication;
  int prune_output_canalization;
  int cofactor_reader_caps;
  int residual_frontier;
  int recursive_gate_elimination;
  int single_reader_constraints;
  int essential_input_coverage;
  int signed_path_constraints;
  int signed_reconvergence_no_reapplication;
  int symmetric_input_order;  /* 1 on, 0 off, -1 auto */
  int signed_symmetry_order;  /* 1 on, 0 off, -1 auto */
} CsOptions;

void cs_options_init(CsOptions *options);

/* Trust tiers (synthesis.hpp SynthTrustTier). */
enum {
  CS_TRUST_PROOF_BACKED = 0,
  CS_TRUST_BOUND_CONDITIONAL = 1,
  CS_TRUST_SEARCH_CONDITIONAL = 2,
  CS_TRUST_UNKNOWN = 3
};

const char *cs_synth_trust_tier_name(int tier);
/* Bound tier: certified math -> proof-backed; else archived ->
 * bound-conditional; else search-conditional. */
int cs_synth_bound_trust_tier(int certified_math_bound, int trust_archived_bounds);

int cs_symmetry_options_proved_compatible(const CsOptions *options);

typedef struct {
  int symmetric_input_order_applied;
  int signed_symmetry_order_applied;
  int options_proved_compatible;
  int topology_fence;
} CsSymmetryScope;

CsSymmetryScope cs_synth_symmetry_scope(const CsOptions *options, int topology_fence);
const char *cs_synth_symmetry_scope_name(const CsSymmetryScope *scope);

#endif
