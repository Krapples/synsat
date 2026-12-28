/* cf_feature_transform.c - transliteration of the pair-feature
 * transform section of cdcl/xor_gauss.cpp (analyze_feature_transform
 * at :2549 wrapping build_feature_transform at :675-915, plus its
 * direct helpers at :500-674 and the shared primitive-affine kernel
 * at :153-361 that the feature path cannot avoid).
 *
 * Determinism notes vs the C++ unordered_map originals: group order
 * is clause-scan insertion order in both (groups vector), record
 * order is group order, pairing/type search order is fixed
 * (uniform XOR/OR/AND first, then mixed codes ascending), and
 * super-variable allocation order is record order -- so the selected
 * blocks, supers, clause list and counts agree exactly. Hash-slot
 * order inside the lookup maps is unobservable: lookups are exact-key
 * and every iteration that affects output walks insertion-ordered
 * vectors, never the maps.
 *
 * Deferred from this TU (next Phase 9 xor_gauss sub-slice, all in
 * cdcl/xor_gauss.cpp outside the feature section): the OR-pair window
 * detector, detect_prim_records (only its truth-table kernel lands
 * here), GF(2) elimination and derived equations, the prim/super
 * proof builders, and the Tier-C certificate builder. */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include "cf_feature_transform.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "cf_solver.h" /* cf_now_ns */

/* Budgets (kFeature* constants in build_feature_transform). */
enum {
  CF_FT_VISIT_BUDGET = 2000000,
  CF_FT_MAX_GROUPS = 250000,
  CF_FT_MAX_CLUSTERS = 250000,
  CF_FT_COMBO_BUDGET = 4000000
};

enum { CF_FT_XOR = 0, CF_FT_OR = 1, CF_FT_AND = 2 };

static int32_t cf_ft_lit_var(int32_t lit) {
  if (lit == INT32_MIN) return INT32_MAX;
  return lit < 0 ? -lit : lit;
}

static bool cf_ft_past_deadline(uint64_t deadline_ns, const bool* cancel) {
  if (cancel != NULL && *cancel) return true;
  return deadline_ns != 0 && cf_now_ns() >= deadline_ns;
}

static int cf_ft_popcount64(uint64_t x) {
  x = x - ((x >> 1) & 0x5555555555555555ULL);
  x = (x & 0x3333333333333333ULL) + ((x >> 2) & 0x3333333333333333ULL);
  x = (x + (x >> 4)) & 0x0F0F0F0F0F0F0F0FULL;
  return (int)((x * 0x0101010101010101ULL) >> 56);
}

static int cf_ft_parity64(uint64_t x) { return cf_ft_popcount64(x) & 1; }

static int cf_ft_highest_bit(int v) { /* v > 0 */
  int p = 0;
  while ((v >>= 1) != 0) ++p;
  return p;
}

/* affine_subspace_eqs (xor_gauss.cpp:175-250): boolean form only; the
 * feature path consumes just the verdict (prim-affine skip in
 * build_feature_transform, affine test in feature_classify), never the
 * equations themselves. The construction and the exact
 * re-verification are transliterated unchanged. */
static bool cf_ft_affine_subspace(uint64_t mask, int n) {
  const int pop = cf_ft_popcount64(mask);
  int sat[64];
  int sat_len = 0;
  int c0, basis_rank = 0, mat_len = 0, r = 0, neq = 0, col, fc, a;
  int pivots[6] = {0, 0, 0, 0, 0, 0};
  bool has_pivot[6] = {false, false, false, false, false, false};
  int mat[6] = {0, 0, 0, 0, 0, 0};
  int where_[6];
  uint32_t eqw[6];
  int eqrhs[6];
  if (pop == 0 || (pop & (pop - 1)) != 0) return false;
  for (a = 0; a < (1 << n); ++a)
    if ((mask >> a) & 1ULL) sat[sat_len++] = a;
  c0 = sat[0];
  for (a = 0; a < sat_len; ++a) {
    int v = sat[a] ^ c0;
    while (v != 0) {
      const int p = cf_ft_highest_bit(v);
      if (!has_pivot[p]) {
        pivots[p] = v;
        has_pivot[p] = true;
        ++basis_rank;
        break;
      }
      v ^= pivots[p];
    }
  }
  if ((1 << basis_rank) != pop) return false;
  for (col = 0; col < n; ++col)
    if (has_pivot[col]) mat[mat_len++] = pivots[col];
  for (col = 0; col < 6; ++col) where_[col] = -1;
  for (col = n - 1; col >= 0; --col) {
    int sel = mat_len, i;
    for (i = r; i < mat_len; ++i) {
      if ((mat[i] >> col) & 1) {
        sel = i;
        break;
      }
    }
    if (sel == mat_len) continue;
    {
      const int tmp = mat[sel];
      mat[sel] = mat[r];
      mat[r] = tmp;
    }
    where_[col] = r;
    for (i = 0; i < mat_len; ++i) {
      if (i != r && (((mat[i] >> col) & 1) != 0)) mat[i] ^= mat[r];
    }
    ++r;
    if (r >= mat_len) break;
  }
  for (fc = 0; fc < n; ++fc) {
    uint32_t w;
    if (where_[fc] != -1) continue;
    w = (uint32_t)1 << fc;
    for (col = 0; col < n; ++col) {
      const int row = where_[col];
      if (row != -1 && (((mat[row] >> fc) & 1) != 0))
        w |= (uint32_t)1 << col;
    }
    eqw[neq] = w;
    eqrhs[neq] = cf_ft_parity64((uint64_t)w & (uint64_t)c0);
    ++neq;
  }
  for (a = 0; a < (1 << n); ++a) {
    bool want = true;
    int e;
    for (e = 0; e < neq; ++e) {
      if (cf_ft_parity64((uint64_t)eqw[e] & (uint64_t)a) != eqrhs[e]) {
        want = false;
        break;
      }
    }
    if (want != (((mask >> a) & 1ULL) != 0)) return false;
  }
  return true;
}

/* PrimLiteralMasks (xor_gauss.cpp:252-272), stack tables rebuilt per
 * call exactly as upstream constructs them per analysis. */
typedef struct {
  uint64_t all[7];
  uint64_t pos[7][6];
  uint64_t neg[7][6];
} CfFtPrimMasks;

static void cf_ft_prim_masks_init(CfFtPrimMasks* masks) {
  int n, i, a;
  memset(masks, 0, sizeof(*masks));
  for (n = 2; n <= 6; ++n) {
    const int count = 1 << n;
    masks->all[n] = (n == 6) ? ~0ULL : ((1ULL << (1 << n)) - 1ULL);
    for (i = 0; i < n; ++i) {
      for (a = 0; a < count; ++a) {
        if ((a >> i) & 1) {
          masks->pos[n][i] |= 1ULL << a;
        } else {
          masks->neg[n][i] |= 1ULL << a;
        }
      }
    }
  }
}

/* FeatureTables (xor_gauss.cpp:528-553). */
typedef struct {
  uint64_t all[7];
  uint64_t pos[7][6][6][3];
} CfFtFeatureTables;

static void cf_ft_feature_tables_init(CfFtFeatureTables* tables,
                                      const CfFtPrimMasks* prim) {
  int n, i, j, t, a;
  memset(tables, 0, sizeof(*tables));
  for (n = 2; n <= 6; ++n) tables->all[n] = prim->all[n];
  for (n = 2; n <= 6; ++n) {
    for (i = 0; i < n; ++i) {
      for (j = i + 1; j < n; ++j) {
        for (t = 0; t < 3; ++t) {
          uint64_t mask = 0;
          for (a = 0; a < (1 << n); ++a) {
            const int x = (a >> i) & 1;
            const int y = (a >> j) & 1;
            const int v = (t == CF_FT_XOR) ? (x ^ y)
                          : (t == CF_FT_OR)  ? (x | y)
                                             : (x & y);
            if (v) mask |= 1ULL << a;
          }
          tables->pos[n][i][j][t] = mask;
          tables->pos[n][j][i][t] = mask;
        }
      }
    }
  }
}

static const char* cf_ft_kind_name(int kind) {
  switch (kind) {
    case CF_FT_XOR: return "xor";
    case CF_FT_OR: return "or";
    default: return "and";
  }
}

/* Pairings of {0..n-1} in gen_pairings_rec order (xor_gauss.cpp:555). */
typedef struct {
  int pairs[15][3][2];
  int count;
  int m;
} CfFtPairings;

static void cf_ft_gen_pairings_rec(const int* rest, int nrest, int (*cur)[2],
                                   int depth, CfFtPairings* out) {
  if (nrest == 0) {
    int k;
    for (k = 0; k < depth; ++k) {
      out->pairs[out->count][k][0] = cur[k][0];
      out->pairs[out->count][k][1] = cur[k][1];
    }
    out->count++;
    return;
  }
  {
    const int first = rest[0];
    int k;
    for (k = 1; k < nrest; ++k) {
      int tail[6];
      int tail_len = 0, t;
      for (t = 1; t < nrest; ++t)
        if (t != k) tail[tail_len++] = rest[t];
      cur[depth][0] = first;
      cur[depth][1] = rest[k];
      cf_ft_gen_pairings_rec(tail, tail_len, cur, depth + 1, out);
    }
  }
}

/* feature_factorize (xor_gauss.cpp:577-613): cells are kept in a fixed
 * 8-slot array; feature k is bit k of the cell code. */
static bool cf_ft_factorize(uint64_t bm, int n,
                            const int (*pairing)[2], const int* types, int m,
                            const CfFtFeatureTables* tables,
                            uint32_t* induced_out) {
  uint64_t cells[8];
  int ncells = 1, k, c, code;
  memset(cells, 0, sizeof(cells));
  cells[0] = tables->all[n];
  for (k = 0; k < m; ++k) {
    const int i = pairing[k][0];
    const int j = pairing[k][1];
    const uint64_t pos = tables->pos[n][i][j][types[k]];
    const uint64_t neg = tables->all[n] ^ pos;
    uint64_t old_cells[8];
    memcpy(old_cells, cells, sizeof(old_cells));
    for (c = 0; c < ncells; ++c) {
      const uint64_t cell = old_cells[c];
      cells[c] = cell & neg;
      cells[c + ncells] = cell & pos;
    }
    ncells *= 2;
  }
  {
    uint32_t induced = 0;
    for (code = 0; code < ncells; ++code) {
      const uint64_t cell = cells[code];
      uint64_t inter;
      if (cell == 0) continue;
      inter = bm & cell;
      if (inter == cell) {
        induced |= (uint32_t)1 << code;
      } else if (inter != 0) {
        return false;
      }
    }
    *induced_out = induced;
  }
  return true;
}

/* feature_classify (xor_gauss.cpp:615-624). */
static bool cf_ft_classify(uint32_t induced, int m, size_t orig_lits) {
  const uint32_t allmask = (((uint32_t)1 << (1 << m)) - 1);
  int forb;
  if (m <= 0) return false;
  if (induced == 0 || induced == allmask) return false;
  if (cf_ft_affine_subspace((uint64_t)induced, m)) return true;
  forb = (1 << m) - cf_ft_popcount64((uint64_t)induced);
  return forb > 0 &&
         (size_t)forb * (size_t)m < orig_lits;
}

/* ---- exact-varset groups (insertion-ordered) ---- */
typedef struct {
  int32_t vars[6];
  int n;
} CfFtVarsetKey;

static void cf_ft_sort_varset(CfFtVarsetKey* key) {
  /* sort_varset_prefix (xor_gauss.cpp:351), insertion sort. */
  int i;
  for (i = 1; i < key->n; ++i) {
    const int32_t value = key->vars[i];
    int j = i - 1;
    while (j >= 0 && key->vars[j + 1] > value) {
      key->vars[j + 1] = key->vars[j];
      --j;
    }
    key->vars[j + 1] = value;
  }
}

static uint64_t cf_ft_varset_hash(const CfFtVarsetKey* key) {
  /* VarsetKeyHash (xor_gauss.cpp:332). */
  uint64_t h = 1469598103934665603ULL;
  int i;
  for (i = 0; i < key->n; ++i) {
    h ^= (uint64_t)(uint32_t)key->vars[i];
    h *= 1099511628211ULL;
  }
  h ^= (uint64_t)(key->n + 1) * 1099511628211ULL;
  return h;
}

static bool cf_ft_varset_equal(const CfFtVarsetKey* a, const CfFtVarsetKey* b) {
  int i;
  if (a->n != b->n) return false;
  for (i = 0; i < a->n; ++i)
    if (a->vars[i] != b->vars[i]) return false;
  return true;
}

typedef struct {
  bool full;
  CfFtVarsetKey key;
  int group_idx;
} CfFtGroupEntry;

typedef struct {
  CfFtGroupEntry* entries;
  size_t cap; /* power of two, 0 = unallocated */
  size_t used;
} CfFtGroupMap;

static void cf_ft_groupmap_free(CfFtGroupMap* m) {
  free(m->entries);
  memset(m, 0, sizeof(*m));
}

static bool cf_ft_groupmap_grow(CfFtGroupMap* m, size_t new_cap) {
  CfFtGroupEntry* next =
      (CfFtGroupEntry*)cfp_calloc(new_cap, sizeof(CfFtGroupEntry));
  size_t i;
  if (next == NULL) return false;
  for (i = 0; i < m->cap; i++) {
    size_t at;
    if (!m->entries[i].full) continue;
    at = (size_t)cf_ft_varset_hash(&m->entries[i].key) & (new_cap - 1);
    while (next[at].full) at = (at + 1) & (new_cap - 1);
    next[at] = m->entries[i];
  }
  free(m->entries);
  m->entries = next;
  m->cap = new_cap;
  return true;
}

/* Group index for key, or -1. */
static int cf_ft_groupmap_find(const CfFtGroupMap* m,
                               const CfFtVarsetKey* key) {
  size_t mask, at;
  if (m->cap == 0) return -1;
  mask = m->cap - 1;
  at = (size_t)cf_ft_varset_hash(key) & mask;
  for (;;) {
    const CfFtGroupEntry* e = &m->entries[at];
    if (!e->full) return -1;
    if (cf_ft_varset_equal(&e->key, key)) return e->group_idx;
    at = (at + 1) & mask;
  }
}

static bool cf_ft_groupmap_insert(CfFtGroupMap* m, const CfFtVarsetKey* key,
                                  int group_idx) {
  size_t mask, at;
  if (m->cap == 0 || (m->used + 1) * 10 > m->cap * 7) {
    size_t new_cap = m->cap != 0 ? m->cap : 64;
    while ((m->used + 1) * 10 > new_cap * 7) new_cap *= 2;
    if (!cf_ft_groupmap_grow(m, new_cap)) return false;
  }
  mask = m->cap - 1;
  at = (size_t)cf_ft_varset_hash(key) & mask;
  while (m->entries[at].full) at = (at + 1) & mask;
  m->entries[at].full = true;
  m->entries[at].key = *key;
  m->entries[at].group_idx = group_idx;
  m->used++;
  return true;
}

typedef struct {
  CfFtVarsetKey key;
  size_t* clauses;
  size_t len;
  size_t cap;
} CfFtGroup;

static void cf_ft_groups_free(CfFtGroup* groups, size_t len) {
  size_t i;
  if (groups == NULL) return;
  for (i = 0; i < len; i++) free(groups[i].clauses);
  free(groups);
}

/* ---- super-variable map (FeatureSuperKey, xor_gauss.cpp:626) ---- */
typedef struct {
  bool full;
  int kind;
  int32_t a, b;
  int32_t aux;
} CfFtSuperEntry;

typedef struct {
  CfFtSuperEntry* entries;
  size_t cap;
  size_t used;
} CfFtSuperMap;

static void cf_ft_supermap_free(CfFtSuperMap* m) {
  free(m->entries);
  memset(m, 0, sizeof(*m));
}

static uint64_t cf_ft_super_hash(int kind, int32_t a, int32_t b) {
  /* FeatureSuperKeyHash (xor_gauss.cpp:635). */
  uint64_t h = 1469598103934665603ULL;
  uint64_t vals[3];
  int i;
  vals[0] = (uint64_t)(uint32_t)(kind + 1);
  vals[1] = (uint64_t)(uint32_t)a;
  vals[2] = (uint64_t)(uint32_t)b;
  for (i = 0; i < 3; ++i) {
    h ^= vals[i];
    h *= 1099511628211ULL;
  }
  return h;
}

static bool cf_ft_supermap_grow(CfFtSuperMap* m, size_t new_cap) {
  CfFtSuperEntry* next =
      (CfFtSuperEntry*)cfp_calloc(new_cap, sizeof(CfFtSuperEntry));
  size_t i;
  if (next == NULL) return false;
  for (i = 0; i < m->cap; i++) {
    size_t at;
    if (!m->entries[i].full) continue;
    at = (size_t)cf_ft_super_hash(m->entries[i].kind, m->entries[i].a,
                                   m->entries[i].b) &
         (new_cap - 1);
    while (next[at].full) at = (at + 1) & (new_cap - 1);
    next[at] = m->entries[i];
  }
  free(m->entries);
  m->entries = next;
  m->cap = new_cap;
  return true;
}

static int32_t cf_ft_supermap_find(const CfFtSuperMap* m, int kind, int32_t a,
                                   int32_t b) {
  size_t mask, at;
  if (m->cap == 0) return 0;
  mask = m->cap - 1;
  at = (size_t)cf_ft_super_hash(kind, a, b) & mask;
  for (;;) {
    const CfFtSuperEntry* e = &m->entries[at];
    if (!e->full) return 0;
    if (e->kind == kind && e->a == a && e->b == b) return e->aux;
    at = (at + 1) & mask;
  }
}

static bool cf_ft_supermap_insert(CfFtSuperMap* m, int kind, int32_t a,
                                  int32_t b, int32_t aux) {
  size_t mask, at;
  if (m->cap == 0 || (m->used + 1) * 10 > m->cap * 7) {
    size_t new_cap = m->cap != 0 ? m->cap : 64;
    while ((m->used + 1) * 10 > new_cap * 7) new_cap *= 2;
    if (!cf_ft_supermap_grow(m, new_cap)) return false;
  }
  mask = m->cap - 1;
  at = (size_t)cf_ft_super_hash(kind, a, b) & mask;
  while (m->entries[at].full) at = (at + 1) & mask;
  m->entries[at].full = true;
  m->entries[at].kind = kind;
  m->entries[at].a = a;
  m->entries[at].b = b;
  m->entries[at].aux = aux;
  m->used++;
  return true;
}

typedef struct {
  const size_t* indices; /* borrowed from the owning group */
  size_t nindices;
  int32_t pair_vars[3][2]; /* (a, b) with a < b, per feature */
  int types[3];            /* CF_FT_* kind per pair */
  int m;
  uint32_t induced; /* bit code set <=> feature pattern allowed */
} CfFtBlockRecord;

/* Definitional clauses for s <-> f(a, b) (xor_gauss.cpp:658). */
static bool cf_ft_append_definitions(CfCnfFormula* out, int kind, int32_t a,
                                     int32_t b, int32_t s) {
  if (kind == CF_FT_XOR) {
    const int32_t c0[3] = {a, b, -s};
    const int32_t c1[3] = {a, -b, s};
    const int32_t c2[3] = {-a, b, s};
    const int32_t c3[3] = {-a, -b, -s};
    return cf_cnf_formula_push(out, c0, 3) && cf_cnf_formula_push(out, c1, 3) &&
           cf_cnf_formula_push(out, c2, 3) && cf_cnf_formula_push(out, c3, 3);
  }
  if (kind == CF_FT_OR) {
    const int32_t c0[3] = {-s, a, b};
    const int32_t c1[2] = {s, -a};
    const int32_t c2[2] = {s, -b};
    return cf_cnf_formula_push(out, c0, 3) && cf_cnf_formula_push(out, c1, 2) &&
           cf_cnf_formula_push(out, c2, 2);
  }
  {
    const int32_t c0[2] = {-s, a};
    const int32_t c1[2] = {-s, b};
    const int32_t c2[3] = {s, -a, -b};
    return cf_cnf_formula_push(out, c0, 2) && cf_cnf_formula_push(out, c1, 2) &&
           cf_cnf_formula_push(out, c2, 3);
  }
}

void cf_feature_transform_result_init(CfFeatureTransformResult* r) {
  if (r != NULL) memset(r, 0, sizeof(*r));
}

void cf_feature_transform_result_free(CfFeatureTransformResult* r) {
  if (r == NULL) return;
  cf_cnf_formula_free(&r->transformed);
  memset(r, 0, sizeof(*r));
}

bool cf_analyze_feature_transform(const CfCnfFormula* cnf,
                                  int32_t declared_variables,
                                  uint64_t deadline_ns, const bool* cancel,
                                  CfFeatureTransformResult* result) {
  CfFtPrimMasks prim_masks;
  CfFtFeatureTables tables;
  CfFtGroup* groups = NULL;
  size_t groups_len = 0, groups_cap = 0;
  CfFtGroupMap group_of;
  CfFtPairings pairings4, pairings6;
  CfFtBlockRecord* records = NULL;
  size_t records_len = 0, records_cap = 0;
  CfFtSuperMap super_aux;
  unsigned char* replaced = NULL;
  CfCnfFormula transformed;
  size_t visits = 0, combos = 0;
  bool stop = false;
  bool ok = true;
  int32_t clause_max = 0;
  size_t ci;

  if (cnf == NULL || result == NULL) return false;
  cf_cnf_formula_free(&result->transformed);
  memset(result, 0, sizeof(*result));
  result->clauses_before = cnf->len;
  result->clauses_after = cnf->len;

  memset(&group_of, 0, sizeof(group_of));
  memset(&super_aux, 0, sizeof(super_aux));
  memset(&transformed, 0, sizeof(transformed));
  memset(&pairings4, 0, sizeof(pairings4));
  memset(&pairings6, 0, sizeof(pairings6));
  cf_ft_prim_masks_init(&prim_masks);
  cf_ft_feature_tables_init(&tables, &prim_masks);

  /* clause_max scan (xor_gauss.cpp:694-702). */
  for (ci = 0; ci < cnf->len; ++ci) {
    const CfIntVec* clause;
    size_t j;
    if ((ci & 1023) == 0 && cf_ft_past_deadline(deadline_ns, cancel))
      goto done;
    clause = &cnf->clauses[ci];
    for (j = 0; j < clause->len; ++j) {
      const int32_t variable = cf_ft_lit_var(clause->data[j]);
      if (variable > clause_max) clause_max = variable;
    }
  }

  /* Exact-varset groups (xor_gauss.cpp:704-740). */
  for (ci = 0; ci < cnf->len; ++ci) {
    CfFtVarsetKey key;
    bool over = false;
    size_t j;
    int found;
    if ((ci & 1023) == 0 && cf_ft_past_deadline(deadline_ns, cancel))
      goto done;
    if (++visits > (size_t)CF_FT_VISIT_BUDGET) break;
    memset(&key, 0, sizeof(key));
    for (j = 0; j < cnf->clauses[ci].len; ++j) {
      const int32_t variable = cf_ft_lit_var(cnf->clauses[ci].data[j]);
      bool known = false;
      int i;
      for (i = 0; i < key.n; ++i)
        known = known || key.vars[i] == variable;
      if (known) continue;
      if (key.n >= 6) {
        over = true;
        break;
      }
      key.vars[key.n++] = variable;
    }
    if (over || key.n == 0) continue;
    cf_ft_sort_varset(&key);
    found = cf_ft_groupmap_find(&group_of, &key);
    if (found < 0) {
      CfFtGroup* group;
      if (groups_len >= (size_t)CF_FT_MAX_GROUPS) continue;
      {
        void* next = cf_grow_bytes(groups, &groups_cap, groups_len + 1,
                                     sizeof(CfFtGroup));
        if (next == NULL) goto oom;
        groups = (CfFtGroup*)next;
      }
      group = &groups[groups_len];
      memset(group, 0, sizeof(*group));
      group->key = key;
      if (!cf_ft_groupmap_insert(&group_of, &key, (int)groups_len)) goto oom;
      found = (int)groups_len;
      groups_len++;
    }
    {
      CfFtGroup* group = &groups[found];
      void* next = cf_grow_bytes(group->clauses, &group->cap, group->len + 1,
                                   sizeof(size_t));
      if (next == NULL) goto oom;
      group->clauses = (size_t*)next;
      group->clauses[group->len++] = ci;
    }
  }

  /* Pairings for n = 4 and n = 6 (xor_gauss.cpp:742-749). */
  {
    int cur[3][2];
    const int rest4[4] = {0, 1, 2, 3};
    const int rest6[6] = {0, 1, 2, 3, 4, 5};
    pairings4.m = 2;
    cf_ft_gen_pairings_rec(rest4, 4, cur, 0, &pairings4);
    pairings6.m = 3;
    cf_ft_gen_pairings_rec(rest6, 6, cur, 0, &pairings6);
  }

  /* Candidate groups -> block records (xor_gauss.cpp:751-849). */
  {
    size_t clusters = 0, group_seen = 0, gi;
    for (gi = 0; gi < groups_len; ++gi) {
      const CfFtGroup* group = &groups[gi];
      int n, m, t, code;
      uint64_t all, bm;
      size_t orig_lits = 0;
      bool aborted = false;
      CfFtBlockRecord record;
      bool found = false;
      const CfFtPairings* pairings;
      if ((++group_seen & 1023) == 0 &&
          cf_ft_past_deadline(deadline_ns, cancel))
        goto done;
      if (stop || visits > (size_t)CF_FT_VISIT_BUDGET ||
          clusters >= (size_t)CF_FT_MAX_CLUSTERS)
        break;
      n = group->key.n;
      if ((n != 4 && n != 6) || group->len < 2) continue;
      ++clusters;
      all = prim_masks.all[n];
      bm = all;
      {
        size_t ii;
        for (ii = 0; ii < group->len; ++ii) {
          const size_t idx = group->clauses[ii];
          const CfIntVec* clause = &cnf->clauses[idx];
          uint64_t cm = 0;
          size_t j;
          if (++visits > (size_t)CF_FT_VISIT_BUDGET) {
            aborted = true;
            stop = true;
            break;
          }
          if ((visits & 1023) == 0 &&
              cf_ft_past_deadline(deadline_ns, cancel)) {
            aborted = true;
            stop = true;
            break;
          }
          orig_lits += clause->len;
          for (j = 0; j < clause->len; ++j) {
            const int32_t lit = clause->data[j];
            const int32_t variable = cf_ft_lit_var(lit);
            int pos = -1, i2;
            for (i2 = 0; i2 < n; ++i2)
              if (group->key.vars[i2] == variable) pos = i2;
            if (pos < 0) { /* cannot happen for exact-varset groups */
              aborted = true;
              break;
            }
            cm |= (lit > 0) ? prim_masks.pos[n][pos] : prim_masks.neg[n][pos];
            if (cm == all) break;
          }
          if (aborted) break;
          bm &= cm;
          if (bm == 0) break;
        }
      }
      if (aborted || bm == all || bm == 0) continue;
      if (cf_ft_affine_subspace(bm, n)) continue; /* prim-affine: GF(2) owns it */
      m = n / 2;
      pairings = (n == 6) ? &pairings6 : &pairings4;
      memset(&record, 0, sizeof(record));
      record.indices = group->clauses;
      record.nindices = group->len;
      record.m = m;
      /* Uniform feature type first (XOR preferred), then the
       * mixed-type fallback; first exact factorization wins. This is
       * the try_types lambda (xor_gauss.cpp:804-847) inlined because
       * it also needs orig_lits for feature_classify. */
      for (t = 0; t < 3 && !found && !stop; ++t) {
        const int types[3] = {t, t, t};
        int pi;
        for (pi = 0; pi < pairings->count && !found; ++pi) {
          uint32_t induced = 0;
          if (++combos > (size_t)CF_FT_COMBO_BUDGET) {
            stop = true;
            break;
          }
          if ((combos & 1023) == 0 &&
              cf_ft_past_deadline(deadline_ns, cancel)) {
            stop = true;
            break;
          }
          if (!cf_ft_factorize(bm, n, pairings->pairs[pi], types, m, &tables,
                               &induced))
            continue;
          if (!cf_ft_classify(induced, m, orig_lits)) continue;
          record.types[0] = types[0];
          record.types[1] = types[1];
          record.types[2] = types[2];
          record.induced = induced;
          {
            int k;
            for (k = 0; k < m; ++k) {
              record.pair_vars[k][0] =
                  group->key.vars[pairings->pairs[pi][k][0]];
              record.pair_vars[k][1] =
                  group->key.vars[pairings->pairs[pi][k][1]];
            }
          }
          found = true;
        }
      }
      if (!found && !stop) {
        int total = 1, k;
        for (k = 0; k < m; ++k) total *= 3;
        for (code = 0; code < total && !found && !stop; ++code) {
          int types[3] = {0, 0, 0};
          int tmp = code;
          bool uniform = true;
          int pi;
          for (k = 0; k < m; ++k) {
            types[k] = tmp % 3;
            tmp /= 3;
            if (types[k] != types[0]) uniform = false;
          }
          if (uniform) continue;
          for (pi = 0; pi < pairings->count && !found; ++pi) {
            uint32_t induced = 0;
            if (++combos > (size_t)CF_FT_COMBO_BUDGET) {
              stop = true;
              break;
            }
            if ((combos & 1023) == 0 &&
                cf_ft_past_deadline(deadline_ns, cancel)) {
              stop = true;
              break;
            }
            if (!cf_ft_factorize(bm, n, pairings->pairs[pi], types, m,
                                 &tables, &induced))
              continue;
            if (!cf_ft_classify(induced, m, orig_lits)) continue;
            record.types[0] = types[0];
            record.types[1] = types[1];
            record.types[2] = types[2];
            record.induced = induced;
            for (k = 0; k < m; ++k) {
              record.pair_vars[k][0] =
                  group->key.vars[pairings->pairs[pi][k][0]];
              record.pair_vars[k][1] =
                  group->key.vars[pairings->pairs[pi][k][1]];
            }
            found = true;
          }
        }
      }
      if (found) {
        void* next = cf_grow_bytes(records, &records_cap, records_len + 1,
                                     sizeof(CfFtBlockRecord));
        if (next == NULL) goto oom;
        records = (CfFtBlockRecord*)next;
        records[records_len++] = record;
      }
    }
  }

  if (cf_ft_past_deadline(deadline_ns, cancel)) goto done;
  result->blocks = records_len;
  if (records_len == 0) {
    result->transformed_vars =
        declared_variables > clause_max ? declared_variables : clause_max;
    goto done;
  }

  /* Rewrite (xor_gauss.cpp:858-913). */
  {
    const int32_t base =
        declared_variables > clause_max ? declared_variables : clause_max;
    size_t supers_count = 0;
    size_t type_counts[3] = {0, 0, 0};
    size_t record_seen = 0, ri;
    replaced = (unsigned char*)cfp_calloc(cnf->len != 0 ? cnf->len : 1, 1);
    if (replaced == NULL) goto oom;
    {
      /* transformed.reserve upstream: a failed reserve throws there,
       * so it is consumed as OOM here too. */
      void* next = cf_grow_bytes(transformed.clauses, &transformed.cap,
                                   cnf->len + records_len * 4,
                                   sizeof(CfIntVec));
      if (next == NULL) goto oom;
      transformed.clauses = (CfIntVec*)next;
    }
    for (ri = 0; ri < records_len; ++ri) {
      const CfFtBlockRecord* record = &records[ri];
      int32_t aux[3] = {0, 0, 0};
      int k, code;
      if ((++record_seen & 1023) == 0 &&
          cf_ft_past_deadline(deadline_ns, cancel)) {
        result->blocks = 0;
        goto done;
      }
      for (k = 0; k < record->m; ++k) {
        const int32_t a = record->pair_vars[k][0];
        const int32_t b = record->pair_vars[k][1];
        const int kind = record->types[k];
        int32_t existing;
        ++type_counts[kind];
        existing = cf_ft_supermap_find(&super_aux, kind, a, b);
        if (existing == 0) {
          const int32_t fresh = base + 1 + (int32_t)supers_count;
          if (!cf_ft_supermap_insert(&super_aux, kind, a, b, fresh)) goto oom;
          supers_count++;
          if (!cf_ft_append_definitions(&transformed, kind, a, b, fresh))
            goto oom;
          existing = fresh;
        }
        aux[k] = existing;
      }
      for (code = 0; code < (1 << record->m); ++code) {
        int32_t clause[3];
        int k2;
        if ((record->induced >> code) & 1U) continue;
        for (k2 = 0; k2 < record->m; ++k2) {
          const int32_t s = aux[k2];
          clause[k2] = ((code >> k2) & 1) ? -s : s;
        }
        if (!cf_cnf_formula_push(&transformed, clause, (size_t)record->m))
          goto oom;
      }
      {
        size_t ii;
        for (ii = 0; ii < record->nindices; ++ii)
          replaced[record->indices[ii]] = 1;
      }
    }
    for (ci = 0; ci < cnf->len; ++ci) {
      if ((ci & 1023) == 0 && cf_ft_past_deadline(deadline_ns, cancel)) {
        result->blocks = 0;
        goto done;
      }
      if (!replaced[ci]) {
        if (!cf_cnf_formula_push(&transformed, cnf->clauses[ci].data,
                                 cnf->clauses[ci].len))
          goto oom;
      }
    }
    result->supers = supers_count;
    result->clauses_after = transformed.len;
    result->has_transform = true;
    result->transformed_vars = base + (int32_t)supers_count;
    {
      int best = 0, t;
      const char* name;
      size_t name_len;
      for (t = 1; t < 3; ++t)
        if (type_counts[t] > type_counts[best]) best = t;
      name = cf_ft_kind_name(best);
      name_len = strlen(name);
      memcpy(result->feature, name, name_len + 1);
    }
    result->transformed = transformed;
    memset(&transformed, 0, sizeof(transformed));
  }

done:
  cf_ft_groups_free(groups, groups_len);
  cf_ft_groupmap_free(&group_of);
  free(records);
  cf_ft_supermap_free(&super_aux);
  free(replaced);
  cf_cnf_formula_free(&transformed);
  return ok;

oom:
  ok = false;
  goto done;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
