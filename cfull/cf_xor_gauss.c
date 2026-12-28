/* cf_xor_gauss.c - transliteration of cdcl/xor_gauss.cpp excluding
 * the pair-feature section (:500-915 + wrapper :2549, already landed
 * as cf_feature_transform.c): detector deadline + dense GF(2) matrix
 * cap (:42-122), primitive-affine kernel/detection (:140-498),
 * prim proof builder machinery (:918-2008), derived equations
 * (:2014-2115), analyze_xor_gauss_impl window+prim eliminations
 * (:2123-2493), append_equations_as_clauses (:2508), prim/super
 * builders (:2557-2992), Tier-C builder (:2999-3231).
 *
 * Checker self-checks: upstream calls check_lrup_steps / check_lrup
 * / check_gf2_dep in-process. The C checker TUs are compiled into
 * cfull_lib directly (the cf_lrup_log.c precedent in
 * cfull/CMakeLists.txt): cf_gf2dep.c under its own names (no other
 * cfull_lib/synth TU provides them; cfcert_lib is never co-linked
 * with cfull_lib) plus the cf_cnf_* link providers at the bottom of
 * this file (cf_cnf.c itself cannot join cfull_lib: it defines the
 * cfp_* allocator globals cf_solver.c also defines). cf_lrup.c is
 * compiled with every exported symbol renamed (cf_xgchk_*; see
 * COMPILE_DEFINITIONS in cfull/CMakeLists.txt) so its copy here can
 * never collide with csynth's directly-compiled cf_lrup.c copy in
 * the root synsat_synth_c binary, which links cfull_lib. The
 * producer elimination (dense bitset) is cfull-side code below and
 * shares nothing with the sparse cf_gf2dep checker (cert R5).
 *
 * Determinism notes vs upstream unordered_map originals: column
 * order is first-appearance in both (explicit column vectors here,
 * map insertion counters upstream); group/record order is
 * insertion order; std::map-ordered iterations (tierc prim cited
 * masks, huffman contents sets) are reproduced with sorted vectors
 * or explicit sorts. All deterministic outputs (counts, GE
 * counters, rank, dependency choices where order is specified)
 * match; hash-slot order is never iterated for output.
 */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include "cf_xor_gauss.h"

#include <limits.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "cf_solver.h" /* cf_now_ns */

/* Renamed cf_lrup checker declarations (see header comment). */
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
#include "cf_dimacs.h"

/* ---- small helpers ---- */
static int32_t cf_xg_lit_var(int32_t lit) {
  if (lit == INT32_MIN) return INT32_MAX;
  return lit < 0 ? -lit : lit;
}

static int cf_xg_cmp_i32(const void* a, const void* b) {
  const int32_t x = *(const int32_t*)a;
  const int32_t y = *(const int32_t*)b;
  return (x > y) - (x < y);
}

static void cf_xg_set_failure(char* buf, size_t cap, const char* msg) {
  if (buf == NULL || cap == 0) return;
  snprintf(buf, cap, "%s", msg != NULL ? msg : "");
}

static void cf_xg_set_failuref(char* buf, size_t cap, const char* fmt, ...) {
  va_list ap;
  if (buf == NULL || cap == 0) return;
  va_start(ap, fmt);
  vsnprintf(buf, cap, fmt, ap);
  va_end(ap);
}

static bool cf_xg_past_deadline(uint64_t deadline_ns, const bool* cancel) {
  if (cancel != NULL && *cancel) return true;
  return deadline_ns != 0 && cf_now_ns() >= deadline_ns;
}

static int cf_xg_popcount64(uint64_t x) {
  x = x - ((x >> 1) & 0x5555555555555555ULL);
  x = (x & 0x3333333333333333ULL) + ((x >> 2) & 0x3333333333333333ULL);
  x = (x + (x >> 4)) & 0x0F0F0F0F0F0F0F0FULL;
  return (int)((x * 0x0101010101010101ULL) >> 56);
}

static int cf_xg_parity64(uint64_t x) { return cf_xg_popcount64(x) & 1; }

static int cf_xg_highest_bit(int v) { /* v > 0 */
  int p = 0;
  while ((v >>= 1) != 0) ++p;
  return p;
}

static uint64_t cf_xg_hash64(uint64_t x) {
  x += 0x9e3779b97f4a7c15ULL;
  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
  x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
  return x ^ (x >> 31);
}

/* ---- dense GF(2) matrix cap (xor_gauss.cpp:61-122) ---- */
static char* cf_xg_env_dup(const char* name) {
#if defined(_WIN32)
  char* value = NULL;
  size_t size = 0;
  if (_dupenv_s(&value, &size, name) != 0 || value == NULL) return NULL;
  (void)size;
  return value;
#else
  const char* value = getenv(name);
  char* copy;
  size_t len;
  if (value == NULL) return NULL;
  len = strlen(value) + 1;
  copy = (char*)malloc(len);
  if (copy != NULL) memcpy(copy, value, len);
  return copy;
#endif
}

static size_t cf_xg_matrix_max_bytes(void) {
  char* text = cf_xg_env_dup("SYNSAT_GF2_MATRIX_MAX_BYTES");
  size_t result = (size_t)1 << 30;
  if (text != NULL && text[0] != '\0') {
    char* end = NULL;
    unsigned long long value = strtoull(text, &end, 10);
    if (end != text && *end == '\0' && value > 0 &&
        value <= (unsigned long long)(SIZE_MAX / 4)) {
      result = (size_t)value;
    }
  }
  free(text);
  return result;
}

static size_t cf_xg_saturating_mul(size_t a, size_t b) {
  if (b != 0 && a > SIZE_MAX / b) return SIZE_MAX;
  return a * b;
}

/* True (with one log line) when a rows x words matrix would exceed
 * the cap; division form is overflow-safe (upstream). */
static bool cf_xg_matrix_skip_logged(const char* site, size_t rows,
                                     size_t cols) {
  const size_t words = (cols + 63) / 64;
  size_t cap, max_words, estimated;
  if (rows == 0 || words == 0) return false;
  cap = cf_xg_matrix_max_bytes();
  max_words = cap / sizeof(uint64_t);
  if (rows <= max_words / words) return false;
  estimated =
      cf_xg_saturating_mul(cf_xg_saturating_mul(rows, words), sizeof(uint64_t));
  fprintf(stderr,
          "c xor-gauss gf2 matrix cap: %s skipped (rows=%zu cols=%zu "
          "estimated_bytes=%zu cap_bytes=%zu; GF(2) step reports "
          "unavailable)\n",
          site, rows, cols, estimated, cap);
  return true;
}

/* ---- string buffer (certificate rendering) ---- */
typedef struct {
  char* data;
  size_t len;
  size_t cap;
} CfXgStrBuf;

static bool cf_xg_strbuf_appendn(CfXgStrBuf* b, const char* text, size_t n) {
  if (b->len + n + 1 > b->cap) {
    size_t cap = b->cap != 0 ? b->cap : 256;
    char* next;
    while (cap < b->len + n + 1) {
      if (cap > SIZE_MAX / 2) return false;
      cap *= 2;
    }
    next = (char*)cfp_realloc(b->data, cap);
    if (next == NULL) return false;
    b->data = next;
    b->cap = cap;
  }
  memcpy(b->data + b->len, text, n);
  b->len += n;
  b->data[b->len] = '\0';
  return true;
}

static bool cf_xg_strbuf_append(CfXgStrBuf* b, const char* text) {
  return cf_xg_strbuf_appendn(b, text, strlen(text));
}

static bool cf_xg_strbuf_append_ll(CfXgStrBuf* b, long long value) {
  char tmp[32];
  snprintf(tmp, sizeof(tmp), "%lld", value);
  return cf_xg_strbuf_append(b, tmp);
}

static void cf_xg_strbuf_free(CfXgStrBuf* b) {
  free(b->data);
  b->data = NULL;
  b->len = 0;
  b->cap = 0;
}

/* ---- CfXorEquationVec ---- */
void cf_xor_equation_vec_init(CfXorEquationVec* v) {
  memset(v, 0, sizeof(*v));
}

void cf_xor_equation_vec_free(CfXorEquationVec* v) {
  size_t i;
  for (i = 0; i < v->len; i++) CfIntVec_free(&v->data[i].vars);
  free(v->data);
  v->data = NULL;
  v->len = 0;
  v->cap = 0;
}

static bool cf_xor_equation_vec_push(CfXorEquationVec* v, CfXorEquation eq) {
  void* next = cf_grow_bytes(v->data, &v->cap, v->len + 1, sizeof(CfXorEquation));
  if (next == NULL) return false;
  v->data = (CfXorEquation*)next;
  v->data[v->len++] = eq;
  return true;
}

/* ---- result structs ---- */
void cf_xor_gauss_result_init(CfXorGaussResult* r) {
  memset(r, 0, sizeof(*r));
  cf_xor_equation_vec_init(&r->derived_equations);
}

void cf_xor_gauss_result_free(CfXorGaussResult* r) {
  cf_xor_equation_vec_free(&r->derived_equations);
}

void cf_xor_gauss_prim_proof_result_init(CfXorGaussPrimProofResult* r) {
  memset(r, 0, sizeof(*r));
}

void cf_xor_gauss_prim_proof_result_free(CfXorGaussPrimProofResult* r) {
  if (r->proof_log != NULL) {
    cf_lrup_log_free((CfLrupLog*)r->proof_log);
    free(r->proof_log);
    r->proof_log = NULL;
  }
}

void cf_xor_gauss_super_proof_result_init(CfXorGaussSuperProofResult* r) {
  memset(r, 0, sizeof(*r));
}

void cf_xor_gauss_super_proof_result_free(CfXorGaussSuperProofResult* r) {
  free(r->text);
  r->text = NULL;
  r->text_len = 0;
}

void cf_gf2_tierc_result_init(CfGf2TierCResult* r) { memset(r, 0, sizeof(*r)); }

void cf_gf2_tierc_result_free(CfGf2TierCResult* r) {
  free(r->text);
  r->text = NULL;
  r->text_len = 0;
}

CfXorGaussProofOptions cf_xor_gauss_proof_options_default(void) {
  CfXorGaussProofOptions o;
  o.max_provenance_per_row = 16384;
  o.max_provenance_work = 20000000;
  o.max_saturation_clauses = 4096;
  o.max_saturation_pair_checks = 2000000;
  o.max_union_width = 20;
  o.max_union_preflight = 1000000;
  o.max_resolvents = 1000000;
  o.max_literal_occurrences = 10000000;
  o.deadline_ns = 0;
  return o;
}

/* ---- open-addressing u64 -> int32 map (column maps) ---- */
typedef struct {
  uint64_t* keys;
  int32_t* vals;
  unsigned char* used;
  size_t cap;
  size_t len;
} CfXgU64Map;

static void cf_xg_u64map_init(CfXgU64Map* m) { memset(m, 0, sizeof(*m)); }

static void cf_xg_u64map_free(CfXgU64Map* m) {
  free(m->keys);
  free(m->vals);
  free(m->used);
  memset(m, 0, sizeof(*m));
}

static bool cf_xg_u64map_grow(CfXgU64Map* m, size_t newcap) {
  uint64_t* nkeys = (uint64_t*)cfp_calloc(newcap, sizeof(uint64_t));
  int32_t* nvals = (int32_t*)cfp_calloc(newcap, sizeof(int32_t));
  unsigned char* nused = (unsigned char*)cfp_calloc(newcap, sizeof(unsigned char));
  size_t i;
  if (nkeys == NULL || nvals == NULL || nused == NULL) {
    free(nkeys);
    free(nvals);
    free(nused);
    return false;
  }
  for (i = 0; i < m->cap; i++) {
    size_t slot;
    if (!m->used[i]) continue;
    slot = (size_t)cf_xg_hash64(m->keys[i]) & (newcap - 1);
    while (nused[slot]) slot = (slot + 1) & (newcap - 1);
    nused[slot] = 1;
    nkeys[slot] = m->keys[i];
    nvals[slot] = m->vals[i];
  }
  free(m->keys);
  free(m->vals);
  free(m->used);
  m->keys = nkeys;
  m->vals = nvals;
  m->used = nused;
  m->cap = newcap;
  return true;
}

static bool cf_xg_u64map_get(const CfXgU64Map* m, uint64_t key, int32_t* out) {
  size_t slot;
  if (m->cap == 0) return false;
  slot = (size_t)cf_xg_hash64(key) & (m->cap - 1);
  while (m->used[slot]) {
    if (m->keys[slot] == key) {
      *out = m->vals[slot];
      return true;
    }
    slot = (slot + 1) & (m->cap - 1);
  }
  return false;
}

/* unordered_map::try_emplace(value = current size) analogue used
 * for first-appearance column assignment. */
static bool cf_xg_u64map_column_for(CfXgU64Map* m, uint64_t key, int32_t* out) {
  size_t slot;
  if (cf_xg_u64map_get(m, key, out)) return true;
  if (m->cap == 0 || (m->len + 1) * 10 > m->cap * 7) {
    if (!cf_xg_u64map_grow(m, m->cap != 0 ? m->cap * 2 : 16)) return false;
  }
  slot = (size_t)cf_xg_hash64(key) & (m->cap - 1);
  while (m->used[slot]) slot = (slot + 1) & (m->cap - 1);
  m->used[slot] = 1;
  m->keys[slot] = key;
  m->vals[slot] = (int32_t)m->len;
  *out = (int32_t)m->len;
  m->len++;
  return true;
}

/* ---- open-addressing proof-clause -> int32 map ---- */
typedef struct {
  CfIntVec* keys;
  int32_t* vals;
  unsigned char* used;
  size_t cap;
  size_t len;
} CfXgClauseMap;

static void cf_xg_clausemap_init(CfXgClauseMap* m) { memset(m, 0, sizeof(*m)); }

static void cf_xg_clausemap_free(CfXgClauseMap* m) {
  size_t i;
  for (i = 0; i < m->cap; i++)
    if (m->used != NULL && m->used[i]) CfIntVec_free(&m->keys[i]);
  free(m->keys);
  free(m->vals);
  free(m->used);
  memset(m, 0, sizeof(*m));
}

static uint64_t cf_xg_clause_hash(const CfIntVec* c) {
  uint64_t h = 1469598103934665603ULL;
  size_t i;
  for (i = 0; i < c->len; i++) {
    h ^= (uint64_t)(uint32_t)c->data[i];
    h *= 1099511628211ULL;
  }
  h ^= (uint64_t)(c->len + 1) * 1099511628211ULL;
  return h;
}

static bool cf_xg_clause_equal(const CfIntVec* a, const CfIntVec* b) {
  return a->len == b->len &&
         (a->len == 0 ||
          memcmp(a->data, b->data, a->len * sizeof(int32_t)) == 0);
}

static bool cf_xg_clausemap_grow(CfXgClauseMap* m, size_t newcap) {
  CfIntVec* nkeys = (CfIntVec*)cfp_calloc(newcap, sizeof(CfIntVec));
  int32_t* nvals = (int32_t*)cfp_calloc(newcap, sizeof(int32_t));
  unsigned char* nused = (unsigned char*)cfp_calloc(newcap, sizeof(unsigned char));
  size_t i;
  if (nkeys == NULL || nvals == NULL || nused == NULL) {
    free(nkeys);
    free(nvals);
    free(nused);
    return false;
  }
  for (i = 0; i < m->cap; i++) {
    size_t slot;
    if (!m->used[i]) continue;
    slot = (size_t)cf_xg_clause_hash(&m->keys[i]) & (newcap - 1);
    while (nused[slot]) slot = (slot + 1) & (newcap - 1);
    nused[slot] = 1;
    nkeys[slot] = m->keys[i];
    nvals[slot] = m->vals[i];
  }
  free(m->keys);
  free(m->vals);
  free(m->used);
  m->keys = nkeys;
  m->vals = nvals;
  m->used = nused;
  m->cap = newcap;
  return true;
}

static bool cf_xg_clausemap_get(const CfXgClauseMap* m, const CfIntVec* key,
                                int32_t* out) {
  size_t slot;
  if (m->cap == 0) return false;
  slot = (size_t)cf_xg_clause_hash(key) & (m->cap - 1);
  while (m->used[slot]) {
    if (cf_xg_clause_equal(&m->keys[slot], key)) {
      *out = m->vals[slot];
      return true;
    }
    slot = (slot + 1) & (m->cap - 1);
  }
  return false;
}

/* map.emplace analogue: inserts only when absent; *out receives the
 * stored value either way. */
static bool cf_xg_clausemap_emplace(CfXgClauseMap* m, const CfIntVec* key,
                                    int32_t value, int32_t* out) {
  size_t slot;
  if (cf_xg_clausemap_get(m, key, out)) return true;
  if (m->cap == 0 || (m->len + 1) * 10 > m->cap * 7) {
    if (!cf_xg_clausemap_grow(m, m->cap != 0 ? m->cap * 2 : 16)) return false;
  }
  slot = (size_t)cf_xg_clause_hash(key) & (m->cap - 1);
  while (m->used[slot]) slot = (slot + 1) & (m->cap - 1);
  memset(&m->keys[slot], 0, sizeof(CfIntVec));
  if (key->len > 0) {
    if (!CfIntVec_reserve(&m->keys[slot], key->len)) return false;
    memcpy(m->keys[slot].data, key->data, key->len * sizeof(int32_t));
    m->keys[slot].len = key->len;
  }
  m->used[slot] = 1;
  m->vals[slot] = value;
  m->len++;
  *out = value;
  return true;
}

/* ---- open-addressing u64vec (clause-index list) set ---- */
typedef struct {
  CfU64Vec* keys;
  unsigned char* used;
  size_t cap;
  size_t len;
} CfXgIdxSet;

static void cf_xg_idxset_init(CfXgIdxSet* s) { memset(s, 0, sizeof(*s)); }

static void cf_xg_idxset_free(CfXgIdxSet* s) {
  size_t i;
  for (i = 0; i < s->cap; i++)
    if (s->used != NULL && s->used[i]) CfU64Vec_free(&s->keys[i]);
  free(s->keys);
  free(s->used);
  memset(s, 0, sizeof(*s));
}

static uint64_t cf_xg_idx_hash(const CfU64Vec* c) {
  uint64_t h = 1469598103934665603ULL;
  size_t i;
  for (i = 0; i < c->len; i++) {
    h ^= cf_xg_hash64(c->data[i]);
    h *= 1099511628211ULL;
  }
  h ^= (uint64_t)(c->len + 1) * 1099511628211ULL;
  return h;
}

static bool cf_xg_idx_equal(const CfU64Vec* a, const CfU64Vec* b) {
  return a->len == b->len &&
         (a->len == 0 || memcmp(a->data, b->data, a->len * sizeof(uint64_t)) == 0);
}

static bool cf_xg_idxset_grow(CfXgIdxSet* s, size_t newcap) {
  CfU64Vec* nkeys = (CfU64Vec*)cfp_calloc(newcap, sizeof(CfU64Vec));
  unsigned char* nused = (unsigned char*)cfp_calloc(newcap, sizeof(unsigned char));
  size_t i;
  if (nkeys == NULL || nused == NULL) {
    free(nkeys);
    free(nused);
    return false;
  }
  for (i = 0; i < s->cap; i++) {
    size_t slot;
    if (!s->used[i]) continue;
    slot = (size_t)cf_xg_idx_hash(&s->keys[i]) & (newcap - 1);
    while (nused[slot]) slot = (slot + 1) & (newcap - 1);
    nused[slot] = 1;
    nkeys[slot] = s->keys[i];
  }
  free(s->keys);
  free(s->used);
  s->keys = nkeys;
  s->used = nused;
  s->cap = newcap;
  return true;
}

/* Returns 1 when newly inserted, 0 when already present, -1 on OOM. */
static int cf_xg_idxset_insert(CfXgIdxSet* s, const CfU64Vec* key) {
  size_t slot;
  if (s->cap != 0) {
    slot = (size_t)cf_xg_idx_hash(key) & (s->cap - 1);
    while (s->used[slot]) {
      if (cf_xg_idx_equal(&s->keys[slot], key)) return 0;
      slot = (slot + 1) & (s->cap - 1);
    }
  }
  if (s->cap == 0 || (s->len + 1) * 10 > s->cap * 7) {
    if (!cf_xg_idxset_grow(s, s->cap != 0 ? s->cap * 2 : 16)) return -1;
  }
  slot = (size_t)cf_xg_idx_hash(key) & (s->cap - 1);
  while (s->used[slot]) slot = (slot + 1) & (s->cap - 1);
  memset(&s->keys[slot], 0, sizeof(CfU64Vec));
  if (key->len > 0) {
    if (!CfU64Vec_reserve(&s->keys[slot], key->len)) return -1;
    memcpy(s->keys[slot].data, key->data, key->len * sizeof(uint64_t));
    s->keys[slot].len = key->len;
  }
  s->used[slot] = 1;
  s->len++;
  return 1;
}

/* ---- proof-clause algebra (xor_gauss.cpp:931-1041) ---- */
static void cf_xg_sort_unique(CfIntVec* v) {
  size_t r, w;
  if (v->len > 1) qsort(v->data, v->len, sizeof(int32_t), cf_xg_cmp_i32);
  w = 0;
  for (r = 0; r < v->len; r++) {
    if (w == 0 || v->data[r] != v->data[w - 1]) v->data[w++] = v->data[r];
  }
  v->len = w;
}

static bool cf_xg_contains_sorted(const CfIntVec* c, int32_t lit) {
  size_t lo = 0, hi = c->len;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (c->data[mid] < lit) lo = mid + 1;
    else if (c->data[mid] > lit) hi = mid;
    else return true;
  }
  return false;
}

static bool cf_xg_clause_taut(const CfIntVec* c) {
  size_t i;
  for (i = 0; i < c->len; i++) {
    if (c->data[i] != 0 && cf_xg_contains_sorted(c, -c->data[i])) return true;
  }
  return false;
}

static bool cf_xg_copy_clause(const CfIntVec* src, CfIntVec* dst) {
  memset(dst, 0, sizeof(*dst));
  if (src->len == 0) return true;
  if (!CfIntVec_reserve(dst, src->len)) return false;
  memcpy(dst->data, src->data, src->len * sizeof(int32_t));
  dst->len = src->len;
  return true;
}

static bool cf_xg_symdiff(const CfIntVec* a, const CfIntVec* b, CfIntVec* out) {
  size_t i = 0, j = 0;
  while (i < a->len && j < b->len) {
    if (a->data[i] < b->data[j]) {
      if (!CfIntVec_push(out, a->data[i++])) return false;
    } else if (b->data[j] < a->data[i]) {
      if (!CfIntVec_push(out, b->data[j++])) return false;
    } else {
      i++;
      j++;
    }
  }
  while (i < a->len)
    if (!CfIntVec_push(out, a->data[i++])) return false;
  while (j < b->len)
    if (!CfIntVec_push(out, b->data[j++])) return false;
  return true;
}

static bool cf_xg_intersection_nonempty(const CfIntVec* a, const CfIntVec* b) {
  size_t i = 0, j = 0;
  while (i < a->len && j < b->len) {
    if (a->data[i] < b->data[j]) i++;
    else if (b->data[j] < a->data[i]) j++;
    else return true;
  }
  return false;
}

static bool cf_xg_intersection(const CfIntVec* a, const CfIntVec* b,
                               CfIntVec* out) {
  size_t i = 0, j = 0;
  while (i < a->len && j < b->len) {
    if (a->data[i] < b->data[j]) i++;
    else if (b->data[j] < a->data[i]) j++;
    else {
      if (!CfIntVec_push(out, a->data[i])) return false;
      i++;
      j++;
    }
  }
  return true;
}

/* (a union b) \ {pivot, -pivot} for sorted-unique a and b. */
static bool cf_xg_resolvent(const CfIntVec* a, const CfIntVec* b, int32_t pivot,
                            CfIntVec* out) {
  size_t i = 0, j = 0;
  /* local push macro as a small static-like sequence via goto-free
   * helper states: inline the logic in each branch */
  while (i < a->len && j < b->len) {
    int32_t lit;
    if (a->data[i] < b->data[j]) {
      lit = a->data[i++];
    } else if (b->data[j] < a->data[i]) {
      lit = b->data[j++];
    } else {
      lit = a->data[i];
      i++;
      j++;
    }
    if (lit == pivot || lit == -pivot) continue;
    if (out->len > 0 && out->data[out->len - 1] == lit) continue;
    if (!CfIntVec_push(out, lit)) return false;
  }
  while (i < a->len) {
    int32_t lit = a->data[i++];
    if (lit == pivot || lit == -pivot) continue;
    if (out->len > 0 && out->data[out->len - 1] == lit) continue;
    if (!CfIntVec_push(out, lit)) return false;
  }
  while (j < b->len) {
    int32_t lit = b->data[j++];
    if (lit == pivot || lit == -pivot) continue;
    if (out->len > 0 && out->data[out->len - 1] == lit) continue;
    if (!CfIntVec_push(out, lit)) return false;
  }
  return true;
}

static bool cf_xg_union_sorted(const CfIntVec* a, const CfIntVec* b,
                               CfIntVec* out) {
  size_t i = 0, j = 0;
  while (i < a->len && j < b->len) {
    int32_t lit;
    if (a->data[i] < b->data[j]) lit = a->data[i++];
    else if (b->data[j] < a->data[i]) lit = b->data[j++];
    else {
      lit = a->data[i];
      i++;
      j++;
    }
    if (out->len > 0 && out->data[out->len - 1] == lit) continue;
    if (!CfIntVec_push(out, lit)) return false;
  }
  while (i < a->len) {
    int32_t lit = a->data[i++];
    if (out->len > 0 && out->data[out->len - 1] == lit) continue;
    if (!CfIntVec_push(out, lit)) return false;
  }
  while (j < b->len) {
    int32_t lit = b->data[j++];
    if (out->len > 0 && out->data[out->len - 1] == lit) continue;
    if (!CfIntVec_push(out, lit)) return false;
  }
  return true;
}

typedef struct {
  CfIntVec* data;
  size_t len;
  size_t cap;
} CfXgClauseVec;

static bool cf_xg_clause_vec_push(CfXgClauseVec* v, CfIntVec clause) {
  void* next = cf_grow_bytes(v->data, &v->cap, v->len + 1, sizeof(CfIntVec));
  if (next == NULL) return false;
  v->data = (CfIntVec*)next;
  v->data[v->len++] = clause;
  return true;
}

static void cf_xg_clause_vec_free(CfXgClauseVec* v) {
  size_t i;
  for (i = 0; i < v->len; i++) CfIntVec_free(&v->data[i]);
  free(v->data);
  memset(v, 0, sizeof(*v));
}

/* Exact CNF encoding of (xor of support == rhs); support sorted. */
static bool cf_xg_expected_encoding(const CfIntVec* support, int rhs,
                                    CfXgClauseVec* out) {
  const size_t w = support->len;
  size_t total, mask, p;
  if (w == 0) {
    if (rhs) {
      CfIntVec empty;
      memset(&empty, 0, sizeof(empty));
      return cf_xg_clause_vec_push(out, empty);
    }
    return true;
  }
  if (w >= 63) return false;
  total = (size_t)1 << w;
  for (mask = 0; mask < total; mask++) {
    CfIntVec clause;
    if (cf_xg_parity64((uint64_t)mask) == rhs) continue;
    memset(&clause, 0, sizeof(clause));
    for (p = 0; p < w; p++) {
      int32_t lit = ((mask >> p) & 1) ? -support->data[p] : support->data[p];
      if (!CfIntVec_push(&clause, lit)) {
        CfIntVec_free(&clause);
        return false;
      }
    }
    cf_xg_sort_unique(&clause);
    if (!cf_xg_clause_vec_push(out, clause)) {
      CfIntVec_free(&clause);
      return false;
    }
  }
  return true;
}

/* ---- primitive-affine kernel (xor_gauss.cpp:153-272) ---- */
typedef struct {
  uint32_t w;
  int32_t rhs;
} CfXgAffineEq;

/* affine_subspace_eqs full form: fills eqs (max 6) with (local
 * bitmask, rhs) pairs, one per free column. */
static bool cf_xg_affine_subspace_eqs(uint64_t mask, int n, CfXgAffineEq* eqs,
                                     int* n_eqs_out) {
  const int pop = cf_xg_popcount64(mask);
  int sat[64];
  int sat_len = 0;
  int c0, basis_rank = 0, mat_len = 0, r = 0, neq = 0, col, fc, a;
  int pivots[6] = {0, 0, 0, 0, 0, 0};
  bool has_pivot[6] = {false, false, false, false, false, false};
  int mat[6] = {0, 0, 0, 0, 0, 0};
  int where_[6];
  if (pop == 0 || (pop & (pop - 1)) != 0) return false;
  for (a = 0; a < (1 << n); a++)
    if ((mask >> a) & 1ULL) sat[sat_len++] = a;
  c0 = sat[0];
  for (a = 0; a < sat_len; a++) {
    int v = sat[a] ^ c0;
    while (v != 0) {
      const int p = cf_xg_highest_bit(v);
      if (!has_pivot[p]) {
        pivots[p] = v;
        has_pivot[p] = true;
        basis_rank++;
        break;
      }
      v ^= pivots[p];
    }
  }
  if ((1 << basis_rank) != pop) return false;
  for (col = 0; col < n; col++)
    if (has_pivot[col]) mat[mat_len++] = pivots[col];
  for (col = 0; col < 6; col++) where_[col] = -1;
  for (col = n - 1; col >= 0; col--) {
    int sel = mat_len, i;
    for (i = r; i < mat_len; i++) {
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
    for (i = 0; i < mat_len; i++) {
      if (i != r && (((mat[i] >> col) & 1) != 0)) mat[i] ^= mat[r];
    }
    r++;
    if (r >= mat_len) break;
  }
  for (fc = 0; fc < n; fc++) {
    uint32_t w;
    if (where_[fc] != -1) continue;
    w = (uint32_t)1 << fc;
    for (col = 0; col < n; col++) {
      const int row = where_[col];
      if (row != -1 && (((mat[row] >> fc) & 1) != 0))
        w |= (uint32_t)1 << col;
    }
    eqs[neq].w = w;
    eqs[neq].rhs = cf_xg_parity64((uint64_t)w & (uint64_t)c0);
    neq++;
  }
  *n_eqs_out = neq;
  for (a = 0; a < (1 << n); a++) {
    bool want = true;
    int e;
    for (e = 0; e < neq; e++) {
      if (cf_xg_parity64((uint64_t)eqs[e].w & (uint64_t)a) != eqs[e].rhs) {
        want = false;
        break;
      }
    }
    if (want != (((mask >> a) & 1ULL) != 0)) return false;
  }
  return true;
}

typedef struct {
  uint64_t all[7];
  uint64_t pos[7][6];
  uint64_t neg[7][6];
} CfXgPrimMasks;

static void cf_xg_prim_masks_init(CfXgPrimMasks* masks) {
  int n, i, a;
  memset(masks, 0, sizeof(*masks));
  for (n = 2; n <= 6; n++) {
    const int count = 1 << n;
    masks->all[n] = (n == 6) ? ~0ULL : ((1ULL << (1 << n)) - 1ULL);
    for (i = 0; i < n; i++) {
      for (a = 0; a < count; a++) {
        if ((a >> i) & 1) masks->pos[n][i] |= 1ULL << a;
        else masks->neg[n][i] |= 1ULL << a;
      }
    }
  }
}

/* ---- primitive records ---- */
typedef struct {
  CfIntVec vars;
  int32_t rhs;
} CfXgPrimEqRaw;

typedef struct {
  CfU64Vec indices;
  CfXgPrimEqRaw* eqs;
  size_t len;
  size_t cap;
  size_t seq;
} CfXgPrimRecord;

typedef struct {
  CfXgPrimRecord* data;
  size_t len;
  size_t cap;
} CfXgPrimRecordVec;

static void cf_xg_prim_record_free(CfXgPrimRecord* r) {
  size_t i;
  CfU64Vec_free(&r->indices);
  for (i = 0; i < r->len; i++) CfIntVec_free(&r->eqs[i].vars);
  free(r->eqs);
  memset(r, 0, sizeof(*r));
}

static void cf_xg_prim_record_vec_free(CfXgPrimRecordVec* v) {
  size_t i;
  for (i = 0; i < v->len; i++) cf_xg_prim_record_free(&v->data[i]);
  free(v->data);
  memset(v, 0, sizeof(*v));
}

static bool cf_xg_prim_record_vec_push(CfXgPrimRecordVec* v,
                                       CfXgPrimRecord rec) {
  void* next =
      cf_grow_bytes(v->data, &v->cap, v->len + 1, sizeof(CfXgPrimRecord));
  if (next == NULL) return false;
  v->data = (CfXgPrimRecord*)next;
  v->data[v->len++] = rec;
  return true;
}

static bool cf_xg_prim_record_add_eq(CfXgPrimRecord* r, CfXgPrimEqRaw eq) {
  void* next = cf_grow_bytes(r->eqs, &r->cap, r->len + 1, sizeof(CfXgPrimEqRaw));
  if (next == NULL) return false;
  r->eqs = (CfXgPrimEqRaw*)next;
  r->eqs[r->len++] = eq;
  return true;
}

/* Flattened prim equation referencing record-owned storage (stable
 * while the records vector is not grown). */
typedef struct {
  const CfIntVec* vars;
  int32_t rhs;
  const CfU64Vec* clause_indices;
} CfXgPrimFlat;

typedef struct {
  CfXgPrimFlat* data;
  size_t len;
  size_t cap;
} CfXgPrimFlatVec;

static bool cf_xg_prim_flat_vec_push(CfXgPrimFlatVec* v, CfXgPrimFlat eq) {
  void* next = cf_grow_bytes(v->data, &v->cap, v->len + 1, sizeof(CfXgPrimFlat));
  if (next == NULL) return false;
  v->data = (CfXgPrimFlat*)next;
  v->data[v->len++] = eq;
  return true;
}

static void cf_xg_prim_flat_vec_free(CfXgPrimFlatVec* v) {
  free(v->data);
  memset(v, 0, sizeof(*v));
}

/* process_prim_cluster (xor_gauss.cpp:278-321). On success record
 * owns copied indices + equations; on failure record is empty.
 * *oom_out (when non-NULL) is set on allocation failure so the
 * caller can distinguish OOM (upstream bad_alloc) from a plain
 * non-affine/budget rejection. */
static bool cf_xg_process_prim_cluster(const CfCnfFormula* cnf,
                                       const int32_t* vars, int n,
                                       const CfU64Vec* indices,
                                       const CfXgPrimMasks* masks,
                                       size_t* visits, size_t visit_budget,
                                       CfXgPrimRecord* record,
                                       bool* oom_out) {
  const uint64_t all = masks->all[n];
  uint64_t bm = all;
  size_t ii;
  memset(record, 0, sizeof(*record));
  if (n < 2 || n > 6 || indices->len < 2) return false;
  for (ii = 0; ii < indices->len; ii++) {
    const size_t idx = (size_t)indices->data[ii];
    const CfIntVec* clause = &cnf->clauses[idx];
    uint64_t cm = 0;
    size_t j;
    if (++*visits > visit_budget) return false;
    for (j = 0; j < clause->len; j++) {
      const int32_t literal = clause->data[j];
      const int32_t variable = cf_xg_lit_var(literal);
      int pos = -1, i;
      for (i = 0; i < n; i++) {
        if (vars[i] == variable) {
          pos = i;
          break;
        }
      }
      if (pos < 0) return false;
      cm |= (literal > 0) ? masks->pos[n][pos] : masks->neg[n][pos];
      if (cm == all) break;
    }
    bm &= cm;
    if (bm == 0) break;
  }
  if (bm == all) return false;
  /* record.indices = indices */
  if (indices->len > 0) {
    if (!CfU64Vec_reserve(&record->indices, indices->len)) {
      if (oom_out != NULL) *oom_out = true;
      return false;
    }
    memcpy(record->indices.data, indices->data,
           indices->len * sizeof(uint64_t));
    record->indices.len = indices->len;
  }
  if (bm == 0) {
    CfXgPrimEqRaw eq;
    memset(&eq, 0, sizeof(eq));
    eq.rhs = 1;
    if (!cf_xg_prim_record_add_eq(record, eq)) {
      if (oom_out != NULL) *oom_out = true;
      cf_xg_prim_record_free(record);
      return false;
    }
    return true;
  }
  {
    CfXgAffineEq eqs[6];
    int n_eqs = 0, e;
    if (!cf_xg_affine_subspace_eqs(bm, n, eqs, &n_eqs)) {
      cf_xg_prim_record_free(record);
      return false;
    }
    for (e = 0; e < n_eqs; e++) {
      CfXgPrimEqRaw eq;
      int j;
      memset(&eq, 0, sizeof(eq));
      eq.rhs = eqs[e].rhs;
      for (j = 0; j < n; j++) {
        if ((eqs[e].w >> j) & 1U) {
          if (!CfIntVec_push(&eq.vars, vars[j])) {
            if (oom_out != NULL) *oom_out = true;
            CfIntVec_free(&eq.vars);
            cf_xg_prim_record_free(record);
            return false;
          }
        }
      }
      if (!cf_xg_prim_record_add_eq(record, eq)) {
        if (oom_out != NULL) *oom_out = true;
        CfIntVec_free(&eq.vars);
        cf_xg_prim_record_free(record);
        return false;
      }
    }
  }
  return true;
}

/* ---- varset groups for detect_prim_records ---- */
typedef struct {
  int32_t vars[6];
  int n;
  CfU64Vec clauses;
} CfXgGroup;

typedef struct {
  CfXgGroup* data;
  size_t len;
  size_t cap;
} CfXgGroupVec;

static void cf_xg_group_vec_free(CfXgGroupVec* v) {
  size_t i;
  for (i = 0; i < v->len; i++) CfU64Vec_free(&v->data[i].clauses);
  free(v->data);
  memset(v, 0, sizeof(*v));
}

/* Open-addressing varset -> group index map (slots hold group
 * index + 1, 0 = empty; rebuilt references go through the groups
 * vector, which may realloc). */
typedef struct {
  int32_t* slots;
  size_t cap;
} CfXgVarsetMap;

static uint64_t cf_xg_varset_hash(const int32_t* vars, int n) {
  uint64_t h = 1469598103934665603ULL;
  int i;
  for (i = 0; i < n; i++) {
    h ^= (uint64_t)(uint32_t)vars[i];
    h *= 1099511628211ULL;
  }
  h ^= (uint64_t)(n + 1) * 1099511628211ULL;
  return h;
}

static int32_t cf_xg_varset_find(const CfXgVarsetMap* map,
                                 const CfXgGroupVec* groups,
                                 const int32_t* vars, int n) {
  size_t slot;
  if (map->cap == 0) return -1;
  slot = (size_t)cf_xg_varset_hash(vars, n) & (map->cap - 1);
  while (map->slots[slot] != 0) {
    const CfXgGroup* g = &groups->data[map->slots[slot] - 1];
    if (g->n == n && memcmp(g->vars, vars, (size_t)n * sizeof(int32_t)) == 0)
      return map->slots[slot] - 1;
    slot = (slot + 1) & (map->cap - 1);
  }
  return -1;
}

static bool cf_xg_varset_map_grow(CfXgVarsetMap* map,
                                  const CfXgGroupVec* groups, size_t newcap) {
  int32_t* nslots = (int32_t*)cfp_calloc(newcap, sizeof(int32_t));
  size_t i;
  if (nslots == NULL) return false;
  for (i = 0; i < map->cap; i++) {
    size_t slot;
    const CfXgGroup* g;
    if (map->slots[i] == 0) continue;
    g = &groups->data[map->slots[i] - 1];
    slot = (size_t)cf_xg_varset_hash(g->vars, g->n) & (newcap - 1);
    while (nslots[slot] != 0) slot = (slot + 1) & (newcap - 1);
    nslots[slot] = map->slots[i];
  }
  free(map->slots);
  map->slots = nslots;
  map->cap = newcap;
  return true;
}

static bool cf_xg_varset_insert(CfXgVarsetMap* map, const CfXgGroupVec* groups,
                                int32_t group_idx) {
  const CfXgGroup* g = &groups->data[group_idx];
  size_t slot;
  if (map->cap == 0 || (groups->len + 1) * 10 > map->cap * 7) {
    if (!cf_xg_varset_map_grow(map, groups, map->cap != 0 ? map->cap * 2 : 16))
      return false;
    g = &groups->data[group_idx];
  }
  slot = (size_t)cf_xg_varset_hash(g->vars, g->n) & (map->cap - 1);
  while (map->slots[slot] != 0) slot = (slot + 1) & (map->cap - 1);
  map->slots[slot] = group_idx + 1;
  return true;
}

static int cf_xg_cmp_u64(const void* a, const void* b) {
  const uint64_t x = *(const uint64_t*)a;
  const uint64_t y = *(const uint64_t*)b;
  return (x > y) - (x < y);
}

static int cf_xg_prim_record_cmp(const void* a, const void* b) {
  const CfXgPrimRecord* x = (const CfXgPrimRecord*)a;
  const CfXgPrimRecord* y = (const CfXgPrimRecord*)b;
  if (x->indices.len != y->indices.len)
    return x->indices.len > y->indices.len ? -1 : 1;
  return (x->seq > y->seq) - (x->seq < y->seq);
}

/* detect_prim_records (xor_gauss.cpp:376-498). Deadline/cancel bail
 * returns true with selected_out empty (visits_out untouched, as
 * upstream returns {} before promoting visits). False only on OOM
 * in group building; records already built are discarded either
 * way on false (selected_out left empty/free-safe). */
static bool cf_xg_detect_prim_records(const CfCnfFormula* cnf,
                                      uint64_t deadline_ns,
                                      const bool* cancel,
                                      size_t* visits_out,
                                      bool* cap_visits_out,
                                      CfXgPrimRecordVec* selected_out) {
  const size_t k_budget = 2000000;
  const size_t k_max_clusters = 250000;
  const size_t k_max_groups = 250000;
  CfXgPrimMasks masks;
  CfXgGroupVec groups;
  CfXgVarsetMap vmap;
  CfXgPrimRecordVec records;
  CfXgIdxSet seen_indices;
  CfXgIdxSet subset_seen;
  size_t visits = 0;
  size_t clusters = 0;
  size_t ci, gi;
  bool bail = false;
  bool oom = false;

  memset(&groups, 0, sizeof(groups));
  memset(&vmap, 0, sizeof(vmap));
  memset(&records, 0, sizeof(records));
  cf_xg_idxset_init(&seen_indices);
  cf_xg_idxset_init(&subset_seen);
  cf_xg_prim_masks_init(&masks);

  for (ci = 0; ci < cnf->len && !bail && !oom; ci++) {
    const CfIntVec* clause = &cnf->clauses[ci];
    int32_t key_vars[6];
    int key_n = 0;
    bool over = false;
    size_t j;
    int32_t found;
    if ((ci & 1023) == 0 && cf_xg_past_deadline(deadline_ns, cancel)) {
      bail = true;
      break;
    }
    if (++visits > k_budget) break;
    for (j = 0; j < clause->len; j++) {
      const int32_t variable = cf_xg_lit_var(clause->data[j]);
      bool known = false;
      int i;
      for (i = 0; i < key_n; i++) known = known || key_vars[i] == variable;
      if (known) continue;
      if (key_n >= 6) {
        over = true;
        break;
      }
      key_vars[key_n++] = variable;
    }
    if (over || key_n == 0) continue;
    /* sort_varset_prefix (insertion sort) */
    {
      int i;
      for (i = 1; i < key_n; i++) {
        const int32_t value = key_vars[i];
        int j2 = i - 1;
        while (j2 >= 0 && key_vars[j2] > value) {
          key_vars[j2 + 1] = key_vars[j2];
          j2--;
        }
        key_vars[j2 + 1] = value;
      }
    }
    found = cf_xg_varset_find(&vmap, &groups, key_vars, key_n);
    if (found < 0) {
      CfXgGroup group;
      if (groups.len >= k_max_groups) continue;
      memset(&group, 0, sizeof(group));
      memcpy(group.vars, key_vars, (size_t)key_n * sizeof(int32_t));
      group.n = key_n;
      {
        void* next = cf_grow_bytes(groups.data, &groups.cap, groups.len + 1,
                                   sizeof(CfXgGroup));
        if (next == NULL) {
          oom = true;
          CfU64Vec_free(&group.clauses);
          break;
        }
        groups.data = (CfXgGroup*)next;
        groups.data[groups.len++] = group;
      }
      found = (int32_t)(groups.len - 1);
      if (!cf_xg_varset_insert(&vmap, &groups, found)) {
        oom = true;
        break;
      }
    }
    if (!CfU64Vec_push(&groups.data[found].clauses, (uint64_t)ci)) {
      oom = true;
      break;
    }
  }

  if (!bail && !oom) {
    /* exact-varset clusters */
    for (gi = 0; gi < groups.len; gi++) {
      CfXgPrimRecord record;
      if ((clusters & 1023) == 0 &&
          cf_xg_past_deadline(deadline_ns, cancel)) {
        bail = true;
        break;
      }
      if (visits > k_budget || clusters >= k_max_clusters) break;
      clusters++;
      {
        bool cluster_oom = false;
        bool accepted = cf_xg_process_prim_cluster(
            cnf, groups.data[gi].vars, groups.data[gi].n,
            &groups.data[gi].clauses, &masks, &visits, k_budget, &record,
            &cluster_oom);
        if (cluster_oom) {
          oom = true;
          break;
        }
        if (accepted) {
        int ins = cf_xg_idxset_insert(&seen_indices, &record.indices);
        if (ins == 1) {
          record.seq = records.len;
          if (!cf_xg_prim_record_vec_push(&records, record)) {
            cf_xg_prim_record_free(&record);
            oom = true;
            break;
          }
          } else {
            cf_xg_prim_record_free(&record);
            if (ins < 0) {
              oom = true;
              break;
            }
          }
        }
      }
    }
  }
  if (!bail && !oom) {
    /* subset clusters */
    for (gi = 0; gi < groups.len; gi++) {
      CfU64Vec pairs;
      const int n = groups.data[gi].n;
      int sub;
      int ins;
      CfXgPrimRecord record;
      bool cluster_oom = false;
      memset(&pairs, 0, sizeof(pairs));
      if ((clusters & 1023) == 0 &&
          cf_xg_past_deadline(deadline_ns, cancel)) {
        bail = true;
        break;
      }
      if (visits > k_budget || clusters >= k_max_clusters) break;
      if (n < 2 || n > 6) continue;
      clusters++;
      for (sub = 1; sub < (1 << n); sub++) {
        int32_t subvars[6];
        int subn = 0, j;
        int32_t found;
        for (j = 0; j < n; j++)
          if ((sub >> j) & 1) subvars[subn++] = groups.data[gi].vars[j];
        found = cf_xg_varset_find(&vmap, &groups, subvars, subn);
        if (found >= 0) {
          size_t k;
          for (k = 0; k < groups.data[found].clauses.len; k++) {
            if (!CfU64Vec_push(&pairs, groups.data[found].clauses.data[k])) {
              oom = true;
              break;
            }
          }
          if (oom) break;
        }
      }
      if (oom) {
        CfU64Vec_free(&pairs);
        break;
      }
      if (pairs.len < 2) {
        CfU64Vec_free(&pairs);
        continue;
      }
      qsort(pairs.data, pairs.len, sizeof(uint64_t), cf_xg_cmp_u64);
      ins = cf_xg_idxset_insert(&subset_seen, &pairs);
      if (ins != 1) {
        CfU64Vec_free(&pairs);
        if (ins < 0) {
          oom = true;
          break;
        }
        continue;
      }
      cluster_oom = false;
      if (cf_xg_process_prim_cluster(cnf, groups.data[gi].vars, n, &pairs,
                                     &masks, &visits, k_budget, &record,
                                     &cluster_oom)) {
        int ins2 = cf_xg_idxset_insert(&seen_indices, &record.indices);
        if (ins2 == 1) {
          record.seq = records.len;
          if (!cf_xg_prim_record_vec_push(&records, record)) {
            cf_xg_prim_record_free(&record);
            CfU64Vec_free(&pairs);
            oom = true;
            break;
          }
        } else {
          cf_xg_prim_record_free(&record);
          if (ins2 < 0) {
            CfU64Vec_free(&pairs);
            oom = true;
            break;
          }
        }
      } else if (cluster_oom) {
        CfU64Vec_free(&pairs);
        oom = true;
        break;
      }
      CfU64Vec_free(&pairs);
    }
  }

  if (!bail && !oom) {
    /* stable_sort by indices.size() desc (seq tie-break = stable) */
    if (records.len > 1)
      qsort(records.data, records.len, sizeof(CfXgPrimRecord),
            cf_xg_prim_record_cmp);
    {
      unsigned char* used =
          cnf->len > 0 ? (unsigned char*)cfp_calloc(cnf->len, 1) : NULL;
      size_t ri;
      if (cnf->len > 0 && used == NULL) {
        oom = true;
      } else {
        for (ri = 0; ri < records.len; ri++) {
          CfXgPrimRecord* record = &records.data[ri];
          bool overlap = false;
          size_t k;
          if ((ri & 1023) == 0 &&
              cf_xg_past_deadline(deadline_ns, cancel)) {
            bail = true;
            break;
          }
          for (k = 0; k < record->indices.len; k++)
            overlap = overlap || used[(size_t)record->indices.data[k]] != 0;
          if (overlap) continue;
          for (k = 0; k < record->indices.len; k++)
            used[(size_t)record->indices.data[k]] = 1;
          if (!cf_xg_prim_record_vec_push(selected_out, *record)) {
            oom = true;
            break;
          }
          memset(record, 0, sizeof(*record));
        }
        free(used);
      }
    }
  }

  cf_xg_prim_record_vec_free(&records);
  cf_xg_group_vec_free(&groups);
  free(vmap.slots);
  cf_xg_idxset_free(&seen_indices);
  cf_xg_idxset_free(&subset_seen);
  if (oom) {
    cf_xg_prim_record_vec_free(selected_out);
    return false;
  }
  if (bail) {
    cf_xg_prim_record_vec_free(selected_out);
    return true;
  }
  if (visits_out != NULL) *visits_out = visits;
  if (cap_visits_out != NULL) *cap_visits_out = visits > k_budget;
  return true;
}

/* Flatten records into equation order (record order, then equation
 * order inside the record), as upstream builders/analyze do. */
static bool cf_xg_flatten_prim(const CfXgPrimRecordVec* records,
                               CfXgPrimFlatVec* out) {
  size_t i, k;
  for (i = 0; i < records->len; i++) {
    for (k = 0; k < records->data[i].len; k++) {
      CfXgPrimFlat eq;
      eq.vars = &records->data[i].eqs[k].vars;
      eq.rhs = records->data[i].eqs[k].rhs;
      eq.clause_indices = &records->data[i].indices;
      if (!cf_xg_prim_flat_vec_push(out, eq)) return false;
    }
  }
  return true;
}

/* ---- sparse GF(2) echelon insertion (hybrid, phase 1) ----
 * Producer-side sparse kernel, implemented here only (cert R5:
 * cfcert/cf_gf2dep.c stays untouched and shares no code with this;
 * the checker verifies claimed dependencies, this kernel searches
 * for pivots). Rows arrive as sorted-unique compressed column ids
 * in input order; each row is reduced by the basis row at its
 * smallest column (pivot-indexed array) via sorted symmetric
 * difference into a reused scratch buffer (no per-step allocation
 * in the merge), inserted when its pivot column is free. Rank and
 * inconsistency are pivot-order invariants of the row space, so
 * verdicts match the dense kernel; the basis rows themselves are
 * NOT fed to any builder (prim/super/Tier-C basis consumption and
 * derived-equation extraction stay dense in phase 1).
 *
 * Dispatch: sparse only when n_rows*cols exceeds the threshold
 * (overflow-free division form); below it the dense code runs
 * byte-identically. Fill-in guard: a row (initial or intermediate)
 * heavier than clamp(cols/16, 64, 4096), or cumulative merge visits
 * beyond 512x the input entry count (floor 2^20), aborts the sparse
 * attempt; the caller discards the local sparse counters and
 * redoes the system densely, so an abort is counter-identical to
 * dense-only (bounded waste: the guard fires before the quadratic
 * fill-in tail). Measured basis for the caps: the planted width-4
 * 30000-eq/150000-var prototype peaks at intermediate weight 30
 * (cols~82k, cap 4096), while concentrated width-6 systems over
 * 2000 vars reach weight 512 with ~10^9 merge visits (cap 125).
 *
 * Sparse counter mapping (parity B above threshold; committed to
 * ge_* only on sparse success): ge_rows_touched = basis-row XOR
 * steps; ge_wordops = merge element visits (cur+basis lengths per
 * step); ge_row_entries_scanned = basis elements visited. */
#define CF_XG_SPARSE_DEFAULT_THRESHOLD ((size_t)4194304)
static int64_t cf_xg_sparse_threshold_override = -1;

void cf_xor_gauss_sparse_threshold_override_set(int64_t threshold) {
  cf_xg_sparse_threshold_override = threshold < -1 ? -1 : threshold;
}

int64_t cf_xor_gauss_sparse_threshold_override_get(void) {
  return cf_xg_sparse_threshold_override;
}

size_t cf_xor_gauss_sparse_threshold_default(void) {
  return CF_XG_SPARSE_DEFAULT_THRESHOLD;
}

static size_t cf_xg_sparse_threshold(void) {
  const int64_t o = cf_xg_sparse_threshold_override;
  return o >= 0 ? (size_t)o : CF_XG_SPARSE_DEFAULT_THRESHOLD;
}

static bool cf_xg_sparse_warranted(size_t n, size_t cols) {
  if (n == 0 || cols == 0) return false;
  return n > cf_xg_sparse_threshold() / cols; /* n*cols > threshold */
}

static size_t cf_xg_sparse_fill_cap(size_t cols) {
  size_t cap = cols / 16;
  if (cap < 64) cap = 64;
  if (cap > 4096) cap = 4096;
  return cap;
}

typedef enum {
  CF_XG_SPARSE_OK = 0,
  CF_XG_SPARSE_ABORT,
  CF_XG_SPARSE_BAIL,
  CF_XG_SPARSE_OOM
} CfXgSparseStatus;

typedef struct {
  int32_t* cols; /* sorted unique compressed column ids */
  size_t len;
  int32_t rhs;
} CfXgSparseRow;

static void cf_xg_sparse_rows_free(CfXgSparseRow* rows, size_t n) {
  size_t i;
  if (rows == NULL) return;
  for (i = 0; i < n; i++) free(rows[i].cols);
  free(rows);
}

/* Sort a mapped column list and cancel duplicate pairs (dense
 * bitset toggle semantics). */
static CfXgSparseStatus cf_xg_sparse_row_build(const int32_t* in, size_t n_in,
                                               int32_t rhs,
                                               CfXgSparseRow* out) {
  int32_t* cols;
  size_t w = 0, i = 0;
  memset(out, 0, sizeof(*out));
  out->rhs = rhs ? 1 : 0;
  if (n_in == 0) return CF_XG_SPARSE_OK;
  cols = (int32_t*)malloc(n_in * sizeof(int32_t));
  if (cols == NULL) return CF_XG_SPARSE_OOM;
  memcpy(cols, in, n_in * sizeof(int32_t));
  if (n_in > 1) qsort(cols, n_in, sizeof(int32_t), cf_xg_cmp_i32);
  while (i < n_in) {
    size_t j = i + 1;
    while (j < n_in && cols[j] == cols[i]) j++;
    if (((j - i) & 1u) != 0) cols[w++] = cols[i];
    i = j;
  }
  out->cols = cols;
  out->len = w;
  return CF_XG_SPARSE_OK;
}

static CfXgSparseStatus cf_xg_sparse_eliminate(const CfXgSparseRow* rows,
                                               size_t n, size_t cols,
                                               uint64_t deadline_ns,
                                               const bool* cancel,
                                               size_t* rank_out,
                                               bool* inconsistent_out,
                                               size_t* rows_touched_out,
                                               size_t* wordops_out,
                                               size_t* entries_out) {
  typedef struct {
    int32_t* cols;
    size_t len;
    int32_t rhs;
  } CfXgBasisRow;
  CfXgBasisRow* basis;
  CfIntVec cur, tmp;
  CfXgSparseStatus status = CF_XG_SPARSE_OK;
  size_t rank = 0, touched = 0, visits = 0, scanned = 0, steps = 0;
  size_t input_entries = 0, work_cap, fill_cap, r;
  bool inconsistent = false;
  memset(&cur, 0, sizeof(cur));
  memset(&tmp, 0, sizeof(tmp));
  fill_cap = cf_xg_sparse_fill_cap(cols);
  for (r = 0; r < n; r++) input_entries += rows[r].len;
  work_cap = (size_t)1 << 20;
  if (input_entries <= SIZE_MAX / 512) {
    const size_t scaled = input_entries * 512;
    if (scaled > work_cap) work_cap = scaled;
  } else {
    work_cap = SIZE_MAX;
  }
  basis = (CfXgBasisRow*)cfp_calloc(cols != 0 ? cols : 1, sizeof(CfXgBasisRow));
  if (basis == NULL) return CF_XG_SPARSE_OOM;
  for (r = 0; r < n && status == CF_XG_SPARSE_OK; r++) {
    int32_t rhs;
    bool inserted = false;
    if ((r & 1023) == 0 && cf_xg_past_deadline(deadline_ns, cancel)) {
      status = CF_XG_SPARSE_BAIL;
      break;
    }
    if (rows[r].len > fill_cap) {
      status = CF_XG_SPARSE_ABORT;
      break;
    }
    cur.len = 0;
    if (rows[r].len > 0) {
      if (!CfIntVec_reserve(&cur, rows[r].len)) {
        status = CF_XG_SPARSE_OOM;
        break;
      }
      memcpy(cur.data, rows[r].cols, rows[r].len * sizeof(int32_t));
      cur.len = rows[r].len;
    }
    rhs = rows[r].rhs ? 1 : 0;
    while (cur.len > 0) {
      const int32_t pivot = cur.data[0];
      size_t i1 = 0, i2 = 0;
      CfIntVec swap;
      if (pivot < 0 || (size_t)pivot >= cols) {
        status = CF_XG_SPARSE_OOM;
        break;
      }
      if (basis[pivot].cols == NULL) {
        basis[pivot].cols = cur.data;
        basis[pivot].len = cur.len;
        basis[pivot].rhs = rhs;
        memset(&cur, 0, sizeof(cur));
        rank++;
        inserted = true;
        break;
      }
      touched++;
      steps++;
      visits += cur.len + basis[pivot].len;
      scanned += basis[pivot].len;
      if (visits > work_cap) {
        status = CF_XG_SPARSE_ABORT;
        break;
      }
      if ((steps & 1023) == 0 && cf_xg_past_deadline(deadline_ns, cancel)) {
        status = CF_XG_SPARSE_BAIL;
        break;
      }
      tmp.len = 0;
      while (i1 < cur.len && i2 < basis[pivot].len) {
        int32_t v;
        if (cur.data[i1] < basis[pivot].cols[i2]) {
          v = cur.data[i1++];
        } else if (basis[pivot].cols[i2] < cur.data[i1]) {
          v = basis[pivot].cols[i2++];
        } else {
          i1++;
          i2++;
          continue;
        }
        if (!CfIntVec_push(&tmp, v)) {
          status = CF_XG_SPARSE_OOM;
          break;
        }
      }
      if (status != CF_XG_SPARSE_OK) break;
      while (i1 < cur.len) {
        if (!CfIntVec_push(&tmp, cur.data[i1++])) {
          status = CF_XG_SPARSE_OOM;
          break;
        }
      }
      if (status != CF_XG_SPARSE_OK) break;
      while (i2 < basis[pivot].len) {
        if (!CfIntVec_push(&tmp, basis[pivot].cols[i2++])) {
          status = CF_XG_SPARSE_OOM;
          break;
        }
      }
      if (status != CF_XG_SPARSE_OK) break;
      swap = cur;
      cur = tmp;
      tmp = swap;
      rhs ^= basis[pivot].rhs;
      if (cur.len > fill_cap) {
        status = CF_XG_SPARSE_ABORT;
        break;
      }
    }
    if (status != CF_XG_SPARSE_OK) break;
    if (!inserted && cur.len == 0 && rhs != 0) inconsistent = true;
  }
  {
    size_t b;
    for (b = 0; b < cols; b++) free(basis[b].cols);
  }
  free(basis);
  CfIntVec_free(&cur);
  CfIntVec_free(&tmp);
  if (status != CF_XG_SPARSE_OK) return status;
  *rank_out = rank;
  *inconsistent_out = inconsistent;
  *rows_touched_out = touched;
  *wordops_out = visits;
  *entries_out = scanned;
  return CF_XG_SPARSE_OK;
}

/* ---- dense bitset inconsistency (xor_gauss.cpp:1183-1300) ---- */
static bool cf_xg_prim_inconsistent_bitset(const CfXgPrimFlat* eqs, size_t n,
                                           uint64_t deadline_ns) {
  CfXgU64Map column_of;
  size_t cols, words, i, rank;
  uint64_t* rows;
  unsigned char* rhs;
  bool inconsistent = false;
  cf_xg_u64map_init(&column_of);
  for (i = 0; i < n; i++) {
    size_t j;
    for (j = 0; j < eqs[i].vars->len; j++) {
      int32_t col;
      if (!cf_xg_u64map_column_for(&column_of,
                                   (uint64_t)(uint32_t)eqs[i].vars->data[j],
                                   &col)) {
        cf_xg_u64map_free(&column_of);
        return false;
      }
    }
  }
  cols = column_of.len;
  words = (cols + 63) / 64;
  if (cf_xg_sparse_warranted(n, cols)) {
    CfXgSparseRow* srows =
        (CfXgSparseRow*)cfp_calloc(n != 0 ? n : 1, sizeof(CfXgSparseRow));
    CfXgSparseStatus sst = CF_XG_SPARSE_OK;
    if (srows == NULL) {
      cf_xg_u64map_free(&column_of);
      return false;
    }
    {
      CfIntVec mapped;
      size_t si;
      memset(&mapped, 0, sizeof(mapped));
      for (si = 0; si < n && sst == CF_XG_SPARSE_OK; si++) {
        size_t j;
        if ((si & 1023) == 0 && cf_xg_past_deadline(deadline_ns, NULL)) {
          sst = CF_XG_SPARSE_BAIL;
          break;
        }
        mapped.len = 0;
        for (j = 0; j < eqs[si].vars->len; j++) {
          int32_t col = 0;
          (void)cf_xg_u64map_get(
              &column_of, (uint64_t)(uint32_t)eqs[si].vars->data[j], &col);
          if (!CfIntVec_push(&mapped, col)) {
            sst = CF_XG_SPARSE_OOM;
            break;
          }
        }
        if (sst == CF_XG_SPARSE_OK)
          sst = cf_xg_sparse_row_build(mapped.data, mapped.len,
                                       eqs[si].rhs, &srows[si]);
      }
      CfIntVec_free(&mapped);
    }
    if (sst == CF_XG_SPARSE_OK) {
      size_t srank = 0, stouched = 0, swords = 0, sentries = 0;
      bool sinc = false;
      sst = cf_xg_sparse_eliminate(srows, n, cols, deadline_ns, NULL, &srank,
                                   &sinc, &stouched, &swords, &sentries);
      cf_xg_sparse_rows_free(srows, n);
      if (sst == CF_XG_SPARSE_OK) {
        cf_xg_u64map_free(&column_of);
        return sinc;
      }
    } else {
      cf_xg_sparse_rows_free(srows, n);
    }
    if (sst == CF_XG_SPARSE_BAIL || sst == CF_XG_SPARSE_OOM) {
      cf_xg_u64map_free(&column_of);
      return false;
    }
    /* Fill-in abort: fall through to the dense kernel below. */
  }
  if (cf_xg_matrix_skip_logged("prim_inconsistent_bitset", n, cols)) {
    cf_xg_u64map_free(&column_of);
    return false;
  }
  if (n > 0 && words > SIZE_MAX / (n * sizeof(uint64_t))) {
    cf_xg_u64map_free(&column_of);
    return false;
  }
  rows = (uint64_t*)cfp_calloc(n != 0 ? n : 1,
                               words != 0 ? words * sizeof(uint64_t) : sizeof(uint64_t));
  rhs = (unsigned char*)cfp_calloc(n != 0 ? n : 1, 1);
  if (rows == NULL || rhs == NULL) {
    free(rows);
    free(rhs);
    cf_xg_u64map_free(&column_of);
    return false;
  }
  for (i = 0; i < n; i++) {
    size_t j;
    if ((i & 1023) == 0 && cf_xg_past_deadline(deadline_ns, NULL)) {
      free(rows);
      free(rhs);
      cf_xg_u64map_free(&column_of);
      return false;
    }
    for (j = 0; j < eqs[i].vars->len; j++) {
      int32_t col = 0;
      size_t c;
      (void)cf_xg_u64map_get(&column_of,
                             (uint64_t)(uint32_t)eqs[i].vars->data[j], &col);
      c = (size_t)col;
      if (words > 0) rows[i * words + c / 64] ^= (uint64_t)1 << (c % 64);
    }
    rhs[i] = eqs[i].rhs ? 1 : 0;
  }
  rank = 0;
  {
    size_t col;
    for (col = 0; col < cols && rank < n; col++) {
      size_t pivot = n, ii;
      if ((col & 1023) == 0 && cf_xg_past_deadline(deadline_ns, NULL)) {
        free(rows);
        free(rhs);
        cf_xg_u64map_free(&column_of);
        return false;
      }
      for (ii = rank; ii < n; ii++) {
        if ((rows[ii * words + col / 64] >> (col % 64)) & 1ULL) {
          pivot = ii;
          break;
        }
      }
      if (pivot == n) continue;
      if (pivot != rank) {
        size_t w;
        int32_t tmpc;
        for (w = 0; w < words; w++) {
          uint64_t tmp = rows[pivot * words + w];
          rows[pivot * words + w] = rows[rank * words + w];
          rows[rank * words + w] = tmp;
        }
        tmpc = rhs[pivot];
        rhs[pivot] = rhs[rank];
        rhs[rank] = (unsigned char)tmpc;
      }
      for (ii = rank + 1; ii < n; ii++) {
        size_t w;
        if (!((rows[ii * words + col / 64] >> (col % 64)) & 1ULL)) continue;
        for (w = 0; w < words; w++) rows[ii * words + w] ^= rows[rank * words + w];
        rhs[ii] ^= rhs[rank];
      }
      rank++;
    }
  }
  for (i = 0; i < n; i++) {
    bool all_zero = true;
    size_t w;
    if ((i & 1023) == 0 && cf_xg_past_deadline(deadline_ns, NULL)) {
      free(rows);
      free(rhs);
      cf_xg_u64map_free(&column_of);
      return false;
    }
    for (w = 0; w < words; w++) all_zero = all_zero && rows[i * words + w] == 0;
    if (all_zero && rhs[i]) inconsistent = true;
  }
  free(rows);
  free(rhs);
  cf_xg_u64map_free(&column_of);
  return inconsistent;
}

static bool cf_xg_supports_inconsistent_bitset(const CfXgClauseVec* supports,
                                               const int32_t* rhs_values,
                                               uint64_t deadline_ns) {
  CfXgU64Map column_of;
  size_t cols, words, i, rank, n = supports->len;
  uint64_t* rows;
  unsigned char* rhs;
  bool inconsistent = false;
  cf_xg_u64map_init(&column_of);
  for (i = 0; i < n; i++) {
    size_t j;
    for (j = 0; j < supports->data[i].len; j++) {
      int32_t col;
      if (!cf_xg_u64map_column_for(&column_of,
                                   (uint64_t)(uint32_t)supports->data[i].data[j],
                                   &col)) {
        cf_xg_u64map_free(&column_of);
        return false;
      }
    }
  }
  cols = column_of.len;
  words = (cols + 63) / 64;
  if (cf_xg_sparse_warranted(n, cols)) {
    CfXgSparseRow* srows =
        (CfXgSparseRow*)cfp_calloc(n != 0 ? n : 1, sizeof(CfXgSparseRow));
    CfXgSparseStatus sst = CF_XG_SPARSE_OK;
    if (srows == NULL) {
      cf_xg_u64map_free(&column_of);
      return false;
    }
    {
      CfIntVec mapped;
      size_t si;
      memset(&mapped, 0, sizeof(mapped));
      for (si = 0; si < n && sst == CF_XG_SPARSE_OK; si++) {
        size_t j;
        if ((si & 1023) == 0 && cf_xg_past_deadline(deadline_ns, NULL)) {
          sst = CF_XG_SPARSE_BAIL;
          break;
        }
        mapped.len = 0;
        for (j = 0; j < supports->data[si].len; j++) {
          int32_t col = 0;
          (void)cf_xg_u64map_get(
              &column_of, (uint64_t)(uint32_t)supports->data[si].data[j],
              &col);
          if (!CfIntVec_push(&mapped, col)) {
            sst = CF_XG_SPARSE_OOM;
            break;
          }
        }
        if (sst == CF_XG_SPARSE_OK)
          sst = cf_xg_sparse_row_build(mapped.data, mapped.len,
                                       rhs_values[si], &srows[si]);
      }
      CfIntVec_free(&mapped);
    }
    if (sst == CF_XG_SPARSE_OK) {
      size_t srank = 0, stouched = 0, swords = 0, sentries = 0;
      bool sinc = false;
      sst = cf_xg_sparse_eliminate(srows, n, cols, deadline_ns, NULL, &srank,
                                   &sinc, &stouched, &swords, &sentries);
      cf_xg_sparse_rows_free(srows, n);
      if (sst == CF_XG_SPARSE_OK) {
        cf_xg_u64map_free(&column_of);
        return sinc;
      }
    } else {
      cf_xg_sparse_rows_free(srows, n);
    }
    if (sst == CF_XG_SPARSE_BAIL || sst == CF_XG_SPARSE_OOM) {
      cf_xg_u64map_free(&column_of);
      return false;
    }
    /* Fill-in abort: fall through to the dense kernel below. */
  }
  if (cf_xg_matrix_skip_logged("supports_inconsistent_bitset", n, cols)) {
    cf_xg_u64map_free(&column_of);
    return false;
  }
  if (n > 0 && words > SIZE_MAX / (n * sizeof(uint64_t))) {
    cf_xg_u64map_free(&column_of);
    return false;
  }
  rows = (uint64_t*)cfp_calloc(n != 0 ? n : 1,
                               words != 0 ? words * sizeof(uint64_t) : sizeof(uint64_t));
  rhs = (unsigned char*)cfp_calloc(n != 0 ? n : 1, 1);
  if (rows == NULL || rhs == NULL) {
    free(rows);
    free(rhs);
    cf_xg_u64map_free(&column_of);
    return false;
  }
  for (i = 0; i < n; i++) {
    size_t j;
    if ((i & 1023) == 0 && cf_xg_past_deadline(deadline_ns, NULL)) {
      free(rows);
      free(rhs);
      cf_xg_u64map_free(&column_of);
      return false;
    }
    for (j = 0; j < supports->data[i].len; j++) {
      int32_t col = 0;
      size_t c;
      (void)cf_xg_u64map_get(&column_of,
                             (uint64_t)(uint32_t)supports->data[i].data[j], &col);
      c = (size_t)col;
      if (words > 0) rows[i * words + c / 64] ^= (uint64_t)1 << (c % 64);
    }
    rhs[i] = rhs_values[i] ? 1 : 0;
  }
  rank = 0;
  {
    size_t col;
    for (col = 0; col < cols && rank < n; col++) {
      size_t pivot = n, ii;
      if ((col & 1023) == 0 && cf_xg_past_deadline(deadline_ns, NULL)) {
        free(rows);
        free(rhs);
        cf_xg_u64map_free(&column_of);
        return false;
      }
      for (ii = rank; ii < n; ii++) {
        if ((rows[ii * words + col / 64] >> (col % 64)) & 1ULL) {
          pivot = ii;
          break;
        }
      }
      if (pivot == n) continue;
      if (pivot != rank) {
        size_t w;
        int32_t tmpc;
        for (w = 0; w < words; w++) {
          uint64_t tmp = rows[pivot * words + w];
          rows[pivot * words + w] = rows[rank * words + w];
          rows[rank * words + w] = tmp;
        }
        tmpc = rhs[pivot];
        rhs[pivot] = rhs[rank];
        rhs[rank] = (unsigned char)tmpc;
      }
      for (ii = rank + 1; ii < n; ii++) {
        size_t w;
        if (!((rows[ii * words + col / 64] >> (col % 64)) & 1ULL)) continue;
        for (w = 0; w < words; w++) rows[ii * words + w] ^= rows[rank * words + w];
        rhs[ii] ^= rhs[rank];
      }
      rank++;
    }
  }
  for (i = 0; i < n; i++) {
    bool all_zero = true;
    size_t w;
    if ((i & 1023) == 0 && cf_xg_past_deadline(deadline_ns, NULL)) {
      free(rows);
      free(rhs);
      cf_xg_u64map_free(&column_of);
      return false;
    }
    for (w = 0; w < words; w++) all_zero = all_zero && rows[i * words + w] == 0;
    if (all_zero && rhs[i]) inconsistent = true;
  }
  free(rows);
  free(rhs);
  cf_xg_u64map_free(&column_of);
  return inconsistent;
}

/* ---- sparse provenance dependency (xor_gauss.cpp:1305-1426) ---- */
typedef struct {
  CfIntVec support;
  int32_t rhs;
  CfIntVec prov;
} CfXgProvRow;

typedef struct {
  CfXgProvRow* data;
  size_t len;
  size_t cap;
} CfXgProvRowVec;

static void cf_xg_prov_row_vec_free(CfXgProvRowVec* v) {
  size_t i;
  for (i = 0; i < v->len; i++) {
    CfIntVec_free(&v->data[i].support);
    CfIntVec_free(&v->data[i].prov);
  }
  free(v->data);
  memset(v, 0, sizeof(*v));
}

/* clause map overwrite-put (derived-equation dedup aid) */
static bool cf_xg_clausemap_put(CfXgClauseMap* m, const CfIntVec* key,
                                int32_t value) {
  int32_t existing;
  size_t slot;
  if (cf_xg_clausemap_get(m, key, &existing)) {
    slot = (size_t)cf_xg_clause_hash(key) & (m->cap - 1);
    while (!cf_xg_clause_equal(&m->keys[slot], key))
      slot = (slot + 1) & (m->cap - 1);
    m->vals[slot] = value;
    return true;
  }
  return cf_xg_clausemap_emplace(m, key, value, &existing);
}

/* Returns 1 when trial is a 0=1 dependency, 0 when not, -1 on OOM. */
static int cf_xg_prov_check(const CfXgClauseVec* supports,
                            const int32_t* rhs_values, const CfIntVec* trial) {
  CfIntVec acc;
  int32_t rhs = 0;
  size_t t;
  memset(&acc, 0, sizeof(acc));
  for (t = 0; t < trial->len; t++) {
    CfIntVec next;
    memset(&next, 0, sizeof(next));
    if (!cf_xg_symdiff(&acc, &supports->data[trial->data[t]], &next)) {
      CfIntVec_free(&next);
      CfIntVec_free(&acc);
      return -1;
    }
    CfIntVec_free(&acc);
    acc = next;
    rhs ^= rhs_values[trial->data[t]] ? 1 : 0;
  }
  {
    const int ok = acc.len == 0 && rhs == 1;
    CfIntVec_free(&acc);
    return ok;
  }
}

static bool cf_xg_provenance_dependency(const CfXgClauseVec* supports,
                                       const int32_t* rhs_values,
                                       const CfXorGaussProofOptions* opt,
                                       CfIntVec* dependency,
                                       char* failure, size_t failure_cap,
                                       uint64_t deadline_ns) {
  CfIntVec col_vars;
  CfXgProvRowVec rows;
  size_t work = 0, rank = 0, inner_polls = 0, i, col;
  bool ok = false;
  memset(&col_vars, 0, sizeof(col_vars));
  memset(&rows, 0, sizeof(rows));
  memset(dependency, 0, sizeof(*dependency));
  /* first-appearance column order */
  for (i = 0; i < supports->len; i++) {
    size_t j;
    for (j = 0; j < supports->data[i].len; j++) {
      const int32_t var = supports->data[i].data[j];
      bool known = false;
      size_t k;
      for (k = 0; k < col_vars.len; k++)
        known = known || col_vars.data[k] == var;
      if (!known && !CfIntVec_push(&col_vars, var)) goto oom;
    }
  }
  rows.data = (CfXgProvRow*)cfp_calloc(supports->len != 0 ? supports->len : 1,
                                       sizeof(CfXgProvRow));
  if (rows.data == NULL) goto oom;
  rows.len = supports->len;
  rows.cap = supports->len;
  for (i = 0; i < supports->len; i++) {
    if (!cf_xg_copy_clause(&supports->data[i], &rows.data[i].support)) goto oom;
    rows.data[i].rhs = rhs_values[i] ? 1 : 0;
    if (!CfIntVec_push(&rows.data[i].prov, (int32_t)i)) goto oom;
  }
  for (col = 0; col < col_vars.len && rank < rows.len; col++) {
    const int32_t variable = col_vars.data[col];
    size_t pivot = rows.len, ii;
    if ((col & 1023) == 0 && cf_xg_past_deadline(deadline_ns, NULL)) {
      cf_xg_set_failure(failure, failure_cap, "deadline exceeded");
      goto done;
    }
    for (ii = rank; ii < rows.len; ii++) {
      if (cf_xg_contains_sorted(&rows.data[ii].support, variable)) {
        pivot = ii;
        break;
      }
    }
    if (pivot == rows.len) continue;
    if (pivot != rank) {
      CfXgProvRow tmp = rows.data[pivot];
      rows.data[pivot] = rows.data[rank];
      rows.data[rank] = tmp;
    }
    for (ii = rank + 1; ii < rows.len; ii++) {
      CfIntVec merged;
      if ((++inner_polls & 1023) == 0 &&
          cf_xg_past_deadline(deadline_ns, NULL)) {
        cf_xg_set_failure(failure, failure_cap, "deadline exceeded");
        goto done;
      }
      if (!cf_xg_contains_sorted(&rows.data[ii].support, variable)) continue;
      work += rows.data[ii].support.len + rows.data[rank].support.len;
      if (work > opt->max_provenance_work) {
        cf_xg_set_failure(failure, failure_cap,
                          "provenance merge work cap exceeded");
        goto done;
      }
      memset(&merged, 0, sizeof(merged));
      if (!cf_xg_symdiff(&rows.data[ii].support, &rows.data[rank].support,
                         &merged)) {
        CfIntVec_free(&merged);
        goto oom;
      }
      CfIntVec_free(&rows.data[ii].support);
      rows.data[ii].support = merged;
      rows.data[ii].rhs ^= rows.data[rank].rhs;
      work += rows.data[ii].prov.len + rows.data[rank].prov.len;
      if (work > opt->max_provenance_work) {
        cf_xg_set_failure(failure, failure_cap,
                          "provenance merge work cap exceeded");
        goto done;
      }
      memset(&merged, 0, sizeof(merged));
      if (!cf_xg_symdiff(&rows.data[ii].prov, &rows.data[rank].prov, &merged)) {
        CfIntVec_free(&merged);
        goto oom;
      }
      CfIntVec_free(&rows.data[ii].prov);
      rows.data[ii].prov = merged;
      if (rows.data[ii].prov.len > opt->max_provenance_per_row) {
        cf_xg_set_failure(failure, failure_cap,
                          "provenance row cap exceeded");
        goto done;
      }
    }
    rank++;
  }
  for (i = 0; i < rows.len; i++) {
    int chk;
    if ((++inner_polls & 1023) == 0 &&
        cf_xg_past_deadline(deadline_ns, NULL)) {
      cf_xg_set_failure(failure, failure_cap, "deadline exceeded");
      goto done;
    }
    if (rows.data[i].support.len != 0 || rows.data[i].rhs != 1) continue;
    if (!cf_xg_copy_clause(&rows.data[i].prov, dependency)) goto oom;
    if (cf_xg_past_deadline(deadline_ns, NULL)) {
      cf_xg_set_failure(failure, failure_cap, "deadline exceeded");
      CfIntVec_free(dependency);
      goto done;
    }
    chk = cf_xg_prov_check(supports, rhs_values, dependency);
    if (chk < 0) goto oom;
    if (!chk) {
      cf_xg_set_failure(failure, failure_cap,
                        "provenance dependency parity check failed");
      CfIntVec_free(dependency);
      goto done;
    }
    {
      bool changed = true;
      while (changed) {
        CfIntVec snapshot;
        size_t s;
        changed = false;
        if (!cf_xg_copy_clause(dependency, &snapshot)) goto oom;
        for (s = 0; s < snapshot.len; s++) {
          const int32_t victim = snapshot.data[s];
          CfIntVec trial;
          size_t t;
          int tchk;
          if (cf_xg_past_deadline(deadline_ns, NULL)) {
            CfIntVec_free(&snapshot);
            cf_xg_set_failure(failure, failure_cap, "deadline exceeded");
            CfIntVec_free(dependency);
            goto done;
          }
          memset(&trial, 0, sizeof(trial));
          for (t = 0; t < dependency->len; t++) {
            if (dependency->data[t] == victim) continue;
            if (!CfIntVec_push(&trial, dependency->data[t])) {
              CfIntVec_free(&trial);
              CfIntVec_free(&snapshot);
              goto oom;
            }
          }
          tchk = cf_xg_prov_check(supports, rhs_values, &trial);
          if (tchk < 0) {
            CfIntVec_free(&trial);
            CfIntVec_free(&snapshot);
            goto oom;
          }
          if (tchk) {
            CfIntVec_free(dependency);
            *dependency = trial;
            changed = true;
          } else {
            CfIntVec_free(&trial);
          }
        }
        CfIntVec_free(&snapshot);
      }
    }
    ok = true;
    goto done;
  }
  cf_xg_set_failure(failure, failure_cap,
                    "no provenance dependency (prim system consistent)");
  CfIntVec_free(dependency);
  goto done;
oom:
  cf_xg_set_failure(failure, failure_cap, "out of memory");
  CfIntVec_free(dependency);
done:
  CfIntVec_free(&col_vars);
  cf_xg_prov_row_vec_free(&rows);
  return ok;
}

/* ---- Tier-C tracked dependency (xor_gauss.cpp:1440-1599) ---- */
typedef struct {
  CfIntVec cols;
  int32_t rhs;
} CfXgTiercRow;

typedef struct {
  CfXgTiercRow* data;
  size_t len;
  size_t cap;
} CfXgTiercRowVec;

static bool cf_xg_tierc_row_vec_push(CfXgTiercRowVec* v, CfXgTiercRow row) {
  void* next = cf_grow_bytes(v->data, &v->cap, v->len + 1, sizeof(CfXgTiercRow));
  if (next == NULL) return false;
  v->data = (CfXgTiercRow*)next;
  v->data[v->len++] = row;
  return true;
}

static void cf_xg_tierc_row_vec_free(CfXgTiercRowVec* v) {
  size_t i;
  for (i = 0; i < v->len; i++) CfIntVec_free(&v->data[i].cols);
  free(v->data);
  memset(v, 0, sizeof(*v));
}

typedef struct {
  CfIntVec cols;
  int32_t rhs;
  CfIntVec prov;
} CfXgTiercBasisRow;

typedef struct {
  CfXgTiercBasisRow* data;
  size_t len;
  size_t cap;
} CfXgTiercBasisVec;

static bool cf_xg_tierc_basis_vec_push(CfXgTiercBasisVec* v,
                                       CfXgTiercBasisRow row) {
  void* next =
      cf_grow_bytes(v->data, &v->cap, v->len + 1, sizeof(CfXgTiercBasisRow));
  if (next == NULL) return false;
  v->data = (CfXgTiercBasisRow*)next;
  v->data[v->len++] = row;
  return true;
}

static void cf_xg_tierc_basis_vec_free(CfXgTiercBasisVec* v) {
  size_t i;
  for (i = 0; i < v->len; i++) {
    CfIntVec_free(&v->data[i].cols);
    CfIntVec_free(&v->data[i].prov);
  }
  free(v->data);
  memset(v, 0, sizeof(*v));
}

/* Producer-side inconsistency test (basis insertion). Sets failure
 * only on deadline/cap/OOM aborts ("out of memory" for OOM). */
static bool cf_xg_tierc_rows_inconsistent(const CfXgTiercRowVec* rows,
                                          const CfXorGaussProofOptions* opt,
                                          uint64_t* work,
                                          uint64_t deadline_ns, char* failure,
                                          size_t failure_cap) {
  CfXgU64Map basis_of;
  CfXgTiercBasisVec basis;
  size_t ri;
  bool result = false;
  cf_xg_u64map_init(&basis_of);
  memset(&basis, 0, sizeof(basis));
  for (ri = 0; ri < rows->len; ri++) {
    CfIntVec cur;
    int32_t rhs;
    bool inserted = false;
    if (cf_xg_past_deadline(deadline_ns, NULL)) {
      cf_xg_set_failure(failure, failure_cap, "deadline exceeded");
      goto done;
    }
    if (!cf_xg_copy_clause(&rows->data[ri].cols, &cur)) {
      cf_xg_set_failure(failure, failure_cap, "out of memory");
      goto done;
    }
    rhs = rows->data[ri].rhs ? 1 : 0;
    while (cur.len > 0) {
      int32_t bidx;
      const int32_t pivot = cur.data[0];
      *work += cur.len;
      if (*work > opt->max_provenance_work) {
        CfIntVec_free(&cur);
        cf_xg_set_failure(failure, failure_cap, "tierc_cap_work_elim");
        goto done;
      }
      if (!cf_xg_u64map_get(&basis_of, (uint64_t)(uint32_t)pivot, &bidx)) {
        CfXgTiercBasisRow brow;
        memset(&brow, 0, sizeof(brow));
        brow.cols = cur;
        brow.rhs = rhs;
        if (!cf_xg_tierc_basis_vec_push(&basis, brow)) {
          CfIntVec_free(&brow.cols);
          cf_xg_set_failure(failure, failure_cap, "out of memory");
          goto done;
        }
        memset(&cur, 0, sizeof(cur)); /* ownership moved to basis */
        if (!cf_xg_u64map_column_for(&basis_of, (uint64_t)(uint32_t)pivot,
                                     &bidx)) {
          cf_xg_set_failure(failure, failure_cap, "out of memory");
          goto done;
        }
        /* column_for assigned len-at-insert; basis index is len-1
         * only when this pivot is new (it is: get failed). */
        bidx = (int32_t)(basis.len - 1);
        /* rebind map value to the basis index */
        {
          int32_t probe;
          size_t slot;
          (void)probe;
          slot = (size_t)cf_xg_hash64((uint64_t)(uint32_t)pivot) &
                 (basis_of.cap - 1);
          while (basis_of.used[slot] &&
                 basis_of.keys[slot] != (uint64_t)(uint32_t)pivot)
            slot = (slot + 1) & (basis_of.cap - 1);
          basis_of.vals[slot] = bidx;
        }
        inserted = true;
        break;
      }
      {
        CfIntVec next;
        *work += basis.data[bidx].cols.len;
        if (*work > opt->max_provenance_work) {
          CfIntVec_free(&cur);
          cf_xg_set_failure(failure, failure_cap, "tierc_cap_work_elim");
          goto done;
        }
        memset(&next, 0, sizeof(next));
        if (!cf_xg_symdiff(&cur, &basis.data[bidx].cols, &next)) {
          CfIntVec_free(&next);
          CfIntVec_free(&cur);
          cf_xg_set_failure(failure, failure_cap, "out of memory");
          goto done;
        }
        CfIntVec_free(&cur);
        cur = next;
        rhs ^= basis.data[bidx].rhs;
      }
    }
    if (cur.len == 0 && !inserted && rhs) {
      CfIntVec_free(&cur);
      result = true;
      goto done;
    }
    CfIntVec_free(&cur);
  }
done:
  cf_xg_u64map_free(&basis_of);
  cf_xg_tierc_basis_vec_free(&basis);
  return result;
}

static bool cf_xg_tierc_first_dependency(const CfXgTiercRowVec* rows,
                                         const CfXorGaussProofOptions* opt,
                                         uint64_t* work, uint64_t deadline_ns,
                                         CfIntVec* dependency, char* failure,
                                         size_t failure_cap) {
  CfXgU64Map basis_of;
  CfXgTiercBasisVec basis;
  size_t i;
  bool ok = false;
  cf_xg_u64map_init(&basis_of);
  memset(&basis, 0, sizeof(basis));
  memset(dependency, 0, sizeof(*dependency));
  for (i = 0; i < rows->len; i++) {
    CfIntVec cur, prov;
    int32_t rhs;
    bool inserted = false;
    if ((i & 255) == 0 && cf_xg_past_deadline(deadline_ns, NULL)) {
      cf_xg_set_failure(failure, failure_cap, "deadline exceeded");
      goto done;
    }
    if (!cf_xg_copy_clause(&rows->data[i].cols, &cur)) {
      cf_xg_set_failure(failure, failure_cap, "out of memory");
      goto done;
    }
    rhs = rows->data[i].rhs ? 1 : 0;
    memset(&prov, 0, sizeof(prov));
    if (!CfIntVec_push(&prov, (int32_t)i)) {
      CfIntVec_free(&cur);
      CfIntVec_free(&prov);
      cf_xg_set_failure(failure, failure_cap, "out of memory");
      goto done;
    }
    while (cur.len > 0) {
      int32_t bidx;
      const int32_t pivot = cur.data[0];
      *work += cur.len + prov.len;
      if (*work > opt->max_provenance_work) {
        CfIntVec_free(&cur);
        CfIntVec_free(&prov);
        cf_xg_set_failure(failure, failure_cap, "tierc_cap_work_elim");
        goto done;
      }
      if (!cf_xg_u64map_get(&basis_of, (uint64_t)(uint32_t)pivot, &bidx)) {
        CfXgTiercBasisRow brow;
        memset(&brow, 0, sizeof(brow));
        brow.cols = cur;
        brow.rhs = rhs;
        brow.prov = prov;
        if (!cf_xg_tierc_basis_vec_push(&basis, brow)) {
          CfIntVec_free(&brow.cols);
          CfIntVec_free(&brow.prov);
          cf_xg_set_failure(failure, failure_cap, "out of memory");
          goto done;
        }
        memset(&cur, 0, sizeof(cur));
        memset(&prov, 0, sizeof(prov));
        if (!cf_xg_u64map_column_for(&basis_of, (uint64_t)(uint32_t)pivot,
                                     &bidx)) {
          cf_xg_set_failure(failure, failure_cap, "out of memory");
          goto done;
        }
        {
          size_t slot = (size_t)cf_xg_hash64((uint64_t)(uint32_t)pivot) &
                        (basis_of.cap - 1);
          while (basis_of.used[slot] &&
                 basis_of.keys[slot] != (uint64_t)(uint32_t)pivot)
            slot = (slot + 1) & (basis_of.cap - 1);
          basis_of.vals[slot] = (int32_t)(basis.len - 1);
        }
        inserted = true;
        break;
      }
      {
        CfIntVec next_cur, next_prov;
        *work += basis.data[bidx].cols.len + basis.data[bidx].prov.len;
        if (*work > opt->max_provenance_work) {
          CfIntVec_free(&cur);
          CfIntVec_free(&prov);
          cf_xg_set_failure(failure, failure_cap, "tierc_cap_work_elim");
          goto done;
        }
        memset(&next_cur, 0, sizeof(next_cur));
        memset(&next_prov, 0, sizeof(next_prov));
        if (!cf_xg_symdiff(&cur, &basis.data[bidx].cols, &next_cur) ||
            !cf_xg_symdiff(&prov, &basis.data[bidx].prov, &next_prov)) {
          CfIntVec_free(&next_cur);
          CfIntVec_free(&next_prov);
          CfIntVec_free(&cur);
          CfIntVec_free(&prov);
          cf_xg_set_failure(failure, failure_cap, "out of memory");
          goto done;
        }
        CfIntVec_free(&cur);
        CfIntVec_free(&prov);
        cur = next_cur;
        prov = next_prov;
        rhs ^= basis.data[bidx].rhs;
        if (prov.len > opt->max_provenance_per_row) {
          CfIntVec_free(&cur);
          CfIntVec_free(&prov);
          cf_xg_set_failure(failure, failure_cap, "tierc_cap_provenance_row");
          goto done;
        }
      }
    }
    if (!inserted && cur.len == 0 && rhs) {
      /* verify by direct symmetric difference */
      CfIntVec acc;
      int32_t acc_rhs = 0;
      size_t t;
      bool oom = false;
      memset(&acc, 0, sizeof(acc));
      *dependency = prov;
      for (t = 0; t < dependency->len; t++) {
        CfIntVec next;
        memset(&next, 0, sizeof(next));
        if (!cf_xg_symdiff(&acc, &rows->data[dependency->data[t]].cols,
                           &next)) {
          CfIntVec_free(&next);
          oom = true;
          break;
        }
        CfIntVec_free(&acc);
        acc = next;
        acc_rhs ^= rows->data[dependency->data[t]].rhs ? 1 : 0;
      }
      CfIntVec_free(&cur);
      if (oom) {
        CfIntVec_free(&acc);
        CfIntVec_free(dependency);
        cf_xg_set_failure(failure, failure_cap, "out of memory");
        goto done;
      }
      if (acc.len != 0 || acc_rhs != 1) {
        CfIntVec_free(&acc);
        CfIntVec_free(dependency);
        cf_xg_set_failure(failure, failure_cap,
                          "tierc_dependency_parity_check_failed");
        goto done;
      }
      CfIntVec_free(&acc);
      ok = true;
      goto done;
    }
    CfIntVec_free(&cur);
    CfIntVec_free(&prov);
  }
  cf_xg_set_failure(failure, failure_cap, "tierc_no_dependency");
  CfIntVec_free(dependency);
done:
  cf_xg_u64map_free(&basis_of);
  cf_xg_tierc_basis_vec_free(&basis);
  return ok;
}

static bool cf_xg_tierc_minimize_dependency(
    const CfXgTiercRowVec* rows, const CfXorGaussProofOptions* opt,
    uint64_t* work, uint64_t deadline_ns, const CfIntVec* combo,
    CfIntVec* dependency, char* failure, size_t failure_cap) {
  size_t ci;
  memset(dependency, 0, sizeof(*dependency));
  if (!cf_xg_copy_clause(combo, dependency)) {
    cf_xg_set_failure(failure, failure_cap, "out of memory");
    return false;
  }
  for (ci = 0; ci < combo->len; ci++) {
    const int32_t idx = combo->data[ci];
    CfIntVec trial_idx;
    CfXgTiercRowVec trial_rows;
    char trial_failure[512];
    size_t t;
    bool inconsistent;
    if (cf_xg_past_deadline(deadline_ns, NULL)) {
      cf_xg_set_failure(failure, failure_cap, "deadline exceeded");
      CfIntVec_free(dependency);
      return false;
    }
    if (!cf_xg_contains_sorted(dependency, idx)) continue;
    memset(&trial_idx, 0, sizeof(trial_idx));
    memset(&trial_rows, 0, sizeof(trial_rows));
    for (t = 0; t < dependency->len; t++) {
      CfXgTiercRow row;
      if (dependency->data[t] == idx) continue;
      if (!CfIntVec_push(&trial_idx, dependency->data[t])) {
        CfIntVec_free(&trial_idx);
        cf_xg_tierc_row_vec_free(&trial_rows);
        cf_xg_set_failure(failure, failure_cap, "out of memory");
        CfIntVec_free(dependency);
        return false;
      }
      memset(&row, 0, sizeof(row));
      if (!cf_xg_copy_clause(&rows->data[dependency->data[t]].cols,
                             &row.cols)) {
        CfIntVec_free(&trial_idx);
        cf_xg_tierc_row_vec_free(&trial_rows);
        cf_xg_set_failure(failure, failure_cap, "out of memory");
        CfIntVec_free(dependency);
        return false;
      }
      row.rhs = rows->data[dependency->data[t]].rhs;
      if (!cf_xg_tierc_row_vec_push(&trial_rows, row)) {
        CfIntVec_free(&row.cols);
        CfIntVec_free(&trial_idx);
        cf_xg_tierc_row_vec_free(&trial_rows);
        cf_xg_set_failure(failure, failure_cap, "out of memory");
        CfIntVec_free(dependency);
        return false;
      }
    }
    memset(trial_failure, 0, sizeof(trial_failure));
    inconsistent = cf_xg_tierc_rows_inconsistent(&trial_rows, opt, work,
                                                 deadline_ns, trial_failure,
                                                 sizeof(trial_failure));
    cf_xg_tierc_row_vec_free(&trial_rows);
    if (inconsistent) {
      CfIntVec_free(dependency);
      *dependency = trial_idx;
    } else if (trial_failure[0] != '\0') {
      CfIntVec_free(&trial_idx);
      cf_xg_set_failure(failure, failure_cap, trial_failure);
      CfIntVec_free(dependency);
      return false;
    } else {
      CfIntVec_free(&trial_idx);
    }
  }
  return true;
}

/* tierc_prim_cited (xor_gauss.cpp:1607-1667) over a flattened eq. */
static bool cf_xg_tierc_prim_cited(const CfCnfFormula* cnf,
                                   const CfXgPrimFlat* eq,
                                   CfIntVec* vars_out, CfIntVec* cited_out,
                                   char* failure, size_t failure_cap) {
  CfXgU64Map first_by_mask;
  size_t k, need, cnt0 = 0, cnt1 = 0, ii;
  int chosen = -1;
  memset(vars_out, 0, sizeof(*vars_out));
  memset(cited_out, 0, sizeof(*cited_out));
  if (!cf_xg_copy_clause(eq->vars, vars_out)) {
    cf_xg_set_failure(failure, failure_cap, "out of memory");
    return false;
  }
  cf_xg_sort_unique(vars_out);
  k = vars_out->len;
  if (k < 2 || k > 12 || vars_out->len != eq->vars->len ||
      eq->clause_indices == NULL) {
    cf_xg_set_failure(failure, failure_cap, "tierc_prim_eq_unsupported");
    return false;
  }
  need = (size_t)1 << (k - 1);
  cf_xg_u64map_init(&first_by_mask);
  for (ii = 0; ii < eq->clause_indices->len; ii++) {
    const size_t idx = (size_t)eq->clause_indices->data[ii];
    const CfIntVec* clause;
    uint64_t mask = 0;
    bool ok = true;
    CfIntVec cvars;
    size_t j;
    if (idx >= cnf->len) continue;
    clause = &cnf->clauses[idx];
    if (clause->len != k) continue;
    memset(&cvars, 0, sizeof(cvars));
    for (j = 0; j < clause->len; j++) {
      const int32_t lit = clause->data[j];
      const int32_t v = cf_xg_lit_var(lit);
      size_t lo = 0, hi = vars_out->len, pos = vars_out->len;
      while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (vars_out->data[mid] < v) lo = mid + 1;
        else if (vars_out->data[mid] > v) hi = mid;
        else {
          pos = mid;
          break;
        }
      }
      if (pos == vars_out->len) {
        ok = false;
        break;
      }
      if (!CfIntVec_push(&cvars, v)) {
        CfIntVec_free(&cvars);
        cf_xg_u64map_free(&first_by_mask);
        cf_xg_set_failure(failure, failure_cap, "out of memory");
        return false;
      }
      if (lit < 0) mask |= (uint64_t)1 << pos;
    }
    if (!ok) {
      CfIntVec_free(&cvars);
      continue;
    }
    cf_xg_sort_unique(&cvars);
    if (!cf_xg_clause_equal(&cvars, vars_out)) {
      CfIntVec_free(&cvars);
      continue;
    }
    CfIntVec_free(&cvars);
    {
      int32_t existing;
      if (!cf_xg_u64map_get(&first_by_mask, mask, &existing)) {
        int32_t col;
        if (!cf_xg_u64map_column_for(&first_by_mask, mask, &col)) {
          cf_xg_u64map_free(&first_by_mask);
          cf_xg_set_failure(failure, failure_cap, "out of memory");
          return false;
        }
        /* rebind value from column counter to clause id */
        {
          size_t slot = (size_t)cf_xg_hash64(mask) & (first_by_mask.cap - 1);
          while (first_by_mask.used[slot] && first_by_mask.keys[slot] != mask)
            slot = (slot + 1) & (first_by_mask.cap - 1);
          first_by_mask.vals[slot] = (int32_t)idx;
        }
      }
    }
  }
  {
    size_t slot;
    for (slot = 0; slot < first_by_mask.cap; slot++) {
      if (!first_by_mask.used[slot]) continue;
      if (cf_xg_popcount64(first_by_mask.keys[slot]) & 1) cnt1++;
      else cnt0++;
    }
  }
  if (cnt0 == need && cnt1 != need) chosen = 0;
  else if (cnt1 == need && cnt0 != need) chosen = 1;
  if (chosen < 0 || (eq->rhs ? 1 : 0) != 1 - chosen) {
    cf_xg_u64map_free(&first_by_mask);
    cf_xg_set_failure(failure, failure_cap,
                      "tierc_prim_no_exact_cited_encoding");
    return false;
  }
  {
    size_t slot;
    for (slot = 0; slot < first_by_mask.cap; slot++) {
      if (!first_by_mask.used[slot]) continue;
      if ((cf_xg_popcount64(first_by_mask.keys[slot]) & 1) == chosen) {
        if (!CfIntVec_push(cited_out, first_by_mask.vals[slot])) {
          cf_xg_u64map_free(&first_by_mask);
          cf_xg_set_failure(failure, failure_cap, "out of memory");
          return false;
        }
      }
    }
  }
  cf_xg_u64map_free(&first_by_mask);
  cf_xg_sort_unique(cited_out);
  return true;
}

/* ---- derived equations (xor_gauss.cpp:2014-2115) ---- */
static int cf_xg_xor_equation_cmp(const CfXorEquation* a,
                                  const CfXorEquation* b) {
  size_t i;
  if (a->vars.len != b->vars.len) return a->vars.len < b->vars.len ? -1 : 1;
  for (i = 0; i < a->vars.len; i++) {
    if (a->vars.data[i] != b->vars.data[i])
      return a->vars.data[i] < b->vars.data[i] ? -1 : 1;
  }
  return (a->rhs > b->rhs) - (a->rhs < b->rhs);
}

static int cf_xg_xor_equation_qcmp(const void* a, const void* b) {
  return cf_xg_xor_equation_cmp((const CfXorEquation*)a,
                                (const CfXorEquation*)b);
}

/* Returns false only on OOM. Deadline bail leaves *out empty and
 * *pairs_examined_out == 0, exactly as upstream returns {}. */
static bool cf_xg_derive_equations_from_basis(
    const CfXorEquationVec* basis_rows, size_t max_equations, size_t kmax,
    size_t max_pairs, size_t* pairs_examined_out, uint64_t deadline_ns,
    CfXorEquationVec* out) {
  CfXorEquationVec basis, candidates;
  CfXgClauseMap seen;
  size_t examined = 0, i;
  if (pairs_examined_out != NULL) *pairs_examined_out = 0;
  memset(&basis, 0, sizeof(basis));
  memset(&candidates, 0, sizeof(candidates));
  cf_xg_clausemap_init(&seen);
  if (max_equations == 0 || kmax == 0 || basis_rows->len == 0) return true;
  for (i = 0; i < basis_rows->len; i++) {
    CfXorEquation eq;
    memset(&eq, 0, sizeof(eq));
    if (!cf_xg_copy_clause(&basis_rows->data[i].vars, &eq.vars)) goto oom;
    eq.rhs = basis_rows->data[i].rhs ? 1 : 0;
    cf_xg_sort_unique(&eq.vars);
    if (eq.vars.len == 0) {
      CfIntVec_free(&eq.vars);
      continue;
    }
    if (!cf_xor_equation_vec_push(&basis, eq)) {
      CfIntVec_free(&eq.vars);
      goto oom;
    }
  }
  if (basis.len > 1)
    qsort(basis.data, basis.len, sizeof(CfXorEquation),
          cf_xg_xor_equation_qcmp);
  /* basis rows first */
  for (i = 0; i < basis.len; i++) {
    CfIntVec vars;
    int32_t existing;
    if (basis.data[i].vars.len > kmax) continue;
    if (!cf_xg_copy_clause(&basis.data[i].vars, &vars)) goto oom;
    if (cf_xg_clausemap_get(&seen, &vars, &existing) &&
        existing == basis.data[i].rhs) {
      CfIntVec_free(&vars);
      continue;
    }
    if (!cf_xg_clausemap_put(&seen, &vars, basis.data[i].rhs)) {
      CfIntVec_free(&vars);
      goto oom;
    }
    {
      CfXorEquation cand;
      cand.vars = vars;
      cand.rhs = basis.data[i].rhs;
      if (!cf_xor_equation_vec_push(&candidates, cand)) {
        CfIntVec_free(&vars);
        goto oom;
      }
    }
  }
  {
    size_t ii, jj;
    for (ii = 0; ii < basis.len && examined < max_pairs; ii++) {
      for (jj = ii + 1; jj < basis.len && examined < max_pairs; jj++) {
        const CfXorEquation* a = &basis.data[ii];
        const CfXorEquation* b = &basis.data[jj];
        CfIntVec result;
        size_t x = 0, y = 0, common = 0, size_diff;
        bool too_big = false;
        int32_t existing;
        examined++;
        if ((examined & 1023) == 0 &&
            cf_xg_past_deadline(deadline_ns, NULL)) {
          cf_xor_equation_vec_free(&basis);
          cf_xor_equation_vec_free(&candidates);
          cf_xg_clausemap_free(&seen);
          return true;
        }
        size_diff = a->vars.len > b->vars.len ? a->vars.len - b->vars.len
                                              : b->vars.len - a->vars.len;
        if (size_diff > kmax) continue;
        memset(&result, 0, sizeof(result));
        while (x < a->vars.len && y < b->vars.len) {
          if (a->vars.data[x] < b->vars.data[y]) {
            if (!CfIntVec_push(&result, a->vars.data[x++])) {
              CfIntVec_free(&result);
              goto oom;
            }
          } else if (b->vars.data[y] < a->vars.data[x]) {
            if (!CfIntVec_push(&result, b->vars.data[y++])) {
              CfIntVec_free(&result);
              goto oom;
            }
          } else {
            common++;
            x++;
            y++;
          }
          if (result.len > kmax) {
            too_big = true;
            break;
          }
        }
        if (!too_big) {
          while (x < a->vars.len) {
            if (!CfIntVec_push(&result, a->vars.data[x++])) {
              CfIntVec_free(&result);
              goto oom;
            }
            if (result.len > kmax) too_big = true;
          }
        }
        if (!too_big) {
          while (y < b->vars.len) {
            if (!CfIntVec_push(&result, b->vars.data[y++])) {
              CfIntVec_free(&result);
              goto oom;
            }
            if (result.len > kmax) too_big = true;
          }
        }
        if (too_big || common == 0 || result.len == 0) {
          CfIntVec_free(&result);
          continue;
        }
        if (cf_xg_clausemap_get(&seen, &result, &existing) &&
            existing == ((a->rhs ? 1 : 0) ^ (b->rhs ? 1 : 0))) {
          CfIntVec_free(&result);
          continue;
        }
        if (!cf_xg_clausemap_put(&seen, &result,
                                 (a->rhs ? 1 : 0) ^ (b->rhs ? 1 : 0))) {
          CfIntVec_free(&result);
          goto oom;
        }
        {
          CfXorEquation cand;
          cand.vars = result;
          cand.rhs = (a->rhs ? 1 : 0) ^ (b->rhs ? 1 : 0);
          if (!cf_xor_equation_vec_push(&candidates, cand)) {
            CfIntVec_free(&result);
            goto oom;
          }
        }
      }
    }
  }
  if (pairs_examined_out != NULL) *pairs_examined_out = examined;
  if (candidates.len > 1)
    qsort(candidates.data, candidates.len, sizeof(CfXorEquation),
          cf_xg_xor_equation_qcmp);
  if (candidates.len > max_equations) {
    size_t t;
    for (t = max_equations; t < candidates.len; t++)
      CfIntVec_free(&candidates.data[t].vars);
    candidates.len = max_equations;
  }
  *out = candidates;
  memset(&candidates, 0, sizeof(candidates));
  cf_xor_equation_vec_free(&basis);
  cf_xor_equation_vec_free(&candidates);
  cf_xg_clausemap_free(&seen);
  return true;
oom:
  cf_xor_equation_vec_free(&basis);
  cf_xor_equation_vec_free(&candidates);
  cf_xg_clausemap_free(&seen);
  return false;
}

/* ---- window equations + analyze implementation ---- */
typedef struct {
  int32_t supers[3][2];
  int32_t rhs;
  CfU64Vec clause_indices;
} CfXgWindowEq;

typedef struct {
  CfXgWindowEq* data;
  size_t len;
  size_t cap;
} CfXgWindowVec;

static bool cf_xg_window_vec_push(CfXgWindowVec* v, CfXgWindowEq eq) {
  void* next = cf_grow_bytes(v->data, &v->cap, v->len + 1, sizeof(CfXgWindowEq));
  if (next == NULL) return false;
  v->data = (CfXgWindowEq*)next;
  v->data[v->len++] = eq;
  return true;
}

static void cf_xg_window_vec_free(CfXgWindowVec* v) {
  size_t i;
  for (i = 0; i < v->len; i++) CfU64Vec_free(&v->data[i].clause_indices);
  free(v->data);
  memset(v, 0, sizeof(*v));
}

static void cf_xg_result_reset(CfXorGaussResult* r) {
  cf_xor_equation_vec_free(&r->derived_equations);
  memset(r, 0, sizeof(*r));
  cf_xor_equation_vec_init(&r->derived_equations);
}

static bool cf_xg_block_satisfied(const CfCnfFormula* cnf, size_t l, size_t r,
                                  const int32_t* vars, int assignment,
                                  signed char* block_sat,
                                  size_t* clause_visits) {
  signed char cached = block_sat[assignment];
  bool satisfied = true;
  size_t ci;
  if (cached != -1) return cached != 0;
  for (ci = l; ci < r && satisfied; ci++) {
    const CfIntVec* clause = &cnf->clauses[ci];
    bool clause_sat = false;
    size_t j;
    for (j = 0; j < clause->len; j++) {
      const int32_t literal = clause->data[j];
      int pos = -1, i;
      bool value;
      (*clause_visits)++;
      for (i = 0; i < 6; i++) {
        if (vars[i] == cf_xg_lit_var(literal)) {
          pos = i;
          break;
        }
      }
      value = ((assignment >> pos) & 1) != 0;
      if ((literal > 0 && value) || (literal < 0 && !value)) {
        clause_sat = true;
        break;
      }
    }
    satisfied = clause_sat;
  }
  block_sat[assignment] = satisfied ? 1 : 0;
  return satisfied;
}

/* Dense elimination over flat rows with the exact upstream GE
 * counter increments. Returns false only on deadline bail (caller
 * discards everything); *bail_out distinguishes it from success. */
static bool cf_xg_dense_eliminate_ge(uint64_t* rows, unsigned char* rhs,
                                     size_t n, size_t cols, size_t words,
                                     uint64_t deadline_ns, const bool* cancel,
                                     CfXorGaussResult* ge, size_t* rank_out,
                                     bool* inconsistent_out) {
  size_t rank = 0, col, i;
  bool inconsistent = false;
  for (col = 0; col < cols && rank < n; col++) {
    size_t pivot = n, ii;
    if ((col & 1023) == 0 && cf_xg_past_deadline(deadline_ns, cancel))
      return false;
    for (ii = rank; ii < n; ii++) {
      ge->ge_rows_touched++;
      if ((rows[ii * words + col / 64] >> (col % 64)) & 1ULL) {
        pivot = ii;
        break;
      }
    }
    if (pivot == n) continue;
    if (pivot != rank) {
      size_t w;
      uint64_t tmpw;
      unsigned char tmpr;
      for (w = 0; w < words; w++) {
        tmpw = rows[pivot * words + w];
        rows[pivot * words + w] = rows[rank * words + w];
        rows[rank * words + w] = tmpw;
      }
      tmpr = rhs[pivot];
      rhs[pivot] = rhs[rank];
      rhs[rank] = tmpr;
    }
    for (ii = rank + 1; ii < n; ii++) {
      size_t w;
      if (!((rows[ii * words + col / 64] >> (col % 64)) & 1ULL)) continue;
      ge->ge_rows_touched++;
      for (w = 0; w < words; w++) {
        ge->ge_wordops++;
        ge->ge_row_entries_scanned +=
            (size_t)cf_xg_popcount64(rows[ii * words + w]);
        rows[ii * words + w] ^= rows[rank * words + w];
      }
      rhs[ii] ^= rhs[rank];
    }
    rank++;
  }
  *rank_out = rank;
  for (i = 0; i < n; i++) {
    bool all_zero = true;
    size_t w;
    if ((i & 1023) == 0 && cf_xg_past_deadline(deadline_ns, cancel))
      return false;
    for (w = 0; w < words; w++) {
      ge->ge_wordops++;
      all_zero = all_zero && rows[i * words + w] == 0;
    }
    if (all_zero && rhs[i]) inconsistent = true;
  }
  *inconsistent_out = inconsistent;
  return true;
}

static bool cf_xg_alloc_rows(size_t n, size_t words, uint64_t** rows_out,
                             unsigned char** rhs_out) {
  uint64_t* rows;
  unsigned char* rhs;
  if (n > 0 && words > 0 && n > SIZE_MAX / (words * sizeof(uint64_t)))
    return false;
  rows = (uint64_t*)cfp_calloc(n != 0 ? n : 1,
                               words != 0 ? words * sizeof(uint64_t)
                                          : sizeof(uint64_t));
  rhs = (unsigned char*)cfp_calloc(n != 0 ? n : 1, 1);
  if (rows == NULL || rhs == NULL) {
    free(rows);
    free(rhs);
    return false;
  }
  *rows_out = rows;
  *rhs_out = rhs;
  return true;
}

/* analyze_xor_gauss_impl (xor_gauss.cpp:2123-2493). window_out (when
 * non-NULL) receives a deep copy of the verified window equations
 * at the upstream assignment point (after the window loop, before
 * later deadline bails discard `result`). */
static bool cf_xg_analyze_impl(const CfCnfFormula* cnf,
                               CfXgWindowVec* window_out,
                               size_t max_derived_equations,
                               size_t derived_kmax, size_t derived_max_pairs,
                               uint64_t deadline_ns, const bool* cancel,
                               CfXorGaussResult* result) {
  const size_t k_max_window_clauses = 24;
  const size_t k_clause_visit_budget = 2000000;
  const size_t window_budget =
      cnf->len > k_clause_visit_budget / 8
          ? k_clause_visit_budget
          : (cnf->len * 8 < k_clause_visit_budget ? cnf->len * 8
                                                  : k_clause_visit_budget);
  CfXgWindowVec equations;
  CfXgPrimRecordVec prim_records;
  CfXgPrimFlatVec prim_flat;
  CfXorEquationVec prim_basis_rows;
  size_t clause_visits = 0, windows_tried = 0, l = 0;
  bool window_inconsistent = false, prim_inconsistent = false;
  bool prim_cap_visits = false;

  memset(&equations, 0, sizeof(equations));
  memset(&prim_records, 0, sizeof(prim_records));
  memset(&prim_flat, 0, sizeof(prim_flat));
  cf_xor_equation_vec_init(&prim_basis_rows);

  while (l < cnf->len) {
    int32_t vars[6] = {0, 0, 0, 0, 0, 0};
    int nvars = 0;
    size_t r = l;
    bool budget_exceeded = false;
    bool verified = false;
    if ((windows_tried & 63) == 0 &&
        cf_xg_past_deadline(deadline_ns, cancel)) {
      cf_xg_window_vec_free(&equations);
      cf_xg_result_reset(result);
      return true;
    }
    if (clause_visits > k_clause_visit_budget ||
        windows_tried > window_budget)
      break;
    windows_tried++;
    while (r < cnf->len && r - l < k_max_window_clauses) {
      const CfIntVec* clause = &cnf->clauses[r];
      int32_t added[6];
      int nadded = 0;
      bool fits = true;
      size_t j;
      if (++clause_visits > k_clause_visit_budget) {
        budget_exceeded = true;
        break;
      }
      for (j = 0; j < clause->len; j++) {
        const int32_t variable = cf_xg_lit_var(clause->data[j]);
        bool known = false;
        int i;
        for (i = 0; i < nvars && !known; i++) known = vars[i] == variable;
        for (i = 0; i < nadded && !known; i++) known = added[i] == variable;
        if (known) continue;
        if (nvars + nadded >= 6) {
          fits = false;
          break;
        }
        added[nadded++] = variable;
      }
      if (!fits) break;
      {
        int i;
        for (i = 0; i < nadded; i++) vars[nvars++] = added[i];
      }
      r++;
    }
    if (budget_exceeded) break;
    if (nvars == 6 && r > l) {
      signed char block_sat[64];
      bool verification_budget_exceeded = false;
      int partner0;
      for (partner0 = 0; partner0 < 64; partner0++) block_sat[partner0] = -1;
      for (partner0 = 1; partner0 < 6 && !verified &&
                          !verification_budget_exceeded;
           partner0++) {
        int32_t rest[4];
        int nrest = 0, i, partner1;
        for (i = 0; i < 6; i++)
          if (i != 0 && i != partner0) rest[nrest++] = i;
        for (partner1 = 1; partner1 < 4 && !verified &&
                            !verification_budget_exceeded;
             partner1++) {
          int32_t last[2];
          int nlast = 0;
          int32_t pairs[3][2];
          bool match0 = true, match1 = true;
          int assignment;
          for (i = 0; i < 4; i++)
            if (i != 0 && i != partner1)
              last[nlast++] = rest[i];
          pairs[0][0] = 0;
          pairs[0][1] = partner0;
          pairs[1][0] = rest[0];
          pairs[1][1] = rest[partner1];
          pairs[2][0] = last[0];
          pairs[2][1] = last[1];
          for (assignment = 0; assignment < 64; assignment++) {
            int xorsum = 0, k;
            bool sat;
            for (k = 0; k < 3; k++) {
              const int ori = ((assignment >> pairs[k][0]) & 1) |
                              ((assignment >> pairs[k][1]) & 1);
              xorsum ^= ori;
            }
            sat = cf_xg_block_satisfied(cnf, l, r, vars, assignment, block_sat,
                                        &clause_visits);
            if (clause_visits > k_clause_visit_budget) {
              verification_budget_exceeded = true;
              break;
            }
            if (sat != (xorsum == 0)) match0 = false;
            if (sat != (xorsum != 0)) match1 = false;
            if (!match0 && !match1) break;
          }
          if ((match0 || match1) && !verification_budget_exceeded) {
            CfXgWindowEq equation;
            size_t k, ci;
            memset(&equation, 0, sizeof(equation));
            equation.rhs = match1 ? 1 : 0;
            for (k = 0; k < 3; k++) {
              int32_t a = vars[pairs[k][0]];
              int32_t b = vars[pairs[k][1]];
              if (a > b) {
                const int32_t t = a;
                a = b;
                b = t;
              }
              equation.supers[k][0] = a;
              equation.supers[k][1] = b;
            }
            /* sort the 3 supers lexicographically (bubble) */
            {
              int x, y;
              for (x = 0; x < 3; x++)
                for (y = x + 1; y < 3; y++) {
                  if (equation.supers[y][0] < equation.supers[x][0] ||
                      (equation.supers[y][0] == equation.supers[x][0] &&
                       equation.supers[y][1] < equation.supers[x][1])) {
                    int32_t t0 = equation.supers[x][0];
                    int32_t t1 = equation.supers[x][1];
                    equation.supers[x][0] = equation.supers[y][0];
                    equation.supers[x][1] = equation.supers[y][1];
                    equation.supers[y][0] = t0;
                    equation.supers[y][1] = t1;
                  }
                }
            }
            for (ci = l; ci < r; ci++) {
              if (!CfU64Vec_push(&equation.clause_indices, (uint64_t)ci)) {
                CfU64Vec_free(&equation.clause_indices);
                cf_xg_window_vec_free(&equations);
                return false;
              }
            }
            if (!cf_xg_window_vec_push(&equations, equation)) {
              CfU64Vec_free(&equation.clause_indices);
              cf_xg_window_vec_free(&equations);
              return false;
            }
            verified = true;
          }
        }
      }
    }
    l = verified ? r : l + 1;
  }

  result->ge_det_visits_win = clause_visits;
  if (clause_visits > k_clause_visit_budget)
    result->ge_abstain_cap_visits_win++;
  if (window_out != NULL) {
    size_t i;
    for (i = 0; i < equations.len; i++) {
      CfXgWindowEq copy = equations.data[i];
      memset(&copy.clause_indices, 0, sizeof(copy.clause_indices));
      if (equations.data[i].clause_indices.len > 0) {
        if (!CfU64Vec_reserve(&copy.clause_indices,
                              equations.data[i].clause_indices.len)) {
          cf_xg_window_vec_free(&equations);
          cf_xg_window_vec_free(window_out);
          return false;
        }
        memcpy(copy.clause_indices.data,
               equations.data[i].clause_indices.data,
               equations.data[i].clause_indices.len * sizeof(uint64_t));
        copy.clause_indices.len = equations.data[i].clause_indices.len;
      }
      if (!cf_xg_window_vec_push(window_out, copy)) {
        CfU64Vec_free(&copy.clause_indices);
        cf_xg_window_vec_free(&equations);
        cf_xg_window_vec_free(window_out);
        return false;
      }
    }
  }
  result->blocks = equations.len;
  if (cf_xg_past_deadline(deadline_ns, cancel)) {
    cf_xg_window_vec_free(&equations);
    cf_xg_result_reset(result);
    return true;
  }

  if (equations.len > 0) {
    CfXgU64Map column_of;
    size_t cols, words, i;
    cf_xg_u64map_init(&column_of);
    for (i = 0; i < equations.len; i++) {
      size_t k;
      if ((i & 1023) == 0 && cf_xg_past_deadline(deadline_ns, cancel)) {
        cf_xg_u64map_free(&column_of);
        cf_xg_window_vec_free(&equations);
        cf_xg_result_reset(result);
        return true;
      }
      for (k = 0; k < 3; k++) {
        const uint64_t key =
            ((uint64_t)(uint32_t)equations.data[i].supers[k][0] << 32) |
            (uint64_t)(uint32_t)equations.data[i].supers[k][1];
        int32_t col;
        if (!cf_xg_u64map_column_for(&column_of, key, &col)) {
          cf_xg_u64map_free(&column_of);
          cf_xg_window_vec_free(&equations);
          return false;
        }
      }
    }
    cols = column_of.len;
    words = (cols + 63) / 64;
    result->super_vars = cols;
    {
      bool sparse_done = false;
      if (cf_xg_sparse_warranted(equations.len, cols)) {
        CfXgSparseRow* srows = (CfXgSparseRow*)cfp_calloc(
            equations.len != 0 ? equations.len : 1, sizeof(CfXgSparseRow));
        CfXgSparseStatus sst = CF_XG_SPARSE_OK;
        if (srows == NULL) {
          cf_xg_u64map_free(&column_of);
          cf_xg_window_vec_free(&equations);
          return false;
        }
        for (i = 0; i < equations.len && sst == CF_XG_SPARSE_OK; i++) {
          size_t k;
          int32_t mapped[3];
          if ((i & 1023) == 0 && cf_xg_past_deadline(deadline_ns, cancel)) {
            sst = CF_XG_SPARSE_BAIL;
            break;
          }
          for (k = 0; k < 3; k++) {
            const uint64_t key =
                ((uint64_t)(uint32_t)equations.data[i].supers[k][0] << 32) |
                (uint64_t)(uint32_t)equations.data[i].supers[k][1];
            int32_t col = 0;
            (void)cf_xg_u64map_get(&column_of, key, &col);
            mapped[k] = col;
          }
          sst = cf_xg_sparse_row_build(mapped, 3, equations.data[i].rhs,
                                       &srows[i]);
        }
        if (sst == CF_XG_SPARSE_OK) {
          size_t srank = 0, stouched = 0, swords = 0, sentries = 0;
          bool sinc = false;
          sst = cf_xg_sparse_eliminate(srows, equations.len, cols, deadline_ns,
                                       cancel, &srank, &sinc, &stouched,
                                       &swords, &sentries);
          if (sst == CF_XG_SPARSE_OK) {
            result->ge_rows_touched += stouched;
            result->ge_wordops += swords;
            result->ge_row_entries_scanned += sentries;
            result->rank = srank;
            window_inconsistent = sinc;
            result->ge_sparse_systems++;
            sparse_done = true;
          }
        }
        cf_xg_sparse_rows_free(srows, equations.len);
        if (sst == CF_XG_SPARSE_BAIL) {
          cf_xg_u64map_free(&column_of);
          cf_xg_window_vec_free(&equations);
          cf_xg_result_reset(result);
          return true;
        }
        if (sst == CF_XG_SPARSE_OOM) {
          cf_xg_u64map_free(&column_of);
          cf_xg_window_vec_free(&equations);
          return false;
        }
        if (sst == CF_XG_SPARSE_ABORT) result->ge_sparse_aborts++;
      }
      if (!sparse_done &&
          cf_xg_matrix_skip_logged("window system", equations.len, cols)) {
        result->ge_abstain_matrix_cap++;
      } else if (!sparse_done) {
      uint64_t* rows = NULL;
      unsigned char* rhs = NULL;
      if (!cf_xg_alloc_rows(equations.len, words, &rows, &rhs)) {
        cf_xg_u64map_free(&column_of);
        cf_xg_window_vec_free(&equations);
        return false;
      }
      {
        bool bail = false;
        for (i = 0; i < equations.len; i++) {
          size_t k;
          if ((i & 1023) == 0 &&
              cf_xg_past_deadline(deadline_ns, cancel)) {
            bail = true;
            break;
          }
          for (k = 0; k < 3; k++) {
            const uint64_t key =
                ((uint64_t)(uint32_t)equations.data[i].supers[k][0] << 32) |
                (uint64_t)(uint32_t)equations.data[i].supers[k][1];
            int32_t col = 0;
            size_t c;
            (void)cf_xg_u64map_get(&column_of, key, &col);
            c = (size_t)col;
            rows[i * words + c / 64] ^= (uint64_t)1 << (c % 64);
          }
          rhs[i] = equations.data[i].rhs ? 1 : 0;
        }
        if (!bail) {
          size_t rank = 0;
          bool inc = false;
          if (!cf_xg_dense_eliminate_ge(rows, rhs, equations.len, cols, words,
                                        deadline_ns, cancel, result, &rank,
                                        &inc)) {
            bail = true;
          } else {
            result->rank = rank;
            window_inconsistent = inc;
          }
        }
        free(rows);
        free(rhs);
        if (bail) {
          cf_xg_u64map_free(&column_of);
          cf_xg_window_vec_free(&equations);
          cf_xg_result_reset(result);
          return true;
        }
      }
      }
    }
    cf_xg_u64map_free(&column_of);
  }
  cf_xg_window_vec_free(&equations);

  if (cf_xg_past_deadline(deadline_ns, cancel)) {
    cf_xg_result_reset(result);
    return true;
  }
  if (!cf_xg_detect_prim_records(cnf, deadline_ns, cancel,
                                 &result->ge_det_visits_prim,
                                 &prim_cap_visits, &prim_records)) {
    cf_xg_result_reset(result);
    return false;
  }
  if (prim_cap_visits) result->ge_abstain_cap_visits_prim++;
  if (cf_xg_past_deadline(deadline_ns, cancel)) {
    cf_xg_prim_record_vec_free(&prim_records);
    cf_xg_result_reset(result);
    return true;
  }
  if (!cf_xg_flatten_prim(&prim_records, &prim_flat)) {
    cf_xg_prim_flat_vec_free(&prim_flat);
    cf_xg_prim_record_vec_free(&prim_records);
    cf_xg_result_reset(result);
    return false;
  }
  result->prim_blocks = prim_flat.len;
  if (prim_flat.len > 0) {
    CfXgU64Map column_of;
    size_t cols, words, i;
    cf_xg_u64map_init(&column_of);
    for (i = 0; i < prim_flat.len; i++) {
      size_t j;
      if ((i & 1023) == 0 && cf_xg_past_deadline(deadline_ns, cancel)) {
        cf_xg_u64map_free(&column_of);
        cf_xg_prim_flat_vec_free(&prim_flat);
        cf_xg_prim_record_vec_free(&prim_records);
        cf_xg_result_reset(result);
        return true;
      }
      for (j = 0; j < prim_flat.data[i].vars->len; j++) {
        int32_t col;
        if (!cf_xg_u64map_column_for(
                &column_of,
                (uint64_t)(uint32_t)prim_flat.data[i].vars->data[j], &col)) {
          cf_xg_u64map_free(&column_of);
          cf_xg_prim_flat_vec_free(&prim_flat);
          cf_xg_prim_record_vec_free(&prim_records);
          return false;
        }
      }
    }
    cols = column_of.len;
    words = (cols + 63) / 64;
    result->prim_vars = cols;
    {
      bool sparse_done = false;
      /* Phase-1 boundary: when derived-equation extraction is
       * requested the sparse basis does not feed it, so the prim
       * system stays dense (builder-adjacent consumption). */
      if (max_derived_equations == 0 &&
          cf_xg_sparse_warranted(prim_flat.len, cols)) {
        CfXgSparseRow* srows = (CfXgSparseRow*)cfp_calloc(
            prim_flat.len != 0 ? prim_flat.len : 1, sizeof(CfXgSparseRow));
        CfXgSparseStatus sst = CF_XG_SPARSE_OK;
        if (srows == NULL) {
          cf_xg_u64map_free(&column_of);
          cf_xg_prim_flat_vec_free(&prim_flat);
          cf_xg_prim_record_vec_free(&prim_records);
          return false;
        }
        {
          CfIntVec mapped;
          memset(&mapped, 0, sizeof(mapped));
          for (i = 0; i < prim_flat.len && sst == CF_XG_SPARSE_OK; i++) {
            size_t j;
            if ((i & 1023) == 0 &&
                cf_xg_past_deadline(deadline_ns, cancel)) {
              sst = CF_XG_SPARSE_BAIL;
              break;
            }
            mapped.len = 0;
            for (j = 0; j < prim_flat.data[i].vars->len; j++) {
              int32_t col = 0;
              (void)cf_xg_u64map_get(
                  &column_of,
                  (uint64_t)(uint32_t)prim_flat.data[i].vars->data[j], &col);
              if (!CfIntVec_push(&mapped, col)) {
                sst = CF_XG_SPARSE_OOM;
                break;
              }
            }
            if (sst == CF_XG_SPARSE_OK)
              sst = cf_xg_sparse_row_build(mapped.data, mapped.len,
                                           prim_flat.data[i].rhs, &srows[i]);
          }
          CfIntVec_free(&mapped);
        }
        if (sst == CF_XG_SPARSE_OK) {
          size_t srank = 0, stouched = 0, swords = 0, sentries = 0;
          bool sinc = false;
          sst = cf_xg_sparse_eliminate(srows, prim_flat.len, cols, deadline_ns,
                                       cancel, &srank, &sinc, &stouched,
                                       &swords, &sentries);
          if (sst == CF_XG_SPARSE_OK) {
            result->ge_rows_touched += stouched;
            result->ge_wordops += swords;
            result->ge_row_entries_scanned += sentries;
            result->prim_rank = srank;
            prim_inconsistent = sinc;
            result->ge_sparse_systems++;
            sparse_done = true;
          }
        }
        cf_xg_sparse_rows_free(srows, prim_flat.len);
        if (sst == CF_XG_SPARSE_BAIL) {
          cf_xg_u64map_free(&column_of);
          cf_xg_prim_flat_vec_free(&prim_flat);
          cf_xg_prim_record_vec_free(&prim_records);
          cf_xor_equation_vec_free(&prim_basis_rows);
          if (cf_xg_past_deadline(deadline_ns, cancel)) {
            cf_xg_result_reset(result);
            return true;
          }
          return false;
        }
        if (sst == CF_XG_SPARSE_OOM) {
          cf_xg_u64map_free(&column_of);
          cf_xg_prim_flat_vec_free(&prim_flat);
          cf_xg_prim_record_vec_free(&prim_records);
          return false;
        }
        if (sst == CF_XG_SPARSE_ABORT) result->ge_sparse_aborts++;
      }
      if (!sparse_done &&
          cf_xg_matrix_skip_logged("prim system", prim_flat.len, cols)) {
        result->ge_abstain_matrix_cap++;
      } else if (!sparse_done) {
      uint64_t* rows = NULL;
      unsigned char* rhs = NULL;
      if (!cf_xg_alloc_rows(prim_flat.len, words, &rows, &rhs)) {
        cf_xg_u64map_free(&column_of);
        cf_xg_prim_flat_vec_free(&prim_flat);
        cf_xg_prim_record_vec_free(&prim_records);
        return false;
      }
      {
        bool bail = false;
        for (i = 0; i < prim_flat.len; i++) {
          size_t j;
          if ((i & 1023) == 0 &&
              cf_xg_past_deadline(deadline_ns, cancel)) {
            bail = true;
            break;
          }
          for (j = 0; j < prim_flat.data[i].vars->len; j++) {
            int32_t col = 0;
            size_t c;
            (void)cf_xg_u64map_get(
                &column_of,
                (uint64_t)(uint32_t)prim_flat.data[i].vars->data[j], &col);
            c = (size_t)col;
            if (words > 0) rows[i * words + c / 64] ^= (uint64_t)1 << (c % 64);
          }
          rhs[i] = prim_flat.data[i].rhs ? 1 : 0;
        }
        if (!bail) {
          size_t rank = 0;
          bool inc = false;
          if (!cf_xg_dense_eliminate_ge(rows, rhs, prim_flat.len, cols, words,
                                        deadline_ns, cancel, result, &rank,
                                        &inc)) {
            bail = true;
          } else {
            result->prim_rank = rank;
            prim_inconsistent = inc;
            if (max_derived_equations > 0 && !prim_inconsistent &&
                !window_inconsistent) {
              int32_t* column_var =
                  (int32_t*)cfp_calloc(cols != 0 ? cols : 1, sizeof(int32_t));
              if (column_var == NULL) {
                bail = true;
              } else {
                size_t slot, ri;
                for (slot = 0; slot < column_of.cap; slot++) {
                  if (!column_of.used[slot]) continue;
                  column_var[column_of.vals[slot]] =
                      (int32_t)(uint32_t)column_of.keys[slot];
                }
                for (ri = 0; ri < rank; ri++) {
                  CfXorEquation eq;
                  size_t w;
                  if ((ri & 1023) == 0 &&
                      cf_xg_past_deadline(deadline_ns, cancel)) {
                    bail = true;
                    break;
                  }
                  memset(&eq, 0, sizeof(eq));
                  eq.rhs = rhs[ri] ? 1 : 0;
                  for (w = 0; w < words; w++) {
                    uint64_t word = rows[ri * words + w];
                    while (word != 0) {
                      int bit = 0;
                      uint64_t t = word;
                      while ((t & 1ULL) == 0) {
                        t >>= 1;
                        bit++;
                      }
                      if (!CfIntVec_push(&eq.vars,
                                          column_var[w * 64 + (size_t)bit])) {
                        bail = true;
                        break;
                      }
                      word &= word - 1;
                    }
                    if (bail) break;
                  }
                  if (bail) {
                    CfIntVec_free(&eq.vars);
                    break;
                  }
                  cf_xg_sort_unique(&eq.vars);
                  if (eq.vars.len > 0) {
                    if (!cf_xor_equation_vec_push(&prim_basis_rows, eq)) {
                      CfIntVec_free(&eq.vars);
                      bail = true;
                      break;
                    }
                  } else {
                    CfIntVec_free(&eq.vars);
                  }
                }
                free(column_var);
              }
            }
          }
        }
        free(rows);
        free(rhs);
        if (bail) {
          cf_xg_u64map_free(&column_of);
          cf_xg_prim_flat_vec_free(&prim_flat);
          cf_xg_prim_record_vec_free(&prim_records);
          cf_xor_equation_vec_free(&prim_basis_rows);
          if (cf_xg_past_deadline(deadline_ns, cancel)) {
            cf_xg_result_reset(result);
            return true;
          }
          return false;
        }
      }
      }
    }
    cf_xg_u64map_free(&column_of);
  }
  cf_xg_prim_flat_vec_free(&prim_flat);
  cf_xg_prim_record_vec_free(&prim_records);

  if (cf_xg_past_deadline(deadline_ns, cancel)) {
    cf_xor_equation_vec_free(&prim_basis_rows);
    cf_xg_result_reset(result);
    return true;
  }
  result->prim_inconsistent = prim_inconsistent;
  result->inconsistent = window_inconsistent || prim_inconsistent;
  if (!result->inconsistent && max_derived_equations > 0 &&
      prim_basis_rows.len > 0) {
    if (!cf_xg_derive_equations_from_basis(&prim_basis_rows,
                                           max_derived_equations, derived_kmax,
                                           derived_max_pairs,
                                           &result->derived_pairs_examined,
                                           deadline_ns,
                                           &result->derived_equations)) {
      cf_xor_equation_vec_free(&prim_basis_rows);
      cf_xg_result_reset(result);
      return false;
    }
  }
  cf_xor_equation_vec_free(&prim_basis_rows);
  if (cf_xg_past_deadline(deadline_ns, cancel)) {
    cf_xg_result_reset(result);
    return true;
  }
  return true;
}

bool cf_analyze_xor_gauss(const CfCnfFormula* cnf,
                          size_t max_derived_equations, size_t derived_kmax,
                          size_t derived_max_pairs, uint64_t deadline_ns,
                          const bool* cancel, CfXorGaussResult* result) {
  return cf_xg_analyze_impl(cnf, NULL, max_derived_equations, derived_kmax,
                            derived_max_pairs, deadline_ns, cancel, result);
}

bool cf_append_equations_as_clauses(const CfXorEquation* equations,
                                    size_t n_equations, CfCnfFormula* out,
                                    size_t max_clauses,
                                    size_t kmax_materialize) {
  size_t appended = 0, ei;
  for (ei = 0; ei < n_equations; ei++) {
    CfIntVec sorted, vars;
    size_t i, k, block;
    int32_t rhs;
    unsigned long long total, mask;
    memset(&sorted, 0, sizeof(sorted));
    memset(&vars, 0, sizeof(vars));
    for (i = 0; i < equations[ei].vars.len; i++) {
      if (equations[ei].vars.data[i] > 0) {
        if (!CfIntVec_push(&sorted, equations[ei].vars.data[i])) {
          CfIntVec_free(&sorted);
          return false;
        }
      }
    }
    if (sorted.len > 1)
      qsort(sorted.data, sorted.len, sizeof(int32_t), cf_xg_cmp_i32);
    for (i = 0; i < sorted.len; i++) {
      if (vars.len > 0 && vars.data[vars.len - 1] == sorted.data[i]) {
        vars.len--;
      } else if (!CfIntVec_push(&vars, sorted.data[i])) {
        CfIntVec_free(&sorted);
        CfIntVec_free(&vars);
        return false;
      }
    }
    CfIntVec_free(&sorted);
    k = vars.len;
    if (k == 0 || k > kmax_materialize || k >= 63) {
      CfIntVec_free(&vars);
      continue;
    }
    block = (size_t)1 << (k - 1);
    if (block > max_clauses - appended) {
      CfIntVec_free(&vars);
      break;
    }
    rhs = (equations[ei].rhs & 1) != 0 ? 1 : 0;
    total = 1ULL << k;
    for (mask = 0; mask < total; mask++) {
      CfIntVec clause;
      size_t p;
      if ((cf_xg_popcount64((uint64_t)mask) & 1) == rhs) continue;
      memset(&clause, 0, sizeof(clause));
      for (p = 0; p < k; p++) {
        const bool value = ((mask >> p) & 1ULL) != 0ULL;
        if (!CfIntVec_push(&clause, value ? -vars.data[p] : vars.data[p])) {
          CfIntVec_free(&clause);
          CfIntVec_free(&vars);
          return false;
        }
      }
      if (!cf_cnf_formula_push(out, clause.data, clause.len)) {
        CfIntVec_free(&clause);
        CfIntVec_free(&vars);
        return false;
      }
      CfIntVec_free(&clause);
      appended++;
    }
    CfIntVec_free(&vars);
  }
  return true;
}

/* ---- min-heap of (symdiff size, a, b) pair keys ---- */
typedef struct {
  size_t sz;
  uint64_t a;
  uint64_t b;
} CfXgHeapKey;

typedef struct {
  CfXgHeapKey* data;
  size_t len;
  size_t cap;
} CfXgHeapVec;

static int cf_xg_heap_key_cmp(const CfXgHeapKey* x, const CfXgHeapKey* y) {
  if (x->sz != y->sz) return x->sz < y->sz ? -1 : 1;
  if (x->a != y->a) return x->a < y->a ? -1 : 1;
  if (x->b != y->b) return x->b < y->b ? -1 : 1;
  return 0;
}

static bool cf_xg_heap_push(CfXgHeapVec* h, CfXgHeapKey key) {
  size_t i;
  void* next = cf_grow_bytes(h->data, &h->cap, h->len + 1, sizeof(CfXgHeapKey));
  if (next == NULL) return false;
  h->data = (CfXgHeapKey*)next;
  h->data[h->len++] = key;
  i = h->len - 1;
  while (i > 0) {
    const size_t parent = (i - 1) / 2;
    CfXgHeapKey tmp;
    if (cf_xg_heap_key_cmp(&h->data[i], &h->data[parent]) >= 0) break;
    tmp = h->data[i];
    h->data[i] = h->data[parent];
    h->data[parent] = tmp;
    i = parent;
  }
  return true;
}

static bool cf_xg_heap_pop(CfXgHeapVec* h, CfXgHeapKey* out) {
  size_t i = 0;
  if (h->len == 0) return false;
  *out = h->data[0];
  h->len--;
  if (h->len == 0) return true;
  h->data[0] = h->data[h->len];
  for (;;) {
    const size_t left = i * 2 + 1, right = left + 1;
    size_t smallest = i;
    CfXgHeapKey tmp;
    if (left < h->len &&
        cf_xg_heap_key_cmp(&h->data[left], &h->data[smallest]) < 0)
      smallest = left;
    if (right < h->len &&
        cf_xg_heap_key_cmp(&h->data[right], &h->data[smallest]) < 0)
      smallest = right;
    if (smallest == i) break;
    tmp = h->data[i];
    h->data[i] = h->data[smallest];
    h->data[smallest] = tmp;
    i = smallest;
  }
  return true;
}

/* Push (symdiff size, a, b) when supports share a variable.
 * Returns false only on OOM (size computed via a temp symdiff). */
static bool cf_xg_heap_push_pair(CfXgHeapVec* heap,
                                 const CfIntVec* sup_a,
                                 const CfIntVec* sup_b, size_t a, size_t b) {
  CfIntVec diff;
  CfXgHeapKey key;
  bool ok;
  if (!cf_xg_intersection_nonempty(sup_a, sup_b)) return true;
  memset(&diff, 0, sizeof(diff));
  if (!cf_xg_symdiff(sup_a, sup_b, &diff)) {
    CfIntVec_free(&diff);
    return false;
  }
  key.sz = diff.len;
  key.a = (uint64_t)a;
  key.b = (uint64_t)b;
  CfIntVec_free(&diff);
  ok = cf_xg_heap_push(heap, key);
  return ok;
}

/* ---- saturation (xor_gauss.cpp:1043-1136) ---- */
typedef struct {
  CfIntVec clause;
  int32_t parent_pos;
  int32_t parent_neg;
  int32_t pivot;
  int32_t input_db;
} CfXgSatNode;

typedef struct {
  CfXgSatNode* nodes;
  size_t len;
  size_t cap;
  CfXgClauseMap by_clause;
  bool failed;
  char failure[512];
} CfXgSaturation;

static void cf_xg_saturation_init(CfXgSaturation* s) {
  memset(s, 0, sizeof(*s));
  cf_xg_clausemap_init(&s->by_clause);
}

static void cf_xg_saturation_free(CfXgSaturation* s) {
  size_t i;
  for (i = 0; i < s->len; i++) CfIntVec_free(&s->nodes[i].clause);
  free(s->nodes);
  cf_xg_clausemap_free(&s->by_clause);
  memset(s, 0, sizeof(*s));
}

static bool cf_xg_saturation_push_node(CfXgSaturation* s, CfXgSatNode node) {
  void* next = cf_grow_bytes(s->nodes, &s->cap, s->len + 1, sizeof(CfXgSatNode));
  if (next == NULL) return false;
  s->nodes = (CfXgSatNode*)next;
  s->nodes[s->len++] = node;
  return true;
}

typedef struct {
  int32_t var;
  int32_t pos;
  int32_t neg;
} CfXgPivotInfo;

static int cf_xg_pivot_cmp(const void* a, const void* b) {
  const CfXgPivotInfo* x = (const CfXgPivotInfo*)a;
  const CfXgPivotInfo* y = (const CfXgPivotInfo*)b;
  return (x->var > y->var) - (x->var < y->var);
}

static void cf_xg_build_saturation(const CfXgClauseVec* norm,
                                   const unsigned char* taut,
                                   const CfU64Vec* cluster_indices,
                                   const CfXorGaussProofOptions* opt,
                                   uint64_t deadline_ns,
                                   CfXgSaturation* sat) {
  CfIntVec queue;
  size_t pair_checks = 0, head, ii;
  memset(&queue, 0, sizeof(queue));
  for (ii = 0; ii < cluster_indices->len; ii++) {
    const size_t idx = (size_t)cluster_indices->data[ii];
    CfXgSatNode node;
    int32_t existing;
    int32_t id;
    if (taut[idx]) continue;
    if (cf_xg_clausemap_get(&sat->by_clause, &norm->data[idx], &existing))
      continue;
    memset(&node, 0, sizeof(node));
    if (!cf_xg_copy_clause(&norm->data[idx], &node.clause)) {
      sat->failed = true;
      cf_xg_set_failure(sat->failure, sizeof(sat->failure), "out of memory");
      CfIntVec_free(&queue);
      return;
    }
    node.parent_pos = -1;
    node.parent_neg = -1;
    node.input_db = (int32_t)idx;
    id = (int32_t)sat->len;
    if (!cf_xg_saturation_push_node(sat, node)) {
      CfIntVec_free(&node.clause);
      sat->failed = true;
      cf_xg_set_failure(sat->failure, sizeof(sat->failure), "out of memory");
      CfIntVec_free(&queue);
      return;
    }
    if (!cf_xg_clausemap_emplace(&sat->by_clause, &norm->data[idx], id,
                                 &existing)) {
      sat->failed = true;
      cf_xg_set_failure(sat->failure, sizeof(sat->failure), "out of memory");
      CfIntVec_free(&queue);
      return;
    }
    if (!CfIntVec_push(&queue, id)) {
      sat->failed = true;
      cf_xg_set_failure(sat->failure, sizeof(sat->failure), "out of memory");
      CfIntVec_free(&queue);
      return;
    }
  }
  for (head = 0; head < queue.len && !sat->failed; head++) {
    const int32_t x = queue.data[head];
    const size_t existing = sat->len;
    size_t y;
    if ((head & 1023) == 0 && cf_xg_past_deadline(deadline_ns, NULL)) {
      sat->failed = true;
      cf_xg_set_failure(sat->failure, sizeof(sat->failure),
                        "deadline exceeded");
      break;
    }
    for (y = 0; y < existing && !sat->failed; y++) {
      CfIntVec a, b;
      CfXgPivotInfo* pivots;
      size_t n_pivots = 0, j, pi;
      if ((int32_t)y == x) continue;
      if (!cf_xg_copy_clause(&sat->nodes[x].clause, &a)) {
        sat->failed = true;
        cf_xg_set_failure(sat->failure, sizeof(sat->failure), "out of memory");
        break;
      }
      if (!cf_xg_copy_clause(&sat->nodes[y].clause, &b)) {
        CfIntVec_free(&a);
        sat->failed = true;
        cf_xg_set_failure(sat->failure, sizeof(sat->failure), "out of memory");
        break;
      }
      pivots = (CfXgPivotInfo*)cfp_calloc(a.len != 0 ? a.len : 1,
                                          sizeof(CfXgPivotInfo));
      if (pivots == NULL) {
        CfIntVec_free(&a);
        CfIntVec_free(&b);
        sat->failed = true;
        cf_xg_set_failure(sat->failure, sizeof(sat->failure), "out of memory");
        break;
      }
      for (j = 0; j < a.len; j++) {
        const int32_t lit = a.data[j];
        CfXgPivotInfo info;
        if (!cf_xg_contains_sorted(&b, -lit)) continue;
        info.var = lit > 0 ? lit : -lit;
        if (lit > 0) {
          info.pos = x;
          info.neg = (int32_t)y;
        } else {
          info.pos = (int32_t)y;
          info.neg = x;
        }
        pivots[n_pivots++] = info;
      }
      if (n_pivots > 1)
        qsort(pivots, n_pivots, sizeof(CfXgPivotInfo), cf_xg_pivot_cmp);
      for (pi = 0; pi < n_pivots && !sat->failed; pi++) {
        CfIntVec resolvent;
        int32_t existing2;
        CfXgSatNode node;
        int32_t id;
        if (++pair_checks > opt->max_saturation_pair_checks) {
          sat->failed = true;
          cf_xg_set_failure(sat->failure, sizeof(sat->failure),
                            "saturation pair-check cap exceeded");
          break;
        }
        if ((pair_checks & 1023) == 0 &&
            cf_xg_past_deadline(deadline_ns, NULL)) {
          sat->failed = true;
          cf_xg_set_failure(sat->failure, sizeof(sat->failure),
                            "deadline exceeded");
          break;
        }
        memset(&resolvent, 0, sizeof(resolvent));
        if (!cf_xg_resolvent(&a, &b, pivots[pi].var, &resolvent)) {
          CfIntVec_free(&resolvent);
          sat->failed = true;
          cf_xg_set_failure(sat->failure, sizeof(sat->failure),
                            "out of memory");
          break;
        }
        if (cf_xg_clause_taut(&resolvent)) {
          CfIntVec_free(&resolvent);
          continue;
        }
        if (cf_xg_clausemap_get(&sat->by_clause, &resolvent, &existing2)) {
          CfIntVec_free(&resolvent);
          continue;
        }
        if (sat->len >= opt->max_saturation_clauses) {
          CfIntVec_free(&resolvent);
          sat->failed = true;
          cf_xg_set_failure(sat->failure, sizeof(sat->failure),
                            "saturation clause cap exceeded");
          break;
        }
        memset(&node, 0, sizeof(node));
        node.clause = resolvent;
        node.parent_pos = pivots[pi].pos;
        node.parent_neg = pivots[pi].neg;
        node.pivot = pivots[pi].var;
        node.input_db = -1;
        id = (int32_t)sat->len;
        if (!cf_xg_saturation_push_node(sat, node)) {
          CfIntVec_free(&node.clause);
          sat->failed = true;
          cf_xg_set_failure(sat->failure, sizeof(sat->failure),
                            "out of memory");
          break;
        }
        if (!cf_xg_clausemap_emplace(&sat->by_clause, &resolvent, id,
                                     &existing2)) {
          sat->failed = true;
          cf_xg_set_failure(sat->failure, sizeof(sat->failure),
                            "out of memory");
          break;
        }
        if (!CfIntVec_push(&queue, id)) {
          sat->failed = true;
          cf_xg_set_failure(sat->failure, sizeof(sat->failure),
                            "out of memory");
          break;
        }
      }
      free(pivots);
      CfIntVec_free(&a);
      CfIntVec_free(&b);
    }
  }
  CfIntVec_free(&queue);
}

/* ---- proof emission (xor_gauss.cpp:1138-1179) ---- */
typedef struct {
  const CfXorGaussProofOptions* opt;
  size_t input_clauses;
  CfXgClauseVec db;
  CfXgClauseMap clause_to_db;
  CfLrupLog log;
  size_t resolvents;
  size_t literal_occurrences;
  bool failed;
  char failure[512];
} CfXgEmission;

static void cf_xg_emission_init(CfXgEmission* st,
                                const CfXorGaussProofOptions* opt) {
  memset(st, 0, sizeof(*st));
  st->opt = opt;
  cf_xg_clausemap_init(&st->clause_to_db);
  cf_lrup_log_init(&st->log);
}

static void cf_xg_emission_free(CfXgEmission* st) {
  cf_xg_clause_vec_free(&st->db);
  cf_xg_clausemap_free(&st->clause_to_db);
  cf_lrup_log_free(&st->log);
}

static int64_t cf_xg_emission_reference(const CfXgEmission* st,
                                        int32_t db_index) {
  if (db_index < (int32_t)st->input_clauses) return (int64_t)db_index + 1;
  return -(int64_t)(db_index - (int32_t)st->input_clauses + 1);
}

static int32_t cf_xg_emission_emit(CfXgEmission* st, const CfIntVec* content,
                                   int32_t pos_db, int32_t neg_db) {
  int64_t hints[2];
  CfIntVec copy;
  int32_t id, existing;
  if (st->failed) return -1;
  if (st->resolvents + 1 > st->opt->max_resolvents) {
    st->failed = true;
    cf_xg_set_failure(st->failure, sizeof(st->failure),
                      "resolvent cap exceeded");
    return -1;
  }
  if (st->literal_occurrences + content->len >
      st->opt->max_literal_occurrences) {
    st->failed = true;
    cf_xg_set_failure(st->failure, sizeof(st->failure),
                      "literal occurrence cap exceeded");
    return -1;
  }
  hints[0] = cf_xg_emission_reference(st, pos_db);
  hints[1] = cf_xg_emission_reference(st, neg_db);
  if (!cf_lrup_log_add(&st->log, content->data, content->len, hints, 2)) {
    st->failed = true;
    cf_xg_set_failure(st->failure, sizeof(st->failure), "out of memory");
    return -1;
  }
  if (!cf_xg_copy_clause(content, &copy)) {
    st->failed = true;
    cf_xg_set_failure(st->failure, sizeof(st->failure), "out of memory");
    return -1;
  }
  id = (int32_t)st->db.len;
  if (!cf_xg_clause_vec_push(&st->db, copy)) {
    CfIntVec_free(&copy);
    st->failed = true;
    cf_xg_set_failure(st->failure, sizeof(st->failure), "out of memory");
    return -1;
  }
  if (!cf_xg_clausemap_emplace(&st->clause_to_db, content, id, &existing)) {
    st->failed = true;
    cf_xg_set_failure(st->failure, sizeof(st->failure), "out of memory");
    return -1;
  }
  st->resolvents++;
  st->literal_occurrences += content->len;
  return id;
}

/* ---- Huffman preflight (xor_gauss.cpp:1673-1751) ---- */
static bool cf_xg_proof_preflight(const CfXgClauseVec* supports,
                                  const CfXorGaussProofOptions* opt,
                                  char* failure, size_t failure_cap,
                                  uint64_t deadline_ns) {
  CfXgClauseVec by_seq;
  unsigned char* alive;
  size_t alive_count, pair_polls = 0, a, b, sum_pow2 = 0;
  CfXgHeapVec heap;
  bool ok = true;
  memset(&by_seq, 0, sizeof(by_seq));
  memset(&heap, 0, sizeof(heap));
  alive = (unsigned char*)cfp_calloc(supports->len != 0 ? supports->len : 1, 1);
  if (alive == NULL) {
    cf_xg_set_failure(failure, failure_cap, "out of memory");
    return false;
  }
  for (a = 0; a < supports->len; a++) {
    CfIntVec copy;
    alive[a] = 1;
    if (!cf_xg_copy_clause(&supports->data[a], &copy)) {
      cf_xg_set_failure(failure, failure_cap, "out of memory");
      ok = false;
      break;
    }
    if (!cf_xg_clause_vec_push(&by_seq, copy)) {
      CfIntVec_free(&copy);
      cf_xg_set_failure(failure, failure_cap, "out of memory");
      ok = false;
      break;
    }
  }
  alive_count = by_seq.len;
  if (ok) {
    for (a = 0; a < by_seq.len && ok; a++) {
      for (b = a + 1; b < by_seq.len; b++) {
        if ((++pair_polls & 1023) == 0 &&
            cf_xg_past_deadline(deadline_ns, NULL)) {
          cf_xg_set_failure(failure, failure_cap, "deadline exceeded");
          ok = false;
          break;
        }
        if (!cf_xg_heap_push_pair(&heap, &by_seq.data[a], &by_seq.data[b], a,
                                  b)) {
          cf_xg_set_failure(failure, failure_cap, "out of memory");
          ok = false;
          break;
        }
      }
    }
  }
  while (ok && alive_count > 1) {
    bool found = false;
    size_t lo = 0, hi = 0, fresh, k;
    CfXgHeapKey key;
    CfIntVec uni, newsup;
    if (cf_xg_past_deadline(deadline_ns, NULL)) {
      cf_xg_set_failure(failure, failure_cap, "deadline exceeded");
      ok = false;
      break;
    }
    while (cf_xg_heap_pop(&heap, &key)) {
      lo = (size_t)key.a;
      hi = (size_t)key.b;
      if (alive[lo] && alive[hi]) {
        found = true;
        break;
      }
    }
    if (!found) {
      cf_xg_set_failure(failure, failure_cap,
                        "huffman preflight: no sharing pair remains");
      ok = false;
      break;
    }
    memset(&uni, 0, sizeof(uni));
    if (!cf_xg_union_sorted(&by_seq.data[lo], &by_seq.data[hi], &uni)) {
      CfIntVec_free(&uni);
      cf_xg_set_failure(failure, failure_cap, "out of memory");
      ok = false;
      break;
    }
    if (uni.len > opt->max_union_width) {
      CfIntVec_free(&uni);
      cf_xg_set_failure(failure, failure_cap,
                        "huffman preflight: union width cap exceeded");
      ok = false;
      break;
    }
    if (uni.len >= 64) {
      CfIntVec_free(&uni);
      cf_xg_set_failure(failure, failure_cap,
                        "huffman preflight: union preflight cap exceeded");
      ok = false;
      break;
    }
    sum_pow2 += (size_t)1 << uni.len;
    CfIntVec_free(&uni);
    if (sum_pow2 > opt->max_union_preflight) {
      cf_xg_set_failure(failure, failure_cap,
                        "huffman preflight: union preflight cap exceeded");
      ok = false;
      break;
    }
    memset(&newsup, 0, sizeof(newsup));
    if (!cf_xg_symdiff(&by_seq.data[lo], &by_seq.data[hi], &newsup)) {
      CfIntVec_free(&newsup);
      cf_xg_set_failure(failure, failure_cap, "out of memory");
      ok = false;
      break;
    }
    alive[lo] = 0;
    alive[hi] = 0;
    alive_count--;
    if (!cf_xg_clause_vec_push(&by_seq, newsup)) {
      CfIntVec_free(&newsup);
      cf_xg_set_failure(failure, failure_cap, "out of memory");
      ok = false;
      break;
    }
    {
      unsigned char* nalive =
          (unsigned char*)cfp_realloc(alive, by_seq.len);
      if (nalive == NULL) {
        cf_xg_set_failure(failure, failure_cap, "out of memory");
        ok = false;
        break;
      }
      alive = nalive;
    }
    fresh = by_seq.len - 1;
    alive[fresh] = 1;
    for (k = 0; k + 1 < by_seq.len; k++) {
      if ((++pair_polls & 1023) == 0 &&
          cf_xg_past_deadline(deadline_ns, NULL)) {
        cf_xg_set_failure(failure, failure_cap, "deadline exceeded");
        ok = false;
        break;
      }
      if (k == fresh || !alive[k]) continue;
      if (!cf_xg_heap_push_pair(&heap, &by_seq.data[k], &by_seq.data[fresh], k,
                                fresh)) {
        cf_xg_set_failure(failure, failure_cap, "out of memory");
        ok = false;
        break;
      }
    }
  }
  free(alive);
  free(heap.data);
  cf_xg_clause_vec_free(&by_seq);
  return ok;
}

/* ---- saturation materialization (xor_gauss.cpp:1763-1848) ---- */
typedef struct {
  size_t idx;
  CfIntVec clause;
} CfXgMissing;

typedef struct {
  CfXgMissing* data;
  size_t len;
  size_t cap;
} CfXgMissingVec;

static bool cf_xg_missing_vec_push(CfXgMissingVec* v, CfXgMissing item) {
  void* next = cf_grow_bytes(v->data, &v->cap, v->len + 1, sizeof(CfXgMissing));
  if (next == NULL) return false;
  v->data = (CfXgMissing*)next;
  v->data[v->len++] = item;
  return true;
}

static void cf_xg_missing_vec_free(CfXgMissingVec* v) {
  size_t i;
  for (i = 0; i < v->len; i++) CfIntVec_free(&v->data[i].clause);
  free(v->data);
  memset(v, 0, sizeof(*v));
}

static bool cf_xg_materialize_saturation_targets(
    CfXgEmission* state, const CfXgSaturation* sat,
    const CfXgMissingVec* missing, CfIntVec* item_dbs, char* failure,
    size_t failure_cap, uint64_t deadline_ns) {
  int32_t* materialized = NULL;
  unsigned char* needed = NULL;
  CfIntVec stack;
  size_t node_polls = 0, i;
  bool ok = false;
  memset(&stack, 0, sizeof(stack));
  materialized = (int32_t*)cfp_calloc(sat->len != 0 ? sat->len : 1,
                                      sizeof(int32_t));
  needed =
      (unsigned char*)cfp_calloc(sat->len != 0 ? sat->len : 1, sizeof(unsigned char));
  if (materialized == NULL || needed == NULL) {
    cf_xg_set_failure(failure, failure_cap, "out of memory");
    goto done;
  }
  for (i = 0; i < sat->len; i++) materialized[i] = -1;
  for (i = 0; i < sat->len; i++) {
    if ((++node_polls & 1023) == 0 &&
        cf_xg_past_deadline(deadline_ns, NULL)) {
      cf_xg_set_failure(failure, failure_cap, "deadline exceeded");
      goto done;
    }
    if (sat->nodes[i].input_db >= 0) {
      materialized[i] = sat->nodes[i].input_db;
    } else {
      int32_t found;
      if (cf_xg_clausemap_get(&state->clause_to_db, &sat->nodes[i].clause,
                              &found))
        materialized[i] = found;
    }
  }
  for (i = 0; i < missing->len; i++) {
    int32_t node_id;
    if (!cf_xg_clausemap_get(&sat->by_clause, &missing->data[i].clause,
                             &node_id)) {
      cf_xg_set_failure(failure, failure_cap,
                        "saturation did not derive a target clause");
      goto done;
    }
    if (materialized[node_id] < 0) {
      if (!CfIntVec_push(&stack, node_id)) {
        cf_xg_set_failure(failure, failure_cap, "out of memory");
        goto done;
      }
    }
  }
  while (stack.len > 0) {
    int32_t id_at;
    size_t at;
    if ((++node_polls & 1023) == 0 &&
        cf_xg_past_deadline(deadline_ns, NULL)) {
      cf_xg_set_failure(failure, failure_cap, "deadline exceeded");
      goto done;
    }
    id_at = stack.data[stack.len - 1];
    stack.len--;
    at = (size_t)id_at;
    if (needed[at] || materialized[at] >= 0) continue;
    needed[at] = 1;
    if (sat->nodes[at].parent_pos >= 0 &&
        !CfIntVec_push(&stack, sat->nodes[at].parent_pos)) {
      cf_xg_set_failure(failure, failure_cap, "out of memory");
      goto done;
    }
    if (sat->nodes[at].parent_neg >= 0 &&
        !CfIntVec_push(&stack, sat->nodes[at].parent_neg)) {
      cf_xg_set_failure(failure, failure_cap, "out of memory");
      goto done;
    }
  }
  for (i = 0; i < sat->len; i++) {
    if ((++node_polls & 1023) == 0 &&
        cf_xg_past_deadline(deadline_ns, NULL)) {
      cf_xg_set_failure(failure, failure_cap, "deadline exceeded");
      goto done;
    }
    if (!needed[i] && materialized[i] < 0) continue;
    if (needed[i] && materialized[i] < 0) {
      const CfXgSatNode* node = &sat->nodes[i];
      int32_t found, db;
      if (node->parent_pos < 0 || node->parent_neg < 0 ||
          materialized[node->parent_pos] < 0 ||
          materialized[node->parent_neg] < 0) {
        cf_xg_set_failure(failure, failure_cap,
                          "saturation parent not materialized");
        goto done;
      }
      if (cf_xg_clausemap_get(&state->clause_to_db, &node->clause, &found)) {
        materialized[i] = found;
        continue;
      }
      db = cf_xg_emission_emit(state, &node->clause,
                               materialized[node->parent_pos],
                               materialized[node->parent_neg]);
      if (state->failed) {
        cf_xg_set_failure(failure, failure_cap, state->failure);
        goto done;
      }
      materialized[i] = db;
    }
  }
  for (i = 0; i < missing->len; i++) {
    int32_t node_id, db;
    if (!cf_xg_clausemap_get(&sat->by_clause, &missing->data[i].clause,
                             &node_id)) {
      cf_xg_set_failure(failure, failure_cap,
                        "saturation did not derive a target clause");
      goto done;
    }
    db = materialized[node_id];
    if (db < 0) {
      cf_xg_set_failure(failure, failure_cap,
                        "saturation target not materialized");
      goto done;
    }
    item_dbs->data[missing->data[i].idx] = db;
  }
  ok = true;
done:
  free(materialized);
  free(needed);
  CfIntVec_free(&stack);
  return ok;
}

/* ---- Huffman combine (xor_gauss.cpp:1853-2008) ---- */
typedef struct {
  CfIntVec support;
  int32_t rhs;
  CfIntVec clauses;
} CfXgProofItem;

typedef struct {
  CfXgProofItem* data;
  size_t len;
  size_t cap;
} CfXgProofItemVec;

static bool cf_xg_proof_item_vec_push(CfXgProofItemVec* v, CfXgProofItem item) {
  void* next =
      cf_grow_bytes(v->data, &v->cap, v->len + 1, sizeof(CfXgProofItem));
  if (next == NULL) return false;
  v->data = (CfXgProofItem*)next;
  v->data[v->len++] = item;
  return true;
}

static void cf_xg_proof_item_free(CfXgProofItem* item) {
  CfIntVec_free(&item->support);
  CfIntVec_free(&item->clauses);
  memset(item, 0, sizeof(*item));
}

static void cf_xg_proof_item_vec_free(CfXgProofItemVec* v) {
  size_t i;
  for (i = 0; i < v->len; i++) cf_xg_proof_item_free(&v->data[i]);
  free(v->data);
  memset(v, 0, sizeof(*v));
}

/* items is consumed (by value) on both success and failure. On
 * success *final_item receives the surviving item (owned). */
static bool cf_xg_huffman_combine(CfXgEmission* state, CfXgProofItemVec items,
                                  const CfXorGaussProofOptions* opt,
                                  CfXgProofItem* final_item, char* failure,
                                  size_t failure_cap, uint64_t deadline_ns) {
  CfXgProofItemVec by_seq = items;
  unsigned char* alive = NULL;
  size_t alive_count = by_seq.len, pair_polls = 0, a, b;
  CfXgHeapVec heap;
  bool ok = false;
  memset(&heap, 0, sizeof(heap));
  memset(final_item, 0, sizeof(*final_item));
  alive = (unsigned char*)cfp_calloc(by_seq.len != 0 ? by_seq.len : 1, 1);
  if (alive == NULL) {
    cf_xg_set_failure(failure, failure_cap, "out of memory");
    cf_xg_proof_item_vec_free(&by_seq);
    return false;
  }
  for (a = 0; a < by_seq.len; a++) alive[a] = 1;
  for (a = 0; a < by_seq.len && !state->failed; a++) {
    for (b = a + 1; b < by_seq.len; b++) {
      if ((++pair_polls & 1023) == 0 &&
          cf_xg_past_deadline(deadline_ns, NULL)) {
        cf_xg_set_failure(failure, failure_cap, "deadline exceeded");
        goto done;
      }
      if (!cf_xg_heap_push_pair(&heap, &by_seq.data[a].support,
                                &by_seq.data[b].support, a, b)) {
        cf_xg_set_failure(failure, failure_cap, "out of memory");
        goto done;
      }
    }
  }
  while (alive_count > 1 && !state->failed) {
    bool found = false;
    size_t lo = 0, hi = 0, fresh, k, si;
    CfXgHeapKey key;
    CfIntVec shared, uni, cur, newsup;
    int32_t newrhs;
    bool iter_ok = true;
    if (cf_xg_past_deadline(deadline_ns, NULL)) {
      cf_xg_set_failure(failure, failure_cap, "deadline exceeded");
      goto done;
    }
    while (cf_xg_heap_pop(&heap, &key)) {
      lo = (size_t)key.a;
      hi = (size_t)key.b;
      if (alive[lo] && alive[hi]) {
        found = true;
        break;
      }
    }
    if (!found) {
      cf_xg_set_failure(failure, failure_cap,
                        "huffman combine: no sharing pair remains");
      goto done;
    }
    memset(&shared, 0, sizeof(shared));
    memset(&uni, 0, sizeof(uni));
    memset(&cur, 0, sizeof(cur));
    memset(&newsup, 0, sizeof(newsup));
    if (!cf_xg_intersection(&by_seq.data[lo].support,
                            &by_seq.data[hi].support, &shared)) {
      CfIntVec_free(&shared);
      cf_xg_set_failure(failure, failure_cap, "out of memory");
      goto done;
    }
    if (shared.len == 0) {
      cf_xg_set_failure(failure, failure_cap,
                        "huffman combine: disjoint pair selected");
      CfIntVec_free(&shared);
      goto done;
    }
    if (!cf_xg_union_sorted(&by_seq.data[lo].support,
                            &by_seq.data[hi].support, &uni)) {
      CfIntVec_free(&shared);
      CfIntVec_free(&uni);
      cf_xg_set_failure(failure, failure_cap, "out of memory");
      goto done;
    }
    if (uni.len > opt->max_union_width) {
      CfIntVec_free(&shared);
      CfIntVec_free(&uni);
      cf_xg_set_failure(failure, failure_cap,
                        "huffman combine: union width cap exceeded");
      goto done;
    }
    CfIntVec_free(&uni);
    /* dedupe A+B clauses by content, first-occurrence order */
    {
      CfXgClauseMap seen;
      size_t t;
      cf_xg_clausemap_init(&seen);
      for (t = 0; t < 2 && iter_ok; t++) {
        const CfIntVec* src = t == 0 ? &by_seq.data[lo].clauses
                                     : &by_seq.data[hi].clauses;
        size_t d;
        for (d = 0; d < src->len; d++) {
          int32_t existing;
          const CfIntVec* content = &state->db.data[src->data[d]];
          if (cf_xg_clausemap_get(&seen, content, &existing)) continue;
          if (!cf_xg_clausemap_emplace(&seen, content, 1, &existing) ||
              !CfIntVec_push(&cur, src->data[d])) {
            iter_ok = false;
            break;
          }
        }
      }
      cf_xg_clausemap_free(&seen);
      if (!iter_ok) {
        CfIntVec_free(&shared);
        CfIntVec_free(&cur);
        cf_xg_set_failure(failure, failure_cap, "out of memory");
        goto done;
      }
    }
    for (si = 0; si < shared.len && iter_ok; si++) {
      const int32_t var = shared.data[si];
      CfIntVec pos, neg, rest, next;
      CfXgClauseMap next_contents;
      size_t d, pi2, ni;
      memset(&pos, 0, sizeof(pos));
      memset(&neg, 0, sizeof(neg));
      memset(&rest, 0, sizeof(rest));
      memset(&next, 0, sizeof(next));
      cf_xg_clausemap_init(&next_contents);
      for (d = 0; d < cur.len; d++) {
        const CfIntVec* clause = &state->db.data[cur.data[d]];
        bool pushed;
        if (cf_xg_contains_sorted(clause, var))
          pushed = CfIntVec_push(&pos, cur.data[d]);
        else if (cf_xg_contains_sorted(clause, -var))
          pushed = CfIntVec_push(&neg, cur.data[d]);
        else
          pushed = CfIntVec_push(&rest, cur.data[d]);
        if (!pushed) {
          CfIntVec_free(&pos);
          CfIntVec_free(&neg);
          CfIntVec_free(&rest);
          cf_xg_clausemap_free(&next_contents);
          iter_ok = false;
          break;
        }
      }
      if (!iter_ok) {
        CfIntVec_free(&next);
        break;
      }
      for (d = 0; d < rest.len; d++) {
        int32_t existing;
        if (!cf_xg_clausemap_emplace(&next_contents,
                                     &state->db.data[rest.data[d]], 1,
                                     &existing) ||
            !CfIntVec_push(&next, rest.data[d])) {
          iter_ok = false;
          break;
        }
      }
      if (!iter_ok) {
        CfIntVec_free(&pos);
        CfIntVec_free(&neg);
        CfIntVec_free(&rest);
        CfIntVec_free(&next);
        cf_xg_clausemap_free(&next_contents);
        break;
      }
      for (pi2 = 0; pi2 < pos.len && iter_ok; pi2++) {
        for (ni = 0; ni < neg.len; ni++) {
          CfIntVec resolvent;
          int32_t existing2, db;
          if ((++pair_polls & 1023) == 0 &&
              cf_xg_past_deadline(deadline_ns, NULL)) {
            cf_xg_set_failure(failure, failure_cap, "deadline exceeded");
            iter_ok = false;
            break;
          }
          memset(&resolvent, 0, sizeof(resolvent));
          if (!cf_xg_resolvent(&state->db.data[pos.data[pi2]],
                               &state->db.data[neg.data[ni]], var,
                               &resolvent)) {
            CfIntVec_free(&resolvent);
            cf_xg_set_failure(failure, failure_cap, "out of memory");
            iter_ok = false;
            break;
          }
          if (cf_xg_clause_taut(&resolvent)) {
            CfIntVec_free(&resolvent);
            continue;
          }
          if (cf_xg_clausemap_get(&next_contents, &resolvent, &existing2)) {
            CfIntVec_free(&resolvent);
            continue;
          }
          if (cf_xg_clausemap_get(&state->clause_to_db, &resolvent,
                                  &existing2)) {
            db = existing2;
          } else {
            db = cf_xg_emission_emit(state, &resolvent, pos.data[pi2],
                                     neg.data[ni]);
            if (state->failed) {
              cf_xg_set_failure(failure, failure_cap, state->failure);
              CfIntVec_free(&resolvent);
              iter_ok = false;
              break;
            }
          }
          if (!CfIntVec_push(&next, db)) {
            CfIntVec_free(&resolvent);
            cf_xg_set_failure(failure, failure_cap, "out of memory");
            iter_ok = false;
            break;
          }
          {
            int32_t dummy;
            if (!cf_xg_clausemap_emplace(&next_contents, &resolvent, 1,
                                         &dummy)) {
              CfIntVec_free(&resolvent);
              cf_xg_set_failure(failure, failure_cap, "out of memory");
              iter_ok = false;
              break;
            }
          }
          CfIntVec_free(&resolvent);
        }
      }
      CfIntVec_free(&pos);
      CfIntVec_free(&neg);
      CfIntVec_free(&rest);
      cf_xg_clausemap_free(&next_contents);
      if (!iter_ok) {
        CfIntVec_free(&next);
        break;
      }
      CfIntVec_free(&cur);
      cur = next;
      memset(&next, 0, sizeof(next));
    }
    if (!iter_ok) {
      CfIntVec_free(&shared);
      CfIntVec_free(&cur);
      goto done;
    }
    if (!cf_xg_symdiff(&by_seq.data[lo].support, &by_seq.data[hi].support,
                       &newsup)) {
      CfIntVec_free(&shared);
      CfIntVec_free(&cur);
      CfIntVec_free(&newsup);
      cf_xg_set_failure(failure, failure_cap, "out of memory");
      goto done;
    }
    newrhs = (by_seq.data[lo].rhs ^ by_seq.data[hi].rhs) ? 1 : 0;
    {
      CfXgClauseVec expected;
      CfXgClauseMap got_set, want_set;
      bool invariant = true;
      size_t t;
      int32_t existing;
      memset(&expected, 0, sizeof(expected));
      cf_xg_clausemap_init(&got_set);
      cf_xg_clausemap_init(&want_set);
      if (!cf_xg_expected_encoding(&newsup, newrhs, &expected)) {
        invariant = false;
      }
      for (t = 0; t < cur.len && invariant; t++) {
        if (!cf_xg_clausemap_emplace(&got_set, &state->db.data[cur.data[t]],
                                     1, &existing))
          invariant = false;
      }
      for (t = 0; t < expected.len && invariant; t++) {
        if (!cf_xg_clausemap_emplace(&want_set, &expected.data[t], 1,
                                     &existing))
          invariant = false;
      }
      if (invariant && got_set.len != want_set.len) invariant = false;
      if (invariant) {
        for (t = 0; t < expected.len; t++) {
          if (!cf_xg_clausemap_get(&got_set, &expected.data[t], &existing)) {
            invariant = false;
            break;
          }
        }
      }
      cf_xg_clausemap_free(&got_set);
      cf_xg_clausemap_free(&want_set);
      cf_xg_clause_vec_free(&expected);
      if (!invariant) {
        CfIntVec_free(&shared);
        CfIntVec_free(&cur);
        CfIntVec_free(&newsup);
        cf_xg_set_failure(failure, failure_cap,
                          "huffman combine: encoding invariant mismatch");
        goto done;
      }
    }
    CfIntVec_free(&shared);
    alive[lo] = 0;
    alive[hi] = 0;
    alive_count--;
    {
      CfXgProofItem fresh_item;
      unsigned char* nalive;
      fresh_item.support = newsup;
      fresh_item.rhs = newrhs;
      fresh_item.clauses = cur;
      memset(&newsup, 0, sizeof(newsup));
      memset(&cur, 0, sizeof(cur));
      if (!cf_xg_proof_item_vec_push(&by_seq, fresh_item)) {
        CfIntVec_free(&fresh_item.support);
        CfIntVec_free(&fresh_item.clauses);
        cf_xg_set_failure(failure, failure_cap, "out of memory");
        goto done;
      }
      nalive = (unsigned char*)cfp_realloc(alive, by_seq.len);
      if (nalive == NULL) {
        cf_xg_set_failure(failure, failure_cap, "out of memory");
        goto done;
      }
      alive = nalive;
    }
    fresh = by_seq.len - 1;
    alive[fresh] = 1;
    for (k = 0; k + 1 < by_seq.len; k++) {
      if ((++pair_polls & 1023) == 0 &&
          cf_xg_past_deadline(deadline_ns, NULL)) {
        cf_xg_set_failure(failure, failure_cap, "deadline exceeded");
        ok = false;
        goto done;
      }
      if (k == fresh || !alive[k]) continue;
      if (!cf_xg_heap_push_pair(&heap, &by_seq.data[k].support,
                                &by_seq.data[fresh].support, k, fresh)) {
        cf_xg_set_failure(failure, failure_cap, "out of memory");
        goto done;
      }
    }
  }
  for (a = 0; a < by_seq.len; a++) {
    if (alive[a]) {
      *final_item = by_seq.data[a];
      memset(&by_seq.data[a], 0, sizeof(by_seq.data[a]));
      ok = true;
      break;
    }
  }
  if (!ok && failure[0] == '\0')
    cf_xg_set_failure(failure, failure_cap, "huffman combine: no final item");
done:
  free(alive);
  free(heap.data);
  cf_xg_proof_item_vec_free(&by_seq);
  (void)state;
  return ok && !state->failed;
}

/* ---- CfCnf link providers for cf_gf2dep.c (see file header) ---- */
static bool cf_xg_cf_cnf_append(CfCnf* cnf, const int32_t* clause, size_t n) {
  const size_t need_lits = cnf->nlits + n;
  if (need_lits < cnf->nlits) return false;
  if (!cfcert_grow((void**)&cnf->lits, &cnf->lits_cap, need_lits,
                   sizeof(int32_t)))
    return false;
  if (!cfcert_grow((void**)&cnf->offsets, &cnf->offsets_cap, cnf->nclauses + 2,
                   sizeof(uint64_t)))
    return false;
  cnf->offsets[cnf->nclauses] = (uint64_t)cnf->nlits;
  if (n != 0) memcpy(cnf->lits + cnf->nlits, clause, n * sizeof(int32_t));
  cnf->nlits = need_lits;
  cnf->nclauses++;
  cnf->offsets[cnf->nclauses] = (uint64_t)cnf->nlits;
  return true;
}

void cf_cnf_init(CfCnf* cnf) {
  memset(cnf, 0, sizeof(*cnf));
  cnf->declared_vars = -1;
}

void cf_cnf_free(CfCnf* cnf) {
  free(cnf->lits);
  free(cnf->offsets);
  cf_cnf_init(cnf);
}

bool cf_cnf_from_clauses(const int32_t* const* clauses, const size_t* lens,
                         size_t nclauses, int32_t declared_vars, CfCnf* out) {
  size_t i;
  cf_cnf_init(out);
  out->declared_vars = declared_vars;
  for (i = 0; i < nclauses; i++) {
    const int32_t* clause = clauses != NULL ? clauses[i] : NULL;
    const size_t len = lens != NULL ? lens[i] : 0;
    if (!cf_xg_cf_cnf_append(out, clause, len)) {
      cf_cnf_free(out);
      return false;
    }
  }
  if (out->offsets == NULL) {
    if (!cfcert_grow((void**)&out->offsets, &out->offsets_cap, 1,
                     sizeof(uint64_t))) {
      cf_cnf_free(out);
      return false;
    }
    out->offsets[0] = 0;
  }
  return true;
}

static bool cf_xg_cf_cnf_on_header(void* ctx, int32_t declared_variables) {
  CfCnf* cnf = (CfCnf*)ctx;
  cnf->declared_vars = declared_variables;
  return true;
}

static bool cf_xg_cf_cnf_on_clause(void* ctx, const int32_t* clause, size_t n) {
  return cf_xg_cf_cnf_append((CfCnf*)ctx, clause, n);
}

bool cf_cnf_load(FILE* input, CfCnf* cnf) {
  CfDimacsCallbacks cb;
  int32_t declared = -1;
  cf_cnf_init(cnf);
  cb.ctx = cnf;
  cb.on_header = cf_xg_cf_cnf_on_header;
  cb.on_clause = cf_xg_cf_cnf_on_clause;
  if (!cf_read_dimacs(input, &declared, &cb)) {
    cf_cnf_free(cnf);
    return false;
  }
  if (cnf->offsets == NULL) {
    if (!cfcert_grow((void**)&cnf->offsets, &cnf->offsets_cap, 1,
                     sizeof(uint64_t))) {
      cf_cnf_free(cnf);
      return false;
    }
  }
  if (cnf->nclauses == 0) cnf->offsets[0] = 0;
  return true;
}

bool cf_cnf_load_file(const char* path, CfCnf* cnf) {
  FILE* f = cfcert_fopen(path, "rb");
  bool ok;
  if (f == NULL) {
    cf_cnf_init(cnf);
    return false;
  }
  ok = cf_cnf_load(f, cnf);
  fclose(f);
  return ok;
}

/* Build a checker CfCnf from a CfCnfFormula (copied flat arrays). */
static bool cf_xg_build_cf_cnf(const CfCnfFormula* cnf, CfCnf* out) {
  const int32_t** ptrs = NULL;
  size_t* lens = NULL;
  size_t i;
  bool ok;
  if (cnf->len > 0) {
    ptrs = (const int32_t**)cfp_malloc(cnf->len * sizeof(const int32_t*));
    lens = (size_t*)cfp_malloc(cnf->len * sizeof(size_t));
    if (ptrs == NULL || lens == NULL) {
      free(ptrs);
      free(lens);
      cf_cnf_init(out);
      return false;
    }
    for (i = 0; i < cnf->len; i++) {
      ptrs[i] = cnf->clauses[i].data;
      lens[i] = cnf->clauses[i].len;
    }
  }
  ok = cf_cnf_from_clauses(ptrs, lens, cnf->len, -1, out);
  free(ptrs);
  free(lens);
  return ok;
}

/* ---- checker adapters ---- */
typedef struct {
  CfLrupLogIter iter;
} CfXgLogSourceCtx;

static bool cf_xg_log_source_next(void* ctx, CfLrupStep* out) {
  CfXgLogSourceCtx* c = (CfXgLogSourceCtx*)ctx;
  return cf_lrup_log_iter_next(&c->iter, out);
}

/* Builder deadline for the checker self-checks: cf_now_ns and
 * cfcert_now_ms share the QPF / CLOCK_MONOTONIC epoch, so the
 * ns->ms conversion is exact at ms granularity (0 = no deadline,
 * as upstream time_point::max). */
static CfDeadline cf_xg_checker_deadline(uint64_t deadline_ns) {
  CfDeadline d;
  d.deadline_ms = deadline_ns / 1000000ULL;
  d.cancel = NULL;
  return d;
}

static CfLrupResult cf_xg_check_prim_log(const CfCnf* cnf, CfLrupLog* log,
                                         uint64_t deadline_ns) {
  CfXgLogSourceCtx ctx;
  CfLrupStepSource source;
  CfLrupResult check;
  cf_xgchk_lrup_result_init(&check);
  cf_lrup_log_iter_init(&ctx.iter, log);
  source.ctx = &ctx;
  source.next = cf_xg_log_source_next;
  check = cf_xgchk_check_lrup_steps_source(cnf, source, NULL, 0, NULL, 0,
                                           cf_xg_checker_deadline(deadline_ns));
  cf_lrup_log_iter_free(&ctx.iter);
  return check;
}

static CfLrupResult cf_xg_check_super_text(const CfCnf* cnf, const char* text,
                                           size_t len, uint64_t deadline_ns,
                                           bool* io_ok) {
  CfLrupResult check;
  FILE* f;
  cf_xgchk_lrup_result_init(&check);
  *io_ok = true;
  f = cfcert_tmpfile();
  if (f == NULL) {
    *io_ok = false;
    return check;
  }
  if (len > 0 && fwrite(text, 1, len, f) != len) {
    *io_ok = false;
    fclose(f);
    return check;
  }
  rewind(f);
  check = cf_xgchk_check_lrup(cnf, f, NULL, 0,
                              cf_xg_checker_deadline(deadline_ns));
  fclose(f);
  return check;
}

static bool cf_xg_failure_is_oom(const char* failure) {
  return strcmp(failure, "out of memory") == 0;
}

/* ---- prim proof builder (xor_gauss.cpp:2557-2765) ---- */
typedef struct {
  const CfU64Vec* key;
  CfXgSaturation sat;
} CfXgSatCacheEntry;

typedef struct {
  CfXgSatCacheEntry* data;
  size_t len;
  size_t cap;
} CfXgSatCacheVec;

static void cf_xg_sat_cache_free(CfXgSatCacheVec* v) {
  size_t i;
  for (i = 0; i < v->len; i++) cf_xg_saturation_free(&v->data[i].sat);
  free(v->data);
  memset(v, 0, sizeof(*v));
}

bool cf_build_xor_gauss_prim_proof(const CfCnfFormula* cnf,
                                   const CfXorGaussProofOptions* options_in,
                                   CfXorGaussPrimProofResult* result) {
  CfXorGaussProofOptions local_opt;
  const CfXorGaussProofOptions* opt;
  uint64_t deadline_ns;
  CfXgPrimRecordVec records;
  CfXgPrimFlatVec eqs;
  CfXgClauseVec supports, dep_supports, norm;
  int32_t* rhs_values = NULL;
  unsigned char* taut = NULL;
  CfIntVec dependency;
  CfXgEmission state;
  CfXgSatCacheVec sat_cache;
  CfXgProofItemVec items;
  CfXgProofItem final_item;
  CfXgClauseVec targets;
  CfXgMissingVec missing;
  bool ret = true;
  size_t i;

  memset(&records, 0, sizeof(records));
  memset(&eqs, 0, sizeof(eqs));
  memset(&supports, 0, sizeof(supports));
  memset(&dep_supports, 0, sizeof(dep_supports));
  memset(&norm, 0, sizeof(norm));
  memset(&dependency, 0, sizeof(dependency));
  memset(&sat_cache, 0, sizeof(sat_cache));
  memset(&items, 0, sizeof(items));
  memset(&final_item, 0, sizeof(final_item));
  memset(&targets, 0, sizeof(targets));
  memset(&missing, 0, sizeof(missing));
  cf_xg_emission_init(&state, NULL);

  if (options_in != NULL) {
    local_opt = *options_in;
  } else {
    local_opt = cf_xor_gauss_proof_options_default();
  }
  opt = &local_opt;
  deadline_ns = opt->deadline_ns;
  state.opt = opt;

  if (cf_xg_past_deadline(deadline_ns, NULL)) {
    result->deadline_exceeded = true;
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "deadline exceeded");
    goto done;
  }
  if (!cf_xg_detect_prim_records(cnf, deadline_ns, NULL, NULL, NULL,
                                 &records)) {
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "out of memory");
    ret = false;
    goto done;
  }
  if (cf_xg_past_deadline(deadline_ns, NULL)) {
    result->deadline_exceeded = true;
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "deadline exceeded");
    goto done;
  }
  if (!cf_xg_flatten_prim(&records, &eqs)) {
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "out of memory");
    ret = false;
    goto done;
  }
  if (eqs.len == 0) goto done;
  result->prim_inconsistent =
      cf_xg_prim_inconsistent_bitset(eqs.data, eqs.len, deadline_ns);
  if (cf_xg_past_deadline(deadline_ns, NULL)) {
    result->deadline_exceeded = true;
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "deadline exceeded");
    goto done;
  }
  if (!result->prim_inconsistent) goto done;

  rhs_values = (int32_t*)cfp_calloc(eqs.len, sizeof(int32_t));
  if (rhs_values == NULL) {
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "out of memory");
    ret = false;
    goto done;
  }
  {
    size_t built = 0;
    for (i = 0; i < eqs.len; i++) {
      CfIntVec support;
      if ((++built & 1023) == 0 && cf_xg_past_deadline(deadline_ns, NULL)) {
        result->deadline_exceeded = true;
        cf_xg_set_failure(result->failure, sizeof(result->failure),
                          "deadline exceeded");
        goto done;
      }
      if (!cf_xg_copy_clause(eqs.data[i].vars, &support)) {
        cf_xg_set_failure(result->failure, sizeof(result->failure),
                          "out of memory");
        ret = false;
        goto done;
      }
      cf_xg_sort_unique(&support);
      if (!cf_xg_clause_vec_push(&supports, support)) {
        CfIntVec_free(&support);
        cf_xg_set_failure(result->failure, sizeof(result->failure),
                          "out of memory");
        ret = false;
        goto done;
      }
      rhs_values[i] = eqs.data[i].rhs ? 1 : 0;
    }
  }
  if (!cf_xg_provenance_dependency(&supports, rhs_values, opt, &dependency,
                                   result->failure,
                                   sizeof(result->failure), deadline_ns)) {
    if (cf_xg_past_deadline(deadline_ns, NULL))
      result->deadline_exceeded = true;
    if (cf_xg_failure_is_oom(result->failure)) ret = false;
    goto done;
  }
  result->dependency_size = dependency.len;
  for (i = 0; i < dependency.len; i++) {
    CfIntVec copy;
    if (!cf_xg_copy_clause(&supports.data[dependency.data[i]], &copy)) {
      cf_xg_set_failure(result->failure, sizeof(result->failure),
                        "out of memory");
      ret = false;
      goto done;
    }
    if (!cf_xg_clause_vec_push(&dep_supports, copy)) {
      CfIntVec_free(&copy);
      cf_xg_set_failure(result->failure, sizeof(result->failure),
                        "out of memory");
      ret = false;
      goto done;
    }
  }
  if (!cf_xg_proof_preflight(&dep_supports, opt, result->failure,
                             sizeof(result->failure), deadline_ns)) {
    if (cf_xg_past_deadline(deadline_ns, NULL))
      result->deadline_exceeded = true;
    if (cf_xg_failure_is_oom(result->failure)) ret = false;
    goto done;
  }

  state.input_clauses = cnf->len;
  taut = (unsigned char*)cfp_calloc(cnf->len != 0 ? cnf->len : 1, 1);
  if (taut == NULL) {
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "out of memory");
    ret = false;
    goto done;
  }
  for (i = 0; i < cnf->len; i++) {
    CfIntVec normalized, db_copy;
    int32_t existing;
    if ((i & 1023) == 0 && cf_xg_past_deadline(deadline_ns, NULL)) {
      result->deadline_exceeded = true;
      cf_xg_set_failure(result->failure, sizeof(result->failure),
                        "deadline exceeded");
      goto done;
    }
    if (!cf_xg_copy_clause(&cnf->clauses[i], &normalized)) {
      cf_xg_set_failure(result->failure, sizeof(result->failure),
                        "out of memory");
      ret = false;
      goto done;
    }
    cf_xg_sort_unique(&normalized);
    taut[i] = cf_xg_clause_taut(&normalized) ? 1 : 0;
    if (!cf_xg_clause_vec_push(&norm, normalized)) {
      CfIntVec_free(&normalized);
      cf_xg_set_failure(result->failure, sizeof(result->failure),
                        "out of memory");
      ret = false;
      goto done;
    }
    /* norm now owns `normalized`; copy again for state.db */
    if (!cf_xg_copy_clause(&norm.data[i], &db_copy)) {
      cf_xg_set_failure(result->failure, sizeof(result->failure),
                        "out of memory");
      ret = false;
      goto done;
    }
    if (!cf_xg_clause_vec_push(&state.db, db_copy)) {
      CfIntVec_free(&db_copy);
      cf_xg_set_failure(result->failure, sizeof(result->failure),
                        "out of memory");
      ret = false;
      goto done;
    }
    if (!taut[i] &&
        !cf_xg_clausemap_emplace(&state.clause_to_db, &norm.data[i],
                                 (int32_t)i, &existing)) {
      cf_xg_set_failure(result->failure, sizeof(result->failure),
                        "out of memory");
      ret = false;
      goto done;
    }
  }

  for (i = 0; i < dependency.len; i++) {
    const int32_t j = dependency.data[i];
    const CfXgPrimFlat* eq;
    const CfIntVec* support;
    int32_t rhs;
    CfXgClauseMap cluster_map;
    CfIntVec item_dbs;
    size_t t;
    bool iter_failed = false;
    if (cf_xg_past_deadline(deadline_ns, NULL)) {
      result->deadline_exceeded = true;
      cf_xg_set_failure(result->failure, sizeof(result->failure),
                        "deadline exceeded");
      ret = true;
      goto done_items;
    }
    eq = &eqs.data[j];
    if (eq->clause_indices == NULL) {
      cf_xg_set_failure(result->failure, sizeof(result->failure),
                        "prim equation without retained clause indices");
      goto done_items;
    }
    support = &supports.data[j];
    rhs = rhs_values[j];
    if (support->len > 20) {
      cf_xg_set_failure(result->failure, sizeof(result->failure),
                        "dependency equation support exceeds proof width cap");
      goto done_items;
    }
    cf_xg_clause_vec_free(&targets);
    memset(&targets, 0, sizeof(targets));
    if (!cf_xg_expected_encoding(support, rhs, &targets)) {
      cf_xg_set_failure(result->failure, sizeof(result->failure),
                        "out of memory");
      ret = false;
      goto done_items;
    }
    cf_xg_clausemap_init(&cluster_map);
    memset(&item_dbs, 0, sizeof(item_dbs));
    if (!CfIntVec_reserve(&item_dbs, targets.len)) {
      cf_xg_clausemap_free(&cluster_map);
      cf_xg_set_failure(result->failure, sizeof(result->failure),
                        "out of memory");
      ret = false;
      goto done_items;
    }
    item_dbs.len = targets.len;
    for (t = 0; t < targets.len; t++) item_dbs.data[t] = -1;
    {
      size_t k;
      for (k = 0; k < eq->clause_indices->len; k++) {
        const size_t idx = (size_t)eq->clause_indices->data[k];
        int32_t existing;
        if (taut[idx]) continue;
        if (!cf_xg_clausemap_emplace(&cluster_map, &norm.data[idx],
                                     (int32_t)idx, &existing)) {
          cf_xg_set_failure(result->failure, sizeof(result->failure),
                            "out of memory");
          ret = false;
          iter_failed = true;
          break;
        }
      }
    }
    if (iter_failed) {
      cf_xg_clausemap_free(&cluster_map);
      CfIntVec_free(&item_dbs);
      goto done_items;
    }
    for (t = 0; t < targets.len; t++) {
      int32_t found;
      if (cf_xg_clausemap_get(&cluster_map, &targets.data[t], &found)) {
        item_dbs.data[t] = found;
        continue;
      }
      if (cf_xg_clausemap_get(&state.clause_to_db, &targets.data[t], &found)) {
        item_dbs.data[t] = found;
        continue;
      }
      {
        CfXgMissing miss;
        miss.idx = t;
        if (!cf_xg_copy_clause(&targets.data[t], &miss.clause)) {
          cf_xg_set_failure(result->failure, sizeof(result->failure),
                            "out of memory");
          ret = false;
          iter_failed = true;
          break;
        }
        if (!cf_xg_missing_vec_push(&missing, miss)) {
          CfIntVec_free(&miss.clause);
          cf_xg_set_failure(result->failure, sizeof(result->failure),
                            "out of memory");
          ret = false;
          iter_failed = true;
          break;
        }
      }
    }
    cf_xg_clausemap_free(&cluster_map);
    if (iter_failed) {
      CfIntVec_free(&item_dbs);
      goto done_items;
    }
    if (missing.len > 0) {
      CfXgSatCacheEntry* entry = NULL;
      size_t ci2;
      for (ci2 = 0; ci2 < sat_cache.len; ci2++) {
        if (sat_cache.data[ci2].key == eq->clause_indices) {
          entry = &sat_cache.data[ci2];
          break;
        }
      }
      if (entry == NULL) {
        CfXgSatCacheEntry fresh;
        void* next = cf_grow_bytes(sat_cache.data, &sat_cache.cap,
                                   sat_cache.len + 1,
                                   sizeof(CfXgSatCacheEntry));
        if (next == NULL) {
          cf_xg_set_failure(result->failure, sizeof(result->failure),
                            "out of memory");
          ret = false;
          CfIntVec_free(&item_dbs);
          goto done_items;
        }
        sat_cache.data = (CfXgSatCacheEntry*)next;
        fresh.key = eq->clause_indices;
        cf_xg_saturation_init(&fresh.sat);
        cf_xg_build_saturation(&norm, taut, eq->clause_indices, opt,
                               deadline_ns, &fresh.sat);
        sat_cache.data[sat_cache.len++] = fresh;
        entry = &sat_cache.data[sat_cache.len - 1];
      }
      if (entry->sat.failed) {
        cf_xg_set_failure(result->failure, sizeof(result->failure),
                          entry->sat.failure);
        if (strcmp(entry->sat.failure, "deadline exceeded") == 0)
          result->deadline_exceeded = true;
        if (cf_xg_failure_is_oom(result->failure)) ret = false;
        CfIntVec_free(&item_dbs);
        goto done_items;
      }
      if (!cf_xg_materialize_saturation_targets(&state, &entry->sat, &missing,
                                                &item_dbs, result->failure,
                                                sizeof(result->failure),
                                                deadline_ns)) {
        if (cf_xg_past_deadline(deadline_ns, NULL))
          result->deadline_exceeded = true;
        if (cf_xg_failure_is_oom(result->failure)) ret = false;
        CfIntVec_free(&item_dbs);
        goto done_items;
      }
    }
    cf_xg_missing_vec_free(&missing);
    memset(&missing, 0, sizeof(missing));
    {
      CfXgClauseMap got, want;
      bool invariant = true;
      cf_xg_clausemap_init(&got);
      cf_xg_clausemap_init(&want);
      for (t = 0; t < item_dbs.len && invariant; t++) {
        int32_t existing;
        const int32_t db = item_dbs.data[t];
        if (db < 0 || (size_t)db >= state.db.len) {
          invariant = false;
          break;
        }
        if (cf_xg_clausemap_get(&got, &state.db.data[db], &existing)) {
          invariant = false;
          break;
        }
        if (!cf_xg_clausemap_emplace(&got, &state.db.data[db], db, &existing))
          invariant = false;
      }
      for (t = 0; t < targets.len && invariant; t++) {
        int32_t existing;
        if (!cf_xg_clausemap_emplace(&want, &targets.data[t], 1, &existing))
          invariant = false;
      }
      if (invariant && got.len != want.len) invariant = false;
      if (invariant) {
        for (t = 0; t < targets.len; t++) {
          int32_t existing;
          if (!cf_xg_clausemap_get(&got, &targets.data[t], &existing)) {
            invariant = false;
            break;
          }
        }
      }
      cf_xg_clausemap_free(&got);
      cf_xg_clausemap_free(&want);
      if (!invariant) {
        cf_xg_set_failure(result->failure, sizeof(result->failure),
                          "initial item invariant mismatch");
        CfIntVec_free(&item_dbs);
        goto done_items;
      }
    }
    {
      CfXgProofItem item;
      memset(&item, 0, sizeof(item));
      if (!cf_xg_copy_clause(support, &item.support)) {
        cf_xg_set_failure(result->failure, sizeof(result->failure),
                          "out of memory");
        ret = false;
        CfIntVec_free(&item_dbs);
        goto done_items;
      }
      item.rhs = rhs;
      item.clauses = item_dbs;
      if (!cf_xg_proof_item_vec_push(&items, item)) {
        cf_xg_proof_item_free(&item);
        cf_xg_set_failure(result->failure, sizeof(result->failure),
                          "out of memory");
        ret = false;
        goto done_items;
      }
    }
  }
  cf_xg_clause_vec_free(&targets);
  memset(&targets, 0, sizeof(targets));

  if (!cf_xg_huffman_combine(&state, items, opt, &final_item, result->failure,
                             sizeof(result->failure), deadline_ns)) {
    memset(&items, 0, sizeof(items));
    if (cf_xg_past_deadline(deadline_ns, NULL))
      result->deadline_exceeded = true;
    if (cf_xg_failure_is_oom(result->failure)) ret = false;
    goto done;
  }
  memset(&items, 0, sizeof(items));
  if (final_item.support.len != 0 || final_item.rhs != 1 ||
      final_item.clauses.len != 1 ||
      state.db.data[final_item.clauses.data[0]].len != 0) {
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "final item is not the empty clause");
    goto done;
  }
  if (cf_xg_past_deadline(deadline_ns, NULL)) {
    result->deadline_exceeded = true;
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "deadline exceeded");
    goto done;
  }
  {
    CfCnf checker_cnf;
    CfLrupResult check;
    if (!cf_xg_build_cf_cnf(cnf, &checker_cnf)) {
      cf_xg_set_failure(result->failure, sizeof(result->failure),
                        "out of memory");
      ret = false;
      goto done;
    }
    check = cf_xg_check_prim_log(&checker_cnf, &state.log, deadline_ns);
    cf_cnf_free(&checker_cnf);
    if (!check.ok || !check.refuted) {
      if (strcmp(check.message, "deadline exceeded") == 0) {
        result->deadline_exceeded = true;
        cf_xg_set_failure(result->failure, sizeof(result->failure),
                          "deadline exceeded");
      } else {
        cf_xg_set_failuref(result->failure, sizeof(result->failure),
                           "LRUP self-check failed: %s",
                           check.message[0] != '\0' ? check.message
                                                    : "not refuted");
      }
      goto done;
    }
  }
  {
    CfLrupLog* moved =
        (CfLrupLog*)cfp_malloc(sizeof(CfLrupLog));
    if (moved == NULL) {
      cf_xg_set_failure(result->failure, sizeof(result->failure),
                        "out of memory");
      ret = false;
      goto done;
    }
    *moved = state.log;
    memset(&state.log, 0, sizeof(state.log));
    result->proof_log = moved;
  }
  result->proof_available = true;
  result->resolvents = state.resolvents;
  result->failure[0] = '\0';
  goto done;

done_items:
  cf_xg_proof_item_vec_free(&items);
  memset(&items, 0, sizeof(items));
done:
  cf_xg_proof_item_free(&final_item);
  cf_xg_missing_vec_free(&missing);
  cf_xg_clause_vec_free(&targets);
  cf_xg_sat_cache_free(&sat_cache);
  cf_xg_emission_free(&state);
  cf_xg_clause_vec_free(&norm);
  free(taut);
  cf_xg_clause_vec_free(&dep_supports);
  CfIntVec_free(&dependency);
  free(rhs_values);
  cf_xg_clause_vec_free(&supports);
  cf_xg_prim_flat_vec_free(&eqs);
  cf_xg_prim_record_vec_free(&records);
  return ret;
}

bool cf_xor_gauss_prim_proof_write_text(FILE* out,
                                        const CfXorGaussPrimProofResult* result,
                                        uint64_t input_clauses, char* err,
                                        size_t err_cap) {
  if (result == NULL || result->proof_log == NULL) {
    if (err != NULL && err_cap > 0)
      snprintf(err, err_cap, "no prim proof available");
    return false;
  }
  return cf_lrup_log_write_text(out, input_clauses,
                                (const CfLrupLog*)result->proof_log, err,
                                err_cap);
}

/* Standalone binary LRUP writer (iterator-fed form of
 * write_lrup_binary_steps, cf_lrup_binary.c): 'a' <id> <lits> 0
 * <absolute hints> 0 with sign-varint encoding. The chunk writer
 * cf_lrup_log_write_binary emits the cube-package framing instead,
 * so it cannot be used here (cf_solver.c's cf_write_lrup_binary
 * uses the same iterator-fed form for the solver log). */
typedef struct {
  unsigned char* data;
  size_t len;
  size_t cap;
  FILE* output;
  char* err;
  size_t err_cap;
} CfXgBinaryBuffer;

static bool cf_xg_binary_flush(CfXgBinaryBuffer* b) {
  if (b->len == 0) return true;
  if (fwrite(b->data, 1, b->len, b->output) != b->len) {
    cf_xg_set_failure(b->err, b->err_cap, "failed writing binary LRUP output");
    return false;
  }
  b->len = 0;
  return true;
}

static bool cf_xg_binary_byte(CfXgBinaryBuffer* b, unsigned char byte) {
  if (!cfcert_reserve_bytes((void**)&b->data, &b->cap, b->len + 1)) {
    cf_xg_set_failure(b->err, b->err_cap, "failed writing binary LRUP output");
    return false;
  }
  b->data[b->len++] = byte;
  return true;
}

static bool cf_xg_binary_varint(CfXgBinaryBuffer* b, int64_t value) {
  uint64_t encoded;
  if (value >= 0) {
    encoded = (uint64_t)value * 2u;
  } else {
    const uint64_t magnitude = (uint64_t)(-(value + 1)) + 1u;
    if (magnitude > (UINT64_MAX - 1u) / 2u) {
      cf_xg_set_failure(b->err, b->err_cap,
                        "LRUP integer is too large for binary encoding");
      return false;
    }
    encoded = magnitude * 2u + 1u;
  }
  while (encoded >= 128u) {
    if (!cf_xg_binary_byte(b, (unsigned char)(128u | (encoded & 127u))))
      return false;
    encoded >>= 7;
  }
  return cf_xg_binary_byte(b, (unsigned char)encoded);
}

bool cf_xor_gauss_prim_proof_write_binary(FILE* out,
                                          const CfXorGaussPrimProofResult* result,
                                          uint64_t input_clauses, char* err,
                                          size_t err_cap) {
  CfXgBinaryBuffer buffer;
  CfLrupLogIter iter;
  CfLrupStep step;
  uint64_t last_id;
  bool ok = true;
  if (result == NULL || result->proof_log == NULL) {
    if (err != NULL && err_cap > 0)
      snprintf(err, err_cap, "no prim proof available");
    return false;
  }
  if (input_clauses > (uint64_t)INT64_MAX) {
    cf_xg_set_failure(err, err_cap, "too many input clauses for binary LRUP IDs");
    return false;
  }
  memset(&buffer, 0, sizeof(buffer));
  buffer.output = out;
  buffer.err = err;
  buffer.err_cap = err_cap;
  cf_lrup_log_iter_init(&iter, (const CfLrupLog*)result->proof_log);
  last_id = input_clauses;
  while (ok && cf_lrup_log_iter_next(&iter, &step)) {
    size_t j;
    if (step.deletion != 0) {
      const uint64_t deleted =
          cf_xgchk_lrup_clause_id(input_clauses, step.deletion);
      if (deleted > (uint64_t)INT64_MAX) {
        cf_xg_set_failure(err, err_cap,
                          "LRUP deletion ID is too large for binary encoding");
        ok = false;
        break;
      }
      ok = cf_xg_binary_byte(&buffer, (unsigned char)'d') &&
           cf_xg_binary_varint(&buffer, (int64_t)deleted) &&
           cf_xg_binary_varint(&buffer, 0);
    } else {
      if (last_id == (uint64_t)INT64_MAX) {
        cf_xg_set_failure(err, err_cap,
                          "LRUP addition ID is too large for binary encoding");
        ok = false;
        break;
      }
      last_id++;
      ok = cf_xg_binary_byte(&buffer, (unsigned char)'a') &&
           cf_xg_binary_varint(&buffer, (int64_t)last_id);
      for (j = 0; ok && j < step.n_literals; j++) {
        if (step.literals[j] == 0) {
          cf_xg_set_failure(err, err_cap, "zero literal in LRUP step");
          ok = false;
          break;
        }
        ok = cf_xg_binary_varint(&buffer, (int64_t)step.literals[j]);
      }
      if (ok) ok = cf_xg_binary_varint(&buffer, 0);
      for (j = 0; ok && j < step.n_hints; j++) {
        uint64_t hint_id;
        if (step.hints[j] == 0) {
          cf_xg_set_failure(err, err_cap, "zero hint in LRUP step");
          ok = false;
          break;
        }
        hint_id = cf_xgchk_lrup_clause_id(input_clauses, step.hints[j]);
        if (hint_id > (uint64_t)INT64_MAX) {
          cf_xg_set_failure(err, err_cap,
                            "LRUP hint ID is too large for binary encoding");
          ok = false;
          break;
        }
        ok = cf_xg_binary_varint(&buffer, (int64_t)hint_id);
      }
      if (ok) ok = cf_xg_binary_varint(&buffer, 0);
    }
    if (ok && buffer.len >= 65536u) ok = cf_xg_binary_flush(&buffer);
  }
  if (ok && iter.error) {
    cf_xg_set_failure(err, err_cap, "failed reading LRUP log");
    ok = false;
  }
  if (ok) ok = cf_xg_binary_flush(&buffer);
  cf_lrup_log_iter_free(&iter);
  free(buffer.data);
  return ok;
}

/* ---- super proof builder (xor_gauss.cpp:2767-2992) ---- */
typedef struct {
  int32_t aux;
  int32_t a;
  int32_t b;
} CfXgSuperDefine;

typedef struct {
  CfXgSuperDefine* data;
  size_t len;
  size_t cap;
} CfXgSuperDefineVec;

static bool cf_xg_super_define_vec_push(CfXgSuperDefineVec* v,
                                        CfXgSuperDefine def) {
  void* next =
      cf_grow_bytes(v->data, &v->cap, v->len + 1, sizeof(CfXgSuperDefine));
  if (next == NULL) return false;
  v->data = (CfXgSuperDefine*)next;
  v->data[v->len++] = def;
  return true;
}

static uint64_t cf_xg_super_key(int32_t a, int32_t b) {
  return ((uint64_t)(uint32_t)a << 32) | (uint64_t)(uint32_t)b;
}

/* Build supports (toggle-accumulated super columns) + rhs values
 * for window equations. Returns false only on OOM. */
static bool cf_xg_window_supports(const CfXgWindowVec* equations,
                                  CfXgU64Map* column_of,
                                  CfXgClauseVec* supports, int32_t** rhs_out) {
  size_t i;
  int32_t* rhs_values =
      (int32_t*)cfp_calloc(equations->len != 0 ? equations->len : 1,
                           sizeof(int32_t));
  if (rhs_values == NULL) return false;
  for (i = 0; i < equations->len; i++) {
    CfIntVec support;
    size_t k;
    memset(&support, 0, sizeof(support));
    for (k = 0; k < 3; k++) {
      int32_t col;
      CfIntVec single, next;
      if (!cf_xg_u64map_column_for(
              column_of,
              cf_xg_super_key(equations->data[i].supers[k][0],
                              equations->data[i].supers[k][1]),
              &col)) {
        CfIntVec_free(&support);
        free(rhs_values);
        return false;
      }
      memset(&single, 0, sizeof(single));
      memset(&next, 0, sizeof(next));
      if (!CfIntVec_push(&single, col) ||
          !cf_xg_symdiff(&support, &single, &next)) {
        CfIntVec_free(&single);
        CfIntVec_free(&next);
        CfIntVec_free(&support);
        free(rhs_values);
        return false;
      }
      CfIntVec_free(&single);
      CfIntVec_free(&support);
      support = next;
    }
    if (!cf_xg_clause_vec_push(supports, support)) {
      CfIntVec_free(&support);
      free(rhs_values);
      return false;
    }
    rhs_values[i] = equations->data[i].rhs ? 1 : 0;
  }
  *rhs_out = rhs_values;
  return true;
}

bool cf_build_xor_gauss_super_proof(const CfCnfFormula* cnf,
                                    const CfXorGaussProofOptions* options_in,
                                    int32_t declared_variables,
                                    CfXorGaussSuperProofResult* result) {
  const size_t k_max_gauss_equations = 100000;
  const size_t k_max_gauss_supers = 64;
  const size_t k_max_gauss_prims = 12;
  const size_t k_max_super_defines = 1000000;
  const size_t k_max_super_text = 67108864;
  CfXorGaussProofOptions local_opt;
  const CfXorGaussProofOptions* opt;
  uint64_t deadline_ns;
  CfXgWindowVec equations;
  CfXorGaussResult tmp_result;
  CfXgClauseVec supports;
  int32_t* rhs_values = NULL;
  CfXgU64Map column_of;
  CfXgU64Map aux_of;
  CfIntVec dependency;
  CfXgSuperDefineVec defines;
  CfXgStrBuf text;
  bool ret = true;
  size_t i;

  memset(&equations, 0, sizeof(equations));
  cf_xor_gauss_result_init(&tmp_result);
  memset(&supports, 0, sizeof(supports));
  cf_xg_u64map_init(&column_of);
  cf_xg_u64map_init(&aux_of);
  memset(&dependency, 0, sizeof(dependency));
  memset(&defines, 0, sizeof(defines));
  memset(&text, 0, sizeof(text));

  if (options_in != NULL) {
    local_opt = *options_in;
  } else {
    local_opt = cf_xor_gauss_proof_options_default();
  }
  opt = &local_opt;
  deadline_ns = opt->deadline_ns;

  if (cf_xg_past_deadline(deadline_ns, NULL)) {
    result->deadline_exceeded = true;
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "deadline exceeded");
    goto done;
  }
  if (!cf_xg_analyze_impl(cnf, &equations, 0, 6, 200000, deadline_ns, NULL,
                          &tmp_result)) {
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "out of memory");
    ret = false;
    goto done;
  }
  if (cf_xg_past_deadline(deadline_ns, NULL)) {
    result->deadline_exceeded = true;
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "deadline exceeded");
    goto done;
  }
  if (equations.len == 0) goto done;
  if (!cf_xg_window_supports(&equations, &column_of, &supports,
                             &rhs_values)) {
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "out of memory");
    ret = false;
    goto done;
  }
  result->super_inconsistent =
      cf_xg_supports_inconsistent_bitset(&supports, rhs_values, deadline_ns);
  if (cf_xg_past_deadline(deadline_ns, NULL)) {
    result->deadline_exceeded = true;
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "deadline exceeded");
    goto done;
  }
  if (!result->super_inconsistent) goto done;
  if (!cf_xg_provenance_dependency(&supports, rhs_values, opt, &dependency,
                                   result->failure,
                                   sizeof(result->failure), deadline_ns)) {
    if (cf_xg_past_deadline(deadline_ns, NULL))
      result->deadline_exceeded = true;
    if (cf_xg_failure_is_oom(result->failure)) ret = false;
    goto done;
  }
  result->dependency_size = dependency.len;
  if (dependency.len > k_max_gauss_equations) {
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "super dependency exceeds gauss equation cap");
    goto done;
  }
  {
    long long base = declared_variables > 0 ? declared_variables : 0;
    size_t scanned = 0, allocated = 0;
    for (i = 0; i < cnf->len; i++) {
      size_t j;
      if ((++scanned & 1023) == 0 &&
          cf_xg_past_deadline(deadline_ns, NULL)) {
        result->deadline_exceeded = true;
        cf_xg_set_failure(result->failure, sizeof(result->failure),
                          "deadline exceeded");
        goto done;
      }
      for (j = 0; j < cnf->clauses[i].len; j++) {
        const int32_t literal = cnf->clauses[i].data[j];
        const long long variable =
            literal > 0 ? (long long)literal : -(long long)literal;
        if (variable > base) base = variable;
      }
    }
    for (i = 0; i < dependency.len; i++) {
      const CfXgWindowEq* eq = &equations.data[dependency.data[i]];
      int32_t prims[6];
      int n_prims = 0;
      size_t k;
      bool prim_overflow = false;
      if ((++allocated & 1023) == 0 &&
          cf_xg_past_deadline(deadline_ns, NULL)) {
        result->deadline_exceeded = true;
        cf_xg_set_failure(result->failure, sizeof(result->failure),
                          "deadline exceeded");
        goto done;
      }
      if (3 > k_max_gauss_supers) {
        cf_xg_set_failure(result->failure, sizeof(result->failure),
                          "super dependency equation exceeds supers cap");
        goto done;
      }
      for (k = 0; k < 3; k++) {
        int t;
        for (t = 0; t < 2; t++) {
          const int32_t prim = eq->supers[k][t];
          bool known = false;
          int u;
          for (u = 0; u < n_prims; u++) known = known || prims[u] == prim;
          if (!known) {
            if (n_prims < 6) prims[n_prims++] = prim;
            else prim_overflow = true;
          }
        }
      }
      if (prim_overflow || (size_t)n_prims > k_max_gauss_prims) {
        cf_xg_set_failure(result->failure, sizeof(result->failure),
                          "super dependency equation exceeds primitive cap");
        goto done;
      }
      for (k = 0; k < 3; k++) {
        const uint64_t key =
            cf_xg_super_key(eq->supers[k][0], eq->supers[k][1]);
        int32_t aux;
        CfXgSuperDefine def;
        if (cf_xg_u64map_get(&aux_of, key, &aux)) continue;
        if (base >= INT_MAX || defines.len >= k_max_super_defines) {
          cf_xg_set_failure(result->failure, sizeof(result->failure),
                            "super aux variable cap exceeded");
          goto done;
        }
        aux = (int32_t)(++base);
        /* insert with the aux value (not the column counter) */
        {
          int32_t dummy;
          if (!cf_xg_u64map_column_for(&aux_of, key, &dummy)) {
            cf_xg_set_failure(result->failure, sizeof(result->failure),
                              "out of memory");
            ret = false;
            goto done;
          }
          {
            size_t slot =
                (size_t)cf_xg_hash64(key) & (aux_of.cap - 1);
            while (aux_of.used[slot] && aux_of.keys[slot] != key)
              slot = (slot + 1) & (aux_of.cap - 1);
            aux_of.vals[slot] = aux;
          }
        }
        def.aux = aux;
        def.a = eq->supers[k][0];
        def.b = eq->supers[k][1];
        if (!cf_xg_super_define_vec_push(&defines, def)) {
          cf_xg_set_failure(result->failure, sizeof(result->failure),
                            "out of memory");
          ret = false;
          goto done;
        }
      }
    }
    result->supers = defines.len;
  }
  if (!cf_xg_strbuf_append(&text, "c gauss-certificate 1\n")) {
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "out of memory");
    ret = false;
    goto done;
  }
  {
    size_t rendered = 0;
    for (i = 0; i < defines.len; i++) {
      if ((++rendered & 1023) == 0 &&
          cf_xg_past_deadline(deadline_ns, NULL)) {
        result->deadline_exceeded = true;
        cf_xg_set_failure(result->failure, sizeof(result->failure),
                          "deadline exceeded");
        goto done;
      }
      if (!cf_xg_strbuf_append(&text, "define ") ||
          !cf_xg_strbuf_append_ll(&text, defines.data[i].aux) ||
          !cf_xg_strbuf_append(&text, " or ") ||
          !cf_xg_strbuf_append_ll(&text, defines.data[i].a) ||
          !cf_xg_strbuf_append(&text, " ") ||
          !cf_xg_strbuf_append_ll(&text, defines.data[i].b) ||
          !cf_xg_strbuf_append(&text, "\n")) {
        cf_xg_set_failure(result->failure, sizeof(result->failure),
                          "out of memory");
        ret = false;
        goto done;
      }
    }
    if (!cf_xg_strbuf_append(&text, "gauss ") ||
        !cf_xg_strbuf_append_ll(&text, (long long)dependency.len)) {
      cf_xg_set_failure(result->failure, sizeof(result->failure),
                        "out of memory");
      ret = false;
      goto done;
    }
    for (i = 0; i < dependency.len; i++) {
      const CfXgWindowEq* eq = &equations.data[dependency.data[i]];
      size_t k;
      if ((++rendered & 1023) == 0 &&
          cf_xg_past_deadline(deadline_ns, NULL)) {
        result->deadline_exceeded = true;
        cf_xg_set_failure(result->failure, sizeof(result->failure),
                          "deadline exceeded");
        goto done;
      }
      if (!cf_xg_strbuf_append(&text, " ") ||
          !cf_xg_strbuf_append_ll(&text, eq->rhs ? 1 : 0) ||
          !cf_xg_strbuf_append(&text, " 3")) {
        cf_xg_set_failure(result->failure, sizeof(result->failure),
                          "out of memory");
        ret = false;
        goto done;
      }
      for (k = 0; k < 3; k++) {
        int32_t aux = 0;
        (void)cf_xg_u64map_get(
            &aux_of, cf_xg_super_key(eq->supers[k][0], eq->supers[k][1]), &aux);
        if (!cf_xg_strbuf_append(&text, " ") ||
            !cf_xg_strbuf_append_ll(&text, aux)) {
          cf_xg_set_failure(result->failure, sizeof(result->failure),
                            "out of memory");
          ret = false;
          goto done;
        }
      }
    }
    if (!cf_xg_strbuf_append(&text, " 0\n")) {
      cf_xg_set_failure(result->failure, sizeof(result->failure),
                        "out of memory");
      ret = false;
      goto done;
    }
  }
  if (text.len > k_max_super_text) {
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "super certificate exceeds text byte cap");
    goto done;
  }
  if (cf_xg_past_deadline(deadline_ns, NULL)) {
    result->deadline_exceeded = true;
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "deadline exceeded");
    goto done;
  }
  {
    CfCnf checker_cnf;
    CfLrupResult check;
    bool io_ok = true;
    if (!cf_xg_build_cf_cnf(cnf, &checker_cnf)) {
      cf_xg_set_failure(result->failure, sizeof(result->failure),
                        "out of memory");
      ret = false;
      goto done;
    }
    check = cf_xg_check_super_text(&checker_cnf,
                                   text.data != NULL ? text.data : "", text.len,
                                   deadline_ns, &io_ok);
    cf_cnf_free(&checker_cnf);
    if (!io_ok) {
      cf_xg_set_failure(result->failure, sizeof(result->failure),
                        "DEFINE+GAUSS self-check failed: cannot create "
                        "temporary file");
      ret = false;
      goto done;
    }
    if (!check.ok || !check.refuted) {
      if (strcmp(check.message, "deadline exceeded") == 0) {
        result->deadline_exceeded = true;
        cf_xg_set_failure(result->failure, sizeof(result->failure),
                          "deadline exceeded");
      } else {
        cf_xg_set_failuref(result->failure, sizeof(result->failure),
                           "DEFINE+GAUSS self-check failed: %s",
                           check.message[0] != '\0' ? check.message
                                                    : "not refuted");
      }
      goto done;
    }
  }
  result->proof_available = true;
  result->text = text.data;
  result->text_len = text.len;
  memset(&text, 0, sizeof(text));
  result->failure[0] = '\0';
done:
  cf_xg_strbuf_free(&text);
  free(defines.data);
  CfIntVec_free(&dependency);
  free(rhs_values);
  cf_xg_clause_vec_free(&supports);
  cf_xg_u64map_free(&column_of);
  cf_xg_u64map_free(&aux_of);
  cf_xor_gauss_result_free(&tmp_result);
  cf_xg_window_vec_free(&equations);
  return ret;
}

/* ---- Tier-C builder (xor_gauss.cpp:2999-3231) ---- */
static int cf_xg_tierc_order_cmp(size_t a, size_t b,
                                 const CfXgClauseVec* sorted_vars,
                                 const CfXgPrimFlat* eqs) {
  const CfIntVec* x = &sorted_vars->data[a];
  const CfIntVec* y = &sorted_vars->data[b];
  const size_t n = x->len < y->len ? x->len : y->len;
  size_t i;
  int ra, rb;
  for (i = 0; i < n; i++) {
    if (x->data[i] != y->data[i]) return x->data[i] < y->data[i] ? -1 : 1;
  }
  if (x->len != y->len) return x->len < y->len ? -1 : 1;
  ra = eqs[a].rhs ? 1 : 0;
  rb = eqs[b].rhs ? 1 : 0;
  if (ra != rb) return ra < rb ? -1 : 1;
  return 0;
}

static void cf_xg_stable_sort_order(size_t* order, size_t* tmp, size_t lo,
                                    size_t hi,
                                    const CfXgClauseVec* sorted_vars,
                                    const CfXgPrimFlat* eqs) {
  size_t mid, i, j, k;
  if (hi - lo < 2) return;
  mid = lo + (hi - lo) / 2;
  cf_xg_stable_sort_order(order, tmp, lo, mid, sorted_vars, eqs);
  cf_xg_stable_sort_order(order, tmp, mid, hi, sorted_vars, eqs);
  i = lo;
  j = mid;
  k = lo;
  while (i < mid && j < hi) {
    if (cf_xg_tierc_order_cmp(order[i], order[j], sorted_vars, eqs) <= 0)
      tmp[k++] = order[i++];
    else
      tmp[k++] = order[j++];
  }
  while (i < mid) tmp[k++] = order[i++];
  while (j < hi) tmp[k++] = order[j++];
  for (i = lo; i < hi; i++) order[i] = tmp[i];
}

bool cf_build_gf2_tierc_certificate(const CfCnfFormula* cnf,
                                    const CfXorGaussProofOptions* options_in,
                                    CfGf2TierCResult* result) {
  CfXorGaussProofOptions local_opt;
  const CfXorGaussProofOptions* opt;
  uint64_t deadline_ns;
  CfXgPrimRecordVec records;
  CfXgPrimFlatVec eqs;
  CfXgWindowVec equations;
  CfXorGaussResult tmp_result;
  CfXgClauseVec supports;
  int32_t* rhs_values = NULL;
  CfXgU64Map column_of;
  CfXgTiercRowVec rows;
  CfIntVec combo, dependency;
  CfXgStrBuf text;
  uint64_t work = 0;
  bool ret = true;
  size_t i;

  memset(&records, 0, sizeof(records));
  memset(&eqs, 0, sizeof(eqs));
  memset(&equations, 0, sizeof(equations));
  cf_xor_gauss_result_init(&tmp_result);
  memset(&supports, 0, sizeof(supports));
  cf_xg_u64map_init(&column_of);
  memset(&rows, 0, sizeof(rows));
  memset(&combo, 0, sizeof(combo));
  memset(&dependency, 0, sizeof(dependency));
  memset(&text, 0, sizeof(text));

  if (options_in != NULL) {
    local_opt = *options_in;
  } else {
    local_opt = cf_xor_gauss_proof_options_default();
  }
  opt = &local_opt;
  deadline_ns = opt->deadline_ns;

  if (cf_xg_past_deadline(deadline_ns, NULL)) {
    result->deadline_exceeded = true;
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "deadline exceeded");
    goto done;
  }
  if (!cf_xg_detect_prim_records(cnf, deadline_ns, NULL, NULL, NULL,
                                 &records)) {
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "out of memory");
    ret = false;
    goto done;
  }
  if (cf_xg_past_deadline(deadline_ns, NULL)) {
    result->deadline_exceeded = true;
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "deadline exceeded");
    goto done;
  }
  if (!cf_xg_flatten_prim(&records, &eqs)) {
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "out of memory");
    ret = false;
    goto done;
  }
  result->prim_inconsistent =
      eqs.len > 0 &&
      cf_xg_prim_inconsistent_bitset(eqs.data, eqs.len, deadline_ns);
  if (cf_xg_past_deadline(deadline_ns, NULL)) {
    result->deadline_exceeded = true;
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "deadline exceeded");
    goto done;
  }

  if (result->prim_inconsistent) {
    CfXgClauseVec sorted_vars;
    size_t* order = NULL;
    size_t* tmp = NULL;
    memset(&sorted_vars, 0, sizeof(sorted_vars));
    snprintf(result->system, sizeof(result->system), "prim");
    for (i = 0; i < eqs.len; i++) {
      CfIntVec copy;
      if (!cf_xg_copy_clause(eqs.data[i].vars, &copy)) {
        cf_xg_clause_vec_free(&sorted_vars);
        cf_xg_set_failure(result->failure, sizeof(result->failure),
                          "out of memory");
        ret = false;
        goto done;
      }
      cf_xg_sort_unique(&copy);
      if (!cf_xg_clause_vec_push(&sorted_vars, copy)) {
        CfIntVec_free(&copy);
        cf_xg_clause_vec_free(&sorted_vars);
        cf_xg_set_failure(result->failure, sizeof(result->failure),
                          "out of memory");
        ret = false;
        goto done;
      }
    }
    order = (size_t*)cfp_malloc(eqs.len * sizeof(size_t));
    tmp = (size_t*)cfp_malloc(eqs.len * sizeof(size_t));
    if (order == NULL || tmp == NULL) {
      free(order);
      free(tmp);
      cf_xg_clause_vec_free(&sorted_vars);
      cf_xg_set_failure(result->failure, sizeof(result->failure),
                        "out of memory");
      ret = false;
      goto done;
    }
    for (i = 0; i < eqs.len; i++) order[i] = i;
    cf_xg_stable_sort_order(order, tmp, 0, eqs.len, &sorted_vars, eqs.data);
    free(tmp);
    tmp = NULL;
    for (i = 0; i < eqs.len; i++) {
      CfXgTiercRow row;
      memset(&row, 0, sizeof(row));
      if (!cf_xg_copy_clause(&sorted_vars.data[order[i]], &row.cols)) {
        free(order);
        cf_xg_clause_vec_free(&sorted_vars);
        cf_xg_set_failure(result->failure, sizeof(result->failure),
                          "out of memory");
        ret = false;
        goto done;
      }
      row.rhs = eqs.data[order[i]].rhs ? 1 : 0;
      if (!cf_xg_tierc_row_vec_push(&rows, row)) {
        CfIntVec_free(&row.cols);
        free(order);
        cf_xg_clause_vec_free(&sorted_vars);
        cf_xg_set_failure(result->failure, sizeof(result->failure),
                          "out of memory");
        ret = false;
        goto done;
      }
    }
    if (!cf_xg_tierc_first_dependency(&rows, opt, &work, deadline_ns, &combo,
                                      result->failure,
                                      sizeof(result->failure)) ||
        !cf_xg_tierc_minimize_dependency(&rows, opt, &work, deadline_ns,
                                         &combo, &dependency, result->failure,
                                         sizeof(result->failure))) {
      result->deadline_exceeded =
          strcmp(result->failure, "deadline exceeded") == 0;
      if (cf_xg_failure_is_oom(result->failure)) ret = false;
      free(order);
      cf_xg_clause_vec_free(&sorted_vars);
      goto done;
    }
    result->dependency_size = dependency.len;
    if (!cf_xg_strbuf_append(&text, "GF2DEP1\nsystem prim\n")) {
      free(order);
      cf_xg_clause_vec_free(&sorted_vars);
      cf_xg_set_failure(result->failure, sizeof(result->failure),
                        "out of memory");
      ret = false;
      goto done;
    }
    {
      size_t local;
      bool failed = false;
      for (local = 0; local < dependency.len; local++) {
        const size_t src = order[dependency.data[local]];
        CfIntVec vars, cited;
        size_t t;
        if (!cf_xg_tierc_prim_cited(cnf, &eqs.data[src], &vars, &cited,
                                     result->failure,
                                     sizeof(result->failure))) {
          CfIntVec_free(&vars);
          CfIntVec_free(&cited);
          if (cf_xg_failure_is_oom(result->failure)) ret = false;
          failed = true;
          break;
        }
        if (!cf_xg_strbuf_append(&text, "eq ") ||
            !cf_xg_strbuf_append_ll(&text, (long long)local) ||
            !cf_xg_strbuf_append(&text, " prim ") ||
            !cf_xg_strbuf_append_ll(&text, eqs.data[src].rhs ? 1 : 0) ||
            !cf_xg_strbuf_append(&text, " ") ||
            !cf_xg_strbuf_append_ll(&text, (long long)vars.len)) {
          CfIntVec_free(&vars);
          CfIntVec_free(&cited);
          cf_xg_set_failure(result->failure, sizeof(result->failure),
                            "out of memory");
          ret = false;
          failed = true;
          break;
        }
        for (t = 0; t < vars.len; t++) {
          if (!cf_xg_strbuf_append(&text, " ") ||
              !cf_xg_strbuf_append_ll(&text, vars.data[t])) {
            cf_xg_set_failure(result->failure, sizeof(result->failure),
                              "out of memory");
            ret = false;
            failed = true;
            break;
          }
        }
        CfIntVec_free(&vars);
        if (failed) {
          CfIntVec_free(&cited);
          break;
        }
        if (!cf_xg_strbuf_append(&text, " cite")) {
          CfIntVec_free(&cited);
          cf_xg_set_failure(result->failure, sizeof(result->failure),
                            "out of memory");
          ret = false;
          failed = true;
          break;
        }
        for (t = 0; t < cited.len; t++) {
          if (!cf_xg_strbuf_append(&text, " ") ||
              !cf_xg_strbuf_append_ll(&text, cited.data[t])) {
            cf_xg_set_failure(result->failure, sizeof(result->failure),
                              "out of memory");
            ret = false;
            failed = true;
            break;
          }
        }
        CfIntVec_free(&cited);
        if (failed) break;
        if (!cf_xg_strbuf_append(&text, "\n")) {
          cf_xg_set_failure(result->failure, sizeof(result->failure),
                            "out of memory");
          ret = false;
          failed = true;
          break;
        }
      }
      free(order);
      cf_xg_clause_vec_free(&sorted_vars);
      if (failed) goto done;
    }
    if (!cf_xg_strbuf_append(&text, "dep")) {
      cf_xg_set_failure(result->failure, sizeof(result->failure),
                        "out of memory");
      ret = false;
      goto done;
    }
    {
      size_t local;
      for (local = 0; local < dependency.len; local++) {
        if (!cf_xg_strbuf_append(&text, " ") ||
            !cf_xg_strbuf_append_ll(&text, (long long)local)) {
          cf_xg_set_failure(result->failure, sizeof(result->failure),
                            "out of memory");
          ret = false;
          goto done;
        }
      }
    }
    if (!cf_xg_strbuf_append(&text, "\nend\n")) {
      cf_xg_set_failure(result->failure, sizeof(result->failure),
                        "out of memory");
      ret = false;
      goto done;
    }
    {
      CfCnf checker_cnf;
      CfGf2DepResult check;
      if (!cf_xg_build_cf_cnf(cnf, &checker_cnf)) {
        cf_xg_set_failure(result->failure, sizeof(result->failure),
                          "out of memory");
        ret = false;
        goto done;
      }
      check = cf_check_gf2_dep(&checker_cnf,
                               text.data != NULL ? text.data : "", text.len);
      cf_cnf_free(&checker_cnf);
      if (!check.ok || !check.refuted) {
        cf_xg_set_failuref(result->failure, sizeof(result->failure),
                           "tierc_checker_reject:%s", check.reason);
        goto done;
      }
      result->d_used = check.d_used;
      result->d_clauses = check.d_clauses;
      result->w_elim = check.w_elim;
      result->w_exh = check.w_exh;
      result->work = check.work;
    }
    result->available = true;
    result->text = text.data;
    result->text_len = text.len;
    memset(&text, 0, sizeof(text));
    result->failure[0] = '\0';
    goto done;
  }

  /* super path */
  if (!cf_xg_analyze_impl(cnf, &equations, 0, 6, 200000, deadline_ns, NULL,
                          &tmp_result)) {
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "out of memory");
    ret = false;
    goto done;
  }
  if (cf_xg_past_deadline(deadline_ns, NULL)) {
    result->deadline_exceeded = true;
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "deadline exceeded");
    goto done;
  }
  if (equations.len == 0) goto done;
  if (!cf_xg_window_supports(&equations, &column_of, &supports,
                             &rhs_values)) {
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "out of memory");
    ret = false;
    goto done;
  }
  result->super_inconsistent =
      cf_xg_supports_inconsistent_bitset(&supports, rhs_values, deadline_ns);
  if (cf_xg_past_deadline(deadline_ns, NULL)) {
    result->deadline_exceeded = true;
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "deadline exceeded");
    goto done;
  }
  if (!result->super_inconsistent) goto done;
  snprintf(result->system, sizeof(result->system), "super");
  for (i = 0; i < supports.len; i++) {
    CfXgTiercRow row;
    memset(&row, 0, sizeof(row));
    if (!cf_xg_copy_clause(&supports.data[i], &row.cols)) {
      cf_xg_set_failure(result->failure, sizeof(result->failure),
                        "out of memory");
      ret = false;
      goto done;
    }
    row.rhs = rhs_values[i];
    if (!cf_xg_tierc_row_vec_push(&rows, row)) {
      CfIntVec_free(&row.cols);
      cf_xg_set_failure(result->failure, sizeof(result->failure),
                        "out of memory");
      ret = false;
      goto done;
    }
  }
  if (!cf_xg_tierc_first_dependency(&rows, opt, &work, deadline_ns, &combo,
                                    result->failure,
                                    sizeof(result->failure)) ||
      !cf_xg_tierc_minimize_dependency(&rows, opt, &work, deadline_ns, &combo,
                                       &dependency, result->failure,
                                       sizeof(result->failure))) {
    result->deadline_exceeded =
        strcmp(result->failure, "deadline exceeded") == 0;
    if (cf_xg_failure_is_oom(result->failure)) ret = false;
    goto done;
  }
  result->dependency_size = dependency.len;
  if (!cf_xg_strbuf_append(&text, "GF2DEP1\nsystem super\n")) {
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "out of memory");
    ret = false;
    goto done;
  }
  {
    size_t local;
    bool failed = false;
    for (local = 0; local < dependency.len; local++) {
      const CfXgWindowEq* eq = &equations.data[dependency.data[local]];
      int32_t prims[6];
      int n_prims = 0;
      bool shape_ok = eq->clause_indices.data != NULL ||
                      eq->clause_indices.len > 0;
      size_t k;
      if (!shape_ok) {
        /* clause_indices present (possibly empty vec allocation) is
         * the upstream shared_ptr check; an empty index list still
         * renders a cite-less eq line the checker will judge. */
        shape_ok = true;
      }
      for (k = 0; k < 3; k++) {
        int t;
        if (eq->supers[k][0] >= eq->supers[k][1]) shape_ok = false;
        for (t = 0; t < 2; t++) {
          const int32_t prim = eq->supers[k][t];
          bool known = false;
          int u;
          for (u = 0; u < n_prims; u++) known = known || prims[u] == prim;
          if (known) shape_ok = false;
          else if (n_prims < 6) prims[n_prims++] = prim;
        }
      }
      if (!shape_ok) {
        cf_xg_set_failure(result->failure, sizeof(result->failure),
                          "tierc_super_eq_unsupported");
        goto done;
      }
      if (!cf_xg_strbuf_append(&text, "eq ") ||
          !cf_xg_strbuf_append_ll(&text, (long long)local) ||
          !cf_xg_strbuf_append(&text, " super ") ||
          !cf_xg_strbuf_append_ll(&text, eq->rhs ? 1 : 0)) {
        cf_xg_set_failure(result->failure, sizeof(result->failure),
                          "out of memory");
        ret = false;
        failed = true;
        break;
      }
      for (k = 0; k < 3; k++) {
        if (!cf_xg_strbuf_append(&text, " ") ||
            !cf_xg_strbuf_append_ll(&text, eq->supers[k][0]) ||
            !cf_xg_strbuf_append(&text, " ") ||
            !cf_xg_strbuf_append_ll(&text, eq->supers[k][1])) {
          cf_xg_set_failure(result->failure, sizeof(result->failure),
                            "out of memory");
          ret = false;
          failed = true;
          break;
        }
      }
      if (failed) break;
      if (!cf_xg_strbuf_append(&text, " cite")) {
        cf_xg_set_failure(result->failure, sizeof(result->failure),
                          "out of memory");
        ret = false;
        failed = true;
        break;
      }
      for (k = 0; k < eq->clause_indices.len; k++) {
        if (!cf_xg_strbuf_append(&text, " ") ||
            !cf_xg_strbuf_append_ll(
                &text, (long long)eq->clause_indices.data[k])) {
          cf_xg_set_failure(result->failure, sizeof(result->failure),
                            "out of memory");
          ret = false;
          failed = true;
          break;
        }
      }
      if (failed) break;
      if (!cf_xg_strbuf_append(&text, "\n")) {
        cf_xg_set_failure(result->failure, sizeof(result->failure),
                          "out of memory");
        ret = false;
        failed = true;
        break;
      }
    }
    if (failed) goto done;
  }
  if (!cf_xg_strbuf_append(&text, "dep")) {
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "out of memory");
    ret = false;
    goto done;
  }
  {
    size_t local;
    for (local = 0; local < dependency.len; local++) {
      if (!cf_xg_strbuf_append(&text, " ") ||
          !cf_xg_strbuf_append_ll(&text, (long long)local)) {
        cf_xg_set_failure(result->failure, sizeof(result->failure),
                          "out of memory");
        ret = false;
        goto done;
      }
    }
  }
  if (!cf_xg_strbuf_append(&text, "\nend\n")) {
    cf_xg_set_failure(result->failure, sizeof(result->failure),
                      "out of memory");
    ret = false;
    goto done;
  }
  {
    CfCnf checker_cnf;
    CfGf2DepResult check;
    if (!cf_xg_build_cf_cnf(cnf, &checker_cnf)) {
      cf_xg_set_failure(result->failure, sizeof(result->failure),
                        "out of memory");
      ret = false;
      goto done;
    }
    check = cf_check_gf2_dep(&checker_cnf,
                             text.data != NULL ? text.data : "", text.len);
    cf_cnf_free(&checker_cnf);
    if (!check.ok || !check.refuted) {
      cf_xg_set_failuref(result->failure, sizeof(result->failure),
                         "tierc_checker_reject:%s", check.reason);
      goto done;
    }
    result->d_used = check.d_used;
    result->d_clauses = check.d_clauses;
    result->w_elim = check.w_elim;
    result->w_exh = check.w_exh;
    result->work = check.work;
  }
  result->available = true;
  result->text = text.data;
  result->text_len = text.len;
  memset(&text, 0, sizeof(text));
  result->failure[0] = '\0';

done:
  cf_xg_strbuf_free(&text);
  CfIntVec_free(&dependency);
  CfIntVec_free(&combo);
  cf_xg_tierc_row_vec_free(&rows);
  free(rhs_values);
  cf_xg_clause_vec_free(&supports);
  cf_xg_u64map_free(&column_of);
  cf_xor_gauss_result_free(&tmp_result);
  cf_xg_window_vec_free(&equations);
  cf_xg_prim_flat_vec_free(&eqs);
  cf_xg_prim_record_vec_free(&records);
  return ret;
}
#if defined(__clang__)
#pragma clang diagnostic pop
#endif
