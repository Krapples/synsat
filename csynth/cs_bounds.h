/* cs_bounds.h - structural complexity bounds and the math-certificate
 * generator, C port of synthesis/complexity_bounds.*.
 *
 * Tables are row-indexed byte arrays of length 2^n (truth[i], care[i] in
 * {0,1}); row r sets input i to bit i of r. Functions return -1 on an
 * invalid table (the C++ std::invalid_argument cases) and a bound >= 0
 * otherwise.
 *
 * Deferred (later slice, needs the cf_math checker): certified_first_gate_
 * floors. The math-certificate checker and store are likewise not in this
 * slice; only the generator (write_math_certificate) is ported.
 */
#ifndef CS_BOUNDS_H
#define CS_BOUNDS_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

int cs_circuit_lower_bound(int n, const uint8_t *truth, const uint8_t *care,
                           size_t rows, int trust_archived, int fanout);
int cs_read_set_lower_bound(int n, const uint8_t *truth, const uint8_t *care,
                            size_t rows);
int cs_restricted_circuit_lower_bound(int n, const uint8_t *truth,
                                      const uint8_t *care, size_t rows,
                                      const int *inputs, size_t input_count,
                                      int assignment, int trust_archived,
                                      int fanout);

/* Row r sets input i to bit i of r. Truth is masked by care. */
typedef struct {
  int inputs;
  uint64_t truth;
  uint64_t care;
} CsMathTarget;

/* Returns 0 and fills *out, or -1 when n is outside 0..6, the table sizes
 * do not match 2^n, or an entry is > 1. */
int cs_pack_math_target(int n, const uint8_t *truth, const uint8_t *care,
                        size_t rows, CsMathTarget *out);

/* Four-input enumeration floor (cap 5) as used by the small4 generator
 * rule. Returns -1 on an invalid target. */
#define CS_CERTIFIED_FOUR_INPUT_CAP 5
int cs_independent_four_input_lower_bound(int n, uint64_t truth, uint64_t care);

/* Emits a SYNSAT-AIG-BOUND-1 structural derivation for an independently
 * checkable lower bound. cs_format_math_certificate returns a malloc'd
 * string the caller frees (NULL on error); cs_write_math_certificate
 * writes the same text to a stream. Both return -1 on invalid input. */
char *cs_format_math_certificate(int n, const uint8_t *truth, const uint8_t *care,
                                 size_t rows, int enumerate_four);
int cs_write_math_certificate(FILE *out, int n, const uint8_t *truth,
                              const uint8_t *care, size_t rows,
                              int enumerate_four);

#endif
