/* test_cfcert_farkas.c - C port of tests/test_farkas.cpp intent
 * (v1 partition/weighted + staged detectors on synthetic shapes,
 * checker rejects for sign/bounds/missing-pair/formula-id, pinned
 * accounting) plus malformed-text and cap cases. */
#include "cf_farkas.h"
#include "cf_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks = 0;
static int g_failures = 0;

static void expect(bool condition, const char* name) {
  ++g_checks;
  if (!condition) {
    fprintf(stderr, "test_cfcert_farkas: FAIL %s\n", name);
    ++g_failures;
  }
}

static void expect_msg(const char* actual, const char* expected, const char* name) {
  ++g_checks;
  if (strcmp(actual, expected) != 0) {
    fprintf(stderr, "test_cfcert_farkas: FAIL %s (message [%s], want [%s])\n", name,
            actual, expected);
    ++g_failures;
  }
}

/* ---------------- test clause builder ---------------- */

typedef struct {
  int32_t** lits;
  size_t* lens;
  size_t n;
  size_t lits_cap;
  size_t lens_cap;
} TestClauses;

static void tc_init(TestClauses* tc) { memset(tc, 0, sizeof(*tc)); }

static void tc_free(TestClauses* tc) {
  size_t i;
  for (i = 0; i < tc->n; ++i) free(tc->lits[i]);
  free(tc->lits);
  free(tc->lens);
  memset(tc, 0, sizeof(*tc));
}

static bool tc_add(TestClauses* tc, const int32_t* lits, size_t n) {
  int32_t* copy = NULL;
  if (n != 0) {
    copy = (int32_t*)malloc(n * sizeof(int32_t));
    if (copy == NULL) return false;
    memcpy(copy, lits, n * sizeof(int32_t));
  }
  if (!cfcert_grow((void**)&tc->lits, &tc->lits_cap, tc->n + 1, sizeof(int32_t*)) ||
      !cfcert_grow((void**)&tc->lens, &tc->lens_cap, tc->n + 1, sizeof(size_t))) {
    free(copy);
    return false;
  }
  tc->lits[tc->n] = copy;
  tc->lens[tc->n] = n;
  ++tc->n;
  return true;
}

static bool tc_add2(TestClauses* tc, int32_t a, int32_t b) {
  int32_t pair[2];
  pair[0] = a;
  pair[1] = b;
  return tc_add(tc, pair, 2);
}

static bool tc_remove_clause(TestClauses* tc, const int32_t* lits, size_t n) {
  size_t i;
  for (i = 0; i < tc->n; ++i) {
    if (tc->lens[i] == n && (n == 0 || memcmp(tc->lits[i], lits, n * sizeof(int32_t)) == 0)) {
      size_t j;
      free(tc->lits[i]);
      for (j = i + 1; j < tc->n; ++j) {
        tc->lits[j - 1] = tc->lits[j];
        tc->lens[j - 1] = tc->lens[j];
      }
      --tc->n;
      return true;
    }
  }
  return false;
}

static bool tc_to_cnf(const TestClauses* tc, CfCnf* out) {
  return cf_cnf_from_clauses((const int32_t* const*)tc->lits, tc->lens, tc->n, -1, out);
}

static bool tc_satisfied_by(const TestClauses* tc, const char* assignment) {
  size_t i, j;
  for (i = 0; i < tc->n; ++i) {
    bool sat = false;
    for (j = 0; j < tc->lens[i]; ++j) {
      int32_t lit = tc->lits[i][j];
      int var = lit < 0 ? -(int)lit : (int)lit;
      bool val = assignment[var] != 0;
      if (lit > 0 ? val : !val) {
        sat = true;
        break;
      }
    }
    if (!sat) return false;
  }
  return true;
}

/* Generators ported from tests/test_farkas.cpp (same clause order). */
static bool square_free(TestClauses* tc, int p, int h, bool relaxed) {
  int pp, hh, a, b;
  for (pp = 0; pp < p; ++pp) {
    int32_t clause[64];
    for (hh = 0; hh < h; ++hh) clause[hh] = pp * h + hh + 1;
    if (!tc_add(tc, clause, (size_t)h)) return false;
  }
  for (hh = 0; hh < h; ++hh) {
    for (a = 0; a < p; ++a) {
      for (b = a + 1; b < p; ++b) {
        if (relaxed && hh == 0 && a == 0 && b == 1) continue;
        if (!tc_add2(tc, -(a * h + hh + 1), -(b * h + hh + 1))) return false;
      }
    }
  }
  return true;
}

static bool gc_like(TestClauses* tc, int nvert, int k, bool rotate_positions) {
  int v, c, a, b;
  int edges[64][2];
  int n_edges = 0;
  for (v = 0; v < nvert; ++v) {
    int32_t clause[64];
    int p;
    for (p = 0; p < k; ++p)
      clause[p] = v * k + (rotate_positions ? (p + v) % k : p) + 1;
    if (!tc_add(tc, clause, (size_t)k)) return false;
  }
  for (a = 0; a <= k; ++a) {
    for (b = a + 1; b <= k; ++b) {
      edges[n_edges][0] = a;
      edges[n_edges][1] = b;
      ++n_edges;
    }
  }
  if (nvert > k + 1) {
    edges[n_edges][0] = 0;
    edges[n_edges][1] = k + 1;
    ++n_edges;
    edges[n_edges][0] = 1;
    edges[n_edges][1] = k + 1;
    ++n_edges;
  }
  {
    int e;
    for (e = 0; e < n_edges; ++e) {
      for (c = 0; c < k; ++c) {
        if (!tc_add2(tc, -(edges[e][0] * k + c + 1), -(edges[e][1] * k + c + 1)))
          return false;
      }
    }
  }
  return true;
}

/* adv_gc-shaped synthetic (S1/0b seed fixture): nvert all-positive
 * ALO clauses of width kcolors over vertex-major variables; binaries
 * for every colour on each underlying edge. Vertices 0..kcolors form
 * a planted (k+1)-clique (the only (k+1)-clique for the parameters
 * used below); remaining edges are the deterministic extra pattern
 * (i*31 + j*17 + i*j*7) % 5 == 0. No whole-universe partition exists,
 * but the planted clique seeds a sub-universe core k+1 groups /
 * kcolors AMO columns. */
static bool adv_gc_like(TestClauses* tc, int nvert, int kcolors) {
  int v, c, i, j;
  int planted = kcolors + 1;
  for (v = 0; v < nvert; ++v) {
    int32_t clause[64];
    for (c = 0; c < kcolors; ++c) clause[c] = v * kcolors + c + 1;
    if (!tc_add(tc, clause, (size_t)kcolors)) return false;
  }
  for (i = 0; i < nvert; ++i) {
    for (j = i + 1; j < nvert; ++j) {
      bool edge = (j < planted) || ((i * 31 + j * 17 + i * j * 7) % 5 == 0);
      if (!edge) continue;
      for (c = 0; c < kcolors; ++c) {
        if (!tc_add2(tc, -(i * kcolors + c + 1), -(j * kcolors + c + 1)))
          return false;
      }
    }
  }
  return true;
}

static bool rphp_like(TestClauses* tc, int n, int k) {
  int p, h, a, b, kk;
  for (p = 0; p < n; ++p) {
    int32_t clause[64];
    for (h = 0; h < n; ++h) clause[h] = p * n + h + 1;
    if (!tc_add(tc, clause, (size_t)n)) return false;
  }
  for (h = 0; h < n; ++h) {
    for (a = 0; a < n; ++a) {
      for (b = a + 1; b < n; ++b) {
        if (!tc_add2(tc, -(a * n + h + 1), -(b * n + h + 1))) return false;
      }
    }
  }
  for (h = 0; h < n; ++h) {
    for (p = 0; p < n; ++p) {
      if (!tc_add2(tc, -(p * n + h + 1), n * n + n * k + h + 1)) return false;
    }
  }
  for (h = 0; h < n; ++h) {
    int32_t clause[64];
    clause[0] = -(n * n + n * k + h + 1);
    for (kk = 0; kk < k; ++kk) clause[kk + 1] = n * n + h * k + kk + 1;
    if (!tc_add(tc, clause, (size_t)k + 1)) return false;
  }
  for (a = 0; a < n; ++a) {
    for (b = a + 1; b < n; ++b) {
      for (kk = 0; kk < k; ++kk) {
        int32_t clause[4];
        clause[0] = -(n * n + n * k + a + 1);
        clause[1] = -(n * n + n * k + b + 1);
        clause[2] = -(n * n + a * k + kk + 1);
        clause[3] = -(n * n + b * k + kk + 1);
        if (!tc_add(tc, clause, 4)) return false;
      }
    }
  }
  return true;
}

static char* replaced(const char* text, const char* from, const char* to) {
  const char* at = strstr(text, from);
  size_t prefix, from_len, to_len, suffix_len;
  char* out;
  if (at == NULL) return NULL;
  prefix = (size_t)(at - text);
  from_len = strlen(from);
  to_len = strlen(to);
  suffix_len = strlen(at + from_len);
  out = (char*)malloc(prefix + to_len + suffix_len + 1);
  if (out == NULL) return NULL;
  memcpy(out, text, prefix);
  memcpy(out + prefix, to, to_len);
  memcpy(out + prefix + to_len, at + from_len, suffix_len + 1);
  return out;
}

static char* v1_cert_text(const CfFarkasCertificate* cert, size_t* len_out) {
  FILE* f = cfcert_tmpfile();
  long sz;
  char* buf;
  if (f == NULL) return NULL;
  if (!cf_write_farkas_certificate(f, cert)) {
    fclose(f);
    return NULL;
  }
  (void)fseek(f, 0, SEEK_END);
  sz = ftell(f);
  (void)fseek(f, 0, SEEK_SET);
  buf = (char*)malloc((size_t)sz + 1);
  if (buf == NULL) {
    fclose(f);
    return NULL;
  }
  if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
    free(buf);
    fclose(f);
    return NULL;
  }
  buf[sz] = '\0';
  fclose(f);
  *len_out = (size_t)sz;
  return buf;
}

static char* staged_cert_text(const CfFarkasStagedCertificate* cert, size_t* len_out) {
  FILE* f = cfcert_tmpfile();
  long sz;
  char* buf;
  if (f == NULL) return NULL;
  if (!cf_write_farkas_staged_certificate(f, cert)) {
    fclose(f);
    return NULL;
  }
  (void)fseek(f, 0, SEEK_END);
  sz = ftell(f);
  (void)fseek(f, 0, SEEK_SET);
  buf = (char*)malloc((size_t)sz + 1);
  if (buf == NULL) {
    fclose(f);
    return NULL;
  }
  if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
    free(buf);
    fclose(f);
    return NULL;
  }
  buf[sz] = '\0';
  fclose(f);
  *len_out = (size_t)sz;
  return buf;
}

static bool cnf_group_equals(const CfCnf* groups, size_t index, const int32_t* expected,
                             size_t n_expected) {
  size_t n = 0;
  const int32_t* group = cf_cnf_clause(groups, index, &n);
  return n == n_expected &&
         (n == 0 || memcmp(group, expected, n * sizeof(int32_t)) == 0);
}

int main(void) {
  /* --- Mini PHP(3,2): RHS = 3 - 2 = 1 --- */
  {
    TestClauses tc;
    CfCnf cnf;
    CfFarkasDetection det;
    CfFarkasCheckResult check;
    tc_init(&tc);
    expect(square_free(&tc, 3, 2, false), "php32 build");
    expect(tc_to_cnf(&tc, &cnf), "php32 to cnf");
    det = cf_detect_partition_farkas(&cnf, NULL);
    expect(det.kind == CF_FARKAS_DETECT_REFUTED, "php32 refutes");
    expect(det.rhs_diff == 1, "php32 rhs_diff == 1");
    expect(det.cited == 18, "php32 D == 18");
    expect(det.nnz == 12, "php32 Z == 12");
    expect(det.rows == 5, "php32 R == 5");
    expect(det.bits == 1, "php32 B == 1");
    expect(cf_farkas_bind_formula_id(&det.certificate, "abc123"), "php32 bind id");
    check = cf_check_farkas(&cnf, &det.certificate, "abc123");
    expect(check.ok && check.refuted, "php32 checker passes");
    expect(check.margin == 1, "php32 margin == 1");
    expect(check.work == 18 + 12, "php32 W == D + Z");

    det.certificate.rows[0].multiplier = -1;
    expect(!cf_check_farkas(&cnf, &det.certificate, "abc123").ok,
           "flip ALO mult rejected");
    det.certificate.rows[0].multiplier = 1;
    det.certificate.rows[det.certificate.n_rows - 1].multiplier = 1;
    expect(!cf_check_farkas(&cnf, &det.certificate, "abc123").ok,
           "flip AMO mult rejected");
    det.certificate.rows[det.certificate.n_rows - 1].multiplier = -1;
    det.certificate.rows[0].multiplier = 2;
    expect(!cf_check_farkas(&cnf, &det.certificate, "abc123").ok,
           "scaled mult rejected");
    det.certificate.rows[0].multiplier = 1;
    expect(!cf_check_farkas(&cnf, &det.certificate, "wrong-id").ok,
           "id mismatch rejected");
    det.certificate.declared_cited += 1;
    expect(!cf_check_farkas(&cnf, &det.certificate, "abc123").ok,
           "bounds mismatch rejected");
    det.certificate.declared_cited -= 1;

    {
      /* text round-trip through the written certificate */
      size_t tlen = 0;
      char* text = v1_cert_text(&det.certificate, &tlen);
      CfFarkasCheckResult round;
      expect(text != NULL, "php32 cert text");
      round = cf_check_farkas_text(&cnf, text, tlen, "abc123");
      expect(round.ok && round.refuted, "php32 text round-trip passes");
      /* oversized multiplier token (2^129) is a parse overflow */
      {
        char* big = replaced(text, "mult 0 1",
                             "mult 0 680564733841876926926749214863536422912");
        CfFarkasCheckResult br;
        expect(big != NULL, "oversized mult fixture");
        br = cf_check_farkas_text(&cnf, big, strlen(big), "abc123");
        expect(!br.ok && strncmp(br.message, "parse error:", 12) == 0,
               "oversized mult parse-rejected");
        free(big);
      }
      {
        char* zero = replaced(text, "mult 0 1", "mult 0 0");
        CfFarkasCheckResult zr = cf_check_farkas_text(&cnf, zero, strlen(zero), "abc123");
        expect(!zr.ok, "zero mult rejected");
        expect_msg(zr.message, "zero multiplier", "zero mult message");
        free(zero);
      }
      {
        char* scaled = replaced(text, "mult 0 1", "mult 0 9223372036854775807");
        CfFarkasCheckResult sr =
            cf_check_farkas_text(&cnf, scaled, strlen(scaled), "abc123");
        expect(!sr.ok, "INT64_MAX mult rejected");
        expect_msg(sr.message, "declared bounds mismatch", "INT64_MAX mult message");
        free(scaled);
      }
      free(text);
    }

    /* formula-id binding against the computed hex id */
    {
      char hex[65];
      CfFarkasCertificate copy;
      cf_farkas_certificate_init(&copy);
      expect(cf_farkas_certificate_copy(&copy, &det.certificate), "php32 cert copy");
      cf_farkas_formula_id_hex(&cnf, hex);
      expect(cf_farkas_bind_formula_id(&copy, hex), "php32 bind hex");
      expect(cf_check_farkas(&cnf, &copy, hex).ok, "php32 hex binding passes");
      expect(!cf_check_farkas(&cnf, &copy, "0000").ok, "php32 hex mismatch rejected");
      cf_farkas_certificate_free(&copy);
    }

    cf_farkas_detection_free(&det);
    cf_cnf_free(&cnf);
    tc_free(&tc);

    /* missing pair: drop the last clause of a fresh PHP(3,2) */
    {
      TestClauses broken_tc;
      CfCnf broken;
      CfFarkasDetection bdet2;
      tc_init(&broken_tc);
      (void)square_free(&broken_tc, 3, 2, false);
      free(broken_tc.lits[broken_tc.n - 1]);
      --broken_tc.n;
      expect(tc_to_cnf(&broken_tc, &broken), "php32 broken to cnf");
      /* detector on the relaxed grid must abstain */
      bdet2 = cf_detect_partition_farkas(&broken, NULL);
      expect(bdet2.kind == CF_FARKAS_DETECT_ABSTAIN, "missing-pair detector abstains");
      cf_farkas_detection_free(&bdet2);
      cf_cnf_free(&broken);
      tc_free(&broken_tc);
    }
    {
      /* certificate from the intact CNF rejected on the broken CNF */
      TestClauses good_tc, broken_tc;
      CfCnf good, broken;
      CfFarkasDetection gdet;
      tc_init(&good_tc);
      tc_init(&broken_tc);
      (void)square_free(&good_tc, 3, 2, false);
      (void)square_free(&broken_tc, 3, 2, true);
      (void)tc_to_cnf(&good_tc, &good);
      (void)tc_to_cnf(&broken_tc, &broken);
      gdet = cf_detect_partition_farkas(&good, NULL);
      expect(gdet.kind == CF_FARKAS_DETECT_REFUTED, "php32 intact refutes (broken-cnf case)");
      expect(!cf_check_farkas(&broken, &gdet.certificate, NULL).ok,
             "missing pair clause rejected by checker");
      cf_farkas_detection_free(&gdet);
      cf_cnf_free(&good);
      cf_cnf_free(&broken);
      tc_free(&good_tc);
      tc_free(&broken_tc);
    }
    {
      /* BK clique cap of 1 overflows -> abstain with cap reason */
      TestClauses cap_tc;
      CfCnf cap_cnf;
      CfFarkasLimits limits;
      CfFarkasDetection cdet;
      tc_init(&cap_tc);
      (void)square_free(&cap_tc, 3, 2, false);
      (void)tc_to_cnf(&cap_tc, &cap_cnf);
      cf_farkas_limits_init(&limits);
      limits.max_bk_cliques = 1;
      cdet = cf_detect_partition_farkas(&cap_cnf, &limits);
      /* Contract evolution (seed fallback): max_bk_cliques=1 truncates
       * the BK enumeration (bk_truncated stays observable), but the
       * bounded seed search - governed by its own work budget, not
       * the clique-count cap - finds the hole-column 3-clique, whose
       * 3 groups admit a 2-class cover. The emitted cert must pass
       * the exact checker; a seed failure would preserve the
       * cap_bk_cliques abstention instead. */
      expect(cdet.kind == CF_FARKAS_DETECT_REFUTED &&
                 strcmp(cdet.reason, "partition:max-clique-seed") == 0,
             "bk clique cap falls back to seed refutation");
      expect(cdet.bk_truncated, "bk_truncated flagged");
      expect(cf_check_farkas(&cap_cnf, &cdet.certificate, NULL).ok,
             "bk cap seed cert checker passes");
      cf_farkas_detection_free(&cdet);
      cf_cnf_free(&cap_cnf);
      tc_free(&cap_tc);
    }
  }

  /* --- Mixed-literal mini: RHS = 3 - 1 = 2 --- */
  {
    static const int32_t alo1[] = {1, -2, 3};
    static const int32_t alo2[] = {-4, 5, -6};
    static const int32_t alo3[] = {7, -8, 9};
    static const int32_t lits[] = {1, -2, 3, -4, 5, -6, 7, -8, 9};
    TestClauses tc;
    CfCnf cnf;
    CfFarkasDetection det;
    CfFarkasCheckResult check;
    size_t i, j;
    tc_init(&tc);
    (void)tc_add(&tc, alo1, 3);
    (void)tc_add(&tc, alo2, 3);
    (void)tc_add(&tc, alo3, 3);
    for (i = 0; i < 9; ++i) {
      for (j = i + 1; j < 9; ++j) {
        int32_t pair[2];
        pair[0] = -lits[i];
        pair[1] = -lits[j];
        (void)tc_add(&tc, pair, 2);
      }
    }
    (void)tc_to_cnf(&tc, &cnf);
    det = cf_detect_partition_farkas(&cnf, NULL);
    expect(det.kind == CF_FARKAS_DETECT_REFUTED, "mixed mini refutes");
    expect(det.rhs_diff == 2, "mixed mini rhs == 2");
    expect(det.cited == 81 && det.nnz == 18 && det.rows == 4, "mixed mini D/Z/R");
    check = cf_check_farkas(&cnf, &det.certificate, NULL);
    expect(check.ok && check.refuted && check.margin == 2, "mixed mini checker passes");
    cf_farkas_detection_free(&det);
    cf_cnf_free(&cnf);
    tc_free(&tc);
  }

  /* --- PHP(3,3): RHS 0 -> abstain; margin-0 cert rejected --- */
  {
    TestClauses tc;
    CfCnf cnf;
    CfFarkasDetection det;
    CfFarkasCertificate cert;
    int p, h;
    tc_init(&tc);
    (void)square_free(&tc, 3, 3, false);
    (void)tc_to_cnf(&tc, &cnf);
    det = cf_detect_partition_farkas(&cnf, NULL);
    expect(det.kind == CF_FARKAS_DETECT_ABSTAIN, "php33 abstains");
    expect(strcmp(det.reason, "rhs_nonpositive") == 0, "php33 reason rhs_nonpositive");
    cf_farkas_detection_free(&det);
    cf_farkas_certificate_init(&cert);
    for (p = 0; p < 3; ++p) {
      int32_t lits3[3];
      lits3[0] = p * 3 + 1;
      lits3[1] = p * 3 + 2;
      lits3[2] = p * 3 + 3;
      (void)cf_farkas_certificate_add_row(&cert, CF_FARKAS_T1, lits3, 3, 1);
    }
    for (h = 0; h < 3; ++h) {
      int32_t lits3[3];
      lits3[0] = 1 + h;
      lits3[1] = 4 + h;
      lits3[2] = 7 + h;
      (void)cf_farkas_certificate_add_row(&cert, CF_FARKAS_T2, lits3, 3, -1);
    }
    expect(!cf_check_farkas(&cnf, &cert, NULL).ok, "php33 margin-0 cert rejected");
    cf_farkas_certificate_free(&cert);
    cf_cnf_free(&cnf);
    tc_free(&tc);
  }

  /* --- Trust predicate --- */
  expect(cf_farkas_backs_proof_backed_tier(true, "id-a", "id-a"),
         "trust: verified+id match backs");
  expect(!cf_farkas_backs_proof_backed_tier(true, "id-b", "id-a"),
         "trust: transformed id does not back");
  expect(!cf_farkas_backs_proof_backed_tier(false, "id-a", "id-a"),
         "trust: unverified does not back");
  expect(!cf_farkas_backs_proof_backed_tier(true, "", ""),
         "trust: empty ids do not back");

  /* --- malformed v1 texts + caps --- */
  {
    TestClauses tc;
    CfCnf cnf;
    CfFarkasCheckResult r;
    char err[256];
    CfFarkasCertificate parsed;
    tc_init(&tc);
    (void)square_free(&tc, 3, 2, false);
    (void)tc_to_cnf(&tc, &cnf);

    r = cf_check_farkas_text(&cnf, "", 0, NULL);
    expect(!r.ok, "empty cert text rejected");
    expect(strncmp(r.message, "parse error:", 12) == 0, "empty cert parse error");

    r = cf_check_farkas_text(&cnf,
                             "c farkas-cert v1\nrow 0 T1 ge 1 1 1\nmult 0 1\nend\n",
                             strlen("c farkas-cert v1\nrow 0 T1 ge 1 1 1\nmult 0 1\nend\n"),
                             NULL);
    expect(!r.ok, "repeated var row rejected");
    expect_msg(r.message, "repeated variable in row", "repeated var message");

    {
      const char* t = "c farkas-cert v1\nrow 0 T1 ge 1 1 3\nmult 0 1\nend\n";
      r = cf_check_farkas_text(&cnf, t, strlen(t), NULL);
      expect(!r.ok, "T1 non-clause row rejected");
      expect_msg(r.message, "T1 row is not a clause of the CNF", "T1 non-clause message");
    }
    {
      const char* t =
          "c farkas-cert v1\nrow 0 T1 ge 1 1 2\nmult 0 1\n"
          "row 1 T2 le 1 1 2\nmult 1 -1\nend\n";
      r = cf_check_farkas_text(&cnf, t, strlen(t), NULL);
      expect(!r.ok, "T2 missing pair rejected");
      expect_msg(r.message, "T2 row has a missing pair clause", "T2 missing pair message");
    }
    {
      const char* t = "c farkas-cert v1\nrow 0 T1 ge 1 1 2\nmult 0 1\n";
      r = cf_check_farkas_text(&cnf, t, strlen(t), NULL);
      expect(!r.ok, "missing end rejected");
      expect_msg(r.message, "parse error: missing end terminator", "missing end message");
    }
    cf_farkas_certificate_init(&parsed);
    err[0] = '\0';
    {
      const char* t =
          "c farkas-cert v1\nrow 0 T1 ge 1 1 2\nrow 0 T1 ge 1 3 4\nmult 0 1\nend\n";
      expect(!cf_parse_farkas_certificate_text(t, strlen(t), &parsed, err, sizeof(err)),
             "duplicate row id parse-rejected");
      expect_msg(err, "duplicate row id at line 3", "duplicate row id message");
    }
    {
      const char* t = "c farkas-cert v1\nrow 0 T1 ge 1 1 2\nend\n";
      expect(!cf_parse_farkas_certificate_text(t, strlen(t), &parsed, err, sizeof(err)),
             "row without mult parse-rejected");
      expect_msg(err, "row without mult", "row without mult message");
    }
    {
      const char* t = "c farkas-cert v1\nrow 0 T1 ge 1 1 2\nmult 9 1\nend\n";
      expect(!cf_parse_farkas_certificate_text(t, strlen(t), &parsed, err, sizeof(err)),
             "mult for unknown row parse-rejected");
      expect_msg(err, "mult for unknown row", "mult unknown message");
    }
    {
      const char* t = "c farkas-cert v1\nrow 0 T1 le 1 1 2\nmult 0 1\nend\n";
      expect(!cf_parse_farkas_certificate_text(t, strlen(t), &parsed, err, sizeof(err)),
             "T1 le sense parse-rejected");
      expect_msg(err, "T1 row must be ge at line 2", "T1 sense message");
    }
    cf_farkas_certificate_free(&parsed);

    /* Long parse-error boundary: a duplicate row id reported at a
     * six-digit line number drives the longest realistic parse-error
     * messages through the bounded "parse error: %.242s" wrappers.
     * Both the text and file entry points (v1 and staged) must keep
     * the message exact, inside the 256-byte result buffer and
     * NUL-terminated. */
    {
      const char* v1_head = "c farkas-cert v1\nrow 0 T1 ge 1 1 2\n";
      const char* v1_dup = "row 0 T1 ge 1 1 2\n";
      size_t blanks = 123456;
      size_t v1_len = strlen(v1_head) + blanks + strlen(v1_dup) + 1;
      char* v1_long = (char*)malloc(v1_len);
      expect(v1_long != NULL, "long v1 parse-error fixture alloc");
      if (v1_long != NULL) {
        char* p = v1_long;
        CfFarkasCheckResult lr;
        CfFarkasCheckResult lfr;
        FILE* lf;
        size_t i;
        memcpy(p, v1_head, strlen(v1_head));
        p += strlen(v1_head);
        for (i = 0; i < blanks; ++i) *p++ = '\n';
        memcpy(p, v1_dup, strlen(v1_dup) + 1);
        lr = cf_check_farkas_text(&cnf, v1_long, strlen(v1_long), NULL);
        expect(!lr.ok, "long-line v1 parse error rejected");
        expect_msg(lr.message, "parse error: duplicate row id at line 123459",
                   "long-line v1 parse error message exact");
        expect(strlen(lr.message) < sizeof(lr.message) &&
                   lr.message[sizeof(lr.message) - 1] == '\0',
               "long-line v1 message NUL-terminated within 256 bytes");
        lf = cfcert_tmpfile();
        expect(lf != NULL, "long v1 file fixture tmpfile");
        if (lf != NULL) {
          expect(fwrite(v1_long, 1, strlen(v1_long), lf) == strlen(v1_long),
                 "long v1 file fixture write");
          (void)fseek(lf, 0, SEEK_SET);
          lfr = cf_check_farkas_file(&cnf, lf, NULL);
          expect(!lfr.ok, "long-line v1 file parse error rejected");
          expect_msg(lfr.message, "parse error: duplicate row id at line 123459",
                     "long-line v1 file message exact");
          expect(strlen(lfr.message) < sizeof(lfr.message) &&
                     lfr.message[sizeof(lfr.message) - 1] == '\0',
                 "long-line v1 file message NUL-terminated within 256 bytes");
          fclose(lf);
        }
        free(v1_long);
      }
    }
    {
      const char* st_head = "c farkas-cert v2-staged\nc farkas_staged 1\n";
      const char* st_bad = "bogus\n";
      size_t blanks = 123456;
      size_t st_len = strlen(st_head) + blanks + strlen(st_bad) + 1;
      char* st_long = (char*)malloc(st_len);
      expect(st_long != NULL, "long staged parse-error fixture alloc");
      if (st_long != NULL) {
        char* p = st_long;
        CfFarkasStagedCheckResult lr;
        CfFarkasStagedCheckResult lfr;
        FILE* lf;
        size_t i;
        memcpy(p, st_head, strlen(st_head));
        p += strlen(st_head);
        for (i = 0; i < blanks; ++i) *p++ = '\n';
        memcpy(p, st_bad, strlen(st_bad) + 1);
        lr = cf_check_farkas_staged_text(&cnf, st_long, strlen(st_long), NULL);
        expect(!lr.ok, "long-line staged parse error rejected");
        expect_msg(lr.message, "parse error: unknown directive at line 123459",
                   "long-line staged parse error message exact");
        expect(strlen(lr.message) < sizeof(lr.message) &&
                   lr.message[sizeof(lr.message) - 1] == '\0',
               "long-line staged message NUL-terminated within 256 bytes");
        lf = cfcert_tmpfile();
        expect(lf != NULL, "long staged file fixture tmpfile");
        if (lf != NULL) {
          expect(fwrite(st_long, 1, strlen(st_long), lf) == strlen(st_long),
                 "long staged file fixture write");
          (void)fseek(lf, 0, SEEK_SET);
          lfr = cf_check_farkas_staged_file(&cnf, lf, NULL);
          expect(!lfr.ok, "long-line staged file parse error rejected");
          expect_msg(lfr.message, "parse error: unknown directive at line 123459",
                     "long-line staged file message exact");
          expect(strlen(lfr.message) < sizeof(lfr.message) &&
                     lfr.message[sizeof(lfr.message) - 1] == '\0',
                 "long-line staged file message NUL-terminated within 256 bytes");
          fclose(lf);
        }
        free(st_long);
      }
    }

    /* D cap: one huge T2 row blows the cited-literal budget before
     * any pair enumeration (fail-closed accounting order). */
    {
      CfFarkasCertificate big;
      int32_t* lits = (int32_t*)malloc(20000 * sizeof(int32_t));
      int t;
      expect(lits != NULL, "D-cap fixture alloc");
      for (t = 0; t < 20000; ++t) lits[t] = t + 1;
      cf_farkas_certificate_init(&big);
      (void)cf_farkas_certificate_add_row(&big, CF_FARKAS_T2, lits, 20000, -1);
      r = cf_check_farkas(&cnf, &big, NULL);
      expect(!r.ok, "D-cap cert rejected");
      expect_msg(r.message, "cap_exceeded D", "D-cap message");
      cf_farkas_certificate_free(&big);
      free(lits);
    }
    /* Rows cap: R = 10^6 + 1 shallow rows (cap check precedes work). */
    {
      CfFarkasCertificate many;
      static const int32_t shared_lits[] = {1, 2};
      size_t t;
      cf_farkas_certificate_init(&many);
      many.rows = (CfFarkasRow*)calloc((size_t)CF_MAX_FARKAS_ROWS + 1, sizeof(CfFarkasRow));
      expect(many.rows != NULL, "rows-cap fixture alloc");
      if (many.rows != NULL) {
        many.n_rows = (size_t)CF_MAX_FARKAS_ROWS + 1;
        many.rows_cap = many.n_rows;
        for (t = 0; t < many.n_rows; ++t) {
          many.rows[t].templ = CF_FARKAS_T1;
          many.rows[t].literals = (int32_t*)shared_lits;
          many.rows[t].n_literals = 2;
          many.rows[t].multiplier = 1;
        }
        r = cf_check_farkas(&cnf, &many, NULL);
        expect(!r.ok, "rows-cap cert rejected");
        expect_msg(r.message, "cap_exceeded rows", "rows-cap message");
        for (t = 0; t < many.n_rows; ++t) many.rows[t].literals = NULL;
        free(many.rows);
        many.rows = NULL;
        many.n_rows = 0;
        many.rows_cap = 0;
      }
      cf_farkas_certificate_free(&many);
    }
    cf_cnf_free(&cnf);
    tc_free(&tc);
  }

  /* --- Staged v2 mini rphp(3,2) --- */
  {
    static const int32_t expected_s[] = {16, 17, 18};
    static const int32_t hole0[] = {1, 4, 7};
    static const int32_t hole1[] = {2, 5, 8};
    static const int32_t hole2[] = {3, 6, 9};
    TestClauses tc;
    CfCnf cnf;
    CfFarkasStagedDetection det;
    CfFarkasStagedCheckResult check;
    tc_init(&tc);
    expect(rphp_like(&tc, 3, 2), "rphp32 build");
    expect(tc_to_cnf(&tc, &cnf), "rphp32 to cnf");
    det = cf_detect_staged_farkas(&cnf, NULL);
    expect(det.kind == CF_FARKAS_STAGED_DETECT_REFUTED, "staged mini refutes");
    expect(strcmp(det.reason, "staged:rphp_shape") == 0, "staged mini reason");
    expect(det.pigeons == 3 && det.holes == 3 && det.slots == 2, "staged mini shape 3/3/2");
    expect(det.n_s_vars == 3 && memcmp(det.s_vars, expected_s, sizeof(expected_s)) == 0,
           "staged mini s vars");
    expect(cnf_group_equals(&det.hole_groups, 0, hole0, 3) &&
               cnf_group_equals(&det.hole_groups, 1, hole1, 3) &&
               cnf_group_equals(&det.hole_groups, 2, hole2, 3),
           "staged mini holes");
    expect(det.rows == 17 && det.nnz == 42 && det.cited == 78 && det.bits == 1 &&
               det.eff_nnz == 57 && det.work == 135 && det.margin == 1,
           "staged mini pinned R/Z/D/B/Zeff/W/margin");
    expect(cf_farkas_staged_bind_formula_id(&det.certificate, "staged-id"),
           "staged bind id");
    check = cf_check_farkas_staged(&cnf, &det.certificate, "staged-id");
    expect(check.ok && check.refuted, "staged mini checker passes");
    expect(check.rows == 17 && check.cited == 78 && check.nnz == 42 &&
               check.eff_nnz == 57 && check.bits == 1 && check.work == 135 &&
               check.margin == 1,
           "staged mini checker accounting");

    /* text round-trip; v1 parser must reject the v2 magic */
    {
      size_t tlen = 0;
      char* text = staged_cert_text(&det.certificate, &tlen);
      CfFarkasStagedCheckResult round;
      CfFarkasCertificate v1cert;
      char err[256];
      char* truncated = NULL;
      char* no_flag = NULL;
      expect(text != NULL, "staged cert text");
      round = cf_check_farkas_staged_text(&cnf, text, tlen, "staged-id");
      expect(round.ok && round.refuted, "staged text round-trip passes");
      cf_farkas_certificate_init(&v1cert);
      err[0] = '\0';
      expect(!cf_parse_farkas_certificate_text(text, tlen, &v1cert, err, sizeof(err)),
             "v1 parser rejects staged cert");
      cf_farkas_certificate_free(&v1cert);
      truncated = replaced(text, "end\n", "");
      if (truncated != NULL) {
        CfFarkasStagedCheckResult tr =
            cf_check_farkas_staged_text(&cnf, truncated, strlen(truncated), "staged-id");
        expect(!tr.ok, "staged truncated (no end) rejected");
        free(truncated);
      }
      no_flag = replaced(text, "c farkas_staged 1\n", "");
      if (no_flag != NULL) {
        CfFarkasStagedCertificate parsed2;
        char err2[256];
        cf_farkas_staged_certificate_init(&parsed2);
        err2[0] = '\0';
        expect(!cf_parse_farkas_staged_certificate_text(no_flag, strlen(no_flag), &parsed2,
                                                        err2, sizeof(err2)),
               "staged missing farkas_staged line parse-rejected");
        expect_msg(err2, "missing 'c farkas_staged 1' line", "staged flag message");
        cf_farkas_staged_certificate_free(&parsed2);
        free(no_flag);
      }
      free(text);
    }

    /* tampers */
    {
      size_t ri;
      bool found = false;
      for (ri = 0; ri < det.certificate.n_records; ++ri) {
        if (det.certificate.records[ri].kind == CF_FARKAS_STAGE_DERIVED &&
            det.certificate.records[ri].n_terms != 0) {
          det.certificate.records[ri].terms[0].mult = -1;
          found = true;
          break;
        }
      }
      expect(found, "staged derive record found");
      expect(!cf_check_farkas_staged(&cnf, &det.certificate, "staged-id").ok,
             "staged flipped derive multiplier rejected");
      det.certificate.records[ri].terms[0].mult = INT64_MIN;
      {
        CfFarkasStagedCheckResult dv =
            cf_check_farkas_staged(&cnf, &det.certificate, "staged-id");
        expect(!dv.ok, "staged INT64_MIN derive term rejected");
        expect_msg(dv.message, "derive segment: segment multiplier overflow",
                   "staged INT64_MIN derive term message");
        expect(strlen(dv.message) < sizeof(dv.message) &&
                   dv.message[sizeof(dv.message) - 1] == '\0',
               "derive segment message NUL-terminated within 256 bytes");
      }
      det.certificate.records[ri].terms[0].mult = 1;
    }
    det.certificate.refute_terms[0].mult = -1;
    expect(!cf_check_farkas_staged(&cnf, &det.certificate, "staged-id").ok,
           "staged flipped refute multiplier rejected");
    det.certificate.refute_terms[0].mult = INT64_MIN;
    {
      CfFarkasStagedCheckResult ov =
          cf_check_farkas_staged(&cnf, &det.certificate, "staged-id");
      expect(!ov.ok, "staged INT64_MIN term rejected");
      expect_msg(ov.message, "refute segment: segment multiplier overflow",
                 "staged INT64_MIN term message");
    }
    det.certificate.refute_terms[0].mult = 1;
    expect(!cf_check_farkas_staged(&cnf, &det.certificate, "wrong-id").ok,
           "staged id mismatch rejected");
    det.certificate.declared_eff_nnz += 1;
    expect(!cf_check_farkas_staged(&cnf, &det.certificate, "staged-id").ok,
           "staged Zeff bounds lie rejected");
    det.certificate.declared_eff_nnz -= 1;
    cf_cnf_free(&cnf);
    /* NOTE: det (and its certificate) deliberately outlives cnf here;
     * cnf above is freed and rebuilt per tamper case below. */
    tc_free(&tc);

    /* drop one s-link binary (-1 v 16) */
    {
      static const int32_t dropped[] = {-1, 16};
      TestClauses btc;
      CfCnf broken;
      CfFarkasStagedDetection bdet;
      tc_init(&btc);
      (void)rphp_like(&btc, 3, 2);
      expect(tc_remove_clause(&btc, dropped, 2), "found s-link to drop");
      (void)tc_to_cnf(&btc, &broken);
      expect(!cf_check_farkas_staged(&broken, &det.certificate, "staged-id").ok,
             "missing T-EQ1 binary rejected by checker");
      bdet = cf_detect_staged_farkas(&broken, NULL);
      expect(bdet.kind == CF_FARKAS_STAGED_DETECT_ABSTAIN,
             "missing s-link detector abstains");
      cf_farkas_staged_detection_free(&bdet);
      cf_cnf_free(&broken);
      tc_free(&btc);
    }
    /* drop one width-4 clause (-16 -17 -10 -12): checker rejects,
     * detector abstains, CE assignment satisfies the broken CNF. */
    {
      static const int32_t dropped[] = {-16, -17, -10, -12};
      TestClauses btc, otc;
      CfCnf broken, original;
      CfFarkasStagedDetection bdet;
      char asg[19];
      int p;
      tc_init(&btc);
      tc_init(&otc);
      (void)rphp_like(&btc, 3, 2);
      (void)rphp_like(&otc, 3, 2);
      expect(tc_remove_clause(&btc, dropped, 4), "found width-4 clause to drop");
      (void)tc_to_cnf(&btc, &broken);
      (void)tc_to_cnf(&otc, &original);
      expect(!cf_check_farkas_staged(&broken, &det.certificate, "staged-id").ok,
             "missing width-4 clause rejected by checker");
      bdet = cf_detect_staged_farkas(&broken, NULL);
      expect(bdet.kind == CF_FARKAS_STAGED_DETECT_ABSTAIN &&
                 strcmp(bdet.reason, "staged_width4_missing") == 0,
             "missing width-4 detector abstains");
      cf_farkas_staged_detection_free(&bdet);
      memset(asg, 0, sizeof(asg));
      for (p = 0; p < 3; ++p) asg[p * 3 + p + 1] = 1;
      asg[16] = 1;
      asg[17] = 1;
      asg[18] = 1;
      asg[10] = 1;
      asg[12] = 1;
      asg[15] = 1;
      expect(tc_satisfied_by(&btc, asg), "width-4-drop CE satisfies broken CNF");
      expect(!tc_satisfied_by(&otc, asg), "CE falsifies the dropped clause itself");
      cf_cnf_free(&broken);
      cf_cnf_free(&original);
      tc_free(&btc);
      tc_free(&otc);
    }
    cf_farkas_staged_detection_free(&det);

    /* K = N: layer 2 is PHP(3,3) (SAT) -> detector abstains */
    {
      TestClauses sat_tc;
      CfCnf sat_cnf;
      CfFarkasStagedDetection bdet;
      CfFarkasDetection v1det;
      tc_init(&sat_tc);
      (void)rphp_like(&sat_tc, 3, 3);
      (void)tc_to_cnf(&sat_tc, &sat_cnf);
      bdet = cf_detect_staged_farkas(&sat_cnf, NULL);
      expect(bdet.kind == CF_FARKAS_STAGED_DETECT_ABSTAIN &&
                 strcmp(bdet.reason, "staged_layer2_not_refuting") == 0,
             "staged K=N abstains");
      cf_farkas_staged_detection_free(&bdet);
      v1det = cf_detect_partition_farkas(&sat_cnf, NULL);
      expect(v1det.kind == CF_FARKAS_DETECT_ABSTAIN, "staged K=N v1 also abstains");
      cf_farkas_detection_free(&v1det);
      cf_cnf_free(&sat_cnf);
      tc_free(&sat_tc);
    }
    /* v1 detector on the staged mini still abstains */
    {
      TestClauses mtc;
      CfCnf mcnf;
      CfFarkasDetection v1det;
      tc_init(&mtc);
      (void)rphp_like(&mtc, 3, 2);
      (void)tc_to_cnf(&mtc, &mcnf);
      v1det = cf_detect_partition_farkas(&mcnf, NULL);
      expect(v1det.kind == CF_FARKAS_DETECT_ABSTAIN, "v1 detector unchanged on staged mini");
      cf_farkas_detection_free(&v1det);
      cf_cnf_free(&mcnf);
      tc_free(&mtc);
    }
  }

  /* --- Weighted subsystem mini (k=3, planted 4-clique) --- */
  {
    TestClauses tc;
    CfCnf cnf;
    CfFarkasDetection det;
    CfFarkasCheckResult check;
    tc_init(&tc);
    expect(gc_like(&tc, 5, 3, false), "gc build");
    (void)tc_to_cnf(&tc, &cnf);
    det = cf_detect_weighted_farkas(&cnf, NULL);
    expect(det.kind == CF_FARKAS_DETECT_REFUTED, "weighted mini refutes");
    expect(strcmp(det.reason, "weighted:position-transpose") == 0,
           "weighted mini reason");
    expect(det.rhs_diff == 1 && det.weighted_coordinates == 3,
           "weighted mini margin/coords");
    expect(det.rows == 7 && det.cited == 48 && det.nnz == 24 && det.bits == 1,
           "weighted mini R/D/Z/B");
    expect(det.alo_groups.nclauses == 4 && det.amo_groups.nclauses == 3,
           "weighted mini subsystem shape");
    {
      size_t first_len = 0;
      (void)cf_cnf_clause(&det.amo_groups, 0, &first_len);
      expect(first_len == 4, "weighted mini amo row width 4");
    }
    {
      /* BK completes on this small shape, so the truncation-only
       * seed fallback must NOT fire: partition still abstains and
       * the sub-core remains the weighted detector's (below). */
      CfFarkasDetection pdet = cf_detect_partition_farkas(&cnf, NULL);
      expect(pdet.kind == CF_FARKAS_DETECT_ABSTAIN, "v1 detector abstains on weighted mini");
      cf_farkas_detection_free(&pdet);
    }
    expect(cf_farkas_bind_formula_id(&det.certificate, "w-id"), "weighted bind id");
    check = cf_check_farkas(&cnf, &det.certificate, "w-id");
    expect(check.ok && check.refuted && check.margin == 1 && check.work == 72,
           "weighted mini v1 checker passes");
    det.certificate.rows[det.certificate.n_rows - 1].multiplier = 1;
    expect(!cf_check_farkas(&cnf, &det.certificate, "w-id").ok,
           "weighted flip AMO mult rejected");
    det.certificate.rows[det.certificate.n_rows - 1].multiplier = -1;
    det.certificate.rows[0].multiplier = -1;
    expect(!cf_check_farkas(&cnf, &det.certificate, "w-id").ok,
           "weighted flip ALO mult rejected");
    det.certificate.rows[0].multiplier = 1;
    det.certificate.rows[det.certificate.n_rows - 1].multiplier = -2;
    expect(!cf_check_farkas(&cnf, &det.certificate, "w-id").ok,
           "weighted scaled mult rejected");
    det.certificate.rows[det.certificate.n_rows - 1].multiplier = -1;
    {
      size_t tlen = 0;
      char* text = v1_cert_text(&det.certificate, &tlen);
      CfFarkasCheckResult round;
      expect(text != NULL, "weighted cert text");
      round = cf_check_farkas_text(&cnf, text, tlen, "w-id");
      expect(round.ok && round.refuted, "weighted text round-trip passes");
      free(text);
    }
    /* rotated positions: components-transpose alignment */
    {
      TestClauses rtc;
      CfCnf rcnf;
      CfFarkasDetection rdet;
      tc_init(&rtc);
      (void)gc_like(&rtc, 5, 3, true);
      (void)tc_to_cnf(&rtc, &rcnf);
      rdet = cf_detect_weighted_farkas(&rcnf, NULL);
      expect(rdet.kind == CF_FARKAS_DETECT_REFUTED &&
                 strcmp(rdet.reason, "weighted:graph-components-transpose") == 0,
             "weighted rotated mini refutes via components");
      expect(rdet.rows == 7 && rdet.cited == 48 && rdet.nnz == 24,
             "weighted rotated mini R/D/Z");
      expect(cf_check_farkas(&rcnf, &rdet.certificate, NULL).ok,
             "weighted rotated checker passes");
      cf_farkas_detection_free(&rdet);
      cf_cnf_free(&rcnf);
      tc_free(&rtc);
    }
    /* drop planted pair clause {-1,-4} */
    {
      static const int32_t dropped[] = {-1, -4};
      TestClauses btc;
      CfCnf broken;
      CfFarkasDetection bdet;
      tc_init(&btc);
      (void)gc_like(&btc, 5, 3, false);
      expect(tc_remove_clause(&btc, dropped, 2), "found planted pair to drop");
      (void)tc_to_cnf(&btc, &broken);
      bdet = cf_detect_weighted_farkas(&broken, NULL);
      expect(bdet.kind == CF_FARKAS_DETECT_ABSTAIN &&
                 strcmp(bdet.reason, "weighted_no_subsystem") == 0,
             "weighted broken-pair detector abstains");
      cf_farkas_detection_free(&bdet);
      expect(!cf_check_farkas(&broken, &det.certificate, "w-id").ok,
             "weighted cert rejected on broken CNF");
      cf_cnf_free(&broken);
      tc_free(&btc);
    }
    cf_farkas_detection_free(&det);
    cf_cnf_free(&cnf);
    tc_free(&tc);

    /* weighted caps */
    {
      TestClauses ctc;
      CfCnf ccnf;
      CfFarkasLimits limits;
      CfFarkasDetection cdet;
      tc_init(&ctc);
      (void)gc_like(&ctc, 5, 3, false);
      (void)tc_to_cnf(&ctc, &ccnf);
      cf_farkas_limits_init(&limits);
      limits.max_weighted_work = 10;
      cdet = cf_detect_weighted_farkas(&ccnf, &limits);
      expect(cdet.kind == CF_FARKAS_DETECT_ABSTAIN &&
                 strcmp(cdet.reason, "weighted_cap_work") == 0,
             "weighted work cap abstains");
      cf_farkas_detection_free(&cdet);
      cf_farkas_limits_init(&limits);
      limits.max_weighted_groups = 2;
      cdet = cf_detect_weighted_farkas(&ccnf, &limits);
      expect(cdet.kind == CF_FARKAS_DETECT_ABSTAIN &&
                 strcmp(cdet.reason, "weighted_cap_groups") == 0,
             "weighted groups cap abstains");
      cf_farkas_detection_free(&cdet);
      cf_cnf_free(&ccnf);
      tc_free(&ctc);
    }
    /* PHP(3,2) degenerate whole-set weighted case */
    {
      TestClauses ptc;
      CfCnf pcnf;
      CfFarkasDetection wdet;
      tc_init(&ptc);
      (void)square_free(&ptc, 3, 2, false);
      (void)tc_to_cnf(&ptc, &pcnf);
      wdet = cf_detect_weighted_farkas(&pcnf, NULL);
      expect(wdet.kind == CF_FARKAS_DETECT_REFUTED && wdet.rows == 5 &&
                 wdet.cited == 18 && wdet.nnz == 12,
             "weighted php32 refutes with v1 accounting");
      cf_farkas_detection_free(&wdet);
      cf_cnf_free(&pcnf);
      tc_free(&ptc);
    }
    /* PHP(3,3): no alignment applicable */
    {
      TestClauses ptc;
      CfCnf pcnf;
      CfFarkasDetection sdet;
      tc_init(&ptc);
      (void)square_free(&ptc, 3, 3, false);
      (void)tc_to_cnf(&ptc, &pcnf);
      sdet = cf_detect_weighted_farkas(&pcnf, NULL);
      expect(sdet.kind == CF_FARKAS_DETECT_ABSTAIN &&
                 strcmp(sdet.reason, "weighted_no_alignment") == 0,
             "weighted php33 abstains no alignment");
      cf_farkas_detection_free(&sdet);
      cf_cnf_free(&pcnf);
      tc_free(&ptc);
    }
    /* overlapping ALO literals */
    {
      static const int32_t c1[] = {1, 2, 3};
      static const int32_t c2[] = {3, 4, 5};
      TestClauses otc;
      CfCnf ocnf;
      CfFarkasDetection odet;
      tc_init(&otc);
      (void)tc_add(&otc, c1, 3);
      (void)tc_add(&otc, c2, 3);
      (void)tc_to_cnf(&otc, &ocnf);
      odet = cf_detect_weighted_farkas(&ocnf, NULL);
      expect(odet.kind == CF_FARKAS_DETECT_ABSTAIN &&
                 strcmp(odet.reason, "weighted_alo_not_literal_partition") == 0,
             "weighted overlap abstains");
      cf_farkas_detection_free(&odet);
      cf_cnf_free(&ocnf);
      tc_free(&otc);
    }
  }

  /* --- Max-clique seed sub-universe core (S1/0b) --- */
  {
    /* adv_gc-shaped synthetic: planted K7 on 7 of 30 vertices, width
     * 6. With default limits BK COMPLETES (< cap) and the historical
     * no_partition abstention is preserved (seed is truncation-only);
     * truncating BK with a clique cap of 1 engages the seed, which
     * assembles 7 T1 groups / 6 T2 colour columns. */
    TestClauses tc;
    CfCnf cnf;
    CfFarkasDetection det;
    tc_init(&tc);
    expect(adv_gc_like(&tc, 30, 6), "adv-like build");
    expect(tc_to_cnf(&tc, &cnf), "adv-like to cnf");
    det = cf_detect_partition_farkas(&cnf, NULL);
    expect(det.kind == CF_FARKAS_DETECT_ABSTAIN &&
               strcmp(det.reason, "no_partition") == 0,
           "adv-like default completed-bk abstains");
    expect(!det.bk_truncated, "adv-like default bk completed");
    cf_farkas_detection_free(&det);
    {
      CfFarkasLimits limits;
      CfFarkasDetection cdet;
      CfFarkasCheckResult check;
      cf_farkas_limits_init(&limits);
      limits.max_bk_cliques = 1;
      cdet = cf_detect_partition_farkas(&cnf, &limits);
      expect(cdet.kind == CF_FARKAS_DETECT_REFUTED, "adv-like seed refutes");
      expect(strcmp(cdet.reason, "partition:max-clique-seed") == 0,
             "adv-like seed reason");
      expect(cdet.rhs_diff == 1 && cdet.rows == 13 && cdet.cited == 294 &&
                 cdet.nnz == 84 && cdet.bits == 1,
             "adv-like seed R/D/Z/B/rhs");
      expect(cdet.alo_groups.nclauses == 7 && cdet.amo_groups.nclauses == 6,
             "adv-like seed subsystem shape");
      expect(cdet.bk_truncated, "adv-like bk cap truncated flag");
      check = cf_check_farkas(&cnf, &cdet.certificate, NULL);
      expect(check.ok && check.refuted && check.margin == 1,
             "adv-like seed checker passes");
      {
        size_t tlen = 0;
        char* text = v1_cert_text(&cdet.certificate, &tlen);
        CfFarkasCheckResult round;
        expect(text != NULL, "adv-like seed cert text");
        round = cf_check_farkas_text(&cnf, text, tlen, NULL);
        expect(round.ok && round.refuted, "adv-like seed text round-trip passes");
        free(text);
      }
      cf_farkas_detection_free(&cdet);
    }
    cf_cnf_free(&cnf);
    tc_free(&tc);

    /* Broken planted clique: drop underlying edge (0,1) on every
     * colour. BK still completes, so the original abstention is
     * preserved (the seed channel is truncation-only). */
    {
      TestClauses btc;
      CfCnf broken;
      CfFarkasDetection bdet;
      int c;
      tc_init(&btc);
      (void)adv_gc_like(&btc, 30, 6);
      for (c = 0; c < 6; ++c) {
        int32_t dropped[2];
        dropped[0] = -(c + 1);
        dropped[1] = -(6 + c + 1);
        expect(tc_remove_clause(&btc, dropped, 2), "adv-like broken edge found");
      }
      (void)tc_to_cnf(&btc, &broken);
      bdet = cf_detect_partition_farkas(&broken, NULL);
      expect(bdet.kind == CF_FARKAS_DETECT_ABSTAIN, "adv-like broken seed abstains");
      expect(strcmp(bdet.reason, "no_partition") == 0,
             "adv-like broken reason preserved");
      cf_farkas_detection_free(&bdet);
      cf_cnf_free(&broken);
      tc_free(&btc);
    }
    /* PHP(5,5) SAT counting control: BK completes with rhs 0, so
     * the detector abstains with its original reason (seed is
     * truncation-only and must not fire here). */
    {
      TestClauses ptc;
      CfCnf pcnf;
      CfFarkasDetection pdet;
      tc_init(&ptc);
      (void)square_free(&ptc, 5, 5, false);
      (void)tc_to_cnf(&ptc, &pcnf);
      pdet = cf_detect_partition_farkas(&pcnf, NULL);
      expect(pdet.kind == CF_FARKAS_DETECT_ABSTAIN, "php55 seed abstains");
      expect(strcmp(pdet.reason, "rhs_nonpositive") == 0,
             "php55 reason preserved");
      cf_farkas_detection_free(&pdet);
      cf_cnf_free(&pcnf);
      tc_free(&ptc);
    }
  }

  /* --- trivial abstentions --- */
  {
    TestClauses tc;
    CfCnf cnf;
    CfFarkasDetection det;
    tc_init(&tc);
    (void)tc_to_cnf(&tc, &cnf);
    det = cf_detect_partition_farkas(&cnf, NULL);
    expect(det.kind == CF_FARKAS_DETECT_ABSTAIN, "empty cnf abstains");
    cf_farkas_detection_free(&det);
    cf_cnf_free(&cnf);
    {
      static const int32_t single[] = {1, 2};
      (void)tc_add(&tc, single, 2);
    }
    (void)tc_to_cnf(&tc, &cnf);
    det = cf_detect_partition_farkas(&cnf, NULL);
    expect(det.kind == CF_FARKAS_DETECT_ABSTAIN, "single clause abstains");
    cf_farkas_detection_free(&det);
    cf_cnf_free(&cnf);
    tc_free(&tc);
  }

  printf("test_cfcert_farkas: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
