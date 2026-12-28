/* cf_binary_factor.c - transliteration of cdcl/binary_factor.cpp
 * (390 lines) plus the CfCnfFormula value type and DIMACS loader.
 * Determinism notes vs the C++ unordered_map/unordered_set original:
 * the schedule order (degree desc, literal asc), the chain pick
 * (count desc, degree desc, literal asc) and the sorted quotient
 * application order are total orders in both versions, so the
 * applied blocks, aux count and rebuilt clause list agree; only the
 * hash-slot visit order inside a scan differs, which is observable
 * solely through which neighbors were visited before a budget or
 * deadline abort (the aborted chain is discarded either way). */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include "cf_binary_factor.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "cf_dimacs.h"
#include "cf_sha256.h"
#include "cf_solver.h" /* cf_now_ns */

/* ================= CfCnfFormula ================= */

void cf_cnf_formula_init(CfCnfFormula* f) {
  if (f != NULL) memset(f, 0, sizeof(*f));
}

void cf_cnf_formula_free(CfCnfFormula* f) {
  size_t i;
  if (f == NULL) return;
  for (i = 0; i < f->len; i++) CfIntVec_free(&f->clauses[i]);
  free(f->clauses);
  memset(f, 0, sizeof(*f));
}

static bool cf_cnf_reserve(CfCnfFormula* f, size_t need) {
  void* next = cf_grow_bytes(f->clauses, &f->cap, need, sizeof(CfIntVec));
  if (next == NULL) return false;
  f->clauses = (CfIntVec*)next;
  return true;
}

bool cf_cnf_formula_push(CfCnfFormula* f, const int32_t* lits, size_t n) {
  CfIntVec* clause;
  if (f == NULL || (n > 0 && lits == NULL)) return false;
  if (!cf_cnf_reserve(f, f->len + 1)) return false;
  clause = &f->clauses[f->len];
  memset(clause, 0, sizeof(*clause));
  if (n > 0) {
    if (!CfIntVec_reserve(clause, n)) {
      CfIntVec_free(clause);
      return false;
    }
    memcpy(clause->data, lits, n * sizeof(int32_t));
    clause->len = n;
  }
  f->len++;
  return true;
}

bool cf_cnf_formula_clone(CfCnfFormula* dst, const CfCnfFormula* src) {
  size_t i;
  if (dst == NULL || src == NULL) return false;
  cf_cnf_formula_free(dst);
  for (i = 0; i < src->len; i++) {
    const CfIntVec* c = &src->clauses[i];
    if (!cf_cnf_formula_push(dst, c->data, c->len)) return false;
  }
  return true;
}

static int32_t cf_bf_lit_var(int32_t lit) {
  if (lit == INT32_MIN) return INT32_MAX;
  return lit < 0 ? -lit : lit;
}

int32_t cf_cnf_max_variable(const CfCnfFormula* f) {
  int32_t top = 0;
  size_t i, j;
  if (f == NULL) return 0;
  for (i = 0; i < f->len; i++) {
    for (j = 0; j < f->clauses[i].len; j++) {
      int32_t v = cf_bf_lit_var(f->clauses[i].data[j]);
      if (v > top) top = v;
    }
  }
  return top;
}

void cf_cnf_formula_id_hex(const CfCnfFormula* f, int32_t declared_variables,
                           char out_hex[65]) {
  CfFormulaIdBuilder builder;
  size_t i;
  cf_formula_id_reset(&builder, declared_variables);
  if (f != NULL) {
    for (i = 0; i < f->len; i++)
      cf_formula_id_add_clause(&builder, f->clauses[i].data, f->clauses[i].len);
  }
  cf_formula_id_finish_hex(&builder, out_hex);
}

typedef struct {
  CfCnfFormula* out;
  bool oom;
} CfCnfLoadCtx;

static bool cf_cnf_load_on_clause(void* ctx, const int32_t* clause, size_t n) {
  CfCnfLoadCtx* c = (CfCnfLoadCtx*)ctx;
  if (!cf_cnf_formula_push(c->out, clause, n)) {
    c->oom = true;
    return false;
  }
  return true;
}

int cf_cnf_load_dimacs(FILE* input, CfCnfFormula* out, int32_t* declared_out) {
  CfCnfLoadCtx ctx;
  CfDimacsCallbacks callbacks;
  int32_t declared = 0;
  bool ok;
  if (input == NULL || out == NULL) return CF_CNF_LOAD_PARSE;
  ctx.out = out;
  ctx.oom = false;
  memset(&callbacks, 0, sizeof(callbacks));
  callbacks.ctx = &ctx;
  callbacks.on_header = NULL;
  callbacks.on_clause = cf_cnf_load_on_clause;
  ok = cf_read_dimacs(input, &declared, &callbacks);
  if (!ok) return ctx.oom ? CF_CNF_LOAD_OOM : CF_CNF_LOAD_PARSE;
  if (declared_out != NULL) *declared_out = declared;
  return CF_CNF_LOAD_OK;
}

int cf_cnf_project_model(const CfCnfFormula* original, const int32_t* model,
                         size_t model_len, int32_t orig_limit,
                         CfIntVec* assignment_out) {
  size_t i, j;
  int satisfied = 1;
  if (original == NULL || assignment_out == NULL ||
      (model_len > 0 && model == NULL))
    return -1;
  assignment_out->len = 0;
  if (orig_limit < 0) orig_limit = 0;
  if (!cf_intvec_resize(assignment_out, (size_t)orig_limit)) {
    CfIntVec_free(assignment_out);
    return -1;
  }
  for (i = 0; i < model_len; i++) {
    int32_t var = cf_bf_lit_var(model[i]);
    if (var >= 1 && var <= orig_limit) assignment_out->data[var - 1] = model[i];
  }
  for (i = 0; i < original->len && satisfied; i++) {
    const CfIntVec* clause = &original->clauses[i];
    bool hit = false;
    for (j = 0; j < clause->len; j++) {
      int32_t lit = clause->data[j];
      int32_t var = cf_bf_lit_var(lit);
      int32_t v = 0;
      if (var >= 1 && var <= orig_limit) v = assignment_out->data[var - 1];
      if ((lit > 0 && v > 0) || (lit < 0 && v < 0)) {
        hit = true;
        break;
      }
    }
    if (!hit) satisfied = 0;
  }
  return satisfied;
}

/* ================= internal hash structures ================= */

static uint32_t cf_bf_mix32(uint32_t x) {
  x ^= x >> 16;
  x *= 0x7feb352dU;
  x ^= x >> 15;
  x *= 0x846ca68bU;
  x ^= x >> 16;
  return x;
}

static uint64_t cf_bf_mix64(uint64_t x) {
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdULL;
  x ^= x >> 33;
  x *= 0xc4ceb9fe1a85ec53ULL;
  x ^= x >> 33;
  return x;
}

/* --- per-literal partner set (open addressing; 0 empty sentinel is
 *     avoided by an explicit state array) --- */
typedef struct {
  int32_t lit;      /* the literal this set belongs to */
  int32_t* slots;   /* partner literals */
  uint8_t* state;   /* 0 empty, 1 full, 2 tombstone */
  size_t cap;       /* power of two */
  size_t len;       /* full slots */
  size_t used;      /* full + tombstone slots */
} CfBfLitSet;

static void cf_bf_litset_free(CfBfLitSet* s) {
  if (s == NULL) return;
  free(s->slots);
  free(s->state);
  free(s);
}

static bool cf_bf_litset_grow(CfBfLitSet* s, size_t new_cap) {
  int32_t* nslots = (int32_t*)cfp_calloc(new_cap, sizeof(int32_t));
  uint8_t* nstate = (uint8_t*)cfp_calloc(new_cap, sizeof(uint8_t));
  size_t i;
  if (nslots == NULL || nstate == NULL) {
    free(nslots);
    free(nstate);
    return false;
  }
  for (i = 0; i < s->cap; i++) {
    size_t at;
    if (s->state[i] != 1) continue;
    at = (size_t)cf_bf_mix32((uint32_t)s->slots[i] * 0x9e3779b1U) & (new_cap - 1);
    while (nstate[at] == 1) at = (at + 1) & (new_cap - 1);
    nstate[at] = 1;
    nslots[at] = s->slots[i];
  }
  free(s->slots);
  free(s->state);
  s->slots = nslots;
  s->state = nstate;
  s->cap = new_cap;
  s->used = s->len;
  return true;
}

/* Slot for `value`: existing full slot, else first tombstone/empty
 * when `insert`, else SIZE_MAX. */
static size_t cf_bf_litset_slot(const CfBfLitSet* s, int32_t value, bool insert) {
  size_t mask, at, tomb = SIZE_MAX;
  if (s->cap == 0) return SIZE_MAX;
  mask = s->cap - 1;
  at = (size_t)cf_bf_mix32((uint32_t)value * 0x9e3779b1U) & mask;
  for (;;) {
    uint8_t st = s->state[at];
    if (st == 1 && s->slots[at] == value) return at;
    if (st == 2 && tomb == SIZE_MAX) tomb = at;
    if (st == 0) return insert ? (tomb != SIZE_MAX ? tomb : at) : SIZE_MAX;
    at = (at + 1) & mask;
  }
}

static bool cf_bf_litset_contains(const CfBfLitSet* s, int32_t value) {
  return s != NULL && cf_bf_litset_slot(s, value, false) != SIZE_MAX;
}

static bool cf_bf_litset_insert(CfBfLitSet* s, int32_t value) {
  size_t at;
  if (cf_bf_litset_contains(s, value)) return true;
  if ((s->used + 1) * 10 > s->cap * 7) {
    size_t new_cap = s->cap;
    while ((s->len + 1) * 10 > new_cap * 7) new_cap *= 2;
    if (!cf_bf_litset_grow(s, new_cap)) return false;
  }
  at = cf_bf_litset_slot(s, value, true);
  if (at == SIZE_MAX) return false;
  if (s->state[at] == 0) s->used++;
  s->state[at] = 1;
  s->slots[at] = value;
  s->len++;
  return true;
}

static void cf_bf_litset_erase(CfBfLitSet* s, int32_t value) {
  size_t at;
  if (s == NULL) return;
  at = cf_bf_litset_slot(s, value, false);
  if (at == SIZE_MAX) return;
  s->state[at] = 2;
  s->len--;
}

/* --- literal -> partner-set map (creation order kept in sets[]) --- */
typedef struct {
  int32_t lit;
  CfBfLitSet* set;
  uint8_t state; /* 0 empty, 1 full, 2 tombstone (unused for adj) */
} CfBfAdjEntry;

typedef struct {
  CfBfAdjEntry* entries;
  size_t cap; /* power of two, 0 = unallocated */
  size_t used;
  CfBfLitSet** sets;
  size_t sets_len, sets_cap;
} CfBfAdjMap;

static void cf_bf_adjmap_free(CfBfAdjMap* m) {
  size_t i;
  for (i = 0; i < m->sets_len; i++) cf_bf_litset_free(m->sets[i]);
  free(m->sets);
  free(m->entries);
  memset(m, 0, sizeof(*m));
}

static bool cf_bf_adjmap_grow(CfBfAdjMap* m, size_t new_cap) {
  CfBfAdjEntry* next =
      (CfBfAdjEntry*)cfp_calloc(new_cap, sizeof(CfBfAdjEntry));
  size_t i;
  if (next == NULL) return false;
  for (i = 0; i < m->cap; i++) {
    size_t at;
    if (m->entries[i].state != 1) continue;
    at = (size_t)cf_bf_mix32((uint32_t)m->entries[i].lit * 0x85ebca6bU) &
         (new_cap - 1);
    while (next[at].state == 1) at = (at + 1) & (new_cap - 1);
    next[at] = m->entries[i];
  }
  free(m->entries);
  m->entries = next;
  m->cap = new_cap;
  return true;
}

static CfBfLitSet* cf_bf_adjmap_find(const CfBfAdjMap* m, int32_t lit) {
  size_t mask, at;
  if (m->cap == 0) return NULL;
  mask = m->cap - 1;
  at = (size_t)cf_bf_mix32((uint32_t)lit * 0x85ebca6bU) & mask;
  for (;;) {
    const CfBfAdjEntry* e = &m->entries[at];
    if (e->state == 0) return NULL;
    if (e->state == 1 && e->lit == lit) return e->set;
    at = (at + 1) & mask;
  }
}

static CfBfLitSet* cf_bf_adjmap_find_or_create(CfBfAdjMap* m, int32_t lit) {
  CfBfLitSet* set = cf_bf_adjmap_find(m, lit);
  size_t mask, at;
  if (set != NULL) return set;
  if (m->cap == 0 || (m->used + 1) * 10 > m->cap * 7) {
    size_t new_cap = m->cap != 0 ? m->cap : 64;
    while ((m->used + 1) * 10 > new_cap * 7) new_cap *= 2;
    if (!cf_bf_adjmap_grow(m, new_cap)) return NULL;
  }
  set = (CfBfLitSet*)cfp_calloc(1, sizeof(CfBfLitSet));
  if (set == NULL) return NULL;
  set->lit = lit;
  set->cap = 16;
  set->slots = (int32_t*)cfp_calloc(set->cap, sizeof(int32_t));
  set->state = (uint8_t*)cfp_calloc(set->cap, sizeof(uint8_t));
  if (set->slots == NULL || set->state == NULL) {
    cf_bf_litset_free(set);
    return NULL;
  }
  {
    void* next = cf_grow_bytes(m->sets, &m->sets_cap, m->sets_len + 1,
                                sizeof(CfBfLitSet*));
    if (next == NULL) {
      cf_bf_litset_free(set);
      return NULL;
    }
    m->sets = (CfBfLitSet**)next;
  }
  m->sets[m->sets_len++] = set;
  mask = m->cap - 1;
  at = (size_t)cf_bf_mix32((uint32_t)lit * 0x85ebca6bU) & mask;
  while (m->entries[at].state == 1) at = (at + 1) & mask;
  m->entries[at].lit = lit;
  m->entries[at].set = set;
  m->entries[at].state = 1;
  m->used++;
  return set;
}

/* --- uint64 key -> count map (live binary multiset; chain counts) --- */
typedef struct {
  uint64_t key;
  size_t count;
  uint8_t state; /* 0 empty, 1 full, 2 tombstone */
} CfBfU64Entry;

typedef struct {
  CfBfU64Entry* entries;
  size_t cap;
  size_t used; /* full + tombstone */
} CfBfU64Map;

static void cf_bf_u64map_free(CfBfU64Map* m) {
  free(m->entries);
  memset(m, 0, sizeof(*m));
}

static bool cf_bf_u64map_grow(CfBfU64Map* m, size_t new_cap) {
  CfBfU64Entry* next = (CfBfU64Entry*)cfp_calloc(new_cap, sizeof(CfBfU64Entry));
  size_t i, used = 0;
  if (next == NULL) return false;
  for (i = 0; i < m->cap; i++) {
    size_t at;
    if (m->entries[i].state != 1) continue;
    at = (size_t)cf_bf_mix64(m->entries[i].key + 0x9e3779b97f4a7c15ULL) &
         (new_cap - 1);
    while (next[at].state == 1) at = (at + 1) & (new_cap - 1);
    next[at] = m->entries[i];
    used++;
  }
  free(m->entries);
  m->entries = next;
  m->cap = new_cap;
  m->used = used;
  return true;
}

static bool cf_bf_u64map_get(const CfBfU64Map* m, uint64_t key, size_t* count) {
  size_t mask, at;
  if (m->cap == 0) return false;
  mask = m->cap - 1;
  at = (size_t)cf_bf_mix64(key + 0x9e3779b97f4a7c15ULL) & mask;
  for (;;) {
    const CfBfU64Entry* e = &m->entries[at];
    if (e->state == 0) return false;
    if (e->state == 1 && e->key == key) {
      if (count != NULL) *count = e->count;
      return true;
    }
    at = (at + 1) & mask;
  }
}

static bool cf_bf_u64map_inc(CfBfU64Map* m, uint64_t key) {
  size_t mask, at, tomb = SIZE_MAX;
  if (m->cap == 0 || (m->used + 1) * 10 > m->cap * 7) {
    size_t new_cap = m->cap != 0 ? m->cap : 64;
    while ((m->used + 1) * 10 > new_cap * 7) new_cap *= 2;
    /* Count live entries to size the grow correctly after tombstones. */
    if (!cf_bf_u64map_grow(m, new_cap)) return false;
  }
  mask = m->cap - 1;
  at = (size_t)cf_bf_mix64(key + 0x9e3779b97f4a7c15ULL) & mask;
  for (;;) {
    CfBfU64Entry* e = &m->entries[at];
    if (e->state == 1 && e->key == key) {
      e->count++;
      return true;
    }
    if (e->state == 2 && tomb == SIZE_MAX) tomb = at;
    if (e->state == 0) {
      size_t put = tomb != SIZE_MAX ? tomb : at;
      if (tomb == SIZE_MAX) m->used++;
      m->entries[put].key = key;
      m->entries[put].count = 1;
      m->entries[put].state = 1;
      return true;
    }
    at = (at + 1) & mask;
  }
}

static void cf_bf_u64map_dec(CfBfU64Map* m, uint64_t key) {
  size_t mask, at;
  if (m->cap == 0) return;
  mask = m->cap - 1;
  at = (size_t)cf_bf_mix64(key + 0x9e3779b97f4a7c15ULL) & mask;
  for (;;) {
    CfBfU64Entry* e = &m->entries[at];
    if (e->state == 0) return;
    if (e->state == 1 && e->key == key) {
      if (--e->count == 0) e->state = 2;
      return;
    }
    at = (at + 1) & mask;
  }
}

static bool cf_bf_u64map_clone(CfBfU64Map* dst, const CfBfU64Map* src) {
  memset(dst, 0, sizeof(*dst));
  if (src->cap == 0) return true;
  dst->entries =
      (CfBfU64Entry*)cfp_calloc(src->cap, sizeof(CfBfU64Entry));
  if (dst->entries == NULL) return false;
  memcpy(dst->entries, src->entries, src->cap * sizeof(CfBfU64Entry));
  dst->cap = src->cap;
  dst->used = src->used;
  return true;
}

static uint64_t cf_bf_edge_key(int32_t a, int32_t b) {
  if (b < a) {
    int32_t t = a;
    a = b;
    b = t;
  }
  return ((uint64_t)(uint32_t)a << 32) | (uint32_t)b;
}

static bool cf_bf_is_binary_edge(const CfIntVec* clause) {
  return clause->len == 2 && clause->data[0] != clause->data[1];
}

static bool cf_bf_intvec_contains(const CfIntVec* v, int32_t value) {
  size_t i;
  for (i = 0; i < v->len; i++)
    if (v->data[i] == value) return true;
  return false;
}

static bool cf_bf_intvec_assign(CfIntVec* dst, const CfIntVec* src) {
  CfIntVec_free(dst);
  if (src->len == 0) return true;
  if (!CfIntVec_reserve(dst, src->len)) return false;
  memcpy(dst->data, src->data, src->len * sizeof(int32_t));
  dst->len = src->len;
  return true;
}

static bool cf_bf_past_deadline(uint64_t deadline_ns, const bool* cancel) {
  if (cancel != NULL && *cancel) return true;
  return deadline_ns != 0 && cf_now_ns() >= deadline_ns;
}

typedef struct {
  int32_t lit;
  size_t degree;
} CfBfSchedPair;

static int cf_bf_sched_cmp(const void* a, const void* b) {
  const CfBfSchedPair* x = (const CfBfSchedPair*)a;
  const CfBfSchedPair* y = (const CfBfSchedPair*)b;
  if (x->degree != y->degree) return x->degree > y->degree ? -1 : 1;
  if (x->lit != y->lit) return x->lit < y->lit ? -1 : 1;
  return 0;
}

static int cf_bf_cmp_int32(const void* a, const void* b) {
  int32_t x = *(const int32_t*)a;
  int32_t y = *(const int32_t*)b;
  return (x > y) - (x < y);
}

/* ================= options / result ================= */

CfBinaryFactorOptions cf_binary_factor_options_default(void) {
  CfBinaryFactorOptions o;
  o.bound = 0;
  o.passes = 3;
  o.max_factors = 12;
  o.factors_original_only = true;
  o.min_degree_first = 2;
  o.neighbor_scan_budget = 0;
  return o;
}

void cf_binary_factor_result_init(CfBinaryFactorResult* r) {
  if (r != NULL) memset(r, 0, sizeof(*r));
}

void cf_binary_factor_result_free(CfBinaryFactorResult* r) {
  if (r == NULL) return;
  cf_cnf_formula_free(&r->transformed);
  memset(r, 0, sizeof(*r));
}

/* ================= analyze ================= */

bool cf_analyze_binary_factor(const CfCnfFormula* cnf, int32_t declared_variables,
                              const CfBinaryFactorOptions* options_in,
                              uint64_t deadline_ns, const bool* cancel,
                              CfBinaryFactorResult* result) {
  CfBinaryFactorOptions options;
  uint64_t started_ns;
  CfBfAdjMap adj;
  CfBfU64Map final_bin;
  CfBfU64Map counts;
  CfCnfFormula added;
  CfIntVec chain, quotients, best_chain, best_quotients, survivors;
  CfBfSchedPair* schedule = NULL;
  size_t schedule_len = 0, schedule_cap = 0;
  size_t binary_edges = 0, binary_clause_count = 0, clauses_seen = 0;
  int32_t orig_maxvar;
  int32_t next_var;
  size_t pass_budget;
  int passes, max_factors, min_degree_first;
  size_t i;
  int pass;
  bool ok = true;

  if (cnf == NULL || result == NULL) return false;
  cf_cnf_formula_free(&result->transformed);
  memset(result, 0, sizeof(*result));
  started_ns = cf_now_ns();
  options = options_in != NULL ? *options_in : cf_binary_factor_options_default();
  passes = options.passes > 0 ? options.passes : 0;
  max_factors = options.max_factors > 0 ? options.max_factors : 0;
  min_degree_first = options.min_degree_first > 0 ? options.min_degree_first : 0;

  memset(&adj, 0, sizeof(adj));
  memset(&final_bin, 0, sizeof(final_bin));
  memset(&counts, 0, sizeof(counts));
  memset(&added, 0, sizeof(added));
  memset(&chain, 0, sizeof(chain));
  memset(&quotients, 0, sizeof(quotients));
  memset(&best_chain, 0, sizeof(best_chain));
  memset(&best_quotients, 0, sizeof(best_quotients));
  memset(&survivors, 0, sizeof(survivors));

  result->clauses_before = cnf->len;
  result->transformed_vars = declared_variables < 0 ? 0 : declared_variables;
  orig_maxvar = result->transformed_vars;

  /* Setup: binary adjacency + live multiset over the input. */
  for (i = 0; i < cnf->len; i++) {
    const CfIntVec* clause = &cnf->clauses[i];
    size_t j;
    if ((++clauses_seen & 1023) == 0 &&
        cf_bf_past_deadline(deadline_ns, cancel)) {
      /* Setup bail: adjacency incomplete, transformed stays empty. */
      result->clauses_after = result->clauses_before;
      result->deadline_exceeded = true;
      result->binary_before = binary_clause_count;
      result->binary_after = binary_clause_count;
      result->seconds =
          (double)(cf_now_ns() - started_ns) / 1000000000.0;
      goto cleanup;
    }
    if (clause->len == 2) binary_clause_count++;
    for (j = 0; j < clause->len; j++) {
      int32_t v = cf_bf_lit_var(clause->data[j]);
      if (v > orig_maxvar) orig_maxvar = v;
    }
    if (cf_bf_is_binary_edge(clause)) {
      CfBfLitSet* sa = cf_bf_adjmap_find_or_create(&adj, clause->data[0]);
      CfBfLitSet* sb = cf_bf_adjmap_find_or_create(&adj, clause->data[1]);
      binary_edges++;
      if (sa == NULL || sb == NULL || !cf_bf_litset_insert(sa, clause->data[1]) ||
          !cf_bf_litset_insert(sb, clause->data[0]) ||
          !cf_bf_u64map_inc(&final_bin,
                             cf_bf_edge_key(clause->data[0], clause->data[1])))
        goto oom;
    }
  }
  result->binary_before = binary_clause_count;

  pass_budget = options.neighbor_scan_budget != 0
                    ? options.neighbor_scan_budget
                    : (20 * binary_edges > 2000000 ? 20 * binary_edges : 2000000);
  next_var = orig_maxvar;

  for (pass = 0; pass < passes; pass++) {
    size_t applied_this_pass = 0;
    size_t scans = 0;
    size_t schedule_seen = 0;
    bool schedule_deadline = false;
    bool pass_aborted = false;
    size_t si;

    if (cf_bf_past_deadline(deadline_ns, cancel)) {
      result->deadline_exceeded = true;
      break;
    }
    schedule_len = 0;
    for (si = 0; si < adj.sets_len; si++) {
      CfBfLitSet* set = adj.sets[si];
      if ((++schedule_seen & 1023) == 0 &&
          cf_bf_past_deadline(deadline_ns, cancel)) {
        result->deadline_exceeded = true;
        schedule_deadline = true;
        break;
      }
      if (set->len >= (size_t)min_degree_first) {
        void* next = cf_grow_bytes(schedule, &schedule_cap, schedule_len + 1,
                                    sizeof(CfBfSchedPair));
        if (next == NULL) goto oom;
        schedule = (CfBfSchedPair*)next;
        schedule[schedule_len].lit = set->lit;
        schedule[schedule_len].degree = set->len;
        schedule_len++;
      }
    }
    if (schedule_deadline) break;
    if (schedule_len > 1)
      qsort(schedule, schedule_len, sizeof(CfBfSchedPair), cf_bf_sched_cmp);
    if (cf_bf_past_deadline(deadline_ns, cancel)) {
      result->deadline_exceeded = true;
      break;
    }

    for (si = 0; si < schedule_len; si++) {
      int32_t f0 = schedule[si].lit;
      CfBfLitSet* f0set;
      bool have_best = false;
      int64_t best_reduction = 0;
      size_t ci;

      if (cf_bf_past_deadline(deadline_ns, cancel)) {
        result->deadline_exceeded = true;
        break;
      }
      if (pass_aborted) break;
      if (scans > pass_budget) {
        result->budget_exhausted = true;
        break;
      }
      if (options.factors_original_only &&
          cf_bf_lit_var(f0) > orig_maxvar)
        continue;
      f0set = cf_bf_adjmap_find(&adj, f0);
      if (f0set == NULL || f0set->len < 2) continue;

      chain.len = 0;
      quotients.len = 0;
      best_chain.len = 0;
      best_quotients.len = 0;
      if (!CfIntVec_push(&chain, f0)) goto oom;
      for (ci = 0; ci < f0set->cap; ci++) {
        if (f0set->state[ci] == 1 &&
            !CfIntVec_push(&quotients, f0set->slots[ci]))
          goto oom;
      }

      while ((int)chain.len < max_factors) {
        bool aborted = false, deadline_hit = false, oom_iter = false;
        bool counts_empty;
        int32_t nxt_best = 0;
        size_t best_count = 0, best_degree = 0;
        bool have_candidate = false;
        size_t qi, ei;

        memset(&counts, 0, sizeof(counts));
        for (qi = 0; qi < quotients.len && !aborted; qi++) {
          CfBfLitSet* qset = cf_bf_adjmap_find(&adj, quotients.data[qi]);
          size_t ni;
          if (qset == NULL) continue;
          for (ni = 0; ni < qset->cap; ni++) {
            int32_t nxt;
            if (qset->state[ni] != 1) continue;
            nxt = qset->slots[ni];
            if (++scans > pass_budget) {
              aborted = true;
              break;
            }
            if ((scans & 1023) == 0 &&
                cf_bf_past_deadline(deadline_ns, cancel)) {
              aborted = true;
              deadline_hit = true;
              break;
            }
            if (cf_bf_intvec_contains(&chain, nxt)) continue;
            if (options.factors_original_only &&
                cf_bf_lit_var(nxt) > orig_maxvar)
              continue;
            if (!cf_bf_u64map_inc(&counts, (uint64_t)(uint32_t)nxt)) {
              oom_iter = true;
              break;
            }
          }
        }
        counts_empty = counts.cap == 0 || counts.used == 0;
        if (!aborted && !oom_iter) {
          for (ei = 0; ei < counts.cap; ei++) {
            const CfBfU64Entry* e = &counts.entries[ei];
            int32_t candidate;
            CfBfLitSet* cset;
            size_t degree;
            if (e->state != 1) continue;
            candidate = (int32_t)(uint32_t)e->key;
            cset = cf_bf_adjmap_find(&adj, candidate);
            degree = cset != NULL ? cset->len : 0;
            if (!have_candidate || e->count > best_count ||
                (e->count == best_count &&
                 (degree > best_degree ||
                  (degree == best_degree && candidate < nxt_best)))) {
              nxt_best = candidate;
              best_count = e->count;
              best_degree = degree;
              have_candidate = true;
            }
          }
        }
        cf_bf_u64map_free(&counts);
        if (oom_iter) goto oom;
        if (aborted) {
          if (deadline_hit)
            result->deadline_exceeded = true;
          else
            result->budget_exhausted = true;
          pass_aborted = true;
          break;
        }
        if (counts_empty) break;
        if (best_count < 2) break;
        survivors.len = 0;
        for (qi = 0; qi < quotients.len; qi++) {
          CfBfLitSet* qset = cf_bf_adjmap_find(&adj, quotients.data[qi]);
          if (qset != NULL && cf_bf_litset_contains(qset, nxt_best)) {
            if (!CfIntVec_push(&survivors, quotients.data[qi])) goto oom;
          }
        }
        CfIntVec_free(&quotients);
        quotients = survivors;
        memset(&survivors, 0, sizeof(survivors));
        if (!CfIntVec_push(&chain, nxt_best)) goto oom;
        {
          int64_t k = (int64_t)chain.len;
          int64_t m = (int64_t)quotients.len;
          int64_t reduction = (k - 1) * m - k;
          if (!have_best || reduction > best_reduction) {
            have_best = true;
            best_reduction = reduction;
            if (!cf_bf_intvec_assign(&best_chain, &chain) ||
                !cf_bf_intvec_assign(&best_quotients, &quotients))
              goto oom;
          }
        }
      }
      if (pass_aborted) break;
      if (!have_best || best_reduction <= options.bound) continue;

      if (best_quotients.len > 1)
        qsort(best_quotients.data, best_quotients.len, sizeof(int32_t),
              cf_bf_cmp_int32);
      {
        bool complete = true;
        size_t fi, qi2;
        int32_t e;
        for (fi = 0; fi < best_chain.len && complete; fi++) {
          CfBfLitSet* fset = cf_bf_adjmap_find(&adj, best_chain.data[fi]);
          if (fset == NULL) {
            complete = false;
            break;
          }
          for (qi2 = 0; qi2 < best_quotients.len; qi2++) {
            if (!cf_bf_litset_contains(fset, best_quotients.data[qi2])) {
              complete = false;
              break;
            }
          }
        }
        if (!complete) continue;
        if (next_var >= INT32_MAX) continue; /* degenerate; no fresh id */
        e = ++next_var;
        for (fi = 0; fi < best_chain.len; fi++) {
          for (qi2 = 0; qi2 < best_quotients.len; qi2++) {
            int32_t f = best_chain.data[fi];
            int32_t q = best_quotients.data[qi2];
            CfBfLitSet* sf = cf_bf_adjmap_find(&adj, f);
            CfBfLitSet* sq = cf_bf_adjmap_find(&adj, q);
            cf_bf_litset_erase(sf, q);
            cf_bf_litset_erase(sq, f);
            cf_bf_u64map_dec(&final_bin, cf_bf_edge_key(f, q));
          }
        }
        for (fi = 0; fi < best_chain.len; fi++) {
          int32_t f = best_chain.data[fi];
          int32_t pair_lits[2];
          CfBfLitSet* se = cf_bf_adjmap_find_or_create(&adj, e);
          CfBfLitSet* sf = cf_bf_adjmap_find_or_create(&adj, f);
          pair_lits[0] = e;
          pair_lits[1] = f;
          if (se == NULL || sf == NULL ||
              !cf_cnf_formula_push(&added, pair_lits, 2) ||
              !cf_bf_litset_insert(se, f) || !cf_bf_litset_insert(sf, e) ||
              !cf_bf_u64map_inc(&final_bin, cf_bf_edge_key(e, f)))
            goto oom;
        }
        for (qi2 = 0; qi2 < best_quotients.len; qi2++) {
          int32_t q = best_quotients.data[qi2];
          int32_t pair_lits[2];
          CfBfLitSet* sne = cf_bf_adjmap_find_or_create(&adj, -e);
          CfBfLitSet* sq = cf_bf_adjmap_find_or_create(&adj, q);
          pair_lits[0] = -e;
          pair_lits[1] = q;
          if (sne == NULL || sq == NULL ||
              !cf_cnf_formula_push(&added, pair_lits, 2) ||
              !cf_bf_litset_insert(sne, q) || !cf_bf_litset_insert(sq, -e) ||
              !cf_bf_u64map_inc(&final_bin, cf_bf_edge_key(-e, q)))
            goto oom;
        }
        result->applications++;
        applied_this_pass++;
      }
    }
    if (result->deadline_exceeded) break;
    if (applied_this_pass == 0) break;
  }

  result->aux_vars = (size_t)(next_var - orig_maxvar);
  result->has_transform = result->aux_vars > 0;
  result->transformed_vars = next_var;
  if (result->deadline_exceeded || result->aux_vars == 0) {
    if (result->deadline_exceeded) {
      result->aux_vars = 0;
      result->applications = 0;
      result->has_transform = false;
      result->transformed_vars = orig_maxvar;
    }
    result->binary_after = result->binary_before;
    result->clauses_after = result->clauses_before;
    if (!result->deadline_exceeded) {
      if (!cf_cnf_formula_clone(&result->transformed, cnf)) goto oom;
    }
    result->seconds = (double)(cf_now_ns() - started_ns) / 1000000000.0;
    goto cleanup;
  }

  /* Rebuild from the live multiset: original clauses in order minus
   * removed binary edges (one live copy each), then added clauses in
   * application order, likewise gated on the live multiset. */
  {
    CfBfU64Map remaining;
    CfCnfFormula out;
    bool bail = false;
    size_t emitted = 0;
    memset(&remaining, 0, sizeof(remaining));
    memset(&out, 0, sizeof(out));
    if (cf_bf_past_deadline(deadline_ns, cancel)) bail = true;
    if (!bail && !cf_bf_u64map_clone(&remaining, &final_bin)) {
      cf_bf_u64map_free(&remaining);
      goto oom;
    }
    if (!bail && cf_bf_past_deadline(deadline_ns, cancel)) bail = true;
    for (i = 0; i < cnf->len && !bail; i++) {
      const CfIntVec* clause = &cnf->clauses[i];
      if ((++emitted & 1023) == 0 && cf_bf_past_deadline(deadline_ns, cancel)) {
        bail = true;
        break;
      }
      if (cf_bf_is_binary_edge(clause)) {
        size_t left;
        uint64_t key = cf_bf_edge_key(clause->data[0], clause->data[1]);
        if (!cf_bf_u64map_get(&remaining, key, &left) || left == 0) continue;
        cf_bf_u64map_dec(&remaining, key);
        if (!cf_cnf_formula_push(&out, clause->data, clause->len)) {
          cf_bf_u64map_free(&remaining);
          cf_cnf_formula_free(&out);
          goto oom;
        }
      } else {
        if (!cf_cnf_formula_push(&out, clause->data, clause->len)) {
          cf_bf_u64map_free(&remaining);
          cf_cnf_formula_free(&out);
          goto oom;
        }
      }
    }
    for (i = 0; i < added.len && !bail; i++) {
      const CfIntVec* clause = &added.clauses[i];
      size_t left;
      uint64_t key;
      if ((++emitted & 1023) == 0 && cf_bf_past_deadline(deadline_ns, cancel)) {
        bail = true;
        break;
      }
      key = cf_bf_edge_key(clause->data[0], clause->data[1]);
      if (!cf_bf_u64map_get(&remaining, key, &left) || left == 0) continue;
      cf_bf_u64map_dec(&remaining, key);
      if (!cf_cnf_formula_push(&out, clause->data, clause->len)) {
        cf_bf_u64map_free(&remaining);
        cf_cnf_formula_free(&out);
        goto oom;
      }
    }
    cf_bf_u64map_free(&remaining);
    if (bail) {
      cf_cnf_formula_free(&out);
      result->deadline_exceeded = true;
      result->aux_vars = 0;
      result->applications = 0;
      result->has_transform = false;
      result->transformed_vars = orig_maxvar;
      result->binary_after = result->binary_before;
      result->clauses_after = result->clauses_before;
      result->seconds = (double)(cf_now_ns() - started_ns) / 1000000000.0;
      goto cleanup;
    }
    result->binary_after = 0;
    for (i = 0; i < out.len; i++)
      if (out.clauses[i].len == 2) result->binary_after++;
    result->clauses_after = out.len;
    result->transformed = out;
    memset(&out, 0, sizeof(out));
    result->seconds = (double)(cf_now_ns() - started_ns) / 1000000000.0;
    goto cleanup;
  }

oom:
  ok = false;
  result->seconds = (double)(cf_now_ns() - started_ns) / 1000000000.0;
cleanup:
  cf_bf_adjmap_free(&adj);
  cf_bf_u64map_free(&final_bin);
  cf_bf_u64map_free(&counts);
  cf_cnf_formula_free(&added);
  CfIntVec_free(&chain);
  CfIntVec_free(&quotients);
  CfIntVec_free(&best_chain);
  CfIntVec_free(&best_quotients);
  CfIntVec_free(&survivors);
  free(schedule);
  return ok;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
