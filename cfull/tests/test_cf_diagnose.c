/* test_cf_diagnose.c - Phase 9 --diagnose scout unit oracles.
 * The scout computations (router fingerprint replica, tier rules,
 * AMO greedy clique cover, Farkas partition scout) are exported
 * from cf_lp_guide for cf_main; expectations here are hand-derived
 * from cdcl/main.cpp's Diag* code, and the byte-exact CLI stdout
 * battery vs a fresh synsat_cpp oracle is run as external gate
 * evidence (see the Phase 9 diaglp report). Chosen as a separate
 * test file rather than folded into test_cf_lp_guide.c so the
 * scout oracles stay independently readable. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cf_binary_factor.h"
#include "cf_lp_guide.h"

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

static bool approx(double a, double b, double eps) {
  double d = a > b ? a - b : b - a;
  return d <= eps;
}
static void push(CfCnfFormula* f, const int32_t* lits, size_t n) {
  CHECK(cf_cnf_formula_push(f, lits, n), "formula push");
}
#define PUSH2(f, a, b) \
  do { \
    const int32_t l_[2] = {(a), (b)}; \
    push((f), l_, 2); \
  } while (0)
#define PUSH3(f, a, b, c) \
  do { \
    const int32_t l_[3] = {(a), (b), (c)}; \
    push((f), l_, 3); \
  } while (0)

static void build_php32(CfCnfFormula* f) {
  PUSH2(f, 1, 2);
  PUSH2(f, 3, 4);
  PUSH2(f, 5, 6);
  PUSH2(f, -1, -3);
  PUSH2(f, -1, -5);
  PUSH2(f, -3, -5);
  PUSH2(f, -2, -4);
  PUSH2(f, -2, -6);
  PUSH2(f, -4, -6);
}

static void test_fingerprint_tiny(void) {
  CfCnfFormula f;
  CfDiagFingerprint fp;
  printf("test_fingerprint_tiny\n");
  cf_cnf_formula_init(&f);
  {
    const int32_t u[1] = {1};
    push(&f, u, 1);
  }
  PUSH2(&f, 1, 2);
  CHECK(cf_diag_compute_fingerprint(&f, 2, &fp), "fp tiny");
  CHECK(fp.vars == 2 && fp.clauses == 2 && fp.lits == 3, "fp shape");
  CHECK(approx(fp.avglen, 1.5, 1e-12), "avglen (%g)", fp.avglen);
  CHECK(approx(fp.fracbin, 0.5, 1e-12), "fracbin (%g)", fp.fracbin);
  CHECK(fp.xor2 == 0 && fp.xor3 == 0, "no xor equations");
  CHECK(fp.occmax == 2 && fp.occmed == 1, "occ max/med (%llu/%llu)",
        (unsigned long long)fp.occmax, (unsigned long long)fp.occmed);
  CHECK(fp.dom_len == 1 && approx(fp.dom_frac, 0.5, 1e-12),
        "dominant tie -> smallest len (%llu/%g)",
        (unsigned long long)fp.dom_len, fp.dom_frac);
  CHECK(fp.pairmax == 1 && !fp.paircapped, "pairmax");
  CHECK(fp.is_small && !fp.gf2_inconsistent && !fp.gf2_capped, "flags");
  cf_cnf_formula_free(&f);
}

static void test_fingerprint_xor_census(void) {
  CfCnfFormula f;
  CfDiagFingerprint fp;
  printf("test_fingerprint_xor_census\n");
  cf_cnf_formula_init(&f);
  /* x1^x2=1, x2^x3=1, x1^x3=1: census GF(2) inconsistent */
  PUSH2(&f, 1, 2);
  PUSH2(&f, -1, -2);
  PUSH2(&f, 2, 3);
  PUSH2(&f, -2, -3);
  PUSH2(&f, 1, 3);
  PUSH2(&f, -1, -3);
  CHECK(cf_diag_compute_fingerprint(&f, 3, &fp), "fp xor census");
  CHECK(fp.xor2 == 3 && fp.xor3 == 0, "xor2=3 (%llu)",
        (unsigned long long)fp.xor2);
  CHECK(fp.gf2_inconsistent, "census gf2 inconsistent");
  CHECK(!fp.gf2_capped, "not capped");
  cf_cnf_formula_free(&f);
  /* consistent single equation */
  cf_cnf_formula_init(&f);
  PUSH2(&f, 1, 2);
  PUSH2(&f, -1, -2);
  CHECK(cf_diag_compute_fingerprint(&f, 2, &fp), "fp xor consistent");
  CHECK(fp.xor2 == 1, "xor2=1");
  CHECK(!fp.gf2_inconsistent && !fp.gf2_capped, "consistent, uncapped");
  cf_cnf_formula_free(&f);
}

static void test_fingerprint_php32(void) {
  CfCnfFormula f;
  CfDiagFingerprint fp;
  printf("test_fingerprint_php32\n");
  cf_cnf_formula_init(&f);
  build_php32(&f);
  CHECK(cf_diag_compute_fingerprint(&f, 6, &fp), "fp php32");
  CHECK(fp.vars == 6 && fp.clauses == 9 && fp.lits == 18, "php shape");
  CHECK(approx(fp.avglen, 2.0, 1e-12), "php avglen");
  /* every PHP(3,2) clause is binary: fracbin and dom_frac are 1 */
  CHECK(approx(fp.fracbin, 1.0, 1e-12), "php fracbin (%g)", fp.fracbin);
  CHECK(fp.occmax == 3 && fp.occmed == 3, "php occ (%llu/%llu)",
        (unsigned long long)fp.occmax, (unsigned long long)fp.occmed);
  CHECK(fp.dom_len == 2 && approx(fp.dom_frac, 1.0, 1e-12), "php dom");
  CHECK(fp.pairmax == 1 && !fp.paircapped, "php pairmax");
  CHECK(fp.xor2 == 0 && fp.xor3 == 0, "php no census xor");
  CHECK(!fp.gf2_inconsistent, "php census consistent");
  cf_cnf_formula_free(&f);
}

static void check_tier(const char* what, CfDiagFingerprint* fp, bool prim,
                       bool proof, const char* rule, const char* tier,
                       const char* reason) {
  CfDiagTier t = cf_diag_eval_tier(fp, prim, proof);
  CHECK(strcmp(t.rule, rule) == 0 && strcmp(t.tier, tier) == 0 &&
            strcmp(t.reason, reason) == 0,
        "%s: got %s/%s/%s want %s/%s/%s", what, t.rule, t.tier, t.reason,
        rule, tier, reason);
}

static void test_tier_rules(void) {
  CfDiagFingerprint fp;
  printf("test_tier_rules\n");
  memset(&fp, 0, sizeof(fp));
  check_tier("plain", &fp, false, false, "R-PLAIN", "ABSTAIN", "no_rule");
  check_tier("proof precedence", &fp, true, true, "R-PLAIN", "ABSTAIN",
             "proof_request");
  check_tier("prim", &fp, true, false, "R-XOR-REFUTE", "COMMIT",
             "gf2_inconsistent_census");
  fp.clauses = 3000000;
  check_tier("easy clauses", &fp, false, false, "R-EASY-DECLINE", "SLICE",
             "easy_class");
  memset(&fp, 0, sizeof(fp));
  fp.clauses = 1000;
  fp.xor3 = 100;
  fp.lits = 300001;
  check_tier("xor dense", &fp, false, false, "R-XOR-DENSE", "LOG",
             "xor3_dense_logonly");
  memset(&fp, 0, sizeof(fp));
  fp.clauses = 100;
  fp.lits = 500;
  fp.avglen = 5.0;
  fp.fracbin = 0.04;
  fp.dom_frac = 0.95;
  fp.dom_len = 5;
  fp.occmed = 100;
  fp.occmax = 105;
  check_tier("feature", &fp, false, false, "R-FEATURE", "SLICE",
             "dominant_len_proxy");
  memset(&fp, 0, sizeof(fp));
  fp.is_small = true;
  fp.fracbin = 0.95;
  fp.occmed = 10;
  fp.occmax = 15;
  fp.vars = 100;
  fp.clauses = 100;
  check_tier("sym", &fp, false, false, "R-SYM", "SLICE", "php_amo_shape");
  memset(&fp, 0, sizeof(fp));
  fp.fracbin = 0.95;
  fp.vars = 2000;
  fp.clauses = 100;
  check_tier("binfact", &fp, false, false, "R-BINFACT", "SLICE",
             "binary_dense_proxy");
  memset(&fp, 0, sizeof(fp));
  fp.pairmax = 1000;
  fp.avglen = 10.0;
  check_tier("pairhub", &fp, false, false, "R-PAIRHUB", "LOG",
             "pair_hub_logonly");
  fp.paircapped = true;
  check_tier("pairhub capped falls through", &fp, false, false, "R-PLAIN",
             "ABSTAIN", "no_rule");
}

static void test_amo_scout(void) {
  CfCnfFormula f;
  CfDiagAmoScout amo;
  printf("test_amo_scout\n");
  /* solver_cli diag_amo instance: one size-3 clique */
  cf_cnf_formula_init(&f);
  PUSH3(&f, 1, 2, 3);
  PUSH2(&f, -1, -2);
  PUSH2(&f, -1, -3);
  PUSH2(&f, -2, -3);
  CHECK(cf_diag_amo_scout(&f, &amo), "amo clique");
  CHECK(amo.groups_ge3 == 1 && amo.groups_ge2 == 1 && amo.max_size == 3,
        "amo clique counts (%llu/%llu/%llu)",
        (unsigned long long)amo.groups_ge3,
        (unsigned long long)amo.groups_ge2,
        (unsigned long long)amo.max_size);
  CHECK(amo.literals == 3 && amo.edges == 3, "amo literals/edges (%llu/%llu)",
        (unsigned long long)amo.literals, (unsigned long long)amo.edges);
  CHECK(!amo.capped && strcmp(amo.abstain, "none") == 0, "amo uncapped");
  cf_cnf_formula_free(&f);
  /* two disjoint edges */
  cf_cnf_formula_init(&f);
  PUSH2(&f, -1, -2);
  PUSH2(&f, -3, -4);
  CHECK(cf_diag_amo_scout(&f, &amo), "amo disjoint");
  CHECK(amo.groups_ge3 == 0 && amo.groups_ge2 == 2 && amo.max_size == 2,
        "amo disjoint counts");
  CHECK(amo.literals == 4 && amo.edges == 2, "amo disjoint shape");
  cf_cnf_formula_free(&f);
  /* no binary clauses */
  cf_cnf_formula_init(&f);
  PUSH3(&f, 1, 2, 3);
  CHECK(cf_diag_amo_scout(&f, &amo), "amo none");
  CHECK(amo.groups_ge2 == 0 && amo.literals == 0 && amo.edges == 0 &&
            !amo.capped,
        "amo none shape");
  cf_cnf_formula_free(&f);
}

static void test_farkas_scout(void) {
  CfCnfFormula f;
  CfDiagFarkasScout fk;
  printf("test_farkas_scout\n");
  cf_cnf_formula_init(&f);
  build_php32(&f);
  CHECK(cf_diag_farkas_scout(&f, &fk), "farkas php32");
  CHECK(fk.refuted, "php32 refuted candidate (reason %s)", fk.reason);
  CHECK(strncmp(fk.reason, "partition:", 10) == 0, "php32 reason (%s)",
        fk.reason);
  CHECK(fk.primary_groups == 3 && fk.primary_literals == 6,
        "php32 primary (%llu/%llu)", (unsigned long long)fk.primary_groups,
        (unsigned long long)fk.primary_literals);
  CHECK(fk.alo_groups == 3 && fk.amo_groups == 2 && fk.rhs_diff == 1,
        "php32 groups/rhs (%llu/%llu/%lld)",
        (unsigned long long)fk.alo_groups, (unsigned long long)fk.amo_groups,
        (long long)fk.rhs_diff);
  CHECK(!fk.bk_truncated, "php32 not truncated");
  cf_cnf_formula_free(&f);
  /* solver_cli diag_amo instance: rhs_nonpositive abstain */
  cf_cnf_formula_init(&f);
  PUSH3(&f, 1, 2, 3);
  PUSH2(&f, -1, -2);
  PUSH2(&f, -1, -3);
  PUSH2(&f, -2, -3);
  CHECK(cf_diag_farkas_scout(&f, &fk), "farkas tiny abstain");
  CHECK(!fk.refuted, "tiny abstains");
  CHECK(strcmp(fk.reason, "rhs_nonpositive") == 0, "tiny reason (%s)",
        fk.reason);
  CHECK(fk.primary_groups == 1 && fk.primary_literals == 3,
        "tiny primary (%llu/%llu)", (unsigned long long)fk.primary_groups,
        (unsigned long long)fk.primary_literals);
  CHECK(fk.alo_groups == 0 && fk.amo_groups == 0 && fk.rhs_diff == 0,
        "tiny groups/rhs");
  cf_cnf_formula_free(&f);
}

int main(void) {
  test_fingerprint_tiny();
  test_fingerprint_xor_census();
  test_fingerprint_php32();
  test_tier_rules();
  test_amo_scout();
  test_farkas_scout();
  printf("test_cf_diagnose: %d checks, %d failures\n", checks, fails);
  return fails != 0;
}
