/* test_cf_detector_prologue.c - Phase 11A detector-prologue log-order
 * tests, porting tests/detector_prologue.cmake intent into C:
 * in race mode baseline_lanes_started precedes detector_seconds in
 * the (calling-thread) log stream; sequential mode logs
 * detector_seconds without any baseline launch; a tiny 2-SAT UNSAT
 * through the specialist early return (baseline workers live) joins
 * cleanly and returns the detector verdict. No wall-clock assertions:
 * both lines are emitted by the calling thread in program order.
 * The competitive log sink is a tmpfile here (the CLI wires stderr). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cf_competitive.h"
#include "cf_solver.h"

static int checks = 0, fails = 0;
#define CHECK(cond, ...)                                       \
  do {                                                         \
    checks++;                                                  \
    if (!(cond)) {                                             \
      fails++;                                                 \
      fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);     \
      fprintf(stderr, __VA_ARGS__);                            \
      fprintf(stderr, "\n");                                   \
    }                                                          \
  } while (0)

static CfOptions cli_base(void) {
  CfOptions o = cf_options_library_default();
  o.reduce_policy = CF_RED_CADICAL;
  o.mode_switching = 1;
  o.first_mode_phase_conflicts = 5000;
  o.binary_strengthening.max_size = 0;
  return o;
}

static void push_clause(CfCnfFormula* f, const int32_t* lits, size_t n) {
  if (!cf_cnf_formula_push(f, lits, n)) exit(2);
}

static char* slurp_log(FILE* logf) {
  char* buf;
  size_t cap = 16384, n;
  buf = (char*)malloc(cap);
  if (buf == NULL) exit(2);
  fflush(logf);
  fseek(logf, 0, SEEK_SET);
  n = fread(buf, 1, cap - 1, logf);
  buf[n] = '\0';
  return buf;
}

int main(void) {
  /* Race mode: baseline before detector_seconds (dp instance: SAT,
   * not 2-SAT, not Horn, so the prologue runs to detector_seconds). */
  {
    CfCnfFormula f;
    CfCompetitiveOptions opts;
    CfCompetitiveResult r;
    CfOptions base = cli_base();
    FILE* logf = tmpfile();
    char* log_text;
    const char* pos_base;
    const char* pos_det;
    static const int32_t c1[] = {1, 2, 3};
    static const int32_t c2[] = {-1, -2, -3};
    static const int32_t c3[] = {1, -2, 4};
    static const int32_t c4[] = {-1, 2, -4};
    cf_cnf_formula_init(&f);
    push_clause(&f, c1, 3);
    push_clause(&f, c2, 3);
    push_clause(&f, c3, 3);
    push_clause(&f, c4, 3);
    memset(&opts, 0, sizeof(opts));
    opts.specialists = true;
    opts.iterative_symmetry = true;
    opts.cascade = true;
    opts.xor_gauss = true;
    opts.feature_transform = true;
    opts.binary_factor = true;
    cf_competitive_result_init(&r);
    CHECK(logf != NULL, "tmpfile");
    CHECK(cf_competitive_search(&f, 4, &opts, &base, logf, &r),
          "race run ok");
    CHECK(r.status == CF_RESULT_SAT, "race sat %d", r.status);
    log_text = slurp_log(logf);
    pos_base = strstr(log_text, "c baseline_lanes_started");
    pos_det = strstr(log_text, "c detector_seconds");
    CHECK(pos_base != NULL && pos_det != NULL && pos_base < pos_det,
          "baseline before detector_seconds\n%s", log_text);
    free(log_text);
    fclose(logf);
    cf_competitive_result_free(&r);
    cf_cnf_formula_free(&f);
  }
  /* Sequential mode: detector_seconds present, no baseline launch. */
  {
    CfCnfFormula f;
    CfCompetitiveOptions opts;
    CfCompetitiveResult r;
    CfOptions base = cli_base();
    FILE* logf = tmpfile();
    char* log_text;
    static const int32_t c1[] = {1, 2, 3};
    static const int32_t c2[] = {-1, -2, -3};
    static const int32_t c3[] = {1, -2, 4};
    static const int32_t c4[] = {-1, 2, -4};
    cf_cnf_formula_init(&f);
    push_clause(&f, c1, 3);
    push_clause(&f, c2, 3);
    push_clause(&f, c3, 3);
    push_clause(&f, c4, 3);
    memset(&opts, 0, sizeof(opts));
    opts.specialists = true;
    cf_competitive_result_init(&r);
    CHECK(logf != NULL, "tmpfile");
    CHECK(cf_competitive_search(&f, 4, &opts, &base, logf, &r),
          "seq run ok");
    CHECK(r.status == CF_RESULT_SAT, "seq sat %d", r.status);
    log_text = slurp_log(logf);
    CHECK(strstr(log_text, "c baseline_lanes_started") == NULL,
          "sequential must not launch baselines\n%s", log_text);
    CHECK(strstr(log_text, "c detector_seconds") != NULL,
          "sequential records detector_seconds\n%s", log_text);
    free(log_text);
    fclose(logf);
    cf_competitive_result_free(&r);
    cf_cnf_formula_free(&f);
  }
  /* Tiny 2-SAT UNSAT through the specialist early return with
   * baseline workers live: clean join, detector verdict. */
  {
    CfCnfFormula f;
    CfCompetitiveOptions opts;
    CfCompetitiveResult r;
    CfOptions base = cli_base();
    static const int32_t a[] = {1};
    static const int32_t b[] = {-1};
    cf_cnf_formula_init(&f);
    push_clause(&f, a, 1);
    push_clause(&f, b, 1);
    memset(&opts, 0, sizeof(opts));
    opts.specialists = true;
    opts.cascade = true;
    cf_competitive_result_init(&r);
    CHECK(cf_competitive_search(&f, 1, &opts, &base, stderr, &r),
          "tiny unsat run ok");
    CHECK(r.status == CF_RESULT_UNSAT, "tiny unsat %d (%s)", r.status,
          r.method);
    cf_competitive_result_free(&r);
    cf_cnf_formula_free(&f);
  }

  printf("test_cf_detector_prologue: %d checks, %d failures\n", checks, fails);
  return fails != 0;
}
