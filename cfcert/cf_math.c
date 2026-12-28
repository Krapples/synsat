/* cf_math.c - mechanical C port of certificates/math_certificate.cpp.
 * The C++ frontier enumerations for the small (<=3 inputs) and small4
 * (4 inputs) floors are transliterated with an open-addressing set of
 * packed circuit states; observable verdicts and rejection messages are
 * unchanged. Minima tables are computed lazily once, mirroring the C++
 * function-local statics (single-threaded process model, as elsewhere
 * in cfcert/csynth). */
#include "cf_math.h"

#include <ctype.h>
#include <limits.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

static int math_fail(char *err, size_t err_cap, const char *fmt, ...) {
  if (err != NULL && err_cap > 0) {
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(err, err_cap, fmt, ap);
    va_end(ap);
  }
  return -1;
}

static int target_equal(CfMathTarget a, CfMathTarget b) {
  return a.inputs == b.inputs && a.truth == b.truth && a.care == b.care;
}

static int target_agrees(CfMathTarget t, uint64_t signal) {
  return (signal & t.care) == t.truth;
}

static int target_constant(CfMathTarget t) {
  return t.truth == 0 || t.truth == t.care;
}

static int target_zero_gate(CfMathTarget t) {
  int i;
  if (target_constant(t)) return 1;
  for (i = 0; i < t.inputs; ++i) {
    uint64_t column = 0;
    int row;
    for (row = 0; row < (1 << t.inputs); ++row)
      if (row & (1 << i)) column |= UINT64_C(1) << row;
    if (target_agrees(t, column) || target_agrees(t, ~column)) return 1;
  }
  return 0;
}

static CfMathTarget target_cofactor(CfMathTarget t, int input, int value) {
  CfMathTarget sub;
  int next = 0;
  int row;
  sub.inputs = t.inputs - 1;
  sub.truth = 0;
  sub.care = 0;
  for (row = 0; row < (1 << t.inputs); ++row) {
    if (((row >> input) & 1) != value) continue;
    sub.truth |= ((t.truth >> row) & 1) << next;
    sub.care |= ((t.care >> row) & 1) << next;
    ++next;
  }
  return sub;
}

static int popcount_unsigned(unsigned mask) {
  int count = 0;
  for (; mask; mask &= mask - 1) ++count;
  return count;
}

static int verifies_read_set(CfMathTarget t, int readers) {
  const int rows = 1 << t.inputs;
  int differences[64 * 64];
  size_t ndiff = 0;
  int a, b, kept;
  size_t d;
  if (readers < 1) return 0;
  for (a = 0; a < rows; ++a) {
    if (!((t.truth >> a) & 1)) continue;
    for (b = 0; b < rows; ++b)
      if (((t.care ^ t.truth) >> b) & 1) differences[ndiff++] = a ^ b;
  }
  /* Any smaller separating set can be padded to readers-1 variables. */
  for (kept = 0; kept < rows; ++kept) {
    int separated = 1;
    if (popcount_unsigned((unsigned)kept) != readers - 1) continue;
    for (d = 0; d < ndiff; ++d) {
      if (((unsigned)kept & (unsigned)differences[d]) == 0) {
        separated = 0;
        break;
      }
    }
    if (separated) return 0;
  }
  return 1;
}

/* ---------- packed-state set for the frontier enumerations ---------- */

typedef struct {
  uint64_t *vals;
  size_t len;
  size_t cap;
  uint64_t *table;
  unsigned char *used;
  size_t tcap;
  int oom;
} U64Set;

static uint64_t u64_hash(uint64_t x) {
  x ^= x >> 33;
  x *= UINT64_C(0xff51afd7ed558ccd);
  x ^= x >> 33;
  x *= UINT64_C(0xc4ceb9fe1a85ec53);
  x ^= x >> 33;
  return x;
}

static void u64set_init(U64Set *s) {
  memset(s, 0, sizeof(*s));
  s->tcap = 1024;
  s->table = (uint64_t *)calloc(s->tcap, sizeof(uint64_t));
  s->used = (unsigned char *)calloc(s->tcap, sizeof(unsigned char));
  if (!s->table || !s->used) s->oom = 1;
}

static void u64set_free(U64Set *s) {
  free(s->vals);
  free(s->table);
  free(s->used);
  memset(s, 0, sizeof(*s));
}

static int u64set_contains(const U64Set *s, uint64_t v) {
  size_t mask, idx;
  if (!s->table) return 0;
  mask = s->tcap - 1;
  idx = (size_t)u64_hash(v) & mask;
  while (s->used[idx]) {
    if (s->table[idx] == v) return 1;
    idx = (idx + 1) & mask;
  }
  return 0;
}

static void u64set_grow_table(U64Set *s) {
  uint64_t *old_table = s->table;
  unsigned char *old_used = s->used;
  size_t old_cap = s->tcap;
  size_t i;
  s->tcap = old_cap * 2;
  s->table = (uint64_t *)calloc(s->tcap, sizeof(uint64_t));
  s->used = (unsigned char *)calloc(s->tcap, sizeof(unsigned char));
  if (!s->table || !s->used) {
    free(s->table);
    free(s->used);
    s->table = old_table;
    s->used = old_used;
    s->tcap = old_cap;
    s->oom = 1;
    return;
  }
  for (i = 0; i < s->len; ++i) {
    const uint64_t v = s->vals[i];
    size_t mask = s->tcap - 1;
    size_t idx = (size_t)u64_hash(v) & mask;
    while (s->used[idx]) idx = (idx + 1) & mask;
    s->used[idx] = 1;
    s->table[idx] = v;
  }
  free(old_table);
  free(old_used);
}

static void u64set_insert(U64Set *s, uint64_t v) {
  size_t mask, idx;
  if (s->oom) return;
  if (u64set_contains(s, v)) return;
  if ((s->len + 1) * 10 > s->tcap * 7) {
    u64set_grow_table(s);
    if (s->oom) return;
  }
  if (s->len == s->cap) {
    size_t cap = s->cap ? s->cap * 2 : 256;
    uint64_t *next = (uint64_t *)realloc(s->vals, cap * sizeof(uint64_t));
    if (!next) {
      s->oom = 1;
      return;
    }
    s->vals = next;
    s->cap = cap;
  }
  mask = s->tcap - 1;
  idx = (size_t)u64_hash(v) & mask;
  while (s->used[idx]) idx = (idx + 1) & mask;
  s->used[idx] = 1;
  s->table[idx] = v;
  s->vals[s->len++] = v;
}

/* ---------- three-input small minima (frontier enumeration) ---------- */

enum {
  CF_THREE_MASK = 0xff,
  CF_SIGNAL_COUNT = 128,
  CF_SIGNAL_BITS = 7,
  CF_SMALL_MAX_GATES = 6
};

static unsigned cf_signal_id(unsigned table) {
  return ((table & 1u) ? (table ^ (unsigned)CF_THREE_MASK) : table) >> 1;
}

static int cf_small_cache[CF_SIGNAL_COUNT];
static int cf_small_ready = 0;

static int compute_small_minima(int out[CF_SIGNAL_COUNT]) {
  const unsigned inputs[3] = {cf_signal_id(0xaa), cf_signal_id(0xcc),
                              cf_signal_id(0xf0)};
  /* combine[a][b]: 128-bit candidate mask, two words. */
  uint64_t *combine =
      (uint64_t *)calloc((size_t)CF_SIGNAL_COUNT * CF_SIGNAL_COUNT * 2,
                         sizeof(uint64_t));
  int minima[CF_SIGNAL_COUNT];
  U64Set frontier;
  U64Set next;
  unsigned missing;
  int gates, i;
  if (!combine) return -1;
  for (i = 1; i < CF_SIGNAL_COUNT; ++i) {
    int j;
    for (j = 1; j < CF_SIGNAL_COUNT; ++j) {
      unsigned lhs_pair[2], rhs_pair[2];
      int li, ri;
      lhs_pair[0] = (unsigned)i << 1;
      lhs_pair[1] = lhs_pair[0] ^ (unsigned)CF_THREE_MASK;
      rhs_pair[0] = (unsigned)j << 1;
      rhs_pair[1] = rhs_pair[0] ^ (unsigned)CF_THREE_MASK;
      for (li = 0; li < 2; ++li)
        for (ri = 0; ri < 2; ++ri) {
          const unsigned id = cf_signal_id(lhs_pair[li] & rhs_pair[ri]);
          combine[((size_t)i * CF_SIGNAL_COUNT + (size_t)j) * 2 +
                  (id >> 6)] |= UINT64_C(1) << (id & 63);
        }
      combine[((size_t)j * CF_SIGNAL_COUNT + (size_t)i) * 2 + 0] =
          combine[((size_t)i * CF_SIGNAL_COUNT + (size_t)j) * 2 + 0];
      combine[((size_t)j * CF_SIGNAL_COUNT + (size_t)i) * 2 + 1] =
          combine[((size_t)i * CF_SIGNAL_COUNT + (size_t)j) * 2 + 1];
    }
  }
  for (i = 0; i < CF_SIGNAL_COUNT; ++i) minima[i] = CF_SMALL_MAX_GATES + 1;
  minima[0] = 0;
  for (i = 0; i < 3; ++i) minima[inputs[i]] = 0;
  missing = (unsigned)CF_SIGNAL_COUNT - 1u - 3u;

  /* A minimum circuit can bypass constant gates and gates whose signals
   * are already present up to complement. Its future extensions depend
   * only on the available signals, regardless of how sharing produced
   * them. A state packs the sorted IDs of the internal signals, seven
   * bits each. */
  u64set_init(&frontier);
  u64set_insert(&frontier, 0);
  if (frontier.oom) {
    free(combine);
    u64set_free(&frontier);
    return -1;
  }
  for (gates = 1; gates <= CF_SMALL_MAX_GATES; ++gates) {
    const int wires = 3 + gates - 1;
    size_t si;
    u64set_init(&next);
    for (si = 0; si < frontier.len; ++si) {
      const uint64_t state = frontier.vals[si];
      unsigned signal[3 + CF_SMALL_MAX_GATES - 1];
      uint64_t cand[2] = {0, 0};
      int a, b, id;
      for (i = 0; i < 3; ++i) signal[i] = inputs[i];
      for (i = 3; i < wires; ++i)
        signal[i] =
            (unsigned)((state >> (CF_SIGNAL_BITS * (i - 3))) & 127u);
      for (a = 1; a < wires; ++a)
        for (b = 0; b < a; ++b) {
          const size_t base =
              ((size_t)signal[a] * CF_SIGNAL_COUNT + signal[b]) * 2;
          cand[0] |= combine[base];
          cand[1] |= combine[base + 1];
        }
      cand[0] &= ~(UINT64_C(1) << 0);
      for (i = 0; i < wires; ++i)
        cand[signal[i] >> 6] &= ~(UINT64_C(1) << (signal[i] & 63));
      for (id = 1; id < CF_SIGNAL_COUNT; ++id) {
        int slot, shift;
        uint64_t mask;
        if (!((cand[id >> 6] >> (id & 63)) & 1)) continue;
        if (minima[id] > gates) {
          minima[id] = gates;
          if (--missing == 0) {
            memcpy(out, minima, sizeof(minima));
            free(combine);
            u64set_free(&frontier);
            u64set_free(&next);
            return 0;
          }
        }
        if (gates == CF_SMALL_MAX_GATES) continue;
        slot = wires;
        for (i = 3; i < wires; ++i) {
          if (signal[i] >= (unsigned)id) {
            slot = i;
            break;
          }
        }
        shift = CF_SIGNAL_BITS * (slot - 3);
        mask = (shift == 0) ? UINT64_C(0) : ((UINT64_C(1) << shift) - 1);
        u64set_insert(&next,
                      (state & mask) |
                          ((uint64_t)(unsigned)id << shift) |
                          ((state & ~mask) << CF_SIGNAL_BITS));
      }
      if (next.oom) {
        free(combine);
        u64set_free(&frontier);
        u64set_free(&next);
        return -1;
      }
    }
    u64set_free(&frontier);
    frontier = next;
  }
  memcpy(out, minima, sizeof(minima));
  free(combine);
  u64set_free(&frontier);
  return 0;
}

static int small_minima_cached(int out[CF_SIGNAL_COUNT]) {
  if (cf_small_ready) {
    memcpy(out, cf_small_cache, sizeof(cf_small_cache));
    return 0;
  }
  if (compute_small_minima(cf_small_cache) != 0) return -1;
  cf_small_ready = 1;
  memcpy(out, cf_small_cache, sizeof(cf_small_cache));
  return 0;
}

/* Exact minimum over completions for at most three inputs, capped at
 * CF_SMALL_MAX_GATES + 1. Returns 0 and fills *out, or -1 on OOM. */
static int small_minimum(CfMathTarget t, int *out) {
  unsigned truth = 0, care = 0;
  unsigned row;
  int minima[CF_SIGNAL_COUNT];
  int best = CF_SMALL_MAX_GATES + 1;
  unsigned free_bits, fill;
  if (small_minima_cached(minima) != 0) return -1;
  /* Lift a smaller target by adding dummy inputs. Conversely fixing
   * those inputs in any realizing AIG cannot increase its gate count. */
  for (row = 0; row < 8; ++row) {
    const unsigned original = row & ((1u << t.inputs) - 1u);
    truth |= (unsigned)((t.truth >> original) & 1) << row;
    care |= (unsigned)((t.care >> original) & 1) << row;
  }
  free_bits = (unsigned)CF_THREE_MASK ^ care;
  for (fill = free_bits;; fill = (fill - 1) & free_bits) {
    const int v = minima[cf_signal_id(truth | fill)];
    if (v < best) best = v;
    if (fill == 0 || best == 0) break;
  }
  *out = best;
  return 0;
}

/* ---------- four-input minima (frontier enumeration) ---------- */

enum { CF_FOUR_MASK = 0xffff, CF_FOUR_MAX_GATES = CF_CERTIFIED_FOUR_INPUT_CAP - 1 };

static uint8_t cf_four_cache[32768];
static int cf_four_ready = 0;

static void four_add(U64Set *next, uint8_t *minimum, const unsigned *values,
                     int wires, int gates, uint64_t state, unsigned value) {
  size_t lower_index;
  int i;
  if (value & 1u) value ^= (unsigned)CF_FOUR_MASK;
  lower_index = value >> 1;
  if (gates < minimum[lower_index])
    minimum[lower_index] = (uint8_t)gates;
  if (gates == CF_FOUR_MAX_GATES || value == 0) return;
  for (i = 0; i < wires; ++i)
    if (values[i] == value) return;
  /* Each state records its sorted set of nonconstant, non-primary
   * signals. Available truth tables suffice for every later AND. In a
   * minimum AIG, a gate coinciding with an available signal up to phase
   * can be bypassed. */
  {
    int slot = wires;
    int shift;
    uint64_t prefix;
    for (i = 4; i < wires; ++i) {
      if (values[i] >= value) {
        slot = i;
        break;
      }
    }
    shift = 16 * (slot - 4);
    prefix = (shift == 0) ? UINT64_C(0) : ((UINT64_C(1) << shift) - 1);
    u64set_insert(next, (state & prefix) | ((uint64_t)value << shift) |
                            ((state & ~prefix) << 16));
  }
}

static int compute_four_minima(uint8_t out_minimum[32768]) {
  const unsigned primary[4] = {0xaaaa, 0xcccc, 0xf0f0, 0xff00};
  U64Set frontier;
  int gates, i;
  memset(out_minimum, CF_CERTIFIED_FOUR_INPUT_CAP, 32768);
  out_minimum[0] = 0;
  for (i = 0; i < 4; ++i) out_minimum[primary[i] >> 1] = 0;
  u64set_init(&frontier);
  u64set_insert(&frontier, 0);
  if (frontier.oom) return -1;
  for (gates = 1; gates <= CF_FOUR_MAX_GATES; ++gates) {
    const int wires = 4 + gates - 1;
    U64Set next;
    size_t si;
    u64set_init(&next);
    for (si = 0; si < frontier.len; ++si) {
      const uint64_t state = frontier.vals[si];
      unsigned values[4 + CF_FOUR_MAX_GATES - 1];
      int a, b;
      for (i = 0; i < 4; ++i) values[i] = primary[i];
      for (i = 4; i < wires; ++i)
        values[i] = (unsigned)((state >> (16 * (i - 4))) & 0xffffu);
      for (a = 1; a < wires; ++a)
        for (b = 0; b < a; ++b) {
          const unsigned x = values[a], y = values[b];
          four_add(&next, out_minimum, values, wires, gates, state, x & y);
          four_add(&next, out_minimum, values, wires, gates, state,
                   (x ^ (unsigned)CF_FOUR_MASK) & y);
          four_add(&next, out_minimum, values, wires, gates, state,
                   x & (y ^ (unsigned)CF_FOUR_MASK));
          four_add(&next, out_minimum, values, wires, gates, state,
                   (x ^ (unsigned)CF_FOUR_MASK) &
                       (y ^ (unsigned)CF_FOUR_MASK));
        }
      if (next.oom) {
        u64set_free(&frontier);
        u64set_free(&next);
        return -1;
      }
    }
    u64set_free(&frontier);
    frontier = next;
  }
  u64set_free(&frontier);
  return 0;
}

static int four_minima_cached(const uint8_t **out) {
  if (!cf_four_ready) {
    if (compute_four_minima(cf_four_cache) != 0) return -1;
    cf_four_ready = 1;
  }
  *out = cf_four_cache;
  return 0;
}

static int independent_four_internal(CfMathTarget t, char *err,
                                     size_t err_cap) {
  const uint8_t *minima;
  unsigned truth, free_bits, fill;
  int best = CF_CERTIFIED_FOUR_INPUT_CAP;
  if (t.inputs != 4 ||
      (t.care & ~(uint64_t)(unsigned)CF_FOUR_MASK) != 0 ||
      (t.truth & ~t.care) != 0)
    return math_fail(err, err_cap, "invalid four-input enumeration target");
  if (four_minima_cached(&minima) != 0)
    return math_fail(err, err_cap,
                     "out of memory computing four-input enumeration");
  truth = (unsigned)t.truth;
  free_bits = (unsigned)CF_FOUR_MASK ^ (unsigned)t.care;
  for (fill = free_bits;; fill = (fill - 1) & free_bits) {
    unsigned table = truth | fill;
    int v;
    if (table & 1u) table ^= (unsigned)CF_FOUR_MASK;
    v = minima[table >> 1];
    if (v < best) best = v;
    if (fill == 0 || best == 0) break;
  }
  return best;
}

/* ---------- public target helpers ---------- */

int cf_pack_math_target(int n, const uint8_t *truth, const uint8_t *care,
                        size_t rows, CfMathTarget *out) {
  size_t row;
  if (n < 0 || n > 6) return -1;
  if (!truth || !care || !out) return -1;
  if (rows != (size_t)(1u << n)) return -1;
  out->inputs = n;
  out->truth = 0;
  out->care = 0;
  for (row = 0; row < rows; ++row) {
    if (truth[row] > 1 || care[row] > 1) return -1;
    if (!care[row]) continue;
    out->care |= UINT64_C(1) << row;
    out->truth |= (uint64_t)truth[row] << row;
  }
  return 0;
}

int cf_independent_four_input_lower_bound(CfMathTarget target) {
  char err[96];
  return independent_four_internal(target, err, sizeof(err));
}

int cf_checked_first_gate_floor(CfMathTarget target, int first, int second,
                                int operation,
                                const CfMathBound first_restrictions[2],
                                const CfMathBound second_restrictions[2]) {
  int floor = 1;
  int pin;
  if (target.inputs < 2 || target.inputs > 6 || first < 0 ||
      first >= second || second >= target.inputs ||
      (operation != 2 && operation != 4 && operation != 8 &&
       operation != 14))
    return -1;
  if (!first_restrictions || !second_restrictions) return -1;
  for (pin = 0; pin < 2; ++pin) {
    const int axis = pin == 0 ? first : second;
    const CfMathBound *bounds = pin == 0 ? first_restrictions
                                         : second_restrictions;
    int value;
    for (value = 0; value < 2; ++value) {
      const CfMathBound bound = bounds[value];
      int row, other_row;
      int controlling;
      int removed;
      if (!target_equal(bound.target, target_cofactor(target, axis, value)))
        return -1;
      row = value << pin;
      other_row = row | (1 << (1 - pin));
      controlling =
          ((operation >> row) & 1) == ((operation >> other_row) & 1);
      /* Fixing either pin makes the gate unary or constant. When it
       * becomes constant and the target is nonconstant, it cannot be
       * the output and at least one of its readers simplifies too. */
      removed = (controlling && !target_constant(bound.target)) ? 2 : 1;
      if (removed + bound.lower > floor) floor = removed + bound.lower;
    }
  }
  return floor;
}

/* ---------- certificate parser ---------- */

typedef struct {
  const char *p;
  const char *end;
} CfCursor;

static int cursor_token(CfCursor *c, const char **tok, size_t *tok_len) {
  const char *start;
  while (c->p < c->end && isspace((unsigned char)*c->p)) ++c->p;
  if (c->p >= c->end) return 0;
  start = c->p;
  while (c->p < c->end && !isspace((unsigned char)*c->p)) ++c->p;
  *tok = start;
  *tok_len = (size_t)(c->p - start);
  return 1;
}

static int token_is(const char *tok, size_t len, const char *word) {
  const size_t n = strlen(word);
  return len == n && memcmp(tok, word, n) == 0;
}

static int parse_u64_token(const char *tok, size_t len, uint64_t *out) {
  uint64_t value = 0;
  size_t i;
  if (len == 0) return -1;
  for (i = 0; i < len; ++i) {
    const unsigned char ch = (unsigned char)tok[i];
    unsigned digit;
    if (ch < '0' || ch > '9') return -1;
    digit = (unsigned)(ch - '0');
    if (value > (UINT64_MAX - digit) / 10) return -1;
    value = value * 10 + digit;
  }
  *out = value;
  return 0;
}

static int cursor_number(CfCursor *c, uint64_t *out, char *err,
                         size_t err_cap) {
  const char *tok;
  size_t len;
  if (!cursor_token(c, &tok, &len))
    return math_fail(err, err_cap, "missing certificate field");
  if (parse_u64_token(tok, len, out) != 0)
    return math_fail(err, err_cap, "invalid unsigned certificate field");
  return 0;
}

static int cursor_bounded(CfCursor *c, unsigned max_value, unsigned *out,
                          char *err, size_t err_cap) {
  uint64_t value;
  if (cursor_number(c, &value, err, err_cap) != 0) return -1;
  if (value > max_value)
    return math_fail(err, err_cap, "certificate field out of range");
  *out = (unsigned)value;
  return 0;
}

static int cursor_premise(CfCursor *c, const CfMathBound *nodes,
                          size_t n_nodes, size_t *index_out, char *err,
                          size_t err_cap) {
  uint64_t id;
  if (cursor_number(c, &id, err, err_cap) != 0) return -1;
  if (id >= (uint64_t)n_nodes)
    return math_fail(err, err_cap, "reference must name an earlier node");
  *index_out = (size_t)id;
  (void)nodes;
  return 0;
}

static int infer_rule(CfCursor *c, CfMathTarget t,
                      const CfMathBound *nodes, size_t n_nodes, char *err,
                      size_t err_cap) {
  const char *rule_tok;
  size_t rule_len;
  if (!cursor_token(c, &rule_tok, &rule_len))
    return math_fail(err, err_cap, "missing certificate field");

  if (token_is(rule_tok, rule_len, "trivial")) return 0;

  if (token_is(rule_tok, rule_len, "nonliteral")) {
    if (target_zero_gate(t))
      return math_fail(err, err_cap, "a zero-gate completion exists");
    return 1;
  }

  if (token_is(rule_tok, rule_len, "read")) {
    unsigned k = 0;
    if (cursor_bounded(c, (unsigned)t.inputs, &k, err, err_cap) != 0)
      return -1;
    if (k < 2 || !verifies_read_set(t, (int)k))
      return math_fail(err, err_cap, "claimed read-set floor fails");
    /* A connected fanin-two cone with k distinct inputs needs >= k-1
     * gates. */
    return (int)k - 1;
  }

  if (token_is(rule_tok, rule_len, "small")) {
    unsigned k = 0;
    int minimum;
    if (cursor_bounded(c, (unsigned)CF_SMALL_MAX_GATES, &k, err, err_cap) != 0)
      return -1;
    if (t.inputs > 3 || k == 0)
      return math_fail(err, err_cap, "claimed small-function floor fails");
    if (small_minimum(t, &minimum) != 0)
      return math_fail(err, err_cap,
                       "out of memory computing small-function minima");
    if (minimum < (int)k)
      return math_fail(err, err_cap, "claimed small-function floor fails");
    return (int)k;
  }

  if (token_is(rule_tok, rule_len, "small4")) {
    unsigned k = 0;
    int floor;
    if (cursor_bounded(c, (unsigned)CF_CERTIFIED_FOUR_INPUT_CAP, &k, err,
                       err_cap) != 0)
      return -1;
    if (k == 0)
      return math_fail(err, err_cap,
                       "claimed four-input enumeration floor fails");
    floor = independent_four_internal(t, err, err_cap);
    if (floor < 0) return -1;
    if (floor < (int)k)
      return math_fail(err, err_cap,
                       "claimed four-input enumeration floor fails");
    return (int)k;
  }

  if (token_is(rule_tok, rule_len, "max")) {
    size_t li = 0, ri = 0;
    CfMathBound left, right;
    if (cursor_premise(c, nodes, n_nodes, &li, err, err_cap) != 0) return -1;
    if (cursor_premise(c, nodes, n_nodes, &ri, err, err_cap) != 0) return -1;
    left = nodes[li];
    right = nodes[ri];
    if (!target_equal(t, left.target) || !target_equal(t, right.target))
      return math_fail(err, err_cap,
                       "composition premises have different targets");
    return left.lower > right.lower ? left.lower : right.lower;
  }

  if (token_is(rule_tok, rule_len, "npn")) {
    size_t si = 0;
    CfMathBound source;
    unsigned permutation[6];
    unsigned used = 0;
    unsigned phase = 0, complement = 0, row;
    int i;
    if (cursor_premise(c, nodes, n_nodes, &si, err, err_cap) != 0) return -1;
    source = nodes[si];
    if (source.target.inputs != t.inputs)
      return math_fail(err, err_cap,
                       "NPN premise has a different input count");
    for (i = 0; i < t.inputs; ++i) {
      unsigned bit;
      if (cursor_bounded(c, (unsigned)(t.inputs - 1), &permutation[i], err,
                         err_cap) != 0)
        return -1;
      bit = 1u << permutation[i];
      if (used & bit)
        return math_fail(err, err_cap, "NPN axes must be a permutation");
      used |= bit;
    }
    if (cursor_bounded(c, (1u << t.inputs) - 1u, &phase, err, err_cap) != 0)
      return -1;
    if (cursor_bounded(c, 1, &complement, err, err_cap) != 0) return -1;
    for (row = 0; row < (1u << t.inputs); ++row) {
      unsigned mapped = phase;
      uint64_t cared;
      for (i = 0; i < t.inputs; ++i)
        mapped ^= ((row >> i) & 1u) << permutation[i];
      cared = (t.care >> row) & 1;
      if (cared != ((source.target.care >> mapped) & 1) ||
          (cared &&
           ((t.truth >> row) & 1) !=
               (((source.target.truth >> mapped) & 1) ^ complement)))
        return math_fail(err, err_cap,
                         "NPN transform does not match the target");
    }
    /* This bijection and its inverse only rename inputs and complement
     * input/output edges, so they preserve the minimum counted gate
     * size. */
    return source.lower;
  }

  if (!token_is(rule_tok, rule_len, "eliminate") &&
      !token_is(rule_tok, rule_len, "fanout"))
    return math_fail(err, err_cap, "unknown certificate rule");

  {
    const int is_fanout = token_is(rule_tok, rule_len, "fanout");
    const unsigned last = (1u << t.inputs) - 1u;
    unsigned a = 0, b = 0;
    uint64_t endpoints;
    int least = INT_MAX;
    int i;
    if (target_zero_gate(t))
      return math_fail(err, err_cap,
                       "elimination needs a positive gate count");
    if (cursor_bounded(c, last, &a, err, err_cap) != 0) return -1;
    if (cursor_bounded(c, last, &b, err, err_cap) != 0) return -1;
    endpoints = (UINT64_C(1) << a) | (UINT64_C(1) << b);
    if (a == b || (t.care & endpoints) != endpoints ||
        ((t.truth >> a) & 1) == ((t.truth >> b) & 1))
      return math_fail(err, err_cap,
                       "elimination needs two opposite cared rows");
    for (i = 0; i < t.inputs; ++i) {
      size_t li = 0, hi = 0;
      CfMathBound low, high;
      int bound;
      if (!((a ^ b) & (1u << i))) continue;
      if (cursor_premise(c, nodes, n_nodes, &li, err, err_cap) != 0) return -1;
      if (cursor_premise(c, nodes, n_nodes, &hi, err, err_cap) != 0) return -1;
      low = nodes[li];
      high = nodes[hi];
      if (!target_equal(low.target, target_cofactor(t, i, 0)) ||
          !target_equal(high.target, target_cofactor(t, i, 1)))
        return math_fail(err, err_cap,
                         "restriction premise does not match its cofactor");
      bound = 1 + (low.lower > high.lower ? low.lower : high.lower);
      if (is_fanout) {
        /* A sole internal reader has a controlling value that also
         * removes its successor. A sole output reader requires a
         * constant cofactor. */
        const int control0 =
            target_constant(low.target)
                ? 1 + high.lower
                : (2 + low.lower > 1 + high.lower ? 2 + low.lower
                                                  : 1 + high.lower);
        const int control1 =
            target_constant(high.target)
                ? 1 + low.lower
                : (2 + high.lower > 1 + low.lower ? 2 + high.lower
                                                  : 1 + low.lower);
        bound = control0 < control1 ? control0 : control1;
      }
      if (bound < least) least = bound;
    }
    return least;
  }
}

static int check_core(const char *data, size_t len,
                      const CfMathTarget *expected, CfMathBound *out,
                      char *err, size_t err_cap) {
  CfMathBound *nodes = NULL;
  size_t n_nodes = 0, node_cap = 0;
  size_t pos = 0;
  int result = -1;

  if (pos >= len) {
    (void)math_fail(err, err_cap, "missing mathematical certificate header");
    return -1;
  }
  {
    size_t line_end = pos;
    size_t line_len;
    while (line_end < len && data[line_end] != '\n') ++line_end;
    line_len = line_end - pos;
    if (line_len > 0 && data[pos + line_len - 1] == '\r') --line_len;
    if (line_len != strlen("SYNSAT-AIG-BOUND-1") ||
        memcmp(data + pos, "SYNSAT-AIG-BOUND-1", line_len) != 0) {
      (void)math_fail(err, err_cap, "unknown mathematical certificate format");
      return -1;
    }
    pos = (line_end < len) ? line_end + 1 : len;
  }

  while (pos < len) {
    size_t line_begin = pos;
    size_t line_end = pos;
    CfCursor cur;
    const char *first_tok;
    size_t first_len;
    while (line_end < len && data[line_end] != '\n') ++line_end;
    pos = (line_end < len) ? line_end + 1 : len;
    cur.p = data + line_begin;
    cur.end = data + line_end;

    if (!cursor_token(&cur, &first_tok, &first_len)) {
      (void)math_fail(err, err_cap, "missing certificate field");
      goto done;
    }
    if (token_is(first_tok, first_len, "root")) {
      size_t ri = 0;
      CfMathBound root_bound;
      const char *extra_tok;
      size_t extra_len;
      size_t rest;
      if (cursor_premise(&cur, nodes, n_nodes, &ri, err, err_cap) != 0)
        goto done;
      root_bound = nodes[ri];
      if (cursor_token(&cur, &extra_tok, &extra_len)) {
        (void)math_fail(err, err_cap,
                        "unexpected data after the certificate root");
        goto done;
      }
      for (rest = pos; rest < len; ++rest) {
        if (!isspace((unsigned char)data[rest])) {
          (void)math_fail(err, err_cap,
                          "unexpected data after the certificate root");
          goto done;
        }
      }
      if (expected && !target_equal(root_bound.target, *expected)) {
        (void)math_fail(err, err_cap,
                        "certificate root does not match the synthesis target");
        goto done;
      }
      *out = root_bound;
      result = 0;
      goto done;
    }
    {
      uint64_t n_value, truth, care;
      CfMathTarget t;
      int lower;
      const char *extra_tok;
      size_t extra_len;
      if (parse_u64_token(first_tok, first_len, &n_value) != 0) {
        (void)math_fail(err, err_cap, "invalid unsigned certificate field");
        goto done;
      }
      if (cursor_number(&cur, &truth, err, err_cap) != 0) goto done;
      if (cursor_number(&cur, &care, err, err_cap) != 0) goto done;
      if (n_value > 6 || (n_value < 6 && (care >> (1u << n_value)) != 0) ||
          (truth & ~care) != 0) {
        (void)math_fail(err, err_cap, "invalid packed partial function");
        goto done;
      }
      t.inputs = (int)n_value;
      t.truth = truth;
      t.care = care;
      lower = infer_rule(&cur, t, nodes, n_nodes, err, err_cap);
      if (lower < 0) goto done;
      if (cursor_token(&cur, &extra_tok, &extra_len)) {
        (void)math_fail(err, err_cap, "extra certificate node fields");
        goto done;
      }
      if (n_nodes == node_cap) {
        const size_t cap = node_cap ? node_cap * 2 : 64;
        CfMathBound *next =
            (CfMathBound *)realloc(nodes, cap * sizeof(CfMathBound));
        if (!next) {
          (void)math_fail(err, err_cap, "out of memory");
          goto done;
        }
        nodes = next;
        node_cap = cap;
      }
      nodes[n_nodes].target = t;
      nodes[n_nodes].lower = lower;
      ++n_nodes;
    }
  }
  (void)math_fail(err, err_cap, "missing mathematical certificate root");

done:
  free(nodes);
  return result;
}

int cf_check_math_certificate_text(const char *text, size_t len,
                                   const CfMathTarget *expected,
                                   CfMathBound *out, char *err,
                                   size_t err_cap) {
  if (!out)
    return math_fail(err, err_cap, "invalid mathematical certificate arguments");
  if (!text && len > 0)
    return math_fail(err, err_cap, "invalid mathematical certificate arguments");
  if (!text) text = "";
  return check_core(text, len, expected, out, err, err_cap);
}

int cf_check_math_certificate(FILE *input, const CfMathTarget *expected,
                              CfMathBound *out, char *err, size_t err_cap) {
  char *buffer = NULL;
  size_t len = 0, cap = 0;
  int rc;
  if (!input || !out)
    return math_fail(err, err_cap, "invalid mathematical certificate arguments");
  for (;;) {
    size_t got;
    if (len + 8192 + 1 > cap) {
      const size_t next_cap = cap ? cap * 2 : 8192;
      char *next = (char *)realloc(buffer, next_cap > len + 8192 + 1
                                             ? next_cap
                                             : len + 8192 + 1);
      if (!next) {
        free(buffer);
        return math_fail(err, err_cap, "out of memory");
      }
      buffer = next;
      cap = next_cap > len + 8192 + 1 ? next_cap : len + 8192 + 1;
    }
    got = fread(buffer + len, 1, 8192, input);
    len += got;
    if (got < 8192) {
      if (ferror(input)) {
        free(buffer);
        return math_fail(err, err_cap, "cannot read mathematical certificate");
      }
      break;
    }
  }
  rc = check_core(buffer ? buffer : "", len, expected, out, err, err_cap);
  free(buffer);
  return rc;
}
