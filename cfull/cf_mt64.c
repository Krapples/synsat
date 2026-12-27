/* cf_mt64.c - MT19937-64 transliteration (Matsumoto & Nishimura
 * parameters for the 64-bit variant: n=312, m=156, r=31). */
#include "cf_mt64.h"

enum {
  CF_MT_N = 312,
  CF_MT_M = 156
};
static const uint64_t CF_MT_MATRIX_A = 0xB5026F5AA96619E9ULL;
static const uint64_t CF_MT_UPPER_MASK = 0xFFFFFFFF80000000ULL;
static const uint64_t CF_MT_LOWER_MASK = 0x000000007FFFFFFFULL;
static const uint64_t CF_MT_SEED_FACTOR = 6364136223846793005ULL;

void cf_mt64_seed(CfMt64* rng, uint64_t seed) {
  int i;
  rng->mt[0] = seed;
  for (i = 1; i < CF_MT_N; i++) {
    uint64_t prev = rng->mt[i - 1];
    rng->mt[i] = CF_MT_SEED_FACTOR * (prev ^ (prev >> 62)) + (uint64_t)i;
  }
  rng->index = CF_MT_N;
}

static void cf_mt64_twist(CfMt64* rng) {
  int i;
  for (i = 0; i < CF_MT_N; i++) {
    uint64_t x = (rng->mt[i] & CF_MT_UPPER_MASK) |
                 (rng->mt[(i + 1) % CF_MT_N] & CF_MT_LOWER_MASK);
    uint64_t xa = x >> 1;
    if ((x & 1ULL) != 0) xa ^= CF_MT_MATRIX_A;
    rng->mt[i] = rng->mt[(i + CF_MT_M) % CF_MT_N] ^ xa;
  }
  rng->index = 0;
}

uint64_t cf_mt64_next(CfMt64* rng) {
  uint64_t y;
  if (rng->index >= CF_MT_N) cf_mt64_twist(rng);
  y = rng->mt[rng->index++];
  y ^= (y >> 29) & 0x5555555555555555ULL;
  y ^= (y << 17) & 0x71D67FFFEDA60000ULL;
  y ^= (y << 37) & 0xFFF7EEE000000000ULL;
  y ^= (y >> 43);
  return y;
}
