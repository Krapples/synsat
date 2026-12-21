#include "cube_search.hpp"
#include "worker_seed.hpp"
#include "memory_info.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <exception>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

namespace synsat {
namespace {

using Clock = std::chrono::steady_clock;

// Package limits (cube_certificate.hpp): at most 40 binary groups keep the
// selector product within kMaxCertificateProduct, and every tree node may
// end up listed. Without proofs the tree is only capped to bound memory.
constexpr int kMaxGroups = 40;
constexpr std::size_t kMaxProofNodes = kMaxCertificateCubes;
constexpr std::size_t kMaxNodes = std::size_t{1} << 22;
// Shared-clause literals each worker publishes, and imports, per exchange.
constexpr std::size_t kExchangeBudget = 1000;
constexpr std::size_t kMaxBufferedClauses = 32768;
constexpr auto kExchangeInterval = std::chrono::milliseconds(100);
constexpr auto kIdlePoll = std::chrono::milliseconds(20);
constexpr auto kMemoryPoll = std::chrono::milliseconds(200);
constexpr std::uint64_t kMiB = std::uint64_t{1} << 20;

enum class NodeState : std::uint8_t { Open, Running, Split, Refuted };

struct Node {
  int parent = -1;
  int depth = 0;
  std::uint64_t index = 0;  // the choice made at group g is bit g
  int split_variable = 0;
  int children[2] = {-1, -1};
  NodeState state = NodeState::Open;
  int owner = -1;
  bool split_requested = false;
  bool unsplittable = false;
  bool cancelled = false;  // lies below a refuted node
  Clock::time_point start{};
};

struct PoolEntry {
  std::vector<int> literals;
  int source = -1;
  std::uint64_t addition = 0;
};

struct WorkerOutput {
  std::vector<std::vector<int>> extension;  // node definitions, in input order
  LrupLog proof;
  std::vector<std::size_t> cubes, depths;
  std::vector<CubeLrupImport> imports;
  Stats stats;
  std::uint64_t imported = 0;
  bool refuted_formula = false;  // derived the empty clause
};

bool satisfies(const CnfFormula& cnf, const std::vector<int>& model) {
  for (const auto& clause : cnf) {
    bool satisfied = false;
    for (int literal : clause) {
      const auto variable = static_cast<std::size_t>(std::abs(literal));
      if (variable <= model.size() && model[variable - 1] == literal) {
        satisfied = true;
        break;
      }
    }
    if (!satisfied) return false;
  }
  return true;
}

class CubeSearch {
public:
  CubeSearch(const CnfFormula& cnf, int variables, const CubeSearchOptions& options,
             const std::function<void(Solver&)>& configure)
      : cnf_(cnf), variables_(variables), options_(options), configure_(configure),
        groups_(std::clamp(options.max_depth, 1, kMaxGroups)),
        workers_(std::max(1, options.workers)),
        root_(options.root_worker && workers_ >= 2) {
    for (int group = 0; group < groups_; ++group) {
      selector_clauses_.push_back({selector(group, 0), selector(group, 1)});  // at least one
      selector_clauses_.push_back({-selector(group, 0), -selector(group, 1)});  // at most one
    }
    build_march_index();
  }

  CubeSearchResult run() {
    if (options_.time_limit_seconds > 0)
      deadline_ = Clock::now() + std::chrono::duration_cast<Clock::duration>(
                                     std::chrono::duration<double>(options_.time_limit_seconds));
    nodes_.push_back({});
    queue_.push_back(0);
    stats_.cubes = 1;
    stats_.root_worker = root_;
    const auto count = static_cast<std::size_t>(workers_);
    solvers_.assign(count, nullptr);
    running_.assign(count, -1);
    // Workers not (yet) started never hold back pool compaction.
    cursors_.assign(count, std::numeric_limits<std::size_t>::max());
    retire_.assign(count, 0);
    loaded_or_exited_.assign(count, 0);
    outputs_.resize(count);

    // Memory budget for the whole process: the given limit, or what it holds
    // now plus a share of the physical memory still available.
    const std::uint64_t baseline = process_memory_bytes();
    if (options_.memory_limit_bytes) {
      limit_ = options_.memory_limit_bytes;
    } else if (const std::uint64_t available = available_memory_bytes()) {
      const auto extra = static_cast<std::uint64_t>(static_cast<long double>(available) *
                                                    options_.memory_fraction);
      limit_ = baseline > kUnlimited - extra ? kUnlimited : baseline + extra;
    }
    stats_.memory_limit_mib = limit_ == kUnlimited ? 0 : limit_ / kMiB;

    // Workers start one at a time: each loads its copy of the formula, which
    // is measured, and another starts only if a worker of the estimated peak
    // size still fits (a loaded solver grows with its learned clauses).
    std::vector<std::thread> threads;
    threads.reserve(count);
    std::uint64_t estimate = 0;
    for (int w = 0; w < workers_; ++w) {
      const std::uint64_t before = process_memory_bytes();
      if (w > 0 && before && limit_ != kUnlimited &&
          (before >= limit_ || estimate > limit_ - before)) break;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (done_) break;
        cursors_[static_cast<std::size_t>(w)] = pool_base_;
        ++active_;
      }
      try {
        threads.emplace_back([this, w] { guarded_worker(w); });
      } catch (...) {
        {
          std::lock_guard<std::mutex> lock(mutex_);
          --active_;
          finish(Result::Unknown);
        }
        for (auto& thread : threads) thread.join();
        throw;
      }
      ++stats_.workers_started;
      std::unique_lock<std::mutex> lock(mutex_);
      while (!done_ && !loaded_or_exited_[static_cast<std::size_t>(w)]) {
        monitor_.wait_for(lock, kMemoryPoll);
        if (Clock::now() >= deadline_) finish(Result::Unknown);
      }
      if (done_) break;
      lock.unlock();
      if (w == 0) {
        const std::uint64_t loaded = process_memory_bytes();
        const std::uint64_t solver = loaded > before ? loaded - before : 0;
        const long double projected = static_cast<long double>(solver) * options_.memory_growth;
        estimate = projected >= static_cast<long double>(kUnlimited)
            ? kUnlimited : std::max(kMiB, static_cast<std::uint64_t>(projected));
        stats_.worker_memory_estimate_mib = estimate / kMiB;
      }
    }

    // Until the search ends: retire the newest worker while the process is
    // over its budget (never the last one). Its cube goes back to the queue.
    {
      std::unique_lock<std::mutex> lock(mutex_);
      while (!done_ && active_ > 0) {
        monitor_.wait_for(lock, kMemoryPoll);
        if (!done_ && Clock::now() >= deadline_) finish(Result::Unknown);
        if (done_) break;
        lock.unlock();
        const std::uint64_t used = process_memory_bytes();
        lock.lock();
        stats_.peak_memory_mib = std::max(stats_.peak_memory_mib, used / kMiB);
        if (limit_ == kUnlimited || used <= limit_ || retiring_ || active_ <= 1) continue;
        for (int w = static_cast<int>(threads.size()) - 1; w > 0; --w) {
          const auto at = static_cast<std::size_t>(w);
          if (retire_[at] || !solvers_[at]) continue;
          retire_[at] = 1;
          retiring_ = true;
          solvers_[at]->interrupt();
          ++stats_.workers_retired;
          ready_.notify_all();
          break;
        }
      }
    }
    for (auto& thread : threads) thread.join();
    if (error_) std::rethrow_exception(error_);
    stats_.peak_memory_mib = std::max(stats_.peak_memory_mib, process_memory_bytes() / kMiB);

    CubeSearchResult result;
    result.status = status_;
    result.model = std::move(model_);
    for (const auto& output : outputs_) {
      result.stats.add_stats(output.stats);
      stats_.imported += output.imported;
    }
    result.cube = stats_;
    if (status_ == Result::Unsat && options_.lrup) result.certificate = build_certificate();
    return result;
  }

private:
  // Selectors are the variables after the input's: a_g, b_g for group g.
  int selector(int group, int choice) const { return variables_ + 1 + 2 * group + choice; }
  int group_of(int literal) const { return (std::abs(literal) - variables_ - 1) / 2; }

  std::vector<int> path_selectors(int node) const {  // caller holds mutex_
    const Node& entry = nodes_[static_cast<std::size_t>(node)];
    std::vector<int> literals;
    literals.reserve(static_cast<std::size_t>(entry.depth));
    for (int group = 0; group < entry.depth; ++group)
      literals.push_back(selector(group, static_cast<int>((entry.index >> group) & 1U)));
    return literals;
  }

  bool covered(int node) const {  // the node or an ancestor is refuted
    for (; node >= 0; node = nodes_[static_cast<std::size_t>(node)].parent)
      if (nodes_[static_cast<std::size_t>(node)].state == NodeState::Refuted) return true;
    return false;
  }

  void interrupt_owner(const Node& node) {
    if (node.owner >= 0)
      if (Solver* solver = solvers_[static_cast<std::size_t>(node.owner)]) solver->interrupt();
  }

  void finish(Result status) {
    if (done_) return;
    done_ = true;
    status_ = status;
    for (Solver* solver : solvers_)
      if (solver) solver->interrupt();
    ready_.notify_all();
    monitor_.notify_all();
  }

  // Caller holds mutex_. A worker that stops (retired, out of memory, or at
  // the end) hands its running cube back.
  void requeue(int worker, int node) {
    if (node < 0) return;
    Node& entry = nodes_[static_cast<std::size_t>(node)];
    if (entry.state == NodeState::Running && entry.owner == worker && !entry.cancelled &&
        !covered(node)) {
      queue_.push_front(node);
      entry.state = NodeState::Open;
      entry.owner = -1;
      entry.split_requested = false;
      ready_.notify_all();
    }
    running_[static_cast<std::size_t>(worker)] = -1;
  }

  // Marks a node refuted, drops the open and running cubes below it, and
  // refutes each ancestor whose two children are now refuted.
  void refute(int node) {
    nodes_[static_cast<std::size_t>(node)].state = NodeState::Refuted;
    // Depth-first traversal needs only one pending sibling per level.
    std::array<int, kMaxGroups + 1> stack;
    std::size_t pending = 0;
    for (int child : nodes_[static_cast<std::size_t>(node)].children)
      if (child >= 0) stack[pending++] = child;
    while (pending != 0) {
      Node& below = nodes_[static_cast<std::size_t>(stack[--pending])];
      if (!below.cancelled && below.state != NodeState::Refuted &&
          below.state != NodeState::Split) {
        ++stats_.cancelled;
        if (below.state == NodeState::Running) interrupt_owner(below);
      }
      below.cancelled = true;
      for (int child : below.children)
        if (child >= 0) stack[pending++] = child;
    }
    for (int at = node; at > 0;) {
      const int parent = nodes_[static_cast<std::size_t>(at)].parent;
      const Node& up = nodes_[static_cast<std::size_t>(parent)];
      if (up.state == NodeState::Refuted) break;
      if (nodes_[static_cast<std::size_t>(up.children[0])].state != NodeState::Refuted ||
          nodes_[static_cast<std::size_t>(up.children[1])].state != NodeState::Refuted)
        break;
      nodes_[static_cast<std::size_t>(parent)].state = NodeState::Refuted;
      at = parent;
    }
    if (nodes_[0].state == NodeState::Refuted) finish(Result::Unsat);
  }

  bool may_split(const Node& node) const {
    const std::size_t cap = options_.lrup ? kMaxProofNodes : kMaxNodes;
    return !node.unsplittable && !node.cancelled && node.depth < groups_ &&
           nodes_.size() + 2 <= cap;
  }

  // An idle worker asks the longest-running splittable cube to split.
  void request_split() {
    const auto now = Clock::now();
    const auto minimum = std::chrono::duration<double>(options_.split_seconds);
    Node* oldest = nullptr;
    for (int id : running_) {
      if (id < 0) continue;
      Node& node = nodes_[static_cast<std::size_t>(id)];
      if (node.state != NodeState::Running || node.split_requested || !may_split(node)) continue;
      if (now - node.start < minimum) continue;
      if (!oldest || node.start < oldest->start) oldest = &node;
    }
    if (!oldest) return;
    oldest->split_requested = true;
    interrupt_owner(*oldest);
  }

  // Waits for an open cube; -1 once the search is over.
  int take_cube(std::unique_lock<std::mutex>& lock, int worker) {
    while (!done_ && !retire_[static_cast<std::size_t>(worker)]) {
      while (!queue_.empty()) {
        const int id = queue_.front();
        queue_.pop_front();
        Node& node = nodes_[static_cast<std::size_t>(id)];
        if (node.state != NodeState::Open || node.cancelled || covered(id)) continue;
        node.state = NodeState::Running;
        node.owner = worker;
        node.start = Clock::now();
        running_[static_cast<std::size_t>(worker)] = id;
        return id;
      }
      // Every unresolved leaf is open or running, so with neither left the
      // root must have been refuted.
      if (std::all_of(running_.begin(), running_.end(), [](int id) { return id < 0; }))
        throw std::logic_error("cube search ran out of cubes before refuting the root");
      request_split();
      ready_.wait_for(lock, kIdlePoll);
    }
    return -1;
  }

  // A refuted cube: the deepest split its assumption core uses names the
  // ancestor it refutes. Returns the exclusion clause the worker must still
  // derive by weakening its core clause (empty when none is needed).
  std::vector<int> refuted(int worker, int node, const std::vector<int>& core) {
    WorkerOutput& output = outputs_[static_cast<std::size_t>(worker)];
    ++stats_.refuted;
    if (core.empty()) {  // the formula itself is refuted
      output.refuted_formula = true;
      finish(Result::Unsat);
      return {};
    }
    int depth = 0;
    for (int literal : core) {
      const int group = group_of(literal);
      if (literal <= variables_ || group >= nodes_[static_cast<std::size_t>(node)].depth)
        throw std::logic_error("cube assumption core outside the cube");
      depth = std::max(depth, group + 1);
    }
    int ancestor = node;
    while (nodes_[static_cast<std::size_t>(ancestor)].depth > depth)
      ancestor = nodes_[static_cast<std::size_t>(ancestor)].parent;
    if (ancestor != node) ++stats_.core_pruned;
    if (covered(ancestor)) return {};
    std::vector<int> weakening;
    if (options_.lrup) {
      output.cubes.push_back(static_cast<std::size_t>(nodes_[static_cast<std::size_t>(ancestor)].index));
      output.depths.push_back(static_cast<std::size_t>(depth));
    }
    if (options_.lrup && ancestor != node) {
      // The solver logged the core clause (and its weakening to this cube).
      std::vector<int> exclusion = path_selectors(ancestor);
      for (int& literal : exclusion) literal = -literal;
      std::vector<int> core_clause;
      for (int literal : core) core_clause.push_back(-literal);
      std::sort(exclusion.begin(), exclusion.end());
      std::sort(core_clause.begin(), core_clause.end());
      core_clause.erase(std::unique(core_clause.begin(), core_clause.end()), core_clause.end());
      if (exclusion != core_clause) weakening = std::move(exclusion);
    }
    refute(ancestor);
    return weakening;
  }

  void guarded_worker(int worker) {
    std::exception_ptr failure;
    bool allocation_failure = false;
    try {
      run_worker(worker);
    } catch (const std::bad_alloc&) {
      failure = std::current_exception();
      allocation_failure = true;
    } catch (...) {
      failure = std::current_exception();
    }

    std::lock_guard<std::mutex> lock(mutex_);
    const auto at = static_cast<std::size_t>(worker);
    --active_;
    if (retire_[at]) retiring_ = false;
    loaded_or_exited_[at] = 1;
    cursors_[at] = std::numeric_limits<std::size_t>::max();
    monitor_.notify_all();
    if (done_) {
      if (failure && options_.lrup && status_ == Result::Unsat && !error_) error_ = failure;
      return;
    }
    // Recover without proofs if another worker can take over. The LRUP
    // log of a failed worker may be needed by a peer even if it owns no cube.
    if (failure && (!allocation_failure || options_.lrup || active_ == 0)) {
      error_ = failure;
      finish(Result::Unknown);
      return;
    }
    try {
      requeue(worker, running_[at]);
      if (allocation_failure && !retire_[at]) ++stats_.workers_retired;
    } catch (...) {
      // Requeueing can allocate. Keep exception-prone work out of destructors.
      error_ = std::current_exception();
      finish(Result::Unknown);
    }
  }

  void run_worker(int worker) {
    WorkerOutput& output = outputs_[static_cast<std::size_t>(worker)];
    Solver solver;
    configure_(solver);
    if (options_.seed)
      solver.set_seed(worker_seed(options_.seed, static_cast<std::uint64_t>(worker)));
    if (options_.progress_callback)
      solver.set_progress_callback(options_.progress_callback);
    if (options_.lrup) solver.enable_lrup();
    if (variables_) solver.set_variable_scope(variables_, {});
    for (const auto& clause : cnf_) solver.add_clause(clause);
    for (const auto& clause : selector_clauses_) solver.add_clause(clause);
    // The root worker solves the input alone, as the sequential solver does:
    // nothing is added to it later except imports, which skip eliminated
    // variables. Cube workers add node definitions and assumptions over all
    // these variables later: they must never eliminate them.
    const bool root = root_ && worker == 0;
    if (!root) {
      for (int variable = 1; variable <= variables_ + 2 * groups_; ++variable)
        solver.freeze_variable(variable);
      if (!options_.cube_inprocessing) solver.set_inprocessing({});
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      solvers_[static_cast<std::size_t>(worker)] = &solver;
      loaded_or_exited_[static_cast<std::size_t>(worker)] = 1;
      if (done_) solver.interrupt();
      monitor_.notify_all();
    }
    struct Unregister {
      CubeSearch& search;
      int worker;
      ~Unregister() {
        std::lock_guard<std::mutex> lock(search.mutex_);
        search.solvers_[static_cast<std::size_t>(worker)] = nullptr;
      }
    } unregister{*this, worker};

    // Live sharing of short learned clauses over the input variables.
    std::vector<PoolEntry> incoming;
    int lbd = std::min(2, options_.share_size);
    Clock::time_point last_exchange{};
    if (options_.share) {
      const int width = options_.share_size;
      solver.set_clause_export(variables_, width);
      solver.set_clause_export_window(lbd, kExchangeBudget);
      solver.set_clause_exchange(
          [this, worker, width, &lbd, &last_exchange, &solver, &incoming] {
            const auto now = Clock::now();
            if (now - last_exchange < kExchangeInterval) return false;
            last_exchange = now;
            auto batch = solver.take_exported_clauses();
            std::size_t literals = 0;
            for (const auto& entry : batch) literals += entry.literals.size();
            // Widen the LBD window while the budget is underused, narrow it
            // when nearly full (as the synthesis cube workers do).
            if (literals * 4 < kExchangeBudget * 3 && lbd < width) ++lbd;
            if (literals * 100 > kExchangeBudget * 98 && lbd > 2) --lbd;
            solver.set_clause_export_window(lbd, kExchangeBudget);
            std::lock_guard<std::mutex> lock(mutex_);
            if (done_) return false;
            for (auto& entry : batch) {
              if (options_.lrup && entry.addition == 0) continue;  // not citable
              if (pool_.size() == kMaxBufferedClauses) {
                pool_.pop_front();
                ++pool_base_;
              }
              pool_.push_back({std::move(entry.literals), worker, entry.addition});
            }
            collect_incoming(worker, incoming);
            return !incoming.empty();
          },
          [this, root, &solver, &incoming, &output] {
            for (const auto& entry : incoming) {
              if (root && std::any_of(entry.literals.begin(), entry.literals.end(),
                                      [&](int literal) {
                                        return solver.variable_eliminated(std::abs(literal));
                                      }))
                continue;
              const std::uint64_t addition = solver.import_clause(entry.literals);
              ++output.imported;
              if (options_.lrup && addition != 0)
                output.imports.push_back({addition, static_cast<std::size_t>(entry.source),
                                          entry.addition});
            }
            incoming.clear();
          });
    }

    if (root) {
      solve_whole(solver, output);
    } else {
      solve_cubes(worker, solver, output);
    }
    output.stats = solver.stats();
    if (options_.lrup) output.proof = std::move(solver).take_lrup_steps();
  }

  // The root worker: the whole formula, no assumptions. Only finish() (the
  // search ended elsewhere) interrupts it; the memory monitor never retires
  // worker 0.
  void solve_whole(Solver& solver, WorkerOutput& output) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (done_) return;
    }
    const Result result = solver.solve();
    // UNKNOWN is expected if this solver reached a limit or another worker
    // finished. Let the cube workers continue if they are still running.
    if (result == Result::Unknown) return;
    std::vector<int> model;
    if (result == Result::Sat) {
      model = input_model(solver);
      if (!satisfies(cnf_, model)) throw std::logic_error("cube root worker model fails the CNF");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (done_) return;
    if (result == Result::Sat) model_ = std::move(model);
    else output.refuted_formula = true;
    stats_.solved_by_root = true;
    finish(result);
  }

  // A model over the input variables (unassigned ones false).
  std::vector<int> input_model(const Solver& solver) const {
    std::vector<int> model(static_cast<std::size_t>(variables_));
    for (int variable = 1; variable <= variables_; ++variable)
      model[static_cast<std::size_t>(variable - 1)] = -variable;
    for (int literal : solver.model())
      if (literal != 0 && std::abs(literal) <= variables_)
        model[static_cast<std::size_t>(std::abs(literal) - 1)] = literal;
    return model;
  }

  // ---- March-style split scoring (confined to cube_search) ----
  //
  // Formula as implemented (static ranking): for variable v let
  //   A(v) = product over clauses C containing +v of (|C|-1),
  //   B(v) = product over clauses C containing -v of (|C|-1),
  //   sigma(v) = A(v) + B(v) + A(v)B(v)   [= (A+1)(B+1)-1]
  // sigma is compared in the log domain (log-sum-exp of log A, log B and
  // log A + log B) so the products cannot overflow. Conventions needed to
  // make the products well defined: a polarity occurring in no clause has
  // A (resp. B) = 0 rather than the empty product 1 (otherwise unused
  // variables would rank spuriously high), and a unit clause containing
  // the literal contributes the factor |C|-1 = 0 (such a variable is in
  // any case assigned by the base propagation below and excluded).
  // Tautological clauses are dropped and duplicate literals collapsed,
  // mirroring Solver::add_clause.
  //
  // Ambiguity flag: the external memo (tb1_external.md SS1.3/L3) retrieves
  // only sigma(a,b) = a+b+ab, with a/b "per-branch lookahead scores based
  // on the new clauses created" by each assignment, and explicitly marks
  // the exact a/b definition as not retrieved ([partial]); it does not
  // specify the static product above, nor a minimum-clause-length variant.
  // The static product is therefore a March-style proxy for candidate
  // ranking, and the probe below additionally computes the memo-flavoured
  // quantity (clauses shortened during each side's propagation, combined
  // as a+b+ab) but uses it only as a tie-break.
  //
  // Easiness/balance rule: for the top finalists (batches of 3 from the
  // sigma shortlist) both polarities are probed by 1-level propagation
  // over the original clauses from the cube's ancestor literals (the
  // input-space form of the selector assumptions). Candidates with a
  // conflicting polarity are skipped, as in select_split_variable: a
  // failed literal is an implied literal, and one child would be BCP-
  // refuted while the other restates the parent cube. Among viable
  // candidates the winner maximises min(propagated+, propagated-) --
  // balance, so neither child is trivially easy -- then the sum, then
  // the probe sigma, then static sigma. We deliberately do NOT prefer a
  // collapsing side (cheap refute): that is the failed-literal case
  // above, already handled by skipping, and a both-sides-hard split is
  // the literature-consistent choice for minimising the longest cube
  // (Heule et al.'s dynamic cut-off idea, without adding a no-split
  // cut-off, which would change split triggering). Exact ties fall back
  // to the solver's branching-score leader, obtained with a
  // candidates=1 call to select_split_variable (the only activity order
  // the public Solver API exposes; branching_score itself is private),
  // then to the lowest variable index.
  //
  // Limitations: propagation here sees only the original CNF, not the
  // worker's learned/imported clauses or any inprocessing, so a chosen
  // variable could occasionally already be implied by a learned clause
  // under the cube; the split stays sound and complete (one child then
  // refutes quickly) at the cost of one depth level. Any failure of this
  // pass (index unavailable, base conflict, work budget exceeded, no
  // viable candidate) falls back to the unchanged
  // select_split_variable path.
  static std::size_t march_lit_index(int literal) {
    const std::size_t variable = static_cast<std::size_t>(std::abs(literal) - 1);
    return 2 * variable + (literal < 0 ? std::size_t{1} : std::size_t{0});
  }

  void build_march_index() {
    try {
      if (variables_ <= 0 ||
          cnf_.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return;
      const double neg_inf = -std::numeric_limits<double>::infinity();
      std::vector<double> log_pos(static_cast<std::size_t>(variables_) + 1, 0.0);
      std::vector<double> log_neg(static_cast<std::size_t>(variables_) + 1, 0.0);
      std::vector<char> has_pos(static_cast<std::size_t>(variables_) + 1, 0);
      std::vector<char> has_neg(static_cast<std::size_t>(variables_) + 1, 0);
      std::vector<char> zero_pos(static_cast<std::size_t>(variables_) + 1, 0);
      std::vector<char> zero_neg(static_cast<std::size_t>(variables_) + 1, 0);
      std::vector<std::size_t> occ_counts(2 * static_cast<std::size_t>(variables_), 0);
      march_clause_start_.reserve(cnf_.size() + 1);
      march_clause_start_.push_back(0);
      std::vector<int> clause;
      for (const auto& raw : cnf_) {
        clause = raw;
        std::sort(clause.begin(), clause.end(), [](int left, int right) {
          const int a = std::abs(left), b = std::abs(right);
          return a != b ? a < b : left < right;
        });
        clause.erase(std::unique(clause.begin(), clause.end()), clause.end());
        bool tautology = false;
        for (std::size_t at = 1; at < clause.size(); ++at)
          if (std::abs(clause[at]) == std::abs(clause[at - 1])) tautology = true;
        if (tautology) continue;  // Solver::add_clause drops these too
        if (clause.size() == 1) {
          const int literal = clause.front();
          const auto at = static_cast<std::size_t>(std::abs(literal));
          if (literal > 0) { has_pos[at] = 1; zero_pos[at] = 1; }
          else { has_neg[at] = 1; zero_neg[at] = 1; }
        } else if (clause.size() >= 2) {
          const double factor = std::log(static_cast<double>(clause.size() - 1));
          for (int literal : clause) {
            const auto at = static_cast<std::size_t>(std::abs(literal));
            if (literal > 0) { has_pos[at] = 1; log_pos[at] += factor; }
            else { has_neg[at] = 1; log_neg[at] += factor; }
          }
        }
        for (int literal : clause) {
          march_clause_lits_.push_back(literal);
          ++occ_counts[march_lit_index(literal)];
        }
        march_clause_start_.push_back(march_clause_lits_.size());
      }
      march_log_sigma_.assign(static_cast<std::size_t>(variables_) + 1, neg_inf);
      for (int variable = 1; variable <= variables_; ++variable) {
        const auto at = static_cast<std::size_t>(variable);
        const double la = has_pos[at] && !zero_pos[at] ? log_pos[at] : neg_inf;
        const double lb = has_neg[at] && !zero_neg[at] ? log_neg[at] : neg_inf;
        if (la == neg_inf && lb == neg_inf) continue;
        const double lab = la + lb;  // -inf if either side is absent
        const double top = std::max({la, lb, lab});
        march_log_sigma_[at] = top + std::log(std::exp(la - top) + std::exp(lb - top) +
                                              std::exp(lab - top));
      }
      march_occ_start_.assign(occ_counts.size() + 1, 0);
      for (std::size_t at = 0; at < occ_counts.size(); ++at)
        march_occ_start_[at + 1] = march_occ_start_[at] + occ_counts[at];
      march_occ_clauses_.assign(march_occ_start_.back(), 0);
      std::vector<std::size_t> cursor(march_occ_start_.begin(), march_occ_start_.end() - 1);
      const std::size_t cleaned = march_clause_start_.size() - 1;
      for (std::size_t clause_id = 0; clause_id < cleaned; ++clause_id)
        for (std::size_t at = march_clause_start_[clause_id];
             at < march_clause_start_[clause_id + 1]; ++at)
          march_occ_clauses_[cursor[march_lit_index(march_clause_lits_[at])]++] =
              static_cast<int>(clause_id);
      march_total_lits_ = march_clause_lits_.size();
      march_ready_ = true;
    } catch (...) {
      march_clause_start_.clear();
      march_clause_lits_.clear();
      march_occ_start_.clear();
      march_occ_clauses_.clear();
      march_log_sigma_.clear();
      march_total_lits_ = 0;
      march_ready_ = false;
    }
  }

  // Returns the split variable, or the select_split_variable fallback when
  // the March pass cannot choose. Sets march_chosen only on a March choice.
  int select_march_split_variable(Solver& solver, const std::vector<int>& assumptions,
                                  const std::vector<int>& cube_literals, bool& march_chosen) {
    march_chosen = false;
    const auto fallback = [&] {
      return solver.select_split_variable(assumptions, variables_,
                                          options_.lookahead_candidates);
    };
    if (!march_ready_ || variables_ <= 0) return fallback();
    const std::size_t cleaned = march_clause_start_.size() - 1;
    if (cleaned == 0) return fallback();
    // Cumulative clause-visit budget for the whole selection (base plus all
    // probes); exceeding it abandons the March pass for the fallback below.
    const std::size_t work_budget =
        4 * std::clamp(march_total_lits_ * 2, std::size_t{1} << 20, std::size_t{8} << 20);

    const auto enqueue = [](std::vector<std::int8_t>& assign, std::vector<int>& trail,
                            int literal) {
      const auto variable = static_cast<std::size_t>(std::abs(literal));
      const std::int8_t want = literal > 0 ? 1 : -1;
      if (assign[variable] == want) return true;
      if (assign[variable] == -want) return false;
      assign[variable] = want;
      trail.push_back(literal);
      return true;
    };
    // 0 = propagated clean, 1 = conflict, 2 = work budget exceeded.
    const auto propagate = [&](std::vector<std::int8_t>& assign, std::vector<int>& rem,
                               std::vector<char>& sat, std::vector<int>& trail,
                               std::size_t& head, std::size_t& shortened, std::size_t& work) {
      while (head < trail.size()) {
        const int true_literal = trail[head++];
        const std::size_t pos = march_lit_index(true_literal);
        for (std::size_t at = march_occ_start_[pos]; at < march_occ_start_[pos + 1]; ++at) {
          if (++work > work_budget) return 2;
          sat[static_cast<std::size_t>(march_occ_clauses_[at])] = 1;
        }
        const std::size_t neg = march_lit_index(-true_literal);
        for (std::size_t at = march_occ_start_[neg]; at < march_occ_start_[neg + 1]; ++at) {
          if (++work > work_budget) return 2;
          const auto clause_id = static_cast<std::size_t>(march_occ_clauses_[at]);
          if (sat[clause_id]) continue;
          ++shortened;
          if (--rem[clause_id] == 0) return 1;
          if (rem[clause_id] == 1) {
            int unit = 0;
            for (std::size_t lit_at = march_clause_start_[clause_id];
                 lit_at < march_clause_start_[clause_id + 1]; ++lit_at) {
              const int literal = march_clause_lits_[lit_at];
              if (assign[static_cast<std::size_t>(std::abs(literal))] == 0) { unit = literal; break; }
            }
            if (unit == 0 || !enqueue(assign, trail, unit)) return 1;
          }
        }
      }
      return 0;
    };

    // Base propagation: root units of the CNF plus the cube literals.
    std::vector<std::int8_t> assign(static_cast<std::size_t>(variables_) + 1, 0);
    std::vector<int> rem(cleaned);
    for (std::size_t clause_id = 0; clause_id < cleaned; ++clause_id) {
      rem[clause_id] = static_cast<int>(march_clause_start_[clause_id + 1] -
                                        march_clause_start_[clause_id]);
      if (rem[clause_id] == 0) return fallback();
    }
    std::vector<char> sat(cleaned, 0);
    std::vector<int> trail;
    for (std::size_t clause_id = 0; clause_id < cleaned; ++clause_id)
      if (rem[clause_id] == 1 &&
          !enqueue(assign, trail, march_clause_lits_[march_clause_start_[clause_id]]))
        return fallback();
    for (int literal : cube_literals)
      if (literal != 0 && std::abs(literal) <= variables_ && !enqueue(assign, trail, literal))
        return fallback();
    std::size_t head = 0, base_shortened = 0, total_work = 0;
    if (propagate(assign, rem, sat, trail, head, base_shortened, total_work) != 0)
      return fallback();

    // Static-sigma shortlist over variables the base propagation leaves free.
    std::vector<int> vars;
    vars.reserve(static_cast<std::size_t>(variables_));
    for (int variable = 1; variable <= variables_; ++variable)
      if (assign[static_cast<std::size_t>(variable)] == 0 &&
          std::isfinite(march_log_sigma_[static_cast<std::size_t>(variable)]))
        vars.push_back(variable);
    if (vars.empty()) return fallback();
    const auto better_var = [&](int left, int right) {
      const double a = march_log_sigma_[static_cast<std::size_t>(left)];
      const double b = march_log_sigma_[static_cast<std::size_t>(right)];
      if (a != b) return a > b;
      return left < right;
    };
    const std::size_t keep = std::min<std::size_t>(
        static_cast<std::size_t>(std::max(1, options_.lookahead_candidates)), vars.size());
    if (vars.size() > keep)
      std::nth_element(vars.begin(), vars.begin() + static_cast<std::ptrdiff_t>(keep),
                       vars.end(), better_var);
    vars.resize(keep);
    std::sort(vars.begin(), vars.end(), better_var);

    struct Finalist {
      int var = 0;
      std::size_t prop_pos = 0, prop_neg = 0, short_pos = 0, short_neg = 0;
      double probe_sigma = 0.0;
      double log_sigma = 0.0;
    };
    for (std::size_t batch = 0; batch < keep; batch += 3) {
      const std::size_t batch_end = std::min(keep, batch + 3);
      std::vector<Finalist> finalists;
      for (std::size_t at = batch; at < batch_end; ++at) {
        const int variable = vars[at];
        Finalist fin;
        fin.var = variable;
        fin.log_sigma = march_log_sigma_[static_cast<std::size_t>(variable)];
        bool viable = true;
        for (int side = 0; side < 2 && viable; ++side) {
          std::vector<std::int8_t> probe_assign = assign;
          std::vector<int> probe_rem = rem;
          std::vector<char> probe_sat = sat;
          std::vector<int> probe_trail;
          const int literal = side == 0 ? variable : -variable;
          if (!enqueue(probe_assign, probe_trail, literal)) { viable = false; break; }
          std::size_t probe_head = 0, shortened = 0;
          const int probe_result = propagate(probe_assign, probe_rem, probe_sat, probe_trail,
                                             probe_head, shortened, total_work);
          if (probe_result == 2) return fallback();  // budget spent: old probe is cheaper
          if (probe_result != 0) { viable = false; break; }
          if (side == 0) { fin.prop_pos = probe_trail.size(); fin.short_pos = shortened; }
          else { fin.prop_neg = probe_trail.size(); fin.short_neg = shortened; }
        }
        if (!viable) continue;
        const double a = static_cast<double>(fin.short_pos);
        const double b = static_cast<double>(fin.short_neg);
        fin.probe_sigma = a + b + a * b;
        finalists.push_back(fin);
      }
      if (finalists.empty()) continue;
      const auto min_prop = [](const Finalist& fin) {
        return std::min(fin.prop_pos, fin.prop_neg);
      };
      const auto tied = [&](const Finalist& left, const Finalist& right) {
        return min_prop(left) == min_prop(right) &&
               left.prop_pos + left.prop_neg == right.prop_pos + right.prop_neg &&
               left.probe_sigma == right.probe_sigma && left.log_sigma == right.log_sigma;
      };
      std::sort(finalists.begin(), finalists.end(), [&](const Finalist& left,
                                                        const Finalist& right) {
        if (min_prop(left) != min_prop(right)) return min_prop(left) > min_prop(right);
        const std::size_t sum_left = left.prop_pos + left.prop_neg;
        const std::size_t sum_right = right.prop_pos + right.prop_neg;
        if (sum_left != sum_right) return sum_left > sum_right;
        if (left.probe_sigma != right.probe_sigma) return left.probe_sigma > right.probe_sigma;
        if (left.log_sigma != right.log_sigma) return left.log_sigma > right.log_sigma;
        return left.var < right.var;
      });
      int chosen = finalists.front().var;
      if (finalists.size() > 1 && tied(finalists.front(), finalists[1])) {
        // Existing branching order as the tie-break (see header comment).
        const int leader = solver.select_split_variable(assumptions, variables_, 1);
        for (const Finalist& fin : finalists) {
          if (!tied(fin, finalists.front())) break;
          if (fin.var == leader) { chosen = leader; break; }
        }
      }
      march_chosen = true;
      return chosen;
    }
    return fallback();
  }

  void solve_cubes(int worker, Solver& solver, WorkerOutput& output) {
    std::vector<char> has_definitions;
    std::vector<int> assumptions;
    int current = -1;
    while (true) {
      std::vector<std::pair<int, std::vector<int>>> definitions;  // node, clause
      {
        std::unique_lock<std::mutex> lock(mutex_);
        if (retire_[static_cast<std::size_t>(worker)]) break;
        if (current < 0) current = take_cube(lock, worker);
        if (current < 0 || done_) break;
        assumptions = path_selectors(current);
        // Definitions of the split nodes above this cube that this solver
        // does not have yet: (-path v -a_g v x) and (-path v -b_g v -x).
        for (int at = nodes_[static_cast<std::size_t>(current)].parent; at >= 0;
             at = nodes_[static_cast<std::size_t>(at)].parent) {
          if (static_cast<std::size_t>(at) < has_definitions.size() &&
              has_definitions[static_cast<std::size_t>(at)])
            continue;
          const Node& split = nodes_[static_cast<std::size_t>(at)];
          std::vector<int> prefix = path_selectors(at);
          for (int& literal : prefix) literal = -literal;
          for (int choice = 0; choice < 2; ++choice) {
            std::vector<int> clause = prefix;
            clause.push_back(-selector(split.depth, choice));
            clause.push_back(choice == 0 ? split.split_variable : -split.split_variable);
            definitions.emplace_back(at, std::move(clause));
          }
        }
      }
      if (!definitions.empty()) {
        solver.backtrack_to_root();
        for (auto& [at, clause] : definitions) {
          solver.add_clause(clause);
          if (options_.lrup) output.extension.push_back(std::move(clause));
          if (static_cast<std::size_t>(at) >= has_definitions.size())
            has_definitions.resize(static_cast<std::size_t>(at) + 1, 0);
          has_definitions[static_cast<std::size_t>(at)] = 1;
        }
      }
      solver.clear_interrupt();
      {
        // A split request or cancellation may have come before the clear.
        std::lock_guard<std::mutex> lock(mutex_);
        const Node& node = nodes_[static_cast<std::size_t>(current)];
        if (done_ || node.split_requested || node.cancelled ||
            retire_[static_cast<std::size_t>(worker)])
          solver.interrupt();
      }
      const Result result = solver.solve(assumptions);
      const LrupReference core_reference = solver.last_core_reference();

      bool split = false;
      std::vector<int> weakening;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (result == Result::Sat) {
          // A model of the input wherever it was found, even in a cancelled cube.
          std::vector<int> model = input_model(solver);
          if (!satisfies(cnf_, model)) throw std::logic_error("cube worker model fails the CNF");
          if (!done_) {
            model_ = std::move(model);
            finish(Result::Sat);
          }
          break;
        }
        if (done_) break;
        Node& node = nodes_[static_cast<std::size_t>(current)];
        if (result == Result::Unsat) {
          weakening = refuted(worker, current, solver.assumption_core());
          current = -1;
          running_[static_cast<std::size_t>(worker)] = -1;
        } else if (node.cancelled || covered(current)) {
          current = -1;
          running_[static_cast<std::size_t>(worker)] = -1;
        } else if (retire_[static_cast<std::size_t>(worker)]) {
          break;
        } else if (node.split_requested) {
          split = true;
        } else {
          // Every scheduler interrupt has a reason above. An unexplained
          // UNKNOWN can come from a caller-configured solver limit. Retrying
          // the unchanged cube may hit the same limit forever.
          finish(Result::Unknown);
          break;
        }
      }
      if (!weakening.empty()) solver.add_lrup_weakening(std::move(weakening), core_reference);
      if (!split) continue;

      std::vector<int> cube_literals;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (done_ || retire_[static_cast<std::size_t>(worker)]) break;
        if (nodes_[static_cast<std::size_t>(current)].cancelled || covered(current)) {
          current = -1;
          running_[static_cast<std::size_t>(worker)] = -1;
          continue;
        }
        // Input-space form of this cube's selector assumptions: each
        // ancestor's split literal as fixed by the choice bit on the path.
        for (int at = current; nodes_[static_cast<std::size_t>(at)].parent >= 0;) {
          const Node& parent = nodes_[static_cast<std::size_t>(
              nodes_[static_cast<std::size_t>(at)].parent)];
          const int choice =
              static_cast<int>((nodes_[static_cast<std::size_t>(at)].index >> parent.depth) & 1U);
          cube_literals.push_back(choice == 0 ? parent.split_variable
                                              : -parent.split_variable);
          at = nodes_[static_cast<std::size_t>(at)].parent;
        }
        std::reverse(cube_literals.begin(), cube_literals.end());
        solver.clear_interrupt();
      }
      bool march_chosen = false;
      const int variable =
          select_march_split_variable(solver, assumptions, cube_literals, march_chosen);
      std::lock_guard<std::mutex> lock(mutex_);
      if (done_) break;
      if (retire_[static_cast<std::size_t>(worker)]) break;
      Node& node = nodes_[static_cast<std::size_t>(current)];
      node.split_requested = false;
      if (node.cancelled || covered(current)) {
        current = -1;
        running_[static_cast<std::size_t>(worker)] = -1;
        continue;
      }
      if (variable == 0 || !may_split(node)) {
        node.unsplittable = true;  // keep solving it whole
        continue;
      }
      const int depth = node.depth;
      const std::uint64_t index = node.index;
      const int first = static_cast<int>(nodes_.size());
      // Allocate both slots and the queue entry before committing a split.
      // A failed allocation leaves the original running node requeueable.
      const auto cap = options_.lrup ? kMaxProofNodes : kMaxNodes;
      if (nodes_.capacity() - nodes_.size() < 2)
        nodes_.reserve(std::min(cap, std::max(nodes_.size() + 2, nodes_.capacity() * 2)));
      queue_.push_front(first + 1);
      for (int choice = 0; choice < 2; ++choice) {
        Node child;
        child.parent = current;
        child.depth = depth + 1;
        child.index = index | (static_cast<std::uint64_t>(choice) << depth);
        nodes_.push_back(child);
      }
      Node& parent = nodes_[static_cast<std::size_t>(current)];
      parent.state = NodeState::Split;
      parent.split_variable = variable;
      parent.children[0] = first;
      parent.children[1] = first + 1;
      ++stats_.splits;
      if (march_chosen) ++stats_.march_splits;
      stats_.cubes += 2;
      stats_.max_depth = std::max(stats_.max_depth, depth + 1);
      // The owner keeps the first half with its learned clauses; the other
      // half goes to the front of the queue for an idle worker.
      Node& kept = nodes_[static_cast<std::size_t>(first)];
      kept.state = NodeState::Running;
      kept.owner = worker;
      kept.start = Clock::now();
      ready_.notify_all();
      current = first;
      running_[static_cast<std::size_t>(worker)] = first;
    }
  }

  // Caller holds mutex_. Copies pool entries from other workers up to the
  // exchange budget, then drops entries every worker has read.
  void collect_incoming(int worker, std::vector<PoolEntry>& incoming) {
    incoming.clear();
    std::size_t& cursor = cursors_[static_cast<std::size_t>(worker)];
    cursor = std::max(cursor, pool_base_);
    std::size_t literals = 0;
    const std::size_t end = pool_base_ + pool_.size();
    for (; cursor < end; ++cursor) {
      const PoolEntry& entry = pool_[cursor - pool_base_];
      if (entry.source == worker) continue;
      if (!incoming.empty() && literals + entry.literals.size() > kExchangeBudget) break;
      incoming.push_back(entry);
      literals += entry.literals.size();
    }
    const std::size_t oldest = *std::min_element(cursors_.begin(), cursors_.end());
    while (pool_base_ < oldest && !pool_.empty()) {
      pool_.pop_front();
      ++pool_base_;
    }
  }

  std::shared_ptr<CubeLrupCertificate> build_certificate() {
    auto certificate = std::make_shared<CubeLrupCertificate>();
    certificate->base_variables = variables_ + 2 * groups_;
    certificate->base = cnf_;
    certificate->base.insert(certificate->base.end(), selector_clauses_.begin(),
                             selector_clauses_.end());
    for (int group = 0; group < groups_; ++group)
      certificate->selectors.push_back({selector(group, 0), selector(group, 1)});

    // Parts that list cubes, plus every part they import from (transitively).
    // A worker that refuted the formula outright lists the two depth-1 cubes,
    // which its empty clause covers, and the other parts list none.
    const auto refuter = std::find_if(outputs_.begin(), outputs_.end(),
                                      [](const WorkerOutput& o) { return o.refuted_formula; });
    if (refuter != outputs_.end()) {
      for (auto& output : outputs_) output.cubes.clear(), output.depths.clear();
      refuter->cubes = {0, 1};
      refuter->depths = {1, 1};
    }
    std::vector<char> keep(outputs_.size(), 0);
    std::vector<std::size_t> stack;
    for (std::size_t at = 0; at < outputs_.size(); ++at)
      if (!outputs_[at].cubes.empty()) keep[at] = 1, stack.push_back(at);
    while (!stack.empty()) {
      const std::size_t at = stack.back();
      stack.pop_back();
      for (const auto& import : outputs_[at].imports)
        if (!keep[import.source_part]) keep[import.source_part] = 1, stack.push_back(import.source_part);
    }
    std::vector<std::size_t> position(outputs_.size(), 0);
    std::size_t kept = 0;
    for (std::size_t at = 0; at < outputs_.size(); ++at)
      if (keep[at]) position[at] = kept++;
    for (std::size_t at = 0; at < outputs_.size(); ++at) {
      if (!keep[at]) continue;
      WorkerOutput& output = outputs_[at];
      // Each worker added the base clauses first, then only its extension.
      CubeLrupPart part;
      part.extension = std::move(output.extension);
      part.proof = std::move(output.proof);
      part.cubes = std::move(output.cubes);
      part.cube_depths = std::move(output.depths);
      part.imports = std::move(output.imports);
      for (auto& import : part.imports) import.source_part = position[import.source_part];
      certificate->parts.push_back(std::move(part));
    }
    return certificate;
  }

  const CnfFormula& cnf_;
  const int variables_;
  const CubeSearchOptions options_;
  const std::function<void(Solver&)>& configure_;
  const int groups_;
  const int workers_;
  const bool root_;  // worker 0 solves the whole formula and takes no cubes
  std::vector<std::vector<int>> selector_clauses_;
  // March-style split index over cnf_ (built once, then read-only).
  bool march_ready_ = false;
  std::vector<double> march_log_sigma_;            // per variable, log of sigma
  std::vector<std::size_t> march_clause_start_;    // cleaned clauses, CSR
  std::vector<int> march_clause_lits_;
  std::vector<std::size_t> march_occ_start_;       // occurrence CSR by literal
  std::vector<int> march_occ_clauses_;
  std::size_t march_total_lits_ = 0;

  std::mutex mutex_;
  std::condition_variable ready_;
  std::vector<Node> nodes_;
  std::deque<int> queue_;
  std::vector<Solver*> solvers_;
  std::vector<int> running_;  // each worker's running cube, or -1
  std::vector<char> retire_;  // set by the memory monitor
  std::vector<char> loaded_or_exited_;  // releases the startup wait even on failure
  int active_ = 0;            // started workers that have not exited
  bool retiring_ = false;     // one retirement at a time, so memory can settle
  static constexpr std::uint64_t kUnlimited = std::numeric_limits<std::uint64_t>::max();
  std::uint64_t limit_ = kUnlimited;
  Clock::time_point deadline_ = Clock::time_point::max();
  std::condition_variable monitor_;
  bool done_ = false;
  Result status_ = Result::Unknown;
  std::vector<int> model_;
  std::exception_ptr error_;
  std::deque<PoolEntry> pool_;
  std::size_t pool_base_ = 0;
  std::vector<std::size_t> cursors_;
  std::vector<WorkerOutput> outputs_;
  CubeSearchStats stats_;
};

}  // namespace

CubeSearchResult cube_search(const CnfFormula& cnf, int variables, const CubeSearchOptions& options,
                             const std::function<void(Solver&)>& configure) {
  if (variables < 0 || variables > std::numeric_limits<int>::max() / 2 - 2 * kMaxGroups)
    throw std::invalid_argument("invalid CNF variable count");
  if (options.workers < 1 || options.workers > 1024 ||
      options.max_depth < 1 || options.max_depth > kMaxGroups ||
      options.lookahead_candidates < 1 ||
      (options.share && options.share_size < 1) ||
      !std::isfinite(options.split_seconds) || options.split_seconds < 0.0 ||
      !(options.time_limit_seconds >= 0.0 && options.time_limit_seconds < 1e9) ||
      !(options.memory_fraction >= 0.0 && options.memory_fraction <= 1.0) ||
      !std::isfinite(options.memory_growth) || options.memory_growth < 1.0)
    throw std::invalid_argument("invalid cube search options");
  for (const auto& clause : cnf)
    for (int literal : clause)
      if (literal == 0 || literal < -variables || literal > variables)
        throw std::invalid_argument("CNF literal outside the declared variable range");
  return CubeSearch(cnf, variables, options, configure).run();
}

}  // namespace synsat
