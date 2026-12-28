/* cf_competitive.c - Phase 11 part A competitive portfolio.
 * Transliterates the part-A surface of cdcl/competitive_search.cpp:
 * thread-budget admission (priority = launch order, FIFO queue with
 * slot transfer on lane exit), stop-all cancel (atomic flag +
 * cf_solver_interrupt on every lane solver, first verdict wins),
 * deadline watchdog thread, memory guard, router fingerprint/shadow,
 * detector prologue (xor verdict, feature/binary detects, 2-SAT/Horn
 * specialists) AFTER the baseline lanes launch, cascade lanes
 * (preprocessed/original/symmetry/reassigned), and the sequential
 * (non-race) path. Sharing live exchange, transform race lanes,
 * satsuma/kissat/farkas lanes and the kissat proof preference are
 * Phase 11B (see cf_competitive.h).
 *
 * Detector cancel divergence (part A): the landed xor/feature/
 * binary detectors take a plain `const bool* cancel` poll pointer,
 * which cannot safely alias the race's CfAtomicFlag under TSan, so
 * they receive NULL and rely on detector_deadline_ns only (the same
 * in-loop check points upstream uses for its deadline poll). A
 * baseline win therefore does not truncate a running detector early;
 * its result is discarded by the post-stage stop check exactly as
 * upstream discards deadline-expired results. specialize() below
 * polls the atomic stop directly, as upstream does.
 *
 * Local-search RNG divergence (part A): upstream uses std::mt19937
 * (32-bit) with a seed_seq; this port draws from cf_mt64. Local
 * search only ever returns a verified SAT model or no verdict, so
 * trajectories may differ but verdicts cannot.
 */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L /* nanosleep/sysconf under -std=c17 */
#endif
#include "cf_competitive.h"

#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#else
#include <errno.h>
#include <time.h>
#include <unistd.h>
#endif

#include "cf_memory_info.h"
#include "cf_mt64.h"
#include "cf_solver.h"
#include "cf_thread.h"
#include "cf_xor_gauss.h"
#include "cf_feature_transform.h"
#include "cf_binary_factor.h"

enum {
  CF_COMP_SPECIALIST_VAR_LIMIT = 250000,
  CF_COMP_PREPROCESS_LIT_LIMIT = 250000,
  CF_COMP_MAX_DENSE_VAR = 1 << 24,
  CF_COMP_HEADER_RESERVE_CAP = 1 << 20,
  CF_COMP_MAX_LANES = 16
};

/* Lane streams in upstream LaneStream order (worker_seed parity). */
enum {
  CF_STREAM_ORIGINAL = 0,
  CF_STREAM_FALLBACK = 1,
  CF_STREAM_PREPROCESSED = 2,
  CF_STREAM_SYMMETRY = 3,
  CF_STREAM_REASSIGNED = 4,
  CF_STREAM_ALTERNATE = 5,
  CF_STREAM_SEQBEST = 6,
  CF_STREAM_DEFAULT_CLONE = 7,
  CF_STREAM_BINARY_FACTOR = 8,
  CF_STREAM_FEATURE = 9,
  CF_STREAM_SATSUMA = 10,
  CF_STREAM_LOCAL_SEARCH = 11,
  CF_STREAM_BINARY_FACTOR_INPROCESS = 12,
  CF_STREAM_ELIMSUB = 13
};

static uint64_t cf_worker_seed(uint64_t seed, uint64_t stream) {
  uint64_t offset, sum;
  if (seed == 0) return 0;
  offset = stream * 0x9e3779b97f4a7c15ULL;
  sum = seed + offset;
  return sum < seed ? sum + 1 : sum;
}

static int32_t cf_comp_var(int32_t lit) { return lit < 0 ? -lit : lit; }

static void cf_comp_sleep_ms(unsigned ms) {
#if defined(_WIN32)
  Sleep(ms);
#else
  struct timespec req, rem;
  req.tv_sec = (time_t)(ms / 1000u);
  req.tv_nsec = (long)(ms % 1000u) * 1000000L;
  while (nanosleep(&req, &rem) != 0) {
    if (errno != EINTR) break;
    req = rem;
  }
#endif
}

unsigned cf_competitive_hardware_threads(void) {
#if defined(_WIN32)
  SYSTEM_INFO info;
  GetSystemInfo(&info);
  return (unsigned)info.dwNumberOfProcessors;
#else
  long n = sysconf(_SC_NPROCESSORS_ONLN);
  return n > 0 ? (unsigned)n : 0u;
#endif
}

size_t cf_competitive_thread_budget(int max_threads) {
  unsigned hw;
  if (max_threads > 0) return (size_t)max_threads;
  hw = cf_competitive_hardware_threads();
  return hw != 0 ? (size_t)hw : (size_t)4;
}

bool cf_competitive_valid_model(const CfCnfFormula* cnf,
                                const int32_t* model, size_t model_len,
                                int32_t variables) {
  size_t i;
  int32_t v;
  if (variables < 0 || model_len != (size_t)variables) return false;
  for (v = 0; v < variables; v++) {
    if (model[v] != v + 1 && model[v] != -(v + 1)) return false;
  }
  for (i = 0; i < cnf->len; i++) {
    size_t j;
    bool sat = false;
    for (j = 0; j < cnf->clauses[i].len; j++) {
      int32_t lit = cnf->clauses[i].data[j];
      int32_t var = cf_comp_var(lit);
      if (var >= 1 && var <= variables && model[var - 1] == lit) {
        sat = true;
        break;
      }
    }
    if (!sat) return false;
  }
  return true;
}

static bool cf_comp_small_formula(const CfCnfFormula* cnf,
                                  int32_t variables) {
  size_t literals = 0, i;
  if (variables > CF_COMP_SPECIALIST_VAR_LIMIT) return false;
  if (cnf->len > (size_t)CF_COMP_PREPROCESS_LIT_LIMIT) return false;
  for (i = 0; i < cnf->len; i++) {
    if (cnf->clauses[i].len > (size_t)CF_COMP_PREPROCESS_LIT_LIMIT - literals)
      return false;
    literals += cnf->clauses[i].len;
  }
  return true;
}

static int cf_cmp_int(const void* a, const void* b) {
  int32_t x = *(const int32_t*)a, y = *(const int32_t*)b;
  return x < y ? -1 : x > y ? 1 : 0;
}
static int cf_cmp_u64(const void* a, const void* b) {
  uint64_t x = *(const uint64_t*)a, y = *(const uint64_t*)b;
  return x < y ? -1 : x > y ? 1 : 0;
}

void cf_competitive_result_init(CfCompetitiveResult* r) {
  memset(r, 0, sizeof(*r));
  r->status = CF_RESULT_UNKNOWN;
}

void cf_competitive_result_free(CfCompetitiveResult* r) {
  CfIntVec_free(&r->model);
  free(r->lanes);
  r->lanes = NULL;
  r->lanes_len = 0;
}

/* ---------- 2-SAT / Horn specialists (upstream two_sat/horn_sat) ---------- */

typedef struct {
  int status;
  CfIntVec model;
  const char* method;
  bool oom;
} CfSpecialistResult;

static void cf_specialist_result_init(CfSpecialistResult* r) {
  r->status = CF_RESULT_UNKNOWN;
  memset(&r->model, 0, sizeof(r->model));
  r->method = "";
  r->oom = false;
}

static size_t cf_lit_index_compact(int32_t lit) {
  return (size_t)(2 * (cf_comp_var(lit) - 1) + (lit < 0));
}

/* Prefix-sum counts[0..nodes) in place into offsets[0..nodes] where
 * offsets[i] is the start of bucket i and offsets[nodes] is the total.
 * counts is consumed. */
static void cf_prefix_sum(const uint32_t* counts, size_t nodes,
                          uint32_t* offsets) {
  uint32_t run = 0;
  size_t i;
  for (i = 0; i < nodes; i++) {
    offsets[i] = run;
    run += counts[i];
  }
  offsets[nodes] = run;
}

static bool cf_two_sat(const CfCnfFormula* cnf, int32_t variables,
                       CfSpecialistResult* out) {
  size_t nodes = 2 * (size_t)(variables > 0 ? variables : 0);
  size_t cap_nodes = nodes != 0 ? nodes : 1;
  size_t i, nedges;
  uint32_t *fcount = NULL, *rcount = NULL, *foff = NULL, *roff = NULL;
  uint32_t *edges = NULL, *redges = NULL, *fcur = NULL, *rcur = NULL;
  uint8_t* seen = NULL;
  uint32_t *order = NULL, *component = NULL, *stackbuf = NULL, *iterp = NULL;
  size_t order_len = 0, stack_len = 0;
  bool ok = false;

  fcount = (uint32_t*)calloc(cap_nodes, sizeof(uint32_t));
  rcount = (uint32_t*)calloc(cap_nodes, sizeof(uint32_t));
  if (fcount == NULL || rcount == NULL) goto done;
  for (i = 0; i < cnf->len; i++) {
    const CfIntVec* cl = &cnf->clauses[i];
    size_t a, b;
    if (cl->len == 0) {
      out->status = CF_RESULT_UNSAT;
      out->method = "2-sat";
      ok = true;
      goto done;
    }
    a = cf_lit_index_compact(cl->data[0]);
    b = cf_lit_index_compact(cl->data[cl->len - 1]);
    fcount[a ^ 1]++;
    rcount[b]++;
    if (a != b) {
      fcount[b ^ 1]++;
      rcount[a]++;
    }
  }
  foff = (uint32_t*)malloc((nodes + 1) * sizeof(uint32_t));
  roff = (uint32_t*)malloc((nodes + 1) * sizeof(uint32_t));
  if (foff == NULL || roff == NULL) goto done;
  cf_prefix_sum(fcount, nodes, foff);
  cf_prefix_sum(rcount, nodes, roff);
  nedges = foff[nodes];
  edges = (uint32_t*)malloc((nedges != 0 ? nedges : 1) * sizeof(uint32_t));
  redges = (uint32_t*)malloc((nedges != 0 ? nedges : 1) * sizeof(uint32_t));
  fcur = (uint32_t*)malloc(cap_nodes * sizeof(uint32_t));
  rcur = (uint32_t*)malloc(cap_nodes * sizeof(uint32_t));
  if (edges == NULL || redges == NULL || fcur == NULL || rcur == NULL)
    goto done;
  if (nodes != 0) {
    memcpy(fcur, foff, nodes * sizeof(uint32_t));
    memcpy(rcur, roff, nodes * sizeof(uint32_t));
  }
  for (i = 0; i < cnf->len; i++) {
    const CfIntVec* cl = &cnf->clauses[i];
    size_t a = cf_lit_index_compact(cl->data[0]);
    size_t b = cf_lit_index_compact(cl->data[cl->len - 1]);
    edges[fcur[a ^ 1]++] = (uint32_t)b;
    redges[rcur[b]++] = (uint32_t)(a ^ 1);
    if (a != b) {
      edges[fcur[b ^ 1]++] = (uint32_t)a;
      redges[rcur[a]++] = (uint32_t)(b ^ 1);
    }
  }
  seen = (uint8_t*)calloc(cap_nodes, 1);
  order = (uint32_t*)malloc(cap_nodes * sizeof(uint32_t));
  stackbuf = (uint32_t*)malloc(cap_nodes * sizeof(uint32_t));
  iterp = (uint32_t*)calloc(cap_nodes, sizeof(uint32_t));
  component = (uint32_t*)malloc(cap_nodes * sizeof(uint32_t));
  if (seen == NULL || order == NULL || stackbuf == NULL || iterp == NULL ||
      component == NULL)
    goto done;
  {
    size_t start;
    for (start = 0; start < nodes; start++) {
      if (seen[start]) continue;
      seen[start] = 1;
      stack_len = 0;
      stackbuf[stack_len++] = (uint32_t)start;
      while (stack_len != 0) {
        uint32_t node = stackbuf[stack_len - 1];
        uint32_t deg = foff[node + 1] - foff[node];
        if (iterp[node] >= deg) {
          order[order_len++] = node;
          stack_len--;
        } else {
          uint32_t to = edges[foff[node] + iterp[node]++];
          if (!seen[to]) {
            seen[to] = 1;
            stackbuf[stack_len++] = to;
          }
        }
      }
    }
  }
  {
    uint32_t cur = 0;
    size_t at;
    for (at = 0; at < nodes; at++) component[at] = UINT32_MAX;
    for (at = nodes; at-- > 0;) {
      uint32_t node = order[at];
      uint32_t e;
      if (component[node] != UINT32_MAX) continue;
      stack_len = 0;
      stackbuf[stack_len++] = node;
      component[node] = cur;
      while (stack_len != 0) {
        uint32_t cn = stackbuf[--stack_len];
        for (e = roff[cn]; e < roff[cn + 1]; e++) {
          uint32_t to = redges[e];
          if (component[to] == UINT32_MAX) {
            component[to] = cur;
            stackbuf[stack_len++] = to;
          }
        }
      }
      cur++;
    }
  }
  out->status = CF_RESULT_SAT;
  out->method = "2-sat";
  {
    int32_t v;
    for (v = 0; v < variables; v++) {
      uint32_t pos = component[2 * (size_t)v];
      uint32_t neg = component[2 * (size_t)v + 1];
      if (pos == neg) {
        CfIntVec_free(&out->model);
        out->status = CF_RESULT_UNSAT;
        ok = true;
        goto done;
      }
      if (!CfIntVec_push(&out->model, pos > neg ? v + 1 : -(v + 1)))
        goto done;
    }
  }
  ok = true;
done:
  free(fcount);
  free(rcount);
  free(foff);
  free(roff);
  free(edges);
  free(redges);
  free(fcur);
  free(rcur);
  free(seen);
  free(order);
  free(stackbuf);
  free(iterp);
  free(component);
  if (!ok) out->oom = true;
  return ok;
}

static bool cf_horn_sat(const CfCnfFormula* cnf, int32_t variables,
                        CfSpecialistResult* out) {
  size_t nvars = (size_t)(variables > 0 ? variables : 0);
  size_t capv = nvars != 0 ? nvars : 1;
  size_t nclauses = cnf->len, capc = nclauses != 0 ? nclauses : 1;
  size_t i, nedges = 0, qhead = 0, qlen = 0;
  uint32_t *ocount = NULL, *ooff = NULL, *occurrence = NULL, *cur = NULL;
  uint32_t* remaining = NULL;
  int32_t* head = NULL;
  uint32_t* queue = NULL;
  bool ok = false;

  out->status = CF_RESULT_SAT;
  out->method = "horn";
  for (i = 0; i < nvars; i++) {
    if (!CfIntVec_push(&out->model, -(int32_t)(i + 1))) goto done;
  }
  ocount = (uint32_t*)calloc(capv, sizeof(uint32_t));
  remaining = (uint32_t*)calloc(capc, sizeof(uint32_t));
  head = (int32_t*)calloc(capc, sizeof(int32_t));
  queue = (uint32_t*)malloc(capc * sizeof(uint32_t));
  if (ocount == NULL || remaining == NULL || head == NULL || queue == NULL)
    goto done;
  for (i = 0; i < nclauses; i++) {
    size_t j;
    for (j = 0; j < cnf->clauses[i].len; j++) {
      int32_t lit = cnf->clauses[i].data[j];
      if (lit > 0) {
        head[i] = lit;
      } else {
        ocount[(size_t)(cf_comp_var(lit) - 1)]++;
        remaining[i]++;
        nedges++;
      }
    }
    if (remaining[i] == 0) queue[qlen++] = (uint32_t)i;
  }
  ooff = (uint32_t*)malloc((nvars + 1) * sizeof(uint32_t));
  occurrence = (uint32_t*)malloc((nedges != 0 ? nedges : 1) * sizeof(uint32_t));
  cur = (uint32_t*)malloc(capv * sizeof(uint32_t));
  if (ooff == NULL || occurrence == NULL || cur == NULL) goto done;
  cf_prefix_sum(ocount, nvars, ooff);
  if (nvars != 0) memcpy(cur, ooff, nvars * sizeof(uint32_t));
  for (i = 0; i < nclauses; i++) {
    size_t j;
    for (j = 0; j < cnf->clauses[i].len; j++) {
      int32_t lit = cnf->clauses[i].data[j];
      if (lit < 0)
        occurrence[cur[(size_t)(cf_comp_var(lit) - 1)]++] = (uint32_t)i;
    }
  }
  while (qhead < qlen) {
    uint32_t id = queue[qhead++];
    int32_t lit = head[id];
    uint32_t e;
    if (lit == 0) {
      CfIntVec_free(&out->model);
      out->status = CF_RESULT_UNSAT;
      ok = true;
      goto done;
    }
    if (out->model.data[(size_t)(cf_comp_var(lit) - 1)] == lit) continue;
    out->model.data[(size_t)(cf_comp_var(lit) - 1)] = lit;
    for (e = ooff[(size_t)(cf_comp_var(lit) - 1)];
         e < ooff[(size_t)(cf_comp_var(lit) - 1) + 1]; e++) {
      uint32_t cid = occurrence[e];
      if (--remaining[cid] == 0) queue[qlen++] = cid;
    }
  }
  ok = true;
done:
  free(ocount);
  free(ooff);
  free(occurrence);
  free(cur);
  free(remaining);
  free(head);
  free(queue);
  if (!ok) out->oom = true;
  return ok;
}

/* specialize(): binary -> 2-SAT, else Horn; UNKNOWN when neither or
 * past deadline/cancel. deadline_ns == UINT64_MAX means none. */
static bool cf_specialize(const CfCnfFormula* cnf, int32_t variables,
                          uint64_t deadline_ns,
                          const CfAtomicFlag* cancel,
                          CfSpecialistResult* out) {
  bool binary = true, horn = true;
  size_t seen_count = 0, i;
  if (variables > CF_COMP_SPECIALIST_VAR_LIMIT) return true;
  for (i = 0; i < cnf->len; i++) {
    const CfIntVec* cl = &cnf->clauses[i];
    size_t j, pos = 0;
    if ((++seen_count & 1023u) == 0) {
      if ((cancel != NULL && cf_atomic_flag_load(cancel)) ||
          (deadline_ns != UINT64_MAX && cf_now_ns() >= deadline_ns))
        return true;
    }
    binary = binary && cl->len <= 2;
    if (horn) {
      for (j = 0; j < cl->len; j++)
        if (cl->data[j] > 0) pos++;
      horn = pos <= 1;
    }
    if (!binary && !horn) return true;
  }
  if ((cancel != NULL && cf_atomic_flag_load(cancel)) ||
      (deadline_ns != UINT64_MAX && cf_now_ns() >= deadline_ns))
    return true;
  if (binary) return cf_two_sat(cnf, variables, out);
  return cf_horn_sat(cnf, variables, out);
}

/* ---------- Router fingerprint/shadow (upstream RouterFingerprint) ---------- */

typedef struct {
  uint64_t vars, clauses, lits;
  double avglen, fracbin;
  uint64_t xor2, xor3, occmax, occmed, dom_len;
  double dom_frac;
  uint64_t pairmax;
  bool paircapped, small, gf2_inconsistent, gf2_capped;
  double seconds;
} CfRouterFp;

typedef struct {
  int32_t v[3];
  uint8_t mask;
  uint8_t k;
} CfCensusEntry;

typedef struct {
  int32_t vars[3];
  uint8_t k;
  int32_t rhs;
} CfRouterEquation;

static int cf_cmp_census(const void* a, const void* b) {
  const CfCensusEntry* x = (const CfCensusEntry*)a;
  const CfCensusEntry* y = (const CfCensusEntry*)b;
  int t;
  if (x->k != y->k) return x->k < y->k ? -1 : 1;
  for (t = 0; t < x->k; t++) {
    if (x->v[t] != y->v[t]) return x->v[t] < y->v[t] ? -1 : 1;
  }
  if (x->mask != y->mask) return x->mask < y->mask ? -1 : 1;
  return 0;
}

typedef struct {
  CfU64Vec keys;
  uint64_t emissions;
  uint64_t cap;
  bool* capped;
  bool oom;
} CfPairCollector;

static void cf_pair_add(CfPairCollector* pc, int32_t a, int32_t b) {
  uint64_t key;
  if (a == b || *pc->capped) return;
  if (++pc->emissions > pc->cap) {
    *pc->capped = true;
    return;
  }
  if (a > b) {
    int32_t t = a;
    a = b;
    b = t;
  }
  key = ((uint64_t)(uint32_t)a << 32) | (uint64_t)(uint32_t)b;
  if (!CfU64Vec_push(&pc->keys, key)) pc->oom = true;
}

/* Symmetric difference of two sorted rows into out (out is reset). */
static bool cf_symdiff(const CfIntVec* a, const CfIntVec* b, CfIntVec* out) {
  size_t i = 0, j = 0;
  out->len = 0;
  while (i < a->len && j < b->len) {
    int32_t x = a->data[i], y = b->data[j];
    if (x < y) {
      if (!CfIntVec_push(out, x)) return false;
      i++;
    } else if (y < x) {
      if (!CfIntVec_push(out, y)) return false;
      j++;
    } else {
      i++;
      j++;
    }
  }
  while (i < a->len) {
    if (!CfIntVec_push(out, a->data[i++])) return false;
  }
  while (j < b->len) {
    if (!CfIntVec_push(out, b->data[j++])) return false;
  }
  return true;
}

static int32_t cf_bsearch_int(const CfIntVec* sorted, int32_t x) {
  size_t lo = 0, hi = sorted->len;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (sorted->data[mid] < x)
      lo = mid + 1;
    else if (sorted->data[mid] > x)
      hi = mid;
    else
      return (int32_t)mid;
  }
  return -1;
}

static bool cf_compute_router(const CfCnfFormula* cnf, int32_t variables,
                              uint64_t deadline_ns,
                              const CfAtomicFlag* cancel, CfRouterFp* f) {
  uint64_t started = cf_now_ns();
  CfIntVec vars_all, lens_all, distinct;
  CfU64Vec pair_keys, occ_counts;
  CfCensusEntry* census = NULL;
  size_t census_len = 0, census_cap = 0;
  CfRouterEquation* equations = NULL;
  size_t i;
  bool ok = false;
  CfPairCollector pc;

  memset(f, 0, sizeof(*f));
  memset(&vars_all, 0, sizeof(vars_all));
  memset(&lens_all, 0, sizeof(lens_all));
  memset(&distinct, 0, sizeof(distinct));
  memset(&pair_keys, 0, sizeof(pair_keys));
  memset(&occ_counts, 0, sizeof(occ_counts));
  memset(&pc, 0, sizeof(pc));
  pc.keys.data = NULL;
  pc.cap = 4000000ULL;
  pc.capped = &f->paircapped;
  f->vars = variables > 0 ? (uint64_t)variables : 0;
  f->clauses = cnf->len;

  for (i = 0; i < cnf->len; i++) {
    const CfIntVec* cl = &cnf->clauses[i];
    size_t len = cl->len, j;
    f->lits += len;
    if (!CfIntVec_push(&lens_all, (int32_t)len)) goto done;
    if (len == 2) f->fracbin += 1.0;
    for (j = 0; j < len; j++) {
      if (!CfIntVec_push(&vars_all, cf_comp_var(cl->data[j]))) goto done;
    }
    /* pair co-occurrence */
    pc.keys = pair_keys;
    if (len >= 2 && !f->paircapped) {
      if (len == 2) {
        cf_pair_add(&pc, cf_comp_var(cl->data[0]),
                    cf_comp_var(cl->data[1]));
      } else if (len == 3) {
        int32_t a[3];
        int t, u;
        for (t = 0; t < 3; t++) a[t] = cf_comp_var(cl->data[t]);
        for (t = 0; t < 3; t++)
          for (u = t + 1; u < 3; u++) cf_pair_add(&pc, a[t], a[u]);
      } else {
        distinct.len = 0;
        for (j = 0; j < len; j++) {
          if (!CfIntVec_push(&distinct, cf_comp_var(cl->data[j]))) goto done;
        }
        qsort(distinct.data, distinct.len, sizeof(int32_t), cf_cmp_int);
        {
          size_t w = 0;
          for (j = 0; j < distinct.len; j++) {
            if (j == 0 || distinct.data[j] != distinct.data[j - 1])
              distinct.data[w++] = distinct.data[j];
          }
          distinct.len = w;
        }
        if (len <= 12) {
          size_t a2, b2;
          for (a2 = 0; a2 + 1 < distinct.len && !f->paircapped; a2++)
            for (b2 = a2 + 1; b2 < distinct.len && !f->paircapped; b2++)
              cf_pair_add(&pc, distinct.data[a2], distinct.data[b2]);
        } else {
          size_t a2;
          for (a2 = 0; a2 + 1 < distinct.len && !f->paircapped; a2++)
            cf_pair_add(&pc, distinct.data[a2], distinct.data[a2 + 1]);
        }
      }
    }
    pair_keys = pc.keys;
    if (pc.oom) goto done;
    /* XOR census (len 2/3, distinct vars) */
    if (len == 2 || len == 3) {
      int32_t vs[3];
      bool dup = false;
      size_t t, u;
      for (t = 0; t < len; t++) {
        vs[t] = cf_comp_var(cl->data[t]);
        for (u = 0; u < t; u++)
          if (vs[u] == vs[t]) dup = true;
      }
      if (!dup) {
        CfCensusEntry e;
        /* sort the (var,bit) pairs by var: insertion sort len<=3 */
        int32_t sv[3];
        uint8_t bits[3];
        size_t x, y;
        for (t = 0; t < len; t++) {
          sv[t] = vs[t];
          bits[t] = cl->data[t] > 0 ? 1 : 0;
        }
        for (x = 1; x < len; x++) {
          int32_t tv = sv[x];
          uint8_t tb = bits[x];
          y = x;
          while (y > 0 && sv[y - 1] > tv) {
            sv[y] = sv[y - 1];
            bits[y] = bits[y - 1];
            y--;
          }
          sv[y] = tv;
          bits[y] = tb;
        }
        e.k = (uint8_t)len;
        e.mask = 0;
        e.v[0] = e.v[1] = e.v[2] = 0;
        for (t = 0; t < len; t++) {
          e.v[t] = sv[t];
          if (bits[t]) e.mask |= (uint8_t)(1u << t);
        }
        if (census_len == census_cap) {
          size_t ncap = census_cap != 0 ? census_cap * 2 : 256;
          CfCensusEntry* next =
              (CfCensusEntry*)realloc(census, ncap * sizeof(CfCensusEntry));
          if (next == NULL) goto done;
          census = next;
          census_cap = ncap;
        }
        census[census_len++] = e;
      }
    }
  }
  f->fracbin = f->clauses != 0 ? f->fracbin / (double)f->clauses : 0;
  f->avglen = f->clauses != 0 ? (double)f->lits / (double)f->clauses : 0;
  f->small = variables <= 250000 && f->lits <= 250000;
  /* dominant length (ties -> smallest) */
  if (lens_all.len != 0) {
    uint64_t dom_count = 0;
    size_t j = 0;
    qsort(lens_all.data, lens_all.len, sizeof(int32_t), cf_cmp_int);
    while (j < lens_all.len) {
      size_t k = j + 1;
      uint64_t cnt;
      while (k < lens_all.len && lens_all.data[k] == lens_all.data[j]) k++;
      cnt = k - j;
      if (cnt > dom_count ||
          (cnt == dom_count && (uint64_t)lens_all.data[j] < f->dom_len)) {
        dom_count = cnt;
        f->dom_len = (uint64_t)lens_all.data[j];
      }
      j = k;
    }
    f->dom_frac = f->clauses != 0 ? (double)dom_count / (double)f->clauses : 0;
  }
  /* occurrence max/median over occurring variables */
  if (vars_all.len != 0) {
    size_t j = 0;
    qsort(vars_all.data, vars_all.len, sizeof(int32_t), cf_cmp_int);
    while (j < vars_all.len) {
      size_t k = j + 1;
      uint64_t cnt;
      while (k < vars_all.len && vars_all.data[k] == vars_all.data[j]) k++;
      cnt = k - j;
      if (!CfU64Vec_push(&occ_counts, cnt)) goto done;
      if (cnt > f->occmax) f->occmax = cnt;
      j = k;
    }
    if (occ_counts.len != 0) {
      size_t n = occ_counts.len;
      qsort(occ_counts.data, n, sizeof(uint64_t), cf_cmp_u64);
      f->occmed = (n % 2 != 0)
                      ? occ_counts.data[n / 2]
                      : (occ_counts.data[n / 2 - 1] + occ_counts.data[n / 2]) / 2;
    }
  }
  /* pairmax from sorted keys (valid as exact count when not capped;
   * a lower bound when capped, matching upstream's incremental max
   * over the pairs it actually inserted) */
  if (pair_keys.len != 0) {
    size_t j = 0;
    qsort(pair_keys.data, pair_keys.len, sizeof(uint64_t), cf_cmp_u64);
    while (j < pair_keys.len) {
      size_t k = j + 1;
      while (k < pair_keys.len && pair_keys.data[k] == pair_keys.data[j]) k++;
      if (k - j > f->pairmax) f->pairmax = k - j;
      j = k;
    }
  }
  /* census groups -> equations */
  {
    size_t neq = 0;
    equations = (CfRouterEquation*)malloc(
        (census_len != 0 ? census_len : 1) * sizeof(CfRouterEquation));
    if (equations == NULL) goto done;
    if (census_len != 0) {
      size_t j = 0;
      qsort(census, census_len, sizeof(CfCensusEntry), cf_cmp_census);
      /* unique exact entries */
      {
        size_t w = 0;
        for (j = 0; j < census_len; j++) {
          if (j == 0 || cf_cmp_census(&census[j], &census[w - 1]) != 0)
            census[w++] = census[j];
        }
        census_len = w;
      }
      for (j = 0; j < census_len;) {
        size_t k = j + 1, t;
        bool same = true;
        while (k < census_len) {
          const CfCensusEntry* a = &census[j];
          const CfCensusEntry* b = &census[k];
          int u;
          bool eq = a->k == b->k;
          for (u = 0; eq && u < a->k; u++) eq = a->v[u] == b->v[u];
          if (!eq) break;
          k++;
        }
        (void)same;
        {
          const CfCensusEntry* g = &census[j];
          size_t need = (size_t)1 << (g->k - 1);
          if (k - j == need) {
            int parity = -1;
            bool constant = true;
            for (t = j; t < k; t++) {
              int p = 0, bit;
              for (bit = 0; bit < g->k; bit++)
                p ^= 1 - ((census[t].mask >> bit) & 1);
              if (parity < 0)
                parity = p;
              else if (p != parity)
                constant = false;
            }
            if (constant) {
              CfRouterEquation* e = &equations[neq++];
              int u;
              e->k = g->k;
              e->rhs = 1 ^ parity;
              e->vars[0] = e->vars[1] = e->vars[2] = 0;
              for (u = 0; u < g->k; u++) e->vars[u] = g->v[u];
              if (g->k == 2)
                f->xor2++;
              else
                f->xor3++;
            }
          }
        }
        j = k;
      }
    }
    /* sparse GF(2) elimination over census equations */
    if (neq != 0 && neq <= 30000) {
      CfIntVec all_vars;
      memset(&all_vars, 0, sizeof(all_vars));
      {
        size_t e2;
        bool fail = false;
        for (e2 = 0; e2 < neq && !fail; e2++) {
          int t;
          for (t = 0; t < equations[e2].k; t++)
            if (!CfIntVec_push(&all_vars, equations[e2].vars[t])) fail = true;
        }
        if (!fail) {
          qsort(all_vars.data, all_vars.len, sizeof(int32_t), cf_cmp_int);
          {
            size_t w = 0, j2;
            for (j2 = 0; j2 < all_vars.len; j2++) {
              if (j2 == 0 || all_vars.data[j2] != all_vars.data[j2 - 1])
                all_vars.data[w++] = all_vars.data[j2];
            }
            all_vars.len = w;
          }
        }
        if (!fail && all_vars.len <= 30000) {
          size_t nslots = all_vars.len;
          CfIntVec* pivots = (CfIntVec*)calloc(nslots != 0 ? nslots : 1,
                                               sizeof(CfIntVec));
          int32_t* pivot_rhs =
              (int32_t*)calloc(nslots != 0 ? nslots : 1, sizeof(int32_t));
          uint8_t* present =
              (uint8_t*)calloc(nslots != 0 ? nslots : 1, 1);
          CfIntVec cur, tmp;
          memset(&cur, 0, sizeof(cur));
          memset(&tmp, 0, sizeof(tmp));
          if (pivots == NULL || pivot_rhs == NULL || present == NULL) {
            fail = true;
          } else {
            uint64_t gf2_work = 0, since_poll = 0;
            bool capped = false;
            size_t e3;
            for (e3 = 0; e3 < neq && !capped && !f->gf2_inconsistent; e3++) {
              int rhs = equations[e3].rhs, t;
              cur.len = 0;
              for (t = 0; t < equations[e3].k; t++)
                if (!CfIntVec_push(&cur, equations[e3].vars[t])) fail = true;
              if (fail) break;
              while (cur.len != 0) {
                int32_t pv = cur.data[cur.len - 1];
                int32_t slot = cf_bsearch_int(&all_vars, pv);
                if (slot < 0) break; /* unreachable: eq vars are in all_vars */
                if (!present[slot]) {
                  /* move cur into pivot slot */
                  if (!CfIntVec_reserve(&pivots[slot], cur.len)) {
                    fail = true;
                    break;
                  }
                  memcpy(pivots[slot].data, cur.data,
                         cur.len * sizeof(int32_t));
                  pivots[slot].len = cur.len;
                  pivot_rhs[slot] = rhs;
                  present[slot] = 1;
                  break;
                }
                {
                  uint64_t step = (uint64_t)(cur.len + pivots[slot].len);
                  bool over;
                  gf2_work += step;
                  since_poll += step;
                  over = gf2_work > 50000000ULL;
                  if (!over && since_poll >= 8192) {
                    since_poll = 0;
                    over = (cancel != NULL && cf_atomic_flag_load(cancel)) ||
                           (deadline_ns != UINT64_MAX &&
                            cf_now_ns() >= deadline_ns);
                  }
                  if (over) {
                    capped = true;
                    break;
                  }
                  if (!cf_symdiff(&cur, &pivots[slot], &tmp)) {
                    fail = true;
                    break;
                  }
                  /* swap cur/tmp */
                  {
                    CfIntVec sw = cur;
                    cur = tmp;
                    tmp = sw;
                  }
                  rhs ^= pivot_rhs[slot];
                }
              }
              if (cur.len == 0 && rhs != 0 && !capped) {
                f->gf2_inconsistent = true;
                break;
              }
            }
            f->gf2_capped = capped;
          }
          {
            size_t s2;
            for (s2 = 0; pivots != NULL && s2 < nslots; s2++)
              CfIntVec_free(&pivots[s2]);
          }
          free(pivots);
          free(pivot_rhs);
          free(present);
          CfIntVec_free(&cur);
          CfIntVec_free(&tmp);
        }
        if (fail) {
          CfIntVec_free(&all_vars);
          goto done;
        }
      }
      CfIntVec_free(&all_vars);
    }
  }
  ok = true;
done:
  CfIntVec_free(&vars_all);
  CfIntVec_free(&lens_all);
  CfIntVec_free(&distinct);
  CfU64Vec_free(&pair_keys);
  CfU64Vec_free(&occ_counts);
  free(census);
  free(equations);
  f->seconds = (double)(cf_now_ns() - started) / 1000000000.0;
  return ok;
}

static void cf_eval_router_tier(const CfRouterFp* f, bool prim_inconsistent,
                                bool proof_requested, const char** rule,
                                const char** tier, const char** reason) {
  uint64_t med;
  if (proof_requested) {
    *rule = "R-PLAIN";
    *tier = "ABSTAIN";
    *reason = "proof_request";
    return;
  }
  if (prim_inconsistent) {
    *rule = "R-XOR-REFUTE";
    *tier = "COMMIT";
    *reason = "gf2_inconsistent_census";
    return;
  }
  if (f->clauses >= 2000000 ||
      (f->avglen >= 2.9 && f->fracbin >= 0.98 && f->occmed >= 500)) {
    *rule = "R-EASY-DECLINE";
    *tier = "SLICE";
    *reason = "easy_class";
    return;
  }
  if (f->clauses != 0 && 4.0 * (double)f->xor3 / (double)f->clauses >= 0.20 &&
      f->lits > 250000) {
    *rule = "R-XOR-DENSE";
    *tier = "LOG";
    *reason = "xor3_dense_logonly";
    return;
  }
  med = f->occmed > 1 ? f->occmed : 1;
  if (f->dom_frac >= 0.90 && f->dom_len >= 4 && f->dom_len <= 8 &&
      f->occmed >= 100 && (double)f->occmax <= 1.05 * (double)med &&
      f->fracbin < 0.05) {
    *rule = "R-FEATURE";
    *tier = "SLICE";
    *reason = "dominant_len_proxy";
    return;
  }
  if (f->small && f->fracbin >= 0.90 &&
      (double)f->occmax <= 1.5 * (double)med && f->vars <= 2000) {
    *rule = "R-SYM";
    *tier = "SLICE";
    *reason = "php_amo_shape";
    return;
  }
  if (f->fracbin >= 0.90 && f->vars >= 1000) {
    *rule = "R-BINFACT";
    *tier = "SLICE";
    *reason = "binary_dense_proxy";
    return;
  }
  if (!f->paircapped && f->pairmax >= 1000 && f->avglen >= 10) {
    *rule = "R-PAIRHUB";
    *tier = "LOG";
    *reason = "pair_hub_logonly";
    return;
  }
  *rule = "R-PLAIN";
  *tier = "ABSTAIN";
  *reason = "no_rule";
}

/* ---------- Symmetry preprocess (upstream simplify/find_symmetry_cut) ---------- */

static int cf_cmp_clausevec(const void* a, const void* b) {
  const CfIntVec* x = (const CfIntVec*)a;
  const CfIntVec* y = (const CfIntVec*)b;
  size_t n = x->len < y->len ? x->len : y->len, i;
  for (i = 0; i < n; i++) {
    if (x->data[i] != y->data[i]) return x->data[i] < y->data[i] ? -1 : 1;
  }
  if (x->len != y->len) return x->len < y->len ? -1 : 1;
  return 0;
}

/* Clause-set hash (open addressing, FNV over sorted literals). */
typedef struct {
  uint32_t* slots; /* clause index+1, 0 = empty */
  size_t mask;
} CfClauseSet;

static uint64_t cf_clause_hash(const int32_t* lits, size_t n) {
  uint64_t h = 1469598103934665603ULL ^ (uint64_t)(n + 0x9e3779b9u);
  size_t i;
  for (i = 0; i < n; i++) {
    h ^= (uint64_t)(uint32_t)lits[i];
    h *= 1099511628211ULL;
    h ^= h >> 29;
  }
  return h;
}

static bool cf_clause_set_build(const CfCnfFormula* f, CfClauseSet* set) {
  size_t size = 16, i;
  set->slots = NULL;
  set->mask = 0;
  while (size < f->len * 4 + 16) size *= 2;
  set->slots = (uint32_t*)calloc(size, sizeof(uint32_t));
  if (set->slots == NULL) return false;
  set->mask = size - 1;
  for (i = 0; i < f->len; i++) {
    uint64_t h = cf_clause_hash(f->clauses[i].data, f->clauses[i].len);
    size_t at = (size_t)h & set->mask;
    while (set->slots[at] != 0) at = (at + 1) & set->mask;
    set->slots[at] = (uint32_t)(i + 1);
  }
  return true;
}

static bool cf_clause_set_contains_sorted(const CfCnfFormula* f,
                                          const CfClauseSet* set,
                                          const int32_t* lits, size_t n) {
  uint64_t h = cf_clause_hash(lits, n);
  size_t at = (size_t)h & set->mask;
  while (set->slots[at] != 0) {
    const CfIntVec* cl = &f->clauses[set->slots[at] - 1];
    if (cl->len == n &&
        (n == 0 || memcmp(cl->data, lits, n * sizeof(int32_t)) == 0))
      return true;
    at = (at + 1) & set->mask;
  }
  return false;
}

/* simplify(): fixed[] (size variables, caller-owned, zeroed) gains the
 * root-forced literals; cnf is rewritten in place (satisfied clauses
 * dropped, fixed literals erased). False = empty clause derived. */
static bool cf_sym_simplify(CfCnfFormula* cnf, int32_t variables,
                            int32_t* fixed) {
  size_t nvars = (size_t)(variables > 0 ? variables : 0);
  size_t nlits = 2 * nvars;
  size_t nclauses = cnf->len;
  uint32_t *ocount = NULL, *ooff = NULL, *occ = NULL, *cur = NULL;
  uint32_t *remaining = NULL;
  uint8_t* satisfied = NULL;
  CfIntVec units;
  bool ok = false;
  size_t i;
  memset(&units, 0, sizeof(units));

  ocount = (uint32_t*)calloc(nlits != 0 ? nlits : 1, sizeof(uint32_t));
  remaining = (uint32_t*)calloc(nclauses != 0 ? nclauses : 1, sizeof(uint32_t));
  satisfied = (uint8_t*)calloc(nclauses != 0 ? nclauses : 1, 1);
  if (ocount == NULL || remaining == NULL || satisfied == NULL) goto done;
  for (i = 0; i < nclauses; i++) {
    const CfIntVec* cl = &cnf->clauses[i];
    size_t j;
    if (cl->len == 0) goto done;
    for (j = 0; j < cl->len; j++) {
      int32_t lit = cl->data[j];
      int32_t var = cf_comp_var(lit);
      if (var < 1 || var > variables) continue;
      if (fixed[var - 1] == lit)
        satisfied[i] = 1;
      else if (fixed[var - 1] == 0) {
        ocount[cf_lit_index_compact(lit)]++;
        remaining[i]++;
      }
    }
    if (satisfied[i]) continue;
    if (remaining[i] == 0) goto done;
    if (remaining[i] == 1) {
      size_t j2;
      for (j2 = 0; j2 < cl->len; j2++) {
        int32_t lit = cl->data[j2];
        int32_t var = cf_comp_var(lit);
        if (var >= 1 && var <= variables && fixed[var - 1] == 0) {
          if (!CfIntVec_push(&units, lit)) goto done;
          break;
        }
      }
    }
  }
  ooff = (uint32_t*)malloc((nlits + 1) * sizeof(uint32_t));
  occ = (uint32_t*)malloc((ooff != NULL ? 1 : 1) * sizeof(uint32_t));
  if (ooff == NULL) goto done;
  cf_prefix_sum(ocount, nlits, ooff);
  free(occ);
  occ = (uint32_t*)malloc((ooff[nlits] != 0 ? ooff[nlits] : 1) *
                          sizeof(uint32_t));
  cur = (uint32_t*)malloc((nlits != 0 ? nlits : 1) * sizeof(uint32_t));
  if (occ == NULL || cur == NULL) goto done;
  if (nlits != 0) memcpy(cur, ooff, nlits * sizeof(uint32_t));
  for (i = 0; i < nclauses; i++) {
    size_t j;
    for (j = 0; j < cnf->clauses[i].len; j++) {
      int32_t lit = cnf->clauses[i].data[j];
      int32_t var = cf_comp_var(lit);
      if (var >= 1 && var <= variables && fixed[var - 1] == 0 &&
          !satisfied[i])
        occ[cur[cf_lit_index_compact(lit)]++] = (uint32_t)i;
      /* upstream fills occurrences for every unfixed lit regardless of
       * satisfied[i] (built in the same first pass); re-derive here
       * against the post-pass fixed[] (still all-zero at this point,
       * since units are only processed below), so the satisfied gate
       * above is unreachable-but-harmless: fixed[] is all zero and
       * satisfied clauses' lits were counted. To stay exact, fill
       * unconditionally when unfixed: */
      else if (var >= 1 && var <= variables && fixed[var - 1] == 0 && satisfied[i])
        occ[cur[cf_lit_index_compact(lit)]++] = (uint32_t)i;
    }
  }
  {
    size_t head = 0;
    while (head < units.len) {
      int32_t lit = units.data[head++];
      int32_t var = cf_comp_var(lit);
      int32_t neg;
      uint32_t e;
      if (var < 1 || var > variables) continue;
      if (fixed[var - 1] == -lit) goto done;
      if (fixed[var - 1] == lit) continue;
      fixed[var - 1] = lit;
      neg = -lit;
      for (e = ooff[cf_lit_index_compact(lit)];
           e < ooff[cf_lit_index_compact(lit) + 1]; e++)
        satisfied[occ[e]] = 1;
      for (e = ooff[cf_lit_index_compact(neg)];
           e < ooff[cf_lit_index_compact(neg) + 1]; e++) {
        uint32_t id = occ[e];
        if (--remaining[id] == 0) {
          size_t j2;
          for (j2 = 0; j2 < cnf->clauses[id].len; j2++) {
            int32_t l2 = cnf->clauses[id].data[j2];
            int32_t v2 = cf_comp_var(l2);
            if (v2 >= 1 && v2 <= variables && fixed[v2 - 1] == 0) {
              if (!CfIntVec_push(&units, l2)) goto done;
              break;
            }
          }
        }
      }
    }
  }
  /* sign completion from unsatisfied clauses */
  {
    uint8_t* signs = (uint8_t*)calloc(nvars != 0 ? nvars : 1, 1);
    size_t v;
    if (signs == NULL) goto done;
    for (i = 0; i < nclauses; i++) {
      size_t j;
      if (satisfied[i]) continue;
      for (j = 0; j < cnf->clauses[i].len; j++) {
        int32_t lit = cnf->clauses[i].data[j];
        int32_t var = cf_comp_var(lit);
        if (var >= 1 && var <= variables)
          signs[var - 1] |= lit < 0 ? 2 : 1;
      }
    }
    for (v = 0; v < nvars; v++) {
      if (signs[v] == 1) fixed[v] = (int32_t)(v + 1);
      else if (signs[v] == 2) fixed[v] = -(int32_t)(v + 1);
    }
    free(signs);
  }
  /* rewrite: drop satisfied, erase fixed literals */
  {
    size_t write = 0;
    for (i = 0; i < nclauses; i++) {
      CfIntVec cl;
      size_t j, w2;
      if (satisfied[i]) {
        CfIntVec_free(&cnf->clauses[i]);
        continue;
      }
      cl = cnf->clauses[i];
      w2 = 0;
      for (j = 0; j < cl.len; j++) {
        int32_t lit = cl.data[j];
        int32_t var = cf_comp_var(lit);
        if (var >= 1 && var <= variables && fixed[var - 1] != 0) continue;
        cl.data[w2++] = lit;
      }
      cl.len = w2;
      if (write != i) {
        cnf->clauses[write] = cl;
        memset(&cnf->clauses[i], 0, sizeof(CfIntVec));
      }
      write++;
    }
    cnf->len = write;
  }
  ok = true;
done:
  free(ocount);
  free(ooff);
  free(occ);
  free(cur);
  free(remaining);
  free(satisfied);
  CfIntVec_free(&units);
  return ok;
}

static bool cf_sym_verifies(const CfCnfFormula* cnf, const CfClauseSet* set,
                            int32_t a, int32_t b, bool negate,
                            size_t work, size_t* effort,
                            const CfAtomicFlag* stop, CfIntVec* image) {
  size_t i;
  if ((stop != NULL && cf_atomic_flag_load(stop)) || *effort < work)
    return false;
  *effort -= work;
  for (i = 0; i < cnf->len; i++) {
    const CfIntVec* cl = &cnf->clauses[i];
    size_t j;
    bool changed = false;
    image->len = 0;
    for (j = 0; j < cl->len; j++) {
      int32_t lit = cl->data[j];
      int32_t v = cf_comp_var(lit);
      int32_t repl;
      if (v != a && v != b) {
        if (!CfIntVec_push(image, lit)) return false;
        continue;
      }
      changed = true;
      repl = v == a ? b : a;
      if ((lit < 0) != negate) repl = -repl;
      if (!CfIntVec_push(image, repl)) return false;
    }
    if (changed) {
      qsort(image->data, image->len, sizeof(int32_t), cf_cmp_int);
      if (!cf_clause_set_contains_sorted(cnf, set, image->data, image->len))
        return false;
    }
  }
  return true;
}

/* Packed (neg,pos,var) signature keys: occ counts and vars are both
 * < 2^20 under the small_formula gate (lits <= 250000). */
static uint64_t cf_sym_sigkey(uint32_t neg, uint32_t pos, uint32_t var) {
  return ((uint64_t)neg << 40) | ((uint64_t)pos << 20) | var;
}

static bool cf_sym_find_cut(const CfCnfFormula* cnf, int32_t variables,
                            size_t* effort, const CfAtomicFlag* stop,
                            CfIntVec* cut) {
  size_t nvars = (size_t)(variables > 0 ? variables : 0);
  size_t work = 0, i;
  uint32_t *ncount = NULL, *pcount = NULL;
  CfU64Vec keys;
  CfClauseSet set;
  CfIntVec image;
  bool ok = false;
  memset(&keys, 0, sizeof(keys));
  memset(&set, 0, sizeof(set));
  memset(&image, 0, sizeof(image));
  cut->len = 0;
  ncount = (uint32_t*)calloc(nvars != 0 ? nvars : 1, sizeof(uint32_t));
  pcount = (uint32_t*)calloc(nvars != 0 ? nvars : 1, sizeof(uint32_t));
  if (ncount == NULL || pcount == NULL) goto done;
  for (i = 0; i < cnf->len; i++) {
    size_t j;
    work += cnf->clauses[i].len;
    for (j = 0; j < cnf->clauses[i].len; j++) {
      int32_t lit = cnf->clauses[i].data[j];
      int32_t var = cf_comp_var(lit);
      if (var >= 1 && var <= variables) {
        if (lit < 0)
          ncount[var - 1]++;
        else
          pcount[var - 1]++;
      }
    }
  }
  if (work == 0) {
    ok = true;
    goto done;
  }
  if (!cf_clause_set_build(cnf, &set)) goto done;
  for (i = 0; i < nvars; i++) {
    if (!CfU64Vec_push(&keys, cf_sym_sigkey(ncount[i], pcount[i], (uint32_t)i)))
      goto done;
  }
  qsort(keys.data, keys.len, sizeof(uint64_t), cf_cmp_u64);
  {
    int32_t v;
    for (v = 0; v < variables && *effort >= work; v++) {
      uint32_t neg = ncount[v], pos = pcount[v];
      uint64_t sig, range_lo, range_hi;
      size_t lo, hi;
      int32_t a = v + 1;
      size_t idx;
      if ((stop != NULL && cf_atomic_flag_load(stop))) break;
      if (neg + pos == 0) continue;
      /* self-negation candidate {-a} */
      {
        int32_t cand[1];
        cand[0] = -a;
        if (neg == pos && !cf_clause_set_contains_sorted(cnf, &set, cand, 1) &&
            cf_sym_verifies(cnf, &set, a, a, true, work, effort, stop, &image)) {
          if (!CfIntVec_push(cut, -a)) goto done;
          ok = true;
          goto done;
        }
      }
      /* ordinary group: same signature, earlier vars */
      sig = cf_sym_sigkey(neg, pos, 0);
      range_lo = sig;
      range_hi = sig | 0xFFFFFULL;
      lo = 0;
      hi = keys.len;
      while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (keys.data[mid] < range_lo)
          lo = mid + 1;
        else
          hi = mid;
      }
      {
        size_t start_same = lo;
        size_t k2 = start_same;
        while (k2 < keys.len && keys.data[k2] <= range_hi) k2++;
        for (idx = start_same; idx < k2; idx++) {
          int32_t b = (int32_t)(keys.data[idx] & 0xFFFFFu) + 1;
          int32_t cand[2];
          if (b >= a) continue;
          if (*effort < work) break;
          cand[0] = -a;
          cand[1] = b;
          if (cf_clause_set_contains_sorted(cnf, &set, cand, 2)) continue;
          if (cf_sym_verifies(cnf, &set, a, b, false, work, effort, stop,
                              &image)) {
            if (!CfIntVec_push(cut, -a) || !CfIntVec_push(cut, b)) goto done;
            ok = true;
            goto done;
          }
        }
      }
      /* opposite group */
      sig = cf_sym_sigkey(pos, neg, 0);
      range_lo = sig;
      range_hi = sig | 0xFFFFFULL;
      lo = 0;
      hi = keys.len;
      while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (keys.data[mid] < range_lo)
          lo = mid + 1;
        else
          hi = mid;
      }
      {
        size_t start_opp = lo;
        size_t k2 = start_opp;
        while (k2 < keys.len && keys.data[k2] <= range_hi) k2++;
        for (idx = start_opp; idx < k2; idx++) {
          int32_t b = (int32_t)(keys.data[idx] & 0xFFFFFu) + 1;
          int32_t cand[2];
          if (*effort < work) break;
          cand[0] = -a;
          cand[1] = -b;
          if (cf_clause_set_contains_sorted(cnf, &set, cand, 2)) continue;
          if (cf_sym_verifies(cnf, &set, a, b, true, work, effort, stop,
                              &image)) {
            if (!CfIntVec_push(cut, -a) || !CfIntVec_push(cut, -b)) goto done;
            ok = true;
            goto done;
          }
        }
        (void)k2;
      }
    }
  }
  ok = true;
done:
  free(ncount);
  free(pcount);
  CfU64Vec_free(&keys);
  free(set.slots);
  CfIntVec_free(&image);
  if (!ok) cut->len = 0;
  return ok;
}

static bool cf_symmetry_preprocess(const CfCnfFormula* original,
                                   int32_t variables,
                                   const CfAtomicFlag* stop,
                                   CfCnfFormula* out) {
  CfCnfFormula cnf;
  int32_t* fixed = NULL;
  size_t i;
  int round;
  bool ok = false;
  cf_cnf_formula_init(&cnf);
  cf_cnf_formula_init(out);
  /* normalize: sort+unique each clause, drop tautologies */
  for (i = 0; i < original->len; i++) {
    CfIntVec cl;
    size_t j, w;
    memset(&cl, 0, sizeof(cl));
    for (j = 0; j < original->clauses[i].len; j++)
      if (!CfIntVec_push(&cl, original->clauses[i].data[j])) {
        CfIntVec_free(&cl);
        goto done;
      }
    qsort(cl.data, cl.len, sizeof(int32_t), cf_cmp_int);
    w = 0;
    for (j = 0; j < cl.len; j++) {
      if (j == 0 || cl.data[j] != cl.data[j - 1]) cl.data[w++] = cl.data[j];
    }
    cl.len = w;
    {
      bool taut = false;
      for (j = 0; j < cl.len; j++) {
        if (cl.data[j] < 0) {
          /* binary search for -lit in sorted cl */
          int32_t need = -cl.data[j];
          size_t lo = 0, hi = cl.len;
          while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (cl.data[mid] < need)
              lo = mid + 1;
            else if (cl.data[mid] > need)
              hi = mid;
            else {
              taut = true;
              break;
            }
          }
          if (taut) break;
        }
      }
      if (taut) {
        CfIntVec_free(&cl);
        continue;
      }
    }
    if (!cf_cnf_formula_push(out, cl.data, cl.len)) {
      CfIntVec_free(&cl);
      goto done;
    }
    CfIntVec_free(&cl);
  }
  /* sort clauses + unique */
  qsort(out->clauses, out->len, sizeof(CfIntVec), cf_cmp_clausevec);
  {
    size_t w = 0;
    for (i = 0; i < out->len; i++) {
      if (i != 0 && cf_cmp_clausevec(&out->clauses[i], &out->clauses[w - 1]) == 0) {
        CfIntVec_free(&out->clauses[i]);
        continue;
      }
      if (w != i) out->clauses[w] = out->clauses[i];
      w++;
    }
    out->len = w;
  }
  fixed = (int32_t*)calloc((size_t)(variables > 0 ? variables : 1),
                           sizeof(int32_t));
  if (fixed == NULL) goto done;
  {
    size_t effort = 2000000;
    for (round = 0; round < 24; round++) {
      CfIntVec cut;
      if (stop != NULL && cf_atomic_flag_load(stop)) break;
      /* move working formula: simplify operates on `out` directly */
      if (!cf_sym_simplify(out, variables, fixed)) {
        /* return {{}} : single empty clause */
        {
          CfCnfFormula empty;
          cf_cnf_formula_init(&empty);
          if (!cf_cnf_formula_push(&empty, NULL, 0)) {
            cf_cnf_formula_free(&empty);
            goto done;
          }
          cf_cnf_formula_free(out);
          *out = empty;
        }
        ok = true;
        goto done;
      }
      if (round == 23) break;
      memset(&cut, 0, sizeof(cut));
      if (!cf_sym_find_cut(out, variables, &effort, stop, &cut)) {
        CfIntVec_free(&cut);
        goto done;
      }
      if (cut.len == 0) {
        CfIntVec_free(&cut);
        break;
      }
      if (!cf_cnf_formula_push(out, cut.data, cut.len)) {
        CfIntVec_free(&cut);
        goto done;
      }
      CfIntVec_free(&cut);
      (void)cnf;
    }
  }
  {
    int32_t v;
    for (v = 0; v < variables; v++) {
      if (fixed[v] != 0) {
        if (!cf_cnf_formula_push(out, &fixed[v], 1)) goto done;
      }
    }
  }
  ok = true;
done:
  cf_cnf_formula_free(&cnf);
  free(fixed);
  if (!ok) {
    /* caller keeps `out` owned-but-unspecified on failure paths that
     * already filled it; reset to empty for a clean contract */
    cf_cnf_formula_free(out);
    cf_cnf_formula_init(out);
  }
  return ok;
}

/* ---------- Local search (upstream ProbSAT+PAWS-lite) ---------- */

typedef struct {
  int32_t literal;
  double break_weight, make_weight;
} CfLsCandidate;

static bool cf_local_search(const CfCnfFormula* cnf, int32_t variables,
                            const CfAtomicFlag* stop,
                            const CfAtomicFlag* reduced_ready,
                            uint64_t seed, CfIntVec* model_out) {
  size_t nvars = (size_t)(variables > 0 ? variables : 0);
  size_t nlits = 2 * nvars;
  size_t nclauses = cnf->len;
  CfMt64 rng;
  CfIntVec model, best_model, unsat, position;
  uint32_t *ocount = NULL, *ooff = NULL, *occ = NULL, *cur = NULL;
  uint32_t* count = NULL;
  double* weight = NULL;
  size_t total_literals = 0, i;
  size_t effort = 1000000;
  size_t best_unsat;
  size_t stagnation_limit, rebuild_cost;
  bool found = false;
  bool failed = false;

  memset(&model, 0, sizeof(model));
  memset(&best_model, 0, sizeof(best_model));
  memset(&unsat, 0, sizeof(unsat));
  memset(&position, 0, sizeof(position));
  if (!cf_comp_small_formula(cnf, variables)) return false;
  cf_mt64_seed(&rng, seed != 0 ? seed : 0x59414c53ULL);
  for (i = 0; i < nvars; i++) {
    uint64_t draw = cf_mt64_next(&rng);
    if (!CfIntVec_push(&model, (draw & 1u) ? (int32_t)(i + 1)
                                            : -(int32_t)(i + 1))) {
      failed = true;
      goto ls_done;
    }
  }
  ocount = (uint32_t*)calloc(nlits != 0 ? nlits : 1, sizeof(uint32_t));
  count = (uint32_t*)calloc(nclauses != 0 ? nclauses : 1, sizeof(uint32_t));
  weight = (double*)malloc((nclauses != 0 ? nclauses : 1) * sizeof(double));
  if (!cf_intvec_resize(&position, nclauses)) {
    failed = true;
    goto ls_done;
  }
  for (i = 0; i < nclauses; i++) position.data[i] = -1;
  if (ocount == NULL || count == NULL || weight == NULL) {
    failed = true;
    goto ls_done;
  }
  for (i = 0; i < nclauses; i++) {
    size_t j;
    if (cnf->clauses[i].len == 0) goto ls_done;
    total_literals += cnf->clauses[i].len;
    weight[i] = 1.0;
    for (j = 0; j < cnf->clauses[i].len; j++) {
      int32_t lit = cnf->clauses[i].data[j];
      int32_t var = cf_comp_var(lit);
      if (var < 1 || var > variables) continue;
      ocount[cf_lit_index_compact(lit)]++;
      if (model.data[var - 1] == lit) count[i]++;
    }
  }
  ooff = (uint32_t*)malloc((nlits + 1) * sizeof(uint32_t));
  occ = (uint32_t*)malloc((ooff != NULL ? 1 : 1) * sizeof(uint32_t));
  cur = (uint32_t*)malloc((nlits != 0 ? nlits : 1) * sizeof(uint32_t));
  if (ooff == NULL || cur == NULL) {
    failed = true;
    goto ls_done;
  }
  cf_prefix_sum(ocount, nlits, ooff);
  free(occ);
  occ = (uint32_t*)malloc((ooff[nlits] != 0 ? ooff[nlits] : 1) *
                          sizeof(uint32_t));
  if (occ == NULL) {
    failed = true;
    goto ls_done;
  }
  if (nlits != 0) memcpy(cur, ooff, nlits * sizeof(uint32_t));
  for (i = 0; i < nclauses; i++) {
    size_t j;
    for (j = 0; j < cnf->clauses[i].len; j++) {
      int32_t lit = cnf->clauses[i].data[j];
      int32_t var = cf_comp_var(lit);
      if (var < 1 || var > variables) continue;
      occ[cur[cf_lit_index_compact(lit)]++] = (uint32_t)i;
    }
    if (count[i] == 0) {
      position.data[i] = (int32_t)unsat.len;
      if (!CfIntVec_push(&unsat, (int32_t)i)) {
        failed = true;
        goto ls_done;
      }
    }
  }
  if (!cf_intvec_resize(&best_model, model.len)) {
    failed = true;
    goto ls_done;
  }
  if (model.len != 0) memcpy(best_model.data, model.data, model.len * sizeof(int32_t));
  best_unsat = unsat.len;
  stagnation_limit = model.len * 10;
  if (stagnation_limit < 10000) stagnation_limit = 10000;
  rebuild_cost = total_literals + model.len + 1;
  {
    size_t flips_since = 0;
    CfIntVec cand_lits;
    CfLsCandidate* cands = NULL;
    double* cweights = NULL;
    size_t cands_cap = 0;
    memset(&cand_lits, 0, sizeof(cand_lits));
    while (unsat.len != 0 && !cf_atomic_flag_load(stop) &&
           (reduced_ready == NULL || !cf_atomic_flag_load(reduced_ready))) {
      int32_t chosen_clause;
      size_t scan_cost = 1, ncand = 0, ci;
      int32_t literal;
      double max_score, total_weight = 0.0, draw_d;
      int picked = 0;
      chosen_clause = unsat.data[cf_mt64_next(&rng) % unsat.len];
      cand_lits.len = 0;
      {
        const CfIntVec* cl = &cnf->clauses[(size_t)chosen_clause];
        size_t j;
        if (cl->len > 32) {
          for (j = 0; j < cl->len; j++)
            if (!CfIntVec_push(&cand_lits, cl->data[j])) {
              failed = true;
              break;
            }
          if (!failed) {
            /* sort by (abs, lit), unique by abs */
            size_t x2, y2, w2 = 0;
            for (x2 = 1; x2 < cand_lits.len; x2++) {
              int32_t tv = cand_lits.data[x2];
              y2 = x2;
              while (y2 > 0) {
                int32_t pv = cand_lits.data[y2 - 1];
                int32_t pa = cf_comp_var(pv), ta = cf_comp_var(tv);
                if (pa > ta || (pa == ta && pv > tv)) {
                  cand_lits.data[y2] = pv;
                  y2--;
                } else
                  break;
              }
              cand_lits.data[y2] = tv;
            }
            for (x2 = 0; x2 < cand_lits.len; x2++) {
              if (x2 == 0 ||
                  cf_comp_var(cand_lits.data[x2]) !=
                      cf_comp_var(cand_lits.data[w2 - 1]))
                cand_lits.data[w2++] = cand_lits.data[x2];
            }
            cand_lits.len = w2;
          }
        } else {
          for (j = 0; j < cl->len; j++) {
            int32_t lit = cl->data[j];
            size_t u2;
            bool dup = false;
            for (u2 = 0; u2 < cand_lits.len; u2++)
              if (cf_comp_var(cand_lits.data[u2]) == cf_comp_var(lit))
                dup = true;
            if (!dup && !CfIntVec_push(&cand_lits, lit)) failed = true;
          }
        }
      }
      if (failed) break;
      if (cand_lits.len > cands_cap) {
        free(cands);
        free(cweights);
        cands = (CfLsCandidate*)malloc(cand_lits.len * sizeof(CfLsCandidate));
        cweights = (double*)malloc(cand_lits.len * sizeof(double));
        if (cands == NULL || cweights == NULL) {
          failed = true;
          break;
        }
        cands_cap = cand_lits.len;
      }
      for (ci = 0; ci < cand_lits.len; ci++) {
        int32_t lit = cand_lits.data[ci];
        size_t bi = cf_lit_index_compact(-lit);
        size_t mi = cf_lit_index_compact(lit);
        uint32_t e;
        CfLsCandidate* cd = &cands[ncand];
        cd->literal = lit;
        cd->break_weight = 0.0;
        cd->make_weight = 0.0;
        scan_cost += (ooff[bi + 1] - ooff[bi]) + (ooff[mi + 1] - ooff[mi]);
        for (e = ooff[bi]; e < ooff[bi + 1];) {
          uint32_t id = occ[e];
          uint32_t run = 1;
          while (e + run < ooff[bi + 1] && occ[e + run] == id) run++;
          if (count[id] == run) {
            /* binary search id in making list */
            uint32_t lo2 = ooff[mi], hi2 = ooff[mi + 1];
            bool present = false;
            while (lo2 < hi2) {
              uint32_t mid = lo2 + (hi2 - lo2) / 2;
              if (occ[mid] < id)
                lo2 = mid + 1;
              else if (occ[mid] > id)
                hi2 = mid;
              else {
                present = true;
                break;
              }
            }
            if (!present) cd->break_weight += weight[id];
          }
          e += run;
        }
        for (e = ooff[mi]; e < ooff[mi + 1];) {
          uint32_t id = occ[e];
          uint32_t run = 1;
          while (e + run < ooff[mi + 1] && occ[e + run] == id) run++;
          if (count[id] == 0) cd->make_weight += weight[id];
          e += run;
        }
        ncand++;
      }
      if (ncand == 0) break;
      max_score = -INFINITY;
      for (ci = 0; ci < ncand; ci++) {
        double sc = cands[ci].make_weight - cands[ci].break_weight;
        if (sc > max_score) max_score = sc;
      }
      for (ci = 0; ci < ncand; ci++) {
        double wgt = pow(2.3, cands[ci].make_weight - cands[ci].break_weight -
                                  max_score);
        cweights[ci] = wgt;
        total_weight += wgt;
      }
      literal = cands[0].literal;
      draw_d = (double)(cf_mt64_next(&rng) >> 11) * (1.0 / 9007199254740992.0) *
               total_weight;
      {
        double cum = 0.0;
        size_t pick = 0;
        for (ci = 0; ci < ncand; ci++) {
          cum += cweights[ci];
          if (draw_d < cum) {
            pick = ci;
            break;
          }
          pick = ci;
        }
        (void)picked;
        literal = cands[pick].literal;
      }
      {
        size_t nfi = cf_lit_index_compact(-literal);
        size_t nti = cf_lit_index_compact(literal);
        size_t cost = scan_cost + (ooff[nfi + 1] - ooff[nfi]) +
                      (ooff[nti + 1] - ooff[nti]);
        uint32_t e;
        if (cost > effort) break;
        effort -= cost;
        model.data[(size_t)(cf_comp_var(literal) - 1)] = literal;
        for (e = ooff[nfi]; e < ooff[nfi + 1]; e++) {
          uint32_t id = occ[e];
          if (--count[id] == 0) {
            position.data[id] = (int32_t)unsat.len;
            if (!CfIntVec_push(&unsat, (int32_t)id)) {
              failed = true;
              break;
            }
          }
        }
        if (failed) break;
        for (e = ooff[nti]; e < ooff[nti + 1]; e++) {
          uint32_t id = occ[e];
          if (count[id]++ == 0) {
            int32_t at = position.data[id];
            unsat.data[(size_t)at] = unsat.data[unsat.len - 1];
            position.data[(size_t)at] = at;
            unsat.len--;
            position.data[id] = -1;
          }
        }
      }
      if (unsat.len < best_unsat) {
        best_unsat = unsat.len;
        if (model.len != 0)
          memcpy(best_model.data, model.data, model.len * sizeof(int32_t));
        flips_since = 0;
        effort -= effort < model.len ? effort : model.len;
      } else {
        flips_since++;
      }
      if (unsat.len == 0) break;
      if (flips_since >= 1000 && flips_since % 1000 == 0 &&
          cf_mt64_next(&rng) % 1000 < 30) {
        bool capped = false;
        size_t w2;
        for (w2 = 0; w2 < unsat.len; w2++) {
          uint32_t id = (uint32_t)unsat.data[w2];
          weight[id] = weight[id] + 1.0 < 100.0 ? weight[id] + 1.0 : 100.0;
          capped |= weight[id] >= 100.0;
        }
        if (capped)
          for (w2 = 0; w2 < nclauses; w2++) weight[w2] *= 0.5;
      }
      if (flips_since >= stagnation_limit) {
        size_t v2;
        if (effort < rebuild_cost) break;
        effort -= rebuild_cost;
        if (model.len != 0) {
          size_t perturb = model.len / 100;
          size_t p2;
          if (perturb == 0) perturb = 1;
          memcpy(model.data, best_model.data, model.len * sizeof(int32_t));
          for (p2 = 0; p2 < perturb; p2++) {
            size_t at = cf_mt64_next(&rng) % model.len;
            model.data[at] = -model.data[at];
          }
        }
        memset(count, 0, (nclauses != 0 ? nclauses : 1) * sizeof(uint32_t));
        unsat.len = 0;
        for (v2 = 0; v2 < nclauses; v2++) position.data[v2] = -1;
        for (v2 = 0; v2 < nclauses; v2++) {
          size_t j2;
          for (j2 = 0; j2 < cnf->clauses[v2].len; j2++) {
            int32_t lit = cnf->clauses[v2].data[j2];
            int32_t var = cf_comp_var(lit);
            if (var >= 1 && var <= variables && model.data[var - 1] == lit)
              count[v2]++;
          }
          if (count[v2] == 0) {
            position.data[v2] = (int32_t)unsat.len;
            if (!CfIntVec_push(&unsat, (int32_t)v2)) {
              failed = true;
              break;
            }
          }
        }
        if (failed) break;
        flips_since = 0;
        if (unsat.len < best_unsat) best_unsat = unsat.len;
      }
    }
    CfIntVec_free(&cand_lits);
    free(cands);
    free(cweights);
  }
  if (!failed && unsat.len == 0) {
    *model_out = model;
    memset(&model, 0, sizeof(model));
    found = true;
  }
ls_done:
  CfIntVec_free(&model);
  CfIntVec_free(&best_model);
  CfIntVec_free(&unsat);
  CfIntVec_free(&position);
  free(ocount);
  free(ooff);
  free(occ);
  free(cur);
  free(count);
  free(weight);
  return found;
}

/* ---------- Race machinery (upstream launch/admission/stop_all) ---------- */

enum {
  CF_KIND_SEQ_BEST = 0,
  CF_KIND_DEFAULT_CLONE = 1,
  CF_KIND_ELIMSUB = 2,
  CF_KIND_PREPROCESSED = 3,
  CF_KIND_ORIGINAL = 4,
  CF_KIND_SYMMETRY = 5,
  CF_KIND_REASSIGNED = 6
};

typedef struct CfRace CfRace;
typedef struct CfLane {
  CfRace* race;
  size_t index;
  const char* name;
  int kind;
  uint64_t stream;
  CfSolver* solver;
  CfThread* thread;
  bool launched;
  bool admitted; /* guarded by race admission mutex */
  int status;
  CfIntVec model;
  CfStats stats;
  char method[40];
  char outcome[16];
  double wall_s;
  bool lane_oom;
} CfLane;

struct CfRace {
  const CfCnfFormula* cnf;
  int32_t declared;
  const CfCompetitiveOptions* opts;
  const CfOptions* base;
  FILE* log;
  uint64_t entry_ns;
  uint64_t deadline_ns;          /* UINT64_MAX = none */
  uint64_t detector_deadline_ns; /* UINT64_MAX = none */
  CfAtomicFlag stop;
  CfMutex* adm_mutex;
  CfMutex* race_mutex;
  CfMutex* prep_mutex;
  size_t budget;
  size_t adm_running;
  int queue[CF_COMP_MAX_LANES];
  size_t queue_len;
  CfLane lanes[CF_COMP_MAX_LANES];
  size_t lanes_len;
  CfSolver* solvers[CF_COMP_MAX_LANES + 2];
  size_t solvers_len;
  bool has_winner;
  int winner_status;
  CfIntVec winner_model;
  CfStats winner_stats;
  char winner_method[40];
  bool has_error;
  char error[160];
  bool prep_finished;
  bool reduced_set;
  CfCnfFormula reduced;
  CfAtomicFlag reduced_ready;
  bool oom;
  CfRouterFp router_fp;
  bool has_router;
  size_t router_aux;
  size_t router_feat;
  bool router_prim;
  CfStats xor_ge_pending;
};

static void cf_copy_str(char* dst, size_t cap, const char* src) {
  size_t n = strlen(src);
  if (n >= cap) n = cap - 1;
  memcpy(dst, src, n);
  dst[n] = '\0';
}

static void cf_race_stop_all(CfRace* race) {
  size_t i;
  cf_atomic_flag_store(&race->stop, true);
  cf_mutex_lock(race->race_mutex);
  for (i = 0; i < race->solvers_len; i++) cf_solver_interrupt(race->solvers[i]);
  cf_mutex_unlock(race->race_mutex);
}

static void cf_race_register_solver(CfRace* race, CfSolver* solver) {
  cf_mutex_lock(race->race_mutex);
  if (race->solvers_len < sizeof(race->solvers) / sizeof(race->solvers[0]))
    race->solvers[race->solvers_len++] = solver;
  cf_mutex_unlock(race->race_mutex);
}

static void cf_lane_options(const CfRace* race, int kind, uint64_t stream,
                            CfOptions* out) {
  *out = *race->base;
  switch (kind) {
    case CF_KIND_SEQ_BEST:
      out->mode_switching = 1;
      out->mode_focused_vmtf = 1;
      out->mode_stable_only = 0;
      out->vmtf = 1;
      out->first_mode_phase_conflicts = 0;
      break;
    case CF_KIND_ELIMSUB:
      out->inprocess.probe = 0;
      out->inprocess.vivify = 0;
      out->inprocess.subsume = 1;
      out->inprocess.eliminate = 1;
      out->inprocess.substitute = 0;
      out->inprocess.eliminate_per_round = 0;
      break;
    case CF_KIND_PREPROCESSED:
      out->inprocess.probe = 1;
      out->inprocess.vivify = 1;
      out->inprocess.subsume = 1;
      out->inprocess.eliminate = 1;
      if (race->opts->combo_lane) {
        out->inprocess.substitute = 1;
        out->reason_bumping = 1;
        out->trail_reuse = 1;
        out->clause_shrinking = 0;
        out->mode_switching = 1;
        out->mode_focused_vmtf = 1;
        out->mode_stable_only = 0;
        out->vmtf = 1;
        out->first_mode_phase_conflicts = 0;
      } else {
        out->inprocess.substitute = 0;
        out->vmtf = 1;
        if (out->mode_switching) out->mode_focused_vmtf = 1;
      }
      break;
    case CF_KIND_REASSIGNED:
      out->inprocess.probe = 1;
      out->inprocess.vivify = 1;
      out->inprocess.subsume = 1;
      out->inprocess.eliminate = 1;
      out->inprocess.substitute = 0;
      out->vmtf = 1;
      if (out->mode_switching) out->mode_focused_vmtf = 1;
      break;
    case CF_KIND_SYMMETRY:
      out->inprocess.probe = 1;
      out->inprocess.vivify = 1;
      out->inprocess.subsume = 1;
      out->inprocess.eliminate = 1;
      out->restart_policy = CF_RST_DYNAMIC_LBD;
      break;
    default:
      break;
  }
  if (race->opts->seed != 0) out->seed = cf_worker_seed(race->opts->seed, stream);
}

static CfSolver* cf_make_solver(CfRace* race, int kind, uint64_t stream) {
  CfOptions lo;
  CfSolver* s;
  cf_lane_options(race, kind, stream, &lo);
  s = cf_new();
  if (s == NULL) {
    race->oom = true;
    return NULL;
  }
  cf_race_register_solver(race, s);
  if (cf_configure(s, &lo) != CF_OK || s->terminal_error) {
    race->oom = true;
    return s;
  }
  return s;
}

/* Feed + solve on one lane/sequential solver. Stats are zeroed when
 * the stop flag interrupts feeding (upstream solve_formula {}). */
static int cf_feed_and_solve(CfSolver* solver, const CfCnfFormula* formula,
                             int32_t declared, const CfAtomicFlag* stop,
                             CfStats* stats_out, CfIntVec* raw_model_out,
                             bool* oom_out) {
  int32_t reserve = 0;
  size_t i;
  int result;
  *oom_out = false;
  memset(stats_out, 0, sizeof(*stats_out));
  raw_model_out->len = 0;
  if (stop != NULL && cf_atomic_flag_load(stop)) return CF_RESULT_UNKNOWN;
  if (declared > 0)
    reserve = declared < CF_COMP_HEADER_RESERVE_CAP
                  ? declared
                  : CF_COMP_HEADER_RESERVE_CAP;
  if (reserve > 0 && cf_ensure_variable(solver, reserve, true) != CF_OK) {
    *oom_out = true;
    return CF_RESULT_UNKNOWN;
  }
  for (i = 0; i < formula->len; i++) {
    int r;
    if ((i & 1023u) == 0 && stop != NULL && cf_atomic_flag_load(stop))
      return CF_RESULT_UNKNOWN;
    r = cf_add_clause(solver, formula->clauses[i].data,
                      formula->clauses[i].len);
    if (r == -1 || r == -2 || solver->terminal_error) {
      *oom_out = true;
      return CF_RESULT_UNKNOWN;
    }
  }
  result = cf_solve(solver);
  *stats_out = solver->stats;
  if (result == CF_PROP_OOM || result == CF_PROP_CONFIG ||
      solver->terminal_error) {
    *oom_out = true;
    return CF_RESULT_UNKNOWN;
  }
  if (solver->model.len != 0) {
    if (!CfIntVec_reserve(raw_model_out, solver->model.len)) {
      *oom_out = true;
      return CF_RESULT_UNKNOWN;
    }
    memcpy(raw_model_out->data, solver->model.data,
           solver->model.len * sizeof(int32_t));
    raw_model_out->len = solver->model.len;
  }
  return result;
}

static bool cf_normalize_model(const CfIntVec* raw, int32_t declared,
                               CfIntVec* out) {
  int32_t v;
  if (declared < 0 || declared > CF_COMP_MAX_DENSE_VAR) {
    out->len = 0;
    if (raw->len != 0) {
      if (!CfIntVec_reserve(out, raw->len)) return false;
      memcpy(out->data, raw->data, raw->len * sizeof(int32_t));
      out->len = raw->len;
    }
    return true;
  }
  if (!cf_intvec_resize(out, (size_t)declared)) return false;
  for (v = 0; v < declared; v++) {
    int32_t lit = (size_t)v < raw->len ? raw->data[v] : 0;
    out->data[v] = lit == v + 1 ? v + 1 : -(v + 1);
  }
  return true;
}

static size_t cf_formula_literals(const CfCnfFormula* f) {
  size_t total = 0, i;
  for (i = 0; i < f->len; i++) total += f->clauses[i].len;
  return total;
}

static void cf_lane_record_error(CfRace* race, const char* message) {
  cf_mutex_lock(race->race_mutex);
  if (!race->has_error) {
    race->has_error = true;
    cf_copy_str(race->error, sizeof(race->error), message);
  }
  cf_mutex_unlock(race->race_mutex);
}

static void cf_release_slot(CfRace* race) {
  cf_mutex_lock(race->adm_mutex);
  if (!cf_atomic_flag_load(&race->stop) && race->queue_len != 0) {
    int front = race->queue[0];
    size_t i;
    for (i = 1; i < race->queue_len; i++) race->queue[i - 1] = race->queue[i];
    race->queue_len--;
    race->lanes[front].admitted = true;
  } else if (race->adm_running > 0) {
    race->adm_running--;
  }
  cf_mutex_unlock(race->adm_mutex);
}

static void cf_lane_solve_on(CfLane* lane, const CfCnfFormula* formula,
                             const char* method) {
  CfRace* race = lane->race;
  CfIntVec raw;
  bool oom = false;
  int status;
  memset(&raw, 0, sizeof(raw));
  cf_copy_str(lane->method, sizeof(lane->method), method);
  status = cf_feed_and_solve(lane->solver, formula, race->declared,
                             &race->stop, &lane->stats, &raw, &oom);
  lane->status = status;
  if (oom) {
    lane->lane_oom = true;
    CfIntVec_free(&raw);
    return;
  }
  if (status == CF_RESULT_SAT) {
    if (!cf_normalize_model(&raw, race->declared, &lane->model))
      lane->lane_oom = true;
  }
  CfIntVec_free(&raw);
}

static void* cf_lane_main(void* arg) {
  CfLane* lane = (CfLane*)arg;
  CfRace* race = lane->race;
  uint64_t started;
  bool stop_after = false;
  bool err_stop = false;

  for (;;) {
    bool admitted = false, stopped = false;
    cf_mutex_lock(race->adm_mutex);
    if (lane->admitted) {
      admitted = true;
    } else if (cf_atomic_flag_load(&race->stop)) {
      size_t i;
      for (i = 0; i < race->queue_len; i++) {
        if (race->queue[i] == (int)lane->index) {
          size_t j;
          for (j = i + 1; j < race->queue_len; j++)
            race->queue[j - 1] = race->queue[j];
          race->queue_len--;
          break;
        }
      }
      stopped = true;
    }
    cf_mutex_unlock(race->adm_mutex);
    if (admitted) break;
    if (stopped) {
      lane->status = CF_RESULT_UNKNOWN;
      cf_copy_str(lane->outcome, sizeof(lane->outcome), "aborted_queued");
      cf_copy_str(lane->method, sizeof(lane->method), lane->name);
      return NULL;
    }
    cf_comp_sleep_ms(1);
  }
  if (cf_atomic_flag_load(&race->stop)) {
    lane->status = CF_RESULT_UNKNOWN;
    cf_copy_str(lane->outcome, sizeof(lane->outcome), "aborted_queued");
    cf_copy_str(lane->method, sizeof(lane->method), lane->name);
    cf_release_slot(race);
    return NULL;
  }
  started = cf_now_ns();
  lane->status = CF_RESULT_UNKNOWN;
  if (lane->kind == CF_KIND_SYMMETRY) {
    CfCnfFormula red;
    cf_cnf_formula_init(&red);
    if (!cf_symmetry_preprocess(race->cnf, race->declared, &race->stop, &red)) {
      cf_mutex_lock(race->prep_mutex);
      race->prep_finished = true;
      cf_mutex_unlock(race->prep_mutex);
      lane->lane_oom = true;
    } else {
      cf_mutex_lock(race->prep_mutex);
      if (!cf_atomic_flag_load(&race->stop) &&
          cf_formula_literals(&red) * 4 < cf_formula_literals(race->cnf) * 3) {
        if (cf_cnf_formula_clone(&race->reduced, &red)) {
          race->reduced_set = true;
          cf_atomic_flag_store(&race->reduced_ready, true);
        }
      }
      race->prep_finished = true;
      cf_mutex_unlock(race->prep_mutex);
      cf_lane_solve_on(lane, &red, lane->name);
    }
    cf_cnf_formula_free(&red);
  } else if (lane->kind == CF_KIND_REASSIGNED) {
    CfIntVec ls_model;
    bool found;
    memset(&ls_model, 0, sizeof(ls_model));
    found = cf_local_search(race->cnf, race->declared, &race->stop,
                            &race->reduced_ready,
                            cf_worker_seed(race->opts->seed,
                                           CF_STREAM_LOCAL_SEARCH),
                            &ls_model);
    if (found) {
      lane->status = CF_RESULT_SAT;
      cf_copy_str(lane->method, sizeof(lane->method), "local-search");
      lane->model = ls_model;
      memset(&ls_model, 0, sizeof(ls_model));
    } else {
      CfCnfFormula red;
      bool have_red = false;
      cf_cnf_formula_init(&red);
      for (;;) {
        bool done = false;
        cf_mutex_lock(race->prep_mutex);
        done = race->prep_finished || cf_atomic_flag_load(&race->stop);
        cf_mutex_unlock(race->prep_mutex);
        if (done) break;
        cf_comp_sleep_ms(1);
      }
      cf_mutex_lock(race->prep_mutex);
      if (race->reduced_set) {
        if (cf_cnf_formula_clone(&red, &race->reduced))
          have_red = true;
        else
          lane->lane_oom = true;
      }
      cf_mutex_unlock(race->prep_mutex);
      if (have_red && !lane->lane_oom) cf_lane_solve_on(lane, &red, lane->name);
      cf_cnf_formula_free(&red);
    }
    CfIntVec_free(&ls_model);
  } else {
    cf_lane_solve_on(lane, race->cnf, lane->name);
  }
  lane->wall_s = (double)(cf_now_ns() - started) / 1000000000.0;
  cf_copy_str(lane->outcome, sizeof(lane->outcome),
              lane->lane_oom ? "exception"
              : lane->status == CF_RESULT_SAT ? "sat"
              : lane->status == CF_RESULT_UNSAT ? "unsat"
                                                 : "unknown");
  if (lane->lane_oom) {
    cf_lane_record_error(race, "out of memory");
    err_stop = true;
  } else if (lane->status == CF_RESULT_SAT &&
             !cf_competitive_valid_model(race->cnf, lane->model.data,
                                         lane->model.len, race->declared)) {
    cf_lane_record_error(
        race,
        "competitive lane returned a SAT model that does not satisfy "
        "the original CNF");
  } else if (lane->status == CF_RESULT_SAT ||
             lane->status == CF_RESULT_UNSAT) {
    cf_mutex_lock(race->race_mutex);
    if (!race->has_winner) {
      race->has_winner = true;
      race->winner_status = lane->status;
      race->winner_stats = lane->stats;
      cf_copy_str(race->winner_method, sizeof(race->winner_method),
                  lane->method[0] != '\0' ? lane->method : lane->name);
      race->winner_model = lane->model;
      memset(&lane->model, 0, sizeof(lane->model));
      stop_after = true;
    }
    cf_mutex_unlock(race->race_mutex);
  }
  if (stop_after || err_stop) cf_race_stop_all(race);
  cf_release_slot(race);
  return NULL;
}

static bool cf_race_launch(CfRace* race, const char* name, int kind,
                           uint64_t stream) {
  CfLane* lane;
  CfSolver* solver;
  if (race->lanes_len >= CF_COMP_MAX_LANES) return false;
  solver = cf_make_solver(race, kind, stream);
  if (solver == NULL || race->oom) return false;
  lane = &race->lanes[race->lanes_len];
  memset(lane, 0, sizeof(*lane));
  lane->race = race;
  lane->index = race->lanes_len;
  lane->name = name;
  lane->kind = kind;
  lane->stream = stream;
  lane->solver = solver;
  lane->status = CF_RESULT_UNKNOWN;
  cf_copy_str(lane->method, sizeof(lane->method), name);
  race->lanes_len++;
  cf_mutex_lock(race->adm_mutex);
  if (race->adm_running < race->budget && race->queue_len == 0) {
    lane->admitted = true;
    race->adm_running++;
  } else {
    race->queue[race->queue_len++] = (int)lane->index;
  }
  cf_mutex_unlock(race->adm_mutex);
  lane->launched = true;
  if (!cf_thread_create(&lane->thread, cf_lane_main, lane)) {
    lane->lane_oom = true;
    lane->thread = NULL;
    cf_copy_str(lane->outcome, sizeof(lane->outcome), "exception");
    cf_lane_record_error(race, "cannot start competitive lane thread");
    return false;
  }
  return true;
}

static void cf_join_lanes(CfRace* race) {
  size_t i;
  for (i = 0; i < race->lanes_len; i++) {
    if (race->lanes[i].thread != NULL) {
      cf_thread_join(race->lanes[i].thread, NULL);
      race->lanes[i].thread = NULL;
    }
  }
}

static void cf_add_ge_pending(CfRace* race, const CfXorGaussResult* g) {
  race->xor_ge_pending.ge_rows_touched += g->ge_rows_touched;
  race->xor_ge_pending.ge_row_entries_scanned += g->ge_row_entries_scanned;
  race->xor_ge_pending.ge_wordops += g->ge_wordops;
  race->xor_ge_pending.ge_det_visits_prim += g->ge_det_visits_prim;
  race->xor_ge_pending.ge_det_visits_win += g->ge_det_visits_win;
  race->xor_ge_pending.ge_abstain_cap_visits_prim +=
      g->ge_abstain_cap_visits_prim;
  race->xor_ge_pending.ge_abstain_cap_visits_win +=
      g->ge_abstain_cap_visits_win;
  race->xor_ge_pending.ge_abstain_matrix_cap += g->ge_abstain_matrix_cap;
}

static void cf_attach_router(CfRace* race, CfCompetitiveResult* result) {
  const char* rule, *tier, *reason;
  bool prim_inc;
  if (strcmp(result->method, "xor-gauss") != 0) {
    result->stats.ge_rows_touched += race->xor_ge_pending.ge_rows_touched;
    result->stats.ge_row_entries_scanned +=
        race->xor_ge_pending.ge_row_entries_scanned;
    result->stats.ge_wordops += race->xor_ge_pending.ge_wordops;
    result->stats.ge_det_visits_prim +=
        race->xor_ge_pending.ge_det_visits_prim;
    result->stats.ge_det_visits_win += race->xor_ge_pending.ge_det_visits_win;
    result->stats.ge_abstain_cap_visits_prim +=
        race->xor_ge_pending.ge_abstain_cap_visits_prim;
    result->stats.ge_abstain_cap_visits_win +=
        race->xor_ge_pending.ge_abstain_cap_visits_win;
    result->stats.ge_abstain_matrix_cap +=
        race->xor_ge_pending.ge_abstain_matrix_cap;
  }
  if (!race->has_router) return;
  prim_inc = race->router_fp.gf2_inconsistent || race->router_prim;
  cf_eval_router_tier(&race->router_fp, prim_inc,
                      race->opts->proof_requested || race->opts->certified,
                      &rule, &tier, &reason);
  cf_copy_str(result->router_strategy, sizeof(result->router_strategy), rule);
  cf_copy_str(result->router_tier, sizeof(result->router_tier), tier);
  cf_copy_str(result->router_reason, sizeof(result->router_reason), reason);
  result->has_router = true;
  result->fp_vars = race->router_fp.vars;
  result->fp_clauses = race->router_fp.clauses;
  result->fp_lits = race->router_fp.lits;
  result->fp_avglen = race->router_fp.avglen;
  result->fp_fracbin = race->router_fp.fracbin;
  result->fp_xor3 = race->router_fp.xor3;
  result->fp_xor2 = race->router_fp.xor2;
  result->fp_occmax = race->router_fp.occmax;
  result->fp_occmed = race->router_fp.occmed;
  result->fp_pairmax = race->router_fp.pairmax;
  result->fp_paircapped = race->router_fp.paircapped;
  result->fp_small = race->router_fp.small;
  result->fp_prim_inconsistent = prim_inc;
  result->fp_seconds = race->router_fp.seconds;
  fprintf(race->log,
          "c router_strategy rule=%s tier=%s reason=%s vars=%llu clauses=%llu "
          "lits=%llu avglen=%g fracbin=%g xor3=%llu xor2=%llu occmax=%llu "
          "occmed=%llu pairmax=%llu paircapped=%d small=%d "
          "prim_inconsistent=%d gf2capped=%d aux=%zu featblocks=%zu fps=%g\n",
          rule, tier, reason, (unsigned long long)race->router_fp.vars,
          (unsigned long long)race->router_fp.clauses,
          (unsigned long long)race->router_fp.lits, race->router_fp.avglen,
          race->router_fp.fracbin, (unsigned long long)race->router_fp.xor3,
          (unsigned long long)race->router_fp.xor2,
          (unsigned long long)race->router_fp.occmax,
          (unsigned long long)race->router_fp.occmed,
          (unsigned long long)race->router_fp.pairmax,
          race->router_fp.paircapped ? 1 : 0, race->router_fp.small ? 1 : 0,
          prim_inc ? 1 : 0, race->router_fp.gf2_capped ? 1 : 0,
          race->router_aux, race->router_feat, race->router_fp.seconds);
  fflush(race->log);
}

typedef struct {
  CfRace* race;
  CfAtomicFlag halted;
  uint64_t deadline_ns;
} CfCompWatchdog;

static void* cf_comp_watchdog_main(void* arg) {
  CfCompWatchdog* w = (CfCompWatchdog*)arg;
  while (!cf_atomic_flag_load(&w->halted)) {
    if (cf_now_ns() >= w->deadline_ns) {
      cf_race_stop_all(w->race);
      break;
    }
    cf_comp_sleep_ms(5);
  }
  return NULL;
}

static uint64_t cf_sat_add_u64(uint64_t a, uint64_t b) {
  return UINT64_MAX - a < b ? UINT64_MAX : a + b;
}
static uint64_t cf_sat_mul_u64(uint64_t a, uint64_t b) {
  return b != 0 && a > UINT64_MAX / b ? UINT64_MAX : a * b;
}

bool cf_competitive_search(const CfCnfFormula* cnf,
                           int32_t declared_variables,
                           const CfCompetitiveOptions* options,
                           const CfOptions* base_options, FILE* log,
                           CfCompetitiveResult* result) {
  CfRace race;
  CfCompWatchdog watchdog;
  CfThread* watchdog_thread = NULL;
  bool watchdog_started = false;
  bool proof_backed_required, fence_specialists, fence_xor;
  bool memory_guard_sequential = false;
  bool cascade_effective, race_will_run;
  bool can_symmetry;
  double limit;
  uint64_t det_api_deadline = 0;
  CfSolver* orig_solver = NULL;
  size_t i;
  bool ret_ok = false;

  memset(&race, 0, sizeof(race));
  memset(&watchdog, 0, sizeof(watchdog));
  race.cnf = cnf;
  race.declared = declared_variables;
  race.opts = options;
  race.base = base_options;
  race.log = log != NULL ? log : stderr;
  cf_atomic_flag_init(&race.stop);
  cf_atomic_flag_init(&race.reduced_ready);
  cf_cnf_formula_init(&race.reduced);
  if (!cf_mutex_create(&race.adm_mutex) || !cf_mutex_create(&race.race_mutex) ||
      !cf_mutex_create(&race.prep_mutex)) {
    result->oom = true;
    goto cleanup_early;
  }

  proof_backed_required = options->proof_requested || options->certified;
  fence_specialists = proof_backed_required;
  fence_xor = proof_backed_required; /* no GF(2) builder retain in A */
  if (fence_specialists &&
      ((options->xor_gauss && fence_xor) || options->feature_transform ||
       options->binary_factor || options->specialists ||
       options->iterative_symmetry)) {
    fprintf(race.log,
            "c proof-backed: specialist lanes fenced off (no RUP derivation "
            "against original clauses)\n");
    fflush(race.log);
  }
  limit = options->time_limit_seconds;
  if (!isfinite(limit) || !(limit >= 0.0) || limit >= 1e9) {
    result->failed = true;
    cf_copy_str(result->error, sizeof(result->error),
                "invalid competitive search time limit");
    goto cleanup_early;
  }
  race.entry_ns = cf_now_ns();
  race.deadline_ns = UINT64_MAX;
  race.detector_deadline_ns = UINT64_MAX;
  if (limit > 0) {
    double reserve_s = limit * 0.1;
    double budget_s;
    uint64_t dl;
    if (reserve_s < 1.0) reserve_s = 1.0;
    budget_s = limit * 0.5;
    if (limit - reserve_s < budget_s) budget_s = limit - reserve_s;
    if (budget_s < 0) budget_s = 0;
    if (budget_s > 2.0) budget_s = 2.0;
    dl = race.entry_ns + (uint64_t)(limit * 1000000000.0);
    race.deadline_ns = dl < race.entry_ns ? UINT64_MAX : dl;
    dl = race.entry_ns + (uint64_t)(budget_s * 1000000000.0);
    race.detector_deadline_ns = dl < race.entry_ns && budget_s > 0
                                     ? UINT64_MAX
                                     : dl;
    det_api_deadline = race.detector_deadline_ns;
  }
  if (declared_variables < 0) {
    result->failed = true;
    cf_copy_str(result->error, sizeof(result->error),
                "invalid CNF variable count");
    goto cleanup_early;
  }
  for (i = 0; i < cnf->len; i++) {
    size_t j;
    for (j = 0; j < cnf->clauses[i].len; j++) {
      int32_t lit = cnf->clauses[i].data[j];
      if (lit == 0 || lit < -declared_variables || lit > declared_variables) {
        result->failed = true;
        cf_copy_str(result->error, sizeof(result->error),
                    "CNF literal outside the declared variable range");
        goto cleanup_early;
      }
    }
  }
  /* thread budget + memory guard */
  race.budget = cf_competitive_thread_budget(options->max_threads);
  {
    uint64_t total_lits = cf_formula_literals(cnf);
    uint64_t per_lane = cf_sat_add_u64(
        cf_sat_mul_u64((uint64_t)(declared_variables > 0 ? declared_variables : 0),
                       256),
        cf_sat_mul_u64(total_lits, 4));
    uint64_t baseline = cf_process_memory_bytes();
    uint64_t available = cf_available_memory_bytes();
    if (available > 0 && per_lane > 0) {
      uint64_t extra = (uint64_t)((long double)available * 0.85L);
      uint64_t budget_bytes = cf_sat_add_u64(baseline, extra);
      uint64_t admitted = budget_bytes / per_lane;
      if (admitted == 0) {
        memory_guard_sequential = true;
        race.budget = 1;
        fprintf(race.log,
                "c competitive memory guard: per-lane estimate %llu bytes "
                "exceeds budget %llu bytes (baseline %llu + 0.85*available "
                "%llu, vars=%d lits=%llu); parallel race refused, sequential "
                "competitive path used\n",
                (unsigned long long)per_lane,
                (unsigned long long)budget_bytes,
                (unsigned long long)baseline,
                (unsigned long long)available, declared_variables,
                (unsigned long long)total_lits);
      } else if (admitted < race.budget) {
        size_t before = race.budget;
        race.budget = (size_t)admitted;
        fprintf(race.log,
                "c competitive memory guard: lane budget reduced %zu -> %zu "
                "(per-lane estimate %llu bytes, budget %llu bytes, vars=%d "
                "lits=%llu)\n",
                before, race.budget, (unsigned long long)per_lane,
                (unsigned long long)budget_bytes, declared_variables,
                (unsigned long long)total_lits);
      }
      fflush(race.log);
    }
  }
  cascade_effective = options->cascade && !memory_guard_sequential;
  race_will_run = cascade_effective;

  /* deadline watchdog */
  if (race.deadline_ns != UINT64_MAX) {
    watchdog.race = &race;
    watchdog.deadline_ns = race.deadline_ns;
    cf_atomic_flag_init(&watchdog.halted);
    if (!cf_thread_create(&watchdog_thread, cf_comp_watchdog_main, &watchdog)) {
      result->failed = true;
      cf_copy_str(result->error, sizeof(result->error),
                  "cannot start --time-limit watchdog");
      goto cleanup_early;
    }
    watchdog_started = true;
  }
  /* router fingerprint (after watchdog, before baseline launch) */
  if (options->router_shadow) {
    if (!cf_compute_router(cnf, declared_variables,
                           race.detector_deadline_ns, &race.stop,
                           &race.router_fp)) {
      result->oom = true;
      goto cleanup;
    }
    race.has_router = true;
  }
  orig_solver = cf_make_solver(&race, CF_KIND_ORIGINAL, CF_STREAM_ORIGINAL);
  if (orig_solver == NULL || race.oom) {
    result->oom = true;
    goto cleanup;
  }
  can_symmetry = cf_comp_small_formula(cnf, declared_variables);

  if (race_will_run) {
    if (!cf_race_launch(&race, "seqbest-cdcl", CF_KIND_SEQ_BEST,
                        CF_STREAM_SEQBEST) ||
        !cf_race_launch(&race, "default-clone", CF_KIND_DEFAULT_CLONE,
                        CF_STREAM_DEFAULT_CLONE)) {
      result->oom = true;
      cf_race_stop_all(&race);
      cf_join_lanes(&race);
      goto cleanup;
    }
    if (options->elimsub_lane &&
        !cf_race_launch(&race, "elimsub-cdcl", CF_KIND_ELIMSUB,
                        CF_STREAM_ELIMSUB)) {
      result->oom = true;
      cf_race_stop_all(&race);
      cf_join_lanes(&race);
      goto cleanup;
    }
    fprintf(race.log,
            "c baseline_lanes_started seqbest-cdcl default-clone elapsed=%g\n",
            (double)(cf_now_ns() - race.entry_ns) / 1000000000.0);
    fflush(race.log);
  }

  /* Detector prologue, upstream order: xor, feature, binary, specialists. */
  if (options->xor_gauss && !fence_xor &&
      (race.detector_deadline_ns == UINT64_MAX ||
       cf_now_ns() < race.detector_deadline_ns) &&
      !cf_atomic_flag_load(&race.stop)) {
    CfXorGaussResult xres;
    bool analyzed;
    cf_xor_gauss_result_init(&xres);
    analyzed = cf_analyze_xor_gauss(cnf, 0, 6, 200000, det_api_deadline,
                                    NULL, &xres);
    if (!analyzed) {
      cf_xor_gauss_result_free(&xres);
      result->oom = true;
      if (race_will_run) {
        cf_race_stop_all(&race);
        cf_join_lanes(&race);
      }
      goto cleanup;
    }
    race.router_prim = xres.prim_inconsistent;
    cf_add_ge_pending(&race, &xres);
    if (xres.inconsistent && cf_now_ns() < race.deadline_ns &&
        !cf_atomic_flag_load(&race.stop)) {
      result->status = CF_RESULT_UNSAT;
      cf_copy_str(result->method, sizeof(result->method), "xor-gauss");
      result->xor_blocks = xres.blocks;
      result->xor_super_vars = xres.super_vars;
      result->xor_rank = xres.rank;
      result->xor_prim_blocks = xres.prim_blocks;
      result->xor_prim_vars = xres.prim_vars;
      result->xor_prim_rank = xres.prim_rank;
      result->stats.ge_rows_touched = xres.ge_rows_touched;
      result->stats.ge_row_entries_scanned = xres.ge_row_entries_scanned;
      result->stats.ge_wordops = xres.ge_wordops;
      result->stats.ge_det_visits_prim = xres.ge_det_visits_prim;
      result->stats.ge_det_visits_win = xres.ge_det_visits_win;
      result->stats.ge_abstain_cap_visits_prim =
          xres.ge_abstain_cap_visits_prim;
      result->stats.ge_abstain_cap_visits_win = xres.ge_abstain_cap_visits_win;
      result->stats.ge_abstain_matrix_cap = xres.ge_abstain_matrix_cap;
      cf_xor_gauss_result_free(&xres);
      if (race_will_run) {
        cf_race_stop_all(&race);
        cf_join_lanes(&race);
        if (race.has_winner) {
          result->status = race.winner_status;
          result->stats = race.winner_stats;
          cf_copy_str(result->method, sizeof(result->method),
                      race.winner_method);
          result->model = race.winner_model;
          memset(&race.winner_model, 0, sizeof(race.winner_model));
          result->xor_blocks = 0;
          result->xor_super_vars = 0;
          result->xor_rank = 0;
          result->xor_prim_blocks = 0;
          result->xor_prim_vars = 0;
          result->xor_prim_rank = 0;
        }
      }
      cf_attach_router(&race, result);
      ret_ok = true;
      goto cleanup;
    }
    cf_xor_gauss_result_free(&xres);
  }
  if (options->feature_transform && !fence_specialists &&
      (race.detector_deadline_ns == UINT64_MAX ||
       cf_now_ns() < race.detector_deadline_ns) &&
      !cf_atomic_flag_load(&race.stop)) {
    CfFeatureTransformResult fres;
    bool analyzed;
    cf_feature_transform_result_init(&fres);
    analyzed = cf_analyze_feature_transform(cnf, declared_variables,
                                            det_api_deadline, NULL, &fres);
    if (!analyzed) {
      cf_feature_transform_result_free(&fres);
      result->oom = true;
      if (race_will_run) {
        cf_race_stop_all(&race);
        cf_join_lanes(&race);
      }
      goto cleanup;
    }
    if (fres.has_transform && cf_now_ns() < race.deadline_ns)
      race.router_feat = fres.blocks;
    /* Part A: the transformed race lane is Phase 11B; the detect
     * above is the upstream prologue stage. */
    cf_feature_transform_result_free(&fres);
  }
  if (options->binary_factor && !fence_specialists &&
      (race.detector_deadline_ns == UINT64_MAX ||
       cf_now_ns() < race.detector_deadline_ns) &&
      !cf_atomic_flag_load(&race.stop)) {
    CfBinaryFactorResult bres;
    CfBinaryFactorOptions bopts = cf_binary_factor_options_default();
    bool analyzed;
    cf_binary_factor_result_init(&bres);
    analyzed = cf_analyze_binary_factor(cnf, declared_variables, &bopts,
                                        det_api_deadline, NULL, &bres);
    if (!analyzed) {
      cf_binary_factor_result_free(&bres);
      result->oom = true;
      if (race_will_run) {
        cf_race_stop_all(&race);
        cf_join_lanes(&race);
      }
      goto cleanup;
    }
    if (bres.has_transform && !bres.deadline_exceeded &&
        cf_now_ns() < race.deadline_ns) {
      double reduction_pct =
          bres.binary_before > 0
              ? 100.0 * (double)(bres.binary_before - bres.binary_after) /
                    (double)bres.binary_before
              : 0.0;
      bool admitted = options->binary_factor_gate_pct <= 0 ||
                      reduction_pct >= options->binary_factor_gate_pct ||
                      bres.aux_vars >= 100;
      race.router_aux = bres.aux_vars;
      fprintf(race.log,
              "c binary-factor admission aux=%zu binary_before=%zu "
              "binary_after=%zu reduction_pct=%.1f admitted=%d gate=%g\n",
              bres.aux_vars, bres.binary_before, bres.binary_after,
              reduction_pct, admitted ? 1 : 0,
              options->binary_factor_gate_pct);
      fflush(race.log);
      /* Part A: factored race lane deferred to Phase 11B. */
    }
    cf_binary_factor_result_free(&bres);
  }
  if (options->specialists && !fence_specialists &&
      (race.detector_deadline_ns == UINT64_MAX ||
       cf_now_ns() < race.detector_deadline_ns) &&
      !cf_atomic_flag_load(&race.stop)) {
    CfSpecialistResult sres;
    bool verdict;
    cf_specialist_result_init(&sres);
    if (!cf_specialize(cnf, declared_variables, race.detector_deadline_ns,
                       &race.stop, &sres)) {
      CfIntVec_free(&sres.model);
      result->oom = true;
      if (race_will_run) {
        cf_race_stop_all(&race);
        cf_join_lanes(&race);
      }
      goto cleanup;
    }
    verdict =
        sres.status == CF_RESULT_UNSAT ||
        (sres.status == CF_RESULT_SAT &&
         cf_competitive_valid_model(cnf, sres.model.data, sres.model.len,
                                    declared_variables));
    if (verdict && cf_now_ns() < race.deadline_ns &&
        !cf_atomic_flag_load(&race.stop)) {
      result->status = sres.status;
      cf_copy_str(result->method, sizeof(result->method), sres.method);
      result->model = sres.model;
      memset(&sres.model, 0, sizeof(CfIntVec));
      if (race_will_run) {
        cf_race_stop_all(&race);
        cf_join_lanes(&race);
        if (race.has_winner) {
          CfIntVec_free(&result->model);
          result->status = race.winner_status;
          result->stats = race.winner_stats;
          cf_copy_str(result->method, sizeof(result->method),
                      race.winner_method);
          result->model = race.winner_model;
          memset(&race.winner_model, 0, sizeof(race.winner_model));
        }
      }
      CfIntVec_free(&sres.model);
      cf_attach_router(&race, result);
      ret_ok = true;
      goto cleanup;
    }
    CfIntVec_free(&sres.model);
  }
  fprintf(race.log, "c detector_seconds %g\n",
          (double)(cf_now_ns() - race.entry_ns) / 1000000000.0);
  fflush(race.log);

  if (!race_will_run) {
    /* Sequential competitive path. */
    if (options->iterative_symmetry && can_symmetry && !fence_specialists) {
      CfCnfFormula reduced_formula;
      CfStats st;
      CfIntVec raw, model_norm;
      bool oom = false;
      int status;
      uint64_t wall_started;
      cf_cnf_formula_init(&reduced_formula);
      memset(&raw, 0, sizeof(raw));
      memset(&model_norm, 0, sizeof(model_norm));
      if (!cf_symmetry_preprocess(cnf, declared_variables, &race.stop,
                                  &reduced_formula)) {
        cf_cnf_formula_free(&reduced_formula);
        result->oom = true;
        goto cleanup;
      }
      wall_started = cf_now_ns();
      status = cf_feed_and_solve(orig_solver, &reduced_formula,
                                 declared_variables, &race.stop, &st, &raw,
                                 &oom);
      if (oom) {
        cf_cnf_formula_free(&reduced_formula);
        CfIntVec_free(&raw);
        result->oom = true;
        goto cleanup;
      }
      if (status == CF_RESULT_SAT &&
          !cf_normalize_model(&raw, declared_variables, &model_norm)) {
        cf_cnf_formula_free(&reduced_formula);
        CfIntVec_free(&raw);
        CfIntVec_free(&model_norm);
        result->oom = true;
        goto cleanup;
      }
      CfIntVec_free(&raw);
      if (status != CF_RESULT_SAT ||
          cf_competitive_valid_model(cnf, model_norm.data, model_norm.len,
                                     declared_variables)) {
        result->status = status;
        result->stats = st;
        cf_copy_str(result->method, sizeof(result->method),
                    "iterative-symmetry");
        result->model = model_norm;
        memset(&model_norm, 0, sizeof(model_norm));
        if (status == CF_RESULT_UNKNOWN) {
          result->lanes =
              (CfCompetitiveLaneSummary*)malloc(sizeof(CfCompetitiveLaneSummary));
          if (result->lanes == NULL) {
            result->oom = true;
            cf_cnf_formula_free(&reduced_formula);
            goto cleanup;
          }
          result->lanes_len = 1;
          cf_copy_str(result->lanes[0].method, sizeof(result->lanes[0].method),
                      "iterative-symmetry");
          result->lanes[0].conflicts = st.conflicts;
          result->lanes[0].wall_s =
              (double)(cf_now_ns() - wall_started) / 1000000000.0;
          cf_copy_str(result->lanes[0].outcome, sizeof(result->lanes[0].outcome),
                      "unknown");
        }
        cf_cnf_formula_free(&reduced_formula);
        CfIntVec_free(&model_norm);
        cf_attach_router(&race, result);
        ret_ok = true;
        goto cleanup;
      }
      CfIntVec_free(&model_norm);
      cf_cnf_formula_free(&reduced_formula);
      {
        CfSolver* fallback = cf_make_solver(&race, CF_KIND_ORIGINAL,
                                            CF_STREAM_FALLBACK);
        CfStats fst;
        CfIntVec fraw, fmodel;
        bool foom = false;
        int fstatus;
        memset(&fraw, 0, sizeof(fraw));
        memset(&fmodel, 0, sizeof(fmodel));
        if (fallback == NULL || race.oom) {
          result->oom = true;
          goto cleanup;
        }
        wall_started = cf_now_ns();
        fstatus = cf_feed_and_solve(fallback, cnf, declared_variables,
                                    &race.stop, &fst, &fraw, &foom);
        if (foom) {
          CfIntVec_free(&fraw);
          result->oom = true;
          goto cleanup;
        }
        if (fstatus == CF_RESULT_SAT &&
            !cf_normalize_model(&fraw, declared_variables, &fmodel)) {
          CfIntVec_free(&fraw);
          result->oom = true;
          goto cleanup;
        }
        CfIntVec_free(&fraw);
        if (fstatus == CF_RESULT_SAT &&
            !cf_competitive_valid_model(cnf, fmodel.data, fmodel.len,
                                        declared_variables)) {
          CfIntVec_free(&fmodel);
          result->failed = true;
          cf_copy_str(result->error, sizeof(result->error),
                      "CDCL model does not satisfy the original CNF");
          goto cleanup;
        }
        result->status = fstatus;
        result->stats = fst;
        cf_copy_str(result->method, sizeof(result->method), "cdcl");
        result->model = fmodel;
        memset(&fmodel, 0, sizeof(fmodel));
        if (fstatus == CF_RESULT_UNKNOWN) {
          result->lanes =
              (CfCompetitiveLaneSummary*)malloc(sizeof(CfCompetitiveLaneSummary));
          if (result->lanes == NULL) {
            result->oom = true;
            goto cleanup;
          }
          result->lanes_len = 1;
          cf_copy_str(result->lanes[0].method, sizeof(result->lanes[0].method),
                      "cdcl");
          result->lanes[0].conflicts = fst.conflicts;
          result->lanes[0].wall_s =
              (double)(cf_now_ns() - wall_started) / 1000000000.0;
          cf_copy_str(result->lanes[0].outcome, sizeof(result->lanes[0].outcome),
                      "unknown");
        }
        CfIntVec_free(&fmodel);
        cf_attach_router(&race, result);
        ret_ok = true;
        goto cleanup;
      }
    }
    {
      CfStats st;
      CfIntVec raw, model_norm;
      bool oom = false;
      int status;
      uint64_t wall_started = cf_now_ns();
      memset(&raw, 0, sizeof(raw));
      memset(&model_norm, 0, sizeof(model_norm));
      status = cf_feed_and_solve(orig_solver, cnf, declared_variables,
                                 &race.stop, &st, &raw, &oom);
      if (oom) {
        CfIntVec_free(&raw);
        result->oom = true;
        goto cleanup;
      }
      if (status == CF_RESULT_SAT &&
          !cf_normalize_model(&raw, declared_variables, &model_norm)) {
        CfIntVec_free(&raw);
        CfIntVec_free(&model_norm);
        result->oom = true;
        goto cleanup;
      }
      CfIntVec_free(&raw);
      if (status == CF_RESULT_SAT &&
          !cf_competitive_valid_model(cnf, model_norm.data, model_norm.len,
                                      declared_variables)) {
        CfIntVec_free(&model_norm);
        result->failed = true;
        cf_copy_str(result->error, sizeof(result->error),
                    "CDCL model does not satisfy the original CNF");
        goto cleanup;
      }
      result->status = status;
      result->stats = st;
      cf_copy_str(result->method, sizeof(result->method), "cdcl");
      result->model = model_norm;
      memset(&model_norm, 0, sizeof(model_norm));
      if (status == CF_RESULT_UNKNOWN) {
        result->lanes =
            (CfCompetitiveLaneSummary*)malloc(sizeof(CfCompetitiveLaneSummary));
        if (result->lanes == NULL) {
          result->oom = true;
          goto cleanup;
        }
        result->lanes_len = 1;
        cf_copy_str(result->lanes[0].method, sizeof(result->lanes[0].method),
                    "cdcl");
        result->lanes[0].conflicts = st.conflicts;
        result->lanes[0].wall_s =
            (double)(cf_now_ns() - wall_started) / 1000000000.0;
        cf_copy_str(result->lanes[0].outcome, sizeof(result->lanes[0].outcome),
                    "unknown");
      }
      CfIntVec_free(&model_norm);
      cf_attach_router(&race, result);
      ret_ok = true;
      goto cleanup;
    }
  }

  /* Race: remaining lanes in upstream launch (priority) order. */
  if (cascade_effective &&
      !cf_race_launch(&race, "preprocessed-cdcl", CF_KIND_PREPROCESSED,
                      CF_STREAM_PREPROCESSED)) {
    result->oom = race.oom;
    if (!result->oom) {
      result->failed = true;
      cf_copy_str(result->error, sizeof(result->error), race.error);
    }
    cf_race_stop_all(&race);
    cf_join_lanes(&race);
    goto cleanup;
  }
  if (!cf_race_launch(&race, "original-cdcl", CF_KIND_ORIGINAL,
                      CF_STREAM_ORIGINAL)) {
    result->oom = race.oom;
    if (!result->oom) {
      result->failed = true;
      cf_copy_str(result->error, sizeof(result->error), race.error);
    }
    cf_race_stop_all(&race);
    cf_join_lanes(&race);
    goto cleanup;
  }
  if (can_symmetry && !fence_specialists && cascade_effective &&
      !cf_race_launch(&race, "symmetry-preprocessed-cdcl", CF_KIND_SYMMETRY,
                      CF_STREAM_SYMMETRY)) {
    result->oom = race.oom;
    cf_race_stop_all(&race);
    cf_join_lanes(&race);
    goto cleanup;
  }
  if (cascade_effective && can_symmetry && !fence_specialists &&
      !cf_race_launch(&race, "reassigned-cdcl", CF_KIND_REASSIGNED,
                      CF_STREAM_REASSIGNED)) {
    result->oom = race.oom;
    cf_race_stop_all(&race);
    cf_join_lanes(&race);
    goto cleanup;
  }
  cf_join_lanes(&race);
  if (race.has_winner) {
    result->status = race.winner_status;
    result->stats = race.winner_stats;
    cf_copy_str(result->method, sizeof(result->method), race.winner_method);
    result->model = race.winner_model;
    memset(&race.winner_model, 0, sizeof(race.winner_model));
    cf_attach_router(&race, result);
    ret_ok = true;
    goto cleanup;
  }
  if (race.has_error) {
    result->failed = true;
    cf_copy_str(result->error, sizeof(result->error), race.error);
    goto cleanup;
  }
  result->status = CF_RESULT_UNKNOWN;
  cf_copy_str(result->method, sizeof(result->method), "cdcl");
  {
    CfStats agg;
    memset(&agg, 0, sizeof(agg));
    if (race.lanes_len != 0) {
      result->lanes = (CfCompetitiveLaneSummary*)malloc(
          race.lanes_len * sizeof(CfCompetitiveLaneSummary));
      if (result->lanes == NULL) {
        result->oom = true;
        goto cleanup;
      }
      result->lanes_len = race.lanes_len;
      for (i = 0; i < race.lanes_len; i++) {
        CfLane* lane = &race.lanes[i];
        cf_stats_add(&agg, &lane->stats);
        cf_copy_str(result->lanes[i].method, sizeof(result->lanes[i].method),
                    lane->method[0] != '\0' ? lane->method : lane->name);
        result->lanes[i].conflicts = lane->stats.conflicts;
        result->lanes[i].wall_s = lane->wall_s;
        cf_copy_str(result->lanes[i].outcome, sizeof(result->lanes[i].outcome),
                    lane->outcome[0] != '\0' ? lane->outcome : "unknown");
      }
    }
    result->stats = agg;
  }
  cf_attach_router(&race, result);
  ret_ok = true;

cleanup:
  if (watchdog_started) {
    cf_atomic_flag_store(&watchdog.halted, true);
    cf_thread_join(watchdog_thread, NULL);
    watchdog_thread = NULL;
    watchdog_started = false;
  }
  cf_join_lanes(&race);
  for (i = 0; i < race.lanes_len; i++) CfIntVec_free(&race.lanes[i].model);
  CfIntVec_free(&race.winner_model);
  cf_cnf_formula_free(&race.reduced);
  for (i = 0; i < race.solvers_len; i++) cf_free(race.solvers[i]);
cleanup_early:
  cf_mutex_destroy(race.adm_mutex);
  cf_mutex_destroy(race.race_mutex);
  cf_mutex_destroy(race.prep_mutex);
  cf_cnf_formula_free(&race.reduced);
  return ret_ok && !result->oom && !result->failed;
}

