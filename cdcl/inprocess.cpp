// Inprocessing: root-level simplification, failed-literal probing,
// vivification, subsumption with self-subsuming strengthening, and bounded
// variable elimination with gate detection. The techniques follow CaDiCaL
// and Kissat in simplified form.
//
// Proof discipline (LRUP / lrat_isa): every clause added here is RUP with
// explicit hints, and clauses are only ever replaced by "add the new clause,
// then delete the old one". A clause is never edited in place, so watch
// lists, reasons and LRUP references stay valid. Clauses that are reasons of
// root-level assignments are never touched: record_lrup walks those reasons.
#include "synsat.hpp"
#include "synsat_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

namespace synsat {

namespace {
constexpr int kInterrupted = -2;
int abs_lit(int literal) { return literal < 0 ? -literal : literal; }
constexpr std::size_t kElimOccurrenceLimit = 100;  // per polarity (CaDiCaL elimocclim)
constexpr std::size_t kElimClauseLimit = 100;      // resolvent and antecedent size
constexpr std::size_t kSubsumeClauseLimit = 100;
} // namespace

void Solver::set_inprocessing(const InprocessOptions& options) { inprocess_ = options; }
void Solver::set_inprocess_interval(std::uint64_t base) { inprocess_interval_ = std::max<std::uint64_t>(1, base); }
void Solver::set_inprocess_anytime(bool enabled) { inprocess_anytime_ = enabled; }

void Solver::freeze_variable(int variable) {
  if (variable <= 0) throw std::invalid_argument("variable identifiers are one-based");
  ensure_variable(variable);
  check_not_eliminated(variable);
  frozen_[static_cast<std::size_t>(variable - 1)] = 1;
}

bool Solver::variable_eliminated(int variable) const {
  return variable > 0 && variable <= variable_count_ &&
         eliminated_[static_cast<std::size_t>(variable - 1)] != 0;
}

void Solver::check_not_eliminated(int literal) const {
  const int variable = abs_lit(literal);
  if (variable >= 1 && variable <= variable_count_ &&
      eliminated_[static_cast<std::size_t>(variable - 1)])
    throw std::logic_error("variable " + std::to_string(variable) +
                           " was eliminated; freeze variables used after the first solve");
}

bool Solver::inprocessing_enabled() const {
  if (proof_enabled_ || !consistent_) return false;
  return inprocess_.probe || inprocess_.vivify || inprocess_.subsume || inprocess_.eliminate ||
         inprocess_.substitute;
}

bool Solver::propagate_root() {
  const int conflict = propagate();
  if (conflict == kInterrupted) return true;
  if (conflict >= 0) {
    if (lrup_enabled_) record_lrup_conflict(conflict);
    consistent_ = false;
    return false;
  }
  return true;
}

int Solver::add_derived_clause(const std::vector<int>& literals, bool learned, int lbd,
                               ProofRef proof_ref) {
  // A derived clause that no proof records makes later DRUP enablement
  // unsound, not just incomplete; count it for set_proof_enabled's guard.
  if (!proof_enabled_ && !lrup_enabled_) ++unlogged_derived_;
  const int id = attach_clause(literals, learned, lbd, true, proof_ref);
  ++inprocess_clause_version_;  // W22-A: a clause appeared; root_simplify must rescan
  if (learned) {
    // attach_clause counts a learned clause as newly learned by search.
    --stats_.learned;
    if (learned_since_reduce_ > 0) --learned_since_reduce_;
  }
  return id;
}

void Solver::delete_inprocessed_clause(int clause_id) {
  Clause& clause = clauses_[static_cast<std::size_t>(clause_id)];
  if (clause.deleted) return;
  if (lrup_enabled_) record_lrup_deletion(clause_id);
  if (clause.size == 2) binary_deleted_ = true;
  mark_clause_deleted(clause_id);
  ++inprocess_clause_version_;  // W22-A: a clause vanished; root_simplify must rescan
  ++dead_clause_count_;
  dead_literal_count_ += clause.size;
  --active_clause_count_;
}

// Binary propagation does not look at clause descriptors, so a deleted binary
// clause must leave the watch lists before anything propagates again.
void Solver::prune_deleted_binary_watches() {
  if (!binary_deleted_) return;
  binary_deleted_ = false;
  for (WatchLists& lists : watch_lists_) {
    WatchSegment& segment = lists.binary;
    if (segment.size == 0) continue;
    BinaryImplication* const list = binary_pool_.data() + segment.begin;
    std::size_t write = 0;
    for (std::uint32_t read = 0; read < segment.size; ++read) {
      const BinaryImplication implication = list[read];
      if (!clauses_[static_cast<std::size_t>(implication.reason)].deleted)
        list[write++] = implication;
    }
    segment.size = static_cast<std::uint32_t>(write);
  }
}

void Solver::finish_inprocessing() {
  prune_deleted_binary_watches();
  live_long_learned_.erase(
      std::remove_if(live_long_learned_.begin(), live_long_learned_.end(), [&](int id) {
        const Clause& clause = clauses_[static_cast<std::size_t>(id)];
        return clause.deleted || !clause.learned || clause.size <= 2;
      }),
      live_long_learned_.end());
  maybe_garbage_collect();
}

// Adds a root unit (a clause of one literal) and propagates it.
bool Solver::learn_root_unit(int literal, ProofRef proof_ref, bool learned) {
  prune_deleted_binary_watches();  // a deleted binary clause must not propagate
  const int id = add_derived_clause({literal}, learned, 1, proof_ref);
  if (!enqueue(literal, id)) {
    if (lrup_enabled_) record_lrup_conflict(id);
    consistent_ = false;
    return false;
  }
  return propagate_root();
}

// Removes satisfied clauses and root-falsified literals. A shortened clause
// is RUP: its negation plus the reasons of the falsified literals falsify
// the original clause.
bool Solver::root_simplify() {
  ++stats_.root_simplify_calls;
  if (!propagate_root()) return false;
  // W22-A gating: skip a repeat scan when nothing it reads has changed since
  // the last completed scan. Clause adds/deletes inside inprocessing bump
  // inprocess_clause_version_; trail growth at root shows up in trail_.size()
  // (the root trail is append-only); clauses added by search between rounds
  // show up in clauses_.size() and in stats_.conflicts advancing (inprocessing
  // itself never increments the conflict counter). A completed scan already
  // removed satisfied clauses and shortened every clause falsified w.r.t.
  // this trail (the reduced clauses it appended are already reduced), so a
  // repeat scan with everything unchanged is an exact no-op.
  if (root_simplify_completed_ &&
      inprocess_clause_version_ == root_simplify_version_ &&
      trail_.size() == root_simplify_trail_size_ &&
      clauses_.size() == root_simplify_clause_count_ &&
      stats_.conflicts == root_simplify_conflicts_) {
    prune_deleted_binary_watches();
    return true;
  }
  ++stats_.root_simplify_scans;
  if (root_locked_seen_.size() < clauses_.size())
    root_locked_seen_.resize(clauses_.size(), 0);
  if (++root_locked_stamp_ == 0) {
    std::fill(root_locked_seen_.begin(), root_locked_seen_.end(), 0);
    ++root_locked_stamp_;
  }
  for (int literal : trail_) {
    const int reason = var_info_[static_cast<std::size_t>(abs_lit(literal) - 1)].reason;
    if (reason >= 0)
      root_locked_seen_[static_cast<std::size_t>(reason)] = root_locked_stamp_;
  }
  std::vector<int> reduced, falsified;
  const std::size_t count = clauses_.size();
  for (std::size_t id = 0; id < count; ++id) {
    {
      const Clause& clause = clauses_[id];
      if (clause.deleted || clause.native_reason ||
          root_locked_seen_[id] == root_locked_stamp_)
        continue;
      stats_.root_simplify_literals += clause.size;
    }
    reduced.clear();
    falsified.clear();
    bool satisfied = false;
    for (int literal : clause_span(static_cast<int>(id))) {
      const int value = fast_value(literal);
      if (value > 0) { satisfied = true; break; }
      if (value < 0) falsified.push_back(literal);
      else reduced.push_back(literal);
    }
    if (satisfied) {
      delete_inprocessed_clause(static_cast<int>(id));
      ++stats_.root_simplified_clauses;
      continue;
    }
    if (falsified.empty()) continue;
    // Complete root propagation leaves two literals; after an interrupted
    // propagation leave the clause for the next round.
    if (reduced.size() < 2) continue;
    const ProofRef ref = lrup_enabled_ ? record_lrup(reduced, falsified, lrup_refs_[id]) : 0;
    const Clause old = clauses_[id];
    const int fresh = add_derived_clause(reduced, old.learned,
        std::min<int>(old.lbd, static_cast<int>(reduced.size())), ref);
    clauses_[static_cast<std::size_t>(fresh)].used = old.used;
    delete_inprocessed_clause(static_cast<int>(id));
    ++stats_.root_simplified_clauses;
  }
  prune_deleted_binary_watches();
  root_simplify_completed_ = true;
  root_simplify_version_ = inprocess_clause_version_;
  root_simplify_trail_size_ = trail_.size();
  root_simplify_clause_count_ = clauses_.size();
  root_simplify_conflicts_ = stats_.conflicts;
  return true;
}

// Failed-literal probing. Each probe is a decision at level 1; a conflict is
// analyzed like a search conflict, which yields the unit -probe' (the first
// UIP) with an LRUP derivation.
bool Solver::probe_failed_literals(std::uint64_t budget) {
  std::vector<int> probes;
  for (int v = 0; v < variable_count_; ++v) {
    if (variable_value(v) != 0 || eliminated_[static_cast<std::size_t>(v)] ||
        variable_active_[static_cast<std::size_t>(v)] == Inactive) continue;
    for (int literal : {v + 1, -(v + 1)}) {
      // Roots of the binary implication graph: literal implies something,
      // and nothing implies it (no binary clause contains literal).
      if (!binary_list(static_cast<std::size_t>(literal_index(literal))).empty() &&
          binary_list(static_cast<std::size_t>(literal_index(-literal))).empty())
        probes.push_back(literal);
    }
  }
  if (probes.empty()) return true;
  // Continue where the previous round stopped.
  const std::size_t start = probe_cursor_ % probes.size();
  std::rotate(probes.begin(), probes.begin() + static_cast<std::ptrdiff_t>(start), probes.end());
  const std::uint64_t start_propagations = stats_.propagations;
  std::size_t done = 0;
  std::vector<int> learned;
  for (int probe : probes) {
    if (stats_.propagations - start_propagations > budget) break;
    if (interrupted_.load(std::memory_order_relaxed)) break;
    ++done;
    if (fast_value(probe) != 0) continue;
    ++stats_.probes;
    new_decision_level();
    enqueue(probe, -1);
    const int conflict = propagate();
    if (conflict == kInterrupted) { cancel_until(0); break; }
    if (conflict < 0) { cancel_until(0); continue; }
    int backtrack_level = 0, lbd = 0;
    analyze(conflict, learned, backtrack_level, lbd);
    const ProofRef ref = lrup_enabled_
        ? record_lrup(learned, clause_span(conflict), lrup_refs_[conflict], true) : 0;
    cancel_until(0);
    if (learned.size() != 1) throw std::logic_error("probing learned a non-unit clause");
    ++stats_.failed_literals;
    if (!learn_root_unit(learned[0], ref, true)) return false;
  }
  probe_cursor_ = start + done;
  return true;
}

// Vivification: assign the negations of a clause's literals one at a time
// and propagate. A falsified literal is redundant; a satisfied literal or a
// conflict ends the clause early. The shortened clause is RUP, with hints
// from the reasons on the trail. Literals are ordered by how often they
// occur among the candidates, and the candidates sorted, so consecutive
// clauses share a decision prefix and the trail is reused.
bool Solver::vivify_clauses(std::uint64_t budget, bool learned_pass) {
  std::vector<int> candidates;
  for (std::size_t id = 0; id < clauses_.size(); ++id) {
    const Clause& clause = clauses_[id];
    if (clause.deleted || clause.size < 3 || clause.vivified || clause.native_reason) continue;
    if (clause.learned != learned_pass) continue;
    // Every learned tier is a candidate (Kissat vivifies tiers 1-3); the sort
    // below and the budget cap put low glue first. A fixed glue limit of 6
    // left almost no candidates where learned glues run higher (graph
    // coloring: Kissat's dynamic tier 2 limit there is 9-13).
    candidates.push_back(static_cast<int>(id));
  }
  if (candidates.empty()) {
    // Everything was tried: start a new cycle next time.
    for (Clause& clause : clauses_)
      if (!clause.deleted && clause.learned == learned_pass) clause.vivified = false;
    return true;
  }
  if (learned_pass) {
    std::stable_sort(candidates.begin(), candidates.end(), [&](int a, int b) {
      const Clause& c = clauses_[static_cast<std::size_t>(a)];
      const Clause& d = clauses_[static_cast<std::size_t>(b)];
      if (c.lbd != d.lbd) return c.lbd < d.lbd;
      return c.size < d.size;
    });
  }
  // Rough cap: a clause costs a few propagations per literal.
  std::size_t cap = candidates.size();
  {
    std::uint64_t estimate = 0;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
      estimate += 2 * clauses_[static_cast<std::size_t>(candidates[i])].size;
      if (estimate > 4 * budget + 1000) { cap = i + 1; break; }
    }
  }
  candidates.resize(cap);

  std::vector<std::uint32_t> occurrences(static_cast<std::size_t>(variable_count_) * 2, 0);
  for (int id : candidates)
    for (int literal : clause_span(id)) ++occurrences[static_cast<std::size_t>(literal_index(literal))];
  std::vector<int> sorted_literals;
  std::vector<std::size_t> start_of;
  start_of.reserve(candidates.size() + 1);
  for (int id : candidates) {
    start_of.push_back(sorted_literals.size());
    const std::size_t begin = sorted_literals.size();
    for (int literal : clause_span(id)) sorted_literals.push_back(literal);
    std::sort(sorted_literals.begin() + static_cast<std::ptrdiff_t>(begin), sorted_literals.end(),
              [&](int a, int b) {
                const auto oa = occurrences[static_cast<std::size_t>(literal_index(a))];
                const auto ob = occurrences[static_cast<std::size_t>(literal_index(b))];
                if (oa != ob) return oa > ob;
                return a < b;
              });
  }
  start_of.push_back(sorted_literals.size());
  std::vector<std::size_t> order(candidates.size());
  for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
  std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
    return std::lexicographical_compare(
        sorted_literals.begin() + static_cast<std::ptrdiff_t>(start_of[a]),
        sorted_literals.begin() + static_cast<std::ptrdiff_t>(start_of[a + 1]),
        sorted_literals.begin() + static_cast<std::ptrdiff_t>(start_of[b]),
        sorted_literals.begin() + static_cast<std::ptrdiff_t>(start_of[b + 1]),
        [&](int x, int y) {
          const auto ox = occurrences[static_cast<std::size_t>(literal_index(x))];
          const auto oy = occurrences[static_cast<std::size_t>(literal_index(y))];
          if (ox != oy) return ox > oy;
          return x < y;
        });
  });

  const std::uint64_t start_propagations = stats_.propagations;
  std::vector<int> literals, kept;
  for (std::size_t position : order) {
    if (stats_.propagations - start_propagations > budget) break;
    if (interrupted_.load(std::memory_order_relaxed)) break;
    const int id = candidates[position];
    if (clauses_[static_cast<std::size_t>(id)].deleted) continue;
    clauses_[static_cast<std::size_t>(id)].vivified = true;
    literals.assign(sorted_literals.begin() + static_cast<std::ptrdiff_t>(start_of[position]),
                    sorted_literals.begin() + static_cast<std::ptrdiff_t>(start_of[position + 1]));
    bool root_satisfied = false;
    for (int literal : literals)
      if (fast_value(literal) > 0 && var_info_[static_cast<std::size_t>(abs_lit(literal) - 1)].level == 0)
        root_satisfied = true;
    if (root_satisfied) continue;  // root_simplify removes it next round
    ++stats_.vivify_checks;

    // Keep the decision levels a fresh run on this clause would repeat.
    int reuse = 0;
    for (int literal : literals) {
      const int value = fast_value(literal);
      if (value != 0 && var_info_[static_cast<std::size_t>(abs_lit(literal) - 1)].level <= reuse) continue;
      if (reuse < decision_level() &&
          trail_[static_cast<std::size_t>(trail_limits_[static_cast<std::size_t>(reuse)])] == -literal) {
        ++reuse;
        continue;
      }
      break;
    }
    // The reused levels came from propagation with this clause watched: if it
    // implied one of its literals there, drop back below that level so the
    // analysis never depends on the clause itself.
    for (int literal : literals) {
      const VarInfo& info = var_info_[static_cast<std::size_t>(abs_lit(literal) - 1)];
      if (fast_value(literal) > 0 && info.reason == id && info.level <= reuse)
        reuse = info.level - 1;
    }
    cancel_until(reuse);

    int conflict = -1, implied = 0;
    bool interrupted = false;
    vivify_ignore_ref_ = static_cast<std::uint32_t>(clauses_[static_cast<std::size_t>(id)].offset);
    // This loop only drives propagation (implied/conflict); kept is rebuilt
    // from the conflict analysis below, so nothing is collected here.
    for (int literal : literals) {
      const int value = fast_value(literal);
      if (value < 0) continue;  // a decision, or implied false: redundant
      if (value > 0) {
        implied = literal;
        break;
      }
      new_decision_level();
      enqueue(-literal, -1);
      conflict = propagate();
      if (conflict == kInterrupted) { interrupted = true; break; }
      if (conflict >= 0) break;
    }
    vivify_ignore_ref_ = 0xFFFFFFFFu;
    if (interrupted) break;
    // Every literal false without a conflict: the rest of the formula does not
    // imply this clause, but literals that the other decisions falsified are
    // still redundant. The clause itself is then the conflict (Kissat's
    // strengthening), and the analysis keeps the decisions it depends on.
    if (conflict < 0 && implied == 0) conflict = id;
    // Conflict analysis, as in Kissat and CaDiCaL: keep only the decisions
    // (negated clause literals) the conflict, or the implied literal's reason,
    // depends on. Every decision on the trail negates a literal of this
    // clause, so the result is a subset of it; record_lrup walks the same
    // graph, so its hints derive exactly this subset.
    const int implied_reason =
        implied != 0 ? var_info_[static_cast<std::size_t>(abs_lit(implied) - 1)].reason : -1;
    if (implied != 0 && implied_reason < 0) continue;  // a decision is never a clause literal's negation
    const int start = conflict >= 0 ? conflict : implied_reason;
    {
      kept.clear();
      if (vivify_seen_.size() < static_cast<std::size_t>(variable_count_))
        vivify_seen_.resize(static_cast<std::size_t>(variable_count_), 0);
      if (++vivify_stamp_ == 0) {
        std::fill(vivify_seen_.begin(), vivify_seen_.end(), 0);
        ++vivify_stamp_;
      }
      std::vector<int>& stack = vivify_stack_;
      stack.clear();
      if (implied != 0) {
        vivify_seen_[static_cast<std::size_t>(abs_lit(implied) - 1)] = vivify_stamp_;
        kept.push_back(implied);
      }
      for (int literal : clause_span(start)) stack.push_back(abs_lit(literal) - 1);
      while (!stack.empty()) {
        const auto variable = static_cast<std::size_t>(stack.back());
        stack.pop_back();
        if (vivify_seen_[variable] == vivify_stamp_) continue;
        vivify_seen_[variable] = vivify_stamp_;
        const VarInfo& info = var_info_[variable];
        if (info.level == 0) continue;
        if (info.reason < 0) {
          const int positive = static_cast<int>(variable) + 1;
          kept.push_back(variable_value(static_cast<int>(variable)) > 0 ? -positive : positive);
          continue;
        }
        for (int literal : clause_span(info.reason)) stack.push_back(abs_lit(literal) - 1);
      }
    }
    if (kept.empty()) continue;  // only after an incomplete root propagation
    if (kept.size() >= literals.size()) {
      // Nothing to remove. A learned clause whose literal other clauses
      // imply is redundant: drop it (Kissat's implied vivification).
      if (implied != 0 && implied_reason != id && clauses_[static_cast<std::size_t>(id)].learned) {
        cancel_until(0);
        delete_inprocessed_clause(id);
        ++stats_.vivified_clauses;
        stats_.vivified_literals += literals.size();
      }
      continue;
    }
    ProofRef ref = 0;
    if (lrup_enabled_)
      ref = record_lrup(kept, clause_span(start), lrup_refs_[static_cast<std::size_t>(start)]);
    cancel_until(0);
    const Clause old = clauses_[static_cast<std::size_t>(id)];
    ++stats_.vivified_clauses;
    stats_.vivified_literals += literals.size() - kept.size();
    if (kept.size() == 1) {
      if (!learn_root_unit(kept[0], ref, old.learned)) return false;
      delete_inprocessed_clause(id);
      continue;
    }
    const int fresh = add_derived_clause(kept, old.learned,
        std::min<int>(old.lbd, static_cast<int>(kept.size())), ref);
    clauses_[static_cast<std::size_t>(fresh)].vivified = true;
    clauses_[static_cast<std::size_t>(fresh)].used = old.used;
    delete_inprocessed_clause(id);
  }
  cancel_until(0);
  return propagate_root();
}

// P2 CSR occurrence cache (design §2.2): two-pass counting build over
// non-deleted clauses, per-literal cap = count + count/2 + 16. Pass 1's
// clause+literal visits charge slice_scan_steps; the charge is harmless in
// rounds mode (it only feeds continuous-mode slice accounting, §1.3).
void Solver::build_occ_cache() {
  const std::size_t literal_count = static_cast<std::size_t>(variable_count_) * 2;
  occ_counts_.assign(literal_count, 0);
  stats_.slice_scan_steps += clauses_.size();
  for (std::size_t id = 0; id < clauses_.size(); ++id) {
    if (clauses_[id].deleted) continue;
    for (int literal : clause_span(static_cast<int>(id))) {
      ++stats_.slice_scan_steps;
      ++occ_counts_[static_cast<std::size_t>(literal_index(literal))];
    }
  }
  occ_caps_.resize(literal_count);
  occ_offsets_.resize(literal_count);
  std::size_t total_cap = 0;
  for (std::size_t i = 0; i < literal_count; ++i) {
    const std::uint32_t cap = occ_counts_[i] + occ_counts_[i] / 2 + 16;
    occ_caps_[i] = cap;
    occ_offsets_[i] = static_cast<std::uint32_t>(total_cap);
    total_cap += cap;
  }
  occ_entries_.assign(total_cap, -1);
  std::fill(occ_counts_.begin(), occ_counts_.end(), 0);
  for (std::size_t id = 0; id < clauses_.size(); ++id) {
    if (clauses_[id].deleted) continue;
    for (int literal : clause_span(static_cast<int>(id))) {
      const auto index = static_cast<std::size_t>(literal_index(literal));
      occ_entries_[static_cast<std::size_t>(occ_offsets_[index] + occ_counts_[index]++)] =
          static_cast<int>(id);
    }
  }
  occ_cache_valid_ = true;
  occ_appended_since_build_ = 0;
}

void Solver::ensure_occ_cache() {
  const auto literal_count = static_cast<std::size_t>(variable_count_) * 2;
  if (!occ_cache_valid_ || occ_counts_.size() != literal_count ||
      occ_offsets_.size() != literal_count || occ_caps_.size() != literal_count)
    build_occ_cache();
}

// Backward subsumption with self-subsuming strengthening, smallest clauses
// first. If C subsumes D, D is deleted (a learned C that subsumes an
// irredundant D becomes irredundant). If C is D but for one complemented
// literal l, D without l is their resolvent, RUP with hints [C, D].
bool Solver::subsume_clauses(std::uint64_t budget) {
  ensure_occ_cache();
  if (subsume_locked_seen_.size() < clauses_.size())
    subsume_locked_seen_.resize(clauses_.size(), 0);
  if (++subsume_locked_stamp_ == 0) {
    std::fill(subsume_locked_seen_.begin(), subsume_locked_seen_.end(), 0);
    ++subsume_locked_stamp_;
  }
  for (int literal : trail_) {
    const int reason = var_info_[static_cast<std::size_t>(abs_lit(literal) - 1)].reason;
    if (reason >= 0)
      subsume_locked_seen_[static_cast<std::size_t>(reason)] = subsume_locked_stamp_;
  }
  const auto is_locked = [&](int id) {
    return id >= 0 && static_cast<std::size_t>(id) < subsume_locked_seen_.size() &&
           subsume_locked_seen_[static_cast<std::size_t>(id)] == subsume_locked_stamp_;
  };
  const std::size_t literal_count = static_cast<std::size_t>(variable_count_) * 2;
  std::vector<int> queue;
  for (std::size_t id = 0; id < clauses_.size(); ++id) {
    const Clause& clause = clauses_[id];
    if (clause.deleted || clause.native_reason || is_locked(static_cast<int>(id)) ||
        clause.size > kSubsumeClauseLimit)
      continue;
    queue.push_back(static_cast<int>(id));
  }
  std::stable_sort(queue.begin(), queue.end(), [&](int a, int b) {
    return clauses_[static_cast<std::size_t>(a)].size < clauses_[static_cast<std::size_t>(b)].size;
  });
  // W22-A: rotate the size-sorted queue by a persistent cursor so a tight
  // budget does not re-burn on a fruitless queue head every round (the
  // probe_cursor_ pattern). The queue is rebuilt and re-sorted each round, so
  // the cursor indexes the new sorted order -- an approximation (documented
  // in the spec). The cursor advances past this slice only if the round
  // yielded no subsumption or strengthening at all, and resets to the head
  // on any yield: measured on mrpp, unconditional rotation starts most
  // rounds past the small clauses that do the strengthening (113k -> 57k)
  // and doubles the time to solution, while zero-yield slices are exactly
  // the re-burn the cursor exists to skip.
  const std::size_t subsume_start =
      queue.empty() ? 0 : subsume_cursor_ % queue.size();
  if (subsume_start != 0)
    std::rotate(queue.begin(), queue.begin() + static_cast<std::ptrdiff_t>(subsume_start),
                queue.end());
  inprocess_mark_.resize(literal_count, 0);
  std::uint64_t steps = 0;
  std::vector<int> subsumer, strengthened;
  const std::uint64_t subsume_yield_before =
      stats_.inprocess_subsumed + stats_.strengthened_clauses;
  std::size_t subsume_processed = 0;
  for (std::size_t head = 0; head < queue.size(); ++head) {
    if (steps > budget || interrupted_.load(std::memory_order_relaxed)) break;
    subsume_processed = head + 1;
    const int c = queue[head];
    if (clauses_[static_cast<std::size_t>(c)].deleted) continue;
    subsumer.assign(clause_span(c).begin(), clause_span(c).end());
    if (subsumer.empty()) continue;  // defensive: an empty clause is never a valid subsumer
    if (++inprocess_stamp_ == 0) {
      std::fill(inprocess_mark_.begin(), inprocess_mark_.end(), 0);
      inprocess_stamp_ = 1;
    }
    for (int literal : subsumer)
      inprocess_mark_[static_cast<std::size_t>(literal_index(literal))] = inprocess_stamp_;
    // Every clause C subsumes or strengthens contains a literal of C's
    // least-occurring variable, in one of its phases.
    int pivot = subsumer[0];
    std::size_t best = std::numeric_limits<std::size_t>::max();
    // P2 heuristic change (design §2.5): pivot by raw CSR counts (superset:
    // learned/native/>100/stale-deleted included) instead of filtered
    // occurrence sizes. Any literal is a sound pivot; only the choice changes.
    for (int literal : subsumer) {
      const auto pos_index = static_cast<std::size_t>(literal_index(literal));
      const auto neg_index = static_cast<std::size_t>(literal_index(-literal));
      const std::size_t n =
          (pos_index < occ_counts_.size() ? occ_counts_[pos_index]
                                          : std::numeric_limits<std::size_t>::max()) +
          (neg_index < occ_counts_.size() ? occ_counts_[neg_index]
                                          : std::numeric_limits<std::size_t>::max());
      if (n < best) { best = n; pivot = literal; }
    }
    bool stop = false;
    for (int phase : {pivot, -pivot}) {
      // P2 visibility fix (measured, SDP rounds 2+: strengthened -68% by
      // round 3 without it): appends during the previous scan may have
      // invalidated the cache (segment overflow), after which the hook stops
      // appending and fresh strengthened clauses would stay invisible as
      // candidates for the rest of this call -- unlike the pre-P2 manual
      // appends, which were always visible. Rebuild at this phase boundary:
      // no CSR span is held here (the snapshot below is retaken), clause ids
      // are unchanged, and ensure_occ_cache() is a cheap check when valid.
      ensure_occ_cache();
      // Snapshot the count only: strengthening appends to the CSR, and the
      // appended entries must not be visited in this pass.
      const auto phase_index = static_cast<std::size_t>(literal_index(phase));
      if (phase_index >= occ_counts_.size()) continue;
      const std::size_t list_size = occ_counts_[phase_index];
      const std::uint32_t phase_offset = occ_offsets_[phase_index];
      for (std::size_t list_index = 0; list_index < list_size; ++list_index) {
        ++stats_.slice_scan_steps;  // raw CSR entry visited (design §2.5)
        const int d = occ_entries_[static_cast<std::size_t>(phase_offset + list_index)];
        if (d < 0 || d == c) continue;
        if (clauses_[static_cast<std::size_t>(c)].deleted) break;
        const Clause& other = clauses_[static_cast<std::size_t>(d)];
        // Use-time filters (design §2.3) reproduce the old build-time filter.
        if (other.deleted || other.native_reason || is_locked(d) ||
            other.size > kSubsumeClauseLimit || other.size < subsumer.size())
          continue;
        steps += other.size;
        stats_.subsume_steps += other.size;
        std::size_t same = 0, negated = 0;
        int removed = 0;
        for (int literal : clause_span(d)) {
          if (inprocess_mark_[static_cast<std::size_t>(literal_index(literal))] == inprocess_stamp_)
            ++same;
          else if (inprocess_mark_[static_cast<std::size_t>(literal_index(-literal))] ==
                   inprocess_stamp_) {
            ++negated;
            removed = literal;
          }
        }
        if (same + negated != subsumer.size() || negated > 1) continue;
        if (negated == 0) {
          Clause& keeper = clauses_[static_cast<std::size_t>(c)];
          if (keeper.learned && !clauses_[static_cast<std::size_t>(d)].learned) {
            keeper.learned = false;  // the irredundant clause it replaces
          }
          delete_inprocessed_clause(d);
          ++stats_.inprocess_subsumed;
          continue;
        }
        strengthened.clear();
        for (int literal : clause_span(d))
          if (literal != removed) strengthened.push_back(literal);
        ProofRef ref = 0;
        if (lrup_enabled_) {
          lrup_steps_.add(strengthened, std::vector<ProofRef>{
              lrup_refs_[static_cast<std::size_t>(c)], lrup_refs_[static_cast<std::size_t>(d)]});
          ref = -++lrup_additions_;
        }
        const Clause old = clauses_[static_cast<std::size_t>(d)];
        // An irredundant clause stays irredundant: its replacement follows
        // from it and C, and C (even if learned) follows from the formula.
        const bool learned = old.learned;
        ++stats_.strengthened_clauses;
        if (strengthened.empty()) {
          // Opposite unit clauses: strengthening derives the empty clause.
          // That is a refutation, not a clause to attach (it would watch
          // nothing, never be enforced, and later crash as a subsumer).
          consistent_ = false;
          return false;
        }
        if (strengthened.size() == 1) {
          if (!learn_root_unit(strengthened[0], ref, learned)) return false;
          delete_inprocessed_clause(d);
          stop = true;  // root assignments changed: occurrence lists are stale
          break;
        }
        const int fresh = add_derived_clause(strengthened, learned,
            std::min<int>(old.lbd, static_cast<int>(strengthened.size())), ref);
        delete_inprocessed_clause(d);
        // P2: the attach_clause hook appended fresh to the CSR already.
        queue.push_back(fresh);  // it may now subsume others
      }
      if (stop) break;
    }
    if (stop) break;
  }
  // W22-A cursor: advance past a fruitless slice, return to the head after a
  // productive one (see the rotation comment above).
  if (stats_.inprocess_subsumed + stats_.strengthened_clauses == subsume_yield_before)
    subsume_cursor_ = subsume_start + subsume_processed;
  else
    subsume_cursor_ = 0;
  prune_deleted_binary_watches();
  return true;
}

// Bounded variable elimination (SatELite / CaDiCaL / Kissat) on irredundant
// clauses. A variable is replaced by its non-tautological resolvents when
// they are not more numerous than its clauses (plus bound). If it is defined
// by a gate (equivalence/AND, ITE, XOR) among its clauses, only resolvents
// between gate and non-gate clauses are needed. Each resolvent is RUP with
// hints [C, D]. The removed clauses go to the reconstruction stack.
bool Solver::eliminate_variables(std::uint64_t budget, int bound) {
  if (!native_at_most_one_constraints_.empty()) return true;
  // Root reasons need no protection here: all their variables are assigned,
  // and only unassigned variables are eliminated.
  // P4 (DESIGN §2.6): occurrence lists come from the CSR cache (a superset of
  // all non-deleted clauses), filtered at use to the old irredundant-only set
  // (!deleted && !learned && !native_reason). ensure_occ_cache() builds only
  // here, at technique entry; a mid-call invalidation is repaired at
  // candidate boundaries (below), where no CSR span is held.
  ensure_occ_cache();
  const std::size_t literal_count = static_cast<std::size_t>(variable_count_) * 2;
  // Filtered occurrence count over one CSR span (snapshot length; the
  // entries vector never moves during appends). Saturates past the
  // occurrence limit: an over-limit variable is excluded either way, and
  // counts at or below the limit stay exact for the cost product.
  const auto filtered_count = [&](std::size_t span_index) {
    std::size_t count = 0;
    if (span_index >= occ_counts_.size()) return count;
    const std::size_t len = occ_counts_[span_index];
    const std::uint32_t offset = occ_offsets_[span_index];
    for (std::size_t i = 0; i < len; ++i) {
      ++stats_.slice_scan_steps;  // raw CSR entry visited (cf. subsume, §2.5)
      const int id = occ_entries_[static_cast<std::size_t>(offset + i)];
      if (id < 0) continue;
      const Clause& clause = clauses_[static_cast<std::size_t>(id)];
      if (clause.deleted || clause.learned || clause.native_reason) continue;
      if (++count > kElimOccurrenceLimit) break;
    }
    return count;
  };
  std::vector<int> candidates;
  std::vector<std::uint64_t> cost(static_cast<std::size_t>(variable_count_), 0);
  for (int v = 0; v < variable_count_; ++v) {
    const auto index = static_cast<std::size_t>(v);
    if (variable_value(v) != 0 || frozen_[index] || eliminated_[index] ||
        variable_active_[index] == Inactive) continue;
    const std::size_t positive = filtered_count(2 * index);
    if (positive > kElimOccurrenceLimit) continue;
    const std::size_t negative = filtered_count(2 * index + 1);
    if (negative > kElimOccurrenceLimit) continue;
    if (positive + negative == 0) continue;
    cost[index] = static_cast<std::uint64_t>(positive) * negative;
    candidates.push_back(v);
  }
  std::stable_sort(candidates.begin(), candidates.end(), [&](int a, int b) {
    return cost[static_cast<std::size_t>(a)] < cost[static_cast<std::size_t>(b)];
  });

  inprocess_mark_.resize(literal_count, 0);
  auto new_stamp = [&] {
    if (++inprocess_stamp_ == 0) {
      std::fill(inprocess_mark_.begin(), inprocess_mark_.end(), 0);
      inprocess_stamp_ = 1;
    }
  };
  auto marked = [&](int literal) {
    return inprocess_mark_[static_cast<std::size_t>(literal_index(literal))] == inprocess_stamp_;
  };
  auto mark = [&](int literal) {
    inprocess_mark_[static_cast<std::size_t>(literal_index(literal))] = inprocess_stamp_;
  };

  std::uint64_t steps = 0;
  // P4: variables eliminated by this call; the candidate loop breaks at
  // inprocess_.eliminate_per_round (0 = uncapped). The retry memo follows.
  std::size_t eliminated_this_round = 0;
  if (elim_fail_bound_.size() < static_cast<std::size_t>(variable_count_))
    elim_fail_bound_.resize(static_cast<std::size_t>(variable_count_), -1);
  if (elim_fail_occ_.size() < static_cast<std::size_t>(variable_count_))
    elim_fail_occ_.resize(static_cast<std::size_t>(variable_count_), -1);
  // Unit resolvents of the last eliminated variable. They are asserted only
  // after the learned clauses over eliminated variables are gone: propagating
  // earlier let such a clause become a root reason and then be deleted, which
  // left a reason (and LRUP hints) referring to a deleted clause.
  std::vector<std::pair<int, ProofRef>> unit_resolvents;
  std::vector<int> positive, negative, resolvent;
  std::vector<std::uint8_t> gate_positive, gate_negative;
  // Builds the resolvent of c (contains pivot) and d (contains -pivot).
  // Returns false for a tautology.
  auto resolve = [&](int c, int d, int pivot) {
    resolvent.clear();
    new_stamp();
    for (int literal : clause_span(c)) {
      if (literal == pivot) continue;
      mark(literal);
      resolvent.push_back(literal);
    }
    for (int literal : clause_span(d)) {
      if (literal == -pivot) continue;
      if (marked(-literal)) return false;
      if (marked(literal)) continue;
      resolvent.push_back(literal);
    }
    steps += resolvent.size();
    stats_.eliminate_steps += resolvent.size();
    return true;
  };
  // P4: collect the filtered (irredundant-only) occurrence ids from one CSR
  // span, snapshotting the count first. Stops past the occurrence limit: the
  // caller rejects over-limit lists wholesale, so a truncated list has the
  // same outcome as the full one.
  auto collect_filtered = [&](std::vector<int>& list, std::size_t span_index) {
    list.clear();
    if (span_index >= occ_counts_.size()) return;
    const std::size_t len = occ_counts_[span_index];
    const std::uint32_t offset = occ_offsets_[span_index];
    for (std::size_t i = 0; i < len; ++i) {
      ++stats_.slice_scan_steps;  // raw CSR entry visited
      const int id = occ_entries_[static_cast<std::size_t>(offset + i)];
      if (id < 0) continue;
      const Clause& clause = clauses_[static_cast<std::size_t>(id)];
      if (clause.deleted || clause.learned || clause.native_reason) continue;
      list.push_back(id);
      if (list.size() > kElimOccurrenceLimit) break;
    }
  };
  // P4 per-variable learned purge (DESIGN §3.3): delete every learned clause
  // over one variable by scanning its two CSR spans, charging
  // eliminate_steps by raw span length (stats visibility; the local steps
  // budget is deliberately not charged -- the old post-loop purge was free,
  // and charging here would move budget-break points mid-call). Runs at the
  // elimination moment (antecedents already deleted, eliminated_ set, unit
  // resolvents still deferred), exactly the point the old purge ran at --
  // scoped here to this variable instead of rescanning all clauses per call.
  auto purge_learned_over = [&](std::size_t index) {
    for (std::size_t span_index : {2 * index, 2 * index + 1}) {
      if (span_index >= occ_counts_.size()) continue;
      const std::size_t len = occ_counts_[span_index];
      const std::uint32_t offset = occ_offsets_[span_index];
      stats_.eliminate_steps += len;
      stats_.slice_scan_steps += len;
      for (std::size_t i = 0; i < len; ++i) {
        const int id = occ_entries_[static_cast<std::size_t>(offset + i)];
        if (id < 0) continue;
        const Clause& clause = clauses_[static_cast<std::size_t>(id)];
        if (!clause.deleted && clause.learned) delete_inprocessed_clause(id);
      }
    }
  };

  for (int v : candidates) {
    // P4 gradual cap (rounds mode): stop after eliminate_per_round
    // eliminations this call (0 = uncapped). The unit-resolvent early stop
    // below is unchanged.
    if (steps > budget || !unit_resolvents.empty() ||
        (inprocess_.eliminate_per_round != 0 &&
         eliminated_this_round >= inprocess_.eliminate_per_round) ||
        interrupted_.load(std::memory_order_relaxed)) break;
    const auto index = static_cast<std::size_t>(v);
    if (variable_value(v) != 0 || eliminated_[index]) continue;
    // P4 visibility repair (mirrors subsume's phase boundary, DESIGN §2.2):
    // resolvent appends during the previous candidate may have invalidated
    // the cache (segment overflow / >1/4 growth), after which the attach
    // hook stops appending and fresh resolvents would stay invisible for the
    // rest of this call -- unlike the pre-P4 manual occurs pushes, which
    // were always visible. Rebuild here: no CSR span is held across the
    // boundary (positive/negative are id copies; clause ids are unchanged).
    ensure_occ_cache();
    const int pivot = v + 1;
    collect_filtered(positive, 2 * index);
    collect_filtered(negative, 2 * index + 1);
    if (positive.empty() && negative.empty()) continue;
    if (positive.size() > kElimOccurrenceLimit || negative.size() > kElimOccurrenceLimit) continue;
    const std::size_t occ_total = positive.size() + negative.size();
    // W22-A retry memo: this variable already gave up at a bound at least the
    // current one (the dispatch bound grows per round: 0,1,2,4,...) and its
    // live occurrence count is unchanged, so the resolvent count that failed
    // it would fail it again. The bound value itself stamps the failure.
    if (elim_fail_bound_[index] >= 0 && elim_fail_bound_[index] >= bound &&
        elim_fail_occ_[index] == static_cast<int>(occ_total)) {
      steps += occ_total;
      stats_.eliminate_steps += occ_total;
      continue;
    }
    bool too_long = false;
    for (int id : positive)
      if (clauses_[static_cast<std::size_t>(id)].size > kElimClauseLimit) too_long = true;
    for (int id : negative)
      if (clauses_[static_cast<std::size_t>(id)].size > kElimClauseLimit) too_long = true;
    if (too_long) continue;
    steps += positive.size() + negative.size();
    stats_.eliminate_steps += positive.size() + negative.size();

    // Gate detection. W22-A: every clause literal scanned below is charged
    // to the shared steps budget (mirroring resolve()), and exhausting the
    // budget abandons this candidate entirely. Gate flags decide which
    // resolvents are skipped, so a partially detected gate must never be
    // used -- discarding the whole candidate is the only sound abandonment.
    bool gate_over_budget = false;
    auto charge_gate = [&](std::uint64_t n) {
      steps += n;
      stats_.eliminate_steps += n;
      stats_.gate_detection_steps += n;
      if (steps > budget) gate_over_budget = true;
    };
    gate_positive.assign(positive.size(), 0);
    gate_negative.assign(negative.size(), 0);
    bool gate = false;
    // AND / equivalence: output o (pivot or -pivot) with binary clauses
    // (-o | a_i) and one clause (o | -a_1 | ... | -a_k).
    for (int side = 0; side < 2 && !gate && !gate_over_budget; ++side) {
      const int output = side == 0 ? pivot : -pivot;
      std::vector<int>& binaries = side == 0 ? negative : positive;  // contain -output
      std::vector<int>& longs = side == 0 ? positive : negative;     // contain output
      std::vector<std::uint8_t>& binary_gate = side == 0 ? gate_negative : gate_positive;
      std::vector<std::uint8_t>& long_gate = side == 0 ? gate_positive : gate_negative;
      new_stamp();
      for (int id : binaries) {
        charge_gate(clauses_[static_cast<std::size_t>(id)].size == 2 ? 2 : 1);
        if (gate_over_budget) break;
        if (clauses_[static_cast<std::size_t>(id)].size != 2) continue;
        const int a = clause_literal(id, 0) == -output ? clause_literal(id, 1) : clause_literal(id, 0);
        mark(a);
      }
      for (std::size_t i = 0; i < longs.size() && !gate && !gate_over_budget; ++i) {
        bool all = true;
        for (int literal : clause_span(longs[i])) {
          charge_gate(1);
          if (gate_over_budget) { all = false; break; }
          if (literal != output && !marked(-literal)) { all = false; break; }
        }
        if (!all) continue;
        gate = true;
        long_gate[i] = 1;
        // The gate's binary clauses: one (-output | a) per input a.
        new_stamp();
        for (int literal : clause_span(longs[i])) {
          charge_gate(1);
          if (literal != output) mark(-literal);
        }
        for (std::size_t j = 0; j < binaries.size(); ++j) {
          const int id = binaries[j];
          charge_gate(clauses_[static_cast<std::size_t>(id)].size == 2 ? 2 : 1);
          if (gate_over_budget) break;
          if (clauses_[static_cast<std::size_t>(id)].size != 2) continue;
          const int a = clause_literal(id, 0) == -output ? clause_literal(id, 1) : clause_literal(id, 0);
          if (!marked(a)) continue;
          binary_gate[j] = 1;
          inprocess_mark_[static_cast<std::size_t>(literal_index(a))] = 0;  // once per input
        }
      }
    }
    // ITE: pivot = c ? t : e, with (-p|-c|t) (-p|c|e) (p|-c|-t) (p|c|-e).
    if (!gate && !gate_over_budget) {
      // W22-A prefilter: a successful ITE needs two ternary clauses on each
      // side (>= 4 ternary clauses in total), so skip the search otherwise.
      std::size_t ternary_positive = 0, ternary_negative = 0;
      for (int id : positive)
        if (clauses_[static_cast<std::size_t>(id)].size == 3) ++ternary_positive;
      for (int id : negative)
        if (clauses_[static_cast<std::size_t>(id)].size == 3) ++ternary_negative;
      charge_gate(positive.size() + negative.size());
      auto ternary_other = [&](int id, int skip, int& x, int& y) {
        if (clauses_[static_cast<std::size_t>(id)].size != 3) { charge_gate(1); return false; }
        charge_gate(3);  // the three literals scanned below
        if (gate_over_budget) return false;
        int found[2], n = 0;
        for (int literal : clause_span(id))
          if (literal != skip) { if (n == 2) return false; found[n++] = literal; }
        if (n != 2) return false;
        x = found[0]; y = found[1];
        return true;
      };
      auto find_ternary = [&](const std::vector<int>& list, int skip, int a, int b) -> int {
        for (std::size_t k = 0; k < list.size() && !gate_over_budget; ++k) {
          int x, y;
          if (!ternary_other(list[k], skip, x, y)) continue;
          if ((x == a && y == b) || (x == b && y == a)) return static_cast<int>(k);
        }
        return -1;
      };
      if (ternary_positive >= 2 && ternary_negative >= 2 && !gate_over_budget)
      for (std::size_t i = 0; i < negative.size() && !gate && !gate_over_budget; ++i) {
        int x1, y1;
        if (!ternary_other(negative[i], -pivot, x1, y1)) continue;
        for (int swap = 0; swap < 2 && !gate && !gate_over_budget; ++swap) {
          const int condition = swap ? y1 : x1;  // (-p | condition | then1)
          const int then1 = swap ? x1 : y1;
          for (std::size_t j = i + 1; j < negative.size() && !gate && !gate_over_budget; ++j) {
            int x2, y2;
            if (!ternary_other(negative[j], -pivot, x2, y2)) continue;
            int else1 = 0;
            if (x2 == -condition) else1 = y2;
            else if (y2 == -condition) else1 = x2;
            else continue;
            if (abs_lit(else1) == abs_lit(then1) || abs_lit(else1) == abs_lit(condition)) continue;
            // (p | condition | -then1) and (p | -condition | -else1)
            const int k1 = find_ternary(positive, pivot, condition, -then1);
            if (k1 < 0) continue;
            const int k2 = find_ternary(positive, pivot, -condition, -else1);
            if (k2 < 0) continue;
            gate = true;
            gate_negative[i] = gate_negative[j] = 1;
            gate_positive[static_cast<std::size_t>(k1)] = gate_positive[static_cast<std::size_t>(k2)] = 1;
          }
        }
      }
    }
    // XOR over k <= 3 other variables: all 2^k clauses of one parity.
    // W22-A prefilter: the quorum needs 4 clauses of size 3 (k = 2) or 8 of
    // size 4 (k = 3) among the two sides, so skip the O(n^2) scan otherwise.
    bool xor_possible = false;
    if (!gate && !gate_over_budget && positive.size() + negative.size() <= 64) {
      std::size_t size3_clauses = 0, size4_clauses = 0;
      for (int id : positive) {
        const std::uint32_t size = clauses_[static_cast<std::size_t>(id)].size;
        if (size == 3) ++size3_clauses;
        else if (size == 4) ++size4_clauses;
      }
      for (int id : negative) {
        const std::uint32_t size = clauses_[static_cast<std::size_t>(id)].size;
        if (size == 3) ++size3_clauses;
        else if (size == 4) ++size4_clauses;
      }
      charge_gate(positive.size() + negative.size());
      xor_possible = size3_clauses >= 4 || size4_clauses >= 8;
    }
    if (!gate && !gate_over_budget && xor_possible &&
        positive.size() + negative.size() <= 64) {
      std::vector<int> all;
      all.insert(all.end(), positive.begin(), positive.end());
      all.insert(all.end(), negative.begin(), negative.end());
      std::vector<int> vars_c, vars_d;
      for (std::size_t i = 0; i < all.size() && !gate && !gate_over_budget; ++i) {
        const std::uint32_t size = clauses_[static_cast<std::size_t>(all[i])].size;
        charge_gate(1);
        if (gate_over_budget) break;
        if (size < 3 || size > 4) continue;
        vars_c.clear();
        int parity = 0;
        for (int literal : clause_span(all[i])) {
          charge_gate(1);
          vars_c.push_back(abs_lit(literal));
          if (literal < 0) parity ^= 1;
        }
        if (gate_over_budget) break;
        std::sort(vars_c.begin(), vars_c.end());
        const std::size_t needed = std::size_t{1} << (size - 1);
        std::vector<std::uint32_t> masks;
        std::vector<std::size_t> members;
        for (std::size_t j = 0; j < all.size() && !gate_over_budget; ++j) {
          charge_gate(1);
          if (gate_over_budget) break;
          if (clauses_[static_cast<std::size_t>(all[j])].size != size) continue;
          vars_d.clear();
          int parity_d = 0;
          for (int literal : clause_span(all[j])) {
            charge_gate(1);
            vars_d.push_back(abs_lit(literal));
            if (literal < 0) parity_d ^= 1;
          }
          if (gate_over_budget) break;
          std::sort(vars_d.begin(), vars_d.end());
          if (vars_d != vars_c || parity_d != parity) continue;
          std::uint32_t m = 0;
          for (int literal : clause_span(all[j])) {
            charge_gate(1);
            const auto at = std::lower_bound(vars_c.begin(), vars_c.end(), abs_lit(literal)) - vars_c.begin();
            if (literal < 0) m |= 1U << at;
          }
          if (gate_over_budget) break;
          if (std::find(masks.begin(), masks.end(), m) != masks.end()) continue;
          masks.push_back(m);
          members.push_back(j);
        }
        if (gate_over_budget) break;
        if (masks.size() != needed) continue;
        gate = true;
        for (std::size_t j : members) {
          if (j < positive.size()) gate_positive[j] = 1;
          else gate_negative[j - positive.size()] = 1;
        }
      }
    }

    if (gate_over_budget) continue;  // W22-A: abandon candidate; partial gate discarded

    // Count resolvents against the bound.
    const std::size_t limit = positive.size() + negative.size() + static_cast<std::size_t>(std::max(bound, 0));
    std::size_t count = 0;
    bool give_up = false;
    for (std::size_t i = 0; i < positive.size() && !give_up; ++i) {
      for (std::size_t j = 0; j < negative.size(); ++j) {
        if (gate && gate_positive[i] == gate_negative[j]) continue;
        if (!resolve(positive[i], negative[j], pivot)) continue;
        if (resolvent.size() > kElimClauseLimit) { give_up = true; break; }
        bool root_assigned = false;
        for (int literal : resolvent)
          if (fast_value(literal) != 0) root_assigned = true;
        if (root_assigned) { give_up = true; break; }
        if (++count > limit) { give_up = true; break; }
      }
    }
    if (give_up) {
      // W22-A retry memo: remember the bound and occurrence count at failure.
      elim_fail_bound_[index] = bound;
      elim_fail_occ_[index] = static_cast<int>(occ_total);
      continue;
    }

    // Eliminate. Unit resolvents are asserted at the end, after the learned
    // clauses over eliminated variables are gone, so no resolvent is attached
    // with a root-assigned literal and no root reason is purged.
    if (gate) ++stats_.gates;
    for (std::size_t i = 0; i < positive.size(); ++i) {
      for (std::size_t j = 0; j < negative.size(); ++j) {
        if (gate && gate_positive[i] == gate_negative[j]) continue;
        if (!resolve(positive[i], negative[j], pivot)) continue;
        ProofRef ref = 0;
        if (lrup_enabled_) {
          lrup_steps_.add(resolvent, std::vector<ProofRef>{
              lrup_refs_[static_cast<std::size_t>(positive[i])],
              lrup_refs_[static_cast<std::size_t>(negative[j])]});
          ref = -++lrup_additions_;
        }
        ++stats_.resolvents;
        if (resolvent.empty()) {
          // Resolving opposite units derives the empty clause: a refutation.
          consistent_ = false;
          return false;
        }
        if (resolvent.size() == 1) {
          unit_resolvents.emplace_back(resolvent[0], ref);
          continue;
        }
        // P4: the CSR attach hook appended the fresh resolvent to every
        // literal span already; later candidates collect it above.
        add_derived_clause(resolvent, false, 0, ref);
      }
    }
    for (int side = 0; side < 2; ++side) {
      const std::vector<int>& list = side == 0 ? positive : negative;
      const int witness = side == 0 ? pivot : -pivot;
      for (int id : list) {
        extension_starts_.push_back(extension_.size());
        extension_.push_back(witness);
        for (int literal : clause_span(id)) extension_.push_back(literal);
        delete_inprocessed_clause(id);
      }
    }
    eliminated_[index] = 1;
    purge_learned_over(index);  // P4: learned clauses over v die with v (§3.3)
    variable_active_[index] = Inactive;
    remove_heap_entry(v);
    ++stats_.eliminated_variables;
    ++eliminated_this_round;
  }

  // P4: the post-loop full-scan learned purge is gone. Each variable's
  // learned clauses were deleted at its elimination moment
  // (purge_learned_over), so by here no learned clause over any variable
  // eliminated in this call survives into the deferred unit assertions
  // below -- the invariant the old purge established, at sum-of-span-lengths
  // cost instead of O(clauses) per call.
  prune_deleted_binary_watches();
  for (const auto& [literal, ref] : unit_resolvents) {
    if (fast_value(literal) > 0) continue;
    if (!learn_root_unit(literal, ref, false)) return false;
  }
  return true;
}

// Equivalent-literal substitution (Kissat's "substitute"). A strongly
// connected component of the binary implication graph is a class of
// equivalent literals. Each class keeps one representative r (a frozen
// variable if it has one); every other unfrozen variable x of the class, with
// x equivalent to r' (r or -r), is replaced by r' in all clauses and then
// treated like an eliminated variable: the extension stack sets it from r'.
// LRUP: (-x v r') and (x v -r') are derived first by unit propagation along a
// path of binary clauses inside the component; a rewritten clause follows
// from its original and those two binaries. A component holding a literal and
// its negation refutes the formula: the unit -l follows from the path l ->
// -l, and propagating it reaches l again.
bool Solver::substitute_equivalences() {
  if (!native_at_most_one_constraints_.empty() || variable_count_ == 0) return true;
  prune_deleted_binary_watches();
  const std::size_t nodes = 2 * static_cast<std::size_t>(variable_count_);
  const auto literal_of = [](std::size_t node) {
    const int variable = static_cast<int>(node / 2) + 1;
    return (node & 1) != 0 ? -variable : variable;
  };
  const auto usable = [&](int literal) {
    const auto v = static_cast<std::size_t>(abs_lit(literal) - 1);
    return fast_value(literal) == 0 && !eliminated_[v] && variable_active_[v] != Inactive;
  };

  // Iterative Tarjan over literals; binary_list(node) lists what a
  // true literal implies.
  std::vector<int> order(nodes, -1), low(nodes, 0), component(nodes, -1);
  std::vector<std::uint8_t> on_stack(nodes, 0);
  std::vector<std::size_t> edge(nodes, 0), stack, call;
  int counter = 0, components = 0;
  bool nontrivial = false;
  for (std::size_t root = 0; root < nodes; ++root) {
    if (order[root] >= 0 || binary_list(root).empty() || !usable(literal_of(root))) continue;
    order[root] = low[root] = counter++;
    stack.push_back(root);
    on_stack[root] = 1;
    call.push_back(root);
    while (!call.empty()) {
      const std::size_t u = call.back();
      const auto list = binary_list(u);
      if (edge[u] < list.size()) {
        const int implied = list[edge[u]++].implied;
        if (!usable(implied)) continue;
        const auto w = static_cast<std::size_t>(literal_index(implied));
        if (order[w] < 0) {
          order[w] = low[w] = counter++;
          stack.push_back(w);
          on_stack[w] = 1;
          call.push_back(w);
        } else if (on_stack[w]) {
          low[u] = std::min(low[u], order[w]);
        }
        continue;
      }
      call.pop_back();
      if (!call.empty()) low[call.back()] = std::min(low[call.back()], low[u]);
      if (low[u] != order[u]) continue;
      std::size_t w = 0, size = 0;
      do {
        w = stack.back();
        stack.pop_back();
        on_stack[w] = 0;
        component[w] = components;
        ++size;
      } while (w != u);
      if (size > 1) nontrivial = true;
      ++components;
    }
  }
  if (!nontrivial) return true;

  std::vector<std::vector<std::size_t>> members(static_cast<std::size_t>(components));
  for (std::size_t node = 0; node < nodes; ++node)
    if (component[node] >= 0) members[static_cast<std::size_t>(component[node])].push_back(node);

  // Breadth-first path inside one component; the reasons along it, in order,
  // are the LRUP hints that propagate `from` to `to`.
  std::vector<int> parent_reason(nodes, -1);
  std::vector<std::size_t> parent(nodes, 0);
  std::vector<std::uint32_t> seen_stamp(nodes, 0);
  std::uint32_t stamp = 0;
  std::vector<std::size_t> queue;
  const auto path_hints = [&](int from, int to) {
    const auto source = static_cast<std::size_t>(literal_index(from));
    const auto target = static_cast<std::size_t>(literal_index(to));
    const int scc = component[source];
    ++stamp;
    queue.assign(1, source);
    seen_stamp[source] = stamp;
    for (std::size_t head = 0; head < queue.size() && seen_stamp[target] != stamp; ++head) {
      const std::size_t u = queue[head];
      for (const BinaryImplication& implication : binary_list(u)) {
        if (!usable(implication.implied)) continue;
        const auto w = static_cast<std::size_t>(literal_index(implication.implied));
        if (component[w] != scc || seen_stamp[w] == stamp) continue;
        seen_stamp[w] = stamp;
        parent[w] = u;
        parent_reason[w] = implication.reason;
        queue.push_back(w);
      }
    }
    if (seen_stamp[target] != stamp) throw std::logic_error("equivalence path not found");
    std::vector<ProofRef> hints;
    for (std::size_t at = target; at != source; at = parent[at])
      hints.push_back(lrup_refs_[static_cast<std::size_t>(parent_reason[at])]);
    std::reverse(hints.begin(), hints.end());
    return hints;
  };
  const auto derive = [&](std::vector<int> lemma, std::vector<ProofRef> hints) -> ProofRef {
    lrup_steps_.add(lemma, std::move(hints));
    return -++lrup_additions_;
  };

  // A literal equivalent to its negation: the formula is unsatisfiable.
  for (std::size_t node = 0; node < nodes; node += 2) {
    if (component[node] < 0 || component[node] != component[node + 1]) continue;
    const int literal = literal_of(node);
    const ProofRef ref = lrup_enabled_ ? derive({-literal}, path_hints(literal, -literal)) : 0;
    return learn_root_unit(-literal, ref, false);
  }

  // Representatives: map[v] is the literal that replaces +v (0: kept).
  std::vector<int> image(static_cast<std::size_t>(variable_count_), 0);
  std::vector<std::uint8_t> handled(static_cast<std::size_t>(variable_count_), 0);
  std::vector<int> replaced;
  for (const std::vector<std::size_t>& scc : members) {
    if (scc.size() < 2) continue;
    if (handled[static_cast<std::size_t>(abs_lit(literal_of(scc[0])) - 1)]) continue;  // mirror done
    int representative = 0;
    for (std::size_t node : scc) {
      const int literal = literal_of(node);
      const auto v = static_cast<std::size_t>(abs_lit(literal) - 1);
      if (frozen_[v]) { representative = literal; break; }
      if (!representative || abs_lit(literal) < abs_lit(representative)) representative = literal;
    }
    for (std::size_t node : scc) {
      const int literal = literal_of(node);
      const auto v = static_cast<std::size_t>(abs_lit(literal) - 1);
      handled[v] = 1;
      if (literal == representative || frozen_[v]) continue;
      image[v] = literal > 0 ? representative : -representative;
      replaced.push_back(static_cast<int>(v) + 1);
    }
  }
  if (replaced.empty()) return true;

  // The equivalence binaries, for the rewriting hints.
  std::vector<ProofRef> implies_image(static_cast<std::size_t>(variable_count_), 0);   // (-x v r')
  std::vector<ProofRef> implied_by_image(static_cast<std::size_t>(variable_count_), 0);  // (x v -r')
  if (lrup_enabled_) {
    for (int x : replaced) {
      const int r = image[static_cast<std::size_t>(x - 1)];
      implies_image[static_cast<std::size_t>(x - 1)] = derive({-x, r}, path_hints(x, r));
      implied_by_image[static_cast<std::size_t>(x - 1)] = derive({x, -r}, path_hints(r, x));
    }
  }

  std::vector<int> fresh_literals;
  std::vector<ProofRef> hints;
  std::vector<std::pair<int, ProofRef>> units;
  const std::size_t count = clauses_.size();
  for (std::size_t id = 0; id < count; ++id) {
    {
      const Clause& clause = clauses_[id];
      if (clause.deleted || clause.native_reason) continue;
    }
    bool touched = false, satisfied = false;
    for (int literal : clause_span(static_cast<int>(id))) {
      if (fast_value(literal) > 0) satisfied = true;
      if (image[static_cast<std::size_t>(abs_lit(literal) - 1)] != 0) touched = true;
    }
    if (!touched || satisfied) continue;  // root-satisfied clauses never propagate
    fresh_literals.clear();
    hints.clear();
    bool tautology = false;
    for (int literal : clause_span(static_cast<int>(id))) {
      const auto v = static_cast<std::size_t>(abs_lit(literal) - 1);
      int mapped = literal;
      if (image[v] != 0) {
        mapped = literal > 0 ? image[v] : -image[v];
        if (lrup_enabled_) hints.push_back(literal > 0 ? implies_image[v] : implied_by_image[v]);
      }
      if (std::find(fresh_literals.begin(), fresh_literals.end(), -mapped) != fresh_literals.end()) {
        tautology = true;
        break;
      }
      if (std::find(fresh_literals.begin(), fresh_literals.end(), mapped) == fresh_literals.end())
        fresh_literals.push_back(mapped);
    }
    const Clause old = clauses_[id];
    if (tautology) {
      delete_inprocessed_clause(static_cast<int>(id));
      continue;
    }
    ProofRef ref = 0;
    if (lrup_enabled_) {
      hints.push_back(lrup_refs_[id]);
      ref = derive(fresh_literals, hints);
    }
    if (fresh_literals.size() == 1) {
      units.emplace_back(fresh_literals[0], ref);
    } else {
      const int fresh = add_derived_clause(fresh_literals, old.learned,
          std::min<int>(old.lbd, static_cast<int>(fresh_literals.size())), ref);
      clauses_[static_cast<std::size_t>(fresh)].used = old.used;
    }
    delete_inprocessed_clause(static_cast<int>(id));
  }

  for (int x : replaced) {
    const auto v = static_cast<std::size_t>(x - 1);
    const int r = image[v];
    // Model reconstruction: x = r'.
    extension_starts_.push_back(extension_.size());
    extension_.insert(extension_.end(), {x, x, -r});
    extension_starts_.push_back(extension_.size());
    extension_.insert(extension_.end(), {-x, -x, r});
    eliminated_[v] = 1;
    variable_active_[v] = Inactive;
    remove_heap_entry(x - 1);
    ++stats_.substituted_variables;
  }
  prune_deleted_binary_watches();
  for (const auto& [literal, ref] : units) {
    if (fast_value(literal) > 0) continue;
    if (!learn_root_unit(literal, ref, false)) return false;
  }
  return true;
}

// Reconstructs eliminated variables: walk the stack backwards and satisfy
// each clause whose literals are all false by setting its witness literal.
void Solver::extend_model() {
  auto value = [&](int literal) {
    return model_[static_cast<std::size_t>(abs_lit(literal) - 1)] == literal;
  };
  for (std::size_t k = extension_starts_.size(); k-- > 0;) {
    const std::size_t begin = extension_starts_[k];
    const std::size_t end = k + 1 < extension_starts_.size() ? extension_starts_[k + 1] : extension_.size();
    const int witness = extension_[begin];
    bool satisfied = false;
    for (std::size_t i = begin + 1; i < end && !satisfied; ++i) satisfied = value(extension_[i]);
    if (!satisfied) model_[static_cast<std::size_t>(abs_lit(witness) - 1)] = witness;
  }
}

bool Solver::inprocess(bool preprocessing) {
  if (decision_level() != 0) cancel_until(0);
  ++stats_.inprocess_rounds;
#ifdef SYNSAT_IPTRACE
  std::fprintf(stderr, "c ip round %llu conflicts %llu props %llu trail %zu clauses %d\n",
      (unsigned long long)inprocess_round_, (unsigned long long)stats_.conflicts,
      (unsigned long long)stats_.propagations, trail_.size(), active_clause_count_);
#endif
  const std::uint64_t propagations_before = stats_.propagations;
  // Probing and vivification assign variables; keep the search's phases.
  const std::vector<std::int8_t> phases = saved_phase_;
  inprocessing_active_ = true;
  // Clears the flag on destruction too, so a throw below cannot leave
  // VSIDS bumping disabled for later solves. The explicit clear at the end
  // of the round keeps finish_inprocessing() running with it already off.
  struct InprocessingGuard {
    bool& active;
    ~InprocessingGuard() { active = false; }
  } inprocessing_guard{inprocessing_active_};
  // Effort is a share of the search propagations since the last round
  // (Kissat-style). Preprocessing gets a budget proportional to formula size.
  const std::uint64_t search = stats_.propagations - search_propagations_mark_;
  const std::uint64_t size_reference = literal_arena_.size();
  const std::uint64_t reference = preprocessing ? std::max<std::uint64_t>(size_reference, 100000)
                                                : std::max<std::uint64_t>(search, 100000);
  bool ok = root_simplify();
  if (ok && inprocess_.probe) {
    const std::size_t before = trail_.size();
    ok = probe_failed_literals(reference / 20 + 10000);
    if (ok && trail_.size() != before) ok = root_simplify();
  }
  if (ok && inprocess_.substitute) {
    const std::size_t before = trail_.size();
    ok = substitute_equivalences();
    if (ok && trail_.size() != before) ok = root_simplify();
  }
  if (ok && inprocess_.subsume) {
    const std::size_t before = trail_.size();
    ok = subsume_clauses(reference / 2 + 100000);
    if (ok && trail_.size() != before) ok = root_simplify();
  }
  if (ok && inprocess_.eliminate && (preprocessing || inprocess_round_ % 2 == 1)) {
    const int bound = eliminate_round_ == 0 ? 0 : std::min(16, 1 << std::min<int>(4, static_cast<int>(eliminate_round_ - 1)));
    ++eliminate_round_;
    const std::size_t before = trail_.size();
    ok = eliminate_variables(reference + 1000000, bound);
    if (ok && trail_.size() != before) ok = root_simplify();
  }
  if (ok && inprocess_.vivify && !preprocessing) {
    ok = vivify_clauses(reference / 10 + 10000, true);
    // Irredundant clauses rarely shorten (Kissat weights them 1 against 10
    // for the learned tiers).
    if (ok) ok = vivify_clauses(reference / 50 + 2000, false);
    if (ok) ok = root_simplify();
  }
  if (decision_level() != 0) cancel_until(0);
  inprocessing_active_ = false;
  saved_phase_ = phases;
  if (ok) finish_inprocessing();
  stats_.inprocess_propagations += stats_.propagations - propagations_before;
  search_propagations_mark_ = stats_.propagations;
  ++inprocess_round_;
  // Rounds grow apart like sqrt(round) * interval conflicts.
  next_inprocess_at_ = stats_.conflicts +
      static_cast<std::uint64_t>(static_cast<double>(inprocess_interval_) * std::sqrt(static_cast<double>(inprocess_round_)));
  return ok;
}

} // namespace synsat
