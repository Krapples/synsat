/* cf_feature_transform.h - C port of the pair-feature transform in
 * cdcl/xor_gauss.cpp (Phase 9, second sub-slice): analyze_feature_transform
 * / build_feature_transform and their direct helpers. Upstream this code
 * lives inside xor_gauss.cpp (there is no feature_transform file); this
 * slice ports ONLY the feature-transform path. The xor_gauss GF(2)
 * detector/producer and Tier-C builders that share that TU are deferred
 * to the next Phase 9 sub-slice (see the report's deferred-helper list).
 *
 * Semantics (xor_gauss.hpp FeatureTransformResult): candidates are
 * exact-varset groups of at most 6 variables with an even count n in
 * {4, 6} (m = n/2 pairs). A group is accepted only on exact evidence
 * over all 2^n assignments: its truth table must depend only on the m
 * per-pair feature bits for some pairing of the variables and per-pair
 * feature types in {XOR, OR, AND} (uniform type tried first, then the
 * mixed-type fallback). Groups whose truth table is already
 * primitive-affine are left alone (the GF(2) path owns them). An
 * accepted block is rewritten as definitional clauses over fresh
 * super-variables s <-> f(a, b) (one per distinct (type, a, b) pair)
 * plus one induced clause per falsifying feature pattern; for a
 * non-affine induced function the block is accepted only when the
 * induced clauses are strictly shorter in literals than the block.
 * Soundness never depends on pairing/type order or budgets: acceptance
 * is exact factorization, and when no block factors the transformed
 * formula is left empty and the caller solves the original clauses.
 * Detection uses its own 2M clause-visit budget plus group/cluster/
 * combo caps, all fail-open; deadline/cancel bail shapes mirror the
 * upstream DetectorDeadline checks (partial results discarded).
 *
 * The shared kernel this path cannot avoid -- the primitive-affine
 * truth-table test (affine_subspace_eqs + literal masks) -- is ported
 * privately into cf_feature_transform.c; the next (xor_gauss) slice
 * will reuse or refactor it. CfCnfFormula is reused read-only from
 * cf_binary_factor.h (Phase 9 first slice).
 *
 * Allocation failures return false. No verdict is produced from a
 * failed analysis.
 */
#ifndef CFULL_CF_FEATURE_TRANSFORM_H
#define CFULL_CF_FEATURE_TRANSFORM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cf_binary_factor.h" /* CfCnfFormula */

typedef struct {
  size_t blocks;           /* selected feature blocks rewritten */
  size_t supers;           /* distinct super-variables allocated */
  char feature[4];         /* "xor"/"or"/"and" majority type, "" none */
  size_t clauses_before;   /* clauses in the input CNF */
  size_t clauses_after;    /* clauses in the transformed CNF */
  bool has_transform;      /* blocks > 0 (transformed is then valid) */
  int32_t transformed_vars; /* highest variable id in the transform */
  CfCnfFormula transformed; /* defs + induced + untouched clauses;
                               EMPTY when no transform (including any
                               deadline/cancel bail, unlike the
                               binary-factor clone-on-noop shape) */
} CfFeatureTransformResult;

void cf_feature_transform_result_init(CfFeatureTransformResult* r);
void cf_feature_transform_result_free(CfFeatureTransformResult* r);

/* analyze_feature_transform transliteration. deadline_ns == 0 means no
 * deadline (the C++ time_point::max); otherwise it is a cf_now_ns()
 * monotonic deadline. cancel may be NULL; a non-NULL *cancel reads as
 * deadline expiry at the same check points as cdcl (this port's
 * sequential caller passes NULL with no deadline, as cdcl/main.cpp
 * does at its sequential call site). `result` must be initialized (init
 * or zeroed); on true return it owns result->transformed. False only
 * on allocation failure (result holds no formula the caller must keep,
 * but result_free is still safe to call). */
bool cf_analyze_feature_transform(const CfCnfFormula* cnf,
                                  int32_t declared_variables,
                                  uint64_t deadline_ns, const bool* cancel,
                                  CfFeatureTransformResult* result);

#endif /* CFULL_CF_FEATURE_TRANSFORM_H */
