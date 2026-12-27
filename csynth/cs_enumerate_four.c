/* cs_enumerate_four.c - C port of tools/enumerate_four.cpp.
 * Exhausts all normalized four-input signal sets reachable in <=6 gates
 * and prints the lower-bound table (the cs_enumerated_bounds4 table) to
 * stdout; per-value counts go to stderr. Self-contained. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static int key_equal(const uint16_t a[5], const uint16_t b[5]) {
  return memcmp(a, b, sizeof(uint16_t) * 5) == 0;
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
    if (key_equal(e->v, v)) return 0;
    idx = (idx + 1) & mask;
  }
}

static void sort_u16(uint16_t *a, size_t n) {
  size_t i, j;
  for (i = 0; i < n; ++i)
    for (j = i + 1; j < n; ++j)
      if (a[j] < a[i]) { uint16_t t = a[i]; a[i] = a[j]; a[j] = t; }
}

static void sort_int(int *a, size_t n) {
  size_t i, j;
  for (i = 0; i < n; ++i)
    for (j = i + 1; j < n; ++j)
      if (a[j] < a[i]) { int t = a[i]; a[i] = a[j]; a[j] = t; }
}

static KeySet seen[6];
static uint8_t lower_table[32768];
static int sig[10] = {0xAAAA, 0xCCCC, 0xF0F0, 0xFF00};

static void visit(int depth) {
  uint16_t key[5] = {0, 0, 0, 0, 0};
  int i, j, count, size = 0;
  int candidates[144];
  int uniq[144];
  int uniq_count = 0;
  for (i = 0; i < depth; ++i) key[i] = (uint16_t)sig[4 + i];
  sort_u16(key, 5);
  if (!set_insert(&seen[depth], key)) return;
  count = 4 + depth;
  for (i = 0; i < count; ++i) {
    for (j = i + 1; j < count; ++j) {
      const int a = sig[i], b = sig[j];
      const int fs[4] = {a & b, a & (~b & 65535), (~a & 65535) & b, a | b};
      int oi;
      for (oi = 0; oi < 4; ++oi) {
        const int f = fs[oi];
        if ((uint8_t)(depth + 1) < lower_table[f >> 1])
          lower_table[f >> 1] = (uint8_t)(depth + 1);
        if (depth < 5 && f) {
          int present = 0;
          int q;
          for (q = 0; q < count; ++q) if (sig[q] == f) present = 1;
          if (!present) candidates[size++] = f;
        }
      }
    }
  }
  if (depth == 5) return;
  sort_int(candidates, (size_t)size);
  for (i = 0; i < size; ++i) {
    if (i && candidates[i] == candidates[i - 1]) continue;
    uniq[uniq_count++] = candidates[i];
  }
  for (i = 0; i < uniq_count; ++i) {
    sig[count] = uniq[i];
    visit(depth + 1);
  }
}

int main(void) {
  int i;
  unsigned counts[8] = {0};
  for (i = 0; i < 6; ++i) set_init(&seen[i]);
  memset(lower_table, 7, sizeof(lower_table));
  lower_table[0] = 0;
  for (i = 0; i < 4; ++i) lower_table[sig[i] >> 1] = 0;
  visit(0);
  for (i = 0; i < 32768; ++i) counts[lower_table[i]] += 1;
  for (i = 0; i < 8; ++i) fprintf(stderr, "%u ", counts[i]);
  fprintf(stderr, "\n");
  for (i = 0; i < 32768; ++i) printf("%d%c", (int)lower_table[i], i + 1 == 32768 ? '\n' : ',');
  return 0;
}
