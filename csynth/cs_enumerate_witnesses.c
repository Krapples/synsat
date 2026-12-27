/* cs_enumerate_witnesses.c - C port of tools/enumerate_witnesses.cpp.
 * Exhaustive normalized signal-set enumeration retaining one shortest
 * witness per reachable function (deterministic tie-break: signal, then
 * op, then fanins). Prints a C++-syntax header for witness2/3/4 to
 * stdout, byte-identical in array payload to the C++ tool's output.
 * Self-contained. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  int op, a, b;
} Gate;

typedef struct {
  uint16_t v[5];
  int used;
} SetEntry;

typedef struct {
  SetEntry *entries;
  size_t cap, count;
} KeySet;

static uint64_t key_hash(const uint16_t v[5]) {
  uint64_t h = 0;
  int i;
  for (i = 0; i < 5; ++i) h = (h * UINT64_C(0x9e3779b97f4a7c15)) ^ v[i];
  h ^= h >> 30;
  h *= UINT64_C(0xbf58476d1ce4e5b9);
  h ^= h >> 27;
  h *= UINT64_C(0x94d049bb133111eb);
  return h ^ (h >> 31);
}

static void set_init(KeySet *s) {
  s->cap = 1024;
  s->count = 0;
  s->entries = (SetEntry *)calloc(s->cap, sizeof(SetEntry));
  if (!s->entries) exit(1);
}

static void set_grow(KeySet *s) {
  SetEntry *old = s->entries;
  size_t old_cap = s->cap, i;
  s->cap = old_cap * 2;
  s->entries = (SetEntry *)calloc(s->cap, sizeof(SetEntry));
  if (!s->entries) exit(1);
  s->count = 0;
  for (i = 0; i < old_cap; ++i) {
    size_t mask, idx;
    if (!old[i].used) continue;
    mask = s->cap - 1;
    idx = (size_t)key_hash(old[i].v) & mask;
    while (s->entries[idx].used) idx = (idx + 1) & mask;
    s->entries[idx] = old[i];
    s->count += 1;
  }
  free(old);
}

static int set_insert(KeySet *s, const uint16_t v[5]) {
  size_t mask, idx;
  if ((s->count + 1) * 10 > s->cap * 7) set_grow(s);
  mask = s->cap - 1;
  idx = (size_t)key_hash(v) & mask;
  for (;;) {
    SetEntry *e = &s->entries[idx];
    if (!e->used) {
      memcpy(e->v, v, sizeof(uint16_t) * 5);
      e->used = 1;
      s->count += 1;
      return 1;
    }
    if (memcmp(e->v, v, sizeof(uint16_t) * 5) == 0) return 0;
    idx = (idx + 1) & mask;
  }
}

static void sort_u16(uint16_t *a, size_t n) {
  size_t i, j;
  for (i = 0; i < n; ++i)
    for (j = i + 1; j < n; ++j)
      if (a[j] < a[i]) { uint16_t t = a[i]; a[i] = a[j]; a[j] = t; }
}

typedef struct {
  int signal;
  Gate gate;
} NextItem;

static int next_item_cmp(const void *pa, const void *pb) {
  const NextItem *a = (const NextItem *)pa;
  const NextItem *b = (const NextItem *)pb;
  if (a->signal != b->signal) return a->signal < b->signal ? -1 : 1;
  if (a->gate.op != b->gate.op) return a->gate.op < b->gate.op ? -1 : 1;
  if (a->gate.a != b->gate.a) return a->gate.a < b->gate.a ? -1 : 1;
  if (a->gate.b != b->gate.b) return a->gate.b < b->gate.b ? -1 : 1;
  return 0;
}

typedef struct {
  int n, mask;
  int sig[10];
  Gate gates[6];
  KeySet seen[6];
  int *sizes;
  uint64_t *codes;
  size_t code_count;
} Enumerator;

static void enumerator_visit(Enumerator *e, int depth) {
  uint16_t key[5] = {0, 0, 0, 0, 0};
  int i, j, count, m = 0;
  NextItem next[144];
  for (i = 0; i < depth; ++i) key[i] = (uint16_t)e->sig[e->n + i];
  sort_u16(key, 5);
  if (!set_insert(&e->seen[depth], key)) return;
  count = e->n + depth;
  for (i = 0; i < count; ++i) {
    for (j = i + 1; j < count; ++j) {
      const int a = e->sig[i], b = e->sig[j];
      const int fs[4] = {a & ~b, ~a & b, a & b, a | b};
      int oi;
      for (oi = 0; oi < 4; ++oi) {
        const int f = fs[oi];
        Gate g;
        int present = 0;
        int q;
        if (!f) continue;
        for (q = 0; q < count; ++q) if (e->sig[q] == f) present = 1;
        if (present) continue;
        g.op = oi;
        g.a = i;
        g.b = j;
        /* f is within mask because both operands are, and ~x & a keeps
         * only a's bits; a|b stays within mask. */
        if (e->sizes[f >> 1] > depth + 1) {
          uint64_t code = (uint64_t)(depth + 1);
          int k;
          e->gates[depth] = g;
          for (k = 0; k <= depth; ++k) {
            const Gate h = e->gates[k];
            const unsigned byte =
                (unsigned)((h.b * (h.b - 1) / 2 + h.a) * 4 + h.op);
            code |= (uint64_t)byte << (3 + 8 * k);
          }
          e->sizes[f >> 1] = depth + 1;
          e->codes[f >> 1] = code;
        }
        if (depth < 5) {
          next[m].signal = f;
          next[m].gate = g;
          ++m;
        }
      }
    }
  }
  if (depth == 5) return;
  qsort(next, (size_t)m, sizeof(NextItem), next_item_cmp);
  for (i = 0; i < m; ++i) {
    if (i && next[i].signal == next[i - 1].signal) continue;
    e->sig[count] = next[i].signal;
    e->gates[depth] = next[i].gate;
    enumerator_visit(e, depth + 1);
  }
}

static void enumerator_print(Enumerator *e) {
  int i, reachable = 0;
  size_t idx;
  enumerator_visit(e, 0);
  for (idx = 0; idx < e->code_count; ++idx)
    if (e->sizes[idx] <= 6) ++reachable;
  fprintf(stderr, "%d inputs: %d normalized functions\n", e->n, reachable);
  printf("inline constexpr std::array<std::uint64_t,%zu> witness%d{{\n",
         e->code_count, e->n);
  for (idx = 0; idx < e->code_count; ++idx) {
    printf("%lluULL,", (unsigned long long)e->codes[idx]);
    if (idx % 12 == 11) printf("\n");
  }
  printf("\n}};\n");
  (void)i;
}

int main(void) {
  int n;
  printf("#pragma once\n");
  printf("#include <array>\n");
  printf("#include <cstdint>\n");
  printf("// Generated by tools/enumerate_witnesses.cpp (deterministic tie-break:\n");
  printf("// signal, then op, then fanins). Regenerate with that tool; do not edit\n");
  printf("// by hand. One shortest witness per normalized function, or 0 if none\n");
  printf("// within the enumerated depth.\n");
  printf("namespace synsat { namespace detail {\n");
  for (n = 2; n <= 4; ++n) {
    Enumerator e;
    int i, d;
    memset(&e, 0, sizeof(e));
    e.n = n;
    e.mask = (1 << (1 << n)) - 1;
    e.code_count = (size_t)(e.mask + 1) / 2;
    e.sizes = (int *)malloc(sizeof(int) * e.code_count);
    e.codes = (uint64_t *)calloc(e.code_count, sizeof(uint64_t));
    if (!e.sizes || !e.codes) return 1;
    for (d = 0; d < 6; ++d) set_init(&e.seen[d]);
    for (i = 0; (size_t)i < e.code_count; ++i) e.sizes[i] = 7;
    e.sizes[0] = 0;
    for (i = 0; i < n; ++i) {
      int r;
      for (r = 0; r < (1 << n); ++r)
        if (r & (1 << i)) e.sig[i] |= 1 << r;
      e.sizes[e.sig[i] >> 1] = 0;
    }
    enumerator_print(&e);
    for (d = 0; d < 6; ++d) free(e.seen[d].entries);
    free(e.sizes);
    free(e.codes);
  }
  printf("}}\n");
  return 0;
}
