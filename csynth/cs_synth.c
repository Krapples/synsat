/* cs_synth.c - CsOptions defaults and trust/symmetry helpers ported from
 * synthesis.cpp (symmetry_options_proved_compatible and the SynthTrustTier
 * helpers). */
#include "cs_synth.h"

#include <string.h>

void cs_options_init(CsOptions *options) {
  memset(options, 0, sizeof(*options));
  options->constructive_attempts = 50000;
  options->constructive_extra_gates = 2;
  options->symmetric_input_order = -1;
  options->signed_symmetry_order = -1;
}

const char *cs_synth_trust_tier_name(int tier) {
  switch (tier) {
    case CS_TRUST_PROOF_BACKED: return "proof-backed";
    case CS_TRUST_BOUND_CONDITIONAL: return "bound-conditional";
    case CS_TRUST_SEARCH_CONDITIONAL: return "search-conditional";
    case CS_TRUST_UNKNOWN: return "unknown";
  }
  return "unknown";
}

int cs_synth_bound_trust_tier(int certified_math_bound, int trust_archived_bounds) {
  if (certified_math_bound) return CS_TRUST_PROOF_BACKED;
  if (trust_archived_bounds) return CS_TRUST_BOUND_CONDITIONAL;
  return CS_TRUST_SEARCH_CONDITIONAL;
}

int cs_symmetry_options_proved_compatible(const CsOptions *options) {
  return !options->monotone && options->operator_order_policy == 0 &&
         !options->full_no_reapplication && !options->prune_output_canalization &&
         !options->cofactor_reader_caps && !options->residual_frontier &&
         !options->recursive_gate_elimination && !options->single_reader_constraints &&
         !options->essential_input_coverage && !options->signed_path_constraints &&
         !options->signed_reconvergence_no_reapplication;
}

CsSymmetryScope cs_synth_symmetry_scope(const CsOptions *options, int topology_fence) {
  CsSymmetryScope scope;
  const int proved = cs_symmetry_options_proved_compatible(options);
  const int in_scope = proved && !topology_fence;
  scope.symmetric_input_order_applied =
      options->symmetric_input_order > 0 ||
      (options->symmetric_input_order < 0 && in_scope);
  scope.signed_symmetry_order_applied =
      options->signed_symmetry_order > 0 ||
      (options->signed_symmetry_order < 0 && in_scope);
  scope.options_proved_compatible = proved;
  scope.topology_fence = topology_fence;
  return scope;
}

const char *cs_synth_symmetry_scope_name(const CsSymmetryScope *scope) {
  if (!scope->symmetric_input_order_applied && !scope->signed_symmetry_order_applied)
    return "off";
  if (scope->options_proved_compatible && !scope->topology_fence)
    return "proved-compatible";
  return "unproved";
}
