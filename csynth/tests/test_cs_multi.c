/* test_cs_multi.c - Phase 8 multi-output library tests: port of
 * tests/test_multi_synthesis.cpp (exhaustive <=3-gate attainable-set
 * oracle for n=2, both bases, component/quadratic bound pins,
 * disjoint-support budgets, tampered-witness rejection, counted-NOT
 * verifier rule, zero-input constants, partial-care support bound).
 * Bounds are additionally pinned through cs_multi_output_lower_bound. */
#include "cs_multi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

#define CHECK(cond, msg)                                        \
  do {                                                          \
    if (!(cond)) {                                              \
      printf("FAIL: %s (%s:%d)\n", (msg), __FILE__, __LINE__); \
      ++failures;                                               \
    }                                                           \
  } while (0)

static int synth2(int inputs, const CsMultiTarget *targets, size_t count,
                  int basis, int max_gates, uint64_t conflict_limit,
                  int component, int quadratic, CsMultiResult *out) {
  char err[512];
  int rc;
  err[0] = '\0';
  rc = cs_synthesize_multi(inputs, targets, count, basis, max_gates,
                           conflict_limit, component, quadratic, out, err,
                           sizeof(err));
  if (rc != 0) {
    printf("FAIL: synthesize_multi rc=%d err=%s (%s:%d)\n", rc, err,
           __FILE__, __LINE__);
    ++failures;
  }
  return rc;
}

static CsMultiTarget quadratic_target(int inputs, uint32_t edge_form) {
  const int rows = 1 << inputs;
  const uint64_t full =
      inputs == 6 ? UINT64_MAX : ((uint64_t)1 << rows) - 1;
  uint64_t truth = 0;
  int edges_left[15], edges_right[15], edge_count = 0;
  int left, right, row, i;
  CsMultiTarget target;
  for (left = 0; left < inputs; ++left)
    for (right = left + 1; right < inputs; ++right) {
      edges_left[edge_count] = left;
      edges_right[edge_count] = right;
      ++edge_count;
    }
  for (row = 0; row < rows; ++row) {
    int value = 0;
    for (i = 0; i < edge_count; ++i)
      if ((edge_form >> i) & 1u)
        value ^= ((row >> edges_left[i]) & 1) &&
                 ((row >> edges_right[i]) & 1);
    if (value) truth |= (uint64_t)1 << row;
  }
  target.truth = truth;
  target.care = full;
  return target;
}

static int pair_mask(int truth, int counted) {
  return counted ? (1 << truth) : ((1 << truth) | (1 << (15 ^ truth)));
}

typedef struct {
  int *data;
  size_t len, cap;
} IntSet;

static void intset_insert(IntSet *set, int value) {
  size_t i;
  for (i = 0; i < set->len; ++i)
    if (set->data[i] == value) return;
  if (set->len == set->cap) {
    size_t cap = set->cap ? set->cap * 2 : 64;
    int *next = (int *)realloc(set->data, cap * sizeof(int));
    if (!next) {
      printf("FAIL: out of memory in test set\n");
      ++failures;
      return;
    }
    set->data = next;
    set->cap = cap;
  }
  set->data[set->len++] = value;
}

/* Enumerate attainable sets of actual two-input truth tables,
 * independently of the SAT encoding, then compare minima. */
static void compare_exhaustive(int basis) {
  enum { LIMIT = 3, MAX_SPECS = 81 };
  const int counted = basis == CS_MULTI_COUNTED_NOT;
  CsMultiTarget specs[MAX_SPECS];
  int matches[MAX_SPECS];
  size_t spec_count = 0;
  int *minima = NULL;
  IntSet states, next;
  unsigned care, truth;
  int level, a, b;
  size_t si, ai, bi;

  memset(&states, 0, sizeof(states));
  memset(&next, 0, sizeof(next));
  for (care = 0; care < 16; ++care) {
    for (truth = 0; truth < 16; ++truth) {
      int mask = 0, table;
      if (truth & ~care) continue;
      specs[spec_count].truth = truth;
      specs[spec_count].care = care;
      for (table = 0; table < 16; ++table)
        if (((truth ^ (unsigned)table) & care) == 0) mask |= 1 << table;
      matches[spec_count] = mask;
      ++spec_count;
    }
  }
  minima = (int *)malloc(sizeof(int) * spec_count * spec_count);
  CHECK(minima != NULL, "minima allocation");
  if (!minima) return;
  for (ai = 0; ai < spec_count * spec_count; ++ai)
    minima[ai] = LIMIT + 1;
  intset_insert(&states,
                pair_mask(0, counted) | (1 << 15) | pair_mask(10, counted) |
                    pair_mask(12, counted));
  for (level = 0; level <= LIMIT; ++level) {
    memset(&next, 0, sizeof(next));
    for (si = 0; si < states.len; ++si) {
      int state = states.data[si];
      for (ai = 0; ai < spec_count; ++ai) {
        if (!(state & matches[ai])) continue;
        for (bi = ai; bi < spec_count; ++bi)
          if ((state & matches[bi]) &&
              minima[ai * spec_count + bi] > level)
            minima[ai * spec_count + bi] = level;
      }
      for (a = 0; a < 16; ++a) {
        if (!(state & (1 << a))) continue;
        for (b = a; b < 16; ++b) {
          if (!(state & (1 << b))) continue;
          intset_insert(&next, state | pair_mask(a & b, counted));
        }
        if (counted) intset_insert(&next, state | (1 << (15 ^ a)));
      }
    }
    free(states.data);
    states = next;
  }
  free(states.data);

  for (ai = 0; ai < spec_count; ++ai) {
    for (bi = ai; bi < spec_count; ++bi) {
      CsMultiTarget targets[2];
      CsMultiResult result, component;
      const int expected = minima[ai * spec_count + bi];
      targets[0] = specs[ai];
      targets[1] = specs[bi];
      memset(&result, 0, sizeof(result));
      memset(&component, 0, sizeof(component));
      synth2(2, targets, 2, basis, LIMIT, 0, 0, 0, &result);
      synth2(2, targets, 2, basis, LIMIT, 0, 1, 0, &component);
      if (expected > LIMIT) {
        CHECK(result.status == CS_MULTI_UNSAT,
              "decision differs from enumeration");
        CHECK(component.status == CS_MULTI_UNSAT,
              "component bound changed exhaustive UNSAT result");
      } else {
        CHECK(result.status == CS_MULTI_SAT &&
                  (int)result.witness.gate_count == expected,
              "minimum differs from enumeration");
        CHECK(cs_verify_multi(2, targets, 2, basis, &result.witness),
              "minimum witness fails simulation");
        CHECK(component.status == CS_MULTI_SAT &&
                  (int)component.witness.gate_count == expected,
              "component bound changed exhaustive minimum");
      }
      cs_multi_result_clear(&result);
      cs_multi_result_clear(&component);
      if (specs[ai].care == 15 && specs[bi].care == 15) {
        CsMultiResult profile;
        memset(&profile, 0, sizeof(profile));
        synth2(2, targets, 2, basis, LIMIT, 0, 0, 1, &profile);
        if (expected <= LIMIT) {
          CHECK(profile.status == CS_MULTI_SAT &&
                    (int)profile.witness.gate_count == expected &&
                    profile.initial_lower_bound <= expected,
                "quadratic profile changed an exhaustive minimum");
        } else {
          CHECK(profile.status == CS_MULTI_UNSAT,
                "quadratic profile changed exhaustive UNSAT");
        }
        cs_multi_result_clear(&profile);
      }
    }
  }
  free(minima);
}

static CsMultiTarget conjunction_target(int inputs, unsigned variables) {
  const int rows = 1 << inputs;
  uint64_t truth = 0;
  int row;
  CsMultiTarget target;
  for (row = 0; row < rows; ++row)
    if (((unsigned)row & variables) == variables)
      truth |= (uint64_t)1 << row;
  target.truth = truth;
  target.care =
      inputs == 6 ? UINT64_MAX : (((uint64_t)1 << rows) - 1);
  return target;
}

static int lower_bound_of(int inputs, const CsMultiTarget *targets,
                          size_t count, int basis, int component,
                          int quadratic) {
  int out = -1;
  char err[256];
  int rc;
  err[0] = '\0';
  rc = cs_multi_output_lower_bound(inputs, targets, count, basis, component,
                                   quadratic, &out, err, sizeof(err));
  CHECK(rc == 0, "lower bound computation failed");
  return out;
}

int main(void) {
  compare_exhaustive(CS_MULTI_FREE_COMPLEMENT);
  compare_exhaustive(CS_MULTI_COUNTED_NOT);

  {
    int bases[2] = {CS_MULTI_FREE_COMPLEMENT, CS_MULTI_COUNTED_NOT};
    int bi;
    for (bi = 0; bi < 2; ++bi) {
      const int basis = bases[bi];
      CsMultiTarget disjoint[2];
      CsMultiResult baseline, component;
      disjoint[0] = conjunction_target(6, 0x07);
      disjoint[1] = conjunction_target(6, 0x38);
      CHECK(lower_bound_of(6, disjoint, 2, basis, 0, 0) == 2,
            "disjoint baseline bound");
      CHECK(lower_bound_of(6, disjoint, 2, basis, 1, 0) == 4,
            "disjoint component bound");
      memset(&baseline, 0, sizeof(baseline));
      memset(&component, 0, sizeof(component));
      synth2(6, disjoint, 2, basis, 4, 0, 0, 0, &baseline);
      synth2(6, disjoint, 2, basis, 4, 0, 1, 0, &component);
      CHECK(baseline.status == CS_MULTI_SAT &&
                baseline.initial_lower_bound == 2 &&
                baseline.lower_bound == 4 && baseline.sat_calls == 2 &&
                baseline.conflicts > 0 && baseline.witness.gate_count == 4,
            "baseline disjoint-support construction changed");
      CHECK(component.status == CS_MULTI_SAT &&
                component.initial_lower_bound == 4 &&
                component.lower_bound == 4 && component.sat_calls == 0 &&
                component.witness.gate_count == 4,
            "component bound did not exclude the two smaller budgets");
      cs_multi_result_clear(&baseline);
      cs_multi_result_clear(&component);
    }
  }

  {
    CsMultiTarget sharing[5] = {{0x88, 0xff}, {0x80, 0xff}, {0xaa, 0xff},
                                {0x08, 0x0f}, {0, 0}};
    CsMultiResult result;
    memset(&result, 0, sizeof(result));
    synth2(3, sharing, 5, CS_MULTI_FREE_COMPLEMENT, 2, 0, 0, 0, &result);
    CHECK(result.status == CS_MULTI_SAT && result.witness.gate_count == 2,
          "shared gate / internal output / partial care was lost");
    CHECK(cs_verify_multi(3, sharing, 5, CS_MULTI_FREE_COMPLEMENT,
                          &result.witness),
          "sharing witness fails simulation");
    if (result.witness.output_count > 0) {
      /* Tamper control: a deep copy with a wrong first output. */
      CsMultiWitness wrong;
      memset(&wrong, 0, sizeof(wrong));
      wrong.gates = (CsMultiGate *)malloc(
          sizeof(CsMultiGate) * (result.witness.gate_count
                                     ? result.witness.gate_count
                                     : 1));
      wrong.outputs = (int *)malloc(
          sizeof(int) * (result.witness.output_count
                             ? result.witness.output_count
                             : 1));
      CHECK(wrong.gates && wrong.outputs, "tamper copy allocation");
      if (wrong.gates && wrong.outputs) {
        memcpy(wrong.gates, result.witness.gates,
               sizeof(CsMultiGate) * result.witness.gate_count);
        memcpy(wrong.outputs, result.witness.outputs,
               sizeof(int) * result.witness.output_count);
        wrong.gate_count = result.witness.gate_count;
        wrong.output_count = result.witness.output_count;
        wrong.outputs[0] = 1;
        CHECK(!cs_verify_multi(3, sharing, 5,
                               CS_MULTI_FREE_COMPLEMENT, &wrong),
              "verifier accepted the wrong output");
        /* Tamper a fanin wire too when a gate exists (wire 0 is
         * never a valid fanin, so rejection is guaranteed). */
        if (wrong.gate_count > 0) {
          wrong.outputs[0] = result.witness.outputs[0];
          wrong.gates[0].left = 0;
          CHECK(!cs_verify_multi(3, sharing, 5,
                                 CS_MULTI_FREE_COMPLEMENT, &wrong),
                "verifier accepted an invalid fanin wire");
        }
      }
      cs_multi_witness_clear(&wrong);
    }
    cs_multi_result_clear(&result);
  }

  {
    CsMultiTarget target[1] = {{1, 3}};
    int outputs[1] = {-2};
    CsMultiWitness witness;
    memset(&witness, 0, sizeof(witness));
    witness.outputs = outputs;
    witness.output_count = 1;
    CHECK(!cs_verify_multi(1, target, 1, CS_MULTI_COUNTED_NOT, &witness),
          "counted-NOT verifier accepted a complemented input");
  }

  {
    CsMultiTarget constants[2] = {{0, 1}, {1, 1}};
    CsMultiResult result;
    memset(&result, 0, sizeof(result));
    synth2(0, constants, 2, CS_MULTI_COUNTED_NOT, 0, 0, 0, 0, &result);
    CHECK(result.status == CS_MULTI_SAT && result.witness.gate_count == 0,
          "zero-input constant outputs need no gates");
    CHECK(cs_verify_multi(0, constants, 2, CS_MULTI_COUNTED_NOT,
                          &result.witness),
          "constant witness fails simulation");
    cs_multi_result_clear(&result);
  }

  {
    CsMultiTarget essential[1] = {{0x80, 0xe8}};
    CsMultiResult result;
    memset(&result, 0, sizeof(result));
    CHECK(lower_bound_of(3, essential, 1, CS_MULTI_FREE_COMPLEMENT, 0, 0) ==
              2,
          "essential-input support bound");
    synth2(3, essential, 1, CS_MULTI_FREE_COMPLEMENT, 1, 0, 0, 0, &result);
    CHECK(result.status == CS_MULTI_UNSAT && result.sat_calls == 0 &&
              result.lower_bound == 2,
          "partial target requires all three inputs");
    cs_multi_result_clear(&result);
  }

  {
    CsMultiTarget profile_targets[3];
    int bases[2] = {CS_MULTI_FREE_COMPLEMENT, CS_MULTI_COUNTED_NOT};
    int bi;
    profile_targets[0] = quadratic_target(6, 0x0520);
    profile_targets[1] = quadratic_target(6, 0x4001);
    profile_targets[2] = quadratic_target(6, 0x2045);
    for (bi = 0; bi < 2; ++bi) {
      const int basis = bases[bi];
      CsMultiResult baseline, profile;
      CHECK(lower_bound_of(6, profile_targets, 3, basis, 0, 0) == 3,
            "quadratic example baseline bound");
      CHECK(lower_bound_of(6, profile_targets, 3, basis, 0, 1) == 4,
            "quadratic example profile bound");
      memset(&baseline, 0, sizeof(baseline));
      memset(&profile, 0, sizeof(profile));
      synth2(6, profile_targets, 3, basis, 3, 0, 0, 0, &baseline);
      synth2(6, profile_targets, 3, basis, 3, 0, 0, 1, &profile);
      CHECK(baseline.initial_lower_bound == 3,
            "quadratic profile example baseline bound changed");
      CHECK(baseline.status == CS_MULTI_UNSAT && baseline.sat_calls > 0,
            "baseline unexpectedly synthesized the profile witness at 3");
      CHECK(profile.initial_lower_bound == 4 && profile.lower_bound == 4 &&
                profile.status == CS_MULTI_UNSAT &&
                profile.sat_calls == 0,
            "nested quadratic profile failed to exclude budget 3");
      cs_multi_result_clear(&baseline);
      cs_multi_result_clear(&profile);
    }

    {
      CsMultiTarget partial[3];
      CsMultiResult base_r, prof_r;
      memcpy(partial, profile_targets, sizeof(partial));
      partial[0].care &= ~(uint64_t)1;
      partial[0].truth &= partial[0].care;
      memset(&base_r, 0, sizeof(base_r));
      memset(&prof_r, 0, sizeof(prof_r));
      synth2(6, partial, 3, CS_MULTI_FREE_COMPLEMENT, 0, 0, 0, 0, &base_r);
      synth2(6, partial, 3, CS_MULTI_FREE_COMPLEMENT, 0, 0, 0, 1, &prof_r);
      CHECK(prof_r.initial_lower_bound == base_r.initial_lower_bound,
            "quadratic profile applied to partial-care targets");
      cs_multi_result_clear(&base_r);
      cs_multi_result_clear(&prof_r);
    }
    {
      CsMultiTarget cubic[1] = {{0x80, 0xff}};
      CsMultiResult base_r, prof_r;
      memset(&base_r, 0, sizeof(base_r));
      memset(&prof_r, 0, sizeof(prof_r));
      synth2(3, cubic, 1, CS_MULTI_FREE_COMPLEMENT, 0, 0, 0, 0, &base_r);
      synth2(3, cubic, 1, CS_MULTI_FREE_COMPLEMENT, 0, 0, 0, 1, &prof_r);
      CHECK(prof_r.initial_lower_bound == base_r.initial_lower_bound,
            "quadratic profile applied to a higher-degree target");
      cs_multi_result_clear(&base_r);
      cs_multi_result_clear(&prof_r);
    }
  }

  {
    /* Invalid inputs refuse cleanly (no witness, -1). */
    CsMultiTarget bad[1] = {{0xffff, 0xffff}};
    CsMultiResult result;
    char err[256];
    int rc;
    memset(&result, 0, sizeof(result));
    err[0] = '\0';
    rc = cs_synthesize_multi(2, bad, 1, CS_MULTI_FREE_COMPLEMENT, 1, 0, 0,
                             0, &result, err, sizeof(err));
    CHECK(rc == -1 && result.witness.gate_count == 0,
          "out-of-range target bits refused");
    cs_multi_result_clear(&result);
  }

  /* Conflict-limit UNKNOWN: budget 1 UNSAT free, budget 2 hits the
   * per-encoding limit of 1 on XOR2 counted-not (mirrors the C++ CLI
   * battery case) - status UNKNOWN, tier-free assertion here. */
  {
    CsMultiTarget target[1] = {{6, 15}};
    CsMultiResult result;
    memset(&result, 0, sizeof(result));
    synth2(2, target, 1, CS_MULTI_COUNTED_NOT, 3, 1, 0, 0, &result);
    CHECK(result.status == CS_MULTI_UNKNOWN,
          "conflict limit yields UNKNOWN");
    cs_multi_result_clear(&result);
  }

  if (failures) {
    printf("test_cs_multi: %d failure(s)\n", failures);
    return 1;
  }
  printf("test_cs_multi: all cases passed\n");
  return 0;
}
