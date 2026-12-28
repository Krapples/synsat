/* cs_multi.h - multi-output synthesis (plan Phase 8): C port of
 * synthesis/multi_synthesis.{hpp,cpp}. Joint constructive builder,
 * support/clique/component/quadratic-profile bounds, per-budget SAT
 * encoding (shared AIG, individual output gates), decode, verify_multi.
 * Self-contained on top of cfull (cf_new/cf_add_clause/cf_set_limits/
 * cf_solve/cf_model); no cs_synthesis internals are consumed.
 *
 * Wire scheme (mirrors MultiGate): wire 1 is false, wires 2..n+1 are
 * the inputs, later wires are gates in order. Negative wires are
 * complemented (free in CS_MULTI_FREE_COMPLEMENT); -1 is true. A zero
 * right fanin is a unary NOT (only CS_MULTI_COUNTED_NOT).
 *
 * Status values deliberately match CS_AIG_* in cs_synthesis.h
 * (UNKNOWN=0, SAT=1, UNSAT=2) so the CLI feeds them straight to
 * cs_search_minimum_trust_tier(status, 0, 0) exactly as the C++ CLI
 * maps Result to AigStatus there. The tier stays search-conditional /
 * unknown: no proof recording exists for multi-output.
 */
#ifndef CSYNTH_CS_MULTI_H
#define CSYNTH_CS_MULTI_H

#include <stddef.h>
#include <stdint.h>

enum {
  CS_MULTI_FREE_COMPLEMENT = 0,
  CS_MULTI_COUNTED_NOT = 1
};
enum {
  CS_MULTI_UNKNOWN = 0,
  CS_MULTI_SAT = 1,
  CS_MULTI_UNSAT = 2
};

typedef struct {
  uint64_t truth;
  uint64_t care;
} CsMultiTarget;

typedef struct {
  int left;
  int right;
} CsMultiGate;

typedef struct {
  CsMultiGate *gates;
  size_t gate_count;
  int *outputs; /* one wire per target, in target order */
  size_t output_count;
} CsMultiWitness;

typedef struct {
  int status;
  CsMultiWitness witness;
  int lower_bound;
  int initial_lower_bound;
  int sat_calls;
  uint64_t conflicts;
} CsMultiResult;

void cs_multi_witness_clear(CsMultiWitness *witness);
void cs_multi_result_clear(CsMultiResult *result);

/* Simulate the witness against every target on its care rows.
 * Returns 1 when valid and matching, 0 otherwise. */
int cs_verify_multi(int inputs, const CsMultiTarget *targets,
                    size_t target_count, int basis,
                    const CsMultiWitness *witness);

/* output_lower_bound: support bound (max support-1), then widest
 * incompatibility clique, then the optional component-support and
 * quadratic-profile (restricted-polar) bounds. Returns 0 on success,
 * -1 on the C++ logic_error paths, -2 on allocation failure, with a
 * message in err[0..err_cap). */
int cs_multi_output_lower_bound(int inputs, const CsMultiTarget *targets,
                                size_t target_count, int basis,
                                int component_support_bound,
                                int quadratic_profile_bound, int *out,
                                char *err, size_t err_cap);

/* synthesize_multi. *out is zeroed on entry (pass a fresh result).
 * Returns 0 on success (*out filled; status may be UNKNOWN), -1 on
 * invalid input / C++ logic_error conditions, -2 on allocation
 * failure, with a message in err[0..err_cap). On error *out holds no
 * witness (cs_multi_result_clear is still safe). */
int cs_synthesize_multi(int inputs, const CsMultiTarget *targets,
                        size_t target_count, int basis, int max_gates,
                        uint64_t conflict_limit,
                        int component_support_bound,
                        int quadratic_profile_bound, CsMultiResult *out,
                        char *err, size_t err_cap);

#endif /* CSYNTH_CS_MULTI_H */
