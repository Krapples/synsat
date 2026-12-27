/* cs_constructive.h - witness-only constructive search, C port of
 * synthesis/constructive.*. Bounded heuristic; failure implies nothing.
 *
 * cs_construct_aig returns 0 on completion (out->found may be 0) and a
 * negative code on the C++ throwing paths:
 *   -1 truth/care size mismatch        -2 non-Boolean tables
 *   -3 invalid constructive limits     -4 unsimplified unary gate (builder)
 *   -5 non-AIG constructive gate       -6 allocation failure
 * The caller owns out->gates after a 0 return and releases it with
 * cs_constructive_result_clear (or free(out->gates)).
 */
#ifndef CS_CONSTRUCTIVE_H
#define CS_CONSTRUCTIVE_H

#include "cs_synth.h"

typedef struct {
  int found;
  int output_node;
  int output_inverted;
  int output_is_constant;
  int constant_value;
  CsGate *gates;
  size_t gate_count;
  uint64_t attempts;
  char method[64];
} CsConstructiveResult;

int cs_construct_aig(int n, const uint8_t *truth, const uint8_t *care, size_t rows,
                     int max_gates, int stop_at, const CsOptions *options,
                     CsConstructiveResult *out);
void cs_constructive_result_clear(CsConstructiveResult *result);

/* Append a complete-function SAT witness to an SW1 witness cache.
 * status_sat mirrors AigMinimumResult::status == Sat: non-SAT results,
 * empty paths, out-of-range n, and partial-care tables are silent no-ops
 * (return 0). Returns -1 invalid tables, -2 refusing an invalid witness,
 * -3 IO failure. */
int cs_append_witness_cache(const char *path, int n, const uint8_t *truth,
                            const uint8_t *care, size_t rows,
                            const CsConstructiveResult *witness, int status_sat);

#endif
