/* cf_check_proof.h - --check-proof dispatch helper (Phase 12).
 *
 * Mirrors the ProofAttempt dispatch in cdcl/main.cpp:2171-2300
 * (synsat --check-proof CNF PROOF): the proof bytes are sniffed
 * (Farkas v1 / v2-staged text prefix, binary-like byte scan) and the
 * candidate formats are tried in detected-first order
 * (drup -> lrup -> farkas -> farkas-staged -> lrup-binary, subsets
 * per sniff class exactly as upstream), reporting the first attempt
 * that verifies (ok && refuted) or, when none verifies, the FIRST
 * (primary) attempt's verdict.
 *
 * Order table (main.cpp:2258-2267):
 *   farkas-staged-like: farkas-staged, farkas, drup, lrup, lrup-binary
 *   farkas-v1-like:     farkas, farkas-staged, drup, lrup, lrup-binary
 *   binary-like:        lrup-binary, drup, lrup
 *   otherwise:          drup, lrup, lrup-binary
 * binary-like (main.cpp:2245-2251): any byte ch with ch < 9,
 * 11 <= ch <= 31 && ch != 13, or ch >= 127 (tab/LF/CR stay text).
 *
 * Per-format field mapping mirrors upstream's try_format exactly:
 * drup takes lemmas/deletions/failed_lemma/checked_lemmas/rat_steps;
 * lrup and lrup-binary take lemmas/deletions/failed_line and report
 * checked_lemmas == lemmas; farkas and farkas-staged report
 * lemmas == checked_lemmas == rows. Messages are the underlying
 * cfcert checkers' messages (the C++ std::exception what() text is
 * folded into the checkers' message fields in the C port). */
#ifndef CFCERT_CF_CHECK_PROOF_H
#define CFCERT_CF_CHECK_PROOF_H

#include "cf_cnf.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* One format attempt's verdict (main.cpp's ProofAttempt). format is
 * the reported/chosen attempt's name: "drup", "lrup", "lrup-binary",
 * "farkas" or "farkas-staged". verified is ok && refuted for the
 * CHOSEN attempt; when nothing verifies, out carries the primary
 * (first tried) attempt and verified is false. */
typedef struct {
  bool ok;
  bool refuted;
  bool verified;
  char format[32];
  size_t lemmas;
  size_t deletions;
  size_t failed_lemma;
  size_t failed_line;
  size_t checked_lemmas;
  size_t rat_steps;
  char message[256];
} CfProofAttempt;

void cf_proof_attempt_init(CfProofAttempt* attempt);

/* Dispatch one proof over cnf. proof_bytes may be NULL only when
 * proof_len is 0. Returns true iff some format verified (then *out
 * is that attempt); otherwise *out is the primary attempt. Callers
 * print the upstream JSON verdict from *out plus the CNF clause
 * count and elapsed seconds. */
bool cf_check_proof_dispatch(const CfCnf* cnf, const uint8_t* proof_bytes,
                             size_t proof_len, CfProofAttempt* out);

#endif /* CFCERT_CF_CHECK_PROOF_H */
