#include "binary_factor.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace synsat {
namespace {

using Clause = std::vector<int>;
using Adjacency = std::unordered_map<int, std::unordered_set<int>>;

// Normalized binary edge (min literal, max literal) packed into one key.
std::uint64_t edge_key(int a, int b) {
  if (b < a) std::swap(a, b);
  return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(a)) << 32) |
         static_cast<std::uint32_t>(b);
}

int literal_variable(int literal) { return literal < 0 ? -literal : literal; }

bool is_binary_edge(const Clause& clause) {
  return clause.size() == 2 && clause[0] != clause[1];
}

}  // namespace

BinaryFactorResult analyze_binary_factor(
    const CnfFormula& cnf, int declared_variables, const BinaryFactorOptions& options,
    std::chrono::steady_clock::time_point deadline,
    const std::atomic<bool>* cancel) {
  const auto started = std::chrono::steady_clock::now();
  const bool has_deadline = deadline != std::chrono::steady_clock::time_point::max();
  // Cooperative cancel (detector prologue fix) rides the same bail paths
  // as deadline expiry: a set flag discards the partial transform with
  // deadline_exceeded set, exactly as a wave-48 DET-HARD bail does.
  const auto past_deadline = [&] {
    return (cancel != nullptr && cancel->load(std::memory_order_relaxed)) ||
           (has_deadline && std::chrono::steady_clock::now() >= deadline);
  };
  BinaryFactorResult result;
  result.clauses_before = cnf.size();
  result.transformed_vars = declared_variables < 0 ? 0 : declared_variables;

  // Binary-clause adjacency over literals, edge-multiset collapsed by set
  // (prototype: adjacency over literals, edge_count collapsed the same way);
  // the live multiset below keeps the multiplicities.
  Adjacency adj;
  std::unordered_map<std::uint64_t, std::size_t> final_bin;
  std::size_t binary_edges = 0;
  std::size_t binary_clause_count = 0;  // size-2 clauses, counted in setup
  int orig_maxvar = result.transformed_vars;
  std::size_t clauses_seen = 0;
  for (const auto& clause : cnf) {
    // Setup-bail: adj/final_bin are incomplete here, so rebuilding from
    // them would drop unprocessed clauses -- unsafe. Bail with no
    // factorization (transformed left empty; callers guard on
    // has_transform / deadline_exceeded).
    if ((++clauses_seen & 1023) == 0 && past_deadline()) {
      BinaryFactorResult bail;
      bail.clauses_before = cnf.size();
      bail.clauses_after = cnf.size();
      bail.transformed_vars = result.transformed_vars;
      bail.deadline_exceeded = true;
      // Partial count (setup incomplete); the result is discarded by
      // callers on deadline bail. Avoids a full-CNF recount on the bail
      // path, which alone cost ~0.5s cold-cache on sembuster_4200.
      bail.binary_before = binary_clause_count;
      bail.binary_after = bail.binary_before;
      // transformed intentionally left empty on deadline bail: copying the
      // whole CNF took ~1s on sembuster_4200 and blew the deadline it was
      // honouring. Valid only when has_transform (all callers guard).
      bail.seconds =
          std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
      return bail;
    }
    if (clause.size() == 2) ++binary_clause_count;
    for (int literal : clause)
      orig_maxvar = std::max(orig_maxvar, literal_variable(literal));
    if (is_binary_edge(clause)) {
      ++binary_edges;
      adj[clause[0]].insert(clause[1]);
      adj[clause[1]].insert(clause[0]);
      ++final_bin[edge_key(clause[0], clause[1])];
    }
  }
  result.binary_before = binary_clause_count;

  const std::size_t pass_budget =
      options.neighbor_scan_budget ? options.neighbor_scan_budget
                                   : std::max<std::size_t>(2000000, 20 * binary_edges);
  const int passes = std::max(0, options.passes);
  const int max_factors = std::max(0, options.max_factors);
  const int min_degree_first = std::max(0, options.min_degree_first);

  int next_var = orig_maxvar;
  CnfFormula added;  // new binary clauses in application order

  for (int pass = 0; pass < passes; ++pass) {
    if (past_deadline()) {
      result.deadline_exceeded = true;
      break;
    }
    std::size_t applied_this_pass = 0;
    std::size_t scans = 0;  // neighbor visits this pass (budget is per pass)

    // Schedule: literals with binary degree >= min_degree_first, descending
    // degree, ties by literal (prototype determinism). Degrees are captured
    // once into (literal, degree) pairs instead of looked up through adj in
    // the sort comparator (two hash lookups per comparison -- the dominant
    // cost on dense instances, and uninterruptible mid-sort). The order is
    // total (literals are unique), so the sorted schedule -- and therefore
    // every downstream choice and the result -- is identical.
    std::vector<std::pair<int, std::size_t>> schedule_degrees;
    schedule_degrees.reserve(adj.size());
    std::size_t schedule_seen = 0;
    bool schedule_deadline = false;
    for (const auto& [literal, partners] : adj) {
      if ((++schedule_seen & 1023) == 0 && past_deadline()) {
        result.deadline_exceeded = true;
        schedule_deadline = true;
        break;
      }
      if (static_cast<int>(partners.size()) >= min_degree_first)
        schedule_degrees.emplace_back(literal, partners.size());
    }
    if (schedule_deadline) break;
    std::sort(schedule_degrees.begin(), schedule_degrees.end(),
              [](const auto& a, const auto& b) {
                return a.second != b.second ? a.second > b.second : a.first < b.first;
              });
    if (past_deadline()) {
      result.deadline_exceeded = true;
      break;
    }
    std::vector<int> schedule;
    schedule.reserve(schedule_degrees.size());
    for (const auto& [literal, degree] : schedule_degrees) {
      (void)degree;
      schedule.push_back(literal);
    }

    bool pass_aborted = false;
    for (int f0 : schedule) {
      // Per-candidate check (wave 47/48): each candidate copies a quotient
      // set and may apply a block, work not charged to the scan counter; a
      // 1024-candidate cadence overran the deadline by ~0.75s on
      // sembuster_4200. past_deadline() is clock-free without a deadline.
      if (past_deadline()) {
        result.deadline_exceeded = true;
        break;
      }
      if (pass_aborted) break;
      if (scans > pass_budget) {
        result.budget_exhausted = true;
        break;
      }
      if (options.factors_original_only && literal_variable(f0) > orig_maxvar) continue;
      const auto f0_it = adj.find(f0);
      if (f0_it == adj.end() || f0_it->second.size() < 2) continue;

      std::vector<int> chain{f0};
      std::unordered_set<int> quotients = f0_it->second;
      bool have_best = false;
      long long best_reduction = 0;
      std::vector<int> best_chain;
      std::vector<int> best_quotients;

      while (static_cast<int>(chain.size()) < max_factors) {
        std::unordered_map<int, std::size_t> counts;
        bool aborted = false;
        bool deadline_hit = false;
        for (int q : quotients) {
          const auto q_it = adj.find(q);
          if (q_it == adj.end()) continue;
          for (int nxt : q_it->second) {
            if (++scans > pass_budget) {
              aborted = true;
              break;
            }
            if ((scans & 1023) == 0 && past_deadline()) {
              aborted = true;
              deadline_hit = true;
              break;
            }
            if (std::find(chain.begin(), chain.end(), nxt) != chain.end()) continue;
            if (options.factors_original_only &&
                literal_variable(nxt) > orig_maxvar)
              continue;
            ++counts[nxt];
          }
          if (aborted) break;
        }
        if (aborted) {
          // Fail open: abandon this chain and stop the pass; blocks already
          // applied stay applied (a partial factorization is sound). The
          // pass-top deadline check stops any further passes after this.
          if (deadline_hit)
            result.deadline_exceeded = true;
          else
            result.budget_exhausted = true;
          pass_aborted = true;
          break;
        }
        if (counts.empty()) break;
        // Max count, tie-break max degree, then smallest literal.
        int nxt_best = 0;
        std::size_t best_count = 0;
        std::size_t best_degree = 0;
        bool have_candidate = false;
        for (const auto& [candidate, count] : counts) {
          const auto c_it = adj.find(candidate);
          const std::size_t degree = c_it == adj.end() ? 0 : c_it->second.size();
          if (!have_candidate || count > best_count ||
              (count == best_count &&
               (degree > best_degree ||
                (degree == best_degree && candidate < nxt_best)))) {
            nxt_best = candidate;
            best_count = count;
            best_degree = degree;
            have_candidate = true;
          }
        }
        if (best_count < 2) break;
        std::unordered_set<int> survivors;
        for (int q : quotients) {
          const auto q_it = adj.find(q);
          if (q_it != adj.end() && q_it->second.count(nxt_best)) survivors.insert(q);
        }
        quotients = std::move(survivors);
        chain.push_back(nxt_best);
        const long long k = static_cast<long long>(chain.size());
        const long long m = static_cast<long long>(quotients.size());
        const long long reduction = (k - 1) * m - k;
        if (!have_best || reduction > best_reduction) {
          have_best = true;
          best_reduction = reduction;
          best_chain = chain;
          best_quotients.assign(quotients.begin(), quotients.end());
        }
      }
      if (pass_aborted) break;
      if (!have_best || best_reduction <= options.bound) continue;

      std::sort(best_quotients.begin(), best_quotients.end());
      // Verify the complete bipartite block is present in the live adjacency.
      bool complete = true;
      for (int f : best_chain) {
        const auto f_it = adj.find(f);
        if (f_it == adj.end()) {
          complete = false;
          break;
        }
        for (int q : best_quotients)
          if (!f_it->second.count(q)) {
            complete = false;
            break;
          }
        if (!complete) break;
      }
      if (!complete) continue;  // unreachable by construction; fail open

      const int e = ++next_var;
      // Remove the k*m edges from the live adjacency and multiset (one copy
      // each; duplicate copies beyond the first stay in the multiset).
      for (int f : best_chain) {
        for (int q : best_quotients) {
          adj[f].erase(q);
          adj[q].erase(f);
          const auto key = edge_key(f, q);
          if (auto it = final_bin.find(key); it != final_bin.end()) {
            if (--it->second == 0) final_bin.erase(it);
          }
        }
      }
      // Add dividers (e|fi) then quotients (-e|qj), in application order.
      for (int f : best_chain) {
        added.push_back({e, f});
        adj[e].insert(f);
        adj[f].insert(e);
        ++final_bin[edge_key(e, f)];
      }
      for (int q : best_quotients) {
        added.push_back({-e, q});
        adj[-e].insert(q);
        adj[q].insert(-e);
        ++final_bin[edge_key(-e, q)];
      }
      ++result.applications;
      ++applied_this_pass;
    }
    if (applied_this_pass == 0) break;
  }

  result.aux_vars = static_cast<std::size_t>(next_var - orig_maxvar);
  result.has_transform = result.aux_vars > 0;
  result.transformed_vars = next_var;
  // Deadline bail-out (and the no-application case): return the input
  // unchanged instead of running the staged rebuild below. Rebuilding a
  // partial factorization costs seconds on dense multi-million-clause
  // inputs (live-multiset copy + per-clause hash emits), which would blow
  // straight through the deadline the caller just waited for -- and a
  // deadline-truncated transform is discarded by callers anyway, so
  // materializing then discarding it is pure waste. Partial applications
  // are therefore dropped (aux/applications reset) -- safety first: the
  // returned result is exactly "no factorization". When aux == 0 (no
  // deadline involved) the rebuild would emit the input clauses verbatim
  // (added is empty and final_bin is the input edge multiset), so the copy
  // is bit-identical output, without the hash round-trip.
  if (result.deadline_exceeded || result.aux_vars == 0) {
    if (result.deadline_exceeded) {
      result.aux_vars = 0;
      result.applications = 0;
      result.has_transform = false;
      result.transformed_vars = orig_maxvar;
    }
    result.binary_after = result.binary_before;
    result.clauses_after = result.clauses_before;
    if (!result.deadline_exceeded) result.transformed = cnf;
    result.seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    return result;
  }

  // Rebuild: original clauses in order minus removed binary edges, plus the
  // added clauses in application order -- both consuming the LIVE final
  // multiset, so an edge added by an earlier factorization and removed by a
  // later one is not emitted (staged-multiset discipline).
  // Hard deadline inside the rebuild (DET-HARD): the scan above bails at
  // the deadline, but a scan finishing just before it would otherwise run
  // this unbounded rebuild (multiset copy + per-clause hash emits) for
  // seconds past the budget on dense inputs. Expiry discards the whole
  // transform with the same bail shape as above -- never a partial output.
  const auto rebuild_bail = [&]() {
    result.deadline_exceeded = true;
    result.aux_vars = 0;
    result.applications = 0;
    result.has_transform = false;
    result.transformed_vars = orig_maxvar;
    result.binary_after = result.binary_before;
    result.clauses_after = result.clauses_before;
    // transformed left empty on deadline bail (see setup bail): copying
    // the input CNF here would blow through the deadline being honoured.
    // The rebuild checks above/below (pre-copy, post-copy, every-1024
    // emit) are unchanged from ad24d85.
    result.seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    return result;
  };
  if (past_deadline()) return rebuild_bail();
  std::unordered_map<std::uint64_t, std::size_t> remaining = final_bin;
  if (past_deadline()) return rebuild_bail();
  CnfFormula out;
  out.reserve(cnf.size() + added.size());
  const auto emit_binary = [&](const Clause& clause) {
    const auto it = remaining.find(edge_key(clause[0], clause[1]));
    if (it == remaining.end() || it->second == 0) return;
    if (--it->second == 0) remaining.erase(it);
    out.push_back(clause);
  };
  std::size_t emitted = 0;
  for (const auto& clause : cnf) {
    if ((++emitted & 1023) == 0 && past_deadline()) return rebuild_bail();
    if (is_binary_edge(clause)) {
      emit_binary(clause);
      continue;
    }
    out.push_back(clause);
  }
  for (const auto& clause : added) {
    if ((++emitted & 1023) == 0 && past_deadline()) return rebuild_bail();
    emit_binary(clause);
  }

  result.binary_after = 0;
  for (const auto& clause : out)
    if (clause.size() == 2) ++result.binary_after;
  result.clauses_after = out.size();
  result.transformed = std::move(out);
  result.seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
  return result;
}

}  // namespace synsat
