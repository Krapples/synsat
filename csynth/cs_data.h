/* cs_data.h - converted generated-data tables (see cs_data.c provenance).
 * Internal to synth_c_lib; not an installed header. */
#ifndef CS_DATA_H
#define CS_DATA_H

#include "cs_synth.h"

#include <stdint.h>

/* Exact minima for normalized 4-input functions reachable in <=6 gates,
 * else 7 (a lower bound >=7). Index = normalized TT >> 1. */
extern const unsigned char cs_enumerated_bounds4[32768];

/* One shortest witness per normalized function packed as: low 3 bits =
 * gate count, then one byte per gate (rank*4+op). 0 = unreachable within
 * the enumerated depth. Index = normalized TT >> 1. */
extern const uint64_t cs_witness2[8];
extern const uint64_t cs_witness3[128];
extern const uint64_t cs_witness4[32768];

/* Exact minima for normalized <=3-input functions. Index = normalized
 * TT >> 1. Regenerate with the C enumerate_small port. */
extern const int8_t cs_min3[128];

typedef struct {
  uint16_t tt;
  int16_t lower;
} CsArchivedBound;

/* 150 pairs from historical Percy UNSAT prefixes; NOT proof checked.
 * Source JSONL SHA256 (absent from repo):
 * d3e18e14c3ba4914beef8a982f88641948bf74d1da69384a53f4c1a784e51924 */
extern const CsArchivedBound cs_archived_bounds[150];

/* Flattened supplemental witnesses: gate_offset/gate_count index into
 * cs_supplemental_gates. No generator/provenance exists in the C++
 * source (D4 gap); converted as-is. */
typedef struct {
  uint16_t tt;
  int16_t out;
  uint8_t inv;
  uint16_t gate_offset;
  uint8_t gate_count;
} CsSupplementalWitness;

extern const CsSupplementalWitness cs_supplemental_witnesses[147];
extern const CsGate cs_supplemental_gates[1250];

#endif
