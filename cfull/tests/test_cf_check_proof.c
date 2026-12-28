/* test_cf_check_proof.c - Phase 12 cf_check_proof_dispatch unit
 * tests. Links cfull_lib only; the dispatch + DRUP checker TUs are
 * compiled into this test with the cf_xgchk_* macro renaming the
 * synsat_cfull exe uses (cfull/CMakeLists.txt), so the LRUP calls
 * bind to cfull_lib's renamed cf_lrup.c copy and the Farkas text
 * checkers to its cf_farkas.c copy. Cases: DRUP valid/truncated,
 * LRUP text valid, LRUP binary valid/truncated, Farkas v1
 * valid/corrupt, empty proof, wrong-CNF proof. */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cf_check_proof.h"
#include "cf_cnf.h"

static int checks = 0;
static int fails = 0;
#define CHECK(cond, ...)                                                     \
  do {                                                                       \
    ++checks;                                                                \
    if (!(cond)) {                                                           \
      ++fails;                                                               \
      printf("  FAIL line %d: ", __LINE__);                                  \
      printf(__VA_ARGS__);                                                   \
      putchar('\n');                                                         \
    }                                                                        \
  } while (0)

/* Build a CfCnf from a flat literal table (clauses stored as
 * NUL-terminated rows in one buffer). */
static bool build_cnf(const int32_t* flat, const size_t* starts,
                      const size_t* lens, size_t nclauses, int32_t declared,
                      CfCnf* out) {
  const int32_t* ptrs[64];
  size_t i;
  if (nclauses > 64) return false;
  for (i = 0; i < nclauses; i++) ptrs[i] = flat + starts[i];
  return cf_cnf_from_clauses(ptrs, lens, nclauses, declared, out);
}

/* {1}, {-1} (golden contradictory.cnf) */
static const int32_t contra_flat[] = {1, -1};
static const size_t contra_starts[] = {0, 1};
static const size_t contra_lens[] = {1, 1};

/* XOR4 (cfcert drup_xor.cnf): {1,2},{1,-2},{-1,2},{-1,-2} */
static const int32_t xor4_flat[] = {1, 2, 1, -2, -1, 2, -1, -2};
static const size_t xor4_starts[] = {0, 2, 4, 6};
static const size_t xor4_lens[] = {2, 2, 2, 2};

/* php(3,2) (cfcert farkas_php32.cnf) */
static const int32_t php32_flat[] = {1, 2, 3, 4, 5, 6, -1, -3, -1, -5, -3, -5,
                                     -2, -4, -2, -6, -4, -6};
static const size_t php32_starts[] = {0, 2, 4, 6, 8, 10, 12, 14, 16};
static const size_t php32_lens[] = {2, 2, 2, 2, 2, 2, 2, 2, 2};

static const char farkas_v1[] =
    "c farkas-cert v1\n"
    "c bounds R=5 Z=12 D=18 B=1\n"
    "row 0 T1 ge 1 1 2\n"
    "mult 0 1\n"
    "row 1 T1 ge 1 3 4\n"
    "mult 1 1\n"
    "row 2 T1 ge 1 5 6\n"
    "mult 2 1\n"
    "row 3 T2 le 1 1 3 5\n"
    "mult 3 -1\n"
    "row 4 T2 le 1 2 4 6\n"
    "mult 4 -1\n"
    "end\n";

static const char farkas_v1_corrupt[] =
    "c farkas-cert v1\n"
    "c bounds R=5 Z=12 D=18 B=1\n"
    "row 0 T1 ge 1 1 2\n"
    "mult 0 -1\n"
    "row 1 T1 ge 1 3 4\n"
    "mult 1 1\n"
    "row 2 T1 ge 1 5 6\n"
    "mult 2 1\n"
    "row 3 T2 le 1 1 3 5\n"
    "mult 3 -1\n"
    "row 4 T2 le 1 2 4 6\n"
    "mult 4 -1\n"
    "end\n";

static const uint8_t lrup_binary_valid[] = {0x61, 0x06, 0x00, 0x02, 0x04, 0x00};
static const uint8_t lrup_binary_trunc[] = {0x61, 0x06};

static void expect_attempt(const char* label, const CfCnf* cnf, const uint8_t* bytes,
                           size_t len, bool want_verified, const char* want_format) {
  CfProofAttempt attempt;
  bool verified = cf_check_proof_dispatch(cnf, bytes, len, &attempt);
  CHECK(verified == want_verified, "%s: verified=%d want=%d (format=%s ok=%d refuted=%d)",
        label, verified ? 1 : 0, want_verified ? 1 : 0, attempt.format,
        attempt.ok ? 1 : 0, attempt.refuted ? 1 : 0);
  CHECK(attempt.verified == want_verified, "%s: attempt.verified mismatch", label);
  if (want_verified) {
    CHECK(attempt.ok && attempt.refuted, "%s: ok/refuted not both set", label);
  }
  if (want_format != NULL) {
    CHECK(strcmp(attempt.format, want_format) == 0, "%s: format=%s want=%s", label,
          attempt.format, want_format);
  }
}

int main(void) {
  CfCnf contra, xor4, php32;
  const char* drup_valid = "1 0\n0\n";
  const char* drup_trunc = "1 0\n";
  const char* drup_contra = "0\n";
  const char* lrup_valid = "3 0 1 2 0\n";

  CHECK(build_cnf(contra_flat, contra_starts, contra_lens, 2, 1, &contra),
        "contra build");
  CHECK(build_cnf(xor4_flat, xor4_starts, xor4_lens, 4, 2, &xor4), "xor4 build");
  CHECK(build_cnf(php32_flat, php32_starts, php32_lens, 9, 6, &php32), "php32 build");
  CHECK(cf_cnf_clause_count(&contra) == 2 && cf_cnf_clause_count(&xor4) == 4 &&
            cf_cnf_clause_count(&php32) == 9,
        "clause counts");

  /* DRUP valid on XOR4 (golden drup_valid.drup shape). */
  expect_attempt("drup-valid", &xor4, (const uint8_t*)drup_valid, strlen(drup_valid),
                 true, "drup");
  /* DRUP truncated (no refutation): primary drup attempt reported. */
  expect_attempt("drup-truncated", &xor4, (const uint8_t*)drup_trunc,
                 strlen(drup_trunc), false, "drup");
  /* DRUP one-line refutation of the contradictory CNF. */
  expect_attempt("drup-contra", &contra, (const uint8_t*)drup_contra,
                 strlen(drup_contra), true, "drup");
  /* Wrong CNF: the contradictory-CNF LRUP proof against XOR4
   * (variable 3 is out of range there; nothing verifies). */
  expect_attempt("wrong-cnf", &xor4, (const uint8_t*)lrup_valid, strlen(lrup_valid),
                 false, "drup");
  /* LRUP text valid on the contradictory CNF (golden valid.lrup);
   * DRUP is tried first (text order) and fails, LRUP verifies. */
  expect_attempt("lrup-valid", &contra, (const uint8_t*)lrup_valid,
                 strlen(lrup_valid), true, "lrup");
  /* LRUP binary valid (golden valid.lratb bytes): binary sniff
   * routes to lrup-binary first. */
  expect_attempt("lrup-binary-valid", &contra, lrup_binary_valid,
                 sizeof(lrup_binary_valid), true, "lrup-binary");
  /* LRUP binary truncated: primary lrup-binary attempt reported. */
  expect_attempt("lrup-binary-truncated", &contra, lrup_binary_trunc,
                 sizeof(lrup_binary_trunc), false, "lrup-binary");
  /* Farkas v1 valid on php(3,2): header sniff routes farkas first. */
  expect_attempt("farkas-valid", &php32, (const uint8_t*)farkas_v1, strlen(farkas_v1),
                 true, "farkas");
  /* Farkas v1 corrupt (sign-discipline violation): primary farkas. */
  expect_attempt("farkas-corrupt", &php32, (const uint8_t*)farkas_v1_corrupt,
                 strlen(farkas_v1_corrupt), false, "farkas");
  /* Empty proof: nothing verifies, primary (drup) reported. */
  expect_attempt("empty", &contra, (const uint8_t*)"", 0, false, "drup");
  /* NULL bytes with len 0 behaves as empty. */
  expect_attempt("empty-null", &contra, NULL, 0, false, "drup");

  cf_cnf_free(&contra);
  cf_cnf_free(&xor4);
  cf_cnf_free(&php32);
  printf("test_cf_check_proof: %d checks, %d failures\n", checks, fails);
  return fails != 0;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
