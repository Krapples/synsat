/* cf_lrup.c - LRUP text/binary checker; a line-by-line port of the
 * Replay engine and entry points in certificates/lrup_check.cpp.
 * Message strings, counting order (lemmas incremented before hint
 * checks, phi committed only for accepted additions, lambda set only
 * by finish()), dense/sparse clause storage, DEFINE/GAUSS validation
 * and aggregate cap charges all mirror the C++ so JSON fields and exit
 * codes match on the golden corpus. */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include "cf_lrup.h"

#include "cf_util.h"

#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* DEFINE+GAUSS caps (lrup_check.cpp Replay + text parser). */
#define CF_MAX_DEFINES 1000000ULL
#define CF_MAX_GAUSS_EQUATIONS 100000ULL
#define CF_MAX_GAUSS_SUPERS_PER_EQUATION 64ULL
#define CF_MAX_GAUSS_PRIMS 12ULL
#define CF_MAX_GAUSS_RELEVANT 4096ULL
#define CF_MAX_GAUSS_EQUATIONS_TEXT 100000ULL
#define CF_MAX_GAUSS_SUPERS_TEXT 64ULL
#define CF_DENSE_VAR_LIMIT (1 << 20)

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

void cf_cancel_flag_init(CfCancelFlag* flag) {
#if defined(_WIN32)
  flag->flag = 0;
#else
  atomic_store_explicit(flag, false, memory_order_relaxed);
#endif
}

void cf_cancel_set(CfCancelFlag* flag) {
#if defined(_WIN32)
  InterlockedExchange(&flag->flag, 1);
#else
  atomic_store_explicit(flag, true, memory_order_relaxed);
#endif
}

bool cf_cancel_is_set(const CfCancelFlag* flag) {
#if defined(_WIN32)
  return InterlockedCompareExchange((volatile LONG*)&flag->flag, 0, 0) != 0;
#else
  return atomic_load_explicit(flag, memory_order_relaxed);
#endif
}

uint64_t cf_now_ms(void) { return cfcert_now_ms(); }

uint64_t cf_deadline_from_now_ms(uint64_t delay_ms) {
  return cfcert_now_ms() + delay_ms;
}

int cf_deadline_poll(const CfDeadline* deadline) {
  if (deadline == NULL) return 0;
  if (deadline->deadline_ms != 0 && cfcert_now_ms() >= deadline->deadline_ms) return 1;
  if (deadline->cancel != NULL && cf_cancel_is_set(deadline->cancel)) return 2;
  return 0;
}

uint64_t cf_lrup_clause_id(uint64_t input_clauses, int64_t reference) {
  if (reference >= 0) return (uint64_t)reference;
  /* -(reference + 1) is exact for every reference < 0, including
   * INT64_MIN whose successor negates without overflow. */
  return input_clauses + (uint64_t)(-(reference + 1)) + 1u;
}

void cf_lrup_result_init(CfLrupResult* result) {
  memset(result, 0, sizeof(*result));
  double nan_value = cfcert_phi_ratio(0, 0);
  result->phi_P = nan_value;
  result->phi_S = nan_value;
  result->phi_c = nan_value;
  result->lambda_expansion = nan_value;
}

/* ---------------- small sorted int set ---------------- */

typedef struct {
  int32_t* data;
  size_t len;
  size_t cap;
} CfIntSet;

static size_t cf_intset_lower_bound(const CfIntSet* set, int32_t value) {
  size_t lo = 0;
  size_t hi = set->len;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (set->data[mid] < value)
      lo = mid + 1;
    else
      hi = mid;
  }
  return lo;
}

static bool cf_intset_contains(const CfIntSet* set, int32_t value) {
  size_t at = cf_intset_lower_bound(set, value);
  return at < set->len && set->data[at] == value;
}

static bool cf_intset_insert(CfIntSet* set, int32_t value) {
  size_t at = cf_intset_lower_bound(set, value);
  if (at < set->len && set->data[at] == value) return true;
  if (!cfcert_grow((void**)&set->data, &set->cap, set->len + 1, sizeof(int32_t)))
    return false;
  if (at < set->len)
    memmove(set->data + at + 1, set->data + at, (set->len - at) * sizeof(int32_t));
  set->data[at] = value;
  set->len++;
  return true;
}

static bool cf_intset_remove(CfIntSet* set, int32_t value) {
  size_t at = cf_intset_lower_bound(set, value);
  if (at >= set->len || set->data[at] != value) return false;
  if (at + 1 < set->len)
    memmove(set->data + at, set->data + at + 1, (set->len - at - 1) * sizeof(int32_t));
  set->len--;
  return true;
}

/* Variable membership for the original-CNF set and the seen set.
 * Insert-only: neither set ever loses a variable (clause deletions do
 * not shrink either set, matching the sorted-set semantics exactly).
 * Variables below CF_VAR_BITMAP_LIMIT live in a grow-on-demand bitmap
 * (one bit per variable, at most 128 KiB per set at the limit);
 * variables at or above the limit fall back to the sorted sparse set,
 * so sparse/large IDs keep working without a huge allocation. The
 * ordered GAUSS working set does not use this type. */
#define CF_VAR_BITMAP_LIMIT (1 << 20)

typedef struct {
  uint64_t* bits;     /* bit v set <=> variable v present; bits_len is capacity in words */
  size_t bits_len;
  CfIntSet sparse;    /* variables >= CF_VAR_BITMAP_LIMIT (sorted) */
} CfVarSet;

static bool cf_varset_contains(const CfVarSet* set, int32_t value) {
  if (value > 0 && value < CF_VAR_BITMAP_LIMIT) {
    size_t word = (size_t)value >> 6;
    return word < set->bits_len &&
           ((set->bits[word] >> ((unsigned)value & 63u)) & 1u) != 0;
  }
  return cf_intset_contains(&set->sparse, value);
}

static bool cf_varset_insert(CfVarSet* set, int32_t value) {
  if (value > 0 && value < CF_VAR_BITMAP_LIMIT) {
    size_t word = (size_t)value >> 6;
    if (word >= set->bits_len) {
      size_t old_len = set->bits_len;
      if (!cfcert_grow((void**)&set->bits, &set->bits_len, word + 1, sizeof(uint64_t)))
        return false;
      memset(set->bits + old_len, 0, (set->bits_len - old_len) * sizeof(uint64_t));
    }
    set->bits[word] |= (uint64_t)1 << ((unsigned)value & 63u);
    return true;
  }
  return cf_intset_insert(&set->sparse, value);
}

static bool cf_varset_clone(CfVarSet* dst, const CfVarSet* src) {
  memset(dst, 0, sizeof(*dst));
  if (src->bits_len != 0) {
    dst->bits = (uint64_t*)malloc(src->bits_len * sizeof(uint64_t));
    if (dst->bits == NULL) return false;
    memcpy(dst->bits, src->bits, src->bits_len * sizeof(uint64_t));
    dst->bits_len = src->bits_len;
  }
  if (src->sparse.len != 0) {
    dst->sparse.data = (int32_t*)malloc(src->sparse.len * sizeof(int32_t));
    if (dst->sparse.data == NULL) {
      free(dst->bits);
      memset(dst, 0, sizeof(*dst));
      return false;
    }
    memcpy(dst->sparse.data, src->sparse.data, src->sparse.len * sizeof(int32_t));
    dst->sparse.len = src->sparse.len;
    dst->sparse.cap = src->sparse.len;
  }
  return true;
}

static void cf_varset_free(CfVarSet* set) {
  free(set->bits);
  free(set->sparse.data);
  memset(set, 0, sizeof(*set));
}

static size_t cf_lower_bound_i32(const int32_t* data, size_t len, int32_t value) {
  size_t lo = 0;
  size_t hi = len;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (data[mid] < value)
      lo = mid + 1;
    else
      hi = mid;
  }
  return lo;
}

/* ---------------- owned clauses ---------------- */

typedef struct {
  int32_t* lits;
  size_t len;
} CfOwnedClause;

static bool cf_copy_clause_sorted(const int32_t* src, size_t n, CfOwnedClause* out) {
  out->lits = NULL;
  out->len = 0;
  if (n == 0) return true;
  if (src == NULL) return false;
  int32_t* copy = (int32_t*)malloc(n * sizeof(int32_t));
  if (copy == NULL) return false;
  memcpy(copy, src, n * sizeof(int32_t));
  size_t dedup_len = 0;
  cfcert_sort_dedup_i32(copy, n, &dedup_len);
  out->lits = copy;
  out->len = dedup_len;
  return true;
}

/* ---------------- replay state ---------------- */

typedef struct {
  int32_t* lits;
  size_t len;
  bool present;
} CfStoredClause;

typedef struct {
  uint64_t id;
  CfStoredClause clause;
} CfSparseEntry;

typedef struct {
  int32_t aux;
  int op;
  int32_t a;
  int32_t b;
} CfDefine;

typedef struct {
  uint64_t id;
  uint64_t lits;
  uint64_t bytes;
  uint64_t work;
  bool empty_lemma;
  size_t hint_begin;
  size_t hint_end;
} CfPhiRecord;

typedef struct {
  int32_t var;
  int32_t value;
} CfSparseAssign;

typedef struct {
  CfLrupResult result;
  CfDeadline deadline;
  uint64_t last_id;
  size_t line;
  CfStoredClause* dense;
  size_t dense_len;
  size_t dense_cap;
  CfSparseEntry* sparse;
  size_t sparse_len;
  size_t sparse_cap;
  /* assignment stamps */
  int32_t* values_dense;
  size_t values_len;
  size_t values_cap;
  int32_t stamp;
  CfSparseAssign* values_sparse;
  size_t values_sparse_len;
  size_t values_sparse_cap;
  CfVarSet cnf_vars;
  CfVarSet seen_vars;
  CfDefine* defines;
  size_t defines_len;
  size_t defines_cap;
  CfOwnedClause* missing;
  /* Required-exclusion list. Single ownership invariant: the entries
   * missing[0..missing_owned) are the only ones whose lits replay owns;
   * cf_replay_free frees exactly those, exactly once, on every path.
   * Linear path (n_required <= CF_MISSING_INDEX_THRESHOLD): missing_len
   * is the owned count and discharge swap-erases (owned == len always).
   * Indexed path: after sort+compaction missing_owned is the distinct
   * count (entries at/after it are NULLed), missing_len is the
   * *remaining* distinct count, and discharge only clears the pending
   * bit and decrements missing_len on the 1->0 transition. The finish
   * gate (missing_len != 0) therefore reads identically on both paths.
   * Discharge retains lits until cf_replay_free; init already held all
   * copies, so peak memory is unchanged. */
  size_t missing_len;
  size_t missing_cap;
  size_t missing_owned;
  uint8_t* missing_pending; /* packed pending bits, indexed path only */
  bool missing_indexed;
  CfPhiRecord* phi_records;
  size_t phi_records_len;
  size_t phi_records_cap;
  uint64_t* phi_hints;
  size_t phi_hints_len;
  size_t phi_hints_cap;
  uint64_t gauss_scanned;
  uint64_t gauss_evaluated;
} CfReplay;

static bool cf_fail(CfReplay* r, const char* message) {
  r->result.failed_line = r->line;
  snprintf(r->result.message, sizeof(r->result.message), "%s", message);
  return false;
}

static bool cf_fail_cap(CfReplay* r, const char* cap_name, const char* message) {
  r->result.cap_exceeded = true;
  snprintf(r->result.cap_name, sizeof(r->result.cap_name), "%s", cap_name);
  return cf_fail(r, message);
}

static bool cf_fail_poll(CfReplay* r, int kind) {
  r->result.aborted = true;
  if (kind == 2) {
    r->result.cancelled = true;
    return cf_fail(r, "cancelled");
  }
  return cf_fail(r, "deadline exceeded");
}

/* ---------------- assignments ---------------- */

static int cf_values_start(CfReplay* r) {
  if (r->stamp == INT32_MAX) {
    if (r->values_len != 0) memset(r->values_dense, 0, r->values_len * sizeof(int32_t));
    r->stamp = 0;
  }
  r->stamp++;
  r->values_sparse_len = 0;
  return 1;
}

static int cf_values_get(const CfReplay* r, int32_t variable) {
  if ((size_t)variable < (size_t)CF_DENSE_VAR_LIMIT) {
    if ((size_t)variable < r->values_len) {
      int32_t v = r->values_dense[variable];
      if (v == r->stamp) return 1;
      if (v == -r->stamp) return -1;
    }
    return 0;
  }
  for (size_t i = 0; i < r->values_sparse_len; i++) {
    if (r->values_sparse[i].var == variable) return (int)r->values_sparse[i].value;
  }
  return 0;
}

static bool cf_values_assign(CfReplay* r, int32_t variable, int32_t value) {
  if (variable < CF_DENSE_VAR_LIMIT) {
    if ((size_t)variable >= r->values_len) {
      size_t need = (size_t)variable + 1;
      if (!cfcert_grow((void**)&r->values_dense, &r->values_cap, need, sizeof(int32_t)))
        return false;
      memset(r->values_dense + r->values_len, 0, (need - r->values_len) * sizeof(int32_t));
      r->values_len = need;
    }
    r->values_dense[variable] = value * r->stamp;
    return true;
  }
  for (size_t i = 0; i < r->values_sparse_len; i++) {
    if (r->values_sparse[i].var == variable) return true; /* emplace: no overwrite */
  }
  if (!cfcert_grow((void**)&r->values_sparse, &r->values_sparse_cap,
                    r->values_sparse_len + 1, sizeof(CfSparseAssign)))
    return false;
  r->values_sparse[r->values_sparse_len].var = variable;
  r->values_sparse[r->values_sparse_len].value = value;
  r->values_sparse_len++;
  return true;
}

/* ---------------- clause storage ---------------- */

static bool cf_dense_push(CfReplay* r, CfStoredClause clause) {
  if (!cfcert_grow((void**)&r->dense, &r->dense_cap, r->dense_len + 1, sizeof(CfStoredClause)))
    return false;
  r->dense[r->dense_len++] = clause;
  return true;
}

static bool cf_sparse_lower_bound(const CfReplay* r, uint64_t id, size_t* at_out) {
  size_t lo = 0;
  size_t hi = r->sparse_len;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (r->sparse[mid].id < id)
      lo = mid + 1;
    else
      hi = mid;
  }
  *at_out = lo;
  return lo < r->sparse_len && r->sparse[lo].id == id;
}

static const CfStoredClause* cf_replay_lookup(const CfReplay* r, uint64_t id) {
  if (id == 0) return NULL;
  if (id <= (uint64_t)r->dense_len) {
    const CfStoredClause* slot = &r->dense[(size_t)id - 1];
    return slot->present ? slot : NULL;
  }
  size_t at = 0;
  if (!cf_sparse_lower_bound(r, id, &at)) return NULL;
  return r->sparse[at].clause.present ? &r->sparse[at].clause : NULL;
}

static bool cf_replay_erase(CfReplay* r, uint64_t id) {
  if (id != 0 && id <= (uint64_t)r->dense_len && r->dense[(size_t)id - 1].present) {
    r->dense[(size_t)id - 1].present = false;
    r->result.deletions++;
    return true;
  }
  size_t at = 0;
  if (cf_sparse_lower_bound(r, id, &at) && r->sparse[at].clause.present) {
    r->sparse[at].clause.present = false;
    r->result.deletions++;
    return true;
  }
  return cf_fail(r, "deletion refers to a missing clause");
}

/* Required-count threshold for the sorted index: at or below this the
 * linear path below is used byte-for-byte as before. */
#define CF_MISSING_INDEX_THRESHOLD 256u

/* Context-free element-only comparator (len first, then memcmp): reads
 * only the two CfOwnedClause elements, uses the same total order for
 * sort and search, never dereferences NULL for len==0, and never forms
 * a len difference in int. No TU-global sort context (correctness F4
 * lesson: this TU is also compiled in the thread-safe cfull_lib copy). */
static int cf_cmp_owned_clause(const CfOwnedClause* x, const CfOwnedClause* y) {
  if (x->len != y->len) return x->len < y->len ? -1 : 1;
  if (x->len == 0) return 0;
  return memcmp(x->lits, y->lits, x->len * sizeof(int32_t));
}

static int cf_cmp_owned_clause_qsort(const void* a, const void* b) {
  return cf_cmp_owned_clause((const CfOwnedClause*)a, (const CfOwnedClause*)b);
}

static bool cf_missing_pending_get(const CfReplay* r, size_t i) {
  return (r->missing_pending[i >> 3] >> (i & 7u)) & 1u;
}

static void cf_missing_pending_clear(CfReplay* r, size_t i) {
  r->missing_pending[i >> 3] &= (uint8_t)~(1u << (i & 7u));
}

static void cf_missing_erase_matching(CfReplay* r, const int32_t* lits, size_t len) {
  if (r->missing_indexed) {
    /* Binary search over the distinct sorted keys in
     * missing[0..missing_owned); decrement only on the 1->0 pending
     * transition, so re-adding a discharged key is a no-op. Deletion
     * steps never touch this state (no resurrection). */
    CfOwnedClause probe;
    probe.lits = (int32_t*)lits;
    probe.len = len;
    size_t lo = 0;
    size_t hi = r->missing_owned;
    while (lo < hi) {
      size_t mid = lo + (hi - lo) / 2;
      int cmp = cf_cmp_owned_clause(&probe, &r->missing[mid]);
      if (cmp == 0) {
        if (cf_missing_pending_get(r, mid)) {
          cf_missing_pending_clear(r, mid);
          r->missing_len--;
        }
        return;
      }
      if (cmp < 0)
        hi = mid;
      else
        lo = mid + 1;
    }
    return;
  }
  for (size_t i = 0; i < r->missing_len; i++) {
    if (r->missing[i].len == len &&
        (len == 0 || memcmp(r->missing[i].lits, lits, len * sizeof(int32_t)) == 0)) {
      free(r->missing[i].lits);
      r->missing[i] = r->missing[r->missing_len - 1];
      r->missing_len--;
      r->missing_owned = r->missing_len; /* linear: owned == len */
      return;
    }
  }
}

static bool cf_missing_insert(CfReplay* r, CfOwnedClause clause) /* takes ownership on success path of caller dup check done outside */
{
  if (!cfcert_grow((void**)&r->missing, &r->missing_cap, r->missing_len + 1,
                   sizeof(CfOwnedClause)))
    return false;
  r->missing[r->missing_len++] = clause;
  r->missing_owned++;
  return true;
}

static bool cf_store_clause(CfReplay* r, uint64_t id, CfOwnedClause* owned) {
  /* Ownership transfers only on success; on failure the caller still
   * owns owned->lits and frees it. */
  CfStoredClause stored;
  stored.lits = owned->lits;
  stored.len = owned->len;
  stored.present = true;
  if (id == (uint64_t)r->dense_len + 1u) {
    if (!cf_dense_push(r, stored)) return false;
    owned->lits = NULL;
    owned->len = 0;
    return true;
  }
  if (!cfcert_grow((void**)&r->sparse, &r->sparse_cap, r->sparse_len + 1,
                    sizeof(CfSparseEntry)))
    return false;
  r->sparse[r->sparse_len].id = id;
  r->sparse[r->sparse_len].clause = stored;
  r->sparse_len++;
  owned->lits = NULL;
  owned->len = 0;
  return true;
}

static const CfDefine* cf_find_define(const CfReplay* r, int32_t aux) {
  for (size_t i = 0; i < r->defines_len; i++) {
    if (r->defines[i].aux == aux) return &r->defines[i];
  }
  return NULL;
}

static void cf_replay_free(CfReplay* r) {
  for (size_t i = 0; i < r->dense_len; i++) free(r->dense[i].lits);
  free(r->dense);
  for (size_t i = 0; i < r->sparse_len; i++) free(r->sparse[i].clause.lits);
  free(r->sparse);
  free(r->values_dense);
  free(r->values_sparse);
  cf_varset_free(&r->cnf_vars);
  cf_varset_free(&r->seen_vars);
  free(r->defines);
  for (size_t i = 0; i < r->missing_owned; i++) free(r->missing[i].lits);
  free(r->missing);
  free(r->missing_pending);
  free(r->phi_records);
  free(r->phi_hints);
}

static bool cf_replay_init(CfReplay* r, const CfCnf* cnf, const CfClauseRef* required,
                           size_t n_required, CfDeadline deadline, bool use_deadline) {
  memset(r, 0, sizeof(*r));
  cf_lrup_result_init(&r->result);
  r->deadline = use_deadline ? deadline : CF_NO_DEADLINE;
  if (use_deadline) {
    int kind = cf_deadline_poll(&deadline);
    if (kind != 0) {
      cf_fail_poll(r, kind);
      return false;
    }
  }
  if (n_required > CF_MISSING_INDEX_THRESHOLD) {
    /* Indexed build: allocate pending bits first (sized by the input
     * count, overflow-checked), copy every required clause (no dup
     * check), then one in-place qsort over the owned array and one
     * compaction pass freeing adjacent duplicates. missing_owned tracks
     * the inserted count until compaction, so every failure exit below
     * is freed exactly once by cf_replay_free. */
    if (n_required > SIZE_MAX - 7u) {
      cf_fail(r, "out of memory");
      return false;
    }
    size_t pending_bytes = (n_required + 7u) / 8u;
    r->missing_pending = (uint8_t*)calloc(pending_bytes, 1);
    if (r->missing_pending == NULL) {
      cf_fail(r, "out of memory");
      return false;
    }
    r->missing_indexed = true;
    for (size_t i = 0; i < n_required; i++) {
      const CfClauseRef* req = &required[i];
      if (req->len != 0 && req->lits == NULL) {
        cf_fail(r, "invalid required exclusion literal");
        return false;
      }
      for (size_t j = 0; j < req->len; j++) {
        if (!cfcert_valid_literal(req->lits[j])) {
          cf_fail(r, "invalid required exclusion literal");
          return false;
        }
      }
      CfOwnedClause owned;
      if (!cf_copy_clause_sorted(req->lits, req->len, &owned)) {
        cf_fail(r, "out of memory");
        return false;
      }
      if (!cf_missing_insert(r, owned)) {
        free(owned.lits);
        cf_fail(r, "out of memory");
        return false;
      }
    }
    if (r->missing_len > 1)
      qsort(r->missing, r->missing_len, sizeof(CfOwnedClause), cf_cmp_owned_clause_qsort);
    size_t distinct = 0;
    for (size_t i = 0; i < r->missing_owned; i++) {
      if (distinct != 0 &&
          cf_cmp_owned_clause(&r->missing[i], &r->missing[distinct - 1]) == 0) {
        free(r->missing[i].lits);
        r->missing[i].lits = NULL;
        r->missing[i].len = 0;
      } else {
        if (i != distinct) r->missing[distinct] = r->missing[i];
        distinct++;
      }
    }
    for (size_t i = distinct; i < r->missing_owned; i++) {
      r->missing[i].lits = NULL;
      r->missing[i].len = 0;
    }
    r->missing_owned = distinct;
    r->missing_len = distinct;
    for (size_t i = 0; i < distinct; i++)
      r->missing_pending[i >> 3] |= (uint8_t)(1u << (i & 7u));
  } else {
    for (size_t i = 0; i < n_required; i++) {
      const CfClauseRef* req = &required[i];
      if (req->len != 0 && req->lits == NULL) {
        cf_fail(r, "invalid required exclusion literal");
        return false;
      }
      for (size_t j = 0; j < req->len; j++) {
        if (!cfcert_valid_literal(req->lits[j])) {
          cf_fail(r, "invalid required exclusion literal");
          return false;
        }
      }
      CfOwnedClause owned;
      if (!cf_copy_clause_sorted(req->lits, req->len, &owned)) {
        cf_fail(r, "out of memory");
        return false;
      }
      bool dup = false;
      for (size_t k = 0; k < r->missing_len; k++) {
        if (r->missing[k].len == owned.len &&
            (owned.len == 0 || memcmp(r->missing[k].lits, owned.lits, owned.len * sizeof(int32_t)) == 0)) {
          dup = true;
          break;
        }
      }
      if (dup) {
        free(owned.lits);
      } else if (!cf_missing_insert(r, owned)) {
        free(owned.lits);
        cf_fail(r, "out of memory");
        return false;
      }
    }
  }
  size_t n_input = cnf != NULL ? cnf->nclauses : 0;
  for (size_t i = 0; i < n_input; i++) {
    size_t len = 0;
    const int32_t* clause = cf_cnf_clause(cnf, i, &len);
    for (size_t j = 0; j < len; j++) {
      if (!cfcert_valid_literal(clause[j])) {
        cf_fail(r, "invalid CNF literal");
        return false;
      }
    }
    CfOwnedClause owned;
    if (!cf_copy_clause_sorted(clause, len, &owned)) {
      cf_fail(r, "out of memory");
      return false;
    }
    for (size_t j = 0; j < owned.len; j++) {
      if (!cf_varset_insert(&r->cnf_vars, cfcert_lit_var(owned.lits[j]))) {
        free(owned.lits);
        cf_fail(r, "out of memory");
        return false;
      }
    }
    CfStoredClause stored;
    stored.lits = owned.lits;
    stored.len = owned.len;
    stored.present = true;
    if (!cf_dense_push(r, stored)) {
      free(owned.lits);
      cf_fail(r, "out of memory");
      return false;
    }
    r->last_id++;
  }
  if (!cf_varset_clone(&r->seen_vars, &r->cnf_vars)) {
    cf_fail(r, "out of memory");
    return false;
  }
  return true;
}

/* ---------------- replay add ---------------- */

static bool cf_replay_add(CfReplay* r, uint64_t id, const int32_t* lemma, size_t nlemma,
                          const uint64_t* hints, size_t nhints, bool assumed,
                          bool definitional) {
  if (id <= r->last_id) return cf_fail(r, "addition IDs must increase");
  if (!definitional) r->result.lemmas++;
  uint64_t phi_lits = definitional ? 0 : (uint64_t)nlemma;
  uint64_t phi_bytes = definitional ? 0 : cfcert_canonical_clause_bytes(lemma, nlemma);
  uint64_t step_hint_work = 0;
  cf_values_start(r);
  bool conflict = assumed || definitional;
  if (assumed || definitional) {
    if (nhints != 0)
      return cf_fail(r, definitional ? "a definitional addition carries hints"
                                     : "an assumed addition carries hints");
    for (size_t i = 0; i < nlemma; i++) {
      if (!cfcert_valid_literal(lemma[i])) return cf_fail(r, "invalid lemma literal");
    }
    if (nlemma == 0)
      return cf_fail(r, definitional ? "a definitional addition is empty"
                                     : "an assumed addition is empty");
  }
  if (!assumed && !definitional) {
    for (size_t i = 0; i < nlemma; i++) {
      int32_t lit = lemma[i];
      if (!cfcert_valid_literal(lit)) return cf_fail(r, "invalid lemma literal");
      int32_t variable = cfcert_lit_var(lit);
      int32_t sign = lit > 0 ? -1 : 1;
      int old = cf_values_get(r, variable);
      if (old == 0) {
        if (!cf_values_assign(r, variable, sign)) return cf_fail(r, "out of memory");
      } else if (old != sign) {
        conflict = true;
      }
    }
  }
  for (size_t h = 0; h < nhints; h++) {
    if (conflict) return cf_fail(r, "unexpected hint after conflict");
    const CfStoredClause* clause = cf_replay_lookup(r, hints[h]);
    if (clause == NULL) return cf_fail(r, "hint refers to a missing clause");
    step_hint_work += (uint64_t)clause->len;
    int32_t unit = 0;
    for (size_t i = 0; i < clause->len; i++) {
      int32_t lit = clause->lits[i];
      int value = cf_values_get(r, cfcert_lit_var(lit));
      if (value == 0) {
        if (unit != 0) return cf_fail(r, "hint has multiple unassigned literals");
        unit = lit;
      } else if ((value > 0) == (lit > 0)) {
        return cf_fail(r, "hint is already satisfied");
      }
    }
    if (unit != 0) {
      if (!cf_values_assign(r, cfcert_lit_var(unit), unit > 0 ? 1 : -1))
        return cf_fail(r, "out of memory");
    } else {
      conflict = true;
    }
  }
  if (!conflict) return cf_fail(r, "hint chain does not reach a conflict");
  r->last_id = id;
  bool empty_lemma = nlemma == 0;
  if (empty_lemma) {
    r->result.refuted = true;
  } else {
    for (size_t i = 0; i < nlemma; i++) {
      if (!cf_varset_insert(&r->seen_vars, cfcert_lit_var(lemma[i])))
        return cf_fail(r, "out of memory");
    }
    CfOwnedClause owned;
    if (!cf_copy_clause_sorted(lemma, nlemma, &owned)) return cf_fail(r, "out of memory");
    if (!definitional) cf_missing_erase_matching(r, owned.lits, owned.len);
    if (!cf_store_clause(r, id, &owned)) {
      free(owned.lits);
      return cf_fail(r, "out of memory");
    }
  }
  if (!definitional) {
    CfPhiRecord record;
    record.id = id;
    record.lits = phi_lits;
    record.bytes = phi_bytes;
    record.work = step_hint_work;
    record.empty_lemma = empty_lemma && phi_lits == 0;
    record.hint_begin = r->phi_hints_len;
    if (nhints != 0) {
      if (!cfcert_grow((void**)&r->phi_hints, &r->phi_hints_cap, r->phi_hints_len + nhints,
                        sizeof(uint64_t)))
        return cf_fail(r, "out of memory");
      memcpy(r->phi_hints + r->phi_hints_len, hints, nhints * sizeof(uint64_t));
      r->phi_hints_len += nhints;
    }
    record.hint_end = r->phi_hints_len;
    if (!cfcert_grow((void**)&r->phi_records, &r->phi_records_cap, r->phi_records_len + 1,
                      sizeof(CfPhiRecord)))
      return cf_fail(r, "out of memory");
    r->phi_records[r->phi_records_len++] = record;
    r->result.phi_lemmas_total++;
    r->result.sum_lits_total += record.lits;
    r->result.sum_bytes_total += record.bytes;
    r->result.sum_work_total += record.work;
    r->result.encoded_proof_words += record.lits + (uint64_t)nhints + 3u;
    if (record.work == 0) r->result.phi_undefined++;
  }
  return true;
}

/* ---------------- DEFINE ---------------- */

static bool cf_replay_add_define(CfReplay* r, int32_t aux, int op, int32_t a, int32_t b) {
  if (aux <= 0 || a <= 0 || b <= 0) return cf_fail(r, "invalid define variable");
  if (a == b) return cf_fail(r, "define operands must differ");
  if (op < 0 || op > 2) return cf_fail(r, "invalid define operator");
  if (!cf_varset_contains(&r->cnf_vars, a) || !cf_varset_contains(&r->cnf_vars, b))
    return cf_fail(r, "define operand is not an original CNF variable");
  if (cf_varset_contains(&r->cnf_vars, aux) || cf_varset_contains(&r->seen_vars, aux) ||
      cf_find_define(r, aux) != NULL)
    return cf_fail(r, "define aux is not fresh");
  if ((uint64_t)r->defines_len >= CF_MAX_DEFINES) return cf_fail(r, "define cap exceeded");
  int32_t storage[4][3];
  size_t lens[4];
  size_t count = 0;
  if (op == 0) {
    storage[0][0] = -aux; storage[0][1] = a; storage[0][2] = b; lens[0] = 3;
    storage[1][0] = aux; storage[1][1] = -a; lens[1] = 2;
    storage[2][0] = aux; storage[2][1] = -b; lens[2] = 2;
    count = 3;
  } else if (op == 1) {
    storage[0][0] = -aux; storage[0][1] = a; lens[0] = 2;
    storage[1][0] = -aux; storage[1][1] = b; lens[1] = 2;
    storage[2][0] = aux; storage[2][1] = -a; storage[2][2] = -b; lens[2] = 3;
    count = 3;
  } else {
    storage[0][0] = aux; storage[0][1] = a; storage[0][2] = -b; lens[0] = 3;
    storage[1][0] = aux; storage[1][1] = -a; storage[1][2] = b; lens[1] = 3;
    storage[2][0] = -aux; storage[2][1] = a; storage[2][2] = b; lens[2] = 3;
    storage[3][0] = -aux; storage[3][1] = -a; storage[3][2] = -b; lens[3] = 3;
    count = 4;
  }
  for (size_t i = 0; i < count; i++) {
    if (!cf_replay_add(r, r->last_id + 1, storage[i], lens[i], NULL, 0, false, true))
      return false;
  }
  if (!cfcert_grow((void**)&r->defines, &r->defines_cap, r->defines_len + 1, sizeof(CfDefine)))
    return cf_fail(r, "out of memory");
  r->defines[r->defines_len].aux = aux;
  r->defines[r->defines_len].op = op;
  r->defines[r->defines_len].a = a;
  r->defines[r->defines_len].b = b;
  r->defines_len++;
  if (!cf_varset_insert(&r->seen_vars, aux)) return cf_fail(r, "out of memory");
  return true;
}

/* ---------------- GAUSS ---------------- */

typedef struct {
  int rhs;
  int32_t* lits;
  size_t len;
  size_t cap; /* parser-owned growth only; add_gauss ignores it */
} CfGaussEq;

typedef struct {
  int32_t pos;
  bool positive;
} CfGaussLit;

typedef struct {
  CfGaussLit* lits;
  size_t len;
} CfGaussClause;

typedef struct {
  int32_t* prims;
  size_t nprims;
  CfGaussClause* clauses;
  size_t nclauses;
} CfGaussCacheEntry;

typedef struct {
  const int32_t* lits;
  size_t len;
} CfClauseView;

static int cf_cmp_view(const void* a, const void* b) {
  const CfClauseView* x = (const CfClauseView*)a;
  const CfClauseView* y = (const CfClauseView*)b;
  return cfcert_cmp_clause(x->lits, x->len, y->lits, y->len);
}

static void cf_gauss_cache_free(CfGaussCacheEntry* cache, size_t ncache) {
  if (cache == NULL) return;
  for (size_t i = 0; i < ncache; i++) {
    free(cache[i].prims);
    for (size_t j = 0; j < cache[i].nclauses; j++) free(cache[i].clauses[j].lits);
    free(cache[i].clauses);
  }
  free(cache);
}

static bool cf_replay_add_gauss(CfReplay* r, const CfGaussEq* equations, size_t nequations) {
  if ((uint64_t)nequations > CF_MAX_GAUSS_EQUATIONS)
    return cf_fail(r, "gauss equation cap exceeded");
  CfIntSet coeff;
  memset(&coeff, 0, sizeof(coeff));
  CfGaussCacheEntry* cache = NULL;
  size_t ncache = 0;
  size_t cache_cap = 0;
  bool ok = true;
  int rhs_sum = 0;
  char scanned_msg[160];
  snprintf(scanned_msg, sizeof(scanned_msg),
           "gauss aggregate scanned-clause budget exceeded (limit %llu scanned clauses)",
           (unsigned long long)CF_MAX_GAUSS_AGGREGATE_SCANNED_CLAUSES);
  char evaluated_msg[192];
  snprintf(evaluated_msg, sizeof(evaluated_msg),
           "gauss aggregate evaluated-assignment budget exceeded (limit %llu evaluated assignments)",
           (unsigned long long)CF_MAX_GAUSS_AGGREGATE_EVALUATED_ASSIGNMENTS);

  for (size_t ei = 0; ei < nequations && ok; ei++) {
    const CfGaussEq* eq = &equations[ei];
    int kind = cf_deadline_poll(&r->deadline);
    if (kind != 0) {
      cf_fail_poll(r, kind);
      ok = false;
      break;
    }
    if (eq->rhs != 0 && eq->rhs != 1) {
      cf_fail(r, "gauss rhs must be 0 or 1");
      ok = false;
      break;
    }
    if ((uint64_t)eq->len > CF_MAX_GAUSS_SUPERS_PER_EQUATION) {
      cf_fail(r, "gauss supers-per-equation cap exceeded");
      ok = false;
      break;
    }
    int32_t auxs[64];
    size_t naux = 0;
    int32_t prims_buf[128];
    size_t nprims_raw = 0;
    int rhs_eff = eq->rhs;
    for (size_t li = 0; li < eq->len && ok; li++) {
      int32_t lit = eq->lits[li];
      if (!cfcert_valid_literal(lit)) {
        cf_fail(r, "gauss equation mentions an unknown aux");
        ok = false;
        break;
      }
      int32_t aux = cfcert_lit_var(lit);
      const CfDefine* def = cf_find_define(r, aux);
      if (def == NULL) {
        cf_fail(r, "gauss equation mentions an unknown aux");
        ok = false;
        break;
      }
      bool dup = false;
      for (size_t k = 0; k < naux; k++) {
        if (auxs[k] == aux) dup = true;
      }
      if (dup) {
        cf_fail(r, "gauss equation duplicates an aux");
        ok = false;
        break;
      }
      auxs[naux++] = aux;
      if (lit < 0) rhs_eff ^= 1;
      prims_buf[nprims_raw++] = def->a;
      prims_buf[nprims_raw++] = def->b;
    }
    if (!ok) break;
    size_t nprims = 0;
    cfcert_sort_dedup_i32(prims_buf, nprims_raw, &nprims);
    if ((uint64_t)nprims > CF_MAX_GAUSS_PRIMS) {
      cf_fail(r, "gauss primitive-per-equation cap exceeded");
      ok = false;
      break;
    }
    /* cache lookup by sorted prims */
    size_t cache_at = ncache;
    for (size_t ci = 0; ci < ncache; ci++) {
      if (cache[ci].nprims == nprims &&
          (nprims == 0 || memcmp(cache[ci].prims, prims_buf, nprims * sizeof(int32_t)) == 0)) {
        cache_at = ci;
        break;
      }
    }
    if (cache_at == ncache) {
      /* collect distinct relevant clauses, charging scanned clauses */
      CfClauseView* distinct = NULL;
      size_t ndistinct = 0;
      size_t distinct_cap = 0;
      bool scan_ok = true;
      for (size_t pass = 0; pass < 2 && scan_ok; pass++) {
        size_t total = pass == 0 ? r->dense_len : r->sparse_len;
        for (size_t idx = 0; idx < total && scan_ok; idx++) {
          CfStoredClause* slot =
              pass == 0 ? &r->dense[idx] : &r->sparse[idx].clause;
          if (!slot->present) continue;
          r->gauss_scanned++;
          if (r->gauss_scanned > CF_MAX_GAUSS_AGGREGATE_SCANNED_CLAUSES) {
            cf_fail_cap(r, "gauss aggregate scanned clauses", scanned_msg);
            scan_ok = false;
            break;
          }
          if ((r->gauss_scanned & 1023u) == 0) {
            int poll_kind = cf_deadline_poll(&r->deadline);
            if (poll_kind != 0) {
              cf_fail_poll(r, poll_kind);
              scan_ok = false;
              break;
            }
          }
          bool relevant = true;
          for (size_t li = 0; li < slot->len; li++) {
            int32_t var = cfcert_lit_var(slot->lits[li]);
            size_t at = cf_lower_bound_i32(prims_buf, nprims, var);
            if (at >= nprims || prims_buf[at] != var) {
              relevant = false;
              break;
            }
          }
          if (!relevant) continue;
          bool dup = false;
          for (size_t d = 0; d < ndistinct; d++) {
            if (cfcert_cmp_clause(distinct[d].lits, distinct[d].len, slot->lits, slot->len) == 0) {
              dup = true;
              break;
            }
          }
          if (dup) continue;
          if (!cfcert_grow((void**)&distinct, &distinct_cap, ndistinct + 1,
                            sizeof(CfClauseView))) {
            cf_fail(r, "out of memory");
            scan_ok = false;
            break;
          }
          distinct[ndistinct].lits = slot->lits;
          distinct[ndistinct].len = slot->len;
          ndistinct++;
        }
      }
      if (!scan_ok) {
        free(distinct);
        ok = false;
        break;
      }
      if ((uint64_t)ndistinct > CF_MAX_GAUSS_RELEVANT) {
        free(distinct);
        cf_fail(r, "gauss relevant-clause cap exceeded");
        ok = false;
        break;
      }
      if (ndistinct > 1) qsort(distinct, ndistinct, sizeof(CfClauseView), cf_cmp_view);
      CfGaussCacheEntry entry;
      entry.nprims = nprims;
      entry.nclauses = ndistinct;
      entry.prims = (int32_t*)malloc((nprims != 0 ? nprims : 1) * sizeof(int32_t));
      entry.clauses = NULL;
      if (entry.prims == NULL) {
        free(distinct);
        cf_fail(r, "out of memory");
        ok = false;
        break;
      }
      if (nprims != 0) memcpy(entry.prims, prims_buf, nprims * sizeof(int32_t));
      if (ndistinct != 0) {
        entry.clauses = (CfGaussClause*)calloc(ndistinct, sizeof(CfGaussClause));
        if (entry.clauses == NULL) {
          free(entry.prims);
          free(distinct);
          cf_fail(r, "out of memory");
          ok = false;
          break;
        }
      }
      bool encode_ok = true;
      for (size_t d = 0; d < ndistinct; d++) {
        CfGaussClause* encoded = &entry.clauses[d];
        encoded->len = distinct[d].len;
        if (distinct[d].len != 0) {
          encoded->lits =
              (CfGaussLit*)malloc(distinct[d].len * sizeof(CfGaussLit));
          if (encoded->lits == NULL) {
            encode_ok = false;
            break;
          }
        }
        for (size_t li = 0; li < distinct[d].len; li++) {
          int32_t lit = distinct[d].lits[li];
          encoded->lits[li].pos =
              (int32_t)cf_lower_bound_i32(prims_buf, nprims, cfcert_lit_var(lit));
          encoded->lits[li].positive = lit > 0;
        }
      }
      free(distinct);
      if (!encode_ok) {
        for (size_t d = 0; d < entry.nclauses; d++) free(entry.clauses[d].lits);
        free(entry.clauses);
        free(entry.prims);
        cf_fail(r, "out of memory");
        ok = false;
        break;
      }
      if (!cfcert_grow((void**)&cache, &cache_cap, ncache + 1, sizeof(CfGaussCacheEntry))) {
        for (size_t d = 0; d < entry.nclauses; d++) free(entry.clauses[d].lits);
        free(entry.clauses);
        free(entry.prims);
        cf_fail(r, "out of memory");
        ok = false;
        break;
      }
      cache[ncache++] = entry;
      cache_at = ncache - 1;
    }
    const CfGaussCacheEntry* relevant = &cache[cache_at];
    size_t total_masks = (size_t)1u << nprims;
    for (size_t mask = 0; mask < total_masks && ok; mask++) {
      bool satisfied = true;
      for (size_t ci = 0; ci < relevant->nclauses; ci++) {
        r->gauss_evaluated++;
        if (r->gauss_evaluated > CF_MAX_GAUSS_AGGREGATE_EVALUATED_ASSIGNMENTS) {
          cf_fail_cap(r, "gauss aggregate evaluated assignments", evaluated_msg);
          ok = false;
          break;
        }
        if ((r->gauss_evaluated & 1023u) == 0) {
          int poll_kind = cf_deadline_poll(&r->deadline);
          if (poll_kind != 0) {
            cf_fail_poll(r, poll_kind);
            ok = false;
            break;
          }
        }
        const CfGaussClause* clause = &relevant->clauses[ci];
        bool clause_sat = false;
        for (size_t li = 0; li < clause->len; li++) {
          bool value = ((mask >> (size_t)clause->lits[li].pos) & 1u) != 0;
          if (value == clause->lits[li].positive) {
            clause_sat = true;
            break;
          }
        }
        if (!clause_sat) {
          satisfied = false;
          break;
        }
      }
      if (!ok) break;
      if (!satisfied) continue;
      int parity = 0;
      for (size_t ai = 0; ai < naux; ai++) {
        const CfDefine* def = cf_find_define(r, auxs[ai]);
        bool va = ((mask >> cf_lower_bound_i32(prims_buf, nprims, def->a)) & 1u) != 0;
        bool vb = ((mask >> cf_lower_bound_i32(prims_buf, nprims, def->b)) & 1u) != 0;
        bool feature = def->op == 0 ? (va || vb) : (def->op == 1 ? (va && vb) : (va != vb));
        parity ^= feature ? 1 : 0;
      }
      if (parity != rhs_eff) {
        cf_fail(r, "gauss equation is not implied by the relevant clauses");
        ok = false;
        break;
      }
    }
    if (!ok) break;
    for (size_t ai = 0; ai < naux; ai++) {
      if (cf_intset_contains(&coeff, auxs[ai])) {
        cf_intset_remove(&coeff, auxs[ai]);
      } else if (!cf_intset_insert(&coeff, auxs[ai])) {
        cf_fail(r, "out of memory");
        ok = false;
        break;
      }
    }
    if (!ok) break;
    rhs_sum ^= rhs_eff;
  }
  if (ok && (coeff.len != 0 || rhs_sum != 1)) {
    cf_fail(r, "gauss equations do not cancel to 0=1");
    ok = false;
  }
  if (ok) r->result.refuted = true;
  free(coeff.data);
  cf_gauss_cache_free(cache, ncache);
  return ok;
}

/* ---------------- finish / phi cone ---------------- */

static size_t cf_find_phi_record(const CfReplay* r, uint64_t id) {
  /* Checked dense-ID fast path: records are appended in increasing ID
   * order, so when IDs are dense (no holes from definitional additions
   * or sparse jumps) the record sits at id - first_id. The ID equality
   * check makes holes fall through to the binary search unchanged. */
  if (r->phi_records_len != 0) {
    uint64_t first_id = r->phi_records[0].id;
    if (id >= first_id) {
      uint64_t offset = id - first_id;
      if (offset < (uint64_t)r->phi_records_len &&
          r->phi_records[(size_t)offset].id == id)
        return (size_t)offset;
    }
  }
  size_t lo = 0;
  size_t hi = r->phi_records_len;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (r->phi_records[mid].id < id)
      lo = mid + 1;
    else
      hi = mid;
  }
  if (lo < r->phi_records_len && r->phi_records[lo].id == id) return lo;
  return r->phi_records_len;
}

static void cf_mark_phi_cone(CfReplay* r) {
  size_t root = r->phi_records_len;
  for (size_t i = 0; i < r->phi_records_len; i++) {
    if (r->phi_records[i].empty_lemma) {
      root = i;
      break;
    }
  }
  if (root == r->phi_records_len) return;
  uint8_t* marked = (uint8_t*)calloc(r->phi_records_len != 0 ? r->phi_records_len : 1, 1);
  uint64_t* stack = NULL;
  size_t stack_len = 0;
  size_t stack_cap = 0;
  if (marked == NULL) return;
  if (!cfcert_grow((void**)&stack, &stack_cap, 1, sizeof(uint64_t))) {
    free(marked);
    return;
  }
  stack[stack_len++] = r->phi_records[root].id;
  while (stack_len != 0) {
    uint64_t id = stack[--stack_len];
    size_t at = cf_find_phi_record(r, id);
    if (at == r->phi_records_len || marked[at]) continue;
    marked[at] = 1;
    for (size_t h = r->phi_records[at].hint_begin; h < r->phi_records[at].hint_end; h++) {
      if (stack_len >= stack_cap &&
          !cfcert_grow((void**)&stack, &stack_cap, stack_len + 1, sizeof(uint64_t))) {
        free(stack);
        free(marked);
        return;
      }
      stack[stack_len++] = r->phi_hints[h];
    }
  }
  free(stack);
  for (size_t i = 0; i < r->phi_records_len; i++) {
    if (!marked[i]) continue;
    r->result.lemmas_kept++;
    r->result.sum_lits_kept += r->phi_records[i].lits;
    r->result.sum_bytes_kept += r->phi_records[i].bytes;
    r->result.sum_work_kept += r->phi_records[i].work;
  }
  free(marked);
  r->result.phi_P = cfcert_phi_ratio((uint64_t)r->result.lemmas_kept,
                                     (uint64_t)r->result.phi_lemmas_total);
  r->result.phi_S = cfcert_phi_ratio(r->result.sum_bytes_kept, r->result.sum_bytes_total);
  r->result.phi_c = cfcert_phi_ratio(r->result.sum_work_kept, r->result.sum_work_total);
}

static CfLrupResult cf_replay_finish(CfReplay* r) {
  r->result.lambda_expansion =
      cfcert_phi_ratio(r->result.sum_work_total, r->result.encoded_proof_words);
  if (r->result.refuted) cf_mark_phi_cone(r);
  if (!r->result.refuted && r->missing_len != 0) {
    cf_fail(r, "proof is missing a required exclusion");
  } else {
    r->result.ok = true;
  }
  if (r->result.ok && !r->result.refuted)
    snprintf(r->result.message, sizeof(r->result.message), "%s",
             "empty clause was not derived");
  return r->result;
}

/* ---------------- text checker ---------------- */

static void cf_free_gauss_eqs(CfGaussEq* eqs, size_t n) {
  if (eqs == NULL) return;
  for (size_t i = 0; i < n; i++) free(eqs[i].lits);
  free(eqs);
}

static bool cf_parse_define_operand(CfcertCursor* cur, int64_t* out) {
  const char* tok = NULL;
  size_t len = 0;
  if (!cfcert_next_token(cur, &tok, &len)) return false;
  int64_t value = 0;
  if (!cfcert_parse_i64(tok, len, &value)) return false;
  if (value < (int64_t)INT32_MIN || value > (int64_t)INT32_MAX) return false;
  *out = value;
  return true;
}

CfLrupResult cf_check_lrup(const CfCnf* cnf, FILE* proof, const CfClauseRef* required,
                           size_t n_required, CfDeadline deadline) {
  CfReplay replay;
  CfLrupResult out;
  int32_t* lemma = NULL;
  size_t lemma_len = 0;
  size_t lemma_cap = 0;
  uint64_t* hints = NULL;
  size_t hints_len = 0;
  size_t hints_cap = 0;
  CfcertLineReader reader;
  cfcert_line_reader_init(&reader, proof);
  if (!cf_replay_init(&replay, cnf, required, n_required, deadline, true)) {
    out = replay.result;
    cf_replay_free(&replay);
    cfcert_line_reader_free(&reader);
    return out;
  }
  const char* line = NULL;
  size_t line_len = 0;
  bool failed = false;
  while (!failed && cfcert_line_reader_next(&reader, &line, &line_len)) {
    replay.line++;
    if ((replay.line & 1023u) == 0) {
      int kind = cf_deadline_poll(&replay.deadline);
      if (kind != 0) {
        cf_fail_poll(&replay, kind);
        failed = true;
        break;
      }
    }
    CfcertCursor cur;
    cur.p = line;
    cur.end = line + line_len;
    const char* word = NULL;
    size_t word_len = 0;
    if (!cfcert_next_token(&cur, &word, &word_len)) continue;
    if (cfcert_token_equals(word, word_len, "c")) continue;
    if (cfcert_token_equals(word, word_len, "define") ||
        cfcert_token_equals(word, word_len, "gauss")) {
      if (replay.result.refuted) {
        cf_fail(&replay, "unexpected step after the empty clause");
        failed = true;
        break;
      }
      if (cfcert_token_equals(word, word_len, "define")) {
        int64_t aux = 0;
        int64_t a = 0;
        int64_t b = 0;
        if (!cf_parse_define_operand(&cur, &aux)) {
          cf_fail(&replay, "invalid define aux");
          failed = true;
          break;
        }
        const char* op_word = NULL;
        size_t op_len = 0;
        cfcert_next_token(&cur, &op_word, &op_len);
        int op = -1;
        if (cfcert_token_equals(op_word, op_len, "or"))
          op = 0;
        else if (cfcert_token_equals(op_word, op_len, "and"))
          op = 1;
        else if (cfcert_token_equals(op_word, op_len, "xor"))
          op = 2;
        if (op < 0) {
          cf_fail(&replay, "invalid define operator");
          failed = true;
          break;
        }
        if (!cf_parse_define_operand(&cur, &a) || !cf_parse_define_operand(&cur, &b)) {
          cf_fail(&replay, "invalid define operand");
          failed = true;
          break;
        }
        const char* extra = NULL;
        size_t extra_len = 0;
        if (cfcert_next_token(&cur, &extra, &extra_len)) {
          cf_fail(&replay, "unexpected field after define step");
          failed = true;
          break;
        }
        if (!cf_replay_add_define(&replay, (int32_t)aux, op, (int32_t)a, (int32_t)b)) {
          failed = true;
          break;
        }
      } else {
        const char* tok = NULL;
        size_t tok_len = 0;
        int64_t count = 0;
        bool count_ok = cfcert_next_token(&cur, &tok, &tok_len) &&
                        cfcert_parse_i64(tok, tok_len, &count);
        if (!count_ok || count < 0 || (uint64_t)count > CF_MAX_GAUSS_EQUATIONS_TEXT) {
          cf_fail(&replay, "invalid gauss equation count");
          failed = true;
          break;
        }
        CfGaussEq* equations = NULL;
        size_t equations_len = 0;
        size_t equations_cap = 0;
        const char* bad_message = NULL;
        for (int64_t i = 0; i < count && bad_message == NULL; i++) {
          int64_t rhs = 0;
          int64_t m = 0;
          int32_t* lits = NULL;
          size_t lits_len = 0;
          size_t lits_cap = 0;
          if (!cfcert_next_token(&cur, &tok, &tok_len) ||
              !cfcert_parse_i64(tok, tok_len, &rhs)) {
            bad_message = "invalid gauss rhs";
            break;
          }
          if (rhs != 0 && rhs != 1) {
            bad_message = "gauss rhs must be 0 or 1";
            break;
          }
          if (!cfcert_next_token(&cur, &tok, &tok_len) ||
              !cfcert_parse_i64(tok, tok_len, &m)) {
            bad_message = "invalid gauss literal count";
            break;
          }
          if (m < 0 || (uint64_t)m > CF_MAX_GAUSS_SUPERS_TEXT) {
            bad_message = "gauss supers-per-equation cap exceeded";
            break;
          }
          for (int64_t j = 0; j < m; j++) {
            int64_t lit = 0;
            if (!cfcert_next_token(&cur, &tok, &tok_len) ||
                !cfcert_parse_i64(tok, tok_len, &lit) || lit < (int64_t)INT32_MIN ||
                lit > (int64_t)INT32_MAX || lit == 0) {
              bad_message = "invalid gauss literal";
              break;
            }
            if (!cfcert_grow((void**)&lits, &lits_cap, lits_len + 1, sizeof(int32_t))) {
              bad_message = "out of memory";
              break;
            }
            lits[lits_len++] = (int32_t)lit;
          }
          if (bad_message != NULL) {
            free(lits);
            break;
          }
          if (!cfcert_grow((void**)&equations, &equations_cap, equations_len + 1,
                            sizeof(CfGaussEq))) {
            free(lits);
            bad_message = "out of memory";
            break;
          }
          equations[equations_len].rhs = (int)rhs;
          equations[equations_len].lits = lits;
          equations[equations_len].len = lits_len;
          equations[equations_len].cap = lits_cap;
          equations_len++;
        }
        if (bad_message == NULL) {
          int64_t terminator = -1;
          const char* extra = NULL;
          size_t extra_len = 0;
          if (!cfcert_next_token(&cur, &tok, &tok_len) ||
              !cfcert_parse_i64(tok, tok_len, &terminator) || terminator != 0) {
            bad_message = "gauss step must end with 0";
          } else if (cfcert_next_token(&cur, &extra, &extra_len)) {
            bad_message = "unexpected field after gauss step";
          }
        }
        if (bad_message != NULL) {
          cf_free_gauss_eqs(equations, equations_len);
          cf_fail(&replay, bad_message);
          failed = true;
          break;
        }
        bool gauss_ok = cf_replay_add_gauss(&replay, equations, equations_len);
        cf_free_gauss_eqs(equations, equations_len);
        if (!gauss_ok) {
          failed = true;
          break;
        }
      }
      continue;
    }
    uint64_t id = 0;
    const char* error = NULL;
    if (replay.result.refuted) {
      error = "unexpected step after the empty clause";
    } else if (!cfcert_parse_u64(word, word_len, &id)) {
      error = "invalid step ID";
    }
    if (error != NULL) {
      cf_fail(&replay, error);
      failed = true;
      break;
    }
    cfcert_next_token(&cur, &word, &word_len);
    if (cfcert_token_equals(word, word_len, "d")) {
      if (id != replay.last_id) error = "deletion is not anchored at the latest clause";
      while (error == NULL) {
        const char* tok = NULL;
        size_t tok_len = 0;
        uint64_t deleted = 0;
        if (!cfcert_next_token(&cur, &tok, &tok_len) ||
            !cfcert_parse_u64(tok, tok_len, &deleted)) {
          error = "invalid deletion ID";
          break;
        }
        if (deleted == 0) break;
        if (!cf_replay_erase(&replay, deleted)) {
          failed = true;
          break;
        }
      }
      if (failed) break;
    } else {
      lemma_len = 0;
      for (;;) {
        int32_t literal = 0;
        if (!cfcert_parse_int(word, word_len, &literal)) {
          error = "invalid lemma literal";
          break;
        }
        if (literal == 0) break;
        if (!cfcert_grow((void**)&lemma, &lemma_cap, lemma_len + 1, sizeof(int32_t))) {
          error = "out of memory";
          break;
        }
        lemma[lemma_len++] = literal;
        cfcert_next_token(&cur, &word, &word_len);
      }
      hints_len = 0;
      while (error == NULL) {
        const char* tok = NULL;
        size_t tok_len = 0;
        uint64_t hint = 0;
        if (!cfcert_next_token(&cur, &tok, &tok_len) ||
            !cfcert_parse_u64(tok, tok_len, &hint)) {
          error = "expected a positive hint ID or 0";
          break;
        }
        if (hint == 0) break;
        if (!cfcert_grow((void**)&hints, &hints_cap, hints_len + 1, sizeof(uint64_t))) {
          error = "out of memory";
          break;
        }
        hints[hints_len++] = hint;
      }
      if (error == NULL && !cf_replay_add(&replay, id, lemma, lemma_len, hints, hints_len,
                                           false, false)) {
        failed = true;
        break;
      }
    }
    if (!failed && error == NULL) {
      const char* extra = NULL;
      size_t extra_len = 0;
      if (cfcert_next_token(&cur, &extra, &extra_len))
        error = "unexpected field after proof step";
    }
    if (error != NULL) {
      cf_fail(&replay, error);
      failed = true;
      break;
    }
  }
  if (!failed && reader.error) {
    cf_fail(&replay, "cannot read proof");
    failed = true;
  }
  if (failed) {
    out = replay.result;
  } else {
    out = cf_replay_finish(&replay);
  }
  free(lemma);
  free(hints);
  cfcert_line_reader_free(&reader);
  cf_replay_free(&replay);
  return out;
}

/* ---------------- binary checker ---------------- */

typedef struct {
  FILE* input;
  bool eof;
  bool error;
} CfByteReader;

static int cf_byte_reader_next(CfByteReader* r) {
  int c = fgetc(r->input);
  if (c == EOF) {
    if (ferror(r->input))
      r->error = true;
    else
      r->eof = true;
    return -1;
  }
  return c;
}

static bool cf_binary_read_i64(CfByteReader* r, int64_t* value) {
  uint64_t encoded = 0;
  unsigned shift = 0;
  for (unsigned byte_index = 0; byte_index < 10; byte_index++) {
    int raw = cf_byte_reader_next(r);
    if (raw < 0) return false;
    uint8_t byte = (uint8_t)raw;
    if (byte_index == 9 && (byte & 0xfeu) != 0) return false;
    encoded |= (uint64_t)(byte & 0x7fu) << shift;
    if ((byte & 0x80u) == 0) {
      if (byte_index > 0 && (byte & 0x7fu) == 0) return false;
      if ((encoded & 1u) != 0) {
        uint64_t magnitude = (encoded - 1u) / 2u;
        if (magnitude > (uint64_t)INT64_MAX) return false;
        *value = -(int64_t)magnitude;
      } else {
        uint64_t magnitude = encoded / 2u;
        if (magnitude > (uint64_t)INT64_MAX) return false;
        *value = (int64_t)magnitude;
      }
      return true;
    }
    shift += 7;
  }
  return false;
}

CfLrupResult cf_check_lrup_binary(const CfCnf* cnf, FILE* proof,
                                  const CfClauseRef* required, size_t n_required) {
  CfReplay replay;
  CfLrupResult out;
  int32_t* lemma = NULL;
  size_t lemma_len = 0;
  size_t lemma_cap = 0;
  uint64_t* hints = NULL;
  size_t hints_len = 0;
  size_t hints_cap = 0;
  CfByteReader reader;
  reader.input = proof;
  reader.eof = false;
  reader.error = false;
  if (!cf_replay_init(&replay, cnf, required, n_required, CF_NO_DEADLINE, false)) {
    out = replay.result;
    cf_replay_free(&replay);
    return out;
  }
  bool failed = false;
  while (!failed) {
    int marker = cf_byte_reader_next(&reader);
    if (marker < 0) break;
    replay.line++;
    if (replay.result.refuted) {
      cf_fail(&replay, "unexpected step after the empty clause");
      failed = true;
      break;
    }
    if (marker == 'd') {
      for (;;) {
        int64_t deleted = 0;
        if (!cf_binary_read_i64(&reader, &deleted) || deleted < 0) {
          cf_fail(&replay, "invalid binary LRUP deletion ID");
          failed = true;
          break;
        }
        if (deleted == 0) break;
        if (!cf_replay_erase(&replay, (uint64_t)deleted)) {
          failed = true;
          break;
        }
      }
    } else if (marker == 'a') {
      int64_t raw_id = 0;
      if (!cf_binary_read_i64(&reader, &raw_id) || raw_id <= 0) {
        cf_fail(&replay, "invalid binary LRUP clause ID");
        failed = true;
        break;
      }
      lemma_len = 0;
      for (;;) {
        int64_t literal = 0;
        if (!cf_binary_read_i64(&reader, &literal)) {
          cf_fail(&replay, "invalid binary LRUP literal");
          failed = true;
          break;
        }
        if (literal == 0) break;
        if (literal < (int64_t)INT32_MIN || literal > (int64_t)INT32_MAX) {
          cf_fail(&replay, "binary LRUP literal is out of range");
          failed = true;
          break;
        }
        if (!cfcert_grow((void**)&lemma, &lemma_cap, lemma_len + 1, sizeof(int32_t))) {
          cf_fail(&replay, "out of memory");
          failed = true;
          break;
        }
        lemma[lemma_len++] = (int32_t)literal;
      }
      if (failed) break;
      hints_len = 0;
      for (;;) {
        int64_t hint = 0;
        if (!cf_binary_read_i64(&reader, &hint) || hint < 0) {
          cf_fail(&replay, "invalid binary LRUP hint ID");
          failed = true;
          break;
        }
        if (hint == 0) break;
        if (!cfcert_grow((void**)&hints, &hints_cap, hints_len + 1, sizeof(uint64_t))) {
          cf_fail(&replay, "out of memory");
          failed = true;
          break;
        }
        hints[hints_len++] = (uint64_t)hint;
      }
      if (failed) break;
      if (!cf_replay_add(&replay, (uint64_t)raw_id, lemma, lemma_len, hints, hints_len,
                         false, false)) {
        failed = true;
        break;
      }
    } else {
      cf_fail(&replay, "invalid binary LRUP record marker");
      failed = true;
      break;
    }
  }
  if (!failed && (reader.error || !reader.eof)) {
    cf_fail(&replay, "failed reading binary LRUP proof");
    failed = true;
  }
  if (failed) {
    out = replay.result;
  } else {
    out = cf_replay_finish(&replay);
  }
  free(lemma);
  free(hints);
  cf_replay_free(&replay);
  return out;
}

/* ---------------- steps checker ---------------- */

typedef struct {
  const CfLrupStep* steps;
  size_t n_steps;
  size_t at;
} CfArrayStepSource;

static bool cf_array_step_next(void* ctx, CfLrupStep* out) {
  CfArrayStepSource* source = (CfArrayStepSource*)ctx;
  if (source->at >= source->n_steps) return false;
  *out = source->steps[source->at++];
  return true;
}

CfLrupResult cf_check_lrup_steps(const CfCnf* cnf, const CfLrupStep* steps, size_t n_steps,
                                 const CfClauseRef* required, size_t n_required,
                                 const uint64_t* assumed, size_t n_assumed,
                                 CfDeadline deadline) {
  CfArrayStepSource array_source;
  array_source.steps = steps;
  array_source.n_steps = n_steps;
  array_source.at = 0;
  CfLrupStepSource source;
  source.ctx = &array_source;
  source.next = cf_array_step_next;
  return cf_check_lrup_steps_source(cnf, source, required, n_required, assumed, n_assumed,
                                    deadline);
}

CfLrupResult cf_check_lrup_steps_source(const CfCnf* cnf, CfLrupStepSource source,
                                        const CfClauseRef* required, size_t n_required,
                                        const uint64_t* assumed, size_t n_assumed,
                                        CfDeadline deadline) {
  CfReplay replay;
  CfLrupResult out;
  uint64_t* hints = NULL;
  size_t hints_cap = 0;
  if (!cf_replay_init(&replay, cnf, required, n_required, deadline, true)) {
    /* The C++ orders the assumed-list validation before the early return
     * on a constructor failure, overwriting its message; mirror that. */
    bool assumed_bad = false;
    if (n_assumed != 0) {
      if (assumed == NULL || assumed[0] == 0) assumed_bad = true;
      for (size_t i = 1; i < n_assumed && !assumed_bad; i++) {
        if (assumed[i] <= assumed[i - 1]) assumed_bad = true;
      }
    }
    if (assumed_bad) cf_fail(&replay, "assumed additions must be positive and strictly increasing");
    out = replay.result;
    cf_replay_free(&replay);
    return out;
  }
  bool assumed_bad = false;
  if (n_assumed != 0) {
    if (assumed == NULL || assumed[0] == 0) assumed_bad = true;
    for (size_t i = 1; i < n_assumed && !assumed_bad; i++) {
      if (assumed[i] <= assumed[i - 1]) assumed_bad = true;
    }
  }
  if (assumed_bad) {
    cf_fail(&replay, "assumed additions must be positive and strictly increasing");
    out = replay.result;
    cf_replay_free(&replay);
    return out;
  }
  uint64_t input_clauses = cnf != NULL ? (uint64_t)cnf->nclauses : 0;
  uint64_t additions = 0;
  size_t next_assumed = 0;
  bool failed = false;
  CfLrupStep step_storage;
  const CfLrupStep* step = &step_storage;
  while (!failed && source.next != NULL && source.next(source.ctx, &step_storage)) {
    replay.line++;
    if ((replay.line & 1023u) == 0) {
      int kind = cf_deadline_poll(&replay.deadline);
      if (kind != 0) {
        cf_fail_poll(&replay, kind);
        failed = true;
        break;
      }
    }
    if (replay.result.refuted) {
      cf_fail(&replay, "unexpected step after the empty clause");
      failed = true;
      break;
    }
    if (step->deletion != 0) {
      if (step->n_literals != 0 || step->n_hints != 0) {
        cf_fail(&replay, "deletion carries unexpected data");
        failed = true;
        break;
      }
      if (!cf_replay_erase(&replay, cf_lrup_clause_id(input_clauses, step->deletion)))
        failed = true;
    } else {
      size_t hints_len = 0;
      for (size_t h = 0; h < step->n_hints; h++) {
        if (!cfcert_grow((void**)&hints, &hints_cap, hints_len + 1, sizeof(uint64_t))) {
          cf_fail(&replay, "out of memory");
          failed = true;
          break;
        }
        hints[hints_len++] = cf_lrup_clause_id(input_clauses, step->hints[h]);
      }
      if (failed) break;
      additions++;
      bool is_assumed = next_assumed < n_assumed && assumed[next_assumed] == additions;
      if (is_assumed) next_assumed++;
      if (!cf_replay_add(&replay, replay.last_id + 1, step->literals, step->n_literals,
                         hints, hints_len, is_assumed, false))
        failed = true;
    }
  }
  if (!failed && next_assumed != n_assumed) {
    cf_fail(&replay, "assumed addition is missing from the proof");
    failed = true;
  }
  if (failed) {
    out = replay.result;
  } else {
    out = cf_replay_finish(&replay);
  }
  free(hints);
  cf_replay_free(&replay);
  return out;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
