/* cs_math_store.h - filesystem math-certificate store (C port of
 * certificates/math_certificate_store.{hpp,cpp}) plus the certified
 * first-gate floors helper from synthesis/complexity_bounds.
 *
 * Placement (plan R4, decided once here): the store lives in csynth/
 * (synth_c_lib) and links the cfcert checker (cfcert_lib in the root
 * build, cf_math.c compiled directly in a standalone csynth build),
 * mirroring the C++ layout where the store sat in the former C++ core next to
 * the synthesis generator and linked synsat_certificates. The checker
 * (cfcert/) therefore stays generator-free and standalone; see the
 * Phase 4 math report for the full rationale.
 *
 * Cache keys are the exact cared specification:
 *   aig-bound-1-[four-]n<n>-<hex truth>-<hex care>.math
 * Every hit is re-checked against the requested target before it can
 * supply a bound, so a key collision (across the enumerate_four key
 * space or otherwise) or a corrupt entry can only cause regeneration,
 * never a wrong hit. Publication is atomic: the generated proof is
 * written under an exclusively created staging directory (16 bounded
 * attempts, cf. the C++ reserve_stage) and renamed into place in one
 * step; on Windows, where a rename will not replace an existing file,
 * a corrupt incumbent that failed check-on-hit is removed and the
 * rename retried once (a competing valid publication is re-checked
 * and used first). */
#ifndef CSYNTH_CS_MATH_STORE_H
#define CSYNTH_CS_MATH_STORE_H

#include <stddef.h>
#include <stdint.h>

/* Result of a store lookup. path and text are malloc-owned by the
 * caller; release them with cs_stored_math_certificate_release. */
typedef struct {
  char *path;
  char *text;
  int lower;
  int reused; /* nonzero when an existing checked cache entry was reused */
} CsStoredMathCertificate;

/* Get-or-generate the math certificate for the exact (n, truth, care)
 * table (entries 0/1, rows == 2^n, 0 <= n <= 6). A reused entry is
 * re-verified with the cf_math checker against the requested target; a
 * missing, unreadable, or invalid entry is regenerated with the
 * cs_bounds generator, self-checked, published atomically, and
 * returned with reused == 0. Returns 0 on success (*out filled), -1 on
 * error with a message in err[0..err_cap) and *out zeroed. */
int cs_get_math_certificate(const char *directory, int n,
                            const uint8_t *truth, const uint8_t *care,
                            size_t rows, int enumerate_four,
                            CsStoredMathCertificate *out, char *err,
                            size_t err_cap);

void cs_stored_math_certificate_release(CsStoredMathCertificate *stored);

/* Certified first-gate floors (C++ certified_first_gate_floors): for
 * every input pair (first, second) in colex order (second = 1..n-1,
 * first < second), the floors for gate truth tables {8, 2, 4, 14} in
 * that order. Each single-input restriction bound is obtained by
 * generating a math certificate for the cofactor and checking it with
 * the cf_math checker; the per-op floor then comes from the checker's
 * conditional first-gate rule. out_floors receives pair_count * 4 ints
 * (capacity measured in ints); *out_pair_count receives the pair count
 * (0 when n < 2). Returns 0 on success, -1 on invalid input or when a
 * generated restriction proof fails its own check. */
int cs_certified_first_gate_floors(int n, const uint8_t *truth,
                                   const uint8_t *care, size_t rows,
                                   int *out_floors, size_t out_capacity_ints,
                                   size_t *out_pair_count);

#endif /* CSYNTH_CS_MATH_STORE_H */
