/* cf_cube_search.h - C port of cdcl/cube_search.{hpp,cpp}
 * (Phase 11b): cube-and-conquer search for one CNF on several
 * threads (synsat --cubes N).
 *
 * Semantics transliterate cube_search.cpp: root worker (worker 0,
 * on by default with 2+ workers) solves the whole formula with the
 * configured inprocessing and shares clauses; cube workers take
 * cubes under selector assumptions over fresh variables after the
 * input's, split the longest-running cube on demand (March-style
 * static scorer + 1-level propagation probe, falling back to
 * cf_select_split_variable), keep one half with their learned
 * clauses, and refute ancestors via assumption cores. Live clause
 * sharing exchanges short learned clauses through the cf_solver
 * export/exchange hooks with the upstream adaptive LBD window.
 * The memory budget (options.memory_limit_bytes, else process
 * baseline + memory_fraction of available memory via
 * cf_memory_info) admits workers one at a time and retires the
 * newest worker while over budget. With options.lrup, an UNSAT
 * result carries a CfCubeCertificate (cfcert/cf_cube.h) built
 * exactly like build_certificate (root refuter lists the two
 * depth-1 cubes; kept parts are the cube-listing ones plus their
 * transitive import sources).
 *
 * Threading: workers run on cf_thread threads, each owning one
 * private CfSolver (the cf_solver.h Phase 11 contract). cf_thread
 * has no condition variable, so the scheduler waits by polling
 * under the state mutex (5 ms idle / 1 ms startup polls bounding
 * wake latency near the upstream notify case, 200 ms memory
 * sampling cadence with 20 ms done-slices); observable semantics
 * match.
 * Progress callbacks are not wired into cube workers in the C
 * port (upstream sets one on each solver): the CLI progress
 * observer is not thread-safe for concurrent solvers, so cube
 * runs simply emit no progress lines.
 *
 * Failure channels mirror cf_competitive: result->oom (allocation
 * failure with no surviving worker path) or result->failed with
 * result->error (invalid options/CNF, or a worker logic failure
 * upstream would throw). Returns true with a result
 * (SAT/UNSAT/UNKNOWN) on success.
 */
#ifndef CFULL_CF_CUBE_SEARCH_H
#define CFULL_CF_CUBE_SEARCH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cf_binary_factor.h" /* CfCnfFormula */
#include "cf_cube.h"          /* CfCubeCertificate (cfcert) */
#include "cf_options.h"
#include "cf_stats.h"
#include "cf_vec.h"

typedef struct {
  int workers;              /* >= 1 (CLI: 0 = off, never passed here) */
  double split_seconds;     /* minimum run time before a cube may split */
  int max_depth;            /* selector groups, 1..40 */
  int lookahead_candidates; /* >= 1 (CLI: 1..1024) */
  bool share;               /* live clause sharing between workers */
  int share_size;           /* longest shared clause (adaptive LBD window) */
  bool lrup;                /* build a cube LRUP package for UNSAT */
  bool root_worker;         /* worker 0 solves the whole formula (needs 2+) */
  bool cube_inprocessing;   /* inprocessing on cube workers too */
  double time_limit_seconds; /* give up (Unknown) after this long; 0: none */
  uint64_t memory_limit_bytes; /* 0: automatic budget (see header) */
  double memory_fraction;   /* default 0.85 */
  double memory_growth;     /* default 2.0 */
  uint64_t seed;            /* 0 preserves the legacy seeds */
} CfCubeSearchOptions;

/* Library defaults (CubeSearchOptions member initializers). */
static inline CfCubeSearchOptions cf_cube_search_options_default(void) {
  CfCubeSearchOptions o;
  o.workers = 2;
  o.split_seconds = 0.5;
  o.max_depth = 40;
  o.lookahead_candidates = 16;
  o.share = true;
  o.share_size = 8;
  o.lrup = false;
  o.root_worker = true;
  o.cube_inprocessing = false;
  o.time_limit_seconds = 0;
  o.memory_limit_bytes = 0;
  o.memory_fraction = 0.85;
  o.memory_growth = 2.0;
  o.seed = 0;
  return o;
}

typedef struct {
  uint64_t cubes;       /* tree nodes created (root included) */
  uint64_t splits;
  uint64_t refuted;     /* cubes refuted by a worker */
  uint64_t core_pruned; /* of those, refuted at a shallower ancestor */
  uint64_t cancelled;   /* running or open cubes dropped by pruning */
  uint64_t imported;    /* shared clauses imported */
  uint64_t march_splits; /* splits chosen by the March-style scorer */
  int max_depth;
  int workers_started;
  int workers_retired; /* stopped for memory (or OOM-recovered) */
  uint64_t memory_limit_mib;          /* 0: no limit known */
  uint64_t worker_memory_estimate_mib;
  uint64_t peak_memory_mib;           /* process, as sampled */
  bool root_worker;                   /* a root worker ran */
  bool solved_by_root;                /* and found the answer first */
} CfCubeSearchStats;

typedef struct {
  int status;          /* CF_RESULT_* */
  CfIntVec model;      /* declared-length signed model on SAT (padded) */
  CfStats stats;       /* summed over workers */
  CfCubeSearchStats cube;
  CfCubeCertificate* certificate; /* owned; lrup && UNSAT only, else NULL */
  bool oom;
  bool failed;
  char error[160];
} CfCubeSearchResult;

void cf_cube_search_result_init(CfCubeSearchResult* r);
void cf_cube_search_result_free(CfCubeSearchResult* r);

/* Model-vs-original check (upstream satisfies()): model holds signed
 * literals indexed by variable-1; every clause must contain its
 * true literal. Used internally; exported for tests. */
bool cf_cube_search_valid_model(const CfCnfFormula* cnf,
                                const int32_t* model, size_t model_len);

/* cube_search transliteration. `cnf` is read-only;
 * `declared_variables` is the DIMACS header count. `base_options`
 * is the CLI configure() options every worker starts from (each
 * worker re-seeds via worker_seed(seed, worker) when seed != 0,
 * exactly as upstream). */
bool cf_cube_search(const CfCnfFormula* cnf, int32_t declared_variables,
                    const CfCubeSearchOptions* options,
                    const CfOptions* base_options,
                    CfCubeSearchResult* result);

#endif /* CFULL_CF_CUBE_SEARCH_H */
