/* cf_farkas.c - partition-Farkas v1 + staged v2 certificates (C port
 * of certificates/farkas.cpp). See cf_farkas.h for formats, caps and
 * accounting. Aggregation uses a portable two-limb signed-128
 * accumulator (no __int128 anywhere in this TU, so MSVC and clang-cl
 * compile it identically). */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include "cf_farkas.h"

#include "cf_allocator.h" /* cfp_free for cfcert_grow-grown buffers (see pairing note below) */
#include "cf_util.h"
#include "cf_sha256.h"

/* Allocator pairing in this TU (audit for the cfp_free routing):
 * buffers grown by cfcert_grow - now via cfp_realloc - are released
 * through cfp_free (cf_litvec/cf_grouplist/cf_clause_index/cf_binset/
 * cf_cited_set arena+descs/cf_coeffmap entries, the local scratch
 * buffers, and cf_succ_map lists). Buffers from plain malloc/calloc
 * in this TU (hash tables, certificate record arrays, detector
 * locals such as x_sorted/parent/ptrs) keep plain free() - they are
 * not cfp-family memory and must stay paired until/unless their
 * allocation sites migrate. Under the current defaults cfp_free IS
 * free(), so both classes are behavior-identical today. */

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ================= exact signed 128-bit (two limbs) ================= */

typedef struct {
  uint64_t lo;
  int64_t hi; /* sign-extended high limb */
} CfI128;

typedef struct {
  uint64_t lo;
  uint64_t hi;
} CfU128;

static CfI128 cf_i128_from_i64(int64_t value) {
  CfI128 out;
  out.lo = (uint64_t)value;
  out.hi = value < 0 ? -1 : 0;
  return out;
}

static CfI128 cf_i128_neg(CfI128 v) {
  CfI128 out;
  out.lo = ~v.lo + 1;
  out.hi = (int64_t)(~((uint64_t)v.hi) + (out.lo == 0 ? 1 : 0));
  return out;
}

static bool cf_add128(CfI128* acc, const CfI128* delta) {
  uint64_t lo = acc->lo + delta->lo;
  uint64_t carry = lo < acc->lo ? 1 : 0;
  uint64_t hi_bits = (uint64_t)acc->hi + (uint64_t)delta->hi + carry;
  bool acc_neg = acc->hi < 0;
  bool delta_neg = delta->hi < 0;
  bool result_neg = (hi_bits >> 63) != 0;
  if (acc_neg == delta_neg && result_neg != acc_neg) return false; /* overflow */
  acc->lo = lo;
  acc->hi = (int64_t)hi_bits;
  return true;
}

/* Portable 64x64->128 multiply via 32-bit halves (no __int128, no
 * _umul128): validated against __int128 on a scratch build. */
static CfU128 cf_mul_u64x64(uint64_t a, uint64_t b) {
  uint64_t a_lo = (uint32_t)a, a_hi = a >> 32;
  uint64_t b_lo = (uint32_t)b, b_hi = b >> 32;
  uint64_t p0 = a_lo * b_lo;
  uint64_t p1 = a_lo * b_hi;
  uint64_t p2 = a_hi * b_lo;
  uint64_t p3 = a_hi * b_hi;
  uint64_t mid = (p0 >> 32) + (uint32_t)p1 + (uint32_t)p2;
  CfU128 out;
  out.lo = (mid << 32) | (uint32_t)p0;
  out.hi = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
  return out;
}

/* checked mult * count where mult is int64 and count fits in 64 bits. */
static bool cf_i128_from_mul_i64_u64(int64_t mult, uint64_t count, CfI128* out) {
  uint64_t mag = mult < 0 ? ~((uint64_t)mult) + 1 : (uint64_t)mult;
  CfU128 product = cf_mul_u64x64(mag, count);
  if ((product.hi >> 63) != 0) return false; /* magnitude beyond signed 128 */
  out->lo = product.lo;
  out->hi = (int64_t)product.hi;
  if (mult < 0) *out = cf_i128_neg(*out);
  return true;
}

static bool cf_i128_is_zero(const CfI128* v) { return v->lo == 0 && v->hi == 0; }

static bool cf_i128_eq(const CfI128* a, const CfI128* b) {
  return a->lo == b->lo && a->hi == b->hi;
}

static bool cf_i128_greater(const CfI128* a, const CfI128* b) {
  if (a->hi != b->hi) return a->hi > b->hi;
  return a->lo > b->lo;
}

static bool cf_i128_fits_i64(const CfI128* v, int64_t* out) {
  int64_t lo = (int64_t)v->lo;
  if (v->hi != (lo < 0 ? -1 : 0)) return false;
  *out = lo;
  return true;
}

static bool cf_i128_pm1(const CfI128* v, int* sign) {
  CfI128 one = cf_i128_from_i64(1);
  CfI128 mone = cf_i128_from_i64(-1);
  if (cf_i128_eq(v, &one)) {
    *sign = 1;
    return true;
  }
  if (cf_i128_eq(v, &mone)) {
    *sign = -1;
    return true;
  }
  return false;
}

static uint64_t cf_bit_length_u64(uint64_t value) {
  uint64_t bits = 0;
  while (value != 0) {
    ++bits;
    value >>= 1;
  }
  return bits;
}

static uint64_t cf_abs_bit_length(int64_t value) {
  uint64_t mag = value < 0 ? ~((uint64_t)value) + 1 : (uint64_t)value;
  return cf_bit_length_u64(mag);
}

/* ================= int64 -> int64 open-addressing map ================= */

typedef struct {
  int64_t key;
  int64_t value;
  bool used;
} CfI64Entry;

typedef struct {
  CfI64Entry* entries;
  size_t cap; /* power of two */
  size_t count;
} CfI64Map;

static void cf_i64map_clear(CfI64Map* map) {
  free(map->entries);
  memset(map, 0, sizeof(*map));
}

static uint64_t cf_i64_hash(int64_t key) {
  uint64_t x = (uint64_t)key;
  x ^= x >> 30;
  x *= (uint64_t)0xbf58476d1ce4e5b9ULL;
  x ^= x >> 27;
  x *= (uint64_t)0x94d049bb133111ebULL;
  x ^= x >> 31;
  return x;
}

static bool cf_i64map_grow(CfI64Map* map) {
  size_t new_cap = map->cap != 0 ? map->cap * 2 : 64;
  CfI64Entry* next = (CfI64Entry*)calloc(new_cap, sizeof(CfI64Entry));
  size_t i;
  if (next == NULL) return false;
  for (i = 0; i < map->cap; ++i) {
    size_t slot;
    if (!map->entries[i].used) continue;
    slot = (size_t)cf_i64_hash(map->entries[i].key) & (new_cap - 1);
    while (next[slot].used) slot = (slot + 1) & (new_cap - 1);
    next[slot] = map->entries[i];
  }
  free(map->entries);
  map->entries = next;
  map->cap = new_cap;
  return true;
}

static bool cf_i64map_find(const CfI64Map* map, int64_t key, int64_t* value_out) {
  size_t slot;
  if (map->cap == 0) return false;
  slot = (size_t)cf_i64_hash(key) & (map->cap - 1);
  while (map->entries[slot].used) {
    if (map->entries[slot].key == key) {
      if (value_out != NULL) *value_out = map->entries[slot].value;
      return true;
    }
    slot = (slot + 1) & (map->cap - 1);
  }
  return false;
}

/* 1 = inserted, 0 = already present, -1 = OOM. */
static int cf_i64map_insert(CfI64Map* map, int64_t key, int64_t value) {
  size_t slot;
  if (map->cap == 0 || (map->count + 1) * 10 > map->cap * 7) {
    if (!cf_i64map_grow(map)) return -1;
  }
  slot = (size_t)cf_i64_hash(key) & (map->cap - 1);
  while (map->entries[slot].used) {
    if (map->entries[slot].key == key) return 0;
    slot = (slot + 1) & (map->cap - 1);
  }
  map->entries[slot].used = true;
  map->entries[slot].key = key;
  map->entries[slot].value = value;
  ++map->count;
  return 1;
}

/* Row variable-discipline scan (in literal order, as upstream):
 * 1 = distinct nonzero vars, 2 = zero literal, 0 = repeated var,
 * -1 = OOM. */
static int cf_row_var_check(const int32_t* lits, size_t n) {
  CfI64Map seen;
  size_t i;
  int rc = 1;
  memset(&seen, 0, sizeof(seen));
  for (i = 0; i < n; ++i) {
    int64_t var;
    int ins;
    if (lits[i] == 0) {
      rc = 2;
      break;
    }
    var = lits[i] < 0 ? -(int64_t)lits[i] : (int64_t)lits[i];
    ins = cf_i64map_insert(&seen, var, 0);
    if (ins == 0) {
      rc = 0;
      break;
    }
    if (ins < 0) {
      rc = -1;
      break;
    }
  }
  cf_i64map_clear(&seen);
  return rc;
}

/* ================= coefficient map (var -> CfI128) ================= */

typedef struct {
  int32_t var;
  CfI128 val;
} CfCoeffEntry;

typedef struct {
  CfCoeffEntry* entries;
  size_t n;
  size_t cap;
  size_t* table; /* entry index + 1, 0 = empty; power-of-two size */
  size_t table_cap;
} CfCoeffMap;

static void cf_coeffmap_clear(CfCoeffMap* map) {
  cfp_free(map->entries); /* cfcert_grow-grown */
  free(map->table);       /* calloc-grown (cf_coeffmap_rehash): plain free */
  memset(map, 0, sizeof(*map));
}

static bool cf_coeffmap_rehash(CfCoeffMap* map, size_t new_cap) {
  size_t* next = (size_t*)calloc(new_cap, sizeof(size_t));
  size_t i;
  if (next == NULL) return false;
  for (i = 0; i < map->n; ++i) {
    size_t slot = (size_t)cf_i64_hash((int64_t)map->entries[i].var) & (new_cap - 1);
    while (next[slot] != 0) slot = (slot + 1) & (new_cap - 1);
    next[slot] = i + 1;
  }
  free(map->table);
  map->table = next;
  map->table_cap = new_cap;
  return true;
}

static CfCoeffEntry* cf_coeffmap_get_or_insert(CfCoeffMap* map, int32_t var) {
  size_t slot;
  if (map->table_cap == 0 || (map->n + 1) * 10 > map->table_cap * 7) {
    size_t new_cap = map->table_cap != 0 ? map->table_cap * 2 : 64;
    if (!cf_coeffmap_rehash(map, new_cap)) return NULL;
  }
  slot = (size_t)cf_i64_hash((int64_t)var) & (map->table_cap - 1);
  while (map->table[slot] != 0) {
    CfCoeffEntry* e = &map->entries[map->table[slot] - 1];
    if (e->var == var) return e;
    slot = (slot + 1) & (map->table_cap - 1);
  }
  if (!cfcert_grow((void**)&map->entries, &map->cap, map->n + 1, sizeof(CfCoeffEntry)))
    return NULL;
  map->entries[map->n].var = var;
  map->entries[map->n].val.lo = 0;
  map->entries[map->n].val.hi = 0;
  map->table[slot] = map->n + 1;
  ++map->n;
  return &map->entries[map->n - 1];
}

static bool cf_coeffmap_find(const CfCoeffMap* map, int32_t var, CfI128* out) {
  size_t slot;
  if (map->table_cap == 0) return false;
  slot = (size_t)cf_i64_hash((int64_t)var) & (map->table_cap - 1);
  while (map->table[slot] != 0) {
    const CfCoeffEntry* e = &map->entries[map->table[slot] - 1];
    if (e->var == var) {
      *out = e->val;
      return true;
    }
    slot = (slot + 1) & (map->table_cap - 1);
  }
  return false;
}

static bool cf_coeffmap_erase_zeros(CfCoeffMap* map) {
  size_t w = 0, i;
  for (i = 0; i < map->n; ++i) {
    if (!cf_i128_is_zero(&map->entries[i].val)) map->entries[w++] = map->entries[i];
  }
  map->n = w;
  free(map->table);
  map->table = NULL;
  map->table_cap = 0;
  if (w != 0) {
    size_t need = 64;
    while (need * 7 < w * 10 + 64) need *= 2;
    if (!cf_coeffmap_rehash(map, need)) return false;
  }
  return true;
}

/* Thread-local qsort contexts (Phase 11 TLS pattern, cf_solver.c
 * g_sort_ctx): concurrent detector/checker calls on different
 * threads must not swap context pointers mid-sort (TSan race F4).
 * __declspec(thread) on Windows, _Thread_local elsewhere. */
#if defined(_WIN32)
#define CF_FARKAS_THREAD_LOCAL __declspec(thread)
#else
#define CF_FARKAS_THREAD_LOCAL _Thread_local
#endif

/* ================= CNF clause index + binary pair set ================= */

typedef struct {
  size_t off;
  size_t len;
} CfClauseDesc;

typedef struct {
  int32_t* lits; /* sorted clauses concatenated */
  size_t nlits;
  size_t lits_cap;
  CfClauseDesc* descs; /* sorted */
  size_t n;
  size_t descs_cap;
} CfClauseIndex;

static CF_FARKAS_THREAD_LOCAL const int32_t* cf_sort_ctx_lits = NULL;

/* No id tie-break (duplicate clauses compare equal): behavior is
 * deliberately unchanged - same-libc qsort determinism carries it,
 * exactly as before the TLS change. */
static int cf_cmp_clause_desc(const void* a, const void* b) {
  const CfClauseDesc* da = (const CfClauseDesc*)a;
  const CfClauseDesc* db = (const CfClauseDesc*)b;
  int c = cfcert_cmp_clause(cf_sort_ctx_lits + da->off, da->len,
                            cf_sort_ctx_lits + db->off, db->len);
  return c;
}

static void cf_clause_index_clear(CfClauseIndex* idx) {
  cfp_free(idx->lits); /* both cfcert_grow-grown */
  cfp_free(idx->descs);
  memset(idx, 0, sizeof(*idx));
}

static bool cf_clause_index_build(const CfCnf* cnf, CfClauseIndex* idx) {
  int32_t* scratch = NULL;
  size_t scratch_cap = 0;
  size_t i;
  memset(idx, 0, sizeof(*idx));
  for (i = 0; i < cnf->nclauses; ++i) {
    size_t clen = 0;
    const int32_t* clause = cf_cnf_clause(cnf, i, &clen);
    if (clen != 0) {
      if (!cfcert_grow((void**)&scratch, &scratch_cap, clen, sizeof(int32_t))) {
        cfp_free(scratch); /* cfcert_grow-grown (see pairing note at top) */
        cf_clause_index_clear(idx);
        return false;
      }
      memcpy(scratch, clause, clen * sizeof(int32_t));
      qsort(scratch, clen, sizeof(int32_t), cfcert_cmp_i32);
      if (!cfcert_grow((void**)&idx->lits, &idx->lits_cap, idx->nlits + clen,
                       sizeof(int32_t))) {
        cfp_free(scratch); /* cfcert_grow-grown (see pairing note at top) */
        cf_clause_index_clear(idx);
        return false;
      }
      memcpy(idx->lits + idx->nlits, scratch, clen * sizeof(int32_t));
    }
    if (!cfcert_grow((void**)&idx->descs, &idx->descs_cap, idx->n + 1,
                     sizeof(CfClauseDesc))) {
      cfp_free(scratch); /* cfcert_grow-grown (see pairing note at top) */
      cf_clause_index_clear(idx);
      return false;
    }
    idx->descs[idx->n].off = idx->nlits;
    idx->descs[idx->n].len = clen;
    ++idx->n;
    idx->nlits += clen;
  }
  cfp_free(scratch); /* cfcert_grow-grown (see pairing note at top) */
  cf_sort_ctx_lits = idx->lits;
  if (idx->n > 1) qsort(idx->descs, idx->n, sizeof(CfClauseDesc), cf_cmp_clause_desc);
  cf_sort_ctx_lits = NULL;
  return true;
}

/* 1 = present, 0 = absent, -1 = OOM. */
static int cf_clause_index_contains(const CfClauseIndex* idx, const int32_t* lits,
                                    size_t n, int32_t** scratch, size_t* scratch_cap) {
  size_t lo = 0, hi = idx->n;
  if (n != 0) {
    if (!cfcert_grow((void**)scratch, scratch_cap, n, sizeof(int32_t))) return -1;
    memcpy(*scratch, lits, n * sizeof(int32_t));
    qsort(*scratch, n, sizeof(int32_t), cfcert_cmp_i32);
  }
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    int c = cfcert_cmp_clause(*scratch, n, idx->lits + idx->descs[mid].off,
                              idx->descs[mid].len);
    if (c == 0) return 1;
    if (c < 0)
      hi = mid;
    else
      lo = mid + 1;
  }
  return 0;
}

static uint64_t cf_pair_key_i64(int64_t a, int64_t b) {
  int64_t lo = a < b ? a : b;
  int64_t hi = a < b ? b : a;
  return (((uint64_t)(uint32_t)hi) << 32) | (uint64_t)(uint32_t)lo;
}

typedef struct {
  uint64_t* keys; /* sorted, unique */
  size_t n;
} CfBinSet;

static void cf_binset_clear(CfBinSet* set) {
  cfp_free(set->keys); /* cfcert_grow-grown */
  memset(set, 0, sizeof(*set));
}

static int cf_cmp_u64(const void* a, const void* b) {
  uint64_t x = *(const uint64_t*)a;
  uint64_t y = *(const uint64_t*)b;
  return x < y ? -1 : (x > y ? 1 : 0);
}

static bool cf_binset_build(const CfCnf* cnf, CfBinSet* set) {
  size_t i, w = 0;
  memset(set, 0, sizeof(*set));
  {
    size_t cap = 0, n = 0;
    uint64_t* keys = NULL;
    for (i = 0; i < cnf->nclauses; ++i) {
      size_t clen = 0;
      const int32_t* clause = cf_cnf_clause(cnf, i, &clen);
      if (clen == 2) {
        if (!cfcert_grow((void**)&keys, &cap, n + 1, sizeof(uint64_t))) {
          cfp_free(keys);
          return false;
        }
        keys[n++] = cf_pair_key_i64((int64_t)clause[0], (int64_t)clause[1]);
      }
    }
    if (n > 1) qsort(keys, n, sizeof(uint64_t), cf_cmp_u64);
    for (i = 0; i < n; ++i) {
      if (w == 0 || keys[i] != keys[w - 1]) keys[w++] = keys[i];
    }
    set->keys = keys;
    set->n = w;
  }
  return true;
}

static bool cf_binset_contains(const CfBinSet* set, int64_t a, int64_t b) {
  uint64_t key = cf_pair_key_i64(a, b);
  size_t lo = 0, hi = set->n;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (set->keys[mid] == key) return true;
    if (set->keys[mid] < key)
      lo = mid + 1;
    else
      hi = mid;
  }
  return false;
}

static uint64_t cf_missing_pairs(const int32_t* lits, size_t n, const CfBinSet* binset) {
  uint64_t missing = 0;
  size_t i, j;
  for (i = 0; i < n; ++i) {
    for (j = i + 1; j < n; ++j) {
      if (!cf_binset_contains(binset, -(int64_t)lits[i], -(int64_t)lits[j])) ++missing;
    }
  }
  return missing;
}

/* Distinct-cited-clause set for staged D_scan accounting. */
typedef struct {
  size_t off;
  size_t len;
  uint64_t hash;
} CfCitedDesc;

typedef struct {
  int32_t* arena;
  size_t arena_len;
  size_t arena_cap;
  CfCitedDesc* descs;
  size_t n_descs;
  size_t descs_cap;
  size_t* table; /* desc index + 1 */
  size_t table_cap;
} CfCitedSet;

static void cf_cited_set_clear(CfCitedSet* set) {
  cfp_free(set->arena); /* cfcert_grow-grown */
  cfp_free(set->descs); /* cfcert_grow-grown */
  free(set->table);     /* calloc-grown (cf_cited_set_rehash): plain free */
  memset(set, 0, sizeof(*set));
}

static uint64_t cf_clause_hash(const int32_t* lits, size_t n) {
  uint64_t h = (uint64_t)0xcbf29ce484222325ULL ^ (uint64_t)n;
  size_t i;
  for (i = 0; i < n; ++i) {
    uint64_t x = (uint64_t)(uint32_t)lits[i] + (uint64_t)0x9e3779b97f4a7c15ULL;
    h ^= x;
    h *= (uint64_t)0x100000001b3ULL;
    h ^= h >> 29;
  }
  return h;
}

static bool cf_cited_set_rehash(CfCitedSet* set, size_t new_cap) {
  size_t* next = (size_t*)calloc(new_cap, sizeof(size_t));
  size_t i;
  if (next == NULL) return false;
  for (i = 0; i < set->n_descs; ++i) {
    size_t slot = (size_t)set->descs[i].hash & (new_cap - 1);
    while (next[slot] != 0) slot = (slot + 1) & (new_cap - 1);
    next[slot] = i + 1;
  }
  free(set->table);
  set->table = next;
  set->table_cap = new_cap;
  return true;
}

/* Inserts an already-sorted clause. 1 = newly inserted, 0 = already
 * present, -1 = OOM. */
static int cf_cited_set_insert(CfCitedSet* set, const int32_t* sorted_lits, size_t n) {
  uint64_t hash = cf_clause_hash(sorted_lits, n);
  size_t slot;
  if (set->table_cap == 0 || (set->n_descs + 1) * 10 > set->table_cap * 7) {
    size_t new_cap = set->table_cap != 0 ? set->table_cap * 2 : 64;
    if (!cf_cited_set_rehash(set, new_cap)) return -1;
  }
  slot = (size_t)hash & (set->table_cap - 1);
  while (set->table[slot] != 0) {
    const CfCitedDesc* d = &set->descs[set->table[slot] - 1];
    if (d->hash == hash && d->len == n &&
        (n == 0 || memcmp(set->arena + d->off, sorted_lits, n * sizeof(int32_t)) == 0))
      return 0;
    slot = (slot + 1) & (set->table_cap - 1);
  }
  if (!cfcert_grow((void**)&set->descs, &set->descs_cap, set->n_descs + 1,
                   sizeof(CfCitedDesc)))
    return -1;
  if (n != 0) {
    if (!cfcert_grow((void**)&set->arena, &set->arena_cap, set->arena_len + n,
                     sizeof(int32_t)))
      return -1;
    memcpy(set->arena + set->arena_len, sorted_lits, n * sizeof(int32_t));
  }
  set->descs[set->n_descs].off = set->arena_len;
  set->descs[set->n_descs].len = n;
  set->descs[set->n_descs].hash = hash;
  set->table[slot] = set->n_descs + 1;
  ++set->n_descs;
  set->arena_len += n;
  return 1;
}

/* ================= line source + tokeniser ================= */

typedef struct {
  bool use_file;
  CfcertLineReader lr;
  const char* text;
  size_t len;
  size_t pos;
  char* line;
  size_t line_cap;
  bool error;
} CfLineSource;

static void cf_linesrc_init_file(CfLineSource* src, FILE* input) {
  memset(src, 0, sizeof(*src));
  src->use_file = true;
  cfcert_line_reader_init(&src->lr, input);
}

static void cf_linesrc_init_text(CfLineSource* src, const char* text, size_t len) {
  memset(src, 0, sizeof(*src));
  src->use_file = false;
  src->text = text != NULL ? text : "";
  src->len = len;
}

static void cf_linesrc_clear(CfLineSource* src) {
  cfcert_line_reader_free(&src->lr);
  free(src->line);
  src->line = NULL;
  src->line_cap = 0;
}

static bool cf_linesrc_next(CfLineSource* src, const char** line_out, size_t* len_out) {
  if (src->use_file) {
    const char* line = NULL;
    size_t len = 0;
    if (!cfcert_line_reader_next(&src->lr, &line, &len)) {
      if (src->lr.error) src->error = true;
      return false;
    }
    *line_out = line;
    *len_out = len;
    return true;
  }
  if (src->pos >= src->len) return false;
  {
    size_t start = src->pos;
    size_t i = start;
    size_t llen;
    while (i < src->len && src->text[i] != '\n') ++i;
    llen = i - start;
    if (!cfcert_reserve_bytes((void**)&src->line, &src->line_cap, llen + 1)) {
      src->error = true;
      return false;
    }
    if (llen != 0) memcpy(src->line, src->text + start, llen);
    src->line[llen] = '\0';
    src->pos = (i < src->len) ? i + 1 : src->len;
    *line_out = src->line;
    *len_out = llen;
    return true;
  }
}

typedef struct {
  const char* p;
  size_t len;
} CfFTok;

static bool cf_is_ws(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f';
}

static bool cf_tokenize(const char* line, size_t len, CfFTok** toks, size_t* n_toks,
                        size_t* toks_cap) {
  size_t i = 0;
  *n_toks = 0;
  while (i < len) {
    size_t start;
    while (i < len && cf_is_ws(line[i])) ++i;
    if (i >= len) break;
    start = i;
    while (i < len && !cf_is_ws(line[i])) ++i;
    if (!cfcert_grow((void**)toks, toks_cap, *n_toks + 1, sizeof(CfFTok))) return false;
    (*toks)[*n_toks].p = line + start;
    (*toks)[*n_toks].len = i - start;
    ++(*n_toks);
  }
  return true;
}

static bool cf_tok_eq(const CfFTok* tok, const char* word) {
  return cfcert_token_equals(tok->p, tok->len, word);
}

static bool cf_tok_i64(const CfFTok* tok, int64_t* out) {
  return cfcert_parse_i64(tok->p, tok->len, out);
}

static bool cf_tok_u64(const CfFTok* tok, uint64_t* out) {
  if (tok->len != 0 && tok->p[0] == '-') return false;
  return cfcert_parse_u64(tok->p, tok->len, out);
}

static void cf_set_err(char* err, size_t err_cap, const char* msg) {
  size_t i = 0;
  if (err == NULL || err_cap == 0) return;
  if (msg == NULL) msg = "";
  while (msg[i] != '\0' && i + 1 < err_cap) {
    err[i] = msg[i];
    ++i;
  }
  err[i] = '\0';
}

static void cf_set_err_line(char* err, size_t err_cap, const char* msg, uint64_t lineno) {
  if (err == NULL || err_cap == 0) return;
  (void)snprintf(err, err_cap, "%s at line %llu", msg, (unsigned long long)lineno);
}

static char* cf_dup_str(const char* s) {
  size_t n = strlen(s) + 1;
  char* out = (char*)malloc(n);
  if (out != NULL) memcpy(out, s, n);
  return out;
}

static int64_t cf_lit_var_i64(int32_t lit) { return lit < 0 ? -(int64_t)lit : (int64_t)lit; }

/* ================= v1 certificate ================= */

void cf_farkas_certificate_init(CfFarkasCertificate* cert) {
  memset(cert, 0, sizeof(*cert));
}

static void cf_farkas_row_clear(CfFarkasRow* row) {
  free(row->literals);
  memset(row, 0, sizeof(*row));
}

void cf_farkas_certificate_free(CfFarkasCertificate* cert) {
  size_t i;
  for (i = 0; i < cert->n_rows; ++i) cf_farkas_row_clear(&cert->rows[i]);
  free(cert->rows);
  free(cert->formula_id_original);
  memset(cert, 0, sizeof(*cert));
}

bool cf_farkas_bind_formula_id(CfFarkasCertificate* cert, const char* formula_id) {
  char* copy = cf_dup_str(formula_id != NULL ? formula_id : "");
  if (copy == NULL) return false;
  free(cert->formula_id_original);
  cert->formula_id_original = copy;
  cert->has_formula_id = true;
  return true;
}

bool cf_farkas_certificate_add_row(CfFarkasCertificate* cert, CfFarkasTemplate templ,
                                   const int32_t* literals, size_t n_literals,
                                   int64_t multiplier) {
  CfFarkasRow* row;
  if (!cfcert_grow((void**)&cert->rows, &cert->rows_cap, cert->n_rows + 1,
                   sizeof(CfFarkasRow)))
    return false;
  row = &cert->rows[cert->n_rows];
  memset(row, 0, sizeof(*row));
  row->templ = templ;
  row->multiplier = multiplier;
  if (n_literals != 0) {
    row->literals = (int32_t*)malloc(n_literals * sizeof(int32_t));
    if (row->literals == NULL) return false;
    memcpy(row->literals, literals, n_literals * sizeof(int32_t));
    row->n_literals = n_literals;
    row->literals_cap = n_literals;
  }
  ++cert->n_rows;
  return true;
}

bool cf_farkas_certificate_copy(CfFarkasCertificate* dst, const CfFarkasCertificate* src) {
  size_t i;
  cf_farkas_certificate_free(dst);
  if (src == NULL) return true;
  dst->has_bounds = src->has_bounds;
  dst->declared_rows = src->declared_rows;
  dst->declared_nnz = src->declared_nnz;
  dst->declared_cited = src->declared_cited;
  dst->declared_bits = src->declared_bits;
  if (src->has_formula_id) {
    if (!cf_farkas_bind_formula_id(dst, src->formula_id_original != NULL
                                          ? src->formula_id_original
                                          : "")) {
      cf_farkas_certificate_free(dst);
      return false;
    }
  }
  for (i = 0; i < src->n_rows; ++i) {
    if (!cf_farkas_certificate_add_row(dst, src->rows[i].templ, src->rows[i].literals,
                                       src->rows[i].n_literals,
                                       src->rows[i].multiplier)) {
      cf_farkas_certificate_free(dst);
      return false;
    }
  }
  return true;
}

bool cf_write_farkas_certificate(FILE* out, const CfFarkasCertificate* cert) {
  bool ok = true;
  size_t i;
  int64_t id = 0;
  ok = ok && fprintf(out, "c farkas-cert v1\n") >= 0;
  if (cert->has_formula_id)
    ok = ok && fprintf(out, "c formula_id_original %s\n",
                       cert->formula_id_original != NULL ? cert->formula_id_original : "") >= 0;
  if (cert->has_bounds)
    ok = ok && fprintf(out, "c bounds R=%llu Z=%llu D=%llu B=%llu\n",
                       (unsigned long long)cert->declared_rows,
                       (unsigned long long)cert->declared_nnz,
                       (unsigned long long)cert->declared_cited,
                       (unsigned long long)cert->declared_bits) >= 0;
  for (i = 0; i < cert->n_rows; ++i) {
    const CfFarkasRow* row = &cert->rows[i];
    size_t j;
    ok = ok && fprintf(out, "row %lld %s %s 1", (long long)id,
                       row->templ == CF_FARKAS_T1 ? "T1" : "T2",
                       row->templ == CF_FARKAS_T1 ? "ge" : "le") >= 0;
    for (j = 0; j < row->n_literals; ++j)
      ok = ok && fprintf(out, " %d", (int)row->literals[j]) >= 0;
    ok = ok && fprintf(out, "\nmult %lld %lld\n", (long long)id,
                       (long long)row->multiplier) >= 0;
    ++id;
  }
  ok = ok && fprintf(out, "end\n") >= 0;
  return ok;
}

static bool cf_parse_farkas(CfLineSource* src, CfFarkasCertificate* cert, char* err,
                            size_t err_cap) {
  CfFarkasCertificate out;
  CfI64Map row_index;
  /* mults kept in insertion order; row_index maps id -> row slot. */
  int64_t* mult_ids = NULL;
  int64_t* mult_vals = NULL;
  size_t n_mults = 0, mult_ids_cap = 0, mult_vals_cap = 0;
  CfFTok* toks = NULL;
  size_t n_toks = 0, toks_cap = 0;
  bool saw_magic = false;
  bool saw_end = false;
  uint64_t lineno = 0;
  const char* line = NULL;
  size_t line_len = 0;
  size_t i;
  memset(&row_index, 0, sizeof(row_index));
  cf_farkas_certificate_init(&out);
#define CF_FARKAS_V1_FAIL(msg_) \
  do { \
    cf_set_err_line(err, err_cap, (msg_), lineno); \
    goto v1_cleanup; \
  } while (0)
  while (cf_linesrc_next(src, &line, &line_len)) {
    ++lineno;
    if (line_len != 0 && line[line_len - 1] == '\r') --line_len;
    if (!cf_tokenize(line, line_len, &toks, &n_toks, &toks_cap))
      CF_FARKAS_V1_FAIL("out of memory");
    if (n_toks == 0) continue;
    if (cf_tok_eq(&toks[0], "c")) {
      if (n_toks >= 3 && cf_tok_eq(&toks[1], "farkas-cert")) {
        if (!cf_tok_eq(&toks[2], "v1"))
          CF_FARKAS_V1_FAIL("unsupported farkas-cert version");
        saw_magic = true;
      } else if (n_toks >= 3 && cf_tok_eq(&toks[1], "formula_id_original")) {
        char* copy = (char*)malloc(toks[2].len + 1);
        if (copy == NULL) CF_FARKAS_V1_FAIL("out of memory");
        memcpy(copy, toks[2].p, toks[2].len);
        copy[toks[2].len] = '\0';
        free(out.formula_id_original);
        out.formula_id_original = copy;
        out.has_formula_id = true;
      } else if (n_toks >= 2 && cf_tok_eq(&toks[1], "bounds")) {
        uint64_t r = 0, z = 0, d = 0, b = 0;
        bool have_r = false, have_z = false, have_d = false, have_b = false;
        for (i = 2; i < n_toks; ++i) {
          size_t eq = 0;
          bool found_eq = false;
          uint64_t value = 0;
          size_t k;
          for (k = 0; k < toks[i].len; ++k) {
            if (toks[i].p[k] == '=') {
              eq = k;
              found_eq = true;
              break;
            }
          }
          if (!found_eq) continue;
          {
            CfFTok vt;
            vt.p = toks[i].p + eq + 1;
            vt.len = toks[i].len - eq - 1;
            if (!cf_tok_u64(&vt, &value)) CF_FARKAS_V1_FAIL("bad bounds value");
          }
          if (eq == 1 && toks[i].p[0] == 'R') {
            r = value;
            have_r = true;
          } else if (eq == 1 && toks[i].p[0] == 'Z') {
            z = value;
            have_z = true;
          } else if (eq == 1 && toks[i].p[0] == 'D') {
            d = value;
            have_d = true;
          } else if (eq == 1 && toks[i].p[0] == 'B') {
            b = value;
            have_b = true;
          }
        }
        if (have_r && have_z && have_d && have_b) {
          out.has_bounds = true;
          out.declared_rows = r;
          out.declared_nnz = z;
          out.declared_cited = d;
          out.declared_bits = b;
        }
      }
      continue;
    }
    if (cf_tok_eq(&toks[0], "end")) {
      saw_end = true;
      break;
    }
    if (!saw_magic) CF_FARKAS_V1_FAIL("missing 'c farkas-cert v1' header");
    if (cf_tok_eq(&toks[0], "row")) {
      int64_t id = 0;
      CfFarkasRow row;
      int64_t rhs = 0;
      int ins;
      if (n_toks < 5 || !cf_tok_i64(&toks[1], &id)) CF_FARKAS_V1_FAIL("malformed row");
      {
        int64_t dummy = 0;
        bool exists = cf_i64map_find(&row_index, id, &dummy);
        if (exists) CF_FARKAS_V1_FAIL("duplicate row id");
      }
      memset(&row, 0, sizeof(row));
      if (cf_tok_eq(&toks[2], "T1")) {
        row.templ = CF_FARKAS_T1;
        if (!cf_tok_eq(&toks[3], "ge")) CF_FARKAS_V1_FAIL("T1 row must be ge");
      } else if (cf_tok_eq(&toks[2], "T2")) {
        row.templ = CF_FARKAS_T2;
        if (!cf_tok_eq(&toks[3], "le")) CF_FARKAS_V1_FAIL("T2 row must be le");
      } else {
        CF_FARKAS_V1_FAIL("unknown row template");
      }
      if (!cf_tok_i64(&toks[4], &rhs) || rhs != 1)
        CF_FARKAS_V1_FAIL("v1 rows must have rhs 1");
      for (i = 5; i < n_toks; ++i) {
        int64_t lit = 0;
        if (!cf_tok_i64(&toks[i], &lit) || lit == 0 || lit < (int64_t)INT32_MIN ||
            lit > (int64_t)INT32_MAX) {
          cf_farkas_row_clear(&row);
          CF_FARKAS_V1_FAIL("bad literal");
        }
        if (!cfcert_grow((void**)&row.literals, &row.literals_cap, row.n_literals + 1,
                         sizeof(int32_t))) {
          cf_farkas_row_clear(&row);
          CF_FARKAS_V1_FAIL("out of memory");
        }
        row.literals[row.n_literals++] = (int32_t)lit;
      }
      ins = cf_i64map_insert(&row_index, id, (int64_t)out.n_rows);
      if (ins < 0) {
        cf_farkas_row_clear(&row);
        CF_FARKAS_V1_FAIL("out of memory");
      }
      if (!cfcert_grow((void**)&out.rows, &out.rows_cap, out.n_rows + 1,
                       sizeof(CfFarkasRow))) {
        cf_farkas_row_clear(&row);
        CF_FARKAS_V1_FAIL("out of memory");
      }
      out.rows[out.n_rows++] = row;
      continue;
    }
    if (cf_tok_eq(&toks[0], "mult")) {
      int64_t id = 0, mult = 0;
      bool dup = false;
      if (n_toks != 3 || !cf_tok_i64(&toks[1], &id) || !cf_tok_i64(&toks[2], &mult))
        CF_FARKAS_V1_FAIL("malformed mult");
      for (i = 0; i < n_mults; ++i) {
        if (mult_ids[i] == id) dup = true;
      }
      if (dup) CF_FARKAS_V1_FAIL("duplicate mult");
      if (!cfcert_grow((void**)&mult_ids, &mult_ids_cap, n_mults + 1, sizeof(int64_t)) ||
          !cfcert_grow((void**)&mult_vals, &mult_vals_cap, n_mults + 1, sizeof(int64_t))) {
        CF_FARKAS_V1_FAIL("out of memory");
      }
      mult_ids[n_mults] = id;
      mult_vals[n_mults] = mult;
      ++n_mults;
      continue;
    }
    CF_FARKAS_V1_FAIL("unknown directive");
  }
  if (src->error) {
    cf_set_err(err, err_cap, "out of memory");
    goto v1_cleanup;
  }
  if (!saw_magic) {
    cf_set_err(err, err_cap, "missing 'c farkas-cert v1' header");
    goto v1_cleanup;
  }
  if (!saw_end) {
    cf_set_err(err, err_cap, "missing end terminator");
    goto v1_cleanup;
  }
  {
    /* Every row needs exactly one mult (missing mult is a parse error). */
    unsigned char* covered = NULL;
    size_t ridx;
    if (out.n_rows != 0) {
      covered = (unsigned char*)calloc(out.n_rows, 1);
      if (covered == NULL) {
        cf_set_err(err, err_cap, "out of memory");
        goto v1_cleanup;
      }
    }
    for (i = 0; i < n_mults; ++i) {
      int64_t idx = -1;
      if (!cf_i64map_find(&row_index, mult_ids[i], &idx)) {
        free(covered);
        cf_set_err(err, err_cap, "mult for unknown row");
        goto v1_cleanup;
      }
      out.rows[idx].multiplier = mult_vals[i];
      if (covered != NULL) covered[idx] = 1;
    }
    for (ridx = 0; ridx < out.n_rows; ++ridx) {
      if (covered == NULL || !covered[ridx]) {
        free(covered);
        cf_set_err(err, err_cap, "row without mult");
        goto v1_cleanup;
      }
    }
    free(covered);
  }
  *cert = out;
  free(toks);
  free(mult_ids);
  free(mult_vals);
  cf_i64map_clear(&row_index);
  return true;
v1_cleanup:
  free(toks);
  free(mult_ids);
  free(mult_vals);
  cf_i64map_clear(&row_index);
  cf_farkas_certificate_free(&out);
  cf_farkas_certificate_init(cert);
  return false;
#undef CF_FARKAS_V1_FAIL
}

bool cf_parse_farkas_certificate(FILE* input, CfFarkasCertificate* cert, char* err,
                                 size_t err_cap) {
  CfLineSource src;
  bool ok;
  cf_linesrc_init_file(&src, input);
  ok = cf_parse_farkas(&src, cert, err, err_cap);
  cf_linesrc_clear(&src);
  return ok;
}

bool cf_parse_farkas_certificate_text(const char* text, size_t len,
                                      CfFarkasCertificate* cert, char* err, size_t err_cap) {
  CfLineSource src;
  bool ok;
  cf_linesrc_init_text(&src, text, len);
  ok = cf_parse_farkas(&src, cert, err, err_cap);
  cf_linesrc_clear(&src);
  return ok;
}

static void cf_farkas_result_set_message(CfFarkasCheckResult* result, const char* msg) {
  (void)snprintf(result->message, sizeof(result->message), "%s", msg != NULL ? msg : "");
}

CfFarkasCheckResult cf_check_farkas(const CfCnf* cnf, const CfFarkasCertificate* cert,
                                    const char* expected_formula_id) {
  CfFarkasCheckResult result;
  CfClauseIndex clause_index;
  CfBinSet binset;
  CfCoeffMap coeff;
  CfI128 constant;
  CfI128 rhs_agg;
  uint64_t cited = 0, nnz = 0, bits = 0;
  int32_t* scratch = NULL;
  size_t scratch_cap = 0;
  size_t i;
  memset(&result, 0, sizeof(result));
  memset(&clause_index, 0, sizeof(clause_index));
  memset(&binset, 0, sizeof(binset));
  memset(&coeff, 0, sizeof(coeff));
  memset(&constant, 0, sizeof(constant));
  memset(&rhs_agg, 0, sizeof(rhs_agg));
  if (cert != NULL && cert->has_formula_id && cert->formula_id_original != NULL) {
    (void)snprintf(result.formula_id_original, sizeof(result.formula_id_original), "%s",
                   cert->formula_id_original);
  }
#define CF_FARKAS_FAIL(msg_) \
  do { \
    result.ok = false; \
    result.refuted = false; \
    cf_farkas_result_set_message(&result, (msg_)); \
    goto farkas_done; \
  } while (0)
  if (expected_formula_id != NULL && expected_formula_id[0] != '\0') {
    if (cert == NULL || !cert->has_formula_id) CF_FARKAS_FAIL("certificate has no formula_id_original");
    if (cert->formula_id_original == NULL ||
        strcmp(cert->formula_id_original, expected_formula_id) != 0)
      CF_FARKAS_FAIL("formula_id_original mismatch");
  }
  if (cert == NULL || cert->n_rows == 0) CF_FARKAS_FAIL("empty certificate");
  if ((uint64_t)cert->n_rows > CF_MAX_FARKAS_ROWS) CF_FARKAS_FAIL("cap_exceeded rows");
  if (cnf == NULL) CF_FARKAS_FAIL("out of memory");
  if (!cf_clause_index_build(cnf, &clause_index) || !cf_binset_build(cnf, &binset))
    CF_FARKAS_FAIL("out of memory");
  for (i = 0; i < cert->n_rows; ++i) {
    const CfFarkasRow* row = &cert->rows[i];
    size_t size = row->n_literals;
    uint64_t row_bits, row_cited = 0, neg_count = 0;
    CfI128 mult;
    size_t j;
    if (row->templ == CF_FARKAS_T1 && size < 1) CF_FARKAS_FAIL("T1 row is empty");
    if (row->templ == CF_FARKAS_T2 && size < 2)
      CF_FARKAS_FAIL("T2 row needs at least 2 literals");
    if (row->multiplier == 0) CF_FARKAS_FAIL("zero multiplier");
    if (row->templ == CF_FARKAS_T1 && row->multiplier < 0)
      CF_FARKAS_FAIL("multiplier sign invalid for T1 (ge) row");
    if (row->templ == CF_FARKAS_T2 && row->multiplier > 0)
      CF_FARKAS_FAIL("multiplier sign invalid for T2 (le) row");
    row_bits = cf_abs_bit_length(row->multiplier);
    if (row_bits > bits) bits = row_bits;
    if (row_bits > CF_MAX_FARKAS_MULT_BITS) CF_FARKAS_FAIL("cap_exceeded multiplier bits");
    {
      int vrc = cf_row_var_check(row->literals, size);
      if (vrc == 2) CF_FARKAS_FAIL("zero literal in row");
      if (vrc == 0) CF_FARKAS_FAIL("repeated variable in row");
      if (vrc < 0) CF_FARKAS_FAIL("out of memory");
    }
    if (row->templ == CF_FARKAS_T1) {
      row_cited = (uint64_t)size;
    } else {
      if (size > 0 && (uint64_t)(size - 1) > UINT64_MAX / (uint64_t)size)
        CF_FARKAS_FAIL("cap_exceeded D");
      row_cited = (uint64_t)size * (uint64_t)(size - 1);
    }
    if (row_cited > CF_MAX_FARKAS_D || cited > CF_MAX_FARKAS_D - row_cited)
      CF_FARKAS_FAIL("cap_exceeded D");
    cited += row_cited;
    nnz += (uint64_t)size;
    if (nnz > CF_MAX_FARKAS_Z) CF_FARKAS_FAIL("cap_exceeded Z");
    if ((uint64_t)size > CF_MAX_FARKAS_Z) CF_FARKAS_FAIL("cap_exceeded Z");
    if (row->templ == CF_FARKAS_T1) {
      int present = cf_clause_index_contains(&clause_index, row->literals, size,
                                             &scratch, &scratch_cap);
      if (present < 0) CF_FARKAS_FAIL("out of memory");
      if (!present) CF_FARKAS_FAIL("T1 row is not a clause of the CNF");
    } else {
      if (cf_missing_pairs(row->literals, size, &binset) != 0)
        CF_FARKAS_FAIL("T2 row has a missing pair clause");
    }
    mult = cf_i128_from_i64(row->multiplier);
    for (j = 0; j < size; ++j) {
      int32_t lit = row->literals[j];
      int64_t var = cf_lit_var_i64(lit);
      CfCoeffEntry* slot;
      CfI128 delta;
      if (var > (int64_t)INT32_MAX) CF_FARKAS_FAIL("out of memory");
      slot = cf_coeffmap_get_or_insert(&coeff, (int32_t)var);
      if (slot == NULL) CF_FARKAS_FAIL("out of memory");
      delta = lit > 0 ? mult : cf_i128_neg(mult);
      if (!cf_add128(&slot->val, &delta)) CF_FARKAS_FAIL("exact accumulation overflow");
      if (lit < 0) ++neg_count;
    }
    {
      CfI128 const_delta;
      if (!cf_i128_from_mul_i64_u64(row->multiplier, neg_count, &const_delta) ||
          !cf_add128(&constant, &const_delta) || !cf_add128(&rhs_agg, &mult))
        CF_FARKAS_FAIL("exact accumulation overflow");
    }
  }
  result.rows = cert->n_rows;
  result.cited = cited;
  result.nnz = nnz;
  result.bits = bits;
  {
    uint64_t words = (bits + 63) / 64;
    result.work = cited + nnz * words;
  }
  if (cert->has_bounds &&
      (cert->declared_rows != result.rows || cert->declared_nnz != nnz ||
       cert->declared_cited != cited || cert->declared_bits != bits))
    CF_FARKAS_FAIL("declared bounds mismatch");
  for (i = 0; i < coeff.n; ++i) {
    if (!cf_i128_is_zero(&coeff.entries[i].val)) {
      (void)snprintf(result.message, sizeof(result.message),
                     "nonzero aggregated coefficient for var %d", (int)coeff.entries[i].var);
      result.ok = false;
      result.refuted = false;
      goto farkas_done;
    }
  }
  if (!cf_i128_greater(&rhs_agg, &constant)) CF_FARKAS_FAIL("no contradiction (margin <= 0)");
  {
    uint64_t lo = rhs_agg.lo - constant.lo;
    uint64_t borrow = lo > rhs_agg.lo ? 1 : 0;
    uint64_t hi = (uint64_t)rhs_agg.hi - (uint64_t)constant.hi - borrow;
    result.margin =
        (hi != 0 || lo > (uint64_t)INT64_MAX) ? INT64_MAX : (int64_t)lo;
  }
  result.ok = true;
  result.refuted = true;
  cf_farkas_result_set_message(&result, "partition Farkas refutation verified");
farkas_done:
  cfp_free(scratch); /* cfcert_grow-grown (see pairing note at top) */
  cf_coeffmap_clear(&coeff);
  cf_clause_index_clear(&clause_index);
  cf_binset_clear(&binset);
  return result;
#undef CF_FARKAS_FAIL
}

CfFarkasCheckResult cf_check_farkas_file(const CfCnf* cnf, FILE* cert_text_input,
                                         const char* expected_formula_id) {
  CfFarkasCertificate cert;
  CfFarkasCheckResult result;
  char error[256];
  cf_farkas_certificate_init(&cert);
  memset(&result, 0, sizeof(result));
  error[0] = '\0';
  if (!cf_parse_farkas_certificate(cert_text_input, &cert, error, sizeof(error))) {
    result.ok = false;
    result.refuted = false;
    (void)snprintf(result.message, sizeof(result.message), "parse error: %.242s", error);
    return result;
  }
  result = cf_check_farkas(cnf, &cert, expected_formula_id);
  cf_farkas_certificate_free(&cert);
  return result;
}

CfFarkasCheckResult cf_check_farkas_text(const CfCnf* cnf, const char* text, size_t len,
                                         const char* expected_formula_id) {
  CfFarkasCertificate cert;
  CfFarkasCheckResult result;
  char error[256];
  cf_farkas_certificate_init(&cert);
  memset(&result, 0, sizeof(result));
  error[0] = '\0';
  if (!cf_parse_farkas_certificate_text(text, len, &cert, error, sizeof(error))) {
    result.ok = false;
    result.refuted = false;
    (void)snprintf(result.message, sizeof(result.message), "parse error: %.242s", error);
    return result;
  }
  result = cf_check_farkas(cnf, &cert, expected_formula_id);
  cf_farkas_certificate_free(&cert);
  return result;
}

/* ================= literal-vector / group-list helpers ================= */

typedef struct {
  int32_t* lits;
  size_t n;
  size_t cap;
} CfLitVec;

static void cf_litvec_clear(CfLitVec* v) {
  cfp_free(v->lits); /* cfcert_grow-grown */
  memset(v, 0, sizeof(*v));
}

static bool cf_litvec_push(CfLitVec* v, int32_t lit) {
  if (!cfcert_grow((void**)&v->lits, &v->cap, v->n + 1, sizeof(int32_t))) return false;
  v->lits[v->n++] = lit;
  return true;
}

static bool cf_litvec_push_copy(CfLitVec* v, const int32_t* lits, size_t n) {
  if (n == 0) return true;
  if (!cfcert_grow((void**)&v->lits, &v->cap, v->n + n, sizeof(int32_t))) return false;
  memcpy(v->lits + v->n, lits, n * sizeof(int32_t));
  v->n += n;
  return true;
}

typedef struct {
  CfLitVec* groups;
  size_t n;
  size_t cap;
} CfGroupList;

static void cf_grouplist_clear(CfGroupList* list) {
  size_t i;
  for (i = 0; i < list->n; ++i) cf_litvec_clear(&list->groups[i]);
  cfp_free(list->groups); /* cfcert_grow-grown */
  memset(list, 0, sizeof(*list));
}

static bool cf_grouplist_push_copy(CfGroupList* list, const int32_t* lits, size_t n) {
  CfLitVec group;
  memset(&group, 0, sizeof(group));
  if (!cf_litvec_push_copy(&group, lits, n)) {
    cf_litvec_clear(&group);
    return false;
  }
  if (!cfcert_grow((void**)&list->groups, &list->cap, list->n + 1, sizeof(CfLitVec))) {
    cf_litvec_clear(&group);
    return false;
  }
  list->groups[list->n++] = group;
  return true;
}

static bool cf_grouplist_to_cnf(const CfGroupList* list, CfCnf* out) {
  const int32_t** ptrs = NULL;
  size_t* lens = NULL;
  size_t i;
  bool ok;
  if (list->n != 0) {
    ptrs = (const int32_t**)malloc(list->n * sizeof(int32_t*));
    lens = (size_t*)malloc(list->n * sizeof(size_t));
    if (ptrs == NULL || lens == NULL) {
      free(ptrs);
      free(lens);
      cf_cnf_init(out);
      return false;
    }
    for (i = 0; i < list->n; ++i) {
      ptrs[i] = list->groups[i].lits;
      lens[i] = list->groups[i].n;
    }
  }
  ok = cf_cnf_from_clauses((const int32_t* const*)ptrs, lens, list->n, -1, out);
  free(ptrs);
  free(lens);
  return ok;
}

static bool cf_grouplist_concat(const CfGroupList* list, int32_t** out, size_t* out_n) {
  size_t total = 0, fill = 0, i;
  int32_t* arr;
  for (i = 0; i < list->n; ++i) total += list->groups[i].n;
  arr = (int32_t*)malloc((total != 0 ? total : 1) * sizeof(int32_t));
  if (arr == NULL) return false;
  for (i = 0; i < list->n; ++i) {
    if (list->groups[i].n != 0)
      memcpy(arr + fill, list->groups[i].lits, list->groups[i].n * sizeof(int32_t));
    fill += list->groups[i].n;
  }
  *out = arr;
  *out_n = total;
  return true;
}

static bool cf_group_complete(const int32_t* lits, size_t n, const CfBinSet* binset) {
  return n >= 2 && cf_missing_pairs(lits, n, binset) == 0;
}

/* Exact partition test: groups nonempty, every group size >= 2, and
 * the concatenation sorted equals the sorted universe. */
static bool cf_partitions_universe(const CfGroupList* list, const int32_t* universe_sorted,
                                   size_t universe_n) {
  int32_t* concat = NULL;
  size_t concat_n = 0, i;
  bool ok = false;
  if (list->n == 0) return false;
  for (i = 0; i < list->n; ++i) {
    if (list->groups[i].n < 2) return false;
  }
  if (!cf_grouplist_concat(list, &concat, &concat_n)) return false;
  if (concat_n != universe_n) goto done;
  qsort(concat, concat_n, sizeof(int32_t), cfcert_cmp_i32);
  ok = universe_n == 0 ||
       memcmp(concat, universe_sorted, universe_n * sizeof(int32_t)) == 0;
done:
  free(concat);
  return ok;
}

/* Primary family: max-width clauses, all-positive > mixed >
 * all-negative. 1 = ok (*out owns the chosen family), -1 = OOM. */
static int cf_primary_family(const CfCnf* cnf, CfGroupList* out, size_t* max_width_out) {
  CfGroupList allpos, mixed, allneg;
  size_t max_width = 0, i;
  memset(&allpos, 0, sizeof(allpos));
  memset(&mixed, 0, sizeof(mixed));
  memset(&allneg, 0, sizeof(allneg));
  memset(out, 0, sizeof(*out));
  for (i = 0; i < cnf->nclauses; ++i) {
    size_t clen = 0;
    (void)cf_cnf_clause(cnf, i, &clen);
    if (clen > max_width) max_width = clen;
  }
  *max_width_out = max_width;
  if (max_width == 0) return 1;
  for (i = 0; i < cnf->nclauses; ++i) {
    size_t clen = 0, j;
    const int32_t* clause = cf_cnf_clause(cnf, i, &clen);
    bool pos = false, neg = false;
    CfGroupList* fam;
    if (clen != max_width) continue;
    for (j = 0; j < clen; ++j) {
      if (clause[j] > 0)
        pos = true;
      else
        neg = true;
    }
    fam = (pos && !neg) ? &allpos : (neg && !pos) ? &allneg : &mixed;
    if (!cf_grouplist_push_copy(fam, clause, clen)) {
      cf_grouplist_clear(&allpos);
      cf_grouplist_clear(&mixed);
      cf_grouplist_clear(&allneg);
      return -1;
    }
  }
  if (allpos.n != 0) {
    *out = allpos;
    cf_grouplist_clear(&mixed);
    cf_grouplist_clear(&allneg);
  } else if (mixed.n != 0) {
    *out = mixed;
    cf_grouplist_clear(&allpos);
    cf_grouplist_clear(&allneg);
  } else {
    *out = allneg;
    cf_grouplist_clear(&allpos);
    cf_grouplist_clear(&mixed);
  }
  return 1;
}

/* Per-group repeated-variable test on abs() values (0 counts as a
 * var, exactly as the upstream unordered_set of abs(lit)). */
static bool cf_group_has_repeated_var(const int32_t* lits, size_t n, bool* oom_out) {
  int64_t* vars = NULL;
  size_t i;
  bool dup = false;
  *oom_out = false;
  if (n < 2) return false;
  vars = (int64_t*)malloc(n * sizeof(int64_t));
  if (vars == NULL) {
    *oom_out = true;
    return false;
  }
  for (i = 0; i < n; ++i) vars[i] = lits[i] < 0 ? -(int64_t)lits[i] : (int64_t)lits[i];
  /* insertion sort: group widths are clause widths in practice */
  for (i = 1; i < n; ++i) {
    int64_t key = vars[i];
    size_t j = i;
    while (j > 0 && vars[j - 1] > key) {
      vars[j] = vars[j - 1];
      --j;
    }
    vars[j] = key;
  }
  for (i = 1; i < n; ++i) {
    if (vars[i] == vars[i - 1]) dup = true;
  }
  free(vars);
  return dup;
}

static bool cf_sorted_has_adjacent_dup(const int32_t* sorted, size_t n) {
  size_t i;
  for (i = 1; i < n; ++i) {
    if (sorted[i] == sorted[i - 1]) return true;
  }
  return false;
}

/* Literal-graph adjacency over a literal universe. */
typedef struct {
  int32_t* nbrs;
  size_t n;
  size_t cap;
} CfAdjList;

static void cf_adjlist_clear_all(CfAdjList* adj, size_t n) {
  size_t i;
  if (adj == NULL) return;
  for (i = 0; i < n; ++i) free(adj[i].nbrs);
  free(adj);
}

static bool cf_adj_push(CfAdjList* adj, int32_t v) {
  if (!cfcert_grow((void**)&adj->nbrs, &adj->cap, adj->n + 1, sizeof(int32_t)))
    return false;
  adj->nbrs[adj->n++] = v;
  return true;
}

/* Builds lit_index (lit -> position), adjacency in CNF clause order,
 * and optionally the edge endpoint arrays. 1 = ok, -1 = OOM. */
static int cf_build_literal_graph(const CfCnf* cnf, const int32_t* primary_lits,
                                  size_t n_lits, CfAdjList** adj_out, CfI64Map* lit_index,
                                  int32_t** edge_a, int32_t** edge_b, size_t* n_edges_out) {
  CfAdjList* adj = NULL;
  int32_t* ea = NULL;
  int32_t* eb = NULL;
  size_t n_edges = 0, ea_cap = 0, eb_cap = 0, i;
  memset(lit_index, 0, sizeof(*lit_index));
  *adj_out = NULL;
  if (edge_a != NULL) *edge_a = NULL;
  if (edge_b != NULL) *edge_b = NULL;
  if (n_edges_out != NULL) *n_edges_out = 0;
  adj = (CfAdjList*)calloc(n_lits != 0 ? n_lits : 1, sizeof(CfAdjList));
  if (adj == NULL) return -1;
  for (i = 0; i < n_lits; ++i) {
    int ins = cf_i64map_insert(lit_index, (int64_t)primary_lits[i], (int64_t)i);
    if (ins < 0) {
      cf_adjlist_clear_all(adj, n_lits);
      return -1;
    }
  }
  for (i = 0; i < cnf->nclauses; ++i) {
    size_t clen = 0;
    const int32_t* clause = cf_cnf_clause(cnf, i, &clen);
    int64_t ia = -1, ib = -1, a, b;
    if (clen != 2) continue;
    a = -(int64_t)clause[0];
    b = -(int64_t)clause[1];
    if (!cf_i64map_find(lit_index, a, &ia) || !cf_i64map_find(lit_index, b, &ib)) continue;
    if (ia == ib) continue;
    if (!cf_adj_push(&adj[ia], (int32_t)ib) || !cf_adj_push(&adj[ib], (int32_t)ia)) {
      cf_adjlist_clear_all(adj, n_lits);
      free(ea);
      free(eb);
      return -1;
    }
    if (edge_a != NULL) {
      if (!cfcert_grow((void**)&ea, &ea_cap, n_edges + 1, sizeof(int32_t)) ||
          !cfcert_grow((void**)&eb, &eb_cap, n_edges + 1, sizeof(int32_t))) {
        cf_adjlist_clear_all(adj, n_lits);
        free(ea);
        free(eb);
        return -1;
      }
      ea[n_edges] = (int32_t)ia;
      eb[n_edges] = (int32_t)ib;
      ++n_edges;
    }
  }
  *adj_out = adj;
  if (edge_a != NULL) *edge_a = ea;
  if (edge_b != NULL) *edge_b = eb;
  if (n_edges_out != NULL) *n_edges_out = n_edges;
  return 1;
}

/* ================= Bron-Kerbosch (Tomita, pivot) ================= */

typedef struct {
  int n;
  size_t words;
  uint64_t* adj; /* n x words bitsets */
  CfFarkasLimits limits;
  uint64_t work;
  bool truncated;
  char reason[64];
  CfLitVec* cliques;
  size_t n_cliques;
  size_t cliques_cap;
  bool oom;
} CfBk;

static void cf_bk_clear(CfBk* bk) {
  size_t i;
  free(bk->adj);
  for (i = 0; i < bk->n_cliques; ++i) cf_litvec_clear(&bk->cliques[i]);
  free(bk->cliques);
  memset(bk, 0, sizeof(*bk));
}

static bool cf_bk_init(CfBk* bk, int n, const int32_t* edge_a, const int32_t* edge_b,
                       size_t n_edges, const CfFarkasLimits* limits) {
  size_t i;
  memset(bk, 0, sizeof(*bk));
  bk->n = n;
  bk->words = (size_t)((n + 63) / 64);
  bk->limits = *limits;
  if (n > 0) {
    bk->adj =
        (uint64_t*)calloc((size_t)n * bk->words, sizeof(uint64_t));
    if (bk->adj == NULL) return false;
    for (i = 0; i < n_edges; ++i) {
      int a = edge_a[i], b = edge_b[i];
      bk->adj[(size_t)a * bk->words + (size_t)(b / 64)] |= (uint64_t)1 << (b % 64);
      bk->adj[(size_t)b * bk->words + (size_t)(a / 64)] |= (uint64_t)1 << (a % 64);
    }
  }
  return true;
}

static bool cf_bk_charge(CfBk* bk, uint64_t amount) {
  bk->work += amount;
  if (bk->work > bk->limits.max_bk_work) {
    bk->truncated = true;
    (void)snprintf(bk->reason, sizeof(bk->reason), "%s", "cap_bk_work");
    return false;
  }
  return true;
}

static bool cf_bk_test_bit(const uint64_t* set, int v) {
  return ((set[v / 64] >> (v % 64)) & 1u) != 0;
}

static unsigned cf_popcount64(uint64_t v) {
  v = v - ((v >> 1) & (uint64_t)0x5555555555555555ULL);
  v = (v & (uint64_t)0x3333333333333333ULL) + ((v >> 2) & (uint64_t)0x3333333333333333ULL);
  v = (v + (v >> 4)) & (uint64_t)0x0f0f0f0f0f0f0f0fULL;
  return (unsigned)((v * (uint64_t)0x0101010101010101ULL) >> 56);
}

static size_t cf_bk_popcount_intersect(const CfBk* bk, const uint64_t* p, int v) {
  size_t total = 0, w;
  const uint64_t* row = &bk->adj[(size_t)v * bk->words];
  for (w = 0; w < bk->words; ++w) total += cf_popcount64(p[w] & row[w]);
  return total;
}

static uint64_t* cf_bk_intersect(const CfBk* bk, const uint64_t* set, int v) {
  uint64_t* out = (uint64_t*)malloc((bk->words != 0 ? bk->words : 1) * sizeof(uint64_t));
  const uint64_t* row;
  size_t w;
  if (out == NULL) return NULL;
  row = &bk->adj[(size_t)v * bk->words];
  for (w = 0; w < bk->words; ++w) out[w] = set[w] & row[w];
  return out;
}

static void cf_bk_expand(CfBk* bk, CfLitVec* r, uint64_t* p, uint64_t* x) {
  bool p_empty = true, x_empty = true;
  int pivot = -1;
  size_t best = 0, w;
  int32_t* candidates = NULL;
  size_t n_cand = 0, cand_cap = 0;
  int v;
  if (bk->truncated) {
    free(p);
    free(x);
    return;
  }
  if (!cf_bk_charge(bk, 1)) {
    free(p);
    free(x);
    return;
  }
  for (w = 0; w < bk->words; ++w) {
    p_empty = p_empty && p[w] == 0;
    x_empty = x_empty && x[w] == 0;
  }
  if (p_empty && x_empty) {
    if (r->n > bk->limits.max_clique_size) {
      bk->truncated = true;
      (void)snprintf(bk->reason, sizeof(bk->reason), "%s", "cap_clique_size");
    } else {
      CfLitVec clique;
      memset(&clique, 0, sizeof(clique));
      if (!cf_litvec_push_copy(&clique, r->lits, r->n) ||
          !cfcert_grow((void**)&bk->cliques, &bk->cliques_cap, bk->n_cliques + 1,
                       sizeof(CfLitVec))) {
        cf_litvec_clear(&clique);
        bk->oom = true;
        bk->truncated = true;
        (void)snprintf(bk->reason, sizeof(bk->reason), "%s", "out of memory");
      } else {
        bk->cliques[bk->n_cliques++] = clique;
        if (bk->n_cliques > bk->limits.max_bk_cliques) {
          bk->truncated = true;
          (void)snprintf(bk->reason, sizeof(bk->reason), "%s", "cap_bk_cliques");
        }
      }
    }
    free(p);
    free(x);
    return;
  }
  for (v = 0; v < bk->n; ++v) {
    size_t deg;
    if (!cf_bk_test_bit(p, v) && !cf_bk_test_bit(x, v)) continue;
    deg = cf_bk_popcount_intersect(bk, p, v);
    if (pivot < 0 || deg > best) {
      pivot = v;
      best = deg;
    }
  }
  for (v = 0; v < bk->n; ++v) {
    bool in_pivot_row =
        pivot >= 0 &&
        ((bk->adj[(size_t)pivot * bk->words + (size_t)(v / 64)] >> (v % 64)) & 1u) != 0;
    if (cf_bk_test_bit(p, v) && !in_pivot_row) {
      if (!cfcert_grow((void**)&candidates, &cand_cap, n_cand + 1, sizeof(int32_t))) {
        bk->oom = true;
        bk->truncated = true;
        (void)snprintf(bk->reason, sizeof(bk->reason), "%s", "out of memory");
        goto expand_done;
      }
      candidates[n_cand++] = v;
    }
  }
  if (!cf_bk_charge(bk, (uint64_t)bk->words)) goto expand_done;
  {
    size_t ci;
    for (ci = 0; ci < n_cand; ++ci) {
      uint64_t* new_p;
      uint64_t* new_x;
      if (bk->truncated) break;
      v = (int)candidates[ci];
      new_p = cf_bk_intersect(bk, p, v);
      new_x = cf_bk_intersect(bk, x, v);
      if (new_p == NULL || new_x == NULL) {
        free(new_p);
        free(new_x);
        bk->oom = true;
        bk->truncated = true;
        (void)snprintf(bk->reason, sizeof(bk->reason), "%s", "out of memory");
        break;
      }
      if (!cf_bk_charge(bk, 2 * (uint64_t)bk->words)) {
        free(new_p);
        free(new_x);
        break;
      }
      if (!cf_litvec_push(r, v)) {
        free(new_p);
        free(new_x);
        bk->oom = true;
        bk->truncated = true;
        (void)snprintf(bk->reason, sizeof(bk->reason), "%s", "out of memory");
        break;
      }
      cf_bk_expand(bk, r, new_p, new_x);
      r->n -= 1;
      p[v / 64] &= ~((uint64_t)1 << (v % 64));
      ++bk->work;
      x[v / 64] |= (uint64_t)1 << (v % 64);
    }
  }
expand_done:
  free(candidates);
  free(p);
  free(x);
}

static bool cf_bk_run(CfBk* bk) {
  uint64_t* p = NULL;
  uint64_t* x = NULL;
  CfLitVec r;
  size_t w;
  if (bk->words != 0) {
    p = (uint64_t*)malloc(bk->words * sizeof(uint64_t));
    x = (uint64_t*)calloc(bk->words, sizeof(uint64_t));
    if (p == NULL || x == NULL) {
      free(p);
      free(x);
      bk->oom = true;
      bk->truncated = true;
      (void)snprintf(bk->reason, sizeof(bk->reason), "%s", "out of memory");
      return false;
    }
    for (w = 0; w < bk->words; ++w) p[w] = ~(uint64_t)0;
    if (bk->n % 64) p[bk->words - 1] = ((uint64_t)1 << (bk->n % 64)) - 1;
  } else {
    p = (uint64_t*)calloc(1, sizeof(uint64_t));
    x = (uint64_t*)calloc(1, sizeof(uint64_t));
    if (p == NULL || x == NULL) {
      free(p);
      free(x);
      return false;
    }
  }
  memset(&r, 0, sizeof(r));
  cf_bk_expand(bk, &r, p, x);
  cf_litvec_clear(&r);
  return !bk->oom;
}

/* ================= max-clique seed fallback (S1 control 0b) =================
 * Sub-universe partition cores (a subset of the primary ALO groups whose
 * union admits FEWER AMO cliques) are invisible to the whole-universe
 * channels below - including a raised-cap Bron-Kerbosch enumeration,
 * which completes and abstains no_partition on the adv_gc family. This
 * fallback instead searches for one large clique of the literal graph
 * (the adjacency bitsets built for BK above), then seed-assembles: the
 * primary groups intersecting the clique become the T1 rows and a
 * greedy first-fit clique cover of their union the T2 rows. The first
 * greedy-seeded clique that assembles to k>m wins (find-first); if no
 * greedy clique assembles, a bounded Tomita MCS max-clique search
 * (colour bound, greedy lower bound as the initial best) supplies one
 * more seed. Every candidate is re-verified with the exact checker
 * (cf_check_farkas) before REFUTED is returned, so soundness never
 * depends on the search. All phases charge one shared bounded work
 * budget and abort to the caller's original abstain reason.
 * The ALO-subset branch-and-bound prototype (S1 proper) is NOT
 * implemented: on the adv_gc family (n50/n100/n200/n300) the seed finds
 * the same cores the prototype found (Step-0 evidence, farkas-seed
 * report). Revisit trigger: a family-shaped instance where seed
 * assembly fails but a counting-core search succeeds within bounds. */

#define CF_SEED_WORK_CAP ((uint64_t)20000000)
#define CF_SEED_NODE_CAP ((uint64_t)200000)
#define CF_SEED_GREEDY_SEEDS ((size_t)256)
#define CF_SEED_MAX_ASSEMBLY_LITS ((size_t)200000)

typedef struct {
  const CfBk* bk;
  uint64_t work;
  uint64_t work_cap;
  uint64_t nodes;
  uint64_t node_cap;
  bool aborted;
  bool oom;
  int32_t* best;
  size_t best_n;
  size_t best_cap;
} CfSeedCtx;

static bool cf_seed_charge(CfSeedCtx* ctx, uint64_t amount) {
  if (ctx->aborted) return false;
  if (amount > ctx->work_cap || ctx->work > ctx->work_cap - amount) {
    ctx->aborted = true;
    return false;
  }
  ctx->work += amount;
  return true;
}

static bool cf_seed_adjacent(const CfBk* bk, int a, int b) {
  return ((bk->adj[(size_t)a * bk->words + (size_t)(b / 64)] >> (b % 64)) & 1u) != 0;
}

static bool cf_seed_remember_best(CfSeedCtx* ctx, const int32_t* clique, size_t n) {
  if (n <= ctx->best_n) return true;
  if (!cfcert_grow((void**)&ctx->best, &ctx->best_cap, n, sizeof(int32_t))) {
    ctx->oom = true;
    return false;
  }
  memcpy(ctx->best, clique, n * sizeof(int32_t));
  ctx->best_n = n;
  return true;
}

/* Greedy maximal clique grown from seed: repeatedly add the candidate
 * with the most neighbours inside the candidate set (tie: smallest
 * vertex index), intersecting candidates with its adjacency row. */
static bool cf_seed_greedy(CfSeedCtx* ctx, int seed, CfLitVec* clique) {
  const CfBk* bk = ctx->bk;
  size_t words = bk->words;
  uint64_t* candbits = NULL;
  int32_t* cand = NULL;
  size_t n_cand = 0, cand_cap = 0;
  int32_t* next = NULL;
  size_t n_next = 0, next_cap = 0;
  bool ok = false;
  int v;
  memset(clique, 0, sizeof(*clique));
  if (words == 0) return false;
  candbits = (uint64_t*)malloc(words * sizeof(uint64_t));
  if (candbits == NULL) {
    ctx->oom = true;
    return false;
  }
  memcpy(candbits, &bk->adj[(size_t)seed * words], words * sizeof(uint64_t));
  if (!cf_seed_charge(ctx, words)) goto greedy_done;
  if (!cf_seed_charge(ctx, (uint64_t)bk->n)) goto greedy_done;
  for (v = 0; v < bk->n; ++v) {
    if (cf_seed_adjacent(bk, seed, v)) {
      if (!cfcert_grow((void**)&cand, &cand_cap, n_cand + 1, sizeof(int32_t))) {
        ctx->oom = true;
        goto greedy_done;
      }
      cand[n_cand++] = v;
    }
  }
  if (!cf_litvec_push(clique, seed)) {
    ctx->oom = true;
    goto greedy_done;
  }
  while (n_cand != 0) {
    int32_t bestv = -1;
    size_t best_score = 0, ci, w;
    for (ci = 0; ci < n_cand; ++ci) {
      int32_t u = cand[ci];
      size_t score = 0;
      if (!cf_seed_charge(ctx, (uint64_t)words)) goto greedy_done;
      for (w = 0; w < words; ++w)
        score += cf_popcount64(candbits[w] & bk->adj[(size_t)u * words + w]);
      if (bestv < 0 || score > best_score || (score == best_score && u < bestv)) {
        bestv = u;
        best_score = score;
      }
    }
    if (bestv < 0) break;
    if (!cf_litvec_push(clique, bestv)) {
      ctx->oom = true;
      goto greedy_done;
    }
    if (!cf_seed_charge(ctx, (uint64_t)n_cand + words)) goto greedy_done;
    n_next = 0;
    for (ci = 0; ci < n_cand; ++ci) {
      int32_t u = cand[ci];
      if (u != bestv && cf_seed_adjacent(bk, bestv, u)) {
        if (!cfcert_grow((void**)&next, &next_cap, n_next + 1, sizeof(int32_t))) {
          ctx->oom = true;
          goto greedy_done;
        }
        next[n_next++] = u;
      }
    }
    for (w = 0; w < words; ++w) candbits[w] &= bk->adj[(size_t)bestv * words + w];
    /* swap cand/next buffers; the old candidate buffer is refilled next round */
    {
      int32_t* tmp_lits = cand;
      size_t tmp_cap = cand_cap;
      cand = next;
      cand_cap = next_cap;
      n_cand = n_next;
      next = tmp_lits;
      next_cap = tmp_cap;
      n_next = 0;
    }
  }
  ok = true;
greedy_done:
  free(candbits);
  free(cand);
  free(next);
  if (!ok) cf_litvec_clear(clique);
  return ok;
}

/* Seed assembly for one clique: distinct primary groups touched become
 * T1 rows; a first-fit clique cover of their union (primary order)
 * becomes T2 rows. Accepted only if m < k, every AMO class has size
 * >= 2 and is pair-complete, and the exact checker verifies the
 * assembled certificate. On success det owns the emitted groups/cert. */
static bool cf_seed_assemble(CfSeedCtx* ctx, const CfCnf* cnf,
                             const CfGroupList* primary,
                             const int32_t* primary_lits,
                             const CfI64Map* lit_index, const CfBinSet* binset,
                             const int32_t* group_of, const int32_t* clique,
                             size_t clique_n, CfFarkasDetection* det) {
  CfLitVec sel;
  CfLitVec upos;
  CfGroupList cls_pos;
  CfGroupList alo_list;
  CfGroupList amo_list;
  CfCnf alo_cnf, amo_cnf;
  CfFarkasCertificate cert;
  bool success = false;
  bool transferred = false;
  size_t i, k, m, u_n = 0;
  memset(&sel, 0, sizeof(sel));
  memset(&upos, 0, sizeof(upos));
  memset(&cls_pos, 0, sizeof(cls_pos));
  memset(&alo_list, 0, sizeof(alo_list));
  memset(&amo_list, 0, sizeof(amo_list));
  cf_cnf_init(&alo_cnf);
  cf_cnf_init(&amo_cnf);
  cf_farkas_certificate_init(&cert);
  for (i = 0; i < clique_n; ++i) {
    if (!cf_seed_charge(ctx, 1)) goto assemble_done;
    if (!cf_litvec_push(&sel, group_of[clique[i]])) {
      ctx->oom = true;
      goto assemble_done;
    }
  }
  if (sel.n > 1) qsort(sel.lits, sel.n, sizeof(int32_t), cfcert_cmp_i32);
  {
    size_t wpos = 0;
    for (i = 0; i < sel.n; ++i) {
      if (wpos == 0 || sel.lits[i] != sel.lits[wpos - 1]) sel.lits[wpos++] = sel.lits[i];
    }
    sel.n = wpos;
  }
  k = sel.n;
  if (k < 2) goto assemble_done;
  for (i = 0; i < k; ++i) u_n += primary->groups[sel.lits[i]].n;
  if (u_n < 2 || u_n > CF_SEED_MAX_ASSEMBLY_LITS) goto assemble_done;
  if (!cf_seed_charge(ctx, (uint64_t)u_n)) goto assemble_done;
  for (i = 0; i < k; ++i) {
    const CfLitVec* g = &primary->groups[sel.lits[i]];
    size_t t;
    for (t = 0; t < g->n; ++t) {
      int64_t pos = -1;
      if (!cf_i64map_find(lit_index, (int64_t)g->lits[t], &pos)) goto assemble_done;
      if (!cf_litvec_push(&upos, (int32_t)pos)) {
        ctx->oom = true;
        goto assemble_done;
      }
    }
  }
  /* First-fit clique cover in primary order (probe parity). */
  for (i = 0; i < upos.n; ++i) {
    int32_t u = upos.lits[i];
    bool placed = false;
    size_t ci;
    for (ci = 0; ci < cls_pos.n; ++ci) {
      CfLitVec* cls = &cls_pos.groups[ci];
      bool fits = true;
      size_t t;
      for (t = 0; t < cls->n; ++t) {
        if (!cf_seed_charge(ctx, 1)) goto assemble_done;
        if (!cf_seed_adjacent(ctx->bk, u, cls->lits[t])) {
          fits = false;
          break;
        }
      }
      if (fits) {
        if (!cf_litvec_push(cls, u)) {
          ctx->oom = true;
          goto assemble_done;
        }
        placed = true;
        break;
      }
    }
    if (!placed) {
      CfLitVec cls;
      memset(&cls, 0, sizeof(cls));
      if (!cf_litvec_push(&cls, u) ||
          !cfcert_grow((void**)&cls_pos.groups, &cls_pos.cap, cls_pos.n + 1,
                       sizeof(CfLitVec))) {
        cf_litvec_clear(&cls);
        ctx->oom = true;
        goto assemble_done;
      }
      cls_pos.groups[cls_pos.n++] = cls;
    }
  }
  m = cls_pos.n;
  if (m >= k) goto assemble_done;
  for (i = 0; i < m; ++i) {
    const CfLitVec* cls = &cls_pos.groups[i];
    CfLitVec lits;
    size_t t;
    bool oom = false;
    if (cls->n < 2) goto assemble_done;
    memset(&lits, 0, sizeof(lits));
    for (t = 0; t < cls->n; ++t) {
      if (!cf_litvec_push(&lits, primary_lits[cls->lits[t]])) oom = true;
    }
    if (!oom && !cf_group_complete(lits.lits, lits.n, binset)) {
      cf_litvec_clear(&lits);
      goto assemble_done;
    }
    if (!oom && !cf_grouplist_push_copy(&amo_list, lits.lits, lits.n)) oom = true;
    cf_litvec_clear(&lits);
    if (oom) {
      ctx->oom = true;
      goto assemble_done;
    }
  }
  for (i = 0; i < k; ++i) {
    const CfLitVec* g = &primary->groups[sel.lits[i]];
    if (!cf_grouplist_push_copy(&alo_list, g->lits, g->n)) {
      ctx->oom = true;
      goto assemble_done;
    }
  }
  {
    uint64_t cited = 0, nnz = 0;
    bool oom = false;
    for (i = 0; i < alo_list.n; ++i) {
      if (!cf_farkas_certificate_add_row(&cert, CF_FARKAS_T1, alo_list.groups[i].lits,
                                         alo_list.groups[i].n, 1))
        oom = true;
      cited += (uint64_t)alo_list.groups[i].n;
      nnz += (uint64_t)alo_list.groups[i].n;
    }
    for (i = 0; i < amo_list.n; ++i) {
      if (!cf_farkas_certificate_add_row(&cert, CF_FARKAS_T2, amo_list.groups[i].lits,
                                         amo_list.groups[i].n, -1))
        oom = true;
      cited += (uint64_t)amo_list.groups[i].n * (uint64_t)(amo_list.groups[i].n - 1);
      nnz += (uint64_t)amo_list.groups[i].n;
    }
    if (oom) {
      ctx->oom = true;
      goto assemble_done;
    }
    cert.has_bounds = true;
    cert.declared_rows = cert.n_rows;
    cert.declared_nnz = nnz;
    cert.declared_cited = cited;
    cert.declared_bits = 1;
    {
      /* Internal checker gate: never emit an unverified seed cert. */
      CfFarkasCheckResult chk = cf_check_farkas(cnf, &cert, NULL);
      if (!chk.ok || !chk.refuted || chk.margin != (int64_t)k - (int64_t)m)
        goto assemble_done;
    }
    if (!cf_grouplist_to_cnf(&alo_list, &alo_cnf) ||
        !cf_grouplist_to_cnf(&amo_list, &amo_cnf)) {
      ctx->oom = true;
      goto assemble_done;
    }
    det->alo_groups = alo_cnf;
    det->amo_groups = amo_cnf;
    cf_cnf_init(&alo_cnf);
    cf_cnf_init(&amo_cnf);
    det->certificate = cert;
    memset(&cert, 0, sizeof(cert));
    transferred = true;
    det->kind = CF_FARKAS_DETECT_REFUTED;
    (void)snprintf(det->reason, sizeof(det->reason), "%s", "partition:max-clique-seed");
    det->rhs_diff = (int64_t)k - (int64_t)m;
    det->cited = cited;
    det->nnz = nnz;
    det->rows = det->certificate.n_rows;
    det->bits = 1;
    success = true;
  }
assemble_done:
  cf_litvec_clear(&sel);
  cf_litvec_clear(&upos);
  cf_grouplist_clear(&cls_pos);
  cf_grouplist_clear(&alo_list);
  cf_grouplist_clear(&amo_list);
  cf_cnf_free(&alo_cnf);
  cf_cnf_free(&amo_cnf);
  if (!transferred) cf_farkas_certificate_free(&cert);
  return success;
}

/* Tomita colour sort: greedy proper colouring of P in the literal
 * graph; verts/colors come out with nondecreasing colour numbers. */
static bool cf_seed_color_sort(CfSeedCtx* ctx, const int32_t* P, size_t nP,
                               int32_t* verts, int32_t* colors) {
  int32_t* uncolored = NULL;
  size_t n_un = 0, un_cap = 0;
  int32_t* avail = NULL;
  size_t av_cap = 0;
  bool ok = false;
  size_t i, vpos = 0;
  int32_t color = 0;
  for (i = 0; i < nP; ++i) {
    if (!cfcert_grow((void**)&uncolored, &un_cap, n_un + 1, sizeof(int32_t))) {
      ctx->oom = true;
      goto color_done;
    }
    uncolored[n_un++] = P[i];
  }
  while (n_un != 0) {
    size_t n_av, wpos;
    if (!cf_seed_charge(ctx, 1)) goto color_done;
    ++color;
    if (!cfcert_grow((void**)&avail, &av_cap, n_un, sizeof(int32_t))) {
      ctx->oom = true;
      goto color_done;
    }
    memcpy(avail, uncolored, n_un * sizeof(int32_t));
    n_av = n_un;
    while (n_av != 0) {
      int32_t v = avail[0];
      size_t t;
      memmove(avail, avail + 1, (n_av - 1) * sizeof(int32_t));
      --n_av;
      verts[vpos] = v;
      colors[vpos] = color;
      ++vpos;
      for (t = 0; t < n_un; ++t) {
        if (!cf_seed_charge(ctx, 1)) goto color_done;
        if (uncolored[t] == v) {
          memmove(uncolored + t, uncolored + t + 1,
                  (n_un - t - 1) * sizeof(int32_t));
          --n_un;
          break;
        }
      }
      wpos = 0;
      for (t = 0; t < n_av; ++t) {
        if (!cf_seed_charge(ctx, 1)) goto color_done;
        if (!cf_seed_adjacent(ctx->bk, v, avail[t])) avail[wpos++] = avail[t];
      }
      n_av = wpos;
    }
  }
  ok = true;
color_done:
  free(uncolored);
  free(avail);
  return ok;
}

static void cf_seed_mcs_expand(CfSeedCtx* ctx, CfLitVec* sel, const int32_t* P, size_t nP) {
  int32_t* verts = NULL;
  int32_t* colors = NULL;
  int32_t* newP = NULL;
  size_t pos;
  if (ctx->aborted || ctx->oom) return;
  if (++ctx->nodes > ctx->node_cap) {
    ctx->aborted = true;
    return;
  }
  if (sel->n > ctx->best_n && !cf_seed_remember_best(ctx, sel->lits, sel->n)) return;
  if (nP == 0) return;
  verts = (int32_t*)malloc(nP * sizeof(int32_t));
  colors = (int32_t*)malloc(nP * sizeof(int32_t));
  if (verts == NULL || colors == NULL) {
    ctx->oom = true;
    free(verts);
    free(colors);
    return;
  }
  if (!cf_seed_color_sort(ctx, P, nP, verts, colors)) {
    free(verts);
    free(colors);
    return;
  }
  for (pos = nP; pos-- > 0;) {
    int32_t v;
    size_t new_n = 0, t;
    if (ctx->aborted || ctx->oom) break;
    if (sel->n + (size_t)colors[pos] <= ctx->best_n) break;
    v = verts[pos];
    if (pos != 0) {
      newP = (int32_t*)malloc(pos * sizeof(int32_t));
      if (newP == NULL) {
        ctx->oom = true;
        break;
      }
      for (t = 0; t < pos; ++t) {
        if (!cf_seed_charge(ctx, 1)) break;
        if (cf_seed_adjacent(ctx->bk, v, verts[t])) newP[new_n++] = verts[t];
      }
      if (ctx->aborted) {
        free(newP);
        newP = NULL;
        break;
      }
    }
    if (!cf_litvec_push(sel, v)) {
      ctx->oom = true;
      free(newP);
      newP = NULL;
      break;
    }
    cf_seed_mcs_expand(ctx, sel, newP, new_n);
    sel->n -= 1;
    free(newP);
    newP = NULL;
  }
  free(verts);
  free(colors);
}

/* Seed fallback driver: greedy-seeded cliques first (find-first
 * assembly), then bounded MCS max clique. Returns true iff det was
 * filled with a checker-verified REFUTED detection. */
static bool cf_seed_try(const CfCnf* cnf, const CfGroupList* primary,
                        const int32_t* primary_lits, const CfI64Map* lit_index,
                        const CfBinSet* binset, const CfBk* bk,
                        const CfFarkasLimits* limits, CfFarkasDetection* det) {
  CfSeedCtx ctx;
  int32_t* group_of = NULL;
  size_t* degree = NULL;
  unsigned char* tried = NULL;
  CfLitVec clique;
  bool found = false;
  size_t attempts, att;
  int n = bk->n, v;
  size_t i;
  memset(&ctx, 0, sizeof(ctx));
  memset(&clique, 0, sizeof(clique));
  if (n <= 0 || bk->adj == NULL || bk->words == 0) return false;
  ctx.bk = bk;
  ctx.work_cap = CF_SEED_WORK_CAP;
  if (limits->max_bk_work < ctx.work_cap) ctx.work_cap = limits->max_bk_work;
  ctx.node_cap = CF_SEED_NODE_CAP;
  group_of = (int32_t*)malloc((size_t)n * sizeof(int32_t));
  degree = (size_t*)calloc((size_t)n, sizeof(size_t));
  tried = (unsigned char*)calloc((size_t)n, 1);
  if (group_of == NULL || degree == NULL || tried == NULL) goto seed_cleanup;
  for (i = 0; i < primary->n; ++i) {
    const CfLitVec* g = &primary->groups[i];
    size_t t;
    for (t = 0; t < g->n; ++t) {
      int64_t pos = -1;
      if (!cf_i64map_find(lit_index, (int64_t)g->lits[t], &pos) || pos < 0 ||
          pos >= n)
        goto seed_cleanup;
      group_of[pos] = (int32_t)i;
    }
  }
  if (!cf_seed_charge(&ctx, (uint64_t)n * (uint64_t)bk->words)) goto seed_cleanup;
  for (v = 0; v < n; ++v) {
    const uint64_t* row = &bk->adj[(size_t)v * bk->words];
    size_t w, deg = 0;
    for (w = 0; w < bk->words; ++w) deg += cf_popcount64(row[w]);
    degree[v] = deg;
  }
  attempts = (size_t)n < CF_SEED_GREEDY_SEEDS ? (size_t)n : CF_SEED_GREEDY_SEEDS;
  for (att = 0; att < attempts && !ctx.aborted && !ctx.oom; ++att) {
    int seed = -1;
    size_t best_deg = 0;
    for (v = 0; v < n; ++v) {
      if (!cf_seed_charge(&ctx, 1)) break;
      if (!tried[v] && (seed < 0 || degree[v] > best_deg)) {
        seed = v;
        best_deg = degree[v];
      }
    }
    if (seed < 0) break;
    tried[seed] = 1;
    if (!cf_seed_greedy(&ctx, seed, &clique)) break;
    (void)cf_seed_remember_best(&ctx, clique.lits, clique.n);
    if (clique.n >= 2 &&
        cf_seed_assemble(&ctx, cnf, primary, primary_lits, lit_index, binset, group_of,
                         clique.lits, clique.n, det)) {
      found = true;
      break;
    }
    cf_litvec_clear(&clique);
    memset(&clique, 0, sizeof(clique));
  }
  if (!found && !ctx.aborted && !ctx.oom) {
    int32_t* all = (int32_t*)malloc((size_t)n * sizeof(int32_t));
    CfLitVec sel;
    memset(&sel, 0, sizeof(sel));
    if (all != NULL) {
      for (v = 0; v < n; ++v) all[v] = v;
      cf_seed_mcs_expand(&ctx, &sel, all, (size_t)n);
      free(all);
    } else {
      ctx.oom = true;
    }
    cf_litvec_clear(&sel);
    if (!ctx.oom && ctx.best_n >= 2 &&
        cf_seed_assemble(&ctx, cnf, primary, primary_lits, lit_index, binset, group_of,
                         ctx.best, ctx.best_n, det))
      found = true;
  }
seed_cleanup:
  /* group_of/degree/tried may be NULL on early allocation failure. */
  free(group_of);
  free(degree);
  free(tried);
  free(ctx.best);
  cf_litvec_clear(&clique);
  return found;
}

/* ================= partition detector ================= */

typedef struct {
  CfGroupList amo;
  char source[32];
  int64_t rhs;
} CfPartitionCandidate;

static void cf_partition_candidates_clear(CfPartitionCandidate* cands, size_t n) {
  size_t i;
  for (i = 0; i < n; ++i) cf_grouplist_clear(&cands[i].amo);
  free(cands);
}

static void cf_detection_abstain(CfFarkasDetection* det, const char* reason) {
  det->kind = CF_FARKAS_DETECT_ABSTAIN;
  (void)snprintf(det->reason, sizeof(det->reason), "%s", reason != NULL ? reason : "");
}

void cf_farkas_limits_init(CfFarkasLimits* limits) {
  limits->max_primary_literals = 20000;
  limits->max_bk_cliques = 5000;
  limits->max_bk_work = 100000000;
  limits->max_clique_size = 1024;
  limits->max_weighted_groups = 5000;
  limits->max_weighted_work = 20000000;
}

bool cf_farkas_backs_proof_backed_tier(bool farkas_verified, const char* farkas_formula_id,
                                       const char* formula_id_original) {
  return farkas_verified && farkas_formula_id != NULL && farkas_formula_id[0] != '\0' &&
         formula_id_original != NULL &&
         strcmp(farkas_formula_id, formula_id_original) == 0;
}

static void cf_detection_init(CfFarkasDetection* det) {
  memset(det, 0, sizeof(*det));
  det->kind = CF_FARKAS_DETECT_ABSTAIN;
  cf_cnf_init(&det->alo_groups);
  cf_cnf_init(&det->amo_groups);
  cf_farkas_certificate_init(&det->certificate);
}

void cf_farkas_detection_free(CfFarkasDetection* det) {
  cf_cnf_free(&det->alo_groups);
  cf_cnf_free(&det->amo_groups);
  cf_farkas_certificate_free(&det->certificate);
  memset(det, 0, sizeof(*det));
}

/* consider(): takes ownership of fam either way. */
static bool cf_partition_consider(CfGroupList* fam, const char* source,
                                  const CfGroupList* primary,
                                  const int32_t* universe_sorted, size_t universe_n,
                                  CfPartitionCandidate** cands, size_t* n_cands,
                                  size_t* cands_cap) {
  CfPartitionCandidate cand;
  if (!cf_partitions_universe(fam, universe_sorted, universe_n)) {
    cf_grouplist_clear(fam);
    return true;
  }
  memset(&cand, 0, sizeof(cand));
  cand.amo = *fam;
  memset(fam, 0, sizeof(*fam));
  (void)snprintf(cand.source, sizeof(cand.source), "%s", source);
  cand.rhs = (int64_t)primary->n - (int64_t)cand.amo.n;
  if (!cfcert_grow((void**)cands, cands_cap, *n_cands + 1, sizeof(CfPartitionCandidate))) {
    cf_grouplist_clear(&cand.amo);
    return false;
  }
  (*cands)[(*n_cands)++] = cand;
  return true;
}

CfFarkasDetection cf_detect_partition_farkas(const CfCnf* cnf,
                                             const CfFarkasLimits* limits_in) {
  CfFarkasDetection det;
  CfFarkasLimits limits;
  CfGroupList primary;
  CfBinSet binset;
  CfClauseIndex* unused_index = NULL;
  (void)unused_index;
  int32_t* primary_lits = NULL;
  size_t n_primary_lits = 0;
  int32_t* universe_sorted = NULL;
  CfAdjList* adj = NULL;
  CfI64Map lit_index;
  int32_t* edge_a = NULL;
  int32_t* edge_b = NULL;
  size_t n_edges = 0;
  CfPartitionCandidate* candidates = NULL;
  size_t n_candidates = 0, candidates_cap = 0;
  CfBk bk;
  bool bk_init = false;
  size_t max_width = 0;
  const char* abstain_reason = NULL;
  char bk_reason[64];
  size_t i;
  bk_reason[0] = '\0';
  cf_detection_init(&det);
  memset(&primary, 0, sizeof(primary));
  memset(&binset, 0, sizeof(binset));
  memset(&lit_index, 0, sizeof(lit_index));
  memset(&bk, 0, sizeof(bk));
  if (limits_in != NULL)
    limits = *limits_in;
  else
    cf_farkas_limits_init(&limits);
  if (cnf == NULL || cnf->nclauses == 0) {
    abstain_reason = "empty_cnf";
    goto partition_done;
  }
  if (cf_primary_family(cnf, &primary, &max_width) < 0) {
    abstain_reason = "out of memory";
    goto partition_done;
  }
  if (max_width == 0) {
    abstain_reason = "no_primary_family";
    goto partition_done;
  }
  if (!cf_grouplist_concat(&primary, &primary_lits, &n_primary_lits)) {
    abstain_reason = "out of memory";
    goto partition_done;
  }
  det.primary_groups = primary.n;
  det.primary_literals = n_primary_lits;
  if ((uint64_t)n_primary_lits > limits.max_primary_literals) {
    abstain_reason = "cap_primary_literals";
    goto partition_done;
  }
  universe_sorted = (int32_t*)malloc((n_primary_lits != 0 ? n_primary_lits : 1) *
                                     sizeof(int32_t));
  if (universe_sorted == NULL) {
    abstain_reason = "out of memory";
    goto partition_done;
  }
  if (n_primary_lits != 0)
    memcpy(universe_sorted, primary_lits, n_primary_lits * sizeof(int32_t));
  qsort(universe_sorted, n_primary_lits, sizeof(int32_t), cfcert_cmp_i32);
  if (cf_sorted_has_adjacent_dup(universe_sorted, n_primary_lits)) {
    abstain_reason = "alo_not_literal_partition";
    goto partition_done;
  }
  for (i = 0; i < primary.n; ++i) {
    bool oom = false;
    if (cf_group_has_repeated_var(primary.groups[i].lits, primary.groups[i].n, &oom)) {
      abstain_reason = "alo_repeated_variable";
      goto partition_done;
    }
    if (oom) {
      abstain_reason = "out of memory";
      goto partition_done;
    }
  }
  if (!cf_binset_build(cnf, &binset)) {
    abstain_reason = "out of memory";
    goto partition_done;
  }
  if (cf_build_literal_graph(cnf, primary_lits, n_primary_lits, &adj, &lit_index,
                             &edge_a, &edge_b, &n_edges) < 0) {
    abstain_reason = "out of memory";
    goto partition_done;
  }
  /* Channel: same-set complete groups. */
  {
    CfGroupList fam;
    bool all_complete = true;
    memset(&fam, 0, sizeof(fam));
    for (i = 0; i < primary.n; ++i) {
      if (cf_group_complete(primary.groups[i].lits, primary.groups[i].n, &binset)) {
        if (!cf_grouplist_push_copy(&fam, primary.groups[i].lits,
                                    primary.groups[i].n)) {
          cf_grouplist_clear(&fam);
          abstain_reason = "out of memory";
          goto partition_done;
        }
      } else {
        all_complete = false;
      }
    }
    if (fam.n == primary.n) {
      if (!cf_partition_consider(&fam, "same-set", &primary, universe_sorted,
                                 n_primary_lits, &candidates, &n_candidates,
                                 &candidates_cap)) {
        cf_grouplist_clear(&fam);
        abstain_reason = "out of memory";
        goto partition_done;
      }
    } else {
      (void)all_complete;
      cf_grouplist_clear(&fam);
    }
  }
  /* Channel: position-transpose columns (uniform primary width). */
  if (primary.n != 0 && primary.groups[0].n == max_width) {
    bool uniform = true;
    size_t gi;
    for (gi = 0; gi < primary.n; ++gi) uniform = uniform && primary.groups[gi].n == max_width;
    if (uniform) {
      CfGroupList fam;
      size_t k;
      bool oom = false;
      memset(&fam, 0, sizeof(fam));
      for (k = 0; k < max_width; ++k) {
        CfLitVec column;
        bool complete = true;
        memset(&column, 0, sizeof(column));
        for (gi = 0; gi < primary.n; ++gi) {
          if (!cf_litvec_push(&column, primary.groups[gi].lits[k])) oom = true;
        }
        if (!oom) complete = cf_group_complete(column.lits, column.n, &binset);
        if (!oom && complete) {
          if (!cf_grouplist_push_copy(&fam, column.lits, column.n)) oom = true;
        }
        cf_litvec_clear(&column);
        if (oom) break;
      }
      if (oom) {
        cf_grouplist_clear(&fam);
        abstain_reason = "out of memory";
        goto partition_done;
      }
      if (fam.n == max_width) {
        if (!cf_partition_consider(&fam, "position-transpose", &primary,
                                   universe_sorted, n_primary_lits, &candidates,
                                   &n_candidates, &candidates_cap)) {
          cf_grouplist_clear(&fam);
          abstain_reason = "out of memory";
          goto partition_done;
        }
      } else {
        cf_grouplist_clear(&fam);
      }
    }
  }
  /* Channel: literal-graph components (complete ones only). */
  {
    CfGroupList fam;
    unsigned char* seen = NULL;
    int32_t* stack = NULL;
    size_t stack_cap = 0;
    bool oom = false;
    size_t start;
    memset(&fam, 0, sizeof(fam));
    seen = (unsigned char*)calloc(n_primary_lits != 0 ? n_primary_lits : 1, 1);
    if (seen == NULL) oom = true;
    for (start = 0; !oom && start < n_primary_lits; ++start) {
      CfLitVec comp_idx;
      CfLitVec comp;
      size_t stack_n = 0, ci;
      if (seen[start]) continue;
      memset(&comp_idx, 0, sizeof(comp_idx));
      memset(&comp, 0, sizeof(comp));
      if (!cfcert_grow((void**)&stack, &stack_cap, 1, sizeof(int32_t))) oom = true;
      if (!oom) {
        stack[0] = (int32_t)start;
        stack_n = 1;
        seen[start] = 1;
      }
      while (!oom && stack_n != 0) {
        int32_t u = stack[--stack_n];
        size_t wi;
        if (!cf_litvec_push(&comp_idx, u)) {
          oom = true;
          break;
        }
        for (wi = 0; wi < adj[u].n; ++wi) {
          int32_t w = adj[u].nbrs[wi];
          if (!seen[w]) {
            seen[w] = 1;
            if (!cfcert_grow((void**)&stack, &stack_cap, stack_n + 1, sizeof(int32_t))) {
              oom = true;
              break;
            }
            stack[stack_n++] = w;
          }
        }
      }
      if (!oom) {
        for (ci = 0; ci < comp_idx.n; ++ci) {
          if (!cf_litvec_push(&comp, primary_lits[comp_idx.lits[ci]])) oom = true;
        }
      }
      if (!oom && cf_group_complete(comp.lits, comp.n, &binset)) {
        if (!cf_grouplist_push_copy(&fam, comp.lits, comp.n)) oom = true;
      }
      cf_litvec_clear(&comp_idx);
      cf_litvec_clear(&comp);
    }
    free(seen);
    free(stack);
    if (oom) {
      cf_grouplist_clear(&fam);
      abstain_reason = "out of memory";
      goto partition_done;
    }
    if (!cf_partition_consider(&fam, "graph-components", &primary, universe_sorted,
                               n_primary_lits, &candidates, &n_candidates,
                               &candidates_cap)) {
      cf_grouplist_clear(&fam);
      abstain_reason = "out of memory";
      goto partition_done;
    }
  }
  /* Channel: Bron-Kerbosch maximal cliques (hard caps). */
  {
    CfGroupList verified;
    size_t ci;
    memset(&verified, 0, sizeof(verified));
    if (!cf_bk_init(&bk, (int)n_primary_lits, edge_a, edge_b, n_edges, &limits)) {
      abstain_reason = "out of memory";
      goto partition_done;
    }
    bk_init = true;
    (void)cf_bk_run(&bk);
    det.bk_truncated = bk.truncated;
    if (bk.truncated) {
      (void)snprintf(bk_reason, sizeof(bk_reason), "%s",
                     bk.reason[0] != '\0' ? bk.reason : "cap_bk");
      cf_grouplist_clear(&verified);
      /* Seed fallback: a truncated whole-universe enumeration says
       * nothing about sub-universe cores. Only a checker-verified
       * seed assembly may override the cap abstention; bk_truncated
       * stays set so the truncation remains observable. */
      if (cf_seed_try(cnf, &primary, primary_lits, &lit_index, &binset, &bk, &limits,
                      &det))
        goto partition_done;
      abstain_reason = bk_reason;
      goto partition_done;
    }
    for (ci = 0; ci < bk.n_cliques; ++ci) {
      CfLitVec lits;
      size_t t;
      bool oom = false;
      memset(&lits, 0, sizeof(lits));
      for (t = 0; t < bk.cliques[ci].n; ++t) {
        if (!cf_litvec_push(&lits, primary_lits[bk.cliques[ci].lits[t]])) oom = true;
      }
      if (!oom && cf_group_complete(lits.lits, lits.n, &binset)) {
        if (!cf_grouplist_push_copy(&verified, lits.lits, lits.n)) oom = true;
      }
      cf_litvec_clear(&lits);
      if (oom) {
        cf_grouplist_clear(&verified);
        abstain_reason = "out of memory";
        goto partition_done;
      }
    }
    {
      /* Group verified cliques by size (first-appearance order). */
      size_t* sizes = NULL;
      size_t n_sizes = 0, sizes_cap = 0, vi;
      bool oom = false;
      for (vi = 0; vi < verified.n; ++vi) {
        size_t sz = verified.groups[vi].n, si;
        bool exists = false;
        for (si = 0; si < n_sizes; ++si) {
          if (sizes[si] == sz) exists = true;
        }
        if (!exists) {
          if (!cfcert_grow((void**)&sizes, &sizes_cap, n_sizes + 1, sizeof(size_t)))
            oom = true;
          else
            sizes[n_sizes++] = sz;
        }
      }
      for (vi = 0; !oom && vi < n_sizes; ++vi) {
        CfGroupList fam;
        size_t gi;
        memset(&fam, 0, sizeof(fam));
        for (gi = 0; gi < verified.n; ++gi) {
          if (verified.groups[gi].n == sizes[vi]) {
            if (!cf_grouplist_push_copy(&fam, verified.groups[gi].lits,
                                        verified.groups[gi].n)) {
              oom = true;
              break;
            }
          }
        }
        if (oom) {
          cf_grouplist_clear(&fam);
          break;
        }
        if (!cf_partition_consider(&fam, "BK-maximal", &primary, universe_sorted,
                                   n_primary_lits, &candidates, &n_candidates,
                                   &candidates_cap)) {
          cf_grouplist_clear(&fam);
          oom = true;
          break;
        }
      }
      free(sizes);
      cf_grouplist_clear(&verified);
      if (oom) {
        abstain_reason = "out of memory";
        goto partition_done;
      }
    }
  }
  {
    const CfPartitionCandidate* best = NULL;
    size_t ci;
    for (ci = 0; ci < n_candidates; ++ci) {
      const CfPartitionCandidate* cand = &candidates[ci];
      if (cand->rhs <= 0) continue;
      if (best == NULL || cand->rhs > best->rhs ||
          (cand->rhs == best->rhs && cand->amo.n < best->amo.n))
        best = cand;
    }
    if (best == NULL) {
      /* No seed fallback here by design: a COMPLETED BK enumeration
       * keeps its exact historical verdict (no_partition /
       * rhs_nonpositive), including the partition/weighted
       * separation on sub-core shapes the weighted detector owns.
       * The seed channel exists for the truncation failure mode
       * only (see the bk.truncated branch above). */
      abstain_reason = n_candidates != 0 ? "rhs_nonpositive" : "no_partition";
      goto partition_done;
    }
    if (!cf_grouplist_to_cnf(&primary, &det.alo_groups) ||
        !cf_grouplist_to_cnf(&best->amo, &det.amo_groups)) {
      abstain_reason = "out of memory";
      goto partition_done;
    }
    det.rhs_diff = best->rhs;
    {
      uint64_t cited = 0, nnz = 0;
      size_t gi;
      bool oom = false;
      for (gi = 0; gi < primary.n; ++gi) {
        if (!cf_farkas_certificate_add_row(&det.certificate, CF_FARKAS_T1,
                                           primary.groups[gi].lits,
                                           primary.groups[gi].n, 1))
          oom = true;
        cited += (uint64_t)primary.groups[gi].n;
        nnz += (uint64_t)primary.groups[gi].n;
      }
      for (gi = 0; gi < best->amo.n; ++gi) {
        if (!cf_farkas_certificate_add_row(&det.certificate, CF_FARKAS_T2,
                                           best->amo.groups[gi].lits,
                                           best->amo.groups[gi].n, -1))
          oom = true;
        cited += (uint64_t)best->amo.groups[gi].n * (uint64_t)(best->amo.groups[gi].n - 1);
        nnz += (uint64_t)best->amo.groups[gi].n;
      }
      if (oom) {
        abstain_reason = "out of memory";
        goto partition_done;
      }
      det.cited = cited;
      det.nnz = nnz;
      det.rows = det.certificate.n_rows;
      det.bits = 1;
      det.certificate.has_bounds = true;
      det.certificate.declared_rows = det.rows;
      det.certificate.declared_nnz = nnz;
      det.certificate.declared_cited = cited;
      det.certificate.declared_bits = 1;
    }
    det.kind = CF_FARKAS_DETECT_REFUTED;
    (void)snprintf(det.reason, sizeof(det.reason), "partition:%s", best->source);
  }
partition_done:
  if (abstain_reason != NULL) cf_detection_abstain(&det, abstain_reason);
  cf_grouplist_clear(&primary);
  cf_binset_clear(&binset);
  free(primary_lits);
  free(universe_sorted);
  cf_adjlist_clear_all(adj, n_primary_lits);
  cf_i64map_clear(&lit_index);
  free(edge_a);
  free(edge_b);
  cf_partition_candidates_clear(candidates, n_candidates);
  if (bk_init) cf_bk_clear(&bk);
  return det;
}

/* ================= weighted subsystem detector ================= */

typedef struct {
  const CfGroupList* primary;
  const CfBinSet* binset;
  const CfFarkasLimits* limits;
  uint64_t work;
  bool work_capped;
  int32_t* mark;
  int stamp;
  size_t m;
} CfWeightedCtx;

static bool cf_weighted_charge(CfWeightedCtx* ctx, uint64_t amount) {
  if (amount > ctx->limits->max_weighted_work ||
      ctx->work > ctx->limits->max_weighted_work - amount) {
    ctx->work_capped = true;
    return false;
  }
  ctx->work += amount;
  return true;
}

static int cf_weighted_next_stamp(CfWeightedCtx* ctx) {
  if (++ctx->stamp == INT_MAX) {
    memset(ctx->mark, 0, ctx->m * sizeof(int32_t));
    ctx->stamp = 1;
  }
  return ctx->stamp;
}

static uint64_t cf_mul_sat(uint64_t x, uint64_t y, uint64_t cap) {
  uint64_t r;
  if (x != 0 && y > cap / x) return cap + 1;
  r = x * y;
  return r > cap ? cap + 1 : r;
}

typedef enum {
  CF_WCHAN_NOT_APPLICABLE = 0,
  CF_WCHAN_FOUND = 1,
  CF_WCHAN_CAPPED_SUBSYSTEM = 2,
  CF_WCHAN_NO_HIT = 3,
  CF_WCHAN_WORK_CAP = 4
} CfWeightedChannelStatus;

typedef struct {
  CfWeightedChannelStatus status;
  CfLitVec clique; /* discovery order */
  const char* source;
  size_t coords;
  const CfGroupList* aligned;
} CfWeightedOutcome;

static CF_FARKAS_THREAD_LOCAL const CfAdjList* cf_weighted_sort_adj = NULL;

static int cf_cmp_weighted_order(const void* a, const void* b) {
  int x = *(const int32_t*)a;
  int y = *(const int32_t*)b;
  size_t dx = cf_weighted_sort_adj[x].n;
  size_t dy = cf_weighted_sort_adj[y].n;
  if (dx != dy) return dx > dy ? -1 : 1;
  return x < y ? -1 : (x > y ? 1 : 0);
}

static bool cf_weighted_dfs(CfWeightedCtx* ctx, const CfAdjList* adj, size_t target,
                            CfLitVec* clique, const int32_t* cand, size_t cand_n,
                            CfLitVec* found) {
  int64_t idx;
  if (clique->n == target) {
    size_t i;
    found->n = 0;
    for (i = 0; i < clique->n; ++i) {
      if (!cf_litvec_push(found, clique->lits[i])) {
        ctx->work_capped = true;
        return false;
      }
    }
    return true;
  }
  for (idx = (int64_t)cand_n - 1; idx >= 0; --idx) {
    int32_t v;
    int nsc;
    CfLitVec next;
    size_t t;
    bool pushed = false;
    if (ctx->work_capped) return false;
    if (clique->n + (size_t)(idx + 1) < target) return false;
    if (!cf_weighted_charge(ctx, (uint64_t)(idx + 1))) return false;
    v = cand[idx];
    nsc = cf_weighted_next_stamp(ctx);
    for (t = 0; t < adj[v].n; ++t) ctx->mark[adj[v].nbrs[t]] = nsc;
    memset(&next, 0, sizeof(next));
    for (t = 0; t < (size_t)idx; ++t) {
      int32_t u = cand[t];
      if (ctx->mark[u] == nsc) {
        if (!cf_litvec_push(&next, u)) {
          ctx->work_capped = true;
          cf_litvec_clear(&next);
          return false;
        }
      }
    }
    if (!cf_litvec_push(clique, v)) {
      ctx->work_capped = true;
      cf_litvec_clear(&next);
      return false;
    }
    pushed = true;
    if (cf_weighted_dfs(ctx, adj, target, clique, next.lits, next.n, found))
      pushed = false; /* found copies the clique; still pop below via flag */
    if (pushed) clique->n -= 1;
    else clique->n -= 1;
    cf_litvec_clear(&next);
    /* On success the clique content is in *found; propagation of the
     * boolean result happens through the return below. */
    if (found->n == target) return true;
  }
  return false;
}

static void cf_weighted_run_channel(CfWeightedCtx* ctx, const CfGroupList* aligned,
                                    size_t coords, const char* source,
                                    CfWeightedOutcome* out) {
  CfAdjList* adj = NULL;
  size_t m = ctx->m;
  size_t target = coords + 1;
  size_t i, j;
  memset(out, 0, sizeof(*out));
  out->status = CF_WCHAN_NOT_APPLICABLE;
  out->source = source;
  out->coords = coords;
  out->aligned = aligned;
  if (coords == 0 || m < target) return;
  if (target > ctx->limits->max_clique_size || (uint64_t)target > CF_MAX_FARKAS_ROWS) {
    out->status = CF_WCHAN_CAPPED_SUBSYSTEM;
    return;
  }
  {
    uint64_t a = (uint64_t)target, f = (uint64_t)coords;
    uint64_t d = cf_mul_sat(cf_mul_sat(f, a, CF_MAX_FARKAS_D), a, CF_MAX_FARKAS_D);
    uint64_t z = cf_mul_sat(2 * a, f, CF_MAX_FARKAS_Z);
    if (d > CF_MAX_FARKAS_D || z > CF_MAX_FARKAS_Z) {
      out->status = CF_WCHAN_CAPPED_SUBSYSTEM;
      return;
    }
  }
  adj = (CfAdjList*)calloc(m != 0 ? m : 1, sizeof(CfAdjList));
  if (adj == NULL) {
    ctx->work_capped = true;
    out->status = CF_WCHAN_WORK_CAP;
    return;
  }
  for (i = 0; i < m; ++i) {
    for (j = i + 1; j < m; ++j) {
      bool ok = true;
      size_t q;
      for (q = 0; q < coords; ++q) {
        int32_t a, b;
        if (!cf_weighted_charge(ctx, 1)) {
          cf_adjlist_clear_all(adj, m);
          out->status = CF_WCHAN_WORK_CAP;
          return;
        }
        a = aligned->groups[i].lits[q];
        b = aligned->groups[j].lits[q];
        if (cf_lit_var_i64(a) == cf_lit_var_i64(b) ||
            !cf_binset_contains(ctx->binset, -(int64_t)a, -(int64_t)b)) {
          ok = false;
          break;
        }
      }
      if (ok) {
        if (!cf_adj_push(&adj[i], (int32_t)j) || !cf_adj_push(&adj[j], (int32_t)i)) {
          ctx->work_capped = true;
          cf_adjlist_clear_all(adj, m);
          out->status = CF_WCHAN_WORK_CAP;
          return;
        }
      }
    }
  }
  /* Seeded greedy meta-cliques. */
  {
    size_t seed;
    for (seed = 0; seed < m; ++seed) {
      CfLitVec clique;
      CfLitVec cand;
      bool oom = false;
      memset(&clique, 0, sizeof(clique));
      memset(&cand, 0, sizeof(cand));
      if (!cf_litvec_push(&clique, (int32_t)seed)) oom = true;
      if (!oom) {
        size_t t;
        for (t = 0; t < adj[seed].n; ++t) {
          if (!cf_litvec_push(&cand, adj[seed].nbrs[t])) oom = true;
        }
      }
      while (!oom && cand.n != 0) {
        int csc = cf_weighted_next_stamp(ctx);
        int32_t best = -1;
        size_t best_score = 0, ci;
        for (ci = 0; ci < cand.n; ++ci) {
          int32_t x = cand.lits[ci];
          size_t score = 0, t;
          if (!cf_weighted_charge(ctx, (uint64_t)adj[x].n + 1)) {
            cf_litvec_clear(&clique);
            cf_litvec_clear(&cand);
            cf_adjlist_clear_all(adj, m);
            out->status = CF_WCHAN_WORK_CAP;
            return;
          }
          for (t = 0; t < adj[x].n; ++t) {
            if (ctx->mark[adj[x].nbrs[t]] == csc) ++score;
          }
          if (best < 0 || score > best_score || (score == best_score && x < best)) {
            best = x;
            best_score = score;
          }
        }
        if (!cf_litvec_push(&clique, best)) {
          oom = true;
          break;
        }
        if (clique.n == target) {
          out->status = CF_WCHAN_FOUND;
          out->clique = clique;
          cf_litvec_clear(&cand);
          cf_adjlist_clear_all(adj, m);
          return;
        }
        if (!cf_weighted_charge(ctx, (uint64_t)cand.n)) {
          cf_litvec_clear(&clique);
          cf_litvec_clear(&cand);
          cf_adjlist_clear_all(adj, m);
          out->status = CF_WCHAN_WORK_CAP;
          return;
        }
        {
          int nsc = cf_weighted_next_stamp(ctx);
          CfLitVec next;
          size_t t;
          memset(&next, 0, sizeof(next));
          for (t = 0; t < adj[best].n; ++t) ctx->mark[adj[best].nbrs[t]] = nsc;
          for (ci = 0; ci < cand.n; ++ci) {
            if (ctx->mark[cand.lits[ci]] == nsc) {
              if (!cf_litvec_push(&next, cand.lits[ci])) oom = true;
            }
          }
          cf_litvec_clear(&cand);
          cand = next;
          if (oom) break;
        }
      }
      cf_litvec_clear(&clique);
      cf_litvec_clear(&cand);
      if (oom) {
        ctx->work_capped = true;
        cf_adjlist_clear_all(adj, m);
        out->status = CF_WCHAN_WORK_CAP;
        return;
      }
    }
  }
  /* Exact target-clique search (degree-ordered branching). */
  {
    int32_t* all = (int32_t*)malloc((m != 0 ? m : 1) * sizeof(int32_t));
    CfLitVec clique, found;
    if (all == NULL) {
      ctx->work_capped = true;
      cf_adjlist_clear_all(adj, m);
      out->status = CF_WCHAN_WORK_CAP;
      return;
    }
    for (i = 0; i < m; ++i) all[i] = (int32_t)i;
    cf_weighted_sort_adj = adj;
    qsort(all, m, sizeof(int32_t), cf_cmp_weighted_order);
    cf_weighted_sort_adj = NULL;
    memset(&clique, 0, sizeof(clique));
    memset(&found, 0, sizeof(found));
    (void)cf_weighted_dfs(ctx, adj, target, &clique, all, m, &found);
    free(all);
    cf_litvec_clear(&clique);
    cf_adjlist_clear_all(adj, m);
    if (ctx->work_capped) {
      cf_litvec_clear(&found);
      out->status = CF_WCHAN_WORK_CAP;
      return;
    }
    if (found.n == target) {
      out->status = CF_WCHAN_FOUND;
      out->clique = found;
      return;
    }
    cf_litvec_clear(&found);
    out->status = CF_WCHAN_NO_HIT;
  }
}

static void cf_weighted_abstain(CfWeightedCtx* ctx, CfFarkasDetection* det,
                                const char* reason) {
  det->kind = CF_FARKAS_DETECT_ABSTAIN;
  det->weighted_work = ctx->work;
  (void)snprintf(det->reason, sizeof(det->reason), "%s", reason);
}

/* emit(): fills det (refuted or abstain) from a found outcome. */
static void cf_weighted_emit(CfWeightedCtx* ctx, const CfWeightedOutcome* outcome,
                             CfFarkasDetection* det) {
  CfLitVec selected;
  CfGroupList alo_list, amo_list;
  size_t coords = outcome->coords, i;
  bool oom = false, verify_failed = false;
  memset(&selected, 0, sizeof(selected));
  memset(&alo_list, 0, sizeof(alo_list));
  memset(&amo_list, 0, sizeof(amo_list));
  if (!cf_litvec_push_copy(&selected, outcome->clique.lits, outcome->clique.n)) oom = true;
  if (!oom && selected.n > 1)
    qsort(selected.lits, selected.n, sizeof(int32_t), cfcert_cmp_i32);
  if (!oom && selected.n != coords + 1) verify_failed = true;
  if (!oom && !verify_failed) {
    for (i = 0; i < selected.n; ++i) {
      const CfLitVec* g = &ctx->primary->groups[selected.lits[i]];
      if (!cf_grouplist_push_copy(&alo_list, g->lits, g->n)) oom = true;
    }
    for (i = 0; !oom && i < coords; ++i) {
      CfLitVec row;
      size_t t;
      memset(&row, 0, sizeof(row));
      for (t = 0; t < selected.n; ++t) {
        int32_t lit = outcome->aligned->groups[selected.lits[t]].lits[i];
        if (!cf_litvec_push(&row, lit)) oom = true;
      }
      if (!oom && row.n > 1)
        qsort(row.lits, row.n, sizeof(int32_t), cfcert_cmp_i32);
      if (!oom) {
        if (!cfcert_grow((void**)&amo_list.groups, &amo_list.cap, amo_list.n + 1,
                         sizeof(CfLitVec)))
          oom = true;
        else
          amo_list.groups[amo_list.n++] = row;
      }
      if (oom) cf_litvec_clear(&row);
    }
  }
  if (!oom && !verify_failed) {
    int32_t* alo_concat = NULL;
    size_t alo_n = 0;
    int32_t* amo_concat = NULL;
    size_t amo_n = 0;
    if (!cf_grouplist_concat(&alo_list, &alo_concat, &alo_n) ||
        !cf_grouplist_concat(&amo_list, &amo_concat, &amo_n)) {
      oom = true;
    } else {
      int32_t* alo_sorted = (int32_t*)malloc((alo_n != 0 ? alo_n : 1) * sizeof(int32_t));
      int32_t* amo_sorted = (int32_t*)malloc((amo_n != 0 ? amo_n : 1) * sizeof(int32_t));
      if (alo_sorted == NULL || amo_sorted == NULL) {
        oom = true;
      } else {
        if (alo_n != 0) memcpy(alo_sorted, alo_concat, alo_n * sizeof(int32_t));
        if (amo_n != 0) memcpy(amo_sorted, amo_concat, amo_n * sizeof(int32_t));
        qsort(alo_sorted, alo_n, sizeof(int32_t), cfcert_cmp_i32);
        qsort(amo_sorted, amo_n, sizeof(int32_t), cfcert_cmp_i32);
        if (alo_n != amo_n ||
            (alo_n != 0 && memcmp(alo_sorted, amo_sorted, alo_n * sizeof(int32_t)) != 0))
          verify_failed = true;
      }
      free(alo_sorted);
      free(amo_sorted);
    }
    free(alo_concat);
    free(amo_concat);
  }
  if (!oom && !verify_failed) {
    for (i = 0; i < amo_list.n; ++i) {
      if (cf_missing_pairs(amo_list.groups[i].lits, amo_list.groups[i].n,
                           ctx->binset) != 0)
        verify_failed = true;
    }
  }
  if (oom) {
    cf_litvec_clear(&selected);
    cf_grouplist_clear(&alo_list);
    cf_grouplist_clear(&amo_list);
    cf_weighted_abstain(ctx, det, "out of memory");
    return;
  }
  if (verify_failed) {
    cf_litvec_clear(&selected);
    cf_grouplist_clear(&alo_list);
    cf_grouplist_clear(&amo_list);
    cf_weighted_abstain(ctx, det, "weighted_row_rederivation_failed");
    return;
  }
  det->kind = CF_FARKAS_DETECT_REFUTED;
  (void)snprintf(det->reason, sizeof(det->reason), "weighted:%s", outcome->source);
  det->rhs_diff = 1;
  det->weighted_coordinates = coords;
  det->weighted_work = ctx->work;
  if (!cf_grouplist_to_cnf(&alo_list, &det->alo_groups) ||
      !cf_grouplist_to_cnf(&amo_list, &det->amo_groups)) {
    det->kind = CF_FARKAS_DETECT_ABSTAIN;
    (void)snprintf(det->reason, sizeof(det->reason), "%s", "out of memory");
  } else {
    uint64_t cited = 0, nnz = 0;
    bool row_oom = false;
    for (i = 0; i < alo_list.n; ++i) {
      if (!cf_farkas_certificate_add_row(&det->certificate, CF_FARKAS_T1,
                                         alo_list.groups[i].lits, alo_list.groups[i].n,
                                         1))
        row_oom = true;
      cited += (uint64_t)alo_list.groups[i].n;
      nnz += (uint64_t)alo_list.groups[i].n;
    }
    for (i = 0; i < amo_list.n; ++i) {
      if (!cf_farkas_certificate_add_row(&det->certificate, CF_FARKAS_T2,
                                         amo_list.groups[i].lits, amo_list.groups[i].n,
                                         -1))
        row_oom = true;
      cited += (uint64_t)amo_list.groups[i].n * (uint64_t)(amo_list.groups[i].n - 1);
      nnz += (uint64_t)amo_list.groups[i].n;
    }
    if (row_oom) {
      det->kind = CF_FARKAS_DETECT_ABSTAIN;
      (void)snprintf(det->reason, sizeof(det->reason), "%s", "out of memory");
    } else {
      det->cited = cited;
      det->nnz = nnz;
      det->rows = det->certificate.n_rows;
      det->bits = 1;
      det->certificate.has_bounds = true;
      det->certificate.declared_rows = det->rows;
      det->certificate.declared_nnz = nnz;
      det->certificate.declared_cited = cited;
      det->certificate.declared_bits = 1;
    }
  }
  cf_litvec_clear(&selected);
  cf_grouplist_clear(&alo_list);
  cf_grouplist_clear(&amo_list);
}

CfFarkasDetection cf_detect_weighted_farkas(const CfCnf* cnf,
                                            const CfFarkasLimits* limits_in) {
  CfFarkasDetection det;
  CfFarkasLimits limits;
  CfWeightedCtx ctx;
  CfGroupList primary;
  CfGroupList aligned_comp;
  CfBinSet binset;
  int32_t* primary_lits = NULL;
  size_t n_primary_lits = 0;
  int32_t* universe_sorted = NULL;
  CfAdjList* adj = NULL;
  CfI64Map lit_index;
  int32_t* comp_of = NULL;
  size_t comp_count = 0, max_width = 0, i;
  bool comp_transversal = false;
  bool have_aligned_comp = false;
  bool searched = false, capped = false;
  const char* abstain_reason = NULL;
  cf_detection_init(&det);
  memset(&primary, 0, sizeof(primary));
  memset(&aligned_comp, 0, sizeof(aligned_comp));
  memset(&binset, 0, sizeof(binset));
  memset(&lit_index, 0, sizeof(lit_index));
  memset(&ctx, 0, sizeof(ctx));
  if (limits_in != NULL)
    limits = *limits_in;
  else
    cf_farkas_limits_init(&limits);
  ctx.primary = &primary;
  ctx.binset = &binset;
  ctx.limits = &limits;
#define CF_WEIGHTED_ABSTAIN(msg_) \
  do { \
    abstain_reason = (msg_); \
    goto weighted_done; \
  } while (0)
  if (cnf == NULL || cnf->nclauses == 0) CF_WEIGHTED_ABSTAIN("empty_cnf");
  if (cf_primary_family(cnf, &primary, &max_width) < 0) CF_WEIGHTED_ABSTAIN("out of memory");
  if (max_width == 0) CF_WEIGHTED_ABSTAIN("no_primary_family");
  if (!cf_grouplist_concat(&primary, &primary_lits, &n_primary_lits))
    CF_WEIGHTED_ABSTAIN("out of memory");
  det.primary_groups = primary.n;
  det.primary_literals = n_primary_lits;
  ctx.m = primary.n;
  if ((uint64_t)n_primary_lits > limits.max_primary_literals)
    CF_WEIGHTED_ABSTAIN("weighted_cap_primary_literals");
  if ((uint64_t)primary.n > limits.max_weighted_groups)
    CF_WEIGHTED_ABSTAIN("weighted_cap_groups");
  universe_sorted =
      (int32_t*)malloc((n_primary_lits != 0 ? n_primary_lits : 1) * sizeof(int32_t));
  if (universe_sorted == NULL) CF_WEIGHTED_ABSTAIN("out of memory");
  if (n_primary_lits != 0)
    memcpy(universe_sorted, primary_lits, n_primary_lits * sizeof(int32_t));
  qsort(universe_sorted, n_primary_lits, sizeof(int32_t), cfcert_cmp_i32);
  if (cf_sorted_has_adjacent_dup(universe_sorted, n_primary_lits))
    CF_WEIGHTED_ABSTAIN("weighted_alo_not_literal_partition");
  for (i = 0; i < primary.n; ++i) {
    bool oom = false;
    if (cf_group_has_repeated_var(primary.groups[i].lits, primary.groups[i].n, &oom))
      CF_WEIGHTED_ABSTAIN("weighted_alo_repeated_variable");
    if (oom) CF_WEIGHTED_ABSTAIN("out of memory");
  }
  if (!cf_binset_build(cnf, &binset)) CF_WEIGHTED_ABSTAIN("out of memory");
  if (cf_build_literal_graph(cnf, primary_lits, n_primary_lits, &adj, &lit_index,
                             NULL, NULL, NULL) < 0)
    CF_WEIGHTED_ABSTAIN("out of memory");
  /* Literal-graph components over U. */
  comp_of = (int32_t*)malloc((n_primary_lits != 0 ? n_primary_lits : 1) * sizeof(int32_t));
  if (comp_of == NULL) CF_WEIGHTED_ABSTAIN("out of memory");
  for (i = 0; i < n_primary_lits; ++i) comp_of[i] = -1;
  {
    unsigned char* seen = (unsigned char*)calloc(n_primary_lits != 0 ? n_primary_lits : 1, 1);
    int32_t* stack = NULL;
    size_t stack_cap = 0;
    bool oom = seen == NULL;
    size_t start;
    for (start = 0; !oom && start < n_primary_lits; ++start) {
      size_t stack_n = 0;
      if (seen[start]) continue;
      if (!cfcert_grow((void**)&stack, &stack_cap, 1, sizeof(int32_t))) {
        oom = true;
        break;
      }
      stack[0] = (int32_t)start;
      stack_n = 1;
      seen[start] = 1;
      while (stack_n != 0) {
        int32_t u = stack[--stack_n];
        size_t wi;
        comp_of[u] = (int32_t)comp_count;
        for (wi = 0; wi < adj[u].n; ++wi) {
          int32_t w = adj[u].nbrs[wi];
          if (!seen[w]) {
            seen[w] = 1;
            if (!cfcert_grow((void**)&stack, &stack_cap, stack_n + 1, sizeof(int32_t))) {
              oom = true;
              break;
            }
            stack[stack_n++] = w;
          }
        }
        if (oom) break;
      }
      ++comp_count;
    }
    free(seen);
    free(stack);
    if (oom) CF_WEIGHTED_ABSTAIN("out of memory");
  }
  comp_transversal = comp_count >= 1 && comp_count == max_width;
  if (comp_transversal) {
    bool ok = true;
    for (i = 0; i < primary.n; ++i) {
      CfLitVec row;
      unsigned char* used = (unsigned char*)calloc(comp_count, 1);
      size_t j;
      memset(&row, 0, sizeof(row));
      if (used == NULL) ok = false;
      for (j = 0; ok && j < comp_count; ++j) {
        if (!cf_litvec_push(&row, 0)) ok = false;
      }
      for (j = 0; ok && j < primary.groups[i].n; ++j) {
        int32_t lit = primary.groups[i].lits[j];
        int64_t idx = -1;
        int32_t c;
        if (!cf_i64map_find(&lit_index, (int64_t)lit, &idx)) {
          ok = false;
          break;
        }
        c = comp_of[idx];
        if (c < 0 || used[c]) {
          ok = false;
          break;
        }
        used[c] = 1;
        row.lits[c] = lit;
      }
      free(used);
      if (!ok) {
        cf_litvec_clear(&row);
        comp_transversal = false;
        break;
      }
      if (!cfcert_grow((void**)&aligned_comp.groups, &aligned_comp.cap,
                       aligned_comp.n + 1, sizeof(CfLitVec))) {
        cf_litvec_clear(&row);
        comp_transversal = false;
        break;
      }
      aligned_comp.groups[aligned_comp.n++] = row;
    }
    have_aligned_comp = comp_transversal;
    if (!have_aligned_comp) cf_grouplist_clear(&aligned_comp);
  }
  ctx.mark = (int32_t*)calloc(ctx.m != 0 ? ctx.m : 1, sizeof(int32_t));
  if (ctx.mark == NULL) CF_WEIGHTED_ABSTAIN("out of memory");
  {
    CfWeightedOutcome pos;
    cf_weighted_run_channel(&ctx, &primary, max_width, "position-transpose", &pos);
    if (pos.status == CF_WCHAN_WORK_CAP) {
      cf_litvec_clear(&pos.clique);
      CF_WEIGHTED_ABSTAIN("weighted_cap_work");
    }
    if (pos.status == CF_WCHAN_FOUND) {
      cf_weighted_emit(&ctx, &pos, &det);
      cf_litvec_clear(&pos.clique);
      goto weighted_done;
    }
    if (pos.status == CF_WCHAN_NO_HIT) searched = true;
    if (pos.status == CF_WCHAN_CAPPED_SUBSYSTEM) capped = true;
    cf_litvec_clear(&pos.clique);
  }
  if (comp_transversal && have_aligned_comp) {
    CfWeightedOutcome comp;
    cf_weighted_run_channel(&ctx, &aligned_comp, comp_count,
                            "graph-components-transpose", &comp);
    if (comp.status == CF_WCHAN_WORK_CAP) {
      cf_litvec_clear(&comp.clique);
      CF_WEIGHTED_ABSTAIN("weighted_cap_work");
    }
    if (comp.status == CF_WCHAN_FOUND) {
      cf_weighted_emit(&ctx, &comp, &det);
      cf_litvec_clear(&comp.clique);
      goto weighted_done;
    }
    if (comp.status == CF_WCHAN_NO_HIT) searched = true;
    if (comp.status == CF_WCHAN_CAPPED_SUBSYSTEM) capped = true;
    cf_litvec_clear(&comp.clique);
  }
  if (searched) CF_WEIGHTED_ABSTAIN("weighted_no_subsystem");
  if (capped) CF_WEIGHTED_ABSTAIN("weighted_cap_subsystem");
  CF_WEIGHTED_ABSTAIN("weighted_no_alignment");
weighted_done:
  if (abstain_reason != NULL) cf_weighted_abstain(&ctx, &det, abstain_reason);
#undef CF_WEIGHTED_ABSTAIN
  cf_grouplist_clear(&primary);
  cf_grouplist_clear(&aligned_comp);
  cf_binset_clear(&binset);
  free(primary_lits);
  free(universe_sorted);
  cf_adjlist_clear_all(adj, n_primary_lits);
  cf_i64map_clear(&lit_index);
  free(comp_of);
  free(ctx.mark);
  return det;
}

/* ================= staged v2 certificate ================= */

void cf_farkas_staged_certificate_init(CfFarkasStagedCertificate* cert) {
  memset(cert, 0, sizeof(*cert));
  cert->refute_terms = NULL;
}

static void cf_staged_record_clear(CfFarkasStagedRecord* rec) {
  free(rec->literals);
  free(rec->terms);
  free(rec->src_literals);
  free(rec->fix_ids);
  memset(rec, 0, sizeof(*rec));
}

void cf_farkas_staged_certificate_free(CfFarkasStagedCertificate* cert) {
  size_t i;
  for (i = 0; i < cert->n_records; ++i) cf_staged_record_clear(&cert->records[i]);
  free(cert->records);
  free(cert->refute_terms);
  free(cert->formula_id_original);
  memset(cert, 0, sizeof(*cert));
}

bool cf_farkas_staged_bind_formula_id(CfFarkasStagedCertificate* cert,
                                      const char* formula_id) {
  char* copy = cf_dup_str(formula_id != NULL ? formula_id : "");
  if (copy == NULL) return false;
  free(cert->formula_id_original);
  cert->formula_id_original = copy;
  cert->has_formula_id = true;
  return true;
}

static bool cf_staged_record_copy(CfFarkasStagedRecord* dst,
                                  const CfFarkasStagedRecord* src) {
  memset(dst, 0, sizeof(*dst));
  dst->id = src->id;
  dst->kind = src->kind;
  dst->ge = src->ge;
  dst->rhs = src->rhs;
  dst->eq_ge_id = src->eq_ge_id;
  dst->eq_le_id = src->eq_le_id;
  if (src->n_literals != 0) {
    dst->literals = (int32_t*)malloc(src->n_literals * sizeof(int32_t));
    if (dst->literals == NULL) return false;
    memcpy(dst->literals, src->literals, src->n_literals * sizeof(int32_t));
    dst->n_literals = src->n_literals;
    dst->literals_cap = src->n_literals;
  }
  if (src->n_terms != 0) {
    dst->terms = (CfFarkasTerm*)malloc(src->n_terms * sizeof(CfFarkasTerm));
    if (dst->terms == NULL) return false;
    memcpy(dst->terms, src->terms, src->n_terms * sizeof(CfFarkasTerm));
    dst->n_terms = src->n_terms;
    dst->terms_cap = src->n_terms;
  }
  if (src->n_src != 0) {
    dst->src_literals = (int32_t*)malloc(src->n_src * sizeof(int32_t));
    if (dst->src_literals == NULL) return false;
    memcpy(dst->src_literals, src->src_literals, src->n_src * sizeof(int32_t));
    dst->n_src = src->n_src;
    dst->src_cap = src->n_src;
  }
  if (src->n_fix_ids != 0) {
    dst->fix_ids = (int64_t*)malloc(src->n_fix_ids * sizeof(int64_t));
    if (dst->fix_ids == NULL) return false;
    memcpy(dst->fix_ids, src->fix_ids, src->n_fix_ids * sizeof(int64_t));
    dst->n_fix_ids = src->n_fix_ids;
    dst->fix_ids_cap = src->n_fix_ids;
  }
  return true;
}

bool cf_farkas_staged_certificate_copy(CfFarkasStagedCertificate* dst,
                                       const CfFarkasStagedCertificate* src) {
  size_t i;
  cf_farkas_staged_certificate_free(dst);
  if (src == NULL) return true;
  dst->has_bounds = src->has_bounds;
  dst->declared_rows = src->declared_rows;
  dst->declared_nnz = src->declared_nnz;
  dst->declared_cited = src->declared_cited;
  dst->declared_bits = src->declared_bits;
  dst->declared_eff_nnz = src->declared_eff_nnz;
  dst->declared_work = src->declared_work;
  dst->has_refute = src->has_refute;
  if (src->has_formula_id) {
    if (!cf_farkas_staged_bind_formula_id(
            dst, src->formula_id_original != NULL ? src->formula_id_original : "")) {
      cf_farkas_staged_certificate_free(dst);
      return false;
    }
  }
  for (i = 0; i < src->n_records; ++i) {
    CfFarkasStagedRecord rec;
    if (!cf_staged_record_copy(&rec, &src->records[i])) {
      cf_farkas_staged_certificate_free(dst);
      return false;
    }
    if (!cfcert_grow((void**)&dst->records, &dst->records_cap, dst->n_records + 1,
                     sizeof(CfFarkasStagedRecord))) {
      cf_staged_record_clear(&rec);
      cf_farkas_staged_certificate_free(dst);
      return false;
    }
    dst->records[dst->n_records++] = rec;
  }
  if (src->n_refute_terms != 0) {
    dst->refute_terms =
        (CfFarkasTerm*)malloc(src->n_refute_terms * sizeof(CfFarkasTerm));
    if (dst->refute_terms == NULL) {
      cf_farkas_staged_certificate_free(dst);
      return false;
    }
    memcpy(dst->refute_terms, src->refute_terms,
           src->n_refute_terms * sizeof(CfFarkasTerm));
    dst->n_refute_terms = src->n_refute_terms;
    dst->refute_terms_cap = src->n_refute_terms;
  }
  return true;
}

static bool cf_staged_record_push_lit(CfFarkasStagedRecord* rec, int32_t lit) {
  if (!cfcert_grow((void**)&rec->literals, &rec->literals_cap, rec->n_literals + 1,
                   sizeof(int32_t)))
    return false;
  rec->literals[rec->n_literals++] = lit;
  return true;
}

static bool cf_bounds_key_eq(const CfFTok* tok, size_t eq, const char* word) {
  size_t wlen = strlen(word);
  return eq == wlen && memcmp(tok->p, word, eq) == 0;
}

static bool cf_parse_farkas_staged(CfLineSource* src, CfFarkasStagedCertificate* cert,
                                   char* err, size_t err_cap) {
  CfFarkasStagedCertificate out;
  CfI64Map ids;
  CfFTok* toks = NULL;
  size_t n_toks = 0, toks_cap = 0;
  bool saw_magic = false;
  bool saw_staged_flag = false;
  bool saw_end = false;
  bool refute_closed = false;
  bool in_seg = false;
  bool in_refute = false;
  uint64_t lineno = 0;
  const char* line = NULL;
  size_t line_len = 0, i;
  memset(&ids, 0, sizeof(ids));
  cf_farkas_staged_certificate_init(&out);
#define CF_STAGED_PERR(msg_) \
  do { \
    cf_set_err_line(err, err_cap, (msg_), lineno); \
    goto staged_parse_cleanup; \
  } while (0)
  while (cf_linesrc_next(src, &line, &line_len)) {
    ++lineno;
    if (line_len != 0 && line[line_len - 1] == '\r') --line_len;
    if (!cf_tokenize(line, line_len, &toks, &n_toks, &toks_cap))
      CF_STAGED_PERR("out of memory");
    if (n_toks == 0) continue;
    if (cf_tok_eq(&toks[0], "c")) {
      if (n_toks >= 3 && cf_tok_eq(&toks[1], "farkas-cert")) {
        if (!cf_tok_eq(&toks[2], "v2-staged"))
          CF_STAGED_PERR("unsupported farkas-cert version");
        saw_magic = true;
      } else if (n_toks >= 3 && cf_tok_eq(&toks[1], "formula_id_original")) {
        char* copy = (char*)malloc(toks[2].len + 1);
        if (copy == NULL) CF_STAGED_PERR("out of memory");
        memcpy(copy, toks[2].p, toks[2].len);
        copy[toks[2].len] = '\0';
        free(out.formula_id_original);
        out.formula_id_original = copy;
        out.has_formula_id = true;
      } else if (n_toks >= 3 && cf_tok_eq(&toks[1], "farkas_staged")) {
        if (!cf_tok_eq(&toks[2], "1")) CF_STAGED_PERR("farkas_staged must be 1");
        saw_staged_flag = true;
      } else if (n_toks >= 2 && cf_tok_eq(&toks[1], "bounds")) {
        uint64_t r = 0, z = 0, d = 0, b = 0, ze = 0, w = 0;
        bool hr = false, hz = false, hd = false, hb = false, he = false, hw = false;
        for (i = 2; i < n_toks; ++i) {
          size_t eq = 0, k;
          bool found_eq = false;
          uint64_t value = 0;
          CfFTok vt;
          for (k = 0; k < toks[i].len; ++k) {
            if (toks[i].p[k] == '=') {
              eq = k;
              found_eq = true;
              break;
            }
          }
          if (!found_eq) continue;
          vt.p = toks[i].p + eq + 1;
          vt.len = toks[i].len - eq - 1;
          if (!cf_tok_u64(&vt, &value)) CF_STAGED_PERR("bad bounds value");
          if (cf_bounds_key_eq(&toks[i], eq, "R")) {
            r = value;
            hr = true;
          } else if (cf_bounds_key_eq(&toks[i], eq, "Z")) {
            z = value;
            hz = true;
          } else if (cf_bounds_key_eq(&toks[i], eq, "D")) {
            d = value;
            hd = true;
          } else if (cf_bounds_key_eq(&toks[i], eq, "B")) {
            b = value;
            hb = true;
          } else if (cf_bounds_key_eq(&toks[i], eq, "Zeff")) {
            ze = value;
            he = true;
          } else if (cf_bounds_key_eq(&toks[i], eq, "W")) {
            w = value;
            hw = true;
          }
        }
        if (hr && hz && hd && hb && he && hw) {
          out.has_bounds = true;
          out.declared_rows = r;
          out.declared_nnz = z;
          out.declared_cited = d;
          out.declared_bits = b;
          out.declared_eff_nnz = ze;
          out.declared_work = w;
        }
      }
      continue;
    }
    if (cf_tok_eq(&toks[0], "end")) {
      saw_end = true;
      break;
    }
    if (!saw_magic) CF_STAGED_PERR("missing 'c farkas-cert v2-staged' header");
    if (cf_tok_eq(&toks[0], "endseg")) {
      if (!in_seg) CF_STAGED_PERR("endseg without seg");
      in_seg = false;
      if (in_refute) {
        in_refute = false;
        refute_closed = true;
      }
      continue;
    }
    if (cf_tok_eq(&toks[0], "term")) {
      int64_t rid = 0, mult = 0;
      CfFarkasTerm term;
      if (!in_seg) CF_STAGED_PERR("term outside segment");
      if (n_toks != 3 || !cf_tok_i64(&toks[1], &rid) || !cf_tok_i64(&toks[2], &mult))
        CF_STAGED_PERR("malformed term");
      term.id = rid;
      term.mult = mult;
      if (in_refute) {
        if (!cfcert_grow((void**)&out.refute_terms, &out.refute_terms_cap,
                         out.n_refute_terms + 1, sizeof(CfFarkasTerm)))
          CF_STAGED_PERR("out of memory");
        out.refute_terms[out.n_refute_terms++] = term;
      } else {
        CfFarkasStagedRecord* rec = &out.records[out.n_records - 1];
        if (!cfcert_grow((void**)&rec->terms, &rec->terms_cap, rec->n_terms + 1,
                         sizeof(CfFarkasTerm)))
          CF_STAGED_PERR("out of memory");
        rec->terms[rec->n_terms++] = term;
      }
      continue;
    }
    if (in_seg) CF_STAGED_PERR("directive inside segment");
    if (refute_closed) CF_STAGED_PERR("statement after refute segment");
    if (cf_tok_eq(&toks[0], "row")) {
      int64_t id = 0;
      int ins;
      CfFarkasStagedRecord rec;
      if (n_toks < 6 || !cf_tok_i64(&toks[1], &id)) CF_STAGED_PERR("malformed row");
      ins = cf_i64map_insert(&ids, id, 0);
      if (ins == 0) CF_STAGED_PERR("duplicate record id");
      if (ins < 0) CF_STAGED_PERR("out of memory");
      memset(&rec, 0, sizeof(rec));
      rec.id = id;
      rec.eq_ge_id = -1;
      rec.eq_le_id = -1;
      if (cf_tok_eq(&toks[2], "T1")) {
        rec.kind = CF_FARKAS_STAGE_T1;
        if (!cf_tok_eq(&toks[3], "ge")) CF_STAGED_PERR("T1 row must be ge");
      } else if (cf_tok_eq(&toks[2], "T2") || cf_tok_eq(&toks[2], "T2D")) {
        rec.kind = cf_tok_eq(&toks[2], "T2") ? CF_FARKAS_STAGE_T2
                                             : CF_FARKAS_STAGE_T2D;
        if (!cf_tok_eq(&toks[3], "le")) CF_STAGED_PERR("T2/T2D row must be le");
      } else {
        CF_STAGED_PERR("unknown row template");
      }
      rec.ge = cf_tok_eq(&toks[3], "ge");
      if (!cf_tok_i64(&toks[4], &rec.rhs)) CF_STAGED_PERR("bad row rhs");
      for (i = 5; i < n_toks; ++i) {
        int64_t lit = 0;
        if (!cf_tok_i64(&toks[i], &lit) || lit == 0 || lit < (int64_t)INT32_MIN ||
            lit > (int64_t)INT32_MAX) {
          cf_staged_record_clear(&rec);
          CF_STAGED_PERR("bad literal");
        }
        if (!cf_staged_record_push_lit(&rec, (int32_t)lit)) {
          cf_staged_record_clear(&rec);
          CF_STAGED_PERR("out of memory");
        }
      }
      if (!cfcert_grow((void**)&out.records, &out.records_cap, out.n_records + 1,
                       sizeof(CfFarkasStagedRecord))) {
        cf_staged_record_clear(&rec);
        CF_STAGED_PERR("out of memory");
      }
      out.records[out.n_records++] = rec;
      continue;
    }
    if (cf_tok_eq(&toks[0], "seg")) {
      if (n_toks >= 2 && cf_tok_eq(&toks[1], "refute")) {
        if (n_toks != 2) CF_STAGED_PERR("malformed refute segment");
        if (out.has_refute) CF_STAGED_PERR("duplicate refute segment");
        out.has_refute = true;
        in_seg = true;
        in_refute = true;
        continue;
      }
      {
        int64_t id = 0;
        int ins;
        CfFarkasStagedRecord rec;
        if (n_toks < 7 || !cf_tok_eq(&toks[2], "derive") ||
            !cf_tok_i64(&toks[1], &id))
          CF_STAGED_PERR("malformed seg");
        ins = cf_i64map_insert(&ids, id, 0);
        if (ins == 0) CF_STAGED_PERR("duplicate record id");
        if (ins < 0) CF_STAGED_PERR("out of memory");
        if (!cf_tok_eq(&toks[3], "ge") && !cf_tok_eq(&toks[3], "le"))
          CF_STAGED_PERR("seg sense must be ge/le");
        memset(&rec, 0, sizeof(rec));
        rec.id = id;
        rec.kind = CF_FARKAS_STAGE_DERIVED;
        rec.ge = cf_tok_eq(&toks[3], "ge");
        rec.eq_ge_id = -1;
        rec.eq_le_id = -1;
        if (!cf_tok_i64(&toks[4], &rec.rhs)) {
          cf_staged_record_clear(&rec);
          CF_STAGED_PERR("bad seg rhs");
        }
        for (i = 5; i < n_toks; ++i) {
          int64_t lit = 0;
          if (!cf_tok_i64(&toks[i], &lit) || lit == 0 || lit < (int64_t)INT32_MIN ||
              lit > (int64_t)INT32_MAX) {
            cf_staged_record_clear(&rec);
            CF_STAGED_PERR("bad literal");
          }
          if (!cf_staged_record_push_lit(&rec, (int32_t)lit)) {
            cf_staged_record_clear(&rec);
            CF_STAGED_PERR("out of memory");
          }
        }
        if (!cfcert_grow((void**)&out.records, &out.records_cap, out.n_records + 1,
                         sizeof(CfFarkasStagedRecord))) {
          cf_staged_record_clear(&rec);
          CF_STAGED_PERR("out of memory");
        }
        out.records[out.n_records++] = rec;
        in_seg = true;
        in_refute = false;
        continue;
      }
    }
    if (cf_tok_eq(&toks[0], "fix")) {
      int64_t id = 0, t = 0;
      int ins;
      CfFarkasStagedRecord rec;
      bool have_ge = false, have_le = false;
      if (n_toks < 4 || !cf_tok_i64(&toks[1], &id) || !cf_tok_i64(&toks[2], &t) ||
          t <= 0 || t > (int64_t)INT32_MAX)
        CF_STAGED_PERR("malformed fix");
      ins = cf_i64map_insert(&ids, id, 0);
      if (ins == 0) CF_STAGED_PERR("duplicate record id");
      if (ins < 0) CF_STAGED_PERR("out of memory");
      memset(&rec, 0, sizeof(rec));
      rec.id = id;
      rec.kind = CF_FARKAS_STAGE_FIX;
      rec.ge = true;
      rec.rhs = 1;
      rec.eq_ge_id = -1;
      rec.eq_le_id = -1;
      if (!cf_staged_record_push_lit(&rec, (int32_t)t)) {
        cf_staged_record_clear(&rec);
        CF_STAGED_PERR("out of memory");
      }
      for (i = 3; i < n_toks; ++i) {
        size_t eq = 0, k;
        bool found_eq = false;
        int64_t val = 0;
        CfFTok vt;
        for (k = 0; k < toks[i].len; ++k) {
          if (toks[i].p[k] == '=') {
            eq = k;
            found_eq = true;
            break;
          }
        }
        if (!found_eq) {
          cf_staged_record_clear(&rec);
          CF_STAGED_PERR("malformed fix premise");
        }
        vt.p = toks[i].p + eq + 1;
        vt.len = toks[i].len - eq - 1;
        if (!cf_tok_i64(&vt, &val)) {
          cf_staged_record_clear(&rec);
          CF_STAGED_PERR("malformed fix premise");
        }
        if (cf_bounds_key_eq(&toks[i], eq, "eq_ge")) {
          rec.eq_ge_id = val;
          have_ge = true;
        } else if (cf_bounds_key_eq(&toks[i], eq, "eq_le")) {
          rec.eq_le_id = val;
          have_le = true;
        }
      }
      if (!have_ge || !have_le) {
        cf_staged_record_clear(&rec);
        CF_STAGED_PERR("fix needs eq_ge and eq_le");
      }
      if (!cfcert_grow((void**)&out.records, &out.records_cap, out.n_records + 1,
                       sizeof(CfFarkasStagedRecord))) {
        cf_staged_record_clear(&rec);
        CF_STAGED_PERR("out of memory");
      }
      out.records[out.n_records++] = rec;
      continue;
    }
    if (cf_tok_eq(&toks[0], "restrict")) {
      int64_t id = 0, rhs = 0;
      int ins;
      CfFarkasStagedRecord rec;
      size_t src_at = n_toks, by_at = n_toks;
      if (n_toks < 4 || !cf_tok_i64(&toks[1], &id)) CF_STAGED_PERR("malformed restrict");
      ins = cf_i64map_insert(&ids, id, 0);
      if (ins == 0) CF_STAGED_PERR("duplicate record id");
      if (ins < 0) CF_STAGED_PERR("out of memory");
      if (!cf_tok_eq(&toks[2], "ge")) CF_STAGED_PERR("restrict must be ge");
      if (!cf_tok_i64(&toks[3], &rhs)) CF_STAGED_PERR("bad restrict rhs");
      for (i = 4; i < n_toks; ++i) {
        if (cf_tok_eq(&toks[i], "src") && src_at == n_toks)
          src_at = i;
        else if (cf_tok_eq(&toks[i], "by") && src_at != n_toks && by_at == n_toks)
          by_at = i;
      }
      if (src_at == n_toks || by_at == n_toks || src_at == 4 || by_at == src_at + 1 ||
          by_at + 1 >= n_toks)
        CF_STAGED_PERR("malformed restrict sections");
      memset(&rec, 0, sizeof(rec));
      rec.id = id;
      rec.kind = CF_FARKAS_STAGE_RESTRICT;
      rec.ge = true;
      rec.rhs = rhs;
      rec.eq_ge_id = -1;
      rec.eq_le_id = -1;
      for (i = 4; i < src_at; ++i) {
        int64_t lit = 0;
        if (!cf_tok_i64(&toks[i], &lit) || lit == 0 || lit < (int64_t)INT32_MIN ||
            lit > (int64_t)INT32_MAX ||
            !cf_staged_record_push_lit(&rec, (int32_t)lit)) {
          cf_staged_record_clear(&rec);
          CF_STAGED_PERR("bad restrict literal");
        }
      }
      for (i = src_at + 1; i < by_at; ++i) {
        int64_t lit = 0;
        if (!cf_tok_i64(&toks[i], &lit) || lit == 0 || lit < (int64_t)INT32_MIN ||
            lit > (int64_t)INT32_MAX) {
          cf_staged_record_clear(&rec);
          CF_STAGED_PERR("bad restrict literal");
        }
        if (!cfcert_grow((void**)&rec.src_literals, &rec.src_cap, rec.n_src + 1,
                         sizeof(int32_t))) {
          cf_staged_record_clear(&rec);
          CF_STAGED_PERR("out of memory");
        }
        rec.src_literals[rec.n_src++] = (int32_t)lit;
      }
      for (i = by_at + 1; i < n_toks; ++i) {
        int64_t fid = 0;
        if (!cf_tok_i64(&toks[i], &fid)) {
          cf_staged_record_clear(&rec);
          CF_STAGED_PERR("bad restrict fix id");
        }
        if (!cfcert_grow((void**)&rec.fix_ids, &rec.fix_ids_cap, rec.n_fix_ids + 1,
                         sizeof(int64_t))) {
          cf_staged_record_clear(&rec);
          CF_STAGED_PERR("out of memory");
        }
        rec.fix_ids[rec.n_fix_ids++] = fid;
      }
      if (!cfcert_grow((void**)&out.records, &out.records_cap, out.n_records + 1,
                       sizeof(CfFarkasStagedRecord))) {
        cf_staged_record_clear(&rec);
        CF_STAGED_PERR("out of memory");
      }
      out.records[out.n_records++] = rec;
      continue;
    }
    CF_STAGED_PERR("unknown directive");
  }
  if (src->error) {
    cf_set_err(err, err_cap, "out of memory");
    goto staged_parse_cleanup;
  }
  if (!saw_magic) {
    cf_set_err(err, err_cap, "missing 'c farkas-cert v2-staged' header");
    goto staged_parse_cleanup;
  }
  if (!saw_staged_flag) {
    cf_set_err(err, err_cap, "missing 'c farkas_staged 1' line");
    goto staged_parse_cleanup;
  }
  if (in_seg) {
    cf_set_err(err, err_cap, "unterminated segment");
    goto staged_parse_cleanup;
  }
  if (!saw_end) {
    cf_set_err(err, err_cap, "missing end terminator");
    goto staged_parse_cleanup;
  }
  if (!out.has_refute || out.n_refute_terms == 0) {
    cf_set_err(err, err_cap, "missing refute segment");
    goto staged_parse_cleanup;
  }
  *cert = out;
  free(toks);
  cf_i64map_clear(&ids);
  return true;
staged_parse_cleanup:
  free(toks);
  cf_i64map_clear(&ids);
  cf_farkas_staged_certificate_free(&out);
  cf_farkas_staged_certificate_init(cert);
  return false;
#undef CF_STAGED_PERR
}

bool cf_parse_farkas_staged_certificate(FILE* input, CfFarkasStagedCertificate* cert,
                                        char* err, size_t err_cap) {
  CfLineSource src;
  bool ok;
  cf_linesrc_init_file(&src, input);
  ok = cf_parse_farkas_staged(&src, cert, err, err_cap);
  cf_linesrc_clear(&src);
  return ok;
}

bool cf_parse_farkas_staged_certificate_text(const char* text, size_t len,
                                             CfFarkasStagedCertificate* cert, char* err,
                                             size_t err_cap) {
  CfLineSource src;
  bool ok;
  cf_linesrc_init_text(&src, text, len);
  ok = cf_parse_farkas_staged(&src, cert, err, err_cap);
  cf_linesrc_clear(&src);
  return ok;
}

static bool cf_write_lits(FILE* out, const int32_t* lits, size_t n) {
  bool ok = true;
  size_t i;
  for (i = 0; i < n; ++i) ok = ok && fprintf(out, " %d", (int)lits[i]) >= 0;
  return ok;
}

bool cf_write_farkas_staged_certificate(FILE* out, const CfFarkasStagedCertificate* cert) {
  bool ok = true;
  size_t i;
  ok = ok && fprintf(out, "c farkas-cert v2-staged\n") >= 0;
  if (cert->has_formula_id)
    ok = ok && fprintf(out, "c formula_id_original %s\n",
                       cert->formula_id_original != NULL ? cert->formula_id_original : "") >= 0;
  ok = ok && fprintf(out, "c farkas_staged 1\n") >= 0;
  if (cert->has_bounds)
    ok = ok && fprintf(out, "c bounds R=%llu Z=%llu D=%llu B=%llu Zeff=%llu W=%llu\n",
                       (unsigned long long)cert->declared_rows,
                       (unsigned long long)cert->declared_nnz,
                       (unsigned long long)cert->declared_cited,
                       (unsigned long long)cert->declared_bits,
                       (unsigned long long)cert->declared_eff_nnz,
                       (unsigned long long)cert->declared_work) >= 0;
  for (i = 0; i < cert->n_records; ++i) {
    const CfFarkasStagedRecord* rec = &cert->records[i];
    size_t j;
    switch (rec->kind) {
      case CF_FARKAS_STAGE_T1:
        ok = ok && fprintf(out, "row %lld T1 ge %lld", (long long)rec->id,
                           (long long)rec->rhs) >= 0;
        ok = ok && cf_write_lits(out, rec->literals, rec->n_literals);
        ok = ok && fprintf(out, "\n") >= 0;
        break;
      case CF_FARKAS_STAGE_T2:
        ok = ok && fprintf(out, "row %lld T2 le %lld", (long long)rec->id,
                           (long long)rec->rhs) >= 0;
        ok = ok && cf_write_lits(out, rec->literals, rec->n_literals);
        ok = ok && fprintf(out, "\n") >= 0;
        break;
      case CF_FARKAS_STAGE_T2D:
        ok = ok && fprintf(out, "row %lld T2D le %lld", (long long)rec->id,
                           (long long)rec->rhs) >= 0;
        ok = ok && cf_write_lits(out, rec->literals, rec->n_literals);
        ok = ok && fprintf(out, "\n") >= 0;
        break;
      case CF_FARKAS_STAGE_DERIVED:
        ok = ok && fprintf(out, "seg %lld derive %s %lld", (long long)rec->id,
                           rec->ge ? "ge" : "le", (long long)rec->rhs) >= 0;
        ok = ok && cf_write_lits(out, rec->literals, rec->n_literals);
        ok = ok && fprintf(out, "\n") >= 0;
        for (j = 0; j < rec->n_terms; ++j)
          ok = ok && fprintf(out, "term %lld %lld\n", (long long)rec->terms[j].id,
                             (long long)rec->terms[j].mult) >= 0;
        ok = ok && fprintf(out, "endseg\n") >= 0;
        break;
      case CF_FARKAS_STAGE_FIX:
        ok = ok && fprintf(out, "fix %lld %d eq_ge=%lld eq_le=%lld\n",
                           (long long)rec->id,
                           rec->n_literals != 0 ? (int)rec->literals[0] : 0,
                           (long long)rec->eq_ge_id, (long long)rec->eq_le_id) >= 0;
        break;
      case CF_FARKAS_STAGE_RESTRICT:
        ok = ok && fprintf(out, "restrict %lld ge %lld", (long long)rec->id,
                           (long long)rec->rhs) >= 0;
        ok = ok && cf_write_lits(out, rec->literals, rec->n_literals);
        ok = ok && fprintf(out, " src") >= 0;
        ok = ok && cf_write_lits(out, rec->src_literals, rec->n_src);
        ok = ok && fprintf(out, " by") >= 0;
        for (j = 0; j < rec->n_fix_ids; ++j)
          ok = ok && fprintf(out, " %lld", (long long)rec->fix_ids[j]) >= 0;
        ok = ok && fprintf(out, "\n") >= 0;
        break;
    }
  }
  if (cert->has_refute) {
    size_t j;
    ok = ok && fprintf(out, "seg refute\n") >= 0;
    for (j = 0; j < cert->n_refute_terms; ++j)
      ok = ok && fprintf(out, "term %lld %lld\n", (long long)cert->refute_terms[j].id,
                         (long long)cert->refute_terms[j].mult) >= 0;
    ok = ok && fprintf(out, "endseg\n") >= 0;
  }
  ok = ok && fprintf(out, "end\n") >= 0;
  return ok;
}

/* Normalised >= form of a val()-form row: SUM coeff[v]*x_v >= rhs. */
typedef struct {
  CfCoeffMap coeff;
  CfI128 rhs;
} CfStagedLin;

static void cf_staged_lin_clear(CfStagedLin* lin) { cf_coeffmap_clear(&lin->coeff); }

static bool cf_staged_lin_from_val(bool ge, int64_t rhs_val, const int32_t* lits,
                                   size_t n, CfStagedLin* out) {
  uint64_t neg = 0;
  size_t i;
  CfI128 base, neg128, r;
  memset(out, 0, sizeof(*out));
  for (i = 0; i < n; ++i) {
    int64_t var = cf_lit_var_i64(lits[i]);
    CfCoeffEntry* slot;
    CfI128 delta;
    if (var > (int64_t)INT32_MAX) return false;
    slot = cf_coeffmap_get_or_insert(&out->coeff, (int32_t)var);
    if (slot == NULL) return false;
    delta = cf_i128_from_i64(lits[i] > 0 ? 1 : -1);
    (void)cf_add128(&slot->val, &delta);
    if (lits[i] < 0) ++neg;
  }
  base = cf_i128_from_i64(rhs_val);
  neg128 = cf_i128_from_i64((int64_t)neg);
  if (ge) {
    CfI128 nn = cf_i128_neg(neg128);
    r = base;
    (void)cf_add128(&r, &nn);
  } else {
    CfI128 nn = cf_i128_neg(base);
    size_t k;
    r = neg128;
    (void)cf_add128(&r, &nn);
    for (k = 0; k < out->coeff.n; ++k)
      out->coeff.entries[k].val = cf_i128_neg(out->coeff.entries[k].val);
  }
  out->rhs = r;
  return true;
}

static bool cf_staged_lin_equal(const CfStagedLin* a, const CfStagedLin* b) {
  size_t na = 0, nb = 0, i;
  if (!cf_i128_eq(&a->rhs, &b->rhs)) return false;
  for (i = 0; i < a->coeff.n; ++i) {
    if (!cf_i128_is_zero(&a->coeff.entries[i].val)) ++na;
  }
  for (i = 0; i < b->coeff.n; ++i) {
    if (!cf_i128_is_zero(&b->coeff.entries[i].val)) ++nb;
  }
  if (na != nb) return false;
  for (i = 0; i < a->coeff.n; ++i) {
    CfI128 bv;
    if (cf_i128_is_zero(&a->coeff.entries[i].val)) continue;
    if (!cf_coeffmap_find(&b->coeff, a->coeff.entries[i].var, &bv)) return false;
    if (cf_i128_is_zero(&bv)) return false;
    if (!cf_i128_eq(&a->coeff.entries[i].val, &bv)) return false;
  }
  return true;
}

typedef struct {
  CfStagedLin lin;
  bool ge;
  uint64_t nnz;
  CfFarkasStagedKind kind;
  int32_t fix_var;
} CfStagedProc;

static bool cf_staged_aggregate(const CfFarkasTerm* terms, size_t n_terms,
                                const CfStagedProc* procs, const CfI64Map* by_id,
                                CfStagedLin* agg, uint64_t* zeff_add, uint64_t* bits_max,
                                char* err, size_t err_cap) {
  size_t ti;
  if (n_terms == 0) {
    cf_set_err(err, err_cap, "empty segment");
    return false;
  }
  for (ti = 0; ti < n_terms; ++ti) {
    int64_t rec_id = terms[ti].id;
    int64_t mult = terms[ti].mult;
    int64_t pidx = -1;
    const CfStagedProc* prem;
    int64_t norm_mult;
    size_t ci;
    if (!cf_i64map_find(by_id, rec_id, &pidx)) {
      cf_set_err(err, err_cap, "segment cites unknown/later record");
      return false;
    }
    if (mult == 0) {
      cf_set_err(err, err_cap, "zero segment multiplier");
      return false;
    }
    if (mult == INT64_MIN) {
      cf_set_err(err, err_cap, "segment multiplier overflow");
      return false;
    }
    prem = &procs[pidx];
    if (prem->ge && mult < 0) {
      cf_set_err(err, err_cap, "segment sign invalid for ge premise");
      return false;
    }
    if (!prem->ge && mult > 0) {
      cf_set_err(err, err_cap, "segment sign invalid for le premise");
      return false;
    }
    norm_mult = prem->ge ? mult : -mult;
    if (cf_abs_bit_length(mult) > *bits_max) *bits_max = cf_abs_bit_length(mult);
    if (cf_abs_bit_length(mult) > CF_MAX_FARKAS_MULT_BITS) {
      cf_set_err(err, err_cap, "cap_exceeded multiplier bits");
      return false;
    }
    if (prem->nnz > CF_MAX_FARKAS_STAGED_ZEFF ||
        *zeff_add > CF_MAX_FARKAS_STAGED_ZEFF - prem->nnz) {
      cf_set_err(err, err_cap, "cap_exceeded Zeff");
      return false;
    }
    *zeff_add += prem->nnz;
    for (ci = 0; ci < prem->lin.coeff.n; ++ci) {
      const CfCoeffEntry* ce = &prem->lin.coeff.entries[ci];
      int sign = 0;
      CfI128 delta;
      CfCoeffEntry* slot;
      if (cf_i128_is_zero(&ce->val)) continue;
      if (!cf_i128_pm1(&ce->val, &sign)) {
        cf_set_err(err, err_cap, "premise coefficient not +-1");
        return false;
      }
      delta = cf_i128_from_i64(norm_mult);
      if (sign < 0) delta = cf_i128_neg(delta);
      slot = cf_coeffmap_get_or_insert(&agg->coeff, ce->var);
      if (slot == NULL) {
        cf_set_err(err, err_cap, "out of memory");
        return false;
      }
      if (!cf_add128(&slot->val, &delta)) {
        cf_set_err(err, err_cap, "exact accumulation overflow");
        return false;
      }
    }
    {
      int64_t prem_rhs = 0;
      uint64_t mag;
      CfI128 delta;
      if (!cf_i128_fits_i64(&prem->lin.rhs, &prem_rhs)) {
        cf_set_err(err, err_cap, "premise rhs out of range");
        return false;
      }
      mag = prem_rhs < 0 ? ~((uint64_t)prem_rhs) + 1 : (uint64_t)prem_rhs;
      if (!cf_i128_from_mul_i64_u64(norm_mult, mag, &delta)) {
        cf_set_err(err, err_cap, "exact accumulation overflow");
        return false;
      }
      if (prem_rhs < 0) delta = cf_i128_neg(delta);
      if (!cf_add128(&agg->rhs, &delta)) {
        cf_set_err(err, err_cap, "exact accumulation overflow");
        return false;
      }
    }
  }
  if (!cf_coeffmap_erase_zeros(&agg->coeff)) {
    cf_set_err(err, err_cap, "out of memory");
    return false;
  }
  return true;
}

static bool cf_staged_cite(CfCitedSet* cited, uint64_t* d_scan, const int32_t* clause,
                           size_t n, int32_t** scratch, size_t* scratch_cap) {
  int ins;
  if (n != 0) {
    if (!cfcert_grow((void**)scratch, scratch_cap, n, sizeof(int32_t))) return false;
    memcpy(*scratch, clause, n * sizeof(int32_t));
    qsort(*scratch, n, sizeof(int32_t), cfcert_cmp_i32);
  } else if (*scratch == NULL) {
    /* keep a non-NULL scratch pointer for the sorter with n == 0 */
    if (!cfcert_grow((void**)scratch, scratch_cap, 1, sizeof(int32_t))) return false;
  }
  ins = cf_cited_set_insert(cited, *scratch, n);
  if (ins < 0) return false;
  if (ins == 1) {
    if ((uint64_t)n > CF_MAX_FARKAS_D || *d_scan > CF_MAX_FARKAS_D - (uint64_t)n)
      return false;
    *d_scan += (uint64_t)n;
  }
  return true;
}

static bool cf_staged_pair_precheck(uint64_t n, uint64_t width, uint64_t d_scan) {
  uint64_t pairs, est;
  if (n < 2) return true;
  pairs = n * (n - 1) / 2;
  if (pairs > UINT64_MAX / width) return false;
  est = pairs * width;
  return !(est > CF_MAX_FARKAS_D || d_scan > CF_MAX_FARKAS_D - est);
}

static void cf_staged_result_set_message(CfFarkasStagedCheckResult* result,
                                         const char* msg) {
  (void)snprintf(result->message, sizeof(result->message), "%s",
                 msg != NULL ? msg : "");
}

CfFarkasStagedCheckResult cf_check_farkas_staged(const CfCnf* cnf,
                                                 const CfFarkasStagedCertificate* cert,
                                                 const char* expected_formula_id) {
  CfFarkasStagedCheckResult result;
  CfClauseIndex clause_index;
  CfBinSet binset;
  CfCitedSet cited;
  CfI64Map by_id, cert_rec_by_id, fixed_var, lit_to_s;
  CfStagedProc* procs = NULL;
  int32_t* scratch = NULL;
  size_t scratch_cap = 0;
  uint64_t d_scan = 0, nnz = 0, zeff = 0, bits = 0;
  size_t i;
  memset(&result, 0, sizeof(result));
  memset(&clause_index, 0, sizeof(clause_index));
  memset(&binset, 0, sizeof(binset));
  memset(&cited, 0, sizeof(cited));
  memset(&by_id, 0, sizeof(by_id));
  memset(&cert_rec_by_id, 0, sizeof(cert_rec_by_id));
  memset(&fixed_var, 0, sizeof(fixed_var));
  memset(&lit_to_s, 0, sizeof(lit_to_s));
  if (cert != NULL && cert->has_formula_id && cert->formula_id_original != NULL) {
    (void)snprintf(result.formula_id_original, sizeof(result.formula_id_original), "%s",
                   cert->formula_id_original);
  }
#define CF_STAGED_FAIL(msg_) \
  do { \
    result.ok = false; \
    result.refuted = false; \
    cf_staged_result_set_message(&result, (msg_)); \
    goto staged_done; \
  } while (0)
  if (expected_formula_id != NULL && expected_formula_id[0] != '\0') {
    if (cert == NULL || !cert->has_formula_id)
      CF_STAGED_FAIL("certificate has no formula_id_original");
    if (cert->formula_id_original == NULL ||
        strcmp(cert->formula_id_original, expected_formula_id) != 0)
      CF_STAGED_FAIL("formula_id_original mismatch");
  }
  if (cert == NULL || cert->n_records == 0) CF_STAGED_FAIL("empty staged certificate");
  if (!cert->has_refute || cert->n_refute_terms == 0) CF_STAGED_FAIL("missing refute segment");
  if ((uint64_t)cert->n_records > CF_MAX_FARKAS_ROWS) CF_STAGED_FAIL("cap_exceeded rows");
  for (i = 0; i < cert->n_records; ++i) {
    int ins = cf_i64map_insert(&cert_rec_by_id, cert->records[i].id, (int64_t)i);
    if (ins == 0) CF_STAGED_FAIL("duplicate record id");
    if (ins < 0) CF_STAGED_FAIL("out of memory");
  }
  if (cnf == NULL) CF_STAGED_FAIL("out of memory");
  if (!cf_clause_index_build(cnf, &clause_index) || !cf_binset_build(cnf, &binset))
    CF_STAGED_FAIL("out of memory");
  procs = (CfStagedProc*)calloc(cert->n_records, sizeof(CfStagedProc));
  if (procs == NULL) CF_STAGED_FAIL("out of memory");

  for (i = 0; i < cert->n_records; ++i) {
    const CfFarkasStagedRecord* rec = &cert->records[i];
    size_t size = rec->n_literals;
    bool is_t2 = rec->kind == CF_FARKAS_STAGE_T2 || rec->kind == CF_FARKAS_STAGE_T2D;
    CfStagedProc* proc = &procs[i];
    int vrc;
    if (!is_t2 && size < 1) CF_STAGED_FAIL("staged record is empty");
    if (is_t2 && size < 2) CF_STAGED_FAIL("staged T2/T2D row needs at least 2 literals");
    vrc = cf_row_var_check(rec->literals, size);
    if (vrc >= 0 && vrc != 1) CF_STAGED_FAIL("repeated variable in staged record");
    if (vrc < 0) CF_STAGED_FAIL("out of memory");
    if ((uint64_t)size > CF_MAX_FARKAS_Z || nnz > CF_MAX_FARKAS_Z - (uint64_t)size)
      CF_STAGED_FAIL("cap_exceeded Z");
    nnz += (uint64_t)size;
    proc->ge = rec->ge;
    proc->nnz = (uint64_t)size;
    proc->kind = rec->kind;
    switch (rec->kind) {
      case CF_FARKAS_STAGE_T1: {
        int present;
        if (!rec->ge || rec->rhs != 1) CF_STAGED_FAIL("T1 staged row must be ge 1");
        present = cf_clause_index_contains(&clause_index, rec->literals, size, &scratch,
                                           &scratch_cap);
        if (present < 0) CF_STAGED_FAIL("out of memory");
        if (!present) CF_STAGED_FAIL("T1 row is not a clause of the CNF");
        if (!cf_staged_cite(&cited, &d_scan, rec->literals, size, &scratch, &scratch_cap))
          CF_STAGED_FAIL("cap_exceeded D");
        break;
      }
      case CF_FARKAS_STAGE_T2: {
        size_t a, b2;
        if (rec->ge || rec->rhs != 1) CF_STAGED_FAIL("T2 staged row must be le 1");
        if (!cf_staged_pair_precheck((uint64_t)size, 2, d_scan))
          CF_STAGED_FAIL("cap_exceeded D");
        if (cf_missing_pairs(rec->literals, size, &binset) != 0)
          CF_STAGED_FAIL("T2 row has a missing pair clause");
        for (a = 0; a < size; ++a) {
          for (b2 = a + 1; b2 < size; ++b2) {
            int32_t pair[2];
            pair[0] = (int32_t)(-(int64_t)rec->literals[a]);
            pair[1] = (int32_t)(-(int64_t)rec->literals[b2]);
            if (!cf_staged_cite(&cited, &d_scan, pair, 2, &scratch, &scratch_cap))
              CF_STAGED_FAIL("cap_exceeded D");
          }
        }
        break;
      }
      case CF_FARKAS_STAGE_T2D: {
        size_t a, b2;
        if (rec->ge || rec->rhs != 1) CF_STAGED_FAIL("T2D staged row must be le 1");
        if (!cf_staged_pair_precheck((uint64_t)size, 4, d_scan))
          CF_STAGED_FAIL("cap_exceeded D");
        for (a = 0; a < size; ++a) {
          for (b2 = a + 1; b2 < size; ++b2) {
            int32_t la = rec->literals[a], lb = rec->literals[b2];
            int64_t sa = 0, sb = 0;
            int present;
            int32_t width4[4];
            if (!cf_i64map_find(&lit_to_s, (int64_t)la, &sa) ||
                !cf_i64map_find(&lit_to_s, (int64_t)lb, &sb))
              CF_STAGED_FAIL("T2D literal has no restricted source clause");
            if (sa == sb) CF_STAGED_FAIL("T2D pair from same hole");
            {
              int64_t dummy = 0;
              if (!cf_i64map_find(&fixed_var, sa, &dummy) ||
                  !cf_i64map_find(&fixed_var, sb, &dummy))
                CF_STAGED_FAIL("T2D restricting fix missing");
            }
            width4[0] = (int32_t)(-sa);
            width4[1] = (int32_t)(-sb);
            width4[2] = (int32_t)(-(int64_t)la);
            width4[3] = (int32_t)(-(int64_t)lb);
            present = cf_clause_index_contains(&clause_index, width4, 4, &scratch,
                                               &scratch_cap);
            if (present < 0) CF_STAGED_FAIL("out of memory");
            if (!present) CF_STAGED_FAIL("T2D pair has no width-4 source clause");
            if (!cf_staged_cite(&cited, &d_scan, width4, 4, &scratch, &scratch_cap))
              CF_STAGED_FAIL("cap_exceeded D");
          }
        }
        break;
      }
      case CF_FARKAS_STAGE_DERIVED: {
        CfStagedLin agg;
        char err[256];
        CfStagedLin claimed;
        bool claimed_ok;
        memset(&agg, 0, sizeof(agg));
        err[0] = '\0';
        if (!cf_staged_aggregate(rec->terms, rec->n_terms, procs, &by_id, &agg, &zeff,
                                 &bits, err, sizeof(err))) {
          cf_staged_lin_clear(&agg);
          (void)snprintf(result.message, sizeof(result.message), "derive segment: %.239s",
                         err);
          result.ok = false;
          result.refuted = false;
          goto staged_done;
        }
        claimed_ok = cf_staged_lin_from_val(rec->ge, rec->rhs, rec->literals, size,
                                            &claimed);
        if (!claimed_ok) {
          cf_staged_lin_clear(&agg);
          cf_staged_lin_clear(&claimed);
          CF_STAGED_FAIL("out of memory");
        }
        if (!cf_staged_lin_equal(&agg, &claimed)) {
          cf_staged_lin_clear(&agg);
          cf_staged_lin_clear(&claimed);
          CF_STAGED_FAIL("derive segment does not recompute the claimed row");
        }
        cf_staged_lin_clear(&claimed);
        proc->lin = agg;
        break;
      }
      case CF_FARKAS_STAGE_FIX: {
        int32_t t;
        int64_t ige_idx = -1, ile_idx = -1, ge_rec_idx = -1, le_rec_idx = -1;
        const CfFarkasStagedRecord *ge_rec, *le_rec;
        int32_t* s_ge = NULL;
        int32_t* s_le = NULL;
        size_t n_s, si;
        bool supports_equal;
        int ins;
        if (!rec->ge || rec->rhs != 1 || size != 1)
          CF_STAGED_FAIL("fix record must be the unit ge 1 row {+t}");
        t = rec->literals[0];
        if (t <= 0) CF_STAGED_FAIL("fix var must be positive");
        if (!cf_i64map_find(&by_id, rec->eq_ge_id, &ige_idx) ||
            !cf_i64map_find(&by_id, rec->eq_le_id, &ile_idx))
          CF_STAGED_FAIL("fix cites unknown/later premise row");
        if (!cf_i64map_find(&cert_rec_by_id, rec->eq_ge_id, &ge_rec_idx) ||
            !cf_i64map_find(&cert_rec_by_id, rec->eq_le_id, &le_rec_idx))
          CF_STAGED_FAIL("fix premise row not found");
        ge_rec = &cert->records[ge_rec_idx];
        le_rec = &cert->records[le_rec_idx];
        if (!ge_rec->ge || ge_rec->rhs != 1 || le_rec->ge || le_rec->rhs != 1)
          CF_STAGED_FAIL("T-EQ1 equality premises must be >=1 and <=1 rows");
        n_s = ge_rec->n_literals;
        s_ge = (int32_t*)malloc((n_s != 0 ? n_s : 1) * sizeof(int32_t));
        s_le = (int32_t*)malloc((le_rec->n_literals != 0 ? le_rec->n_literals : 1) *
                                sizeof(int32_t));
        if (s_ge == NULL || s_le == NULL) {
          free(s_ge);
          free(s_le);
          CF_STAGED_FAIL("out of memory");
        }
        if (n_s != 0) memcpy(s_ge, ge_rec->literals, n_s * sizeof(int32_t));
        if (le_rec->n_literals != 0)
          memcpy(s_le, le_rec->literals, le_rec->n_literals * sizeof(int32_t));
        qsort(s_ge, n_s, sizeof(int32_t), cfcert_cmp_i32);
        qsort(s_le, le_rec->n_literals, sizeof(int32_t), cfcert_cmp_i32);
        supports_equal = n_s == le_rec->n_literals &&
                         (n_s == 0 ||
                          memcmp(s_ge, s_le, n_s * sizeof(int32_t)) == 0);
        if (!supports_equal) {
          free(s_ge);
          free(s_le);
          CF_STAGED_FAIL("T-EQ1 premises disagree on support");
        }
        if (n_s == 0) {
          free(s_ge);
          free(s_le);
          CF_STAGED_FAIL("T-EQ1 support is empty");
        }
        for (si = 0; si < n_s; ++si) {
          int32_t lit = s_ge[si];
          if (lit <= 0) {
            free(s_ge);
            free(s_le);
            CF_STAGED_FAIL("T-EQ1 prototype needs positive support literals");
          }
          if (lit == t) {
            free(s_ge);
            free(s_le);
            CF_STAGED_FAIL("T-EQ1 fix var inside support");
          }
          if (!cf_binset_contains(&binset, -(int64_t)lit, (int64_t)t)) {
            free(s_ge);
            free(s_le);
            CF_STAGED_FAIL("T-EQ1 premise binary missing for a support literal");
          }
        }
        if (!cf_staged_pair_precheck((uint64_t)n_s, 2, d_scan)) {
          free(s_ge);
          free(s_le);
          CF_STAGED_FAIL("cap_exceeded D");
        }
        for (si = 0; si < n_s; ++si) {
          int32_t pair[2];
          pair[0] = (int32_t)(-(int64_t)s_ge[si]);
          pair[1] = t;
          if (!cf_staged_cite(&cited, &d_scan, pair, 2, &scratch, &scratch_cap)) {
            free(s_ge);
            free(s_le);
            CF_STAGED_FAIL("cap_exceeded D");
          }
        }
        {
          CfStagedLin expect_ge, expect_le;
          bool ok_ge = cf_staged_lin_from_val(true, 1, s_ge, n_s, &expect_ge);
          bool called_le = ok_ge;
          bool ok_le = called_le &&
                       cf_staged_lin_from_val(false, 1, s_le, n_s, &expect_le);
          bool eq_ok = ok_ge && ok_le &&
                       cf_staged_lin_equal(&procs[ige_idx].lin, &expect_ge) &&
                       cf_staged_lin_equal(&procs[ile_idx].lin, &expect_le);
          cf_staged_lin_clear(&expect_ge);
          if (called_le) cf_staged_lin_clear(&expect_le);
          free(s_ge);
          free(s_le);
          if (!ok_ge || !ok_le) CF_STAGED_FAIL("out of memory");
          if (!eq_ok) CF_STAGED_FAIL("T-EQ1 premise rows are not the claimed equalities");
        }
        ins = cf_i64map_insert(&fixed_var, (int64_t)t, rec->id);
        if (ins == 0) CF_STAGED_FAIL("duplicate fix for the same var");
        if (ins < 0) CF_STAGED_FAIL("out of memory");
        proc->fix_var = t;
        break;
      }
      case CF_FARKAS_STAGE_RESTRICT: {
        int32_t* removed = NULL;
        size_t n_removed = 0, removed_cap = 0;
        int64_t* seen_fix = NULL;
        size_t si, fi;
        bool oom = false;
        if (!rec->ge || rec->rhs != 1) CF_STAGED_FAIL("restrict row must be ge 1");
        if (rec->n_src == 0 || rec->n_fix_ids == 0)
          CF_STAGED_FAIL("restrict needs a source clause and at least one fix");
        if (cf_row_var_check(rec->src_literals, rec->n_src) != 1)
          CF_STAGED_FAIL("restrict source has a repeated variable");
        {
          int present = cf_clause_index_contains(&clause_index, rec->src_literals,
                                                 rec->n_src, &scratch, &scratch_cap);
          if (present < 0) CF_STAGED_FAIL("out of memory");
          if (!present) CF_STAGED_FAIL("restrict source is not a clause of the CNF");
        }
        if (!cf_staged_cite(&cited, &d_scan, rec->src_literals, rec->n_src, &scratch,
                            &scratch_cap))
          CF_STAGED_FAIL("cap_exceeded D");
        seen_fix = (int64_t*)malloc(rec->n_fix_ids * sizeof(int64_t));
        if (seen_fix == NULL) CF_STAGED_FAIL("out of memory");
        for (fi = 0; fi < rec->n_fix_ids; ++fi) {
          int64_t fid = rec->fix_ids[fi];
          int64_t fidx = -1;
          bool dup = false;
          size_t sj;
          for (sj = 0; sj < fi; ++sj) {
            if (seen_fix[sj] == fid) dup = true;
          }
          if (dup) {
            free(seen_fix);
            free(removed);
            CF_STAGED_FAIL("duplicate restrict fix");
          }
          seen_fix[fi] = fid;
          if (!cf_i64map_find(&by_id, fid, &fidx) ||
              procs[fidx].kind != CF_FARKAS_STAGE_FIX) {
            free(seen_fix);
            free(removed);
            CF_STAGED_FAIL("restrict cites unknown/later/non-fix record");
          }
          {
            int32_t neg_t = (int32_t)(-(int64_t)procs[fidx].fix_var);
            bool exists = false;
            size_t sj2;
            for (sj2 = 0; sj2 < n_removed; ++sj2) {
              if (removed[sj2] == neg_t) exists = true;
            }
            if (!exists) {
              if (!cfcert_grow((void**)&removed, &removed_cap, n_removed + 1,
                               sizeof(int32_t)))
                oom = true;
              else
                removed[n_removed++] = neg_t;
            }
          }
          if (oom) {
            free(seen_fix);
            free(removed);
            CF_STAGED_FAIL("out of memory");
          }
        }
        free(seen_fix);
        seen_fix = NULL;
        for (si = 0; si < n_removed; ++si) {
          bool found = false;
          size_t sj;
          for (sj = 0; sj < rec->n_src; ++sj) {
            if (rec->src_literals[sj] == removed[si]) found = true;
          }
          if (!found) {
            free(removed);
            CF_STAGED_FAIL("restrict fix var does not occur negated in source");
          }
        }
        {
          int32_t* remaining = (int32_t*)malloc(
              (rec->n_src != 0 ? rec->n_src : 1) * sizeof(int32_t));
          int32_t* out_sorted = (int32_t*)malloc((size != 0 ? size : 1) * sizeof(int32_t));
          size_t n_remaining = 0;
          bool rem_ok;
          if (remaining == NULL || out_sorted == NULL) {
            free(remaining);
            free(out_sorted);
            free(removed);
            CF_STAGED_FAIL("out of memory");
          }
          for (si = 0; si < rec->n_src; ++si) {
            bool is_removed = false;
            size_t sj;
            for (sj = 0; sj < n_removed; ++sj) {
              if (removed[sj] == rec->src_literals[si]) is_removed = true;
            }
            if (!is_removed) remaining[n_remaining++] = rec->src_literals[si];
          }
          free(removed);
          removed = NULL;
          if (size != 0) memcpy(out_sorted, rec->literals, size * sizeof(int32_t));
          qsort(remaining, n_remaining, sizeof(int32_t), cfcert_cmp_i32);
          qsort(out_sorted, size, sizeof(int32_t), cfcert_cmp_i32);
          rem_ok = n_remaining == size &&
                   (size == 0 ||
                    memcmp(remaining, out_sorted, size * sizeof(int32_t)) == 0);
          free(remaining);
          free(out_sorted);
          if (!rem_ok) CF_STAGED_FAIL("restrict output is not source minus fixed literals");
        }
        if (rec->n_fix_ids == 1) {
          int64_t fidx = -1;
          int32_t t;
          (void)cf_i64map_find(&by_id, rec->fix_ids[0], &fidx);
          t = procs[fidx].fix_var;
          for (si = 0; si < size; ++si) {
            int32_t lit = rec->literals[si];
            int64_t existing = 0;
            if (cf_i64map_find(&lit_to_s, (int64_t)lit, &existing)) {
              if (existing != (int64_t)t)
                CF_STAGED_FAIL("literal restricted from two different fixes");
            } else {
              int ins2 = cf_i64map_insert(&lit_to_s, (int64_t)lit, (int64_t)t);
              if (ins2 < 0) CF_STAGED_FAIL("out of memory");
            }
          }
        }
        break;
      }
    }
    if (rec->kind != CF_FARKAS_STAGE_DERIVED) {
      if (!cf_staged_lin_from_val(rec->ge, rec->rhs, rec->literals, size, &proc->lin))
        CF_STAGED_FAIL("out of memory");
    }
    proc->ge = rec->ge;
    {
      int ins = cf_i64map_insert(&by_id, rec->id, (int64_t)i);
      if (ins < 0) CF_STAGED_FAIL("out of memory");
      if (ins == 0) CF_STAGED_FAIL("duplicate record id");
    }
  }

  {
    CfStagedLin agg;
    char err[256];
    CfI128 zero128;
    memset(&agg, 0, sizeof(agg));
    memset(&zero128, 0, sizeof(zero128));
    err[0] = '\0';
    if (!cf_staged_aggregate(cert->refute_terms, cert->n_refute_terms, procs, &by_id,
                             &agg, &zeff, &bits, err, sizeof(err))) {
      cf_staged_lin_clear(&agg);
      (void)snprintf(result.message, sizeof(result.message), "refute segment: %.239s", err);
      result.ok = false;
      result.refuted = false;
      goto staged_done;
    }
    if (agg.coeff.n != 0) {
      cf_staged_lin_clear(&agg);
      CF_STAGED_FAIL("refute segment has nonzero coefficient");
    }
    if (!cf_i128_greater(&agg.rhs, &zero128)) {
      cf_staged_lin_clear(&agg);
      CF_STAGED_FAIL("no contradiction (margin <= 0)");
    }
    result.rows = cert->n_records;
    result.cited = d_scan;
    result.nnz = nnz;
    result.eff_nnz = zeff;
    result.bits = bits;
    {
      uint64_t words = (bits + 63) / 64;
      if (words != 0 && zeff > (UINT64_MAX - d_scan) / words) {
        cf_staged_lin_clear(&agg);
        CF_STAGED_FAIL("cap_exceeded W");
      }
      result.work = d_scan + zeff * words;
    }
    {
      int64_t m = 0;
      if (agg.rhs.hi == 0 && agg.rhs.lo <= (uint64_t)INT64_MAX)
        m = (int64_t)agg.rhs.lo;
      else
        m = INT64_MAX;
      result.margin = m;
    }
    cf_staged_lin_clear(&agg);
  }
  if (cert->has_bounds &&
      (cert->declared_rows != result.rows || cert->declared_nnz != nnz ||
       cert->declared_cited != d_scan || cert->declared_bits != bits ||
       cert->declared_eff_nnz != zeff || cert->declared_work != result.work))
    CF_STAGED_FAIL("declared bounds mismatch");
  result.ok = true;
  result.refuted = true;
  cf_staged_result_set_message(&result, "staged Farkas refutation verified");
staged_done:
  cfp_free(scratch); /* cfcert_grow-grown (see pairing note at top) */
  if (procs != NULL) {
    size_t pi;
    for (pi = 0; pi < cert->n_records; ++pi) cf_staged_lin_clear(&procs[pi].lin);
    free(procs);
  }
  cf_i64map_clear(&by_id);
  cf_i64map_clear(&cert_rec_by_id);
  cf_i64map_clear(&fixed_var);
  cf_i64map_clear(&lit_to_s);
  cf_cited_set_clear(&cited);
  cf_clause_index_clear(&clause_index);
  cf_binset_clear(&binset);
  return result;
#undef CF_STAGED_FAIL
}

CfFarkasStagedCheckResult cf_check_farkas_staged_file(const CfCnf* cnf, FILE* cert_text_in,
                                                      const char* expected_formula_id) {
  CfFarkasStagedCertificate cert;
  CfFarkasStagedCheckResult result;
  char error[256];
  cf_farkas_staged_certificate_init(&cert);
  memset(&result, 0, sizeof(result));
  error[0] = '\0';
  if (!cf_parse_farkas_staged_certificate(cert_text_in, &cert, error, sizeof(error))) {
    result.ok = false;
    result.refuted = false;
    (void)snprintf(result.message, sizeof(result.message), "parse error: %.242s", error);
    return result;
  }
  result = cf_check_farkas_staged(cnf, &cert, expected_formula_id);
  cf_farkas_staged_certificate_free(&cert);
  return result;
}

CfFarkasStagedCheckResult cf_check_farkas_staged_text(const CfCnf* cnf, const char* text,
                                                      size_t len,
                                                      const char* expected_formula_id) {
  CfFarkasStagedCertificate cert;
  CfFarkasStagedCheckResult result;
  char error[256];
  cf_farkas_staged_certificate_init(&cert);
  memset(&result, 0, sizeof(result));
  error[0] = '\0';
  if (!cf_parse_farkas_staged_certificate_text(text, len, &cert, error, sizeof(error))) {
    result.ok = false;
    result.refuted = false;
    (void)snprintf(result.message, sizeof(result.message), "parse error: %.242s", error);
    return result;
  }
  result = cf_check_farkas_staged(cnf, &cert, expected_formula_id);
  cf_farkas_staged_certificate_free(&cert);
  return result;
}

/* ================= staged detector ================= */

static int cf_dsu_find(int32_t* parent, int v) {
  int root = v;
  int cur;
  while (parent[root] != root) root = parent[root];
  cur = v;
  while (parent[cur] != root) {
    int nxt = parent[cur];
    parent[cur] = root;
    cur = nxt;
  }
  return root;
}

static bool cf_sorted_contains_i32(const int32_t* sorted, size_t n, int64_t var) {
  size_t lo = 0, hi = n;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if ((int64_t)sorted[mid] < var)
      lo = mid + 1;
    else if ((int64_t)sorted[mid] > var)
      hi = mid;
    else
      return true;
  }
  return false;
}

static int cf_cmp_group_front(const void* a, const void* b) {
  const CfLitVec* ga = (const CfLitVec*)a;
  const CfLitVec* gb = (const CfLitVec*)b;
  int32_t fa, fb;
  fa = ga->n != 0 ? ga->lits[0] : 0;
  fb = gb->n != 0 ? gb->lits[0] : 0;
  return fa < fb ? -1 : (fa > fb ? 1 : 0);
}

static bool cf_detector_cite(CfCitedSet* cited, uint64_t* d_scan, const int32_t* clause,
                             size_t n, int32_t** scratch, size_t* scratch_cap) {
  int ins;
  if (n != 0) {
    if (!cfcert_grow((void**)scratch, scratch_cap, n, sizeof(int32_t))) return false;
    memcpy(*scratch, clause, n * sizeof(int32_t));
    qsort(*scratch, n, sizeof(int32_t), cfcert_cmp_i32);
  }
  ins = cf_cited_set_insert(cited, *scratch, n);
  if (ins < 0) return false;
  if (ins == 1) *d_scan += (uint64_t)n;
  return true;
}

typedef struct {
  CfI64Map index; /* x var -> lists slot */
  CfLitVec* lists;
  size_t n_lists;
  size_t lists_cap;
} CfSuccMap;

static void cf_succ_map_clear(CfSuccMap* map) {
  size_t i;
  cf_i64map_clear(&map->index);
  for (i = 0; i < map->n_lists; ++i) cf_litvec_clear(&map->lists[i]);
  cfp_free(map->lists); /* cfcert_grow-grown */
  memset(map, 0, sizeof(*map));
}

static int64_t cf_succ_get_or_create(CfSuccMap* map, int64_t var) {
  int64_t idx = -1;
  CfLitVec empty;
  if (cf_i64map_find(&map->index, var, &idx)) return idx;
  memset(&empty, 0, sizeof(empty));
  if (!cfcert_grow((void**)&map->lists, &map->lists_cap, map->n_lists + 1,
                   sizeof(CfLitVec)))
    return -1;
  map->lists[map->n_lists] = empty;
  idx = (int64_t)map->n_lists;
  ++map->n_lists;
  if (cf_i64map_insert(&map->index, var, idx) < 0) return -1;
  return idx;
}

static void cf_staged_detection_init(CfFarkasStagedDetection* det) {
  memset(det, 0, sizeof(*det));
  det->kind = CF_FARKAS_STAGED_DETECT_ABSTAIN;
  cf_farkas_staged_certificate_init(&det->certificate);
  cf_cnf_init(&det->alo_groups);
  cf_cnf_init(&det->hole_groups);
  cf_cnf_init(&det->y_groups);
  cf_cnf_init(&det->slot_groups);
}

void cf_farkas_staged_detection_free(CfFarkasStagedDetection* det) {
  cf_farkas_staged_certificate_free(&det->certificate);
  cf_cnf_free(&det->alo_groups);
  cf_cnf_free(&det->hole_groups);
  free(det->s_vars);
  cf_cnf_free(&det->y_groups);
  cf_cnf_free(&det->slot_groups);
  memset(det, 0, sizeof(*det));
}

static bool cf_staged_det_push_row(CfFarkasStagedCertificate* cert, int64_t* next_id,
                                   CfFarkasStagedKind kind, bool ge,
                                   const int32_t* lits, size_t n, int64_t* id_out) {
  CfFarkasStagedRecord rec;
  memset(&rec, 0, sizeof(rec));
  rec.id = (*next_id)++;
  rec.kind = kind;
  rec.ge = ge;
  rec.rhs = 1;
  rec.eq_ge_id = -1;
  rec.eq_le_id = -1;
  if (n != 0) {
    rec.literals = (int32_t*)malloc(n * sizeof(int32_t));
    if (rec.literals == NULL) return false;
    memcpy(rec.literals, lits, n * sizeof(int32_t));
    rec.n_literals = n;
    rec.literals_cap = n;
  }
  if (!cfcert_grow((void**)&cert->records, &cert->records_cap, cert->n_records + 1,
                   sizeof(CfFarkasStagedRecord))) {
    cf_staged_record_clear(&rec);
    return false;
  }
  cert->records[cert->n_records++] = rec;
  *id_out = rec.id;
  return true;
}

static bool cf_staged_det_push_term(CfFarkasTerm** terms, size_t* n_terms,
                                    size_t* terms_cap, int64_t id, int64_t mult) {
  CfFarkasTerm term;
  term.id = id;
  term.mult = mult;
  if (!cfcert_grow((void**)terms, terms_cap, *n_terms + 1, sizeof(CfFarkasTerm)))
    return false;
  (*terms)[(*n_terms)++] = term;
  return true;
}

CfFarkasStagedDetection cf_detect_staged_farkas(const CfCnf* cnf,
                                                const CfFarkasLimits* limits_in) {
  CfFarkasStagedDetection det;
  CfFarkasLimits limits;
  CfGroupList alo, holes, y_groups, mixed_clauses, slot_groups;
  CfLitVec x_vars, s_vars_vec;
  int32_t* x_sorted = NULL;
  CfClauseIndex clause_index;
  CfBinSet binset;
  CfI64Map x_index, used_s, y_seen;
  CfSuccMap succ;
  int32_t* parent = NULL;
  CfI64Map succ_index_dummy;
  CfCitedSet cited;
  int32_t* scratch = NULL;
  size_t scratch_cap = 0;
  size_t max_width = 0, pigeons = 0, n = 0, slots = 0, i, j, k;
  const char* abstain_reason = NULL;
  (void)succ_index_dummy;
  cf_staged_detection_init(&det);
  memset(&alo, 0, sizeof(alo));
  memset(&holes, 0, sizeof(holes));
  memset(&y_groups, 0, sizeof(y_groups));
  memset(&mixed_clauses, 0, sizeof(mixed_clauses));
  memset(&slot_groups, 0, sizeof(slot_groups));
  memset(&x_vars, 0, sizeof(x_vars));
  memset(&s_vars_vec, 0, sizeof(s_vars_vec));
  memset(&clause_index, 0, sizeof(clause_index));
  memset(&binset, 0, sizeof(binset));
  memset(&x_index, 0, sizeof(x_index));
  memset(&used_s, 0, sizeof(used_s));
  memset(&y_seen, 0, sizeof(y_seen));
  memset(&succ, 0, sizeof(succ));
  memset(&cited, 0, sizeof(cited));
  if (limits_in != NULL)
    limits = *limits_in;
  else
    cf_farkas_limits_init(&limits);
#define CF_STAGED_DET_ABSTAIN(msg_) \
  do { \
    abstain_reason = (msg_); \
    goto staged_det_done; \
  } while (0)
  if (cnf == NULL || cnf->nclauses == 0) CF_STAGED_DET_ABSTAIN("staged_empty_cnf");
  if (!cf_clause_index_build(cnf, &clause_index) || !cf_binset_build(cnf, &binset))
    CF_STAGED_DET_ABSTAIN("out of memory");
  /* Core: widest all-positive clauses, partitioning their var set X. */
  for (i = 0; i < cnf->nclauses; ++i) {
    size_t clen = 0;
    const int32_t* clause = cf_cnf_clause(cnf, i, &clen);
    bool all_pos = true;
    size_t t;
    if (clen < 2) continue;
    for (t = 0; t < clen; ++t) {
      if (clause[t] <= 0) {
        all_pos = false;
        break;
      }
    }
    if (all_pos && clen > max_width) max_width = clen;
  }
  if (max_width < 2) CF_STAGED_DET_ABSTAIN("staged_no_core");
  for (i = 0; i < cnf->nclauses; ++i) {
    size_t clen = 0;
    const int32_t* clause = cf_cnf_clause(cnf, i, &clen);
    bool all_pos = true;
    size_t t;
    if (clen != max_width) continue;
    for (t = 0; t < clen; ++t) {
      if (clause[t] <= 0) {
        all_pos = false;
        break;
      }
    }
    if (!all_pos) continue;
    if (!cf_grouplist_push_copy(&alo, clause, clen))
      CF_STAGED_DET_ABSTAIN("out of memory");
    if (!cf_litvec_push_copy(&x_vars, clause, clen)) CF_STAGED_DET_ABSTAIN("out of memory");
  }
  pigeons = alo.n;
  if (pigeons < 2) CF_STAGED_DET_ABSTAIN("staged_no_core");
  if ((uint64_t)x_vars.n > limits.max_primary_literals)
    CF_STAGED_DET_ABSTAIN("staged_cap_primary_literals");
  x_sorted = (int32_t*)malloc((x_vars.n != 0 ? x_vars.n : 1) * sizeof(int32_t));
  if (x_sorted == NULL) CF_STAGED_DET_ABSTAIN("out of memory");
  if (x_vars.n != 0) memcpy(x_sorted, x_vars.lits, x_vars.n * sizeof(int32_t));
  qsort(x_sorted, x_vars.n, sizeof(int32_t), cfcert_cmp_i32);
  if (cf_sorted_has_adjacent_dup(x_sorted, x_vars.n))
    CF_STAGED_DET_ABSTAIN("staged_core_not_partition");
  for (i = 0; i < x_vars.n; ++i) {
    if (cf_i64map_insert(&x_index, (int64_t)x_vars.lits[i], (int64_t)i) < 0)
      CF_STAGED_DET_ABSTAIN("out of memory");
  }
  /* Holes: connected components of the AMO graph over X. */
  parent = (int32_t*)malloc((x_vars.n != 0 ? x_vars.n : 1) * sizeof(int32_t));
  if (parent == NULL) CF_STAGED_DET_ABSTAIN("out of memory");
  for (i = 0; i < x_vars.n; ++i) parent[i] = (int32_t)i;
  for (i = 0; i < cnf->nclauses; ++i) {
    size_t clen = 0;
    const int32_t* clause = cf_cnf_clause(cnf, i, &clen);
    int64_t ia = -1, ib = -1;
    int ra, rb;
    if (clen != 2) continue;
    if (!cf_i64map_find(&x_index, -(int64_t)clause[0], &ia) ||
        !cf_i64map_find(&x_index, -(int64_t)clause[1], &ib))
      continue;
    if (ia == ib) continue;
    ra = cf_dsu_find(parent, (int)ia);
    rb = cf_dsu_find(parent, (int)ib);
    if (ra != rb) parent[ra] = rb;
  }
  {
    int32_t* roots = NULL;
    size_t n_roots = 0, roots_cap = 0;
    CfGroupList comps;
    bool oom = false;
    memset(&comps, 0, sizeof(comps));
    for (i = 0; i < x_vars.n; ++i) {
      int root = cf_dsu_find(parent, (int)i);
      size_t ri, found_at = (size_t)-1;
      for (ri = 0; ri < n_roots; ++ri) {
        if (roots[ri] == root) found_at = ri;
      }
      if (found_at == (size_t)-1) {
        CfLitVec empty;
        memset(&empty, 0, sizeof(empty));
        if (!cfcert_grow((void**)&roots, &roots_cap, n_roots + 1, sizeof(int32_t)) ||
            !cfcert_grow((void**)&comps.groups, &comps.cap, comps.n + 1, sizeof(CfLitVec))) {
          oom = true;
          break;
        }
        roots[n_roots] = root;
        comps.groups[comps.n] = empty;
        found_at = n_roots;
        ++n_roots;
        ++comps.n;
      }
      if (!cf_litvec_push(&comps.groups[found_at], x_vars.lits[i])) {
        oom = true;
        break;
      }
    }
    free(roots);
    if (oom) {
      cf_grouplist_clear(&comps);
      CF_STAGED_DET_ABSTAIN("out of memory");
    }
    for (i = 0; i < comps.n; ++i) {
      CfLitVec* members = &comps.groups[i];
      if (members->n > 1)
        qsort(members->lits, members->n, sizeof(int32_t), cfcert_cmp_i32);
      if (!cf_grouplist_push_copy(&holes, members->lits, members->n)) {
        cf_grouplist_clear(&comps);
        CF_STAGED_DET_ABSTAIN("out of memory");
      }
    }
    cf_grouplist_clear(&comps);
  }
  if (holes.n > 1)
    qsort(holes.groups, holes.n, sizeof(CfLitVec), cf_cmp_group_front);
  if (holes.n != max_width) CF_STAGED_DET_ABSTAIN("staged_no_hole_partition");
  for (i = 0; i < holes.n; ++i) {
    if (holes.groups[i].n != pigeons) CF_STAGED_DET_ABSTAIN("staged_no_hole_partition");
    if (cf_missing_pairs(holes.groups[i].lits, holes.groups[i].n, &binset) != 0)
      CF_STAGED_DET_ABSTAIN("staged_hole_not_clique");
  }
  if (pigeons != holes.n) CF_STAGED_DET_ABSTAIN("staged_not_square");
  n = pigeons;
  /* Successors: t with (-x v t) present, t positive outside X. */
  for (i = 0; i < cnf->nclauses; ++i) {
    size_t clen = 0;
    const int32_t* clause = cf_cnf_clause(cnf, i, &clen);
    int side;
    if (clen != 2) continue;
    for (side = 0; side < 2; ++side) {
      int32_t neg = clause[side];
      int32_t other = clause[1 - side];
      if (neg < 0 && cf_sorted_contains_i32(x_sorted, x_vars.n, -(int64_t)neg) &&
          other > 0 && !cf_sorted_contains_i32(x_sorted, x_vars.n, (int64_t)other)) {
        int64_t sidx = cf_succ_get_or_create(&succ, -(int64_t)neg);
        if (sidx < 0 || !cf_litvec_push(&succ.lists[sidx], other))
          CF_STAGED_DET_ABSTAIN("out of memory");
      }
    }
  }
  /* One s var per hole: linked from every hole var, unique mixed clause. */
  for (i = 0; i < holes.n; ++i) {
    CfLitVec cand;
    bool placed = false;
    size_t hi;
    memset(&cand, 0, sizeof(cand));
    for (hi = 0; hi < holes.groups[i].n; ++hi) {
      int32_t x = holes.groups[i].lits[hi];
      int64_t sidx = -1;
      CfLitVec distinct;
      size_t t;
      bool oom = false;
      memset(&distinct, 0, sizeof(distinct));
      if (!cf_i64map_find(&succ.index, (int64_t)x, &sidx)) {
        cf_litvec_clear(&cand);
        cf_litvec_clear(&distinct);
        CF_STAGED_DET_ABSTAIN("staged_no_s_link");
      }
      if (!cf_litvec_push_copy(&distinct, succ.lists[sidx].lits, succ.lists[sidx].n))
        oom = true;
      if (!oom && distinct.n > 1)
        qsort(distinct.lits, distinct.n, sizeof(int32_t), cfcert_cmp_i32);
      if (!oom) {
        size_t w = 0;
        for (t = 0; t < distinct.n; ++t) {
          if (w == 0 || distinct.lits[t] != distinct.lits[w - 1])
            distinct.lits[w++] = distinct.lits[t];
        }
        distinct.n = w;
      }
      if (oom) {
        cf_litvec_clear(&cand);
        cf_litvec_clear(&distinct);
        CF_STAGED_DET_ABSTAIN("out of memory");
      }
      if (hi == 0) {
        cand = distinct;
      } else {
        CfLitVec next;
        size_t a = 0, b = 0;
        memset(&next, 0, sizeof(next));
        while (a < cand.n && b < distinct.n) {
          if (cand.lits[a] == distinct.lits[b]) {
            if (!cf_litvec_push(&next, cand.lits[a])) oom = true;
            ++a;
            ++b;
          } else if (cand.lits[a] < distinct.lits[b]) {
            ++a;
          } else {
            ++b;
          }
        }
        cf_litvec_clear(&cand);
        cf_litvec_clear(&distinct);
        cand = next;
        if (oom) {
          cf_litvec_clear(&cand);
          CF_STAGED_DET_ABSTAIN("out of memory");
        }
      }
    }
    {
      size_t ci;
      for (ci = 0; ci < cand.n && !placed; ++ci) {
        int32_t s_var = cand.lits[ci];
        CfGroupList mixed;
        int64_t dummy = 0;
        bool oom = false;
        memset(&mixed, 0, sizeof(mixed));
        if (cf_i64map_find(&used_s, (int64_t)s_var, &dummy)) continue;
        for (j = 0; j < cnf->nclauses; ++j) {
          size_t clen = 0;
          const int32_t* clause = cf_cnf_clause(cnf, j, &clen);
          bool has = false, shape = true;
          size_t t;
          if (clen < 3) continue;
          for (t = 0; t < clen; ++t) {
            int32_t lit = clause[t];
            if (lit == -s_var)
              has = true;
            else if (lit <= 0 || cf_sorted_contains_i32(x_sorted, x_vars.n, (int64_t)lit))
              shape = false;
          }
          if (has && shape) {
            if (!cf_grouplist_push_copy(&mixed, clause, clen)) oom = true;
          }
        }
        if (oom) {
          cf_grouplist_clear(&mixed);
          cf_litvec_clear(&cand);
          CF_STAGED_DET_ABSTAIN("out of memory");
        }
        if (mixed.n != 1) {
          cf_grouplist_clear(&mixed);
          continue;
        }
        {
          CfLitVec y;
          size_t t;
          memset(&y, 0, sizeof(y));
          for (t = 0; t < mixed.groups[0].n; ++t) {
            if (mixed.groups[0].lits[t] != -s_var) {
              if (!cf_litvec_push(&y, mixed.groups[0].lits[t])) oom = true;
            }
          }
          if (!oom) {
            if (!cf_litvec_push(&s_vars_vec, s_var)) oom = true;
            if (cf_i64map_insert(&used_s, (int64_t)s_var, 0) < 0) oom = true;
            if (!oom) {
              if (!cfcert_grow((void**)&y_groups.groups, &y_groups.cap, y_groups.n + 1,
                               sizeof(CfLitVec))) {
                oom = true;
              } else {
                y_groups.groups[y_groups.n++] = y;
                y.lits = NULL;
                y.n = 0;
                y.cap = 0;
              }
            }
            if (!oom) {
              if (!cf_grouplist_push_copy(&mixed_clauses, mixed.groups[0].lits,
                                          mixed.groups[0].n))
                oom = true;
            }
          }
          cf_litvec_clear(&y);
          if (oom) {
            cf_grouplist_clear(&mixed);
            cf_litvec_clear(&cand);
            CF_STAGED_DET_ABSTAIN("out of memory");
          }
          placed = true;
        }
        cf_grouplist_clear(&mixed);
      }
    }
    cf_litvec_clear(&cand);
    if (!placed) CF_STAGED_DET_ABSTAIN("staged_no_s_link");
  }
  if (y_groups.n != 0) {
    size_t k_slots = y_groups.groups[0].n;
    for (i = 0; i < y_groups.n; ++i) {
      if (y_groups.groups[i].n != k_slots) CF_STAGED_DET_ABSTAIN("staged_yalo_shape");
      for (j = 0; j < y_groups.groups[i].n; ++j) {
        int32_t lit = y_groups.groups[i].lits[j];
        int64_t dummy = 0;
        if (cf_sorted_contains_i32(x_sorted, x_vars.n, (int64_t)lit) ||
            cf_i64map_find(&used_s, (int64_t)lit, &dummy)) {
          CF_STAGED_DET_ABSTAIN("staged_yalo_shape");
        }
        if (cf_i64map_find(&y_seen, (int64_t)lit, &dummy))
          CF_STAGED_DET_ABSTAIN("staged_yalo_shape");
        if (cf_i64map_insert(&y_seen, (int64_t)lit, 0) < 0)
          CF_STAGED_DET_ABSTAIN("out of memory");
      }
    }
    if (k_slots < 2 || n <= k_slots) CF_STAGED_DET_ABSTAIN("staged_layer2_not_refuting");
  }
  slots = y_groups.n != 0 ? y_groups.groups[0].n : 0;
  for (k = 0; k < slots; ++k) {
    CfLitVec group;
    memset(&group, 0, sizeof(group));
    for (i = 0; i < n; ++i) {
      if (!cf_litvec_push(&group, y_groups.groups[i].lits[k])) {
        cf_litvec_clear(&group);
        CF_STAGED_DET_ABSTAIN("out of memory");
      }
    }
    if (!cfcert_grow((void**)&slot_groups.groups, &slot_groups.cap, slot_groups.n + 1,
                     sizeof(CfLitVec))) {
      cf_litvec_clear(&group);
      CF_STAGED_DET_ABSTAIN("out of memory");
    }
    slot_groups.groups[slot_groups.n++] = group;
  }
  for (i = 0; i < n; ++i) {
    for (j = i + 1; j < n; ++j) {
      for (k = 0; k < slots; ++k) {
        int32_t width4[4];
        int present;
        width4[0] = (int32_t)(-(int64_t)s_vars_vec.lits[i]);
        width4[1] = (int32_t)(-(int64_t)s_vars_vec.lits[j]);
        width4[2] = (int32_t)(-(int64_t)y_groups.groups[i].lits[k]);
        width4[3] = (int32_t)(-(int64_t)y_groups.groups[j].lits[k]);
        present = cf_clause_index_contains(&clause_index, width4, 4, &scratch,
                                           &scratch_cap);
        if (present < 0) CF_STAGED_DET_ABSTAIN("out of memory");
        if (!present) CF_STAGED_DET_ABSTAIN("staged_width4_missing");
      }
    }
  }
  /* Build the certificate and its pinned bounds. */
  {
    CfFarkasStagedCertificate* cert = &det.certificate;
    int64_t next_id = 0;
    int64_t* alo_ids = (int64_t*)malloc((n != 0 ? n : 1) * sizeof(int64_t));
    int64_t* hole_ids = (int64_t*)malloc((n != 0 ? n : 1) * sizeof(int64_t));
    int64_t* derive_ids = (int64_t*)malloc((n != 0 ? n : 1) * sizeof(int64_t));
    int64_t* fix_ids = (int64_t*)malloc((n != 0 ? n : 1) * sizeof(int64_t));
    int64_t* restrict_ids = (int64_t*)malloc((n != 0 ? n : 1) * sizeof(int64_t));
    int64_t* slot_ids = (int64_t*)malloc((slots != 0 ? slots : 1) * sizeof(int64_t));
    bool oom = alo_ids == NULL || hole_ids == NULL || derive_ids == NULL ||
               fix_ids == NULL || restrict_ids == NULL || slot_ids == NULL;
    uint64_t d_scan = 0, z_total = 0, zeff = 0, bits = 1, work = 0;
    uint64_t* rec_nnz = NULL;
    if (!oom) {
      for (i = 0; i < alo.n; ++i) {
        if (!cf_staged_det_push_row(cert, &next_id, CF_FARKAS_STAGE_T1, true,
                                    alo.groups[i].lits, alo.groups[i].n, &alo_ids[i]))
          oom = true;
      }
    }
    if (!oom) {
      for (i = 0; i < holes.n; ++i) {
        if (!cf_staged_det_push_row(cert, &next_id, CF_FARKAS_STAGE_T2, false,
                                    holes.groups[i].lits, holes.groups[i].n,
                                    &hole_ids[i]))
          oom = true;
      }
    }
    if (!oom) {
      for (i = 0; i < n; ++i) {
        CfFarkasStagedRecord rec;
        memset(&rec, 0, sizeof(rec));
        rec.id = next_id++;
        rec.kind = CF_FARKAS_STAGE_DERIVED;
        rec.ge = true;
        rec.rhs = 1;
        rec.eq_ge_id = -1;
        rec.eq_le_id = -1;
        if (holes.groups[i].n != 0) {
          rec.literals =
              (int32_t*)malloc(holes.groups[i].n * sizeof(int32_t));
          if (rec.literals == NULL) oom = true;
          else {
            memcpy(rec.literals, holes.groups[i].lits,
                   holes.groups[i].n * sizeof(int32_t));
            rec.n_literals = holes.groups[i].n;
            rec.literals_cap = holes.groups[i].n;
          }
        }
        {
          size_t t;
          for (t = 0; t < n && !oom; ++t) {
            if (!cf_staged_det_push_term(&rec.terms, &rec.n_terms, &rec.terms_cap,
                                         alo_ids[t], 1))
              oom = true;
          }
          for (t = 0; t < n && !oom; ++t) {
            if (t != i) {
              if (!cf_staged_det_push_term(&rec.terms, &rec.n_terms, &rec.terms_cap,
                                           hole_ids[t], -1))
                oom = true;
            }
          }
        }
        derive_ids[i] = rec.id;
        if (!cfcert_grow((void**)&cert->records, &cert->records_cap,
                         cert->n_records + 1, sizeof(CfFarkasStagedRecord))) {
          cf_staged_record_clear(&rec);
          oom = true;
          break;
        }
        cert->records[cert->n_records++] = rec;
        if (oom) break;
      }
    }
    if (!oom) {
      for (i = 0; i < n; ++i) {
        CfFarkasStagedRecord rec;
        memset(&rec, 0, sizeof(rec));
        rec.id = next_id++;
        rec.kind = CF_FARKAS_STAGE_FIX;
        rec.ge = true;
        rec.rhs = 1;
        rec.eq_ge_id = derive_ids[i];
        rec.eq_le_id = hole_ids[i];
        if (!cf_staged_record_push_lit(&rec, s_vars_vec.lits[i])) {
          cf_staged_record_clear(&rec);
          oom = true;
          break;
        }
        fix_ids[i] = rec.id;
        if (!cfcert_grow((void**)&cert->records, &cert->records_cap,
                         cert->n_records + 1, sizeof(CfFarkasStagedRecord))) {
          cf_staged_record_clear(&rec);
          oom = true;
          break;
        }
        cert->records[cert->n_records++] = rec;
      }
    }
    if (!oom) {
      for (i = 0; i < n; ++i) {
        CfFarkasStagedRecord rec;
        memset(&rec, 0, sizeof(rec));
        rec.id = next_id++;
        rec.kind = CF_FARKAS_STAGE_RESTRICT;
        rec.ge = true;
        rec.rhs = 1;
        rec.eq_ge_id = -1;
        rec.eq_le_id = -1;
        if (y_groups.groups[i].n != 0) {
          rec.literals = (int32_t*)malloc(y_groups.groups[i].n * sizeof(int32_t));
          if (rec.literals == NULL) oom = true;
          else {
            memcpy(rec.literals, y_groups.groups[i].lits,
                   y_groups.groups[i].n * sizeof(int32_t));
            rec.n_literals = y_groups.groups[i].n;
            rec.literals_cap = y_groups.groups[i].n;
          }
        }
        if (!oom && mixed_clauses.groups[i].n != 0) {
          rec.src_literals =
              (int32_t*)malloc(mixed_clauses.groups[i].n * sizeof(int32_t));
          if (rec.src_literals == NULL) oom = true;
          else {
            memcpy(rec.src_literals, mixed_clauses.groups[i].lits,
                   mixed_clauses.groups[i].n * sizeof(int32_t));
            rec.n_src = mixed_clauses.groups[i].n;
            rec.src_cap = mixed_clauses.groups[i].n;
          }
        }
        if (!oom) {
          rec.fix_ids = (int64_t*)malloc(sizeof(int64_t));
          if (rec.fix_ids == NULL) oom = true;
          else {
            rec.fix_ids[0] = fix_ids[i];
            rec.n_fix_ids = 1;
            rec.fix_ids_cap = 1;
          }
        }
        restrict_ids[i] = rec.id;
        if (!cfcert_grow((void**)&cert->records, &cert->records_cap,
                         cert->n_records + 1, sizeof(CfFarkasStagedRecord))) {
          cf_staged_record_clear(&rec);
          oom = true;
          break;
        }
        cert->records[cert->n_records++] = rec;
        if (oom) break;
      }
    }
    if (!oom) {
      for (i = 0; i < slot_groups.n; ++i) {
        if (!cf_staged_det_push_row(cert, &next_id, CF_FARKAS_STAGE_T2D, false,
                                    slot_groups.groups[i].lits,
                                    slot_groups.groups[i].n, &slot_ids[i]))
          oom = true;
      }
    }
    cert->has_refute = true;
    if (!oom) {
      for (i = 0; i < n; ++i) {
        if (!cf_staged_det_push_term(&cert->refute_terms, &cert->n_refute_terms,
                                     &cert->refute_terms_cap, restrict_ids[i], 1))
          oom = true;
      }
      for (i = 0; i < slots; ++i) {
        if (!cf_staged_det_push_term(&cert->refute_terms, &cert->n_refute_terms,
                                     &cert->refute_terms_cap, slot_ids[i], -1))
          oom = true;
      }
    }
    free(alo_ids);
    free(hole_ids);
    free(derive_ids);
    free(fix_ids);
    free(restrict_ids);
    free(slot_ids);
    if (oom) CF_STAGED_DET_ABSTAIN("out of memory");
    /* Pinned accounting: distinct cited clauses for D_scan. */
    for (i = 0; i < alo.n; ++i) {
      if (!cf_detector_cite(&cited, &d_scan, alo.groups[i].lits, alo.groups[i].n,
                            &scratch, &scratch_cap))
        CF_STAGED_DET_ABSTAIN("out of memory");
    }
    for (i = 0; i < holes.n; ++i) {
      for (j = 0; j < holes.groups[i].n; ++j) {
        for (k = j + 1; k < holes.groups[i].n; ++k) {
          int32_t pair[2];
          pair[0] = (int32_t)(-(int64_t)holes.groups[i].lits[j]);
          pair[1] = (int32_t)(-(int64_t)holes.groups[i].lits[k]);
          if (!cf_detector_cite(&cited, &d_scan, pair, 2, &scratch, &scratch_cap))
            CF_STAGED_DET_ABSTAIN("out of memory");
        }
      }
    }
    for (i = 0; i < n; ++i) {
      for (j = 0; j < holes.groups[i].n; ++j) {
        int32_t pair[2];
        pair[0] = (int32_t)(-(int64_t)holes.groups[i].lits[j]);
        pair[1] = s_vars_vec.lits[i];
        if (!cf_detector_cite(&cited, &d_scan, pair, 2, &scratch, &scratch_cap))
          CF_STAGED_DET_ABSTAIN("out of memory");
      }
    }
    for (i = 0; i < mixed_clauses.n; ++i) {
      if (!cf_detector_cite(&cited, &d_scan, mixed_clauses.groups[i].lits,
                            mixed_clauses.groups[i].n, &scratch, &scratch_cap))
        CF_STAGED_DET_ABSTAIN("out of memory");
    }
    for (i = 0; i < n; ++i) {
      for (j = i + 1; j < n; ++j) {
        for (k = 0; k < slots; ++k) {
          int32_t width4[4];
          width4[0] = (int32_t)(-(int64_t)s_vars_vec.lits[i]);
          width4[1] = (int32_t)(-(int64_t)s_vars_vec.lits[j]);
          width4[2] = (int32_t)(-(int64_t)y_groups.groups[i].lits[k]);
          width4[3] = (int32_t)(-(int64_t)y_groups.groups[j].lits[k]);
          if (!cf_detector_cite(&cited, &d_scan, width4, 4, &scratch, &scratch_cap))
            CF_STAGED_DET_ABSTAIN("out of memory");
        }
      }
    }
    rec_nnz = (uint64_t*)malloc((cert->n_records != 0 ? cert->n_records : 1) *
                                sizeof(uint64_t));
    if (rec_nnz == NULL) CF_STAGED_DET_ABSTAIN("out of memory");
    for (i = 0; i < cert->n_records; ++i) {
      rec_nnz[i] = (uint64_t)cert->records[i].n_literals;
      z_total += (uint64_t)cert->records[i].n_literals;
    }
    for (i = 0; i < cert->n_records; ++i) {
      if (cert->records[i].kind == CF_FARKAS_STAGE_DERIVED) {
        for (j = 0; j < cert->records[i].n_terms; ++j) {
          zeff += rec_nnz[cert->records[i].terms[j].id];
          if (cf_abs_bit_length(cert->records[i].terms[j].mult) > bits)
            bits = cf_abs_bit_length(cert->records[i].terms[j].mult);
        }
      }
    }
    for (j = 0; j < cert->n_refute_terms; ++j) {
      zeff += rec_nnz[cert->refute_terms[j].id];
      if (cf_abs_bit_length(cert->refute_terms[j].mult) > bits)
        bits = cf_abs_bit_length(cert->refute_terms[j].mult);
    }
    {
      uint64_t words = (bits + 63) / 64;
      work = d_scan + zeff * words;
    }
    cert->has_bounds = true;
    cert->declared_rows = cert->n_records;
    cert->declared_nnz = z_total;
    cert->declared_cited = d_scan;
    cert->declared_bits = bits;
    cert->declared_eff_nnz = zeff;
    cert->declared_work = work;
    det.kind = CF_FARKAS_STAGED_DETECT_REFUTED;
    (void)snprintf(det.reason, sizeof(det.reason), "%s", "staged:rphp_shape");
    det.rows = cert->n_records;
    det.cited = d_scan;
    det.nnz = z_total;
    det.eff_nnz = zeff;
    det.bits = bits;
    det.work = work;
    det.margin = (int64_t)n - (int64_t)slots;
    det.pigeons = pigeons;
    det.holes = n;
    det.slots = slots;
    if (!cf_grouplist_to_cnf(&alo, &det.alo_groups) ||
        !cf_grouplist_to_cnf(&holes, &det.hole_groups) ||
        !cf_grouplist_to_cnf(&y_groups, &det.y_groups) ||
        !cf_grouplist_to_cnf(&slot_groups, &det.slot_groups)) {
      free(rec_nnz);
      CF_STAGED_DET_ABSTAIN("out of memory");
    }
    free(rec_nnz);
    if (s_vars_vec.n != 0) {
      det.s_vars = (int32_t*)malloc(s_vars_vec.n * sizeof(int32_t));
      if (det.s_vars == NULL) CF_STAGED_DET_ABSTAIN("out of memory");
      memcpy(det.s_vars, s_vars_vec.lits, s_vars_vec.n * sizeof(int32_t));
      det.n_s_vars = s_vars_vec.n;
      det.s_vars_cap = s_vars_vec.n;
    }
  }
staged_det_done:
#undef CF_STAGED_DET_ABSTAIN
  if (abstain_reason != NULL) {
    det.kind = CF_FARKAS_STAGED_DETECT_ABSTAIN;
    (void)snprintf(det.reason, sizeof(det.reason), "%s", abstain_reason);
  }
  cf_grouplist_clear(&alo);
  cf_grouplist_clear(&holes);
  cf_grouplist_clear(&y_groups);
  cf_grouplist_clear(&mixed_clauses);
  cf_grouplist_clear(&slot_groups);
  cf_litvec_clear(&x_vars);
  cf_litvec_clear(&s_vars_vec);
  free(x_sorted);
  cf_clause_index_clear(&clause_index);
  cf_binset_clear(&binset);
  cf_i64map_clear(&x_index);
  cf_i64map_clear(&used_s);
  cf_i64map_clear(&y_seen);
  cf_succ_map_clear(&succ);
  free(parent);
  cf_cited_set_clear(&cited);
  cfp_free(scratch); /* cfcert_grow-grown (see pairing note at top) */
  return det;
}

/* ================= formula id + sniff ================= */

void cf_farkas_formula_id_hex(const CfCnf* cnf, char out_hex[65]) {
  CfFormulaIdBuilder builder;
  int32_t vars = -1;
  size_t i;
  if (cnf != NULL) vars = cnf->declared_vars;
  if (vars < 0) {
    int64_t m = 0;
    if (cnf != NULL) {
      for (i = 0; i < cnf->nclauses; ++i) {
        size_t clen = 0, j;
        const int32_t* clause = cf_cnf_clause(cnf, i, &clen);
        for (j = 0; j < clen; ++j) {
          int64_t v = cf_lit_var_i64(clause[j]);
          if (v > m) m = v;
        }
      }
    }
    vars = m > (int64_t)INT32_MAX ? INT32_MAX : (int32_t)m;
  }
  cf_formula_id_reset(&builder, vars);
  if (cnf != NULL) {
    for (i = 0; i < cnf->nclauses; ++i) {
      size_t clen = 0;
      const int32_t* clause = cf_cnf_clause(cnf, i, &clen);
      cf_formula_id_add_clause(&builder, clause, clen);
    }
  }
  cf_formula_id_finish_hex(&builder, out_hex);
}

void cf_farkas_sniff_version(FILE* input, char* out, size_t out_cap) {
  CfLineSource src;
  CfFTok* toks = NULL;
  size_t n_toks = 0, toks_cap = 0;
  const char* line = NULL;
  size_t line_len = 0;
  if (out != NULL && out_cap != 0) out[0] = '\0';
  if (input == NULL) return;
  cf_linesrc_init_file(&src, input);
  while (cf_linesrc_next(&src, &line, &line_len)) {
    if (line_len != 0 && line[line_len - 1] == '\r') --line_len;
    if (!cf_tokenize(line, line_len, &toks, &n_toks, &toks_cap)) break;
    if (n_toks == 0) continue;
    if (!cf_tok_eq(&toks[0], "c")) break;
    if (n_toks < 2) continue;
    if (!cf_tok_eq(&toks[1], "farkas-cert")) continue;
    if (n_toks < 3) continue;
    if (out != NULL && out_cap != 0) {
      size_t copy = toks[2].len < out_cap - 1 ? toks[2].len : out_cap - 1;
      memcpy(out, toks[2].p, copy);
      out[copy] = '\0';
    }
    break;
  }
  free(toks);
  cf_linesrc_clear(&src);
  (void)fseek(input, 0, SEEK_SET);
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
