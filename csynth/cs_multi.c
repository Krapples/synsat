/* cs_multi.c - multi-output synthesis (Phase 8): mechanical C port of
 * synthesis/multi_synthesis.cpp (joint builder, bounds, per-budget
 * encoding/decode, verify_multi). See cs_multi.h for the wire scheme.
 * The SAT encoding uses a default cf_new() solver with only
 * cf_set_limits applied, mirroring the C++ Encoding's bare Solver
 * (multi_synthesis.cpp sets no solver knobs). No proof recording:
 * the tier stays search-conditional/unknown. */
#include "cs_multi.h"

#include "cf_solver.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

static const char kInvalidMsg[] =
    "multi-output synthesis needs 0\xe2\x80\x93"
    "6 inputs, valid targets and a budget";

static int set_err(char *err, size_t err_cap, const char *msg) {
  if (err && err_cap > 0) snprintf(err, err_cap, "%s", msg);
  return -1;
}

static int set_err_oom(char *err, size_t err_cap) {
  if (err && err_cap > 0) snprintf(err, err_cap, "out of memory");
  return -2;
}

static int iabs_int(int value) { return value < 0 ? -value : value; }

static uint64_t table_mask(int inputs) {
  return inputs == 6 ? UINT64_MAX
                     : (((uint64_t)1 << (1 << inputs)) - 1);
}

static int popcount_u64(uint64_t bits) {
  int count = 0;
  while (bits) {
    bits &= bits - 1;
    ++count;
  }
  return count;
}

static int popcount_unsigned(unsigned bits) {
  int count = 0;
  while (bits) {
    bits &= bits - 1;
    ++count;
  }
  return count;
}

static uint64_t input_table(int inputs, int axis) {
  uint64_t bits = 0;
  int row;
  for (row = 0; row < (1 << inputs); ++row)
    if ((row >> axis) & 1) bits |= (uint64_t)1 << row;
  return bits;
}

static int valid_targets(int inputs, const CsMultiTarget *targets,
                         size_t target_count) {
  uint64_t full;
  size_t i;
  if (inputs < 0 || inputs > 6 || target_count == 0 || !targets)
    return 0;
  full = table_mask(inputs);
  for (i = 0; i < target_count; ++i)
    if (((targets[i].truth | targets[i].care) & ~full) != 0) return 0;
  return 1;
}

static int valid_wire(int wire, int count, int basis) {
  return wire != 0 && wire >= -count && wire <= count &&
         (wire >= -1 || basis == CS_MULTI_FREE_COMPLEMENT);
}

static uint64_t read_wire_table(const uint64_t *values, int wire,
                                uint64_t mask) {
  return wire < 0 ? (values[-wire] ^ mask) : values[wire];
}

void cs_multi_witness_clear(CsMultiWitness *witness) {
  if (!witness) return;
  free(witness->gates);
  free(witness->outputs);
  witness->gates = NULL;
  witness->gate_count = 0;
  witness->outputs = NULL;
  witness->output_count = 0;
}

void cs_multi_result_clear(CsMultiResult *result) {
  if (!result) return;
  cs_multi_witness_clear(&result->witness);
}

static int witness_push_gate(CsMultiWitness *witness, int left, int right) {
  {
    CsMultiGate *next = (CsMultiGate *)realloc(
        witness->gates, (witness->gate_count + 1) * sizeof(CsMultiGate));
    if (!next) return -2;
    witness->gates = next;
  }
  witness->gates[witness->gate_count].left = left;
  witness->gates[witness->gate_count].right = right;
  witness->gate_count += 1;
  return 0;
}

static int witness_push_output(CsMultiWitness *witness, int wire) {
  int *next = (int *)realloc(witness->outputs,
                             (witness->output_count + 1) * sizeof(int));
  if (!next) return -2;
  witness->outputs = next;
  witness->outputs[witness->output_count++] = wire;
  return 0;
}

/* prune_dead: keep only gates reachable from the outputs, renumbered
 * contiguously from the first gate wire. Mirrors multi_synthesis.cpp. */
static int prune_dead(int inputs, CsMultiWitness *witness) {
  const int first = inputs + 2;
  const int count = first + (int)witness->gate_count;
  int *remap;
  size_t i;
  int wire, kept;
  if (count <= 0) return 0;
  remap = (int *)calloc((size_t)count, sizeof(int));
  if (!remap) return -2;
  for (i = 0; i < witness->output_count; ++i)
    remap[iabs_int(witness->outputs[i])] = 1;
  for (wire = count - 1; wire >= first; --wire) {
    CsMultiGate gate;
    if (!remap[wire]) continue;
    gate = witness->gates[wire - first];
    remap[iabs_int(gate.left)] = 1;
    remap[iabs_int(gate.right)] = 1;
  }
  for (wire = 0; wire < first; ++wire) remap[wire] = wire;
  kept = 0;
  for (wire = first; wire < count; ++wire) {
    CsMultiGate gate;
    int new_left, new_right;
    if (!remap[wire]) continue;
    gate = witness->gates[wire - first];
    new_left = gate.left < 0 ? -remap[-gate.left] : remap[gate.left];
    new_right = gate.right < 0 ? -remap[-gate.right] : remap[gate.right];
    remap[wire] = first + kept;
    witness->gates[kept].left = new_left;
    witness->gates[kept].right = new_right;
    ++kept;
  }
  witness->gate_count = (size_t)kept;
  for (i = 0; i < witness->output_count; ++i) {
    int out = witness->outputs[i];
    witness->outputs[i] = out < 0 ? -remap[-out] : remap[out];
  }
  free(remap);
  return 0;
}

/* ------------------------------------------------------------------ */
/* JointBuilder: one cofactor cache + gate table for every output     */
/* ------------------------------------------------------------------ */

typedef struct {
  int depth;
  uint64_t function;
  int value;
} CofactorEntry;

typedef struct {
  int left;
  int right;
  int value;
} GateEntry;

typedef struct {
  int inputs;
  int basis;
  uint64_t full;
  CsMultiWitness witness;
  CofactorEntry *cof;
  size_t cof_len, cof_cap;
  GateEntry *gmap;
  size_t gmap_len, gmap_cap;
  int failed; /* -2 on allocation failure */
} JointBuilder;

static int jb_gate(JointBuilder *b, int left, int right) {
  size_t i;
  int next;
  for (i = 0; i < b->gmap_len; ++i)
    if (b->gmap[i].left == left && b->gmap[i].right == right)
      return b->gmap[i].value;
  next = b->inputs + 2 + (int)b->witness.gate_count;
  if (b->gmap_len == b->gmap_cap) {
    size_t cap = b->gmap_cap ? b->gmap_cap * 2 : 64;
    GateEntry *entries =
        (GateEntry *)realloc(b->gmap, cap * sizeof(GateEntry));
    if (!entries) {
      b->failed = -2;
      return INT_MIN;
    }
    b->gmap = entries;
    b->gmap_cap = cap;
  }
  b->gmap[b->gmap_len].left = left;
  b->gmap[b->gmap_len].right = right;
  b->gmap[b->gmap_len].value = next;
  b->gmap_len += 1;
  if (witness_push_gate(&b->witness, left, right) != 0) {
    b->failed = -2;
    return INT_MIN;
  }
  return next;
}

static int jb_negate(JointBuilder *b, int wire) {
  if (iabs_int(wire) == 1 || b->basis == CS_MULTI_FREE_COMPLEMENT)
    return -wire;
  if (wire >= b->inputs + 2) {
    CsMultiGate source = b->witness.gates[wire - b->inputs - 2];
    if (source.right == 0) return source.left;
  }
  return jb_gate(b, wire, 0);
}

static int jb_conjoin(JointBuilder *b, int left, int right) {
  int tmp;
  if (left == 1 || right == 1 || left == -right) return 1;
  if (left == right || right == -1) return left;
  if (left == -1) return right;
  if (left > right) {
    tmp = left;
    left = right;
    right = tmp;
  }
  return jb_gate(b, left, right);
}

static int jb_build(JointBuilder *b, const int *order, uint64_t function,
                    int depth) {
  size_t i;
  int signal, axis, lo, hi, value;
  uint64_t axis_mask, low, high;
  if (!function) return 1;
  if (function == b->full) return -1;
  for (i = 0; i < b->cof_len; ++i)
    if (b->cof[i].depth == depth && b->cof[i].function == function)
      return b->cof[i].value;
  signal = order[depth];
  axis = signal - 2;
  axis_mask = input_table(b->inputs, axis);
  low = function & ~axis_mask;
  high = function & axis_mask;
  lo = jb_build(b, order, low | (low << (1 << axis)), depth + 1);
  if (b->failed) return INT_MIN;
  hi = jb_build(b, order, high | (high >> (1 << axis)), depth + 1);
  if (b->failed) return INT_MIN;
  value = lo;
  if (lo != hi) {
    int when_low = jb_conjoin(b, jb_negate(b, signal), lo);
    int when_high, low_miss, high_miss;
    if (b->failed) return INT_MIN;
    when_high = jb_conjoin(b, signal, hi);
    if (b->failed) return INT_MIN;
    low_miss = jb_negate(b, when_low);
    high_miss = jb_negate(b, when_high);
    if (b->failed) return INT_MIN;
    value = jb_negate(b, jb_conjoin(b, low_miss, high_miss));
    if (b->failed) return INT_MIN;
  }
  if (b->cof_len == b->cof_cap) {
    size_t cap = b->cof_cap ? b->cof_cap * 2 : 64;
    CofactorEntry *entries =
        (CofactorEntry *)realloc(b->cof, cap * sizeof(CofactorEntry));
    if (!entries) {
      b->failed = -2;
      return INT_MIN;
    }
    b->cof = entries;
    b->cof_cap = cap;
  }
  b->cof[b->cof_len].depth = depth;
  b->cof[b->cof_len].function = function;
  b->cof[b->cof_len].value = value;
  b->cof_len += 1;
  return value;
}

static void jb_free(JointBuilder *b) {
  free(b->cof);
  free(b->gmap);
  cs_multi_witness_clear(&b->witness);
  memset(b, 0, sizeof(*b));
}

/* construct: shared Shannon builder over rotated variable orders;
 * the smallest live union (after prune_dead) wins. */
static int construct_multi(int inputs, const CsMultiTarget *targets,
                           size_t target_count, int basis,
                           CsMultiWitness *out) {
  int order[6];
  CsMultiWitness best;
  int have_best = 0;
  int attempts;
  int attempt, i;
  memset(&best, 0, sizeof(best));
  for (i = 0; i < inputs; ++i) order[i] = i + 2;
  attempts = inputs > 1 ? inputs : 1;
  for (attempt = 0; attempt < attempts; ++attempt) {
    JointBuilder b;
    size_t t;
    memset(&b, 0, sizeof(b));
    b.inputs = inputs;
    b.basis = basis;
    b.full = table_mask(inputs);
    for (t = 0; t < target_count && !b.failed; ++t) {
      int wire = jb_build(&b, order, targets[t].truth & targets[t].care, 0);
      if (!b.failed && witness_push_output(&b.witness, wire) != 0)
        b.failed = -2;
    }
    if (b.failed) {
      cs_multi_witness_clear(&best);
      jb_free(&b);
      return -2;
    }
    if (prune_dead(inputs, &b.witness) != 0) b.failed = -2;
    if (b.failed) {
      cs_multi_witness_clear(&best);
      jb_free(&b);
      return -2;
    }
    if (!have_best || b.witness.gate_count < best.gate_count) {
      cs_multi_witness_clear(&best);
      best = b.witness;
      memset(&b.witness, 0, sizeof(b.witness));
      have_best = 1;
    }
    jb_free(&b);
    if (inputs > 1) {
      int first = order[0];
      for (i = 0; i + 1 < inputs; ++i) order[i] = order[i + 1];
      order[inputs - 1] = first;
    }
  }
  *out = best;
  return 0;
}

/* ------------------------------------------------------------------ */
/* Quadratic-profile bound (restricted polar span)                    */
/* ------------------------------------------------------------------ */

typedef struct {
  unsigned basis[6];
  int basis_len;
  int *hyperplanes;
  size_t hyp_len, hyp_cap;
  int restricted_span;
  int path_cost;
} RestrictionSpace;

static void reduced_row_basis(unsigned *rows, size_t len, int inputs,
                              size_t *out_len) {
  size_t pivot_row = 0;
  int column;
  for (column = 0; column < inputs && pivot_row < len; ++column) {
    size_t pivot = pivot_row;
    size_t row;
    unsigned tmp;
    while (pivot < len && !((rows[pivot] >> column) & 1u)) ++pivot;
    if (pivot == len) continue;
    tmp = rows[pivot_row];
    rows[pivot_row] = rows[pivot];
    rows[pivot] = tmp;
    for (row = 0; row < len; ++row)
      if (row != pivot_row && ((rows[row] >> column) & 1u))
        rows[row] ^= rows[pivot_row];
    ++pivot_row;
  }
  *out_len = pivot_row;
}

/* Returns 1 when every target is complete and exactly quadratic
 * (forms filled), 0 otherwise, -2 on allocation failure. */
static int complete_quadratic_forms(int inputs,
                                    const CsMultiTarget *targets,
                                    size_t target_count,
                                    uint32_t **out_forms,
                                    size_t *out_len) {
  const uint64_t full = table_mask(inputs);
  const unsigned rows = 1u << inputs;
  uint32_t *forms = NULL;
  size_t t;
  *out_forms = NULL;
  *out_len = 0;
  for (t = 0; t < target_count; ++t) {
    uint8_t anf[64];
    uint32_t form = 0;
    int edge = 0, input, left, right;
    unsigned mask, row;
    uint32_t *next;
    if (targets[t].care != full) {
      free(forms);
      return 0;
    }
    for (row = 0; row < rows; ++row)
      anf[row] = (uint8_t)((targets[t].truth >> row) & 1u);
    for (input = 0; input < inputs; ++input)
      for (mask = 0; mask < rows; ++mask)
        if ((mask >> input) & 1u) anf[mask] ^= anf[mask ^ (1u << input)];
    for (mask = 0; mask < rows; ++mask)
      if (anf[mask] && popcount_unsigned(mask) > 2) {
        free(forms);
        return 0;
      }
    for (left = 0; left < inputs; ++left)
      for (right = left + 1; right < inputs; ++right, ++edge)
        if (anf[(1u << left) | (1u << right)]) form |= (uint32_t)1 << edge;
    next = (uint32_t *)realloc(forms, (t + 1) * sizeof(uint32_t));
    if (!next) {
      free(forms);
      return -2;
    }
    forms = next;
    forms[t] = form;
  }
  *out_forms = forms;
  *out_len = target_count;
  return 1;
}

static int polar_value(uint32_t form, unsigned left, unsigned right,
                       int inputs) {
  int value = 0;
  int edge = 0, i, j;
  for (i = 0; i < inputs; ++i) {
    for (j = i + 1; j < inputs; ++j, ++edge) {
      if (!((form >> edge) & 1u)) continue;
      value ^= (int)((((left >> i) & 1u) && ((right >> j) & 1u)) ^
                     (((left >> j) & 1u) && ((right >> i) & 1u)));
    }
  }
  return value;
}

static uint32_t restrict_polar(uint32_t form, const unsigned *basis,
                               int basis_len, int inputs) {
  uint32_t restricted = 0;
  int coordinate = 0, i, j;
  for (i = 0; i < basis_len; ++i)
    for (j = i + 1; j < basis_len; ++j, ++coordinate)
      if (polar_value(form, basis[i], basis[j], inputs))
        restricted |= (uint32_t)1 << coordinate;
  return restricted;
}

static int binary_span_dimension(const uint32_t *forms, size_t form_count,
                                 int dimension) {
  uint32_t pivots[15];
  int rank = 0;
  const int bits = dimension * (dimension - 1) / 2;
  size_t f;
  int bit;
  memset(pivots, 0, sizeof(pivots));
  for (f = 0; f < form_count; ++f) {
    uint32_t value = forms[f];
    for (bit = bits - 1; bit >= 0 && value; --bit) {
      if (!((value >> bit) & 1u)) continue;
      if (pivots[bit]) {
        value ^= pivots[bit];
      } else {
        pivots[bit] = value;
        ++rank;
        break;
      }
    }
  }
  return rank;
}

static int restricted_polar_span(const uint32_t *forms, size_t form_count,
                                 const unsigned *basis, int basis_len,
                                 int inputs, uint32_t *scratch) {
  size_t i;
  for (i = 0; i < form_count; ++i)
    scratch[i] = restrict_polar(forms[i], basis, basis_len, inputs);
  return binary_span_dimension(scratch, form_count, basis_len);
}

static int find_space(const RestrictionSpace *spaces, size_t count,
                      const unsigned *basis, int basis_len) {
  size_t i;
  int k;
  for (i = 0; i < count; ++i) {
    if (spaces[i].basis_len != basis_len) continue;
    for (k = 0; k < basis_len; ++k)
      if (spaces[i].basis[k] != basis[k]) break;
    if (k == basis_len) return (int)i;
  }
  return -1;
}

static int spaces_push(RestrictionSpace **spaces, size_t *len, size_t *cap,
                       const RestrictionSpace *space) {
  if (*len == *cap) {
    size_t next_cap = *cap ? *cap * 2 : 64;
    RestrictionSpace *next =
        (RestrictionSpace *)realloc(*spaces, next_cap * sizeof(RestrictionSpace));
    if (!next) return -2;
    *spaces = next;
    *cap = next_cap;
  }
  (*spaces)[*len] = *space;
  *len += 1;
  return 0;
}

static int restricted_polar_profile_lower_bound(
    int inputs, const CsMultiTarget *targets, size_t target_count, int *out,
    char *err, size_t err_cap) {
  uint32_t *forms = NULL;
  size_t form_count = 0;
  uint32_t *scratch = NULL;
  RestrictionSpace *spaces = NULL;
  size_t space_count = 0, space_cap = 0;
  int quad;
  unsigned pivot_mask;
  size_t s;
  int result = -2;
  *out = 0;
  quad = complete_quadratic_forms(inputs, targets, target_count, &forms,
                                  &form_count);
  if (quad < 0) return set_err_oom(err, err_cap);
  if (!quad) return 0;
  scratch = (uint32_t *)malloc(sizeof(uint32_t) * (form_count ? form_count : 1));
  if (!scratch) {
    free(forms);
    return set_err_oom(err, err_cap);
  }

  for (pivot_mask = 0; pivot_mask < (1u << inputs); ++pivot_mask) {
    const int dimension = popcount_unsigned(pivot_mask);
    int pivots[6];
    int pivot_count = 0;
    int free_row[36], free_col[36];
    int free_len = 0;
    int bit, row, column;
    unsigned assignments, assignment;
    for (bit = 0; bit < inputs; ++bit)
      if ((pivot_mask >> bit) & 1u) pivots[pivot_count++] = bit;
    for (row = 0; row < dimension; ++row)
      for (column = pivots[row] + 1; column < inputs; ++column)
        if (!((pivot_mask >> column) & 1u)) {
          free_row[free_len] = row;
          free_col[free_len] = column;
          ++free_len;
        }
    assignments = 1u << free_len;
    for (assignment = 0; assignment < assignments; ++assignment) {
      RestrictionSpace space;
      int k;
      memset(&space, 0, sizeof(space));
      space.basis_len = dimension;
      space.path_cost = INT_MAX;
      for (row = 0; row < dimension; ++row)
        space.basis[row] = 1u << pivots[row];
      for (k = 0; k < free_len; ++k)
        if ((assignment >> k) & 1u)
          space.basis[free_row[k]] |= 1u << free_col[k];
      if (spaces_push(&spaces, &space_count, &space_cap, &space) != 0)
        goto done;
    }
  }

  for (s = 0; s < space_count; ++s)
    spaces[s].restricted_span = restricted_polar_span(
        forms, form_count, spaces[s].basis, spaces[s].basis_len, inputs,
        scratch);

  for (s = 0; s < space_count; ++s) {
    const int dimension = spaces[s].basis_len;
    unsigned functional;
    for (functional = 1; functional < (1u << dimension); ++functional) {
      int pivot = 0;
      unsigned kernel[6];
      size_t kernel_len = 0;
      int coordinate, found;
      while (!((functional >> pivot) & 1u)) ++pivot;
      for (coordinate = 0; coordinate < dimension; ++coordinate) {
        unsigned vector;
        if (coordinate == pivot) continue;
        vector = spaces[s].basis[coordinate];
        if ((functional >> coordinate) & 1u) vector ^= spaces[s].basis[pivot];
        kernel[kernel_len++] = vector;
      }
      {
        size_t reduced_len = 0;
        unsigned reduced[6];
        memcpy(reduced, kernel, kernel_len * sizeof(unsigned));
        reduced_row_basis(reduced, kernel_len, inputs, &reduced_len);
        found = find_space(spaces, space_count, reduced, (int)reduced_len);
        if (found < 0) {
          result = set_err(err, err_cap,
                           "quadratic profile generated an unknown "
                           "hyperplane");
          goto done;
        }
      }
      if (spaces[s].hyp_len == spaces[s].hyp_cap) {
        size_t cap = spaces[s].hyp_cap ? spaces[s].hyp_cap * 2 : 8;
        int *next = (int *)realloc(spaces[s].hyperplanes,
                                   cap * sizeof(int));
        if (!next) goto done;
        spaces[s].hyperplanes = next;
        spaces[s].hyp_cap = cap;
      }
      spaces[s].hyperplanes[spaces[s].hyp_len++] = found;
    }
  }

  {
    unsigned full_basis[6];
    int dimension, full_index, best = INT_MAX;
    for (dimension = 0; dimension < inputs; ++dimension)
      full_basis[dimension] = 1u << dimension;
    full_index = find_space(spaces, space_count, full_basis, inputs);
    if (full_index < 0) {
      result = set_err(err, err_cap,
                       "quadratic profile generated an unknown hyperplane");
      goto done;
    }
    spaces[full_index].path_cost = spaces[full_index].restricted_span;
    for (dimension = inputs; dimension > 0; --dimension) {
      const int depth = inputs - dimension;
      for (s = 0; s < space_count; ++s) {
        size_t h;
        if (spaces[s].basis_len != dimension ||
            spaces[s].path_cost == INT_MAX)
          continue;
        for (h = 0; h < spaces[s].hyp_len; ++h) {
          RestrictionSpace *next = &spaces[spaces[s].hyperplanes[h]];
          int candidate =
              spaces[s].path_cost > depth + 1 + next->restricted_span
                  ? spaces[s].path_cost
                  : depth + 1 + next->restricted_span;
          if (candidate < next->path_cost) next->path_cost = candidate;
        }
      }
    }
    for (s = 0; s < space_count; ++s)
      if (spaces[s].restricted_span == 0 && spaces[s].path_cost < best)
        best = spaces[s].path_cost;
    *out = best == INT_MAX ? 0 : best;
    result = 0;
  }
done:
  for (s = 0; s < space_count; ++s) free(spaces[s].hyperplanes);
  free(spaces);
  free(scratch);
  free(forms);
  return result;
}

/* ------------------------------------------------------------------ */
/* output_lower_bound                                                 */
/* ------------------------------------------------------------------ */

typedef struct {
  uint64_t key;
  CsMultiTarget target;
} CompleteEntry;

static int complete_entry_cmp(const void *a, const void *b) {
  const CompleteEntry *ea = (const CompleteEntry *)a;
  const CompleteEntry *eb = (const CompleteEntry *)b;
  if (ea->key < eb->key) return -1;
  if (ea->key > eb->key) return 1;
  return 0;
}

static int compute_output_lower_bound(int inputs,
                                      const CsMultiTarget *targets,
                                      size_t target_count, int basis,
                                      int component_support_bound,
                                      int quadratic_profile_bound, int *out,
                                      char *err, size_t err_cap) {
  const uint64_t full = table_mask(inputs);
  const int free_complement = basis == CS_MULTI_FREE_COMPLEMENT;
  uint64_t primary[6];
  uint64_t *available = NULL;
  size_t available_len = 0;
  CompleteEntry *complete = NULL;
  size_t complete_len = 0, complete_cap = 0;
  CsMultiTarget *partial = NULL;
  size_t partial_len = 0, partial_cap = 0;
  CsMultiTarget *clique = NULL;
  size_t clique_len = 0;
  uint64_t *support_masks = NULL;
  int support_bound = 0;
  int lower_bound;
  int i;
  size_t t;
  int rc = -2;

  for (i = 0; i < inputs; ++i) primary[i] = input_table(inputs, i);
  available = (uint64_t *)malloc(
      sizeof(uint64_t) * (size_t)(2 + inputs * (free_complement ? 2 : 1)));
  support_masks =
      (uint64_t *)malloc(sizeof(uint64_t) * (target_count ? target_count : 1));
  if (!available || !support_masks) goto done;
  available[available_len++] = 0;
  available[available_len++] = full;
  for (i = 0; i < inputs; ++i) {
    available[available_len++] = primary[i];
    if (free_complement) available[available_len++] = primary[i] ^ full;
  }

  for (t = 0; t < target_count; ++t) {
    uint64_t support_mask = 0;
    size_t a;
    int found_available = 0;
    const CsMultiTarget *target = &targets[t];
    for (i = 0; i < inputs; ++i) {
      const int stride = 1 << i;
      uint64_t differs = target->truth ^ (target->truth >> stride);
      uint64_t both_cared = target->care & (target->care >> stride);
      if (differs & both_cared & ~primary[i]) support_mask |= (uint64_t)1 << i;
    }
    support_masks[t] = support_mask;
    {
      int support = popcount_u64(support_mask);
      if (support - 1 > support_bound) support_bound = support - 1;
    }
    for (a = 0; a < available_len; ++a)
      if (((available[a] ^ target->truth) & target->care) == 0) {
        found_available = 1;
        break;
      }
    if (found_available) continue;
    if (target->care == full) {
      uint64_t key = free_complement
                         ? (target->truth < (target->truth ^ full)
                                ? target->truth
                                : (target->truth ^ full))
                         : target->truth;
      size_t c;
      int exists = 0;
      for (c = 0; c < complete_len; ++c)
        if (complete[c].key == key) {
          exists = 1;
          break;
        }
      if (!exists) {
        if (complete_len == complete_cap) {
          size_t cap = complete_cap ? complete_cap * 2 : 16;
          CompleteEntry *next =
              (CompleteEntry *)realloc(complete, cap * sizeof(CompleteEntry));
          if (!next) goto done;
          complete = next;
          complete_cap = cap;
        }
        complete[complete_len].key = key;
        complete[complete_len].target = *target;
        complete_len += 1;
      }
    } else {
      if (partial_len == partial_cap) {
        size_t cap = partial_cap ? partial_cap * 2 : 16;
        CsMultiTarget *next =
            (CsMultiTarget *)realloc(partial, cap * sizeof(CsMultiTarget));
        if (!next) goto done;
        partial = next;
        partial_cap = cap;
      }
      partial[partial_len++] = *target;
    }
  }

  if (complete_len > 1)
    qsort(complete, complete_len, sizeof(CompleteEntry), complete_entry_cmp);
  {
    size_t total = complete_len + partial_len;
    clique = (CsMultiTarget *)malloc(sizeof(CsMultiTarget) * (total ? total : 1));
    if (!clique) goto done;
  }
  for (t = 0; t < complete_len; ++t) clique[clique_len++] = complete[t].target;
  for (t = 0; t < partial_len; ++t) {
    size_t c;
    int all_incompatible = 1;
    for (c = 0; c < clique_len; ++c) {
      const uint64_t common = partial[t].care & clique[c].care;
      const uint64_t different =
          (partial[t].truth ^ clique[c].truth) & common;
      const int incompatible =
          different != 0 && (!free_complement || different != common);
      if (!incompatible) {
        all_incompatible = 0;
        break;
      }
    }
    if (all_incompatible) clique[clique_len++] = partial[t];
  }

  if (component_support_bound) {
    int parent[6];
    uint64_t vertices = 0;
    int components = 0, connected;
    for (i = 0; i < inputs; ++i) parent[i] = i;
    for (t = 0; t < target_count; ++t) {
      uint64_t support = support_masks[t];
      int first = -1;
      vertices |= support;
      for (i = 0; i < inputs; ++i) {
        int a, b;
        if (!((support >> i) & 1)) continue;
        if (first < 0) {
          first = i;
        } else {
          a = first;
          while (parent[a] != a) a = parent[a];
          b = i;
          while (parent[b] != b) b = parent[b];
          if (a != b) parent[b] = a;
        }
      }
    }
    for (i = 0; i < inputs; ++i) {
      int root = i;
      if (!((vertices >> i) & 1)) continue;
      while (parent[root] != root) root = parent[root];
      if (root == i) ++components;
    }
    connected = popcount_u64(vertices) - components;
    if (connected > support_bound) support_bound = connected;
  }

  lower_bound = (int)clique_len > support_bound ? (int)clique_len : support_bound;
  if (quadratic_profile_bound) {
    int profile = 0;
    rc = restricted_polar_profile_lower_bound(inputs, targets, target_count,
                                              &profile, err, err_cap);
    if (rc != 0) goto done;
    if (profile > lower_bound) lower_bound = profile;
  }
  *out = lower_bound;
  rc = 0;
done:
  free(available);
  free(complete);
  free(partial);
  free(clique);
  free(support_masks);
  if (rc == -2) return set_err_oom(err, err_cap);
  return rc;
}

int cs_multi_output_lower_bound(int inputs, const CsMultiTarget *targets,
                                size_t target_count, int basis,
                                int component_support_bound,
                                int quadratic_profile_bound, int *out,
                                char *err, size_t err_cap) {
  if (!out) return set_err(err, err_cap, kInvalidMsg);
  *out = 0;
  if (!valid_targets(inputs, targets, target_count) ||
      (basis != CS_MULTI_FREE_COMPLEMENT && basis != CS_MULTI_COUNTED_NOT))
    return set_err(err, err_cap, kInvalidMsg);
  return compute_output_lower_bound(inputs, targets, target_count, basis,
                                    component_support_bound,
                                    quadratic_profile_bound, out, err,
                                    err_cap);
}

/* ------------------------------------------------------------------ */
/* SAT encoding (one budget)                                          */
/* ------------------------------------------------------------------ */

typedef struct {
  int variable;
  CsMultiGate value;
} GateChoice;

typedef struct {
  int variable;
  int value;
} OutChoice;

typedef struct {
  GateChoice *data;
  size_t len, cap;
} GateChoices;

typedef struct {
  OutChoice *data;
  size_t len, cap;
} OutChoices;

typedef struct {
  CfSolver *solver;
  int variables; /* starts at 1, mirroring Encoding::variables_ */
  GateChoices *gates;
  size_t gate_count;
  OutChoices *outputs;
  size_t output_count;
  int **values;
  size_t values_len, values_cap;
  int rows;
  int failed;
  char errmsg[256];
} Encoding;

static int enc_fail(Encoding *e, int rc, const char *msg) {
  if (!e->failed) {
    e->failed = rc;
    snprintf(e->errmsg, sizeof(e->errmsg), "%s", msg);
  }
  return rc;
}

static int enc_new_variable(Encoding *e) {
  if (e->variables == INT_MAX / 2) {
    enc_fail(e, -1, "multi-output encoding exceeds SAT literal limit");
    return -1;
  }
  return ++e->variables;
}

static int enc_add_clause(Encoding *e, const int *lits, size_t count) {
  int ret = cf_add_clause(e->solver, (const int32_t *)lits, count);
  if (ret == -2) return enc_fail(e, -2, "out of memory");
  if (ret == -1) return enc_fail(e, -1, "invalid literal in generated clause");
  return 0; /* 0 (rejected-inconsistent) is ignored, as in C++ */
}

static int enc_add1(Encoding *e, int a) {
  int lits[1];
  lits[0] = a;
  return enc_add_clause(e, lits, 1);
}

static int enc_add2(Encoding *e, int a, int b) {
  int lits[2];
  lits[0] = a;
  lits[1] = b;
  return enc_add_clause(e, lits, 2);
}

static int enc_add3(Encoding *e, int a, int b, int c) {
  int lits[3];
  lits[0] = a;
  lits[1] = b;
  lits[2] = c;
  return enc_add_clause(e, lits, 3);
}

static int enc_add4(Encoding *e, int a, int b, int c, int d) {
  int lits[4];
  lits[0] = a;
  lits[1] = b;
  lits[2] = c;
  lits[3] = d;
  return enc_add_clause(e, lits, 4);
}

static int enc_read(const Encoding *e, int wire, int row) {
  return wire < 0 ? -e->values[-wire][row] : e->values[wire][row];
}

static int enc_values_push(Encoding *e, int fill) {
  int *row;
  int r;
  if (e->values_len == e->values_cap) {
    size_t cap = e->values_cap ? e->values_cap * 2 : 16;
    int **next = (int **)realloc(e->values, cap * sizeof(int *));
    if (!next) return enc_fail(e, -2, "out of memory");
    e->values = next;
    e->values_cap = cap;
  }
  row = (int *)malloc(sizeof(int) * (size_t)(e->rows ? e->rows : 1));
  if (!row) return enc_fail(e, -2, "out of memory");
  for (r = 0; r < e->rows; ++r) row[r] = fill;
  e->values[e->values_len++] = row;
  return 0;
}

static int wires_list(int end, int basis, int **out, size_t *out_len) {
  int *result;
  size_t len = 0;
  int wire;
  size_t cap = (size_t)(2 + (end > 2 ? 2 * (end - 2) : 0));
  result = (int *)malloc(sizeof(int) * (cap ? cap : 1));
  if (!result) return -2;
  result[len++] = -1;
  result[len++] = 1;
  for (wire = 2; wire < end; ++wire) {
    result[len++] = wire;
    if (basis == CS_MULTI_FREE_COMPLEMENT) result[len++] = -wire;
  }
  *out = result;
  *out_len = len;
  return 0;
}

static int gate_choices_push(Encoding *e, GateChoices *choices, int variable,
                             int left, int right) {
  if (choices->len == choices->cap) {
    size_t cap = choices->cap ? choices->cap * 2 : 16;
    GateChoice *next =
        (GateChoice *)realloc(choices->data, cap * sizeof(GateChoice));
    if (!next) return enc_fail(e, -2, "out of memory");
    choices->data = next;
    choices->cap = cap;
  }
  choices->data[choices->len].variable = variable;
  choices->data[choices->len].value.left = left;
  choices->data[choices->len].value.right = right;
  choices->len += 1;
  return 0;
}

static int out_choices_push(Encoding *e, OutChoices *choices, int variable,
                            int value) {
  if (choices->len == choices->cap) {
    size_t cap = choices->cap ? choices->cap * 2 : 16;
    OutChoice *next =
        (OutChoice *)realloc(choices->data, cap * sizeof(OutChoice));
    if (!next) return enc_fail(e, -2, "out of memory");
    choices->data = next;
    choices->cap = cap;
  }
  choices->data[choices->len].variable = variable;
  choices->data[choices->len].value = value;
  choices->len += 1;
  return 0;
}

static int enc_require_one_gates(Encoding *e, const GateChoices *choices) {
  int *lits;
  size_t i;
  int rc;
  lits = (int *)malloc(sizeof(int) * (choices->len ? choices->len : 1));
  if (!lits) return enc_fail(e, -2, "out of memory");
  for (i = 0; i < choices->len; ++i) lits[i] = choices->data[i].variable;
  rc = enc_add_clause(e, lits, choices->len);
  free(lits);
  return rc;
}

static int enc_require_one_outs(Encoding *e, const OutChoices *choices) {
  int *lits;
  size_t i;
  int rc;
  lits = (int *)malloc(sizeof(int) * (choices->len ? choices->len : 1));
  if (!lits) return enc_fail(e, -2, "out of memory");
  for (i = 0; i < choices->len; ++i) lits[i] = choices->data[i].variable;
  rc = enc_add_clause(e, lits, choices->len);
  free(lits);
  return rc;
}

static void encoding_free(Encoding *e) {
  size_t i;
  if (e->solver) cf_free(e->solver);
  for (i = 0; i < e->values_len; ++i) free(e->values[i]);
  free(e->values);
  if (e->gates) {
    for (i = 0; i < e->gate_count; ++i) free(e->gates[i].data);
  }
  free(e->gates);
  if (e->outputs) {
    for (i = 0; i < e->output_count; ++i) free(e->outputs[i].data);
  }
  free(e->outputs);
  memset(e, 0, sizeof(*e));
}

static int encoding_init(Encoding *e, int inputs, int basis, int budget,
                         const CsMultiTarget *targets,
                         size_t target_count) {
  uint64_t care = 0;
  size_t t;
  int axis, row, index;
  memset(e, 0, sizeof(*e));
  e->rows = 1 << inputs;
  e->variables = 1;
  e->gate_count = (size_t)budget;
  e->output_count = target_count;
  for (t = 0; t < target_count; ++t) care |= targets[t].care;
  e->solver = cf_new();
  if (!e->solver) return enc_fail(e, -2, "out of memory");
  if (enc_add1(e, -1) != 0) return e->failed;
  for (index = 0; index < inputs + 2; ++index)
    if (enc_values_push(e, 1) != 0) return e->failed;
  for (axis = 0; axis < inputs; ++axis)
    for (row = 0; row < e->rows; ++row)
      e->values[axis + 2][row] = ((row >> axis) & 1) ? -1 : 1;
  if (budget > 0) {
    e->gates = (GateChoices *)calloc((size_t)budget, sizeof(GateChoices));
    if (!e->gates) return enc_fail(e, -2, "out of memory");
  }
  e->outputs = (OutChoices *)calloc(target_count ? target_count : 1,
                                    sizeof(OutChoices));
  if (!e->outputs) return enc_fail(e, -2, "out of memory");

  for (index = 0; index < budget; ++index) {
    int *signals = NULL;
    size_t signal_len = 0, si, sj;
    GateChoices *choices = &e->gates[index];
    if (wires_list((int)e->values_len, basis, &signals, &signal_len) != 0)
      return enc_fail(e, -2, "out of memory");
    if (enc_values_push(e, 1) != 0) {
      free(signals);
      return e->failed;
    }
    for (row = 0; row < e->rows; ++row) {
      if (!((care >> row) & 1)) continue;
      {
        int var = enc_new_variable(e);
        if (var < 0) {
          free(signals);
          return e->failed;
        }
        e->values[e->values_len - 1][row] = var;
      }
    }
    /* Constant-AND padding gives at-most-budget semantics. */
    {
      int var = enc_new_variable(e);
      if (var < 0 || gate_choices_push(e, choices, var, 1, 1) != 0) {
        free(signals);
        return e->failed;
      }
    }
    for (si = 0; si < signal_len && !e->failed; ++si) {
      int left = signals[si];
      if (iabs_int(left) == 1) continue;
      if (basis == CS_MULTI_COUNTED_NOT) {
        int var = enc_new_variable(e);
        if (var < 0 ||
            gate_choices_push(e, choices, var, left, 0) != 0)
          break;
      }
      for (sj = 0; sj < signal_len && !e->failed; ++sj) {
        int right = signals[sj];
        if (left < right && iabs_int(left) != iabs_int(right) &&
            iabs_int(right) != 1) {
          int var = enc_new_variable(e);
          if (var < 0 ||
              gate_choices_push(e, choices, var, left, right) != 0)
            break;
        }
      }
    }
    free(signals);
    if (e->failed) return e->failed;
    if (enc_require_one_gates(e, choices) != 0) return e->failed;
    for (si = 0; si < choices->len && !e->failed; ++si) {
      const int left = choices->data[si].value.left;
      const int right = choices->data[si].value.right;
      const int disabled = -choices->data[si].variable;
      for (row = 0; row < e->rows; ++row) {
        int out, a;
        if (!((care >> row) & 1)) continue;
        out = e->values[e->values_len - 1][row];
        a = enc_read(e, left, row);
        if (right == 0) {
          if (enc_add3(e, disabled, a, out) != 0) break;
          if (enc_add3(e, disabled, -a, -out) != 0) break;
        } else {
          int b = enc_read(e, right, row);
          if (enc_add3(e, disabled, -out, a) != 0) break;
          if (enc_add3(e, disabled, -out, b) != 0) break;
          if (enc_add4(e, disabled, out, -a, -b) != 0) break;
        }
      }
    }
    if (e->failed) return e->failed;
  }

  for (t = 0; t < target_count; ++t) {
    int *wires = NULL;
    size_t wire_len = 0, wi;
    OutChoices *choices = &e->outputs[t];
    if (wires_list((int)e->values_len, basis, &wires, &wire_len) != 0)
      return enc_fail(e, -2, "out of memory");
    for (wi = 0; wi < wire_len && !e->failed; ++wi) {
      int wire = wires[wi];
      int selector = enc_new_variable(e);
      if (selector < 0) break;
      if (out_choices_push(e, choices, selector, wire) != 0) break;
      for (row = 0; row < e->rows; ++row) {
        int value;
        if (!((targets[t].care >> row) & 1)) continue;
        value = enc_read(e, wire, row);
        if (enc_add2(e, -selector,
                     ((targets[t].truth >> row) & 1) ? value : -value) != 0)
          break;
      }
    }
    free(wires);
    if (e->failed) return e->failed;
    if (enc_require_one_outs(e, choices) != 0) return e->failed;
  }
  return 0;
}

static int encoding_selected(const int32_t *model, size_t model_len,
                             int variable, int *found) {
  if (variable <= 0 || (size_t)variable > model_len) {
    *found = 0;
    return -1;
  }
  *found = model[variable - 1] > 0;
  return 0;
}

static int encoding_decode(Encoding *e, CsMultiWitness *out) {
  size_t model_len = 0;
  const int32_t *model = cf_model(e->solver, &model_len);
  size_t i, j;
  memset(out, 0, sizeof(*out));
  if (!model) return enc_fail(e, -1, "SAT model is missing a multi-output selector");
  for (i = 0; i < e->gate_count; ++i) {
    int chosen = 0;
    CsMultiGate value;
    memset(&value, 0, sizeof(value));
    for (j = 0; j < e->gates[i].len; ++j) {
      int found = 0;
      if (encoding_selected(model, model_len,
                            e->gates[i].data[j].variable, &found) != 0 ||
          found) {
        if (found) {
          value = e->gates[i].data[j].value;
          chosen = 1;
          break;
        }
        cs_multi_witness_clear(out);
        return enc_fail(
            e, -1, "SAT model is missing a multi-output selector");
      }
    }
    if (!chosen) {
      cs_multi_witness_clear(out);
      return enc_fail(e, -1, "SAT model is missing a multi-output selector");
    }
    if (witness_push_gate(out, value.left, value.right) != 0) {
      cs_multi_witness_clear(out);
      return enc_fail(e, -2, "out of memory");
    }
  }
  for (i = 0; i < e->output_count; ++i) {
    int chosen = 0;
    int value = 0;
    for (j = 0; j < e->outputs[i].len; ++j) {
      int found = 0;
      if (encoding_selected(model, model_len,
                            e->outputs[i].data[j].variable, &found) != 0 ||
          found) {
        if (found) {
          value = e->outputs[i].data[j].value;
          chosen = 1;
          break;
        }
        cs_multi_witness_clear(out);
        return enc_fail(
            e, -1, "SAT model is missing a multi-output selector");
      }
    }
    if (!chosen) {
      cs_multi_witness_clear(out);
      return enc_fail(e, -1, "SAT model is missing a multi-output selector");
    }
    if (witness_push_output(out, value) != 0) {
      cs_multi_witness_clear(out);
      return enc_fail(e, -2, "out of memory");
    }
  }
  return 0;
}

/* ------------------------------------------------------------------ */
/* verify_multi + synthesize_multi                                    */
/* ------------------------------------------------------------------ */

int cs_verify_multi(int inputs, const CsMultiTarget *targets,
                    size_t target_count, int basis,
                    const CsMultiWitness *witness) {
  uint64_t full;
  uint64_t *values = NULL;
  size_t value_len = 0, i;
  int axis, ok = 0;
  if (!witness || !valid_targets(inputs, targets, target_count) ||
      target_count != witness->output_count)
    return 0;
  full = table_mask(inputs);
  values = (uint64_t *)malloc(
      sizeof(uint64_t) * (size_t)(2 + inputs + witness->gate_count));
  if (!values) return 0;
  values[value_len++] = 0;
  values[value_len++] = 0;
  for (axis = 0; axis < inputs; ++axis)
    values[value_len++] = input_table(inputs, axis);
  for (i = 0; i < witness->gate_count; ++i) {
    const CsMultiGate *gate = &witness->gates[i];
    const int count = (int)value_len - 1;
    uint64_t left;
    if (!valid_wire(gate->left, count, basis)) goto done;
    left = read_wire_table(values, gate->left, full);
    if (gate->right == 0) {
      if (basis != CS_MULTI_COUNTED_NOT) goto done;
      values[value_len++] = left ^ full;
    } else {
      if (!valid_wire(gate->right, count, basis)) goto done;
      values[value_len++] =
          left & read_wire_table(values, gate->right, full);
    }
  }
  for (i = 0; i < target_count; ++i) {
    const int wire = witness->outputs[i];
    if (!valid_wire(wire, (int)value_len - 1, basis) ||
        ((read_wire_table(values, wire, full) ^ targets[i].truth) &
         targets[i].care))
      goto done;
  }
  ok = 1;
done:
  free(values);
  return ok;
}

int cs_synthesize_multi(int inputs, const CsMultiTarget *targets,
                        size_t target_count, int basis, int max_gates,
                        uint64_t conflict_limit,
                        int component_support_bound,
                        int quadratic_profile_bound, CsMultiResult *out,
                        char *err, size_t err_cap) {
  CsMultiWitness upper;
  int budget;
  if (!out) return set_err(err, err_cap, kInvalidMsg);
  memset(out, 0, sizeof(*out));
  memset(&upper, 0, sizeof(upper));
  if (!valid_targets(inputs, targets, target_count) || max_gates < 0 ||
      (basis != CS_MULTI_FREE_COMPLEMENT &&
       basis != CS_MULTI_COUNTED_NOT))
    return set_err(err, err_cap, kInvalidMsg);
  if (construct_multi(inputs, targets, target_count, basis, &upper) != 0)
    return set_err_oom(err, err_cap);
  if (!cs_verify_multi(inputs, targets, target_count, basis, &upper)) {
    cs_multi_witness_clear(&upper);
    return set_err(err, err_cap,
                   "joint constructive witness failed simulation");
  }
  {
    int rc = compute_output_lower_bound(inputs, targets, target_count, basis,
                                        component_support_bound,
                                        quadratic_profile_bound,
                                        &out->lower_bound, err, err_cap);
    if (rc != 0) {
      cs_multi_witness_clear(&upper);
      return rc;
    }
  }
  out->initial_lower_bound = out->lower_bound;
  for (budget = out->lower_bound; budget <= max_gates; ++budget) {
    Encoding encoding;
    int rc, status;
    if ((size_t)budget == upper.gate_count) {
      out->status = CS_MULTI_SAT;
      out->witness = upper;
      memset(&upper, 0, sizeof(upper));
      return 0;
    }
    rc = encoding_init(&encoding, inputs, basis, budget, targets,
                       target_count);
    if (rc != 0) {
      int failed_rc = encoding.failed ? encoding.failed : rc;
      char msg[256];
      snprintf(msg, sizeof(msg), "%s",
               encoding.errmsg[0] ? encoding.errmsg : "out of memory");
      encoding_free(&encoding);
      cs_multi_witness_clear(&upper);
      if (failed_rc == -2) return set_err_oom(err, err_cap);
      return set_err(err, err_cap, msg);
    }
    out->sat_calls += 1;
    cf_set_limits(encoding.solver, conflict_limit, 0);
    {
      int solve_result = encoding.solver ? cf_solve(encoding.solver) : -2;
      if (solve_result == CF_RESULT_SAT) {
        status = CS_MULTI_SAT;
      } else if (solve_result == CF_RESULT_UNSAT) {
        status = CS_MULTI_UNSAT;
      } else if (solve_result == CF_RESULT_UNKNOWN) {
        status = CS_MULTI_UNKNOWN;
      } else {
        status = CS_MULTI_UNKNOWN;
        enc_fail(&encoding, -2, "out of memory");
      }
    }
    out->conflicts += encoding.solver->stats.conflicts;
    out->status = status;
    if (encoding.failed) {
      int failed_rc = encoding.failed;
      char msg[256];
      snprintf(msg, sizeof(msg), "%s",
               encoding.errmsg[0] ? encoding.errmsg : "out of memory");
      encoding_free(&encoding);
      cs_multi_witness_clear(&upper);
      if (failed_rc == -2) return set_err_oom(err, err_cap);
      return set_err(err, err_cap, msg);
    }
    if (status == CS_MULTI_UNKNOWN) {
      encoding_free(&encoding);
      cs_multi_witness_clear(&upper);
      return 0;
    }
    if (status == CS_MULTI_SAT) {
      CsMultiWitness witness;
      rc = encoding_decode(&encoding, &witness);
      if (rc != 0) {
        int failed_rc = encoding.failed ? encoding.failed : rc;
        char msg[256];
        snprintf(msg, sizeof(msg), "%s",
                 encoding.errmsg[0] ? encoding.errmsg : "out of memory");
        encoding_free(&encoding);
        cs_multi_witness_clear(&upper);
        if (failed_rc == -2) return set_err_oom(err, err_cap);
        return set_err(err, err_cap, msg);
      }
      encoding_free(&encoding);
      if (prune_dead(inputs, &witness) != 0) {
        cs_multi_witness_clear(&witness);
        cs_multi_witness_clear(&upper);
        return set_err_oom(err, err_cap);
      }
      if (!cs_verify_multi(inputs, targets, target_count, basis, &witness) ||
          witness.gate_count != (size_t)budget) {
        cs_multi_witness_clear(&witness);
        cs_multi_witness_clear(&upper);
        return set_err(
            err, err_cap,
            "multi-output SAT model failed minimum witness validation");
      }
      out->witness = witness;
      cs_multi_witness_clear(&upper);
      return 0;
    }
    encoding_free(&encoding);
    out->lower_bound += 1;
  }
  out->status = CS_MULTI_UNSAT;
  cs_multi_witness_clear(&upper);
  return 0;
}
