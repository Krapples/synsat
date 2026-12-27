/* cs_bounds.c - mechanical C port of synthesis/complexity_bounds.cpp.
 * The C++ unordered_map memoizations become a small open-addressing map;
 * observable results (bounds and emitted certificate text) are unchanged.
 * certified_first_gate_floors lives with the math checker/store slice
 * (cs_math_store.c / cfcert cf_math: it generates and then checks). */
#include "cs_bounds.h"

#include "cs_data.h"

#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ---------- small utilities ---------- */

static int popcount_unsigned(unsigned x) {
  int k = 0;
  for (; x; x &= x - 1) ++k;
  return k;
}

/* std::next_permutation for an int array segment. Returns 0 when wrapped. */
static int next_permutation_int(int *a, size_t n) {
  size_t pivot_idx = n;
  size_t k, swap_idx, lo, hi;
  int tmp;
  if (n < 2) return 0;
  for (k = n - 1; k > 0; --k) {
    if (a[k - 1] < a[k]) { pivot_idx = k - 1; break; }
  }
  if (pivot_idx == n) return 0;
  swap_idx = n - 1;
  while (swap_idx > pivot_idx && a[swap_idx] <= a[pivot_idx]) --swap_idx;
  tmp = a[pivot_idx]; a[pivot_idx] = a[swap_idx]; a[swap_idx] = tmp;
  for (lo = pivot_idx + 1, hi = n - 1; lo < hi; ++lo, --hi) {
    tmp = a[lo]; a[lo] = a[hi]; a[hi] = tmp;
  }
  return 1;
}

/* ---------- open-addressing map: (k1,k2,k3) -> int ---------- */

typedef struct {
  uint64_t k1, k2, k3;
  int value;
  int used;
} MapEntry;

typedef struct {
  MapEntry *entries;
  size_t cap;
  size_t count;
  int oom;
} CsMap;

static uint64_t map_hash(uint64_t k1, uint64_t k2, uint64_t k3) {
  uint64_t h = k1 * UINT64_C(0x9e3779b97f4a7c15);
  h ^= k2 * UINT64_C(0xbf58476d1ce4e5b9);
  h ^= k3 * UINT64_C(0x94d049bb133111eb);
  h ^= h >> 29;
  h *= UINT64_C(0xbf58476d1ce4e5b9);
  h ^= h >> 32;
  return h;
}

static void map_init(CsMap *m) {
  memset(m, 0, sizeof(*m));
  m->cap = 64;
  m->entries = (MapEntry *)calloc(m->cap, sizeof(MapEntry));
  if (!m->entries) m->oom = 1;
}

static void map_free(CsMap *m) {
  free(m->entries);
  m->entries = NULL;
  m->cap = 0;
  m->count = 0;
}

static int map_find_slot(const CsMap *m, uint64_t k1, uint64_t k2, uint64_t k3,
                         size_t *slot_out) {
  size_t mask, idx;
  if (!m->entries) return 0;
  mask = m->cap - 1;
  idx = (size_t)map_hash(k1, k2, k3) & mask;
  for (;;) {
    const MapEntry *e = &m->entries[idx];
    if (!e->used) { *slot_out = idx; return 0; }
    if (e->k1 == k1 && e->k2 == k2 && e->k3 == k3) { *slot_out = idx; return 1; }
    idx = (idx + 1) & mask;
  }
}

static int map_get(const CsMap *m, uint64_t k1, uint64_t k2, uint64_t k3, int *value_out) {
  size_t slot = 0;
  if (!map_find_slot(m, k1, k2, k3, &slot)) return 0;
  *value_out = m->entries[slot].value;
  return 1;
}

static void map_grow(CsMap *m) {
  MapEntry *old = m->entries;
  size_t old_cap = m->cap;
  size_t i;
  m->cap = old_cap * 2;
  m->entries = (MapEntry *)calloc(m->cap, sizeof(MapEntry));
  if (!m->entries) { m->oom = 1; m->cap = old_cap; m->entries = old; return; }
  m->count = 0;
  for (i = 0; i < old_cap; ++i) {
    if (old[i].used) {
      size_t slot = 0;
      (void)map_find_slot(m, old[i].k1, old[i].k2, old[i].k3, &slot);
      m->entries[slot] = old[i];
      m->count += 1;
    }
  }
  free(old);
}

/* Insert only when absent (emplace semantics). */
static void map_put_new(CsMap *m, uint64_t k1, uint64_t k2, uint64_t k3, int value) {
  size_t slot = 0;
  if (m->oom) return;
  if (map_find_slot(m, k1, k2, k3, &slot)) return;
  if ((m->count + 1) * 10 > m->cap * 7) {
    map_grow(m);
    if (m->oom) return;
    (void)map_find_slot(m, k1, k2, k3, &slot);
  }
  m->entries[slot].k1 = k1;
  m->entries[slot].k2 = k2;
  m->entries[slot].k3 = k3;
  m->entries[slot].value = value;
  m->entries[slot].used = 1;
  m->count += 1;
}

/* ---------- dynamic string buffer (math certificate) ---------- */

typedef struct {
  char *buf;
  size_t len;
  size_t cap;
  int oom;
} StrBuf;

static void sb_puts(StrBuf *sb, const char *s) {
  size_t need = strlen(s);
  if (sb->oom) return;
  if (sb->len + need + 1 > sb->cap) {
    size_t cap = sb->cap ? sb->cap : 512;
    char *next;
    while (sb->len + need + 1 > cap) cap *= 2;
    next = (char *)realloc(sb->buf, cap);
    if (!next) { sb->oom = 1; return; }
    sb->buf = next;
    sb->cap = cap;
  }
  memcpy(sb->buf + sb->len, s, need);
  sb->len += need;
  sb->buf[sb->len] = '\0';
}

static void sb_printf_u64(StrBuf *sb, uint64_t v) {
  char tmp[32];
  snprintf(tmp, sizeof(tmp), "%llu", (unsigned long long)v);
  sb_puts(sb, tmp);
}
static void sb_printf_int(StrBuf *sb, int v) {
  char tmp[32];
  snprintf(tmp, sizeof(tmp), "%d", v);
  sb_puts(sb, tmp);
}
static void sb_printf_uint(StrBuf *sb, unsigned v) {
  char tmp[32];
  snprintf(tmp, sizeof(tmp), "%u", v);
  sb_puts(sb, tmp);
}

/* ---------- table validation / archived expansion ---------- */

static int rows_for(int n) { return 1 << n; }

static int validate_tables(int n, const uint8_t *t, const uint8_t *c, size_t rows) {
  size_t r;
  if (n < 0 || n > 16) return -1;
  if (!t || !c) return -1;
  if (rows != (size_t)rows_for(n)) return -1;
  for (r = 0; r < rows; ++r) if (t[r] > 1 || c[r] > 1) return -1;
  return 0;
}

/* NPN expansion of the 150 archived pairs into a 65536-entry table. */
static const unsigned char *archive_table(void) {
  static unsigned char table[65536];
  static int built = 0;
  size_t e;
  if (built) return table;
  built = 1;
  memset(table, 0, sizeof(table));
  for (e = 0; e < 150; ++e) {
    int p[4] = {0, 1, 2, 3};
    const unsigned tt = cs_archived_bounds[e].tt;
    const unsigned lower = (unsigned)cs_archived_bounds[e].lower;
    do {
      int phase;
      for (phase = 0; phase < 16; ++phase) {
        unsigned f = 0;
        int r, i;
        for (r = 0; r < 16; ++r) {
          int old = phase;
          for (i = 0; i < 4; ++i) if (r & (1 << p[i])) old ^= 1 << i;
          f |= ((tt >> old) & 1u) << r;
        }
        if (table[f] < (unsigned char)lower) table[f] = (unsigned char)lower;
        if (table[f ^ 65535u] < (unsigned char)lower) table[f ^ 65535u] = (unsigned char)lower;
      }
    } while (next_permutation_int(p, 4));
  }
  return table;
}

static int four_input_lookup(unsigned truth, unsigned care, int trust) {
  const unsigned free_mask = 65535u ^ care;
  int missing = 0;
  unsigned x;
  int best = 99;
  unsigned sub;
  for (x = free_mask; x; x &= x - 1) ++missing;
  if (missing > 8) return 0;
  for (sub = free_mask;; sub = (sub - 1) & free_mask) {
    const unsigned full = truth | sub;
    int lb = cs_enumerated_bounds4[(full ^ (full & 1u ? 65535u : 0u)) >> 1];
    if (trust) {
      const int archived = archive_table()[full];
      if (archived > lb) lb = archived;
    }
    if (lb < best) best = lb;
    if (!sub) return best;
  }
}

/* Restrict tables to one input subset assignment. Caller frees outputs. */
static int restrict_tables_alloc(int n, const uint8_t *truth, const uint8_t *care,
                                 size_t rows,
                                 const int *inputs, size_t input_count,
                                 int assignment,
                                 uint8_t **out_t, uint8_t **out_c, size_t *out_rows) {
  unsigned fixed_mask = 0, fixed_bits = 0;
  size_t j, r, out_count = 0, w;
  uint8_t *rt, *rc;
  for (j = 0; j < input_count; ++j) {
    const int i = inputs[j];
    if (i < 0 || i >= n || (fixed_mask & (1u << i))) return -1;
    fixed_mask |= 1u << i;
    if (assignment & (1 << (int)j)) fixed_bits |= 1u << i;
  }
  for (r = 0; r < rows; ++r) if ((r & fixed_mask) == fixed_bits) ++out_count;
  rt = (uint8_t *)malloc(out_count ? out_count : 1);
  rc = (uint8_t *)malloc(out_count ? out_count : 1);
  if (!rt || !rc) { free(rt); free(rc); return -2; }
  w = 0;
  for (r = 0; r < rows; ++r) if ((r & fixed_mask) == fixed_bits) {
    rt[w] = truth[r];
    rc[w] = care[r];
    ++w;
  }
  *out_t = rt;
  *out_c = rc;
  *out_rows = out_count;
  return 0;
}

static int support_bound(int n, const uint8_t *t, const uint8_t *c, size_t rows) {
  int support = 0;
  int i;
  size_t r;
  for (i = 0; i < n; ++i) {
    int essential = 0;
    for (r = 0; r < rows; ++r) if (!(r & ((size_t)1 << i))) {
      const size_t s = r | ((size_t)1 << i);
      if (c[r] && c[s] && t[r] != t[s]) { essential = 1; break; }
    }
    support += essential;
  }
  return support - 1 > 0 ? support - 1 : 0;
}

static int small_exact(int n, const uint8_t *t, const uint8_t *c) {
  unsigned care = 0, truth = 0;
  unsigned r;
  for (r = 0; r < 8; ++r) {
    const unsigned j = r & ((1u << n) - 1);
    care |= (unsigned)c[j] << r;
    truth |= (unsigned)(t[j] && c[j]) << r;
  }
  if (care == 255u) return cs_min3[(truth ^ (truth & 1u ? 255u : 0u)) >> 1];
  {
    int best = 7;
    unsigned f;
    for (f = 0; f < 256; ++f) if ((f & care) == truth) {
      int v = cs_min3[(f ^ (f & 1u ? 255u : 0u)) >> 1];
      if (v < best) best = v;
    }
    return best;
  }
}

static uint64_t canonical_residual_key(int n, const uint8_t *t, const uint8_t *c,
                                       size_t rows) {
  int permutation[16];
  int i;
  uint64_t best = UINT64_MAX;
  (void)rows;
  for (i = 0; i < n; ++i) permutation[i] = i;
  do {
    unsigned input_phase;
    for (input_phase = 0; input_phase < (1u << n); ++input_phase) {
      unsigned care_bits = 0, truth_bits = 0;
      unsigned row;
      for (row = 0; row < (1u << n); ++row) {
        unsigned old = input_phase;
        for (i = 0; i < n; ++i)
          if (row & (1u << i)) old ^= 1u << permutation[i];
        if (c[old]) {
          care_bits |= 1u << row;
          if (t[old]) truth_bits |= 1u << row;
        }
      }
      {
        unsigned output_phase;
        for (output_phase = 0; output_phase < 2; ++output_phase) {
          unsigned phased_truth = truth_bits;
          uint64_t key;
          if (output_phase) phased_truth ^= care_bits;
          key = ((uint64_t)(unsigned)n << 32) |
                ((uint64_t)care_bits << 16) | phased_truth;
          if (key < best) best = key;
        }
      }
    }
  } while (next_permutation_int(permutation, (size_t)n));
  return best;
}

/* bound(): error return -1 signals allocation failure only; bounds are
 * >= 0, which the public wrappers map from a separate error flag. The
 * recursive worker below takes an explicit error pointer instead. */
typedef struct {
  int error;
} BoundCtx;

static int bound_rec(int n, const uint8_t *t, const uint8_t *c, size_t rows,
                     int trust, CsMap *memo, int canonicalize_residual,
                     BoundCtx *ctx) {
  int result;
  uint64_t key = 0;
  size_t r;
  int i;
  if (ctx->error) return 0;
  if (n <= 3) return small_exact(n, t, c);
  for (i = -1; i < n; ++i) {
    int phase = -1;
    int possible = 1;
    for (r = 0; r < rows; ++r) if (c[r]) {
      int required = t[r] ^ (i < 0 ? 0 : (int)((r >> i) & 1u));
      if (phase < 0) phase = required;
      else if (phase != required) { possible = 0; break; }
    }
    if (possible) return 0;
  }
  if (n > 6) return support_bound(n, t, c, rows);
  if (n <= 5) {
    if (n <= 4) {
      if (canonicalize_residual) {
        key = canonical_residual_key(n, t, c, rows);
      } else {
        uint64_t care = 0, truth = 0;
        for (r = 0; r < rows; ++r) {
          care |= (uint64_t)c[r] << r;
          truth |= (uint64_t)(c[r] && t[r]) << r;
        }
        key = ((uint64_t)(unsigned)n << 32) | (care << 16) | truth;
      }
      {
        int cached;
        if (map_get(memo, key, 0, 0, &cached)) return cached;
      }
    }
  }
  result = support_bound(n, t, c, rows);
  if (n == 4) {
    unsigned f = 0, mask = 0;
    for (r = 0; r < 16; ++r) {
      mask |= (unsigned)c[r] << r;
      f |= (unsigned)(t[r] && c[r]) << r;
    }
    {
      int lb = four_input_lookup(f, mask, trust);
      if (lb > result) result = lb;
    }
  }
  for (i = 0; i < n; ++i) {
    int essential = 0;
    int lb[2] = {0, 0};
    int nonconstant[2] = {0, 0};
    int a;
    for (r = 0; r < rows; ++r) if (!(r & ((size_t)1 << i))) {
      const size_t s = r | ((size_t)1 << i);
      if (c[r] && c[s] && t[r] != t[s]) { essential = 1; break; }
    }
    if (!essential) continue;
    for (a = 0; a < 2; ++a) {
      uint8_t *rt = NULL, *rc = NULL;
      size_t rrows = 0;
      int inputs[1];
      int rc_code;
      size_t q;
      int zero = 0, one = 0;
      inputs[0] = i;
      rc_code = restrict_tables_alloc(n, t, c, rows, inputs, 1, a, &rt, &rc, &rrows);
      if (rc_code != 0) { ctx->error = 1; return 0; }
      lb[a] = bound_rec(n - 1, rt, rc, rrows, trust, memo, 1, ctx);
      if (ctx->error) { free(rt); free(rc); return 0; }
      for (q = 0; q < rrows; ++q) if (rc[q]) {
        zero = zero || rt[q] == 0;
        one = one || rt[q] != 0;
      }
      nonconstant[a] = zero && one;
      free(rt);
      free(rc);
    }
    {
      int cand = 1 + (lb[0] > lb[1] ? lb[0] : lb[1]);
      if (cand > result) result = cand;
    }
    if (nonconstant[0] && nonconstant[1]) {
      int cand = 2 + (lb[0] < lb[1] ? lb[0] : lb[1]);
      if (cand > result) result = cand;
    }
  }
  if (n <= 4) map_put_new(memo, key, 0, 0, result);
  if (memo->oom) ctx->error = 1;
  return result;
}

/* ---------- fanout bound (word packed) ---------- */

typedef uint64_t Word;
static const Word input_columns[6] = {
    0xAAAAAAAAAAAAAAAAULL, 0xCCCCCCCCCCCCCCCCULL, 0xF0F0F0F0F0F0F0F0ULL,
    0xFF00FF00FF00FF00ULL, 0xFFFF0000FFFF0000ULL, 0xFFFFFFFF00000000ULL};

static Word project_cofactor(Word table, int n, int input, int value) {
  const int width = 1 << input;
  const Word block = (((Word)1) << width) - 1;
  Word result = 0;
  int row;
  (void)n;
  for (row = 0; row < (1 << (n - 1)); row += width)
    result |= ((table >> (2 * row + value * width)) & block) << row;
  return result;
}

static int has_zero_gate_completion(int n, Word truth, Word care) {
  int input;
  if (truth == 0 || truth == care) return 1;
  for (input = 0; input < n; ++input) {
    const Word column = input_columns[input] & care;
    if (truth == column || truth == (care ^ column)) return 1;
  }
  return 0;
}

static int minimum_readers(int n, Word differences) {
  Word invalid_omissions = differences;
  int input, fewest_kept = n;
  unsigned omit;
  for (input = 0; input < n; ++input)
    invalid_omissions |= (invalid_omissions & ~input_columns[input]) << (1 << input);
  for (omit = 0; omit < (1u << n); ++omit) {
    int kept;
    unsigned bits;
    if ((invalid_omissions >> omit) & 1) continue;
    kept = n;
    for (bits = omit; bits; bits &= bits - 1) --kept;
    if (kept < fewest_kept) fewest_kept = kept;
  }
  return fewest_kept;
}

static int fanout_weight(int lb0, int lb1, int constant0, int constant1) {
  const int control0 = constant0 ? 1 + lb1 : (2 + lb0 > 1 + lb1 ? 2 + lb0 : 1 + lb1);
  const int control1 = constant1 ? 1 + lb0 : (2 + lb1 > 1 + lb0 ? 2 + lb1 : 1 + lb0);
  return control0 < control1 ? control0 : control1;
}

typedef struct {
  int trust;
  CsMap memo[6];
  int oom;
} FanoutBound;

static int fanout_compute(FanoutBound *self, int n, Word truth, Word care) {
  unsigned rows;
  Word differences = 0;
  int result;
  unsigned relevant = 0;
  int weights[6] = {0, 0, 0, 0, 0, 0};
  int input;
  unsigned a, b, d;
  Word key = 0;
  if (self->oom) return 0;
  if (has_zero_gate_completion(n, truth, care)) return 0;
  {
    const Word complement = care ^ truth;
    truth = truth < complement ? truth : complement;
  }
  if (n <= 3) {
    const unsigned free_mask = 255u ^ (unsigned)care;
    int best = 7;
    unsigned sub;
    for (sub = free_mask;; sub = (sub - 1) & free_mask) {
      const unsigned full = (unsigned)truth | sub;
      int v = cs_min3[(full ^ (full & 1u ? 255u : 0u)) >> 1];
      if (v < best) best = v;
      if (!sub) return best;
    }
  }
  key = n < 6 ? (care << 32) | truth : 0;
  if (n < 6) {
    int cached;
    if (map_get(&self->memo[n], key, 0, 0, &cached)) return cached;
  }
  rows = 1u << n;
  for (a = 0; a < rows; ++a)
    if ((truth >> a) & 1)
      for (b = 0; b < rows; ++b)
        if (((care ^ truth) >> b) & 1) differences |= ((Word)1) << (a ^ b);
  result = minimum_readers(n, differences) - 1;
  if (result < 1) result = 1;
  if (n == 4) {
    int lb = four_input_lookup((unsigned)truth, (unsigned)care, self->trust);
    if (lb > result) result = lb;
  }
  for (d = 1; d < rows; ++d)
    if ((differences >> d) & 1) relevant |= d;
  for (input = 0; input < n; ++input) {
    Word care0, care1, truth0, truth1;
    int lb0, lb1;
    if (!(relevant & (1u << input))) continue;
    care0 = project_cofactor(care, n, input, 0);
    care1 = project_cofactor(care, n, input, 1);
    truth0 = project_cofactor(truth, n, input, 0);
    truth1 = project_cofactor(truth, n, input, 1);
    lb0 = fanout_compute(self, n - 1, truth0, care0);
    lb1 = fanout_compute(self, n - 1, truth1, care1);
    weights[input] = fanout_weight(lb0, lb1, truth0 == 0 || truth0 == care0,
                                   truth1 == 0 || truth1 == care1);
  }
  for (d = 1; d < rows; ++d) {
    int weakest;
    if (!((differences >> d) & 1)) continue;
    weakest = INT_MAX;
    for (input = 0; input < n; ++input)
      if (d & (1u << input)) {
        if (weights[input] < weakest) weakest = weights[input];
      }
    if (weakest > result) result = weakest;
  }
  if (n < 6) {
    map_put_new(&self->memo[n], key, 0, 0, result);
    if (self->memo[n].oom) self->oom = 1;
  }
  return result;
}

static int fanout_bound_tables(int n, const uint8_t *truth, const uint8_t *care,
                               size_t rows, int trust) {
  Word cared = 0, value = 0;
  FanoutBound ctx;
  size_t row;
  int result, i;
  memset(&ctx, 0, sizeof(ctx));
  ctx.trust = trust;
  for (i = 0; i < 6; ++i) map_init(&ctx.memo[i]);
  for (row = 0; row < rows; ++row) {
    if (!care[row]) continue;
    cared |= ((Word)1) << row;
    if (truth[row]) value |= ((Word)1) << row;
  }
  result = fanout_compute(&ctx, n, value, cared);
  for (i = 0; i < 6; ++i) map_free(&ctx.memo[i]);
  return ctx.oom ? -1 : result;
}

/* ---------- read-set bound ---------- */

static int min_read_set(int n, const uint8_t *t, const uint8_t *c, size_t rows) {
  unsigned *zeros = NULL, *ones = NULL;
  size_t zero_count = 0, one_count = 0, r, idx;
  unsigned essential = 0;
  unsigned full, others;
  int free_count, i;
  unsigned *free_bits = NULL;
  uint32_t *zero_stamp = NULL;
  uint32_t stamp = 0;
  int result;
  zeros = (unsigned *)malloc(sizeof(unsigned) * (rows ? rows : 1));
  ones = (unsigned *)malloc(sizeof(unsigned) * (rows ? rows : 1));
  if (!zeros || !ones) { free(zeros); free(ones); return -1; }
  for (r = 0; r < rows; ++r) if (c[r]) {
    if (t[r]) ones[one_count++] = (unsigned)r;
    else zeros[zero_count++] = (unsigned)r;
  }
  if (zero_count == 0 || one_count == 0) { free(zeros); free(ones); return 0; }
  for (i = 0; i < n; ++i) {
    for (r = 0; r < rows; ++r)
      if (!(r & ((size_t)1 << i)) && c[r] && c[r | ((size_t)1 << i)] &&
          t[r] != t[r | ((size_t)1 << i)]) {
        essential |= 1u << i;
        break;
      }
  }
  full = ((1u << n) - 1u);
  others = full & ~essential;
  free_count = popcount_unsigned(others);
  {
    const double work =
        ldexp((double)zero_count * (double)one_count, free_count);
    if (work > 4e8) { free(zeros); free(ones); return popcount_unsigned(essential); }
  }
  free_bits = (unsigned *)malloc(sizeof(unsigned) * (size_t)(free_count > 0 ? free_count : 1));
  zero_stamp = (uint32_t *)calloc(rows ? rows : 1, sizeof(uint32_t));
  if (!free_bits || !zero_stamp) {
    free(zeros); free(ones); free(free_bits); free(zero_stamp);
    return -1;
  }
  idx = 0;
  for (i = 0; i < n; ++i) if (others & (1u << i)) free_bits[idx++] = 1u << i;

  result = n;
  {
    int extra;
    for (extra = 0; extra <= free_count && result == n; ++extra) {
      /* separates() inlined as a block over candidate masks */
      if (extra == 0) {
        const unsigned mask = essential;
        int separates = 1;
        size_t q;
        ++stamp;
        for (q = 0; q < zero_count; ++q) zero_stamp[zeros[q] & mask] = stamp;
        for (q = 0; q < one_count; ++q)
          if (zero_stamp[ones[q] & mask] == stamp) { separates = 0; break; }
        if (separates) result = popcount_unsigned(essential);
        continue;
      }
      {
        unsigned sub = (1u << extra) - 1u;
        while (sub < (1u << free_count)) {
          unsigned mask = essential;
          int separates = 1;
          int k;
          size_t q;
          unsigned low, ripple;
          for (k = 0; k < free_count; ++k)
            if (sub & (1u << k)) mask |= free_bits[k];
          ++stamp;
          for (q = 0; q < zero_count; ++q) zero_stamp[zeros[q] & mask] = stamp;
          for (q = 0; q < one_count; ++q)
            if (zero_stamp[ones[q] & mask] == stamp) { separates = 0; break; }
          if (separates) { result = popcount_unsigned(mask); break; }
          low = sub & (~sub + 1u);
          ripple = sub + low;
          sub = (((ripple ^ sub) >> 2) / low) | ripple;
        }
      }
    }
  }
  free(zeros); free(ones); free(free_bits); free(zero_stamp);
  return result;
}

/* ---------- public bound entry points ---------- */

int cs_circuit_lower_bound(int n, const uint8_t *t, const uint8_t *c,
                           size_t rows, int trust, int fanout) {
  CsMap memo;
  BoundCtx ctx;
  int bound, read, result;
  if (validate_tables(n, t, c, rows) != 0) return -1;
  if (fanout && n <= 6) return fanout_bound_tables(n, t, c, rows, trust);
  map_init(&memo);
  memset(&ctx, 0, sizeof(ctx));
  bound = bound_rec(n, t, c, rows, trust, &memo, 0, &ctx);
  map_free(&memo);
  if (ctx.error || memo.oom) return -1;
  read = min_read_set(n, t, c, rows);
  if (read < 0) return -1;
  result = read - 1;
  if (result < 0) result = 0;
  return bound > result ? bound : result;
}

int cs_read_set_lower_bound(int n, const uint8_t *t, const uint8_t *c, size_t rows) {
  int read;
  if (validate_tables(n, t, c, rows) != 0) return -1;
  read = min_read_set(n, t, c, rows);
  if (read < 0) return -1;
  return read - 1 > 0 ? read - 1 : 0;
}

int cs_restricted_circuit_lower_bound(int n, const uint8_t *t, const uint8_t *c,
                                      size_t rows, const int *inputs,
                                      size_t input_count, int assignment,
                                      int trust, int fanout) {
  uint8_t *rt = NULL, *rc = NULL;
  size_t rrows = 0;
  int remaining, code, result;
  if (validate_tables(n, t, c, rows) != 0) return -1;
  if (input_count > (size_t)(n > 0 ? n : 0)) return -1;
  if (assignment < 0 || assignment >= (1 << (int)input_count)) return -1;
  if (input_count > 0 && !inputs) return -1;
  code = restrict_tables_alloc(n, t, c, rows, inputs, input_count, assignment,
                               &rt, &rc, &rrows);
  if (code != 0) return -1;
  remaining = n - (int)input_count;
  if (fanout && remaining <= 6) {
    result = fanout_bound_tables(remaining, rt, rc, rrows, trust);
  } else {
    CsMap memo;
    BoundCtx ctx;
    map_init(&memo);
    memset(&ctx, 0, sizeof(ctx));
    result = bound_rec(remaining, rt, rc, rrows, trust, &memo, 0, &ctx);
    map_free(&memo);
    if (ctx.error) result = -1;
  }
  free(rt);
  free(rc);
  return result;
}

/* ---------- math target / independent four-input floor ---------- */

int cs_pack_math_target(int n, const uint8_t *truth, const uint8_t *care,
                        size_t rows, CsMathTarget *out) {
  size_t row;
  if (n < 0 || n > 6) return -1;
  if (!truth || !care || !out) return -1;
  if (rows != (size_t)(1u << n)) return -1;
  out->inputs = n;
  out->truth = 0;
  out->care = 0;
  for (row = 0; row < rows; ++row) {
    if (truth[row] > 1 || care[row] > 1) return -1;
    if (!care[row]) continue;
    out->care |= ((Word)1) << row;
    out->truth |= (Word)truth[row] << row;
  }
  return 0;
}

int cs_independent_four_input_lower_bound(int n, uint64_t truth, uint64_t care) {
  const unsigned mask = 0xffffu;
  unsigned free_mask;
  int best = CS_CERTIFIED_FOUR_INPUT_CAP;
  unsigned fill;
  if (n != 4) return -1;
  if (((uint64_t)mask & care) != care || (truth & ~care) != 0) return -1;
  free_mask = mask ^ (unsigned)care;
  for (fill = free_mask;; fill = (fill - 1) & free_mask) {
    unsigned table = (unsigned)truth | fill;
    int v;
    if (table & 1u) table ^= mask;
    v = cs_enumerated_bounds4[table >> 1];
    if (v < best) best = v;
    if (fill == 0 || best == 0) return best;
  }
}

/* ---------- math certificate generator ---------- */

typedef struct {
  uint64_t key;
  unsigned axes[4];
  unsigned input_phase;
  unsigned output_phase;
} CertificateOrbit;

typedef struct {
  int lower;
  unsigned id;
} CertNode;

typedef struct {
  CertNode node;
  CertificateOrbit orbit;
} CertRepresentative;

typedef struct {
  StrBuf *out;
  int enumerate_four;
  int error;
  CsMap memo;             /* (truth, care, n) -> node id */
  CertNode *nodes;
  size_t node_count, node_cap;
  CsMap representatives;  /* orbit key -> representative index */
  CertRepresentative *reps;
  size_t rep_count, rep_cap;
} MathBuilder;

static CertificateOrbit certificate_orbit(int n, Word truth, Word care) {
  CertificateOrbit best;
  int axes[4] = {0, 1, 2, 3};
  const unsigned rows = 1u << n;
  unsigned permuted[16];
  memset(&best, 0, sizeof(best));
  best.key = UINT64_MAX;
  do {
    unsigned row;
    unsigned phase;
    for (row = 0; row < rows; ++row) {
      unsigned v = 0;
      int i;
      for (i = 0; i < n; ++i) v |= ((row >> i) & 1u) << axes[i];
      permuted[row] = v;
    }
    for (phase = 0; phase < rows; ++phase) {
      Word canonical_care = 0, canonical_truth = 0;
      Word complement;
      unsigned output_phase;
      uint64_t key;
      for (row = 0; row < rows; ++row) {
        const unsigned original = permuted[row] ^ phase;
        canonical_care |= ((care >> original) & 1) << row;
        canonical_truth |= ((truth >> original) & 1) << row;
      }
      complement = canonical_care ^ canonical_truth;
      output_phase = complement < canonical_truth ? 1u : 0u;
      key = ((uint64_t)(unsigned)n << 32) | (canonical_care << 16) |
            (canonical_truth < complement ? canonical_truth : complement);
      if (key < best.key) {
        best.key = key;
        {
          int ai;
          for (ai = 0; ai < 4; ++ai) best.axes[ai] = (unsigned)axes[ai];
        }
        best.input_phase = phase;
        best.output_phase = output_phase;
      }
    }
  } while (next_permutation_int(axes, n));
  return best;
}

static CertNode builder_emit(MathBuilder *b, const CertificateOrbit *orbit,
                             int n, Word truth, Word care, int lower,
                             const char *rule) {
  CertNode node;
  /* out << n << ' ' << truth << ' ' << care << ' ' << rule */
  sb_printf_int(b->out, n);
  sb_puts(b->out, " ");
  sb_printf_u64(b->out, truth);
  sb_puts(b->out, " ");
  sb_printf_u64(b->out, care);
  sb_puts(b->out, " ");
  sb_puts(b->out, rule);
  node.lower = lower;
  node.id = (unsigned)b->node_count;
  if (b->node_count == b->node_cap) {
    size_t cap = b->node_cap ? b->node_cap * 2 : 64;
    CertNode *next = (CertNode *)realloc(b->nodes, cap * sizeof(*next));
    if (!next) { b->error = 1; return node; }
    b->nodes = next;
    b->node_cap = cap;
  }
  b->nodes[b->node_count] = node;
  b->node_count += 1;
  map_put_new(&b->memo, truth, care, (uint64_t)(unsigned)n, (int)node.id);
  if (orbit->key != 0) {
    int existing;
    if (!map_get(&b->representatives, orbit->key, 0, 0, &existing)) {
      if (b->rep_count == b->rep_cap) {
        size_t cap = b->rep_cap ? b->rep_cap * 2 : 32;
        CertRepresentative *next =
            (CertRepresentative *)realloc(b->reps, cap * sizeof(*next));
        if (!next) { b->error = 1; return node; }
        b->reps = next;
        b->rep_cap = cap;
      }
      b->reps[b->rep_count].node = node;
      b->reps[b->rep_count].orbit = *orbit;
      map_put_new(&b->representatives, orbit->key, 0, 0, (int)b->rep_count);
      b->rep_count += 1;
    }
  }
  if (b->out->oom || b->memo.oom || b->representatives.oom) b->error = 1;
  return node;
}

static CertNode builder_prove(MathBuilder *b, int n, Word truth, Word care) {
  CertNode fallback;
  CertificateOrbit orbit;
  int found_id;
  memset(&fallback, 0, sizeof(fallback));
  memset(&orbit, 0, sizeof(orbit));
  if (b->error) return fallback;
  if (map_get(&b->memo, truth, care, (uint64_t)(unsigned)n, &found_id))
    return b->nodes[found_id];

  if (has_zero_gate_completion(n, truth, care)) {
    CertNode node = builder_emit(b, &orbit, n, truth, care, 0, "trivial");
    sb_puts(b->out, "\n");
    return node;
  }

  if (n <= 4) {
    int rep_index;
    orbit = certificate_orbit(n, truth, care);
    if (map_get(&b->representatives, orbit.key, 0, 0, &rep_index)) {
      /* Copy the representative: proving below may append to reps and
       * invalidate b->reps pointers, and emit may realloc it. */
      const CertRepresentative representative = b->reps[rep_index];
      unsigned axes[4] = {0, 0, 0, 0};
      unsigned phase = representative.orbit.input_phase;
      int i;
      CertNode node = builder_emit(b, &orbit, n, truth, care,
                                   representative.node.lower, "npn");
      sb_puts(b->out, " ");
      sb_printf_uint(b->out, representative.node.id);
      for (i = 0; i < n; ++i) {
        const unsigned target_axis = orbit.axes[i];
        const unsigned source_axis = representative.orbit.axes[i];
        axes[target_axis] = source_axis;
        phase ^= ((orbit.input_phase >> target_axis) & 1u) << source_axis;
      }
      for (i = 0; i < n; ++i) {
        sb_puts(b->out, " ");
        sb_printf_uint(b->out, axes[i]);
      }
      sb_puts(b->out, " ");
      sb_printf_uint(b->out, phase);
      sb_puts(b->out, " ");
      sb_printf_uint(b->out, orbit.output_phase ^ representative.orbit.output_phase);
      sb_puts(b->out, "\n");
      return node;
    }
  }

  if (n <= 3) {
    FanoutBound fb;
    int small;
    int i;
    memset(&fb, 0, sizeof(fb));
    fb.trust = 0;
    for (i = 0; i < 6; ++i) map_init(&fb.memo[i]);
    small = fanout_compute(&fb, n, truth, care);
    for (i = 0; i < 6; ++i) map_free(&fb.memo[i]);
    if (fb.oom) b->error = 1;
    {
      CertNode node = builder_emit(b, &orbit, n, truth, care, small, "small");
      sb_puts(b->out, " ");
      sb_printf_int(b->out, small);
      sb_puts(b->out, "\n");
      return node;
    }
  }

  {
    const unsigned rows = 1u << n;
    unsigned example_first[64];
    unsigned example_second[64];
    Word differences = 0;
    unsigned relevant = 0;
    CertNode low[6];
    CertNode high[6];
    int weights[6] = {0, 0, 0, 0, 0, 0};
    int readers, best, witness = 0, basic_for_witness = 0;
    int i;
    unsigned a, bb, d;
    memset(example_first, 0, sizeof(example_first));
    memset(example_second, 0, sizeof(example_second));
    memset(low, 0, sizeof(low));
    memset(high, 0, sizeof(high));
    for (a = 0; a < rows; ++a) {
      if (!((truth >> a) & 1)) continue;
      for (bb = 0; bb < rows; ++bb) {
        if (!(((care ^ truth) >> bb) & 1)) continue;
        example_first[a ^ bb] = a;
        example_second[a ^ bb] = bb;
        differences |= ((Word)1) << (a ^ bb);
        relevant |= a ^ bb;
      }
    }
    for (i = 0; i < n; ++i) {
      Word t0, t1, c0, c1;
      if (!(relevant & (1u << i))) continue;
      t0 = project_cofactor(truth, n, i, 0);
      t1 = project_cofactor(truth, n, i, 1);
      c0 = project_cofactor(care, n, i, 0);
      c1 = project_cofactor(care, n, i, 1);
      low[i] = builder_prove(b, n - 1, t0, c0);
      high[i] = builder_prove(b, n - 1, t1, c1);
      weights[i] = fanout_weight(low[i].lower, high[i].lower,
                                 t0 == 0 || t0 == c0, t1 == 0 || t1 == c1);
      if (b->error) return fallback;
    }
    readers = minimum_readers(n, differences);
    best = readers - 1 > 1 ? readers - 1 : 1;
    for (d = 1; d < rows; ++d) {
      int fanout = INT_MAX;
      int basic = INT_MAX;
      if (!((differences >> d) & 1)) continue;
      for (i = 0; i < n; ++i) {
        int cand;
        if (!(d & (1u << i))) continue;
        if (weights[i] < fanout) fanout = weights[i];
        cand = 1 + (low[i].lower > high[i].lower ? low[i].lower : high[i].lower);
        if (cand < basic) basic = cand;
      }
      if (fanout <= best) continue;
      best = fanout;
      witness = (int)d;
      basic_for_witness = basic;
    }
    if (b->enumerate_four && n == 4 && best < CS_CERTIFIED_FOUR_INPUT_CAP) {
      const int enumerated = cs_independent_four_input_lower_bound(n, truth, care);
      if (enumerated > best) {
        CertNode node = builder_emit(b, &orbit, n, truth, care, enumerated, "small4");
        sb_puts(b->out, " ");
        sb_printf_int(b->out, enumerated);
        sb_puts(b->out, "\n");
        return node;
      }
    }
    if (witness) {
      CertNode node = builder_emit(b, &orbit, n, truth, care, best,
                                   basic_for_witness == best ? "eliminate" : "fanout");
      sb_puts(b->out, " ");
      sb_printf_uint(b->out, example_first[witness]);
      sb_puts(b->out, " ");
      sb_printf_uint(b->out, example_second[witness]);
      for (i = 0; i < n; ++i) if (witness & (1 << i)) {
        sb_puts(b->out, " ");
        sb_printf_uint(b->out, low[i].id);
        sb_puts(b->out, " ");
        sb_printf_uint(b->out, high[i].id);
      }
      sb_puts(b->out, "\n");
      return node;
    }
    if (readers - 1 == best) {
      CertNode node = builder_emit(b, &orbit, n, truth, care, best, "read");
      sb_puts(b->out, " ");
      sb_printf_int(b->out, readers);
      sb_puts(b->out, "\n");
      return node;
    }
    {
      CertNode node = builder_emit(b, &orbit, n, truth, care, best, "nonliteral");
      sb_puts(b->out, "\n");
      return node;
    }
  }
}

char *cs_format_math_certificate(int n, const uint8_t *truth, const uint8_t *care,
                                 size_t rows, int enumerate_four) {
  CsMathTarget target;
  StrBuf out;
  MathBuilder builder;
  CertNode root;
  char *result;
  if (cs_pack_math_target(n, truth, care, rows, &target) != 0) return NULL;
  memset(&out, 0, sizeof(out));
  memset(&builder, 0, sizeof(builder));
  builder.out = &out;
  builder.enumerate_four = enumerate_four;
  map_init(&builder.memo);
  map_init(&builder.representatives);
  sb_puts(&out, "SYNSAT-AIG-BOUND-1\n");
  root = builder_prove(&builder, target.inputs, target.truth, target.care);
  if (builder.error || out.oom) {
    free(out.buf);
    free(builder.nodes);
    free(builder.reps);
    map_free(&builder.memo);
    map_free(&builder.representatives);
    return NULL;
  }
  sb_puts(&out, "root ");
  sb_printf_uint(&out, root.id);
  sb_puts(&out, "\n");
  free(builder.nodes);
  free(builder.reps);
  map_free(&builder.memo);
  map_free(&builder.representatives);
  if (out.oom) { free(out.buf); return NULL; }
  result = out.buf;
  if (!result) {
    result = (char *)malloc(1);
    if (result) result[0] = '\0';
  }
  return result;
}

int cs_write_math_certificate(FILE *out_stream, int n, const uint8_t *truth,
                              const uint8_t *care, size_t rows,
                              int enumerate_four) {
  char *text;
  size_t len;
  if (!out_stream) return -1;
  text = cs_format_math_certificate(n, truth, care, rows, enumerate_four);
  if (!text) return -1;
  len = strlen(text);
  if (len > 0 && fwrite(text, 1, len, out_stream) != len) {
    free(text);
    return -2;
  }
  free(text);
  return 0;
}
