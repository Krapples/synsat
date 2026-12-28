/* test_cs_bounds.c - data conversion checksums (constants derived from
 * the C++ synthesis headers by the mechanical conversion), bound
 * spot values, and exact math-certificate generator output (FNV-1a64 of
 * the generated text compared against the C++ oracle synsat_synth
 * --math-certificate output). */
#include "cs_bounds.h"
#include "cs_data.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

static void check(int cond, const char *what) {
  if (!cond) {
    printf("FAIL: %s\n", what);
    failures += 1;
  }
}

static uint64_t fnv_update(uint64_t h, const void *data, size_t len) {
  const unsigned char *p = (const unsigned char *)data;
  size_t i;
  for (i = 0; i < len; ++i) {
    h ^= p[i];
    h *= UINT64_C(0x100000001b3);
  }
  return h;
}

#define FNV_INIT UINT64_C(0xcbf29ce484222325)

static uint64_t fnv_u64le_array(const uint64_t *vals, size_t count) {
  uint64_t h = FNV_INIT;
  size_t i;
  for (i = 0; i < count; ++i) {
    unsigned char bytes[8];
    uint64_t v = vals[i];
    int b;
    for (b = 0; b < 8; ++b) bytes[b] = (unsigned char)((v >> (8 * b)) & 0xff);
    h = fnv_update(h, bytes, 8);
  }
  return h;
}

static size_t count_value(const unsigned char *vals, size_t count, unsigned want);

static void test_data_checksums(void) {
  uint64_t h;
  size_t i;
  long sum;
  size_t nonzero, gate_sum;

  /* enumerated_bounds4: 32768 entries, sum 211401, five 0s, 22433 7s */
  h = fnv_update(FNV_INIT, cs_enumerated_bounds4, 32768);
  check(sizeof(cs_enumerated_bounds4) == 32768, "bounds4 size");
  check(h == UINT64_C(907510112925770922), "bounds4 FNV-1a64 mismatch vs C++ source");
  sum = 0;
  for (i = 0; i < 32768; ++i) sum += cs_enumerated_bounds4[i];
  check(sum == 211401, "bounds4 sum mismatch");
  check(count_value(cs_enumerated_bounds4, 32768, 0) == 5, "bounds4 zero count");
  check(count_value(cs_enumerated_bounds4, 32768, 7) == 22433, "bounds4 seven count");

  /* witness2/3/4 */
  check(sizeof(cs_witness2) / sizeof(cs_witness2[0]) == 8, "witness2 size");
  check(fnv_u64le_array(cs_witness2, 8) == UINT64_C(657211954149968678),
        "witness2 FNV mismatch");
  check(sizeof(cs_witness3) / sizeof(cs_witness3[0]) == 128, "witness3 size");
  check(fnv_u64le_array(cs_witness3, 128) == UINT64_C(13114719291010309136),
        "witness3 FNV mismatch");
  check(sizeof(cs_witness4) / sizeof(cs_witness4[0]) == 32768, "witness4 size");
  check(fnv_u64le_array(cs_witness4, 32768) == UINT64_C(16063296837682445978),
        "witness4 FNV mismatch");
  nonzero = 0;
  gate_sum = 0;
  for (i = 0; i < 32768; ++i) {
    if (cs_witness4[i]) nonzero += 1;
    gate_sum += (size_t)(cs_witness4[i] & 7);
  }
  check(nonzero == 10330, "witness4 nonzero count mismatch");
  check(gate_sum == 54370, "witness4 gate-count sum mismatch");

  /* min3 */
  check(sizeof(cs_min3) / sizeof(cs_min3[0]) == 128, "min3 size");
  {
    unsigned char bytes[128];
    for (i = 0; i < 128; ++i) bytes[i] = (unsigned char)cs_min3[i];
    check(fnv_update(FNV_INIT, bytes, 128) == UINT64_C(15444779116918470008),
          "min3 FNV mismatch");
  }
  sum = 0;
  for (i = 0; i < 128; ++i) sum += cs_min3[i];
  check(sum == 403, "min3 sum mismatch");

  /* archived_bounds: 150 pairs, lower sum 1027 */
  check(sizeof(cs_archived_bounds) / sizeof(cs_archived_bounds[0]) == 150,
        "archived size");
  {
    uint64_t ah = FNV_INIT;
    long lower_sum = 0;
    for (i = 0; i < 150; ++i) {
      unsigned char bytes[3];
      bytes[0] = (unsigned char)(cs_archived_bounds[i].tt & 0xff);
      bytes[1] = (unsigned char)((cs_archived_bounds[i].tt >> 8) & 0xff);
      bytes[2] = (unsigned char)cs_archived_bounds[i].lower;
      ah = fnv_update(ah, bytes, 3);
      lower_sum += cs_archived_bounds[i].lower;
    }
    check(ah == UINT64_C(9766645353274422132), "archived FNV mismatch");
    check(lower_sum == 1027, "archived lower sum mismatch");
    check(cs_archived_bounds[0].tt == 0x0006 && cs_archived_bounds[0].lower == 5,
          "archived first pair mismatch");
    check(cs_archived_bounds[149].tt == 0x07b5 && cs_archived_bounds[149].lower == 7,
          "archived last pair mismatch");
  }

  /* supplemental: 147 entries, 1250 flattened gates */
  check(sizeof(cs_supplemental_witnesses) / sizeof(cs_supplemental_witnesses[0]) == 147,
        "supplemental size");
  check(sizeof(cs_supplemental_gates) / sizeof(cs_supplemental_gates[0]) == 1250,
        "supplemental gate count");
  {
    uint64_t sh = FNV_INIT;
    size_t offset = 0;
    for (i = 0; i < 147; ++i) {
      const CsSupplementalWitness *e = &cs_supplemental_witnesses[i];
      unsigned char hdr[6];
      size_t g;
      check(e->gate_offset == offset, "supplemental offset continuity");
      hdr[0] = (unsigned char)(e->tt & 0xff);
      hdr[1] = (unsigned char)((e->tt >> 8) & 0xff);
      hdr[2] = (unsigned char)(e->out & 0xff);
      hdr[3] = (unsigned char)(((unsigned)e->out >> 8) & 0xff);
      hdr[4] = e->inv;
      hdr[5] = e->gate_count;
      sh = fnv_update(sh, hdr, 6);
      for (g = 0; g < e->gate_count; ++g) {
        const CsGate *gate = &cs_supplemental_gates[e->gate_offset + g];
        unsigned char gb[3];
        gb[0] = (unsigned char)(int8_t)gate->truth_table;
        gb[1] = (unsigned char)(int8_t)gate->fanin0;
        gb[2] = (unsigned char)(int8_t)gate->fanin1;
        sh = fnv_update(sh, gb, 3);
        check(gate->truth_table == 2 || gate->truth_table == 4 ||
                  gate->truth_table == 8 || gate->truth_table == 14,
              "supplemental op outside {2,4,8,14}");
      }
      offset += e->gate_count;
    }
    check(offset == 1250, "supplemental offsets total mismatch");
    check(sh == UINT64_C(13661354109670145100), "supplemental FNV mismatch");
    /* Golden PARITY4 supplemental entry (tt 27030, cited by the bundle). */
    {
      int found = 0;
      for (i = 0; i < 147; ++i) {
        if (cs_supplemental_witnesses[i].tt == 27030) {
          found = 1;
          check(cs_supplemental_witnesses[i].out == 12 &&
                    cs_supplemental_witnesses[i].gate_count == 9,
                "supplemental PARITY4 entry shape mismatch");
        }
      }
      check(found, "supplemental PARITY4 entry missing");
    }
  }
}

static size_t count_value(const unsigned char *vals, size_t count, unsigned want) {
  size_t i, n = 0;
  for (i = 0; i < count; ++i) if (vals[i] == want) ++n;
  return n;
}

static void tables_from_tt(int n, uint64_t tt, uint8_t *truth, uint8_t *care) {
  const int rows = 1 << n;
  int r;
  for (r = 0; r < rows; ++r) {
    truth[r] = (uint8_t)((tt >> r) & 1u);
    care[r] = 1;
  }
}

static void test_bounds(void) {
  uint8_t truth[64], care[64];

  tables_from_tt(4, 0x6996, truth, care);
  check(cs_circuit_lower_bound(4, truth, care, 16, 0, 0) == 8, "parity4 bound 8");
  check(cs_circuit_lower_bound(4, truth, care, 16, 1, 0) == 8, "parity4 archived bound 8");
  check(cs_circuit_lower_bound(4, truth, care, 16, 0, 1) == 8, "parity4 fanout bound 8");
  check(cs_read_set_lower_bound(4, truth, care, 16) == 3, "parity4 read-set bound");

  tables_from_tt(2, 6, truth, care);
  check(cs_circuit_lower_bound(2, truth, care, 4, 0, 0) == 3, "XOR2 bound 3");
  tables_from_tt(2, 8, truth, care);
  check(cs_circuit_lower_bound(2, truth, care, 4, 0, 0) == 1, "AND2 bound 1");
  tables_from_tt(2, 0xa, truth, care);
  check(cs_circuit_lower_bound(2, truth, care, 4, 0, 0) == 0, "literal bound 0");
  tables_from_tt(3, 0x96, truth, care);
  check(cs_circuit_lower_bound(3, truth, care, 8, 0, 0) == 6, "parity3 bound 6");
  tables_from_tt(4, 0, truth, care);
  check(cs_circuit_lower_bound(4, truth, care, 16, 0, 0) == 0, "constant bound 0");

  /* Restricted bounds (the restricted function itself, per C++ semantics). */
  tables_from_tt(4, 0x6996, truth, care);
  check(cs_restricted_circuit_lower_bound(4, truth, care, 16, NULL, 0, 0, 0, 0) == 8,
        "restricted parity4 (no inputs)");
  check(cs_restricted_circuit_lower_bound(4, truth, care, 16, NULL, 0, 0, 0, 1) == 8,
        "restricted parity4 fanout (no inputs)");
  {
    int input0 = 0;
    check(cs_restricted_circuit_lower_bound(4, truth, care, 16, &input0, 1, 0, 0, 0) == 6,
          "restricted parity4 cofactor bound 6");
  }

  /* n=6 fanout path (regression: memo array bounds at the top arity). */
  {
    uint8_t t6[64], c6[64];
    int r;
    for (r = 0; r < 64; ++r) {
      int parity = 0, x = r;
      while (x) { parity ^= x & 1; x >>= 1; }
      t6[r] = (uint8_t)parity;
      c6[r] = 1;
    }
    check(cs_circuit_lower_bound(6, t6, c6, 64, 0, 1) == 12, "parity6 fanout bound 12");
    check(cs_restricted_circuit_lower_bound(6, t6, c6, 64, NULL, 0, 0, 0, 1) == 12,
          "parity6 restricted fanout bound 12");
  }

  /* Invalid tables. */
  check(cs_circuit_lower_bound(17, truth, care, 16, 0, 0) < 0, "n=17 rejected");
  check(cs_circuit_lower_bound(4, truth, care, 8, 0, 0) < 0, "row mismatch rejected");
  tables_from_tt(2, 6, truth, care);
  truth[1] = 2;
  check(cs_circuit_lower_bound(2, truth, care, 4, 0, 0) < 0, "non-Boolean rejected");
}

static uint64_t fnv_text(const char *text) {
  return fnv_update(FNV_INIT, text, strlen(text));
}

static void test_math_certificate(void) {
  uint8_t truth[16], care[16];
  char *text;
  CsMathTarget target;

  tables_from_tt(4, 0x6996, truth, care);
  check(cs_pack_math_target(4, truth, care, 16, &target) == 0 &&
            target.inputs == 4 && target.truth == 0x6996 && target.care == 0xffff,
        "pack parity4 target");
  text = cs_format_math_certificate(4, truth, care, 16, 0);
  check(text != NULL, "parity4 certificate generated");
  if (text) {
    check(strncmp(text, "SYNSAT-AIG-BOUND-1\n", 19) == 0, "parity4 cert header");
    check(strstr(text, " npn ") != NULL, "parity4 cert reuses NPN representative");
    /* Constants are FNV-1a64 over the LF in-memory text. The C++ CLI
     * writes math certificates via a text-mode ofstream, so its files
     * carry CRLF while the generated string is LF (same situation as
     * the AIGER writer note in the plan). */
    if (fnv_text(text) != UINT64_C(17324658497194229762)) {
      printf("parity4 cert generated:\n%s", text);
      check(0, "parity4 cert text differs from C++ oracle");
    }
    free(text);
  }

  tables_from_tt(4, 0xba3f, truth, care);
  text = cs_format_math_certificate(4, truth, care, 16, 0);
  check(text != NULL, "ba3f certificate generated");
  if (text) {
    check(fnv_text(text) == UINT64_C(2070299356117682356),
          "ba3f cert text differs from C++ oracle");
    check(strstr(text, " small4 ") == NULL, "ba3f cert without enum4 has no small4");
    free(text);
  }
  text = cs_format_math_certificate(4, truth, care, 16, 1);
  check(text != NULL, "ba3f enum4 certificate generated");
  if (text) {
    check(strstr(text, " small4 5\n") != NULL, "ba3f enum4 cert proves 5 via small4");
    check(fnv_text(text) == UINT64_C(3298627782801889438),
          "ba3f enum4 cert text differs from C++ oracle");
    free(text);
  }

  /* Every complete 3-input function: one node, root 0, lower from the
   * small/trivial rule equals the exact circuit bound. */
  {
    unsigned f;
    for (f = 0; f < 256; ++f) {
      uint8_t t3[8], c3[8];
      int r;
      char *cert;
      int exact;
      for (r = 0; r < 8; ++r) {
        t3[r] = (uint8_t)((f >> r) & 1u);
        c3[r] = 1;
      }
      exact = cs_circuit_lower_bound(3, t3, c3, 8, 0, 0);
      cert = cs_format_math_certificate(3, t3, c3, 8, 0);
      if (!cert) {
        check(0, "ternary certificate generated");
        return;
      }
      /* Node line is the second line; parse its 5th field when small. */
      {
        const char *line2 = strchr(cert, '\n');
        const char *line3;
        char rule[32];
        long claimed = -1;
        unsigned long long skipped0 = 0, skipped1 = 0;
        int fields = -1;
        if (!line2) { check(0, "ternary cert shape"); free(cert); return; }
        ++line2;
        line3 = strchr(line2, '\n');
        if (!line3) { check(0, "ternary cert shape"); free(cert); return; }
#if defined(_WIN32)
        fields = sscanf_s(line2, "%*d %llu %llu %31s %ld", &skipped0, &skipped1,
                          rule, (unsigned)sizeof(rule), &claimed);
#else
        fields = sscanf(line2, "%*d %llu %llu %31s %ld", &skipped0, &skipped1, rule,
                        &claimed);
#endif
        if (strcmp(rule, "trivial") == 0) {
          check(exact == 0, "ternary trivial bound is 0");
        } else if (strcmp(rule, "small") == 0 && fields == 4) {
          check((int)claimed == exact, "ternary small bound equals exact bound");
        } else {
          check(0, "ternary node rule is trivial/small");
        }
        check(strcmp(line3 + 1, "root 0\n") == 0, "ternary root is node 0");
      }
      free(cert);
    }
  }

  /* Independent four-input floor agrees with the enumerated table
   * capped at 5 for every complete function (mirrors the C++ test). */
  {
    unsigned id;
    for (id = 0; id < 32768; ++id) {
      int expected = cs_enumerated_bounds4[id];
      int got;
      if (expected > CS_CERTIFIED_FOUR_INPUT_CAP) expected = CS_CERTIFIED_FOUR_INPUT_CAP;
      got = cs_independent_four_input_lower_bound(4, (uint64_t)(id << 1), 0xffffu);
      if (got != expected) {
        printf("FAIL: independent four-input floor id=%u got=%d want=%d\n", id, got, expected);
        failures += 1;
        return;
      }
    }
  }
  check(cs_independent_four_input_lower_bound(3, 0, 0) < 0, "independent floor n!=4 rejected");
}

int main(void) {
  test_data_checksums();
  test_bounds();
  test_math_certificate();
  if (failures) {
    printf("test_cs_bounds: %d failure(s)\n", failures);
    return 1;
  }
  printf("test_cs_bounds: all checks passed\n");
  return 0;
}
