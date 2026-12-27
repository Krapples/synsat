/* cf_math.h - math-certificate checker (C port of
 * certificates/math_certificate.{hpp,cpp}).
 *
 * Format (free-NOT, two-input AND-type gate model; row r sets input i to
 * bit i of r; truth is masked by care):
 *   SYNSAT-AIG-BOUND-1
 *   n truth care rule [operands]     (one node per line; unsigned decimal)
 *   root node-id                     (IDs are zero-based line ordinals)
 * Rules: trivial (0), nonliteral (1), read k (k-1), small k (k),
 * small4 (k, four inputs, claims up to five gates), eliminate a b ids...,
 * fanout a b ids..., max id id, npn premise n mask phase. Elimination
 * rules list the zero/one cofactor IDs for each bit of a XOR b in
 * increasing input order. The small rule exhausts AIGs through k-1 gates
 * for at most three inputs and accepts claims up to six gates. The npn
 * rule permutes input axes, XORs an input phase mask and complements the
 * cared output by the output phase; permuting/phasing/flipping only
 * renames the circuit, so the premise lower bound transfers.
 *
 * The small and small4 floors are recomputed by independent frontier
 * enumeration in this TU (small_minima/four_minima below), exactly as in
 * the C++ checker - no enumerated-bound tables are consulted, so the
 * checker stays usable standalone and the generator/checker evidence
 * paths remain independent.
 *
 * All entry points return 0 on success (or a bound >= 0 where noted) and
 * -1 on any invalid inference or malformed data, with a message in the
 * caller-supplied buffer; the messages are the C++ invalid_argument
 * texts. This mirrors the throw-on-reject C++ contract in C form. */
#ifndef CFCERT_CF_MATH_H
#define CFCERT_CF_MATH_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* Cap for the four-input enumeration rule (C++ certified_four_input_cap):
 * small4 accepts claims up to this many gates, and an unreachable
 * completion contributes this floor. */
#define CF_CERTIFIED_FOUR_INPUT_CAP 5

/* Row r sets input i to bit i of r. Truth is masked by care. */
typedef struct {
  int inputs;
  uint64_t truth;
  uint64_t care;
} CfMathTarget;

typedef struct {
  CfMathTarget target;
  int lower;
} CfMathBound;

/* Packs row-indexed byte tables (entries must be 0/1, rows == 2^n,
 * 0 <= n <= 6) into a target, dropping uncared truth bits. Returns 0 on
 * success, -1 on invalid input (the C++ pack_math_target throws). */
int cf_pack_math_target(int n, const uint8_t *truth, const uint8_t *care,
                        size_t rows, CfMathTarget *out);

/* Independent four-input enumeration floor (cap 5): the minimum over all
 * completions of the cared specification of the exact gate count through
 * four gates. Returns the floor >= 0, or -1 for an invalid target (n != 4
 * or bits outside the 16-row mask). */
int cf_independent_four_input_lower_bound(CfMathTarget target);

/* Conditional floor for a live first gate. restrictions[pin][value] must
 * be the already-checked zero/one restriction (cofactor) bounds for that
 * pin of the specified gate. Returns the floor >= 1, or -1 when a premise
 * does not match its required cofactor or the gate premise is invalid
 * (the C++ checked_first_gate_floor throws). */
int cf_checked_first_gate_floor(CfMathTarget target, int first, int second,
                                int operation,
                                const CfMathBound first_restrictions[2],
                                const CfMathBound second_restrictions[2]);

/* Verifies a certificate stream. When expected is non-NULL the root
 * target must equal it exactly. On success returns 0 and fills *out;
 * on any invalid inference/malformed data returns -1 and writes the
 * rejection reason into err[0..err_cap). */
int cf_check_math_certificate(FILE *input, const CfMathTarget *expected,
                              CfMathBound *out, char *err, size_t err_cap);

/* In-memory variant over a byte buffer (need not be NUL-terminated; the
 * store feeds it file contents). Same contract as above. */
int cf_check_math_certificate_text(const char *text, size_t len,
                                   const CfMathTarget *expected,
                                   CfMathBound *out, char *err,
                                   size_t err_cap);

#endif /* CFCERT_CF_MATH_H */
