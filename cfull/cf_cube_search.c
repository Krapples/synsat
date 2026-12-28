/* cf_cube_search.c - transliteration of cdcl/cube_search.cpp
 * (1177 lines) plus cdcl/worker_seed.hpp. Function names/structure
 * mirror upstream; differences are the C error channels (worker
 * failure slots instead of exceptions) and polling waits instead
 * of condition variables (cf_thread has none; cadences match the
 * upstream wait_for timeouts: 20 ms idle, 200 ms memory, 5 ms
 * startup-load polls standing in for the load notify). */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L /* nanosleep under -std=c17 */
#endif
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#pragma clang diagnostic ignored "-Wfloat-equal"
#endif
#include "cf_cube_search.h"

#include "cf_inprocess.h"    /* freeze / set_inprocessing / eliminated */
#include "cf_memory_info.h"  /* cf_process_memory_bytes / available */
#include "cf_solver.h"
#include "cf_thread.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#endif

/* Package limits (cube_certificate.hpp / cube_search.cpp). */
enum {
  CF_CUBE_MAX_GROUPS = 40,
  CF_CUBE_MAX_PROOF_NODES = 1 << 18,
  CF_CUBE_MAX_NODES_LOG2 = 22
};
#define CF_CUBE_MAX_NODES ((size_t)1 << CF_CUBE_MAX_NODES_LOG2)
#define CF_CUBE_EXCHANGE_BUDGET ((size_t)1000)
#define CF_CUBE_MAX_BUFFERED ((size_t)32768)
#define CF_CUBE_EXCHANGE_INTERVAL_NS (100000000ULL)
/* Poll cadences standing in for the upstream condition variables
 * (ready_.wait_for(kIdlePoll=20ms) with notifies on queue/finish
 * events; monitor_.wait_for(kMemoryPoll=200ms) likewise). Idle and
 * startup polls run finer than the CV timeouts so wake latency
 * tracks the notify case; the memory sampling cadence stays 200ms
 * with 20ms done/deadline slices. */
#define CF_CUBE_IDLE_POLL_MS 5u
#define CF_CUBE_MEMORY_POLL_MS 200u
#define CF_CUBE_MEMORY_SLICE_MS 20u
#define CF_CUBE_STARTUP_POLL_MS 1u
#define CF_CUBE_KMIB (UINT64_C(1) << 20)

static void cf_cube_sleep_ms(unsigned ms) {
#if defined(_WIN32)
  Sleep(ms);
#else
  struct timespec req, rem;
  req.tv_sec = (time_t)(ms / 1000u);
  req.tv_nsec = (long)(ms % 1000u) * 1000000L;
  while (nanosleep(&req, &rem) != 0 && errno == EINTR) req = rem;
#endif
}

/* worker_seed.hpp: offset in the ring of nonzero uint64 values. */
static uint64_t cf_cube_worker_seed(uint64_t seed, uint64_t stream) {
  uint64_t offset, sum;
  if (seed == 0) return 0;
  offset = stream * UINT64_C(0x9e3779b97f4a7c15);
  sum = seed + offset;
  return sum < seed ? sum + 1 : sum;
}

static int32_t cf_cube_abs(int32_t lit) { return lit < 0 ? -lit : lit; }

static bool cf_cube_grow_array(void** data, size_t* cap, size_t need,
                               size_t elem_size) {
  size_t ncap;
  void* next;
  if (need <= *cap) return true;
  if (elem_size != 0 && need > SIZE_MAX / elem_size) return false;
  ncap = *cap != 0 ? *cap : 16;
  while (ncap < need) {
    if (ncap > SIZE_MAX / 2) { ncap = need; break; }
    ncap *= 2;
  }
  next = realloc(*data, ncap * elem_size);
  if (next == NULL) return false;
  *data = next;
  *cap = ncap;
  return true;
}

/* ---------------- nodes / pool / outputs ---------------- */
enum {
  CF_NODE_OPEN = 0,
  CF_NODE_RUNNING = 1,
  CF_NODE_SPLIT = 2,
  CF_NODE_REFUTED = 3
};

typedef struct {
  int parent;
  int depth;
  uint64_t index; /* the choice made at group g is bit g */
  int32_t split_variable;
  int children[2];
  int state;
  int owner;
  bool split_requested;
  bool unsplittable;
  bool cancelled; /* lies below a refuted node */
  uint64_t start_ns;
} CfCubeNode;

typedef struct {
  int32_t* literals; /* owned */
  size_t len;
  int source;
  uint64_t addition;
} CfPoolEntry;

typedef struct {
  int32_t* literals; /* owned */
  size_t len;
} CfOwnedClause;

typedef struct {
  CfOwnedClause* extension;
  size_t ext_len, ext_cap;
  CfLrupLog proof;
  size_t* cubes;
  size_t cubes_len, cubes_cap;
  size_t* depths;
  size_t depths_len, depths_cap;
  CfCubeImport* imports;
  size_t imports_len, imports_cap;
  CfStats stats;
  uint64_t imported;
  bool refuted_formula;
} CfWorkerOutput;

typedef struct CfCubeSearch CfCubeSearch;

typedef struct {
  CfCubeSearch* search;
  int worker;
  bool root;
  /* Solver-thread only (poll fills, import drains). */
  CfPoolEntry* incoming;
  size_t incoming_len, incoming_cap;
  int lbd;
  uint64_t last_exchange_ns;
  bool oom;
} CfExchangeCtx;

struct CfCubeSearch {
  const CfCnfFormula* cnf;
  int32_t variables;
  CfCubeSearchOptions options;
  const CfOptions* base_options;
  int groups;
  int workers;
  bool root; /* worker 0 solves the whole formula */

  /* March index (read-only after build). */
  bool march_ready;
  double* march_log_sigma;          /* per variable, log of sigma */
  size_t* march_clause_start;       /* cleaned clauses CSR */
  size_t march_clause_start_len;
  int32_t* march_clause_lits;
  size_t march_clause_lits_len, march_clause_lits_cap;
  size_t* march_occ_start;
  int32_t* march_occ_clauses;
  size_t march_occ_clauses_len;
  size_t march_total_lits;

  CfMutex* mutex;
  CfCubeNode* nodes;
  size_t nodes_len, nodes_cap;
  int* queue; /* deque via memmove: front at [0] */
  size_t queue_len, queue_cap;
  CfSolver** solvers;
  int* running;
  char* retire;
  char* loaded;
  size_t* cursors;
  int active;
  bool retiring;
  uint64_t limit;
  uint64_t deadline_ns; /* UINT64_MAX: none */
  bool done;
  int status;
  CfIntVec model;
  bool error_set;
  bool error_oom;
  char error_msg[160];
  /* PoolEntry deque: slots [pool_head, pool_head+pool_len). */
  CfPoolEntry* pool;
  size_t pool_head, pool_len, pool_cap;
  size_t pool_base;
  CfWorkerOutput* outputs;
  /* Per-worker failure slots (written by the owning worker only,
   * read under the mutex after run_worker returns). */
  char* fail_set;
  char* fail_alloc;
  char (*fail_msg)[160];
  CfCubeSearchStats stats;
};

/* ---------------- small helpers (lock held unless noted) ---------------- */
static int32_t cf_cube_selector(const CfCubeSearch* s, int group, int choice) {
  return s->variables + 1 + 2 * group + choice;
}
static int cf_cube_group_of(const CfCubeSearch* s, int32_t lit) {
  return (cf_cube_abs(lit) - s->variables - 1) / 2;
}

static bool cf_cube_queue_push_front(CfCubeSearch* s, int id) {
  if (!cf_cube_grow_array((void**)&s->queue, &s->queue_cap, s->queue_len + 1,
                          sizeof(int)))
    return false;
  if (s->queue_len > 0)
    memmove(s->queue + 1, s->queue, s->queue_len * sizeof(int));
  s->queue[0] = id;
  s->queue_len++;
  return true;
}
static bool cf_cube_queue_push_back(CfCubeSearch* s, int id) {
  if (!cf_cube_grow_array((void**)&s->queue, &s->queue_cap, s->queue_len + 1,
                          sizeof(int)))
    return false;
  s->queue[s->queue_len++] = id;
  return true;
}
static int cf_cube_queue_pop_front(CfCubeSearch* s) {
  int id = s->queue[0];
  if (s->queue_len > 1)
    memmove(s->queue, s->queue + 1, (s->queue_len - 1) * sizeof(int));
  s->queue_len--;
  return id;
}

static bool cf_cube_pool_pop_front(CfCubeSearch* s) {
  if (s->pool_len == 0) return false;
  free(s->pool[s->pool_head].literals);
  memset(&s->pool[s->pool_head], 0, sizeof(CfPoolEntry));
  s->pool_head++;
  s->pool_len--;
  s->pool_base++;
  if (s->pool_len == 0) s->pool_head = 0;
  return true;
}
static bool cf_cube_pool_push_back(CfCubeSearch* s, CfPoolEntry entry) {
  size_t need = s->pool_head + s->pool_len + 1;
  if (need > s->pool_cap) {
    /* Compact into a fresh allocation (head slots are dead). */
    size_t ncap = s->pool_cap != 0 ? s->pool_cap * 2 : 1024;
    CfPoolEntry* next;
    while (ncap < need) ncap *= 2;
    next = (CfPoolEntry*)malloc(ncap * sizeof(CfPoolEntry));
    if (next == NULL) return false;
    if (s->pool_len > 0)
      memcpy(next, s->pool + s->pool_head,
             s->pool_len * sizeof(CfPoolEntry));
    free(s->pool);
    s->pool = next;
    s->pool_cap = ncap;
    s->pool_head = 0;
  }
  s->pool[s->pool_head + s->pool_len++] = entry;
  return true;
}

static bool cf_cube_output_push_clause(CfWorkerOutput* out,
                                       const int32_t* clause, size_t n) {
  CfOwnedClause* slot;
  if (!cf_cube_grow_array((void**)&out->extension, &out->ext_cap,
                          out->ext_len + 1, sizeof(CfOwnedClause)))
    return false;
  slot = &out->extension[out->ext_len];
  slot->literals = NULL;
  slot->len = n;
  if (n > 0) {
    slot->literals = (int32_t*)malloc(n * sizeof(int32_t));
    if (slot->literals == NULL) return false;
    memcpy(slot->literals, clause, n * sizeof(int32_t));
  }
  out->ext_len++;
  return true;
}
static bool cf_cube_output_push_size(CfWorkerOutput* out, bool depths,
                                     size_t value) {
  size_t** arr = depths ? &out->depths : &out->cubes;
  size_t* len = depths ? &out->depths_len : &out->cubes_len;
  size_t* cap = depths ? &out->depths_cap : &out->cubes_cap;
  if (!cf_cube_grow_array((void**)arr, cap, *len + 1, sizeof(size_t)))
    return false;
  (*arr)[(*len)++] = value;
  return true;
}

bool cf_cube_search_valid_model(const CfCnfFormula* cnf,
                                const int32_t* model, size_t model_len) {
  size_t i, j;
  if (cnf == NULL) return false;
  for (i = 0; i < cnf->len; i++) {
    bool sat = false;
    for (j = 0; j < cnf->clauses[i].len; j++) {
      int32_t lit = cnf->clauses[i].data[j];
      int32_t var = cf_cube_abs(lit);
      if (var >= 1 && (size_t)(var - 1) < model_len && model != NULL &&
          model[var - 1] == lit) {
        sat = true;
        break;
      }
    }
    if (!sat) return false;
  }
  return true;
}

static void cf_cube_interrupt_owner(CfCubeSearch* s, const CfCubeNode* node) {
  if (node->owner >= 0 && s->solvers != NULL) {
    CfSolver* solver = s->solvers[node->owner];
    if (solver != NULL) cf_solver_interrupt(solver);
  }
}

static void cf_cube_finish(CfCubeSearch* s, int status) {
  int i;
  if (s->done) return;
  s->done = true;
  s->status = status;
  if (s->solvers != NULL) {
    for (i = 0; i < s->workers; i++)
      if (s->solvers[i] != NULL) cf_solver_interrupt(s->solvers[i]);
  }
}

static bool cf_cube_covered(CfCubeSearch* s, int node) {
  for (; node >= 0; node = s->nodes[node].parent)
    if (s->nodes[node].state == CF_NODE_REFUTED) return true;
  return false;
}

/* path_selectors: malloc'd, *out_len set. Caller frees. NULL on OOM. */
static int32_t* cf_cube_path_selectors(CfCubeSearch* s, int node,
                                       size_t* out_len) {
  const CfCubeNode* entry = &s->nodes[node];
  int32_t* literals;
  int group;
  *out_len = (size_t)entry->depth;
  if (entry->depth == 0) return NULL;
  literals = (int32_t*)malloc((size_t)entry->depth * sizeof(int32_t));
  if (literals == NULL) return NULL;
  for (group = 0; group < entry->depth; group++)
    literals[group] =
        cf_cube_selector(s, group, (int)((entry->index >> group) & 1U));
  return literals;
}

/* Returns false only when the queue push fails to allocate. */
static bool cf_cube_requeue(CfCubeSearch* s, int worker, int node) {
  bool ok = true;
  if (node < 0) return true;
  {
    CfCubeNode* entry = &s->nodes[node];
    if (entry->state == CF_NODE_RUNNING && entry->owner == worker &&
        !entry->cancelled && !cf_cube_covered(s, node)) {
      if (cf_cube_queue_push_front(s, node)) {
        entry->state = CF_NODE_OPEN;
        entry->owner = -1;
        entry->split_requested = false;
      } else {
        ok = false;
      }
    }
  }
  s->running[worker] = -1;
  return ok;
}

static bool cf_cube_refute(CfCubeSearch* s, int node) {
  /* Returns false on allocation failure (traversal stack). */
  int* stack = NULL;
  size_t stack_len = 0, stack_cap = 0;
  int child;
  s->nodes[node].state = CF_NODE_REFUTED;
  for (child = 0; child < 2; child++) {
    int c = s->nodes[node].children[child];
    if (c >= 0) {
      if (!cf_cube_grow_array((void**)&stack, &stack_cap, stack_len + 1,
                              sizeof(int))) {
        free(stack);
        return false;
      }
      stack[stack_len++] = c;
    }
  }
  while (stack_len != 0) {
    CfCubeNode* below;
    int id = stack[--stack_len];
    below = &s->nodes[id];
    if (!below->cancelled && below->state != CF_NODE_REFUTED &&
        below->state != CF_NODE_SPLIT) {
      s->stats.cancelled++;
      if (below->state == CF_NODE_RUNNING) cf_cube_interrupt_owner(s, below);
    }
    below->cancelled = true;
    for (child = 0; child < 2; child++) {
      int c = below->children[child];
      if (c >= 0) {
        if (!cf_cube_grow_array((void**)&stack, &stack_cap, stack_len + 1,
                                sizeof(int))) {
          free(stack);
          return false;
        }
        stack[stack_len++] = c;
      }
    }
  }
  free(stack);
  for (int at = node; at > 0;) {
    int parent = s->nodes[at].parent;
    const CfCubeNode* up = &s->nodes[parent];
    if (up->state == CF_NODE_REFUTED) break;
    if (s->nodes[up->children[0]].state != CF_NODE_REFUTED ||
        s->nodes[up->children[1]].state != CF_NODE_REFUTED)
      break;
    s->nodes[parent].state = CF_NODE_REFUTED;
    at = parent;
  }
  if (s->nodes[0].state == CF_NODE_REFUTED) cf_cube_finish(s, CF_RESULT_UNSAT);
  return true;
}

static bool cf_cube_may_split(CfCubeSearch* s, const CfCubeNode* node) {
  size_t cap = s->options.lrup ? (size_t)CF_CUBE_MAX_PROOF_NODES
                               : CF_CUBE_MAX_NODES;
  return !node->unsplittable && !node->cancelled &&
         node->depth < s->groups && s->nodes_len + 2 <= cap;
}

static void cf_cube_request_split(CfCubeSearch* s) {
  uint64_t now = cf_now_ns();
  double minimum_s = s->options.split_seconds;
  int oldest = -1;
  int i;
  for (i = 0; i < s->workers; i++) {
    int id = s->running[i];
    CfCubeNode* node;
    double elapsed_s;
    if (id < 0) continue;
    node = &s->nodes[id];
    if (node->state != CF_NODE_RUNNING || node->split_requested ||
        !cf_cube_may_split(s, node))
      continue;
    elapsed_s = (double)(now - node->start_ns) / 1e9;
    if (elapsed_s < minimum_s) continue;
    if (oldest < 0 || node->start_ns < s->nodes[oldest].start_ns)
      oldest = id;
  }
  if (oldest < 0) return;
  s->nodes[oldest].split_requested = true;
  cf_cube_interrupt_owner(s, &s->nodes[oldest]);
}

/* Worker failure recording (owning thread writes its slot). */
static void cf_cube_set_fail(CfCubeSearch* s, int worker, bool alloc,
                             const char* msg) {
  if (s->fail_set[worker]) return;
  s->fail_set[worker] = 1;
  s->fail_alloc[worker] = alloc ? 1 : 0;
  snprintf(s->fail_msg[worker], sizeof(s->fail_msg[worker]), "%s",
           msg != NULL ? msg : "cube worker failed");
}

/* take_cube: called with the mutex held; returns a node id, -1 when
 * the search is over/retired, or -2 on the out-of-cubes logic
 * failure. Polls at the idle cadence (unlock + sleep + lock). */
static int cf_cube_take_cube(CfCubeSearch* s, int worker) {
  while (!s->done && !s->retire[worker]) {
    bool all_idle = true;
    int i;
    while (s->queue_len != 0) {
      int id = cf_cube_queue_pop_front(s);
      CfCubeNode* node = &s->nodes[id];
      if (node->state != CF_NODE_OPEN || node->cancelled ||
          cf_cube_covered(s, id))
        continue;
      node->state = CF_NODE_RUNNING;
      node->owner = worker;
      node->start_ns = cf_now_ns();
      s->running[worker] = id;
      return id;
    }
    for (i = 0; i < s->workers; i++)
      if (s->running[i] >= 0) all_idle = false;
    if (all_idle) return -2;
    cf_cube_request_split(s);
    cf_mutex_unlock(s->mutex);
    cf_cube_sleep_ms(CF_CUBE_IDLE_POLL_MS);
    cf_mutex_lock(s->mutex);
  }
  return -1;
}

static int cf_cube_cmp_int(const void* a, const void* b) {
  int32_t x = *(const int32_t*)a, y = *(const int32_t*)b;
  return (x > y) - (x < y);
}

/* refuted(): under the mutex. On success returns true and fills
 * *weakening (owned; empty when none needed). On logic/allocation
 * failure records the worker failure and returns false. */
static bool cf_cube_refuted(CfCubeSearch* s, int worker, int node,
                            const int32_t* core, size_t core_len,
                            CfIntVec* weakening) {
  CfWorkerOutput* output = &s->outputs[worker];
  int depth = 0;
  int ancestor, i;
  memset(weakening, 0, sizeof(*weakening));
  s->stats.refuted++;
  if (core_len == 0) { /* the formula itself is refuted */
    output->refuted_formula = true;
    cf_cube_finish(s, CF_RESULT_UNSAT);
    return true;
  }
  for (i = 0; (size_t)i < core_len; i++) {
    int32_t lit = core[i];
    int group = cf_cube_group_of(s, lit);
    if (lit <= s->variables || group >= s->nodes[node].depth) {
      cf_cube_set_fail(s, worker, false,
                       "cube assumption core outside the cube");
      return false;
    }
    if (group + 1 > depth) depth = group + 1;
  }
  ancestor = node;
  while (s->nodes[ancestor].depth > depth)
    ancestor = s->nodes[ancestor].parent;
  if (ancestor != node) s->stats.core_pruned++;
  if (cf_cube_covered(s, ancestor)) return true;
  if (s->options.lrup) {
    if (!cf_cube_output_push_size(output, false,
                                  (size_t)s->nodes[ancestor].index) ||
        !cf_cube_output_push_size(output, true, (size_t)depth)) {
      cf_cube_set_fail(s, worker, true, "out of memory");
      return false;
    }
  }
  if (s->options.lrup && ancestor != node) {
    /* The solver logged the core clause (and its weakening to this
     * cube); derive the exclusion weakening if it differs. */
    size_t excl_len = 0, j;
    int32_t* exclusion = cf_cube_path_selectors(s, ancestor, &excl_len);
    CfIntVec core_clause;
    bool diff;
    memset(&core_clause, 0, sizeof(core_clause));
    if (exclusion == NULL && excl_len != 0) {
      cf_cube_set_fail(s, worker, true, "out of memory");
      return false;
    }
    for (j = 0; j < excl_len; j++) exclusion[j] = -exclusion[j];
    for (i = 0; (size_t)i < core_len; i++)
      if (!CfIntVec_push(&core_clause, -core[i])) {
        free(exclusion);
        CfIntVec_free(&core_clause);
        cf_cube_set_fail(s, worker, true, "out of memory");
        return false;
      }
    if (excl_len > 1)
      qsort(exclusion, excl_len, sizeof(int32_t), cf_cube_cmp_int);
    if (core_clause.len > 1)
      qsort(core_clause.data, core_clause.len, sizeof(int32_t),
            cf_cube_cmp_int);
    if (core_clause.len > 1) {
      size_t w = 1;
      for (j = 1; j < core_clause.len; j++)
        if (core_clause.data[j] != core_clause.data[w - 1])
          core_clause.data[w++] = core_clause.data[j];
      core_clause.len = w;
    }
    diff = excl_len != core_clause.len;
    if (!diff) {
      for (j = 0; j < excl_len; j++)
        if (exclusion[j] != core_clause.data[j]) { diff = true; break; }
    }
    CfIntVec_free(&core_clause);
    if (diff) {
      weakening->data = exclusion;
      weakening->len = excl_len;
      weakening->cap = excl_len;
    } else {
      free(exclusion);
    }
  }
  if (!cf_cube_refute(s, ancestor)) {
    cf_cube_set_fail(s, worker, true, "out of memory");
    return false;
  }
  return true;
}

/* ---------------- sharing exchange ---------------- */
static void cf_cube_free_incoming(CfExchangeCtx* ctx) {
  size_t i;
  for (i = 0; i < ctx->incoming_len; i++) free(ctx->incoming[i].literals);
  ctx->incoming_len = 0;
}

/* Caller holds the mutex (upstream collect_incoming). */
static bool cf_cube_collect_incoming(CfCubeSearch* s, int worker,
                                     CfExchangeCtx* ctx) {
  size_t end, literals = 0, i, oldest;
  cf_cube_free_incoming(ctx);
  if (s->cursors[worker] < s->pool_base) s->cursors[worker] = s->pool_base;
  end = s->pool_base + s->pool_len;
  while (s->cursors[worker] < end) {
    const CfPoolEntry* entry =
        &s->pool[s->pool_head + (s->cursors[worker] - s->pool_base)];
    if (entry->source == worker) {
      s->cursors[worker]++;
      continue;
    }
    if (ctx->incoming_len != 0 &&
        literals + entry->len > CF_CUBE_EXCHANGE_BUDGET)
      break;
    s->cursors[worker]++;
    if (!cf_cube_grow_array((void**)&ctx->incoming, &ctx->incoming_cap,
                            ctx->incoming_len + 1, sizeof(CfPoolEntry))) {
      ctx->oom = true;
      return false;
    }
    {
      CfPoolEntry* slot = &ctx->incoming[ctx->incoming_len];
      slot->literals = NULL;
      slot->len = entry->len;
      slot->source = entry->source;
      slot->addition = entry->addition;
      if (entry->len > 0) {
        slot->literals = (int32_t*)malloc(entry->len * sizeof(int32_t));
        if (slot->literals == NULL) {
          ctx->oom = true;
          return false;
        }
        memcpy(slot->literals, entry->literals,
               entry->len * sizeof(int32_t));
      }
      ctx->incoming_len++;
      literals += entry->len;
    }
  }
  oldest = s->cursors[0];
  for (i = 1; i < (size_t)s->workers; i++)
    if (s->cursors[i] < oldest) oldest = s->cursors[i];
  while (s->pool_base < oldest && s->pool_len != 0)
    cf_cube_pool_pop_front(s);
  return true;
}

static bool cf_cube_exchange_poll(CfSolver* solver, void* ctxv) {
  CfExchangeCtx* ctx = (CfExchangeCtx*)ctxv;
  CfCubeSearch* s = ctx->search;
  uint64_t now = cf_now_ns();
  CfExportedClause* batch = NULL;
  size_t batch_len = 0, i, literals = 0;
  int width = s->options.share_size;
  if (ctx->last_exchange_ns != 0 &&
      now - ctx->last_exchange_ns < CF_CUBE_EXCHANGE_INTERVAL_NS)
    return false;
  ctx->last_exchange_ns = now;
  if (!cf_take_exported_clauses(solver, &batch, &batch_len)) return false;
  for (i = 0; i < batch_len; i++) literals += batch[i].literals.len;
  /* Widen the LBD window while the budget is underused, narrow it
   * when nearly full (as the synthesis cube workers do). */
  if (literals * 4 < CF_CUBE_EXCHANGE_BUDGET * 3 && ctx->lbd < width)
    ctx->lbd++;
  if (literals * 100 > CF_CUBE_EXCHANGE_BUDGET * 98 && ctx->lbd > 2)
    ctx->lbd--;
  cf_set_clause_export_window(solver, ctx->lbd, CF_CUBE_EXCHANGE_BUDGET);
  cf_mutex_lock(s->mutex);
  if (s->done) {
    cf_mutex_unlock(s->mutex);
    cf_free_exported_clauses(batch, batch_len);
    return false;
  }
  for (i = 0; i < batch_len; i++) {
    CfPoolEntry entry;
    if (s->options.lrup && batch[i].addition == 0) {
      CfIntVec_free(&batch[i].literals);
      continue;
    }
    if (s->pool_len == CF_CUBE_MAX_BUFFERED) cf_cube_pool_pop_front(s);
    entry.literals = batch[i].literals.data;
    entry.len = batch[i].literals.len;
    entry.source = ctx->worker;
    entry.addition = batch[i].addition;
    memset(&batch[i].literals, 0, sizeof(CfIntVec));
    if (!cf_cube_pool_push_back(s, entry)) {
      free(entry.literals);
      ctx->oom = true;
      break;
    }
  }
  if (!ctx->oom)
    (void)cf_cube_collect_incoming(s, ctx->worker, ctx);
  cf_mutex_unlock(s->mutex);
  cf_free_exported_clauses(batch, batch_len);
  return ctx->incoming_len != 0;
}

static void cf_cube_exchange_import(CfSolver* solver, void* ctxv) {
  CfExchangeCtx* ctx = (CfExchangeCtx*)ctxv;
  CfCubeSearch* s = ctx->search;
  CfWorkerOutput* output = &s->outputs[ctx->worker];
  size_t i;
  for (i = 0; i < ctx->incoming_len; i++) {
    CfPoolEntry* entry = &ctx->incoming[i];
    uint64_t addition = 0;
    CfStatus rc;
    if (ctx->root) {
      bool eliminated = false;
      size_t j;
      for (j = 0; j < entry->len; j++) {
        if (cf_variable_eliminated(solver, cf_cube_abs(entry->literals[j]))) {
          eliminated = true;
          break;
        }
      }
      if (eliminated) continue;
    }
    rc = cf_import_clause(solver, entry->literals, entry->len, &addition);
    if (rc == CF_OOM) {
      ctx->oom = true;
      continue;
    }
    if (rc != CF_OK) continue;
    output->imported++;
    if (s->options.lrup && addition != 0) {
      CfCubeImport import;
      import.addition = addition;
      import.source_part = (size_t)entry->source;
      import.source_addition = entry->addition;
      if (!cf_cube_grow_array((void**)&output->imports, &output->imports_cap,
                              output->imports_len + 1,
                              sizeof(CfCubeImport))) {
        ctx->oom = true;
        continue;
      }
      output->imports[output->imports_len++] = import;
    }
  }
  cf_cube_free_incoming(ctx);
}

/* ---------------- March scorer ---------------- */
static size_t cf_cube_march_lit_index(int32_t lit) {
  size_t variable = (size_t)(cf_cube_abs(lit) - 1);
  return 2 * variable + (lit < 0 ? (size_t)1 : (size_t)0);
}

static int cf_cube_cmp_clean_lit(const void* a, const void* b) {
  int32_t x = *(const int32_t*)a, y = *(const int32_t*)b;
  int32_t ax = cf_cube_abs(x), ay = cf_cube_abs(y);
  if (ax != ay) return ax < ay ? -1 : 1;
  return (x > y) - (x < y);
}

static void cf_cube_march_clear(CfCubeSearch* s) {
  free(s->march_log_sigma);
  s->march_log_sigma = NULL;
  free(s->march_clause_start);
  s->march_clause_start = NULL;
  s->march_clause_start_len = 0;
  free(s->march_clause_lits);
  s->march_clause_lits = NULL;
  s->march_clause_lits_len = 0;
  s->march_clause_lits_cap = 0;
  free(s->march_occ_start);
  s->march_occ_start = NULL;
  free(s->march_occ_clauses);
  s->march_occ_clauses = NULL;
  s->march_occ_clauses_len = 0;
  s->march_total_lits = 0;
  s->march_ready = false;
}

static void cf_cube_build_march_index(CfCubeSearch* s) {
  double neg_inf = -INFINITY;
  double* log_pos = NULL;
  double* log_neg = NULL;
  char* has_pos = NULL;
  char* has_neg = NULL;
  char* zero_pos = NULL;
  char* zero_neg = NULL;
  size_t* occ_counts = NULL;
  size_t i;
  int32_t variable;
  bool ok = false;
  if (s->variables <= 0 ||
      s->cnf->len > (size_t)INT_MAX)
    return;
  log_pos = (double*)calloc((size_t)s->variables + 1, sizeof(double));
  log_neg = (double*)calloc((size_t)s->variables + 1, sizeof(double));
  has_pos = (char*)calloc((size_t)s->variables + 1, 1);
  has_neg = (char*)calloc((size_t)s->variables + 1, 1);
  zero_pos = (char*)calloc((size_t)s->variables + 1, 1);
  zero_neg = (char*)calloc((size_t)s->variables + 1, 1);
  occ_counts = (size_t*)calloc(2 * (size_t)s->variables, sizeof(size_t));
  if (log_pos == NULL || log_neg == NULL || has_pos == NULL ||
      has_neg == NULL || zero_pos == NULL || zero_neg == NULL ||
      occ_counts == NULL)
    goto done;
  {
    size_t start_cap = 0;
    size_t* starts = NULL;
    size_t starts_len = 0;
    CfIntVec clause;
    memset(&clause, 0, sizeof(clause));
    if (!cf_cube_grow_array((void**)&starts, &start_cap, 1, sizeof(size_t)))
      goto done;
    starts[starts_len++] = 0;
    for (i = 0; i < s->cnf->len; i++) {
      bool tautology = false;
      size_t j;
      CfIntVec_free(&clause);
      memset(&clause, 0, sizeof(clause));
      for (j = 0; j < s->cnf->clauses[i].len; j++)
        if (!CfIntVec_push(&clause, s->cnf->clauses[i].data[j])) {
          CfIntVec_free(&clause);
          goto starts_done;
        }
      if (clause.len > 1)
        qsort(clause.data, clause.len, sizeof(int32_t),
              cf_cube_cmp_clean_lit);
      if (clause.len > 1) {
        size_t w = 1;
        for (j = 1; j < clause.len; j++)
          if (clause.data[j] != clause.data[w - 1]) clause.data[w++] = clause.data[j];
        clause.len = w;
      }
      for (j = 1; j < clause.len; j++)
        if (cf_cube_abs(clause.data[j]) == cf_cube_abs(clause.data[j - 1]))
          tautology = true;
      if (tautology) continue;
      if (clause.len == 1) {
        int32_t lit = clause.data[0];
        size_t at = (size_t)cf_cube_abs(lit);
        if (lit > 0) { has_pos[at] = 1; zero_pos[at] = 1; }
        else { has_neg[at] = 1; zero_neg[at] = 1; }
      } else if (clause.len >= 2) {
        double factor = log((double)(clause.len - 1));
        for (j = 0; j < clause.len; j++) {
          int32_t lit = clause.data[j];
          size_t at = (size_t)cf_cube_abs(lit);
          if (lit > 0) { has_pos[at] = 1; log_pos[at] += factor; }
          else { has_neg[at] = 1; log_neg[at] += factor; }
        }
      }
      for (j = 0; j < clause.len; j++) {
        if (!cf_cube_grow_array((void**)&s->march_clause_lits,
                                &s->march_clause_lits_cap,
                                s->march_clause_lits_len + 1,
                                sizeof(int32_t))) {
          CfIntVec_free(&clause);
          goto starts_done;
        }
        s->march_clause_lits[s->march_clause_lits_len++] = clause.data[j];
        occ_counts[cf_cube_march_lit_index(clause.data[j])]++;
      }
      if (!cf_cube_grow_array((void**)&starts, &start_cap, starts_len + 1,
                              sizeof(size_t))) {
        CfIntVec_free(&clause);
        goto starts_done;
      }
      starts[starts_len++] = s->march_clause_lits_len;
    }
    CfIntVec_free(&clause);
    /* log sigma */
    s->march_log_sigma =
        (double*)malloc(((size_t)s->variables + 1) * sizeof(double));
    if (s->march_log_sigma == NULL) goto starts_done;
    for (variable = 1; variable <= s->variables; variable++) {
      size_t at = (size_t)variable;
      double la = has_pos[at] && !zero_pos[at] ? log_pos[at] : neg_inf;
      double lb = has_neg[at] && !zero_neg[at] ? log_neg[at] : neg_inf;
      double lab, top;
      s->march_log_sigma[at] = neg_inf;
      if (la == neg_inf && lb == neg_inf) continue;
      lab = la + lb;
      top = la > lb ? la : lb;
      if (lab > top) top = lab;
      s->march_log_sigma[at] =
          top + log(exp(la - top) + exp(lb - top) + exp(lab - top));
    }
    /* occurrence CSR */
    s->march_occ_start =
        (size_t*)malloc((2 * (size_t)s->variables + 1) * sizeof(size_t));
    if (s->march_occ_start == NULL) goto starts_done;
    s->march_occ_start[0] = 0;
    for (i = 0; i < 2 * (size_t)s->variables; i++)
      s->march_occ_start[i + 1] = s->march_occ_start[i] + occ_counts[i];
    s->march_occ_clauses_len = s->march_occ_start[2 * (size_t)s->variables];
    s->march_occ_clauses = (int32_t*)malloc(
        (s->march_occ_clauses_len != 0 ? s->march_occ_clauses_len : 1) *
        sizeof(int32_t));
    if (s->march_occ_clauses == NULL) goto starts_done;
    {
      /* cursor array */
      size_t nslots = 2 * (size_t)s->variables;
      size_t* cursor =
          (size_t*)malloc((nslots != 0 ? nslots : 1) * sizeof(size_t));
      size_t cleaned, cid;
      if (cursor == NULL) goto starts_done;
      memcpy(cursor, s->march_occ_start, nslots * sizeof(size_t));
      cleaned = starts_len - 1;
      for (cid = 0; cid < cleaned; cid++) {
        size_t at;
        for (at = starts[cid]; at < starts[cid + 1]; at++) {
          int32_t lit = s->march_clause_lits[at];
          s->march_occ_clauses[cursor[cf_cube_march_lit_index(lit)]++] =
              (int32_t)cid;
        }
      }
      free(cursor);
    }
    s->march_clause_start = starts;
    s->march_clause_start_len = starts_len;
    starts = NULL;
    s->march_total_lits = s->march_clause_lits_len;
    ok = true;
  starts_done:
    free(starts);
  }
done:
  free(log_pos);
  free(log_neg);
  free(has_pos);
  free(has_neg);
  free(zero_pos);
  free(zero_neg);
  free(occ_counts);
  if (!ok) cf_cube_march_clear(s);
  else s->march_ready = true;
}

/* March probe propagation. Returns 0 clean, 1 conflict, 2 budget. */
typedef struct {
  CfCubeSearch* s;
  size_t work_budget;
} CfMarchProbeCtx;

static bool cf_cube_march_enqueue(int8_t* assign, int32_t** trail,
                                  size_t* trail_len, size_t* trail_cap,
                                  int32_t lit) {
  size_t variable = (size_t)cf_cube_abs(lit);
  int8_t want = lit > 0 ? (int8_t)1 : (int8_t)-1;
  if (assign[variable] == want) return true;
  if (assign[variable] == -want) return false;
  if (!cf_cube_grow_array((void**)trail, trail_cap, *trail_len + 1,
                          sizeof(int32_t)))
    return false;
  assign[variable] = want;
  (*trail)[(*trail_len)++] = lit;
  return true;
}

static int cf_cube_march_propagate(CfMarchProbeCtx* ctx, int8_t* assign,
                                   int32_t* rem, unsigned char* sat,
                                   int32_t** trail, size_t* trail_len,
                                   size_t* trail_cap, size_t* head,
                                   size_t* shortened, size_t* work) {
  CfCubeSearch* s = ctx->s;
  while (*head < *trail_len) {
    int32_t true_lit = (*trail)[(*head)++];
    size_t pos = cf_cube_march_lit_index(true_lit);
    size_t at;
    for (at = s->march_occ_start[pos]; at < s->march_occ_start[pos + 1];
         at++) {
      if (++(*work) > ctx->work_budget) return 2;
      sat[s->march_occ_clauses[at]] = 1;
    }
    pos = cf_cube_march_lit_index(-true_lit);
    for (at = s->march_occ_start[pos]; at < s->march_occ_start[pos + 1];
         at++) {
      int32_t clause_id;
      if (++(*work) > ctx->work_budget) return 2;
      clause_id = s->march_occ_clauses[at];
      if (sat[clause_id]) continue;
      (*shortened)++;
      if (--rem[clause_id] == 0) return 1;
      if (rem[clause_id] == 1) {
        int32_t unit = 0;
        size_t lit_at;
        for (lit_at = s->march_clause_start[clause_id];
             lit_at < s->march_clause_start[clause_id + 1]; lit_at++) {
          int32_t lit = s->march_clause_lits[lit_at];
          if (assign[cf_cube_abs(lit)] == 0) { unit = lit; break; }
        }
        if (unit == 0 ||
            !cf_cube_march_enqueue(assign, trail, trail_len, trail_cap, unit))
          return 1;
      }
    }
  }
  return 0;
}

/* Shortlist sort context (TLS, cf_solver g_sort_ctx precedent:
 * comparators are total orders with unique-id tie-breaks). */
static _Thread_local const double* cf_cube_march_sigma_ctx = NULL;
static int cf_cube_cmp_march_var(const void* a, const void* b) {
  int32_t x = *(const int32_t*)a, y = *(const int32_t*)b;
  double sx = cf_cube_march_sigma_ctx[x], sy = cf_cube_march_sigma_ctx[y];
  if (sx != sy) return sx > sy ? -1 : 1;
  return (x > y) - (x < y);
}

typedef struct {
  int32_t var;
  size_t prop_pos, prop_neg, short_pos, short_neg;
  double probe_sigma;
  double log_sigma;
} CfMarchFinalist;

static int cf_cube_cmp_finalist(const void* a, const void* b) {
  const CfMarchFinalist* x = (const CfMarchFinalist*)a;
  const CfMarchFinalist* y = (const CfMarchFinalist*)b;
  size_t min_x = x->prop_pos < x->prop_neg ? x->prop_pos : x->prop_neg;
  size_t min_y = y->prop_pos < y->prop_neg ? y->prop_pos : y->prop_neg;
  size_t sum_x, sum_y;
  if (min_x != min_y) return min_x > min_y ? -1 : 1;
  sum_x = x->prop_pos + x->prop_neg;
  sum_y = y->prop_pos + y->prop_neg;
  if (sum_x != sum_y) return sum_x > sum_y ? -1 : 1;
  if (x->probe_sigma != y->probe_sigma)
    return x->probe_sigma > y->probe_sigma ? -1 : 1;
  if (x->log_sigma != y->log_sigma)
    return x->log_sigma > y->log_sigma ? -1 : 1;
  return (x->var > y->var) - (x->var < y->var);
}
static bool cf_cube_march_tied(const CfMarchFinalist* a,
                               const CfMarchFinalist* b) {
  size_t min_a = a->prop_pos < a->prop_neg ? a->prop_pos : a->prop_neg;
  size_t min_b = b->prop_pos < b->prop_neg ? b->prop_pos : b->prop_neg;
  return min_a == min_b &&
         a->prop_pos + a->prop_neg == b->prop_pos + b->prop_neg &&
         a->probe_sigma == b->probe_sigma && a->log_sigma == b->log_sigma;
}

static int32_t cf_cube_select_march(CfCubeSearch* s, CfSolver* solver,
                                    const int32_t* assumptions,
                                    size_t n_assumptions,
                                    const int32_t* cube_literals,
                                    size_t n_cube_literals,
                                    bool* march_chosen) {
  size_t cleaned, work_budget, i;
  CfMarchProbeCtx ctx;
  int8_t* assign = NULL;
  int32_t* rem = NULL;
  unsigned char* sat = NULL;
  int32_t* trail = NULL;
  size_t trail_len = 0, trail_cap = 0, head = 0, base_shortened = 0;
  size_t total_work = 0;
  int32_t* vars = NULL;
  size_t vars_len = 0, keep, batch;
  int32_t result;
  *march_chosen = false;
#define CF_CUBE_MARCH_FALLBACK()                                              \
  (cf_select_split_variable(solver, assumptions, n_assumptions,              \
                            s->variables, s->options.lookahead_candidates))
  if (!s->march_ready || s->variables <= 0) return CF_CUBE_MARCH_FALLBACK();
  cleaned = s->march_clause_start_len - 1;
  if (cleaned == 0) return CF_CUBE_MARCH_FALLBACK();
  {
    size_t scaled = s->march_total_lits * 2;
    size_t clamped = scaled < ((size_t)1 << 20)
                         ? ((size_t)1 << 20)
                         : scaled > ((size_t)8 << 20) ? ((size_t)8 << 20)
                                                      : scaled;
    work_budget = 4 * clamped;
  }
  ctx.s = s;
  ctx.work_budget = work_budget;
  assign = (int8_t*)calloc((size_t)s->variables + 1, 1);
  rem = (int32_t*)malloc(cleaned * sizeof(int32_t));
  sat = (unsigned char*)calloc(cleaned, 1);
  if (assign == NULL || rem == NULL || sat == NULL) {
    free(assign); free(rem); free(sat);
    return CF_CUBE_MARCH_FALLBACK();
  }
  for (i = 0; i < cleaned; i++) {
    rem[i] = (int32_t)(s->march_clause_start[i + 1] -
                       s->march_clause_start[i]);
    if (rem[i] == 0) {
      free(assign); free(rem); free(sat);
      return CF_CUBE_MARCH_FALLBACK();
    }
  }
  for (i = 0; i < cleaned; i++) {
    if (rem[i] == 1 &&
        !cf_cube_march_enqueue(assign, &trail, &trail_len, &trail_cap,
                               s->march_clause_lits[s->march_clause_start[i]])) {
      free(assign); free(rem); free(sat); free(trail);
      return CF_CUBE_MARCH_FALLBACK();
    }
  }
  for (i = 0; i < n_cube_literals; i++) {
    int32_t lit = cube_literals[i];
    if (lit != 0 && cf_cube_abs(lit) <= s->variables &&
        !cf_cube_march_enqueue(assign, &trail, &trail_len, &trail_cap, lit)) {
      free(assign); free(rem); free(sat); free(trail);
      return CF_CUBE_MARCH_FALLBACK();
    }
  }
  if (cf_cube_march_propagate(&ctx, assign, rem, sat, &trail, &trail_len,
                              &trail_cap, &head, &base_shortened,
                              &total_work) != 0) {
    free(assign); free(rem); free(sat); free(trail);
    return CF_CUBE_MARCH_FALLBACK();
  }
  (void)base_shortened;
  vars = (int32_t*)malloc((size_t)s->variables * sizeof(int32_t));
  if (vars == NULL) {
    free(assign); free(rem); free(sat); free(trail);
    return CF_CUBE_MARCH_FALLBACK();
  }
  for (i = 1; i <= (size_t)s->variables; i++) {
    if (assign[i] == 0 && isfinite(s->march_log_sigma[i]))
      vars[vars_len++] = (int32_t)i;
  }
  if (vars_len == 0) {
    free(assign); free(rem); free(sat); free(trail); free(vars);
    return CF_CUBE_MARCH_FALLBACK();
  }
  keep = (size_t)(s->options.lookahead_candidates < 1
                      ? 1
                      : s->options.lookahead_candidates);
  if (keep > vars_len) keep = vars_len;
  cf_cube_march_sigma_ctx = s->march_log_sigma;
  qsort(vars, vars_len, sizeof(int32_t), cf_cube_cmp_march_var);
  cf_cube_march_sigma_ctx = NULL;
  vars_len = keep;
  result = 0;
  for (batch = 0; batch < keep && result == 0; batch += 3) {
    size_t batch_end = batch + 3 < keep ? batch + 3 : keep;
    CfMarchFinalist finalists[3];
    size_t n_fin = 0, at;
    for (at = batch; at < batch_end; at++) {
      CfMarchFinalist fin;
      bool viable = true;
      int side;
      memset(&fin, 0, sizeof(fin));
      fin.var = vars[at];
      fin.log_sigma = s->march_log_sigma[fin.var];
      for (side = 0; side < 2 && viable; side++) {
        int8_t* p_assign =
            (int8_t*)malloc(((size_t)s->variables + 1) * sizeof(int8_t));
        int32_t* p_rem = (int32_t*)malloc(cleaned * sizeof(int32_t));
        unsigned char* p_sat =
            (unsigned char*)malloc(cleaned * sizeof(unsigned char));
        int32_t* p_trail = NULL;
        size_t p_trail_len = 0, p_trail_cap = 0, p_head = 0, shortened = 0;
        int32_t lit = side == 0 ? fin.var : -fin.var;
        int probe_result;
        if (p_assign == NULL || p_rem == NULL || p_sat == NULL) {
          free(p_assign); free(p_rem); free(p_sat);
          free(assign); free(rem); free(sat); free(trail); free(vars);
          return CF_CUBE_MARCH_FALLBACK();
        }
        memcpy(p_assign, assign, ((size_t)s->variables + 1) * sizeof(int8_t));
        memcpy(p_rem, rem, cleaned * sizeof(int32_t));
        memcpy(p_sat, sat, cleaned * sizeof(unsigned char));
        if (!cf_cube_march_enqueue(p_assign, &p_trail, &p_trail_len,
                                   &p_trail_cap, lit)) {
          viable = false;
        } else {
          probe_result = cf_cube_march_propagate(
              &ctx, p_assign, p_rem, p_sat, &p_trail, &p_trail_len,
              &p_trail_cap, &p_head, &shortened, &total_work);
          if (probe_result == 2) {
            free(p_assign); free(p_rem); free(p_sat); free(p_trail);
            free(assign); free(rem); free(sat); free(trail); free(vars);
            return CF_CUBE_MARCH_FALLBACK();
          }
          if (probe_result != 0) viable = false;
          else if (side == 0) {
            fin.prop_pos = p_trail_len;
            fin.short_pos = shortened;
          } else {
            fin.prop_neg = p_trail_len;
            fin.short_neg = shortened;
          }
        }
        free(p_assign);
        free(p_rem);
        free(p_sat);
        free(p_trail);
      }
      if (!viable) continue;
      {
        double a = (double)fin.short_pos, b = (double)fin.short_neg;
        fin.probe_sigma = a + b + a * b;
      }
      finalists[n_fin++] = fin;
    }
    if (n_fin == 0) continue;
    qsort(finalists, n_fin, sizeof(CfMarchFinalist),
          cf_cube_cmp_finalist);
    result = finalists[0].var;
    if (n_fin > 1 && cf_cube_march_tied(&finalists[0], &finalists[1])) {
      int32_t leader = cf_select_split_variable(
          solver, assumptions, n_assumptions, s->variables, 1);
      size_t k;
      for (k = 0; k < n_fin; k++) {
        if (!cf_cube_march_tied(&finalists[k], &finalists[0])) break;
        if (finalists[k].var == leader) { result = leader; break; }
      }
    }
    *march_chosen = true;
  }
  free(assign);
  free(rem);
  free(sat);
  free(trail);
  free(vars);
  if (result == 0) return CF_CUBE_MARCH_FALLBACK();
  return result;
#undef CF_CUBE_MARCH_FALLBACK
}

/* ---------------- worker bodies ---------------- */
static bool cf_cube_input_model(CfCubeSearch* s, const CfSolver* solver,
                                CfIntVec* out) {
  int32_t var;
  size_t i;
  memset(out, 0, sizeof(*out));
  for (var = 1; var <= s->variables; var++)
    if (!CfIntVec_push(out, -var)) return false;
  for (i = 0; i < solver->model.len; i++) {
    int32_t lit = solver->model.data[i];
    if (lit != 0 && cf_cube_abs(lit) <= s->variables)
      out->data[cf_cube_abs(lit) - 1] = lit;
  }
  return true;
}

static void cf_cube_solve_whole(CfCubeSearch* s, int worker,
                                CfSolver* solver, CfExchangeCtx* ctx) {
  CfWorkerOutput* output = &s->outputs[worker];
  int result;
  cf_mutex_lock(s->mutex);
  if (s->done) {
    cf_mutex_unlock(s->mutex);
    return;
  }
  cf_mutex_unlock(s->mutex);
  result = cf_solve(solver);
  if (ctx->oom) {
    cf_cube_set_fail(s, worker, true, "out of memory");
    return;
  }
  if (result == CF_PROP_OOM) {
    cf_cube_set_fail(s, worker, true, "out of memory");
    return;
  }
  if (result < 0) {
    cf_cube_set_fail(s, worker, false, "solver configuration error");
    return;
  }
  if (result == CF_RESULT_UNKNOWN) return;
  {
    CfIntVec model;
    memset(&model, 0, sizeof(model));
    if (result == CF_RESULT_SAT) {
      if (!cf_cube_input_model(s, solver, &model)) {
        cf_cube_set_fail(s, worker, true, "out of memory");
        return;
      }
      if (!cf_cube_search_valid_model(s->cnf, model.data, model.len)) {
        CfIntVec_free(&model);
        cf_cube_set_fail(s, worker, false,
                         "cube root worker model fails the CNF");
        return;
      }
    }
    cf_mutex_lock(s->mutex);
    if (!s->done) {
      if (result == CF_RESULT_SAT) {
        CfIntVec_free(&s->model);
        s->model = model;
        memset(&model, 0, sizeof(model));
      } else {
        output->refuted_formula = true;
      }
      s->stats.solved_by_root = true;
      cf_cube_finish(s, result);
    }
    cf_mutex_unlock(s->mutex);
    CfIntVec_free(&model);
  }
}

typedef struct {
  int node;
  CfIntVec clause;
} CfCubeDefinition;

static void cf_cube_solve_cubes(CfCubeSearch* s, int worker,
                                CfSolver* solver, CfExchangeCtx* ctx) {
  CfWorkerOutput* output = &s->outputs[worker];
  char* has_definitions = NULL;
  size_t has_cap = 0;
  CfIntVec assumptions;
  int current = -1;
  memset(&assumptions, 0, sizeof(assumptions));
  for (;;) {
    CfCubeDefinition* definitions = NULL;
    size_t def_len = 0, def_cap = 0, di;
    bool failed = false;
    cf_mutex_lock(s->mutex);
    if (s->retire[worker]) {
      cf_mutex_unlock(s->mutex);
      break;
    }
    if (current < 0) {
      current = cf_cube_take_cube(s, worker);
      if (current == -2) {
        cf_cube_set_fail(s, worker, false,
                         "cube search ran out of cubes before refuting "
                         "the root");
        cf_mutex_unlock(s->mutex);
        break;
      }
    }
    if (current < 0 || s->done) {
      cf_mutex_unlock(s->mutex);
      break;
    }
    CfIntVec_free(&assumptions);
    memset(&assumptions, 0, sizeof(assumptions));
    {
      size_t n = 0, g;
      int32_t* paths = cf_cube_path_selectors(s, current, &n);
      if (paths == NULL && n != 0) {
        cf_cube_set_fail(s, worker, true, "out of memory");
        cf_mutex_unlock(s->mutex);
        break;
      }
      for (g = 0; g < n; g++)
        if (!CfIntVec_push(&assumptions, paths[g])) {
          free(paths);
          cf_cube_set_fail(s, worker, true, "out of memory");
          failed = true;
          break;
        }
      free(paths);
    }
    if (failed) {
      cf_mutex_unlock(s->mutex);
      break;
    }
    /* Definitions of the split nodes above this cube. */
    {
      int at;
      for (at = s->nodes[current].parent; at >= 0;
           at = s->nodes[at].parent) {
        size_t prefix_len = 0, g;
        int32_t* prefix;
        int choice;
        if ((size_t)at < has_cap && has_definitions != NULL &&
            has_definitions[at])
          continue;
        prefix = cf_cube_path_selectors(s, at, &prefix_len);
        if (prefix == NULL && prefix_len != 0) {
          cf_cube_set_fail(s, worker, true, "out of memory");
          failed = true;
          break;
        }
        for (g = 0; g < prefix_len; g++) prefix[g] = -prefix[g];
        for (choice = 0; choice < 2; choice++) {
          CfCubeDefinition def;
          memset(&def, 0, sizeof(def));
          def.node = at;
          memset(&def.clause, 0, sizeof(def.clause));
          for (g = 0; g < prefix_len; g++)
            if (!CfIntVec_push(&def.clause, prefix[g])) {
              CfIntVec_free(&def.clause);
              cf_cube_set_fail(s, worker, true, "out of memory");
              failed = true;
              break;
            }
          if (failed) break;
          if (!CfIntVec_push(&def.clause,
                              -cf_cube_selector(s, s->nodes[at].depth,
                                                choice)) ||
              !CfIntVec_push(&def.clause,
                             choice == 0 ? s->nodes[at].split_variable
                                         : -s->nodes[at].split_variable)) {
            CfIntVec_free(&def.clause);
            cf_cube_set_fail(s, worker, true, "out of memory");
            failed = true;
            break;
          }
          if (!cf_cube_grow_array((void**)&definitions, &def_cap, def_len + 1,
                                  sizeof(CfCubeDefinition))) {
            CfIntVec_free(&def.clause);
            cf_cube_set_fail(s, worker, true, "out of memory");
            failed = true;
            break;
          }
          definitions[def_len++] = def;
        }
        free(prefix);
        if (failed) break;
      }
    }
    cf_mutex_unlock(s->mutex);
    if (failed) {
      for (di = 0; di < def_len; di++) CfIntVec_free(&definitions[di].clause);
      free(definitions);
      break;
    }
    if (def_len != 0) {
      cf_backtrack_to_root(solver);
      for (di = 0; di < def_len; di++) {
        int at = definitions[di].node;
        int rc = cf_add_clause(solver, definitions[di].clause.data,
                               definitions[di].clause.len);
        if (rc < 0) {
          cf_cube_set_fail(s, worker, rc == CF_OOM,
                           rc == CF_OOM ? "out of memory"
                                        : "invalid cube definition clause");
          failed = true;
          break;
        }
        if (s->options.lrup &&
            !cf_cube_output_push_clause(output, definitions[di].clause.data,
                                        definitions[di].clause.len)) {
          cf_cube_set_fail(s, worker, true, "out of memory");
          failed = true;
          break;
        }
        if ((size_t)at >= has_cap) {
          size_t ncap = has_cap != 0 ? has_cap : 64;
          char* next;
          while (ncap <= (size_t)at) ncap *= 2;
          next = (char*)realloc(has_definitions, ncap);
          if (next == NULL) {
            cf_cube_set_fail(s, worker, true, "out of memory");
            failed = true;
            break;
          }
          memset(next + has_cap, 0, ncap - has_cap);
          has_definitions = next;
          has_cap = ncap;
        }
        has_definitions[at] = 1;
      }
      for (di = 0; di < def_len; di++) CfIntVec_free(&definitions[di].clause);
      free(definitions);
      if (failed) break;
    }
    cf_clear_interrupt(solver);
    {
      cf_mutex_lock(s->mutex);
      {
        const CfCubeNode* node = &s->nodes[current];
        if (s->done || node->split_requested || node->cancelled ||
            s->retire[worker])
          cf_solver_interrupt(solver);
      }
      cf_mutex_unlock(s->mutex);
    }
    {
      int result = cf_solve_with_assumptions(solver, assumptions.data,
                                             assumptions.len);
      int64_t core_reference = cf_last_core_reference(solver);
      bool split = false;
      CfIntVec weakening;
      memset(&weakening, 0, sizeof(weakening));
      if (ctx->oom || result == CF_PROP_OOM) {
        cf_cube_set_fail(s, worker, true, "out of memory");
        break;
      }
      if (result < 0) {
        cf_cube_set_fail(s, worker, false, "solver configuration error");
        break;
      }
      cf_mutex_lock(s->mutex);
      if (result == CF_RESULT_SAT) {
        CfIntVec model;
        bool model_ok;
        memset(&model, 0, sizeof(model));
        model_ok = cf_cube_input_model(s, solver, &model) &&
                   cf_cube_search_valid_model(s->cnf, model.data, model.len);
        if (!model_ok) {
          bool alloc = model.data == NULL && s->variables > 0;
          CfIntVec_free(&model);
          cf_cube_set_fail(s, worker, alloc, alloc ? "out of memory"
                                                   : "cube worker model "
                                                     "fails the CNF");
          cf_mutex_unlock(s->mutex);
          break;
        }
        if (!s->done) {
          CfIntVec_free(&s->model);
          s->model = model;
          memset(&model, 0, sizeof(model));
          cf_cube_finish(s, CF_RESULT_SAT);
        }
        CfIntVec_free(&model);
        cf_mutex_unlock(s->mutex);
        break;
      }
      if (s->done) {
        cf_mutex_unlock(s->mutex);
        break;
      }
      {
        CfCubeNode* node = &s->nodes[current];
        if (result == CF_RESULT_UNSAT) {
          size_t core_len = 0, ci;
          const int32_t* core = cf_assumption_core(solver, &core_len);
          int32_t* core_copy = NULL;
          bool refuted_ok;
          if (core_len > 0) {
            core_copy =
                (int32_t*)malloc(core_len * sizeof(int32_t));
            if (core_copy == NULL) {
              cf_cube_set_fail(s, worker, true, "out of memory");
              cf_mutex_unlock(s->mutex);
              break;
            }
            memcpy(core_copy, core, core_len * sizeof(int32_t));
          }
          refuted_ok = cf_cube_refuted(s, worker, current, core_copy,
                                       core_len, &weakening);
          free(core_copy);
          (void)ci;
          current = -1;
          s->running[worker] = -1;
          if (!refuted_ok) {
            cf_mutex_unlock(s->mutex);
            break;
          }
        } else if (node->cancelled || cf_cube_covered(s, current)) {
          current = -1;
          s->running[worker] = -1;
        } else if (s->retire[worker]) {
          cf_mutex_unlock(s->mutex);
          break;
        } else if (node->split_requested) {
          split = true;
        } else {
          /* Unexplained UNKNOWN (caller-configured limit). */
          cf_cube_finish(s, CF_RESULT_UNKNOWN);
          cf_mutex_unlock(s->mutex);
          break;
        }
      }
      cf_mutex_unlock(s->mutex);
      if (weakening.len != 0) {
        CfStatus wrc = cf_add_lrup_weakening(solver, weakening.data,
                                             weakening.len, core_reference);
        CfIntVec_free(&weakening);
        if (wrc != CF_OK) {
          cf_cube_set_fail(s, worker, false,
                           "LRUP weakening of the assumption core refused");
          break;
        }
      } else {
        CfIntVec_free(&weakening);
      }
      if (!split) continue;
    }
    /* Split path. */
    {
      CfIntVec cube_literals;
      int32_t variable;
      bool march_chosen = false;
      memset(&cube_literals, 0, sizeof(cube_literals));
      cf_mutex_lock(s->mutex);
      if (s->done || s->retire[worker]) {
        cf_mutex_unlock(s->mutex);
        break;
      }
      if (s->nodes[current].cancelled || cf_cube_covered(s, current)) {
        current = -1;
        s->running[worker] = -1;
        cf_mutex_unlock(s->mutex);
        continue;
      }
      {
        int at = current;
        bool lit_oom = false;
        while (s->nodes[at].parent >= 0) {
          const CfCubeNode* parent = &s->nodes[s->nodes[at].parent];
          int choice =
              (int)((s->nodes[at].index >> parent->depth) & 1U);
          if (!CfIntVec_push(&cube_literals,
                             choice == 0 ? parent->split_variable
                                         : -parent->split_variable)) {
            lit_oom = true;
            break;
          }
          at = s->nodes[at].parent;
        }
        if (!lit_oom && cube_literals.len > 1) {
          /* reverse */
          size_t a = 0, b = cube_literals.len - 1;
          while (a < b) {
            int32_t tmp = cube_literals.data[a];
            cube_literals.data[a] = cube_literals.data[b];
            cube_literals.data[b] = tmp;
            a++;
            b--;
          }
        }
        if (lit_oom) {
          CfIntVec_free(&cube_literals);
          cf_cube_set_fail(s, worker, true, "out of memory");
          cf_mutex_unlock(s->mutex);
          break;
        }
      }
      cf_clear_interrupt(solver);
      cf_mutex_unlock(s->mutex);
      variable = cf_cube_select_march(s, solver, assumptions.data,
                                      assumptions.len, cube_literals.data,
                                      cube_literals.len, &march_chosen);
      CfIntVec_free(&cube_literals);
      cf_mutex_lock(s->mutex);
      if (s->done) {
        cf_mutex_unlock(s->mutex);
        break;
      }
      if (s->retire[worker]) {
        cf_mutex_unlock(s->mutex);
        break;
      }
      {
        CfCubeNode* node = &s->nodes[current];
        int depth, first;
        uint64_t index;
        node->split_requested = false;
        if (node->cancelled || cf_cube_covered(s, current)) {
          current = -1;
          s->running[worker] = -1;
          cf_mutex_unlock(s->mutex);
          continue;
        }
        if (variable == 0 || !cf_cube_may_split(s, node)) {
          node->unsplittable = true;
          cf_mutex_unlock(s->mutex);
          continue;
        }
        depth = node->depth;
        index = node->index;
        first = (int)s->nodes_len;
        if (!cf_cube_grow_array((void**)&s->nodes, &s->nodes_cap,
                                s->nodes_len + 2, sizeof(CfCubeNode))) {
          cf_cube_set_fail(s, worker, true, "out of memory");
          cf_mutex_unlock(s->mutex);
          break;
        }
        if (!cf_cube_queue_push_front(s, first + 1)) {
          cf_cube_set_fail(s, worker, true, "out of memory");
          cf_mutex_unlock(s->mutex);
          break;
        }
        {
          int choice;
          for (choice = 0; choice < 2; choice++) {
            CfCubeNode child;
            memset(&child, 0, sizeof(child));
            child.parent = current;
            child.depth = depth + 1;
            child.index =
                index | ((uint64_t)choice << (unsigned)depth);
            child.children[0] = -1;
            child.children[1] = -1;
            child.owner = -1;
            s->nodes[s->nodes_len++] = child;
          }
        }
        {
          CfCubeNode* parent = &s->nodes[current];
          CfCubeNode* kept;
          parent->state = CF_NODE_SPLIT;
          parent->split_variable = variable;
          parent->children[0] = first;
          parent->children[1] = first + 1;
          s->stats.splits++;
          if (march_chosen) s->stats.march_splits++;
          s->stats.cubes += 2;
          if (depth + 1 > s->stats.max_depth)
            s->stats.max_depth = depth + 1;
          kept = &s->nodes[first];
          kept->state = CF_NODE_RUNNING;
          kept->owner = worker;
          kept->start_ns = cf_now_ns();
          current = first;
          s->running[worker] = first;
        }
      }
      cf_mutex_unlock(s->mutex);
    }
  }
  free(has_definitions);
  CfIntVec_free(&assumptions);
}

static void cf_cube_run_worker(CfCubeSearch* s, int worker) {
  CfWorkerOutput* output = &s->outputs[worker];
  CfSolver* solver = cf_new();
  CfOptions wopt;
  CfExchangeCtx ctx;
  bool root;
  size_t i;
  int group;
  if (solver == NULL) {
    cf_cube_set_fail(s, worker, true, "out of memory");
    return;
  }
  wopt = *s->base_options;
  if (s->options.seed)
    wopt.seed = cf_cube_worker_seed(s->options.seed, (uint64_t)worker);
  if (cf_configure(solver, &wopt) != CF_OK || solver->terminal_error) {
    cf_cube_set_fail(s, worker, true, "out of memory");
    goto cleanup;
  }
  if (s->options.lrup) {
    CfStatus pst = cf_enable_lrup(solver);
    if (pst != CF_OK) {
      cf_cube_set_fail(s, worker, pst == CF_OOM,
                       pst == CF_OOM
                           ? "out of memory"
                           : "enable LRUP before adding clauses, "
                             "without DRUP");
      goto cleanup;
    }
  }
  if (s->variables > 0) {
    CfStatus rst = cf_set_variable_scope(solver, s->variables,
                                         CF_ROLE_UNKNOWN, -1, -1);
    if (rst == CF_OOM) {
      cf_cube_set_fail(s, worker, true, "out of memory");
      goto cleanup;
    }
  }
  for (i = 0; i < s->cnf->len; i++) {
    int rc = cf_add_clause(solver, s->cnf->clauses[i].data,
                           s->cnf->clauses[i].len);
    if (rc < 0) {
      cf_cube_set_fail(s, worker, rc == CF_OOM,
                       rc == CF_OOM ? "out of memory" : "invalid input clause");
      goto cleanup;
    }
  }
  for (group = 0; group < s->groups; group++) {
    int32_t pair[2];
    int rc;
    pair[0] = cf_cube_selector(s, group, 0);
    pair[1] = cf_cube_selector(s, group, 1);
    rc = cf_add_clause(solver, pair, 2);
    if (rc < 0) {
      cf_cube_set_fail(s, worker, rc == CF_OOM,
                       rc == CF_OOM ? "out of memory"
                                    : "invalid selector clause");
      goto cleanup;
    }
    pair[0] = -pair[0];
    pair[1] = -pair[1];
    rc = cf_add_clause(solver, pair, 2);
    if (rc < 0) {
      cf_cube_set_fail(s, worker, rc == CF_OOM,
                       rc == CF_OOM ? "out of memory"
                                    : "invalid selector clause");
      goto cleanup;
    }
  }
  root = s->root && worker == 0;
  if (!root) {
    int32_t var;
    for (var = 1; var <= s->variables + 2 * s->groups; var++) {
      CfStatus frc = cf_freeze_variable(solver, var);
      if (frc != CF_OK) {
        cf_cube_set_fail(s, worker, frc == CF_OOM,
                         frc == CF_OOM ? "out of memory"
                                       : "freeze variable refused");
        goto cleanup;
      }
    }
    if (!s->options.cube_inprocessing) {
      CfInprocessOptions none;
      memset(&none, 0, sizeof(none));
      cf_set_inprocessing(solver, &none);
    }
  }
  cf_mutex_lock(s->mutex);
  s->solvers[worker] = solver;
  s->loaded[worker] = 1;
  if (s->done) cf_solver_interrupt(solver);
  cf_mutex_unlock(s->mutex);

  memset(&ctx, 0, sizeof(ctx));
  ctx.search = s;
  ctx.worker = worker;
  ctx.root = root;
  ctx.lbd = s->options.share_size < 2 ? s->options.share_size : 2;
  if (s->options.share) {
    cf_set_clause_export(solver, s->variables, s->options.share_size);
    cf_set_clause_export_window(solver, ctx.lbd, CF_CUBE_EXCHANGE_BUDGET);
    cf_set_clause_exchange(solver, cf_cube_exchange_poll,
                           cf_cube_exchange_import, &ctx, 256);
  }
  if (root)
    cf_cube_solve_whole(s, worker, solver, &ctx);
  else
    cf_cube_solve_cubes(s, worker, solver, &ctx);
  if (ctx.oom && !s->fail_set[worker])
    cf_cube_set_fail(s, worker, true, "out of memory");
  cf_cube_free_incoming(&ctx);
  free(ctx.incoming);
  ctx.incoming = NULL;
  output->stats = solver->stats;
  if (s->options.lrup) (void)cf_take_lrup_steps(solver, &output->proof);
cleanup:
  cf_mutex_lock(s->mutex);
  if (s->solvers[worker] == solver) s->solvers[worker] = NULL;
  cf_mutex_unlock(s->mutex);
  cf_free(solver);
}

static void* cf_cube_worker_entry(void* arg) {
  /* arg: malloc'd {search, worker}; freed here. */
  void** packed = (void**)arg;
  CfCubeSearch* s = (CfCubeSearch*)packed[0];
  int worker = (int)(intptr_t)packed[1];
  free(packed);
  cf_cube_run_worker(s, worker);
  cf_mutex_lock(s->mutex);
  s->active--;
  if (s->retire[worker]) s->retiring = false;
  s->loaded[worker] = 1;
  s->cursors[worker] = SIZE_MAX;
  if (s->done) {
    if (s->fail_set[worker] && s->options.lrup &&
        s->status == CF_RESULT_UNSAT && !s->error_set) {
      s->error_set = true;
      s->error_oom = s->fail_alloc[worker] != 0;
      snprintf(s->error_msg, sizeof(s->error_msg), "%s",
               s->fail_msg[worker]);
    }
    cf_mutex_unlock(s->mutex);
    return NULL;
  }
  if (s->fail_set[worker] &&
      (!s->fail_alloc[worker] || s->options.lrup || s->active == 0)) {
    s->error_set = true;
    s->error_oom = s->fail_alloc[worker] != 0;
    snprintf(s->error_msg, sizeof(s->error_msg), "%s",
             s->fail_msg[worker]);
    cf_cube_finish(s, CF_RESULT_UNKNOWN);
    cf_mutex_unlock(s->mutex);
    return NULL;
  }
  {
    bool requeue_ok = cf_cube_requeue(s, worker, s->running[worker]);
    if (!requeue_ok) {
      s->error_set = true;
      s->error_oom = true;
      snprintf(s->error_msg, sizeof(s->error_msg), "out of memory");
      cf_cube_finish(s, CF_RESULT_UNKNOWN);
    } else if (s->fail_set[worker] && s->fail_alloc[worker] &&
               !s->retire[worker]) {
      s->stats.workers_retired++;
    }
  }
  cf_mutex_unlock(s->mutex);
  return NULL;
}

/* ---------------- certificate ---------------- */
static bool cf_cube_append_cnf_clauses(CfCnf* list, const CfCnfFormula* src) {
  size_t i;
  for (i = 0; i < src->len; i++) {
    const int32_t* clause = src->clauses[i].data;
    size_t n = src->clauses[i].len;
    /* cf_clauses_append twin (cf_cube.c local helper): flat append. */
    if (n > SIZE_MAX - list->nlits) return false;
    {
      /* grow via cf_cnf_from_clauses-style manual growth */
      size_t need_lits = list->nlits + n;
      size_t need_off = list->nclauses + 2;
      int32_t* nl = (int32_t*)realloc(list->lits,
                                      (need_lits != 0 ? need_lits : 1) *
                                          sizeof(int32_t));
      uint64_t* no;
      if (nl == NULL) return false;
      list->lits = nl;
      list->lits_cap = need_lits;
      no = (uint64_t*)realloc(list->offsets, need_off * sizeof(uint64_t));
      if (no == NULL) return false;
      list->offsets = no;
      list->offsets_cap = need_off;
    }
    list->offsets[list->nclauses] = (uint64_t)list->nlits;
    if (n != 0) memcpy(list->lits + list->nlits, clause, n * sizeof(int32_t));
    list->nlits += n;
    list->nclauses++;
    list->offsets[list->nclauses] = (uint64_t)list->nlits;
  }
  return true;
}
static bool cf_cube_append_pair(CfCnf* list, int32_t a, int32_t b) {
  int32_t pair[2];
  CfCnfFormula tmp;
  bool ok;
  pair[0] = a;
  pair[1] = b;
  memset(&tmp, 0, sizeof(tmp));
  if (!cf_cnf_formula_push(&tmp, pair, 2)) return false;
  ok = cf_cube_append_cnf_clauses(list, &tmp);
  cf_cnf_formula_free(&tmp);
  return ok;
}
static bool cf_cube_cnf_finish(CfCnf* list) {
  if (list->offsets != NULL) return true;
  list->offsets = (uint64_t*)malloc(sizeof(uint64_t));
  if (list->offsets == NULL) return false;
  list->offsets[0] = 0;
  list->offsets_cap = 1;
  return true;
}

static CfCubeCertificate* cf_cube_build_certificate(CfCubeSearch* s) {
  CfCubeCertificate* cert =
      (CfCubeCertificate*)calloc(1, sizeof(CfCubeCertificate));
  int refuter = -1;
  char* keep = NULL;
  size_t* stack = NULL;
  size_t stack_len = 0, stack_cap = 0;
  size_t* position = NULL;
  size_t kept = 0, i;
  int group;
  if (cert == NULL) return NULL;
  cf_cube_certificate_init(cert);
  cert->base_variables = s->variables + 2 * s->groups;
  if (!cf_cube_append_cnf_clauses(&cert->base, s->cnf) ||
      !cf_cube_cnf_finish(&cert->base)) {
    cf_cube_certificate_free(cert);
    free(cert);
    return NULL;
  }
  for (group = 0; group < s->groups; group++) {
    if (!cf_cube_append_pair(&cert->base, cf_cube_selector(s, group, 0),
                             cf_cube_selector(s, group, 1)) ||
        !cf_cube_append_pair(&cert->base, -cf_cube_selector(s, group, 0),
                             -cf_cube_selector(s, group, 1)) ||
        !cf_cube_append_pair(&cert->selectors,
                             cf_cube_selector(s, group, 0),
                             cf_cube_selector(s, group, 1))) {
      cf_cube_certificate_free(cert);
      free(cert);
      return NULL;
    }
  }
  if (!cf_cube_cnf_finish(&cert->selectors)) {
    cf_cube_certificate_free(cert);
    free(cert);
    return NULL;
  }
  for (i = 0; i < (size_t)s->workers; i++)
    if (s->outputs[i].refuted_formula) { refuter = (int)i; break; }
  if (refuter >= 0) {
    for (i = 0; i < (size_t)s->workers; i++) {
      free(s->outputs[i].cubes);
      s->outputs[i].cubes = NULL;
      s->outputs[i].cubes_len = s->outputs[i].cubes_cap = 0;
      free(s->outputs[i].depths);
      s->outputs[i].depths = NULL;
      s->outputs[i].depths_len = s->outputs[i].depths_cap = 0;
    }
    {
      CfWorkerOutput* out = &s->outputs[refuter];
      out->cubes = (size_t*)malloc(2 * sizeof(size_t));
      out->depths = (size_t*)malloc(2 * sizeof(size_t));
      if (out->cubes == NULL || out->depths == NULL) {
        cf_cube_certificate_free(cert);
        free(cert);
        return NULL;
      }
      out->cubes[0] = 0;
      out->cubes[1] = 1;
      out->cubes_len = 2;
      out->cubes_cap = 2;
      out->depths[0] = 1;
      out->depths[1] = 1;
      out->depths_len = 2;
      out->depths_cap = 2;
    }
  }
  keep = (char*)calloc((size_t)s->workers, 1);
  position = (size_t*)calloc((size_t)s->workers, sizeof(size_t));
  if (keep == NULL || position == NULL) {
    free(keep);
    free(position);
    cf_cube_certificate_free(cert);
    free(cert);
    return NULL;
  }
  for (i = 0; i < (size_t)s->workers; i++) {
    if (s->outputs[i].cubes_len != 0) {
      keep[i] = 1;
      if (!cf_cube_grow_array((void**)&stack, &stack_cap, stack_len + 1,
                              sizeof(size_t))) {
        free(keep); free(position); free(stack);
        cf_cube_certificate_free(cert);
        free(cert);
        return NULL;
      }
      stack[stack_len++] = i;
    }
  }
  while (stack_len != 0) {
    size_t at = stack[--stack_len];
    size_t j;
    for (j = 0; j < s->outputs[at].imports_len; j++) {
      size_t src = s->outputs[at].imports[j].source_part;
      if (src < (size_t)s->workers && !keep[src]) {
        keep[src] = 1;
        if (!cf_cube_grow_array((void**)&stack, &stack_cap, stack_len + 1,
                                sizeof(size_t))) {
          free(keep); free(position); free(stack);
          cf_cube_certificate_free(cert);
          free(cert);
          return NULL;
        }
        stack[stack_len++] = src;
      }
    }
  }
  free(stack);
  for (i = 0; i < (size_t)s->workers; i++)
    if (keep[i]) position[i] = kept++;
  for (i = 0; i < (size_t)s->workers; i++) {
    CfWorkerOutput* output;
    CfCubePart part;
    size_t j;
    if (!keep[i]) continue;
    output = &s->outputs[i];
    cf_cube_part_init(&part);
    /* extension: owned clauses -> CfCnf */
    for (j = 0; j < output->ext_len; j++) {
      CfCnfFormula one;
      bool ok;
      memset(&one, 0, sizeof(one));
      if (!cf_cnf_formula_push(&one, output->extension[j].literals,
                               output->extension[j].len)) {
        cf_cnf_formula_free(&one);
        cf_cube_part_free(&part);
        free(keep); free(position);
        cf_cube_certificate_free(cert);
        free(cert);
        return NULL;
      }
      ok = cf_cube_append_cnf_clauses(&part.extension, &one);
      cf_cnf_formula_free(&one);
      if (!ok) {
        cf_cube_part_free(&part);
        free(keep); free(position);
        cf_cube_certificate_free(cert);
        free(cert);
        return NULL;
      }
    }
    if (!cf_cube_cnf_finish(&part.extension)) {
      cf_cube_part_free(&part);
      free(keep); free(position);
      cf_cube_certificate_free(cert);
      free(cert);
      return NULL;
    }
    part.proof = output->proof;
    memset(&output->proof, 0, sizeof(output->proof));
    part.cubes = output->cubes;
    part.n_cubes = output->cubes_len;
    part.cubes_cap = output->cubes_cap;
    output->cubes = NULL;
    output->cubes_len = output->cubes_cap = 0;
    part.cube_depths = output->depths;
    part.n_depths = output->depths_len;
    part.depths_cap = output->depths_cap;
    output->depths = NULL;
    output->depths_len = output->depths_cap = 0;
    part.imports = output->imports;
    part.n_imports = output->imports_len;
    part.imports_cap = output->imports_cap;
    output->imports = NULL;
    output->imports_len = output->imports_cap = 0;
    for (j = 0; j < part.n_imports; j++) {
      size_t src = part.imports[j].source_part;
      part.imports[j].source_part =
          src < (size_t)s->workers ? position[src] : src;
    }
    if (!cf_cube_certificate_append_part(cert, &part)) {
      cf_cube_part_free(&part);
      free(keep); free(position);
      cf_cube_certificate_free(cert);
      free(cert);
      return NULL;
    }
  }
  free(keep);
  free(position);
  return cert;
}

/* ---------------- lifecycle ---------------- */
static void cf_cube_search_free_state(CfCubeSearch* s) {
  size_t i, j;
  int w;
  if (s->outputs != NULL) {
    for (w = 0; w < s->workers; w++) {
      CfWorkerOutput* out = &s->outputs[w];
      for (j = 0; j < out->ext_len; j++) free(out->extension[j].literals);
      free(out->extension);
      cf_lrup_log_free(&out->proof);
      free(out->cubes);
      free(out->depths);
      free(out->imports);
    }
    free(s->outputs);
  }
  for (i = 0; i < s->pool_len; i++)
    free(s->pool[s->pool_head + i].literals);
  free(s->pool);
  free(s->nodes);
  free(s->queue);
  free(s->solvers);
  free(s->running);
  free(s->retire);
  free(s->loaded);
  free(s->cursors);
  free(s->fail_set);
  free(s->fail_alloc);
  free(s->fail_msg);
  cf_cube_march_clear(s);
  CfIntVec_free(&s->model);
  if (s->mutex != NULL) cf_mutex_destroy(s->mutex);
  free(s);
}

void cf_cube_search_result_init(CfCubeSearchResult* r) {
  if (r != NULL) memset(r, 0, sizeof(*r));
}

void cf_cube_search_result_free(CfCubeSearchResult* r) {
  if (r == NULL) return;
  CfIntVec_free(&r->model);
  if (r->certificate != NULL) {
    cf_cube_certificate_free(r->certificate);
    free(r->certificate);
    r->certificate = NULL;
  }
  memset(r, 0, sizeof(*r));
}

bool cf_cube_search(const CfCnfFormula* cnf, int32_t declared_variables,
                    const CfCubeSearchOptions* options,
                    const CfOptions* base_options,
                    CfCubeSearchResult* result) {
  CfCubeSearch* s;
  CfThread** threads = NULL;
  size_t threads_len = 0, threads_cap = 0;
  uint64_t estimate = 0;
  int w;
  size_t ci;
  if (result == NULL) return false;
  cf_cube_search_result_init(result);
  if (cnf == NULL || options == NULL || base_options == NULL) {
    result->failed = true;
    snprintf(result->error, sizeof(result->error), "invalid cube search options");
    return false;
  }
  if (options->workers < 1 || options->workers > 1024 ||
      options->max_depth < 1 || options->max_depth > CF_CUBE_MAX_GROUPS ||
      options->lookahead_candidates < 1 ||
      (options->share && options->share_size < 1) ||
      !isfinite(options->split_seconds) || options->split_seconds < 0.0 ||
      !(options->time_limit_seconds >= 0.0 &&
        options->time_limit_seconds < 1e9) ||
      !(options->memory_fraction >= 0.0 && options->memory_fraction <= 1.0) ||
      !isfinite(options->memory_growth) || options->memory_growth < 1.0) {
    result->failed = true;
    snprintf(result->error, sizeof(result->error),
             "invalid cube search options");
    return false;
  }
  if (declared_variables < 0 ||
      declared_variables > INT_MAX / 2 - 2 * CF_CUBE_MAX_GROUPS) {
    result->failed = true;
    snprintf(result->error, sizeof(result->error),
             "invalid CNF variable count");
    return false;
  }
  for (ci = 0; ci < cnf->len; ci++) {
    size_t j;
    for (j = 0; j < cnf->clauses[ci].len; j++) {
      int32_t lit = cnf->clauses[ci].data[j];
      if (lit == 0 || lit < -declared_variables || lit > declared_variables) {
        result->failed = true;
        snprintf(result->error, sizeof(result->error),
                 "CNF literal outside the declared variable range");
        return false;
      }
    }
  }
  s = (CfCubeSearch*)calloc(1, sizeof(CfCubeSearch));
  if (s == NULL) {
    result->oom = true;
    return false;
  }
  s->cnf = cnf;
  s->variables = declared_variables;
  s->options = *options;
  s->base_options = base_options;
  s->groups = options->max_depth < 1
                  ? 1
                  : options->max_depth > CF_CUBE_MAX_GROUPS
                        ? CF_CUBE_MAX_GROUPS
                        : options->max_depth;
  s->workers = options->workers < 1 ? 1 : options->workers;
  s->root = options->root_worker && s->workers >= 2;
  s->deadline_ns = UINT64_MAX;
  s->status = CF_RESULT_UNKNOWN;
  if (!cf_mutex_create(&s->mutex)) {
    result->oom = true;
    free(s);
    return false;
  }
  cf_cube_build_march_index(s);
  /* root node + queue */
  if (!cf_cube_grow_array((void**)&s->nodes, &s->nodes_cap, 1,
                          sizeof(CfCubeNode))) {
    result->oom = true;
    cf_cube_search_free_state(s);
    return false;
  }
  memset(&s->nodes[0], 0, sizeof(CfCubeNode));
  s->nodes[0].parent = -1;
  s->nodes[0].children[0] = -1;
  s->nodes[0].children[1] = -1;
  s->nodes[0].owner = -1;
  s->nodes[0].state = CF_NODE_OPEN;
  s->nodes_len = 1;
  if (s->options.time_limit_seconds > 0) {
    uint64_t span =
        (uint64_t)(s->options.time_limit_seconds * 1000000000.0);
    uint64_t now = cf_now_ns();
    s->deadline_ns = span > UINT64_MAX - now ? UINT64_MAX : now + span;
  }
  if (!cf_cube_queue_push_back(s, 0)) {
    result->oom = true;
    cf_cube_search_free_state(s);
    return false;
  }
  s->stats.cubes = 1;
  s->stats.root_worker = s->root;
  /* per-worker arrays */
  s->solvers = (CfSolver**)calloc((size_t)s->workers, sizeof(CfSolver*));
  s->running = (int*)malloc((size_t)s->workers * sizeof(int));
  s->retire = (char*)calloc((size_t)s->workers, 1);
  s->loaded = (char*)calloc((size_t)s->workers, 1);
  s->cursors = (size_t*)malloc((size_t)s->workers * sizeof(size_t));
  s->outputs = (CfWorkerOutput*)calloc((size_t)s->workers,
                                       sizeof(CfWorkerOutput));
  s->fail_set = (char*)calloc((size_t)s->workers, 1);
  s->fail_alloc = (char*)calloc((size_t)s->workers, 1);
  s->fail_msg = (char(*)[160])calloc((size_t)s->workers, sizeof(*s->fail_msg));
  if (s->solvers == NULL || s->running == NULL || s->retire == NULL ||
      s->loaded == NULL || s->cursors == NULL || s->outputs == NULL ||
      s->fail_set == NULL || s->fail_alloc == NULL || s->fail_msg == NULL) {
    result->oom = true;
    cf_cube_search_free_state(s);
    return false;
  }
  for (w = 0; w < s->workers; w++) {
    s->running[w] = -1;
    s->cursors[w] = SIZE_MAX;
  }
  /* Memory budget. */
  {
    uint64_t baseline = cf_process_memory_bytes();
    if (options->memory_limit_bytes) {
      s->limit = options->memory_limit_bytes;
    } else if (cf_available_memory_bytes() != 0) {
      uint64_t available = cf_available_memory_bytes();
      uint64_t extra = (uint64_t)((long double)available *
                                  (long double)options->memory_fraction);
      s->limit = baseline > UINT64_MAX - extra ? UINT64_MAX : baseline + extra;
    } else {
      s->limit = UINT64_MAX;
    }
  }
  s->stats.memory_limit_mib =
      s->limit == UINT64_MAX ? 0 : s->limit / CF_CUBE_KMIB;
  /* Workers start one at a time. */
  for (w = 0; w < s->workers; w++) {
    uint64_t before = cf_process_memory_bytes();
    void** packed;
    CfThread* thread = NULL;
    bool created;
    if (w > 0 && before != 0 && s->limit != UINT64_MAX &&
        (before >= s->limit || estimate > s->limit - before))
      break;
    cf_mutex_lock(s->mutex);
    if (s->done) {
      cf_mutex_unlock(s->mutex);
      break;
    }
    s->cursors[w] = s->pool_base;
    s->active++;
    cf_mutex_unlock(s->mutex);
    packed = (void**)malloc(2 * sizeof(void*));
    if (packed == NULL) {
      cf_mutex_lock(s->mutex);
      s->active--;
      cf_cube_finish(s, CF_RESULT_UNKNOWN);
      cf_mutex_unlock(s->mutex);
      result->oom = true;
      goto join_and_fail;
    }
    packed[0] = (void*)s;
    packed[1] = (void*)(intptr_t)w;
    created = cf_thread_create(&thread, cf_cube_worker_entry, packed);
    if (!created) {
      free(packed);
      cf_mutex_lock(s->mutex);
      s->active--;
      cf_cube_finish(s, CF_RESULT_UNKNOWN);
      cf_mutex_unlock(s->mutex);
      result->failed = true;
      snprintf(result->error, sizeof(result->error),
               "cannot create cube worker thread");
      goto join_and_fail;
    }
    if (!cf_cube_grow_array((void**)&threads, &threads_cap, threads_len + 1,
                            sizeof(CfThread*))) {
      /* Thread already running; it will notice done via finish. */
      cf_mutex_lock(s->mutex);
      cf_cube_finish(s, CF_RESULT_UNKNOWN);
      cf_mutex_unlock(s->mutex);
      /* Leak the CfThread handle on this OOM path (join below via the
       * packed arg is impossible); mark oom and join what we tracked.
       * The untracked thread exits on done and frees its arg. */
      result->oom = true;
      goto join_and_fail;
    }
    threads[threads_len++] = thread;
    s->stats.workers_started++;
    for (;;) {
      bool loaded_done;
      cf_mutex_lock(s->mutex);
      loaded_done = s->done || s->loaded[w] != 0;
      if (!loaded_done && cf_now_ns() >= s->deadline_ns)
        cf_cube_finish(s, CF_RESULT_UNKNOWN);
      loaded_done = s->done || s->loaded[w] != 0;
      cf_mutex_unlock(s->mutex);
      if (loaded_done) break;
      cf_cube_sleep_ms(CF_CUBE_STARTUP_POLL_MS);
    }
    cf_mutex_lock(s->mutex);
    if (s->done) {
      cf_mutex_unlock(s->mutex);
      break;
    }
    cf_mutex_unlock(s->mutex);
    if (w == 0) {
      uint64_t loaded_bytes = cf_process_memory_bytes();
      uint64_t solver_bytes =
          loaded_bytes > before ? loaded_bytes - before : 0;
      long double projected =
          (long double)solver_bytes * (long double)options->memory_growth;
      estimate = projected >= (long double)UINT64_MAX
                     ? UINT64_MAX
                     : (uint64_t)projected;
      if (estimate < CF_CUBE_KMIB) estimate = CF_CUBE_KMIB;
      s->stats.worker_memory_estimate_mib = estimate / CF_CUBE_KMIB;
    }
  }
  /* Memory monitor: sleep in slices so finish/deadline are seen
   * promptly (upstream monitor_ is notified by finish()); the
   * memory sample + retirement cadence stays 200 ms. */
  {
    uint64_t last_sample_ns = cf_now_ns();
    cf_mutex_lock(s->mutex);
    while (!s->done && s->active > 0) {
      uint64_t now_ns;
      cf_mutex_unlock(s->mutex);
      cf_cube_sleep_ms(CF_CUBE_MEMORY_SLICE_MS);
      now_ns = cf_now_ns();
      cf_mutex_lock(s->mutex);
      if (!s->done && now_ns >= s->deadline_ns)
        cf_cube_finish(s, CF_RESULT_UNKNOWN);
      if (s->done) break;
      if (now_ns - last_sample_ns <
          (uint64_t)CF_CUBE_MEMORY_POLL_MS * 1000000ULL)
        continue;
      last_sample_ns = now_ns;
      {
        uint64_t used = cf_process_memory_bytes();
        int retire_at;
        if (used / CF_CUBE_KMIB > s->stats.peak_memory_mib)
          s->stats.peak_memory_mib = used / CF_CUBE_KMIB;
        if (s->limit == UINT64_MAX || used <= s->limit || s->retiring ||
            s->active <= 1)
          continue;
        for (retire_at = (int)threads_len - 1; retire_at > 0; retire_at--) {
          size_t at = (size_t)retire_at;
          if (s->retire[at] || s->solvers[at] == NULL) continue;
          s->retire[at] = 1;
          s->retiring = true;
          cf_solver_interrupt(s->solvers[at]);
          s->stats.workers_retired++;
          break;
        }
      }
    }
    cf_mutex_unlock(s->mutex);
  }
  for (ci = 0; ci < threads_len; ci++) (void)cf_thread_join(threads[ci], NULL);
  threads_len = 0;
  if (s->error_set) {
    result->failed = !s->error_oom;
    result->oom = s->error_oom;
    snprintf(result->error, sizeof(result->error), "%s", s->error_msg);
    /* Result fields stay zeroed (upstream rethrows before building
     * a result); certificate/model transfer skipped. */
    free(threads);
    cf_cube_search_free_state(s);
    return false;
  }
  {
    uint64_t used = cf_process_memory_bytes();
    if (used / CF_CUBE_KMIB > s->stats.peak_memory_mib)
      s->stats.peak_memory_mib = used / CF_CUBE_KMIB;
  }
  result->status = s->status;
  result->model = s->model;
  memset(&s->model, 0, sizeof(s->model));
  for (w = 0; w < s->workers; w++) {
    cf_stats_add(&result->stats, &s->outputs[w].stats);
    s->stats.imported += s->outputs[w].imported;
  }
  result->cube = s->stats;
  if (result->status == CF_RESULT_UNSAT && s->options.lrup) {
    result->certificate = cf_cube_build_certificate(s);
    if (result->certificate == NULL) {
      result->oom = true;
      free(threads);
      cf_cube_search_free_state(s);
      return false;
    }
  }
  free(threads);
  cf_cube_search_free_state(s);
  return true;

join_and_fail:
  for (ci = 0; ci < threads_len; ci++) (void)cf_thread_join(threads[ci], NULL);
  free(threads);
  cf_cube_search_free_state(s);
  return false;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
