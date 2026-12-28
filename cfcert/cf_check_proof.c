/* cf_check_proof.c - --check-proof dispatch helper (Phase 12).
 * See cf_check_proof.h for the format-order/sniffing contract
 * (transliterated from cdcl/main.cpp:2171-2300).
 *
 * The FILE*-shaped checkers (DRUP, LRUP text/binary) consume a
 * stream, so each attempt writes the proof bytes to an anonymous
 * tmpfile (cfcert_tmpfile), rewinds, and checks; the Farkas
 * checkers take (text, len) directly. A tmpfile failure folds into
 * the attempt message with ok=false, mirroring upstream's catch
 * around try_format (no C++ exceptions exist in the C port). */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include "cf_check_proof.h"

#include "cf_drup.h"
#include "cf_farkas.h"
#include "cf_lrup.h"
#include "cf_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void cf_proof_attempt_init(CfProofAttempt* attempt) {
  if (attempt != NULL) memset(attempt, 0, sizeof(*attempt));
}

static void cf_proof_attempt_set_format(CfProofAttempt* attempt, const char* format) {
  (void)snprintf(attempt->format, sizeof(attempt->format), "%s", format);
}

/* Write bytes to a fresh anonymous stream positioned at 0. Returns
 * NULL on allocation/IO failure (attempt message already set). */
static FILE* cf_proof_stream(const uint8_t* bytes, size_t len, CfProofAttempt* attempt) {
  FILE* proof = cfcert_tmpfile();
  if (proof == NULL) {
    (void)snprintf(attempt->message, sizeof(attempt->message),
                   "cannot create temporary proof stream");
    return NULL;
  }
  if (len > 0 && fwrite(bytes, 1, len, proof) != len) {
    (void)snprintf(attempt->message, sizeof(attempt->message),
                   "cannot write temporary proof stream");
    fclose(proof);
    return NULL;
  }
  if (fflush(proof) != 0 || fseek(proof, 0L, SEEK_SET) != 0) {
    (void)snprintf(attempt->message, sizeof(attempt->message),
                   "cannot write temporary proof stream");
    fclose(proof);
    return NULL;
  }
  return proof;
}

static void cf_proof_try_drup(const CfCnf* cnf, const uint8_t* bytes, size_t len,
                              CfProofAttempt* attempt) {
  FILE* proof = cf_proof_stream(bytes, len, attempt);
  CfDrupResult result;
  if (proof == NULL) return;
  result = cf_check_drup(cnf, proof, CF_NO_DEADLINE);
  fclose(proof);
  attempt->ok = result.ok;
  attempt->refuted = result.refuted;
  attempt->lemmas = result.lemmas;
  attempt->deletions = result.deletions;
  attempt->failed_lemma = result.failed_lemma;
  attempt->checked_lemmas = result.checked_lemmas;
  attempt->rat_steps = result.rat_steps;
  (void)snprintf(attempt->message, sizeof(attempt->message), "%s", result.message);
}

static void cf_proof_try_lrup(const CfCnf* cnf, const uint8_t* bytes, size_t len,
                              CfProofAttempt* attempt) {
  FILE* proof = cf_proof_stream(bytes, len, attempt);
  CfLrupResult result;
  if (proof == NULL) return;
  result = cf_check_lrup(cnf, proof, NULL, 0, CF_NO_DEADLINE);
  fclose(proof);
  attempt->ok = result.ok;
  attempt->refuted = result.refuted;
  attempt->lemmas = result.lemmas;
  attempt->deletions = result.deletions;
  attempt->failed_line = result.failed_line;
  attempt->checked_lemmas = result.lemmas;
  (void)snprintf(attempt->message, sizeof(attempt->message), "%s", result.message);
}

static void cf_proof_try_lrup_binary(const CfCnf* cnf, const uint8_t* bytes, size_t len,
                                     CfProofAttempt* attempt) {
  FILE* proof = cf_proof_stream(bytes, len, attempt);
  CfLrupResult result;
  if (proof == NULL) return;
  result = cf_check_lrup_binary(cnf, proof, NULL, 0);
  fclose(proof);
  attempt->ok = result.ok;
  attempt->refuted = result.refuted;
  attempt->lemmas = result.lemmas;
  attempt->deletions = result.deletions;
  attempt->failed_line = result.failed_line;
  attempt->checked_lemmas = result.lemmas;
  (void)snprintf(attempt->message, sizeof(attempt->message), "%s", result.message);
}

static void cf_proof_try_farkas(const CfCnf* cnf, const uint8_t* bytes, size_t len,
                                CfProofAttempt* attempt) {
  /* No expected formula id is available in --check-proof mode
   * (main.cpp:2207-2217): refutation is against THIS cnf. */
  CfFarkasCheckResult result =
      cf_check_farkas_text(cnf, (const char*)(bytes != NULL ? bytes : (const uint8_t*)""),
                           len, NULL);
  attempt->ok = result.ok;
  attempt->refuted = result.refuted;
  attempt->lemmas = (size_t)result.rows;
  attempt->checked_lemmas = (size_t)result.rows;
  (void)snprintf(attempt->message, sizeof(attempt->message), "%s", result.message);
}

static void cf_proof_try_farkas_staged(const CfCnf* cnf, const uint8_t* bytes, size_t len,
                                       CfProofAttempt* attempt) {
  CfFarkasStagedCheckResult result = cf_check_farkas_staged_text(
      cnf, (const char*)(bytes != NULL ? bytes : (const uint8_t*)""), len, NULL);
  attempt->ok = result.ok;
  attempt->refuted = result.refuted;
  attempt->lemmas = (size_t)result.rows;
  attempt->checked_lemmas = (size_t)result.rows;
  (void)snprintf(attempt->message, sizeof(attempt->message), "%s", result.message);
}

static void cf_proof_try_format(const CfCnf* cnf, const uint8_t* bytes, size_t len,
                                const char* format, CfProofAttempt* attempt) {
  cf_proof_attempt_set_format(attempt, format);
  if (strcmp(format, "drup") == 0) {
    cf_proof_try_drup(cnf, bytes, len, attempt);
  } else if (strcmp(format, "lrup") == 0) {
    cf_proof_try_lrup(cnf, bytes, len, attempt);
  } else if (strcmp(format, "farkas") == 0) {
    cf_proof_try_farkas(cnf, bytes, len, attempt);
  } else if (strcmp(format, "farkas-staged") == 0) {
    cf_proof_try_farkas_staged(cnf, bytes, len, attempt);
  } else {
    cf_proof_try_lrup_binary(cnf, bytes, len, attempt);
  }
}

static bool cf_proof_has_prefix(const uint8_t* bytes, size_t len, const char* prefix) {
  size_t plen = strlen(prefix);
  return len >= plen && memcmp(bytes, prefix, plen) == 0;
}

bool cf_check_proof_dispatch(const CfCnf* cnf, const uint8_t* proof_bytes, size_t proof_len,
                             CfProofAttempt* out) {
  static const char* const order_farkas_staged[] = {"farkas-staged", "farkas", "drup",
                                                    "lrup", "lrup-binary"};
  static const char* const order_farkas_v1[] = {"farkas", "farkas-staged", "drup", "lrup",
                                                "lrup-binary"};
  static const char* const order_binary[] = {"lrup-binary", "drup", "lrup"};
  static const char* const order_text[] = {"drup", "lrup", "lrup-binary"};
  const char* const* order;
  size_t n_order;
  size_t i;
  CfProofAttempt primary;
  bool have_primary = false;
  bool verified = false;
  bool binary_like = false;
  const uint8_t* bytes = proof_bytes != NULL ? proof_bytes : (const uint8_t*)"";

  if (out == NULL) return false;
  if (proof_bytes == NULL) proof_len = 0;
  cf_proof_attempt_init(out);
  if (cnf == NULL) {
    (void)snprintf(out->message, sizeof(out->message), "no CNF");
    return false;
  }

  for (i = 0; i < proof_len; i++) {
    unsigned char ch = proof_bytes[i];
    if (ch < 9 || (ch >= 11 && ch <= 31 && ch != 13) || ch >= 127) {
      binary_like = true;
      break;
    }
  }
  if (cf_proof_has_prefix(bytes, proof_len, "c farkas-cert v2-staged")) {
    order = order_farkas_staged;
    n_order = sizeof(order_farkas_staged) / sizeof(order_farkas_staged[0]);
  } else if (cf_proof_has_prefix(bytes, proof_len, "c farkas-cert v1")) {
    order = order_farkas_v1;
    n_order = sizeof(order_farkas_v1) / sizeof(order_farkas_v1[0]);
  } else if (binary_like) {
    order = order_binary;
    n_order = sizeof(order_binary) / sizeof(order_binary[0]);
  } else {
    order = order_text;
    n_order = sizeof(order_text) / sizeof(order_text[0]);
  }

  cf_proof_attempt_init(&primary);
  for (i = 0; i < n_order; i++) {
    CfProofAttempt attempt;
    cf_proof_attempt_init(&attempt);
    cf_proof_try_format(cnf, bytes, proof_len, order[i], &attempt);
    if (!have_primary) {
      primary = attempt;
      have_primary = true;
    }
    if (attempt.ok && attempt.refuted) {
      *out = attempt;
      out->verified = true;
      verified = true;
      break;
    }
  }
  if (!verified) {
    *out = primary;
    out->verified = false;
  }
  return verified;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
