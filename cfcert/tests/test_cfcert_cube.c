/* test_cfcert_cube.c - cfcert cube package tests: checker-level port
 * of tests/test_cube_lrup_flatten.cpp (ASCII 1/2/3 + binary B1/B2/B3
 * roundtrips, truncation/trailing rejection at every cut, coverage
 * holes/duplicates/depth errors, import flattening incl. cycles and
 * tampered import tables, early refutation, make_part splitting),
 * plus the chunked CfLrupLog and read_lrup_steps parser, the golden
 * packages, and a --cnf-bound package. Expectations (flattened CNF /
 * proof shapes, step counts, error substrings) mirror the C++
 * test/oracle.
 *
 * Optional argv[2]: a directory the --cnf fixture package and its
 * original CNF are written to (for manual CLI oracle runs). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cf_cube.h"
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

static unsigned char* read_all(FILE* f, size_t* out_len) {
  rewind(f);
  size_t cap = 4096;
  size_t len = 0;
  unsigned char* buf = (unsigned char*)malloc(cap);
  if (buf == NULL) return NULL;
  for (;;) {
    if (len == cap) {
      cap *= 2;
      unsigned char* next = (unsigned char*)realloc(buf, cap);
      if (next == NULL) {
        free(buf);
        return NULL;
      }
      buf = next;
    }
    size_t got = fread(buf + len, 1, cap - len, f);
    if (got == 0) break;
    len += got;
  }
  *out_len = len;
  return buf;
}

/* ---------------- builders ---------------- */

static CfCnf cnf_of(const int32_t* const* clauses, const size_t* lens, size_t n) {
  CfCnf cnf;
  if (!cf_cnf_from_clauses(clauses, lens, n, -1, &cnf)) {
    fprintf(stderr, "test builder: out of memory\n");
    exit(2);
  }
  return cnf;
}

#define LITS(...) ((int32_t[]){__VA_ARGS__})
#define LEN_OF(arr) (sizeof(arr) / sizeof((arr)[0]))

static void set_extension(CfCubePart* part, const int32_t* const* clauses,
                          const size_t* lens, size_t n) {
  cf_cnf_free(&part->extension);
  part->extension = cnf_of(clauses, lens, n);
}

static bool part_add(CfCubePart* part, const int32_t* lits, size_t n_lits,
                     const int64_t* hints, size_t n_hints) {
  CfLrupStep step;
  step.literals = lits;
  step.n_literals = n_lits;
  step.hints = hints;
  step.n_hints = n_hints;
  step.deletion = 0;
  return cf_lrup_log_add_step(&part->proof, &step);
}

static bool part_del(CfCubePart* part, int64_t reference) {
  CfLrupStep step;
  step.literals = NULL;
  step.n_literals = 0;
  step.hints = NULL;
  step.n_hints = 0;
  step.deletion = reference;
  return cf_lrup_log_add_step(&part->proof, &step);
}

static bool same_clause(const CfCnf* cnf, size_t index, const int32_t* expected, size_t n) {
  size_t len = 0;
  const int32_t* clause = cf_cnf_clause(cnf, index, &len);
  return len == n && (n == 0 || memcmp(clause, expected, n * sizeof(int32_t)) == 0);
}

static bool same_cnf(const CfCnf* a, const CfCnf* b) {
  if (a->nclauses != b->nclauses) return false;
  for (size_t i = 0; i < a->nclauses; i++) {
    size_t alen = 0;
    size_t blen = 0;
    const int32_t* ac = cf_cnf_clause(a, i, &alen);
    const int32_t* bc = cf_cnf_clause(b, i, &blen);
    if (alen != blen || (alen != 0 && memcmp(ac, bc, alen * sizeof(int32_t)) != 0))
      return false;
  }
  return true;
}

static bool same_certificate(const CfCubeCertificate* a, const CfCubeCertificate* b) {
  if (a->base_variables != b->base_variables || !same_cnf(&a->base, &b->base) ||
      !same_cnf(&a->selectors, &b->selectors) || a->n_parts != b->n_parts)
    return false;
  for (size_t i = 0; i < a->n_parts; i++) {
    const CfCubePart* pa = &a->parts[i];
    const CfCubePart* pb = &b->parts[i];
    if (pa->n_cubes != pb->n_cubes || pa->n_depths != pb->n_depths ||
        pa->n_imports != pb->n_imports || !same_cnf(&pa->extension, &pb->extension) ||
        !cf_lrup_log_equal(&pa->proof, &pb->proof))
      return false;
    for (size_t j = 0; j < pa->n_cubes; j++)
      if (pa->cubes[j] != pb->cubes[j]) return false;
    for (size_t j = 0; j < pa->n_depths; j++)
      if (pa->cube_depths[j] != pb->cube_depths[j]) return false;
    for (size_t j = 0; j < pa->n_imports; j++)
      if (pa->imports[j].addition != pb->imports[j].addition ||
          pa->imports[j].source_part != pb->imports[j].source_part ||
          pa->imports[j].source_addition != pb->imports[j].source_addition)
        return false;
  }
  return true;
}

/* Materialise a (small, test-sized) log into owned steps. */
typedef struct {
  int32_t* literals;
  size_t n_literals;
  int64_t* hints;
  size_t n_hints;
  int64_t deletion;
} OwnedStep;

static OwnedStep* collect_steps(const CfLrupLog* log, size_t* n_out) {
  CfLrupLogIter iter;
  cf_lrup_log_iter_init(&iter, log);
  OwnedStep* steps = NULL;
  size_t n = 0;
  size_t cap = 0;
  CfLrupStep step;
  while (cf_lrup_log_iter_next(&iter, &step)) {
    if (!cfcert_grow((void**)&steps, &cap, n + 1, sizeof(OwnedStep))) break;
    OwnedStep* owned = &steps[n];
    memset(owned, 0, sizeof(*owned));
    owned->deletion = step.deletion;
    owned->n_literals = step.n_literals;
    owned->n_hints = step.n_hints;
    if (step.n_literals != 0) {
      owned->literals = (int32_t*)malloc(step.n_literals * sizeof(int32_t));
      memcpy(owned->literals, step.literals, step.n_literals * sizeof(int32_t));
    }
    if (step.n_hints != 0) {
      owned->hints = (int64_t*)malloc(step.n_hints * sizeof(int64_t));
      memcpy(owned->hints, step.hints, step.n_hints * sizeof(int64_t));
    }
    n++;
  }
  cf_lrup_log_iter_free(&iter);
  *n_out = n;
  return steps;
}

static void free_steps(OwnedStep* steps, size_t n) {
  for (size_t i = 0; i < n; i++) {
    free(steps[i].literals);
    free(steps[i].hints);
  }
  free(steps);
}

static bool step_matches(const OwnedStep* step, const int32_t* lits, size_t n_lits,
                         const int64_t* hints, size_t n_hints, int64_t deletion) {
  if (step->deletion != deletion || step->n_literals != n_lits ||
      step->n_hints != n_hints)
    return false;
  if (n_lits != 0 && memcmp(step->literals, lits, n_lits * sizeof(int32_t)) != 0)
    return false;
  if (n_hints != 0 && memcmp(step->hints, hints, n_hints * sizeof(int64_t)) != 0)
    return false;
  return true;
}

/* The make_certificate of test_cube_lrup_flatten.cpp. */
static CfCubeCertificate make_certificate(void) {
  CfCubeCertificate cert;
  cf_cube_certificate_init(&cert);
  cert.base_variables = 4;
  {
    const int32_t* clauses[] = {LITS(1, 2), LITS(3, 4)};
    const size_t lens[] = {2, 2};
    cert.base = cnf_of(clauses, lens, 2);
    cert.selectors = cnf_of(clauses, lens, 2);
  }
  for (size_t cube = 0; cube < 4; cube++) {
    int first = cube % 2 == 0 ? 1 : 2;
    int second = cube < 2 ? 3 : 4;
    CfCubePart part;
    cf_cube_part_init(&part);
    if (!cf_cube_part_append_cube(&part, cube, false, 0)) exit(2);
    {
      const int32_t ext0[] = {-(int32_t)first, 5};
      const int32_t ext1[] = {-(int32_t)second, -5};
      const int32_t* clauses[] = {ext0, ext1};
      const size_t lens[] = {2, 2};
      set_extension(&part, clauses, lens, 2);
    }
    {
      const int32_t l0[] = {-(int32_t)first, 5};
      const int64_t h0[] = {3};
      const int32_t l1[] = {-(int32_t)first, -(int32_t)second};
      const int64_t h1[] = {-1, 4};
      if (!part_add(&part, l0, 2, h0, 1)) exit(2);
      if (!part_add(&part, l1, 2, h1, 2)) exit(2);
    }
    if (!part_del(&part, -1) || !part_del(&part, 3) || !part_del(&part, -2)) exit(2);
    if (!cf_cube_certificate_append_part(&cert, &part)) exit(2);
  }
  return cert;
}

static CfCubeCertificate make_mixed_depth_certificate(void) {
  CfCubeCertificate cert;
  cf_cube_certificate_init(&cert);
  cert.base_variables = 4;
  {
    const int32_t* clauses[] = {LITS(1, 2), LITS(3, 4)};
    const size_t lens[] = {2, 2};
    cert.base = cnf_of(clauses, lens, 2);
    cert.selectors = cnf_of(clauses, lens, 2);
  }
  const struct {
    size_t depth;
    size_t cube;
    int32_t ex0;
    int32_t ex1;
    size_t exn;
  } specs[] = {
      {1, 0, -1, 0, 1}, {2, 1, -2, -3, 2}, {2, 3, -2, -4, 2}, {2, 2, -1, -4, 2}};
  for (size_t i = 0; i < LEN_OF(specs); i++) {
    CfCubePart part;
    cf_cube_part_init(&part);
    if (!cf_cube_part_append_cube(&part, specs[i].cube, true, specs[i].depth)) exit(2);
    int32_t ex[2] = {specs[i].ex0, specs[i].ex1};
    {
      const int32_t* clauses[] = {ex};
      const size_t lens[] = {specs[i].exn};
      set_extension(&part, clauses, lens, 1);
    }
    const int64_t hint[] = {3};
    if (!part_add(&part, ex, specs[i].exn, hint, 1)) exit(2);
    if (!cf_cube_certificate_append_part(&cert, &part)) exit(2);
  }
  return cert;
}

static CfCubeCertificate make_shared_certificate(bool exporter_last) {
  CfCubeCertificate cert;
  cf_cube_certificate_init(&cert);
  cert.base_variables = 4;
  {
    const int32_t* clauses[] = {LITS(1, 2), LITS(4, 3), LITS(4, -3), LITS(-1, -4),
                                LITS(-2, -4)};
    const size_t lens[] = {2, 2, 2, 2, 2};
    cert.base = cnf_of(clauses, lens, 5);
  }
  {
    const int32_t* clauses[] = {LITS(1, 2)};
    const size_t lens[] = {2};
    cert.selectors = cnf_of(clauses, lens, 1);
  }
  CfCubePart exporter;
  cf_cube_part_init(&exporter);
  if (!cf_cube_part_append_cube(&exporter, 0, false, 0)) exit(2);
  {
    const int32_t l0[] = {4};
    const int64_t h0[] = {2, 3};
    const int32_t l1[] = {-1};
    const int64_t h1[] = {-1, 4};
    if (!part_add(&exporter, l0, 1, h0, 2)) exit(2);
    if (!part_add(&exporter, l1, 1, h1, 2)) exit(2);
    /* extension stays empty (finish fixes offsets on demand) */
  }
  CfCubePart importer;
  cf_cube_part_init(&importer);
  if (!cf_cube_part_append_cube(&importer, 1, false, 0)) exit(2);
  {
    const int32_t l0[] = {4};
    const int32_t l1[] = {-2};
    const int64_t h1[] = {-1, 5};
    if (!part_add(&importer, l0, 1, NULL, 0)) exit(2);
    if (!part_add(&importer, l1, 1, h1, 2)) exit(2);
    if (!part_del(&importer, -1)) exit(2);
    CfCubeImport import;
    memset(&import, 0, sizeof(import));
    import.addition = 1;
    import.source_part = exporter_last ? 1 : 0;
    import.source_addition = 1;
    if (!cf_cube_part_append_import(&importer, import)) exit(2);
  }
  if (exporter_last) {
    if (!cf_cube_certificate_append_part(&cert, &importer)) exit(2);
    if (!cf_cube_certificate_append_part(&cert, &exporter)) exit(2);
  } else {
    if (!cf_cube_certificate_append_part(&cert, &exporter)) exit(2);
    if (!cf_cube_certificate_append_part(&cert, &importer)) exit(2);
  }
  return cert;
}

static CfCubeCertificate make_early_refutation_certificate(bool corrupt_later_worker) {
  CfCubeCertificate cert;
  cf_cube_certificate_init(&cert);
  cert.base_variables = 2;
  {
    const int32_t* clauses[] = {LITS(1, 2)};
    const size_t lens[] = {2};
    cert.base = cnf_of(clauses, lens, 1);
    cert.selectors = cnf_of(clauses, lens, 1);
  }
  {
    CfCubePart first;
    cf_cube_part_init(&first);
    if (!cf_cube_part_append_cube(&first, 0, false, 0)) exit(2);
    const int32_t* clauses[] = {LITS(-1), LITS(-2)};
    const size_t lens[] = {1, 1};
    set_extension(&first, clauses, lens, 2);
    const int64_t hints[] = {2, 3, 1};
    if (!part_add(&first, NULL, 0, hints, 3)) exit(2);
    if (!cf_cube_certificate_append_part(&cert, &first)) exit(2);
  }
  {
    CfCubePart second;
    cf_cube_part_init(&second);
    if (!cf_cube_part_append_cube(&second, 1, false, 0)) exit(2);
    const int32_t* clauses[] = {LITS(-2, 4), LITS(-4)};
    const size_t lens[] = {2, 1};
    set_extension(&second, clauses, lens, 2);
    const int32_t lits[] = {-2};
    const int64_t hints[] = {2, corrupt_later_worker ? 999 : 3};
    if (!part_add(&second, lits, 1, hints, 2)) exit(2);
    if (!cf_cube_certificate_append_part(&cert, &second)) exit(2);
  }
  return cert;
}

/* ---------------- roundtrip helpers ---------------- */

static void check_binary_package(const CfCubeCertificate* cert, const unsigned char* ascii,
                                 size_t ascii_len, size_t want_covered) {
  char err[512];
  FILE* bin_file = cfcert_tmpfile();
  CHECK(bin_file != NULL, "tmpfile");
  err[0] = '\0';
  CHECK(cf_cube_write_binary(bin_file, cert, err, sizeof(err)),
        "write binary: %s", err);
  size_t bin_len = 0;
  unsigned char* binary = read_all(bin_file, &bin_len);
  CHECK(binary != NULL, "read binary");
  CHECK(bin_len < ascii_len, "binary (%zu) not smaller than ASCII (%zu)", bin_len,
        ascii_len);
  FILE* f = tmp_from_bytes(binary, bin_len);
  CfCubeCertificate from_binary;
  err[0] = '\0';
  CHECK(cf_cube_parse(f, &from_binary, err, sizeof(err)), "parse binary: %s", err);
  fclose(f);
  f = tmp_from_bytes(ascii, ascii_len);
  CfCubeCertificate from_ascii;
  err[0] = '\0';
  CHECK(cf_cube_parse(f, &from_ascii, err, sizeof(err)), "parse ascii: %s", err);
  fclose(f);
  CHECK(same_certificate(&from_binary, &from_ascii), "binary/ascii parse differently");
  CHECK(same_certificate(&from_binary, cert), "binary package did not round-trip");
  f = tmp_from_bytes(binary, bin_len);
  size_t covered = 0;
  err[0] = '\0';
  CHECK(cf_cube_check(f, &covered, err, sizeof(err)) && covered == want_covered,
        "binary package did not verify: %s", err);
  fclose(f);
  for (size_t cut = 0; cut < bin_len; cut++) {
    f = tmp_from_bytes(binary, cut);
    CfCubeCertificate truncated;
    char terr[256];
    terr[0] = '\0';
    bool rejected = !cf_cube_parse(f, &truncated, terr, sizeof(terr));
    if (rejected) cf_cube_certificate_free(&truncated);
    fclose(f);
    CHECK(rejected, "truncated binary (cut=%zu) was accepted", cut);
    if (fails > 20) break;
  }
  {
    unsigned char* grown = (unsigned char*)malloc(bin_len + 1);
    memcpy(grown, binary, bin_len);
    grown[bin_len] = (unsigned char)'x';
    f = tmp_from_bytes(grown, bin_len + 1);
    CfCubeCertificate trailing;
    bool rejected = !cf_cube_parse(f, &trailing, err, sizeof(err));
    if (rejected) cf_cube_certificate_free(&trailing);
    fclose(f);
    free(grown);
    CHECK(rejected, "binary package with trailing data was accepted");
  }
  /* Skipping per-worker pre-checks changes nothing. */
  CfFlattenedCube checked;
  CfFlattenedCube unchecked;
  err[0] = '\0';
  CHECK(cf_cube_flatten(cert, true, &checked, err, sizeof(err)), "flatten: %s", err);
  err[0] = '\0';
  CHECK(cf_cube_flatten(cert, false, &unchecked, err, sizeof(err)),
        "flatten unchecked: %s", err);
  CHECK(checked.variables == unchecked.variables &&
            same_cnf(&checked.cnf, &unchecked.cnf) &&
            checked.covered_cubes == unchecked.covered_cubes &&
            cf_lrup_log_equal(&checked.proof, &unchecked.proof),
        "skipping worker pre-checks changed the flattened proof");
  cf_flattened_cube_free(&checked);
  cf_flattened_cube_free(&unchecked);
  cf_cube_certificate_free(&from_binary);
  cf_cube_certificate_free(&from_ascii);
  free(binary);
  fclose(bin_file);
}

static bool log_source_next(void* ctx, CfLrupStep* out) {
  return cf_lrup_log_iter_next((CfLrupLogIter*)ctx, out);
}

static void require_flattened_refutes(const CfFlattenedCube* flattened) {
  CfLrupLogIter iter;
  cf_lrup_log_iter_init(&iter, &flattened->proof);
  CfLrupStepSource source;
  source.ctx = &iter;
  source.next = log_source_next;
  CfLrupResult result = cf_check_lrup_steps_source(&flattened->cnf, source, NULL, 0, NULL,
                                                    0, CF_NO_DEADLINE);
  cf_lrup_log_iter_free(&iter);
  CHECK(result.ok && result.refuted, "flattened proof did not refute: %s", result.message);
}

/* ---------------- test sections ---------------- */

static void test_lrup_log(void) {
  CfLrupLog log;
  cf_lrup_log_init(&log);
  const int32_t one[] = {1};
  const int64_t hint[] = {2, -1};
  bool ok = true;
  for (int i = 0; i < 200000; i++) ok = cf_lrup_log_add(&log, one, 1, hint, 2) && ok;
  CHECK(ok, "200k log adds");
  CHECK(cf_lrup_log_size(&log) == 200000 && cf_lrup_log_additions(&log) == 200000,
        "log size/additions");
  CHECK(cf_lrup_log_encoded_bytes(&log) < 200000 * 8, "log encoded size %zu",
        cf_lrup_log_encoded_bytes(&log));
  CHECK(cf_lrup_log_chunk_count(&log) > 1, "log chunked (%zu chunks)",
        cf_lrup_log_chunk_count(&log));
  CHECK(cf_lrup_log_add_deletion(&log, -5), "log deletion");
  CHECK(cf_lrup_log_last_is_deletion(&log), "last is deletion");
  CHECK(!cf_lrup_log_add(&log, LITS(0), 1, NULL, 0), "zero literal rejected");
  CHECK(!cf_lrup_log_add_deletion(&log, 0), "zero deletion rejected");
  size_t counted = 0;
  CfLrupLogIter iter;
  cf_lrup_log_iter_init(&iter, &log);
  CfLrupStep step;
  bool shape = true;
  while (cf_lrup_log_iter_next(&iter, &step)) {
    counted++;
    if (counted <= 200000)
      shape = shape && step.n_literals == 1 && step.literals[0] == 1 &&
              step.n_hints == 2 && step.hints[0] == 2 && step.hints[1] == -1 &&
              step.deletion == 0;
    else
      shape = shape && step.deletion == -5 && step.n_literals == 0;
  }
  CHECK(counted == 200001 && shape && !cf_lrup_log_iter_error(&iter),
        "log iteration (%zu steps)", counted);
  cf_lrup_log_iter_free(&iter);
  /* text write -> read_lrup_steps roundtrip */
  CfLrupLog small;
  cf_lrup_log_init(&small);
  CHECK(cf_lrup_log_add(&small, one, 1, (int64_t[]){2}, 1), "small add");
  CHECK(cf_lrup_log_add(&small, NULL, 0, (int64_t[]){-1, 2}, 2), "small empty add");
  CHECK(cf_lrup_log_add_deletion(&small, -2), "small deletion");
  FILE* f = cfcert_tmpfile();
  char err[256];
  err[0] = '\0';
  CHECK(cf_lrup_log_write_text(f, 2, &small, err, sizeof(err)), "log write text: %s", err);
  rewind(f);
  CfLrupLog back;
  cf_lrup_log_init(&back);
  err[0] = '\0';
  CHECK(cf_read_lrup_steps(f, 2, -1, &back, err, sizeof(err)),
        "read_lrup_steps: %s", err);
  CHECK(cf_lrup_log_equal(&small, &back), "log text roundtrip equal");
  fclose(f);
  /* exact line count leaves the next record in place */
  f = cfcert_tmpfile();
  fputs("3 0 1 2 0\n3 d 1 0\n", f);
  rewind(f);
  CfLrupLog first;
  cf_lrup_log_init(&first);
  err[0] = '\0';
  CHECK(cf_read_lrup_steps(f, 2, 1, &first, err, sizeof(err)), "read 1 line: %s", err);
  CHECK(cf_lrup_log_size(&first) == 1, "one step read");
  {
    char rest[64];
    CHECK(fgets(rest, sizeof(rest), f) != NULL && strcmp(rest, "3 d 1 0\n") == 0,
          "next record left in stream (got %s)", rest);
  }
  fclose(f);
  /* multi-reference deletion line -> one step per reference */
  f = cfcert_tmpfile();
  fputs("3 1 0 1 0\n3 d 1 3 0\n", f);
  rewind(f);
  CfLrupLog multi;
  cf_lrup_log_init(&multi);
  err[0] = '\0';
  CHECK(cf_read_lrup_steps(f, 2, -1, &multi, err, sizeof(err)), "multi del: %s", err);
  CHECK(cf_lrup_log_size(&multi) == 3, "multi deletion steps=%zu",
        cf_lrup_log_size(&multi));
  fclose(f);
  /* DEFINE fails closed; future hint fails with the C++ message */
  f = cfcert_tmpfile();
  fputs("define 9 or 1 2\n", f);
  rewind(f);
  CfLrupLog unused;
  cf_lrup_log_init(&unused);
  err[0] = '\0';
  CHECK(!cf_read_lrup_steps(f, 2, -1, &unused, err, sizeof(err)) &&
            strstr(err, "DEFINE/GAUSS steps cannot be read as LRUP steps") != NULL,
        "define rejected: %s", err);
  fclose(f);
  f = cfcert_tmpfile();
  fputs("3 1 0 999 0\n", f);
  rewind(f);
  err[0] = '\0';
  CHECK(!cf_read_lrup_steps(f, 2, -1, &unused, err, sizeof(err)) &&
            strcmp(err, "LRUP reference precedes its clause addition") == 0,
        "future hint rejected: %s", err);
  fclose(f);
  cf_lrup_log_free(&unused);
  cf_lrup_log_free(&first);
  cf_lrup_log_free(&multi);
  cf_lrup_log_free(&back);
  cf_lrup_log_free(&small);
  cf_lrup_log_clear(&log);
  CHECK(cf_lrup_log_size(&log) == 0, "log cleared");
  cf_lrup_log_free(&log);
}

static void test_goldens(void) {
  char err[512];
  char path[1200];
  golden_path(path, sizeof(path), "cubes-valid.cube-lrup");
  FILE* f = cfcert_fopen(path, "rb");
  CHECK(f != NULL, "open golden valid");
  if (f == NULL) return;
  size_t covered = 0;
  err[0] = '\0';
  CHECK(cf_cube_check(f, &covered, err, sizeof(err)) && covered == 4,
        "golden valid verifies: %s", err);
  fclose(f);
  /* golden text -> our binary -> parse -> verify */
  f = cfcert_fopen(path, "rb");
  CfCubeCertificate cert;
  err[0] = '\0';
  CHECK(cf_cube_parse(f, &cert, err, sizeof(err)), "parse golden: %s", err);
  fclose(f);
  FILE* bin_file = cfcert_tmpfile();
  err[0] = '\0';
  CHECK(cf_cube_write_binary(bin_file, &cert, err, sizeof(err)), "write golden binary");
  rewind(bin_file);
  covered = 0;
  err[0] = '\0';
  CHECK(cf_cube_check(bin_file, &covered, err, sizeof(err)) && covered == 4,
        "golden binary verifies: %s", err);
  fclose(bin_file);
  /* flattened golden proof must refute the flattened CNF */
  CfFlattenedCube flattened;
  err[0] = '\0';
  CHECK(cf_cube_flatten(&cert, true, &flattened, err, sizeof(err)),
        "flatten golden: %s", err);
  require_flattened_refutes(&flattened);
  cf_flattened_cube_free(&flattened);
  cf_cube_certificate_free(&cert);
  golden_path(path, sizeof(path), "cubes-invalid-hint.cube-lrup");
  f = cfcert_fopen(path, "rb");
  CHECK(f != NULL, "open golden invalid");
  covered = 0;
  err[0] = '\0';
  bool rejected = !cf_cube_check(f, &covered, err, sizeof(err));
  CHECK(rejected && strstr(err, "LRUP reference precedes its clause addition") != NULL,
        "golden invalid rejected: %s", err);
  fclose(f);
}

static void test_make_certificate_package(void) {
  CfCubeCertificate cert = make_certificate();
  char err[512];
  /* serializer rejects an empty certificate without writing */
  {
    CfCubeCertificate empty;
    cf_cube_certificate_init(&empty);
    FILE* f = cfcert_tmpfile();
    err[0] = '\0';
    CHECK(!cf_cube_write_text(f, &empty, err, sizeof(err)), "empty cert write rejected");
    size_t len = 0;
    unsigned char* bytes = read_all(f, &len);
    CHECK(len == 0, "empty cert wrote %zu bytes", len);
    free(bytes);
    fclose(f);
    cf_cube_certificate_free(&empty);
  }
  FILE* text_file = cfcert_tmpfile();
  err[0] = '\0';
  CHECK(cf_cube_write_text(text_file, &cert, err, sizeof(err)), "write text: %s", err);
  size_t ascii_len = 0;
  unsigned char* ascii = read_all(text_file, &ascii_len);
  CHECK(ascii_len > 20 && memcmp(ascii, "SYNSAT-CUBE-LRUP-1\n", 19) == 0,
        "format 1 header");
  {
    FILE* f = tmp_from_bytes(ascii, ascii_len);
    size_t covered = 0;
    err[0] = '\0';
    CHECK(cf_cube_check(f, &covered, err, sizeof(err)) && covered == 4,
          "text package verifies: %s", err);
    fclose(f);
  }
  check_binary_package(&cert, ascii, ascii_len, 4);

  /* flatten the parsed package and pin the C++ test's exact shapes */
  FILE* f = tmp_from_bytes(ascii, ascii_len);
  CfCubeCertificate parsed;
  err[0] = '\0';
  CHECK(cf_cube_parse(f, &parsed, err, sizeof(err)), "parse text: %s", err);
  fclose(f);
  CfFlattenedCube flattened;
  err[0] = '\0';
  CHECK(cf_cube_flatten(&parsed, true, &flattened, err, sizeof(err)),
        "flatten: %s", err);
  CHECK(flattened.covered_cubes == 4, "covered=%zu", flattened.covered_cubes);
  CHECK(flattened.variables == 8, "variables=%d (disjoint renumbering)",
        (int)flattened.variables);
  CHECK(flattened.cnf.nclauses == 10, "flattened cnf clauses=%zu",
        flattened.cnf.nclauses);
  for (size_t part = 0; part < 4; part++) {
    int first = part % 2 == 0 ? 1 : 2;
    int second = part < 2 ? 3 : 4;
    int32_t priv = (int32_t)(5 + part);
    const int32_t want0[] = {-(int32_t)first, priv};
    const int32_t want1[] = {-(int32_t)second, -priv};
    CHECK(same_clause(&flattened.cnf, 2 + 2 * part, want0, 2),
          "part %zu ext0 remap", part);
    CHECK(same_clause(&flattened.cnf, 3 + 2 * part, want1, 2),
          "part %zu ext1 remap", part);
  }
  size_t n_steps = 0;
  OwnedStep* steps = collect_steps(&flattened.proof, &n_steps);
  CHECK(cf_lrup_log_size(&flattened.proof) == 19, "flattened steps=%zu want 19",
        cf_lrup_log_size(&flattened.proof));
  for (size_t part = 0; part < 4 && part * 4 + 3 < n_steps; part++) {
    int first = part % 2 == 0 ? 1 : 2;
    int second = part < 2 ? 3 : 4;
    int32_t priv = (int32_t)(5 + part);
    const int32_t l0[] = {-(int32_t)first, priv};
    const int64_t h0[] = {(int64_t)(3 + 2 * part)};
    const int32_t l1[] = {-(int32_t)first, -(int32_t)second};
    const int64_t h1[] = {-(int64_t)(2 * part + 1), (int64_t)(4 + 2 * part)};
    CHECK(step_matches(&steps[4 * part], l0, 2, h0, 1, 0), "part %zu step0", part);
    CHECK(step_matches(&steps[4 * part + 1], l1, 2, h1, 2, 0), "part %zu step1", part);
    CHECK(step_matches(&steps[4 * part + 2], NULL, 0, NULL, 0,
                       -(int64_t)(2 * part + 1)),
          "part %zu deletion of learned", part);
    CHECK(step_matches(&steps[4 * part + 3], NULL, 0, NULL, 0,
                       (int64_t)(3 + 2 * part)),
          "part %zu deletion of private input", part);
  }
  require_flattened_refutes(&flattened);
  /* binary-serialise the collected flattened steps (absolute IDs) and
   * re-check, mirroring the C++ test's write_lrup_binary_steps leg */
  {
    CfLrupStep* flat_steps = NULL;
    if (n_steps != 0)
      flat_steps = (CfLrupStep*)malloc(n_steps * sizeof(CfLrupStep));
    for (size_t i = 0; i < n_steps; i++) {
      flat_steps[i].literals = steps[i].literals;
      flat_steps[i].n_literals = steps[i].n_literals;
      flat_steps[i].hints = steps[i].hints;
      flat_steps[i].n_hints = steps[i].n_hints;
      flat_steps[i].deletion = steps[i].deletion;
    }
    FILE* bf = cfcert_tmpfile();
    char werr[256];
    werr[0] = '\0';
    CHECK(cf_write_lrup_binary_steps(bf, (uint64_t)flattened.cnf.nclauses, flat_steps,
                                     n_steps, werr, sizeof(werr)),
          "write flattened binary: %s", werr);
    rewind(bf);
    CfLrupResult result = cf_check_lrup_binary(&flattened.cnf, bf, NULL, 0);
    CHECK(result.ok && result.refuted, "flattened binary refutes: %s", result.message);
    fclose(bf);
    free(flat_steps);
  }
  free_steps(steps, n_steps);
  cf_flattened_cube_free(&flattened);
  cf_cube_certificate_free(&parsed);

  /* corrupt first worker hint */
  {
    CfCubeCertificate bad = make_certificate();
    CfLrupLogIter iter;
    cf_lrup_log_iter_init(&iter, &bad.parts[0].proof);
    CfLrupStep step;
    OwnedStep first;
    memset(&first, 0, sizeof(first));
    CHECK(cf_lrup_log_iter_next(&iter, &step), "read first step");
    first.n_literals = step.n_literals;
    first.literals = (int32_t*)malloc(2 * sizeof(int32_t));
    memcpy(first.literals, step.literals, 2 * sizeof(int32_t));
    cf_lrup_log_iter_free(&iter);
    cf_lrup_log_clear(&bad.parts[0].proof);
    {
      const int64_t bad_hints[] = {999};
      const int32_t l1[] = {-1, -3};
      const int64_t h1[] = {-1, 4};
      CHECK(part_add(&bad.parts[0], first.literals, 2, bad_hints, 1), "bad step");
      CHECK(part_add(&bad.parts[0], l1, 2, h1, 2), "bad step2");
      CHECK(part_del(&bad.parts[0], -1), "bad del");
      CHECK(part_del(&bad.parts[0], 3), "bad del2");
      CHECK(part_del(&bad.parts[0], -2), "bad del3");
    }
    free(first.literals);
    CfFlattenedCube out;
    err[0] = '\0';
    CHECK(!cf_cube_flatten(&bad, true, &out, err, sizeof(err)),
          "flatten accepted corrupted hint");
    cf_flattened_cube_free(&out);
    cf_cube_certificate_free(&bad);
  }
  /* hint to a locally deleted clause */
  {
    CfCubeCertificate bad = make_certificate();
    const int32_t exclusion[] = {-1, -3};
    const int64_t hints[] = {-1};
    CHECK(part_add(&bad.parts[0], exclusion, 2, hints, 1), "deleted-hint step");
    CfFlattenedCube out;
    err[0] = '\0';
    CHECK(!cf_cube_flatten(&bad, true, &out, err, sizeof(err)),
          "flatten accepted hint to deleted clause");
    cf_flattened_cube_free(&out);
    cf_cube_certificate_free(&bad);
  }
  /* missing / duplicate cube */
  {
    CfCubeCertificate bad = make_certificate();
    bad.parts[3].n_cubes = 0;
    CfFlattenedCube out;
    err[0] = '\0';
    CHECK(!cf_cube_flatten(&bad, true, &out, err, sizeof(err)),
          "flatten accepted missing coverage");
    cf_flattened_cube_free(&out);
    cf_cube_certificate_free(&bad);
  }
  {
    CfCubeCertificate bad = make_certificate();
    bad.parts[3].cubes[0] = 2;
    CfFlattenedCube out;
    err[0] = '\0';
    CHECK(!cf_cube_flatten(&bad, true, &out, err, sizeof(err)),
          "flatten accepted duplicate cube");
    cf_flattened_cube_free(&out);
    cf_cube_certificate_free(&bad);
  }
  free(ascii);
  fclose(text_file);
  cf_cube_certificate_free(&cert);
}

static void test_early_refutation(void) {
  char err[512];
  CfCubeCertificate good = make_early_refutation_certificate(false);
  CfFlattenedCube flattened;
  err[0] = '\0';
  CHECK(cf_cube_flatten(&good, true, &flattened, err, sizeof(err)),
        "early refutation flatten: %s", err);
  require_flattened_refutes(&flattened);
  cf_flattened_cube_free(&flattened);
  cf_cube_certificate_free(&good);
  CfCubeCertificate bad = make_early_refutation_certificate(true);
  CfFlattenedCube out;
  err[0] = '\0';
  CHECK(!cf_cube_flatten(&bad, true, &out, err, sizeof(err)),
        "flatten skipped malformed worker after refutation");
  cf_flattened_cube_free(&out);
  cf_cube_certificate_free(&bad);
  /* deletion after the empty clause: parse ok, flatten rejects */
  {
    CfCubeCertificate cert;
    cf_cube_certificate_init(&cert);
    cert.base_variables = 1;
    {
      const int32_t* clauses[] = {LITS(1)};
      const size_t lens[] = {1};
      cert.base = cnf_of(clauses, lens, 1);
      cert.selectors = cnf_of(clauses, lens, 1);
    }
    CfCubePart part;
    cf_cube_part_init(&part);
    if (!cf_cube_part_append_cube(&part, 0, false, 0)) exit(2);
    {
      const int32_t* clauses[] = {LITS(-1)};
      const size_t lens[] = {1};
      set_extension(&part, clauses, lens, 1);
    }
    const int64_t hints[] = {1, 2};
    if (!part_add(&part, NULL, 0, hints, 2)) exit(2);
    if (!part_del(&part, 2)) exit(2);
    if (!cf_cube_certificate_append_part(&cert, &part)) exit(2);
    FILE* f = cfcert_tmpfile();
    err[0] = '\0';
    CHECK(cf_cube_write_text(f, &cert, err, sizeof(err)), "post-empty write");
    rewind(f);
    CfCubeCertificate parsed;
    err[0] = '\0';
    CHECK(cf_cube_parse(f, &parsed, err, sizeof(err)), "post-empty parse: %s", err);
    fclose(f);
    CfFlattenedCube out2;
    err[0] = '\0';
    CHECK(!cf_cube_flatten(&parsed, true, &out2, err, sizeof(err)),
          "flatten accepted deletion after empty clause: %s", err);
    cf_flattened_cube_free(&out2);
    cf_cube_certificate_free(&parsed);
    cf_cube_certificate_free(&cert);
  }
  /* singleton selector group */
  {
    CfCubeCertificate cert;
    cf_cube_certificate_init(&cert);
    cert.base_variables = 3;
    {
      const int32_t* clauses[] = {LITS(1), LITS(2, 3)};
      const size_t lens[] = {1, 2};
      cert.base = cnf_of(clauses, lens, 2);
      cert.selectors = cnf_of(clauses, lens, 2);
    }
    for (size_t cube = 0; cube < 2; cube++) {
      int second = cube == 0 ? 2 : 3;
      CfCubePart part;
      cf_cube_part_init(&part);
      if (!cf_cube_part_append_cube(&part, cube, false, 0)) exit(2);
      const int32_t e0[] = {-1, 4};
      const int32_t e1[] = {-(int32_t)second, -4};
      const int32_t* clauses[] = {e0, e1};
      const size_t lens[] = {2, 2};
      set_extension(&part, clauses, lens, 2);
      const int32_t lits[] = {-1, -(int32_t)second};
      const int64_t hints[] = {3, 4};
      if (!part_add(&part, lits, 2, hints, 2)) exit(2);
      if (!cf_cube_certificate_append_part(&cert, &part)) exit(2);
    }
    CfFlattenedCube flat;
    err[0] = '\0';
    CHECK(cf_cube_flatten(&cert, true, &flat, err, sizeof(err)),
          "singleton flatten: %s", err);
    require_flattened_refutes(&flat);
    cf_flattened_cube_free(&flat);
    cf_cube_certificate_free(&cert);
  }
}

static void test_mixed_depth(void) {
  char err[512];
  CfCubeCertificate cert = make_mixed_depth_certificate();
  FILE* tf = cfcert_tmpfile();
  err[0] = '\0';
  CHECK(cf_cube_write_text(tf, &cert, err, sizeof(err)), "mixed write: %s", err);
  size_t ascii_len = 0;
  unsigned char* ascii = read_all(tf, &ascii_len);
  CHECK(ascii_len > 19 && memcmp(ascii, "SYNSAT-CUBE-LRUP-2\n", 19) == 0,
        "mixed depth uses format 2");
  {
    FILE* f = tmp_from_bytes(ascii, ascii_len);
    size_t covered = 0;
    err[0] = '\0';
    CHECK(cf_cube_check(f, &covered, err, sizeof(err)) && covered == 4,
          "mixed verifies: %s", err);
    fclose(f);
  }
  check_binary_package(&cert, ascii, ascii_len, 4);
  {
    FILE* bf = cfcert_tmpfile();
    err[0] = '\0';
    CHECK(cf_cube_write_binary(bf, &cert, err, sizeof(err)), "mixed binary write");
    size_t bin_len = 0;
    unsigned char* binary = read_all(bf, &bin_len);
    CHECK(bin_len > 19 && memcmp(binary, "SYNSAT-CUBE-LRUP-B2\n", 20) == 0,
          "mixed depth uses B2");
    free(binary);
    fclose(bf);
  }
  CfFlattenedCube flattened;
  err[0] = '\0';
  CHECK(cf_cube_flatten(&cert, true, &flattened, err, sizeof(err)),
        "mixed flatten: %s", err);
  require_flattened_refutes(&flattened);
  /* four exclusions, then folds of prefix {2} and the root */
  CHECK(cf_lrup_log_size(&flattened.proof) == 6, "mixed fold steps=%zu want 6",
        cf_lrup_log_size(&flattened.proof));
  cf_flattened_cube_free(&flattened);
  /* uncovered sub-cube: cert without the (2,3) part */
  {
    CfCubeCertificate bad;
    cf_cube_certificate_init(&bad);
    bad.base_variables = 4;
    const int32_t* clauses[] = {LITS(1, 2), LITS(3, 4)};
    const size_t lens[] = {2, 2};
    bad.base = cnf_of(clauses, lens, 2);
    bad.selectors = cnf_of(clauses, lens, 2);
    const struct {
      size_t depth;
      size_t cube;
      int32_t ex0;
      int32_t ex1;
      size_t exn;
    } specs[] = {{1, 0, -1, 0, 1}, {2, 1, -2, -3, 2}, {2, 2, -1, -4, 2}};
    for (size_t i = 0; i < LEN_OF(specs); i++) {
      CfCubePart part;
      cf_cube_part_init(&part);
      if (!cf_cube_part_append_cube(&part, specs[i].cube, true, specs[i].depth)) exit(2);
      int32_t ex[2] = {specs[i].ex0, specs[i].ex1};
      const int32_t* ecls[] = {ex};
      const size_t elens[] = {specs[i].exn};
      set_extension(&part, ecls, elens, 1);
      const int64_t hint[] = {3};
      if (!part_add(&part, ex, specs[i].exn, hint, 1)) exit(2);
      if (!cf_cube_certificate_append_part(&bad, &part)) exit(2);
    }
    CfFlattenedCube out;
    err[0] = '\0';
    CHECK(!cf_cube_flatten(&bad, true, &out, err, sizeof(err)),
          "flatten accepted uncovered sub-cube");
    cf_flattened_cube_free(&out);
    cf_cube_certificate_free(&bad);
  }
  /* repeated cube */
  {
    CfCubeCertificate bad = make_mixed_depth_certificate();
    CfCubePart* last = &bad.parts[3];
    cf_cube_part_free(last);
    cf_cube_part_init(last);
    if (!cf_cube_part_append_cube(last, 0, true, 1)) exit(2);
    const int32_t ex[] = {-1};
    const int32_t* ecls[] = {ex};
    const size_t elens[] = {1};
    set_extension(last, ecls, elens, 1);
    const int64_t hint[] = {3};
    if (!part_add(last, ex, 1, hint, 1)) exit(2);
    CfFlattenedCube out;
    err[0] = '\0';
    CHECK(!cf_cube_flatten(&bad, true, &out, err, sizeof(err)),
          "flatten accepted repeated cube");
    cf_flattened_cube_free(&out);
    cf_cube_certificate_free(&bad);
  }
  /* too deep */
  {
    CfCubeCertificate bad = make_mixed_depth_certificate();
    bad.parts[0].cube_depths[0] = 3;
    CfFlattenedCube out;
    err[0] = '\0';
    CHECK(!cf_cube_flatten(&bad, true, &out, err, sizeof(err)),
          "flatten accepted cube deeper than groups");
    cf_flattened_cube_free(&out);
    cf_cube_certificate_free(&bad);
  }
  /* mismatched depth list */
  {
    CfCubeCertificate bad = make_mixed_depth_certificate();
    CfCubePart* first = &bad.parts[0];
    if (!cfcert_grow((void**)&first->cube_depths, &first->depths_cap, 2, sizeof(size_t)))
      exit(2);
    first->cube_depths[0] = 1;
    first->cube_depths[1] = 1;
    first->n_depths = 2;
    CfFlattenedCube out;
    err[0] = '\0';
    CHECK(!cf_cube_flatten(&bad, true, &out, err, sizeof(err)),
          "flatten accepted mismatched depth list");
    cf_flattened_cube_free(&out);
    cf_cube_certificate_free(&bad);
  }
  free(ascii);
  fclose(tf);
  cf_cube_certificate_free(&cert);
}

static bool flatten_rejected_cfg(CfCubeCertificate* cert, bool check_worker_logs) {
  CfFlattenedCube out;
  char err[512];
  err[0] = '\0';
  bool rejected = !cf_cube_flatten(cert, check_worker_logs, &out, err, sizeof(err));
  cf_flattened_cube_free(&out);
  return rejected;
}

static void test_shared(void) {
  char err[512];
  for (int t = 0; t < 2; t++) {
    bool exporter_last = t == 1;
    CfCubeCertificate cert = make_shared_certificate(exporter_last);
    for (size_t i = 0; i < cert.n_parts; i++) {
      CfLrupResult local = cf_cube_check_part(&cert, &cert.parts[i]);
      CHECK(local.ok, "part %zu local check (exporter_last=%d): %s", i, t,
            local.message);
    }
    FILE* tf = cfcert_tmpfile();
    err[0] = '\0';
    CHECK(cf_cube_write_text(tf, &cert, err, sizeof(err)), "shared write: %s", err);
    size_t ascii_len = 0;
    unsigned char* ascii = read_all(tf, &ascii_len);
    CHECK(ascii_len > 19 && memcmp(ascii, "SYNSAT-CUBE-LRUP-3\n", 19) == 0,
          "imports use format 3");
    fclose(tf);
    FILE* bf = cfcert_tmpfile();
    err[0] = '\0';
    CHECK(cf_cube_write_binary(bf, &cert, err, sizeof(err)), "shared binary write");
    size_t bin_len = 0;
    unsigned char* binary = read_all(bf, &bin_len);
    CHECK(bin_len > 19 && memcmp(binary, "SYNSAT-CUBE-LRUP-B3\n", 20) == 0,
          "imports use B3");
    fclose(bf);
    {
      FILE* f = tmp_from_bytes(ascii, ascii_len);
      CfCubeCertificate from_text;
      err[0] = '\0';
      CHECK(cf_cube_parse(f, &from_text, err, sizeof(err)), "shared ascii parse: %s",
            err);
      fclose(f);
      f = tmp_from_bytes(binary, bin_len);
      CfCubeCertificate from_binary;
      err[0] = '\0';
      CHECK(cf_cube_parse(f, &from_binary, err, sizeof(err)), "shared binary parse: %s",
            err);
      fclose(f);
      CHECK(same_certificate(&from_text, &from_binary), "shared ascii/binary differ");
      /* fmt3/B3 parsing materialises full depths, so (like the C++
       * test) compare the import tables against the source cert. */
      for (size_t pi = 0; pi < cert.n_parts; pi++) {
        CHECK(from_binary.parts[pi].n_imports == cert.parts[pi].n_imports,
              "shared import count part %zu", pi);
        for (size_t ii = 0; ii < cert.parts[pi].n_imports; ii++)
          CHECK(from_binary.parts[pi].imports[ii].addition ==
                    cert.parts[pi].imports[ii].addition &&
                from_binary.parts[pi].imports[ii].source_part ==
                    cert.parts[pi].imports[ii].source_part &&
                from_binary.parts[pi].imports[ii].source_addition ==
                    cert.parts[pi].imports[ii].source_addition,
              "shared import table round-trips");
      }
      cf_cube_certificate_free(&from_text);
      cf_cube_certificate_free(&from_binary);
    }
    {
      FILE* f = tmp_from_bytes(binary, bin_len);
      size_t covered = 0;
      err[0] = '\0';
      CHECK(cf_cube_check(f, &covered, err, sizeof(err)) && covered == 2,
            "shared binary verifies: %s", err);
      fclose(f);
    }
    CfFlattenedCube flattened;
    err[0] = '\0';
    CHECK(cf_cube_flatten(&cert, true, &flattened, err, sizeof(err)),
          "shared flatten: %s", err);
    require_flattened_refutes(&flattened);
    /* (4), (-1), (-2) and the root fold: the import and its deletion vanish */
    CHECK(cf_lrup_log_size(&flattened.proof) == 4 &&
              cf_lrup_log_additions(&flattened.proof) == 4,
          "shared flattened steps=%zu additions=%zu want 4/4",
          cf_lrup_log_size(&flattened.proof), cf_lrup_log_additions(&flattened.proof));
    cf_flattened_cube_free(&flattened);
    free(ascii);
    free(binary);
    cf_cube_certificate_free(&cert);
  }
  /* zero-cube exporter referenced by both cube parts */
  {
    CfCubeCertificate zero = make_shared_certificate(false);
    CfCubePart source;
    cf_cube_part_init(&source);
    {
      const int32_t lits[] = {4};
      const int64_t hints[] = {2, 3};
      if (!part_add(&source, lits, 1, hints, 2)) exit(2);
    }
    if (!cf_cube_certificate_append_part(&zero, &source)) exit(2);
    cf_lrup_log_clear(&zero.parts[0].proof);
    {
      const int32_t l0[] = {4};
      const int32_t l1[] = {-1};
      const int64_t h1[] = {-1, 4};
      if (!part_add(&zero.parts[0], l0, 1, NULL, 0)) exit(2);
      if (!part_add(&zero.parts[0], l1, 1, h1, 2)) exit(2);
    }
    {
      CfCubeImport import;
      memset(&import, 0, sizeof(import));
      import.addition = 1;
      import.source_part = 2;
      import.source_addition = 1;
      if (!cf_cube_part_append_import(&zero.parts[0], import)) exit(2);
    }
    zero.parts[1].imports[0].source_part = 2;
    CfFlattenedCube flat;
    err[0] = '\0';
    CHECK(cf_cube_flatten(&zero, true, &flat, err, sizeof(err)),
          "zero-cube exporter flatten: %s", err);
    require_flattened_refutes(&flat);
    cf_flattened_cube_free(&flat);
    cf_cube_certificate_free(&zero);
  }
  /* unreferenced zero-cube part */
  {
    CfCubeCertificate bad = make_shared_certificate(false);
    CfCubePart source;
    cf_cube_part_init(&source);
    const int32_t lits[] = {4};
    const int64_t hints[] = {2, 3};
    if (!part_add(&source, lits, 1, hints, 2)) exit(2);
    if (!cf_cube_certificate_append_part(&bad, &source)) exit(2);
    CHECK(flatten_rejected_cfg(&bad, true),
          "flatten accepted part with neither cubes nor importers");
    cf_cube_certificate_free(&bad);
  }
  /* cyclic imports */
  {
    CfCubeCertificate bad = make_shared_certificate(false);
    cf_lrup_log_clear(&bad.parts[0].proof);
    {
      const int32_t l0[] = {4};
      const int32_t l1[] = {-1};
      const int64_t h1[] = {-1, 4};
      if (!part_add(&bad.parts[0], l0, 1, NULL, 0)) exit(2);
      if (!part_add(&bad.parts[0], l1, 1, h1, 2)) exit(2);
      CfCubeImport import;
      memset(&import, 0, sizeof(import));
      import.addition = 1;
      import.source_part = 1;
      import.source_addition = 1;
      if (!cf_cube_part_append_import(&bad.parts[0], import)) exit(2);
    }
    CHECK(flatten_rejected_cfg(&bad, true), "flatten accepted cyclic imports");
    cf_cube_certificate_free(&bad);
  }
  /* differing import clause (no worker pre-check) */
  {
    CfCubeCertificate bad = make_shared_certificate(false);
    cf_lrup_log_clear(&bad.parts[1].proof);
    {
      const int32_t l0[] = {3};
      const int32_t l1[] = {-2};
      const int64_t h1[] = {-1, 5};
      if (!part_add(&bad.parts[1], l0, 1, NULL, 0)) exit(2);
      if (!part_add(&bad.parts[1], l1, 1, h1, 2)) exit(2);
    }
    CHECK(flatten_rejected_cfg(&bad, false),
          "flatten accepted import differing from source");
    cf_cube_certificate_free(&bad);
  }
  /* missing source addition */
  {
    CfCubeCertificate bad = make_shared_certificate(false);
    bad.parts[1].imports[0].source_addition = 7;
    CHECK(flatten_rejected_cfg(&bad, true),
          "flatten accepted import of missing addition");
    cf_cube_certificate_free(&bad);
  }
  /* self import */
  {
    CfCubeCertificate bad = make_shared_certificate(false);
    bad.parts[1].imports[0].source_part = 1;
    CHECK(flatten_rejected_cfg(&bad, true), "flatten accepted self-import");
    cf_cube_certificate_free(&bad);
  }
  /* private-variable import (no worker pre-check) */
  {
    CfCubeCertificate bad = make_shared_certificate(false);
    {
      const int32_t* clauses[] = {LITS(5, 4), LITS(-5, 4)};
      const size_t lens[] = {2, 2};
      set_extension(&bad.parts[0], clauses, lens, 2);
    }
    cf_lrup_log_clear(&bad.parts[0].proof);
    cf_lrup_log_clear(&bad.parts[1].proof);
    {
      const int32_t l0[] = {4};
      const int64_t h0[] = {6, 7};
      const int32_t l1[] = {-1};
      const int64_t h1[] = {-1, 4};
      const int32_t m0[] = {4, 5};
      const int32_t m1[] = {-2};
      const int64_t mh[] = {-1, 5};
      if (!part_add(&bad.parts[0], l0, 1, h0, 2)) exit(2);
      if (!part_add(&bad.parts[0], l1, 1, h1, 2)) exit(2);
      if (!part_add(&bad.parts[1], m0, 2, NULL, 0)) exit(2);
      if (!part_add(&bad.parts[1], m1, 1, mh, 2)) exit(2);
    }
    CHECK(flatten_rejected_cfg(&bad, false),
          "flatten accepted import over private variables");
    cf_cube_certificate_free(&bad);
  }
  /* bad import source index: binary and ASCII parses reject */
  for (int t = 0; t < 2; t++) {
    CfCubeCertificate bad = make_shared_certificate(false);
    bad.parts[1].imports[0].source_part = 99;
    FILE* f = cfcert_tmpfile();
    err[0] = '\0';
    if (t == 0)
      CHECK(cf_cube_write_binary(f, &bad, err, sizeof(err)), "write bad-import binary");
    else
      CHECK(cf_cube_write_text(f, &bad, err, sizeof(err)), "write bad-import text");
    rewind(f);
    CfCubeCertificate parsed;
    err[0] = '\0';
    bool rejected = !cf_cube_parse(f, &parsed, err, sizeof(err));
    if (rejected) cf_cube_certificate_free(&parsed);
    fclose(f);
    if (t == 0)
      CHECK(rejected && strstr(err, "invalid source part") != NULL,
            "bad import index rejected (binary): %s", err);
    else
      CHECK(rejected && strstr(err, "invalid cube part import") != NULL,
            "bad import index rejected (ascii): %s", err);
    cf_cube_certificate_free(&bad);
  }
}

static void test_make_part(void) {
  CfCubeCertificate cert = make_certificate();
  char err[256];
  {
    const int32_t* clauses[] = {LITS(1, 2), LITS(3, 4), LITS(-1, 5)};
    const size_t lens[] = {2, 2, 2};
    CfCnf cnf = cnf_of(clauses, lens, 3);
    CfCubePart split;
    const size_t cubes[] = {0};
    err[0] = '\0';
    CHECK(cf_cube_make_part(&cert.base, &cnf, cubes, 1, NULL, 0, &split, err,
                            sizeof(err)),
          "make_part: %s", err);
    CHECK(split.extension.nclauses == 1 &&
              same_clause(&split.extension, 0, LITS(-1, 5), 2),
          "make_part kept common base");
    cf_cube_part_free(&split);
    cf_cnf_free(&cnf);
  }
  {
    const int32_t* clauses[] = {LITS(1), LITS(3, 4), LITS(-1, 5)};
    const size_t lens[] = {1, 2, 2};
    CfCnf cnf = cnf_of(clauses, lens, 3);
    CfCubePart split;
    const size_t cubes[] = {0};
    err[0] = '\0';
    CHECK(!cf_cube_make_part(&cert.base, &cnf, cubes, 1, NULL, 0, &split, err,
                             sizeof(err)),
          "make_part accepted differing base");
    cf_cube_part_free(&split);
    cf_cnf_free(&cnf);
  }
  {
    const int32_t* clauses[] = {LITS(1, 2)};
    const size_t lens[] = {2};
    CfCnf cnf = cnf_of(clauses, lens, 1);
    CfCubePart split;
    const size_t cubes[] = {0};
    err[0] = '\0';
    CHECK(!cf_cube_make_part(&cert.base, &cnf, cubes, 1, NULL, 0, &split, err,
                             sizeof(err)),
          "make_part accepted short CNF");
    cf_cube_part_free(&split);
    cf_cnf_free(&cnf);
  }
  cf_cube_certificate_free(&cert);
}

/* --cnf-bound package (see file header for the construction). */
static CfCubeCertificate make_cnf_package(void) {
  CfCubeCertificate cert;
  cf_cube_certificate_init(&cert);
  cert.base_variables = 4;
  {
    const int32_t* clauses[] = {LITS(1, 2), LITS(-1, 2), LITS(1, -2), LITS(-1, -2),
                                LITS(3, 4), LITS(-3, -4)};
    const size_t lens[] = {2, 2, 2, 2, 2, 2};
    cert.base = cnf_of(clauses, lens, 6);
  }
  {
    const int32_t* clauses[] = {LITS(3, 4)};
    const size_t lens[] = {2};
    cert.selectors = cnf_of(clauses, lens, 1);
  }
  for (size_t cube = 0; cube < 2; cube++) {
    CfCubePart part;
    cf_cube_part_init(&part);
    if (!cf_cube_part_append_cube(&part, cube, false, 0)) exit(2);
    {
      const int32_t* clauses[] = {LITS(-3, -2), LITS(-4, 2)};
      const size_t lens[] = {2, 2};
      set_extension(&part, clauses, lens, 2);
    }
    if (cube == 0) {
      const int32_t l0[] = {2};
      const int64_t h0[] = {1, 2};
      const int32_t l1[] = {-3};
      const int64_t h1[] = {7, -1};
      if (!part_add(&part, l0, 1, h0, 2)) exit(2);
      if (!part_add(&part, l1, 1, h1, 2)) exit(2);
    } else {
      const int32_t l0[] = {-2};
      const int64_t h0[] = {3, 4};
      const int32_t l1[] = {-4};
      const int64_t h1[] = {8, -1};
      if (!part_add(&part, l0, 1, h0, 2)) exit(2);
      if (!part_add(&part, l1, 1, h1, 2)) exit(2);
    }
    if (!cf_cube_certificate_append_part(&cert, &part)) exit(2);
  }
  return cert;
}

static CfCnf cnf_original(void) {
  const int32_t* clauses[] = {LITS(1, 2), LITS(-1, 2), LITS(1, -2), LITS(-1, -2)};
  const size_t lens[] = {2, 2, 2, 2};
  return cnf_of(clauses, lens, 4);
}

static void test_cnf_package(const char* fixture_dir) {
  char err[512];
  CfCubeCertificate cert = make_cnf_package();
  CfCnf original = cnf_original();
  original.declared_vars = 2;
  for (int t = 0; t < 2; t++) {
    FILE* f = cfcert_tmpfile();
    err[0] = '\0';
    if (t == 0)
      CHECK(cf_cube_write_text(f, &cert, err, sizeof(err)), "cnf pkg write text: %s", err);
    else
      CHECK(cf_cube_write_binary(f, &cert, err, sizeof(err)),
            "cnf pkg write binary: %s", err);
    rewind(f);
    size_t covered = 0;
    err[0] = '\0';
    CHECK(cf_cube_check_cnf(f, &original, 2, &covered, err, sizeof(err)) &&
              covered == 2,
          "cnf package verifies (%s): %s", t == 0 ? "text" : "binary", err);
    fclose(f);
  }
  /* tampered original CNF is rejected by the binding */
  {
    const int32_t* clauses[] = {LITS(1, 2), LITS(-1, 2), LITS(1, -2), LITS(-1, 2)};
    const size_t lens[] = {2, 2, 2, 2};
    CfCnf tampered = cnf_of(clauses, lens, 4);
    FILE* f = cfcert_tmpfile();
    err[0] = '\0';
    CHECK(cf_cube_write_text(f, &cert, err, sizeof(err)), "cnf pkg rewrite");
    rewind(f);
    size_t covered = 0;
    err[0] = '\0';
    CHECK(!cf_cube_check_cnf(f, &tampered, 2, &covered, err, sizeof(err)),
          "cnf binding accepted tampered CNF: %s", err);
    fclose(f);
    cf_cnf_free(&tampered);
  }
  if (fixture_dir != NULL) {
    char path[1400];
    snprintf(path, sizeof(path), "%s/cube_cnf_package.cube-lrup", fixture_dir);
    FILE* f = cfcert_fopen(path, "wb");
    CHECK(f != NULL, "fixture package open");
    if (f != NULL) {
      err[0] = '\0';
      CHECK(cf_cube_write_text(f, &cert, err, sizeof(err)), "fixture package write");
      fclose(f);
    }
    snprintf(path, sizeof(path), "%s/cube_cnf_original.cnf", fixture_dir);
    f = cfcert_fopen(path, "wb");
    CHECK(f != NULL, "fixture cnf open");
    if (f != NULL) {
      fputs("p cnf 2 4\n1 2 0\n-1 2 0\n1 -2 0\n-1 -2 0\n", f);
      fclose(f);
    }
  }
  cf_cnf_free(&original);
  cf_cube_certificate_free(&cert);
}

int main(int argc, char** argv) {
  setvbuf(stdout, NULL, _IONBF, 0);
  if (argc > 1)
    snprintf(golden_dir, sizeof(golden_dir), "%s", argv[1]);
  else
    snprintf(golden_dir, sizeof(golden_dir), ".");
  printf("section: lrup_log\n");
  test_lrup_log();
  printf("section: goldens\n");
  test_goldens();
  printf("section: make_certificate\n");
  test_make_certificate_package();
  printf("section: early_refutation\n");
  test_early_refutation();
  printf("section: mixed_depth\n");
  test_mixed_depth();
  printf("section: shared\n");
  test_shared();
  printf("section: make_part\n");
  test_make_part();
  printf("section: cnf_package\n");
  test_cnf_package(argc > 2 ? argv[2] : NULL);
  printf("test_cfcert_cube: %d checks, %d failures\n", checks, fails);
  return fails != 0 ? 1 : 0;
}
