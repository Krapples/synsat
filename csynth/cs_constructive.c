/* cs_constructive.c - mechanical C port of synthesis/constructive.cpp.
 *
 * The C++ exceptions from Builder::gate ("unsimplified unary gate" /
 * "non-AIG constructive gate") become a sticky builder/Search error that
 * unwinds the strategy loops and surfaces as a negative return code.
 * tick() call sites are preserved exactly: the attempts counters in the
 * C++ construct-only JSON (and the C port's) depend on them. */
#include "cs_constructive.h"

#include "cs_data.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static FILE *cs_fopen(const char *path, const char *mode) {
#if defined(_WIN32)
  FILE *f = NULL;
  if (fopen_s(&f, path, mode) != 0) return NULL;
  return f;
#else
  return fopen(path, mode);
#endif
}

typedef uint64_t U;
static const int kOps[4] = {2, 4, 8, 14};

enum {
  BUILDER_OK = 0,
  BUILDER_UNARY = 1,
  BUILDER_NON_AIG = 2,
  BUILDER_OOM = 3
};

static U mask_of(int n) { return n == 6 ? ~(U)0 : ((U)1 << (1 << n)) - 1; }

static U pack_bits(const uint8_t *b, size_t rows) {
  U t = 0;
  size_t i;
  for (i = 0; i < rows; ++i) if (b[i]) t |= (U)1 << i;
  return t;
}

static U pi_bits(int n, int i) {
  U f = 0;
  int r;
  for (r = 0; r < (1 << n); ++r) if (r & (1 << i)) f |= (U)1 << r;
  return f;
}

static U apply_op(int op, U a, U b, U m) {
  U f = 0;
  if (op & 1) f |= ~a & ~b;
  if (op & 2) f |= a & ~b;
  if (op & 4) f |= ~a & b;
  if (op & 8) f |= a & b;
  return f & m;
}

static int next_perm_int(int *a, size_t n) {
  size_t pivot_idx = n, k, swap_idx, lo, hi;
  int tmp;
  if (n < 2) return 0;
  for (k = n - 1; k > 0; --k) if (a[k - 1] < a[k]) { pivot_idx = k - 1; break; }
  if (pivot_idx == n) return 0;
  swap_idx = n - 1;
  while (swap_idx > pivot_idx && a[swap_idx] <= a[pivot_idx]) --swap_idx;
  tmp = a[pivot_idx]; a[pivot_idx] = a[swap_idx]; a[swap_idx] = tmp;
  for (lo = pivot_idx + 1, hi = n - 1; lo < hi; ++lo, --hi) {
    tmp = a[lo]; a[lo] = a[hi]; a[hi] = tmp;
  }
  return 1;
}

/* ---------- witness value helpers ---------- */

typedef struct {
  int node; /* -1 = constant zero (or one when inv) */
  int inv;
} Sig;

static Sig sig_neg(Sig a) { a.inv = !a.inv; return a; }

static void w_init(CsConstructiveResult *w) {
  memset(w, 0, sizeof(*w));
  w->output_node = -1;
}

void cs_constructive_result_clear(CsConstructiveResult *result) {
  if (!result) return;
  free(result->gates);
  w_init(result);
}

static int w_clone(CsConstructiveResult *dst, const CsConstructiveResult *src) {
  w_init(dst);
  *dst = *src;
  dst->gates = NULL;
  if (src->gate_count > 0) {
    dst->gates = (CsGate *)malloc(sizeof(CsGate) * src->gate_count);
    if (!dst->gates) { w_init(dst); return -1; }
    memcpy(dst->gates, src->gates, sizeof(CsGate) * src->gate_count);
  }
  return 0;
}

static void w_set_method(CsConstructiveResult *w, const char *method) {
  snprintf(w->method, sizeof(w->method), "%s", method);
}

/* ---------- Builder ---------- */

typedef struct {
  int n;
  U full;
  U *bits;
  size_t bits_count, bits_cap;
  CsGate *gates;
  size_t gate_count, gate_cap;
  int error;
} Builder;

static int builder_reserve_bits(Builder *b, size_t need) {
  if (need <= b->bits_cap) return 0;
  {
    size_t cap = b->bits_cap ? b->bits_cap : 16;
    U *next;
    while (cap < need) cap *= 2;
    next = (U *)realloc(b->bits, cap * sizeof(U));
    if (!next) return -1;
    b->bits = next;
    b->bits_cap = cap;
  }
  return 0;
}

static int builder_reserve_gates(Builder *b, size_t need) {
  if (need <= b->gate_cap) return 0;
  {
    size_t cap = b->gate_cap ? b->gate_cap : 16;
    CsGate *next;
    while (cap < need) cap *= 2;
    next = (CsGate *)realloc(b->gates, cap * sizeof(CsGate));
    if (!next) return -1;
    b->gates = next;
    b->gate_cap = cap;
  }
  return 0;
}

static void builder_init(Builder *b, int n) {
  int i;
  memset(b, 0, sizeof(*b));
  b->n = n;
  b->full = mask_of(n);
  for (i = 0; i < n; ++i) {
    if (builder_reserve_bits(b, b->bits_count + 1) != 0) { b->error = BUILDER_OOM; return; }
    b->bits[b->bits_count++] = pi_bits(n, i);
  }
}

static void builder_free(Builder *b) {
  free(b->bits);
  free(b->gates);
  memset(b, 0, sizeof(*b));
}

static int builder_clone(Builder *dst, const Builder *src) {
  memset(dst, 0, sizeof(*dst));
  *dst = *src;
  dst->bits = NULL;
  dst->gates = NULL;
  if (src->bits_count > 0) {
    dst->bits = (U *)malloc(sizeof(U) * src->bits_count);
    if (!dst->bits) { dst->error = BUILDER_OOM; dst->bits_cap = 0; return -1; }
    memcpy(dst->bits, src->bits, sizeof(U) * src->bits_count);
    dst->bits_cap = src->bits_count;
  }
  if (src->gate_count > 0) {
    dst->gates = (CsGate *)malloc(sizeof(CsGate) * src->gate_count);
    if (!dst->gates) { dst->error = BUILDER_OOM; dst->gate_cap = 0; return -1; }
    memcpy(dst->gates, src->gates, sizeof(CsGate) * src->gate_count);
    dst->gate_cap = src->gate_count;
  }
  return 0;
}

static U builder_value(const Builder *b, Sig s) {
  return (s.node < 0 ? (U)0 : b->bits[s.node]) ^ (s.inv ? b->full : (U)0);
}

static Sig builder_gate(Builder *b, int op, Sig a, Sig bb) {
  U f;
  int inv;
  U norm;
  size_t i;
  Sig bad;
  bad.node = -1;
  bad.inv = 0;
  if (b->error) return bad;
  f = apply_op(op, builder_value(b, a), builder_value(b, bb), b->full);
  inv = (int)(f & 1);
  norm = f ^ (inv ? b->full : (U)0);
  if (!norm) { Sig s; s.node = -1; s.inv = inv; return s; }
  for (i = 0; i < b->bits_count; ++i) {
    if (b->bits[i] == norm) { Sig s; s.node = (int)i; s.inv = inv; return s; }
  }
  if (a.node < 0 || bb.node < 0 || a.node == bb.node) {
    b->error = BUILDER_UNARY;
    return bad;
  }
  if (a.node > bb.node) {
    Sig tmp = a;
    a = bb;
    bb = tmp;
    op = (op & 9) | ((op & 2) << 1) | ((op & 4) >> 1);
  }
  {
    int tt = 0;
    int r;
    for (r = 0; r < 4; ++r) {
      int t = r ^ (a.inv ? 1 : 0) ^ (bb.inv ? 2 : 0);
      tt |= (((op >> t) & 1) ^ inv) << r;
    }
    if (tt != 2 && tt != 4 && tt != 8 && tt != 14) {
      b->error = BUILDER_NON_AIG;
      return bad;
    }
    if (builder_reserve_bits(b, b->bits_count + 1) != 0 ||
        builder_reserve_gates(b, b->gate_count + 1) != 0) {
      b->error = BUILDER_OOM;
      return bad;
    }
    {
      int node = (int)b->bits_count;
      Sig s;
      b->bits[b->bits_count++] = norm;
      b->gates[b->gate_count].truth_table = tt;
      b->gates[b->gate_count].fanin0 = a.node;
      b->gates[b->gate_count].fanin1 = bb.node;
      b->gate_count += 1;
      s.node = node;
      s.inv = inv;
      return s;
    }
  }
}

typedef struct {
  const Builder *b;
  CsConstructiveResult *w;
  int *remap;
  int oom;
} FinishCtx;

static int finish_visit(FinishCtx *ctx, int v) {
  const CsGate *g;
  int a, bb, op, node;
  if (ctx->remap[v] >= 0) return ctx->remap[v];
  g = &ctx->b->gates[v - ctx->b->n];
  a = finish_visit(ctx, g->fanin0);
  bb = finish_visit(ctx, g->fanin1);
  op = g->truth_table;
  if (a > bb) {
    int tmp = a;
    a = bb;
    bb = tmp;
    op = (op & 9) | ((op & 2) << 1) | ((op & 4) >> 1);
  }
  node = ctx->b->n + (int)ctx->w->gate_count;
  /* gate storage was pre-sized to the builder gate count */
  ctx->w->gates[ctx->w->gate_count].truth_table = op;
  ctx->w->gates[ctx->w->gate_count].fanin0 = a;
  ctx->w->gates[ctx->w->gate_count].fanin1 = bb;
  ctx->w->gate_count += 1;
  ctx->remap[v] = node;
  return node;
}

static void builder_finish(const Builder *b, Sig out, const char *method,
                           CsConstructiveResult *w) {
  w_init(w);
  w->found = 1;
  w_set_method(w, method);
  w->output_inverted = out.inv;
  if (out.node < 0) {
    w->output_is_constant = 1;
    w->constant_value = out.inv;
    return;
  }
  {
    int *remap = (int *)malloc(sizeof(int) * (b->bits_count ? b->bits_count : 1));
    FinishCtx ctx;
    int i;
    if (!remap) { w_init(w); return; }
    for (i = 0; (size_t)i < b->bits_count; ++i) remap[i] = -1;
    for (i = 0; i < b->n; ++i) remap[i] = i;
    w->gates = (CsGate *)malloc(sizeof(CsGate) * (b->gate_count ? b->gate_count : 1));
    if (!w->gates) { free(remap); w_init(w); return; }
    ctx.b = b;
    ctx.w = w;
    ctx.remap = remap;
    ctx.oom = 0;
    w->output_node = finish_visit(&ctx, out.node);
    free(remap);
  }
}

/* Embed witness w (whose inputs are nodes[0..input_count)) into builder b.
 * Returns the output Sig. Sets b->error on failure paths. */
static Sig embed_witness(Builder *b, const CsConstructiveResult *w,
                         const Sig *inputs, size_t input_count) {
  Sig *nodes;
  Sig out;
  size_t i, count;
  if (w->output_is_constant) {
    Sig s;
    s.node = -1;
    s.inv = w->constant_value ? 1 : 0;
    return s;
  }
  count = input_count + w->gate_count;
  nodes = (Sig *)malloc(sizeof(Sig) * (count ? count : 1));
  if (!nodes) { b->error = BUILDER_OOM; out.node = -1; out.inv = 0; return out; }
  for (i = 0; i < input_count; ++i) nodes[i] = inputs[i];
  for (i = 0; i < w->gate_count; ++i) {
    const CsGate *g = &w->gates[i];
    Sig s = builder_gate(b, g->truth_table, nodes[g->fanin0], nodes[g->fanin1]);
    if (b->error) { free(nodes); out.node = -1; out.inv = 0; return out; }
    nodes[input_count + i] = s;
  }
  out = nodes[w->output_node];
  free(nodes);
  if (w->output_inverted) out = sig_neg(out);
  return out;
}

static Sig xor_by_aig(Builder *b, Sig lhs, Sig rhs) {
  Sig left_only = builder_gate(b, 2, lhs, rhs);
  Sig right_only;
  if (b->error) return left_only;
  right_only = builder_gate(b, 4, lhs, rhs);
  if (b->error) return right_only;
  return builder_gate(b, 14, left_only, right_only);
}

static int valid_witness(int n, U f, U c, const CsConstructiveResult *w) {
  size_t i;
  if (!w->found) return 0;
  if (w->output_is_constant) {
    return w->gate_count == 0 && (((w->constant_value ? mask_of(n) : (U)0) ^ f) & c) == 0;
  }
  if (w->output_node < 0 || w->output_node >= n + (int)w->gate_count) return 0;
  {
    U *v = (U *)calloc((size_t)n + w->gate_count + 1, sizeof(U));
    size_t count = 0;
    int ok = 1;
    int j;
    if (!v) return 0;
    for (j = 0; j < n; ++j) v[count++] = pi_bits(n, j);
    for (i = 0; i < w->gate_count; ++i) {
      const CsGate *g = &w->gates[i];
      int op_ok = 0;
      int oi;
      for (oi = 0; oi < 4; ++oi) if (g->truth_table == kOps[oi]) op_ok = 1;
      if (g->fanin0 < 0 || g->fanin0 >= g->fanin1 || g->fanin1 >= (int)count || !op_ok) {
        ok = 0;
        break;
      }
      v[count++] = apply_op(g->truth_table, v[g->fanin0], v[g->fanin1], mask_of(n));
    }
    if (ok && w->output_node >= 0 && (size_t)w->output_node < count) {
      ok = ((v[w->output_node] ^ (w->output_inverted ? mask_of(n) : (U)0) ^ f) & c) == 0;
    } else {
      ok = 0;
    }
    free(v);
    return ok;
  }
}

static void zero_witness(int n, U f, U c, CsConstructiveResult *out) {
  int i, inv;
  w_init(out);
  for (i = -1; i < n; ++i) {
    for (inv = 0; inv <= 1; ++inv) {
      U v = (i < 0 ? (U)0 : pi_bits(n, i)) ^ (inv ? mask_of(n) : (U)0);
      if (((v ^ f) & c) == 0) {
        out->found = 1;
        out->method[0] = '\0';
        w_set_method(out, "literal");
        out->output_node = i;
        out->output_is_constant = i < 0;
        out->constant_value = inv;
        out->output_inverted = inv;
        return;
      }
    }
  }
}

/* ---------- supplemental recipes (32768-entry table, heap built) ---------- */

typedef struct {
  int witness_index; /* -1 = none */
  int p[4];
  int phase;
  int inv;
} Recipe;

static Recipe *g_recipes = NULL;

static void build_recipes(void) {
  int wi;
  if (g_recipes) return;
  g_recipes = (Recipe *)malloc(sizeof(Recipe) * 32768);
  if (!g_recipes) return;
  memset(g_recipes, 0, sizeof(Recipe) * 32768);
  {
    int i;
    for (i = 0; i < 32768; ++i) g_recipes[i].witness_index = -1;
  }
  for (wi = 0; wi < 147; ++wi) {
    const CsSupplementalWitness *sw = &cs_supplemental_witnesses[wi];
    int p[4] = {0, 1, 2, 3};
    do {
      int phase;
      for (phase = 0; phase < 16; ++phase) {
        unsigned f = 0;
        int r, i;
        int inv;
        Recipe *e;
        for (r = 0; r < 16; ++r) {
          int old = phase;
          for (i = 0; i < 4; ++i) if (r & (1 << p[i])) old ^= 1 << i;
          f |= ((sw->tt >> old) & 1u) << r;
        }
        inv = (int)(f & 1u);
        f ^= inv ? 65535u : 0u;
        e = &g_recipes[f >> 1];
        if (e->witness_index < 0 ||
            (int)cs_supplemental_witnesses[e->witness_index].gate_count >
                (int)sw->gate_count) {
          e->witness_index = wi;
          memcpy(e->p, p, sizeof(p));
          e->phase = phase;
          e->inv = inv;
        }
      }
    } while (next_perm_int(p, 4));
  }
}

/* Returns BUILDER_* error (0 on the normal paths). */
static int lookup_complete(int n, U f, CsConstructiveResult *out) {
  CsConstructiveResult z;
  int inv;
  U norm;
  uint64_t code = 0;
  zero_witness(n, f, mask_of(n), &z);
  if (z.found) { *out = z; return 0; }
  w_init(out);
  if (n < 2 || n > 4) return 0;
  inv = (int)(f & 1);
  norm = f ^ (inv ? mask_of(n) : (U)0);
  code = n == 2 ? cs_witness2[norm >> 1]
                : n == 3 ? cs_witness3[norm >> 1]
                         : cs_witness4[norm >> 1];
  if (code) {
    CsConstructiveResult w;
    int count;
    int i;
    w_init(&w);
    w.found = 1;
    w_set_method(&w, "enumerated-library");
    w.output_inverted = inv;
    count = (int)(code & 7);
    w.output_node = n + count - 1;
    w.gate_count = (size_t)count;
    if (count > 0) {
      w.gates = (CsGate *)malloc(sizeof(CsGate) * (size_t)count);
      if (!w.gates) return BUILDER_OOM;
    }
    for (i = 0; i < count; ++i) {
      unsigned byte = (unsigned)((code >> (3 + 8 * i)) & 255u);
      int rank = (int)(byte / 4);
      int b = 1, a;
      while (b * (b + 1) / 2 <= rank) ++b;
      a = rank - b * (b - 1) / 2;
      w.gates[i].truth_table = kOps[byte % 4];
      w.gates[i].fanin0 = a;
      w.gates[i].fanin1 = b;
    }
    if (valid_witness(n, f, mask_of(n), &w)) {
      *out = w;
    } else {
      free(w.gates);
      w_init(out);
    }
    return 0;
  }
  if (n == 4) {
    Recipe *e;
    build_recipes();
    if (!g_recipes) return BUILDER_OOM;
    e = &g_recipes[norm >> 1];
    if (e->witness_index >= 0) {
      const CsSupplementalWitness *sw = &cs_supplemental_witnesses[e->witness_index];
      Builder b;
      CsConstructiveResult w;
      Sig inputs[4];
      Sig s;
      int i;
      CsConstructiveResult built;
      builder_init(&b, n);
      if (b.error) { builder_free(&b); return b.error; }
      for (i = 0; i < 4; ++i) {
        inputs[i].node = e->p[i];
        inputs[i].inv = (e->phase >> i) & 1;
      }
      w_init(&w);
      w.found = 1;
      w.gate_count = sw->gate_count;
      w.gates = (CsGate *)malloc(sizeof(CsGate) * (w.gate_count ? w.gate_count : 1));
      if (!w.gates) { builder_free(&b); return BUILDER_OOM; }
      memcpy(w.gates, cs_supplemental_gates + sw->gate_offset,
             sizeof(CsGate) * w.gate_count);
      w.output_node = sw->out;
      w.output_inverted = sw->inv;
      s = embed_witness(&b, &w, inputs, 4);
      free(w.gates);
      if (b.error) { builder_free(&b); return b.error; }
      s.inv ^= e->inv ^ inv;
      builder_finish(&b, s, "supplemental-library", &built);
      builder_free(&b);
      if (valid_witness(n, f, mask_of(n), &built)) {
        *out = built;
      } else {
        free(built.gates);
        w_init(out);
      }
    }
  }
  return 0;
}

/* ---------- SW1 witness cache ---------- */

typedef struct {
  int n;
  U f; /* normalized (output phase folded) */
  U c;
  CsConstructiveResult w;
} CacheEntry;

typedef struct {
  CacheEntry *entries;
  size_t count, cap;
  int oom;
} Cache;

static void cache_free(Cache *cache) {
  size_t i;
  for (i = 0; i < cache->count; ++i) free(cache->entries[i].w.gates);
  free(cache->entries);
  memset(cache, 0, sizeof(*cache));
}

static CacheEntry *cache_find(Cache *cache, int n, U f, U c) {
  size_t i;
  for (i = 0; i < cache->count; ++i) {
    if (cache->entries[i].n == n && cache->entries[i].f == f && cache->entries[i].c == c)
      return &cache->entries[i];
  }
  return NULL;
}

/* Read one line (without the newline) into a malloc'd buffer. */
static char *read_line(FILE *in, size_t *len_out) {
  size_t len = 0, cap = 128;
  char *buf = (char *)malloc(cap);
  int ch;
  if (!buf) return NULL;
  while ((ch = fgetc(in)) != EOF && ch != '\n') {
    if (len + 2 > cap) {
      char *next;
      cap *= 2;
      next = (char *)realloc(buf, cap);
      if (!next) { free(buf); return NULL; }
      buf = next;
    }
    buf[len++] = (char)ch;
  }
  if (ch == EOF && len == 0) { free(buf); return NULL; }
  buf[len] = '\0';
  *len_out = len;
  return buf;
}

static int parse_long_token(const char *s, long *out) {
  char *end = NULL;
  long v;
  if (!s || !*s) return 0;
  v = strtol(s, &end, 10);
  if (end == s || *end != '\0') return 0;
  *out = v;
  return 1;
}

static int parse_u64_hex_token(const char *s, U *out) {
  char *end = NULL;
  unsigned long long v;
  if (!s || !*s) return 0;
  /* strtoull accepts an optional sign and 0x prefix with base 16, close
   * enough to the C++ stream extraction for generated cache files. */
  v = strtoull(s, &end, 16);
  if (end == s || *end != '\0') return 0;
  *out = (U)v;
  return 1;
}

static void load_cache(const char *path, int report_invalid, Cache *cache) {
  FILE *in;
  size_t bad = 0;
  memset(cache, 0, sizeof(*cache));
  if (!path || !*path) return;
  in = cs_fopen(path, "r");
  if (!in) return;
  for (;;) {
    size_t len = 0;
    char *line = read_line(in, &len);
    char *tokens[4100];
    size_t ntok = 0;
    char *p;
    int invalid = 0;
    long n_long = 0, k_long = 0, out_long = 0, inv_long = 0;
    U f_val = 0;
    CsConstructiveResult w;
    if (!line) break;
    if (len == 0 || line[0] == '#') { free(line); continue; }
    /* tokenize in place */
    p = line;
    while (*p && ntok < sizeof(tokens) / sizeof(tokens[0])) {
      while (*p && isspace((unsigned char)*p)) ++p;
      if (!*p) break;
      tokens[ntok++] = p;
      while (*p && !isspace((unsigned char)*p)) ++p;
      if (*p) { *p = '\0'; ++p; }
    }
    if (ntok < 6 || strcmp(tokens[0], "SW1") != 0 ||
        !parse_long_token(tokens[1], &n_long) ||
        !parse_u64_hex_token(tokens[2], &f_val) ||
        !parse_long_token(tokens[3], &k_long) ||
        !parse_long_token(tokens[4], &out_long) ||
        !parse_long_token(tokens[5], &inv_long) ||
        n_long < 0 || n_long > 6 || k_long < 0 || k_long > 1000 ||
        inv_long < 0 || inv_long > 1 ||
        (f_val & ~mask_of((int)n_long))) {
      ++bad;
      free(line);
      continue;
    }
    w_init(&w);
    w.found = 1;
    w_set_method(&w, "witness-cache");
    w.output_node = (int)out_long;
    w.output_inverted = (int)inv_long;
    w.output_is_constant = out_long == -1;
    w.constant_value = (int)inv_long;
    {
      long gi;
      if (k_long > 0) {
        w.gates = (CsGate *)malloc(sizeof(CsGate) * (size_t)k_long);
        if (!w.gates) { cache->oom = 1; ++bad; free(line); continue; }
      }
      w.gate_count = 0;
      for (gi = 0; gi < k_long; ++gi) {
        long tt, f0, f1;
        size_t base = 6 + (size_t)gi * 3;
        if (base + 2 >= ntok ||
            !parse_long_token(tokens[base], &tt) ||
            !parse_long_token(tokens[base + 1], &f0) ||
            !parse_long_token(tokens[base + 2], &f1)) {
          invalid = 1;
          break;
        }
        w.gates[w.gate_count].truth_table = (int)tt;
        w.gates[w.gate_count].fanin0 = (int)f0;
        w.gates[w.gate_count].fanin1 = (int)f1;
        w.gate_count += 1;
      }
      if (!invalid && ntok > 6 + (size_t)k_long * 3) invalid = 1;
      if (!invalid && !valid_witness((int)n_long, f_val, mask_of((int)n_long), &w))
        invalid = 1;
    }
    free(line);
    if (invalid) {
      free(w.gates);
      ++bad;
      continue;
    }
    {
      U f_norm = f_val;
      CacheEntry *existing;
      int phase = (int)(f_val & 1);
      if (phase) {
        f_norm ^= mask_of((int)n_long);
        w.output_inverted = !w.output_inverted;
        w.constant_value ^= 1;
      }
      existing = cache_find(cache, (int)n_long, f_norm, mask_of((int)n_long));
      if (!existing) {
        if (cache->count == cache->cap) {
          size_t cap = cache->cap ? cache->cap * 2 : 16;
          CacheEntry *next = (CacheEntry *)realloc(cache->entries, cap * sizeof(CacheEntry));
          if (!next) { cache->oom = 1; free(w.gates); ++bad; continue; }
          cache->entries = next;
          cache->cap = cap;
        }
        existing = &cache->entries[cache->count++];
        memset(existing, 0, sizeof(*existing));
        existing->n = (int)n_long;
        existing->f = f_norm;
        existing->c = mask_of((int)n_long);
        existing->w = w;
      } else if (existing->w.gate_count > w.gate_count) {
        free(existing->w.gates);
        existing->w = w;
      } else {
        free(w.gates);
      }
    }
  }
  fclose(in);
  if (report_invalid && bad)
    fprintf(stderr, "warning: ignored %zu invalid witness-cache line(s)\n", bad);
}

static void restrict_one(int n, U f, U c, int i, int a, U *rf, U *rc) {
  int j = 0;
  int r;
  *rf = 0;
  *rc = 0;
  for (r = 0; r < (1 << n); ++r) {
    if (((r >> i) & 1) == a) {
      *rf |= ((f >> r) & 1) << j;
      *rc |= ((c >> r) & 1) << j;
      ++j;
    }
  }
}

static Sig *other_inputs(int n, int skip, size_t *count_out) {
  Sig *r = (Sig *)malloc(sizeof(Sig) * (size_t)(n > 0 ? n : 1));
  size_t count = 0;
  int j;
  if (!r) { *count_out = 0; return NULL; }
  for (j = 0; j < n; ++j) if (j != skip) {
    r[count].node = j;
    r[count].inv = 0;
    ++count;
  }
  *count_out = count;
  return r;
}

/* ---------- Search ---------- */

typedef struct {
  CsConstructiveResult witness;
  U *signals;
  size_t signal_count;
  U output;
} Realization;

typedef struct {
  Realization *items;
  size_t count, cap;
} Alternatives;

typedef struct {
  int n;
  U f;
  U c;
  int k;
  Alternatives alt;
} RecEntry;

typedef struct {
  const CsOptions *options;
  Cache cache;
  uint64_t used;
  uint64_t limit;
  int fatal;
  RecEntry **rec;
  size_t rec_count, rec_cap;
} Search;

static int search_tick(Search *s) {
  if (s->used >= s->limit) return 0;
  s->used += 1;
  return 1;
}

static int sig_cmp_u64(const void *pa, const void *pb) {
  U a = *(const U *)pa, b = *(const U *)pb;
  return a < b ? -1 : a > b ? 1 : 0;
}

static void real_free(Realization *r) {
  free(r->witness.gates);
  free(r->signals);
  memset(r, 0, sizeof(*r));
}

static void alternatives_free(Alternatives *a) {
  size_t i;
  for (i = 0; i < a->count; ++i) real_free(&a->items[i]);
  free(a->items);
  memset(a, 0, sizeof(*a));
}

static void search_free(Search *s) {
  size_t i;
  cache_free(&s->cache);
  for (i = 0; i < s->rec_count; ++i) {
    alternatives_free(&s->rec[i]->alt);
    free(s->rec[i]);
  }
  free(s->rec);
  memset(s, 0, sizeof(*s));
}

static int done_witness(const CsConstructiveResult *w, int stop) {
  return w->found && (int)w->gate_count <= stop;
}

/* Takes ownership of cand in all paths. */
static void consider(Search *s, CsConstructiveResult *best, CsConstructiveResult cand,
                     int k, int n, U f, U c) {
  (void)s;
  if (!cand.found || (int)cand.gate_count > k ||
      (best->found && cand.gate_count >= best->gate_count)) {
    free(cand.gates);
    return;
  }
  if (!valid_witness(n, f, c, &cand)) {
    free(cand.gates);
    return;
  }
  free(best->gates);
  *best = cand;
}

static void search_lookup(Search *s, int n, U f, U c, int k, CsConstructiveResult *out) {
  CsConstructiveResult best;
  int err;
  w_init(&best);
  zero_witness(n, f, c, &best);
  if (c == mask_of(n)) {
    int inv = (int)(f & 1);
    U norm = f ^ (inv ? mask_of(n) : (U)0);
    CacheEntry *it = cache_find(&s->cache, n, norm, c);
    if (it) {
      CsConstructiveResult w;
      if (w_clone(&w, &it->w) == 0) {
        w.output_inverted ^= inv;
        if (w.output_is_constant) w.constant_value ^= inv;
        consider(s, &best, w, k, n, f, c);
      } else {
        s->fatal = BUILDER_OOM;
      }
    }
    if (!s->fatal) {
      CsConstructiveResult cand;
      err = lookup_complete(n, f, &cand);
      if (err) s->fatal = err;
      else consider(s, &best, cand, k, n, f, c);
    }
  } else if (n <= 4 && !s->fatal) {
    U free_mask = mask_of(n) ^ c;
    int missing = 0;
    U x;
    for (x = free_mask; x; x &= x - 1) ++missing;
    if (missing <= 8) {
      U sub;
      for (sub = free_mask;; sub = (sub - 1) & free_mask) {
        CsConstructiveResult cand;
        if (!search_tick(s)) break;
        err = lookup_complete(n, (f & c) | sub, &cand);
        if (err) { s->fatal = err; break; }
        consider(s, &best, cand, k, n, f, c);
        if (!sub || (best.found && best.gate_count == 0)) break;
      }
    }
  }
  if (s->fatal) {
    free(best.gates);
    w_init(out);
    return;
  }
  *out = best;
}

static void retain_realization(Search *s, Alternatives *out, CsConstructiveResult w,
                               int k, int n, U f, U c) {
  const size_t beam = 3;
  Builder builder;
  Sig *inputs;
  Sig out_sig;
  U value;
  U *signals = NULL;
  size_t signal_count, i, pos;
  if (!w.found || (int)w.gate_count > k ||
      (out->count == beam && w.gate_count > out->items[out->count - 1].witness.gate_count)) {
    free(w.gates);
    return;
  }
  if (!valid_witness(n, f, c, &w)) {
    free(w.gates);
    return;
  }
  builder_init(&builder, n);
  if (builder.error) { s->fatal = builder.error; free(w.gates); builder_free(&builder); return; }
  inputs = (Sig *)malloc(sizeof(Sig) * (size_t)(n > 0 ? n : 1));
  if (!inputs) { s->fatal = BUILDER_OOM; free(w.gates); builder_free(&builder); return; }
  {
    int axis;
    for (axis = 0; axis < n; ++axis) { inputs[axis].node = axis; inputs[axis].inv = 0; }
  }
  out_sig = embed_witness(&builder, &w, inputs, (size_t)n);
  free(inputs);
  if (builder.error) {
    s->fatal = builder.error;
    free(w.gates);
    builder_free(&builder);
    return;
  }
  value = builder_value(&builder, out_sig);
  signal_count = builder.bits_count > (size_t)n ? builder.bits_count - (size_t)n : 0;
  if (signal_count > 0) {
    signals = (U *)malloc(sizeof(U) * signal_count);
    if (!signals) { s->fatal = BUILDER_OOM; free(w.gates); builder_free(&builder); return; }
    memcpy(signals, builder.bits + n, sizeof(U) * signal_count);
    qsort(signals, signal_count, sizeof(U), sig_cmp_u64);
  }
  builder_free(&builder);
  for (i = 0; i < out->count; ++i) {
    Realization *ex = &out->items[i];
    if (ex->output == value && ex->signal_count == signal_count &&
        (signal_count == 0 || memcmp(ex->signals, signals, sizeof(U) * signal_count) == 0)) {
      free(w.gates);
      free(signals);
      return;
    }
  }
  pos = 0;
  while (pos < out->count && out->items[pos].witness.gate_count <= w.gate_count) ++pos;
  /* upper_bound semantics: first element with gate count > w's */
  if (out->count == beam && pos == out->count) {
    free(w.gates);
    free(signals);
    return;
  }
  if (out->count == out->cap) {
    size_t cap = out->cap ? out->cap * 2 : 4;
    Realization *next = (Realization *)realloc(out->items, cap * sizeof(Realization));
    if (!next) { s->fatal = BUILDER_OOM; free(w.gates); free(signals); return; }
    out->items = next;
    out->cap = cap;
  }
  memmove(out->items + pos + 1, out->items + pos,
          (out->count - pos) * sizeof(Realization));
  out->items[pos].witness = w;
  out->items[pos].signals = signals;
  out->items[pos].signal_count = signal_count;
  out->items[pos].output = value;
  out->count += 1;
  if (out->count > beam) {
    real_free(&out->items[out->count - 1]);
    out->count -= 1;
  }
}

static Alternatives *search_recursive(Search *s, int n, U f, U c, int k, int goal);

static void decompose_block(Search *s, Alternatives *out, int n, U f, U c, int k,
                            unsigned block, int width, int goal) {
  Sig *selected = NULL, *outside = NULL;
  size_t sel_count = 0, out_count = 0;
  U slices_zero[16];
  U slices_one[16];
  const int slice_count = 1 << (n - width);
  int any = 0;
  int row, i;
  U signal;
  selected = (Sig *)malloc(sizeof(Sig) * (size_t)(n > 0 ? n : 1));
  outside = (Sig *)malloc(sizeof(Sig) * (size_t)(n > 0 ? n : 1));
  if (!selected || !outside) {
    s->fatal = BUILDER_OOM;
    free(selected); free(outside);
    return;
  }
  for (i = 0; i < n; ++i) {
    Sig sg;
    sg.node = i;
    sg.inv = 0;
    if (block & (1u << i)) selected[sel_count++] = sg;
    else outside[out_count++] = sg;
  }
  memset(slices_zero, 0, sizeof(slices_zero));
  memset(slices_one, 0, sizeof(slices_one));
  for (row = 0; row < (1 << n); ++row) {
    int inner = 0, outer = 0;
    size_t q;
    if (!((c >> row) & 1)) continue;
    for (q = 0; q < sel_count; ++q)
      inner |= ((row >> selected[q].node) & 1) << (int)q;
    for (q = 0; q < out_count; ++q)
      outer |= ((row >> outside[q].node) & 1) << (int)q;
    if ((f >> row) & 1) slices_one[outer] |= (U)1 << inner;
    else slices_zero[outer] |= (U)1 << inner;
  }
  for (i = 0; i < slice_count; ++i)
    if (slices_zero[i] && slices_one[i]) any = 1;
  if (!any) { free(selected); free(outside); return; }

  for (signal = 2; signal <= mask_of(width) && search_tick(s); signal += 2) {
    U residual_truth = 0, residual_care = 0;
    int consistent = 1;
    CsConstructiveResult impl;
    int impl_err;
    int cost;
    Alternatives *residual;
    size_t ridx;
    for (i = 0; i < slice_count; ++i) {
      const U zero = slices_zero[i];
      const U one = slices_one[i];
      if (((zero & signal) && (one & signal)) ||
          ((zero & ~signal) && (one & ~signal))) {
        consistent = 0;
        break;
      }
      if ((zero | one) & ~signal) residual_care |= (U)1 << (2 * i);
      if ((zero | one) & signal) residual_care |= (U)1 << (2 * i + 1);
      if (one & ~signal) residual_truth |= (U)1 << (2 * i);
      if (one & signal) residual_truth |= (U)1 << (2 * i + 1);
    }
    if (!consistent) continue;
    impl_err = lookup_complete(width, signal, &impl);
    if (impl_err) { s->fatal = impl_err; break; }
    cost = (int)impl.gate_count;
    if (!impl.found || cost == 0 || cost > k) {
      free(impl.gates);
      continue;
    }
    residual = search_recursive(s, n - width + 1, residual_truth, residual_care,
                                k - cost, -1);
    if (s->fatal) { free(impl.gates); break; }
    for (ridx = 0; ridx < residual->count; ++ridx) {
      Builder builder;
      Sig block_signal;
      Sig *inputs2;
      size_t in_count = 0;
      Sig output;
      CsConstructiveResult built;
      size_t q;
      if (!search_tick(s)) { free(impl.gates); free(selected); free(outside); return; }
      builder_init(&builder, n);
      if (builder.error) { s->fatal = builder.error; free(impl.gates); builder_free(&builder); break; }
      block_signal = embed_witness(&builder, &impl, selected, sel_count);
      if (builder.error) { s->fatal = builder.error; free(impl.gates); builder_free(&builder); break; }
      inputs2 = (Sig *)malloc(sizeof(Sig) * (sel_count + out_count + 1));
      if (!inputs2) { s->fatal = BUILDER_OOM; free(impl.gates); builder_free(&builder); break; }
      inputs2[in_count++] = block_signal;
      for (q = 0; q < out_count; ++q) inputs2[in_count++] = outside[q];
      output = embed_witness(&builder, &residual->items[ridx].witness, inputs2, in_count);
      free(inputs2);
      if (builder.error) { s->fatal = builder.error; free(impl.gates); builder_free(&builder); break; }
      builder_finish(&builder, output,
                     width == 2 ? "recursive-pair-decomposition"
                                : "recursive-ternary-decomposition",
                     &built);
      builder_free(&builder);
      retain_realization(s, out, built, k, n, f, c);
      if (out->count > 0 && done_witness(&out->items[0].witness, goal)) {
        free(impl.gates);
        free(selected);
        free(outside);
        return;
      }
      if (s->fatal) break;
    }
    free(impl.gates);
    if (s->fatal) break;
  }
  free(selected);
  free(outside);
}

static Alternatives *search_recursive(Search *s, int n, U f, U c, int k, int goal) {
  RecEntry *entry = NULL;
  size_t i;
  int fresh = 0;
  Alternatives *out;
  const U key_f = f & c;
  for (i = 0; i < s->rec_count; ++i) {
    RecEntry *e = s->rec[i];
    if (e->n == n && e->f == key_f && e->c == c && e->k == k) { entry = e; break; }
  }
  if (!entry) {
    entry = (RecEntry *)malloc(sizeof(RecEntry));
    if (!entry) { s->fatal = BUILDER_OOM; return NULL; }
    memset(entry, 0, sizeof(*entry));
    entry->n = n;
    entry->f = key_f;
    entry->c = c;
    entry->k = k;
    if (s->rec_count == s->rec_cap) {
      size_t cap = s->rec_cap ? s->rec_cap * 2 : 32;
      RecEntry **next = (RecEntry **)realloc(s->rec, cap * sizeof(RecEntry *));
      if (!next) { s->fatal = BUILDER_OOM; free(entry); return NULL; }
      s->rec = next;
      s->rec_cap = cap;
    }
    s->rec[s->rec_count++] = entry;
    fresh = 1;
  }
  out = &entry->alt;
  if (!fresh || k < 0 || !search_tick(s)) return out;
  {
    CsConstructiveResult init;
    if (n <= 3) search_lookup(s, n, f & c, c, k, &init);
    else zero_witness(n, f, c, &init);
    if (s->fatal) return out;
    retain_realization(s, out, init, k, n, f, c);
    if (s->fatal) return out;
  }
  if (n < 2 || k == 0 || (out->count > 0 && out->items[0].witness.gate_count == 0))
    return out;
  {
    int axis;
    for (axis = 0; axis < n; ++axis) {
      U f0, f1, c0, c1;
      Sig *inputs;
      size_t input_count = 0;
      int reached;
      if (out->count > 0 && done_witness(&out->items[0].witness, goal)) break;
      if (!search_tick(s)) break;
      restrict_one(n, f, c, axis, 0, &f0, &c0);
      restrict_one(n, f, c, axis, 1, &f1, &c1);
      inputs = other_inputs(n, axis, &input_count);
      if (!inputs) { s->fatal = BUILDER_OOM; return out; }
      if (!((f0 ^ f1) & c0 & c1)) {
        Alternatives *shared = search_recursive(
            s, n - 1, (f0 & c0) | (f1 & c1), c0 | c1, k, -1);
        size_t sidx;
        if (!shared) { free(inputs); return out; }
        for (sidx = 0; sidx < shared->count; ++sidx) {
          Builder builder;
          Sig out_signal;
          CsConstructiveResult built;
          if (!search_tick(s)) break;
          builder_init(&builder, n);
          if (builder.error) { s->fatal = builder.error; break; }
          out_signal = embed_witness(&builder, &shared->items[sidx].witness,
                                     inputs, input_count);
          if (builder.error) { s->fatal = builder.error; builder_free(&builder); break; }
          builder_finish(&builder, out_signal, "recursive-cofactor-merge", &built);
          builder_free(&builder);
          retain_realization(s, out, built, k, n, f, c);
          if (s->fatal) break;
        }
        if (s->fatal) { free(inputs); return out; }
      }
      reached = out->count > 0 && done_witness(&out->items[0].witness, goal);
      if (!reached) {
        Alternatives *low = search_recursive(s, n - 1, f0, c0, k, -1);
        Alternatives *high = search_recursive(s, n - 1, f1, c1, k, -1);
        size_t ia, ib;
        if (!low || !high) { free(inputs); return out; }
        for (ia = 0; ia < low->count && !s->fatal; ++ia) {
          for (ib = 0; ib < high->count; ++ib) {
            Builder builder;
            Sig lo, hi, x;
            U lo_bits, hi_bits;
            if ((out->count > 0 && done_witness(&out->items[0].witness, goal)) ||
                !search_tick(s))
              break;
            builder_init(&builder, n);
            if (builder.error) { s->fatal = builder.error; break; }
            lo = embed_witness(&builder, &low->items[ia].witness, inputs, input_count);
            if (builder.error) { s->fatal = builder.error; builder_free(&builder); break; }
            hi = embed_witness(&builder, &high->items[ib].witness, inputs, input_count);
            if (builder.error) { s->fatal = builder.error; builder_free(&builder); break; }
            x.node = axis;
            x.inv = 0;
            lo_bits = builder_value(&builder, lo);
            hi_bits = builder_value(&builder, hi);
            if ((lo_bits & ~hi_bits) == 0 || (hi_bits & ~lo_bits) == 0) {
              const int increasing = (lo_bits & ~hi_bits) == 0;
              const Sig narrow = increasing ? lo : hi;
              const Sig wide = increasing ? hi : lo;
              const Sig select = increasing ? x : sig_neg(x);
              Sig inner = builder_gate(&builder, 8, select, wide);
              Sig by_union;
              CsConstructiveResult built;
              if (builder.error) { s->fatal = builder.error; builder_free(&builder); break; }
              by_union = builder_gate(&builder, 14, narrow, inner);
              if (builder.error) { s->fatal = builder.error; builder_free(&builder); break; }
              builder_finish(&builder, by_union, "recursive-cofactor-implication", &built);
              retain_realization(s, out, built, k, n, f, c);
              if (s->fatal) { builder_free(&builder); break; }
              if ((out->count > 0 && done_witness(&out->items[0].witness, goal)) ||
                  !search_tick(s)) {
                builder_free(&builder);
                continue;
              }
              {
                Sig inner2 = builder_gate(&builder, 14, select, narrow);
                Sig by_intersection;
                CsConstructiveResult built2;
                if (builder.error) { s->fatal = builder.error; builder_free(&builder); break; }
                by_intersection = builder_gate(&builder, 8, wide, inner2);
                if (builder.error) { s->fatal = builder.error; builder_free(&builder); break; }
                builder_finish(&builder, by_intersection,
                               "recursive-cofactor-implication", &built2);
                retain_realization(s, out, built2, k, n, f, c);
              }
            } else {
              Sig l = builder_gate(&builder, 8, sig_neg(x), lo);
              Sig h, joined;
              CsConstructiveResult built;
              if (builder.error) { s->fatal = builder.error; builder_free(&builder); break; }
              h = builder_gate(&builder, 8, x, hi);
              if (builder.error) { s->fatal = builder.error; builder_free(&builder); break; }
              joined = builder_gate(&builder, 14, l, h);
              if (builder.error) { s->fatal = builder.error; builder_free(&builder); break; }
              builder_finish(&builder, joined, "recursive-cofactor-shannon", &built);
              retain_realization(s, out, built, k, n, f, c);
            }
            builder_free(&builder);
            if (s->fatal) break;
          }
          if (s->fatal) break;
          if (out->count > 0 && done_witness(&out->items[0].witness, goal)) break;
        }
      }
      free(inputs);
      if (s->fatal) return out;
    }
  }
  {
    int widths[2] = {2, 3};
    int wi;
    for (wi = 0; wi < 2; ++wi) {
      const int width = widths[wi];
      unsigned block;
      if (width >= n) break;
      if (out->count > 0 && done_witness(&out->items[0].witness, goal)) break;
      for (block = 1; block < (1u << n); ++block) {
        unsigned bits = block;
        int count = 0;
        if (out->count > 0 && done_witness(&out->items[0].witness, goal)) break;
        if (s->used >= s->limit) break;
        for (; bits; bits &= bits - 1) ++count;
        if (count == width && search_tick(s))
          decompose_block(s, out, n, f, c, k, block, width, goal);
        if (s->fatal) return out;
      }
    }
  }
  return out;
}

typedef struct {
  CsConstructiveResult w[2];
  U f[2];
  U c[2];
} Cofactor;

typedef struct {
  Builder *b;
  Sig *nodes;
  size_t nodes_count, nodes_cap;
  int source;
  U subset;
  int use;
  int have;
  Sig h;
  int x;
  int a;
  int control;
} InsertCtx;

static Sig insert_read(InsertCtx *ctx, int id) {
  Sig s = ctx->nodes[id];
  int replace;
  if (id != ctx->source) return s;
  replace = (int)((ctx->subset >> ctx->use) & 1);
  ctx->use += 1;
  if (!replace) return s;
  if (!ctx->have) {
    Sig enabled;
    enabled.node = ctx->x;
    enabled.inv = ctx->a == 0;
    if (ctx->control) ctx->h = builder_gate(ctx->b, 14, s, sig_neg(enabled));
    else ctx->h = builder_gate(ctx->b, 8, s, enabled);
    ctx->have = 1;
  }
  return ctx->h;
}

static void insert_one(Search *s, CsConstructiveResult *best, int n, U f, U c,
                       int k, int stop, int x, int a,
                       const CsConstructiveResult *base) {
  int count, source;
  if (!base->found || base->output_is_constant ||
      (int)base->gate_count + 1 > k)
    return;
  count = n - 1 + (int)base->gate_count;
  for (source = 0; source < count && !done_witness(best, stop); ++source) {
    int uses = base->output_node == source ? 1 : 0;
    size_t gi;
    int control;
    for (gi = 0; gi < base->gate_count; ++gi) {
      uses += base->gates[gi].fanin0 == source;
      uses += base->gates[gi].fanin1 == source;
    }
    if (!uses || uses >= 63) continue;
    for (control = 0; control < 2; ++control) {
      U subset;
      for (subset = 1; subset < ((U)1 << uses); ++subset) {
        Builder builder;
        InsertCtx ctx;
        size_t node_count = 0;
        Sig out_sig;
        if (!search_tick(s) || done_witness(best, stop)) return;
        builder_init(&builder, n);
        if (builder.error) { s->fatal = builder.error; builder_free(&builder); return; }
        memset(&ctx, 0, sizeof(ctx));
        ctx.b = &builder;
        ctx.source = source;
        ctx.subset = subset;
        ctx.x = x;
        ctx.a = a;
        ctx.control = control;
        ctx.nodes = other_inputs(n, x, &node_count);
        if (!ctx.nodes) { s->fatal = BUILDER_OOM; builder_free(&builder); return; }
        ctx.nodes_count = node_count;
        ctx.nodes_cap = (size_t)(n > 0 ? n : 1);
        {
          size_t q;
          for (q = 0; q < base->gate_count; ++q) {
            const CsGate *g = &base->gates[q];
            Sig u = insert_read(&ctx, g->fanin0);
            Sig v, ns;
            if (builder.error) break;
            v = insert_read(&ctx, g->fanin1);
            if (builder.error) break;
            ns = builder_gate(&builder, g->truth_table, u, v);
            if (builder.error) break;
            if (ctx.nodes_count == ctx.nodes_cap) {
              Sig *next;
              size_t cap = ctx.nodes_cap * 2;
              next = (Sig *)realloc(ctx.nodes, cap * sizeof(Sig));
              if (!next) { builder.error = BUILDER_OOM; break; }
              ctx.nodes = next;
              ctx.nodes_cap = cap;
            }
            ctx.nodes[ctx.nodes_count++] = ns;
          }
        }
        if (builder.error) {
          s->fatal = builder.error;
          free(ctx.nodes);
          builder_free(&builder);
          return;
        }
        out_sig = insert_read(&ctx, base->output_node);
        out_sig.inv ^= base->output_inverted;
        if (builder.error) {
          s->fatal = builder.error;
          free(ctx.nodes);
          builder_free(&builder);
          return;
        }
        if (((builder_value(&builder, out_sig) ^ f) & c) == 0) {
          CsConstructiveResult built;
          builder_finish(&builder, out_sig, "cofactor-insertion", &built);
          consider(s, best, built, k, n, f, c);
        }
        free(ctx.nodes);
        builder_free(&builder);
        if (s->fatal) return;
      }
    }
  }
}

/* Takes ownership of b (frees it on every path). */
static void extend_search(Search *s, CsConstructiveResult *best, int n, U f, U c,
                          int k, int stop, Builder b, int depth) {
  size_t count, i, j;
  int oi;
  if (depth <= 0 || done_witness(best, stop)) { builder_free(&b); return; }
  count = b.bits_count;
  for (i = 0; i < count; ++i) {
    for (j = i + 1; j < count; ++j) {
      for (oi = 0; oi < 4; ++oi) {
        const int op = kOps[oi];
        U norm;
        Builder next;
        Sig sg;
        int inv;
        if (!search_tick(s) || done_witness(best, stop)) { builder_free(&b); return; }
        norm = apply_op(op, b.bits[i], b.bits[j], b.full);
        if (!norm) continue;
        {
          size_t q;
          int exists = 0;
          for (q = 0; q < b.bits_count; ++q) if (b.bits[q] == norm) exists = 1;
          if (exists) continue;
        }
        if (builder_clone(&next, &b) != 0) {
          s->fatal = BUILDER_OOM;
          builder_free(&next);
          builder_free(&b);
          return;
        }
        {
          Sig in0, in1;
          in0.node = (int)i; in0.inv = 0;
          in1.node = (int)j; in1.inv = 0;
          sg = builder_gate(&next, op, in0, in1);
        }
        if (next.error) {
          s->fatal = next.error;
          builder_free(&next);
          builder_free(&b);
          return;
        }
        for (inv = 0; inv <= 1; ++inv) {
          Sig out_sig = sg;
          out_sig.inv ^= inv;
          if (((builder_value(&next, out_sig) ^ f) & c) == 0) {
            CsConstructiveResult built;
            builder_finish(&next, out_sig, "cofactor-suffix", &built);
            consider(s, best, built, k, n, f, c);
          }
        }
        if (depth > 1) {
          /* Ownership of next transfers to the callee. */
          Builder moved = next;
          memset(&next, 0, sizeof(next));
          extend_search(s, best, n, f, c, k, stop, moved, depth - 1);
        } else {
          builder_free(&next);
        }
        if (s->fatal) { builder_free(&b); return; }
      }
    }
  }
  builder_free(&b);
}

static void search_run(Search *s, int n, U f, U c, int k, int stop, int recursion,
                       CsConstructiveResult *out) {
  CsConstructiveResult best;
  Cofactor *cofs = NULL;
  int x, a;
  w_init(out);
  w_init(&best);
  if (k < 0 || s->used >= s->limit) return;
  f &= c;
  search_lookup(s, n, f, c, k, &best);
  if (s->fatal) { free(best.gates); w_init(&best); *out = best; return; }
  if (done_witness(&best, stop) || n < 2 || !s->options->constructive) {
    *out = best;
    return;
  }
  cofs = (Cofactor *)calloc((size_t)(n > 0 ? n : 1), sizeof(Cofactor));
  if (!cofs) { s->fatal = BUILDER_OOM; free(best.gates); w_init(&best); *out = best; return; }
  for (x = 0; x < n; ++x) {
    w_init(&cofs[x].w[0]);
    w_init(&cofs[x].w[1]);
    for (a = 0; a < 2; ++a) {
      restrict_one(n, f, c, x, a, &cofs[x].f[a], &cofs[x].c[a]);
      search_lookup(s, n - 1, cofs[x].f[a], cofs[x].c[a], k, &cofs[x].w[a]);
      if (s->fatal) goto run_cleanup;
    }
  }
  for (x = 0; x < n && !done_witness(&best, stop); ++x) {
    Builder b;
    Sig *inputs;
    size_t input_count = 0;
    Sig lo, hi, p, lft, rgt, out_sig;
    CsConstructiveResult built;
    if (!cofs[x].w[0].found || !cofs[x].w[1].found) continue;
    if (!search_tick(s)) break;
    builder_init(&b, n);
    if (b.error) { s->fatal = b.error; builder_free(&b); goto run_cleanup; }
    inputs = other_inputs(n, x, &input_count);
    if (!inputs) { s->fatal = BUILDER_OOM; builder_free(&b); goto run_cleanup; }
    lo = embed_witness(&b, &cofs[x].w[0], inputs, input_count);
    if (b.error) { free(inputs); s->fatal = b.error; builder_free(&b); goto run_cleanup; }
    hi = embed_witness(&b, &cofs[x].w[1], inputs, input_count);
    free(inputs);
    if (b.error) { s->fatal = b.error; builder_free(&b); goto run_cleanup; }
    p.node = x; p.inv = 0;
    lft = builder_gate(&b, 8, sig_neg(p), lo);
    if (b.error) { s->fatal = b.error; builder_free(&b); goto run_cleanup; }
    rgt = builder_gate(&b, 8, p, hi);
    if (b.error) { s->fatal = b.error; builder_free(&b); goto run_cleanup; }
    out_sig = builder_gate(&b, 14, lft, rgt);
    if (b.error) { s->fatal = b.error; builder_free(&b); goto run_cleanup; }
    builder_finish(&b, out_sig, "cofactor-shannon", &built);
    builder_free(&b);
    consider(s, &best, built, k, n, f, c);
  }
  for (x = 0; x < n && !done_witness(&best, stop); ++x) {
    Builder b;
    Sig *inputs;
    size_t input_count = 0;
    Sig lo, hi, delta, p, tmp, positive, negative;
    CsConstructiveResult built;
    if (!cofs[x].w[0].found || !cofs[x].w[1].found) continue;
    if (!search_tick(s)) break;
    builder_init(&b, n);
    if (b.error) { s->fatal = b.error; builder_free(&b); goto run_cleanup; }
    inputs = other_inputs(n, x, &input_count);
    if (!inputs) { s->fatal = BUILDER_OOM; builder_free(&b); goto run_cleanup; }
    lo = embed_witness(&b, &cofs[x].w[0], inputs, input_count);
    if (b.error) { free(inputs); s->fatal = b.error; builder_free(&b); goto run_cleanup; }
    hi = embed_witness(&b, &cofs[x].w[1], inputs, input_count);
    free(inputs);
    if (b.error) { s->fatal = b.error; builder_free(&b); goto run_cleanup; }
    delta = xor_by_aig(&b, lo, hi);
    if (b.error) { s->fatal = b.error; builder_free(&b); goto run_cleanup; }
    p.node = x; p.inv = 0;
    tmp = builder_gate(&b, 8, p, delta);
    if (b.error) { s->fatal = b.error; builder_free(&b); goto run_cleanup; }
    positive = xor_by_aig(&b, lo, tmp);
    if (b.error) { s->fatal = b.error; builder_free(&b); goto run_cleanup; }
    builder_finish(&b, positive, "cofactor-davio-positive", &built);
    consider(s, &best, built, k, n, f, c);
    tmp = builder_gate(&b, 8, sig_neg(p), delta);
    if (b.error) { s->fatal = b.error; builder_free(&b); goto run_cleanup; }
    negative = xor_by_aig(&b, hi, tmp);
    if (b.error) { s->fatal = b.error; builder_free(&b); goto run_cleanup; }
    builder_finish(&b, negative, "cofactor-davio-negative", &built);
    builder_free(&b);
    consider(s, &best, built, k, n, f, c);
  }
  {
    int i2, j2, oi;
    for (i2 = 0; i2 < n && !done_witness(&best, stop); ++i2) {
      for (j2 = i2 + 1; j2 < n && !done_witness(&best, stop); ++j2) {
        for (oi = 0; oi < 4; ++oi) {
          const int op = kOps[oi];
          U rf = 0, rc = 0;
          int consistent = 1;
          int r;
          CsConstructiveResult w;
          if (!search_tick(s) || done_witness(&best, stop)) break;
          for (r = 0; r < (1 << n); ++r) {
            int t, ppos;
            U bit;
            if (!((c >> r) & 1)) continue;
            t = (op >> (((r >> i2) & 1) + 2 * ((r >> j2) & 1))) & 1;
            ppos = 1;
            {
              int q;
              for (q = 0; q < n; ++q) {
                if (q == i2 || q == j2) continue;
                t |= ((r >> q) & 1) << ppos;
                ++ppos;
              }
            }
            bit = (U)1 << t;
            if ((rc & bit) && ((rf & bit) != 0) != (((f >> r) & 1) != 0)) {
              consistent = 0;
              break;
            }
            rc |= bit;
            if ((f >> r) & 1) rf |= bit;
          }
          if (!consistent) continue;
          search_lookup(s, n - 1, rf, rc, k - 1, &w);
          if (s->fatal) goto pair_cleanup;
          if (!w.found && recursion < 1 && n > 4) {
            CsConstructiveResult w2;
            search_run(s, n - 1, rf, rc, k - 1, stop - 1, recursion + 1, &w2);
            if (s->fatal) { free(w.gates); goto pair_cleanup; }
            free(w.gates);
            w = w2;
          }
          if (!w.found) continue;
          {
            Builder b;
            Sig *inputs;
            size_t cap_inputs = (size_t)(n > 0 ? n : 1);
            size_t in_count = 0;
            Sig first, out_sig;
            CsConstructiveResult built;
            int q;
            builder_init(&b, n);
            if (b.error) { s->fatal = b.error; free(w.gates); builder_free(&b); goto pair_cleanup; }
            inputs = (Sig *)malloc(sizeof(Sig) * cap_inputs);
            if (!inputs) { s->fatal = BUILDER_OOM; free(w.gates); builder_free(&b); goto pair_cleanup; }
            {
              Sig s0, s1;
              s0.node = i2; s0.inv = 0;
              s1.node = j2; s1.inv = 0;
              first = builder_gate(&b, op, s0, s1);
            }
            if (b.error) { free(inputs); s->fatal = b.error; free(w.gates); builder_free(&b); goto pair_cleanup; }
            inputs[in_count++] = first;
            for (q = 0; q < n; ++q) if (q != i2 && q != j2) {
              Sig sq;
              sq.node = q; sq.inv = 0;
              inputs[in_count++] = sq;
            }
            out_sig = embed_witness(&b, &w, inputs, in_count);
            free(inputs);
            free(w.gates);
            if (b.error) { s->fatal = b.error; builder_free(&b); goto pair_cleanup; }
            builder_finish(&b, out_sig, "pair-decomposition", &built);
            builder_free(&b);
            consider(s, &best, built, k, n, f, c);
          }
        }
      }
    }
  }
pair_cleanup:
  if (!s->fatal) {
    for (x = 0; x < n && !done_witness(&best, stop); ++x)
      for (a = 0; a < 2; ++a)
        insert_one(s, &best, n, f, c, k, stop, x, a, &cofs[x].w[a]);
  }
  if (!s->fatal) {
    int depth;
    for (depth = 1;
         depth <= s->options->constructive_extra_gates && !done_witness(&best, stop) &&
         s->used < s->limit;
         ++depth) {
      for (x = 0; x < n && !done_witness(&best, stop) && s->used < s->limit; ++x) {
        for (a = 0; a < 2; ++a) {
          const CsConstructiveResult *w = &cofs[x].w[a];
          Builder b;
          Sig *inputs;
          size_t input_count = 0;
          if (!w->found || (int)w->gate_count + depth > k) continue;
          builder_init(&b, n);
          if (b.error) { s->fatal = b.error; builder_free(&b); goto run_cleanup; }
          inputs = other_inputs(n, x, &input_count);
          if (!inputs) { s->fatal = BUILDER_OOM; builder_free(&b); goto run_cleanup; }
          (void)embed_witness(&b, w, inputs, input_count);
          free(inputs);
          if (b.error) { s->fatal = b.error; builder_free(&b); goto run_cleanup; }
          extend_search(s, &best, n, f, c, k, stop, b, depth);
          if (s->fatal) goto run_cleanup;
        }
      }
    }
  }
run_cleanup:
  for (x = 0; x < n; ++x) {
    free(cofs[x].w[0].gates);
    free(cofs[x].w[1].gates);
  }
  free(cofs);
  if (s->fatal) {
    free(best.gates);
    w_init(&best);
  }
  *out = best;
  return;
  (void)0;
}

static void search_run_recursive(Search *s, int n, U f, U c, int k, int stop,
                                 CsConstructiveResult *out) {
  const uint64_t total_limit = s->limit;
  Alternatives *alternatives;
  CsConstructiveResult best;
  w_init(out);
  w_init(&best);
  s->limit -= s->limit / 4;
  alternatives = search_recursive(s, n, f, c, k, stop);
  s->limit = total_limit;
  if (s->fatal || !alternatives) { *out = best; return; }
  if (alternatives->count > 0) {
    if (w_clone(&best, &alternatives->items[0].witness) != 0) {
      s->fatal = BUILDER_OOM;
      *out = best;
      return;
    }
  }
  if (!done_witness(&best, stop)) {
    CsConstructiveResult cand;
    search_lookup(s, n, f & c, c, k, &cand);
    if (s->fatal) { free(best.gates); w_init(&best); *out = best; return; }
    consider(s, &best, cand, k, n, f, c);
  }
  if (!done_witness(&best, stop) && s->used < s->limit) {
    CsConstructiveResult cand;
    search_run(s, n, f, c, k, stop, 0, &cand);
    if (s->fatal) { free(best.gates); w_init(&best); *out = best; return; }
    consider(s, &best, cand, k, n, f, c);
  }
  *out = best;
}

int cs_construct_aig(int n, const uint8_t *t, const uint8_t *c, size_t rows,
                     int max_gates, int stop_at, const CsOptions *options,
                     CsConstructiveResult *out) {
  Search search;
  CsConstructiveResult w;
  size_t i;
  int rc;
  w_init(out);
  if (n < 0 || n > 6 || !options ||
      (!options->constructive && (!options->witness_cache || !options->witness_cache[0])))
    return 0;
  if (!t || !c || rows != (size_t)(1u << n)) return -1;
  for (i = 0; i < rows; ++i) if (t[i] > 1 || c[i] > 1) return -2;
  if (options->constructive_extra_gates < 0 || options->constructive_extra_gates > 3 ||
      !options->constructive_attempts)
    return -3;
  memset(&search, 0, sizeof(search));
  search.options = options;
  load_cache(options->witness_cache, 1, &search.cache);
  search.limit = options->constructive_attempts;
  search.used = 0;
  if (search.cache.oom) search.fatal = BUILDER_OOM;
  {
    const U truth = pack_bits(t, rows), care = pack_bits(c, rows);
    if (options->recursive_constructive)
      search_run_recursive(&search, n, truth, care, max_gates, stop_at, &w);
    else
      search_run(&search, n, truth, care, max_gates, stop_at, 0, &w);
  }
  w.attempts = search.used;
  rc = 0;
  if (search.fatal == BUILDER_UNARY) rc = -4;
  else if (search.fatal == BUILDER_NON_AIG) rc = -5;
  else if (search.fatal == BUILDER_OOM) rc = -6;
  search_free(&search);
  if (rc != 0) {
    free(w.gates);
    w_init(out);
    out->attempts = w.attempts;
    return rc;
  }
  *out = w;
  return 0;
}

int cs_append_witness_cache(const char *path, int n, const uint8_t *t,
                            const uint8_t *c, size_t rows,
                            const CsConstructiveResult *witness, int status_sat) {
  Cache cache;
  CsConstructiveResult w;
  U f;
  CacheEntry *existing;
  FILE *out;
  size_t i;
  if (!path || !*path || n < 0 || n > 6 || !status_sat) return 0;
  if (!t || !c || rows != (size_t)(1u << n)) return -1;
  for (i = 0; i < rows; ++i) if (t[i] > 1 || c[i] > 1) return -1;
  if (pack_bits(c, rows) != mask_of(n)) return 0;
  w = *witness;
  w.found = 1;
  f = pack_bits(t, rows);
  if (!valid_witness(n, f, mask_of(n), &w)) return -2;
  load_cache(path, 0, &cache);
  existing = cache_find(&cache, n, f ^ ((f & 1) ? mask_of(n) : (U)0), mask_of(n));
  if (existing && existing->w.gate_count <= w.gate_count) {
    cache_free(&cache);
    return 0;
  }
  out = cs_fopen(path, "a");
  if (!out) { cache_free(&cache); return -3; }
  {
    int failed = 0;
    fprintf(out, "SW1 %d %llx %zu %d %d", n, (unsigned long long)f, w.gate_count,
            w.output_is_constant ? -1 : w.output_node,
            w.output_is_constant ? w.constant_value : w.output_inverted);
    for (i = 0; i < w.gate_count; ++i) {
      fprintf(out, " %d %d %d", witness->gates[i].truth_table,
              witness->gates[i].fanin0, witness->gates[i].fanin1);
    }
    if (fputc('\n', out) == EOF) failed = 1;
    if (fclose(out) != 0) failed = 1;
    cache_free(&cache);
    return failed ? -3 : 0;
  }
}
