#pragma once

#include "competitive_search.hpp"  // CnfFormula
#include "cube_certificate.hpp"
#include "synsat.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace synsat {

// Cube-and-conquer for one CNF on several threads (synsat --cubes N).
//
// Root worker (root_worker, on by default with 2+ workers): worker 0 never
// takes cubes. It solves the whole formula without assumptions, exactly as
// the sequential solver would (its variables are not frozen, so --eliminate
// still applies to it), and shares clauses with the cube workers. Cube
// splitting then cannot make an instance that plain CDCL solves quickly much
// slower than it is alone; the cost is one thread of the N.
//
// Work is split on demand: the first cube worker takes the whole formula as
// the root cube, and whenever a cube worker is idle with no open cube, the
// longest-running cube (run
// for at least split_seconds) is interrupted and split in two by its owner.
// The split variable is chosen inside cube_search: a static March-style
// score sigma(v) = A(v)+B(v)+A(v)B(v) over the input CNF (A/B the capped
// products of (|C|-1) over clauses containing +v/-v, compared in the log
// domain) shortlists candidates, and a 1-level propagation probe over the
// original clauses then prefers the candidate whose two polarities both
// propagate most (max-min balance). When that probe is unavailable
// (conflicting/aborted base propagation, no viable candidate) it falls back
// to Solver::select_split_variable, the previous activity lookahead. The
// owner keeps one half, with all it has
// learned; an idle worker takes the other. A refuted cube whose assumption
// core involves only its first k splits refutes its depth-k ancestor, which
// cancels the rest of that subtree. Workers can share short learned clauses
// over the original variables while they search.
//
// Proofs (lrup): the package format (cube_certificate.hpp) needs one ordered
// list of selector groups shared by all cubes. Group g has two fresh
// selectors {a_g, b_g} with the base clause (a_g v b_g); a tree node at depth
// g that splits on x defines them on its own path p (the selectors chosen
// above it): (-p v -a_g v x) and (-p v -b_g v -x). A worker adds a node's two
// clauses, as its part's extension, before it solves a cube below that node.
// The certified CNF (input + selector clauses) is a definitional extension:
// any model of the input extends to it (on each depth only the node on the
// chosen path is active, so a_g = x, b_g = -x there), hence its refutation
// refutes the input. The package's base starts with the input clauses in
// input order; the selector clauses follow.
struct CubeSearchOptions {
  int workers = 2;
  double split_seconds = 0.5;   // minimum run time before a cube may be split
  int max_depth = 40;           // selector groups; at most 40 (package limit)
  int lookahead_candidates = 16;
  bool share = true;            // live clause sharing between workers
  int share_size = 8;           // longest shared clause (adaptive LBD window)
  bool lrup = false;            // build a cube LRUP package for UNSAT
  bool root_worker = true;      // worker 0 solves the whole formula (needs 2+ workers)
  // Inprocessing on cube workers. Off by default: they reapply assumptions at
  // every clause exchange (about every 100 ms) and inprocess each time, which
  // cost more than it gained on the UNSAT track (2026-12-06: lost
  // adv_gc_n100_k11, slower on post-cbmc-aes). The root worker keeps the
  // configured inprocessing either way.
  bool cube_inprocessing = false;
  double time_limit_seconds = 0;  // give up (Unknown) after this long; 0: none
  // Memory. Every worker holds its own copy of the formula, so `workers` is
  // a maximum: workers start one at a time, and another starts only while
  // the process stays within its budget with one more worker of the
  // estimated size (the first worker's loaded size times memory_growth, for
  // learned clauses). While searching, a process over budget retires its
  // newest worker, whose cube goes back to the queue (the last worker is
  // never retired). The budget is memory_limit_bytes, or, when that is 0,
  // the memory held at the start plus memory_fraction of the physical memory
  // then available. LRUP logs stay in memory until the package is written.
  std::uint64_t memory_limit_bytes = 0;
  double memory_fraction = 0.85;
  double memory_growth = 2.0;
  ProgressCallback progress_callback;
  std::uint64_t seed = 0;  // 0 preserves the legacy seeds
};

struct CubeSearchStats {
  std::uint64_t cubes = 0;          // tree nodes created (root included)
  std::uint64_t splits = 0;
  std::uint64_t refuted = 0;        // cubes refuted by a worker
  std::uint64_t core_pruned = 0;    // of those, refuted at a shallower ancestor
  std::uint64_t cancelled = 0;      // running or open cubes dropped by such pruning
  std::uint64_t imported = 0;       // shared clauses imported
  std::uint64_t march_splits = 0;   // splits chosen by the March-style scorer
  int max_depth = 0;
  int workers_started = 0;
  int workers_retired = 0;                      // stopped for memory
  std::uint64_t memory_limit_mib = 0;           // 0: no limit known
  std::uint64_t worker_memory_estimate_mib = 0;
  std::uint64_t peak_memory_mib = 0;            // process, as sampled
  bool root_worker = false;                     // a root worker ran
  bool solved_by_root = false;                  // and found the answer first
};

struct CubeSearchResult {
  Result status = Result::Unknown;
  std::vector<int> model;  // over the input variables, checked against the CNF
  Stats stats;             // summed over workers
  CubeSearchStats cube;
  std::shared_ptr<CubeLrupCertificate> certificate;  // lrup and UNSAT only
};

CubeSearchResult cube_search(const CnfFormula& cnf, int variables, const CubeSearchOptions& options,
                             const std::function<void(Solver&)>& configure);

}  // namespace synsat
