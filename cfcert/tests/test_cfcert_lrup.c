/* test_cfcert_lrup.c - cfcert LRUP checker tests: golden accept/reject
 * on tests/data/lrat_isa, converter byte-exactness (golden valid.lratb
 * and the C++ test_lrup_binary vector), DEFINE+GAUSS accept/reject,
 * malformed text/binary inputs, in-memory steps + writers, required
 * exclusions, and the deadline plumbing. Expectations (messages, phi
 * counters, line numbers) were cross-checked against the C++
 * lrup_check/lrup_binary oracles on identical inputs. */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cf_lrup.h"
#include "cf_lrup_binary.h"
#include "cf_util.h"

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

static char golden_dir[1024];

static void golden_path(char* out, size_t cap, const char* name) {
  snprintf(out, cap, "%s/%s", golden_dir, name);
}

static FILE* tmp_from_string(const char* text) {
  FILE* f = cfcert_tmpfile();
  if (f == NULL) return NULL;
  fputs(text, f);
  rewind(f);
  return f;
}

static FILE* tmp_from_bytes(const unsigned char* bytes, size_t n) {
  FILE* f = cfcert_tmpfile();
  if (f == NULL) return NULL;
  if (n != 0 && fwrite(bytes, 1, n, f) != n) {
    fclose(f);
    return NULL;
  }
  rewind(f);
  return f;
}

static bool read_all(FILE* f, unsigned char* buf, size_t cap, size_t* out_len) {
  rewind(f);
  size_t n = fread(buf, 1, cap, f);
  if (ferror(f)) return false;
  *out_len = n;
  return true;
}

static void test_goldens(void) {
  char cnf_path[1200];
  char path[1200];
  golden_path(cnf_path, sizeof(cnf_path), "contradictory.cnf");
  CfCnf cnf;
  CHECK(cf_cnf_load_file(cnf_path, &cnf), "load contradictory.cnf");
  if (cnf.nclauses != 2) {
    CHECK(false, "contradictory clauses=%zu want 2", cnf.nclauses);
    cf_cnf_free(&cnf);
    return;
  }
  size_t len0 = 0;
  const int32_t* c0 = cf_cnf_clause(&cnf, 0, &len0);
  CHECK(len0 == 1 && c0[0] == 1, "clause 1 is (1)");
  const int32_t* c1 = cf_cnf_clause(&cnf, 1, &len0);
  CHECK(len0 == 1 && c1[0] == -1, "clause 2 is (-1)");

  golden_path(path, sizeof(path), "valid.lrup");
  FILE* f = cfcert_fopen(path, "rb");
  CHECK(f != NULL, "open valid.lrup");
  CfLrupResult r = cf_check_lrup(&cnf, f, NULL, 0, CF_NO_DEADLINE);
  if (f) fclose(f);
  CHECK(r.ok && r.refuted, "text valid ok/refuted msg=%s", r.message);
  CHECK(r.lemmas == 1 && r.deletions == 0 && r.failed_line == 0, "text valid counts");
  CHECK(r.phi_lemmas_total == 1 && r.lemmas_kept == 1, "text valid phi lemmas");
  CHECK(r.sum_lits_total == 0 && r.sum_lits_kept == 0, "text valid phi lits");
  CHECK(r.sum_bytes_total == 2 && r.sum_bytes_kept == 2, "text valid phi bytes");
  CHECK(r.sum_work_total == 2 && r.sum_work_kept == 2, "text valid phi work");
  CHECK(r.encoded_proof_words == 5 && r.phi_undefined == 0, "text valid phi words");
  CHECK(r.phi_P == 1.0 && r.phi_S == 1.0 && r.phi_c == 1.0, "text valid phi ratios");
  CHECK(fabs(r.lambda_expansion - 0.4) < 1e-12, "text valid lambda=%f", r.lambda_expansion);
  CHECK(!r.cap_exceeded && r.message[0] == '\0', "text valid no cap/message");

  golden_path(path, sizeof(path), "valid.lratb");
  f = cfcert_fopen(path, "rb");
  CHECK(f != NULL, "open valid.lratb");
  r = cf_check_lrup_binary(&cnf, f, NULL, 0);
  if (f) fclose(f);
  CHECK(r.ok && r.refuted && r.lemmas == 1, "binary valid accepted msg=%s", r.message);
  CHECK(r.sum_work_total == 2 && r.encoded_proof_words == 5, "binary valid phi");

  const char* bad_names[2] = {"invalid-hint.lrup", "invalid-hint.lratb"};
  for (int mode = 0; mode < 2; mode++) {
    golden_path(path, sizeof(path), bad_names[mode]);
    f = cfcert_fopen(path, "rb");
    CHECK(f != NULL, "open %s", bad_names[mode]);
    r = mode == 0 ? cf_check_lrup(&cnf, f, NULL, 0, CF_NO_DEADLINE)
                  : cf_check_lrup_binary(&cnf, f, NULL, 0);
    if (f) fclose(f);
    CHECK(!r.ok && !r.refuted, "%s rejected", bad_names[mode]);
    CHECK(r.failed_line == 1 && r.lemmas == 1, "%s line/lemmas", bad_names[mode]);
    CHECK(strcmp(r.message, "hint refers to a missing clause") == 0,
          "%s message=%s", bad_names[mode], r.message);
    CHECK(isnan(r.phi_P) && isnan(r.lambda_expansion), "%s phi NaN on failure",
          bad_names[mode]);
  }
  cf_cnf_free(&cnf);
}

static void test_converter_golden(void) {
  char path[1200];
  golden_path(path, sizeof(path), "valid.lrup");
  FILE* in = cfcert_fopen(path, "rb");
  CHECK(in != NULL, "converter open valid.lrup");
  FILE* out = cfcert_tmpfile();
  CHECK(out != NULL, "converter tmp out");
  char err[256];
  err[0] = '\0';
  bool ok = in != NULL && out != NULL && cf_convert_lrup_to_binary(in, out, err, sizeof(err));
  if (in) fclose(in);
  CHECK(ok, "converter golden ok err=%s", err);
  static const unsigned char want[6] = {0x61, 0x06, 0x00, 0x02, 0x04, 0x00};
  unsigned char got[64];
  size_t got_len = 0;
  CHECK(out != NULL && read_all(out, got, sizeof(got), &got_len), "converter read back");
  CHECK(got_len == sizeof(want) && memcmp(got, want, sizeof(want)) == 0,
        "converter golden bytes len=%zu", got_len);
  if (out) fclose(out);

  /* the C++ test_lrup_binary byte-exact vector */
  const char* ascii =
      "c comment\n"
      "11 1 -2 0 5 0\n"
      "12 d 5 11 0\n"
      "13 0 11 12 0\n"
      "128 -64 0 255 0\n";
  static const unsigned char want2[] = {'a', 22, 2, 5, 0, 10, 0, 'd', 10, 22, 0,
                                        'a', 26, 0, 22, 24, 0, 'a', 128, 2, 129, 1,
                                        0, 254, 3, 0};
  FILE* tin = tmp_from_string(ascii);
  FILE* tout = cfcert_tmpfile();
  err[0] = '\0';
  ok = tin != NULL && tout != NULL && cf_convert_lrup_to_binary(tin, tout, err, sizeof(err));
  if (tin) fclose(tin);
  CHECK(ok, "converter vector ok err=%s", err);
  got_len = 0;
  CHECK(tout != NULL && read_all(tout, got, sizeof(got), &got_len), "converter vector read");
  CHECK(got_len == sizeof(want2) && memcmp(got, want2, sizeof(want2)) == 0,
        "converter vector bytes len=%zu want %zu", got_len, sizeof(want2));
  if (tout) fclose(tout);

  const char* malformed[3] = {"1 0 2\n", "1 d 2\n", "1 x 0 0\n"};
  for (int i = 0; i < 3; i++) {
    FILE* bin = tmp_from_string(malformed[i]);
    FILE* bout = cfcert_tmpfile();
    err[0] = '\0';
    bool bad_ok = bin != NULL && bout != NULL &&
                  cf_convert_lrup_to_binary(bin, bout, err, sizeof(err));
    CHECK(!bad_ok && err[0] != '\0', "converter malformed %d rejected err=%s", i, err);
    if (bin) fclose(bin);
    if (bout) fclose(bout);
  }
}

static CfCnf load_cnf_from_string(const char* text, bool* ok_out) {
  CfCnf cnf;
  FILE* f = tmp_from_string(text);
  *ok_out = f != NULL && cf_cnf_load(f, &cnf);
  if (f) fclose(f);
  if (!*ok_out) cf_cnf_init(&cnf);
  return cnf;
}

static CfLrupResult check_text_string(const CfCnf* cnf, const char* text) {
  FILE* f = tmp_from_string(text);
  CfLrupResult r;
  memset(&r, 0, sizeof(r));
  if (f != NULL) {
    r = cf_check_lrup(cnf, f, NULL, 0, CF_NO_DEADLINE);
    fclose(f);
  } else {
    CHECK(false, "tmpfile for proof text");
  }
  return r;
}

static void test_define_gauss(void) {
  bool loaded = false;
  CfCnf cnf = load_cnf_from_string("p cnf 2 3\n1 0\n-1 0\n2 0\n", &loaded);
  CHECK(loaded, "gauss cnf load");
  CfLrupResult r =
      check_text_string(&cnf, "define 3 xor 1 2\ngauss 2 1 1 3 1 1 -3 0\n");
  CHECK(r.ok && r.refuted, "define+gauss accepted msg=%s", r.message);
  CHECK(r.lemmas == 0 && r.failed_line == 0, "define+gauss counts");
  CHECK(isnan(r.phi_P), "define+gauss phi NaN (no empty record)");

  r = check_text_string(&cnf, "define 3 xor 1 9\n");
  CHECK(!r.ok && r.failed_line == 1 &&
            strcmp(r.message, "define operand is not an original CNF variable") == 0,
        "define operand reject msg=%s", r.message);
  r = check_text_string(&cnf, "define 2 xor 1 2\n");
  CHECK(!r.ok && strcmp(r.message, "define aux is not fresh") == 0,
        "define aux reject msg=%s", r.message);
  r = check_text_string(&cnf, "define 3 xor 1 2\ngauss 1 1 1 3 0\n");
  /* the gauss cnf above has both (1) and (-1), so this is vacuously
   * implied but does not cancel; use a satisfiable cnf for the
   * not-implied message below */
  CHECK(!r.ok, "define+gauss non-refuting rejected");

  /* binary mode cannot express DEFINE: the text bytes are rejected */
  {
    const char* text = "define 3 xor 1 2\n";
    FILE* f = tmp_from_string(text);
    CfLrupResult br = cf_check_lrup_binary(&cnf, f, NULL, 0);
    if (f) fclose(f);
    CHECK(!br.ok, "binary rejects define text msg=%s", br.message);
  }
  /* converter rejects DEFINE on line 1, as the C++ converter does */
  {
    FILE* tin = tmp_from_string("define 3 xor 1 2\n");
    FILE* tout = cfcert_tmpfile();
    char err[256];
    err[0] = '\0';
    bool ok = tin != NULL && tout != NULL &&
              cf_convert_lrup_to_binary(tin, tout, err, sizeof(err));
    CHECK(!ok && strcmp(err, "invalid LRUP clause ID on line 1") == 0,
          "converter define reject err=%s", err);
    if (tin) fclose(tin);
    if (tout) fclose(tout);
  }
  cf_cnf_free(&cnf);

  CfCnf sat = load_cnf_from_string("p cnf 2 2\n1 0\n2 0\n", &loaded);
  CHECK(loaded, "gauss sat cnf load");
  r = check_text_string(&sat, "define 3 xor 1 2\ngauss 1 1 1 3 0\n");
  CHECK(!r.ok && r.failed_line == 2 &&
            strcmp(r.message, "gauss equation is not implied by the relevant clauses") == 0,
        "gauss not-implied reject msg=%s", r.message);
  cf_cnf_free(&sat);
}

static void test_malformed_and_edges(void) {
  bool loaded = false;
  CfCnf cnf = load_cnf_from_string("p cnf 1 2\n1 0\n-1 0\n", &loaded);
  CHECK(loaded, "edge cnf load");
  CfLrupResult r = check_text_string(&cnf, "3 0 1 2\n");
  CHECK(!r.ok && r.failed_line == 1 &&
            strcmp(r.message, "expected a positive hint ID or 0") == 0,
        "truncated hints msg=%s", r.message);
  r = check_text_string(&cnf, "x 0 0\n");
  CHECK(!r.ok && strcmp(r.message, "invalid step ID") == 0, "bad step id msg=%s",
        r.message);
  r = check_text_string(&cnf, "");
  CHECK(r.ok && !r.refuted &&
            strcmp(r.message, "empty clause was not derived") == 0,
        "empty proof msg=%s", r.message);
  r = check_text_string(&cnf, "3 1 0 1 0\n3 d 1 0\n4 0 1 2 0\n");
  /* deletion id 3 anchored at latest (3), deletes clause 1; the empty
   * step then hints the (deleted) clause 1 first and must fail */
  CHECK(!r.ok && strcmp(r.message, "hint refers to a missing clause") == 0,
        "post-deletion hint msg=%s", r.message);
  r = check_text_string(&cnf, "3 1 0 1 0\n4 -1 0 2 0\n4 d 3 0\n5 0 1 2 0\n");
  CHECK(r.ok && r.refuted && r.lemmas == 3 && r.deletions == 1,
        "deletion proof accepted lemmas=%zu deletions=%zu msg=%s", r.lemmas, r.deletions,
        r.message);

  /* binary malformed inputs */
  static const unsigned char truncated[] = {'a', 0x80};
  FILE* f = tmp_from_bytes(truncated, sizeof(truncated));
  r = cf_check_lrup_binary(&cnf, f, NULL, 0);
  if (f) fclose(f);
  CHECK(!r.ok && strcmp(r.message, "invalid binary LRUP clause ID") == 0,
        "binary truncated msg=%s", r.message);
  static const unsigned char bad_marker[] = {'x'};
  f = tmp_from_bytes(bad_marker, sizeof(bad_marker));
  r = cf_check_lrup_binary(&cnf, f, NULL, 0);
  if (f) fclose(f);
  CHECK(!r.ok && strcmp(r.message, "invalid binary LRUP record marker") == 0,
        "binary marker msg=%s", r.message);
  static const unsigned char overlong[] = {'a', 0x86, 0x00};
  f = tmp_from_bytes(overlong, sizeof(overlong));
  r = cf_check_lrup_binary(&cnf, f, NULL, 0);
  if (f) fclose(f);
  CHECK(!r.ok, "binary overlong varint rejected msg=%s", r.message);

  /* deadline plumbing: an already-expired deadline fails closed at entry */
  {
    FILE* pf = tmp_from_string("3 0 1 2 0\n");
    CfDeadline past;
    past.deadline_ms = 1;
    past.cancel = NULL;
    CfLrupResult dr = cf_check_lrup(&cnf, pf, NULL, 0, past);
    if (pf) fclose(pf);
    CHECK(!dr.ok && dr.aborted && !dr.cancelled && dr.failed_line == 0 &&
              strcmp(dr.message, "deadline exceeded") == 0,
          "deadline entry msg=%s", dr.message);
  }
  cf_cnf_free(&cnf);

  /* cf_dimacs semantics: headerless input is rejected (documented) */
  CfCnf bare = load_cnf_from_string("1 0\n", &loaded);
  CHECK(!loaded, "headerless cnf rejected by cf_dimacs loader");
  cf_cnf_free(&bare);
}

static void test_required(void) {
  bool loaded = false;
  CfCnf cnf = load_cnf_from_string("p cnf 1 2\n1 0\n-1 0\n", &loaded);
  CHECK(loaded, "required cnf load");
  static const int32_t one[] = {1};
  static const int32_t two[] = {2};
  CfClauseRef req_one = {one, 1};
  CfClauseRef req_two = {two, 1};
  FILE* f = tmp_from_string("3 1 0 1 0\n");
  CfLrupResult r = cf_check_lrup(&cnf, f, &req_one, 1, CF_NO_DEADLINE);
  if (f) fclose(f);
  CHECK(r.ok && !r.refuted, "required present ok msg=%s", r.message);
  f = tmp_from_string("3 1 0 1 0\n");
  r = cf_check_lrup(&cnf, f, &req_two, 1, CF_NO_DEADLINE);
  if (f) fclose(f);
  CHECK(!r.ok && r.failed_line == 1 &&
            strcmp(r.message, "proof is missing a required exclusion") == 0,
        "required missing msg=%s line=%zu", r.message, r.failed_line);
  f = tmp_from_string("3 0 1 2 0\n");
  r = cf_check_lrup(&cnf, f, &req_two, 1, CF_NO_DEADLINE);
  if (f) fclose(f);
  CHECK(r.ok && r.refuted, "required covered by empty clause");
  cf_cnf_free(&cnf);
}

/* Indexed required-exclusion path (n_required > 256): duplicates are
 * collapsed per distinct key, discharge decrements only on the 1->0
 * pending transition (re-adding a discharged key is a no-op), deletion
 * steps never resurrect a discharged key, definitional additions never
 * discharge, and the finish gate still rejects a pending exclusion.
 * The n_required == 256 case pins the untouched linear path. */
static void test_required_indexed(void) {
  bool loaded = false;
  CfCnf cnf = load_cnf_from_string("p cnf 1 2\n1 0\n-1 0\n", &loaded);
  CHECK(loaded, "indexed required cnf load");
  static const int32_t one[] = {1};
  static const int32_t two[] = {2};
  static const int32_t zero[] = {0};
  CfClauseRef req[512];
  CfLrupResult r;
  FILE* f;

  /* boundary: exactly 256 duplicates stay linear; 257 take the index */
  for (size_t n = 256; n <= 257; n++) {
    for (size_t i = 0; i < n; i++) req[i].lits = one, req[i].len = 1;
    f = tmp_from_string("3 1 0 1 0\n");
    r = cf_check_lrup(&cnf, f, req, n, CF_NO_DEADLINE);
    if (f) fclose(f);
    CHECK(r.ok && !r.refuted && r.lemmas == 1,
          "dup-collapse n=%zu ok msg=%s", n, r.message);
  }

  /* duplicates collapsed: 300 copies of (1), one lemma discharges */
  for (size_t i = 0; i < 300; i++) req[i].lits = one, req[i].len = 1;
  f = tmp_from_string("3 1 0 1 0\n");
  r = cf_check_lrup(&cnf, f, req, 300, CF_NO_DEADLINE);
  if (f) fclose(f);
  CHECK(r.ok && !r.refuted, "indexed dup discharge ok msg=%s", r.message);

  /* re-adding an already-discharged key is a no-op (no underflow) */
  f = tmp_from_string("3 1 0 1 0\n4 1 0 1 0\n");
  r = cf_check_lrup(&cnf, f, req, 300, CF_NO_DEADLINE);
  if (f) fclose(f);
  CHECK(r.ok && !r.refuted && r.lemmas == 2,
        "indexed re-add discharged ok lemmas=%zu msg=%s", r.lemmas, r.message);

  /* deletion of the discharging lemma does not resurrect the key */
  f = tmp_from_string("3 1 0 1 0\n3 d 3 0\n");
  r = cf_check_lrup(&cnf, f, req, 300, CF_NO_DEADLINE);
  if (f) fclose(f);
  CHECK(r.ok && !r.refuted && r.deletions == 1,
        "indexed deletion no-resurrect ok deletions=%zu msg=%s", r.deletions, r.message);

  /* a distinct pending key still fails the finish gate (indexed) */
  req[300].lits = two;
  req[300].len = 1;
  f = tmp_from_string("3 1 0 1 0\n");
  r = cf_check_lrup(&cnf, f, req, 301, CF_NO_DEADLINE);
  if (f) fclose(f);
  CHECK(!r.ok && r.failed_line == 1 &&
            strcmp(r.message, "proof is missing a required exclusion") == 0,
        "indexed pending rejects msg=%s line=%zu", r.message, r.failed_line);

  /* empty required clause (len 0, lits NULL) sorts/searches safely */
  req[300].lits = NULL;
  req[300].len = 0;
  f = tmp_from_string("3 1 0 1 0\n");
  r = cf_check_lrup(&cnf, f, req, 301, CF_NO_DEADLINE);
  if (f) fclose(f);
  CHECK(!r.ok && strcmp(r.message, "proof is missing a required exclusion") == 0,
        "indexed empty-required pending rejects msg=%s", r.message);
  f = tmp_from_string("3 0 1 2 0\n");
  r = cf_check_lrup(&cnf, f, req, 301, CF_NO_DEADLINE);
  if (f) fclose(f);
  CHECK(r.ok && r.refuted, "indexed empty-required refuted ok msg=%s", r.message);

  /* invalid literal late in the indexed list fails closed at init */
  for (size_t i = 0; i < 300; i++) req[i].lits = one, req[i].len = 1;
  req[250].lits = zero;
  req[250].len = 1;
  f = tmp_from_string("3 1 0 1 0\n");
  r = cf_check_lrup(&cnf, f, req, 300, CF_NO_DEADLINE);
  if (f) fclose(f);
  CHECK(!r.ok && r.failed_line == 0 &&
            strcmp(r.message, "invalid required exclusion literal") == 0,
        "indexed invalid literal rejects msg=%s line=%zu", r.message, r.failed_line);
  cf_cnf_free(&cnf);

  /* sparse/large literal IDs through sort + search */
  CfCnf big = load_cnf_from_string("p cnf 2000000 2\n2000000 0\n-2000000 0\n", &loaded);
  CHECK(loaded, "indexed sparse cnf load");
  static const int32_t big_pos[] = {2000000};
  static const int32_t big_neg[] = {-2000000};
  for (size_t i = 0; i < 150; i++) req[i].lits = big_pos, req[i].len = 1;
  for (size_t i = 150; i < 300; i++) req[i].lits = big_neg, req[i].len = 1;
  f = tmp_from_string("3 2000000 0 1 0\n4 -2000000 0 2 0\n");
  r = cf_check_lrup(&big, f, req, 300, CF_NO_DEADLINE);
  if (f) fclose(f);
  CHECK(r.ok && !r.refuted && r.lemmas == 2,
        "indexed sparse ids discharged ok msg=%s", r.message);
  cf_cnf_free(&big);

  /* DEFINE gate: a definitional addition equal to a required clause
   * must not discharge it; a non-definitional one must */
  CfCnf defcnf = load_cnf_from_string("p cnf 2 3\n1 0\n-1 0\n2 0\n", &loaded);
  CHECK(loaded, "indexed define cnf load");
  static const int32_t def_clause[] = {-3, 1, 2};
  for (size_t i = 0; i < 300; i++) req[i].lits = def_clause, req[i].len = 3;
  f = tmp_from_string("define 3 xor 1 2\n");
  r = cf_check_lrup(&defcnf, f, req, 300, CF_NO_DEADLINE);
  if (f) fclose(f);
  CHECK(!r.ok && strcmp(r.message, "proof is missing a required exclusion") == 0,
        "indexed definitional does not discharge msg=%s", r.message);
  f = tmp_from_string("4 -3 1 2 0 1 0\n");
  r = cf_check_lrup(&defcnf, f, req, 300, CF_NO_DEADLINE);
  if (f) fclose(f);
  CHECK(r.ok && !r.refuted, "indexed non-definitional discharges msg=%s", r.message);
  cf_cnf_free(&defcnf);

  /* in-memory steps path: re-added discharged key over the index */
  static const int32_t clause1[] = {1};
  static const int32_t clause2[] = {-1};
  const int32_t* clauses[2] = {clause1, clause2};
  size_t lens[2] = {1, 1};
  CfCnf stepcnf;
  CHECK(cf_cnf_from_clauses(clauses, lens, 2, 1, &stepcnf), "indexed steps cnf build");
  static const int64_t hint1[] = {1};
  CfLrupStep steps[2];
  for (int s = 0; s < 2; s++) {
    steps[s].literals = clause1;
    steps[s].n_literals = 1;
    steps[s].hints = hint1;
    steps[s].n_hints = 1;
    steps[s].deletion = 0;
  }
  for (size_t i = 0; i < 300; i++) req[i].lits = one, req[i].len = 1;
  r = cf_check_lrup_steps(&stepcnf, steps, 2, req, 300, NULL, 0, CF_NO_DEADLINE);
  CHECK(r.ok && !r.refuted && r.lemmas == 2,
        "indexed steps re-add ok lemmas=%zu msg=%s", r.lemmas, r.message);
  cf_cnf_free(&stepcnf);
}

static void test_steps_and_writers(void) {
  static const int32_t clause1[] = {1};
  static const int32_t clause2[] = {-1};
  const int32_t* clauses[2] = {clause1, clause2};
  size_t lens[2] = {1, 1};
  CfCnf cnf;
  CHECK(cf_cnf_from_clauses(clauses, lens, 2, 1, &cnf), "steps cnf build");

  static const int64_t hint1[] = {1};
  static const int64_t hints12[] = {1, 2};
  CfLrupStep steps[3];
  steps[0].literals = clause1;
  steps[0].n_literals = 1;
  steps[0].hints = hint1;
  steps[0].n_hints = 1;
  steps[0].deletion = 0;
  steps[1].literals = NULL;
  steps[1].n_literals = 0;
  steps[1].hints = NULL;
  steps[1].n_hints = 0;
  steps[1].deletion = -1;
  steps[2].literals = NULL;
  steps[2].n_literals = 0;
  steps[2].hints = hints12;
  steps[2].n_hints = 2;
  steps[2].deletion = 0;

  CfLrupResult r = cf_check_lrup_steps(&cnf, steps, 3, NULL, 0, NULL, 0, CF_NO_DEADLINE);
  CHECK(r.ok && r.refuted && r.deletions == 1 && r.lemmas == 2,
        "steps checker accepted msg=%s", r.message);

  char err[256];
  err[0] = '\0';
  FILE* direct = cfcert_tmpfile();
  bool ok = direct != NULL &&
            cf_write_lrup_binary_steps(direct, 2, steps, 3, err, sizeof(err));
  CHECK(ok, "binary writer err=%s", err);
  FILE* text = cfcert_tmpfile();
  err[0] = '\0';
  ok = text != NULL && cf_write_lrup_steps(text, 2, steps, 3, err, sizeof(err));
  CHECK(ok, "text writer err=%s", err);
  FILE* converted = cfcert_tmpfile();
  if (text != NULL) {
    fflush(text);
    rewind(text);
  }
  err[0] = '\0';
  ok = text != NULL && converted != NULL && cf_convert_lrup_to_binary(text, converted, err,
                                                                     sizeof(err));
  CHECK(ok, "writer->converter err=%s", err);
  unsigned char a[256];
  unsigned char b[256];
  size_t alen = 0;
  size_t blen = 0;
  CHECK(direct != NULL && read_all(direct, a, sizeof(a), &alen), "direct read");
  CHECK(converted != NULL && read_all(converted, b, sizeof(b), &blen), "converted read");
  CHECK(alen == blen && memcmp(a, b, alen) == 0, "direct == converted binary");
  if (direct) {
    rewind(direct);
    r = cf_check_lrup_binary(&cnf, direct, NULL, 0);
    CHECK(r.ok && r.refuted && r.deletions == 1, "written binary checks msg=%s",
          r.message);
    fclose(direct);
  }
  if (text) fclose(text);
  if (converted) fclose(converted);
  cf_cnf_free(&cnf);
}

/* Bitmap membership semantics: the CNF/seen variable sets are
 * insert-only, so a clause deletion must not make a seen variable
 * fresh again; variables at/above the bitmap limit use the sparse
 * fallback; gaps inside the bitmap range read as absent. The phi
 * cases pin cone accounting when definitional IDs leave holes
 * between phi records and when proof IDs jump sparsely (both must
 * resolve to the same records as the dense/binary-search path). */
static void test_varset_membership(void) {
  bool loaded = false;
  CfCnf cnf = load_cnf_from_string("p cnf 2 3\n1 0\n-1 0\n2 0\n", &loaded);
  CHECK(loaded, "varset cnf load");

  /* lemma (3) is RUP-valid via clauses 1,2; deleting it must not
   * clear variable 3 from the seen set */
  CfLrupResult r =
      check_text_string(&cnf, "4 3 0 1 2 0\n4 d 4 0\ndefine 3 xor 1 2\n");
  CHECK(!r.ok && r.failed_line == 3 &&
            strcmp(r.message, "define aux is not fresh") == 0,
        "seen survives deletion msg=%s line=%zu", r.message, r.failed_line);
  r = check_text_string(&cnf, "4 3 0 1 2 0\ndefine 3 xor 1 2\n");
  CHECK(!r.ok && r.failed_line == 2 &&
            strcmp(r.message, "define aux is not fresh") == 0,
        "seen without deletion msg=%s line=%zu", r.message, r.failed_line);

  /* boundary (2^20 - 1 bitmap, 2^20 sparse) and large sparse vars
   * introduced by a lemma stay seen */
  static const int32_t big_vars[3] = {1048575, 1048576, 2000000};
  for (int i = 0; i < 3; i++) {
    char proof[256];
    snprintf(proof, sizeof(proof), "4 %d 0 1 2 0\ndefine %d xor 1 2\n",
             (int)big_vars[i], (int)big_vars[i]);
    r = check_text_string(&cnf, proof);
    CHECK(!r.ok && r.failed_line == 2 &&
              strcmp(r.message, "define aux is not fresh") == 0,
          "large seen var %d msg=%s line=%zu", (int)big_vars[i], r.message,
          r.failed_line);
  }

  /* phi cone across a definitional hole: phi record IDs are 4, 9, 10
   * (define consumes 5..8 without a phi record) */
  r = check_text_string(&cnf,
                        "4 1 0 1 0\ndefine 5 xor 1 2\n9 -1 0 2 0\n10 0 4 9 0\n");
  CHECK(r.ok && r.refuted && r.lemmas == 3 && r.deletions == 0,
        "phi hole proof accepted msg=%s", r.message);
  CHECK(r.phi_lemmas_total == 3 && r.lemmas_kept == 3, "phi hole lemma counts");
  CHECK(r.sum_lits_total == 2 && r.sum_lits_kept == 2, "phi hole lits");
  CHECK(r.sum_bytes_total == 11 && r.sum_bytes_kept == 11, "phi hole bytes=%llu/%llu",
        (unsigned long long)r.sum_bytes_total, (unsigned long long)r.sum_bytes_kept);
  CHECK(r.sum_work_total == 4 && r.sum_work_kept == 4, "phi hole work");
  CHECK(r.encoded_proof_words == 15 && r.phi_P == 1.0 && r.phi_S == 1.0 &&
            r.phi_c == 1.0,
        "phi hole words/ratios");
  /* same cone with sparse proof IDs (4, 100, 101): identical counters */
  r = check_text_string(&cnf, "4 1 0 1 0\n100 -1 0 2 0\n101 0 4 100 0\n");
  CHECK(r.ok && r.refuted && r.lemmas == 3, "phi sparse proof accepted msg=%s",
        r.message);
  CHECK(r.phi_lemmas_total == 3 && r.lemmas_kept == 3 && r.sum_lits_kept == 2 &&
            r.sum_bytes_kept == 11 && r.sum_work_kept == 4 &&
            r.encoded_proof_words == 15,
        "phi sparse counters kept=%zu bytes=%llu work=%llu",
        r.lemmas_kept, (unsigned long long)r.sum_bytes_kept,
        (unsigned long long)r.sum_work_kept);
  cf_cnf_free(&cnf);

  /* sparse CNF variables: operand membership, gap absence, aux in CNF */
  CfCnf big = load_cnf_from_string(
      "p cnf 2000000 4\n1 0\n-1 0\n2000000 0\n-2000000 0\n", &loaded);
  CHECK(loaded, "varset big cnf load");
  r = check_text_string(&big, "define 3 xor 2000000 1\n9 0 1 2 0\n");
  CHECK(r.ok && r.refuted, "sparse cnf operand define accepted msg=%s", r.message);
  r = check_text_string(&big, "define 3 xor 999999 1\n");
  CHECK(!r.ok && r.failed_line == 1 &&
            strcmp(r.message, "define operand is not an original CNF variable") == 0,
        "bitmap gap operand rejected msg=%s", r.message);
  r = check_text_string(&big, "define 2000000 xor 1 2000000\n");
  CHECK(!r.ok && r.failed_line == 1 &&
            strcmp(r.message, "define aux is not fresh") == 0,
        "sparse cnf aux rejected msg=%s", r.message);
  cf_cnf_free(&big);
}

int main(int argc, char** argv) {
  snprintf(golden_dir, sizeof(golden_dir), "%s",
           argc > 1 ? argv[1] : "tests/data/lrat_isa");
  test_goldens();
  test_converter_golden();
  test_define_gauss();
  test_malformed_and_edges();
  test_required();
  test_required_indexed();
  test_steps_and_writers();
  test_varset_membership();
  printf("cfcert checks=%d failures=%d\n", checks, fails);
  return fails == 0 ? 0 : 1;
}
