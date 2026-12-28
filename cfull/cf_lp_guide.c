/* cf_lp_guide.c - see cf_lp_guide.h. Transliterations:
 *  - DenseSimplex + compute_lp_guidance from cdcl/lp_guide.cpp
 *    (Bland entering/leaving, same pivot/tie/threshold constants,
 *    same cap reasons; float operation order preserved).
 *  - extract_lp_template_rows + BronKerbosch from
 *    certificates/farkas.cpp (same work charging: 1 per call,
 *    words per pivot scan, 2*words per intersect, +1 unchecked
 *    per candidate, as upstream).
 *  - DiagRouterFingerprint / diag_compute_router_fingerprint /
 *    diag_eval_router_tier / diag_amo_scout replicas from
 *    cdcl/main.cpp (the unordered_map/unordered_set originals are
 *    replaced by sort-based passes; every observable count is a
 *    total-order function of the clause bytes, so the counts, the
 *    4M emission-cap point and the capped flags agree).
 * Allocation failures return false; cold growth goes through the
 * cfp_* allocator indirection like the rest of cfull. */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include "cf_lp_guide.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_MSC_VER)
#include <intrin.h>
#endif

#include "cf_farkas.h" /* cf_detect_partition_farkas (cfcert, direct TU) */
#include "cf_solver.h" /* cf_now_ns */

static const double cf_lp_k_eps = 1e-9;
static const double cf_lp_k_pivot_eps = 1e-11;
static const double cf_lp_k_feas_tol = 1e-6;
static const double cf_lp_k_verify_tol = 1e-6;

/* FarkasLimits defaults (certificates/farkas.hpp), used by the LP
 * template extraction exactly as lp_guide.cpp passes {} limits. */
enum {
  CF_LP_MAX_PRIMARY_LITERALS = 20000,
  CF_LP_MAX_BK_CLIQUES = 5000,
  CF_LP_MAX_BK_WORK = 100000000,
  CF_LP_MAX_CLIQUE_SIZE = 1024
};

/* ---- small sort helpers ---- */
static int cf_lp_cmp_i32(const void* a, const void* b) {
  int32_t x = *(const int32_t*)a, y = *(const int32_t*)b;
  return (x > y) - (x < y);
}
static int cf_lp_cmp_i64(const void* a, const void* b) {
  int64_t x = *(const int64_t*)a, y = *(const int64_t*)b;
  return (x > y) - (x < y);
}
static int cf_lp_cmp_u64(const void* a, const void* b) {
  uint64_t x = *(const uint64_t*)a, y = *(const uint64_t*)b;
  return (x > y) - (x < y);
}
static int cf_lp_cmp_group(const void* a, const void* b) {
  const CfIntVec* x = (const CfIntVec*)a;
  const CfIntVec* y = (const CfIntVec*)b;
  size_t n = x->len < y->len ? x->len : y->len;
  size_t i;
  for (i = 0; i < n; i++) {
    if (x->data[i] != y->data[i]) return x->data[i] < y->data[i] ? -1 : 1;
  }
  if (x->len != y->len) return x->len < y->len ? -1 : 1;
  return 0;
}
static void cf_lp_sort_i32(CfIntVec* v) {
  if (v->len > 1) qsort(v->data, v->len, sizeof(int32_t), cf_lp_cmp_i32);
}
static void cf_lp_sort_u64(CfU64Vec* v) {
  if (v->len > 1) qsort(v->data, v->len, sizeof(uint64_t), cf_lp_cmp_u64);
}
static size_t cf_lp_lower_i32(const int32_t* data, size_t n, int32_t key) {
  size_t lo = 0, hi = n;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (data[mid] < key)
      lo = mid + 1;
    else
      hi = mid;
  }
  return lo;
}
static void cf_lp_dedupe_i32(CfIntVec* v) {
  size_t i, w = 0;
  for (i = 0; i < v->len; i++) {
    if (w == 0 || v->data[i] != v->data[w - 1]) v->data[w++] = v->data[i];
  }
  v->len = w;
}
static int32_t cf_lp_abs_var(int32_t lit) {
  if (lit == INT32_MIN) return INT32_MAX;
  return lit < 0 ? -lit : lit;
}
static uint64_t cf_lp_popcount64(uint64_t v) {
#if defined(_MSC_VER)
  return (uint64_t)__popcnt64(v);
#else
  return (uint64_t)__builtin_popcountll(v);
#endif
}
static void cf_lp_set_reason(char* buf, size_t cap, const char* text) {
  if (cap == 0) return;
  snprintf(buf, cap, "%s", text != NULL ? text : "");
}

/* ---- binary-clause set (pair_key keys, sorted) ---- */
static uint64_t cf_lp_pair_key(int32_t a, int32_t b) {
  int32_t lo = a < b ? a : b;
  int32_t hi = a < b ? b : a;
  return ((uint64_t)(uint32_t)hi << 32) | (uint64_t)(uint32_t)lo;
}
static bool cf_lp_binset_contains(const CfU64Vec* set, uint64_t key) {
  size_t lo = 0, hi = set->len;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (set->data[mid] < key)
      lo = mid + 1;
    else
      hi = mid;
  }
  return lo < set->len && set->data[lo] == key;
}
static bool cf_lp_build_binset(const CfCnfFormula* cnf, CfU64Vec* out) {
  size_t i;
  for (i = 0; i < cnf->len; i++) {
    if (cnf->clauses[i].len == 2) {
      if (!CfU64Vec_push(out, cf_lp_pair_key(cnf->clauses[i].data[0],
                                              cnf->clauses[i].data[1])))
        return false;
    }
  }
  cf_lp_sort_u64(out);
  /* dedupe in place */
  {
    size_t w = 0;
    for (i = 0; i < out->len; i++) {
      if (w == 0 || out->data[i] != out->data[w - 1]) out->data[w++] = out->data[i];
    }
    out->len = w;
  }
  return true;
}
static uint64_t cf_lp_missing_pairs(const CfIntVec* lits, const CfU64Vec* binset) {
  uint64_t missing = 0;
  size_t i, j;
  for (i = 0; i < lits->len; i++)
    for (j = i + 1; j < lits->len; j++)
      if (!cf_lp_binset_contains(binset, cf_lp_pair_key(-lits->data[i],
                                                       -lits->data[j])))
        ++missing;
  return missing;
}

/* ---- Bron-Kerbosch (Tomita, pivot) over bitset adjacency ---- */
typedef struct {
  int n;
  size_t words;
  uint64_t* adj; /* n * words */
  uint64_t max_bk_cliques;
  uint64_t max_bk_work;
  size_t max_clique_size;
  uint64_t work;
  bool truncated;
  bool oom;
  char reason[32];
  CfIntVec* cliques;
  size_t cliques_len, cliques_cap;
} CfLpBk;

static bool cf_lp_bk_charge(CfLpBk* bk, uint64_t amount) {
  bk->work += amount;
  if (bk->work > bk->max_bk_work) {
    bk->truncated = true;
    cf_lp_set_reason(bk->reason, sizeof(bk->reason), "cap_bk_work");
    return false;
  }
  return true;
}
static bool cf_lp_bk_test(const uint64_t* set, int v) {
  return ((set[v / 64] >> (v % 64)) & 1ULL) != 0;
}
static void cf_lp_bk_push_clique(CfLpBk* bk, const CfIntVec* r) {
  CfIntVec* slot;
  if (bk->cliques_len == bk->cliques_cap) {
    size_t grown = bk->cliques_cap != 0 ? bk->cliques_cap * 2 : 16;
    CfIntVec* next = (CfIntVec*)cfp_realloc(bk->cliques,
                                            grown * sizeof(CfIntVec));
    if (next == NULL) {
      bk->oom = true;
      return;
    }
    bk->cliques = next;
    bk->cliques_cap = grown;
  }
  slot = &bk->cliques[bk->cliques_len];
  memset(slot, 0, sizeof(*slot));
  if (r->len > 0) {
    if (!CfIntVec_reserve(slot, r->len)) {
      CfIntVec_free(slot);
      bk->oom = true;
      return;
    }
    memcpy(slot->data, r->data, r->len * sizeof(int32_t));
    slot->len = r->len;
  }
  bk->cliques_len++;
}
static void cf_lp_bk_expand(CfLpBk* bk, CfIntVec* r, uint64_t* p, uint64_t* x) {
  size_t w;
  int pivot;
  size_t best;
  CfIntVec candidates;
  size_t ci;
  bool p_empty = true, x_empty = true;
  if (bk->truncated || bk->oom) return;
  if (!cf_lp_bk_charge(bk, 1)) return;
  for (w = 0; w < bk->words; w++) {
    p_empty = p_empty && p[w] == 0;
    x_empty = x_empty && x[w] == 0;
  }
  if (p_empty && x_empty) {
    if (r->len > bk->max_clique_size) {
      bk->truncated = true;
      cf_lp_set_reason(bk->reason, sizeof(bk->reason), "cap_clique_size");
      return;
    }
    cf_lp_bk_push_clique(bk, r);
    if (bk->oom) return;
    if (bk->cliques_len > bk->max_bk_cliques) {
      bk->truncated = true;
      cf_lp_set_reason(bk->reason, sizeof(bk->reason), "cap_bk_cliques");
    }
    return;
  }
  pivot = -1;
  best = 0;
  {
    int v;
    for (v = 0; v < bk->n; v++) {
      const uint64_t* row;
      size_t deg = 0;
      if (!cf_lp_bk_test(p, v) && !cf_lp_bk_test(x, v)) continue;
      row = bk->adj + (size_t)v * bk->words;
      for (w = 0; w < bk->words; w++) deg += (size_t)cf_lp_popcount64(p[w] & row[w]);
      if (pivot < 0 || deg > best) {
        pivot = v;
        best = deg;
      }
    }
  }
  memset(&candidates, 0, sizeof(candidates));
  {
    const uint64_t* prow = bk->adj + (size_t)pivot * bk->words;
    int v;
    for (v = 0; v < bk->n; v++) {
      if (cf_lp_bk_test(p, v) && !cf_lp_bk_test(prow, v)) {
        if (!CfIntVec_push(&candidates, v)) {
          bk->oom = true;
          CfIntVec_free(&candidates);
          return;
        }
      }
    }
  }
  if (!cf_lp_bk_charge(bk, (uint64_t)bk->words)) {
    CfIntVec_free(&candidates);
    return;
  }
  for (ci = 0; ci < candidates.len; ci++) {
    int v = candidates.data[ci];
    uint64_t* new_p;
    uint64_t* new_x;
    const uint64_t* row;
    if (bk->truncated || bk->oom) break;
    new_p = (uint64_t*)cfp_malloc((bk->words != 0 ? bk->words : 1) * sizeof(uint64_t));
    new_x = (uint64_t*)cfp_malloc((bk->words != 0 ? bk->words : 1) * sizeof(uint64_t));
    if (new_p == NULL || new_x == NULL) {
      free(new_p);
      free(new_x);
      bk->oom = true;
      break;
    }
    row = bk->adj + (size_t)v * bk->words;
    for (w = 0; w < bk->words; w++) {
      new_p[w] = p[w] & row[w];
      new_x[w] = x[w] & row[w];
    }
    if (!cf_lp_bk_charge(bk, 2 * (uint64_t)bk->words)) {
      free(new_p);
      free(new_x);
      break;
    }
    if (!CfIntVec_push(r, v)) {
      free(new_p);
      free(new_x);
      bk->oom = true;
      break;
    }
    cf_lp_bk_expand(bk, r, new_p, new_x);
    r->len--;
    p[v / 64] &= ~(1ULL << (v % 64));
    bk->work++;
    x[v / 64] |= 1ULL << (v % 64);
    free(new_p);
    free(new_x);
  }
  CfIntVec_free(&candidates);
}
static void cf_lp_bk_free(CfLpBk* bk) {
  size_t i;
  for (i = 0; i < bk->cliques_len; i++) CfIntVec_free(&bk->cliques[i]);
  free(bk->cliques);
  free(bk->adj);
  memset(bk, 0, sizeof(*bk));
}
/* Runs BK over `edges` (ea/eb endpoint indices). False only on OOM
 * (bk->oom then set; caller still calls bk_free). */
static bool cf_lp_bk_run(CfLpBk* bk, int n, const CfIntVec* ea,
                         const CfIntVec* eb) {
  uint64_t* p;
  uint64_t* x;
  CfIntVec r;
  size_t i, w;
  memset(bk, 0, sizeof(*bk));
  bk->n = n;
  bk->words = (size_t)((n + 63) / 64);
  bk->max_bk_cliques = CF_LP_MAX_BK_CLIQUES;
  bk->max_bk_work = CF_LP_MAX_BK_WORK;
  bk->max_clique_size = CF_LP_MAX_CLIQUE_SIZE;
  if (n > 0) {
    bk->adj = (uint64_t*)cfp_calloc((size_t)n * bk->words, sizeof(uint64_t));
    if (bk->adj == NULL) {
      bk->oom = true;
      return false;
    }
    for (i = 0; i < ea->len; i++) {
      int a = ea->data[i], b = eb->data[i];
      bk->adj[(size_t)a * bk->words + (size_t)(b / 64)] |= 1ULL << (b % 64);
      bk->adj[(size_t)b * bk->words + (size_t)(a / 64)] |= 1ULL << (a % 64);
    }
  }
  p = (uint64_t*)cfp_malloc((bk->words != 0 ? bk->words : 1) * sizeof(uint64_t));
  x = (uint64_t*)cfp_calloc(bk->words != 0 ? bk->words : 1, sizeof(uint64_t));
  if (p == NULL || x == NULL) {
    free(p);
    free(x);
    bk->oom = true;
    return false;
  }
  for (w = 0; w < bk->words; w++) p[w] = ~0ULL;
  if (bk->words > 0 && n % 64) p[bk->words - 1] = ((1ULL << (n % 64)) - 1);
  memset(&r, 0, sizeof(r));
  cf_lp_bk_expand(bk, &r, p, x);
  CfIntVec_free(&r);
  free(p);
  free(x);
  return !bk->oom;
}

/* ---- LP template extraction (extract_lp_template_rows) ---- */
typedef struct {
  bool ok;
  bool oom;
  char reason[64];
  CfCnfFormula alo;
  CfCnfFormula amo;
  size_t primary_groups;
  size_t primary_literals;
  size_t union_vars;
  bool bk_truncated;
} CfLpExtraction;

static void cf_lp_extraction_init(CfLpExtraction* e) {
  memset(e, 0, sizeof(*e));
  cf_cnf_formula_init(&e->alo);
  cf_cnf_formula_init(&e->amo);
}
static void cf_lp_extraction_free(CfLpExtraction* e) {
  cf_cnf_formula_free(&e->alo);
  cf_cnf_formula_free(&e->amo);
}
static bool cf_lp_extraction_abstain(CfLpExtraction* e, const char* reason) {
  e->ok = false;
  cf_lp_set_reason(e->reason, sizeof(e->reason), reason);
  cf_cnf_formula_free(&e->alo);
  cf_cnf_formula_free(&e->amo);
  return true; /* not OOM */
}
/* Dedupe adjacent equal groups in a sorted group list (frees drops). */
static void cf_lp_formula_dedupe(CfCnfFormula* f) {
  size_t i, w = 0;
  for (i = 0; i < f->len; i++) {
    if (w > 0 && cf_lp_cmp_group(&f->clauses[w - 1], &f->clauses[i]) == 0) {
      CfIntVec_free(&f->clauses[i]);
    } else {
      if (w != i) f->clauses[w] = f->clauses[i];
      ++w;
    }
  }
  f->len = w;
}
static bool cf_lp_extract(const CfCnfFormula* cnf, size_t max_vars,
                          size_t max_template_rows, CfLpExtraction* e) {
  CfCnfFormula fam_allpos, fam_mixed, fam_allneg, primary;
  CfIntVec distinct_lits;
  CfIntVec abs_lits;
  CfU64Vec binset;
  size_t i, j;
  size_t max_width = 0;
  bool oom = false;
  cf_cnf_formula_init(&fam_allpos);
  cf_cnf_formula_init(&fam_mixed);
  cf_cnf_formula_init(&fam_allneg);
  cf_cnf_formula_init(&primary);
  memset(&distinct_lits, 0, sizeof(distinct_lits));
  memset(&abs_lits, 0, sizeof(abs_lits));
  memset(&binset, 0, sizeof(binset));

  if (cnf->len == 0) {
    cf_cnf_formula_free(&fam_allpos);
    cf_cnf_formula_free(&fam_mixed);
    cf_cnf_formula_free(&fam_allneg);
    return cf_lp_extraction_abstain(e, "lp_empty_cnf");
  }
  for (i = 0; i < cnf->len; i++)
    if (cnf->clauses[i].len > max_width) max_width = cnf->clauses[i].len;
  if (max_width == 0) {
    cf_cnf_formula_free(&fam_allpos);
    cf_cnf_formula_free(&fam_mixed);
    cf_cnf_formula_free(&fam_allneg);
    return cf_lp_extraction_abstain(e, "lp_no_primary_family");
  }
  for (i = 0; i < cnf->len && !oom; i++) {
    const CfIntVec* clause = &cnf->clauses[i];
    bool pos = false, neg = false;
    CfCnfFormula* fam;
    if (clause->len != max_width) continue;
    for (j = 0; j < clause->len; j++) {
      if (clause->data[j] > 0)
        pos = true;
      else
        neg = true;
    }
    fam = (pos && !neg) ? &fam_allpos : (neg && !pos) ? &fam_allneg : &fam_mixed;
    if (!cf_cnf_formula_push(fam, clause->data, clause->len)) oom = true;
  }
  if (!oom) {
    const CfCnfFormula* src = fam_allpos.len > 0 ? &fam_allpos
                              : fam_mixed.len > 0 ? &fam_mixed
                                                   : &fam_allneg;
    oom = !cf_cnf_formula_clone(&primary, src);
  }
  cf_cnf_formula_free(&fam_allpos);
  cf_cnf_formula_free(&fam_mixed);
  cf_cnf_formula_free(&fam_allneg);
  if (oom) goto oom_out;
  /* sort groups by their sorted literals, sort each group, dedupe */
  for (i = 0; i < primary.len; i++) cf_lp_sort_i32(&primary.clauses[i]);
  if (primary.len > 1)
    qsort(primary.clauses, primary.len, sizeof(CfIntVec), cf_lp_cmp_group);
  cf_lp_formula_dedupe(&primary);
  e->primary_groups = primary.len;
  {
    size_t literal_count = 0;
    bool repeated = false;
    for (i = 0; i < primary.len && !repeated && !oom; i++) {
      CfIntVec group_abs;
      memset(&group_abs, 0, sizeof(group_abs));
      for (j = 0; j < primary.clauses[i].len; j++) {
        int32_t lit = primary.clauses[i].data[j];
        ++literal_count;
        if (lit == 0) repeated = true;
        if (!CfIntVec_push(&group_abs, cf_lp_abs_var(lit))) oom = true;
      }
      cf_lp_sort_i32(&group_abs);
      for (j = 1; j < group_abs.len; j++)
        if (group_abs.data[j] == group_abs.data[j - 1]) repeated = true;
      CfIntVec_free(&group_abs);
    }
    if (oom) goto oom_out;
    if (repeated) {
      cf_cnf_formula_free(&primary);
      return cf_lp_extraction_abstain(e, "lp_alo_repeated_variable");
    }
    e->primary_literals = literal_count;
    /* distinct literals and distinct vars over the primary family */
    for (i = 0; i < primary.len && !oom; i++) {
      for (j = 0; j < primary.clauses[i].len; j++) {
        int32_t lit = primary.clauses[i].data[j];
        if (!CfIntVec_push(&distinct_lits, lit) ||
            !CfIntVec_push(&abs_lits, cf_lp_abs_var(lit)))
          oom = true;
      }
    }
    if (oom) goto oom_out;
    cf_lp_sort_i32(&distinct_lits);
    cf_lp_dedupe_i32(&distinct_lits);
    cf_lp_sort_i32(&abs_lits);
    cf_lp_dedupe_i32(&abs_lits);
    e->union_vars = abs_lits.len;
  }
  if (e->primary_literals > CF_LP_MAX_PRIMARY_LITERALS) {
    cf_cnf_formula_free(&primary);
    CfIntVec_free(&distinct_lits);
    CfIntVec_free(&abs_lits);
    return cf_lp_extraction_abstain(e, "lp_cap_primary_literals");
  }
  if (e->union_vars > max_vars) {
    cf_cnf_formula_free(&primary);
    CfIntVec_free(&distinct_lits);
    CfIntVec_free(&abs_lits);
    return cf_lp_extraction_abstain(e, "cap_vars");
  }
  if (primary.len > max_template_rows) {
    cf_cnf_formula_free(&primary);
    CfIntVec_free(&distinct_lits);
    CfIntVec_free(&abs_lits);
    return cf_lp_extraction_abstain(e, "cap_rows");
  }
  if (distinct_lits.len == 0) {
    cf_cnf_formula_free(&primary);
    CfIntVec_free(&distinct_lits);
    CfIntVec_free(&abs_lits);
    return cf_lp_extraction_abstain(e, "lp_no_primary_family");
  }
  if (!cf_lp_build_binset(cnf, &binset)) goto oom_out;
  {
    CfIntVec ea, eb;
    CfLpBk bk;
    CfCnfFormula amo;
    memset(&ea, 0, sizeof(ea));
    memset(&eb, 0, sizeof(eb));
    memset(&bk, 0, sizeof(bk));
    cf_cnf_formula_init(&amo);
    for (i = 0; i < cnf->len && !oom; i++) {
      const CfIntVec* clause = &cnf->clauses[i];
      size_t ia, ib;
      if (clause->len != 2) continue;
      ia = cf_lp_lower_i32(distinct_lits.data, distinct_lits.len,
                           -clause->data[0]);
      ib = cf_lp_lower_i32(distinct_lits.data, distinct_lits.len,
                           -clause->data[1]);
      if (ia >= distinct_lits.len || ib >= distinct_lits.len) continue;
      if (distinct_lits.data[ia] != -clause->data[0] ||
          distinct_lits.data[ib] != -clause->data[1])
        continue;
      if (ia == ib) continue;
      if (!CfIntVec_push(&ea, (int32_t)ia) || !CfIntVec_push(&eb, (int32_t)ib))
        oom = true;
    }
    if (!oom && !cf_lp_bk_run(&bk, (int)distinct_lits.len, &ea, &eb)) oom = true;
    e->bk_truncated = bk.truncated;
    if (!oom && bk.truncated) {
      char bk_reason[32];
      cf_lp_set_reason(bk_reason, sizeof(bk_reason), bk.reason);
      cf_lp_bk_free(&bk);
      CfIntVec_free(&ea);
      CfIntVec_free(&eb);
      cf_cnf_formula_free(&amo);
      cf_cnf_formula_free(&primary);
      CfIntVec_free(&distinct_lits);
      CfIntVec_free(&abs_lits);
      CfU64Vec_free(&binset);
      return cf_lp_extraction_abstain(
          e, bk_reason[0] != '\0' ? bk_reason : "cap_bk");
    }
    if (!oom) {
      size_t ci;
      for (ci = 0; ci < bk.cliques_len && !oom; ci++) {
        CfIntVec* cliq = &bk.cliques[ci];
        CfIntVec lits;
        size_t t;
        if (cliq->len < 2) continue;
        memset(&lits, 0, sizeof(lits));
        for (t = 0; t < cliq->len; t++) {
          if (!CfIntVec_push(&lits, distinct_lits.data[cliq->data[t]])) {
            oom = true;
            break;
          }
        }
        if (!oom && cf_lp_missing_pairs(&lits, &binset) != 0) {
          CfIntVec_free(&lits);
          continue;
        }
        if (!oom) {
          cf_lp_sort_i32(&lits);
          if (!cf_cnf_formula_push(&amo, lits.data, lits.len)) oom = true;
        }
        CfIntVec_free(&lits);
      }
    }
    cf_lp_bk_free(&bk);
    CfIntVec_free(&ea);
    CfIntVec_free(&eb);
    if (oom) {
      cf_cnf_formula_free(&amo);
      goto oom_out;
    }
    if (amo.len > 1)
      qsort(amo.clauses, amo.len, sizeof(CfIntVec), cf_lp_cmp_group);
    cf_lp_formula_dedupe(&amo);
    if (primary.len + amo.len > max_template_rows) {
      cf_cnf_formula_free(&primary);
      cf_cnf_formula_free(&amo);
      CfIntVec_free(&distinct_lits);
      CfIntVec_free(&abs_lits);
      CfU64Vec_free(&binset);
      return cf_lp_extraction_abstain(e, "cap_rows");
    }
    e->alo = primary;
    memset(&primary, 0, sizeof(primary));
    e->amo = amo;
    memset(&amo, 0, sizeof(amo));
  }
  CfIntVec_free(&distinct_lits);
  CfIntVec_free(&abs_lits);
  CfU64Vec_free(&binset);
  e->ok = true;
  cf_lp_set_reason(e->reason, sizeof(e->reason), "ok");
  return true;

oom_out:
  cf_cnf_formula_free(&primary);
  CfIntVec_free(&distinct_lits);
  CfIntVec_free(&abs_lits);
  CfU64Vec_free(&binset);
  e->oom = true;
  return false;
}

/* ---- dense bounded two-phase simplex ---- */
typedef struct {
  CfIntVec cols;
  CfDoubleVec vals;
  bool ge;
  double rhs;
} CfLpRow;

static void cf_lp_row_free(CfLpRow* r) {
  CfIntVec_free(&r->cols);
  CfDoubleVec_free(&r->vals);
}
typedef struct {
  CfLpGuideLimits limits;
  uint64_t deadline_ns;
  int n, m, ncols, art_start;
  size_t stride, pivots;
  double* tab;
  int32_t* basis;
  unsigned char* basic;
  bool oom;
} CfLpSimplex;

static double* cf_lp_srow(CfLpSimplex* s, int i) {
  return s->tab + (size_t)i * s->stride;
}
static const double* cf_lp_srow_const(const CfLpSimplex* s, int i) {
  return s->tab + (size_t)i * s->stride;
}
static void cf_lp_simplex_free(CfLpSimplex* s) {
  free(s->tab);
  free(s->basis);
  free(s->basic);
  memset(s, 0, sizeof(*s));
}
static bool cf_lp_simplex_build(CfLpSimplex* s, CfLpRow* rows, int nrows,
                                int nvars, char* reason, size_t reason_cap) {
  int art_count = 0;
  int next_art;
  int i;
  size_t stride;
  for (i = 0; i < nrows; i++) {
    CfLpRow* row = &rows[i];
    size_t j;
    if (!isfinite(row->rhs)) {
      cf_lp_set_reason(reason, reason_cap, "numerical_nonfinite_rhs");
      return false;
    }
    if (row->rhs < 0.0) {
      row->rhs = -row->rhs;
      row->ge = !row->ge;
      for (j = 0; j < row->vals.len; j++) row->vals.data[j] = -row->vals.data[j];
    }
    if (row->ge) ++art_count;
  }
  s->n = nvars;
  s->m = nrows;
  s->art_start = nvars + nrows;
  s->ncols = s->art_start + art_count;
  stride = (size_t)s->ncols + 1;
  if (s->m > 0 && stride > s->limits.max_cells / (size_t)s->m) {
    cf_lp_set_reason(reason, reason_cap, "cap_tableau_cells");
    return false;
  }
  s->stride = stride;
  s->tab = (double*)cfp_calloc((size_t)s->m * stride, sizeof(double));
  s->basis = (int32_t*)cfp_malloc((size_t)(s->m > 0 ? s->m : 1) * sizeof(int32_t));
  s->basic = (unsigned char*)cfp_calloc(
      (size_t)(s->ncols > 0 ? s->ncols : 1), sizeof(unsigned char));
  if (s->tab == NULL || s->basis == NULL || s->basic == NULL) {
    s->oom = true;
    return false;
  }
  next_art = s->art_start;
  for (i = 0; i < s->m; i++) {
    CfLpRow* row = &rows[i];
    double* trow = cf_lp_srow(s, i);
    size_t j;
    int slack;
    for (j = 0; j < row->cols.len; j++) {
      int32_t col = row->cols.data[j];
      double a = row->vals.data[j];
      if (col < 0 || col >= s->n || !isfinite(a)) {
        cf_lp_set_reason(reason, reason_cap, "numerical_bad_coefficient");
        return false;
      }
      trow[col] += a;
    }
    slack = s->n + i;
    if (row->ge) {
      trow[slack] = -1.0;
      trow[next_art] = 1.0;
      s->basis[i] = next_art;
      ++next_art;
    } else {
      trow[slack] = 1.0;
      s->basis[i] = slack;
    }
    s->basic[s->basis[i]] = 1;
    trow[s->ncols] = row->rhs;
  }
  return true;
}
static void cf_lp_reduced_costs(const CfLpSimplex* s, const double* cost,
                                double* rc) {
  int i, j;
  memcpy(rc, cost, (size_t)s->ncols * sizeof(double));
  for (i = 0; i < s->m; i++) {
    double cb = cost[s->basis[i]];
    const double* trow;
    if (cb == 0.0) continue;
    trow = cf_lp_srow_const(s, i);
    for (j = 0; j < s->ncols; j++) rc[j] -= cb * trow[j];
  }
}
static bool cf_lp_do_pivot(CfLpSimplex* s, int leave, int enter, double* rc,
                           char* reason, size_t reason_cap) {
  double* prow = cf_lp_srow(s, leave);
  double piv = prow[enter];
  double rc_factor;
  int i, j;
  if (!isfinite(piv) || fabs(piv) <= cf_lp_k_pivot_eps) {
    cf_lp_set_reason(reason, reason_cap, "numerical_bad_pivot");
    return false;
  }
  if (piv != 1.0) {
    double inv = 1.0 / piv;
    for (j = 0; j <= s->ncols; j++) prow[j] *= inv;
  }
  for (j = 0; j <= s->ncols; j++) {
    if (!isfinite(prow[j])) {
      cf_lp_set_reason(reason, reason_cap, "numerical_nonfinite");
      return false;
    }
  }
  rc_factor = rc != NULL ? rc[enter] : 0.0;
  for (i = 0; i < s->m; i++) {
    double* trow;
    double f;
    if (i == leave) continue;
    trow = cf_lp_srow(s, i);
    f = trow[enter];
    if (f == 0.0) continue;
    for (j = 0; j <= s->ncols; j++) trow[j] -= f * prow[j];
    if (!isfinite(trow[s->ncols])) {
      cf_lp_set_reason(reason, reason_cap, "numerical_nonfinite");
      return false;
    }
  }
  if (rc_factor != 0.0) {
    for (j = 0; j < s->ncols; j++) rc[j] -= rc_factor * prow[j];
  }
  s->basic[s->basis[leave]] = 0;
  s->basis[leave] = enter;
  s->basic[enter] = 1;
  ++s->pivots;
  if (s->pivots > s->limits.max_pivots) {
    cf_lp_set_reason(reason, reason_cap, "cap_pivots");
    return false;
  }
  return true;
}
static bool cf_lp_pivot_loop(CfLpSimplex* s, double* rc, bool ban_artificial,
                             const char* phase, char* reason,
                             size_t reason_cap) {
  for (;;) {
    int enter = -1;
    int leave = -1;
    double best = INFINITY;
    int i, j;
    if (s->pivots % 32 == 0 && cf_now_ns() > s->deadline_ns) {
      cf_lp_set_reason(reason, reason_cap, "cap_time");
      return false;
    }
    for (j = 0; j < s->ncols; j++) {
      double v;
      if (s->basic[j]) continue;
      if (ban_artificial && j >= s->art_start) continue;
      v = rc[j];
      if (!isfinite(v)) {
        cf_lp_set_reason(reason, reason_cap, "numerical_nonfinite_rc");
        return false;
      }
      if (v < -cf_lp_k_eps) {
        enter = j;
        break;
      }
    }
    if (enter < 0) return true;
    for (i = 0; i < s->m; i++) {
      const double* trow = cf_lp_srow_const(s, i);
      double a = trow[enter];
      double rhs, ratio, tie;
      if (!(a > cf_lp_k_pivot_eps)) continue;
      rhs = trow[s->ncols];
      if (!isfinite(rhs)) {
        cf_lp_set_reason(reason, reason_cap, "numerical_nonfinite_rhs");
        return false;
      }
      if (rhs < -cf_lp_k_feas_tol) {
        cf_lp_set_reason(reason, reason_cap, "numerical_negative_basic");
        return false;
      }
      ratio = rhs / a;
      if (!isfinite(ratio)) {
        cf_lp_set_reason(reason, reason_cap, "numerical_nonfinite_ratio");
        return false;
      }
      tie = 1e-12 * (1.0 + best);
      if (leave < 0 || ratio < best - tie ||
          (fabs(ratio - best) <= tie && s->basis[i] < s->basis[leave])) {
        leave = i;
        best = ratio;
      }
    }
    if (leave < 0) {
      snprintf(reason, reason_cap, "%s_unbounded_numerical", phase);
      return false;
    }
    if (!cf_lp_do_pivot(s, leave, enter, rc, reason, reason_cap)) return false;
  }
}
static bool cf_lp_phase(CfLpSimplex* s, bool phase_one, char* reason,
                        size_t reason_cap) {
  double* cost;
  double* rc;
  int j;
  bool ok;
  size_t ncols = (size_t)(s->ncols > 0 ? s->ncols : 1);
  cost = (double*)cfp_calloc(ncols, sizeof(double));
  rc = (double*)cfp_malloc(ncols * sizeof(double));
  if (cost == NULL || rc == NULL) {
    free(cost);
    free(rc);
    s->oom = true;
    return false;
  }
  if (phase_one) {
    for (j = s->art_start; j < s->ncols; j++) cost[j] = 1.0;
  } else {
    for (j = 0; j < s->n; j++) cost[j] = 1.0;
  }
  cf_lp_reduced_costs(s, cost, rc);
  ok = cf_lp_pivot_loop(s, rc, !phase_one, phase_one ? "phase1" : "phase2",
                        reason, reason_cap);
  free(cost);
  free(rc);
  return ok;
}
static double cf_lp_objective1(const CfLpSimplex* s) {
  double sum = 0.0;
  int i;
  for (i = 0; i < s->m; i++)
    if (s->basis[i] >= s->art_start) sum += cf_lp_srow_const(s, i)[s->ncols];
  return sum;
}
static bool cf_lp_drive_out_artificials(CfLpSimplex* s, char* reason,
                                        size_t reason_cap) {
  int i, j;
  for (i = 0; i < s->m; i++) {
    int enter = -1;
    const double* trow;
    if (s->basis[i] < s->art_start) continue;
    trow = cf_lp_srow_const(s, i);
    for (j = 0; j < s->art_start; j++) {
      if (!s->basic[j] && fabs(trow[j]) > cf_lp_k_eps) {
        enter = j;
        break;
      }
    }
    if (enter >= 0 && !cf_lp_do_pivot(s, i, enter, NULL, reason, reason_cap))
      return false;
  }
  return true;
}
static double cf_lp_structural_value(const CfLpSimplex* s, int col) {
  int i;
  if (!s->basic[col]) return 0.0;
  for (i = 0; i < s->m; i++)
    if (s->basis[i] == col) return cf_lp_srow_const(s, i)[s->ncols];
  return 0.0;
}

/* ---- cf_compute_lp_guidance ---- */
CfLpGuideLimits cf_lp_guide_limits_default(void) {
  CfLpGuideLimits limits;
  limits.max_vars = 2000;
  limits.max_template_rows = 2000;
  limits.max_cells = 4000000;
  limits.max_pivots = 100000;
  limits.max_seconds = 20.0;
  return limits;
}
void cf_lp_guide_result_init(CfLpGuideResult* r) {
  if (r != NULL) memset(r, 0, sizeof(*r));
}
void cf_lp_guide_result_free(CfLpGuideResult* r) {
  if (r == NULL) return;
  CfIntVec_free(&r->lp_vars);
  CfDoubleVec_free(&r->values);
  CfI8Vec_free(&r->phases);
  memset(r, 0, sizeof(*r));
}
bool cf_lp_guide_env_enabled(const char* value) {
  return value != NULL && strcmp(value, "1") == 0;
}
static int32_t cf_lp_col_of(const CfIntVec* vars, int32_t var) {
  size_t idx = cf_lp_lower_i32(vars->data, vars->len, var);
  return (int32_t)idx;
}
bool cf_compute_lp_guidance(const CfCnfFormula* cnf,
                            const CfLpGuideLimits* limits_in,
                            CfLpGuideResult* out) {
  CfLpGuideLimits limits;
  CfLpExtraction ext;
  CfIntVec vars;
  CfLpRow* rows = NULL;
  size_t nrows = 0, rows_cap = 0;
  CfLpSimplex simplex;
  CfDoubleVec x;
  CfI8Vec phases;
  uint64_t started_ns;
  char reason[256];
  bool result_ok = true;
  bool finished = false;
  size_t i, j;

  if (out == NULL) return false;
  if (limits_in != NULL)
    limits = *limits_in;
  else
    limits = cf_lp_guide_limits_default();
  started_ns = cf_now_ns();
  out->attempted = true;
  cf_lp_set_reason(out->status, sizeof(out->status), "abstain");
  reason[0] = '\0';
  cf_lp_extraction_init(&ext);
  memset(&vars, 0, sizeof(vars));
  memset(&simplex, 0, sizeof(simplex));
  memset(&x, 0, sizeof(x));
  memset(&phases, 0, sizeof(phases));

  if (cnf == NULL) {
    cf_lp_set_reason(reason, sizeof(reason), "lp_empty_cnf");
    goto finish_abstain;
  }
  if (!cf_lp_extract(cnf, limits.max_vars, limits.max_template_rows, &ext)) {
    result_ok = false;
    goto done;
  }
  out->vars = ext.union_vars;
  out->alo_rows = ext.primary_groups;
  out->amo_rows = ext.amo.len;
  if (!ext.ok) {
    cf_lp_set_reason(reason, sizeof(reason), ext.reason);
    goto finish_abstain;
  }
  out->alo_rows = ext.alo.len;
  /* vars = sorted union of ALO+AMO variables */
  for (i = 0; i < ext.alo.len; i++)
    for (j = 0; j < ext.alo.clauses[i].len; j++)
      if (!CfIntVec_push(&vars, cf_lp_abs_var(ext.alo.clauses[i].data[j]))) {
        result_ok = false;
        goto done;
      }
  for (i = 0; i < ext.amo.len; i++)
    for (j = 0; j < ext.amo.clauses[i].len; j++)
      if (!CfIntVec_push(&vars, cf_lp_abs_var(ext.amo.clauses[i].data[j]))) {
        result_ok = false;
        goto done;
      }
  cf_lp_sort_i32(&vars);
  cf_lp_dedupe_i32(&vars);
  out->vars = vars.len;
  if (vars.len == 0 || vars.len > limits.max_vars) {
    cf_lp_set_reason(reason, sizeof(reason), "cap_vars");
    goto finish_abstain;
  }
  if ((size_t)vars.data[vars.len - 1] > 4000000) {
    cf_lp_set_reason(reason, sizeof(reason), "cap_var_id_dense");
    goto finish_abstain;
  }
  /* rows: ALO (ge), AMO (le), then per-variable upper bounds */
  {
    const CfCnfFormula* groups[2];
    bool senses[2];
    int g;
    groups[0] = &ext.alo;
    senses[0] = true;
    groups[1] = &ext.amo;
    senses[1] = false;
    for (g = 0; g < 2 && result_ok; g++) {
      for (i = 0; i < groups[g]->len; i++) {
        CfLpRow row;
        int64_t neg = 0;
        memset(&row, 0, sizeof(row));
        row.ge = senses[g];
        for (j = 0; j < groups[g]->clauses[i].len; j++) {
          int32_t lit = groups[g]->clauses[i].data[j];
          if (!CfIntVec_push(&row.cols, cf_lp_col_of(&vars, cf_lp_abs_var(lit))) ||
              !CfDoubleVec_push(&row.vals, lit > 0 ? 1.0 : -1.0)) {
            result_ok = false;
            break;
          }
          if (lit < 0) ++neg;
        }
        if (!result_ok) {
          cf_lp_row_free(&row);
          break;
        }
        row.rhs = (double)(1 - neg);
        if (nrows == rows_cap) {
          size_t grown = rows_cap != 0 ? rows_cap * 2 : 32;
          CfLpRow* next = (CfLpRow*)cfp_realloc(rows, grown * sizeof(CfLpRow));
          if (next == NULL) {
            cf_lp_row_free(&row);
            result_ok = false;
            break;
          }
          rows = next;
          rows_cap = grown;
        }
        rows[nrows++] = row;
      }
    }
    if (!result_ok) goto done;
  }
  out->template_rows = nrows;
  for (j = 0; j < vars.len; j++) {
    CfLpRow row;
    memset(&row, 0, sizeof(row));
    row.ge = false;
    row.rhs = 1.0;
    if (!CfIntVec_push(&row.cols, (int32_t)j) ||
        !CfDoubleVec_push(&row.vals, 1.0)) {
      cf_lp_row_free(&row);
      result_ok = false;
      goto done;
    }
    if (nrows == rows_cap) {
      size_t grown = rows_cap != 0 ? rows_cap * 2 : 32;
      CfLpRow* next = (CfLpRow*)cfp_realloc(rows, grown * sizeof(CfLpRow));
      if (next == NULL) {
        cf_lp_row_free(&row);
        result_ok = false;
        goto done;
      }
      rows = next;
      rows_cap = grown;
    }
    rows[nrows++] = row;
  }
  out->total_rows = nrows;
  /* simplex build + phases */
  simplex.limits = limits;
  if (limits.max_seconds < 0.0)
    simplex.deadline_ns = started_ns > 0 ? started_ns - 1 : 0;
  else if (isfinite(limits.max_seconds)) {
    double add = limits.max_seconds * 1000000000.0;
    simplex.deadline_ns =
        add >= 9.0e18 ? UINT64_MAX : started_ns + (uint64_t)add;
  } else {
    simplex.deadline_ns = UINT64_MAX;
  }
  if (!cf_lp_simplex_build(&simplex, rows, (int)nrows, (int)vars.len, reason,
                           sizeof(reason))) {
    if (simplex.oom) {
      result_ok = false;
      goto done;
    }
    goto finish_abstain;
  }
  if (!cf_lp_phase(&simplex, true, reason, sizeof(reason))) {
    out->pivots = simplex.pivots;
    if (simplex.oom) {
      result_ok = false;
      goto done;
    }
    goto finish_abstain;
  }
  out->pivots = simplex.pivots;
  {
    double obj1 = cf_lp_objective1(&simplex);
    if (!isfinite(obj1)) {
      cf_lp_set_reason(reason, sizeof(reason), "numerical_nonfinite_objective");
      goto finish_abstain;
    }
    if (obj1 > cf_lp_k_feas_tol) {
      char buf[300];
      cf_lp_set_reason(out->status, sizeof(out->status), "infeasible_float");
      snprintf(buf, sizeof(buf), "lp_infeasible_float_obj=%.10g", obj1);
      cf_lp_set_reason(reason, sizeof(reason), buf);
      goto finish_abstain;
    }
    if (obj1 < -cf_lp_k_feas_tol) {
      cf_lp_set_reason(reason, sizeof(reason), "numerical_negative_objective");
      goto finish_abstain;
    }
  }
  if (!cf_lp_drive_out_artificials(&simplex, reason, sizeof(reason))) {
    out->pivots = simplex.pivots;
    goto finish_abstain;
  }
  if (!cf_lp_phase(&simplex, false, reason, sizeof(reason))) {
    out->pivots = simplex.pivots;
    if (simplex.oom) {
      result_ok = false;
      goto done;
    }
    goto finish_abstain;
  }
  out->pivots = simplex.pivots;
  if (!cf_doublevec_resize(&x, vars.len)) {
    result_ok = false;
    goto done;
  }
  for (j = 0; j < vars.len; j++) {
    double v = cf_lp_structural_value(&simplex, (int)j);
    if (!isfinite(v) || v < -cf_lp_k_feas_tol || v > 1.0 + cf_lp_k_feas_tol) {
      cf_lp_set_reason(reason, sizeof(reason), "numerical_bounds");
      goto finish_abstain;
    }
    x.data[j] = v < 0.0 ? 0.0 : v > 1.0 ? 1.0 : v;
  }
  /* verify template rows against clamped x */
  {
    const CfCnfFormula* groups[2];
    bool is_alo[2];
    int g;
    groups[0] = &ext.alo;
    is_alo[0] = true;
    groups[1] = &ext.amo;
    is_alo[1] = false;
    for (g = 0; g < 2; g++) {
      for (i = 0; i < groups[g]->len; i++) {
        double sum = 0.0;
        for (j = 0; j < groups[g]->clauses[i].len; j++) {
          int32_t lit = groups[g]->clauses[i].data[j];
          double xv = x.data[cf_lp_col_of(&vars, cf_lp_abs_var(lit))];
          sum += lit > 0 ? xv : 1.0 - xv;
        }
        if (is_alo[g] && sum < 1.0 - cf_lp_k_verify_tol) {
          cf_lp_set_reason(reason, sizeof(reason), "verify_failed_alo");
          goto finish_abstain;
        }
        if (!is_alo[g] && sum > 1.0 + cf_lp_k_verify_tol) {
          cf_lp_set_reason(reason, sizeof(reason), "verify_failed_amo");
          goto finish_abstain;
        }
      }
    }
  }
  if (!cf_i8vec_resize_fill(&phases, (size_t)vars.data[vars.len - 1], 0)) {
    result_ok = false;
    goto done;
  }
  for (j = 0; j < vars.len; j++) {
    if (x.data[j] > 1e-7 && x.data[j] < 1.0 - 1e-7) ++out->fractional_count;
    phases.data[(size_t)vars.data[j] - 1] =
        x.data[j] >= 0.5 ? (int8_t)1 : (int8_t)-1;
  }
  out->lp_vars = vars;
  memset(&vars, 0, sizeof(vars));
  out->values = x;
  memset(&x, 0, sizeof(x));
  out->phases = phases;
  memset(&phases, 0, sizeof(phases));
  out->phases_applied = out->lp_vars.len;
  out->feasible = true;
  out->engaged = true;
  cf_lp_set_reason(out->status, sizeof(out->status), "feasible");
  cf_lp_set_reason(reason, sizeof(reason), "ok");
  finished = true;
  goto finish_abstain;

finish_abstain:
  cf_lp_set_reason(out->reason, sizeof(out->reason), reason);
  out->seconds = (double)(cf_now_ns() - started_ns) / 1000000000.0;
  finished = true;
  (void)finished;
done:
  cf_lp_extraction_free(&ext);
  CfIntVec_free(&vars);
  for (i = 0; i < nrows; i++) cf_lp_row_free(&rows[i]);
  free(rows);
  cf_lp_simplex_free(&simplex);
  CfDoubleVec_free(&x);
  CfI8Vec_free(&phases);
  return result_ok;
}

/* ---- --diagnose router fingerprint ---- */
typedef struct {
  int32_t v[3];
  uint8_t mask;
  uint8_t k;
} CfDiagCensusEntry;
typedef struct {
  int32_t v[3];
  uint8_t k;
  int32_t rhs;
} CfDiagEquation;
typedef struct {
  CfU64Vec* keys;
  uint64_t emissions;
  bool capped;
  bool oom;
} CfDiagPairCtx;
static void cf_diag_add_pair(CfDiagPairCtx* ctx, uint32_t a, uint32_t b) {
  uint64_t key;
  if (a == b || ctx->capped) return;
  if (++ctx->emissions > 4000000ULL) {
    ctx->capped = true;
    return;
  }
  key = ((uint64_t)a << 32) | (uint64_t)b;
  if (!CfU64Vec_push(ctx->keys, key)) ctx->oom = true;
}
static int cf_diag_cmp_census(const void* pa, const void* pb) {
  const CfDiagCensusEntry* a = (const CfDiagCensusEntry*)pa;
  const CfDiagCensusEntry* b = (const CfDiagCensusEntry*)pb;
  int t;
  if (a->k != b->k) return a->k < b->k ? -1 : 1;
  for (t = 0; t < a->k; t++) {
    if (a->v[t] != b->v[t]) return a->v[t] < b->v[t] ? -1 : 1;
  }
  if (a->mask != b->mask) return a->mask < b->mask ? -1 : 1;
  return 0;
}
static bool cf_diag_symdiff(const CfIntVec* a, const CfIntVec* b,
                            CfIntVec* out) {
  size_t i = 0, j = 0;
  while (i < a->len && j < b->len) {
    if (a->data[i] < b->data[j]) {
      if (!CfIntVec_push(out, a->data[i++])) return false;
    } else if (b->data[j] < a->data[i]) {
      if (!CfIntVec_push(out, b->data[j++])) return false;
    } else {
      ++i;
      ++j;
    }
  }
  while (i < a->len)
    if (!CfIntVec_push(out, a->data[i++])) return false;
  while (j < b->len)
    if (!CfIntVec_push(out, b->data[j++])) return false;
  return true;
}

bool cf_diag_compute_fingerprint(const CfCnfFormula* cnf,
                                 int32_t declared_variables,
                                 CfDiagFingerprint* out) {
  CfI64Vec all_abs;
  CfU64Vec lens;
  CfU64Vec pair_keys;
  CfDiagPairCtx pair_ctx;
  CfDiagCensusEntry* census = NULL;
  size_t census_len = 0, census_cap = 0;
  CfDiagEquation* equations = NULL;
  size_t equations_len = 0, equations_cap = 0;
  CfIntVec distinct;
  uint64_t binary_count = 0;
  bool oom = false;
  size_t i, j;

  if (cnf == NULL || out == NULL) return false;
  memset(out, 0, sizeof(*out));
  memset(&all_abs, 0, sizeof(all_abs));
  memset(&lens, 0, sizeof(lens));
  memset(&pair_keys, 0, sizeof(pair_keys));
  memset(&distinct, 0, sizeof(distinct));
  pair_ctx.keys = &pair_keys;
  pair_ctx.emissions = 0;
  pair_ctx.capped = false;
  pair_ctx.oom = false;

  out->vars = (uint64_t)declared_variables;
  out->clauses = (uint64_t)cnf->len;

  for (i = 0; i < cnf->len && !oom; i++) {
    const CfIntVec* clause = &cnf->clauses[i];
    size_t len = clause->len;
    out->lits += (uint64_t)len;
    if (!CfU64Vec_push(&lens, (uint64_t)len)) {
      oom = true;
      break;
    }
    if (len == 2) ++binary_count;
    for (j = 0; j < len; j++) {
      int32_t lit = clause->data[j];
      int64_t av = lit < 0 ? -(int64_t)lit : (int64_t)lit;
      if (!CfI64Vec_push(&all_abs, av)) {
        oom = true;
        break;
      }
    }
    if (oom) break;
    /* pair co-occurrence */
    if (len >= 2 && !pair_ctx.capped) {
      if (len == 2) {
        uint32_t a = (uint32_t)(clause->data[0] < 0
                                     ? -(int64_t)clause->data[0]
                                     : (int64_t)clause->data[0]);
        uint32_t b = (uint32_t)(clause->data[1] < 0
                                     ? -(int64_t)clause->data[1]
                                     : (int64_t)clause->data[1]);
        if (a > b) {
          uint32_t t = a;
          a = b;
          b = t;
        }
        cf_diag_add_pair(&pair_ctx, a, b);
      } else if (len == 3) {
        uint32_t a[3];
        int p, q;
        for (p = 0; p < 3; p++) {
          int64_t lit = clause->data[p];
          a[p] = (uint32_t)(lit < 0 ? -lit : lit);
        }
        for (p = 0; p < 2; p++) {
          for (q = p + 1; q < 3; q++) {
            uint32_t x = a[p], y = a[q];
            if (x > y) {
              uint32_t t = x;
              x = y;
              y = t;
            }
            cf_diag_add_pair(&pair_ctx, x, y);
          }
        }
      } else {
        distinct.len = 0;
        for (j = 0; j < len; j++) {
          int32_t lit = clause->data[j];
          int64_t av = lit < 0 ? -(int64_t)lit : (int64_t)lit;
          if (!CfIntVec_push(&distinct, (int32_t)av)) {
            pair_ctx.oom = true;
            break;
          }
        }
        if (pair_ctx.oom) {
          oom = true;
          break;
        }
        cf_lp_sort_i32(&distinct);
        cf_lp_dedupe_i32(&distinct);
        if (len <= 12) {
          size_t a, b;
          for (a = 0; a + 1 < distinct.len && !pair_ctx.capped; a++)
            for (b = a + 1; b < distinct.len && !pair_ctx.capped; b++)
              cf_diag_add_pair(&pair_ctx, (uint32_t)distinct.data[a],
                               (uint32_t)distinct.data[b]);
        } else {
          size_t a;
          for (a = 0; a + 1 < distinct.len && !pair_ctx.capped; a++)
            cf_diag_add_pair(&pair_ctx, (uint32_t)distinct.data[a],
                             (uint32_t)distinct.data[a + 1]);
        }
      }
      if (pair_ctx.oom) {
        oom = true;
        break;
      }
    }
    /* XOR census (length 2/3, distinct variables only) */
    if (len == 2 || len == 3) {
      int32_t vars3[3] = {0, 0, 0};
      int positive3[3] = {0, 0, 0};
      bool duplicate = false;
      CfDiagCensusEntry entry;
      int p, q;
      for (p = 0; p < (int)len; p++) {
        int32_t lit = clause->data[p];
        vars3[p] = cf_lp_abs_var(lit);
        positive3[p] = lit > 0 ? 1 : 0;
        for (q = 0; q < p; q++)
          if (vars3[q] == vars3[p]) duplicate = true;
      }
      if (!duplicate) {
        /* insertion sort by var (len <= 3) */
        for (p = 1; p < (int)len; p++) {
          int32_t tv = vars3[p];
          int tp = positive3[p];
          q = p - 1;
          while (q >= 0 && vars3[q] > tv) {
            vars3[q + 1] = vars3[q];
            positive3[q + 1] = positive3[q];
            --q;
          }
          vars3[q + 1] = tv;
          positive3[q + 1] = tp;
        }
        memset(&entry, 0, sizeof(entry));
        entry.k = (uint8_t)len;
        entry.mask = 0;
        for (p = 0; p < (int)len; p++) {
          entry.v[p] = vars3[p];
          if (positive3[p]) entry.mask = (uint8_t)(entry.mask | (1u << p));
        }
        if (census_len == census_cap) {
          size_t grown = census_cap != 0 ? census_cap * 2 : 64;
          CfDiagCensusEntry* next =
              (CfDiagCensusEntry*)cfp_realloc(census, grown * sizeof(entry));
          if (next == NULL) {
            oom = true;
            break;
          }
          census = next;
          census_cap = grown;
        }
        census[census_len++] = entry;
      }
    }
  }
  if (oom) goto fp_done;
  out->paircapped = pair_ctx.capped;
  out->fracbin = cnf->len != 0 ? (double)binary_count / (double)cnf->len : 0.0;
  out->avglen = cnf->len != 0 ? (double)out->lits / (double)cnf->len : 0.0;
  out->is_small = declared_variables <= 250000 && out->lits <= 250000;
  /* dominant length (ties -> smallest length) */
  cf_lp_sort_u64(&lens);
  {
    uint64_t dom_count = 0;
    size_t runs = 0;
    (void)runs;
    i = 0;
    while (i < lens.len) {
      size_t run_start = i;
      uint64_t count;
      while (i < lens.len && lens.data[i] == lens.data[run_start]) ++i;
      count = (uint64_t)(i - run_start);
      if (count > dom_count) {
        dom_count = count;
        out->dom_len = lens.data[run_start];
      }
    }
    out->dom_frac =
        cnf->len != 0 ? (double)dom_count / (double)cnf->len : 0.0;
  }
  /* occurrence max/median over occurring variables */
  if (all_abs.len > 1)
    qsort(all_abs.data, all_abs.len, sizeof(int64_t), cf_lp_cmp_i64);
  if (all_abs.len > 0) {
    CfU64Vec occ_values;
    memset(&occ_values, 0, sizeof(occ_values));
    i = 0;
    while (i < all_abs.len) {
      size_t run_start = i;
      uint64_t count;
      while (i < all_abs.len && all_abs.data[i] == all_abs.data[run_start]) ++i;
      count = (uint64_t)(i - run_start);
      if (count > out->occmax) out->occmax = count;
      if (!CfU64Vec_push(&occ_values, count)) {
        CfU64Vec_free(&occ_values);
        oom = true;
        goto fp_done;
      }
    }
    cf_lp_sort_u64(&occ_values);
    {
      size_t n = occ_values.len;
      out->occmed = n % 2 != 0
                        ? occ_values.data[n / 2]
                        : (occ_values.data[n / 2 - 1] + occ_values.data[n / 2]) / 2;
    }
    CfU64Vec_free(&occ_values);
  }
  /* pair max */
  cf_lp_sort_u64(&pair_keys);
  {
    i = 0;
    while (i < pair_keys.len) {
      size_t run_start = i;
      uint64_t count;
      while (i < pair_keys.len && pair_keys.data[i] == pair_keys.data[run_start])
        ++i;
      count = (uint64_t)(i - run_start);
      if (count > out->pairmax) out->pairmax = count;
    }
  }
  /* census groups -> XOR equations */
  if (census_len > 1)
    qsort(census, census_len, sizeof(CfDiagCensusEntry), cf_diag_cmp_census);
  {
    size_t w = 0;
    i = 0;
    while (i < census_len) {
      if (w == 0 || cf_diag_cmp_census(&census[w - 1], &census[i]) != 0)
        census[w++] = census[i];
      ++i;
    }
    census_len = w;
  }
  i = 0;
  while (i < census_len) {
    size_t jscan = i + 1;
    const CfDiagCensusEntry* group = &census[i];
    size_t need;
    while (jscan < census_len) {
      const CfDiagCensusEntry* b = &census[jscan];
      bool same = b->k == group->k;
      int t;
      for (t = 0; same && t < group->k; t++) same = b->v[t] == group->v[t];
      if (!same) break;
      ++jscan;
    }
    need = (size_t)1 << (group->k - 1);
    if (jscan - i == need) {
      int parity = -1;
      bool constant = true;
      size_t t;
      for (t = i; t < jscan; t++) {
        int p = 0;
        int bit;
        for (bit = 0; bit < group->k; bit++)
          p ^= 1 - ((census[t].mask >> bit) & 1);
        if (parity < 0)
          parity = p;
        else if (p != parity)
          constant = false;
      }
      if (constant) {
        CfDiagEquation eq;
        int et;
        memset(&eq, 0, sizeof(eq));
        eq.k = group->k;
        eq.rhs = 1 ^ parity;
        for (et = 0; et < group->k; et++) eq.v[et] = group->v[et];
        if (equations_len == equations_cap) {
          size_t grown = equations_cap != 0 ? equations_cap * 2 : 64;
          CfDiagEquation* next =
              (CfDiagEquation*)cfp_realloc(equations, grown * sizeof(eq));
          if (next == NULL) {
            oom = true;
            break;
          }
          equations = next;
          equations_cap = grown;
        }
        equations[equations_len++] = eq;
        if (group->k == 2)
          ++out->xor2;
        else
          ++out->xor3;
      }
    }
    i = jscan;
  }
  if (oom) goto fp_done;
  /* sparse GF(2) elimination over census equations; diagnose calls
   * with no deadline/cancel, so the poll never expires (the 50M
   * work cap is the only bail, exactly as upstream with
   * time_point::max/nullptr). */
  if (equations_len > 0 && equations_len <= 30000) {
    CfIntVec all_vars;
    size_t nvars;
    memset(&all_vars, 0, sizeof(all_vars));
    for (i = 0; i < equations_len && !oom; i++) {
      int t;
      for (t = 0; t < equations[i].k; t++)
        if (!CfIntVec_push(&all_vars, equations[i].v[t])) oom = true;
    }
    if (!oom) {
      cf_lp_sort_i32(&all_vars);
      cf_lp_dedupe_i32(&all_vars);
    }
    nvars = all_vars.len;
    if (!oom && nvars <= 30000 && nvars > 0) {
      CfIntVec* pivot_rows =
          (CfIntVec*)cfp_calloc(nvars, sizeof(CfIntVec));
      int32_t* pivot_rhs = (int32_t*)cfp_calloc(nvars, sizeof(int32_t));
      unsigned char* has_pivot =
          (unsigned char*)cfp_calloc(nvars, sizeof(unsigned char));
      uint64_t gf2_work = 0, gf2_since_poll = 0;
      bool gf2_capped = false;
      if (pivot_rows == NULL || pivot_rhs == NULL || has_pivot == NULL) {
        oom = true;
      }
      for (i = 0; i < equations_len && !oom && !gf2_capped; i++) {
        CfIntVec cur;
        int32_t rhs = equations[i].rhs;
        bool stored = false;
        int t;
        memset(&cur, 0, sizeof(cur));
        for (t = 0; t < equations[i].k; t++) {
          size_t idx = cf_lp_lower_i32(all_vars.data, all_vars.len,
                                       equations[i].v[t]);
          if (!CfIntVec_push(&cur, (int32_t)idx)) {
            oom = true;
            break;
          }
        }
        if (oom) {
          CfIntVec_free(&cur);
          break;
        }
        while (cur.len > 0) {
          int32_t pivot_var = cur.data[cur.len - 1];
          if (!has_pivot[pivot_var]) {
            pivot_rows[pivot_var] = cur;
            pivot_rhs[pivot_var] = rhs;
            has_pivot[pivot_var] = 1;
            stored = true;
            memset(&cur, 0, sizeof(cur));
            break;
          }
          {
            uint64_t step = (uint64_t)(cur.len + pivot_rows[pivot_var].len);
            bool over;
            CfIntVec next;
            memset(&next, 0, sizeof(next));
            gf2_work += step;
            gf2_since_poll += step;
            over = gf2_work > 50000000ULL;
            if (!over && gf2_since_poll >= 8192) gf2_since_poll = 0;
            if (over) {
              gf2_capped = true;
              break;
            }
            if (!cf_diag_symdiff(&cur, &pivot_rows[pivot_var], &next)) {
              CfIntVec_free(&next);
              oom = true;
              break;
            }
            CfIntVec_free(&cur);
            cur = next;
            rhs ^= pivot_rhs[pivot_var];
          }
        }
        if (gf2_capped) {
          if (!stored) CfIntVec_free(&cur);
          break;
        }
        if (oom) {
          if (!stored) CfIntVec_free(&cur);
          break;
        }
        if (!stored) {
          bool empty_original = cur.len == 0;
          CfIntVec_free(&cur);
          if (empty_original && rhs != 0) {
            out->gf2_inconsistent = true;
            break;
          }
        }
      }
      if (pivot_rows != NULL) {
        size_t t;
        for (t = 0; t < nvars; t++)
          if (has_pivot != NULL && has_pivot[t]) CfIntVec_free(&pivot_rows[t]);
      }
      free(pivot_rows);
      free(pivot_rhs);
      free(has_pivot);
      out->gf2_capped = gf2_capped;
    }
    CfIntVec_free(&all_vars);
  }

fp_done:
  CfI64Vec_free(&all_abs);
  CfU64Vec_free(&lens);
  CfU64Vec_free(&pair_keys);
  CfIntVec_free(&distinct);
  free(census);
  free(equations);
  return !oom;
}

CfDiagTier cf_diag_eval_tier(const CfDiagFingerprint* f,
                             bool prim_inconsistent, bool proof_requested) {
  CfDiagTier tier;
  uint64_t med;
  if (proof_requested) {
    tier.rule = "R-PLAIN";
    tier.tier = "ABSTAIN";
    tier.reason = "proof_request";
    return tier;
  }
  if (prim_inconsistent) {
    tier.rule = "R-XOR-REFUTE";
    tier.tier = "COMMIT";
    tier.reason = "gf2_inconsistent_census";
    return tier;
  }
  if (f->clauses >= 2000000 ||
      (f->avglen >= 2.9 && f->fracbin >= 0.98 && f->occmed >= 500)) {
    tier.rule = "R-EASY-DECLINE";
    tier.tier = "SLICE";
    tier.reason = "easy_class";
    return tier;
  }
  if (f->clauses != 0 && 4.0 * (double)f->xor3 / (double)f->clauses >= 0.20 &&
      f->lits > 250000) {
    tier.rule = "R-XOR-DENSE";
    tier.tier = "LOG";
    tier.reason = "xor3_dense_logonly";
    return tier;
  }
  med = f->occmed < 1 ? 1 : f->occmed;
  if (f->dom_frac >= 0.90 && f->dom_len >= 4 && f->dom_len <= 8 &&
      f->occmed >= 100 && (double)f->occmax <= 1.05 * (double)med &&
      f->fracbin < 0.05) {
    tier.rule = "R-FEATURE";
    tier.tier = "SLICE";
    tier.reason = "dominant_len_proxy";
    return tier;
  }
  if (f->is_small && f->fracbin >= 0.90 &&
      (double)f->occmax <= 1.5 * (double)med && f->vars <= 2000) {
    tier.rule = "R-SYM";
    tier.tier = "SLICE";
    tier.reason = "php_amo_shape";
    return tier;
  }
  if (f->fracbin >= 0.90 && f->vars >= 1000) {
    tier.rule = "R-BINFACT";
    tier.tier = "SLICE";
    tier.reason = "binary_dense_proxy";
    return tier;
  }
  if (!f->paircapped && f->pairmax >= 1000 && f->avglen >= 10) {
    tier.rule = "R-PAIRHUB";
    tier.tier = "LOG";
    tier.reason = "pair_hub_logonly";
    return tier;
  }
  tier.rule = "R-PLAIN";
  tier.tier = "ABSTAIN";
  tier.reason = "no_rule";
  return tier;
}

/* ---- --diagnose AMO greedy clique-cover scout ---- */
typedef struct {
  int32_t a, b;
} CfDiagEdge;
typedef struct {
  int32_t src, dst;
} CfDiagDEdge;
static int cf_diag_cmp_dedge(const void* pa, const void* pb) {
  const CfDiagDEdge* a = (const CfDiagDEdge*)pa;
  const CfDiagDEdge* b = (const CfDiagDEdge*)pb;
  if (a->src != b->src) return a->src < b->src ? -1 : 1;
  if (a->dst != b->dst) return a->dst < b->dst ? -1 : 1;
  return 0;
}
/* open-addressing literal set for the distinct-literal cap */
typedef struct {
  int32_t* keys;
  unsigned char* used;
  size_t cap, len;
  bool oom;
} CfDiagLitSet;
static bool cf_diag_litset_grow(CfDiagLitSet* s) {
  size_t grown = s->cap != 0 ? s->cap * 2 : 1024;
  int32_t* nkeys = (int32_t*)cfp_calloc(grown, sizeof(int32_t));
  unsigned char* nused = (unsigned char*)cfp_calloc(grown, sizeof(unsigned char));
  size_t i;
  if (nkeys == NULL || nused == NULL) {
    free(nkeys);
    free(nused);
    return false;
  }
  for (i = 0; i < s->cap; i++) {
    size_t h;
    if (!s->used[i]) continue;
    h = (size_t)((uint32_t)s->keys[i] * 2654435761u) & (grown - 1);
    while (nused[h]) h = (h + 1) & (grown - 1);
    nused[h] = 1;
    nkeys[h] = s->keys[i];
  }
  free(s->keys);
  free(s->used);
  s->keys = nkeys;
  s->used = nused;
  s->cap = grown;
  return true;
}
static bool cf_diag_litset_insert(CfDiagLitSet* s, int32_t key) {
  size_t h;
  if ((s->len + 1) * 10 > s->cap * 7) {
    if (!cf_diag_litset_grow(s)) return false;
  }
  h = (size_t)((uint32_t)key * 2654435761u) & (s->cap - 1);
  while (s->used[h]) {
    if (s->keys[h] == key) return true;
    h = (h + 1) & (s->cap - 1);
  }
  s->used[h] = 1;
  s->keys[h] = key;
  ++s->len;
  return true;
}

bool cf_diag_amo_scout(const CfCnfFormula* cnf, CfDiagAmoScout* out) {
  CfDiagEdge* edges = NULL;
  size_t edges_len = 0, edges_cap = 0;
  CfDiagLitSet litset;
  CfIntVec literals;
  CfDiagDEdge* dedges = NULL;
  size_t dedges_len = 0;
  CfU64Vec offsets;
  unsigned char* used = NULL;
  CfIntVec clique;
  uint64_t binary_seen = 0;
  uint64_t work = 0;
  bool stop = false;
  bool oom = false;
  size_t i, j;

  if (cnf == NULL || out == NULL) return false;
  memset(out, 0, sizeof(*out));
  cf_lp_set_reason(out->abstain, sizeof(out->abstain), "none");
  memset(&litset, 0, sizeof(litset));
  memset(&literals, 0, sizeof(literals));
  memset(&offsets, 0, sizeof(offsets));
  memset(&clique, 0, sizeof(clique));

  for (i = 0; i < cnf->len && !oom; i++) {
    const CfIntVec* clause = &cnf->clauses[i];
    int32_t a, b;
    if (clause->len != 2) continue;
    if (++binary_seen > 4000000ULL) {
      out->capped = true;
      cf_lp_set_reason(out->abstain, sizeof(out->abstain),
                       "cap_binary_clauses");
      stop = true;
      break;
    }
    a = clause->data[0] == INT32_MIN ? INT32_MAX : -clause->data[0];
    b = clause->data[1] == INT32_MIN ? INT32_MAX : -clause->data[1];
    if (a == b) continue;
    if (edges_len == edges_cap) {
      size_t grown = edges_cap != 0 ? edges_cap * 2 : 1024;
      CfDiagEdge* next = (CfDiagEdge*)cfp_realloc(edges, grown * sizeof(CfDiagEdge));
      if (next == NULL) {
        oom = true;
        break;
      }
      edges = next;
      edges_cap = grown;
    }
    edges[edges_len].a = a;
    edges[edges_len].b = b;
    ++edges_len;
    if (!cf_diag_litset_insert(&litset, a) ||
        !cf_diag_litset_insert(&litset, b)) {
      oom = true;
      break;
    }
    if (litset.len > 1000000) {
      out->capped = true;
      cf_lp_set_reason(out->abstain, sizeof(out->abstain), "cap_literals");
      stop = true;
      break;
    }
  }
  if (!oom) {
    for (i = 0; i < edges_len && !oom; i++) {
      if (!CfIntVec_push(&literals, edges[i].a) ||
          !CfIntVec_push(&literals, edges[i].b))
        oom = true;
    }
  }
  if (!oom) {
    cf_lp_sort_i32(&literals);
    cf_lp_dedupe_i32(&literals);
    out->literals = (uint64_t)literals.len;
    dedges = (CfDiagDEdge*)cfp_malloc(
        (edges_len * 2 != 0 ? edges_len * 2 : 1) * sizeof(CfDiagDEdge));
    if (dedges == NULL) oom = true;
  }
  if (!oom) {
    size_t w = 0;
    for (i = 0; i < edges_len; i++) {
      size_t ia = cf_lp_lower_i32(literals.data, literals.len, edges[i].a);
      size_t ib = cf_lp_lower_i32(literals.data, literals.len, edges[i].b);
      dedges[w].src = (int32_t)ia;
      dedges[w].dst = (int32_t)ib;
      ++w;
      dedges[w].src = (int32_t)ib;
      dedges[w].dst = (int32_t)ia;
      ++w;
    }
    if (w > 1) qsort(dedges, w, sizeof(CfDiagDEdge), cf_diag_cmp_dedge);
    /* dedupe directed edges in place */
    dedges_len = 0;
    for (i = 0; i < w; i++) {
      if (dedges_len == 0 ||
          dedges[i].src != dedges[dedges_len - 1].src ||
          dedges[i].dst != dedges[dedges_len - 1].dst)
        dedges[dedges_len++] = dedges[i];
    }
    out->edges = (uint64_t)dedges_len / 2;
    if (!cf_u64vec_resize(&offsets, literals.len + 1)) oom = true;
  }
  if (!oom) {
    for (i = 0; i < dedges_len; i++) offsets.data[(size_t)dedges[i].src + 1]++;
    for (i = 1; i < offsets.len; i++) offsets.data[i] += offsets.data[i - 1];
    used = (unsigned char*)cfp_calloc(literals.len != 0 ? literals.len : 1,
                                      sizeof(unsigned char));
    if (used == NULL) oom = true;
  }
  if (!oom) {
    size_t seed;
    for (seed = 0; seed < literals.len; seed++) {
      bool over_work = false;
      size_t c;
      clique.len = 0;
      if (stop || used[seed]) continue;
      if (!CfIntVec_push(&clique, (int32_t)seed)) {
        oom = true;
        break;
      }
      for (c = (size_t)offsets.data[seed]; c < (size_t)offsets.data[seed + 1];
           c++) {
        int32_t cand = dedges[c].dst;
        bool connected = true;
        size_t m;
        if (used[cand]) continue;
        for (m = 0; m < clique.len; m++) {
          int32_t member = clique.data[m];
          size_t lo, hi;
          bool found = false;
          if (++work > 20000000ULL) {
            over_work = true;
            break;
          }
          lo = (size_t)offsets.data[member];
          hi = (size_t)offsets.data[(size_t)member + 1];
          while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (dedges[mid].dst < cand)
              lo = mid + 1;
            else if (dedges[mid].dst > cand)
              hi = mid;
            else {
              found = true;
              break;
            }
          }
          if (!found) {
            connected = false;
            break;
          }
        }
        if (over_work) break;
        if (connected) {
          if (!CfIntVec_push(&clique, cand)) {
            oom = true;
            break;
          }
        }
      }
      if (oom) break;
      if (over_work) {
        out->capped = true;
        cf_lp_set_reason(out->abstain, sizeof(out->abstain), "cap_work");
        break;
      }
      for (j = 0; j < clique.len; j++) used[clique.data[j]] = 1;
      if (clique.len >= 2) ++out->groups_ge2;
      if (clique.len >= 3) ++out->groups_ge3;
      if (clique.len > out->max_size) out->max_size = (uint64_t)clique.len;
    }
  }
  free(edges);
  free(litset.keys);
  free(litset.used);
  CfIntVec_free(&literals);
  free(dedges);
  CfU64Vec_free(&offsets);
  free(used);
  CfIntVec_free(&clique);
  return !oom;
}

/* ---- Farkas partition scout (cfcert detector wrapper) ---- */
bool cf_diag_farkas_scout(const CfCnfFormula* cnf, CfDiagFarkasScout* out) {
  const int32_t** ptrs = NULL;
  size_t* lens = NULL;
  CfCnf cc;
  CfFarkasDetection det;
  size_t i;
  if (cnf == NULL || out == NULL) return false;
  memset(out, 0, sizeof(*out));
  if (cnf->len > 0) {
    ptrs = (const int32_t**)cfp_malloc(cnf->len * sizeof(const int32_t*));
    lens = (size_t*)cfp_malloc(cnf->len * sizeof(size_t));
    if (ptrs == NULL || lens == NULL) {
      free(ptrs);
      free(lens);
      return false;
    }
    for (i = 0; i < cnf->len; i++) {
      ptrs[i] = cnf->clauses[i].data;
      lens[i] = cnf->clauses[i].len;
    }
  }
  if (!cf_cnf_from_clauses(ptrs, lens, cnf->len, -1, &cc)) {
    free(ptrs);
    free(lens);
    return false;
  }
  free(ptrs);
  free(lens);
  det = cf_detect_partition_farkas(&cc, NULL);
  out->refuted = det.kind == CF_FARKAS_DETECT_REFUTED;
  cf_lp_set_reason(out->reason, sizeof(out->reason), det.reason);
  out->primary_groups = (uint64_t)det.primary_groups;
  out->primary_literals = (uint64_t)det.primary_literals;
  out->alo_groups = (uint64_t)det.alo_groups.nclauses;
  out->amo_groups = (uint64_t)det.amo_groups.nclauses;
  out->rhs_diff = det.rhs_diff;
  out->bk_truncated = det.bk_truncated;
  cf_farkas_detection_free(&det);
  cf_cnf_free(&cc);
  return true;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
