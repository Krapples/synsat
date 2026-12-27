/* test_cfcert_math.c - C port of the checker-side cases of
 * tests/test_math_certificate.cpp (math_certificate checker), plus
 * tamper mutations of the frozen generator fixtures.
 *
 * Ported from the C++ test:
 *   - small4 valid leaf + rejects (43690 small4 1, partial small4 2,
 *     small4 6 out of range, n=3 small4)
 *   - checked_first_gate_floor AND2 op 8/14 + swapped-cofactor reject
 *   - read/max valid composition + read/small/max target-mismatch rejects
 *   - eliminate/fanout wrong-cofactor rejects (+ valid forms added)
 *   - missing root / double root rejects
 *   - NPN valid transfer + the four C++ reject variants (+ wrong arity)
 *   - wrong expected target reject (parity3 cert vs {3,0x69,0xff})
 * Generator-driven blocks (exhaustive ternary roundtrip, random-circuit
 * roundtrips, ba3f/parity generator texts, store reuse) live in
 * test_cfcert_math_store.c, which compiles the csynth generator.
 * The minimum_aig integration blocks of the C++ test are NOT ported:
 * they exercise the SAT-search synthesis driver (Phase 7), not the
 * checker or store. */
#include "cf_math.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define H "SYNSAT-AIG-BOUND-1\n"

static int failures = 0;

static void check(int cond, const char *what) {
  if (!cond) {
    printf("FAIL: %s\n", what);
    failures += 1;
  }
}

static int check_text(const char *text, const CfMathTarget *expected,
                      CfMathBound *bound_out, char *err, size_t err_cap) {
  return cf_check_math_certificate_text(text, strlen(text), expected,
                                        bound_out, err, err_cap);
}

static void accept(const char *text, int want_lower, const char *what) {
  CfMathBound bound;
  char err[256];
  err[0] = '\0';
  if (check_text(text, NULL, &bound, err, sizeof(err)) != 0) {
    printf("FAIL: %s (rejected: %s)\n", what, err);
    failures += 1;
    return;
  }
  check(bound.lower == want_lower, what);
}

static void accept_expected(const char *text, const CfMathTarget *target,
                            int want_lower, const char *what) {
  CfMathBound bound;
  char err[256];
  err[0] = '\0';
  if (check_text(text, target, &bound, err, sizeof(err)) != 0) {
    printf("FAIL: %s (rejected: %s)\n", what, err);
    failures += 1;
    return;
  }
  check(bound.lower == want_lower, what);
}

static void reject(const char *text, const char *what) {
  CfMathBound bound;
  char err[256];
  err[0] = '\0';
  if (check_text(text, NULL, &bound, err, sizeof(err)) == 0) {
    printf("FAIL: %s (accepted with lower %d)\n", what, bound.lower);
    failures += 1;
  }
}

static void reject_expected(const char *text, const CfMathTarget *target,
                            const char *what) {
  CfMathBound bound;
  char err[256];
  err[0] = '\0';
  if (check_text(text, target, &bound, err, sizeof(err)) == 0) {
    printf("FAIL: %s (accepted with lower %d)\n", what, bound.lower);
    failures += 1;
  }
}

/* Frozen generator outputs (cs_format_math_certificate, byte-identical
 * to the C++ oracle; same texts as tests/data/math_*.math). */
static const char parity4_cert[] =
    "SYNSAT-AIG-BOUND-1\n"
    "3 150 255 small 6\n"
    "3 105 255 npn 0 0 1 2 0 1\n"
    "4 27030 65535 fanout 14 15 0 1\n"
    "root 2\n";
static const char parity3_cert[] =
    "SYNSAT-AIG-BOUND-1\n"
    "3 150 255 small 6\n"
    "root 0\n";

static void test_small4_and_first_gate(void) {
  const CfMathTarget and2 = {2, 8, 15};
  const CfMathBound restrictions[2] = {{{1, 0, 3}, 0}, {{1, 2, 3}, 0}};
  const CfMathBound swapped[2] = {{{1, 2, 3}, 0}, {{1, 0, 3}, 0}};

  accept(H "4 27030 65535 small4 5\nroot 0\n", 5, "valid small4 leaf");
  reject(H "4 43690 65535 small4 1\nroot 0\n", "literal small4 1 rejected");
  reject(H "4 8 15 small4 2\nroot 0\n", "partial small4 2 rejected");
  reject(H "4 27030 65535 small4 6\nroot 0\n", "small4 6 out of range");
  reject(H "3 150 255 small4 3\nroot 0\n", "n=3 small4 rejected");

  check(cf_checked_first_gate_floor(and2, 0, 1, 8, restrictions,
                                    restrictions) == 1 &&
            cf_checked_first_gate_floor(and2, 0, 1, 14, restrictions,
                                        restrictions) == 2,
        "conditional first gate distinguishes controlling value");
  check(cf_checked_first_gate_floor(and2, 0, 1, 8, swapped, restrictions) < 0,
        "first-gate swapped cofactors rejected");
  check(cf_checked_first_gate_floor(and2, 0, 1, 3, restrictions,
                                    restrictions) < 0,
        "first-gate invalid operation rejected");
  check(cf_checked_first_gate_floor(and2, 1, 1, 8, restrictions,
                                    restrictions) < 0,
        "first-gate first>=second rejected");

  check(cf_independent_four_input_lower_bound((CfMathTarget){4, 27030, 65535}) == 5,
        "independent floor parity4 = 5 (cap)");
  check(cf_independent_four_input_lower_bound((CfMathTarget){4, 43690, 65535}) == 0,
        "independent floor literal = 0");
  check(cf_independent_four_input_lower_bound((CfMathTarget){4, 0, 0xffff}) == 0,
        "independent floor constant = 0");
  check(cf_independent_four_input_lower_bound((CfMathTarget){3, 0, 255}) < 0,
        "independent floor n!=4 rejected");
  check(cf_independent_four_input_lower_bound(
            (CfMathTarget){4, 0, UINT64_C(0x1ffff)}) < 0,
        "independent floor care outside mask rejected");
  check(cf_independent_four_input_lower_bound((CfMathTarget){4, 1, 0}) < 0,
        "independent floor truth outside care rejected");
}

static void test_read_max_eliminate(void) {
  accept(H "2 8 15 nonliteral\n2 8 15 read 2\n2 8 15 max 0 1\nroot 2\n", 1,
         "valid read-set and composition rules");
  reject(H "3 170 255 read 2\nroot 0\n", "read 2 on a literal rejected");
  reject(H "2 8 15 small 3\nroot 0\n", "small 3 on AND2 rejected");
  reject(H "2 8 15 max 0 0\nroot 0\n", "self-premise max rejected");
  reject(H "2 8 15 nonliteral\n2 1 15 trivial\n2 8 15 max 0 1\nroot 2\n",
         "max with different targets rejected");
  /* C++ eliminate/fanout rejects (wrong premise order / missing premise). */
  reject(H "1 0 3 trivial\n1 2 3 trivial\n2 8 15 eliminate 3 2 1 0\nroot 2\n",
         "eliminate swapped cofactors rejected");
  reject(H "1 0 3 trivial\n1 2 3 trivial\n2 8 15 fanout 3 1 0\nroot 2\n",
         "fanout missing premise rejected");
  /* Valid forms of both elimination rules on AND2. */
  accept(H "1 0 3 trivial\n1 2 3 trivial\n2 8 15 eliminate 3 2 0 1\nroot 2\n",
         1, "valid eliminate");
  accept(H "1 0 3 trivial\n1 2 3 trivial\n2 8 15 fanout 3 2 0 1\nroot 2\n", 1,
         "valid fanout");
  reject(H "2 8 15 eliminate 3 3 0 0\nroot 0\n", "eliminate a==b rejected");
  reject(H "1 2 3 trivial\n2 8 15 eliminate 3 2 0 0\nroot 1\n",
         "eliminate zero-gate premise target rejected");
}

static void test_format_and_root(void) {
  reject(H "0 0 1 trivial\n", "missing root rejected");
  reject(H "0 0 1 trivial\nroot 0\nroot 0\n", "double root rejected");
  reject("", "empty input rejected");
  reject(H, "header only rejected");
  reject("SYNSAT-AIG-BOUND-2\n0 0 1 trivial\nroot 0\n",
         "unknown format rejected");
  reject(" SYNSAT-AIG-BOUND-1\n0 0 1 trivial\nroot 0\n",
         "header with leading space rejected");
  reject(H "0 0 1 trivial\nroot 0 extra\n", "extra after root token rejected");
  reject(H "0 0 1 trivial\nroot 0\n0 0 1 trivial\n",
         "extra node after root rejected");
  reject(H "0 0 2 trivial\nroot 0\n", "care bit beyond n rejected");
  reject(H "0 1 0 trivial\nroot 0\n", "truth outside care rejected");
  reject(H "7 0 1 trivial\nroot 0\n", "n=7 rejected");
  reject(H "0 0 1 trivial\n\nroot 0\n", "blank node line rejected");
  reject(H "0 0 1 trivial extra\nroot 0\n", "extra node fields rejected");
  reject(H "0 0 1 bogus\nroot 0\n", "unknown rule rejected");
  reject(H "0 0 1 trivial\nroot 1\n", "root forward reference rejected");
  reject(H "0 0 1 trivial\nroot -1\n", "negative field rejected");
  reject(H "0 0 1 trivial\nroot 99999999999999999999999\n",
         "overflowing field rejected");
  reject(H "0 0 x trivial\nroot 0\n", "non-numeric field rejected");
  reject(H "0 0\nroot 0\n", "missing care/rule fields rejected");
  reject(H "0 0 1 fanout 0 0\nroot 0\n",
         "fanout on a constant target rejected");
  accept(H "0 0 1 trivial\nroot 0", 0, "valid n=0 trivial (no trailing LF)");
  /* CRLF line endings: header \\r is stripped, other \\r is whitespace. */
  accept("SYNSAT-AIG-BOUND-1\r\n3 150 255 small 6\r\nroot 0\r\n", 6,
         "CRLF certificate accepted");
}

static void test_npn(void) {
  const char *source = H "3 8 15 small 1\n";
  char buf[512];
  accept("SYNSAT-AIG-BOUND-1\n3 8 15 small 1\n3 84 85 npn 0 2 0 1 3 1\n"
         "root 1\n",
         1, "valid NPN transfer");
  reject("SYNSAT-AIG-BOUND-1\n3 8 15 small 1\n3 84 85 npn 0 2 0 0 3 1\n"
         "root 1\n",
         "NPN wrong phase mask rejected");
  reject("SYNSAT-AIG-BOUND-1\n3 8 15 small 1\n3 84 85 npn 0 2 0 1 0 1\n"
         "root 1\n",
         "NPN non-permutation axes rejected");
  reject("SYNSAT-AIG-BOUND-1\n3 8 15 small 1\n3 84 85 npn 0 2 0 1 3 0\n"
         "root 1\n",
         "NPN wrong output phase rejected");
  reject("SYNSAT-AIG-BOUND-1\n3 8 15 small 1\n3 84 87 npn 0 2 0 1 3 1\n"
         "root 1\n",
         "NPN wrong care rejected");
  (void)snprintf(buf, sizeof(buf), "%s3 84 85 npn 1 2 0 1 3 1\nroot 1\n",
                 source);
  reject(buf, "NPN forward premise rejected");
  reject(H "2 8 15 small 1\n3 84 85 npn 0 2 0 1 3 1\nroot 1\n",
         "NPN premise arity mismatch rejected");
}

static void test_fixtures_and_tamper(void) {
  const CfMathTarget parity4 = {4, 27030, 65535};
  const CfMathTarget wrong3 = {3, 0x69, 0xff};
  CfMathBound bound;
  char err[256];
  FILE *tmp;

  accept_expected(parity4_cert, &parity4, 8, "parity4 fixture checks to 8");
  accept(parity3_cert, 6, "parity3 fixture checks to 6");
  reject_expected(parity3_cert, &wrong3, "wrong expected target rejected");
  reject_expected(parity4_cert, &wrong3, "parity4 vs wrong target rejected");

  /* Tamper mutations of the parity4/parity3 fixtures. */
  reject("SYNSAT-AIG-BOUND-1\n3 150 255 small 7\nroot 0\n",
         "mutated small bound rejected");
  reject("SYNSAT-AIG-BOUND-1\n3 150 255 small 6\n3 105 255 npn 0 0 1 2 0 1\n"
         "4 27030 65534 fanout 14 15 0 1\nroot 2\n",
         "mutated root care rejected");
  reject("SYNSAT-AIG-BOUND-1\n3 150 255 small 6\n3 105 255 npn 0 0 1 2 0 1\n"
         "4 27031 65535 fanout 14 15 0 1\nroot 2\n",
         "mutated root truth rejected");
  reject("SYNSAT-AIG-BOUND-1\n3 255 255 small 6\nroot 0\n",
         "mutated premise truth (constant) rejected");
  reject("SYNSAT-AIG-BOUND-1\n3 150 255 small 6\n3 105 255 npn 0 0 1 2 0 1\n"
         "4 27030 65535 fanout 14 15 2 1\nroot 2\n",
         "self-premise fanout rejected");
  reject("SYNSAT-AIG-BOUND-1\n3 150 255 small 6\n3 105 255 npn 0 0 1 2 0 1\n"
         "4 27030 65535 fanout 14 15 0 1\nroot 9\n",
         "bad root reference rejected");
  reject("SYNSAT-AIG-BOUND-1\n3 150 255 small 6\n", "truncated rejected");
  reject("SYNSAT-AIG-BOUND-1\n3 150 255 small 6",
         "truncated without newline rejected");

  /* FILE* entry point over a tmpfile. */
#if defined(_WIN32)
  tmp = NULL;
  if (tmpfile_s(&tmp) != 0) tmp = NULL;
#else
  tmp = tmpfile();
#endif
  check(tmp != NULL, "tmpfile created");
  if (tmp) {
    err[0] = '\0';
    fputs(parity3_cert, tmp);
    rewind(tmp);
    check(cf_check_math_certificate(tmp, NULL, &bound, err, sizeof(err)) == 0 &&
              bound.lower == 6 && bound.target.inputs == 3 &&
              bound.target.truth == 150 && bound.target.care == 255,
          "FILE* checker on parity3");
    fclose(tmp);
  }
}

static void test_pack(void) {
  CfMathTarget packed;
  const uint8_t truth[4] = {0, 0, 0, 1};
  const uint8_t care[4] = {1, 1, 1, 1};
  const uint8_t bad[4] = {0, 2, 0, 1};
  uint8_t big[128];
  int i;
  check(cf_pack_math_target(2, truth, care, 4, &packed) == 0 &&
            packed.inputs == 2 && packed.truth == 8 && packed.care == 15,
        "pack AND2 target");
  check(cf_pack_math_target(2, bad, care, 4, &packed) != 0,
        "pack non-Boolean rejected");
  check(cf_pack_math_target(2, truth, care, 8, &packed) != 0,
        "pack row mismatch rejected");
  check(cf_pack_math_target(7, truth, care, 4, &packed) != 0,
        "pack n=7 rejected");
  for (i = 0; i < 128; ++i) big[i] = 0;
  check(cf_pack_math_target(7, big, big, 128, &packed) != 0,
        "pack n=7 with full rows rejected");
  check(cf_pack_math_target(0, truth, care, 1, &packed) == 0 &&
            packed.inputs == 0 && packed.care == 1 && packed.truth == 0,
        "pack n=0 cared zero row");
}

int main(void) {
  test_small4_and_first_gate();
  test_read_max_eliminate();
  test_format_and_root();
  test_npn();
  test_fixtures_and_tamper();
  test_pack();
  if (failures) {
    printf("test_cfcert_math: %d failure(s)\n", failures);
    return 1;
  }
  printf("test_cfcert_math: all checks passed\n");
  return 0;
}
