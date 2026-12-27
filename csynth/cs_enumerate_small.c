/* cs_enumerate_small.c - C port of tools/enumerate_small.cpp.
 * Independent exhaustive search of sets of available normalized signals
 * for n=3. Prints the 128 exact minima (the cs_min3 table) to stdout,
 * comma-separated. Self-contained: no library code. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  uint64_t lo, hi;
  int used;
} SetEntry;

typedef struct {
  SetEntry *entries;
  size_t cap, count;
} KeySet;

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
    if (!old[i].used) continue;
    {
      size_t mask = s->cap - 1;
      size_t idx = (size_t)(old[i].lo ^ (old[i].hi * UINT64_C(0x9e3779b97f4a7c15))) & mask;
      while (s->entries[idx].used) idx = (idx + 1) & mask;
      s->entries[idx] = old[i];
      s->count += 1;
    }
  }
  free(old);
}

/* Returns 1 when newly inserted, 0 when already present. */
static int set_insert(KeySet *s, uint64_t lo, uint64_t hi) {
  size_t mask, idx;
  if ((s->count + 1) * 10 > s->cap * 7) set_grow(s);
  mask = s->cap - 1;
  idx = (size_t)(lo ^ (hi * UINT64_C(0x9e3779b97f4a7c15))) & mask;
  for (;;) {
    SetEntry *e = &s->entries[idx];
    if (!e->used) {
      e->lo = lo;
      e->hi = hi;
      e->used = 1;
      s->count += 1;
      return 1;
    }
    if (e->lo == lo && e->hi == hi) return 0;
    idx = (idx + 1) & mask;
  }
}

typedef struct {
  uint64_t lo, hi;
} Key;

static int minima[128];
static KeySet seen[6];
static int signals[9] = {0xAA, 0xCC, 0xF0};

static void visit(int depth, Key key) {
  int count, i, j;
  int used[128];
  if (depth < 5 && !set_insert(&seen[depth], key.lo, key.hi)) return;
  count = 3 + depth;
  memset(used, 0, sizeof(used));
  for (i = 0; i < count; ++i) used[signals[i] >> 1] = 1;
  for (i = 0; i < count; ++i) {
    for (j = i + 1; j < count; ++j) {
      const int a = signals[i], b = signals[j];
      const int fs[4] = {a & b, a & (~b & 255), (~a & 255) & b, a | b};
      int oi;
      for (oi = 0; oi < 4; ++oi) {
        const int f = fs[oi];
        const int v = f >> 1;
        if (used[v] || v == 0) continue;
        used[v] = 1;
        if (depth + 1 < minima[v]) minima[v] = depth + 1;
        if (depth < 5) {
          Key next = key;
          signals[count] = f;
          if (v < 64) next.lo |= (uint64_t)1 << v;
          else next.hi |= (uint64_t)1 << (v - 64);
          visit(depth + 1, next);
        }
      }
    }
  }
}

int main(void) {
  Key key;
  int i;
  memset(&key, 0, sizeof(key));
  for (i = 0; i < 6; ++i) set_init(&seen[i]);
  for (i = 0; i < 128; ++i) minima[i] = 99;
  minima[0] = 0;
  for (i = 0; i < 3; ++i) {
    const int v = signals[i] >> 1;
    minima[v] = 0;
    if (v < 64) key.lo |= (uint64_t)1 << v;
    else key.hi |= (uint64_t)1 << (v - 64);
  }
  visit(0, key);
  for (i = 0; i < 128; ++i) {
    if (minima[i] == 99) return 2;
    printf("%d%c", minima[i], i == 127 ? '\n' : ',');
  }
  return 0;
}
