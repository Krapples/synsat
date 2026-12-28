/* test_cf_xor_gauss.c - Phase 9 xor-gauss detector + GF(2) +
 * Tier-C producer brute-force harness, transliterated from
 * tests/test_xor_gauss_proof.cpp (prim/super/Tier-C sections; the
 * competitive-retain and checker-internal sections are covered by
 * the cfcert suites): hand prim/super/Tier-C cases with checker
 * verification (the renamed cf_xgchk_* LRUP checker copy compiled
 * into cfull_lib, plus cf_check_gf2_dep linked the same way),
 * mutants rejected by the text checker, deadline/cap shapes,
 * derived equations + clause materialization, randomized
 * brute-force equivalence, and an allocator-failure sweep over
 * analyze. The C++ random drivers are std::mt19937; here the draws
 * come from cf_mt64 at fixed seeds - the oracle logic (not the
 * draw sequence) is transliterated, as in the other cf tests.
 *
 * The case builders also write DIMACS/proof/cert artifacts
 * (cf_xor_prim.*, cf_xor_super.*, cf_xor_tierc_*.{cnf,gf2dep} in
 * the working directory) so the Temp oracle script can verify the
 * same bytes with the standalone gf2_dep_check_cf /
 * gf2_dep_check and lrup_check_cf / lrup_check executables. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cf_binary_factor.h"
#include "cf_mt64.h"
#include "cf_solver.h"
#include "cf_xor_gauss.h"

/* Renamed LRUP checker declarations (cfull_lib compiles cf_lrup.c
 * with every export renamed cf_xgchk_*; see cfull/CMakeLists.txt). */
#define cf_cancel_flag_init cf_xgchk_cancel_flag_init
#define cf_cancel_set cf_xgchk_cancel_set
#define cf_cancel_is_set cf_xgchk_cancel_is_set
#define cf_now_ms cf_xgchk_now_ms
#define cf_deadline_from_now_ms cf_xgchk_deadline_from_now_ms
#define cf_deadline_poll cf_xgchk_deadline_poll
#define cf_lrup_clause_id cf_xgchk_lrup_clause_id
#define cf_lrup_result_init cf_xgchk_lrup_result_init
#define cf_check_lrup cf_xgchk_check_lrup
#define cf_check_lrup_binary cf_xgchk_check_lrup_binary
#define cf_check_lrup_steps cf_xgchk_check_lrup_steps
#define cf_check_lrup_steps_source cf_xgchk_check_lrup_steps_source
#include "cf_lrup.h"
#undef cf_cancel_flag_init
#undef cf_cancel_set
#undef cf_cancel_is_set
#undef cf_now_ms
#undef cf_deadline_from_now_ms
#undef cf_deadline_poll
#undef cf_lrup_clause_id
#undef cf_lrup_result_init
#undef cf_check_lrup
#undef cf_check_lrup_binary
#undef cf_check_lrup_steps
#undef cf_check_lrup_steps_source
#include "cf_gf2dep.h"
#include "cf_lrup_log.h"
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

static int32_t t_lit_var(int32_t lit) {
  if (lit == INT32_MIN) return INT32_MAX;
  return lit < 0 ? -lit : lit;
}

static int t_cmp_i32(const void* a, const void* b) {
  const int32_t x = *(const int32_t*)a;
  const int32_t y = *(const int32_t*)b;
  return (x > y) - (x < y);
}

static void t_sort_unique(CfIntVec* v) {
  size_t r, w = 0;
  if (v->len > 1) qsort(v->data, v->len, sizeof(int32_t), t_cmp_i32);
  for (r = 0; r < v->len; r++)
    if (w == 0 || v->data[r] != v->data[w - 1]) v->data[w++] = v->data[r];
  v->len = w;
}

static bool t_clause_contains(const CfIntVec* c, int32_t lit) {
  size_t i;
  for (i = 0; i < c->len; i++)
    if (c->data[i] == lit) return true;
  return false;
}

static bool t_clause_equal(const CfIntVec* a, const CfIntVec* b) {
  return a->len == b->len &&
         (a->len == 0 ||
          memcmp(a->data, b->data, a->len * sizeof(int32_t)) == 0);
}

static void pushn(CfCnfFormula* f, const int32_t* lits, size_t n) {
  CHECK(cf_cnf_formula_push(f, lits, n), "formula push");
}
static void push1(CfCnfFormula* f, int32_t a) { pushn(f, &a, 1); }

/* Exhaustive satisfiability (feature/binary test pattern). */
static bool brute_sat(const CfCnfFormula* f) {
  const int32_t vars = cf_cnf_max_variable(f);
  uint32_t assignments, assignment;
  size_t i, j;
  if (vars > 20) return false;
  assignments = vars == 0 ? 1u : (1u << (unsigned)vars);
  for (assignment = 0; assignment < assignments; assignment++) {
    bool all = true;
    for (i = 0; i < f->len; i++) {
      uint32_t posmask = 0, negmask = 0;
      const CfIntVec* c = &f->clauses[i];
      bool hit;
      for (j = 0; j < c->len; j++) {
        const int32_t lit = c->data[j];
        const uint32_t bit = 1u << (unsigned)(t_lit_var(lit) - 1);
        if (lit > 0) posmask |= bit;
        else negmask |= bit;
      }
      hit = (assignment & posmask) != 0 || (~assignment & negmask) != 0;
      if (!hit) {
        all = false;
        break;
      }
    }
    if (all) return true;
  }
  return false;
}

static bool assignment_satisfies(const CfCnfFormula* f, const int32_t* model,
                                 size_t model_len) {
  size_t i, j;
  for (i = 0; i < f->len; i++) {
    bool hit = false;
    for (j = 0; j < f->clauses[i].len; j++) {
      const int32_t lit = f->clauses[i].data[j];
      const int32_t var = t_lit_var(lit);
      bool value = false;
      size_t k;
      for (k = 0; k < model_len; k++) {
        if (t_lit_var(model[k]) == var) {
          value = model[k] > 0;
          break;
        }
      }
      if ((lit > 0 && value) || (lit < 0 && !value)) {
        hit = true;
        break;
      }
    }
    if (!hit) return false;
  }
  return true;
}

static int solve_cnf(const CfCnfFormula* f, int32_t variables,
                     CfIntVec* model_out) {
  CfSolver* s = cf_new();
  CfOptions o = cf_options_library_default();
  int status = CF_RESULT_UNKNOWN;
  size_t i;
  model_out->len = 0;
  CHECK(s != NULL, "cf_new in solve_cnf");
  if (s == NULL) return status;
  CHECK(cf_configure(s, &o) == CF_OK, "cf_configure in solve_cnf");
  if (variables > 0)
    CHECK(cf_ensure_variable(s, variables, true) == CF_OK,
          "cf_ensure_variable in solve_cnf");
  for (i = 0; i < f->len; i++) {
    int r = cf_add_clause(s, f->clauses[i].data, f->clauses[i].len);
    CHECK(r >= 0, "cf_add_clause in solve_cnf r=%d", r);
  }
  status = cf_solve(s);
  {
    size_t len = 0;
    const int32_t* m = cf_model(s, &len);
    if (m != NULL && len > 0) {
      CHECK(CfIntVec_reserve(model_out, len), "model reserve");
      memcpy(model_out->data, m, len * sizeof(int32_t));
      model_out->len = len;
    }
  }
  cf_free(s);
  return status;
}

/* Build a checker CfCnf (copied flat arrays) for formula f. */
static bool build_cf_cnf(const CfCnfFormula* f, CfCnf* out) {
  const int32_t** ptrs = NULL;
  size_t* lens = NULL;
  size_t i;
  bool ok;
  if (f->len > 0) {
    ptrs = (const int32_t**)malloc(f->len * sizeof(const int32_t*));
    lens = (size_t*)malloc(f->len * sizeof(size_t));
    if (ptrs == NULL || lens == NULL) {
      free(ptrs);
      free(lens);
      cf_cnf_init(out);
      return false;
    }
    for (i = 0; i < f->len; i++) {
      ptrs[i] = f->clauses[i].data;
      lens[i] = f->clauses[i].len;
    }
  }
  ok = cf_cnf_from_clauses(ptrs, lens, f->len, -1, out);
  free(ptrs);
  free(lens);
  return ok;
}

typedef struct {
  CfLrupLogIter iter;
} t_source_ctx;

static bool t_log_next(void* ctx, CfLrupStep* out) {
  t_source_ctx* c = (t_source_ctx*)ctx;
  return cf_lrup_log_iter_next(&c->iter, out);
}

/* Resolvent-invariant verification of a prim proof log: inputs are
 * the normalized CNF clauses (tautologies keep their ordinals but
 * are never parents in a valid emission), every step must be the
 * resolvent of its two hinted parents on the shared pivot, and
 * the last step must be the empty clause. */
static bool verify_prim_log_invariant(const CfCnfFormula* cnf,
                                      const CfLrupLog* log,
                                      const char* what) {
  CfCnfFormula db;
  CfLrupLogIter iter;
  CfLrupStep step;
  bool ok = true;
  size_t i, steps = 0;
  cf_cnf_formula_init(&db);
  for (i = 0; i < cnf->len; i++) {
    CfIntVec c;
    memset(&c, 0, sizeof(c));
    if (c.len != cnf->clauses[i].len) {
      CHECK(CfIntVec_reserve(&c, cnf->clauses[i].len), "%s: db reserve", what);
      if (cnf->clauses[i].len > 0)
        memcpy(c.data, cnf->clauses[i].data,
               cnf->clauses[i].len * sizeof(int32_t));
      c.len = cnf->clauses[i].len;
    }
    t_sort_unique(&c);
    CHECK(cf_cnf_formula_push(&db, c.data, c.len), "%s: db push", what);
    CfIntVec_free(&c);
  }
  cf_lrup_log_iter_init(&iter, log);
  while (ok && cf_lrup_log_iter_next(&iter, &step)) {
    CfIntVec lemma, resolvent;
    const CfIntVec *pa, *pb;
    int32_t pivot = 0;
    size_t j;
    steps++;
    CHECK(step.deletion == 0, "%s: prim log has no deletions", what);
    CHECK(step.n_hints == 2, "%s: prim step has 2 hints (%zu)", what,
          step.n_hints);
    if (step.n_hints != 2) {
      ok = false;
      break;
    }
    {
      const int64_t refs[2] = {step.hints[0], step.hints[1]};
      const CfIntVec* parents[2];
      int t;
      for (t = 0; t < 2; t++) {
        const int64_t ref = refs[t];
        size_t at;
        if (ref > 0) {
          at = (size_t)(ref - 1);
        } else if (ref < 0) {
          at = cnf->len + (size_t)(-ref - 1);
        } else {
          at = (size_t)-1;
        }
        CHECK(at < db.len, "%s: hint %lld in range", what, (long long)ref);
        if (at >= db.len) {
          ok = false;
          parents[t] = NULL;
          continue;
        }
        parents[t] = &db.clauses[at];
      }
      if (!ok || parents[0] == NULL || parents[1] == NULL) break;
      pa = parents[0];
      pb = parents[1];
    }
    for (j = 0; j < pa->len; j++) {
      if (pa->data[j] > 0 && t_clause_contains(pb, -pa->data[j])) {
        pivot = pa->data[j];
        break;
      }
    }
    CHECK(pivot != 0, "%s: parents share an opposite pivot", what);
    if (pivot == 0) {
      ok = false;
      break;
    }
    memset(&lemma, 0, sizeof(lemma));
    memset(&resolvent, 0, sizeof(resolvent));
    CHECK(step.n_literals == 0 || CfIntVec_reserve(&lemma, step.n_literals),
          "%s: lemma reserve", what);
    if (step.n_literals > 0)
      memcpy(lemma.data, step.literals, step.n_literals * sizeof(int32_t));
    lemma.len = step.n_literals;
    t_sort_unique(&lemma);
    {
      size_t x = 0, y = 0;
      while (x < pa->len || y < pb->len) {
        int32_t lit;
        if (y >= pb->len || (x < pa->len && pa->data[x] < pb->data[y]))
          lit = pa->data[x++];
        else if (x >= pa->len || pb->data[y] < pa->data[x])
          lit = pb->data[y++];
        else {
          lit = pa->data[x];
          x++;
          y++;
        }
        if (lit == pivot || lit == -pivot) continue;
        if (resolvent.len > 0 && resolvent.data[resolvent.len - 1] == lit)
          continue;
        CHECK(CfIntVec_push(&resolvent, lit), "%s: resolvent push", what);
      }
    }
    if (!t_clause_equal(&lemma, &resolvent)) {
      CHECK(false, "%s: step %zu lemma != resolvent of parents", what, steps);
      ok = false;
    }
    CHECK(cf_cnf_formula_push(&db, lemma.data, lemma.len),
          "%s: db append", what);
    if (step.n_literals == 0)
      CHECK(steps == cf_lrup_log_size(log), "%s: empty clause is last", what);
    CfIntVec_free(&lemma);
    CfIntVec_free(&resolvent);
  }
  CHECK(!iter.error, "%s: log iteration clean", what);
  CHECK(steps > 0, "%s: log nonempty", what);
  cf_lrup_log_iter_free(&iter);
  cf_cnf_formula_free(&db);
  return ok;
}

static void expect_checked_prim(const CfCnfFormula* cnf,
                                const CfXorGaussPrimProofResult* built,
                                const char* what) {
  CfCnf checker_cnf;
  CHECK(built->proof_available, "%s: proof available (%s)", what,
        built->failure);
  if (!built->proof_available) return;
  CHECK(build_cf_cnf(cnf, &checker_cnf), "%s: build checker cnf", what);
  {
    t_source_ctx ctx;
    CfLrupStepSource source;
    CfLrupResult check;
    cf_xgchk_lrup_result_init(&check);
    cf_lrup_log_iter_init(&ctx.iter, (const CfLrupLog*)built->proof_log);
    source.ctx = &ctx;
    source.next = t_log_next;
    check = cf_xgchk_check_lrup_steps_source(&checker_cnf, source, NULL, 0,
                                             NULL, 0, CF_NO_DEADLINE);
    cf_lrup_log_iter_free(&ctx.iter);
    CHECK(check.ok && check.refuted, "%s: lrup steps ok/refuted (%s)", what,
          check.message);
    CHECK(check.lemmas == built->resolvents, "%s: lemma count matches", what);
  }
  verify_prim_log_invariant(cnf, (const CfLrupLog*)built->proof_log, what);
  {
    FILE* f = cfcert_tmpfile();
    CfLrupResult bcheck;
    char err[256] = "";
    CHECK(f != NULL, "%s: tmpfile", what);
    if (f != NULL) {
      CHECK(cf_xor_gauss_prim_proof_write_binary(f, built, cnf->len, err,
                                                 sizeof(err)),
            "%s: binary write (%s)", what, err);
      rewind(f);
      cf_xgchk_lrup_result_init(&bcheck);
      bcheck = cf_xgchk_check_lrup_binary(&checker_cnf, f, NULL, 0);
      CHECK(bcheck.ok && bcheck.refuted, "%s: binary lrup ok/refuted (%s)",
            what, bcheck.message);
      fclose(f);
    }
  }
  cf_cnf_free(&checker_cnf);
}

static CfLrupResult check_text(const CfCnfFormula* cnf, const char* text,
                               size_t len, bool* io_ok) {
  CfCnf checker_cnf;
  CfLrupResult check;
  FILE* f;
  cf_xgchk_lrup_result_init(&check);
  *io_ok = true;
  CHECK(build_cf_cnf(cnf, &checker_cnf), "build checker cnf (text)");
  f = cfcert_tmpfile();
  if (f == NULL) {
    *io_ok = false;
    cf_cnf_free(&checker_cnf);
    return check;
  }
  if (len > 0 && fwrite(text, 1, len, f) != len) *io_ok = false;
  rewind(f);
  check = cf_xgchk_check_lrup(&checker_cnf, f, NULL, 0, CF_NO_DEADLINE);
  fclose(f);
  cf_cnf_free(&checker_cnf);
  return check;
}

static void expect_checked_gf2(const CfCnfFormula* cnf,
                               const CfGf2TierCResult* built,
                               const char* what) {
  CfCnf checker_cnf;
  CfGf2DepResult check;
  CHECK(built->available, "%s: tierc available (%s)", what, built->failure);
  if (!built->available) return;
  CHECK(build_cf_cnf(cnf, &checker_cnf), "%s: build checker cnf", what);
  check = cf_check_gf2_dep(&checker_cnf, built->text, built->text_len);
  CHECK(check.ok && check.refuted, "%s: gf2 checker ok/refuted (%s)", what,
        check.reason);
  CHECK(check.d_used == built->d_used && check.d_clauses == built->d_clauses &&
            check.w_elim == built->w_elim && check.w_exh == built->w_exh &&
            check.work == built->work,
        "%s: checker counters match builder", what);
  CHECK(built->work == built->d_used + built->w_elim + built->w_exh,
        "%s: W accounting", what);
  cf_cnf_free(&checker_cnf);
}

/* One randxor-style window block (test_xor_gauss_proof.cpp:48). */
static void append_window_block(CfCnfFormula* cnf, int s1a, int s1b, int s2a,
                                int s2b, int s3a, int s3b, int rhs) {
  const int super[3][2] = {{s1a, s1b}, {s2a, s2b}, {s3a, s3b}};
  int i, j, k;
  if (rhs == 1) {
    const int32_t c0[6] = {super[0][0], super[0][1], super[1][0],
                           super[1][1], super[2][0], super[2][1]};
    pushn(cnf, c0, 6);
    for (j = 0; j < 2; j++)
      for (k = 0; k < 2; k++) {
        const int32_t c[4] = {super[0][0], super[0][1], -super[1][j],
                              -super[2][k]};
        pushn(cnf, c, 4);
      }
    for (i = 0; i < 2; i++)
      for (k = 0; k < 2; k++) {
        const int32_t c[4] = {-super[0][i], super[1][0], super[1][1],
                              -super[2][k]};
        pushn(cnf, c, 4);
      }
    for (i = 0; i < 2; i++)
      for (j = 0; j < 2; j++) {
        const int32_t c[4] = {-super[0][i], -super[1][j], super[2][0],
                              super[2][1]};
        pushn(cnf, c, 4);
      }
  } else {
    for (i = 0; i < 2; i++) {
      const int32_t c[5] = {-super[0][i], super[1][0], super[1][1],
                            super[2][0], super[2][1]};
      pushn(cnf, c, 5);
    }
    for (j = 0; j < 2; j++) {
      const int32_t c[5] = {super[0][0], super[0][1], -super[1][j],
                            super[2][0], super[2][1]};
      pushn(cnf, c, 5);
    }
    for (k = 0; k < 2; k++) {
      const int32_t c[5] = {super[0][0], super[0][1], super[1][0],
                            super[1][1], -super[2][k]};
      pushn(cnf, c, 5);
    }
    for (i = 0; i < 2; i++)
      for (j = 0; j < 2; j++)
        for (k = 0; k < 2; k++) {
          const int32_t c[3] = {-super[0][i], -super[1][j], -super[2][k]};
          pushn(cnf, c, 3);
        }
  }
}

static void write_dimacs(const char* path, const CfCnfFormula* f,
                         int32_t declared) {
  FILE* out = cfcert_fopen(path, "wb");
  size_t i, j;
  CHECK(out != NULL, "artifact open %s", path);
  if (out == NULL) return;
  fprintf(out, "p cnf %d %zu\n", declared, f->len);
  for (i = 0; i < f->len; i++) {
    for (j = 0; j < f->clauses[i].len; j++)
      fprintf(out, "%d ", f->clauses[i].data[j]);
    fprintf(out, "0\n");
  }
  fclose(out);
}

static void write_text_file(const char* path, const char* text, size_t len) {
  FILE* out = cfcert_fopen(path, "wb");
  CHECK(out != NULL, "artifact open %s", path);
  if (out == NULL) return;
  if (len > 0) CHECK(fwrite(text, 1, len, out) == len, "artifact write %s", path);
  fclose(out);
}

static char* t_strdup(const char* s) {
  const size_t n = strlen(s) + 1;
  char* copy = (char*)malloc(n);
  CHECK(copy != NULL, "strdup");
  if (copy != NULL) memcpy(copy, s, n);
  return copy;
}

/* Split text into lines (getline semantics: no trailing empty). */
typedef struct {
  char** data;
  size_t len;
  size_t cap;
} t_strvec;

static void t_strvec_push(t_strvec* v, char* s) {
  if (v->len == v->cap) {
    const size_t ncap = v->cap != 0 ? v->cap * 2 : 8;
    char** next = (char**)realloc(v->data, ncap * sizeof(char*));
    CHECK(next != NULL, "strvec grow");
    if (next == NULL) return;
    v->data = next;
    v->cap = ncap;
  }
  v->data[v->len++] = s;
}

static void t_strvec_free(t_strvec* v) {
  size_t i;
  for (i = 0; i < v->len; i++) free(v->data[i]);
  free(v->data);
  memset(v, 0, sizeof(*v));
}

static t_strvec split_lines(const char* text, size_t len) {
  t_strvec out;
  size_t pos = 0;
  memset(&out, 0, sizeof(out));
  while (pos < len) {
    size_t end = pos;
    char* line;
    while (end < len && text[end] != '\n') end++;
    line = (char*)malloc(end - pos + 1);
    CHECK(line != NULL, "line alloc");
    if (line != NULL) {
      memcpy(line, text + pos, end - pos);
      line[end - pos] = '\0';
      t_strvec_push(&out, line);
    }
    pos = end + 1;
  }
  return out;
}

static t_strvec split_tokens(const char* line) {
  t_strvec out;
  const char* p = line;
  memset(&out, 0, sizeof(out));
  while (*p != '\0') {
    const char* start;
    char* tok;
    size_t n;
    while (*p == ' ') p++;
    if (*p == '\0') break;
    start = p;
    while (*p != '\0' && *p != ' ') p++;
    n = (size_t)(p - start);
    tok = (char*)malloc(n + 1);
    CHECK(tok != NULL, "token alloc");
    if (tok != NULL) {
      memcpy(tok, start, n);
      tok[n] = '\0';
      t_strvec_push(&out, tok);
    }
  }
  return out;
}

static char* join_tokens(const t_strvec* toks) {
  size_t total = 1, i;
  char* out;
  char* w;
  for (i = 0; i < toks->len; i++) total += strlen(toks->data[i]) + 1;
  out = (char*)malloc(total);
  CHECK(out != NULL, "join alloc");
  if (out == NULL) return NULL;
  w = out;
  for (i = 0; i < toks->len; i++) {
    const size_t n = strlen(toks->data[i]);
    if (i > 0) *w++ = ' ';
    memcpy(w, toks->data[i], n);
    w += n;
  }
  *w = '\0';
  return out;
}

static char* join_lines(const t_strvec* lines, size_t* len_out) {
  size_t total = 1, i;
  char* out;
  char* w;
  for (i = 0; i < lines->len; i++) total += strlen(lines->data[i]) + 1;
  out = (char*)malloc(total);
  CHECK(out != NULL, "join lines alloc");
  if (out == NULL) return NULL;
  w = out;
  for (i = 0; i < lines->len; i++) {
    const size_t n = strlen(lines->data[i]);
    memcpy(w, lines->data[i], n);
    w += n;
    *w++ = '\n';
  }
  *w = '\0';
  *len_out = (size_t)(w - out);
  return out;
}

static void build_formula(CfCnfFormula* f, const int32_t* const* clauses,
                          const size_t* lens, size_t n) {
  size_t i;
  cf_cnf_formula_init(f);
  for (i = 0; i < n; i++) pushn(f, clauses[i], lens[i]);
}

static void make_zero_cluster(CfCnfFormula* f) {
  static const int32_t c0[2] = {1, -2};
  static const int32_t c1[2] = {-1, 2};
  static const int32_t c2[2] = {1, 2};
  static const int32_t c3[2] = {-1, -2};
  const int32_t* clauses[4] = {c0, c1, c2, c3};
  const size_t lens[4] = {2, 2, 2, 2};
  build_formula(f, clauses, lens, 4);
}

static void make_codim2(CfCnfFormula* f) {
  static const int32_t c[10][3] = {{1, 2, -3}, {1, -2, 3}, {1, -2, -3},
                                   {-1, 2, 3}, {-1, 2, -3}, {-1, -2, 3},
                                   {3, 4, 0},   {0, 0, 0},    {0, 0, 0},
                                   {0, 0, 0}};
  static const size_t lens[10] = {3, 3, 3, 3, 3, 3, 2, 2, 2, 2};
  static const int32_t c6[2] = {3, 4};
  static const int32_t c7[2] = {-3, -4};
  static const int32_t c8[2] = {2, -4};
  static const int32_t c9[2] = {-2, 4};
  const int32_t* clauses[10] = {c[0], c[1], c[2], c[3], c[4],
                                c[5], c6, c7, c8, c9};
  build_formula(f, clauses, lens, 10);
}

static void make_super_sys(CfCnfFormula* f) {
  cf_cnf_formula_init(f);
  append_window_block(f, 1, 2, 3, 4, 5, 6, 0);
  append_window_block(f, 1, 2, 7, 8, 9, 10, 0);
  append_window_block(f, 3, 4, 7, 8, 11, 12, 0);
  append_window_block(f, 5, 6, 9, 10, 11, 12, 1);
}

static void hand_prim_cases(void) {
  CfCnfFormula zero_cluster;
  printf("hand_prim_cases\n");
  make_zero_cluster(&zero_cluster);
  {
    CfXorGaussResult gauss;
    CfXorGaussPrimProofResult built;
    cf_xor_gauss_result_init(&gauss);
    cf_xor_gauss_prim_proof_result_init(&built);
    CHECK(cf_analyze_xor_gauss(&zero_cluster, 0, 6, 200000, 0, NULL, &gauss),
          "0=1 cluster: analyze");
    CHECK(gauss.prim_inconsistent, "0=1 cluster: prim_inconsistent");
    CHECK(gauss.blocks == 0 && gauss.prim_blocks == 1 && gauss.prim_vars == 0 &&
              gauss.prim_rank == 0 && gauss.inconsistent,
          "0=1 cluster: counts blocks=%zu prim_blocks=%zu prim_vars=%zu "
          "prim_rank=%zu",
          gauss.blocks, gauss.prim_blocks, gauss.prim_vars, gauss.prim_rank);
    CHECK(cf_build_xor_gauss_prim_proof(&zero_cluster, NULL, &built),
          "0=1 cluster: build");
    CHECK(built.prim_inconsistent, "0=1 cluster: builder prim_inconsistent");
    CHECK(built.dependency_size == 1, "0=1 cluster: dependency 1");
    expect_checked_prim(&zero_cluster, &built, "0=1 cluster");
    if (built.proof_available) {
      FILE* f;
      write_dimacs("cf_xor_prim.cnf", &zero_cluster, 2);
      f = cfcert_fopen("cf_xor_prim.lrup", "wb");
      CHECK(f != NULL, "prim artifact open");
      if (f != NULL) {
        char err[256] = "";
        CHECK(cf_xor_gauss_prim_proof_write_text(f, &built, zero_cluster.len,
                                                 err, sizeof(err)),
              "prim artifact text (%s)", err);
        fclose(f);
      }
      f = cfcert_fopen("cf_xor_prim.lratb", "wb");
      CHECK(f != NULL, "prim binary artifact open");
      if (f != NULL) {
        char err[256] = "";
        CHECK(cf_xor_gauss_prim_proof_write_binary(f, &built, zero_cluster.len,
                                                   err, sizeof(err)),
              "prim artifact binary (%s)", err);
        fclose(f);
      }
    }
    cf_xor_gauss_prim_proof_result_free(&built);
    cf_xor_gauss_result_free(&gauss);
  }
  /* taut input keeps its ordinal */
  {
    CfXorGaussPrimProofResult built;
    static const int32_t taut[3] = {1, -1, 2};
    cf_xor_gauss_prim_proof_result_init(&built);
    pushn(&zero_cluster, taut, 3);
    CHECK(cf_build_xor_gauss_prim_proof(&zero_cluster, NULL, &built),
          "taut cluster: build");
    expect_checked_prim(&zero_cluster, &built, "0=1 cluster with taut input");
    cf_xor_gauss_prim_proof_result_free(&built);
    zero_cluster.len--; /* drop the taut clause again (leak-safe:
                           last clause vec freed below by formula_free
                           only if len restored after freeing it) */
    CfIntVec_free(&zero_cluster.clauses[zero_cluster.len]);
    memset(&zero_cluster.clauses[zero_cluster.len], 0, sizeof(CfIntVec));
  }
  cf_cnf_formula_free(&zero_cluster);

  {
    CfCnfFormula codim2;
    CfXorGaussResult gauss;
    CfXorGaussPrimProofResult built;
    CfXorGaussProofOptions capped;
    make_codim2(&codim2);
    cf_xor_gauss_result_init(&gauss);
    cf_xor_gauss_prim_proof_result_init(&built);
    CHECK(cf_analyze_xor_gauss(&codim2, 0, 6, 200000, 0, NULL, &gauss),
          "codim2: analyze");
    CHECK(gauss.prim_inconsistent, "codim2: prim_inconsistent");
    CHECK(!brute_sat(&codim2), "codim2: brute UNSAT");
    CHECK(cf_build_xor_gauss_prim_proof(&codim2, NULL, &built), "codim2: build");
    CHECK(built.prim_inconsistent, "codim2: builder prim_inconsistent");
    CHECK(built.dependency_size >= 2, "codim2: nontrivial dependency (%zu)",
          built.dependency_size);
    expect_checked_prim(&codim2, &built, "codim2");
    cf_xor_gauss_prim_proof_result_free(&built);
    cf_xor_gauss_result_free(&gauss);

    capped = cf_xor_gauss_proof_options_default();
    capped.max_resolvents = 0;
    cf_xor_gauss_prim_proof_result_init(&built);
    CHECK(cf_build_xor_gauss_prim_proof(&codim2, &capped, &built),
          "codim2 capped: build");
    CHECK(!built.proof_available, "codim2 capped: unavailable");
    CHECK(built.failure[0] != '\0', "codim2 capped: failure recorded");
    cf_xor_gauss_prim_proof_result_free(&built);

    capped = cf_xor_gauss_proof_options_default();
    capped.deadline_ns = 1; /* cf_now_ns() epoch is far past 1 */
    cf_xor_gauss_prim_proof_result_init(&built);
    CHECK(cf_build_xor_gauss_prim_proof(&codim2, &capped, &built),
          "codim2 past-deadline: build");
    CHECK(!built.proof_available && built.deadline_exceeded &&
              strcmp(built.failure, "deadline exceeded") == 0 &&
              built.resolvents == 0,
          "codim2 past-deadline: shape (%s)", built.failure);
    cf_xor_gauss_prim_proof_result_free(&built);

    capped = cf_xor_gauss_proof_options_default();
    capped.deadline_ns = cf_now_ns() + 60000000000ULL;
    cf_xor_gauss_prim_proof_result_init(&built);
    CHECK(cf_build_xor_gauss_prim_proof(&codim2, &capped, &built),
          "codim2 generous-deadline: build");
    expect_checked_prim(&codim2, &built, "codim2 generous-deadline");
    CHECK(!built.deadline_exceeded, "codim2 generous: not exceeded");
    cf_xor_gauss_prim_proof_result_free(&built);

    /* consistent first-6 control */
    {
      CfCnfFormula consistent;
      CfXorGaussResult g2;
      CfXorGaussPrimProofResult b2;
      size_t i;
      cf_cnf_formula_init(&consistent);
      for (i = 0; i < 6; i++)
        pushn(&consistent, codim2.clauses[i].data, codim2.clauses[i].len);
      cf_xor_gauss_result_init(&g2);
      cf_xor_gauss_prim_proof_result_init(&b2);
      CHECK(brute_sat(&consistent), "consistent control SAT");
      CHECK(cf_analyze_xor_gauss(&consistent, 0, 6, 200000, 0, NULL, &g2),
            "consistent: analyze");
      CHECK(!g2.inconsistent, "consistent: not inconsistent");
      CHECK(cf_build_xor_gauss_prim_proof(&consistent, NULL, &b2),
            "consistent: build");
      CHECK(!b2.proof_available && !b2.prim_inconsistent,
            "consistent: no proof");
      cf_xor_gauss_prim_proof_result_free(&b2);
      cf_xor_gauss_result_free(&g2);
      cf_cnf_formula_free(&consistent);
    }
    cf_cnf_formula_free(&codim2);
  }
}

static void super_cases(void) {
  CfCnfFormula super_sys;
  printf("super_cases\n");
  make_super_sys(&super_sys);
  CHECK(!brute_sat(&super_sys), "super synthetic brute UNSAT");
  {
    CfXorGaussResult gauss;
    CfXorGaussSuperProofResult built;
    cf_xor_gauss_result_init(&gauss);
    cf_xor_gauss_super_proof_result_init(&built);
    CHECK(cf_analyze_xor_gauss(&super_sys, 0, 6, 200000, 0, NULL, &gauss),
          "super: analyze");
    CHECK(gauss.blocks == 4, "super: four window blocks (%zu)", gauss.blocks);
    CHECK(gauss.inconsistent, "super: inconsistent");
    CHECK(!gauss.prim_inconsistent, "super: super-only");
    CHECK(cf_build_xor_gauss_super_proof(&super_sys, NULL, 12, &built),
          "super: build");
    CHECK(built.proof_available, "super: available (%s)", built.failure);
    CHECK(built.super_inconsistent, "super: builder super_inconsistent");
    CHECK(built.dependency_size == 4, "super: dependency 4 (%zu)",
          built.dependency_size);
    CHECK(built.supers == 6, "super: supers 6 (%zu)", built.supers);
    if (built.proof_available) {
      bool io_ok = true;
      CfLrupResult check = check_text(&super_sys, built.text, built.text_len,
                                      &io_ok);
      t_strvec lines, mutant_lines;
      size_t gauss_line, first_define, i;
      CHECK(io_ok && check.ok && check.refuted,
            "super: text checker ok/refuted (%s)", check.message);
      write_dimacs("cf_xor_super.cnf", &super_sys, 12);
      write_text_file("cf_xor_super.lrup", built.text, built.text_len);
      lines = split_lines(built.text, built.text_len);
      gauss_line = lines.len;
      first_define = lines.len;
      for (i = 0; i < lines.len; i++) {
        if (strncmp(lines.data[i], "gauss ", 6) == 0) gauss_line = i;
        if (strncmp(lines.data[i], "define ", 7) == 0 &&
            first_define == lines.len)
          first_define = i;
      }
      CHECK(gauss_line < lines.len && first_define < lines.len,
            "super: cert has define+gauss lines");
      /* mutant: flipped rhs of first gauss equation */
      if (gauss_line < lines.len) {
        t_strvec toks;
        char* joined;
        size_t mlen = 0;
        CfLrupResult mut;
        bool mio = true;
        memset(&mutant_lines, 0, sizeof(mutant_lines));
        for (i = 0; i < lines.len; i++)
          t_strvec_push(&mutant_lines, t_strdup(lines.data[i]));
        toks = split_tokens(mutant_lines.data[gauss_line]);
        CHECK(toks.len > 2, "super mutant: gauss tokens");
        if (toks.len > 2) {
          const char* flipped = strcmp(toks.data[2], "0") == 0 ? "1" : "0";
          free(toks.data[2]);
          toks.data[2] = t_strdup(flipped);
        }
        joined = join_tokens(&toks);
        free(mutant_lines.data[gauss_line]);
        mutant_lines.data[gauss_line] = joined;
        t_strvec_free(&toks);
        joined = join_lines(&mutant_lines, &mlen);
        mut = check_text(&super_sys, joined != NULL ? joined : "", mlen,
                         &mio);
        CHECK(mio && !mut.ok, "super mutant flipped rhs: rejected (%s)",
              mut.message);
        free(joined);
        t_strvec_free(&mutant_lines);
      }
      /* mutant: wrong define pair */
      if (first_define < lines.len) {
        t_strvec toks;
        char* joined;
        size_t mlen = 0;
        CfLrupResult mut;
        bool mio = true;
        memset(&mutant_lines, 0, sizeof(mutant_lines));
        for (i = 0; i < lines.len; i++)
          t_strvec_push(&mutant_lines, t_strdup(lines.data[i]));
        toks = split_tokens(mutant_lines.data[first_define]);
        CHECK(toks.len > 4, "super mutant: define tokens");
        if (toks.len > 4) {
          free(toks.data[4]);
          toks.data[4] = t_strdup("12");
        }
        joined = join_tokens(&toks);
        free(mutant_lines.data[first_define]);
        mutant_lines.data[first_define] = joined;
        t_strvec_free(&toks);
        joined = join_lines(&mutant_lines, &mlen);
        mut = check_text(&super_sys, joined != NULL ? joined : "", mlen,
                         &mio);
        CHECK(mio && !mut.ok, "super mutant wrong define: rejected (%s)",
              mut.message);
        free(joined);
        t_strvec_free(&mutant_lines);
      }
      /* mutant: duplicate define */
      if (first_define < lines.len) {
        char* joined;
        size_t mlen = 0, pos;
        CfLrupResult mut;
        bool mio = true;
        memset(&mutant_lines, 0, sizeof(mutant_lines));
        for (i = 0; i <= lines.len; i++) {
          if (i == first_define)
            t_strvec_push(&mutant_lines, t_strdup(lines.data[first_define]));
          if (i < lines.len) t_strvec_push(&mutant_lines, t_strdup(lines.data[i]));
        }
        (void)pos;
        joined = join_lines(&mutant_lines, &mlen);
        mut = check_text(&super_sys, joined != NULL ? joined : "", mlen,
                         &mio);
        CHECK(mio && !mut.ok, "super mutant duplicate define: rejected (%s)",
              mut.message);
        free(joined);
        t_strvec_free(&mutant_lines);
      }
      /* mutant: gauss line dropped */
      if (gauss_line < lines.len) {
        char* joined;
        size_t mlen = 0;
        CfLrupResult mut;
        bool mio = true;
        memset(&mutant_lines, 0, sizeof(mutant_lines));
        for (i = 0; i < lines.len; i++) {
          if (i == gauss_line) continue;
          t_strvec_push(&mutant_lines, t_strdup(lines.data[i]));
        }
        joined = join_lines(&mutant_lines, &mlen);
        mut = check_text(&super_sys, joined != NULL ? joined : "", mlen,
                         &mio);
        CHECK(mio && !mut.refuted, "super mutant missing gauss: not refuted");
        free(joined);
        t_strvec_free(&mutant_lines);
      }
      /* read_lrup_steps cannot express define/gauss */
      {
        FILE* f = cfcert_tmpfile();
        CfLrupLog log;
        char err[256] = "";
        CHECK(f != NULL, "super readsteps tmpfile");
        if (f != NULL) {
          cf_lrup_log_init(&log);
          CHECK(fwrite(built.text, 1, built.text_len, f) == built.text_len,
                "super readsteps write");
          rewind(f);
          CHECK(!cf_read_lrup_steps(f, super_sys.len, -1, &log, err,
                                    sizeof(err)),
                "super: read_lrup_steps rejects define/gauss (%s)", err);
          cf_lrup_log_free(&log);
          fclose(f);
        }
      }
      t_strvec_free(&lines);
    }
    cf_xor_gauss_super_proof_result_free(&built);
    cf_xor_gauss_result_free(&gauss);
  }
  /* consistent one-block control */
  {
    CfCnfFormula one;
    CfXorGaussSuperProofResult built;
    cf_cnf_formula_init(&one);
    append_window_block(&one, 1, 2, 3, 4, 5, 6, 0);
    cf_xor_gauss_super_proof_result_init(&built);
    CHECK(cf_build_xor_gauss_super_proof(&one, NULL, 6, &built),
          "super consistent: build");
    CHECK(!built.proof_available && !built.super_inconsistent,
          "super consistent: no proof");
    cf_xor_gauss_super_proof_result_free(&built);
    cf_cnf_formula_free(&one);
  }
  /* capped provenance work */
  {
    CfXorGaussProofOptions capped = cf_xor_gauss_proof_options_default();
    CfXorGaussSuperProofResult built;
    capped.max_provenance_work = 0;
    cf_xor_gauss_super_proof_result_init(&built);
    CHECK(cf_build_xor_gauss_super_proof(&super_sys, &capped, 12, &built),
          "super capped: build");
    CHECK(!built.proof_available && built.super_inconsistent &&
              built.failure[0] != '\0' && built.text == NULL,
          "super capped: shape (%s)", built.failure);
    cf_xor_gauss_super_proof_result_free(&built);
  }
  /* deadlines */
  {
    CfXorGaussProofOptions past = cf_xor_gauss_proof_options_default();
    CfXorGaussProofOptions generous = cf_xor_gauss_proof_options_default();
    CfXorGaussSuperProofResult built;
    past.deadline_ns = 1;
    cf_xor_gauss_super_proof_result_init(&built);
    CHECK(cf_build_xor_gauss_super_proof(&super_sys, &past, 12, &built),
          "super past-deadline: build");
    CHECK(!built.proof_available && built.deadline_exceeded &&
              strcmp(built.failure, "deadline exceeded") == 0 &&
              built.text == NULL,
          "super past-deadline: shape");
    cf_xor_gauss_super_proof_result_free(&built);
    generous.deadline_ns = cf_now_ns() + 60000000000ULL;
    cf_xor_gauss_super_proof_result_init(&built);
    CHECK(cf_build_xor_gauss_super_proof(&super_sys, &generous, 12, &built),
          "super generous: build");
    CHECK(built.proof_available && !built.deadline_exceeded,
          "super generous: available");
    cf_xor_gauss_super_proof_result_free(&built);
  }
  cf_cnf_formula_free(&super_sys);
}

static void tierc_cases(void) {
  CfCnfFormula tri, super_sys, zero_cluster, codim2;
  printf("tierc_cases\n");
  {
    static const int32_t c[6][2] = {{1, 2}, {-1, -2}, {1, 3},
                                    {-1, -3}, {2, 3}, {-2, -3}};
    static const size_t lens[6] = {2, 2, 2, 2, 2, 2};
    const int32_t* clauses[6] = {c[0], c[1], c[2], c[3], c[4], c[5]};
    build_formula(&tri, clauses, lens, 6);
  }
  {
    CfGf2TierCResult built;
    char* tampered;
    cf_gf2_tierc_result_init(&built);
    CHECK(cf_build_gf2_tierc_certificate(&tri, NULL, &built), "tierc prim: build");
    CHECK(built.available, "tierc prim: available (%s)", built.failure);
    CHECK(built.prim_inconsistent && !built.super_inconsistent,
          "tierc prim: split fields");
    CHECK(strcmp(built.system, "prim") == 0, "tierc prim: system prim");
    CHECK(built.dependency_size == 3, "tierc prim: dependency 3 (%zu)",
          built.dependency_size);
    CHECK(built.work > 0, "tierc prim: W > 0");
    expect_checked_gf2(&tri, &built, "tierc prim");
    if (built.available) {
      char* at;
      write_dimacs("cf_xor_tierc_prim.cnf", &tri, 3);
      write_text_file("cf_xor_tierc_prim.gf2dep", built.text, built.text_len);
      tampered = t_strdup(built.text);
      at = strstr(tampered, "cite ");
      CHECK(at != NULL, "tierc prim tamper: cites present");
      if (at != NULL) {
        char* dpos = at + 5;
        *dpos = *dpos == '0' ? '2' : '0';
        {
          CfCnf checker_cnf;
          CfGf2DepResult bad;
          CHECK(build_cf_cnf(&tri, &checker_cnf), "tierc tamper build cnf");
          bad = cf_check_gf2_dep(&checker_cnf, tampered, strlen(tampered));
          CHECK(!bad.ok && !bad.refuted,
                "tierc prim tamper: corrupted cite rejected (%s)", bad.reason);
          cf_cnf_free(&checker_cnf);
        }
      }
      free(tampered);
    }
    CHECK(!cf_gf2_backs_proof_backed_tier(false, "id", "id"),
          "tierc predicate: unverified never backs");
    CHECK(!cf_gf2_backs_proof_backed_tier(true, "id", "other"),
          "tierc predicate: wrong id never backs");
    CHECK(cf_gf2_backs_proof_backed_tier(true, "id", "id"),
          "tierc predicate: PASS+id backs");
    CHECK(!cf_gf2_backs_proof_backed_tier(true, "", ""),
          "tierc predicate: empty id never backs");
    cf_gf2_tierc_result_free(&built);
  }
  make_super_sys(&super_sys);
  {
    CfGf2TierCResult built;
    char* tampered;
    cf_gf2_tierc_result_init(&built);
    CHECK(cf_build_gf2_tierc_certificate(&super_sys, NULL, &built),
          "tierc super: build");
    CHECK(built.available, "tierc super: available (%s)", built.failure);
    CHECK(built.super_inconsistent && !built.prim_inconsistent,
          "tierc super: split fields");
    CHECK(strcmp(built.system, "super") == 0 && built.dependency_size == 4,
          "tierc super: system/dependency");
    CHECK(built.w_exh > 0, "tierc super: exhaustive work charged");
    expect_checked_gf2(&super_sys, &built, "tierc super");
    if (built.available) {
      char* at;
      write_dimacs("cf_xor_tierc_super.cnf", &super_sys, 12);
      write_text_file("cf_xor_tierc_super.gf2dep", built.text, built.text_len);
      tampered = t_strdup(built.text);
      at = strstr(tampered, "cite ");
      CHECK(at != NULL, "tierc super tamper: cites present");
      if (at != NULL) {
        char* dpos = at + 5;
        *dpos = *dpos == '0' ? '2' : '0';
        {
          CfCnf checker_cnf;
          CfGf2DepResult bad;
          CHECK(build_cf_cnf(&super_sys, &checker_cnf),
                "tierc super tamper build cnf");
          bad = cf_check_gf2_dep(&checker_cnf, tampered, strlen(tampered));
          CHECK(!bad.ok && !bad.refuted,
                "tierc super tamper: corrupted cite rejected (%s)", bad.reason);
          cf_cnf_free(&checker_cnf);
        }
      }
      free(tampered);
    }
    cf_gf2_tierc_result_free(&built);
  }
  cf_cnf_formula_free(&super_sys);
  /* consistent control + abstentions */
  make_codim2(&codim2);
  make_zero_cluster(&zero_cluster);
  {
    CfCnfFormula consistent;
    CfGf2TierCResult built;
    size_t i;
    cf_cnf_formula_init(&consistent);
    for (i = 0; i < 6; i++)
      pushn(&consistent, codim2.clauses[i].data, codim2.clauses[i].len);
    cf_gf2_tierc_result_init(&built);
    CHECK(cf_build_gf2_tierc_certificate(&consistent, NULL, &built),
          "tierc consistent: build");
    CHECK(!built.available && !built.prim_inconsistent &&
              !built.super_inconsistent && built.failure[0] == '\0' &&
              built.text == NULL,
          "tierc consistent: silent abstention");
    cf_gf2_tierc_result_free(&built);
    cf_cnf_formula_free(&consistent);
  }
  {
    CfGf2TierCResult built;
    cf_gf2_tierc_result_init(&built);
    CHECK(cf_build_gf2_tierc_certificate(&zero_cluster, NULL, &built),
          "tierc zero: build");
    CHECK(!built.available && built.prim_inconsistent &&
              strcmp(built.failure, "tierc_prim_eq_unsupported") == 0 &&
              built.text == NULL,
          "tierc zero: unsupported abstain (%s)", built.failure);
    cf_gf2_tierc_result_free(&built);
    cf_gf2_tierc_result_init(&built);
    CHECK(cf_build_gf2_tierc_certificate(&codim2, NULL, &built),
          "tierc codim2: build");
    CHECK(!built.available && built.prim_inconsistent &&
              built.failure[0] != '\0' && built.text == NULL,
          "tierc codim2: abstain (%s)", built.failure);
    cf_gf2_tierc_result_free(&built);
  }
  {
    CfXorGaussProofOptions capped = cf_xor_gauss_proof_options_default();
    CfGf2TierCResult built;
    capped.max_provenance_work = 0;
    cf_gf2_tierc_result_init(&built);
    CHECK(cf_build_gf2_tierc_certificate(&tri, &capped, &built),
          "tierc capped: build");
    CHECK(!built.available && built.prim_inconsistent &&
              strcmp(built.failure, "tierc_cap_work_elim") == 0,
          "tierc capped: work-cap abstain (%s)", built.failure);
    cf_gf2_tierc_result_free(&built);
  }
  cf_cnf_formula_free(&tri);
  cf_cnf_formula_free(&zero_cluster);
  cf_cnf_formula_free(&codim2);
}

static bool parity_of_assignment(const CfIntVec* vars, uint32_t assignment,
                                 int32_t maxvar) {
  /* assignment bit (var-1); vars are variable ids (1-based) here */
  bool parity = false;
  size_t i;
  (void)maxvar;
  for (i = 0; i < vars->len; i++)
    if ((assignment >> (t_lit_var(vars->data[i]) - 1)) & 1u) parity = !parity;
  return parity;
}

static void derived_cases(void) {
  CfCnfFormula codim2;
  CfXorGaussResult gauss;
  printf("derived_cases\n");
  make_codim2(&codim2);
  cf_xor_gauss_result_init(&gauss);
  CHECK(cf_analyze_xor_gauss(&codim2, 0, 6, 200000, 0, NULL, &gauss),
        "derived control analyze");
  CHECK(gauss.derived_equations.len == 0,
        "derived disabled by default (max=0)");
  cf_xor_gauss_result_free(&gauss);

  /* consistent part (x=y=z over 1..3) with derivation enabled */
  {
    CfCnfFormula consistent;
    size_t i;
    cf_cnf_formula_init(&consistent);
    for (i = 0; i < 6; i++)
      pushn(&consistent, codim2.clauses[i].data, codim2.clauses[i].len);
    cf_xor_gauss_result_init(&gauss);
    CHECK(cf_analyze_xor_gauss(&consistent, 4096, 6, 200000, 0, NULL, &gauss),
          "derived analyze");
    CHECK(!gauss.inconsistent, "derived: consistent");
    CHECK(gauss.derived_equations.len > 0, "derived: nonempty (%zu)",
          gauss.derived_equations.len);
    for (i = 0; i < gauss.derived_equations.len; i++) {
      const CfXorEquation* eq = &gauss.derived_equations.data[i];
      uint32_t assignment;
      CHECK(eq->vars.len > 0 && eq->vars.len <= 6, "derived %zu: width cap", i);
      for (assignment = 0; assignment < 8; assignment++) {
        int32_t model[3];
        int v;
        for (v = 0; v < 3; v++)
          model[v] = ((assignment >> v) & 1u) ? v + 1 : -(v + 1);
        if (assignment_satisfies(&consistent, model, 3)) {
          const bool p = parity_of_assignment(&eq->vars, assignment, 3);
          CHECK(p == (eq->rhs != 0),
                "derived %zu: consequence on satisfying assignment %u", i,
                assignment);
        }
      }
      if (i > 0) {
        const CfXorEquation* prev = &gauss.derived_equations.data[i - 1];
        const bool ordered =
            prev->vars.len < eq->vars.len ||
            (prev->vars.len == eq->vars.len &&
             (memcmp(prev->vars.data, eq->vars.data,
                     prev->vars.len * sizeof(int32_t)) < 0 ||
              (t_clause_equal(&prev->vars, &eq->vars) &&
               prev->rhs <= eq->rhs)));
        CHECK(ordered, "derived %zu: shortest-first order", i);
      }
    }
    cf_xor_gauss_result_free(&gauss);
    cf_cnf_formula_free(&consistent);
  }
  cf_cnf_formula_free(&codim2);

  /* append_equations_as_clauses normalization + counts + budget */
  {
    CfXorEquation eqs[4];
    CfCnfFormula out;
    size_t i;
    memset(eqs, 0, sizeof(eqs));
    /* {2,1,1,3} rhs1 -> {2,3} */
    CHECK(CfIntVec_push(&eqs[0].vars, 2), "eq0 push");
    CHECK(CfIntVec_push(&eqs[0].vars, 1), "eq0 push");
    CHECK(CfIntVec_push(&eqs[0].vars, 1), "eq0 push");
    CHECK(CfIntVec_push(&eqs[0].vars, 3), "eq0 push");
    eqs[0].rhs = 1;
    /* k=5 (skipped at kmax 4) */
    for (i = 1; i <= 5; i++) CHECK(CfIntVec_push(&eqs[1].vars, (int32_t)i), "eq1 push");
    eqs[1].rhs = 0;
    /* empty support (skipped) */
    eqs[2].rhs = 1;
    /* {-1,2} -> {2} rhs0 */
    CHECK(CfIntVec_push(&eqs[3].vars, -1), "eq3 push");
    CHECK(CfIntVec_push(&eqs[3].vars, 2), "eq3 push");
    eqs[3].rhs = 0;
    cf_cnf_formula_init(&out);
    CHECK(cf_append_equations_as_clauses(eqs, 4, &out, 20000, 4),
          "append: succeeds");
    CHECK(out.len == 3, "append: 2 clauses (k=2) + 1 unit (k=1) = 3 (%zu)",
          out.len);
    /* appended clauses must encode exactly the parity constraints:
     * over {2,3}: satisfied iff x2^x3==1; the unit {-2} as well. */
    {
      uint32_t a;
      for (a = 0; a < 4; a++) {
        const int32_t model[2] = {((a & 1u) ? 2 : -2), ((a & 2u) ? 3 : -3)};
        const bool expect =
            ((((a & 1u) != 0) ^ ((a & 2u) != 0)) && !(a & 1u));
        CHECK(assignment_satisfies(&out, model, 2) == expect,
              "append: assignment %u encoding", a);
      }
    }
    cf_cnf_formula_free(&out);
    /* budget: two k=3 equations (4 clauses each), budget 5 -> first
     * only, no partial second block */
    {
      CfXorEquation eqs2[2];
      CfCnfFormula out2;
      memset(eqs2, 0, sizeof(eqs2));
      for (i = 0; i < 2; i++) {
        int32_t v;
        for (v = 1; v <= 3; v++)
          CHECK(CfIntVec_push(&eqs2[i].vars, v), "eqs2 push");
        eqs2[i].rhs = 1;
      }
      cf_cnf_formula_init(&out2);
      CHECK(cf_append_equations_as_clauses(eqs2, 2, &out2, 5, 4),
            "append budget: succeeds");
      CHECK(out2.len == 4, "append budget: first block only (%zu)", out2.len);
      cf_cnf_formula_free(&out2);
      CfIntVec_free(&eqs2[0].vars);
      CfIntVec_free(&eqs2[1].vars);
    }
    for (i = 0; i < 4; i++) CfIntVec_free(&eqs[i].vars);
  }
}

static void random_super_cases(void) {
  CfMt64 rng;
  int trial;
  printf("random_super_cases\n");
  cf_mt64_seed(&rng, 0x5eed42ULL);
  for (trial = 0; trial < 10; trial++) {
    /* super_sys structure under a random permutation of 1..12 and a
     * random block order (blocks stay contiguous for the window
     * detector) */
    int labels[12];
    int pairs[6][2];
    int eqs_idx[4][3];
    const int rhs[4] = {0, 0, 0, 1};
    CfCnfFormula cnf;
    CfXorGaussResult gauss;
    CfXorGaussSuperProofResult built;
    CfGf2TierCResult tierc;
    int i, e;
    for (i = 0; i < 12; i++) labels[i] = i + 1;
    for (i = 11; i > 0; i--) {
      const int j = (int)(cf_mt64_next(&rng) % (uint64_t)(i + 1));
      const int t = labels[i];
      labels[i] = labels[j];
      labels[j] = t;
    }
    for (i = 0; i < 6; i++) {
      pairs[i][0] = labels[2 * i];
      pairs[i][1] = labels[2 * i + 1];
      if (pairs[i][0] > pairs[i][1]) {
        const int t = pairs[i][0];
        pairs[i][0] = pairs[i][1];
        pairs[i][1] = t;
      }
    }
    /* equations over super indices 0..5: ABC=0 ABD... as upstream:
     * A^B^C=0, A^D^E=0, B^D^F=0, C^E^F=1 with A..F = pairs 0..5 */
    eqs_idx[0][0] = 0; eqs_idx[0][1] = 1; eqs_idx[0][2] = 2;
    eqs_idx[1][0] = 0; eqs_idx[1][1] = 3; eqs_idx[1][2] = 4;
    eqs_idx[2][0] = 1; eqs_idx[2][1] = 3; eqs_idx[2][2] = 5;
    eqs_idx[3][0] = 2; eqs_idx[3][1] = 4; eqs_idx[3][2] = 5;
    cf_cnf_formula_init(&cnf);
    {
      int order[4] = {0, 1, 2, 3};
      for (i = 3; i > 0; i--) {
        const int j = (int)(cf_mt64_next(&rng) % (uint64_t)(i + 1));
        const int t = order[i];
        order[i] = order[j];
        order[j] = t;
      }
      for (e = 0; e < 4; e++) {
        const int s = order[e];
        append_window_block(&cnf, pairs[eqs_idx[s][0]][0],
                            pairs[eqs_idx[s][0]][1], pairs[eqs_idx[s][1]][0],
                            pairs[eqs_idx[s][1]][1], pairs[eqs_idx[s][2]][0],
                            pairs[eqs_idx[s][2]][1], rhs[s]);
      }
    }
    CHECK(!brute_sat(&cnf), "random super trial %d brute UNSAT", trial);
    cf_xor_gauss_result_init(&gauss);
    cf_xor_gauss_super_proof_result_init(&built);
    cf_gf2_tierc_result_init(&tierc);
    CHECK(cf_analyze_xor_gauss(&cnf, 0, 6, 200000, 0, NULL, &gauss),
          "random super %d: analyze", trial);
    CHECK(gauss.blocks == 4 && gauss.inconsistent && !gauss.prim_inconsistent,
          "random super %d: counts blocks=%zu prim_inc=%d", trial, gauss.blocks,
          gauss.prim_inconsistent ? 1 : 0);
    CHECK(cf_build_xor_gauss_super_proof(&cnf, NULL, 12, &built),
          "random super %d: super build", trial);
    CHECK(built.proof_available && built.dependency_size == 4 &&
              built.supers == 6,
          "random super %d: super proof shape (%s)", trial, built.failure);
    if (built.proof_available) {
      bool io_ok = true;
      CfLrupResult check = check_text(&cnf, built.text, built.text_len, &io_ok);
      CHECK(io_ok && check.ok && check.refuted,
            "random super %d: text checks (%s)", trial, check.message);
    }
    CHECK(cf_build_gf2_tierc_certificate(&cnf, NULL, &tierc),
          "random super %d: tierc build", trial);
    if (tierc.available) {
      expect_checked_gf2(&cnf, &tierc, "random super tierc");
      CHECK(tierc.super_inconsistent && !tierc.prim_inconsistent,
            "random super %d: tierc split", trial);
    } else {
      CHECK(false, "random super %d: tierc unavailable (%s)", trial,
            tierc.failure);
    }
    cf_gf2_tierc_result_free(&tierc);
    cf_xor_gauss_super_proof_result_free(&built);
    cf_xor_gauss_result_free(&gauss);
    cf_cnf_formula_free(&cnf);
  }
}

static void random_cases(void) {
  CfMt64 rng;
  int trial;
  int inconsistent_cases = 0, tierc_ok = 0, prim_proved = 0;
  printf("random_cases\n");
  cf_mt64_seed(&rng, 0x5eed99ULL);
  for (trial = 0; trial < 200; trial++) {
    CfCnfFormula cnf;
    CfXorGaussResult gauss;
    const int32_t variables = 6 + (int32_t)(cf_mt64_next(&rng) % 5u); /* 6..10 */
    const int nclauses = 10 + (int)(cf_mt64_next(&rng) % 20u);
    int i;
    cf_cnf_formula_init(&cnf);
    /* occasionally plant a disjoint parity pair group (x^y=rhs) */
    if (cf_mt64_next(&rng) % 3u == 0) {
      const int32_t a = 1 + (int32_t)(cf_mt64_next(&rng) % (uint64_t)variables);
      int32_t b;
      int32_t c;
      do {
        b = 1 + (int32_t)(cf_mt64_next(&rng) % (uint64_t)variables);
      } while (b == a);
      do {
        c = 1 + (int32_t)(cf_mt64_next(&rng) % (uint64_t)variables);
      } while (c == a || c == b);
      {
        const int32_t x1[2] = {a, b};
        const int32_t x2[2] = {-a, -b};
        const int32_t x3[2] = {a, c};
        const int32_t x4[2] = {-a, -c};
        const int32_t x5[2] = {b, c};
        const int32_t x6[2] = {-b, -c};
        pushn(&cnf, x1, 2);
        pushn(&cnf, x2, 2);
        pushn(&cnf, x3, 2);
        pushn(&cnf, x4, 2);
        pushn(&cnf, x5, 2);
        pushn(&cnf, x6, 2);
      }
    }
    for (i = 0; i < nclauses; i++) {
      const int width = 1 + (int)(cf_mt64_next(&rng) % 3u);
      int32_t clause[3];
      int j, clen = 0;
      for (j = 0; j < width; j++) {
        int32_t var;
        bool dup = false;
        int k;
        do {
          var = 1 + (int32_t)(cf_mt64_next(&rng) % (uint64_t)variables);
          dup = false;
          for (k = 0; k < clen; k++)
            dup = dup || t_lit_var(clause[k]) == var;
        } while (dup);
        clause[clen++] = (cf_mt64_next(&rng) & 1u) ? var : -var;
      }
      pushn(&cnf, clause, (size_t)clen);
    }
    cf_xor_gauss_result_init(&gauss);
    CHECK(cf_analyze_xor_gauss(&cnf, 0, 6, 200000, 0, NULL, &gauss),
          "random %d: analyze", trial);
    {
      const bool brute = brute_sat(&cnf);
      CfIntVec model;
      int status;
      memset(&model, 0, sizeof(model));
      status = solve_cnf(&cnf, variables, &model);
      CHECK((status == CF_RESULT_SAT) == brute,
            "random %d: solver verdict == brute", trial);
      if (status == CF_RESULT_SAT)
        CHECK(assignment_satisfies(&cnf, model.data, model.len),
              "random %d: model satisfies", trial);
      CfIntVec_free(&model);
      if (gauss.inconsistent) {
        inconsistent_cases++;
        CHECK(!brute, "random %d: inconsistent implies brute UNSAT", trial);
      }
    }
    if (gauss.prim_inconsistent) {
      CfXorGaussPrimProofResult built;
      cf_xor_gauss_prim_proof_result_init(&built);
      CHECK(cf_build_xor_gauss_prim_proof(&cnf, NULL, &built),
            "random %d: prim build", trial);
      if (built.proof_available) {
        prim_proved++;
        expect_checked_prim(&cnf, &built, "random prim");
      } else {
        CHECK(built.failure[0] != '\0',
              "random %d: prim unavailable carries a reason", trial);
      }
      cf_xor_gauss_prim_proof_result_free(&built);
    }
    if (gauss.inconsistent) {
      CfGf2TierCResult tierc;
      cf_gf2_tierc_result_init(&tierc);
      CHECK(cf_build_gf2_tierc_certificate(&cnf, NULL, &tierc),
            "random %d: tierc build", trial);
      if (tierc.available) {
        tierc_ok++;
        expect_checked_gf2(&cnf, &tierc, "random tierc");
      }
      cf_gf2_tierc_result_free(&tierc);
    }
    cf_xor_gauss_result_free(&gauss);
    cf_cnf_formula_free(&cnf);
  }
  printf("random_cases: 200 trials, %d inconsistent, %d prim proofs, "
         "%d tierc certs\n",
         inconsistent_cases, prim_proved, tierc_ok);
}

static void deadline_edge_cases(void) {
  CfCnfFormula tri;
  printf("deadline_edge_cases\n");
  {
    static const int32_t c[6][2] = {{1, 2}, {-1, -2}, {1, 3},
                                    {-1, -3}, {2, 3}, {-2, -3}};
    static const size_t lens[6] = {2, 2, 2, 2, 2, 2};
    const int32_t* clauses[6] = {c[0], c[1], c[2], c[3], c[4], c[5]};
    build_formula(&tri, clauses, lens, 6);
  }
  {
    CfXorGaussResult gauss;
    bool cancel = true;
    cf_xor_gauss_result_init(&gauss);
    CHECK(cf_analyze_xor_gauss(&tri, 0, 6, 200000, 1, NULL, &gauss),
          "deadline past: analyze returns");
    CHECK(gauss.blocks == 0 && gauss.prim_blocks == 0 && !gauss.inconsistent &&
              !gauss.prim_inconsistent && gauss.ge_det_visits_prim == 0 &&
              gauss.ge_det_visits_win == 0,
          "deadline past: empty result");
    cf_xor_gauss_result_free(&gauss);
    cf_xor_gauss_result_init(&gauss);
    CHECK(cf_analyze_xor_gauss(&tri, 0, 6, 200000, 0, &cancel, &gauss),
          "cancel: analyze returns");
    CHECK(gauss.blocks == 0 && gauss.prim_blocks == 0 && !gauss.inconsistent,
          "cancel: empty result");
    cf_xor_gauss_result_free(&gauss);
  }
  /* empty / unit edges */
  {
    CfCnfFormula empty;
    CfXorGaussResult gauss;
    cf_cnf_formula_init(&empty);
    cf_xor_gauss_result_init(&gauss);
    CHECK(cf_analyze_xor_gauss(&empty, 0, 6, 200000, 0, NULL, &gauss),
          "empty: analyze");
    CHECK(gauss.blocks == 0 && gauss.prim_blocks == 0 && !gauss.inconsistent,
          "empty: zero counts");
    cf_xor_gauss_result_free(&gauss);
    push1(&empty, 1);
    push1(&empty, -1);
    cf_xor_gauss_result_init(&gauss);
    CHECK(cf_analyze_xor_gauss(&empty, 0, 6, 200000, 0, NULL, &gauss),
          "units: analyze");
    CHECK(!gauss.inconsistent && gauss.prim_blocks == 0,
          "units: no prim equations (%zu)", gauss.prim_blocks);
    cf_xor_gauss_result_free(&gauss);
    cf_cnf_formula_free(&empty);
  }
  /* builder past-deadline shapes */
  {
    CfXorGaussProofOptions past = cf_xor_gauss_proof_options_default();
    CfGf2TierCResult tierc;
    past.deadline_ns = 1;
    cf_gf2_tierc_result_init(&tierc);
    CHECK(cf_build_gf2_tierc_certificate(&tri, &past, &tierc),
          "tierc past: build");
    CHECK(!tierc.available && tierc.deadline_exceeded &&
              strcmp(tierc.failure, "deadline exceeded") == 0,
          "tierc past: shape (%s)", tierc.failure);
    cf_gf2_tierc_result_free(&tierc);
  }
  cf_cnf_formula_free(&tri);
}

/* ---- sparse GF(2) hybrid cross-checks ----
 * Both paths are forced via the threshold override hook (0 = always
 * sparse, INT64_MAX = always dense); the default threshold must
 * reproduce the dense path byte-identically below threshold
 * (including ge_* counters) and the sparse path above it. Rank /
 * inconsistency verdicts must agree everywhere; Tier-C certs built
 * under either forcing must pass cf_check_gf2_dep. */
static void append_xor_eq_clauses(CfCnfFormula* f, const int32_t* vars, int k,
                                  int rhs) {
  const int total = 1 << k;
  int mask, i;
  for (mask = 0; mask < total; mask++) {
    int32_t clause[6];
    int parity = 0;
    for (i = 0; i < k; i++) {
      if ((mask >> i) & 1) parity ^= 1;
      clause[i] = ((mask >> i) & 1) ? -vars[i] : vars[i];
    }
    if (parity == rhs) continue;
    pushn(f, clause, (size_t)k);
  }
}

static void gen_planted(CfCnfFormula* f, uint64_t seed, int nvars, int neqs,
                        int width) {
  CfMt64 rng;
  int32_t* sol;
  int e, i;
  cf_cnf_formula_init(f);
  cf_mt64_seed(&rng, seed);
  sol = (int32_t*)calloc((size_t)nvars + 1, sizeof(int32_t));
  CHECK(sol != NULL, "gen_planted sol alloc");
  if (sol == NULL) return;
  for (i = 1; i <= nvars; i++)
    sol[i] = (int32_t)(cf_mt64_next(&rng) & 1u);
  for (e = 0; e < neqs; e++) {
    int32_t vars[6];
    int rhs = 0;
    for (i = 0; i < width; i++) {
      int32_t v;
      bool dup;
      do {
        int k;
        v = 1 + (int32_t)(cf_mt64_next(&rng) % (uint64_t)nvars);
        dup = false;
        for (k = 0; k < i; k++) dup = dup || vars[k] == v;
      } while (dup);
      vars[i] = v;
      rhs ^= sol[v];
    }
    append_xor_eq_clauses(f, vars, width, rhs);
  }
  free(sol);
}

static void crosscheck_analyze(const CfCnfFormula* cnf, const char* what,
                               bool expect_prim_inconsistent,
                               bool default_expect_sparse) {
  CfXorGaussResult dense, sparse, dflt;
  printf("  crosscheck %s\n", what);
  cf_xor_gauss_sparse_threshold_override_set(INT64_MAX);
  cf_xor_gauss_result_init(&dense);
  CHECK(cf_analyze_xor_gauss(cnf, 0, 6, 200000, 0, NULL, &dense),
        "%s: dense analyze", what);
  cf_xor_gauss_sparse_threshold_override_set(0);
  cf_xor_gauss_result_init(&sparse);
  CHECK(cf_analyze_xor_gauss(cnf, 0, 6, 200000, 0, NULL, &sparse),
        "%s: sparse analyze", what);
  cf_xor_gauss_sparse_threshold_override_set(-1);
  cf_xor_gauss_result_init(&dflt);
  CHECK(cf_analyze_xor_gauss(cnf, 0, 6, 200000, 0, NULL, &dflt),
        "%s: default analyze", what);
  CHECK(dense.prim_blocks > 0, "%s: prim system present (%zu)", what,
        dense.prim_blocks);
  CHECK(dense.prim_inconsistent == expect_prim_inconsistent &&
            sparse.prim_inconsistent == expect_prim_inconsistent &&
            dflt.prim_inconsistent == expect_prim_inconsistent,
        "%s: prim verdicts agree (d=%d s=%d def=%d)", what,
        dense.prim_inconsistent ? 1 : 0, sparse.prim_inconsistent ? 1 : 0,
        dflt.prim_inconsistent ? 1 : 0);
  CHECK(dense.inconsistent == sparse.inconsistent &&
            dense.inconsistent == dflt.inconsistent,
        "%s: inconsistent verdicts agree", what);
  CHECK(dense.prim_rank == sparse.prim_rank &&
            dense.prim_rank == dflt.prim_rank &&
            dense.prim_vars == sparse.prim_vars &&
            dense.prim_vars == dflt.prim_vars &&
            dense.rank == sparse.rank && dense.rank == dflt.rank &&
            dense.blocks == sparse.blocks && dense.blocks == dflt.blocks,
        "%s: ranks/vars agree (prim_rank %zu/%zu/%zu vars %zu/%zu/%zu)", what,
        dense.prim_rank, sparse.prim_rank, dflt.prim_rank, dense.prim_vars,
        sparse.prim_vars, dflt.prim_vars);
  CHECK(dense.ge_sparse_systems == 0 && dense.ge_sparse_aborts == 0,
        "%s: forced dense has no sparse diagnostics", what);
  if (default_expect_sparse) {
    CHECK(sparse.ge_sparse_systems >= 1,
          "%s: forced sparse dispatched (%zu)", what,
          sparse.ge_sparse_systems);
    CHECK(dflt.ge_sparse_systems == sparse.ge_sparse_systems &&
              dflt.ge_rows_touched == sparse.ge_rows_touched &&
              dflt.ge_wordops == sparse.ge_wordops &&
              dflt.ge_row_entries_scanned ==
                  sparse.ge_row_entries_scanned,
          "%s: default above threshold == forced sparse counters", what);
    CHECK(sparse.ge_wordops < dense.ge_wordops / 4,
          "%s: sparse merge visits < dense wordops/4 (%zu vs %zu)", what,
          sparse.ge_wordops, dense.ge_wordops);
  } else {
    CHECK(dflt.ge_sparse_systems == 0 && dflt.ge_sparse_aborts == 0 &&
              dflt.ge_rows_touched == dense.ge_rows_touched &&
              dflt.ge_wordops == dense.ge_wordops &&
              dflt.ge_row_entries_scanned ==
                  dense.ge_row_entries_scanned,
          "%s: default below threshold == dense byte-identical counters",
          what);
    CHECK(sparse.ge_sparse_systems >= 1,
          "%s: forced sparse dispatched under threshold (%zu)", what,
          sparse.ge_sparse_systems);
  }
  cf_xor_gauss_result_free(&dense);
  cf_xor_gauss_result_free(&sparse);
  cf_xor_gauss_result_free(&dflt);
}

static void sparse_crosscheck_cases(void) {
  printf("sparse_crosscheck_cases\n");
  CHECK(cf_xor_gauss_sparse_threshold_default() == (size_t)4194304,
        "sparse default threshold pinned");
  CHECK(cf_xor_gauss_sparse_threshold_override_get() == -1,
        "sparse override starts cleared");
  {
    CfCnfFormula small;
    gen_planted(&small, 0x5eed51ULL, 500, 120, 4);
    crosscheck_analyze(&small, "small consistent (below T)", false, false);
    cf_cnf_formula_free(&small);
  }
  {
    CfCnfFormula medium;
    gen_planted(&medium, 0x5eed52ULL, 3000, 800, 4);
    crosscheck_analyze(&medium, "medium consistent (below T)", false, false);
    /* derived-extraction boundary: with derivation requested the
     * prim system must stay dense even when sparse is forced, and
     * the derived output must equal the dense run exactly. */
    {
      CfXorGaussResult d_der, s_der;
      size_t i;
      cf_xor_gauss_sparse_threshold_override_set(INT64_MAX);
      cf_xor_gauss_result_init(&d_der);
      CHECK(cf_analyze_xor_gauss(&medium, 4096, 6, 200000, 0, NULL, &d_der),
            "derived boundary: dense analyze");
      CHECK(d_der.derived_equations.len > 0,
            "derived boundary: dense derived nonempty (%zu)",
            d_der.derived_equations.len);
      cf_xor_gauss_sparse_threshold_override_set(0);
      cf_xor_gauss_result_init(&s_der);
      CHECK(cf_analyze_xor_gauss(&medium, 4096, 6, 200000, 0, NULL, &s_der),
            "derived boundary: forced-sparse analyze");
      cf_xor_gauss_sparse_threshold_override_set(-1);
      CHECK(s_der.blocks == 0 && s_der.ge_sparse_systems == 0,
            "derived boundary: prim stayed dense (blocks=%zu sparse=%zu)",
            s_der.blocks, s_der.ge_sparse_systems);
      CHECK(s_der.derived_equations.len == d_der.derived_equations.len,
            "derived boundary: derived count equal (%zu vs %zu)",
            s_der.derived_equations.len, d_der.derived_equations.len);
      for (i = 0; i < s_der.derived_equations.len &&
                  i < d_der.derived_equations.len;
           i++) {
        CHECK(s_der.derived_equations.data[i].rhs ==
                  d_der.derived_equations.data[i].rhs &&
              t_clause_equal(&s_der.derived_equations.data[i].vars,
                             &d_der.derived_equations.data[i].vars),
              "derived boundary: equation %zu identical", i);
      }
      cf_xor_gauss_result_free(&d_der);
      cf_xor_gauss_result_free(&s_der);
    }
    cf_cnf_formula_free(&medium);
  }
  {
    CfCnfFormula large;
    gen_planted(&large, 0x5eed53ULL, 20000, 3000, 4);
    crosscheck_analyze(&large, "large consistent (above T)", false, true);
    cf_cnf_formula_free(&large);
  }
  {
    /* inconsistent above T: replicated a^b=0, b^c=0, a^c=1 triangles
     * plus planted width-4 filler over a disjoint var range. */
    CfCnfFormula inc;
    CfMt64 rng;
    int32_t* sol;
    int g, e;
    cf_cnf_formula_init(&inc);
    for (g = 0; g < 800; g++) {
      const int32_t a = 3 * g + 1, b = 3 * g + 2, c = 3 * g + 3;
      const int32_t ab[2] = {a, b};
      const int32_t bc[2] = {b, c};
      const int32_t ac[2] = {a, c};
      append_xor_eq_clauses(&inc, ab, 2, 0);
      append_xor_eq_clauses(&inc, bc, 2, 0);
      append_xor_eq_clauses(&inc, ac, 2, 1);
    }
    cf_mt64_seed(&rng, 0x5eed54ULL);
    sol = (int32_t*)calloc(12401, sizeof(int32_t));
    CHECK(sol != NULL, "inc filler sol alloc");
    if (sol != NULL) {
      int v;
      for (v = 2401; v <= 12400; v++)
        sol[v] = (int32_t)(cf_mt64_next(&rng) & 1u);
      for (e = 0; e < 1000; e++) {
        int32_t vars[4];
        int rhs = 0, i;
        for (i = 0; i < 4; i++) {
          int32_t x;
          bool dup;
          do {
            int k;
            x = 2401 + (int32_t)(cf_mt64_next(&rng) % 10000u);
            dup = false;
            for (k = 0; k < i; k++) dup = dup || vars[k] == x;
          } while (dup);
          vars[i] = x;
          rhs ^= sol[x];
        }
        append_xor_eq_clauses(&inc, vars, 4, rhs);
      }
      free(sol);
    }
    crosscheck_analyze(&inc, "large inconsistent (above T)", true, true);
    {
      CfGf2TierCResult td, ts;
      cf_xor_gauss_sparse_threshold_override_set(INT64_MAX);
      cf_gf2_tierc_result_init(&td);
      CHECK(cf_build_gf2_tierc_certificate(&inc, NULL, &td),
            "inc tierc dense build");
      cf_xor_gauss_sparse_threshold_override_set(0);
      cf_gf2_tierc_result_init(&ts);
      CHECK(cf_build_gf2_tierc_certificate(&inc, NULL, &ts),
            "inc tierc sparse build");
      cf_xor_gauss_sparse_threshold_override_set(-1);
      CHECK(td.prim_inconsistent && ts.prim_inconsistent,
            "inc tierc: prim verdicts agree under both forcings");
      if (td.available) expect_checked_gf2(&inc, &td, "inc tierc dense");
      if (ts.available) expect_checked_gf2(&inc, &ts, "inc tierc sparse");
      CHECK(td.available == ts.available,
            "inc tierc: availability agrees (d=%d s=%d, %s / %s)",
            td.available ? 1 : 0, ts.available ? 1 : 0, td.failure,
            ts.failure);
      cf_gf2_tierc_result_free(&td);
      cf_gf2_tierc_result_free(&ts);
    }
    cf_cnf_formula_free(&inc);
  }
  {
    /* fill-in abort: concentrated width-6 planted system over 2000
     * vars (5000 eqs). Default dispatch attempts sparse, the guard
     * aborts, and the dense redo must reproduce forced-dense
     * verdict and counters exactly. */
    CfCnfFormula conc;
    CfXorGaussResult dflt, dense;
    gen_planted(&conc, 0x5eed55ULL, 2000, 5000, 6);
    cf_xor_gauss_result_init(&dflt);
    CHECK(cf_analyze_xor_gauss(&conc, 0, 6, 200000, 0, NULL, &dflt),
          "fillin abort: default analyze");
    cf_xor_gauss_sparse_threshold_override_set(INT64_MAX);
    cf_xor_gauss_result_init(&dense);
    CHECK(cf_analyze_xor_gauss(&conc, 0, 6, 200000, 0, NULL, &dense),
          "fillin abort: dense analyze");
    cf_xor_gauss_sparse_threshold_override_set(-1);
    CHECK(dflt.ge_sparse_aborts >= 1,
          "fillin abort: guard fired (%zu aborts, sparse systems %zu)",
          dflt.ge_sparse_aborts, dflt.ge_sparse_systems);
    CHECK(dflt.prim_blocks == dense.prim_blocks &&
              dflt.prim_vars == dense.prim_vars &&
              dflt.prim_rank == dense.prim_rank &&
              dflt.prim_inconsistent == dense.prim_inconsistent &&
              !dflt.prim_inconsistent,
          "fillin abort: verdict/rank match dense (rank %zu vs %zu)",
          dflt.prim_rank, dense.prim_rank);
    CHECK(dflt.ge_rows_touched == dense.ge_rows_touched &&
              dflt.ge_wordops == dense.ge_wordops &&
              dflt.ge_row_entries_scanned ==
                  dense.ge_row_entries_scanned,
          "fillin abort: counters identical to dense-only");
    cf_xor_gauss_result_free(&dflt);
    cf_xor_gauss_result_free(&dense);
    cf_cnf_formula_free(&conc);
  }
  {
    /* builders under forced sparse: verdict gates may go sparse,
     * builder artifacts must still check with the checker copies. */
    CfCnfFormula tri, super_sys, zero_cluster;
    {
      static const int32_t c[6][2] = {{1, 2}, {-1, -2}, {1, 3},
                                      {-1, -3}, {2, 3}, {-2, -3}};
      static const size_t lens[6] = {2, 2, 2, 2, 2, 2};
      const int32_t* clauses[6] = {c[0], c[1], c[2], c[3], c[4], c[5]};
      build_formula(&tri, clauses, lens, 6);
    }
    cf_xor_gauss_sparse_threshold_override_set(0);
    {
      CfGf2TierCResult built;
      cf_gf2_tierc_result_init(&built);
      CHECK(cf_build_gf2_tierc_certificate(&tri, NULL, &built),
            "forced-sparse tierc tri: build");
      expect_checked_gf2(&tri, &built, "forced-sparse tierc tri");
      cf_gf2_tierc_result_free(&built);
    }
    cf_xor_gauss_sparse_threshold_override_set(-1);
    make_super_sys(&super_sys);
    cf_xor_gauss_sparse_threshold_override_set(0);
    {
      CfXorGaussSuperProofResult built;
      cf_xor_gauss_super_proof_result_init(&built);
      CHECK(cf_build_xor_gauss_super_proof(&super_sys, NULL, 12, &built),
            "forced-sparse super: build");
      CHECK(built.proof_available && built.super_inconsistent,
            "forced-sparse super: available (%s)", built.failure);
      if (built.proof_available) {
        bool io_ok = true;
        CfLrupResult check = check_text(&super_sys, built.text,
                                        built.text_len, &io_ok);
        CHECK(io_ok && check.ok && check.refuted,
              "forced-sparse super: text checks (%s)", check.message);
      }
      cf_xor_gauss_super_proof_result_free(&built);
    }
    {
      CfGf2TierCResult built;
      cf_gf2_tierc_result_init(&built);
      CHECK(cf_build_gf2_tierc_certificate(&super_sys, NULL, &built),
            "forced-sparse tierc super: build");
      expect_checked_gf2(&super_sys, &built, "forced-sparse tierc super");
      cf_gf2_tierc_result_free(&built);
    }
    cf_xor_gauss_sparse_threshold_override_set(-1);
    make_zero_cluster(&zero_cluster);
    cf_xor_gauss_sparse_threshold_override_set(0);
    {
      CfXorGaussPrimProofResult built;
      cf_xor_gauss_prim_proof_result_init(&built);
      CHECK(cf_build_xor_gauss_prim_proof(&zero_cluster, NULL, &built),
            "forced-sparse prim zero: build");
      expect_checked_prim(&zero_cluster, &built, "forced-sparse prim zero");
      cf_xor_gauss_prim_proof_result_free(&built);
    }
    cf_xor_gauss_sparse_threshold_override_set(-1);
    cf_cnf_formula_free(&tri);
    cf_cnf_formula_free(&super_sys);
    cf_cnf_formula_free(&zero_cluster);
  }
  CHECK(cf_xor_gauss_sparse_threshold_override_get() == -1,
        "sparse override restored to default");
}

/* ---- allocator-failure sweep over analyze ---- */
static uint64_t g_calls = 0;
static uint64_t g_fail_at = 0;
static int g_fired = 0;
static int inject_fail_now(void) {
  ++g_calls;
  if (g_fail_at != 0 && g_calls == g_fail_at) {
    g_fired = 1;
    return 1;
  }
  return 0;
}
static void* t_malloc(size_t n) { return inject_fail_now() ? NULL : malloc(n); }
static void* t_calloc(size_t a, size_t b) {
  return inject_fail_now() ? NULL : calloc(a, b);
}
static void* t_realloc(void* p, size_t n) {
  return inject_fail_now() ? NULL : realloc(p, n);
}

static void oom_cases(void) {
  CfCnfFormula super_sys;
  CfXorGaussResult result;
  void* (*real_malloc)(size_t) = cfp_malloc;
  void* (*real_calloc)(size_t, size_t) = cfp_calloc;
  void* (*real_realloc)(void*, size_t) = cfp_realloc;
  uint64_t total, n;
  printf("oom_cases\n");
  make_super_sys(&super_sys);
  g_calls = 0;
  g_fail_at = 0;
  g_fired = 0;
  cfp_malloc = t_malloc;
  cfp_calloc = t_calloc;
  cfp_realloc = t_realloc;
  cf_xor_gauss_result_init(&result);
  CHECK(cf_analyze_xor_gauss(&super_sys, 0, 6, 200000, 0, NULL, &result),
        "oom clean counting run succeeds");
  total = g_calls;
  cfp_malloc = real_malloc;
  cfp_calloc = real_calloc;
  cfp_realloc = real_realloc;
  CHECK(result.blocks == 4, "oom clean run blocks==4");
  cf_xor_gauss_result_free(&result);
  CHECK(total > 0, "oom clean run allocated (%llu calls)",
        (unsigned long long)total);
  for (n = 1; n <= total; n++) {
    bool ok;
    g_calls = 0;
    g_fail_at = n;
    g_fired = 0;
    cfp_malloc = t_malloc;
    cfp_calloc = t_calloc;
    cfp_realloc = t_realloc;
    cf_xor_gauss_result_init(&result);
    ok = cf_analyze_xor_gauss(&super_sys, 0, 6, 200000, 0, NULL, &result);
    cfp_malloc = real_malloc;
    cfp_calloc = real_calloc;
    cfp_realloc = real_realloc;
    if (g_fired)
      CHECK(!ok, "injected failure %llu consumed as false",
            (unsigned long long)n);
    cf_xor_gauss_result_free(&result);
  }
  g_fail_at = 0;
  cf_cnf_formula_free(&super_sys);
}

int main(void) {
  hand_prim_cases();
  super_cases();
  tierc_cases();
  derived_cases();
  deadline_edge_cases();
  random_super_cases();
  random_cases();
  sparse_crosscheck_cases();
  oom_cases();
  printf("test_cf_xor_gauss: %d checks, %d failures\n", checks, fails);
  return fails != 0;
}
