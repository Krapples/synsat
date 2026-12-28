/* test_cf_proof.c - Phase 5 proof-recording tests (cf_solver DRUP +
 * chunked LRUP via cfcert cf_lrup_log).
 *
 * Verification strategy (cfull-only link): this binary links cfull_lib
 * alone -- cfull_lib compiles cf_lrup_log.c/cf_util.c itself (see
 * cfull/CMakeLists.txt), so the cfcert checker TUs (cf_lrup.c/cf_cnf.c)
 * are NOT linked here (cf_cnf.c defines the cfp_* allocator globals
 * cf_solver.c also defines; combining both libraries in one binary is
 * the documented pre-existing constraint). In-memory semantics are
 * therefore replayed by the small independent checkers below:
 *   - DRUP: RUP replay (negated lemma + unit propagation to conflict,
 *     deletions by literal-set match) -- the generated DRUP lemmas are
 *     all RUP clauses;
 *   - LRUP: hint replay (negate the lemma, walk hints in order: each
 *     hint clause must unit-imply or, last, conflict), plus the
 *     cfcert text roundtrip (cf_read_lrup_steps + cf_lrup_log_equal)
 *     and binary chunk-concatenation equality.
 * External parity (C proofs accepted by the C++ drup_check/lrup_check
 * and by the CF checker executables) is gated outside CTest; see the
 * Phase 5 report. Zero-hint LRUP additions (import_clause) are
 * externally-derived by contract and are appended without a check.
 * The PHP(8,7) GC case additionally verifies its text proof with the
 * cf_xgchk_* renamed checker copy compiled into cfull_lib (13B #18b;
 * same pattern as test_cf_inprocess.c).
 *
 * Coverage: DRUP/LRUP roundtrips on php(4,3) (also shrink-on),
 * deterministic PHP(8,7) GC-through-LRUP (13B #18b), root
 * unit derivations, assumption lemmas + last_core_reference (DRUP and
 * LRUP), poison-guard enablement, weakening + import_clause APIs and
 * their refusals, SAT/UNKNOWN write behavior, recording-off stats
 * equivalence, randomized small CNFs vs brute force, and an
 * OOM fail-safe sweep (cfp_* injection; cf_lrup_log internals use raw
 * malloc in cfcert and are covered by the false-return -> terminal
 * path, not by injection).
 */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L /* link/symlink declarations under -std=c17 */
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cf_solver.h"
#include "cf_lrup_log.h"
#include "cf_symmetry.h" /* cf_dump_guard_overwrite (Phase 13 PF1) */

/* Renamed LRUP checker copy in cfull_lib (cf_xgchk_*; see
 * cfull/CMakeLists.txt): declared here directly because cf_lrup.h
 * was already included (unrenamed) via cf_lrup_log.h above. Used by
 * the PHP(8,7) GC-through-LRUP case (13B follow-up #18b), mirroring
 * test_cf_inprocess.c's checker usage. */
extern CfLrupResult cf_xgchk_check_lrup(const CfCnf* cnf, FILE* proof,
                                        const CfClauseRef* required,
                                        size_t n_required, CfDeadline deadline);
extern void cf_xgchk_lrup_result_init(CfLrupResult* result);

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

static int g_checks = 0;
static int g_fails = 0;
#define CHECK(cond, ...)                                                     \
  do {                                                                       \
    ++g_checks;                                                              \
    if (!(cond)) {                                                           \
      ++g_fails;                                                             \
      printf("  FAIL %s:%d: ", __FILE__, __LINE__);                           \
      printf(__VA_ARGS__);                                                   \
      printf("\n");                                                          \
    }                                                                        \
  } while (0)

/* ---------- tiny clause database + replay ---------- */
typedef struct {
  int32_t* lits;
  size_t n;
  bool deleted;
} TClause;
typedef struct {
  TClause* in;
  size_t n_in, cap_in;
  TClause* add;
  size_t n_add, cap_add;
  int32_t maxvar;
} TDb;

static void db_init(TDb* db) { memset(db, 0, sizeof(*db)); }
static bool db_push(TClause** arr, size_t* len, size_t* cap, const int32_t* lits,
                    size_t n) {
  if (*len >= *cap) {
    size_t grown = *cap != 0 ? *cap * 2 : 16;
    TClause* next = (TClause*)realloc(*arr, grown * sizeof(TClause));
    if (next == NULL) return false;
    *arr = next;
    *cap = grown;
  }
  TClause* c = &(*arr)[*len];
  c->lits = (int32_t*)malloc((n != 0 ? n : 1) * sizeof(int32_t));
  if (c->lits == NULL) return false;
  if (n > 0) memcpy(c->lits, lits, n * sizeof(int32_t));
  c->n = n;
  c->deleted = false;
  (*len)++;
  return true;
}
static bool db_add_input(TDb* db, const int32_t* lits, size_t n) {
  if (!db_push(&db->in, &db->n_in, &db->cap_in, lits, n)) return false;
  for (size_t i = 0; i < n; i++) {
    int32_t v = lits[i] < 0 ? -lits[i] : lits[i];
    if (v > db->maxvar) db->maxvar = v;
  }
  return true;
}
static bool db_add_addition(TDb* db, const int32_t* lits, size_t n) {
  return db_push(&db->add, &db->n_add, &db->cap_add, lits, n);
}
static void db_free(TDb* db) {
  for (size_t i = 0; i < db->n_in; i++) free(db->in[i].lits);
  for (size_t i = 0; i < db->n_add; i++) free(db->add[i].lits);
  free(db->in);
  free(db->add);
  db_init(db);
}
static TClause* db_resolve(TDb* db, int64_t ref) {
  if (ref > 0) {
    if ((uint64_t)ref > db->n_in) return NULL;
    return &db->in[ref - 1];
  }
  if (ref < 0) {
    uint64_t idx = (uint64_t)(-ref);
    if (idx == 0 || idx > db->n_add) return NULL;
    return &db->add[idx - 1];
  }
  return NULL;
}
static int8_t* db_new_assignment(TDb* db, const int32_t* extra, size_t n_extra) {
  int32_t top = db->maxvar;
  for (size_t i = 0; i < n_extra; i++) {
    int32_t v = extra[i] < 0 ? -extra[i] : extra[i];
    if (v > top) top = v;
  }
  int8_t* val = (int8_t*)calloc((size_t)top + 2, 1);
  return val;
}
/* Assign every lemma literal false; false on contradiction. */
static bool assign_negated(int8_t* val, const int32_t* lemma, size_t n) {
  for (size_t i = 0; i < n; i++) {
    int32_t var = lemma[i] < 0 ? -lemma[i] : lemma[i];
    int8_t want = lemma[i] > 0 ? -1 : 1;
    if (val[var] == -want && val[var] != 0) return false;
    val[var] = want;
  }
  return true;
}
static int lit_state(const int8_t* val, int32_t lit) {
  int32_t var = lit < 0 ? -lit : lit;
  int8_t v = val[var];
  if (v == 0) return 0;
  return (lit > 0 ? v > 0 : v < 0) ? 1 : -1;
}
/* Unit-propagate over the whole DB; true when a conflict is reached. */
static bool db_propagate_conflict(TDb* db, int8_t* val) {
  bool changed = true;
  while (changed) {
    changed = false;
    for (int pass = 0; pass < 2; pass++) {
      TClause* arr = pass == 0 ? db->in : db->add;
      size_t cnt = pass == 0 ? db->n_in : db->n_add;
      for (size_t i = 0; i < cnt; i++) {
        TClause* c = &arr[i];
        if (c->deleted) continue;
        int unassigned = 0;
        int32_t last_unassigned = 0;
        bool satisfied = false;
        for (size_t j = 0; j < c->n; j++) {
          int st = lit_state(val, c->lits[j]);
          if (st > 0) { satisfied = true; break; }
          if (st == 0) { unassigned++; last_unassigned = c->lits[j]; }
        }
        if (satisfied) continue;
        if (unassigned == 0) return true; /* conflict (incl. empty clause) */
        if (unassigned == 1) {
          int32_t var = last_unassigned < 0 ? -last_unassigned : last_unassigned;
          val[var] = last_unassigned > 0 ? 1 : -1;
          changed = true;
        }
      }
    }
  }
  return false;
}
static bool db_rup(TDb* db, const int32_t* lemma, size_t n) {
  int8_t* val = db_new_assignment(db, lemma, n);
  if (val == NULL) return false;
  bool ok = !assign_negated(val, lemma, n);
  if (!ok) ok = db_propagate_conflict(db, val);
  free(val);
  return ok;
}
static bool clause_set_equal(const int32_t* a, size_t na, const int32_t* b,
                             size_t nb) {
  if (na != nb) return false;
  for (size_t i = 0; i < na; i++) {
    bool found = false;
    for (size_t j = 0; j < nb; j++)
      if (b[j] == a[i]) { found = true; break; }
    if (!found) return false;
  }
  return true;
}
static bool db_delete_by_literals(TDb* db, const int32_t* lits, size_t n) {
  for (int pass = 0; pass < 2; pass++) {
    TClause* arr = pass == 0 ? db->in : db->add;
    size_t cnt = pass == 0 ? db->n_in : db->n_add;
    for (size_t i = 0; i < cnt; i++) {
      if (!arr[i].deleted && clause_set_equal(arr[i].lits, arr[i].n, lits, n)) {
        arr[i].deleted = true;
        return true;
      }
    }
  }
  return false;
}

/* ---------- formulas ---------- */
typedef struct {
  int32_t lits[16];
  int n;
} TC;
typedef struct {
  TC c[512];
  size_t n;
  int vars;
} TFormula;
static void tf_add(TFormula* f, const int32_t* lits, int n) {
  TC* c = &f->c[f->n++];
  c->n = n;
  for (int i = 0; i < n; i++) {
    c->lits[i] = lits[i];
    int32_t v = lits[i] < 0 ? -lits[i] : lits[i];
    if (v > f->vars) f->vars = v;
  }
}
static void tf_php(TFormula* f, int pigeons, int holes) {
  memset(f, 0, sizeof(*f));
  for (int p = 0; p < pigeons; p++) {
    int32_t lits[16];
    for (int h = 0; h < holes; h++) lits[h] = p * holes + h + 1;
    tf_add(f, lits, holes);
  }
  for (int h = 0; h < holes; h++)
    for (int p1 = 0; p1 < pigeons; p1++)
      for (int p2 = p1 + 1; p2 < pigeons; p2++) {
        int32_t lits[2] = {-(p1 * holes + h + 1), -(p2 * holes + h + 1)};
        tf_add(f, lits, 2);
      }
}
static void tf_of(TFormula* f, const int32_t* flat, size_t rows, int width) {
  memset(f, 0, sizeof(*f));
  for (size_t r = 0; r < rows; r++) {
    const int32_t* row = flat + r * (size_t)width;
    int n = 0;
    while (n < width && row[n] != 0) n++;
    tf_add(f, row, n);
  }
}
/* Brute-force verdict: 1 SAT, 0 UNSAT. */
static int tf_brute(const TFormula* f) {
  int vars = f->vars;
  uint64_t total = 1ULL << vars;
  for (uint64_t mask = 0; mask < total; mask++) {
    bool all = true;
    for (size_t ci = 0; ci < f->n && all; ci++) {
      bool sat = false;
      for (int j = 0; j < f->c[ci].n; j++) {
        int32_t lit = f->c[ci].lits[j];
        int var = (lit < 0 ? -lit : lit) - 1;
        bool on = ((mask >> var) & 1ULL) != 0;
        if ((lit > 0 && on) || (lit < 0 && !on)) { sat = true; break; }
      }
      if (!sat) all = false;
    }
    if (all) return 1;
  }
  return 0;
}

/* ---------- solver helpers ---------- */
static CfSolver* make_solver(int mode /*0 none,1 drup,2 lrup*/, bool shrink) {
  CfOptions o = cf_options_library_default();
  o.reduce_policy = CF_RED_CADICAL;
  o.restart_policy = CF_RST_GEOMETRIC;
  o.mode_switching = 1;
  o.mode_focused_vmtf = 0;
  o.first_mode_phase_conflicts = 5000;
  o.binary_strengthening.max_size = 0;
  o.clause_shrinking = shrink ? 1 : 0;
  CfSolver* s = cf_new();
  if (s == NULL) return NULL;
  if (cf_configure(s, &o) != CF_OK) {
    cf_free(s);
    return NULL;
  }
  if (mode == 1) {
    if (cf_set_proof_enabled(s, true) != CF_OK) { cf_free(s); return NULL; }
  } else if (mode == 2) {
    if (cf_enable_lrup(s) != CF_OK) { cf_free(s); return NULL; }
  }
  if (mode != 0) cf_set_proof_timing(s, true);
  return s;
}
static void add_formula(CfSolver* s, const TFormula* f, TDb* db) {
  for (size_t i = 0; i < f->n; i++) {
    if (db != NULL) CHECK(db_add_input(db, f->c[i].lits, (size_t)f->c[i].n),
                          "db_add_input php");
    int r = cf_add_clause(s, f->c[i].lits, (size_t)f->c[i].n);
    CHECK(r == 0 || r == 1, "cf_add_clause rc=%d clause %zu", r, i);
  }
}
static FILE* test_tmpfile(const char* name) {
  FILE* out = NULL;
#if defined(_WIN32)
  if (fopen_s(&out, name, "w+b") != 0) out = NULL;
#else
  out = fopen(name, "w+b");
#endif
  return out;
}

/* ---------- DRUP text parse + replay ---------- */
typedef struct {
  int32_t* lits;
  size_t n;
  bool deletion;
} TStep;
static bool parse_drup_text(FILE* in, TStep** out_steps, size_t* out_n) {
  *out_steps = NULL;
  *out_n = 0;
  size_t cap = 0;
  char line[65536];
  rewind(in);
  while (fgets(line, sizeof(line), in) != NULL) {
    char* p = line;
    bool deletion = false;
    TStep step;
    memset(&step, 0, sizeof(step));
    while (*p == ' ' || *p == '\t') p++;
    if (*p == 'd' && (p[1] == ' ' || p[1] == '\t')) { deletion = true; p++; }
    step.deletion = deletion;
    for (;;) {
      char* end = NULL;
      long v = strtol(p, &end, 10);
      if (end == p) break;
      p = end;
      if (v == 0) break;
      step.lits = (int32_t*)realloc(step.lits, (step.n + 1) * sizeof(int32_t));
      if (step.lits == NULL) return false;
      step.lits[step.n++] = (int32_t)v;
    }
    if (*out_n >= cap) {
      size_t grown = cap != 0 ? cap * 2 : 32;
      TStep* next = (TStep*)realloc(*out_steps, grown * sizeof(TStep));
      if (next == NULL) { free(step.lits); return false; }
      *out_steps = next;
      cap = grown;
    }
    (*out_steps)[(*out_n)++] = step;
  }
  return true;
}
static void free_tsteps(TStep* steps, size_t n) {
  for (size_t i = 0; i < n; i++) free(steps[i].lits);
  free(steps);
}
static bool replay_drup(TDb* db, const TStep* steps, size_t n_steps) {
  for (size_t i = 0; i < n_steps; i++) {
    if (steps[i].deletion) {
      if (!db_delete_by_literals(db, steps[i].lits, steps[i].n)) return false;
    } else {
      if (!db_rup(db, steps[i].lits, steps[i].n)) return false;
      if (!db_add_addition(db, steps[i].lits, steps[i].n)) return false;
    }
  }
  return true;
}

/* ---------- LRUP hint replay ---------- */
static bool replay_lrup_log(TDb* db, const CfLrupLog* log, size_t* n_unit_steps) {
  CfLrupLogIter iter;
  cf_lrup_log_iter_init(&iter, log);
  CfLrupStep step;
  bool ok = true;
  size_t units = 0;
  while (ok && cf_lrup_log_iter_next(&iter, &step)) {
    if (step.deletion != 0) {
      TClause* c = db_resolve(db, step.deletion);
      if (c == NULL) { ok = false; break; }
      c->deleted = true;
      continue;
    }
    if (step.n_literals == 1 && step.n_hints >= 2) units++;
    if (step.n_hints == 0 && step.n_literals > 0) {
      /* import_clause step: externally derived, append unchecked. */
      if (!db_add_addition(db, step.literals, step.n_literals)) ok = false;
      continue;
    }
    int8_t* val = db_new_assignment(db, step.literals, step.n_literals);
    if (val == NULL) { ok = false; break; }
    bool contra = !assign_negated(val, step.literals, step.n_literals);
    bool conflict = contra;
    if (!contra) {
      for (size_t h = 0; h < step.n_hints && ok; h++) {
        TClause* hc = db_resolve(db, step.hints[h]);
        if (hc == NULL) { ok = false; break; }
        int trues = 0, unassigned = 0;
        int32_t last_unassigned = 0;
        for (size_t j = 0; j < hc->n; j++) {
          int st = lit_state(val, hc->lits[j]);
          if (st > 0) trues++;
          else if (st == 0) { unassigned++; last_unassigned = hc->lits[j]; }
        }
        if (trues > 0) { ok = false; break; }
        if (unassigned == 1) {
          int32_t var = last_unassigned < 0 ? -last_unassigned : last_unassigned;
          val[var] = last_unassigned > 0 ? 1 : -1;
        } else if (unassigned == 0) {
          if (h != step.n_hints - 1) { ok = false; break; }
          conflict = true;
        } else {
          ok = false;
          break;
        }
      }
      if (ok && !conflict && step.n_hints > 0) ok = false;
    }
    free(val);
    if (!ok) break;
    if (!db_add_addition(db, step.literals, step.n_literals)) ok = false;
  }
  if (iter.error) ok = false;
  cf_lrup_log_iter_free(&iter);
  if (n_unit_steps != NULL) *n_unit_steps = units;
  return ok;
}

/* Independent sign-varint decode for the standalone binary LRUP
 * framing checks (2*v / 2*(-(v+1))+3, LEB128). */
static bool read_test_varint(const unsigned char* data, size_t size, size_t* at,
                             int64_t* out) {
  uint64_t enc = 0;
  int shift = 0;
  for (;;) {
    if (*at >= size) return false;
    unsigned char byte = data[(*at)++];
    if (shift >= 63 && !(shift == 63 && byte <= 1)) return false;
    enc |= (uint64_t)(byte & 127) << shift;
    if (byte < 128) break;
    shift += 7;
  }
  uint64_t magnitude = enc >> 1;
  *out = (enc & 1) ? -(int64_t)magnitude : (int64_t)magnitude;
  return true;
}

/* ---------- cases ---------- */
static void test_drup_php(bool shrink) {
  printf("test_drup_php43 shrink=%d\n", shrink ? 1 : 0);
  TFormula f;
  tf_php(&f, 4, 3);
  TDb db;
  db_init(&db);
  CfSolver* s = make_solver(1, shrink);
  CHECK(s != NULL, "make_solver drup");
  if (s == NULL) return;
  add_formula(s, &f, &db);
  int r = cf_solve(s);
  CHECK(r == CF_RESULT_UNSAT, "drup php verdict %d", r);
  CHECK(s->stats.learned > 0, "drup php learned %llu",
        (unsigned long long)s->stats.learned);
  CHECK(s->stats.proof_record_ns > 0, "drup php proof_record_ns populated");
  CHECK(s->proof_steps_len ==
            (size_t)(s->stats.learned + s->proof_extra + s->proof_deletions),
        "drup step accounting len=%zu learned=%llu extra=%llu del=%llu",
        s->proof_steps_len, (unsigned long long)s->stats.learned,
        (unsigned long long)s->proof_extra, (unsigned long long)s->proof_deletions);
  FILE* out = test_tmpfile("cf_proof_drup.tmp");
  CHECK(out != NULL, "tmpfile drup");
  if (out != NULL) {
    CHECK(cf_write_drup(out, s), "cf_write_drup");
    TStep* steps = NULL;
    size_t n_steps = 0;
    CHECK(parse_drup_text(out, &steps, &n_steps), "parse drup text");
    fclose(out);
    remove("cf_proof_drup.tmp");
    CHECK(n_steps == s->proof_steps_len, "parsed %zu steps vs %zu", n_steps,
          s->proof_steps_len);
    CHECK(n_steps > 0 && steps[n_steps - 1].n == 0 && !steps[n_steps - 1].deletion,
          "last DRUP step is the empty clause");
    CHECK(replay_drup(&db, steps, n_steps), "DRUP RUP replay");
    free_tsteps(steps, n_steps);
  }
  /* take_drup_steps transfers and disables. */
  size_t before_take = s->proof_steps_len;
  CfDrupStep* taken = NULL;
  size_t taken_n = 0;
  CHECK(cf_take_drup_steps(s, &taken, &taken_n), "take_drup_steps");
  CHECK(!cf_proof_enabled(s), "proof disabled after take");
  CHECK(taken_n == before_take && taken != NULL, "taken array %zu vs %zu", taken_n,
        before_take);
  {
    TDb db2;
    db_init(&db2);
    for (size_t i = 0; i < f.n; i++) db_add_input(&db2, f.c[i].lits, (size_t)f.c[i].n);
    bool ok = true;
    for (size_t i = 0; i < taken_n && ok; i++) {
      if (taken[i].deletion)
        ok = db_delete_by_literals(&db2, taken[i].literals.data,
                                   taken[i].literals.len);
      else {
        ok = db_rup(&db2, taken[i].literals.data, taken[i].literals.len) &&
             db_add_addition(&db2, taken[i].literals.data, taken[i].literals.len);
      }
    }
    CHECK(ok, "taken DRUP steps replay");
    db_free(&db2);
  }
  cf_free_drup_steps(taken, taken_n);
  cf_free(s);
  db_free(&db);
}

static void test_lrup_php(bool shrink) {
  printf("test_lrup_php43 shrink=%d\n", shrink ? 1 : 0);
  TFormula f;
  tf_php(&f, 4, 3);
  TDb db;
  db_init(&db);
  CfSolver* s = make_solver(2, shrink);
  CHECK(s != NULL, "make_solver lrup");
  if (s == NULL) return;
  add_formula(s, &f, &db);
  int r = cf_solve(s);
  CHECK(r == CF_RESULT_UNSAT, "lrup php verdict %d", r);
  CHECK(s->stats.proof_record_ns > 0, "lrup php proof_record_ns populated");
  CHECK(cf_last_core_reference(s) < 0, "plain UNSAT last_core_reference < 0 (%lld)",
        (long long)cf_last_core_reference(s));
  char err[256] = "";
  FILE* text_out = test_tmpfile("cf_proof_lrup.tmp");
  FILE* bin_out = test_tmpfile("cf_proof_lrup.lratb");
  CHECK(text_out != NULL && bin_out != NULL, "tmpfiles lrup");
  bool wrote_text = text_out != NULL && cf_write_lrup(text_out, s, err, sizeof(err));
  CHECK(wrote_text, "cf_write_lrup err=%s", err);
  bool wrote_bin =
      bin_out != NULL && cf_write_lrup_binary(bin_out, s, err, sizeof(err));
  CHECK(wrote_bin, "cf_write_lrup_binary err=%s", err);
  CfLrupLog log;
  cf_lrup_log_init(&log);
  CHECK(cf_take_lrup_refutation(s, &log, err, sizeof(err)), "take_lrup_refutation %s",
        err);
  CHECK(!cf_lrup_enabled(s), "lrup disabled after take");
  CHECK(cf_lrup_log_size(&log) > 0, "lrup log nonempty");
  CHECK(!cf_lrup_log_last_is_deletion(&log), "lrup log ends in addition");
  /* Text roundtrip through cfcert's reader/parser. */
  if (text_out != NULL) {
    CfLrupLog log2;
    cf_lrup_log_init(&log2);
    fflush(text_out);
    rewind(text_out);
    CHECK(cf_read_lrup_steps(text_out, cf_input_clause_count(s), -1, &log2, err,
                             sizeof(err)),
          "cf_read_lrup_steps %s", err);
    CHECK(cf_lrup_log_equal(&log, &log2), "LRUP text roundtrip equal");
    /* Hint replay on the roundtripped log. */
    CHECK(replay_lrup_log(&db, &log2, NULL), "LRUP hint replay (text log)");
    cf_lrup_log_free(&log2);
    fclose(text_out);
    remove("cf_proof_lrup.tmp");
  }
  /* Binary file == standalone absolute-ID framing of the taken log
   * (parsed independently here: 'a' id lits 0 hints 0 / 'd' id 0,
   * sign-varints, ids via cf_lrup_clause_id). */
  if (bin_out != NULL) {
    fflush(bin_out);
    CHECK(fseek(bin_out, 0, SEEK_END) == 0, "bin seek end");
    long bin_len = ftell(bin_out);
    CHECK(fseek(bin_out, 0, SEEK_SET) == 0, "bin seek set");
    CHECK(bin_len > 0, "binary proof nonempty");
    unsigned char* bytes =
        (unsigned char*)malloc(bin_len > 0 ? (size_t)bin_len : 1);
    CHECK(bytes != NULL &&
              fread(bytes, 1, (size_t)(bin_len > 0 ? bin_len : 0), bin_out) ==
                  (size_t)(bin_len > 0 ? bin_len : 0),
          "read binary proof");
    if (bytes != NULL && bin_len > 0) {
      CfLrupLogIter iter;
      cf_lrup_log_iter_init(&iter, &log);
      CfLrupStep step;
      size_t at = 0;
      size_t total = (size_t)bin_len;
      uint64_t last_id = cf_input_clause_count(s);
      bool same = true;
      while (same && cf_lrup_log_iter_next(&iter, &step)) {
        if (step.deletion != 0) {
          int64_t deleted = 0;
          int64_t zero = -1;
          same = at < total && bytes[at++] == (unsigned char)'d';
          same = same && read_test_varint(bytes, total, &at, &deleted) &&
                 deleted == (int64_t)cf_lrup_clause_id(cf_input_clause_count(s),
                                                       step.deletion);
          same = same && read_test_varint(bytes, total, &at, &zero) && zero == 0;
        } else {
          last_id++;
          int64_t id = 0;
          same = at < total && bytes[at++] == (unsigned char)'a';
          same = same && read_test_varint(bytes, total, &at, &id) &&
                 id == (int64_t)last_id;
          for (size_t j = 0; same && j < step.n_literals; j++) {
            int64_t lit = 0;
            same = read_test_varint(bytes, total, &at, &lit) &&
                   lit == step.literals[j];
          }
          int64_t zero = -1;
          same = same && read_test_varint(bytes, total, &at, &zero) && zero == 0;
          for (size_t j = 0; same && j < step.n_hints; j++) {
            int64_t hint = 0;
            same = read_test_varint(bytes, total, &at, &hint) &&
                   hint == (int64_t)cf_lrup_clause_id(cf_input_clause_count(s),
                                                      step.hints[j]);
          }
          zero = -1;
          same = same && read_test_varint(bytes, total, &at, &zero) && zero == 0;
        }
      }
      if (iter.error) same = false;
      cf_lrup_log_iter_free(&iter);
      CHECK(same && at == total, "binary proof framing matches log (at=%zu total=%zu)",
            at, total);
    }
    free(bytes);
    fclose(bin_out);
    remove("cf_proof_lrup.lratb");
  }
  cf_lrup_log_free(&log);
  cf_free(s);
  db_free(&db);
}

/* Deterministic garbage-collection fixture (13B follow-up #18b,
 * transliterated from the deleted C++ tests/test_solver_options.cpp
 * GC section at cea7a27): PHP(8,7) has only 204 base clauses, so the
 * thousands of learned clauses deleted during search inevitably push
 * the dead payload past the collection threshold (collection is
 * threshold-driven: dead payload >= total/4). The LRUP proof must
 * still check and refute: collection remaps clause IDs/LRUP
 * references, so a valid proof here proves references survive
 * compaction, not just deletion. Options deliberately differ from
 * make_solver: the library-default LBD reduce policy honors
 * reduce_interval=4 (cf_configure ignores the interval for
 * Cadical/Kissat), matching the C++ Solver{} fixture. */
static void test_lrup_php87_gc(void) {
  printf("test_lrup_php87_gc (PHP(8,7) GC through LRUP)\n");
  TFormula f;
  TDb db;
  CfOptions o;
  CfSolver* s;
  uint64_t conflicts, learned, gc;
  int r;
  char err[256] = "";
  FILE* out;
  CfCnf cnf;
  const int32_t* ptrs[512];
  size_t lens[512];
  size_t i;
  CfLrupResult check;
  CfLrupLog log;

  tf_php(&f, 8, 7);
  db_init(&db);
  o = cf_options_library_default();
  o.reduce_interval = 4;
  s = cf_new();
  CHECK(s != NULL, "php87-gc cf_new");
  if (s == NULL) return;
  if (cf_configure(s, &o) != CF_OK) {
    CHECK(0, "php87-gc configure");
    cf_free(s);
    db_free(&db);
    return;
  }
  if (cf_enable_lrup(s) != CF_OK) {
    CHECK(0, "php87-gc enable_lrup (before clauses)");
    cf_free(s);
    db_free(&db);
    return;
  }
  add_formula(s, &f, &db);
  r = cf_solve(s);
  conflicts = s->stats.conflicts;
  learned = s->stats.learned;
  gc = s->stats.garbage_collections;
  printf("  php87-gc: conflicts=%llu learned=%llu garbage_collections=%llu\n",
         (unsigned long long)conflicts, (unsigned long long)learned,
         (unsigned long long)gc);
  CHECK(r == CF_RESULT_UNSAT, "php87-gc verdict %d", r);
  CHECK(gc > 0, "php87-gc fixture should compact the solver (garbage collection) "
                "gc=%llu",
        (unsigned long long)gc);

  /* Text proof checked by the renamed cf_xgchk_* checker copy
   * (ok + refuted + deletions > 0, mirroring the C++ check_lrup). */
  cf_cnf_init(&cnf);
  for (i = 0; i < f.n; i++) {
    ptrs[i] = f.c[i].lits;
    lens[i] = (size_t)f.c[i].n;
  }
  CHECK(cf_cnf_from_clauses(ptrs, lens, f.n, -1, &cnf), "php87-gc checker CNF build");
  out = test_tmpfile("cf_proof_lrup_gc.tmp");
  CHECK(out != NULL, "php87-gc tmpfile");
  cf_xgchk_lrup_result_init(&check);
  if (out != NULL) {
    CHECK(cf_write_lrup(out, s, err, sizeof(err)), "php87-gc write_lrup %s", err);
    rewind(out);
    check = cf_xgchk_check_lrup(&cnf, out, NULL, 0, CF_NO_DEADLINE);
    printf("  php87-gc checker: ok=%d refuted=%d lemmas=%zu deletions=%zu\n",
           check.ok ? 1 : 0, check.refuted ? 1 : 0, check.lemmas, check.deletions);
    CHECK(check.ok && check.refuted && check.deletions > 0,
          "php87-gc LRUP must preserve references through garbage collection "
          "ok=%d refuted=%d deletions=%zu (%s)",
          check.ok ? 1 : 0, check.refuted ? 1 : 0, check.deletions, check.message);
    fclose(out);
    remove("cf_proof_lrup_gc.tmp");
  }
  cf_cnf_free(&cnf);

  /* Taken log re-verified by this file's independent hint replay
   * (deletion references must resolve through compaction). */
  cf_lrup_log_init(&log);
  CHECK(cf_take_lrup_refutation(s, &log, err, sizeof(err)), "php87-gc take %s", err);
  CHECK(cf_lrup_log_size(&log) > 0, "php87-gc log nonempty");
  CHECK(!cf_lrup_log_last_is_deletion(&log), "php87-gc log ends in addition");
  CHECK(replay_lrup_log(&db, &log, NULL), "php87-gc LRUP hint replay");
  cf_lrup_log_free(&log);
  cf_free(s);
  db_free(&db);
}

static void test_root_units(void) {
  printf("test_root_units (derived root-unit steps)\n");
  /* {-2,3},{2},{-3,4},{-4} (add order matters): the multi-literal
   * clauses attach before the units they depend on are enqueued, so
   * solve-time propagation assigns 3 through {-2,3} -- a 2-literal
   * root reason that forces a derived root-unit LRUP step. */
  static const int32_t flat[] = {-2, 3, 0, 2, 0, 0, -3, 4, 0, -4, 0, 0};
  TFormula f;
  tf_of(&f, flat, 4, 3);
  TDb db;
  db_init(&db);
  CfSolver* s = make_solver(2, false);
  CHECK(s != NULL, "make_solver root units");
  if (s == NULL) return;
  add_formula(s, &f, &db);
  int r = cf_solve(s);
  CHECK(r == CF_RESULT_UNSAT, "rootchain verdict %d", r);
  CfLrupLog log;
  cf_lrup_log_init(&log);
  char err[256] = "";
  CHECK(cf_take_lrup_refutation(s, &log, err, sizeof(err)), "rootchain take %s", err);
  size_t units = 0;
  CHECK(replay_lrup_log(&db, &log, &units), "rootchain hint replay");
  CHECK(units >= 1, "derived root-unit step present (units=%zu)", units);
  cf_lrup_log_free(&log);
  cf_free(s);
  db_free(&db);
}

static void test_sat_unknown_writes(void) {
  printf("test_sat_unknown_writes\n");
  static const int32_t sat_flat[] = {1, 2, 0, -1, 2, 0};
  TFormula f;
  tf_of(&f, sat_flat, 2, 3);
  char err[256] = "";
  /* LRUP on SAT: write fails with the C++ message. */
  CfSolver* s = make_solver(2, false);
  CHECK(s != NULL, "sat lrup solver");
  if (s != NULL) {
    TDb db;
    db_init(&db);
    add_formula(s, &f, &db);
    db_free(&db);
    CHECK(cf_solve(s) == CF_RESULT_SAT, "sat verdict");
    FILE* out = test_tmpfile("cf_proof_sat.tmp");
    CHECK(out != NULL, "sat tmpfile");
    if (out != NULL) {
      CHECK(!cf_write_lrup(out, s, err, sizeof(err)), "write_lrup on SAT fails");
      CHECK(strcmp(err, "no complete LRUP refutation is available") == 0,
            "write_lrup SAT message: %s", err);
      CHECK(!cf_write_lrup_binary(out, s, err, sizeof(err)),
            "write_lrup_binary on SAT fails");
      CHECK(strcmp(err, "no LRUP refutation available") == 0,
            "write_lrup_binary SAT message: %s", err);
      fclose(out);
      remove("cf_proof_sat.tmp");
    }
    /* UNKNOWN under a conflict limit: take_refutation also refuses. */
    CfLrupLog log;
    cf_lrup_log_init(&log);
    CHECK(!cf_take_lrup_refutation(s, &log, err, sizeof(err)),
          "take_refutation on SAT fails");
    cf_lrup_log_free(&log);
    cf_free(s);
  }
  /* DRUP on SAT: drup_proof() is the empty string -- zero bytes, true. */
  s = make_solver(1, false);
  CHECK(s != NULL, "sat drup solver");
  if (s != NULL) {
    add_formula(s, &f, NULL);
    CHECK(cf_solve(s) == CF_RESULT_SAT, "sat drup verdict");
    FILE* out = test_tmpfile("cf_proof_satd.tmp");
    CHECK(out != NULL, "sat drup tmpfile");
    if (out != NULL) {
      CHECK(cf_write_drup(out, s), "write_drup on SAT is empty-true");
      fflush(out);
      CHECK(ftell(out) == 0, "write_drup on SAT wrote %ld bytes", ftell(out));
      fclose(out);
      remove("cf_proof_satd.tmp");
    }
    cf_free(s);
  }
}

static void test_poison(void) {
  printf("test_poison guards\n");
  TFormula f;
  tf_php(&f, 3, 2);
  /* (a) learned without recording -> DRUP enablement refused. */
  CfSolver* s = make_solver(0, false);
  CHECK(s != NULL, "poison a solver");
  if (s != NULL) {
    add_formula(s, &f, NULL);
    CHECK(cf_solve(s) == CF_RESULT_UNSAT, "poison a verdict");
    CHECK(s->stats.learned > 0, "poison a learned>0");
    CHECK(cf_set_proof_enabled(s, true) == CF_INVALID, "late DRUP refused (a)");
    CHECK(cf_enable_lrup(s) == CF_INVALID, "late LRUP refused (a)");
    cf_free(s);
  }
  /* (b) DRUP on, learn, off, learn more -> re-enablement refused.
   * php(4,3) (not the php(3,2) above) so the disabled second run
   * really does learn new clauses instead of refuting from the
   * already-logged ones (which would leave the log complete). */
  TFormula f43;
  tf_php(&f43, 4, 3);
  s = make_solver(1, false);
  CHECK(s != NULL, "poison b solver");
  if (s != NULL) {
    add_formula(s, &f43, NULL);
    cf_set_limits(s, 1, 0);
    int r = cf_solve(s);
    CHECK(r == CF_RESULT_UNKNOWN, "poison b capped run UNKNOWN (%d)", r);
    CHECK(s->stats.learned > 0, "poison b logged a learned clause");
    CHECK(cf_set_proof_enabled(s, false) == CF_OK, "poison b disable");
    cf_set_limits(s, 0, 0);
    CHECK(cf_solve(s) == CF_RESULT_UNSAT, "poison b second verdict");
    CHECK(cf_set_proof_enabled(s, true) == CF_INVALID, "resume DRUP refused (b)");
    cf_free(s);
  }
  /* (c) mutual exclusion + pre-clause LRUP. */
  s = make_solver(1, false);
  CHECK(s != NULL, "poison c solver");
  if (s != NULL) {
    CHECK(cf_enable_lrup(s) == CF_INVALID, "LRUP while DRUP refused");
    CHECK(cf_set_proof_enabled(s, true) == CF_OK, "DRUP re-enable idempotent");
    cf_free(s);
  }
  s = make_solver(2, false);
  CHECK(s != NULL, "poison c2 solver");
  if (s != NULL) {
    CHECK(cf_set_proof_enabled(s, true) == CF_INVALID, "DRUP while LRUP refused");
    int32_t one[1] = {1};
    CHECK(cf_add_clause(s, one, 1) == 1, "poison c2 add");
    CHECK(cf_enable_lrup(s) == CF_INVALID, "LRUP re-enable after clause refused");
    cf_free(s);
  }
  /* (d) fresh DRUP enablement succeeds; disable/enable with no
   * learning in between also succeeds. */
  s = make_solver(0, false);
  CHECK(s != NULL, "poison d solver");
  if (s != NULL) {
    CHECK(cf_set_proof_enabled(s, true) == CF_OK, "fresh DRUP enable");
    CHECK(cf_set_proof_enabled(s, false) == CF_OK, "fresh DRUP disable");
    CHECK(cf_set_proof_enabled(s, true) == CF_OK, "fresh DRUP re-enable");
    cf_free(s);
  }
  CHECK(cf_set_proof_enabled(NULL, true) == CF_INVALID, "NULL DRUP refused");
  CHECK(cf_enable_lrup(NULL) == CF_INVALID, "NULL LRUP refused");
}

static void test_assumptions(void) {
  printf("test_assumptions (DRUP + LRUP lemmas, last_core_reference)\n");
  /* {-1,2},{-2}: SAT alone; UNSAT under {1} with core {1}. */
  static const int32_t flat[] = {-1, 2, 0, -2, 0, 0};
  TFormula f;
  tf_of(&f, flat, 2, 3);
  int32_t assum[1] = {1};
  /* DRUP */
  {
    TDb db;
    db_init(&db);
    CfSolver* s = make_solver(1, false);
    CHECK(s != NULL, "assump drup solver");
    if (s != NULL) {
      add_formula(s, &f, &db);
      int r = cf_solve_with_assumptions(s, assum, 1);
      CHECK(r == CF_RESULT_UNSAT, "assump drup verdict %d", r);
      size_t core_n = 0;
      const int32_t* core = cf_assumption_core(s, &core_n);
      CHECK(core_n == 1 && core[0] == 1, "assump drup core {1} (n=%zu)", core_n);
      CfDrupStep* steps = NULL;
      size_t n_steps = 0;
      CHECK(cf_take_drup_steps(s, &steps, &n_steps), "assump take drup");
      CHECK(n_steps > 0 && steps[n_steps - 1].literals.len == 1 &&
                steps[n_steps - 1].literals.data[0] == -1 &&
                !steps[n_steps - 1].deletion,
            "assump DRUP final lemma {-1}");
      /* Replay against a fresh DB (db above is the add-order copy). */
      {
        TDb db2;
        db_init(&db2);
        for (size_t i = 0; i < f.n; i++)
          db_add_input(&db2, f.c[i].lits, (size_t)f.c[i].n);
        bool ok = true;
        for (size_t i = 0; i < n_steps && ok; i++) {
          if (steps[i].deletion)
            ok = db_delete_by_literals(&db2, steps[i].literals.data,
                                       steps[i].literals.len);
          else
            ok = db_rup(&db2, steps[i].literals.data, steps[i].literals.len) &&
                 db_add_addition(&db2, steps[i].literals.data,
                                 steps[i].literals.len);
        }
        CHECK(ok, "assump DRUP replay (incl. final lemma)");
        db_free(&db2);
      }
      cf_free_drup_steps(steps, n_steps);
      cf_free(s);
    }
    db_free(&db);
  }
  /* LRUP, one and two assumptions. */
  {
    static const int32_t flat2[] = {-1, 2, 0, -2, 3, 0, -3, 0, 0};
    TFormula f2;
    tf_of(&f2, flat2, 3, 3);
    const int32_t* cases[2] = {assum, (const int32_t[]){1, 2}};
    const size_t case_n[2] = {1, 2};
    const TFormula* forms[2] = {&f, &f2};
    for (int tc = 0; tc < 2; tc++) {
      TDb db;
      db_init(&db);
      CfSolver* s = make_solver(2, false);
      CHECK(s != NULL, "assump lrup solver %d", tc);
      if (s == NULL) continue;
      add_formula(s, forms[tc], &db);
      int r = cf_solve_with_assumptions(s, cases[tc], case_n[tc]);
      CHECK(r == CF_RESULT_UNSAT, "assump lrup verdict %d (case %d)", r, tc);
      size_t core_n = 0;
      const int32_t* core = cf_assumption_core(s, &core_n);
      CHECK(core_n >= 1, "assump lrup core nonempty (case %d)", tc);
      int64_t last_core = cf_last_core_reference(s);
      CHECK(last_core < 0, "assump lrup last_core_reference<0 (case %d)", tc);
      CfLrupLog log;
      cf_lrup_log_init(&log);
      char err[256] = "";
      CHECK(cf_take_lrup_refutation(s, &log, err, sizeof(err)),
            "assump lrup take %s", err);
      CHECK(replay_lrup_log(&db, &log, NULL), "assump lrup replay (case %d)", tc);
      /* The last_core addition is the negated core (as a set). */
      {
        CfLrupLogIter iter;
        cf_lrup_log_iter_init(&iter, &log);
        CfLrupStep step;
        uint64_t idx = 0;
        bool found = false;
        while (cf_lrup_log_iter_next(&iter, &step)) {
          if (step.deletion != 0) continue;
          idx++;
          if ((int64_t)idx == -last_core) {
            found = true;
            CHECK(step.n_literals == core_n, "core step size (case %d)", tc);
            for (size_t i = 0; i < core_n && i < step.n_literals; i++) {
              bool present = false;
              for (size_t j = 0; j < step.n_literals; j++)
                if (step.literals[j] == -core[i]) present = true;
              CHECK(present, "core step contains -core[%zu] (case %d)", i, tc);
            }
          }
        }
        cf_lrup_log_iter_free(&iter);
        CHECK(found, "last_core addition present in log (case %d)", tc);
      }
      cf_lrup_log_free(&log);
      cf_free(s);
      db_free(&db);
    }
  }
}

static void test_weakening_import(void) {
  printf("test_weakening_import\n");
  TFormula f;
  tf_php(&f, 4, 3);
  /* Weakening on a partial (UNKNOWN) LRUP log. */
  {
    CfSolver* s = make_solver(2, false);
    CHECK(s != NULL, "weakening solver");
    if (s != NULL) {
      add_formula(s, &f, NULL);
      cf_set_limits(s, 3, 0);
      int r = cf_solve(s);
      CHECK(r == CF_RESULT_UNKNOWN, "weakening capped run UNKNOWN (%d)", r);
      cf_set_limits(s, 0, 0);
      int32_t all_signs[24];
      for (int v = 1; v <= 12; v++) {
        all_signs[2 * (v - 1)] = v;
        all_signs[2 * (v - 1) + 1] = -v;
      }
      CHECK(cf_add_lrup_weakening(s, NULL, 0, -1) == CF_INVALID,
            "weakening empty clause not a superset");
      CHECK(cf_add_lrup_weakening(s, all_signs, 24, 0) == CF_INVALID,
            "weakening from=0 refused");
      CHECK(cf_add_lrup_weakening(s, all_signs, 24, 1) == CF_INVALID,
            "weakening positive from refused");
      CHECK(cf_add_lrup_weakening(s, all_signs, 24, -99999) == CF_INVALID,
            "weakening future from refused");
      CHECK(cf_add_lrup_weakening(s, all_signs, 24, -1) == CF_OK,
            "weakening superset accepted");
      CfLrupLog log;
      cf_lrup_log_init(&log);
      CHECK(cf_take_lrup_steps(s, &log), "weakening take steps");
      {
        CfLrupLogIter iter;
        cf_lrup_log_iter_init(&iter, &log);
        CfLrupStep step;
        bool seen_weak = false;
        while (cf_lrup_log_iter_next(&iter, &step)) {
          if (step.deletion == 0 && step.n_hints == 1 && step.hints[0] == -1 &&
              step.n_literals == 24)
            seen_weak = true;
        }
        cf_lrup_log_iter_free(&iter);
        CHECK(seen_weak, "weakening step in log with single hint {-1}");
      }
      cf_lrup_log_free(&log);
      /* LRUP now off: weakening refused. */
      CHECK(cf_add_lrup_weakening(s, all_signs, 24, -1) == CF_INVALID,
            "weakening after take refused");
      cf_free(s);
    }
  }
  /* Import: LRUP additions + refusals + plain attach. */
  {
    TDb db;
    db_init(&db);
    CfSolver* s = make_solver(2, false);
    CHECK(s != NULL, "import solver");
    if (s != NULL) {
      add_formula(s, &f, &db);
      uint64_t addition = 0;
      int32_t clause[3] = {1, 2, 3};
      CHECK(cf_import_clause(s, clause, 3, &addition) == CF_OK && addition == 1,
            "import first addition (%llu)", (unsigned long long)addition);
      CHECK(s->stats.imported_clauses == 1, "imported_clauses counted");
      int32_t taut[3] = {1, -1, 2};
      uint64_t add2 = 77;
      CHECK(cf_import_clause(s, taut, 3, &add2) == CF_OK && add2 == 0,
            "import tautology logs nothing");
      int32_t bad[2] = {1, 0};
      CHECK(cf_import_clause(s, bad, 2, NULL) == CF_INVALID, "import zero lit refused");
      CHECK(cf_import_clause(s, NULL, 2, NULL) == CF_INVALID, "import NULL refused");
      /* Decision-level refusal via the pub hooks. */
      CHECK(cf_new_decision_level_pub(s), "import level open");
      CHECK(cf_enqueue_pub(s, 5, -1), "import level enqueue");
      CHECK(cf_import_clause(s, clause, 3, NULL) == CF_INVALID,
            "import at level>0 refused");
      cf_cancel_until_pub(s, 0);
      CHECK(cf_solve(s) == CF_RESULT_UNSAT, "import php verdict");
      CfLrupLog log;
      cf_lrup_log_init(&log);
      char err[256] = "";
      CHECK(cf_take_lrup_refutation(s, &log, err, sizeof(err)), "import take %s", err);
      CHECK(replay_lrup_log(&db, &log, NULL), "import LRUP replay (0-hint step skipped)");
      cf_lrup_log_free(&log);
      cf_free(s);
    }
    db_free(&db);
  }
  {
    /* DRUP import refused; plain import attaches with addition 0. */
    CfSolver* s = make_solver(1, false);
    CHECK(s != NULL, "import drup solver");
    if (s != NULL) {
      int32_t clause[2] = {1, 2};
      CHECK(cf_import_clause(s, clause, 2, NULL) == CF_INVALID, "DRUP import refused");
      cf_free(s);
    }
    s = make_solver(0, false);
    CHECK(s != NULL, "import plain solver");
    if (s != NULL) {
      uint64_t addition = 9;
      int32_t clause[2] = {-1};
      CHECK(cf_import_clause(s, clause, 1, &addition) == CF_OK && addition == 0,
            "plain import addition 0");
      int32_t unit[1] = {1};
      CHECK(cf_import_clause(s, unit, 1, NULL) == CF_OK, "plain import unit");
      CHECK(cf_solve(s) == CF_RESULT_UNSAT, "plain import refutes {1},{-1}");
      cf_free(s);
    }
  }
}

static void test_recording_off_equivalence(void) {
  printf("test_recording_off_equivalence\n");
  TFormula f;
  tf_php(&f, 4, 3);
  CfSolver* a = make_solver(0, false);
  CfSolver* b = make_solver(0, false);
  CHECK(a != NULL && b != NULL, "equiv solvers");
  if (a == NULL || b == NULL) {
    cf_free(a);
    cf_free(b);
    return;
  }
  /* Touch the proof API on b without enabling recording. */
  cf_set_proof_timing(b, true);
  cf_set_proof_timing(b, false);
  CHECK(cf_set_proof_enabled(b, false) == CF_OK, "equiv disable drup");
  add_formula(a, &f, NULL);
  add_formula(b, &f, NULL);
  int ra = cf_solve(a);
  int rb = cf_solve(b);
  CHECK(ra == rb && ra == CF_RESULT_UNSAT, "equiv verdicts");
  CfStats sa = a->stats;
  CfStats sb = b->stats;
  sa.search_ns = 0;
  sb.search_ns = 0;
  sa.proof_record_ns = 0;
  sb.proof_record_ns = 0;
  /* focused/stable mode ns are wall-clock segment timers (populated
   * unconditionally by the diag flush), not trajectory counters. */
  sa.focused_mode_ns = 0;
  sb.focused_mode_ns = 0;
  sa.stable_mode_ns = 0;
  sb.stable_mode_ns = 0;
  if (memcmp(&sa, &sb, sizeof(CfStats)) != 0) {
    const uint64_t* fa = (const uint64_t*)&sa;
    const uint64_t* fb = (const uint64_t*)&sb;
    for (size_t i = 0; i < sizeof(CfStats) / sizeof(uint64_t); i++)
      if (fa[i] != fb[i])
        printf("    stats field %zu differs: plain=%llu touched=%llu\n", i,
               (unsigned long long)fa[i], (unsigned long long)fb[i]);
  }
  CHECK(memcmp(&sa, &sb, sizeof(CfStats)) == 0,
        "recording-off stats identical (119 fields excl. timing)");
  cf_free(a);
  cf_free(b);
}

/* ---------- randomized small CNFs vs brute force ---------- */
static uint64_t g_rng = 0x12345678ULL;
static uint32_t rnd32(void) {
  g_rng = g_rng * 6364136223846793005ULL + 1442695040888963407ULL;
  return (uint32_t)(g_rng >> 33);
}
static void test_randomized(void) {
  printf("test_randomized (fixed seed, vs brute force)\n");
  int unsat_seen = 0;
  for (int tc = 0; tc < 24; tc++) {
    int vars = 5 + (int)(rnd32() % 2);          /* 5..6 */
    int clauses = 16 + (int)(rnd32() % 9);      /* 16..24 */
    TFormula f;
    memset(&f, 0, sizeof(f));
    for (int ci = 0; ci < clauses; ci++) {
      int len = 2 + (int)(rnd32() % 2);         /* 2..3 */
      int32_t lits[3];
      int used[8];
      int nused = 0;
      for (int j = 0; j < len; j++) {
        int v;
        bool dup;
        do {
          dup = false;
          v = 1 + (int)(rnd32() % (uint32_t)vars);
          for (int u = 0; u < nused; u++)
            if (used[u] == v) dup = true;
        } while (dup);
        used[nused++] = v;
        lits[j] = (rnd32() & 1) ? v : -v;
      }
      tf_add(&f, lits, len);
    }
    int brute = tf_brute(&f);
    int mode = (tc % 2 == 0) ? 2 : 1; /* alternate LRUP / DRUP */
    CfSolver* s = make_solver(mode, false);
    CHECK(s != NULL, "random solver %d", tc);
    if (s == NULL) continue;
    TDb db;
    db_init(&db);
    add_formula(s, &f, &db);
    int r = cf_solve(s);
    int expect = brute ? CF_RESULT_SAT : CF_RESULT_UNSAT;
    CHECK(r == expect, "random %d verdict %d brute %d", tc, r, expect);
    if (!brute) {
      unsat_seen++;
      if (mode == 2) {
        CfLrupLog log;
        cf_lrup_log_init(&log);
        char err[256] = "";
        CHECK(cf_take_lrup_refutation(s, &log, err, sizeof(err)),
              "random %d lrup take %s", tc, err);
        CHECK(replay_lrup_log(&db, &log, NULL), "random %d lrup replay", tc);
        cf_lrup_log_free(&log);
      } else {
        CfDrupStep* steps = NULL;
        size_t n_steps = 0;
        CHECK(cf_take_drup_steps(s, &steps, &n_steps), "random %d drup take", tc);
        bool ok = true;
        for (size_t i = 0; i < n_steps && ok; i++) {
          if (steps[i].deletion)
            ok = db_delete_by_literals(&db, steps[i].literals.data,
                                       steps[i].literals.len);
          else
            ok = db_rup(&db, steps[i].literals.data, steps[i].literals.len) &&
                 db_add_addition(&db, steps[i].literals.data,
                                 steps[i].literals.len);
        }
        CHECK(ok, "random %d drup replay", tc);
        cf_free_drup_steps(steps, n_steps);
      }
    }
    cf_free(s);
    db_free(&db);
  }
  CHECK(unsat_seen >= 4, "randomized saw %d UNSAT cases", unsat_seen);
}

/* ---------- OOM fail-safe sweep ---------- */
static void* (*g_saved_malloc)(size_t);
static void* (*g_saved_calloc)(size_t, size_t);
static void* (*g_saved_realloc)(void*, size_t);
static uint64_t g_oom_calls = 0;
static uint64_t g_oom_param = 0; /* 0 = never fail */
static uint64_t g_oom_fired = 0;
static void* oom_malloc(size_t n) {
  g_oom_calls++;
  if (g_oom_param != 0 && g_oom_calls == g_oom_param) { g_oom_fired++; return NULL; }
  return malloc(n);
}
static void* oom_calloc(size_t a, size_t b) {
  g_oom_calls++;
  if (g_oom_param != 0 && g_oom_calls == g_oom_param) { g_oom_fired++; return NULL; }
  return calloc(a, b);
}
static void* oom_realloc(void* p, size_t n) {
  g_oom_calls++;
  if (g_oom_param != 0 && g_oom_calls == g_oom_param) { g_oom_fired++; return NULL; }
  return realloc(p, n);
}
/* Returns solve result, or -100 (cf_new failed), -101 (enable failed),
 * -102 (add failed). Fired count via g_oom_fired snapshot. */
static int oom_run(int mode, uint64_t fail_at, uint64_t* fired_out) {
  const TFormula* f = NULL;
  static TFormula php32;
  tf_php(&php32, 3, 2);
  f = &php32;
  g_oom_calls = 0;
  g_oom_param = fail_at;
  g_oom_fired = 0;
  cfp_malloc = oom_malloc;
  cfp_calloc = oom_calloc;
  cfp_realloc = oom_realloc;
  CfSolver* s = cf_new();
  int result = -100;
  if (s != NULL) {
    CfOptions o = cf_options_library_default();
    o.reduce_policy = CF_RED_CADICAL;
    o.binary_strengthening.max_size = 0;
    CfStatus cst = cf_configure(s, &o);
    if (cst != CF_OK) {
      result = -101;
    } else {
      CfStatus pst = mode == 2 ? cf_enable_lrup(s) : cf_set_proof_enabled(s, true);
      if (pst != CF_OK) {
        result = -101;
      } else {
        cf_set_proof_timing(s, true);
        bool add_failed = false;
        for (size_t i = 0; i < f->n; i++) {
          int r = cf_add_clause(s, f->c[i].lits, (size_t)f->c[i].n);
          if (r < 0) { add_failed = true; break; }
        }
        result = add_failed ? -102 : cf_solve(s);
      }
    }
  }
  *fired_out = g_oom_fired;
  cfp_malloc = g_saved_malloc;
  cfp_calloc = g_saved_calloc;
  cfp_realloc = g_saved_realloc;
  cf_free(s);
  return result;
}
static void test_oom_sweep(void) {
  printf("test_oom_sweep (recording fail-safe)\n");
  g_saved_malloc = cfp_malloc;
  g_saved_calloc = cfp_calloc;
  g_saved_realloc = cfp_realloc;
  for (int mode = 1; mode <= 2; mode++) {
    uint64_t fired = 0;
    int clean = oom_run(mode, 0, &fired);
    CHECK(clean == CF_RESULT_UNSAT, "oom clean verdict mode=%d (%d)", mode, clean);
    uint64_t total_calls = g_oom_calls;
    uint64_t bound = total_calls + 2;
    if (bound > 600) bound = 600;
    uint64_t step = mode == 1 ? 3 : 1;
    for (uint64_t n = 1; n <= bound; n += step) {
      uint64_t fired_n = 0;
      int r = oom_run(mode, n, &fired_n);
      if (fired_n > 0 && (r == CF_RESULT_SAT || r == CF_RESULT_UNSAT)) {
        CHECK(false, "oom mode=%d N=%llu: failure fired but verdict %d returned",
              mode, (unsigned long long)n, r);
        return;
      }
    }
    printf("  mode=%d clean allocs=%llu swept to %llu\n", mode,
           (unsigned long long)total_calls, (unsigned long long)bound);
  }
}

/* ---------- Phase 13 PF1 overwrite-guard matrix ---------- */
/* cf_main's proof-output guard (synsat: proof output would overwrite
 * the input CNF) is cf_dump_guard_overwrite -- the same identity
 * check behind --dump-transformed-cnf and the cube-LRUP guard:
 * Windows GetFileInformationByHandle volume+index, POSIX stat
 * dev+inode, plus a canonical-path fallback; both paths must exist
 * (upstream exists()+equivalent()). The CLI wiring (exit 2, exact
 * message, input preserved) is pinned in proof_cli.cmake; here the
 * identity matrix is pinned directly, platform cases guarded. */
static bool write_pf1_file(const char* path, const char* text) {
  FILE* f = test_tmpfile(path);
  if (f == NULL) return false;
  bool ok = fputs(text, f) >= 0;
  if (fclose(f) != 0) ok = false;
  return ok;
}
static bool read_pf1_file(const char* path, char* buf, size_t cap) {
  FILE* f = NULL;
#if defined(_WIN32)
  if (fopen_s(&f, path, "rb") != 0) return false;
#else
  f = fopen(path, "rb");
  if (f == NULL) return false;
#endif
  size_t n = fread(buf, 1, cap - 1, f);
  bool ok = !ferror(f);
  fclose(f);
  buf[n] = '\0';
  return ok;
}
static void test_proof_overwrite_guard(void) {
  printf("test_proof_overwrite_guard (PF1 identity matrix)\n");
  const char* in_path = "cf_proof_guard_in.cnf";
  const char* other_path = "cf_proof_guard_other.cnf";
  const char* hard_path = "cf_proof_guard_hard.cnf";
  const char* sym_path = "cf_proof_guard_sym.cnf";
  const char* content = "p cnf 1 2\n1 0\n-1 0\n";
  char err[256];
  char buf[128];
  int rc;
  remove(in_path);
  remove(other_path);
  remove(hard_path);
  remove(sym_path);
  CHECK(write_pf1_file(in_path, content), "guard input written");
  CHECK(write_pf1_file(other_path, "p cnf 1 1\n1 0\n"), "guard other written");

  /* Identical path string. */
  err[0] = '\0';
  rc = cf_dump_guard_overwrite(in_path, in_path, err, sizeof(err));
  CHECK(rc == CF_DUMP_GUARD, "guard identical rc=%d", rc);
  CHECK(strcmp(err, "dump_transformed_cnf would overwrite the input CNF") == 0,
        "guard err text (%s)", err);
  /* Dotted and dotdot respellings resolving to the same file. */
#if defined(_WIN32)
  rc = cf_dump_guard_overwrite(".\\cf_proof_guard_in.cnf", in_path, err, sizeof(err));
  CHECK(rc == CF_DUMP_GUARD, "guard dotted rc=%d", rc);
#else
  rc = cf_dump_guard_overwrite("./cf_proof_guard_in.cnf", in_path, err, sizeof(err));
  CHECK(rc == CF_DUMP_GUARD, "guard dotted rc=%d", rc);
#endif
#if !defined(_WIN32)
  mkdir("cf_proof_guard_sub", 0777);
#else
  CreateDirectoryA("cf_proof_guard_sub", NULL);
#endif
  rc = cf_dump_guard_overwrite("cf_proof_guard_sub/../cf_proof_guard_in.cnf",
                               in_path, err, sizeof(err));
  CHECK(rc == CF_DUMP_GUARD, "guard dotdot rc=%d", rc);
  /* Hardlink: different name, same inode/file-index. */
#if defined(_WIN32)
  if (CreateHardLinkA(hard_path, in_path, NULL) != 0) {
    rc = cf_dump_guard_overwrite(in_path, hard_path, err, sizeof(err));
    CHECK(rc == CF_DUMP_GUARD, "guard hardlink rc=%d", rc);
  } else {
    printf("  guard hardlink skipped (CreateHardLinkA failed)\n");
  }
#else
  if (link(in_path, hard_path) == 0) {
    rc = cf_dump_guard_overwrite(in_path, hard_path, err, sizeof(err));
    CHECK(rc == CF_DUMP_GUARD, "guard hardlink rc=%d", rc);
  } else {
    printf("  guard hardlink skipped (link failed)\n");
  }
#endif
  /* Symlink: different name, same target. */
#if defined(_WIN32)
  if (CreateSymbolicLinkA(sym_path, in_path, 0) != 0) {
    rc = cf_dump_guard_overwrite(in_path, sym_path, err, sizeof(err));
    CHECK(rc == CF_DUMP_GUARD, "guard symlink rc=%d", rc);
  } else {
    printf("  guard symlink skipped (CreateSymbolicLinkA failed)\n");
  }
#else
  if (symlink(in_path, sym_path) == 0) {
    rc = cf_dump_guard_overwrite(in_path, sym_path, err, sizeof(err));
    CHECK(rc == CF_DUMP_GUARD, "guard symlink rc=%d", rc);
  } else {
    printf("  guard symlink skipped (symlink failed)\n");
  }
#endif
  /* Distinct existing files: no guard. */
  rc = cf_dump_guard_overwrite(in_path, other_path, err, sizeof(err));
  CHECK(rc == CF_DUMP_OK, "guard distinct files rc=%d", rc);
  /* Nonexistent output (upstream exists() false): no guard -- the
   * later proof-open failure owns that error. */
  rc = cf_dump_guard_overwrite(in_path, "cf_proof_guard_nodir/out.drup", err,
                               sizeof(err));
  CHECK(rc == CF_DUMP_OK, "guard nonexistent output rc=%d", rc);
  /* Nonexistent input: no guard (upstream open fails first). */
  rc = cf_dump_guard_overwrite("cf_proof_guard_missing.cnf", other_path, err,
                               sizeof(err));
  CHECK(rc == CF_DUMP_OK, "guard nonexistent input rc=%d", rc);
  rc = cf_dump_guard_overwrite("cf_proof_guard_missing.cnf",
                               "cf_proof_guard_missing.cnf", err, sizeof(err));
  CHECK(rc == CF_DUMP_OK, "guard both missing rc=%d", rc);
  /* NULL/empty sides never guard. */
  CHECK(cf_dump_guard_overwrite(in_path, NULL, err, sizeof(err)) == CF_DUMP_OK,
        "guard NULL output");
  CHECK(cf_dump_guard_overwrite(in_path, "", err, sizeof(err)) == CF_DUMP_OK,
        "guard empty output");
  CHECK(cf_dump_guard_overwrite(NULL, in_path, err, sizeof(err)) == CF_DUMP_OK,
        "guard NULL input");
  CHECK(cf_dump_guard_overwrite("", in_path, err, sizeof(err)) == CF_DUMP_OK,
        "guard empty input");
  /* The guard is read-only: input bytes untouched throughout. */
  CHECK(read_pf1_file(in_path, buf, sizeof(buf)) && strcmp(buf, content) == 0,
        "guard left input bytes untouched");
  remove(in_path);
  remove(other_path);
  remove(hard_path);
  remove(sym_path);
#if defined(_WIN32)
  RemoveDirectoryA("cf_proof_guard_sub");
#else
  rmdir("cf_proof_guard_sub");
#endif
}

int main(void) {
  test_drup_php(false);
  test_drup_php(true);
  test_lrup_php(false);
  test_lrup_php(true);
  test_lrup_php87_gc();
  test_root_units();
  test_sat_unknown_writes();
  test_poison();
  test_assumptions();
  test_weakening_import();
  test_recording_off_equivalence();
  test_randomized();
  test_oom_sweep();
  test_proof_overwrite_guard();
  printf("test_cf_proof: %d checks, %d failures\n", g_checks, g_fails);
  return g_fails == 0 ? 0 : 1;
}
