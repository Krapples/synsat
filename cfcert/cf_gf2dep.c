/* cf_gf2dep.c - GF(2) dependency-certificate checker (C port of
 * certificates/gf2_dep_check.cpp). See cf_gf2dep.h for the format and
 * the independence note: the sparse sorted-vector elimination below
 * is this TU's own implementation, deliberately not shared with the
 * dense producer in cdcl/xor_gauss.cpp. */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include "cf_gf2dep.h"

#include "cf_util.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

void cf_gf2dep_result_init(CfGf2DepResult* result) { memset(result, 0, sizeof(*result)); }

static void set_reason(CfGf2DepResult* result, const char* why) {
  size_t i = 0;
  if (why == NULL) why = "";
  while (why[i] != '\0' && i + 1 < sizeof(result->reason)) {
    result->reason[i] = why[i];
    ++i;
  }
  result->reason[i] = '\0';
}

static void set_err(char* err, size_t err_cap, const char* msg) {
  size_t i = 0;
  if (err == NULL || err_cap == 0) return;
  if (msg == NULL) msg = "";
  while (msg[i] != '\0' && i + 1 < err_cap) {
    err[i] = msg[i];
    ++i;
  }
  err[i] = '\0';
}

/* ---------------- tokeniser (istringstream >> semantics) ---------------- */

typedef struct {
  const char* p;
  size_t len;
} CfTok;

static bool is_ws(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f';
}

static bool tokenize_line(const char* line, size_t len, CfTok** toks, size_t* n_toks,
                          size_t* toks_cap) {
  size_t i = 0;
  *n_toks = 0;
  while (i < len) {
    while (i < len && is_ws(line[i])) ++i;
    if (i >= len) break;
    size_t start = i;
    while (i < len && !is_ws(line[i])) ++i;
    if (!cfcert_grow((void**)toks, toks_cap, *n_toks + 1, sizeof(CfTok))) return false;
    (*toks)[*n_toks].p = line + start;
    (*toks)[*n_toks].len = i - start;
    ++(*n_toks);
  }
  return true;
}

static bool tok_eq(const CfTok* tok, const char* word) {
  return cfcert_token_equals(tok->p, tok->len, word);
}

static bool tok_parse_int(const CfTok* tok, int32_t* out) {
  return cfcert_parse_int(tok->p, tok->len, out);
}

/* std::getline emulation over a memory buffer: yields each line without
 * the '\n'; a trailing newline does not yield an extra empty line. */
static bool next_line_mem(const char* text, size_t len, size_t* pos, const char** line,
                          size_t* line_len) {
  if (*pos >= len) return false;
  size_t start = *pos;
  size_t i = start;
  while (i < len && text[i] != '\n') ++i;
  *line = text + start;
  *line_len = i - start;
  *pos = (i < len) ? i + 1 : len;
  return true;
}

/* ---------------- certificate parse ---------------- */

typedef struct {
  bool super;
  int rhs;
  int32_t* vars; /* prim: vars as listed; super: a1 b1 a2 b2 a3 b3 */
  size_t n_vars;
  size_t vars_cap;
  int32_t* cited;
  size_t n_cited;
  size_t cited_cap;
} CfDepEquation;

typedef struct {
  char system[16];
  CfDepEquation* equations;
  size_t n_equations;
  size_t equations_cap;
  int32_t* dep;
  size_t n_dep;
  size_t dep_cap;
} CfDepCert;

static void dep_equation_clear(CfDepEquation* eq) {
  free(eq->vars);
  free(eq->cited);
  memset(eq, 0, sizeof(*eq));
}

static void dep_cert_clear(CfDepCert* cert) {
  size_t i;
  for (i = 0; i < cert->n_equations; ++i) dep_equation_clear(&cert->equations[i]);
  free(cert->equations);
  free(cert->dep);
  memset(cert, 0, sizeof(*cert));
}

static bool dep_equation_push_var(CfDepEquation* eq, int32_t v) {
  if (!cfcert_grow((void**)&eq->vars, &eq->vars_cap, eq->n_vars + 1, sizeof(int32_t)))
    return false;
  eq->vars[eq->n_vars++] = v;
  return true;
}

static bool dep_equation_push_cited(CfDepEquation* eq, int32_t v) {
  if (!cfcert_grow((void**)&eq->cited, &eq->cited_cap, eq->n_cited + 1, sizeof(int32_t)))
    return false;
  eq->cited[eq->n_cited++] = v;
  return true;
}

static bool parse_cert(const char* text, size_t len, CfDepCert* cert, char* err,
                       size_t err_cap) {
  CfTok* toks = NULL;
  size_t n_toks = 0, toks_cap = 0;
  bool saw_magic = false;
  bool saw_end = false;
  bool saw_dep = false;
  size_t pos = 0;
  const char* line = NULL;
  size_t line_len = 0;
  memset(cert, 0, sizeof(*cert));
#define CF_GF2_PARSE_FAIL(msg) \
  do { \
    set_err(err, err_cap, (msg)); \
    free(toks); \
    dep_cert_clear(cert); \
    return false; \
  } while (0)
  while (next_line_mem(text, len, &pos, &line, &line_len)) {
    if (!tokenize_line(line, line_len, &toks, &n_toks, &toks_cap))
      CF_GF2_PARSE_FAIL("out of memory");
    if (n_toks == 0) continue;
    if (!saw_magic) {
      if (n_toks != 1 || !tok_eq(&toks[0], "GF2DEP1"))
        CF_GF2_PARSE_FAIL("missing GF2DEP1 magic");
      saw_magic = true;
      continue;
    }
    if (tok_eq(&toks[0], "system")) {
      if (n_toks != 2 || !(tok_eq(&toks[1], "prim") || tok_eq(&toks[1], "super")))
        CF_GF2_PARSE_FAIL("malformed system line");
      memset(cert->system, 0, sizeof(cert->system));
      if (tok_eq(&toks[1], "prim"))
        memcpy(cert->system, "prim", sizeof("prim"));
      else
        memcpy(cert->system, "super", sizeof("super"));
    } else if (tok_eq(&toks[0], "eq")) {
      CfDepEquation eq;
      int32_t id = -1;
      int32_t rhs = -1;
      size_t cite_at = n_toks;
      size_t i;
      if (cert->n_equations >= CF_MAX_GF2DEP_EQUATIONS)
        CF_GF2_PARSE_FAIL("equation cap exceeded");
      if (n_toks < 4 || !tok_parse_int(&toks[1], &id) || !tok_parse_int(&toks[3], &rhs) ||
          (rhs != 0 && rhs != 1))
        CF_GF2_PARSE_FAIL("malformed eq line");
      if (id != (int32_t)cert->n_equations) CF_GF2_PARSE_FAIL("eq id out of order");
      memset(&eq, 0, sizeof(eq));
      eq.rhs = (int)rhs;
      for (i = 4; i < n_toks; ++i) {
        if (tok_eq(&toks[i], "cite")) {
          cite_at = i;
          break;
        }
      }
      if (cite_at == n_toks) {
        dep_equation_clear(&eq);
        CF_GF2_PARSE_FAIL("eq line without cite");
      }
      if (tok_eq(&toks[2], "prim")) {
        int32_t k = -1;
        eq.super = false;
        if (cite_at < 5 || !tok_parse_int(&toks[4], &k) || k < 1 ||
            (size_t)k > CF_MAX_GF2DEP_PRIMS_PER_EQ) {
          dep_equation_clear(&eq);
          CF_GF2_PARSE_FAIL("prim eq header malformed or over prim cap");
        }
        for (i = 5; i < cite_at; ++i) {
          int32_t v = 0;
          if (!tok_parse_int(&toks[i], &v) || v <= 0) {
            dep_equation_clear(&eq);
            CF_GF2_PARSE_FAIL("prim eq var malformed");
          }
          if (!dep_equation_push_var(&eq, v)) {
            dep_equation_clear(&eq);
            CF_GF2_PARSE_FAIL("out of memory");
          }
        }
        if (eq.n_vars != (size_t)k) {
          dep_equation_clear(&eq);
          CF_GF2_PARSE_FAIL("prim eq var count != k");
        }
      } else if (tok_eq(&toks[2], "super")) {
        eq.super = true;
        if (cite_at != 10) {
          dep_equation_clear(&eq);
          CF_GF2_PARSE_FAIL("super eq header malformed");
        }
        for (i = 4; i < cite_at; ++i) {
          int32_t v = 0;
          if (!tok_parse_int(&toks[i], &v) || v <= 0) {
            dep_equation_clear(&eq);
            CF_GF2_PARSE_FAIL("super eq var malformed");
          }
          if (!dep_equation_push_var(&eq, v)) {
            dep_equation_clear(&eq);
            CF_GF2_PARSE_FAIL("out of memory");
          }
        }
      } else {
        dep_equation_clear(&eq);
        CF_GF2_PARSE_FAIL("unknown eq kind");
      }
      if (cite_at + 1 >= n_toks || n_toks - cite_at - 1 > CF_MAX_GF2DEP_CITED_PER_EQ) {
        dep_equation_clear(&eq);
        CF_GF2_PARSE_FAIL("cited clause cap exceeded");
      }
      for (i = cite_at + 1; i < n_toks; ++i) {
        int32_t cid = -1;
        if (!tok_parse_int(&toks[i], &cid) || cid < 0) {
          dep_equation_clear(&eq);
          CF_GF2_PARSE_FAIL("cited clause id malformed");
        }
        if (!dep_equation_push_cited(&eq, cid)) {
          dep_equation_clear(&eq);
          CF_GF2_PARSE_FAIL("out of memory");
        }
      }
      if (!cfcert_grow((void**)&cert->equations, &cert->equations_cap,
                       cert->n_equations + 1, sizeof(CfDepEquation))) {
        dep_equation_clear(&eq);
        CF_GF2_PARSE_FAIL("out of memory");
      }
      cert->equations[cert->n_equations++] = eq;
    } else if (tok_eq(&toks[0], "dep")) {
      size_t i;
      saw_dep = true;
      for (i = 1; i < n_toks; ++i) {
        int32_t id = -1;
        if (!tok_parse_int(&toks[i], &id) || id < 0) CF_GF2_PARSE_FAIL("dep id malformed");
        if (!cfcert_grow((void**)&cert->dep, &cert->dep_cap, cert->n_dep + 1,
                         sizeof(int32_t)))
          CF_GF2_PARSE_FAIL("out of memory");
        cert->dep[cert->n_dep++] = id;
      }
    } else if (tok_eq(&toks[0], "end")) {
      saw_end = true;
      break;
    } else {
      CF_GF2_PARSE_FAIL("unknown cert line");
    }
  }
#undef CF_GF2_PARSE_FAIL
  free(toks);
  if (!saw_magic || cert->system[0] == '\0' || cert->n_equations == 0 || !saw_dep ||
      !saw_end) {
    set_err(err, err_cap, "incomplete certificate");
    dep_cert_clear(cert);
    return false;
  }
  {
    size_t i;
    bool is_super = strcmp(cert->system, "super") == 0;
    for (i = 0; i < cert->n_equations; ++i) {
      if (cert->equations[i].super != is_super) {
        set_err(err, err_cap, "eq kind does not match system declaration");
        dep_cert_clear(cert);
        return false;
      }
    }
  }
  return true;
}

/* ---------------- small helpers ---------------- */

static int64_t position_in(const int32_t* sorted_vars, size_t n, int64_t var) {
  size_t lo = 0, hi = n;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if ((int64_t)sorted_vars[mid] < var)
      lo = mid + 1;
    else
      hi = mid;
  }
  if (lo < n && (int64_t)sorted_vars[lo] == var) return (int64_t)lo;
  return -1;
}

static int64_t lit_var_i64(int32_t lit) { return lit < 0 ? -(int64_t)lit : (int64_t)lit; }

static unsigned popcount_u64(uint64_t v) {
  unsigned n = 0;
  while (v != 0) {
    v &= v - 1;
    ++n;
  }
  return n;
}

/* Sorted symmetric difference of two sorted unique arrays. Returns a
 * fresh array (NULL when the result is empty or on allocation
 * failure; *ok distinguishes). */
static int32_t* symdiff_sorted(const int32_t* a, size_t an, const int32_t* b, size_t bn,
                               size_t* out_len, bool* ok) {
  int32_t* out = NULL;
  size_t i = 0, j = 0, o = 0;
  *out_len = 0;
  *ok = true;
  if (an + bn == 0) return NULL;
  out = (int32_t*)malloc((an + bn) * sizeof(int32_t));
  if (out == NULL) {
    *ok = false;
    return NULL;
  }
  while (i < an && j < bn) {
    if (a[i] < b[j])
      out[o++] = a[i++];
    else if (b[j] < a[i])
      out[o++] = b[j++];
    else {
      ++i;
      ++j;
    }
  }
  while (i < an) out[o++] = a[i++];
  while (j < bn) out[o++] = b[j++];
  *out_len = o;
  return out;
}

/* ---------------- equation re-derivation ---------------- */

static bool check_prim_syntactic(const CfDepEquation* eq, const CfCnf* clauses, char* err,
                                 size_t err_cap) {
  size_t k = eq->n_vars;
  size_t need, i, n_masks = 0;
  int32_t* seen_ids = NULL;
  uint64_t* masks = NULL;
  int32_t* cvars = NULL;
  int parity = -1;
  bool result_ok = false;
#define CF_GF2_PRIM_FAIL(msg) \
  do { \
    set_err(err, err_cap, (msg)); \
    goto done; \
  } while (0)
  if (k < 2) CF_GF2_PRIM_FAIL("prim eq with k<2 needs exhaustive path (unsupported here)");
  for (i = 1; i < k; ++i) {
    if (eq->vars[i] <= eq->vars[i - 1])
      CF_GF2_PRIM_FAIL("prim eq vars not strictly ascending");
  }
  need = (size_t)1 << (k - 1);
  if (eq->n_cited != need) CF_GF2_PRIM_FAIL("prim cited count != 2^(k-1)");
  seen_ids = (int32_t*)malloc((need != 0 ? need : 1) * sizeof(int32_t));
  masks = (uint64_t*)malloc((need != 0 ? need : 1) * sizeof(uint64_t));
  cvars = (int32_t*)malloc(k * sizeof(int32_t));
  if (seen_ids == NULL || masks == NULL || cvars == NULL) CF_GF2_PRIM_FAIL("out of memory");
  for (i = 0; i < eq->n_cited; ++i) {
    int32_t cid = eq->cited[i];
    const int32_t* clause;
    size_t clen = 0, j;
    uint64_t mask = 0;
    int par;
    if (cid < 0 || (size_t)cid >= clauses->nclauses)
      CF_GF2_PRIM_FAIL("cited clause id out of range");
    {
      size_t s;
      bool dup = false;
      for (s = 0; s < i; ++s) {
        if (seen_ids[s] == cid) dup = true;
      }
      if (dup) CF_GF2_PRIM_FAIL("duplicate cited clause id");
    }
    seen_ids[i] = cid;
    clause = cf_cnf_clause(clauses, (size_t)cid, &clen);
    if (clen != k) CF_GF2_PRIM_FAIL("cited clause width mismatch");
    for (j = 0; j < clen; ++j) {
      int32_t lit = clause[j];
      int64_t p = position_in(eq->vars, k, lit_var_i64(lit));
      if (p < 0) CF_GF2_PRIM_FAIL("cited clause varset mismatch");
      cvars[j] = (int32_t)lit_var_i64(lit);
      if (lit < 0) mask |= (uint64_t)1 << (unsigned)p;
    }
    qsort(cvars, k, sizeof(int32_t), cfcert_cmp_i32);
    for (j = 0; j < k; ++j) {
      if (cvars[j] != eq->vars[j]) CF_GF2_PRIM_FAIL("cited clause varset mismatch");
    }
    {
      size_t m;
      bool exists = false;
      for (m = 0; m < n_masks; ++m) {
        if (masks[m] == mask) exists = true;
      }
      if (!exists) masks[n_masks++] = mask;
    }
    par = (int)(popcount_u64(mask) & 1u);
    if (parity < 0)
      parity = par;
    else if (parity != par)
      CF_GF2_PRIM_FAIL("falsifying patterns not parity-uniform");
  }
  if (n_masks != need) CF_GF2_PRIM_FAIL("distinct falsifying patterns != 2^(k-1)");
  if (eq->rhs != 1 - parity) CF_GF2_PRIM_FAIL("rhs mismatch vs forbidden parity");
  result_ok = true;
done:
  free(seen_ids);
  free(masks);
  free(cvars);
  return result_ok;
#undef CF_GF2_PRIM_FAIL
}

typedef struct {
  int32_t* pos;
  unsigned char* positive;
  size_t n;
} CfEncClause;

static bool check_super_exhaustive(const CfDepEquation* eq, const CfCnf* clauses,
                                   CfGf2DepResult* result, char* err, size_t err_cap) {
  int32_t prims[6];
  int32_t seen_prims[6];
  size_t n_seen = 0, i;
  CfEncClause* encoded = NULL;
  int32_t* seen_ids = NULL;
  bool result_ok = false;
  size_t total;
#define CF_GF2_SUPER_FAIL(msg) \
  do { \
    set_err(err, err_cap, (msg)); \
    goto done; \
  } while (0)
  for (i = 0; i < 3; ++i) {
    int32_t a = eq->vars[2 * i];
    int32_t b = eq->vars[2 * i + 1];
    size_t s;
    bool bad = false;
    if (!(a < b)) bad = true;
    for (s = 0; !bad && s < n_seen; ++s) {
      if (seen_prims[s] == a || seen_prims[s] == b) bad = true;
    }
    if (bad) CF_GF2_SUPER_FAIL("super eq pairs malformed or overlapping");
    seen_prims[n_seen++] = a;
    seen_prims[n_seen++] = b;
  }
  for (i = 0; i < 6; ++i) prims[i] = seen_prims[i];
  qsort(prims, 6, sizeof(int32_t), cfcert_cmp_i32);
  encoded = (CfEncClause*)calloc(eq->n_cited != 0 ? eq->n_cited : 1, sizeof(CfEncClause));
  seen_ids = (int32_t*)malloc((eq->n_cited != 0 ? eq->n_cited : 1) * sizeof(int32_t));
  if (encoded == NULL || seen_ids == NULL) CF_GF2_SUPER_FAIL("out of memory");
  for (i = 0; i < eq->n_cited; ++i) {
    int32_t cid = eq->cited[i];
    const int32_t* clause;
    size_t clen = 0, j;
    if (cid < 0 || (size_t)cid >= clauses->nclauses)
      CF_GF2_SUPER_FAIL("cited clause id out of range");
    {
      size_t s;
      bool dup = false;
      for (s = 0; s < i; ++s) {
        if (seen_ids[s] == cid) dup = true;
      }
      if (dup) CF_GF2_SUPER_FAIL("duplicate cited clause id");
    }
    seen_ids[i] = cid;
    clause = cf_cnf_clause(clauses, (size_t)cid, &clen);
    encoded[i].n = clen;
    encoded[i].pos = (int32_t*)malloc((clen != 0 ? clen : 1) * sizeof(int32_t));
    encoded[i].positive = (unsigned char*)malloc((clen != 0 ? clen : 1));
    if (encoded[i].pos == NULL || encoded[i].positive == NULL)
      CF_GF2_SUPER_FAIL("out of memory");
    for (j = 0; j < clen; ++j) {
      int64_t p = position_in(prims, 6, lit_var_i64(clause[j]));
      if (p < 0) CF_GF2_SUPER_FAIL("cited clause var outside super prims");
      encoded[i].pos[j] = (int32_t)p;
      encoded[i].positive[j] = clause[j] > 0 ? 1 : 0;
    }
  }
  total = (size_t)1 << 6;
  {
    size_t mask;
    int pair_pos[3][2];
    for (i = 0; i < 3; ++i) {
      pair_pos[i][0] = (int)position_in(prims, 6, eq->vars[2 * i]);
      pair_pos[i][1] = (int)position_in(prims, 6, eq->vars[2 * i + 1]);
    }
    for (mask = 0; mask < total; ++mask) {
      bool satisfied = true;
      size_t ci;
      result->exh_assignments += 1;
      for (ci = 0; ci < eq->n_cited; ++ci) {
        bool clause_sat = false;
        size_t j;
        result->w_exh += 1;
        for (j = 0; j < encoded[ci].n; ++j) {
          bool value = ((mask >> (unsigned)encoded[ci].pos[j]) & 1u) != 0;
          if (value == (encoded[ci].positive[j] != 0)) {
            clause_sat = true;
            break;
          }
        }
        if (!clause_sat) {
          satisfied = false;
          break;
        }
      }
      if (!satisfied) continue;
      {
        int parity = 0;
        for (i = 0; i < 3; ++i) {
          int va = (int)((mask >> (unsigned)pair_pos[i][0]) & 1u);
          int vb = (int)((mask >> (unsigned)pair_pos[i][1]) & 1u);
          parity ^= (va | vb);
        }
        if (parity != eq->rhs) CF_GF2_SUPER_FAIL("super equation falsified by cited clauses");
      }
    }
  }
  result_ok = true;
done:
  if (encoded != NULL) {
    for (i = 0; i < eq->n_cited; ++i) {
      free(encoded[i].pos);
      free(encoded[i].positive);
    }
    free(encoded);
  }
  free(seen_ids);
  return result_ok;
#undef CF_GF2_SUPER_FAIL
}

/* ---------------- sparse elimination (checker-owned) ---------------- */

typedef struct {
  int32_t* cols;
  size_t n;
  int rhs;
} CfElimRow;

typedef struct {
  CfElimRow* rows;
  size_t n_rows;
  size_t rows_cap;
} CfElimRows;

static void elim_rows_clear(CfElimRows* rows) {
  size_t i;
  for (i = 0; i < rows->n_rows; ++i) free(rows->rows[i].cols);
  free(rows->rows);
  memset(rows, 0, sizeof(*rows));
}

static bool elim_rows_push(CfElimRows* rows, int32_t* cols, size_t n, int rhs) {
  if (!cfcert_grow((void**)&rows->rows, &rows->rows_cap, rows->n_rows + 1,
                   sizeof(CfElimRow)))
    return false;
  rows->rows[rows->n_rows].cols = cols;
  rows->rows[rows->n_rows].n = n;
  rows->rows[rows->n_rows].rhs = rhs;
  ++rows->n_rows;
  return true;
}

typedef struct {
  int32_t* cols;
  size_t n;
  int rhs;
  bool present;
} CfBasisEntry;

/* Sparse elimination over sorted-column rows. Pivot = smallest column.
 * Charge convention (prototype-identical): initial row size, +1 per
 * pivot lookup, +basis-row size per reduction step. The scan continues
 * past the first contradiction so rank is the full row-set rank. */
static bool sparse_eliminate(const CfElimRow* rows, size_t n_rows, size_t ncols,
                             uint64_t* rank_out, bool* inconsistent_out,
                             uint64_t* visits_out) {
  CfBasisEntry* basis = NULL;
  size_t r;
  *rank_out = 0;
  *inconsistent_out = false;
  *visits_out = 0;
  basis = (CfBasisEntry*)calloc(ncols != 0 ? ncols : 1, sizeof(CfBasisEntry));
  if (basis == NULL) return false;
  for (r = 0; r < n_rows; ++r) {
    int32_t* cur = NULL;
    size_t cur_n = rows[r].n;
    int rhs = rows[r].rhs & 1;
    bool inserted = false;
    if (cur_n != 0) {
      cur = (int32_t*)malloc(cur_n * sizeof(int32_t));
      if (cur == NULL) goto oom;
      memcpy(cur, rows[r].cols, cur_n * sizeof(int32_t));
    }
    *visits_out += cur_n;
    while (cur_n != 0) {
      int32_t pivot;
      *visits_out += 1;
      pivot = cur[0];
      if (pivot < 0 || (size_t)pivot >= ncols) {
        free(cur);
        goto oom;
      }
      if (!basis[pivot].present) {
        basis[pivot].cols = cur;
        basis[pivot].n = cur_n;
        basis[pivot].rhs = rhs;
        basis[pivot].present = true;
        cur = NULL;
        *rank_out += 1;
        inserted = true;
        break;
      }
      {
        size_t next_n = 0;
        bool ok = true;
        int32_t* next;
        *visits_out += basis[pivot].n;
        next = symdiff_sorted(cur, cur_n, basis[pivot].cols, basis[pivot].n, &next_n, &ok);
        if (!ok) {
          free(cur);
          goto oom;
        }
        free(cur);
        cur = next;
        cur_n = next_n;
        rhs ^= basis[pivot].rhs;
      }
    }
    free(cur);
    if (!inserted && cur_n == 0 && rhs != 0) *inconsistent_out = true;
    continue;
  oom:
    {
      size_t b;
      for (b = 0; b < ncols; ++b) free(basis[b].cols);
      free(basis);
      return false;
    }
  }
  {
    size_t b;
    for (b = 0; b < ncols; ++b) free(basis[b].cols);
  }
  free(basis);
  return true;
}

/* uint64 key -> filtered first-occurrence index map (super columns). */
typedef struct {
  uint64_t key;
  int32_t value;
  bool used;
} CfPairEntry;

typedef struct {
  CfPairEntry* entries;
  size_t cap; /* power of two */
  size_t count;
} CfPairMap;

static void pair_map_clear(CfPairMap* map) {
  free(map->entries);
  memset(map, 0, sizeof(*map));
}

static uint64_t pair_hash(uint64_t key) {
  /* splitmix64 finaliser */
  key ^= key >> 30;
  key *= (uint64_t)0xbf58476d1ce4e5b9ULL;
  key ^= key >> 27;
  key *= (uint64_t)0x94d049bb133111ebULL;
  key ^= key >> 31;
  return key;
}

static bool pair_map_grow(CfPairMap* map) {
  size_t new_cap = map->cap != 0 ? map->cap * 2 : 64;
  CfPairEntry* next = (CfPairEntry*)calloc(new_cap, sizeof(CfPairEntry));
  size_t i;
  if (next == NULL) return false;
  for (i = 0; i < map->cap; ++i) {
    size_t slot;
    if (!map->entries[i].used) continue;
    slot = (size_t)pair_hash(map->entries[i].key) & (new_cap - 1);
    while (next[slot].used) slot = (slot + 1) & (new_cap - 1);
    next[slot] = map->entries[i];
  }
  free(map->entries);
  map->entries = next;
  map->cap = new_cap;
  return true;
}

static bool pair_map_get_or_insert(CfPairMap* map, uint64_t key, int32_t* value_out) {
  size_t slot;
  if (map->cap == 0 || (map->count + 1) * 10 > map->cap * 7) {
    if (!pair_map_grow(map)) return false;
  }
  slot = (size_t)pair_hash(key) & (map->cap - 1);
  while (map->entries[slot].used) {
    if (map->entries[slot].key == key) {
      *value_out = map->entries[slot].value;
      return true;
    }
    slot = (slot + 1) & (map->cap - 1);
  }
  map->entries[slot].used = true;
  map->entries[slot].key = key;
  map->entries[slot].value = (int32_t)map->count;
  *value_out = (int32_t)map->count;
  ++map->count;
  return true;
}

/* ---------------- top-level check ---------------- */

CfGf2DepResult cf_check_gf2_dep(const CfCnf* clauses, const char* cert_text,
                                size_t cert_len) {
  CfGf2DepResult result;
  CfDepCert cert;
  char error[256];
  char why[256];
  unsigned char* seen_cited = NULL;
  unsigned char* seen_dep = NULL;
  CfElimRows rows;
  CfPairMap super_col;
  int32_t* all_prim_vars = NULL;
  size_t n_all_prim_vars = 0;
  int32_t* acc = NULL;
  size_t acc_n = 0;
  size_t i;
  bool is_super;
  why[0] = '\0';
  cf_gf2dep_result_init(&result);
  memset(&cert, 0, sizeof(cert));
  memset(&rows, 0, sizeof(rows));
  memset(&super_col, 0, sizeof(super_col));
  error[0] = '\0';
  if (clauses == NULL) clauses = &(CfCnf){0};
  if (!parse_cert(cert_text != NULL ? cert_text : "", cert_len, &cert, error,
                  sizeof(error))) {
    set_reason(&result, error);
    result.work = result.d_used + result.w_elim + result.w_exh;
    return result;
  }
  if (cert.system[0] != '\0') {
    size_t sl = strlen(cert.system);
    if (sl >= sizeof(result.system)) sl = sizeof(result.system) - 1;
    memcpy(result.system, cert.system, sl);
    result.system[sl] = '\0';
  }
  result.equations = cert.n_equations;
  if (cert.n_equations == 0) {
    set_reason(&result, "certificate declares no equations");
    goto fail;
  }
  is_super = strcmp(cert.system, "super") == 0;

  /* Distinct cited-clause accounting (D_used / D_clauses), in order. */
  if (clauses->nclauses != 0) {
    seen_cited = (unsigned char*)calloc(clauses->nclauses, 1);
    if (seen_cited == NULL) {
      set_reason(&result, "out of memory");
      goto fail;
    }
  }
  for (i = 0; i < cert.n_equations; ++i) {
    size_t j;
    for (j = 0; j < cert.equations[i].n_cited; ++j) {
      int32_t cid = cert.equations[i].cited[j];
      size_t clen = 0;
      if (cid < 0 || (size_t)cid >= clauses->nclauses) {
        set_reason(&result, "cited clause id out of range");
        goto fail;
      }
      if (!seen_cited[cid]) {
        seen_cited[cid] = 1;
        result.d_clauses += 1;
        (void)cf_cnf_clause(clauses, (size_t)cid, &clen);
        result.d_used += clen;
      }
    }
  }
  free(seen_cited);
  seen_cited = NULL;

  /* Re-derive every equation from cited clauses only. */
  for (i = 0; i < cert.n_equations; ++i) {
    bool eq_ok;
    error[0] = '\0';
    if (is_super)
      eq_ok = check_super_exhaustive(&cert.equations[i], clauses, &result, error,
                                     sizeof(error));
    else
      eq_ok = check_prim_syntactic(&cert.equations[i], clauses, error, sizeof(error));
    if (!eq_ok) {
      set_reason(&result, error);
      goto fail;
    }
  }

  if (cert.n_dep == 0) {
    set_reason(&result, "empty dep");
    goto fail;
  }
  seen_dep = (unsigned char*)calloc(cert.n_equations != 0 ? cert.n_equations : 1, 1);
  if (seen_dep == NULL) {
    set_reason(&result, "out of memory");
    goto fail;
  }
  for (i = 0; i < cert.n_dep; ++i) {
    int32_t id = cert.dep[i];
    if (id < 0 || (size_t)id >= cert.n_equations || seen_dep[id]) {
      set_reason(&result, "dep id out of range or duplicated");
      goto fail;
    }
    seen_dep[id] = 1;
  }
  free(seen_dep);
  seen_dep = NULL;
  result.dep_size = cert.n_dep;

  /* Dep rows over compressed columns. */
  if (is_super) {
    for (i = 0; i < cert.n_dep; ++i) {
      const CfDepEquation* eq = &cert.equations[cert.dep[i]];
      int32_t* cols = (int32_t*)malloc(3 * sizeof(int32_t));
      size_t t;
      if (cols == NULL) {
        set_reason(&result, "out of memory");
        goto fail;
      }
      for (t = 0; t < 3; ++t) {
        uint64_t key = ((uint64_t)(uint32_t)eq->vars[2 * t] << 32) |
                       (uint64_t)(uint32_t)eq->vars[2 * t + 1];
        int32_t idx = -1;
        if (!pair_map_get_or_insert(&super_col, key, &idx)) {
          free(cols);
          set_reason(&result, "out of memory");
          goto fail;
        }
        cols[t] = idx;
      }
      qsort(cols, 3, sizeof(int32_t), cfcert_cmp_i32);
      if (!elim_rows_push(&rows, cols, 3, eq->rhs)) {
        free(cols);
        set_reason(&result, "out of memory");
        goto fail;
      }
    }
  } else {
    size_t total_vars = 0, fill = 0;
    for (i = 0; i < cert.n_dep; ++i) total_vars += cert.equations[cert.dep[i]].n_vars;
    all_prim_vars = (int32_t*)malloc((total_vars != 0 ? total_vars : 1) * sizeof(int32_t));
    if (all_prim_vars == NULL) {
      set_reason(&result, "out of memory");
      goto fail;
    }
    for (i = 0; i < cert.n_dep; ++i) {
      const CfDepEquation* eq = &cert.equations[cert.dep[i]];
      size_t j;
      for (j = 0; j < eq->n_vars; ++j) all_prim_vars[fill++] = eq->vars[j];
    }
    qsort(all_prim_vars, total_vars, sizeof(int32_t), cfcert_cmp_i32);
    n_all_prim_vars = 0;
    for (i = 0; i < total_vars; ++i) {
      if (n_all_prim_vars == 0 || all_prim_vars[i] != all_prim_vars[n_all_prim_vars - 1])
        all_prim_vars[n_all_prim_vars++] = all_prim_vars[i];
    }
    /* The first n_all_prim_vars entries are now the sorted distinct set
     * (in-place dedup above writes only at or behind the read index). */
    for (i = 0; i < cert.n_dep; ++i) {
      const CfDepEquation* eq = &cert.equations[cert.dep[i]];
      int32_t* cols =
          (int32_t*)malloc((eq->n_vars != 0 ? eq->n_vars : 1) * sizeof(int32_t));
      size_t j;
      if (cols == NULL) {
        set_reason(&result, "out of memory");
        goto fail;
      }
      for (j = 0; j < eq->n_vars; ++j)
        cols[j] = (int32_t)position_in(all_prim_vars, n_all_prim_vars, eq->vars[j]);
      if (!elim_rows_push(&rows, cols, eq->n_vars, eq->rhs)) {
        free(cols);
        set_reason(&result, "out of memory");
        goto fail;
      }
    }
  }

  /* Independent elimination over the dep system. */
  {
    uint64_t rank = 0, visits = 0;
    bool inconsistent = false;
    size_t ncols = is_super ? super_col.count : n_all_prim_vars;
    if (!sparse_eliminate(rows.rows, rows.n_rows, ncols, &rank, &inconsistent, &visits)) {
      result.rank = rank;
      result.w_elim = visits;
      set_reason(&result, "out of memory");
      goto fail;
    }
    result.rank = rank;
    result.w_elim = visits;
    if (!inconsistent) {
      set_reason(&result, "dep system is consistent (no 0=1 row)");
      goto fail;
    }
  }

  /* Direct combination check: dep rows must sum to empty vars, rhs 1. */
  {
    int rhs = 0;
    for (i = 0; i < rows.n_rows; ++i) {
      size_t next_n = 0;
      bool ok = true;
      int32_t* next;
      result.combo_visits += rows.rows[i].n;
      next = symdiff_sorted(acc, acc_n, rows.rows[i].cols, rows.rows[i].n, &next_n, &ok);
      if (!ok) {
        set_reason(&result, "out of memory");
        goto fail;
      }
      free(acc);
      acc = next;
      acc_n = next_n;
      rhs ^= (rows.rows[i].rhs & 1);
    }
    if (acc_n != 0 || rhs != 1) {
      set_reason(&result, "dep combination does not sum to 0=1");
      goto fail;
    }
  }

  result.ok = true;
  result.refuted = true;
  set_reason(&result, "ok");
  result.work = result.d_used + result.w_elim + result.w_exh;
  free(seen_cited);
  free(seen_dep);
  elim_rows_clear(&rows);
  pair_map_clear(&super_col);
  free(all_prim_vars);
  free(acc);
  dep_cert_clear(&cert);
  return result;

fail:
  result.ok = false;
  result.refuted = false;
  if (result.reason[0] == '\0') set_reason(&result, why);
  result.work = result.d_used + result.w_elim + result.w_exh;
  free(seen_cited);
  free(seen_dep);
  elim_rows_clear(&rows);
  pair_map_clear(&super_col);
  free(all_prim_vars);
  free(acc);
  dep_cert_clear(&cert);
  return result;
}

/* ---------------- lenient DIMACS text reader ---------------- */

typedef struct {
  int32_t* lits;
  size_t len;
  size_t cap;
} CfTempClause;

bool cf_read_dimacs_text(const char* text, size_t len, CfCnf* out, char* err,
                         size_t err_cap) {
  CfTempClause* clauses = NULL;
  size_t n_clauses = 0, clauses_cap = 0;
  int32_t* current = NULL;
  size_t current_len = 0, current_cap = 0;
  CfTok* toks = NULL;
  size_t n_toks = 0, toks_cap = 0;
  size_t pos = 0;
  const char* line = NULL;
  size_t line_len = 0;
  size_t i;
  bool ok = false;
  cf_cnf_init(out);
  if (text == NULL) text = "";
#define CF_GF2_DIMACS_FAIL(msg) \
  do { \
    set_err(err, err_cap, (msg)); \
    goto cleanup; \
  } while (0)
  while (next_line_mem(text, len, &pos, &line, &line_len)) {
    size_t t;
    if (!tokenize_line(line, line_len, &toks, &n_toks, &toks_cap))
      CF_GF2_DIMACS_FAIL("out of memory");
    if (n_toks == 0) continue;
    if (toks[0].p[0] == 'c' || toks[0].p[0] == 'p') continue;
    for (t = 0; t < n_toks; ++t) {
      int32_t v = 0;
      if (!tok_parse_int(&toks[t], &v)) CF_GF2_DIMACS_FAIL("non-integer token in CNF");
      if (v == 0) {
        if (!cfcert_grow((void**)&clauses, &clauses_cap, n_clauses + 1, sizeof(CfTempClause)))
          CF_GF2_DIMACS_FAIL("out of memory");
        clauses[n_clauses].lits = current;
        clauses[n_clauses].len = current_len;
        clauses[n_clauses].cap = current_cap;
        ++n_clauses;
        current = NULL;
        current_len = 0;
        current_cap = 0;
      } else {
        if (!cfcert_grow((void**)&current, &current_cap, current_len + 1, sizeof(int32_t)))
          CF_GF2_DIMACS_FAIL("out of memory");
        current[current_len++] = v;
      }
    }
  }
  if (current_len != 0) {
    if (!cfcert_grow((void**)&clauses, &clauses_cap, n_clauses + 1, sizeof(CfTempClause)))
      CF_GF2_DIMACS_FAIL("out of memory");
    clauses[n_clauses].lits = current;
    clauses[n_clauses].len = current_len;
    clauses[n_clauses].cap = current_cap;
    ++n_clauses;
    current = NULL;
    current_len = 0;
    current_cap = 0;
  }
  {
    const int32_t** ptrs = NULL;
    size_t* lens = NULL;
    if (n_clauses != 0) {
      ptrs = (const int32_t**)malloc(n_clauses * sizeof(int32_t*));
      lens = (size_t*)malloc(n_clauses * sizeof(size_t));
      if (ptrs == NULL || lens == NULL) {
        free(ptrs);
        free(lens);
        CF_GF2_DIMACS_FAIL("out of memory");
      }
      for (i = 0; i < n_clauses; ++i) {
        ptrs[i] = clauses[i].lits;
        lens[i] = clauses[i].len;
      }
    }
    ok = cf_cnf_from_clauses((const int32_t* const*)ptrs, lens, n_clauses, -1, out);
    free(ptrs);
    free(lens);
    if (!ok) CF_GF2_DIMACS_FAIL("out of memory");
  }
cleanup:
  free(toks);
  free(current);
  for (i = 0; i < n_clauses; ++i) free(clauses[i].lits);
  free(clauses);
  if (!ok) cf_cnf_free(out);
  return ok;
#undef CF_GF2_DIMACS_FAIL
}

/* ---------------- stream / file entry points ---------------- */

static bool read_all_stream(FILE* input, char** buf_out, size_t* len_out) {
  char* buf = NULL;
  size_t cap = 0, len = 0;
  for (;;) {
    size_t want;
    size_t got;
    if (!cfcert_reserve_bytes((void**)&buf, &cap, len + 8192)) {
      free(buf);
      return false;
    }
    want = cap - len;
    got = fread(buf + len, 1, want, input);
    len += got;
    if (got < want) break;
  }
  *buf_out = buf;
  *len_out = len;
  return true;
}

CfGf2DepResult cf_check_gf2_dep_stream(const CfCnf* clauses, FILE* cert) {
  CfGf2DepResult result;
  char* buf = NULL;
  size_t len = 0;
  cf_gf2dep_result_init(&result);
  if (cert == NULL || !read_all_stream(cert, &buf, &len)) {
    set_reason(&result, "out of memory");
    free(buf);
    return result;
  }
  result = cf_check_gf2_dep(clauses, buf, len);
  free(buf);
  return result;
}

CfGf2DepResult cf_check_gf2_dep_files(const char* cnf_path, const char* cert_path) {
  CfGf2DepResult result;
  char* cnf_text = NULL;
  char* cert_text = NULL;
  size_t cnf_len = 0, cert_len = 0;
  CfCnf clauses;
  FILE* in;
  char err[256];
  cf_gf2dep_result_init(&result);
  in = cfcert_fopen(cnf_path, "rb");
  if (in != NULL) {
    bool rd = read_all_stream(in, &cnf_text, &cnf_len);
    fclose(in);
    if (!rd) cnf_len = 0;
  }
  if (cnf_len == 0) {
    set_reason(&result, "cannot read CNF file");
    free(cnf_text);
    return result;
  }
  in = cfcert_fopen(cert_path, "rb");
  if (in != NULL) {
    bool rd = read_all_stream(in, &cert_text, &cert_len);
    fclose(in);
    if (!rd) cert_len = 0;
  }
  if (cert_len == 0) {
    set_reason(&result, "cannot read cert file");
    free(cnf_text);
    free(cert_text);
    return result;
  }
  err[0] = '\0';
  if (!cf_read_dimacs_text(cnf_text, cnf_len, &clauses, err, sizeof(err))) {
    set_reason(&result, err);
    free(cnf_text);
    free(cert_text);
    return result;
  }
  result = cf_check_gf2_dep(&clauses, cert_text, cert_len);
  cf_cnf_free(&clauses);
  free(cnf_text);
  free(cert_text);
  return result;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
