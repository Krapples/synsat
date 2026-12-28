/* cf_drup.c - DRUP forward (RUP+RAT), backward cone, and in-memory steps
 * checkers; a faithful port of certificates/drup_check.cpp. Message
 * strings, the 1024-record deadline cadence, RAT caps (4096 resolvent
 * checks / 2^24 work per lemma, fail closed), phi counting order (lits
 * and bytes charged at attempt, work charged after the acceptance test)
 * and the watch-list propagation order all mirror the C++ so JSON fields
 * and exit codes match on the oracle corpus. Allocation failure fails
 * closed with message "out of memory" where the C++ throws bad_alloc
 * (see the slice report's divergence list). */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include "cf_drup.h"

#include "cf_util.h"

#include <stdlib.h>
#include <string.h>

/* Variables below this bound use the dense per-variable tables, whose
 * sizes are proportional to the largest dense variable seen; the bound
 * caps that growth (the same 2^20 rationale as the LRUP CfVarSet bitmap
 * limit in cf_lrup.c). Variables at or above it use the exact sparse
 * index below, so arbitrarily large ids cost O(distinct variables)
 * memory and expected O(1) lookups instead of O(max variable) tables
 * or a linear scan over every sparse variable seen so far. */
#define CF_DRUP_DENSE_LIMIT (1 << 20)
#define CF_DRUP_POLL_RECORDS 1024ULL

/* ---------------- small utilities ---------------- */

static int32_t cf_var_of(int32_t literal) { return literal < 0 ? -literal : literal; }

static size_t cf_lit_index(int32_t literal) {
  return 2u * (size_t)cf_var_of(literal) + (literal < 0 ? 1u : 0u);
}

static bool cf_clause_contains_sorted(const int32_t* clause, size_t len, int32_t lit) {
  size_t lo = 0;
  size_t hi = len;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (clause[mid] < lit)
      lo = mid + 1;
    else
      hi = mid;
  }
  return lo < len && clause[lo] == lit;
}

/* Two-pointer complement scan over a sorted unique clause (RupChecker::
 * is_tautology). */
static bool cf_is_tautology_sorted(const int32_t* sorted, size_t len) {
  if (len < 2) return false;
  size_t lo = 0;
  size_t hi = len - 1;
  while (lo < hi) {
    int64_t first = sorted[lo];
    int64_t last = sorted[hi];
    if (first == -last) return true;
    if (first < -last)
      ++lo;
    else
      --hi;
  }
  return false;
}

/* RupChecker::key: the hash is only an index; exact equality decides. */
static uint64_t cf_clause_hash(const int32_t* sorted, size_t len) {
#ifdef CF_TEST_CONSTANT_DRUP_HASH
  (void)sorted;
  (void)len;
  return 0;
#else
  uint64_t h = 0x9E3779B97F4A7C15ULL ^ (uint64_t)len;
  for (size_t i = 0; i < len; i++) {
    h ^= (uint64_t)(uint32_t)sorted[i] + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
    h *= 0xBF58476D1CE4E5B9ULL;
  }
  return h ^ (h >> 31);
#endif
}

typedef struct {
  int32_t* data;
  size_t len;
  size_t cap;
} CfIntVec;

static bool cf_intvec_push(CfIntVec* vec, int32_t value) {
  if (!cfcert_grow((void**)&vec->data, &vec->cap, vec->len + 1, sizeof(int32_t)))
    return false;
  vec->data[vec->len++] = value;
  return true;
}

static void cf_intvec_free(CfIntVec* vec) {
  free(vec->data);
  vec->data = NULL;
  vec->len = 0;
  vec->cap = 0;
}

/* Copy src[0..len) into out and normalize (sort + dedup). */
static bool cf_copy_sorted_clause(const int32_t* src, size_t len, CfIntVec* out) {
  out->data = NULL;
  out->len = 0;
  out->cap = 0;
  if (len == 0) return true;
  if (src == NULL) return false;
  int32_t* copy = (int32_t*)malloc(len * sizeof(int32_t));
  if (copy == NULL) return false;
  memcpy(copy, src, len * sizeof(int32_t));
  size_t dedup_len = 0;
  cfcert_sort_dedup_i32(copy, len, &dedup_len);
  out->data = copy;
  out->len = dedup_len;
  out->cap = len;
  return true;
}

/* ---------------- clause -> ids map (exact equality) ---------------- */

typedef struct {
  int32_t* lits; /* owned sorted clause */
  size_t len;
  uint64_t hash;
  int32_t* ids; /* stack of stored-clause ids (most recent at the back) */
  size_t ids_len;
  size_t ids_cap;
  int64_t next; /* bucket chain: entry index, -1 = chain end */
} CfClauseMapEntry;

typedef struct {
  CfClauseMapEntry* entries;
  size_t len;
  size_t cap;
  int64_t* buckets; /* bucket_count entries, power of two, -1 = empty */
  size_t bucket_count;
} CfClauseMap;

static void cf_clause_map_init(CfClauseMap* map) {
  memset(map, 0, sizeof(*map));
  map->bucket_count = 1024;
  map->buckets = (int64_t*)malloc(map->bucket_count * sizeof(int64_t));
  if (map->buckets != NULL) {
    for (size_t i = 0; i < map->bucket_count; i++) map->buckets[i] = -1;
  } else {
    map->bucket_count = 0;
  }
}

static void cf_clause_map_free(CfClauseMap* map) {
  for (size_t i = 0; i < map->len; i++) {
    free(map->entries[i].lits);
    free(map->entries[i].ids);
  }
  free(map->entries);
  free(map->buckets);
  memset(map, 0, sizeof(*map));
}

static bool cf_clause_map_reserve_buckets(CfClauseMap* map, size_t want_pow2) {
  if (map->bucket_count >= want_pow2) return true;
  int64_t* buckets = (int64_t*)malloc(want_pow2 * sizeof(int64_t));
  if (buckets == NULL) return false;
  for (size_t i = 0; i < want_pow2; i++) buckets[i] = -1;
  for (size_t i = 0; i < map->len; i++) {
    size_t at = (size_t)map->entries[i].hash & (want_pow2 - 1);
    map->entries[i].next = buckets[at];
    buckets[at] = (int64_t)i;
  }
  free(map->buckets);
  map->buckets = buckets;
  map->bucket_count = want_pow2;
  return true;
}

/* Returns the entry index for the exact normalized clause, or -1. */
static int64_t cf_clause_map_find(const CfClauseMap* map, const int32_t* sorted,
                                  size_t len, uint64_t hash) {
  if (map->bucket_count == 0 || map->buckets == NULL) return -1;
  size_t at = (size_t)hash & (map->bucket_count - 1);
  int64_t entry = map->buckets[at];
  while (entry >= 0) {
    const CfClauseMapEntry* slot = &map->entries[(size_t)entry];
    if (slot->hash == hash && slot->len == len &&
        (len == 0 || memcmp(slot->lits, sorted, len * sizeof(int32_t)) == 0))
      return entry;
    entry = slot->next;
  }
  return -1;
}

/* Pushes id as the most recent copy of the exact clause. False = OOM. */
static bool cf_clause_map_push(CfClauseMap* map, const int32_t* sorted, size_t len,
                               int32_t id) {
  if (map->bucket_count == 0) {
    if (!cf_clause_map_reserve_buckets(map, 1024)) return false;
  }
  uint64_t hash = cf_clause_hash(sorted, len);
  int64_t found = cf_clause_map_find(map, sorted, len, hash);
  if (found >= 0) {
    CfClauseMapEntry* slot = &map->entries[(size_t)found];
    if (!cfcert_grow((void**)&slot->ids, &slot->ids_cap, slot->ids_len + 1,
                     sizeof(int32_t)))
      return false;
    slot->ids[slot->ids_len++] = id;
    return true;
  }
  /* Grow the table ahead of the new entry so chains stay short. */
  if (map->len + 1 > map->bucket_count * 2) {
    if (!cf_clause_map_reserve_buckets(map, map->bucket_count * 2)) return false;
  }
  int32_t* copy = NULL;
  if (len != 0) {
    copy = (int32_t*)malloc(len * sizeof(int32_t));
    if (copy == NULL) return false;
    memcpy(copy, sorted, len * sizeof(int32_t));
  }
  if (!cfcert_grow((void**)&map->entries, &map->cap, map->len + 1,
                   sizeof(CfClauseMapEntry))) {
    free(copy);
    return false;
  }
  CfClauseMapEntry* slot = &map->entries[map->len];
  memset(slot, 0, sizeof(*slot));
  slot->lits = copy;
  slot->len = len;
  slot->hash = hash;
  slot->ids = NULL;
  slot->ids_len = 0;
  slot->ids_cap = 0;
  if (!cfcert_grow((void**)&slot->ids, &slot->ids_cap, 1, sizeof(int32_t))) {
    /* The entry stays in the table with an empty id stack; a later find
     * sees the clause but no live copy, which is exactly the C++
     * erased-key behaviour for pops. */
    size_t at = (size_t)hash & (map->bucket_count - 1);
    slot->next = map->buckets[at];
    map->buckets[at] = (int64_t)map->len;
    map->len++;
    return false;
  }
  slot->ids[slot->ids_len++] = id;
  size_t at = (size_t)hash & (map->bucket_count - 1);
  slot->next = map->buckets[at];
  map->buckets[at] = (int64_t)map->len;
  map->len++;
  return true;
}

/* Pops the most recent id for the exact clause; -1 when none is live. */
static int32_t cf_clause_map_pop(CfClauseMap* map, const int32_t* sorted, size_t len) {
  uint64_t hash = cf_clause_hash(sorted, len);
  int64_t found = cf_clause_map_find(map, sorted, len, hash);
  if (found < 0) return -1;
  CfClauseMapEntry* slot = &map->entries[(size_t)found];
  if (slot->ids_len == 0) return -1;
  return slot->ids[--slot->ids_len];
}

void cf_drup_result_init(CfDrupResult* result) {
  memset(result, 0, sizeof(*result));
  double nan_value = cfcert_phi_ratio(0, 0);
  result->phi_P = nan_value;
  result->phi_S = nan_value;
  result->phi_c = nan_value;
}

/* ---------------- forward RupChecker ---------------- */

/* Exact sparse-variable index for variables >= CF_DRUP_DENSE_LIMIT:
 * one open-addressing map per replay, keyed by variable id, with exact
 * key equality (a hash collision only lengthens a probe run, never
 * changes a result). A cell carries every piece of per-variable sparse
 * state the former parallel linear lists held separately - the forward
 * assignment value, both watch-list positions, both RAT occurrence-list
 * positions, and the backward reason, trail position, stamp and
 * root-done marks - so each sparse variable costs one map entry and
 * every lookup is expected O(1) instead of a scan of all sparse
 * variables inserted so far. The two position pairs hold one-based
 * indices into the existing sparse watch/occurrence arrays (0 = list
 * not created yet), never pointers, because growing any of those
 * arrays (or the map itself) moves the storage; callers must likewise
 * not retain a cell pointer across an insertion. The propagation
 * loops already reacquire watch lists after every call that may grow
 * a table.
 *
 * Semantics match the linear lists exactly. An absent variable reads
 * as the list default (value 0, reason -1, position/stamp 0, not
 * root-done); clearing a value writes 0 where the lists removed the
 * entry (reads are identical); and the backward stamp/root-done
 * resets clear the cell fields in place. Insertion grows the table on
 * demand at load factor 1/2 and reports allocation failure (NULL) to
 * the same OOM paths the lists used. Key 0 is the empty-slot sentinel;
 * sparse keys are >= CF_DRUP_DENSE_LIMIT > 0, and variable 0 (an
 * invalid literal, rejected upstream) never reaches this map. This
 * helper is duplicated here rather than factored into cf_util: the
 * LRUP CfVarSet it mirrors is likewise file-local, and a shared helper
 * would put unrelated consumers at risk for no reuse today. */
typedef struct {
  uint32_t key; /* variable id, 0 = empty slot */
  uint32_t stamp; /* backward analysis mark */
  int64_t reason; /* backward implication reason, -1 = none */
  size_t position; /* backward trail position */
  size_t watch[2]; /* one-based sparse-watches index, by literal sign */
  size_t occ[2]; /* one-based RAT sparse-occurrence index, by literal sign */
  int8_t raw; /* assignment value by variable (callers apply the sign) */
  bool done; /* backward root-marking flag */
} CfDrupSparseCell;

typedef struct {
  CfDrupSparseCell* t;
  size_t cap; /* power of two, 0 = no table allocated yet */
  size_t len; /* occupied cells; kept <= cap/2 by insertion growth */
} CfDrupSparseMap;

/* Lookup and insertion are kept out of line on purpose: they are only
 * reached from the sparse branches, and inlining the probe loop (or
 * the growth/rehash path) into the value/watch accessors bloats those
 * hot dense accessors, which the dense control cases run entirely
 * through. The slot probe still inlines into the lookup. */
#if defined(_MSC_VER)
#define CF_DRUP_SPARSE_NOINLINE __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#define CF_DRUP_SPARSE_NOINLINE __attribute__((noinline))
#else
#define CF_DRUP_SPARSE_NOINLINE
#endif

static size_t cf_drup_sparse_slot(const CfDrupSparseMap* map, uint32_t key) {
  uint32_t x = key;
  x ^= x >> 16;
  x *= 0x7feb352du;
  x ^= x >> 15;
  size_t at = (size_t)x & (map->cap - 1);
  while (map->t[at].key != 0 && map->t[at].key != key)
    at = (at + 1) & (map->cap - 1);
  return at;
}

CF_DRUP_SPARSE_NOINLINE static CfDrupSparseCell* cf_drup_sparse_find(
    const CfDrupSparseMap* map, int32_t variable) {
  if (map->cap == 0 || variable <= 0) return NULL;
  size_t at = cf_drup_sparse_slot(map, (uint32_t)variable);
  return map->t[at].key != 0 ? &map->t[at] : NULL;
}

/* Returns the cell for variable, inserting a default cell (reason -1,
 * everything else zero) when absent. NULL = allocation failure; the
 * map is unchanged in that case. */
CF_DRUP_SPARSE_NOINLINE static CfDrupSparseCell* cf_drup_sparse_new(
    CfDrupSparseMap* map, int32_t variable) {
  if (variable <= 0) return NULL;
  CfDrupSparseCell* cell = cf_drup_sparse_find(map, variable);
  if (cell != NULL) return cell;
  if (map->len >= map->cap / 2) {
    size_t new_cap = map->cap != 0 ? map->cap * 2 : 32;
    if (map->cap > SIZE_MAX / (2 * sizeof(CfDrupSparseCell))) return NULL;
    CfDrupSparseCell* table =
        (CfDrupSparseCell*)calloc(new_cap, sizeof(CfDrupSparseCell));
    if (table == NULL) return NULL;
    CfDrupSparseMap grown;
    grown.t = table;
    grown.cap = new_cap;
    grown.len = map->len;
    for (size_t i = 0; i < map->cap; i++) {
      if (map->t[i].key != 0)
        grown.t[cf_drup_sparse_slot(&grown, map->t[i].key)] = map->t[i];
    }
    free(map->t);
    *map = grown;
  }
  CfDrupSparseCell* slot = &map->t[cf_drup_sparse_slot(map, (uint32_t)variable)];
  memset(slot, 0, sizeof(*slot));
  slot->key = (uint32_t)variable;
  slot->reason = -1;
  map->len++;
  return slot;
}

static void cf_drup_sparse_reset_stamps(CfDrupSparseMap* map) {
  for (size_t i = 0; i < map->cap; i++) map->t[i].stamp = 0;
}

static void cf_drup_sparse_reset_stamp_done(CfDrupSparseMap* map) {
  for (size_t i = 0; i < map->cap; i++) {
    map->t[i].stamp = 0;
    map->t[i].done = false;
  }
}

typedef struct {
  size_t key; /* literal index for watches / RAT occurrence lists */
  CfIntVec vec;
} CfSparseVecList;

typedef struct {
  CfIntVec* clauses; /* stored propagation clauses (open literals) */
  size_t clauses_len;
  size_t clauses_cap;
  uint8_t* deleted;
  size_t deleted_len;
  size_t deleted_cap;
  CfClauseMap by_clause;
  CfIntVec* watches; /* dense, by literal index */
  size_t watches_len;
  size_t watches_cap;
  int8_t* values; /* dense, by variable */
  size_t values_len;
  size_t values_cap;
  CfDrupSparseMap sparse_map;
  CfSparseVecList* sparse_watches;
  size_t sparse_watches_len;
  size_t sparse_watches_cap;
  CfIntVec trail;
  size_t head;
  bool root_conflict;
  bool rat_enabled;
  /* RAT opposing-clause index: full normalized clauses by literal. */
  CfIntVec* rat_clauses;
  size_t rat_clauses_len;
  size_t rat_clauses_cap;
  uint8_t* rat_deleted;
  size_t rat_deleted_len;
  size_t rat_deleted_cap;
  CfClauseMap rat_by_clause;
  CfIntVec* rat_occ; /* dense occurrence lists, by literal index */
  size_t rat_occ_len;
  size_t rat_occ_cap;
  CfSparseVecList* rat_sparse_occ;
  size_t rat_sparse_occ_len;
  size_t rat_sparse_occ_cap;
  uint64_t visits; /* phi work counter */
  bool oom;
} CfRup;

static void cf_rup_init(CfRup* rup) {
  memset(rup, 0, sizeof(*rup));
  cf_clause_map_init(&rup->by_clause);
  cf_clause_map_init(&rup->rat_by_clause);
}

static void cf_rup_free(CfRup* rup) {
  for (size_t i = 0; i < rup->clauses_len; i++) cf_intvec_free(&rup->clauses[i]);
  free(rup->clauses);
  free(rup->deleted);
  cf_clause_map_free(&rup->by_clause);
  for (size_t i = 0; i < rup->watches_len; i++) cf_intvec_free(&rup->watches[i]);
  free(rup->watches);
  free(rup->values);
  free(rup->sparse_map.t);
  for (size_t i = 0; i < rup->sparse_watches_len; i++)
    cf_intvec_free(&rup->sparse_watches[i].vec);
  free(rup->sparse_watches);
  cf_intvec_free(&rup->trail);
  for (size_t i = 0; i < rup->rat_clauses_len; i++)
    cf_intvec_free(&rup->rat_clauses[i]);
  free(rup->rat_clauses);
  free(rup->rat_deleted);
  cf_clause_map_free(&rup->rat_by_clause);
  for (size_t i = 0; i < rup->rat_occ_len; i++) cf_intvec_free(&rup->rat_occ[i]);
  free(rup->rat_occ);
  for (size_t i = 0; i < rup->rat_sparse_occ_len; i++)
    cf_intvec_free(&rup->rat_sparse_occ[i].vec);
  free(rup->rat_sparse_occ);
}

static bool cf_rup_grow(CfRup* rup, int32_t literal) {
  size_t v = (size_t)cf_var_of(literal);
  if (v >= (size_t)CF_DRUP_DENSE_LIMIT || v < rup->values_len) return true;
  size_t need_values = v + 1;
  size_t grown_values = rup->values_len * 2;
  if (grown_values < need_values) grown_values = need_values;
  if (!cfcert_grow((void**)&rup->values, &rup->values_cap, grown_values, sizeof(int8_t))) {
    rup->oom = true;
    return false;
  }
  memset(rup->values + rup->values_len, 0, (grown_values - rup->values_len) * sizeof(int8_t));
  rup->values_len = grown_values;
  size_t need_watches = 2 * (v + 1);
  size_t grown_watches = rup->watches_len * 2;
  if (grown_watches < need_watches) grown_watches = need_watches;
  if (!cfcert_grow((void**)&rup->watches, &rup->watches_cap, grown_watches,
                   sizeof(CfIntVec))) {
    rup->oom = true;
    return false;
  }
  memset(rup->watches + rup->watches_len, 0,
         (grown_watches - rup->watches_len) * sizeof(CfIntVec));
  rup->watches_len = grown_watches;
  return true;
}

static int cf_rup_value(const CfRup* rup, int32_t literal) {
  int32_t var = cf_var_of(literal);
  int raw = 0;
  if ((size_t)var < (size_t)CF_DRUP_DENSE_LIMIT) {
    if ((size_t)var < rup->values_len) raw = rup->values[var];
  } else {
    const CfDrupSparseCell* cell = cf_drup_sparse_find(&rup->sparse_map, var);
    if (cell != NULL) raw = cell->raw;
  }
  return literal > 0 ? raw : -raw;
}

static bool cf_rup_set_value(CfRup* rup, int32_t variable, int8_t raw) {
  if ((size_t)variable < (size_t)CF_DRUP_DENSE_LIMIT) {
    if ((size_t)variable >= rup->values_len && !cf_rup_grow(rup, variable))
      return false;
    rup->values[variable] = raw;
    return true;
  }
  CfDrupSparseCell* cell = cf_drup_sparse_new(&rup->sparse_map, variable);
  if (cell == NULL) {
    rup->oom = true;
    return false;
  }
  cell->raw = raw;
  return true;
}

static void cf_rup_clear_value(CfRup* rup, int32_t variable) {
  if ((size_t)variable < (size_t)CF_DRUP_DENSE_LIMIT) {
    if ((size_t)variable < rup->values_len) rup->values[variable] = 0;
    return;
  }
  CfDrupSparseCell* cell = cf_drup_sparse_find(&rup->sparse_map, variable);
  if (cell != NULL) cell->raw = 0;
}

static CfIntVec* cf_rup_watch_ptr(CfRup* rup, int32_t literal) {
  if ((size_t)cf_var_of(literal) >= (size_t)CF_DRUP_DENSE_LIMIT) {
    size_t key = cf_lit_index(literal);
    CfDrupSparseCell* cell =
        cf_drup_sparse_new(&rup->sparse_map, cf_var_of(literal));
    if (cell == NULL) {
      rup->oom = true;
      return NULL;
    }
    size_t* at = &cell->watch[key & 1];
    if (*at != 0) return &rup->sparse_watches[*at - 1].vec;
    if (!cfcert_grow((void**)&rup->sparse_watches, &rup->sparse_watches_cap,
                     rup->sparse_watches_len + 1, sizeof(CfSparseVecList))) {
      rup->oom = true;
      return NULL;
    }
    CfSparseVecList* slot = &rup->sparse_watches[rup->sparse_watches_len];
    memset(slot, 0, sizeof(*slot));
    slot->key = key;
    *at = ++rup->sparse_watches_len;
    return &slot->vec;
  }
  if (cf_lit_index(literal) >= rup->watches_len && !cf_rup_grow(rup, literal))
    return NULL;
  return &rup->watches[cf_lit_index(literal)];
}

static bool cf_rup_watch_push(CfRup* rup, int32_t literal, int32_t id) {
  CfIntVec* list = cf_rup_watch_ptr(rup, literal);
  if (list == NULL) return false;
  if (!cf_intvec_push(list, id)) {
    rup->oom = true;
    return false;
  }
  return true;
}

static bool cf_rup_assign(CfRup* rup, int32_t literal) {
  if (!cf_rup_set_value(rup, cf_var_of(literal), literal > 0 ? (int8_t)1 : (int8_t)-1))
    return false;
  if (!cf_intvec_push(&rup->trail, literal)) {
    rup->oom = true;
    return false;
  }
  return true;
}

/* Takes ownership of *open on every path (the vector is either stored or
 * freed here). full_sorted is only read for the clause map key. */
static bool cf_rup_store_clause(CfRup* rup, CfIntVec* open, const int32_t* full_sorted,
                                size_t full_len) {
  int32_t id = (int32_t)rup->clauses_len;
  if (!cfcert_grow((void**)&rup->deleted, &rup->deleted_cap, rup->deleted_len + 1,
                   sizeof(uint8_t)) ||
      !cfcert_grow((void**)&rup->clauses, &rup->clauses_cap, rup->clauses_len + 1,
                   sizeof(CfIntVec))) {
    cf_intvec_free(open);
    rup->oom = true;
    return false;
  }
  rup->deleted[rup->deleted_len++] = 0;
  rup->clauses[rup->clauses_len] = *open;
  rup->clauses_len++;
  open->data = NULL;
  open->len = 0;
  open->cap = 0;
  int32_t first = rup->clauses[(size_t)id].data[0];
  int32_t second = rup->clauses[(size_t)id].data[1];
  if (!cf_rup_watch_push(rup, first, id) || !cf_rup_watch_push(rup, second, id))
    return false;
  if (!cf_clause_map_push(&rup->by_clause, full_sorted, full_len, id)) {
    rup->oom = true;
    return false;
  }
  return true;
}

static CfIntVec* cf_rup_rat_occ_ptr(CfRup* rup, int32_t literal) {
  if ((size_t)cf_var_of(literal) >= (size_t)CF_DRUP_DENSE_LIMIT) {
    size_t key = cf_lit_index(literal);
    CfDrupSparseCell* cell =
        cf_drup_sparse_new(&rup->sparse_map, cf_var_of(literal));
    if (cell == NULL) {
      rup->oom = true;
      return NULL;
    }
    size_t* at = &cell->occ[key & 1];
    if (*at != 0) return &rup->rat_sparse_occ[*at - 1].vec;
    if (!cfcert_grow((void**)&rup->rat_sparse_occ, &rup->rat_sparse_occ_cap,
                     rup->rat_sparse_occ_len + 1, sizeof(CfSparseVecList))) {
      rup->oom = true;
      return NULL;
    }
    CfSparseVecList* slot = &rup->rat_sparse_occ[rup->rat_sparse_occ_len];
    memset(slot, 0, sizeof(*slot));
    slot->key = key;
    *at = ++rup->rat_sparse_occ_len;
    return &slot->vec;
  }
  size_t need = cf_lit_index(literal) + 1;
  if (rup->rat_occ_len < need) {
    size_t grown = rup->rat_occ_len * 2;
    if (grown < need) grown = need;
    if (!cfcert_grow((void**)&rup->rat_occ, &rup->rat_occ_cap, grown, sizeof(CfIntVec))) {
      rup->oom = true;
      return NULL;
    }
    memset(rup->rat_occ + rup->rat_occ_len, 0,
           (grown - rup->rat_occ_len) * sizeof(CfIntVec));
    rup->rat_occ_len = grown;
  }
  return &rup->rat_occ[cf_lit_index(literal)];
}

static const CfIntVec* cf_rup_rat_occ_find(const CfRup* rup, int32_t literal) {
  static const CfIntVec empty_vec = {NULL, 0, 0};
  if ((size_t)cf_var_of(literal) >= (size_t)CF_DRUP_DENSE_LIMIT) {
    size_t key = cf_lit_index(literal);
    const CfDrupSparseCell* cell =
        cf_drup_sparse_find(&rup->sparse_map, cf_var_of(literal));
    if (cell != NULL && cell->occ[key & 1] != 0)
      return &rup->rat_sparse_occ[cell->occ[key & 1] - 1].vec;
    return &empty_vec;
  }
  size_t at = cf_lit_index(literal);
  return at < rup->rat_occ_len ? &rup->rat_occ[at] : &empty_vec;
}

static bool cf_rup_rat_register(CfRup* rup, const int32_t* sorted, size_t len) {
  int32_t id = (int32_t)rup->rat_clauses_len;
  CfIntVec copy;
  memset(&copy, 0, sizeof(copy));
  if (len != 0) {
    copy.data = (int32_t*)malloc(len * sizeof(int32_t));
    if (copy.data == NULL) {
      rup->oom = true;
      return false;
    }
    memcpy(copy.data, sorted, len * sizeof(int32_t));
    copy.len = len;
    copy.cap = len;
  }
  if (!cfcert_grow((void**)&rup->rat_deleted, &rup->rat_deleted_cap,
                   rup->rat_deleted_len + 1, sizeof(uint8_t)) ||
      !cfcert_grow((void**)&rup->rat_clauses, &rup->rat_clauses_cap,
                   rup->rat_clauses_len + 1, sizeof(CfIntVec))) {
    cf_intvec_free(&copy);
    rup->oom = true;
    return false;
  }
  rup->rat_deleted[rup->rat_deleted_len++] = 0;
  rup->rat_clauses[rup->rat_clauses_len++] = copy;
  if (!cf_clause_map_push(&rup->rat_by_clause, sorted, len, id)) {
    rup->oom = true;
    return false;
  }
  for (size_t i = 0; i < len; i++) {
    CfIntVec* occ = cf_rup_rat_occ_ptr(rup, sorted[i]);
    if (occ == NULL || !cf_intvec_push(occ, id)) {
      rup->oom = true;
      return false;
    }
  }
  return true;
}

static bool cf_rup_rat_remove(CfRup* rup, const int32_t* sorted, size_t len) {
  int32_t id = cf_clause_map_pop(&rup->rat_by_clause, sorted, len);
  if (id < 0) return false;
  rup->rat_deleted[(size_t)id] = 1;
  cf_intvec_free(&rup->rat_clauses[(size_t)id]);
  return true;
}

/* Watch-pointer lifetime: `list` is reused across the non-growing
 * compaction paths below (deleted/satisfied/kept entries, watch moves
 * search, value reads). cf_rup_watch_push and cf_rup_assign may grow the
 * dense or sparse watch tables (cf_rup_grow / sparse append in
 * cf_rup_watch_ptr), so `list` is reacquired unconditionally after each
 * of those calls and never used across them. The conflict tail is moved
 * with one memmove instead of a fresh lookup per remaining entry. */
static bool cf_rup_propagate(CfRup* rup) {
  while (rup->head < rup->trail.len) {
    int32_t falsified = -rup->trail.data[rup->head++];
    CfIntVec* list = cf_rup_watch_ptr(rup, falsified);
    if (list == NULL) return false;
    size_t keep = 0;
    size_t i = 0;
    while (i < list->len) {
      rup->visits++;
      int32_t id = list->data[i];
      if (rup->deleted[(size_t)id]) {
        i++;
        continue;
      }
      int32_t* clause = rup->clauses[(size_t)id].data;
      size_t clause_len = rup->clauses[(size_t)id].len;
      if (clause[0] == falsified) {
        int32_t tmp = clause[0];
        clause[0] = clause[1];
        clause[1] = tmp;
      }
      if (cf_rup_value(rup, clause[0]) > 0) {
        list->data[keep++] = id;
        i++;
        continue;
      }
      bool moved = false;
      int32_t moved_to = 0;
      for (size_t k = 2; k < clause_len; k++) {
        if (cf_rup_value(rup, clause[k]) >= 0) {
          int32_t tmp = clause[1];
          clause[1] = clause[k];
          clause[k] = tmp;
          moved = true;
          moved_to = clause[1];
          break;
        }
      }
      if (moved) {
        if (!cf_rup_watch_push(rup, moved_to, id)) return false;
        list = cf_rup_watch_ptr(rup, falsified);
        if (list == NULL) return false;
        i++;
        continue;
      }
      list->data[keep++] = id;
      if (cf_rup_value(rup, clause[0]) < 0) {
        size_t tail = list->len - (i + 1);
        if (tail != 0) {
          memmove(&list->data[keep], &list->data[i + 1], tail * sizeof(int32_t));
        }
        list->len = keep + tail;
        return false;
      }
      if (!cf_rup_assign(rup, clause[0])) return false;
      list = cf_rup_watch_ptr(rup, falsified);
      if (list == NULL) return false;
      i++;
    }
    list->len = keep;
  }
  return true;
}

static bool cf_rup_add(CfRup* rup, const int32_t* src, size_t len) {
  if (rup->root_conflict) return true;
  CfIntVec clause;
  if (!cf_copy_sorted_clause(src, len, &clause)) {
    rup->oom = true;
    return false;
  }
  bool tautology = cf_is_tautology_sorted(clause.data, clause.len);
  if (rup->rat_enabled && clause.len != 0 && !tautology &&
      !cf_rup_rat_register(rup, clause.data, clause.len)) {
    cf_intvec_free(&clause);
    return false;
  }
  if (tautology) {
    cf_intvec_free(&clause);
    return true;
  }
  CfIntVec open;
  memset(&open, 0, sizeof(open));
  for (size_t i = 0; i < clause.len; i++) {
    int32_t lit = clause.data[i];
    if (!cf_rup_grow(rup, lit) || cf_rup_value(rup, lit) > 0) {
      bool oom = rup->oom;
      cf_intvec_free(&open);
      cf_intvec_free(&clause);
      if (oom) return false;
      return true; /* satisfied at the root forever */
    }
    if (cf_rup_value(rup, lit) == 0 && !cf_intvec_push(&open, lit)) {
      rup->oom = true;
      cf_intvec_free(&open);
      cf_intvec_free(&clause);
      return false;
    }
  }
  if (open.len == 0) {
    rup->root_conflict = true;
    cf_intvec_free(&open);
    cf_intvec_free(&clause);
    return true;
  }
  if (open.len == 1) {
    int32_t unit = open.data[0];
    bool ok = cf_rup_assign(rup, unit) && cf_rup_propagate(rup);
    bool oom = rup->oom;
    cf_intvec_free(&open);
    cf_intvec_free(&clause);
    if (oom) return false;
    if (!ok) rup->root_conflict = true;
    return true;
  }
  bool stored = cf_rup_store_clause(rup, &open, clause.data, clause.len);
  cf_intvec_free(&clause);
  return stored;
}

static bool cf_rup_add_rat(CfRup* rup, const int32_t* sorted, size_t len) {
  if (rup->root_conflict) return true;
  if (!rup->rat_enabled) return cf_rup_add(rup, sorted, len);
  if (len != 0 && !cf_is_tautology_sorted(sorted, len) &&
      !cf_rup_rat_register(rup, sorted, len))
    return false;
  CfIntVec open;
  memset(&open, 0, sizeof(open));
  bool any_true = false;
  for (size_t i = 0; i < len; i++) {
    int32_t lit = sorted[i];
    if (!cf_rup_grow(rup, lit)) {
      cf_intvec_free(&open);
      return false;
    }
    int v = cf_rup_value(rup, lit);
    if (v > 0) {
      any_true = true;
    } else if (v == 0 && !cf_intvec_push(&open, lit)) {
      rup->oom = true;
      cf_intvec_free(&open);
      return false;
    }
  }
  if (any_true) {
    cf_intvec_free(&open);
    return true;
  }
  if (open.len >= 2) return cf_rup_store_clause(rup, &open, sorted, len);
  if (open.len == 1 && len >= 2) {
    int32_t only_open = open.data[0];
    CfIntVec stored;
    memset(&stored, 0, sizeof(stored));
    if (!cf_intvec_push(&stored, only_open)) {
      rup->oom = true;
      cf_intvec_free(&stored);
      cf_intvec_free(&open);
      return false;
    }
    for (size_t i = 0; i < len; i++) {
      if (sorted[i] != only_open && !cf_intvec_push(&stored, sorted[i])) {
        rup->oom = true;
        cf_intvec_free(&stored);
        cf_intvec_free(&open);
        return false;
      }
    }
    cf_intvec_free(&open);
    return cf_rup_store_clause(rup, &stored, sorted, len);
  }
  cf_intvec_free(&open);
  return true;
}

static bool cf_rup_remove(CfRup* rup, const int32_t* src, size_t len) {
  CfIntVec clause;
  if (!cf_copy_sorted_clause(src, len, &clause)) {
    rup->oom = true;
    return false;
  }
  if (rup->rat_enabled) (void)cf_rup_rat_remove(rup, clause.data, clause.len);
  int32_t id = cf_clause_map_pop(&rup->by_clause, clause.data, clause.len);
  cf_intvec_free(&clause);
  if (id < 0) return false;
  rup->deleted[(size_t)id] = 1;
  cf_intvec_free(&rup->clauses[(size_t)id]);
  return true;
}

static bool cf_rup_implied(CfRup* rup, const int32_t* clause, size_t len) {
  if (rup->root_conflict) return true;
  if (len == 0) return false;
  for (size_t i = 0; i < len; i++) {
    if (!cf_rup_grow(rup, clause[i])) return false;
    if (cf_rup_value(rup, clause[i]) > 0) return true;
  }
  size_t mark = rup->trail.len;
  bool conflict = false;
  for (size_t i = 0; i < len; i++) {
    int v = cf_rup_value(rup, clause[i]);
    if (v > 0) {
      conflict = true;
      break;
    }
    if (v == 0 && !cf_rup_assign(rup, -clause[i])) return false;
  }
  if (!conflict) {
    bool propagated = cf_rup_propagate(rup);
    if (rup->oom) return false;
    conflict = !propagated;
  }
  while (rup->trail.len > mark) {
    int32_t lit = rup->trail.data[rup->trail.len - 1];
    cf_rup_clear_value(rup, cf_var_of(lit));
    rup->trail.len--;
  }
  rup->head = mark;
  return conflict;
}

/* ---------------- RAT fallback ---------------- */

typedef enum {
  CF_RAT_ACCEPT,
  CF_RAT_REJECT,
  CF_RAT_BUDGET,
  CF_RAT_ABORTED,
  CF_RAT_OOM
} CfRatOutcome;

typedef struct {
  CfRup* rup;
  const CfDeadline* deadline;
  int abort_kind; /* cf_deadline_poll result when aborted */
  uint64_t work;
  size_t checks;
} CfRatCtx;

static bool cf_rat_poll(CfRatCtx* ctx) {
  int kind = cf_deadline_poll(ctx->deadline);
  if (kind == 0) return false;
  ctx->abort_kind = kind;
  return true;
}

static bool cf_rat_charge(CfRatCtx* ctx, uint64_t units) {
  ctx->work += units;
  return ctx->work <= (uint64_t)CF_RAT_MAX_WORK;
}

static size_t cf_rat_active_occurrences(CfRup* rup, int32_t literal, size_t* scanned,
                                        CfRatCtx* ctx, bool* aborted) {
  const CfIntVec* occ = cf_rup_rat_occ_find(rup, literal);
  size_t active = 0;
  *scanned = 0;
  for (size_t i = 0; i < occ->len; i++) {
    ++*scanned;
    if ((*scanned & 0x1FFFu) == 0 && ctx != NULL && cf_rat_poll(ctx)) {
      *aborted = true;
      return active;
    }
    if (!rup->rat_deleted[(size_t)occ->data[i]]) active++;
  }
  return active;
}

static bool cf_rat_active_clause_ids(CfRup* rup, int32_t literal, CfIntVec* out,
                                    size_t* scanned, CfRatCtx* ctx, bool* aborted) {
  const CfIntVec* occ = cf_rup_rat_occ_find(rup, literal);
  out->len = 0;
  *scanned = 0;
  for (size_t i = 0; i < occ->len; i++) {
    ++*scanned;
    if ((*scanned & 0x1FFFu) == 0 && ctx != NULL && cf_rat_poll(ctx)) {
      *aborted = true;
      return true;
    }
    if (!rup->rat_deleted[(size_t)occ->data[i]] && !cf_intvec_push(out, occ->data[i])) {
      rup->oom = true;
      return false;
    }
  }
  return true;
}

/* 1 = RUP, 0 = not RUP, -1 = budget, -2 = aborted, -3 = OOM. */
static int cf_rat_check_resolvent(CfRatCtx* ctx, const int32_t* resolvent, size_t len) {
  ctx->checks++;
  if (ctx->checks > (size_t)CF_RAT_MAX_RESOLVENT_CHECKS) return -1;
  if (cf_rat_poll(ctx)) return -2;
  uint64_t before = ctx->rup->visits;
  bool ok = cf_rup_implied(ctx->rup, resolvent, len);
  if (ctx->rup->oom) return -3;
  if (!cf_rat_charge(ctx, ctx->rup->visits - before + 1)) return -1;
  return ok ? 1 : 0;
}

typedef struct {
  int32_t literal;
  bool fresh;
  size_t opposing;
  size_t order;
} CfRatCandidate;

static int cf_rat_candidate_cmp(const void* a, const void* b) {
  const CfRatCandidate* x = (const CfRatCandidate*)a;
  const CfRatCandidate* y = (const CfRatCandidate*)b;
  if (x->fresh != y->fresh) return x->fresh ? -1 : 1;
  if (x->opposing != y->opposing) return x->opposing < y->opposing ? -1 : 1;
  if (x->order != y->order) return x->order < y->order ? -1 : 1;
  return 0;
}

static CfRatOutcome cf_rup_try_rat(CfRup* rup, const int32_t* sorted, size_t len,
                                   const CfDeadline* deadline, int* abort_kind_out) {
  if (!rup->rat_enabled || len == 0 || rup->root_conflict) return CF_RAT_REJECT;
  if (cf_is_tautology_sorted(sorted, len)) return CF_RAT_REJECT;
  CfRatCtx ctx;
  memset(&ctx, 0, sizeof(ctx));
  ctx.rup = rup;
  ctx.deadline = deadline;
  CfRatCandidate* candidates = NULL;
  if (len != 0) {
    candidates = (CfRatCandidate*)malloc(len * sizeof(CfRatCandidate));
    if (candidates == NULL) {
      rup->oom = true;
      return CF_RAT_OOM;
    }
  }
  for (size_t pos = 0; pos < len; pos++) {
    int32_t literal = sorted[pos];
    size_t scanned_opposing = 0;
    size_t scanned_positive = 0;
    bool aborted = false;
    size_t opposing = cf_rat_active_occurrences(rup, -literal, &scanned_opposing, &ctx,
                                                &aborted);
    if (aborted) {
      *abort_kind_out = ctx.abort_kind;
      free(candidates);
      return CF_RAT_ABORTED;
    }
    size_t positive = cf_rat_active_occurrences(rup, literal, &scanned_positive, &ctx,
                                                &aborted);
    if (aborted) {
      *abort_kind_out = ctx.abort_kind;
      free(candidates);
      return CF_RAT_ABORTED;
    }
    if (!cf_rat_charge(&ctx, (uint64_t)(scanned_opposing + scanned_positive))) {
      free(candidates);
      return CF_RAT_BUDGET;
    }
    bool fresh = opposing == 0 && positive == 0 && cf_rup_value(rup, literal) == 0;
    candidates[pos].literal = literal;
    candidates[pos].fresh = fresh;
    candidates[pos].opposing = opposing;
    candidates[pos].order = pos;
    if (cf_rat_poll(&ctx)) {
      *abort_kind_out = ctx.abort_kind;
      free(candidates);
      return CF_RAT_ABORTED;
    }
  }
  qsort(candidates, len, sizeof(CfRatCandidate), cf_rat_candidate_cmp);
  for (size_t ci = 0; ci < len; ci++) {
    if (cf_rat_poll(&ctx)) {
      *abort_kind_out = ctx.abort_kind;
      free(candidates);
      return CF_RAT_ABORTED;
    }
    int32_t literal = candidates[ci].literal;
    CfIntVec base;
    memset(&base, 0, sizeof(base));
    for (size_t i = 0; i < len; i++) {
      if (sorted[i] != literal && !cf_intvec_push(&base, sorted[i])) {
        rup->oom = true;
        cf_intvec_free(&base);
        free(candidates);
        return CF_RAT_OOM;
      }
    }
    bool witness_ok = true;
    if (cf_rup_value(rup, -literal) > 0 && !cf_is_tautology_sorted(base.data, base.len)) {
      int outcome = cf_rat_check_resolvent(&ctx, base.data, base.len);
      if (outcome == -2) {
        *abort_kind_out = ctx.abort_kind;
        cf_intvec_free(&base);
        free(candidates);
        return CF_RAT_ABORTED;
      }
      if (outcome == -3) {
        cf_intvec_free(&base);
        free(candidates);
        return CF_RAT_OOM;
      }
      if (outcome < 0) {
        cf_intvec_free(&base);
        free(candidates);
        return CF_RAT_BUDGET;
      }
      if (outcome == 0) witness_ok = false;
    }
    if (witness_ok) {
      CfIntVec opposing_ids;
      memset(&opposing_ids, 0, sizeof(opposing_ids));
      size_t scanned = 0;
      bool aborted = false;
      bool ids_ok = cf_rat_active_clause_ids(rup, -literal, &opposing_ids, &scanned, &ctx,
                                             &aborted);
      if (aborted) {
        *abort_kind_out = ctx.abort_kind;
        cf_intvec_free(&opposing_ids);
        cf_intvec_free(&base);
        free(candidates);
        return CF_RAT_ABORTED;
      }
      if (!ids_ok) {
        cf_intvec_free(&opposing_ids);
        cf_intvec_free(&base);
        free(candidates);
        return CF_RAT_OOM;
      }
      if (!cf_rat_charge(&ctx, (uint64_t)scanned)) {
        cf_intvec_free(&opposing_ids);
        cf_intvec_free(&base);
        free(candidates);
        return CF_RAT_BUDGET;
      }
      for (size_t oi = 0; oi < opposing_ids.len && witness_ok; oi++) {
        if (cf_rat_poll(&ctx)) {
          *abort_kind_out = ctx.abort_kind;
          cf_intvec_free(&opposing_ids);
          cf_intvec_free(&base);
          free(candidates);
          return CF_RAT_ABORTED;
        }
        int32_t clause_id = opposing_ids.data[oi];
        const int32_t* clause_d = rup->rat_clauses[(size_t)clause_id].data;
        size_t clause_d_len = rup->rat_clauses[(size_t)clause_id].len;
        CfIntVec rest;
        memset(&rest, 0, sizeof(rest));
        for (size_t i = 0; i < clause_d_len; i++) {
          if (clause_d[i] != -literal && !cf_intvec_push(&rest, clause_d[i])) {
            rup->oom = true;
            cf_intvec_free(&rest);
            cf_intvec_free(&opposing_ids);
            cf_intvec_free(&base);
            free(candidates);
            return CF_RAT_OOM;
          }
        }
        bool tautological = false;
        for (size_t i = 0; i < rest.len; i++) {
          if (cf_clause_contains_sorted(base.data, base.len, -rest.data[i])) {
            tautological = true;
            break;
          }
        }
        if (tautological) {
          bool within = cf_rat_charge(&ctx, (uint64_t)rest.len);
          cf_intvec_free(&rest);
          if (!within) {
            cf_intvec_free(&opposing_ids);
            cf_intvec_free(&base);
            free(candidates);
            return CF_RAT_BUDGET;
          }
          continue;
        }
        CfIntVec resolvent;
        memset(&resolvent, 0, sizeof(resolvent));
        size_t a = 0;
        size_t b = 0;
        bool resolvent_ok = true;
        while (a < base.len || b < rest.len) {
          int32_t next;
          if (b >= rest.len || (a < base.len && base.data[a] < rest.data[b])) {
            next = base.data[a++];
          } else if (a >= base.len || rest.data[b] < base.data[a]) {
            next = rest.data[b++];
          } else {
            next = base.data[a];
            a++;
            b++;
          }
          if ((resolvent.len == 0 || resolvent.data[resolvent.len - 1] != next) &&
              !cf_intvec_push(&resolvent, next)) {
            rup->oom = true;
            resolvent_ok = false;
            break;
          }
        }
        size_t resolvent_len = resolvent.len;
        cf_intvec_free(&rest);
        if (!resolvent_ok) {
          cf_intvec_free(&resolvent);
          cf_intvec_free(&opposing_ids);
          cf_intvec_free(&base);
          free(candidates);
          return CF_RAT_OOM;
        }
        if (!cf_rat_charge(&ctx, (uint64_t)resolvent_len)) {
          cf_intvec_free(&resolvent);
          cf_intvec_free(&opposing_ids);
          cf_intvec_free(&base);
          free(candidates);
          return CF_RAT_BUDGET;
        }
        int outcome = cf_rat_check_resolvent(&ctx, resolvent.data, resolvent.len);
        cf_intvec_free(&resolvent);
        if (outcome == -2) {
          *abort_kind_out = ctx.abort_kind;
          cf_intvec_free(&opposing_ids);
          cf_intvec_free(&base);
          free(candidates);
          return CF_RAT_ABORTED;
        }
        if (outcome == -3) {
          cf_intvec_free(&opposing_ids);
          cf_intvec_free(&base);
          free(candidates);
          return CF_RAT_OOM;
        }
        if (outcome < 0) {
          cf_intvec_free(&opposing_ids);
          cf_intvec_free(&base);
          free(candidates);
          return CF_RAT_BUDGET;
        }
        if (outcome == 0) witness_ok = false;
      }
      cf_intvec_free(&opposing_ids);
    }
    cf_intvec_free(&base);
    if (witness_ok) {
      free(candidates);
      return CF_RAT_ACCEPT;
    }
  }
  free(candidates);
  return CF_RAT_REJECT;
}

/* ---------------- proof stream parser ----------------
 * Stream-insensitive port of the istream parse_clauses in
 * drup_check.cpp: clauses may span lines, a 'c' at a line start comments
 * out the rest of the line, a 'd' at a line start with no clause in
 * progress marks a deletion, integers are strtoll-parsed and must be
 * whitespace-separated and in +-2147483647 range. No DIMACS header is
 * accepted in a proof (the C++ stream parser is called with no header
 * for proofs). Parse errors are returned as static messages; a visitor
 * stop (deadline abort / OOM) ends the parse at once with no error. */

typedef enum { CF_VISIT_CONTINUE, CF_VISIT_STOP } CfVisitStatus;
typedef CfVisitStatus (*CfClauseVisit)(void* ctx, const int32_t* clause, size_t len,
                                       bool deletion);

static bool cf_is_lit_separator(char ch) {
  return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
}

static const char* cf_drup_parse_stream(FILE* input, CfClauseVisit visit, void* ctx,
                                       bool* stopped_out) {
  CfIntVec clause;
  memset(&clause, 0, sizeof(clause));
  bool deletion = false;
  const char* error = NULL;
  *stopped_out = false;
  CfcertLineReader reader;
  cfcert_line_reader_init(&reader, input);
  const char* line = NULL;
  size_t line_len = 0;
  while (error == NULL && !*stopped_out &&
         cfcert_line_reader_next(&reader, &line, &line_len)) {
    size_t position = 0;
    bool line_start = true;
    while (position < line_len) {
      char ch = line[position];
      if (ch == ' ' || ch == '\t' || ch == '\r') {
        position++;
        continue;
      }
      if (line_start && ch == 'c') break;
      if (line_start && ch == 'p') {
        error = "unexpected problem line in clause text";
        break;
      }
      if (line_start && clause.len == 0 && ch == 'd') {
        deletion = true;
        position++;
        line_start = false;
        continue;
      }
      line_start = false;
      char* end = NULL;
      long long literal = strtoll(line + position, &end, 10);
      if (end == line + position) {
        error = "unexpected character in clause text";
        break;
      }
      if (literal > 2147483647LL || literal < -2147483647LL) {
        error = "literal out of range";
        break;
      }
      position = (size_t)(end - line);
      if (position < line_len && !cf_is_lit_separator(line[position])) {
        error = "clause integers must be separated by whitespace";
        break;
      }
      if (literal == 0) {
        CfVisitStatus status = visit(ctx, clause.data, clause.len, deletion);
        clause.len = 0;
        deletion = false;
        if (status == CF_VISIT_STOP) {
          *stopped_out = true;
          break;
        }
      } else if (!cf_intvec_push(&clause, (int32_t)literal)) {
        error = "out of memory";
        break;
      }
    }
  }
  if (error == NULL && !*stopped_out && reader.error)
    error = "cannot read clause stream";
  if (error == NULL && !*stopped_out) {
    if (deletion)
      error = "deletion line ends without a terminating 0";
    else if (clause.len != 0)
      error = "clause text ends without a terminating 0";
  }
  cfcert_line_reader_free(&reader);
  cf_intvec_free(&clause);
  return error;
}

/* ---------------- forward replay ---------------- */

typedef struct {
  CfRup checker;
  CfDrupResult result;
  CfDeadline deadline;
  bool rat_enabled;
  bool has_poll;
  size_t records_since_poll;
  bool stop_parse;
} CfForwardReplay;

static void cf_forward_abort(CfForwardReplay* replay, bool cancelled_flag) {
  replay->result.ok = false;
  replay->result.aborted = true;
  replay->result.cancelled = cancelled_flag;
  replay->result.failed_lemma = 0;
  snprintf(replay->result.message, sizeof(replay->result.message), "%s",
           cancelled_flag ? "cancelled" : "deadline exceeded");
}

typedef enum { CF_FWD_OK, CF_FWD_ABORTED, CF_FWD_BAD } CfFwdInitKind;

static CfFwdInitKind cf_forward_init(CfForwardReplay* replay, const CfCnf* cnf,
                                     CfDeadline deadline, bool rat_enabled) {
  memset(replay, 0, sizeof(*replay));
  cf_rup_init(&replay->checker);
  cf_drup_result_init(&replay->result);
  replay->deadline = deadline;
  replay->rat_enabled = rat_enabled;
  replay->has_poll = deadline.deadline_ms != 0 || deadline.cancel != NULL;
  int kind = cf_deadline_poll(&deadline);
  if (kind != 0) {
    cf_forward_abort(replay, kind == 2);
    return CF_FWD_ABORTED;
  }
  if (rat_enabled) replay->checker.rat_enabled = true;
  size_t clauses_since_poll = 0;
  size_t nclauses = cnf != NULL ? cnf->nclauses : 0;
  for (size_t i = 0; i < nclauses; i++) {
    size_t len = 0;
    const int32_t* clause = cf_cnf_clause(cnf, i, &len);
    bool invalid = len != 0 && clause == NULL;
    for (size_t j = 0; j < len && !invalid; j++) {
      if (!cfcert_valid_literal(clause[j])) invalid = true;
    }
    if (invalid) {
      snprintf(replay->result.message, sizeof(replay->result.message), "%s",
               "invalid CNF literal");
      return CF_FWD_BAD;
    }
    if (!cf_rup_add(&replay->checker, clause, len)) {
      snprintf(replay->result.message, sizeof(replay->result.message), "%s",
               "out of memory");
      return CF_FWD_BAD;
    }
    if (replay->has_poll && ++clauses_since_poll >= (size_t)CF_DRUP_POLL_RECORDS) {
      clauses_since_poll = 0;
      kind = cf_deadline_poll(&replay->deadline);
      if (kind != 0) {
        cf_forward_abort(replay, kind == 2);
        return CF_FWD_ABORTED;
      }
    }
  }
  replay->result.ok = true;
  return CF_FWD_OK;
}

static void cf_forward_finalize_phi(CfDrupResult* result) {
  result->phi_P =
      cfcert_phi_ratio((uint64_t)result->lemmas_kept, (uint64_t)result->phi_lemmas_total);
  result->phi_S = cfcert_phi_ratio(result->sum_bytes_kept, result->sum_bytes_total);
  result->phi_c = cfcert_phi_ratio(result->sum_work_kept, result->sum_work_total);
}

static bool cf_forward_step_oom(CfForwardReplay* replay) {
  replay->result.ok = false;
  snprintf(replay->result.message, sizeof(replay->result.message), "%s", "out of memory");
  replay->stop_parse = true;
  return false;
}

static bool cf_forward_step(CfForwardReplay* replay, const int32_t* clause, size_t len,
                            bool deletion) {
  CfDrupResult* result = &replay->result;
  if (!result->ok) return false;
  if (replay->has_poll && ++replay->records_since_poll >= (size_t)CF_DRUP_POLL_RECORDS) {
    replay->records_since_poll = 0;
    int kind = cf_deadline_poll(&replay->deadline);
    if (kind != 0) {
      cf_forward_abort(replay, kind == 2);
      replay->stop_parse = true;
      return false;
    }
  }
  if (result->refuted) {
    result->ok = false;
    result->failed_lemma = result->lemmas + 1;
    snprintf(result->message, sizeof(result->message), "%s",
             "unexpected step after the empty clause");
    return false;
  }
  bool invalid = len != 0 && clause == NULL;
  for (size_t i = 0; i < len && !invalid; i++) {
    if (!cfcert_valid_literal(clause[i])) invalid = true;
  }
  if (invalid) {
    result->ok = false;
    result->failed_lemma = result->lemmas + 1;
    snprintf(result->message, sizeof(result->message), "%s", "invalid proof literal");
    return false;
  }
  if (deletion) {
    if (cf_rup_remove(&replay->checker, clause, len)) result->deletions++;
    if (replay->checker.oom) return cf_forward_step_oom(replay);
    return false;
  }
  result->lemmas++;
  result->checked_lemmas++;
  uint64_t visits_before = replay->checker.visits;
  uint64_t phi_lits = (uint64_t)len;
  uint64_t phi_bytes = cfcert_canonical_clause_bytes(clause, len);
  result->phi_lemmas_total++;
  result->sum_lits_total += phi_lits;
  result->sum_bytes_total += phi_bytes;
  bool accepted = false;
  bool rat_accepted = false;
  bool rat_budget_exceeded = false;
  CfIntVec normalized;
  memset(&normalized, 0, sizeof(normalized));
  bool have_normalized = false;
  if (len == 0) {
    accepted = replay->checker.root_conflict;
  } else {
    bool implied = cf_rup_implied(&replay->checker, clause, len);
    if (replay->checker.oom) {
      cf_intvec_free(&normalized);
      return cf_forward_step_oom(replay);
    }
    if (implied) {
      accepted = true;
    } else if (replay->rat_enabled && replay->checker.rat_enabled) {
      if (!cf_copy_sorted_clause(clause, len, &normalized))
        return cf_forward_step_oom(replay);
      have_normalized = true;
      int abort_kind = 0;
      CfRatOutcome outcome =
          cf_rup_try_rat(&replay->checker, normalized.data, normalized.len,
                         &replay->deadline, &abort_kind);
      if (outcome == CF_RAT_ABORTED) {
        cf_forward_abort(replay, abort_kind == 2);
        replay->stop_parse = true;
        cf_intvec_free(&normalized);
        return false;
      }
      if (outcome == CF_RAT_OOM) {
        cf_intvec_free(&normalized);
        return cf_forward_step_oom(replay);
      }
      if (outcome == CF_RAT_ACCEPT) {
        accepted = true;
        rat_accepted = true;
      } else if (outcome == CF_RAT_BUDGET) {
        rat_budget_exceeded = true;
      }
    }
  }
  {
    uint64_t phi_work = replay->checker.visits - visits_before;
    result->sum_work_total += phi_work;
    if (phi_work == 0) result->phi_undefined++;
    if (accepted) {
      result->lemmas_kept++;
      result->sum_lits_kept += phi_lits;
      result->sum_bytes_kept += phi_bytes;
      result->sum_work_kept += phi_work;
    }
  }
  if (!accepted) {
    result->ok = false;
    result->failed_lemma = result->lemmas;
    snprintf(result->message, sizeof(result->message), "%s",
             len == 0 ? "empty clause is not RUP"
                      : rat_budget_exceeded
                          ? "lemma is not RUP or RAT (RAT budget exceeded)"
                          : "lemma is not RUP or RAT");
    cf_intvec_free(&normalized);
    return false;
  }
  if (rat_accepted) result->rat_steps++;
  if (len == 0) {
    result->refuted = true;
  } else if (rat_accepted) {
    bool stored = cf_rup_add_rat(&replay->checker, normalized.data, normalized.len);
    cf_intvec_free(&normalized);
    have_normalized = false;
    if (!stored) return cf_forward_step_oom(replay);
  } else {
    if (!cf_rup_add(&replay->checker, clause, len))
      return cf_forward_step_oom(replay);
  }
  if (have_normalized) cf_intvec_free(&normalized);
  return true;
}

static CfVisitStatus cf_forward_visit(void* ctx, const int32_t* clause, size_t len,
                                      bool deletion) {
  CfForwardReplay* replay = (CfForwardReplay*)ctx;
  (void)cf_forward_step(replay, clause, len, deletion);
  return replay->stop_parse ? CF_VISIT_STOP : CF_VISIT_CONTINUE;
}

CfDrupResult cf_check_drup(const CfCnf* cnf, FILE* proof, CfDeadline deadline) {
  CfForwardReplay replay;
  CfFwdInitKind init = cf_forward_init(&replay, cnf, deadline, true);
  CfDrupResult out;
  if (init == CF_FWD_ABORTED) {
    out = replay.result;
    cf_rup_free(&replay.checker);
    return out;
  }
  const char* error = NULL;
  if (proof == NULL) {
    error = "cannot read clause stream";
  } else {
    bool stopped = false;
    error = cf_drup_parse_stream(proof, cf_forward_visit, &replay, &stopped);
  }
  if (error != NULL) {
    replay.result.ok = false;
    snprintf(replay.result.message, sizeof(replay.result.message), "%s", error);
  }
  cf_forward_finalize_phi(&replay.result);
  out = replay.result;
  cf_rup_free(&replay.checker);
  return out;
}

CfDrupResult cf_check_drup_steps(const CfCnf* cnf, const CfDrupStep* steps, size_t n_steps,
                                 const CfClauseRef* required, size_t n_required) {
  CfDrupResult result;
  cf_drup_result_init(&result);
  CfIntVec* missing = NULL;
  size_t missing_len = 0;
  size_t missing_cap = 0;
  size_t* widths = NULL;
  size_t widths_len = 0;
  size_t widths_cap = 0;
  for (size_t i = 0; i < n_required; i++) {
    const CfClauseRef* req = &required[i];
    bool invalid = req->len != 0 && req->lits == NULL;
    for (size_t j = 0; j < req->len && !invalid; j++) {
      if (!cfcert_valid_literal(req->lits[j])) invalid = true;
    }
    if (invalid) {
      snprintf(result.message, sizeof(result.message), "%s",
               "invalid required exclusion literal");
      for (size_t k = 0; k < missing_len; k++) cf_intvec_free(&missing[k]);
      free(missing);
      free(widths);
      return result;
    }
    CfIntVec clause;
    if (!cf_copy_sorted_clause(req->lits, req->len, &clause)) {
      snprintf(result.message, sizeof(result.message), "%s", "out of memory");
      for (size_t k = 0; k < missing_len; k++) cf_intvec_free(&missing[k]);
      free(missing);
      free(widths);
      return result;
    }
    bool width_seen = false;
    for (size_t k = 0; k < widths_len; k++) {
      if (widths[k] == clause.len) width_seen = true;
    }
    if (!width_seen &&
        !cfcert_grow((void**)&widths, &widths_cap, widths_len + 1, sizeof(size_t))) {
      cf_intvec_free(&clause);
      snprintf(result.message, sizeof(result.message), "%s", "out of memory");
      for (size_t k = 0; k < missing_len; k++) cf_intvec_free(&missing[k]);
      free(missing);
      free(widths);
      return result;
    }
    if (!width_seen) widths[widths_len++] = clause.len;
    bool dup = false;
    for (size_t k = 0; k < missing_len; k++) {
      if (cfcert_cmp_clause(missing[k].data, missing[k].len, clause.data, clause.len) ==
          0)
        dup = true;
    }
    if (dup) {
      cf_intvec_free(&clause);
    } else if (!cfcert_grow((void**)&missing, &missing_cap, missing_len + 1,
                            sizeof(CfIntVec))) {
      cf_intvec_free(&clause);
      snprintf(result.message, sizeof(result.message), "%s", "out of memory");
      for (size_t k = 0; k < missing_len; k++) cf_intvec_free(&missing[k]);
      free(missing);
      free(widths);
      return result;
    } else {
      missing[missing_len++] = clause;
    }
  }
  CfForwardReplay replay;
  (void)cf_forward_init(&replay, cnf, CF_NO_DEADLINE, false);
  if (steps == NULL) n_steps = 0;
  for (size_t i = 0; i < n_steps; i++) {
    const CfDrupStep* step = &steps[i];
    bool accepted = cf_forward_step(&replay, step->literals, step->n_literals,
                                    step->deletion);
    if (accepted && missing_len != 0) {
      CfIntVec clause;
      if (cf_copy_sorted_clause(step->literals, step->n_literals, &clause)) {
        bool width_seen = false;
        for (size_t k = 0; k < widths_len; k++) {
          if (widths[k] == clause.len) width_seen = true;
        }
        if (width_seen) {
          for (size_t k = 0; k < missing_len; k++) {
            if (cfcert_cmp_clause(missing[k].data, missing[k].len, clause.data,
                                  clause.len) == 0) {
              cf_intvec_free(&missing[k]);
              missing[k] = missing[missing_len - 1];
              missing_len--;
              break;
            }
          }
        }
        cf_intvec_free(&clause);
      }
    }
    if (!replay.result.ok) break;
  }
  if (replay.result.ok && !replay.result.refuted && missing_len != 0) {
    replay.result.ok = false;
    snprintf(replay.result.message, sizeof(replay.result.message), "%s",
             "proof is missing a required cube exclusion");
  }
  cf_forward_finalize_phi(&replay.result);
  CfDrupResult out = replay.result;
  cf_rup_free(&replay.checker);
  for (size_t k = 0; k < missing_len; k++) cf_intvec_free(&missing[k]);
  free(missing);
  free(widths);
  return out;
}

/* ---------------- backward (core-first) checker ---------------- */

typedef struct {
  int32_t slot;
  uint32_t epoch;
} CfBWatch;

typedef struct {
  CfBWatch* data;
  size_t len;
  size_t cap;
} CfBWatchVec;

static bool cf_bwatch_push(CfBWatchVec* vec, CfBWatch watch) {
  if (!cfcert_grow((void**)&vec->data, &vec->cap, vec->len + 1, sizeof(CfBWatch)))
    return false;
  vec->data[vec->len++] = watch;
  return true;
}

typedef struct {
  size_t key;
  CfBWatchVec vec;
} CfSparseWatchList;

typedef struct {
  int64_t item; /* -1 for a deletion */
  int64_t slot; /* stored copy added or deleted, -1 if none */
  size_t trail_after;
} CfBStep;

typedef struct {
  CfDrupResult result;
  int32_t* item_lits;
  size_t item_lits_len;
  size_t item_lits_cap;
  size_t* item_begin;
  size_t item_begin_cap;
  size_t* item_end;
  size_t item_end_cap;
  size_t* item_lemma;
  size_t item_lemma_cap;
  uint64_t* item_work;
  size_t item_work_cap;
  size_t item_count;
  int32_t* slot_lits;
  size_t slot_lits_len;
  size_t slot_lits_cap;
  size_t* slot_begin;
  size_t slot_begin_cap;
  int32_t* slot_size;
  size_t slot_size_cap;
  size_t* slot_item;
  size_t slot_item_cap;
  uint8_t* slot_active;
  size_t slot_active_cap;
  uint32_t* slot_epoch;
  size_t slot_epoch_cap;
  size_t slot_count;
  CfBStep* steps;
  size_t steps_len;
  size_t steps_cap;
  CfClauseMap by_clause;
  CfBWatchVec* watches;
  size_t watches_len;
  size_t watches_cap;
  int8_t* values;
  size_t values_cap;
  int64_t* reason;
  size_t reason_cap;
  size_t* position;
  size_t position_cap;
  size_t dense_len; /* shared logical length of values/reason/position */
  uint8_t* root_done;
  size_t root_done_len;
  size_t root_done_cap;
  uint32_t* stamp;
  size_t stamp_len;
  size_t stamp_cap;
  CfDrupSparseMap sparse_map;
  CfSparseWatchList* sparse_watches;
  size_t sparse_watches_len;
  size_t sparse_watches_cap;
  CfIntVec trail;
  size_t head;
  size_t input_trail;
  bool conflict;
  size_t conflict_item;
  int64_t conflict_step;
  uint8_t* marked;
  size_t marked_len;
  uint32_t current_stamp;
  CfIntVec open;
  CfIntVec stack;
  CfIntVec root_stack;
  uint64_t visits;
  int error_kind; /* 0 none, 1 out of memory, 2 logic error */
} CfBwd;

static void cf_bwd_init(CfBwd* bwd) {
  memset(bwd, 0, sizeof(*bwd));
  cf_drup_result_init(&bwd->result);
  bwd->result.ok = true;
  bwd->conflict_step = -1;
  cf_clause_map_init(&bwd->by_clause);
}

static void cf_bwd_free(CfBwd* bwd) {
  free(bwd->item_lits);
  free(bwd->item_begin);
  free(bwd->item_end);
  free(bwd->item_lemma);
  free(bwd->item_work);
  free(bwd->slot_lits);
  free(bwd->slot_begin);
  free(bwd->slot_size);
  free(bwd->slot_item);
  free(bwd->slot_active);
  free(bwd->slot_epoch);
  free(bwd->steps);
  cf_clause_map_free(&bwd->by_clause);
  for (size_t i = 0; i < bwd->watches_len; i++) free(bwd->watches[i].data);
  free(bwd->watches);
  free(bwd->values);
  free(bwd->reason);
  free(bwd->position);
  free(bwd->root_done);
  free(bwd->stamp);
  free(bwd->sparse_map.t);
  for (size_t i = 0; i < bwd->sparse_watches_len; i++)
    free(bwd->sparse_watches[i].vec.data);
  free(bwd->sparse_watches);
  cf_intvec_free(&bwd->trail);
  free(bwd->marked);
  cf_intvec_free(&bwd->open);
  cf_intvec_free(&bwd->stack);
  cf_intvec_free(&bwd->root_stack);
}

static bool cf_bwd_fail_oom(CfBwd* bwd) {
  bwd->error_kind = 1;
  return false;
}

static bool cf_bwd_grow(CfBwd* bwd, int32_t literal) {
  size_t v = (size_t)cf_var_of(literal);
  if (v >= (size_t)CF_DRUP_DENSE_LIMIT || v < bwd->dense_len) return true;
  size_t need = v + 1;
  if (!cfcert_grow((void**)&bwd->values, &bwd->values_cap, need, sizeof(int8_t)) ||
      !cfcert_grow((void**)&bwd->reason, &bwd->reason_cap, need, sizeof(int64_t)) ||
      !cfcert_grow((void**)&bwd->position, &bwd->position_cap, need, sizeof(size_t)) ||
      !cfcert_grow((void**)&bwd->watches, &bwd->watches_cap, 2 * need,
                   sizeof(CfBWatchVec)))
    return cf_bwd_fail_oom(bwd);
  memset(bwd->values + bwd->dense_len, 0, (need - bwd->dense_len) * sizeof(int8_t));
  for (size_t i = bwd->dense_len; i < need; i++) bwd->reason[i] = -1;
  memset(bwd->position + bwd->dense_len, 0, (need - bwd->dense_len) * sizeof(size_t));
  memset(bwd->watches + bwd->watches_len, 0,
         (2 * need - bwd->watches_len) * sizeof(CfBWatchVec));
  bwd->dense_len = need;
  bwd->watches_len = 2 * need;
  if (bwd->stamp_len != 0 && bwd->stamp_len < need) {
    if (!cfcert_grow((void**)&bwd->stamp, &bwd->stamp_cap, need, sizeof(uint32_t)))
      return cf_bwd_fail_oom(bwd);
    memset(bwd->stamp + bwd->stamp_len, 0, (need - bwd->stamp_len) * sizeof(uint32_t));
    bwd->stamp_len = need;
  }
  if (bwd->root_done_len != 0 && bwd->root_done_len < need) {
    if (!cfcert_grow((void**)&bwd->root_done, &bwd->root_done_cap, need, sizeof(uint8_t)))
      return cf_bwd_fail_oom(bwd);
    memset(bwd->root_done + bwd->root_done_len, 0,
           (need - bwd->root_done_len) * sizeof(uint8_t));
    bwd->root_done_len = need;
  }
  return true;
}

static int cf_bwd_value(const CfBwd* bwd, int32_t literal) {
  int32_t var = cf_var_of(literal);
  int raw = 0;
  if ((size_t)var < (size_t)CF_DRUP_DENSE_LIMIT) {
    if ((size_t)var < bwd->dense_len) raw = bwd->values[var];
  } else {
    const CfDrupSparseCell* cell = cf_drup_sparse_find(&bwd->sparse_map, var);
    if (cell != NULL) raw = cell->raw;
  }
  return literal > 0 ? raw : -raw;
}

static bool cf_bwd_set_value(CfBwd* bwd, int32_t variable, int8_t raw) {
  if ((size_t)variable < (size_t)CF_DRUP_DENSE_LIMIT) {
    if ((size_t)variable >= bwd->dense_len && !cf_bwd_grow(bwd, variable)) return false;
    bwd->values[variable] = raw;
    return true;
  }
  CfDrupSparseCell* cell = cf_drup_sparse_new(&bwd->sparse_map, variable);
  if (cell == NULL) return cf_bwd_fail_oom(bwd);
  cell->raw = raw;
  return true;
}

static void cf_bwd_clear_value(CfBwd* bwd, int32_t variable) {
  if ((size_t)variable < (size_t)CF_DRUP_DENSE_LIMIT) {
    if ((size_t)variable < bwd->dense_len) bwd->values[variable] = 0;
    return;
  }
  CfDrupSparseCell* cell = cf_drup_sparse_find(&bwd->sparse_map, variable);
  if (cell != NULL) cell->raw = 0;
}

static int64_t cf_bwd_reason_of(const CfBwd* bwd, int32_t variable) {
  if ((size_t)variable < (size_t)CF_DRUP_DENSE_LIMIT) {
    return (size_t)variable < bwd->dense_len ? bwd->reason[variable] : -1;
  }
  const CfDrupSparseCell* cell = cf_drup_sparse_find(&bwd->sparse_map, variable);
  return cell != NULL ? cell->reason : -1;
}

static bool cf_bwd_set_reason(CfBwd* bwd, int32_t variable, int64_t reason) {
  if ((size_t)variable < (size_t)CF_DRUP_DENSE_LIMIT) {
    if ((size_t)variable >= bwd->dense_len && !cf_bwd_grow(bwd, variable)) return false;
    bwd->reason[variable] = reason;
    return true;
  }
  CfDrupSparseCell* cell = cf_drup_sparse_new(&bwd->sparse_map, variable);
  if (cell == NULL) return cf_bwd_fail_oom(bwd);
  cell->reason = reason;
  return true;
}

static size_t cf_bwd_position_of(const CfBwd* bwd, int32_t variable) {
  if ((size_t)variable < (size_t)CF_DRUP_DENSE_LIMIT) {
    return (size_t)variable < bwd->dense_len ? bwd->position[variable] : 0;
  }
  const CfDrupSparseCell* cell = cf_drup_sparse_find(&bwd->sparse_map, variable);
  return cell != NULL ? cell->position : 0;
}

static bool cf_bwd_set_position(CfBwd* bwd, int32_t variable, size_t pos) {
  if ((size_t)variable < (size_t)CF_DRUP_DENSE_LIMIT) {
    if ((size_t)variable >= bwd->dense_len && !cf_bwd_grow(bwd, variable)) return false;
    bwd->position[variable] = pos;
    return true;
  }
  CfDrupSparseCell* cell = cf_drup_sparse_new(&bwd->sparse_map, variable);
  if (cell == NULL) return cf_bwd_fail_oom(bwd);
  cell->position = pos;
  return true;
}

static uint32_t cf_bwd_stamp_of(const CfBwd* bwd, int32_t variable) {
  if ((size_t)variable < (size_t)CF_DRUP_DENSE_LIMIT) {
    return (size_t)variable < bwd->stamp_len ? bwd->stamp[variable] : 0;
  }
  const CfDrupSparseCell* cell = cf_drup_sparse_find(&bwd->sparse_map, variable);
  return cell != NULL ? cell->stamp : 0;
}

static bool cf_bwd_set_stamp(CfBwd* bwd, int32_t variable, uint32_t stamp) {
  if ((size_t)variable < (size_t)CF_DRUP_DENSE_LIMIT) {
    if ((size_t)variable < bwd->stamp_len) bwd->stamp[variable] = stamp;
    return true;
  }
  CfDrupSparseCell* cell = cf_drup_sparse_new(&bwd->sparse_map, variable);
  if (cell == NULL) return cf_bwd_fail_oom(bwd);
  cell->stamp = stamp;
  return true;
}

static bool cf_bwd_root_done_of(const CfBwd* bwd, int32_t variable) {
  if ((size_t)variable < (size_t)CF_DRUP_DENSE_LIMIT) {
    return (size_t)variable < bwd->root_done_len && bwd->root_done[variable] != 0;
  }
  const CfDrupSparseCell* cell = cf_drup_sparse_find(&bwd->sparse_map, variable);
  return cell != NULL && cell->done;
}

static bool cf_bwd_set_root_done(CfBwd* bwd, int32_t variable, bool done) {
  if ((size_t)variable < (size_t)CF_DRUP_DENSE_LIMIT) {
    if ((size_t)variable < bwd->root_done_len)
      bwd->root_done[variable] = done ? 1 : 0;
    return true;
  }
  CfDrupSparseCell* cell = done ? cf_drup_sparse_new(&bwd->sparse_map, variable)
                                : cf_drup_sparse_find(&bwd->sparse_map, variable);
  if (cell == NULL) return !done || cf_bwd_fail_oom(bwd);
  cell->done = done;
  return true;
}

static CfBWatchVec* cf_bwd_watch_ptr(CfBwd* bwd, int32_t literal) {
  if ((size_t)cf_var_of(literal) >= (size_t)CF_DRUP_DENSE_LIMIT) {
    size_t key = cf_lit_index(literal);
    CfDrupSparseCell* cell =
        cf_drup_sparse_new(&bwd->sparse_map, cf_var_of(literal));
    if (cell == NULL) {
      cf_bwd_fail_oom(bwd);
      return NULL;
    }
    size_t* at = &cell->watch[key & 1];
    if (*at != 0) return &bwd->sparse_watches[*at - 1].vec;
    if (!cfcert_grow((void**)&bwd->sparse_watches, &bwd->sparse_watches_cap,
                     bwd->sparse_watches_len + 1, sizeof(CfSparseWatchList))) {
      cf_bwd_fail_oom(bwd);
      return NULL;
    }
    CfSparseWatchList* slot = &bwd->sparse_watches[bwd->sparse_watches_len];
    memset(slot, 0, sizeof(*slot));
    slot->key = key;
    *at = ++bwd->sparse_watches_len;
    return &slot->vec;
  }
  if (cf_lit_index(literal) >= bwd->watches_len && !cf_bwd_grow(bwd, literal))
    return NULL;
  return &bwd->watches[cf_lit_index(literal)];
}

static bool cf_bwd_watch_push(CfBwd* bwd, int32_t literal, CfBWatch watch) {
  CfBWatchVec* list = cf_bwd_watch_ptr(bwd, literal);
  if (list == NULL) return false;
  if (!cf_bwatch_push(list, watch)) return cf_bwd_fail_oom(bwd);
  return true;
}

static bool cf_bwd_assign(CfBwd* bwd, int32_t literal, int64_t reason) {
  int32_t var = cf_var_of(literal);
  if (!cf_bwd_set_value(bwd, var, literal > 0 ? (int8_t)1 : (int8_t)-1) ||
      !cf_bwd_set_reason(bwd, var, reason) ||
      !cf_bwd_set_position(bwd, var, bwd->trail.len))
    return false;
  if (!cf_intvec_push(&bwd->trail, literal)) return cf_bwd_fail_oom(bwd);
  return true;
}

static int64_t cf_bwd_new_item(CfBwd* bwd, const int32_t* normalized, size_t len,
                               size_t lemma) {
  for (size_t i = 0; i < len; i++) {
    if (!cf_bwd_grow(bwd, normalized[i])) return -1;
  }
  if (!cfcert_grow((void**)&bwd->item_begin, &bwd->item_begin_cap, bwd->item_count + 1,
                   sizeof(size_t)) ||
      !cfcert_grow((void**)&bwd->item_end, &bwd->item_end_cap, bwd->item_count + 1,
                   sizeof(size_t)) ||
      !cfcert_grow((void**)&bwd->item_lemma, &bwd->item_lemma_cap, bwd->item_count + 1,
                   sizeof(size_t)) ||
      !cfcert_grow((void**)&bwd->item_work, &bwd->item_work_cap, bwd->item_count + 1,
                   sizeof(uint64_t)) ||
      !cfcert_grow((void**)&bwd->item_lits, &bwd->item_lits_cap,
                   bwd->item_lits_len + len, sizeof(int32_t))) {
    cf_bwd_fail_oom(bwd);
    return -1;
  }
  size_t item = bwd->item_count;
  bwd->item_begin[item] = bwd->item_lits_len;
  if (len != 0) memcpy(bwd->item_lits + bwd->item_lits_len, normalized,
                       len * sizeof(int32_t));
  bwd->item_lits_len += len;
  bwd->item_end[item] = bwd->item_lits_len;
  bwd->item_lemma[item] = lemma;
  bwd->item_work[item] = 0;
  bwd->item_count++;
  return (int64_t)item;
}

static bool cf_bwd_propagate_literal(CfBwd* bwd, int32_t assigned, bool core_only,
                                     size_t* conflict_item_out);
static bool cf_bwd_mark_root(CfBwd* bwd, int32_t root_variable);

static bool cf_bwd_propagate(CfBwd* bwd, size_t* conflict_item_out) {
  while (bwd->head < bwd->trail.len) {
    int32_t assigned = bwd->trail.data[bwd->head++];
    if (!cf_bwd_propagate_literal(bwd, assigned, false, conflict_item_out)) return false;
  }
  return true;
}

static bool cf_bwd_propagate_core_first(CfBwd* bwd, size_t* conflict_item_out) {
  size_t full_head = bwd->head;
  for (;;) {
    while (bwd->head < bwd->trail.len) {
      int32_t assigned = bwd->trail.data[bwd->head++];
      if (!cf_bwd_propagate_literal(bwd, assigned, true, conflict_item_out)) return false;
    }
    bool assigned_any = false;
    while (full_head < bwd->trail.len) {
      size_t before = bwd->trail.len;
      int32_t assigned = bwd->trail.data[full_head++];
      if (!cf_bwd_propagate_literal(bwd, assigned, false, conflict_item_out)) return false;
      if (bwd->trail.len > before) {
        assigned_any = true;
        break;
      }
    }
    if (!assigned_any) return true;
  }
}

/* Same watch-pointer lifetime rule as cf_rup_propagate: reuse `list`
 * across non-growing compaction (inactive/epoch-stale drops, core-only
 * keeps, satisfied keeps, value reads); reacquire unconditionally after
 * cf_bwd_watch_push or cf_bwd_assign, which may grow the dense or sparse
 * watch tables (cf_bwd_grow / sparse append in cf_bwd_watch_ptr). The
 * conflict tail is moved with one memmove. Slot/epoch semantics and the
 * core-first keep order are unchanged. */
static bool cf_bwd_propagate_literal(CfBwd* bwd, int32_t assigned, bool core_only,
                                     size_t* conflict_item_out) {
  int32_t falsified = -assigned;
  CfBWatchVec* list = cf_bwd_watch_ptr(bwd, falsified);
  if (list == NULL) return false;
  size_t keep = 0;
  size_t i = 0;
  while (i < list->len) {
    bwd->visits++;
    CfBWatch watch = list->data[i];
    size_t slot = (size_t)watch.slot;
    if (!bwd->slot_active[slot] || watch.epoch != bwd->slot_epoch[slot]) {
      i++;
      continue;
    }
    if (core_only && !bwd->marked[bwd->slot_item[slot]]) {
      list->data[keep++] = watch;
      i++;
      continue;
    }
    int32_t* clause = bwd->slot_lits + bwd->slot_begin[slot];
    int32_t size = bwd->slot_size[slot];
    if (clause[0] == falsified) {
      int32_t tmp = clause[0];
      clause[0] = clause[1];
      clause[1] = tmp;
    }
    if (cf_bwd_value(bwd, clause[0]) > 0) {
      list->data[keep++] = watch;
      i++;
      continue;
    }
    bool moved = false;
    int32_t moved_to = 0;
    for (int32_t k = 2; k < size; k++) {
      if (cf_bwd_value(bwd, clause[k]) >= 0) {
        int32_t tmp = clause[1];
        clause[1] = clause[k];
        clause[k] = tmp;
        moved = true;
        moved_to = clause[1];
        break;
      }
    }
    if (moved) {
      if (!cf_bwd_watch_push(bwd, moved_to, watch)) return false;
      list = cf_bwd_watch_ptr(bwd, falsified);
      if (list == NULL) return false;
      i++;
      continue;
    }
    list->data[keep++] = watch;
    if (cf_bwd_value(bwd, clause[0]) < 0) {
      size_t tail = list->len - (i + 1);
      if (tail != 0) {
        memmove(&list->data[keep], &list->data[i + 1], tail * sizeof(CfBWatch));
      }
      list->len = keep + tail;
      *conflict_item_out = bwd->slot_item[slot];
      return false;
    }
    if (!cf_bwd_assign(bwd, clause[0], (int64_t)bwd->slot_item[slot])) return false;
    list = cf_bwd_watch_ptr(bwd, falsified);
    if (list == NULL) return false;
    i++;
  }
  list->len = keep;
  return true;
}

static int64_t cf_bwd_forward_add(CfBwd* bwd, size_t item) {
  if (bwd->conflict) return -1;
  size_t begin = bwd->item_begin[item];
  size_t end = bwd->item_end[item];
  bwd->open.len = 0;
  for (size_t at = begin; at < end; at++) {
    bwd->visits++;
    int32_t lit = bwd->item_lits[at];
    if (!cf_bwd_grow(bwd, lit)) return -1;
    if (cf_clause_contains_sorted(bwd->item_lits + begin, end - begin, -lit)) return -1;
    int v = cf_bwd_value(bwd, lit);
    if (v > 0) return -1;
    if (v == 0 && !cf_intvec_push(&bwd->open, lit)) {
      cf_bwd_fail_oom(bwd);
      return -1;
    }
  }
  if (bwd->open.len == 0) {
    bwd->conflict = true;
    bwd->conflict_item = item;
    return -1;
  }
  if (bwd->open.len == 1) {
    int32_t unit = bwd->open.data[0];
    if (!cf_bwd_assign(bwd, unit, (int64_t)item)) return -1;
    size_t conflict_item = 0;
    if (!cf_bwd_propagate(bwd, &conflict_item)) {
      if (bwd->error_kind != 0) return -1;
      bwd->conflict = true;
      bwd->conflict_item = conflict_item;
    }
    return -1;
  }
  size_t slot = bwd->slot_count;
  if (!cfcert_grow((void**)&bwd->slot_lits, &bwd->slot_lits_cap,
                   bwd->slot_lits_len + bwd->open.len, sizeof(int32_t)) ||
      !cfcert_grow((void**)&bwd->slot_begin, &bwd->slot_begin_cap, slot + 1,
                   sizeof(size_t)) ||
      !cfcert_grow((void**)&bwd->slot_size, &bwd->slot_size_cap, slot + 1,
                   sizeof(int32_t)) ||
      !cfcert_grow((void**)&bwd->slot_item, &bwd->slot_item_cap, slot + 1,
                   sizeof(size_t)) ||
      !cfcert_grow((void**)&bwd->slot_active, &bwd->slot_active_cap, slot + 1,
                   sizeof(uint8_t)) ||
      !cfcert_grow((void**)&bwd->slot_epoch, &bwd->slot_epoch_cap, slot + 1,
                   sizeof(uint32_t))) {
    cf_bwd_fail_oom(bwd);
    return -1;
  }
  bwd->slot_begin[slot] = bwd->slot_lits_len;
  memcpy(bwd->slot_lits + bwd->slot_lits_len, bwd->open.data,
         bwd->open.len * sizeof(int32_t));
  bwd->slot_lits_len += bwd->open.len;
  bwd->slot_size[slot] = (int32_t)bwd->open.len;
  bwd->slot_item[slot] = item;
  bwd->slot_active[slot] = 1;
  bwd->slot_epoch[slot] = 0;
  bwd->slot_count++;
  CfBWatch watch;
  watch.slot = (int32_t)slot;
  watch.epoch = 0;
  if (!cf_bwd_watch_push(bwd, bwd->open.data[0], watch) ||
      !cf_bwd_watch_push(bwd, bwd->open.data[1], watch))
    return -1;
  if (!cf_clause_map_push(&bwd->by_clause, bwd->item_lits + begin, end - begin,
                          (int32_t)slot)) {
    cf_bwd_fail_oom(bwd);
    return -1;
  }
  return (int64_t)slot;
}

static bool cf_bwd_reactivate(CfBwd* bwd, int64_t slot_value) {
  if (slot_value < 0) return true;
  size_t slot = (size_t)slot_value;
  bwd->slot_active[slot] = 1;
  uint32_t epoch = ++bwd->slot_epoch[slot];
  const int32_t* clause = bwd->slot_lits + bwd->slot_begin[slot];
  CfBWatch watch;
  watch.slot = (int32_t)slot;
  watch.epoch = epoch;
  return cf_bwd_watch_push(bwd, clause[0], watch) &&
         cf_bwd_watch_push(bwd, clause[1], watch);
}

static bool cf_bwd_push_item(CfBwd* bwd, size_t item) {
  for (size_t at = bwd->item_begin[item]; at < bwd->item_end[item]; at++) {
    if (!cf_intvec_push(&bwd->stack, cf_var_of(bwd->item_lits[at])))
      return cf_bwd_fail_oom(bwd);
  }
  return true;
}

static bool cf_bwd_mark_root(CfBwd* bwd, int32_t root_variable) {
  if (cf_bwd_root_done_of(bwd, root_variable)) return true;
  bwd->root_stack.len = 0;
  if (!cf_intvec_push(&bwd->root_stack, root_variable)) return cf_bwd_fail_oom(bwd);
  while (bwd->root_stack.len != 0) {
    int32_t v = bwd->root_stack.data[--bwd->root_stack.len];
    if (cf_bwd_root_done_of(bwd, v)) continue;
    if (!cf_bwd_set_root_done(bwd, v, true)) return false;
    int64_t reason = cf_bwd_reason_of(bwd, v);
    if (reason < 0 || (uint64_t)reason >= (uint64_t)bwd->marked_len) {
      bwd->error_kind = 2;
      return false;
    }
    bwd->marked[(size_t)reason] = 1;
    for (size_t at = bwd->item_begin[(size_t)reason];
         at < bwd->item_end[(size_t)reason]; at++) {
      int32_t u = cf_var_of(bwd->item_lits[at]);
      if (!cf_bwd_root_done_of(bwd, u) && !cf_intvec_push(&bwd->root_stack, u))
        return cf_bwd_fail_oom(bwd);
    }
  }
  return true;
}

static bool cf_bwd_analyze(CfBwd* bwd, size_t conflict_item, size_t mark) {
  if (++bwd->current_stamp == 0) {
    if (bwd->stamp_len != 0)
      memset(bwd->stamp, 0, bwd->stamp_len * sizeof(uint32_t));
    cf_drup_sparse_reset_stamps(&bwd->sparse_map);
    bwd->current_stamp = 1;
  }
  bwd->marked[conflict_item] = 1;
  bwd->stack.len = 0;
  if (!cf_bwd_push_item(bwd, conflict_item)) return false;
  while (bwd->stack.len != 0) {
    int32_t v = bwd->stack.data[--bwd->stack.len];
    if (cf_bwd_position_of(bwd, v) < mark) {
      if (!cf_bwd_mark_root(bwd, v)) return false;
      continue;
    }
    if (cf_bwd_stamp_of(bwd, v) == bwd->current_stamp) continue;
    if (!cf_bwd_set_stamp(bwd, v, bwd->current_stamp)) return false;
    int64_t reason = cf_bwd_reason_of(bwd, v);
    if (reason < 0) continue;
    bwd->marked[(size_t)reason] = 1;
    if (!cf_bwd_push_item(bwd, (size_t)reason)) return false;
  }
  return true;
}

static void cf_bwd_truncate(CfBwd* bwd, size_t size) {
  while (bwd->trail.len > size) {
    int32_t v = cf_var_of(bwd->trail.data[bwd->trail.len - 1]);
    cf_bwd_clear_value(bwd, v);
    (void)cf_bwd_set_reason(bwd, v, -1);
    if (bwd->root_done_len != 0 || (size_t)v >= (size_t)CF_DRUP_DENSE_LIMIT)
      (void)cf_bwd_set_root_done(bwd, v, false);
    bwd->trail.len--;
  }
  if (bwd->head > size) bwd->head = size;
}

static bool cf_bwd_check(CfBwd* bwd, size_t item) {
  size_t begin = bwd->item_begin[item];
  size_t end = bwd->item_end[item];
  for (size_t at = begin; at < end; at++) {
    int32_t lit = bwd->item_lits[at];
    if (cf_bwd_value(bwd, lit) > 0) {
      (void)cf_bwd_mark_root(bwd, cf_var_of(lit));
      return bwd->error_kind == 0;
    }
  }
  size_t mark = bwd->trail.len;
  bool conflict = false;
  for (size_t at = begin; at < end; at++) {
    int32_t lit = bwd->item_lits[at];
    int v = cf_bwd_value(bwd, lit);
    if (v > 0) {
      conflict = true;
      break;
    }
    if (v == 0 && !cf_bwd_assign(bwd, -lit, -1)) return false;
  }
  if (!conflict) {
    size_t conflict_item = 0;
    bool propagated = cf_bwd_propagate_core_first(bwd, &conflict_item);
    if (bwd->error_kind != 0) return false;
    conflict = !propagated;
    if (conflict && !cf_bwd_analyze(bwd, conflict_item, mark)) return false;
  }
  cf_bwd_truncate(bwd, mark);
  return conflict;
}

static void cf_bwd_compute_phi_totals(CfBwd* bwd) {
  CfDrupResult* result = &bwd->result;
  double nan_value = cfcert_phi_ratio(0, 0);
  result->phi_lemmas_total = 0;
  result->lemmas_kept = 0;
  result->sum_lits_total = result->sum_lits_kept = 0;
  result->sum_bytes_total = result->sum_bytes_kept = 0;
  result->sum_work_total = result->sum_work_kept = 0;
  result->phi_undefined = 0;
  result->backward_check_work = 0;
  result->phi_P = result->phi_S = result->phi_c = nan_value;
  for (size_t item = 0; item < bwd->item_count; item++) {
    if (bwd->item_lemma[item] == 0) continue;
    result->phi_lemmas_total++;
    result->sum_lits_total +=
        (uint64_t)(bwd->item_end[item] - bwd->item_begin[item]);
    result->sum_bytes_total += cfcert_canonical_clause_bytes(
        bwd->item_lits + bwd->item_begin[item],
        bwd->item_end[item] - bwd->item_begin[item]);
    result->sum_work_total += bwd->item_work[item];
    if (bwd->item_work[item] == 0) result->phi_undefined++;
  }
}

static void cf_bwd_compute_phi_kept(CfBwd* bwd) {
  CfDrupResult* result = &bwd->result;
  result->lemmas_kept = 0;
  result->sum_lits_kept = result->sum_bytes_kept = result->sum_work_kept = 0;
  for (size_t item = 0; item < bwd->item_count; item++) {
    if (bwd->item_lemma[item] == 0 || item >= bwd->marked_len || !bwd->marked[item])
      continue;
    result->lemmas_kept++;
    result->sum_lits_kept += (uint64_t)(bwd->item_end[item] - bwd->item_begin[item]);
    result->sum_bytes_kept += cfcert_canonical_clause_bytes(
        bwd->item_lits + bwd->item_begin[item],
        bwd->item_end[item] - bwd->item_begin[item]);
    result->sum_work_kept += bwd->item_work[item];
  }
  result->phi_P = cfcert_phi_ratio((uint64_t)result->lemmas_kept,
                                   (uint64_t)result->phi_lemmas_total);
  result->phi_S = cfcert_phi_ratio(result->sum_bytes_kept, result->sum_bytes_total);
  result->phi_c = cfcert_phi_ratio(result->sum_work_kept, result->sum_work_total);
}

static const char* cf_bwd_error_message(const CfBwd* bwd) {
  return bwd->error_kind == 2 ? "backward DRUP root marking found an invalid reason"
                              : "out of memory";
}

static CfDrupResult cf_bwd_finish(CfBwd* bwd) {
  CfDrupResult* result = &bwd->result;
  cf_bwd_compute_phi_totals(bwd);
  if (!result->ok) return *result;
  if (!result->refuted) {
    result->ok = false;
    snprintf(result->message, sizeof(result->message), "%s",
             "proof does not derive the empty clause");
    return *result;
  }
  bwd->marked_len = bwd->item_count;
  bwd->marked = (uint8_t*)calloc(bwd->marked_len != 0 ? bwd->marked_len : 1, 1);
  uint8_t* root_done_new = NULL;
  uint32_t* stamp_new = NULL;
  if (bwd->marked == NULL) {
    bwd->marked_len = 0;
    cf_bwd_fail_oom(bwd);
  } else if (bwd->dense_len != 0) {
    root_done_new = (uint8_t*)calloc(bwd->dense_len, 1);
    stamp_new = (uint32_t*)calloc(bwd->dense_len, sizeof(uint32_t));
    if (root_done_new != NULL && stamp_new != NULL) {
      free(bwd->root_done);
      free(bwd->stamp);
      bwd->root_done = root_done_new;
      bwd->root_done_len = bwd->dense_len;
      bwd->root_done_cap = bwd->dense_len;
      bwd->stamp = stamp_new;
      bwd->stamp_len = bwd->dense_len;
      bwd->stamp_cap = bwd->dense_len;
    } else {
      free(root_done_new);
      free(stamp_new);
      cf_bwd_fail_oom(bwd);
    }
  }
  cf_drup_sparse_reset_stamp_done(&bwd->sparse_map);
  if (bwd->error_kind != 0) {
    result->ok = false;
    snprintf(result->message, sizeof(result->message), "%s",
             cf_bwd_error_message(bwd));
    cf_bwd_compute_phi_kept(bwd);
    return *result;
  }
  if (!cf_bwd_analyze(bwd, bwd->conflict_item, bwd->trail.len)) {
    result->ok = false;
    snprintf(result->message, sizeof(result->message), "%s",
             cf_bwd_error_message(bwd));
    cf_bwd_compute_phi_kept(bwd);
    return *result;
  }
  for (int64_t k = bwd->conflict_step; k >= 0; k--) {
    CfBStep step = bwd->steps[(size_t)k];
    if (step.item < 0) {
      if (!cf_bwd_reactivate(bwd, step.slot)) {
        result->ok = false;
        snprintf(result->message, sizeof(result->message), "%s",
                 cf_bwd_error_message(bwd));
        cf_bwd_compute_phi_kept(bwd);
        return *result;
      }
      continue;
    }
    if (step.slot >= 0) bwd->slot_active[(size_t)step.slot] = 0;
    cf_bwd_truncate(bwd, k > 0 ? bwd->steps[(size_t)(k - 1)].trail_after
                               : bwd->input_trail);
    size_t item = (size_t)step.item;
    if (!bwd->marked[item]) continue;
    result->checked_lemmas++;
    uint64_t visits_before = bwd->visits;
    bool checked_ok = cf_bwd_check(bwd, item);
    if (bwd->error_kind != 0) {
      result->ok = false;
      snprintf(result->message, sizeof(result->message), "%s",
               cf_bwd_error_message(bwd));
      cf_bwd_compute_phi_kept(bwd);
      return *result;
    }
    result->backward_check_work += bwd->visits - visits_before;
    if (!checked_ok) {
      result->ok = false;
      result->failed_lemma = bwd->item_lemma[item];
      snprintf(result->message, sizeof(result->message), "%s", "lemma is not RUP");
      cf_bwd_compute_phi_kept(bwd);
      return *result;
    }
  }
  cf_bwd_compute_phi_kept(bwd);
  return *result;
}

static void cf_bwd_add_input(CfBwd* bwd, const int32_t* src, size_t len) {
  if (!bwd->result.ok) return;
  bool invalid = len != 0 && src == NULL;
  for (size_t i = 0; i < len && !invalid; i++) {
    if (!cfcert_valid_literal(src[i])) invalid = true;
  }
  if (invalid) {
    bwd->result.ok = false;
    snprintf(bwd->result.message, sizeof(bwd->result.message), "%s",
             "invalid CNF literal");
    return;
  }
  CfIntVec clause;
  if (!cf_copy_sorted_clause(src, len, &clause)) {
    cf_bwd_fail_oom(bwd);
    return;
  }
  int64_t item = cf_bwd_new_item(bwd, clause.data, clause.len, 0);
  cf_intvec_free(&clause);
  if (item >= 0) (void)cf_bwd_forward_add(bwd, (size_t)item);
}

static bool cf_bwd_push_step(CfBwd* bwd, int64_t item, int64_t slot) {
  if (!cfcert_grow((void**)&bwd->steps, &bwd->steps_cap, bwd->steps_len + 1,
                   sizeof(CfBStep)))
    return cf_bwd_fail_oom(bwd);
  bwd->steps[bwd->steps_len].item = item;
  bwd->steps[bwd->steps_len].slot = slot;
  bwd->steps[bwd->steps_len].trail_after = bwd->trail.len;
  bwd->steps_len++;
  return true;
}

static void cf_bwd_step(CfBwd* bwd, const int32_t* src, size_t len, bool deletion) {
  CfDrupResult* result = &bwd->result;
  if (!result->ok) return;
  bool invalid = len != 0 && src == NULL;
  for (size_t i = 0; i < len && !invalid; i++) {
    if (!cfcert_valid_literal(src[i])) invalid = true;
  }
  if (invalid) {
    result->ok = false;
    result->failed_lemma = result->lemmas + 1;
    snprintf(result->message, sizeof(result->message), "%s", "invalid proof literal");
    return;
  }
  CfIntVec clause;
  if (!cf_copy_sorted_clause(src, len, &clause)) {
    cf_bwd_fail_oom(bwd);
    return;
  }
  if (deletion) {
    int32_t slot = cf_clause_map_pop(&bwd->by_clause, clause.data, clause.len);
    cf_intvec_free(&clause);
    if (slot < 0) return;
    result->deletions++;
    if (bwd->conflict) return;
    bwd->slot_active[(size_t)slot] = 0;
    (void)cf_bwd_push_step(bwd, -1, slot);
    return;
  }
  result->lemmas++;
  if (clause.len == 0) {
    cf_intvec_free(&clause);
    if (!bwd->conflict) {
      result->ok = false;
      result->failed_lemma = result->lemmas;
      snprintf(result->message, sizeof(result->message), "%s",
               "empty clause is not RUP");
      return;
    }
    result->refuted = true;
    return;
  }
  if (bwd->conflict) {
    cf_intvec_free(&clause);
    return;
  }
  int64_t item = cf_bwd_new_item(bwd, clause.data, clause.len, result->lemmas);
  cf_intvec_free(&clause);
  if (item < 0) return;
  uint64_t visits_before = bwd->visits;
  int64_t slot = cf_bwd_forward_add(bwd, (size_t)item);
  bwd->item_work[(size_t)item] = bwd->visits - visits_before;
  if (!cf_bwd_push_step(bwd, item, slot)) return;
  if (bwd->conflict) bwd->conflict_step = (int64_t)bwd->steps_len - 1;
}

static CfVisitStatus cf_bwd_visit(void* ctx, const int32_t* clause, size_t len,
                                  bool deletion) {
  CfBwd* bwd = (CfBwd*)ctx;
  cf_bwd_step(bwd, clause, len, deletion);
  return bwd->error_kind != 0 ? CF_VISIT_STOP : CF_VISIT_CONTINUE;
}

CfDrupResult cf_check_drup_backward(const CfCnf* cnf, FILE* proof) {
  CfBwd bwd;
  cf_bwd_init(&bwd);
  size_t nclauses = cnf != NULL ? cnf->nclauses : 0;
  for (size_t i = 0; i < nclauses && bwd.error_kind == 0; i++) {
    size_t len = 0;
    const int32_t* clause = cf_cnf_clause(cnf, i, &len);
    cf_bwd_add_input(&bwd, clause, len);
  }
  bwd.input_trail = bwd.trail.len;
  CfDrupResult out;
  if (bwd.error_kind != 0) {
    bwd.result.ok = false;
    snprintf(bwd.result.message, sizeof(bwd.result.message), "%s", "out of memory");
    cf_bwd_compute_phi_totals(&bwd);
    out = bwd.result;
    cf_bwd_free(&bwd);
    return out;
  }
  const char* error = NULL;
  if (proof == NULL) {
    error = "cannot read clause stream";
  } else {
    bool stopped = false;
    error = cf_drup_parse_stream(proof, cf_bwd_visit, &bwd, &stopped);
  }
  if (error != NULL) {
    bwd.result.ok = false;
    snprintf(bwd.result.message, sizeof(bwd.result.message), "%s", error);
    cf_bwd_compute_phi_totals(&bwd);
    out = bwd.result;
    cf_bwd_free(&bwd);
    return out;
  }
  if (bwd.error_kind != 0) {
    bwd.result.ok = false;
    snprintf(bwd.result.message, sizeof(bwd.result.message), "%s", "out of memory");
    cf_bwd_compute_phi_totals(&bwd);
    out = bwd.result;
    cf_bwd_free(&bwd);
    return out;
  }
  out = cf_bwd_finish(&bwd);
  cf_bwd_free(&bwd);
  return out;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
