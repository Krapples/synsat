/* cf_mt64.h - own MT19937-64 (standard seed expansion / twist / temper).
 * Reproduces std::mt19937_64 draw sequence exactly: the C++ standard
 * specifies seeding and generation, and the baseline solver draws via
 * rng_()>>11 (synsat.cpp:1199-1200), so no implementation-defined
 * distribution mapping is involved. */
#ifndef CFULL_CF_MT64_H
#define CFULL_CF_MT64_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
  uint64_t mt[312];
  size_t index;
} CfMt64;

void cf_mt64_seed(CfMt64* rng, uint64_t seed);
uint64_t cf_mt64_next(CfMt64* rng);

#endif /* CFULL_CF_MT64_H */
