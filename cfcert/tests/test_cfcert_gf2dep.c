/* test_cfcert_gf2dep.c - C port of tests/test_gf2_dep_check.cpp
 * intent (prim/super inline certs, tamper rejects, trust predicate)
 * plus cap/malformed cases from tests/proof_trust_corpus.py and the
 * exact work-counter pins of the C++ gf2_dep_check oracle. */
#include "cf_gf2dep.h"
#include "cf_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks = 0;
static int g_failures = 0;

static void expect(bool condition, const char* name) {
  ++g_checks;
  if (!condition) {
    fprintf(stderr, "test_cfcert_gf2dep: FAIL %s\n", name);
    ++g_failures;
  }
}

static void expect_reason(const CfGf2DepResult* r, const char* reason, const char* name) {
  ++g_checks;
  if (strcmp(r->reason, reason) != 0) {
    fprintf(stderr, "test_cfcert_gf2dep: FAIL %s (reason [%s], want [%s])\n", name,
            r->reason, reason);
    ++g_failures;
  }
}

/* Builds a CfCnf from a flat literal array + per-clause lengths. */
static bool cnf_from_flat(const int32_t* flat, const size_t* lens, size_t n, CfCnf* out) {
  const int32_t** ptrs = NULL;
  size_t i, off = 0;
  bool ok;
  if (n != 0) {
    ptrs = (const int32_t**)malloc(n * sizeof(int32_t*));
    if (ptrs == NULL) return false;
    for (i = 0; i < n; ++i) {
      ptrs[i] = flat + off;
      off += lens[i];
    }
  }
  ok = cf_cnf_from_clauses((const int32_t* const*)ptrs, lens, n, -1, out);
  free(ptrs);
  return ok;
}

static CfCnf prim_cnf(void) {
  static const int32_t flat[] = {1, 2, -1, -2, -1, 2, 1, -2};
  static const size_t lens[] = {2, 2, 2, 2};
  CfCnf cnf;
  (void)cnf_from_flat(flat, lens, 4, &cnf);
  return cnf;
}

static CfCnf super_cnf(void) {
  static const int32_t flat[] = {1, 3, 5, 1, 3, -5, -6};
  static const size_t lens[] = {1, 1, 1, 1, 1, 1, 1};
  CfCnf cnf;
  (void)cnf_from_flat(flat, lens, 7, &cnf);
  return cnf;
}

static const char* kPrimCert =
    "GF2DEP1\n"
    "system prim\n"
    "eq 0 prim 1 2 1 2 cite 0 1\n"
    "eq 1 prim 0 2 1 2 cite 2 3\n"
    "dep 0 1\n"
    "end\n";

static const char* kSuperCert =
    "GF2DEP1\n"
    "system super\n"
    "eq 0 super 1 1 2 3 4 5 6 cite 0 1 2\n"
    "eq 1 super 0 1 2 3 4 5 6 cite 3 4 5 6\n"
    "dep 0 1\n"
    "end\n";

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

static CfGf2DepResult check_text(const CfCnf* cnf, const char* text) {
  return cf_check_gf2_dep(cnf, text, strlen(text));
}

static bool write_file(const char* path, const char* text) {
  FILE* f = cfcert_fopen(path, "wb");
  if (f == NULL) return false;
  fputs(text, f);
  return fclose(f) == 0;
}

int main(void) {
  CfCnf cnf;
  CfGf2DepResult r;
  char* bad = NULL;

  /* prim pass + exact counters (C++ oracle pins) */
  cnf = prim_cnf();
  r = check_text(&cnf, kPrimCert);
  expect(r.ok && r.refuted, "prim cert accepted and refuted");
  expect(r.dep_size == 2 && r.rank == 1, "prim dep/rank counters");
  expect(r.d_clauses == 4 && r.d_used == 8, "prim D counters");
  expect(r.w_exh == 0 && r.exh_assignments == 0, "prim charges no exhaustive work");
  expect(r.w_elim == 8 && r.combo_visits == 4, "prim elim/combo counters");
  expect(r.work == 16 && r.work == r.d_used + r.w_elim + r.w_exh, "prim W accounting");
  expect(strcmp(r.system, "prim") == 0, "prim system echo");
  expect_reason(&r, "ok", "prim reason ok");

  bad = replaced(kPrimCert, "eq 0 prim 1", "eq 0 prim 0");
  r = check_text(&cnf, bad);
  expect(!r.ok, "prim flipped rhs rejected");
  expect_reason(&r, "rhs mismatch vs forbidden parity", "prim flipped rhs reason");
  free(bad);

  bad = replaced(kPrimCert, "dep 0 1", "dep 0");
  r = check_text(&cnf, bad);
  expect(!r.ok, "prim dropped dep equation rejected");
  expect_reason(&r, "dep system is consistent (no 0=1 row)", "prim dropped dep reason");
  expect(r.dep_size == 1 && r.rank == 1 && r.w_elim == 3, "prim dropped dep counters");
  free(bad);

  bad = replaced(kPrimCert, "cite 0 1", "cite 0 2");
  r = check_text(&cnf, bad);
  expect(!r.ok, "prim wrong cited clause rejected");
  expect_reason(&r, "falsifying patterns not parity-uniform", "prim wrong cite reason");
  free(bad);

  bad = replaced(kPrimCert, "dep 0 1", "dep 0 0");
  r = check_text(&cnf, bad);
  expect(!r.ok, "prim duplicated dep id rejected");
  expect_reason(&r, "dep id out of range or duplicated", "prim dup dep reason");
  expect(r.dep_size == 0, "prim dup dep leaves dep_size 0");
  free(bad);

  bad = replaced(kPrimCert, "dep 0 1", "dep 0 5");
  r = check_text(&cnf, bad);
  expect(!r.ok, "prim dep id out of range rejected");
  free(bad);

  bad = replaced(kPrimCert, "eq 0 prim 1 2 1 2", "eq 0 prim 1 2 2 1");
  r = check_text(&cnf, bad);
  expect(!r.ok, "prim non-ascending vars rejected");
  expect_reason(&r, "prim eq vars not strictly ascending", "prim ascending reason");
  free(bad);

  r = check_text(&cnf, "GF2DEP1\nsystem prim\neq 0 prim 1 1 1 cite 0\ndep 0\nend\n");
  expect(!r.ok, "prim k<2 rejected");
  expect_reason(&r, "prim eq with k<2 needs exhaustive path (unsupported here)",
                "prim k<2 reason");

  bad = replaced(kPrimCert, "cite 0 1", "cite 0 0");
  r = check_text(&cnf, bad);
  expect(!r.ok, "prim duplicate cited clause rejected");
  expect_reason(&r, "duplicate cited clause id", "prim dup cite reason");
  free(bad);

  bad = replaced(kPrimCert, "cite 0 1", "cite 0");
  r = check_text(&cnf, bad);
  expect(!r.ok, "prim cited count mismatch rejected");
  expect_reason(&r, "prim cited count != 2^(k-1)", "prim cited count reason");
  free(bad);
  cf_cnf_free(&cnf);

  /* super pass + exact counters */
  cnf = super_cnf();
  r = check_text(&cnf, kSuperCert);
  expect(r.ok && r.refuted, "super cert accepted and refuted");
  expect(r.dep_size == 2 && r.rank == 1, "super dep/rank counters");
  expect(r.d_clauses == 7 && r.d_used == 7, "super D counters");
  expect(r.w_elim == 11 && r.combo_visits == 6, "super elim/combo counters");
  expect(r.w_exh == 232 && r.exh_assignments == 128, "super exhaustive counters");
  expect(r.work == 250 && r.work == r.d_used + r.w_elim + r.w_exh, "super W accounting");
  expect(strcmp(r.system, "super") == 0, "super system echo");

  bad = replaced(kSuperCert, "eq 0 super 1", "eq 0 super 0");
  r = check_text(&cnf, bad);
  expect(!r.ok, "super flipped rhs rejected");
  expect_reason(&r, "super equation falsified by cited clauses", "super flipped rhs reason");
  free(bad);

  {
    static const int32_t flat[] = {1, 3, 5, 1, 3, -5, -6, 7};
    static const size_t lens[] = {1, 1, 1, 1, 1, 1, 1, 1};
    CfCnf cnf7;
    (void)cnf_from_flat(flat, lens, 8, &cnf7);
    bad = replaced(kSuperCert, "cite 0 1 2", "cite 0 1 7");
    r = check_text(&cnf7, bad);
    expect(!r.ok, "super cited clause outside prims rejected");
    expect_reason(&r, "cited clause var outside super prims", "super outside prims reason");
    free(bad);
    cf_cnf_free(&cnf7);
  }

  bad = replaced(kSuperCert, "eq 0 super 1 1 2 3 4 5 6", "eq 0 super 1 1 2 1 2 3 4");
  r = check_text(&cnf, bad);
  expect(!r.ok, "super overlapping pairs rejected");
  expect_reason(&r, "super eq pairs malformed or overlapping", "super overlap reason");
  free(bad);

  bad = replaced(kSuperCert, "eq 0 super 1 1 2 3 4 5 6", "eq 0 super 1 2 1 3 4 5 6");
  r = check_text(&cnf, bad);
  expect(!r.ok, "super a>=b pair rejected");
  free(bad);
  cf_cnf_free(&cnf);

  /* garbage / malformed certs */
  cnf = prim_cnf();
  r = check_text(&cnf, "nonsense\n");
  expect(!r.ok, "garbage cert rejected");
  expect_reason(&r, "missing GF2DEP1 magic", "garbage reason");
  expect(r.system[0] == '\0' && r.equations == 0 && r.work == 0,
         "parse failure leaves system/counters empty");

  bad = replaced(kPrimCert, "end\n", "");
  r = check_text(&cnf, bad);
  expect(!r.ok, "truncated cert (no end) rejected");
  expect_reason(&r, "incomplete certificate", "truncated reason");
  free(bad);

  bad = replaced(kPrimCert, "system prim", "system super");
  r = check_text(&cnf, bad);
  expect(!r.ok, "eq kind vs system mismatch rejected");
  expect_reason(&r, "eq kind does not match system declaration", "kind mismatch reason");
  free(bad);
  cf_cnf_free(&cnf);

  /* combo-not-0=1: inconsistent system whose full dep sum is not 0=1 */
  {
    static const int32_t flat[] = {1, 2, -1, -2, -1, 2, 1, -2, 1, 3, -1, -3};
    static const size_t lens[] = {2, 2, 2, 2, 2, 2};
    CfCnf cnf6;
    const char* cert =
        "GF2DEP1\nsystem prim\n"
        "eq 0 prim 1 2 1 2 cite 0 1\n"
        "eq 1 prim 0 2 1 2 cite 2 3\n"
        "eq 2 prim 1 2 1 3 cite 4 5\n"
        "dep 0 1 2\nend\n";
    (void)cnf_from_flat(flat, lens, 6, &cnf6);
    r = check_text(&cnf6, cert);
    expect(!r.ok, "combo-not-0=1 rejected");
    expect_reason(&r, "dep combination does not sum to 0=1", "combo reason");
    expect(r.rank == 2 && r.w_elim == 14 && r.combo_visits == 6, "combo counters");
    cf_cnf_free(&cnf6);
  }

  /* caps (proof_trust_corpus mutants) */
  cnf = prim_cnf();
  r = check_text(&cnf,
                 "GF2DEP1\nsystem prim\n"
                 "eq 0 prim 1 13 1 2 3 4 5 6 7 8 9 10 11 12 13 cite 0\n"
                 "dep 0\nend\n");
  expect(!r.ok, "prims-over-cap cert rejected");
  expect_reason(&r, "prim eq header malformed or over prim cap", "prim cap reason");
  cf_cnf_free(&cnf);

  {
    /* 4097 cited clauses on a super eq: parse-time cited cap. */
    size_t cap = 64 + 16 * 5000;
    char* text = (char*)malloc(cap);
    size_t len = 0;
    int t;
    expect(text != NULL, "cap fixture alloc");
    if (text != NULL) {
      len += (size_t)snprintf(text + len, cap - len,
                              "GF2DEP1\nsystem super\neq 0 super 1 1 2 3 4 5 6 cite");
      for (t = 0; t < 4097; ++t)
        len += (size_t)snprintf(text + len, cap - len, " 0");
      len += (size_t)snprintf(text + len, cap - len, "\ndep 0\nend\n");
      cnf = super_cnf();
      r = cf_check_gf2_dep(&cnf, text, len);
      expect(!r.ok, "cited-over-cap cert rejected");
      expect_reason(&r, "cited clause cap exceeded", "cited cap reason");
      cf_cnf_free(&cnf);
      free(text);
    }
  }
  {
    /* Equation cap: 100001 sequential prim eqs. */
    size_t cap = 64 + (size_t)100001 * 40;
    char* text = (char*)malloc(cap);
    size_t len = 0;
    int t;
    expect(text != NULL, "eq-cap fixture alloc");
    if (text != NULL) {
      len += (size_t)snprintf(text + len, cap - len, "GF2DEP1\nsystem prim\n");
      for (t = 0; t <= 100000; ++t) {
        len += (size_t)snprintf(text + len, cap - len, "eq %d prim 1 2 1 2 cite 0 1\n", t);
      }
      len += (size_t)snprintf(text + len, cap - len, "dep 0\nend\n");
      cnf = prim_cnf();
      r = cf_check_gf2_dep(&cnf, text, len);
      expect(!r.ok, "equations-over-cap cert rejected");
      expect_reason(&r, "equation cap exceeded", "equations cap reason");
      cf_cnf_free(&cnf);
      free(text);
    }
  }

  /* file entry points (lenient read_dimacs_text semantics) */
  {
    const char* cnf_path = "cf_gf2dep_tmp.cnf";
    const char* cert_path = "cf_gf2dep_tmp.cert";
    expect(write_file(cnf_path, "1 2 0\n-1 -2 0\n-1 2 0\n1 -2"), "write headerless cnf");
    expect(write_file(cert_path, kPrimCert), "write prim cert file");
    r = cf_check_gf2_dep_files(cnf_path, cert_path);
    expect(r.ok && r.refuted, "headerless+unterminated cnf via files accepted");
    expect(write_file(cnf_path, "p cnf 2 4\n1 2 0\n-1 -2 0\n-1 2 0\n1 -2 0\n"),
           "rewrite cnf with header");
    r = cf_check_gf2_dep_files(cnf_path, cert_path);
    expect(r.ok, "headered cnf via files accepted");
    expect(write_file(cnf_path, ""), "write empty cnf");
    r = cf_check_gf2_dep_files(cnf_path, cert_path);
    expect(!r.ok, "empty cnf file rejected");
    expect_reason(&r, "cannot read CNF file", "empty cnf reason");
    expect(write_file(cnf_path, "1 2 0\n"), "rewrite nonempty cnf");
    r = cf_check_gf2_dep_files(cnf_path, "cf_gf2dep_missing.cert");
    expect(!r.ok, "missing cert file rejected");
    expect_reason(&r, "cannot read cert file", "missing cert reason");
    expect(write_file(cnf_path, "1 x 0\n"), "write non-integer cnf");
    r = cf_check_gf2_dep_files(cnf_path, cert_path);
    expect(!r.ok, "non-integer cnf token rejected");
    expect_reason(&r, "non-integer token in CNF", "non-integer reason");
    (void)remove(cnf_path);
    (void)remove(cert_path);
  }

  /* trust-tier predicate */
  expect(cf_gf2_backs_proof_backed_tier(true, "abc", "abc"),
         "predicate: verified + matching id backs tier");
  expect(!cf_gf2_backs_proof_backed_tier(false, "abc", "abc"),
         "predicate: unverified does not back tier");
  expect(!cf_gf2_backs_proof_backed_tier(true, "abc", "xyz"),
         "predicate: wrong id does not back tier");
  expect(!cf_gf2_backs_proof_backed_tier(true, "", ""),
         "predicate: empty id does not back tier");

  printf("test_cfcert_gf2dep: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
