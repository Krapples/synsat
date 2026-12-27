#include "synsat.hpp"
#include "synsat_internal.hpp"
#include "propagate.h"
#include "lrup_binary.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <new>
#include <sstream>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace synsat {

namespace {

// A solve timer excludes the time measured by its nested proof-record timers.
class ElapsedTimer {
public:
  explicit ElapsedTimer(std::uint64_t* total, const std::uint64_t* exclude = nullptr)
      : total_(total), exclude_(exclude), start_(total ? Clock::now() : Clock::time_point{}),
        initial_exclusion_(exclude ? *exclude : 0) {}

  ~ElapsedTimer() {
    if (!total_) return;
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
        Clock::now() - start_).count();
    const auto excluded = exclude_ ? *exclude_ - initial_exclusion_ : 0;
    const auto duration = static_cast<std::uint64_t>(elapsed);
    if (duration > excluded) *total_ += duration - excluded;
  }

private:
  using Clock = std::chrono::steady_clock;
  std::uint64_t* total_;
  const std::uint64_t* exclude_;
  Clock::time_point start_;
  std::uint64_t initial_exclusion_;
};
constexpr int kNoConflict = -1;
constexpr int kInterrupted = -2;

std::uint64_t luby_value(std::uint64_t index) {
  if (index == 0) throw std::invalid_argument("Luby sequence is one-indexed");
  while (true) {
    std::uint64_t size = 1;
    while (size <= index) {
      if (size > std::numeric_limits<std::uint64_t>::max() / 2) return 1;
      size <<= 1;
    }
    if (index == size - 1) return size >> 1;
    index = index - (size >> 1) + 1;
  }
}

// Scratch A/B toggles for dwarf minimization (Track B2; remove or promote
// to a Solver option before merging). SYNSAT_DWARF_EXACT defaults OFF
// (legacy mod-32 mask; panel A/B KILLed exact-as-default); "1"/"on"/"true"
// enables exact levels.
// SYNSAT_DWARF_CHEAP_FIRST defaults OFF (only "1"/"on"/"true" enable
// cheap-first candidate order): its isolated effect was not cleanly
// measurable at fixed conflict caps, so it stays opt-in pending a proper
// campaign. Read once per process; the values never change after that, so
// every Solver (including portfolio lanes) shares one setting.
struct DwarfToggles {
  // Panel A/B (panelAB/report.md): exact default FAILED the pre-registered
  // gate (PAR-2 966.7 vs legacy 825.3; schooltt solved only by legacy), so
  // legacy mod-32 is the default again; exact is opt-in via env below.
  bool exact_levels = false;
  bool cheap_first = false;
};

const DwarfToggles& dwarf_toggles() {
  static const DwarfToggles toggles = [] {
    const auto value_of = [](const char* name) {
      std::string value;
#ifdef _WIN32
      char* raw = nullptr;
      std::size_t size = 0;
      if (_dupenv_s(&raw, &size, name) == 0 && raw) value = raw;
      std::free(raw);
#else
      if (const char* raw = std::getenv(name)) value = raw;
#endif
      for (char& c : value)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
      return value;
    };
    const std::string exact = value_of("SYNSAT_DWARF_EXACT");
    const std::string cheap = value_of("SYNSAT_DWARF_CHEAP_FIRST");
    return DwarfToggles{exact == "1" || exact == "on" || exact == "true",
                        cheap == "1" || cheap == "on" || cheap == "true"};
  }();
  return toggles;
}

// Watch lists use signed indexes 2 * (variable - 1) + sign.
constexpr int kMaxVariable = std::numeric_limits<int>::max() / 2 + 1;
// Dense per-variable storage is on the order of 150 bytes (watch lists
// dominate), so cap the variable count far below the watch-index range: one
// huge literal must not be able to force a ~100 GB allocation attempt.
constexpr int kMaxDenseVariable = 1 << 24;

int abs_literal(int literal) { return literal < 0 ? -literal : literal; }

bool normalize_clause(std::vector<int>& literals) {
  if (std::find(literals.begin(), literals.end(), std::numeric_limits<int>::min()) != literals.end())
    throw std::invalid_argument("literal magnitude exceeds the supported integer range");
  literals.erase(std::remove(literals.begin(), literals.end(), 0), literals.end());
  std::sort(literals.begin(), literals.end(), [](int left, int right) {
    const int left_var = abs_literal(left);
    const int right_var = abs_literal(right);
    return left_var != right_var ? left_var < right_var : left < right;
  });
  // Deduplicate in place: the sort puts both phases of a variable together.
  std::size_t write = 0;
  for (std::size_t read = 0; read < literals.size(); ++read) {
    const int literal = literals[read];
    if (write != 0 && literals[write - 1] == literal) continue;
    if (write != 0 && literals[write - 1] == -literal) return false;
    literals[write++] = literal;
  }
  literals.resize(write);
  return true;
}

// Short encoding clauses usually have distinct variables and arrive almost
// sorted. Insert into the reusable buffer in variable order, coalescing
// duplicates as we go. The caller has already validated every literal.
bool normalize_input(std::span<const int> input, std::vector<int>& out) {
  if (input.size() > 8) {
    out.assign(input.begin(), input.end());
    return normalize_clause(out);
  }
  out.clear();
  for (int literal : input) {
    if (literal == 0) continue;
    const int variable = abs_literal(literal);
    if (out.empty() || abs_literal(out.back()) < variable) {
      out.push_back(literal);
      continue;
    }
    std::size_t pos = out.size();
    while (pos && abs_literal(out[pos - 1]) > variable) --pos;
    if (pos && abs_literal(out[pos - 1]) == variable) {
      if (out[pos - 1] != literal) return false;
      continue;
    }
    out.push_back(literal);
    for (std::size_t i = out.size() - 1; i > pos; --i) out[i] = out[i - 1];
    out[pos] = literal;
  }
  return true;
}
} // namespace

Solver::Solver() = default;
Solver::~Solver() {
  for (auto& lists : watch_lists_)
    if (lists.clauses.direct()) std::free(lists.clauses.data);
}

int Solver::clause_size(int clause) const {
  return static_cast<int>(clauses_[static_cast<std::size_t>(clause)].size);
}

int Solver::clause_literal(int clause, std::size_t position) const {
  const Clause& descriptor = clauses_[static_cast<std::size_t>(clause)];
  return literal_arena_[descriptor.offset + position];
}

int& Solver::clause_literal(int clause, std::size_t position) {
  const Clause& descriptor = clauses_[static_cast<std::size_t>(clause)];
  return literal_arena_[descriptor.offset + position];
}

void Solver::mark_clause_deleted(int clause_id) {
  Clause& clause = clauses_[static_cast<std::size_t>(clause_id)];
  clause.deleted = true;
  // Size 0 in the header tells propagation the watch is stale.
  literal_arena_[clause.offset - kClauseHeader + 1] = 0;
}

std::vector<int> Solver::copy_clause_literals(int clause) const {
  const Clause& descriptor = clauses_[static_cast<std::size_t>(clause)];
  const auto begin = literal_arena_.begin() + static_cast<std::ptrdiff_t>(descriptor.offset);
  return std::vector<int>(begin, begin + static_cast<std::ptrdiff_t>(descriptor.size));
}

// Valid until the arena next grows or is compacted.
std::span<const int> Solver::clause_span(int clause) const {
  const Clause& descriptor = clauses_[static_cast<std::size_t>(clause)];
  return {literal_arena_.data() + descriptor.offset, descriptor.size};
}

void Solver::reserve_inactive_variables(int last_variable) {
  if (last_variable < 0) throw std::invalid_argument("negative variable count");
  ensure_variable(last_variable, false);
}

void Solver::ensure_variable(int variable, bool active) {
  if (variable <= variable_count_) return;
  if (variable > kMaxVariable)
    throw std::invalid_argument("variable exceeds the supported watch index range");
  if (variable > kMaxDenseVariable)
    throw std::length_error("variable count exceeds the dense storage budget (cap " +
                            std::to_string(kMaxDenseVariable) + ")");
  const int old_count = variable_count_;
  // Grow every dense array before publishing the new count. If an allocation
  // throws, shrink back to the old sizes so the solver stays usable at its
  // previous variable count instead of claiming variables whose storage was
  // never allocated (later indexing would be out of bounds).
  try {
    grow_values(variable);
    var_info_.resize(static_cast<std::size_t>(variable));
    seen_.resize(static_cast<std::size_t>(variable), 0);
    minimize_membership_.resize(static_cast<std::size_t>(variable), 0);
    // Marks are all zero between uses, so keeping the prefix is equivalent to
    // refilling; resize also keeps repeated growth amortized-linear instead of
    // quadratic in the variable count.
    literal_marks_.resize(static_cast<std::size_t>(variable) * 2 + 1, 0);
    shrink_mark_.resize(static_cast<std::size_t>(variable), 0);
    minimize_visit_.resize(static_cast<std::size_t>(variable), 0);
    level_seen_.resize(static_cast<std::size_t>(variable) + 1, 0);
    variable_activity_.resize(static_cast<std::size_t>(variable), 0.0);
    heap_position_.resize(static_cast<std::size_t>(variable), -1);
    saved_phase_.resize(static_cast<std::size_t>(variable),
                            initial_polarity_ == InitialPolarity::Positive ? 1 : -1);
    if (!initial_phases_.empty()) {
      const std::size_t end = std::min(initial_phases_.size(),
                                       static_cast<std::size_t>(variable));
      for (std::size_t i = static_cast<std::size_t>(old_count); i < end; ++i)
        if (initial_phases_[i] != 0) saved_phase_[i] = initial_phases_[i];
    }
    target_phase_.resize(static_cast<std::size_t>(variable), 0);
    best_phase_.resize(static_cast<std::size_t>(variable), 0);
    variable_scope_.resize(static_cast<std::size_t>(variable));
    branch_multiplier_.resize(static_cast<std::size_t>(variable), 1.0);
    variable_active_.resize(static_cast<std::size_t>(variable), active ? Active : Inactive);
    assumption_by_level_.resize(static_cast<std::size_t>(variable) + 1, 0);
    watch_lists_.resize(static_cast<std::size_t>(variable) * 2);
    if (!native_at_most_one_constraints_.empty())
      native_at_most_one_occurrences_.resize(static_cast<std::size_t>(variable));
    if (clause_subsumption_)
      clause_occurrences_.resize(static_cast<std::size_t>(variable) * 2);
    vmtf_prev_.resize(static_cast<std::size_t>(variable), -1);
    vmtf_next_.resize(static_cast<std::size_t>(variable), -1);
    vmtf_stamp_.resize(static_cast<std::size_t>(variable), 0);
    frozen_.resize(static_cast<std::size_t>(variable), 0);
    eliminated_.resize(static_cast<std::size_t>(variable), 0);
  } catch (...) {
    // Shrinking never allocates; restoring the old sizes cannot throw here.
    var_info_.resize(static_cast<std::size_t>(old_count));
    seen_.resize(static_cast<std::size_t>(old_count));
    minimize_membership_.resize(static_cast<std::size_t>(old_count));
    literal_marks_.resize(static_cast<std::size_t>(old_count) * 2 + 1);
    shrink_mark_.resize(static_cast<std::size_t>(old_count));
    minimize_visit_.resize(static_cast<std::size_t>(old_count));
    level_seen_.resize(static_cast<std::size_t>(old_count) + 1);
    variable_activity_.resize(static_cast<std::size_t>(old_count));
    heap_position_.resize(static_cast<std::size_t>(old_count));
    saved_phase_.resize(static_cast<std::size_t>(old_count));
    target_phase_.resize(static_cast<std::size_t>(old_count));
    best_phase_.resize(static_cast<std::size_t>(old_count));
    variable_scope_.resize(static_cast<std::size_t>(old_count));
    branch_multiplier_.resize(static_cast<std::size_t>(old_count));
    variable_active_.resize(static_cast<std::size_t>(old_count));
    assumption_by_level_.resize(static_cast<std::size_t>(old_count) + 1);
    watch_lists_.resize(static_cast<std::size_t>(old_count) * 2);
    if (!native_at_most_one_constraints_.empty())
      native_at_most_one_occurrences_.resize(static_cast<std::size_t>(old_count));
    if (clause_subsumption_)
      clause_occurrences_.resize(static_cast<std::size_t>(old_count) * 2);
    vmtf_prev_.resize(static_cast<std::size_t>(old_count));
    vmtf_next_.resize(static_cast<std::size_t>(old_count));
    vmtf_stamp_.resize(static_cast<std::size_t>(old_count));
    frozen_.resize(static_cast<std::size_t>(old_count));
    eliminated_.resize(static_cast<std::size_t>(old_count));
    throw;
  }
  variable_count_ = variable;
  for (int v = old_count; v < variable_count_; ++v) {
    if (active) add_heap_entry(v);
    vmtf_enqueue(v);
    if (active) vmtf_note_unassigned(v);
  }
}

// VMTF queue: a doubly linked list in bump order (last = most recent) with a
// strictly increasing stamp per variable. Every variable after vmtf_search_
// is assigned or inactive, so the next decision is found by walking back.
void Solver::vmtf_enqueue(int variable) {
  const auto v = static_cast<std::size_t>(variable);
  vmtf_prev_[v] = vmtf_last_;
  vmtf_next_[v] = -1;
  if (vmtf_last_ >= 0) vmtf_next_[static_cast<std::size_t>(vmtf_last_)] = variable;
  else vmtf_first_ = variable;
  vmtf_last_ = variable;
  vmtf_stamp_[v] = ++vmtf_counter_;
}

void Solver::vmtf_dequeue(int variable) {
  const auto v = static_cast<std::size_t>(variable);
  const int prev = vmtf_prev_[v], next = vmtf_next_[v];
  if (prev >= 0) vmtf_next_[static_cast<std::size_t>(prev)] = next;
  else vmtf_first_ = next;
  if (next >= 0) vmtf_prev_[static_cast<std::size_t>(next)] = prev;
  else vmtf_last_ = prev;
  if (vmtf_search_ == variable) vmtf_search_ = prev >= 0 ? prev : next;
}

void Solver::vmtf_note_unassigned(int variable) {
  if (vmtf_search_ < 0 ||
      vmtf_stamp_[static_cast<std::size_t>(variable)] >
          vmtf_stamp_[static_cast<std::size_t>(vmtf_search_)])
    vmtf_search_ = variable;
}

// Moves the variables to the end in their current stamp order, so their
// relative order is kept (CaDiCaL's bump_queue after sorting by stamp).
void Solver::vmtf_bump(std::vector<int>& variables) {
  // Stamps are unique: vmtf_enqueue assigns ++vmtf_counter_ (strictly
  // increasing), so no two queued variables share a stamp and the sorted
  // order is total -- a radix sort is bit-identical to std::sort here.
  if (variables.size() < 48) {
    std::sort(variables.begin(), variables.end(), [this](int left, int right) {
      return vmtf_stamp_[static_cast<std::size_t>(left)] <
             vmtf_stamp_[static_cast<std::size_t>(right)];
    });
  } else {
    // 8-pass LSD radix on the 64-bit stamp keys, ping-ponging into the
    // reused scratch buffer (an even pass count ends back in `variables`).
    vmtf_radix_scratch_.resize(variables.size());
    std::vector<int>* source = &variables;
    std::vector<int>* dest = &vmtf_radix_scratch_;
    for (unsigned shift = 0; shift < 64; shift += 8) {
      std::size_t counts[256] = {};
      for (int variable : *source)
        ++counts[(vmtf_stamp_[static_cast<std::size_t>(variable)] >> shift) & 0xFFU];
      std::size_t offsets[256] = {};
      std::size_t running = 0;
      for (std::size_t bucket = 0; bucket < 256; ++bucket) {
        offsets[bucket] = running;
        running += counts[bucket];
      }
      for (int variable : *source) {
        const std::size_t bucket =
            (vmtf_stamp_[static_cast<std::size_t>(variable)] >> shift) & 0xFFU;
        (*dest)[offsets[bucket]++] = variable;
      }
      std::swap(source, dest);
    }
  }
  for (int variable : variables) {
    if (variable != vmtf_last_) {
      vmtf_dequeue(variable);
      vmtf_enqueue(variable);
    }
    if (variable_value(variable) == 0) vmtf_search_ = variable;
  }
}

int Solver::vmtf_next_unassigned() {
  int variable = vmtf_search_;
  while (variable >= 0 && (variable_value(variable) != 0 ||
                           !variable_active_[static_cast<std::size_t>(variable)]))
    variable = vmtf_prev_[static_cast<std::size_t>(variable)];
  if (variable >= 0) vmtf_search_ = variable;
  return variable;
}

// Trail reuse: a restart keeps the decision levels whose decisions would be
// taken again first, i.e. those ranked above the next decision.
int Solver::reuse_trail_level(int assumption_level) {
  if (!vmtf_) {
    if (!trail_reuse_) return assumption_level;
    // VSIDS (CaDiCaL stable mode): keep every level whose decision still
    // outranks the variable the heap would pick next. Assigned variables at
    // the heap front are discarded, as pick_branch_variable would.
    while (!heap_storage_.empty()) {
      const int front = heap_storage_.front().variable;
      if (variable_value(front) == 0 &&
          variable_active_[static_cast<std::size_t>(front)]) break;
      remove_heap_entry(front);
    }
    if (heap_storage_.empty()) return assumption_level;
    const int next_variable = heap_storage_.front().variable;
    int vsids_level = assumption_level;
    while (vsids_level < decision_level()) {
      const int decision = trail_[static_cast<std::size_t>(
          trail_limits_[static_cast<std::size_t>(vsids_level)])];
      if (!heap_higher_priority(abs_literal(decision) - 1, next_variable)) break;
      ++vsids_level;
    }
    stats_.reused_levels += static_cast<std::uint64_t>(vsids_level - assumption_level);
    return vsids_level;
  }
  const int next = vmtf_next_unassigned();
  if (next < 0) return assumption_level;
  const std::uint64_t limit = vmtf_stamp_[static_cast<std::size_t>(next)];
  int level = assumption_level;
  while (level < decision_level()) {
    const int decision = trail_[static_cast<std::size_t>(trail_limits_[static_cast<std::size_t>(level)])];
    if (vmtf_stamp_[static_cast<std::size_t>(abs_literal(decision) - 1)] < limit) break;
    ++level;
  }
  stats_.reused_levels += static_cast<std::uint64_t>(level - assumption_level);
  return level;
}

// Bumps the variables analyze collected, plus with reason bumping those in
// the reasons of the learned clause's literals (excluding the asserting one),
// at most 10 per learned literal as in CaDiCaL.
void Solver::bump_analyzed(const std::vector<int>& learned_clause) {
  // Analysis is finished, so its temporary list can be extended and sorted.
  std::vector<int>& bumped = analyze_touched_;
  const std::size_t analyzed_count = bumped.size();
  if (reason_bumping_ && learned_clause.size() > 1) {
    for (int variable : bumped) seen_[static_cast<std::size_t>(variable)] = 1;
    const std::size_t limit = bumped.size() + 10 * learned_clause.size();
    for (std::size_t i = 1; i < learned_clause.size() && bumped.size() < limit; ++i) {
      const int reason = var_info_[static_cast<std::size_t>(abs_literal(learned_clause[i]) - 1)].reason;
      if (reason < 0) continue;
      const Clause& clause = clauses_[static_cast<std::size_t>(reason)];
      const int* literals = literal_arena_.data() + clause.offset;
      for (std::uint32_t k = 0; k < clause.size && bumped.size() < limit; ++k) {
        const int variable = abs_literal(literals[k]) - 1;
        if (seen_[static_cast<std::size_t>(variable)] ||
            var_info_[static_cast<std::size_t>(variable)].level == 0) continue;
        seen_[static_cast<std::size_t>(variable)] = 1;
        bumped.push_back(variable);
      }
    }
    for (int variable : bumped) seen_[static_cast<std::size_t>(variable)] = 0;
  }
  if (vmtf_) vmtf_bump(bumped);
  else if (reason_bumping_)
    for (std::size_t i = analyzed_count; i < bumped.size(); ++i) bump_variable(bumped[i]);
}

void Solver::add_heap_entry(int variable) {
  if (variable < 0 || variable >= variable_count_ || variable_value(variable) != 0) return;
  if (!variable_active_[static_cast<std::size_t>(variable)]) return;
  if (heap_position_[static_cast<std::size_t>(variable)] >= 0) return;
  heap_position_[static_cast<std::size_t>(variable)] = static_cast<int>(heap_storage_.size());
  heap_storage_.push_back({branching_score(variable), variable});
  sift_heap_up(heap_storage_.size() - 1);
}

bool Solver::heap_higher_priority(int left, int right) const {
  const double left_score = branching_score(left);
  const double right_score = branching_score(right);
  if (left_score != right_score) return left_score > right_score;
  return heap_tie_higher(left, right);
}

// The order heap_higher_priority defines, for entries with cached scores.
inline bool Solver::heap_entry_higher(const HeapEntry& left, const HeapEntry& right) const {
  if (left.score != right.score) return left.score > right.score;
  if (initial_variable_order_ == InitialVariableOrder::Creation)
    return left.variable < right.variable;
  return heap_tie_higher(left.variable, right.variable);
}

// Tie-break between equal branching scores.
bool Solver::heap_tie_higher(int left, int right) const {
  if (initial_variable_order_ == InitialVariableOrder::ReverseCreation)
    return left > right;
  if (initial_variable_order_ == InitialVariableOrder::RolePriority) {
    const auto rank = [this](int variable) {
      switch (variable_scope_[static_cast<std::size_t>(variable)].role) {
        case VarRole::GateOperation: return 0;
        case VarRole::FaninSelector: return 1;
        case VarRole::TruthValue: return 2;
        case VarRole::GateArgument: return 3;
        case VarRole::ReadOrUse: return 4;
        case VarRole::Auxiliary: return 5;
        case VarRole::Unknown: return 6;
      }
      return 6;
    };
    const int left_rank = rank(left);
    const int right_rank = rank(right);
    if (left_rank != right_rank) return left_rank < right_rank;
  }
  return left < right;
}

namespace {
double role_multiplier(VarRole role) {
  switch (role) {
    case VarRole::GateOperation: return 1.10;
    case VarRole::FaninSelector: return 1.06;
    case VarRole::GateArgument: return 1.03;
    case VarRole::TruthValue: return 1.00;
    case VarRole::Unknown: return 1.00;
    case VarRole::ReadOrUse: return 0.94;
    case VarRole::Auxiliary: return 0.88;
  }
  return 1.00;
}
} // namespace

double Solver::branching_score(int variable) const {
  const double activity = variable_activity_[static_cast<std::size_t>(variable)];
  if (!synthesis_branching_) return activity;
  // Cached per variable: heap comparisons call this twice per step.
  const double multiplier = branch_multiplier_[static_cast<std::size_t>(variable)];
  // The small prior breaks the all-zero-activity tie toward structural
  // synthesis choices; the multiplicative term lets learned activity dominate.
  return activity * multiplier + 0.001 * multiplier;
}

void Solver::refresh_heap_scores() {
  for (HeapEntry& entry : heap_storage_) entry.score = branching_score(entry.variable);
}

void Solver::rebuild_heap() {
  refresh_heap_scores();
  for (std::size_t position = heap_storage_.size() / 2; position > 0; --position)
    sift_heap_down(position - 1);
}

void Solver::sift_heap_up(std::size_t position) {
  HeapEntry* const heap = heap_storage_.data();
  int* const where = heap_position_.data();
  const HeapEntry entry = heap[position];
  const std::size_t start = position;
  while (position > 0) {
    const std::size_t parent = (position - 1) / 2;
    if (!heap_entry_higher(entry, heap[parent])) break;
    heap[position] = heap[parent];
    where[heap[position].variable] = static_cast<int>(position);
    position = parent;
  }
  if (position != start) {
    heap[position] = entry;
    where[entry.variable] = static_cast<int>(position);
  }
}

void Solver::sift_heap_down(std::size_t position) {
  const std::size_t size = heap_storage_.size();
  if (position >= size / 2) return;
  HeapEntry* const heap = heap_storage_.data();
  int* const where = heap_position_.data();
  const HeapEntry entry = heap[position];
  const std::size_t start = position;
  while (position < size / 2) {
    const std::size_t left = 2 * position + 1;
    const std::size_t right = left + 1;
    std::size_t best = left;
    if (right < size && heap_entry_higher(heap[right], heap[left])) best = right;
    if (!heap_entry_higher(heap[best], entry)) break;
    heap[position] = heap[best];
    where[heap[position].variable] = static_cast<int>(position);
    position = best;
  }
  if (position != start) {
    heap[position] = entry;
    where[entry.variable] = static_cast<int>(position);
  }
}

void Solver::remove_heap_entry(int variable) {
  if (variable < 0 || static_cast<std::size_t>(variable) >= heap_position_.size()) return;
  const int stored = heap_position_[static_cast<std::size_t>(variable)];
  if (stored < 0) return;
  const std::size_t position = static_cast<std::size_t>(stored);
  const std::size_t last = heap_storage_.size() - 1;
  heap_position_[static_cast<std::size_t>(variable)] = -1;
  if (position == last) {
    heap_storage_.pop_back();
    return;
  }
  heap_storage_[position] = heap_storage_[last];
  heap_position_[static_cast<std::size_t>(heap_storage_[position].variable)] =
      static_cast<int>(position);
  heap_storage_.pop_back();
  if (position > 0 && heap_entry_higher(heap_storage_[position],
                                        heap_storage_[(position - 1) / 2])) sift_heap_up(position);
  else sift_heap_down(position);
}

int Solver::decision_level() const { return static_cast<int>(trail_limits_.size()); }

int Solver::literal_value(int literal) const {
  if (literal == 0 || literal == std::numeric_limits<int>::min()) return 0;
  if (abs_literal(literal) > variable_count_) return 0;
  return values_[literal];
}

void Solver::grow_values(int variable_count) {
  if (variable_count <= value_capacity_) return;
  // Doubling keeps repeated growth linear; kMaxVariable bounds the size.
  const int doubled = value_capacity_ > kMaxVariable / 2 ? kMaxVariable : 2 * value_capacity_;
  const int capacity = std::max(variable_count, doubled);
  std::vector<std::int8_t> storage(2 * static_cast<std::size_t>(capacity) + 1, 0);
  if (!value_storage_.empty())
    std::copy(value_storage_.begin(), value_storage_.end(),
              storage.begin() + (capacity - value_capacity_));
  value_storage_.swap(storage);
  values_ = value_storage_.data() + capacity;
  value_capacity_ = capacity;
}

std::span<const Solver::BinaryImplication> Solver::binary_list(std::size_t list_index) const {
  const WatchSegment& segment = watch_lists_[list_index].binary;
  if (segment.size == 0) return {};
  return {binary_pool_.data() + segment.begin, segment.size};
}

std::span<const Solver::Watcher> Solver::watcher_list(std::size_t list_index) const {
  const ClauseList& segment = watch_lists_[list_index].clauses;
  if (segment.size == 0) return {};
  if (segment.direct()) return {segment.data, segment.size};
  return {watcher_pool_.data() + segment.begin, segment.size};
}

void Solver::append_binary_implication(std::size_t list_index, BinaryImplication implication) {
  WatchSegment& segment = watch_lists_[list_index].binary;
  // Checked uint32 segment invariant before any storage is modified
  // (mirrors cp_segment_growth in the C core).
  if (segment.size > segment.capacity ||
      static_cast<std::uint64_t>(segment.begin) + segment.capacity > binary_pool_.size())
    throw std::length_error("binary watch segment invariant violated");
  if (segment.size < segment.capacity) {
    binary_pool_[segment.begin + segment.size++] = implication;
    return;
  }
  if (segment.capacity > std::numeric_limits<std::uint32_t>::max() / 2 ||
      segment.size > std::numeric_limits<std::uint32_t>::max() - 4)
    throw std::length_error("binary watch segment growth overflows 32 bits");
  const std::uint32_t old_size = segment.size;
  std::uint32_t new_capacity = segment.capacity != 0 ? segment.capacity * 2 : 8;
  if (new_capacity < old_size + 4) new_capacity = old_size + 4;
  if (binary_pool_.size() > std::numeric_limits<std::uint32_t>::max() - new_capacity)
    throw std::length_error("binary watch pool exceeds the 32-bit segment range");
  const std::uint32_t new_begin = static_cast<std::uint32_t>(binary_pool_.size());
  binary_pool_.resize(binary_pool_.size() + new_capacity);
  for (std::uint32_t i = 0; i < old_size; ++i)
    binary_pool_[new_begin + i] = binary_pool_[segment.begin + i];
  segment.begin = new_begin;
  segment.capacity = new_capacity;
  binary_pool_[new_begin + old_size] = implication;
  segment.size = old_size + 1;
}

void Solver::append_watcher(std::size_t list_index, Watcher watcher) {
  ClauseList& segment = watch_lists_[list_index].clauses;
  const std::uint32_t cap = segment.real_capacity();
  const bool direct = segment.direct();
  if (segment.size > cap ||
      (direct ? (cap != 0 && segment.data == nullptr)
              : static_cast<std::uint64_t>(segment.begin) + cap > watcher_pool_.size()))
    throw std::length_error("watcher segment invariant violated");
  if (segment.size < cap) {
    if (direct) segment.data[segment.size++] = watcher;
    else watcher_pool_[segment.begin + segment.size++] = watcher;
    return;
  }
  if (cap > std::numeric_limits<std::uint32_t>::max() / 2 ||
      segment.size > std::numeric_limits<std::uint32_t>::max() - 4)
    throw std::length_error("watcher segment growth overflows 32 bits");
  const std::uint32_t old_size = segment.size;
  std::uint32_t new_capacity = cap != 0 ? cap * 2 : 8;
  if (new_capacity < old_size + 4) new_capacity = old_size + 4;
  if (direct || old_size >= static_cast<std::uint32_t>(CP_WATCHER_MIGRATE_T)) {
    // Direct growth or flat->direct migration at the length threshold.
    if (static_cast<std::uint64_t>(new_capacity) >
        std::numeric_limits<std::size_t>::max() / sizeof(Watcher))
      throw std::length_error("watcher list exceeds addressable memory");
    if (direct) {
      void* next = std::realloc(segment.data,
                                static_cast<std::size_t>(new_capacity) * sizeof(Watcher));
      if (next == nullptr) throw std::bad_alloc();
      segment.data = static_cast<Watcher*>(next);
    } else {
      void* fresh = std::malloc(static_cast<std::size_t>(new_capacity) * sizeof(Watcher));
      if (fresh == nullptr) throw std::bad_alloc();
      auto* fresh_watchers = static_cast<Watcher*>(fresh);
      for (std::uint32_t i = 0; i < old_size; ++i)
        fresh_watchers[i] = watcher_pool_[segment.begin + i];
      segment.data = fresh_watchers;
    }
    segment.capacity = new_capacity | ClauseList::kDirectBit;
    segment.data[old_size] = watcher;
    segment.size = old_size + 1;
    return;
  }
  if (watcher_pool_.size() > std::numeric_limits<std::uint32_t>::max() - new_capacity)
    throw std::length_error("watcher pool exceeds the 32-bit segment range");
  const std::uint32_t new_begin = static_cast<std::uint32_t>(watcher_pool_.size());
  watcher_pool_.resize(watcher_pool_.size() + new_capacity);
  for (std::uint32_t i = 0; i < old_size; ++i)
    watcher_pool_[new_begin + i] = watcher_pool_[segment.begin + i];
  segment.begin = new_begin;
  segment.capacity = new_capacity;
  watcher_pool_[new_begin + old_size] = watcher;
  segment.size = old_size + 1;
}

void Solver::ensure_amo_cache() {
  if (amo_cache_valid_ &&
      amo_cache_var_count_ == static_cast<std::size_t>(variable_count_) &&
      amo_cache_con_count_ == native_at_most_one_constraints_.size())
    return;
  amo_occ_offsets_.assign(static_cast<std::size_t>(variable_count_) + 1, 0);
  amo_occ_entries_.clear();
  for (int variable = 0; variable < variable_count_; ++variable) {
    if (static_cast<std::size_t>(variable) < native_at_most_one_occurrences_.size()) {
      const auto& occurrences = native_at_most_one_occurrences_[static_cast<std::size_t>(variable)];
      amo_occ_entries_.insert(amo_occ_entries_.end(), occurrences.begin(), occurrences.end());
    }
    if (amo_occ_entries_.size() > std::numeric_limits<std::uint32_t>::max())
      throw std::length_error("native AMO occurrence cache exceeds the 32-bit range");
    amo_occ_offsets_[static_cast<std::size_t>(variable) + 1] =
        static_cast<std::uint32_t>(amo_occ_entries_.size());
  }
  amo_con_offsets_.assign(native_at_most_one_constraints_.size() + 1, 0);
  amo_con_vars_.clear();
  for (std::size_t constraint = 0; constraint < native_at_most_one_constraints_.size();
       ++constraint) {
    const auto& variables = native_at_most_one_constraints_[constraint];
    amo_con_vars_.insert(amo_con_vars_.end(), variables.begin(), variables.end());
    if (amo_con_vars_.size() > std::numeric_limits<std::uint32_t>::max())
      throw std::length_error("native AMO constraint cache exceeds the 32-bit range");
    amo_con_offsets_[constraint + 1] = static_cast<std::uint32_t>(amo_con_vars_.size());
  }
  amo_cache_var_count_ = static_cast<std::size_t>(variable_count_);
  amo_cache_con_count_ = native_at_most_one_constraints_.size();
  amo_cache_valid_ = true;
}

int Solver::literal_index(int literal) const {
  const int variable = abs_literal(literal) - 1;
  return 2 * variable + (literal < 0 ? 1 : 0);
}

bool Solver::enqueue(int literal, int reason_clause) {
  const int value = fast_value(literal);
  if (value != 0) return value > 0;
  enqueue_unassigned(literal, reason_clause);
  return true;
}

void Solver::enqueue_unassigned(int literal, int reason_clause) {
  const int variable = abs_literal(literal) - 1;
  // The heap is lazy: assigned variables stay in it and pick_branch_variable
  // discards them. Removing here cost O(log n) per propagated literal, and the
  // phase is saved on backtrack by cancel_until.
  set_literal_true(literal);
  var_info_[variable] = {decision_level(), reason_clause};
  trail_.push_back(literal);
  if (reason_clause >= 0) ++stats_.propagations;
}

int Solver::attach_clause(const std::vector<int>& literals, bool learned, int lbd,
                          bool attach_watches, ProofRef proof_ref) {
  // Callers must handle refutations themselves (add_clause does). An empty
  // clause would be attached unwatched and never enforced.
  if (literals.empty()) throw std::logic_error("internal error: attaching an empty clause");
  Clause clause;
  const int id = static_cast<int>(clauses_.size());
  if (literals.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
      literal_arena_.size() + kClauseHeader + literals.size() >
      std::numeric_limits<std::uint32_t>::max())
    throw std::length_error("clause arena exceeds the 32-bit watch reference range");
  literal_arena_.push_back(id);
  literal_arena_.push_back(static_cast<int>(literals.size()));
  literal_arena_.push_back(2);
  literal_arena_.push_back(0);  // uses since the last flush
  clause.offset = static_cast<std::uint32_t>(literal_arena_.size());
  clause.size = static_cast<std::uint32_t>(literals.size());
  clause.learned = learned;
  clause.lbd = lbd;
  clause.tier = lbd <= 2 ? ClauseTier::Core : (lbd <= 6 ? ClauseTier::Active : ClauseTier::Disposable);

  literal_arena_.insert(literal_arena_.end(), literals.begin(), literals.end());
  clauses_.push_back(std::move(clause));
  if (lrup_enabled_) lrup_refs_.push_back(proof_ref);
  if (reduce_policy_ == ReducePolicy::Scope) structural_metadata_.emplace_back();
  if (!learned) binary_implication_simplification_pending_ = true;
  if (reduce_policy_ == ReducePolicy::Scope) compute_clause_metadata(id);
  if (clause_subsumption_)
    for (std::size_t position = 0; position < literals.size(); ++position)
      clause_occurrences_[static_cast<std::size_t>(literal_index(literals[position]))].push_back(id);
  // P2 CSR append hook (design §2.2): gated on a built cache; overflow or
  // >1/4 growth since build invalidates (never read while invalid; storage
  // untouched so in-flight spans stay valid).
  if (occ_cache_valid_) {
    for (int literal : literals) {
      const auto occ_index = static_cast<std::size_t>(literal_index(literal));
      if (occ_index >= occ_counts_.size() || occ_counts_[occ_index] >= occ_caps_[occ_index]) {
        occ_cache_valid_ = false;
        break;
      }
      occ_entries_[static_cast<std::size_t>(occ_offsets_[occ_index] + occ_counts_[occ_index]++)] = id;
      if (++occ_appended_since_build_ > occ_entries_.size() / 4) {
        occ_cache_valid_ = false;
        break;
      }
    }
  }
  ++active_clause_count_;
  if (learned) {
    ++stats_.learned;
    if (clause_size(id) > 2) live_long_learned_.push_back(id);
    ++learned_since_reduce_;
    if (proof_enabled_) {
      const ElapsedTimer timing(proof_timing_ ? &stats_.proof_record_ns : nullptr);
      proof_steps_.push_back({copy_clause_literals(id), false});
    }
  }
  if (attach_watches && clause_size(id) == 2) {
    const int first = clause_literal(id, 0);
    const int second = clause_literal(id, 1);
    append_binary_implication(static_cast<std::size_t>(literal_index(-first)), {second, id});
    append_binary_implication(static_cast<std::size_t>(literal_index(-second)), {first, id});
  } else if (attach_watches && clause_size(id) >= 3) {
    const int first = clause_literal(id, 0);
    const int second = clause_literal(id, 1);
    const std::uint32_t ref = clauses_[static_cast<std::size_t>(id)].offset;
    // Visited when the watched literal becomes false.
    append_watcher(static_cast<std::size_t>(literal_index(-first)), {ref, second});
    append_watcher(static_cast<std::size_t>(literal_index(-second)), {ref, first});
  }
  return id;
}

void Solver::compute_clause_metadata(int clause_id) {
  Clause& clause = clauses_.at(static_cast<std::size_t>(clause_id));
  if (structural_metadata_.size() < clauses_.size())
    structural_metadata_.resize(clauses_.size());
  ClauseStructuralMetadata& metadata = structural_metadata_.at(static_cast<std::size_t>(clause_id));
  // Reused scratch instead of two std::set allocations per clause.
  std::vector<int>& gates = metadata_gates_;
  std::vector<int>& rows = metadata_rows_;
  gates.clear();
  rows.clear();
  std::array<bool, 7> roles{};
  metadata.role_histogram.fill(0);
  for (std::size_t i = 0; i < clause.size; ++i) {
    const int literal = clause_literal(clause_id, i);
    const int variable = abs_literal(literal) - 1;
    if (variable < 0 || variable >= variable_count_) continue;
    const VariableScope& scope = variable_scope_[variable];
    const int role = static_cast<int>(scope.role);
    if (role >= 0 && role < static_cast<int>(roles.size())) {
      roles[role] = true;
      ++metadata.role_histogram[static_cast<std::size_t>(role)];
    }
    if (scope.gate >= 0) gates.push_back(scope.gate);
    if (scope.row >= 0) rows.push_back(scope.row);
  }
  std::sort(gates.begin(), gates.end());
  std::sort(rows.begin(), rows.end());
  metadata.gate_scope = static_cast<int>(std::unique(gates.begin(), gates.end()) - gates.begin());
  metadata.row_scope = static_cast<int>(std::unique(rows.begin(), rows.end()) - rows.begin());
  metadata.role_kinds = static_cast<int>(std::count(roles.begin(), roles.end(), true));
}

void Solver::record_learned_lbd(int lbd) {
  if (restart_policy_ != RestartPolicy::DynamicLbd) return;
  if (recent_lbd_window_.empty()) recent_lbd_window_.assign(64, 0);
  if (global_lbd_samples_ == 0) global_lbd_average_ = static_cast<double>(lbd);
  else {
    // The slow average must span far more conflicts than the 64-conflict fast
    // window. With a 128-conflict average (the original constant) the two
    // tracked each other and the 1.25x trigger fired only 21-46 times in
    // 80k-210k conflicts. A cumulative mean, then a 2^14-conflict average,
    // follows Glucose's global average.
    constexpr double kSlowLbdWindow = 16384.0;
    const double alpha = static_cast<double>(global_lbd_samples_) < kSlowLbdWindow
        ? 1.0 / static_cast<double>(global_lbd_samples_ + 1)
        : 1.0 / kSlowLbdWindow;
    global_lbd_average_ += alpha * (static_cast<double>(lbd) - global_lbd_average_);
  }
  ++global_lbd_samples_;
  if (recent_lbd_count_ == recent_lbd_window_.size())
    recent_lbd_sum_ -= static_cast<std::uint64_t>(recent_lbd_window_[recent_lbd_next_]);
  else
    ++recent_lbd_count_;
  recent_lbd_window_[recent_lbd_next_] = lbd;
  recent_lbd_sum_ += static_cast<std::uint64_t>(lbd);
  recent_lbd_next_ = (recent_lbd_next_ + 1) % recent_lbd_window_.size();
}

namespace {
// The arena header's use count, as unsigned so it wraps instead of
// overflowing. Only learned clauses are ever flushed, and those are flushed at
// every reduce, long before 2^32 uses.
inline void count_header_use(int& slot) {
  slot = static_cast<int>(static_cast<std::uint32_t>(slot) + 1U);
}

// The result of `count` successive `value += 1.0` steps, for value >= 0. When
// the one-step sum is exact and at most 2^53, every partial sum on the way was
// exact too, so it is the same double; otherwise repeat the steps.
double add_ones(double value, std::uint32_t count) {
  const double addend = static_cast<double>(count);
  const double sum = value + addend;
  const double addend_part = sum - value;
  const double error = (value - (sum - addend_part)) + (addend - addend_part);  // TwoSum
  if (error == 0.0 && sum <= 9007199254740992.0) return sum;
  for (std::uint32_t i = 0; i < count; ++i) value += 1.0;
  return value;
}
} // namespace

// Called once per propagation and per conflict. The descriptor fields this
// feeds (recent_activity, reason_uses) are read only by reduce, so the count
// goes into the arena header, which propagation has just loaded, and is
// folded in at the next reduce with the same arithmetic. Tiered reduction
// keeps refreshing the learned clause's LBD and tier at every use (the
// original rule, kept so search behavior is unchanged). Moving the refresh to
// conflict analysis (Glucose) was measured: cheaper per conflict but it moved
// more clauses into the Core tier and gave mixed conflict counts.
void Solver::note_clause_use(int clause_id) {
  if (clause_id < 0 || static_cast<std::size_t>(clause_id) >= clauses_.size()) return;
  ++stats_.reason_uses;
  if (reduce_policy_ == ReducePolicy::TieredLbd) {
    refresh_used_clause(clause_id);
    return;
  }
  count_header_use(literal_arena_[clauses_[static_cast<std::size_t>(clause_id)].offset -
                                  kClauseHeader + kHeaderUses]);
}

void Solver::refresh_used_clause(int clause_id) {
  Clause& clause = clauses_[static_cast<std::size_t>(clause_id)];
  if (clause.reason_uses != std::numeric_limits<std::uint32_t>::max()) ++clause.reason_uses;
  clause.recent_activity += 1.0;
  update_learned_lbd(clause_id);
}

// Folds the header's use count into the descriptor exactly as per-use updates
// would have: reason_uses saturates and recent_activity gains 1.0 per use.
void Solver::flush_clause_uses(int clause_id) {
  Clause& clause = clauses_[static_cast<std::size_t>(clause_id)];
  int& slot = literal_arena_[clause.offset - kClauseHeader + kHeaderUses];
  const auto uses = static_cast<std::uint32_t>(slot);
  if (uses == 0) return;
  slot = 0;
  constexpr std::uint32_t kMaxUses = std::numeric_limits<std::uint32_t>::max();
  clause.reason_uses = uses > kMaxUses - clause.reason_uses ? kMaxUses : clause.reason_uses + uses;
  clause.recent_activity = add_ones(clause.recent_activity, uses);
}

void Solver::flush_all_clause_uses() {
  for (std::size_t id = 0; id < clauses_.size(); ++id)
    if (!clauses_[id].deleted) flush_clause_uses(static_cast<int>(id));
}

void Solver::update_learned_lbd(int clause_id) {
  Clause& clause = clauses_[static_cast<std::size_t>(clause_id)];
  // Only the tiered reduction uses refreshed LBDs. Dynamic-LBD restarts read
  // the LBD of each newly learned clause, so they need no per-propagation
  // refresh (which cost about 20% per conflict).
  if (!clause.learned || reduce_policy_ != ReducePolicy::TieredLbd) return;
  if (++level_stamp_ == 0) {
    std::fill(level_seen_.begin(), level_seen_.end(), 0);
    level_stamp_ = 1;
  }
  int current_lbd = 0;
  const int* literals = literal_arena_.data() + clause.offset;
  for (std::uint32_t i = 0; i < clause.size; ++i) {
    const int variable = abs_literal(literals[i]) - 1;
    const int level = var_info_[static_cast<std::size_t>(variable)].level;
    if (level <= 0) continue;
    if (static_cast<std::size_t>(level) >= level_seen_.size())
      level_seen_.resize(static_cast<std::size_t>(level) + 1, 0);
    if (level_seen_[static_cast<std::size_t>(level)] != level_stamp_) {
      level_seen_[static_cast<std::size_t>(level)] = level_stamp_;
      ++current_lbd;
    }
  }
  if (current_lbd == 0) current_lbd = 1;
  if (current_lbd < clause.lbd) {
    clause.lbd = current_lbd;
    ++stats_.learned_lbd_updates;
  }
  clause.tier = clause.lbd <= 2 ? ClauseTier::Core
                                : (clause.lbd <= 6 || clause.reason_uses >= 4
                                      ? ClauseTier::Active : ClauseTier::Disposable);
}

bool Solver::add_clause(const std::vector<int>& input) {
  return add_clause(std::span<const int>(input));
}

bool Solver::add_clause(std::span<const int> input) {
  int largest_variable = 0;
  for (int literal : input) {
    if (literal < -kMaxVariable || literal > kMaxVariable)
      throw std::invalid_argument("literal exceeds the supported watch index range");
    largest_variable = std::max(largest_variable, abs_literal(literal));
  }
  if (!extension_starts_.empty())
    for (int literal : input) check_not_eliminated(literal);
  if (consistent_) ensure_variable(largest_variable);
  ++input_clause_count_;
  if (!consistent_) return false;
  // Reused buffer: encoders add millions of short clauses, and a fresh copy
  // plus normalized and root-reduced vectors cost three allocations each.
  std::vector<int>& literals = add_clause_scratch_;
  if (!normalize_input(input, literals)) return true; // tautology; keep variables in the model
  ProofRef proof_ref = input_clause_count_;
  auto& root_false = root_false_scratch_;
  root_false.clear();

  // Calls after a solve occur at decision level zero. Simplifying against
  // permanent root assignments makes a newly added clause immediately
  // visible to watched propagation.
  if (!trail_.empty() && decision_level() == 0) {
    std::size_t write = 0;
    for (std::size_t read = 0; read < literals.size(); ++read) {
      const int literal = literals[read];
      const int value = fast_value(literal);
      if (value > 0) return true;
      if (value == 0) literals[write++] = literal;
      else if (lrup_enabled_) root_false.push_back(literal);
    }
    literals.resize(write);
  }

  if (literals.empty()) {
    if (lrup_enabled_) record_lrup(literals, root_false, proof_ref);
    consistent_ = false;
    return false;
  }
  if (clause_subsumption_ && subsumed_by_existing(literals)) {
    ++stats_.subsumed_clauses;
    return true;
  }
  if (!root_false.empty()) proof_ref = record_lrup(literals, root_false, proof_ref);
  for (int literal : literals) mark_variable_referenced(abs_literal(literal));
  const int id = attach_clause(literals, false, 0, true, proof_ref);
  if (clause_size(id) == 1 && !enqueue(clause_literal(id, 0), id)) {
    if (lrup_enabled_) record_lrup_conflict(id);
    consistent_ = false;
    return false;
  }
  return true;
}

void Solver::add_native_at_most_one(const std::vector<int>& input_variables) {
  if (proof_enabled_ || lrup_enabled_)
    throw std::logic_error("native cardinality requires explicit CNF clauses in proof mode");
  int largest_variable = 0;
  for (int variable : input_variables) {
    if (variable <= 0 || variable > kMaxVariable)
      throw std::invalid_argument("cardinality variable outside the supported range");
    check_not_eliminated(variable);
    largest_variable = std::max(largest_variable, variable);
  }
  // Validate the entire constraint before growing the model or reactivating
  // variables. Model reconstruction can overwrite an eliminated variable.
  ensure_variable(largest_variable);
  std::vector<int> variables = input_variables;
  std::sort(variables.begin(), variables.end());
  variables.erase(std::unique(variables.begin(), variables.end()), variables.end());
  if (variables.size() <= 1) return;
  if (native_at_most_one_constraints_.empty())
    native_at_most_one_occurrences_.resize(static_cast<std::size_t>(variable_count_));
  const int constraint = static_cast<int>(native_at_most_one_constraints_.size());
  native_at_most_one_constraints_.push_back(std::move(variables));
  for (int variable : native_at_most_one_constraints_.back()) {
    mark_variable_referenced(variable);
    native_at_most_one_occurrences_[static_cast<std::size_t>(variable - 1)].push_back(constraint);
  }
  // A constraint can be registered after root unit clauses. Replay the trail
  // once so their assignments also reach the native propagator.
  queue_head_ = 0;
}

int Solver::native_at_most_one_reason(int first_variable, int second_variable) {
  if (first_variable > second_variable) std::swap(first_variable, second_variable);
  const std::uint64_t key = (std::uint64_t(static_cast<std::uint32_t>(first_variable)) << 32) |
                            static_cast<std::uint32_t>(second_variable);
  const auto found = native_reason_clauses_.find(key);
  if (found != native_reason_clauses_.end()) return found->second;
  // A native reason restates an implication the propagator already enforces,
  // so it must not schedule another binary-implication simplification pass.
  const bool simplification_pending = binary_implication_simplification_pending_;
  const int reason = attach_clause({-first_variable, -second_variable}, false, 0, false);
  binary_implication_simplification_pending_ = simplification_pending;
  clauses_[static_cast<std::size_t>(reason)].native_reason = true;
  native_reason_clauses_.emplace(key, reason);
  return reason;
}

void Solver::set_variable_scope(int variable, VariableScope scope) {
  if (variable <= 0) return;
  ensure_variable(variable);
  const std::size_t index = static_cast<std::size_t>(variable - 1);
  variable_scope_[index] = scope;
  branch_multiplier_[index] = role_multiplier(scope.role);
  const int position = heap_position_[index];
  if (position >= 0)
    heap_storage_[static_cast<std::size_t>(position)].score = branching_score(variable - 1);
  if (position >= 0 && (synthesis_branching_ ||
                        initial_variable_order_ == InitialVariableOrder::RolePriority)) {
    sift_heap_up(static_cast<std::size_t>(position));
    sift_heap_down(static_cast<std::size_t>(heap_position_[index]));
  }
  // Recomputing every clause here made annotating V variables O(V * |F|);
  // solve() refreshes the metadata once instead.
  if (reduce_policy_ == ReducePolicy::Scope && !clauses_.empty()) scope_metadata_dirty_ = true;
}

void Solver::set_reduce_policy(ReducePolicy policy) {
  // Tiered reduction reads the counts at every use; the others at reduce.
  flush_all_clause_uses();
  reduce_policy_ = policy;
  // Both branches below discard or refresh all cached scope information.
  scope_metadata_dirty_ = false;
  if (policy == ReducePolicy::Cadical) next_reduce_at_ = 300;  // reduceinit
  if (policy == ReducePolicy::Kissat) next_reduce_at_ = 1000;
  if (policy == ReducePolicy::Scope) {
    structural_metadata_.resize(clauses_.size());
    for (std::size_t id = 0; id < clauses_.size(); ++id)
      compute_clause_metadata(static_cast<int>(id));
  } else {
    structural_metadata_.clear();
  }
}
void Solver::set_arena_watch_order(bool enabled) { arena_watch_order_ = enabled; }
void Solver::set_trail_reuse(bool enabled) { trail_reuse_ = enabled; }
void Solver::set_reduce_interval(std::uint64_t learned_clause_interval) {
  if (reduce_policy_ == ReducePolicy::Cadical || reduce_policy_ == ReducePolicy::Kissat) return;
  next_reduce_at_ = std::max<std::uint64_t>(1, learned_clause_interval);
}
void Solver::set_reduce_increment(std::uint64_t learned_clause_increment) {
  reduce_increment_ = learned_clause_increment;
}
void Solver::set_restart_policy(RestartPolicy policy) {
  restart_policy_ = policy;
  restart_index_ = 1;
  restart_interval_ = 100;
  recent_lbd_window_.clear();
  recent_lbd_next_ = recent_lbd_count_ = recent_lbd_sum_ = 0;
  global_lbd_average_ = 0.0;
  global_lbd_samples_ = 0;
}
void Solver::set_decision_heuristic(DecisionHeuristic heuristic) {
  vmtf_ = heuristic == DecisionHeuristic::Vmtf;
  vmtf_search_ = vmtf_last_;  // not maintained under VSIDS
}
void Solver::set_seed(std::uint64_t seed) {
  seed_ = seed;
  rng_.seed(seed);
  // Re-arm going forward from the current conflict count. Seeding back to 0
  // disables the seeded paths (legacy search draws no RNG at all).
  if (seed != 0 && cold_restart_interval_ > 0) {
    const std::uint64_t limit = std::numeric_limits<std::uint64_t>::max();
    next_cold_restart_at_ = stats_.conflicts > limit - cold_restart_interval_
                                 ? limit
                                 : stats_.conflicts + cold_restart_interval_;
  } else if (seed == 0) {
    next_cold_restart_at_ = 0;
  }
}
void Solver::set_cold_restart_interval(std::uint64_t conflicts) {
  cold_restart_interval_ = conflicts;
  if (conflicts > 0 && seed_ != 0) {
    const std::uint64_t limit = std::numeric_limits<std::uint64_t>::max();
    next_cold_restart_at_ = stats_.conflicts > limit - conflicts
                                 ? limit
                                 : stats_.conflicts + conflicts;
  } else if (conflicts == 0) {
    next_cold_restart_at_ = 0;
  }
}
void Solver::set_stall_inprocess(bool enabled) { stall_inprocess_ = enabled; }
void Solver::cold_restart_forget_order() {
  // FO partial cold restart: forget branching ORDER only. Activities decay
  // halfway toward their mean, then each is jittered by a seeded
  // multiplicative U(0.5, 1.5). Saved phases, learnt clauses and the trail
  // are untouched. No allocation happens here (the RNG step and the heap
  // rebuild are plain arithmetic), so this cannot throw out of solve().
  if (seed_ == 0 || cold_restart_interval_ == 0 || variable_activity_.empty())
    return;
  double sum = 0.0;
  for (const double activity : variable_activity_) sum += activity;
  const double mean = sum / static_cast<double>(variable_activity_.size());
  for (double& activity : variable_activity_) {
    const double decayed = 0.5 * activity + 0.5 * mean;
    // Top 53 bits to [0, 1): portable across standard libraries, unlike
    // uniform_real_distribution, whose mapping is implementation-defined.
    const double unit =
        static_cast<double>(rng_() >> 11) * (1.0 / 9007199254740992.0);
    activity = decayed * (0.5 + unit);
  }
  // VMTF: conservative skip. The move-to-front queue (order and stamps) is
  // left exactly as it is, so focused VMTF decisions are unperturbed; the
  // jittered activities above still govern every VSIDS phase, and the heap
  // is rebuilt so its score invariant (synsat.hpp) holds on switch-back.
  // Rebuilding the queue would need a fresh ordering pass over all variables
  // for no benefit while VMTF owns the decisions.
  rebuild_heap();  // refresh_heap_scores + heapify: restores the invariant
  ++stats_.cold_restarts;
}
void Solver::sample_stall_inprocess_rate() {
  // Runs on the solve thread every 256 conflicts at the clause-exchange poll
  // point, so the only clock read is at that cadence and no counter is ever
  // read cross-thread. It only ever moves next_inprocess_at_ earlier; the
  // existing dispatch (restart point, assumption_level == 0, and gated by
  // inprocessing_enabled(), which is false under DRUP) decides whether and
  // where the round actually runs, so proof paths are unaffected.
  if (!stall_inprocess_) return;
  const auto now = std::chrono::steady_clock::now();
  const std::uint64_t conflicts = stats_.conflicts;
  if (inprocess_round_ != stall_seen_inprocess_round_) {
    stall_seen_inprocess_round_ = inprocess_round_;
    stall_last_inprocess_conflicts_ = conflicts;
  }
  const double elapsed =
      std::chrono::duration<double>(now - stall_sample_time_).count();
  const std::uint64_t window_conflicts =
      conflicts >= stall_sample_conflicts_ ? conflicts - stall_sample_conflicts_ : 0;
  if (window_conflicts > 0 && elapsed > 0.0) {
    const double window_rate = static_cast<double>(window_conflicts) / elapsed;
    bool triggered = false;
    if (stall_ema_valid_ && window_rate < 0.3 * stall_ema_rate_ &&
        inprocessing_enabled() &&
        conflicts >= stall_last_inprocess_conflicts_ &&
        conflicts - stall_last_inprocess_conflicts_ >= inprocess_interval_ &&
        conflicts < next_inprocess_at_) {
      // Bring the next round forward; the checks above (a round not already
      // due, enough conflicts since the last one) keep this to one trigger
      // per round even if the stall outlasts the wait for a restart.
      next_inprocess_at_ = conflicts;
      ++stats_.stall_triggers;
      triggered = true;
    }
    if (triggered || !stall_ema_valid_) {
      // Reset the EMA baseline to this window (after a trigger, so the same
      // stall cannot retrigger until the EMA rebuilds above it again).
      stall_ema_rate_ = window_rate;
      stall_ema_valid_ = true;
    } else {
      stall_ema_rate_ += 0.2 * (window_rate - stall_ema_rate_);
    }
  }
  stall_sample_conflicts_ = conflicts;
  stall_sample_time_ = now;
  const std::uint64_t limit = std::numeric_limits<std::uint64_t>::max();
  next_stall_sample_at_ =
      conflicts > limit - 256 ? limit : conflicts + 256;
}
void Solver::set_variable_reorder(VariableReorder mode) {
  variable_reorder_ = mode;
  next_reorder_at_ = stats_.conflicts + 1024;
  reordered_root_units_ = 0;
}
void Solver::set_reason_bumping(bool enabled) { reason_bumping_ = enabled; }
void Solver::set_synthesis_branching(bool enabled) {
  if (synthesis_branching_ == enabled) return;
  synthesis_branching_ = enabled;
  rebuild_heap();
}

void Solver::set_decision_census(bool enabled, std::uint64_t eval_limit,
                                 std::uint64_t eval_stride) {
  census_enabled_ = enabled;
  census_eval_limit_ = eval_limit;
  census_eval_stride_ = eval_stride >= 1 ? eval_stride : 1;
  if (enabled) stats_.sd0_census_enabled = 1;
}

// SD0 role class (construct3 round2-04 s2): 0=struct (GateOperation /
// FaninSelector, the census structural list), 1=sim (TruthValue, or
// GateArgument with row >= 0), 2=other (everything else, incl. unscoped).
int sd0_role_class(const std::vector<VariableScope>& scopes, int variable) {
  if (variable < 0 || static_cast<std::size_t>(variable) >= scopes.size()) return 2;
  const VariableScope& scope = scopes[static_cast<std::size_t>(variable)];
  if (scope.role == VarRole::GateOperation || scope.role == VarRole::FaninSelector) return 0;
  if (scope.role == VarRole::TruthValue || (scope.role == VarRole::GateArgument && scope.row >= 0)) return 1;
  return 2;
}

// SOB scratch A/B: see synsat.hpp. Arm 0 never touches the tier lists.
void Solver::set_sob_arm(int arm) {
  if (arm < 0 || arm > 3) throw std::invalid_argument("SOB arm must be in [0,3]");
  sob_arm_ = arm;
  sob_built_ = false;
}

void Solver::mark_sob_extra_structural(int variable) {
  if (variable <= 0) return;
  const int index = variable - 1;
  if (static_cast<std::size_t>(index) >= sob_extra_flag_.size())
    sob_extra_flag_.resize(static_cast<std::size_t>(index) + 1, 0);
  sob_extra_flag_[static_cast<std::size_t>(index)] = 1;
  sob_built_ = false;
}

void Solver::sob_build() {
  sob_structural_all_.clear();
  sob_sim_vars_.clear();
  sob_other_vars_.clear();
  sob_struct_by_gate_.clear();
  sob_extra_list_.clear();
  for (int v = 0; v < variable_count_; ++v) {
    VariableScope scope;
    if (static_cast<std::size_t>(v) < variable_scope_.size())
      scope = variable_scope_[static_cast<std::size_t>(v)];
    const bool extra = static_cast<std::size_t>(v) < sob_extra_flag_.size() &&
                       sob_extra_flag_[static_cast<std::size_t>(v)] != 0;
    const bool is_structural = extra || scope.role == VarRole::FaninSelector ||
                               scope.role == VarRole::GateOperation;
    const bool is_sim = !is_structural &&
                        (scope.role == VarRole::TruthValue ||
                         (scope.role == VarRole::GateArgument && scope.row >= 0));
    if (is_structural) {
      sob_structural_all_.push_back(v);
      if (extra) sob_extra_list_.push_back(v);
      if (scope.gate >= 0) {
        const std::size_t gate = static_cast<std::size_t>(scope.gate);
        if (gate >= sob_struct_by_gate_.size()) sob_struct_by_gate_.resize(gate + 1);
        sob_struct_by_gate_[gate].push_back(v);
      }
    } else if (is_sim) {
      sob_sim_vars_.push_back(v);
    } else {
      sob_other_vars_.push_back(v);
    }
  }
  sob_polarity_override_.assign(static_cast<std::size_t>(std::max(0, variable_count_)), 0);
  sob_built_ = true;
}

bool Solver::sob_better(int left, int right) const {
  if (left < 0) return false;
  if (right < 0) return true;
  const double left_score = branching_score(left);
  const double right_score = branching_score(right);
  if (left_score != right_score) return left_score > right_score;
  return heap_tie_higher(left, right);
}

int Solver::sob_best_in(const std::vector<int>& candidates) const {
  int best = -1;
  for (int v : candidates) {
    if (v < 0 || static_cast<std::size_t>(v) >= variable_active_.size()) continue;
    if (variable_value(v) != 0 || !variable_active_[static_cast<std::size_t>(v)]) continue;
    if (sob_better(v, best)) best = v;
  }
  return best;
}

int Solver::sob_best_sim_before(int gate) const {
  int best = -1;
  for (int v : sob_sim_vars_) {
    if (v < 0 || static_cast<std::size_t>(v) >= variable_active_.size() ||
        static_cast<std::size_t>(v) >= variable_scope_.size())
      continue;
    const VariableScope& scope = variable_scope_[static_cast<std::size_t>(v)];
    if (scope.gate < 0 || scope.gate >= gate) continue;
    if (variable_value(v) != 0 || !variable_active_[static_cast<std::size_t>(v)]) continue;
    if (sob_better(v, best)) best = v;
  }
  return best;
}

// In-solver failed-literal probe (pattern as in select_split_variable):
// assume one polarity at a fresh decision level, propagate, restore.
bool Solver::sob_probe_conflicts(int variable, bool positive, bool& interrupted) {
  interrupted = false;
  const int base = decision_level();
  new_decision_level();
  enqueue_unassigned(positive ? variable + 1 : -(variable + 1), -1);
  const int outcome = propagate();
  cancel_until(base);
  if (outcome == kInterrupted) {
    interrupted = true;
    return false;
  }
  return outcome != kNoConflict;
}

int Solver::sob_pick_branch_variable() {
  if (!sob_built_ ||
      sob_polarity_override_.size() != static_cast<std::size_t>(std::max(0, variable_count_)))
    sob_build();
  if (sob_arm_ == 1) {  // sim-last: structural, then other, then sim
    int best = sob_best_in(sob_structural_all_);
    if (best >= 0) return best;
    best = sob_best_in(sob_other_vars_);
    if (best >= 0) return best;
    return sob_best_in(sob_sim_vars_);
  }
  if (sob_arm_ == 2) {  // hard-never sim + failed-literal probing fallback
    // Fallback trigger per spec: as soon as no structural variable is
    // unassigned (structural complete; the caller only picks after a
    // conflict-free propagate(), i.e. UP has stalled). Other-class variables
    // are branched only when no sim variable remains unassigned.
    int best = sob_best_in(sob_structural_all_);
    if (best >= 0) return best;
    best = sob_best_in(sob_sim_vars_);
    if (best < 0) return sob_best_in(sob_other_vars_);
    ++sob_.fallback_invocations;
    sob_polarity_override_[static_cast<std::size_t>(best)] = 0;
    bool interrupted_pos = false;
    bool interrupted_neg = false;
    const bool conflict_pos = sob_probe_conflicts(best, true, interrupted_pos);
    const bool conflict_neg = sob_probe_conflicts(best, false, interrupted_neg);
    if (!interrupted_pos && !interrupted_neg) {
      if (conflict_pos && !conflict_neg) {
        sob_polarity_override_[static_cast<std::size_t>(best)] = -1;
        ++sob_.fallback_forced;
      } else if (conflict_neg && !conflict_pos) {
        sob_polarity_override_[static_cast<std::size_t>(best)] = 1;
        ++sob_.fallback_forced;
      } else if (conflict_pos && conflict_neg) {
        ++sob_.fallback_both_conflict;
      }
    }
    return best;
  }
  if (sob_arm_ == 3) {  // gate-blocked
    int block_gate = -2;  // -1 = extra (inverter) block, >=0 = gate block
    const std::vector<int>* block = nullptr;
    if (sob_best_in(sob_extra_list_) >= 0) {
      block_gate = -1;
      block = &sob_extra_list_;
    } else {
      for (std::size_t g = 0; g < sob_struct_by_gate_.size(); ++g) {
        if (sob_best_in(sob_struct_by_gate_[g]) >= 0) {
          block_gate = static_cast<int>(g);
          block = &sob_struct_by_gate_[g];
          break;
        }
      }
    }
    if (block == nullptr) {  // all structural assigned: sim/other by score
      int best = sob_best_in(sob_sim_vars_);
      const int other = sob_best_in(sob_other_vars_);
      if (sob_better(other, best)) best = other;
      return best;
    }
    int best = sob_best_in(*block);
    const int sim = sob_best_sim_before(block_gate);
    if (sob_better(sim, best)) best = sim;
    return best;
  }
  return -1;
}

void Solver::census_build_structural() {
  if (census_struct_built_) return;
  census_struct_built_ = true;
  const std::size_t scoped = std::min<std::size_t>(
      static_cast<std::size_t>(variable_count_), variable_scope_.size());
  for (std::size_t v = 0; v < scoped; ++v) {
    const VariableScope& scope = variable_scope_[v];
    if (scope.role != VarRole::FaninSelector && scope.role != VarRole::GateOperation)
      continue;
    const int variable = static_cast<int>(v);
    census_all_structural_.push_back(variable);
    const std::size_t gate = scope.gate >= 0 ? static_cast<std::size_t>(scope.gate) : 0;
    if (gate >= census_struct_by_gate_.size()) census_struct_by_gate_.resize(gate + 1);
    census_struct_by_gate_[gate].push_back(variable);
  }
}

// Standalone unit propagation (occurrence lists over the live clause set);
// never mutates solver state, so search is unchanged when the census runs.
// Class (ii) test is a failed-literal test over the current trail: assume
// either polarity of `variable`; a UP conflict under that assumption proves
// the opposite value in every completion of the trail (sound, no completion
// choice involved). (Completing all structural variables instead -- to
// saved phases, or greedily per gate -- was measured first: saved phases
// start at the uniform initial polarity so every selector would be true at
// once, and any fixed greedy completion is refuted by the row/output
// clauses on essentially every evaluation, so neither distinguishes forced
// from free.)
int Solver::census_eval_forced(int variable) {
  // Rebuild occurrence lists when the clause database has grown materially
  // (learned clauses added since the last build are an under-approximation).
  const std::size_t clause_total = clauses_.size();
  if (census_occ_.empty() ||
      clause_total > census_occ_clauses_ + std::max<std::size_t>(1024, census_occ_clauses_ / 10)) {
    census_occ_.assign(static_cast<std::size_t>(2 * std::max(0, variable_count_)), {});
    for (std::size_t id = 0; id < clauses_.size(); ++id) {
      if (clauses_[id].deleted) continue;
      for (int lit : clause_span(static_cast<int>(id))) {
        const int idx = 2 * (abs_literal(lit) - 1) + (lit < 0 ? 1 : 0);
        if (idx >= 0 && static_cast<std::size_t>(idx) < census_occ_.size())
          census_occ_[static_cast<std::size_t>(idx)].push_back(static_cast<int>(id));
      }
    }
    census_occ_clauses_ = clause_total;
  }
  census_assign_.assign(static_cast<std::size_t>(std::max(0, variable_count_)), 0);
  census_queue_.clear();
  for (int v = 0; v < variable_count_; ++v) {
    const int value = variable_value(v);
    if (value == 0) continue;
    census_assign_[static_cast<std::size_t>(v)] = static_cast<std::int8_t>(value);
    census_queue_.push_back(value > 0 ? v + 1 : -(v + 1));
  }
  const std::vector<std::int8_t> base_assign = census_assign_;
  const std::vector<int> base_queue = census_queue_;
  const auto run_up = [this]() {
    std::size_t head = 0;
    while (head < census_queue_.size()) {
      const int false_lit = -census_queue_[head++];
      const int idx = 2 * (abs_literal(false_lit) - 1) + (false_lit < 0 ? 1 : 0);
      if (idx < 0 || static_cast<std::size_t>(idx) >= census_occ_.size()) continue;
      for (int cid : census_occ_[static_cast<std::size_t>(idx)]) {
        if (cid < 0 || static_cast<std::size_t>(cid) >= clauses_.size() ||
            clauses_[static_cast<std::size_t>(cid)].deleted)
          continue;
        int unassigned = 0;
        int last_unassigned = 0;
        bool satisfied = false;
        for (int lit : clause_span(cid)) {
          const int lv = census_assign_[static_cast<std::size_t>(abs_literal(lit) - 1)];
          if (lv == 0) {
            ++unassigned;
            last_unassigned = lit;
          } else if ((lit > 0 && lv > 0) || (lit < 0 && lv < 0)) {
            satisfied = true;
            break;
          }
        }
        if (satisfied) continue;
        if (unassigned == 0) return true;
        if (unassigned == 1) {
          const int uv = abs_literal(last_unassigned) - 1;
          if (census_assign_[static_cast<std::size_t>(uv)] == 0) {
            census_assign_[static_cast<std::size_t>(uv)] =
                last_unassigned > 0 ? 1 : -1;
            census_queue_.push_back(last_unassigned);
          }
        }
      }
    }
    return false;
  };
  for (int assumption : {variable + 1, -(variable + 1)}) {
    census_assign_ = base_assign;
    census_queue_ = base_queue;
    census_assign_[static_cast<std::size_t>(variable)] = assumption > 0 ? 1 : -1;
    census_queue_.push_back(assumption);
    if (run_up()) return 1;  // the opposite polarity is forced
  }
  return 0;
}

void Solver::census_note_decision(int variable) {
  ++census_.total;
  VariableScope scope;
  if (variable >= 0 && static_cast<std::size_t>(variable) < variable_scope_.size())
    scope = variable_scope_[static_cast<std::size_t>(variable)];
  const int role = static_cast<int>(scope.role);
  if (role >= 0 && role < static_cast<int>(census_.by_role.size()))
    ++census_.by_role[static_cast<std::size_t>(role)];
  const bool is_sim = scope.role == VarRole::TruthValue ||
                      (scope.role == VarRole::GateArgument && scope.row >= 0);
  if (!is_sim) return;
  ++census_.sim_total;
  // SD0 margin (round2-04 s2 Tier 2): sampled sim decisions (census
  // stride) get r = score(picked sim) / best unassigned structural score
  // over the prebuilt structural list, bucketed [0,1) [1,1.429)
  // [1.429,2.5) [2.5,10) [10,inf); no positive structural score = top bucket.
  census_build_structural();
  if (census_eval_stride_ == 1 || census_.sim_total % census_eval_stride_ == 0) {
    double best_struct = 0;
    for (int v : census_all_structural_)
      if (variable_value(v) == 0) best_struct = std::max(best_struct, branching_score(v));
    ++stats_.sd0_margin_n;
    if (best_struct <= 0) {
      ++stats_.sd0_margin_hist4;
    } else {
      const double r = branching_score(variable) / best_struct;
      if (r < 1.0) ++stats_.sd0_margin_hist0;
      else if (r < 1.429) ++stats_.sd0_margin_hist1;
      else if (r < 2.5) ++stats_.sd0_margin_hist2;
      else if (r < 10.0) ++stats_.sd0_margin_hist3;
      else ++stats_.sd0_margin_hist4;
    }
  }
  if (variable_value(variable) != 0) {  // (i) picked although already assigned
    ++census_.sim_assigned_i;
    return;
  }
  census_build_structural();
  std::uint64_t assigned_structural = 0;
  for (int v : census_all_structural_)
    if (variable_value(v) != 0) ++assigned_structural;
  if (!census_all_structural_.empty()) {
    if (assigned_structural == census_all_structural_.size())
      ++census_.sim_struct_all_assigned;
    else if (assigned_structural == 0)
      ++census_.sim_struct_none_assigned;
  }
  bool prefix_complete = scope.gate >= 0;
  if (prefix_complete) {
    for (int g = 0; g <= scope.gate; ++g) {
      if (static_cast<std::size_t>(g) >= census_struct_by_gate_.size()) continue;
      for (int v : census_struct_by_gate_[static_cast<std::size_t>(g)])
        if (variable_value(v) == 0) { prefix_complete = false; break; }
      if (!prefix_complete) break;
    }
  }
  if (prefix_complete) ++census_.sim_prefix_complete;
  bool ancestor_complete = scope.gate >= 0;
  if (ancestor_complete) {
    for (int g = 0; g < scope.gate; ++g) {
      if (static_cast<std::size_t>(g) >= census_struct_by_gate_.size()) continue;
      for (int v : census_struct_by_gate_[static_cast<std::size_t>(g)])
        if (variable_value(v) == 0) { ancestor_complete = false; break; }
      if (!ancestor_complete) break;
    }
  }
  if (ancestor_complete) ++census_.sim_ancestor_complete;
  if (census_evals_done_ >= census_eval_limit_ ||
      (census_eval_stride_ > 1 && census_.sim_total % census_eval_stride_ != 0)) {
    ++census_.sim_eval_skipped;
    return;
  }
  ++census_evals_done_;
  ++census_.sim_eval_done;
  if (census_eval_forced(variable) == 1) {
    ++census_.sim_ii_forced;
    if (prefix_complete) ++census_.sim_prefix_and_forced;
  } else {
    ++census_.sim_iii;
  }
}
void Solver::set_blocking_literals(bool enabled) { blocking_literals_ = enabled; }
void Solver::set_clause_minimization(bool enabled) { clause_minimization_ = enabled; }
void Solver::set_binary_strengthening_limits(const BinaryStrengtheningLimits& limits) {
  binary_strengthening_ = limits;
}
void Solver::set_clause_shrinking(bool enabled) { clause_shrinking_ = enabled; }
void Solver::set_clause_subsumption(bool enabled) {
  if (clause_subsumption_ == enabled) return;
  if (enabled) rebuild_clause_occurrences();
  else clause_occurrences_.clear();
  clause_subsumption_ = enabled;
}
void Solver::set_binary_implication_simplification(bool enabled) {
  binary_implication_simplification_ = enabled;
  binary_implication_simplification_pending_ = enabled;
}
void Solver::set_proof_enabled(bool enabled) {
  if (enabled && lrup_enabled_) throw std::logic_error("choose DRUP or LRUP");
  if (enabled && !native_at_most_one_constraints_.empty())
    throw std::logic_error("native cardinality requires explicit CNF clauses in proof mode");
  // Refuse an incomplete log if proof recording starts after prior learning or
  // resumes after learning was omitted while recording was disabled. The
  // derived-clause counter covers irredundant inprocessing replacements,
  // which the learned-clause accounting cannot see.
  if (enabled && (proof_steps_.size() != stats_.learned + proof_extra_ + proof_deletions_ ||
                  unlogged_derived_ != 0))
    throw std::logic_error(
        "cannot enable DRUP after learning or inprocessing without a complete proof log");
  proof_enabled_ = enabled;
}

void Solver::set_proof_timing(bool enabled) { proof_timing_ = enabled; }

void Solver::set_phase_timing(bool enabled) {
  phase_timing_ = enabled;
  if (enabled) stats_.phase_timing_enabled = 1;
}

void Solver::enable_lrup() {
  // Same fail-loud guard as set_proof_enabled(true): a stored native
  // constraint has no explicit input clause for the proof to cite, so
  // recording must be refused rather than silently producing an
  // unprovable refutation. Checked separately (not folded into the
  // generic message below) so a native-only solver is told why.
  if (!native_at_most_one_constraints_.empty())
    throw std::logic_error("native cardinality requires explicit CNF clauses in proof mode");
  if (input_clause_count_ != 0 || !clauses_.empty() || proof_enabled_)
    throw std::logic_error("enable LRUP before adding clauses, without DRUP");
  lrup_enabled_ = true;
}

Solver::ProofRef Solver::record_lrup(const std::vector<int>& lemma,
                                    std::span<const int> falsified, ProofRef conflict,
                                    bool learned) {
  const ElapsedTimer timing(proof_timing_ ? &stats_.proof_record_ns : nullptr);
  lrup_seen_.resize(static_cast<std::size_t>(variable_count_));
  if (++lrup_stamp_ == 0) {
    std::fill(lrup_seen_.begin(), lrup_seen_.end(), 0);
    ++lrup_stamp_;
  }
  // Negating the lemma fixes these variables to their current values. Walk
  // backwards from the conflict, then emit each other variable's reason
  // after its dependencies so the checker can propagate in the listed order.
  for (int literal : lemma) lrup_seen_[abs_literal(literal) - 1] = lrup_stamp_;
  std::vector<ProofRef>& hints = lrup_hint_scratch_;
  hints.clear();
  lrup_stack_.clear();  // a previous call that threw left entries behind
  if (learned) {
    // Binary minimization uses a potentially different reason than the trail.
    // Its other literal was still in the clause when the pivot was removed.
    // Reversing the removals therefore makes each binary hint unit.
    for (auto it = lrup_binary_reasons_.rbegin(); it != lrup_binary_reasons_.rend(); ++it) {
      lrup_seen_[abs_literal(it->first) - 1] = lrup_stamp_;
      hints.push_back(lrup_refs_[it->second]);
    }
  }
  // falsified may view the literal arena; it is consumed before anything here
  // could reallocate the arena.
  for (int literal : falsified) lrup_stack_.push_back(abs_literal(literal));
  while (!lrup_stack_.empty()) {
    const int entry = lrup_stack_.back();
    lrup_stack_.pop_back();
    const int variable = abs_literal(entry) - 1;
    const int reason = var_info_[variable].reason;
    if (entry < 0) {
      hints.push_back(lrup_refs_[reason]);
      continue;
    }
    if (lrup_seen_[variable] == lrup_stamp_) continue;
    lrup_seen_[variable] = lrup_stamp_;
    if (var_info_[variable].level == 0) {
      // A root assignment needs no dependencies here: cite its unit.
      hints.push_back(root_unit_reference(variable));
      continue;
    }
    if (reason < 0) throw std::logic_error("LRUP trace reached an unexplained decision");
    lrup_stack_.push_back(-entry);
    for (int literal : clause_span(reason)) {
      const int dependency = abs_literal(literal);
      if (dependency != entry) lrup_stack_.push_back(dependency);
    }
  }
  hints.push_back(conflict);
  lrup_steps_.add(lemma, hints);
  return -++lrup_additions_;
}

// The unit clause of a root-level assignment, derived on first use: a reason
// of one literal is that unit already; a longer reason, under the units of its
// other (root-false) literals, implies it. Reasons point to earlier root
// assignments, so a post-order walk logs each unit after those it cites.
// Before, every lemma's hints repeated the root derivations it touched.
Solver::ProofRef Solver::root_unit_reference(int variable) {
  if (root_unit_refs_.size() < var_info_.size()) root_unit_refs_.resize(var_info_.size(), 0);
  if (root_unit_refs_[static_cast<std::size_t>(variable)] != 0)
    return root_unit_refs_[static_cast<std::size_t>(variable)];
  std::vector<int>& stack = root_unit_stack_;
  stack.clear();
  stack.push_back(variable);
  while (!stack.empty()) {
    const int current = stack.back();
    const auto index = static_cast<std::size_t>(current);
    if (root_unit_refs_[index] != 0) {
      stack.pop_back();
      continue;
    }
    const int reason = var_info_[index].reason;
    if (reason < 0 || var_info_[index].level != 0 || variable_value(current) == 0)
      throw std::logic_error("LRUP root unit has no root reason");
    const std::span<const int> literals = clause_span(reason);
    if (literals.size() == 1) {
      root_unit_refs_[index] = lrup_refs_[static_cast<std::size_t>(reason)];
      stack.pop_back();
      continue;
    }
    bool ready = true;
    for (int literal : literals) {
      const int dependency = abs_literal(literal) - 1;
      if (dependency != current && root_unit_refs_[static_cast<std::size_t>(dependency)] == 0) {
        stack.push_back(dependency);
        ready = false;
      }
    }
    if (!ready) continue;
    stack.pop_back();
    std::vector<ProofRef>& hints = root_unit_hints_;
    hints.clear();
    for (int literal : literals) {
      const int dependency = abs_literal(literal) - 1;
      if (dependency != current) hints.push_back(root_unit_refs_[static_cast<std::size_t>(dependency)]);
    }
    hints.push_back(lrup_refs_[static_cast<std::size_t>(reason)]);
    const std::array<int, 1> unit{variable_value(current) > 0 ? current + 1 : -(current + 1)};
    lrup_steps_.add(unit, hints);
    root_unit_refs_[index] = -++lrup_additions_;
  }
  return root_unit_refs_[static_cast<std::size_t>(variable)];
}

void Solver::record_lrup_conflict(int clause, const std::vector<int>& assumptions) {
  std::vector<int> exclusion = assumptions;
  if (!normalize_clause(exclusion)) {
    const ElapsedTimer timing(proof_timing_ ? &stats_.proof_record_ns : nullptr);
    // The exclusion is tautological. Its negation contradicts itself
    // before any hint is needed.
    exclusion.clear();
    for (int literal : assumptions)
      if (literal != 0) exclusion.push_back(-literal);
    lrup_steps_.add(exclusion, std::vector<ProofRef>{});
    ++lrup_additions_;
    last_core_reference_ = 0;  // no core clause: nothing beyond this cube
    return;
  }
  for (int& literal : exclusion) literal = -literal;
  if (clause < 0) throw std::logic_error("LRUP assumption conflict has no reason");
  auto core = assumptions.empty() ? std::vector<int>{} : assumption_core_;
  if (!normalize_clause(core)) throw std::logic_error("inconsistent LRUP assumption core");
  for (int& literal : core) literal = -literal;
  // A solve can stop before processing all assumptions. Prove the core
  // against the actual trail, then weaken it to the requested exclusion.
  const ProofRef proved = record_lrup(core, clause_span(clause), lrup_refs_[clause]);
  last_core_reference_ = proved;
  if (core.empty()) {
    consistent_ = false;
  } else if (exclusion != core) {
    const ElapsedTimer timing(proof_timing_ ? &stats_.proof_record_ns : nullptr);
    lrup_steps_.add(exclusion, std::vector<ProofRef>{proved});
    ++lrup_additions_;
  }
}

void Solver::set_clause_export(int variable_limit, int max_size) {
  export_variable_limit_ = std::max(0, variable_limit);
  export_max_size_ = std::max(0, max_size);
}

void Solver::set_clause_export_window(int max_lbd, std::size_t literal_budget) {
  export_max_lbd_ = std::max(0, max_lbd);
  export_literal_budget_ = literal_budget;
}

void Solver::set_clause_exchange(std::function<bool()> poll, std::function<void()> import,
                                 std::uint64_t conflict_interval) {
  if (static_cast<bool>(poll) != static_cast<bool>(import))
    throw std::invalid_argument("a clause exchange requires both callbacks");
  poll_clauses_ = std::move(poll);
  import_clauses_ = std::move(import);
  clause_poll_interval_ = std::max<std::uint64_t>(1, conflict_interval);
  next_clause_poll_ = stats_.conflicts + clause_poll_interval_;
}

void Solver::set_progress_callback(ProgressCallback callback) {
  progress_callback_ = std::move(callback);
  constexpr std::uint64_t interval = 4096;
  const auto max = std::numeric_limits<std::uint64_t>::max();
  next_progress_at_ = stats_.conflicts > max - interval
                          ? max
                          : stats_.conflicts + interval;
}

std::vector<Solver::ExportedClause> Solver::take_exported_clauses() {
  export_literals_ = 0;
  return std::exchange(exported_clauses_, {});
}

std::uint64_t Solver::import_clause(const std::vector<int>& input) {
  if (proof_enabled_) throw std::logic_error("clause import is not supported with DRUP");
  if (decision_level() != 0) throw std::logic_error("clause import needs decision level 0");
  int largest_variable = 0;
  for (int literal : input) {
    if (literal == 0 || literal < -kMaxVariable || literal > kMaxVariable)
      throw std::invalid_argument("invalid imported literal");
    largest_variable = std::max(largest_variable, abs_literal(literal));
  }
  if (!consistent_) return 0;
  if (!extension_starts_.empty())
    for (int literal : input) check_not_eliminated(literal);
  ensure_variable(largest_variable);
  std::vector<int>& literals = add_clause_scratch_;
  if (!normalize_input(input, literals) || literals.empty()) return 0;
  ++stats_.imported_clauses;
  std::uint64_t addition = 0;
  ProofRef proof_ref = 0;
  if (lrup_enabled_) {
    lrup_steps_.add(literals, std::vector<ProofRef>{});
    proof_ref = -++lrup_additions_;
    addition = static_cast<std::uint64_t>(-proof_ref);
  }
  auto& root_false = root_false_scratch_;
  root_false.clear();
  std::size_t write = 0;
  for (std::size_t read = 0; read < literals.size(); ++read) {
    const int literal = literals[read];
    const int value = literal_value(literal);
    if (value > 0) return addition;
    if (value == 0) literals[write++] = literal;
    else if (lrup_enabled_) root_false.push_back(literal);
  }
  literals.resize(write);
  if (literals.empty()) {
    if (lrup_enabled_) record_lrup(literals, root_false, proof_ref);
    consistent_ = false;
    return addition;
  }
  if (clause_subsumption_ && subsumed_by_existing(literals)) return addition;
  if (!root_false.empty()) proof_ref = record_lrup(literals, root_false, proof_ref);
  for (int literal : literals) mark_variable_referenced(abs_literal(literal));
  // Attached like a learned clause of LBD 2 (the core tier).
  const int id = attach_clause(literals, true, 2, true, proof_ref);
  if (clause_size(id) == 1 && !enqueue(clause_literal(id, 0), id)) {
    if (lrup_enabled_) record_lrup_conflict(id);
    consistent_ = false;
  }
  return addition;
}

void Solver::add_lrup_weakening(std::vector<int> clause, LrupReference from) {
  if (!lrup_enabled_) throw std::logic_error("LRUP weakening needs LRUP proof logging");
  if (from >= 0 || from < -lrup_additions_)
    throw std::logic_error("LRUP weakening must refer to an earlier proof addition");
  // The one-hint step below is sound only if negating `clause` falsifies the
  // referenced addition, i.e. `clause` contains all of its literals. The log
  // is sequentially encoded, so validate by scanning to that addition
  // (deletion steps carry no addition number).
  const std::uint64_t target = static_cast<std::uint64_t>(-from);
  std::uint64_t addition = 0;
  bool found = false;
  for (const auto& step : lrup_steps_) {
    if (step.deletion != 0) continue;
    if (++addition != target) continue;
    found = true;
    for (int literal : step.literals)
      if (std::find(clause.begin(), clause.end(), literal) == clause.end())
        throw std::invalid_argument(
            "LRUP weakening does not contain the referenced clause's literals");
    break;
  }
  if (!found) throw std::invalid_argument("LRUP weakening reference is not in the proof log");
  // Its negation falsifies the clause it weakens: one hint, no propagation.
  lrup_steps_.add(clause, std::vector<ProofRef>{from});
  ++lrup_additions_;
}

void Solver::record_lrup_deletion(int clause) {
  const ElapsedTimer timing(proof_timing_ ? &stats_.proof_record_ns : nullptr);
  lrup_steps_.add_deletion(lrup_refs_[clause]);
}

void Solver::set_initial_variable_order(InitialVariableOrder order) {
  initial_variable_order_ = order;
  std::fill(heap_position_.begin(), heap_position_.end(), -1);
  heap_storage_.clear();
  // Bottom-up heap construction is linear even for reverse creation order.
  for (int variable = 0; variable < variable_count_; ++variable) {
    if (variable_value(variable) != 0 || !variable_active_[variable]) continue;
    heap_position_[variable] = static_cast<int>(heap_storage_.size());
    heap_storage_.push_back({branching_score(variable), variable});
  }
  rebuild_heap();
}

void Solver::set_initial_polarity(InitialPolarity polarity) {
  initial_polarity_ = polarity;
  const std::int8_t phase = polarity == InitialPolarity::Positive ? 1 : -1;
  std::fill(saved_phase_.begin(), saved_phase_.end(), phase);
}

void Solver::set_initial_phases(const std::vector<std::int8_t>& phases) {
  for (const std::int8_t phase : phases)
    if (phase < -1 || phase > 1)
      throw std::invalid_argument("initial phase entries must be -1, 0, or +1");
  initial_phases_ = phases;
  const std::size_t count = std::min(phases.size(), saved_phase_.size());
  for (std::size_t i = 0; i < count; ++i)
    if (phases[i] != 0) saved_phase_[i] = phases[i];
}

void Solver::set_variable_active(int variable, bool active) {
  if (variable <= 0) throw std::invalid_argument("variable identifiers are one-based");
  ensure_variable(variable);
  const std::size_t index = static_cast<std::size_t>(variable - 1);
  if (variable_active_[index] == Referenced) return;
  variable_active_[index] = active ? Active : Inactive;
  if (active) {
    add_heap_entry(variable - 1);
    vmtf_note_unassigned(variable - 1);
  } else {
    remove_heap_entry(variable - 1);
  }
}

void Solver::mark_variable_referenced(int variable) {
  const std::size_t index = static_cast<std::size_t>(variable - 1);
  const bool was_inactive = variable_active_[index] == Inactive;
  variable_active_[index] = Referenced;
  if (was_inactive) {
    add_heap_entry(variable - 1);
    vmtf_note_unassigned(variable - 1);
  }
}
void Solver::set_limits(std::uint64_t conflict_limit, std::uint64_t propagation_limit) {
  conflict_limit_ = conflict_limit;
  propagation_limit_ = propagation_limit;
}

namespace {

// Per-call loader handed to the C17 core as its callback context. The
// core sees only void* trampolines; this struct never crosses into C.
struct CpLoader {
  Solver* solver = nullptr;
};

}  // namespace

bool Solver::cp_poll_trampoline(void* ctx) {
  auto* loader = static_cast<CpLoader*>(ctx);
  return loader->solver->interrupted_.load(std::memory_order_relaxed);
}

bool Solver::cp_reserve_binary_trampoline(void* ctx, CpSolver* view, std::size_t need) {
  auto* loader = static_cast<CpLoader*>(ctx);
  Solver* self = loader->solver;
  try {
    if (self->binary_pool_.size() < need) self->binary_pool_.resize(need);
  } catch (...) {
    return false;
  }
  view->binary_pool = reinterpret_cast<CpBinaryImplication*>(self->binary_pool_.data());
  view->binary_pool_len = need;
  view->binary_pool_cap = self->binary_pool_.capacity();
  return true;
}

bool Solver::cp_reserve_watcher_trampoline(void* ctx, CpSolver* view, std::size_t need) {
  auto* loader = static_cast<CpLoader*>(ctx);
  Solver* self = loader->solver;
  try {
    if (self->watcher_pool_.size() < need) self->watcher_pool_.resize(need);
  } catch (...) {
    return false;
  }
  view->watcher_pool = reinterpret_cast<CpWatcher*>(self->watcher_pool_.data());
  view->watcher_pool_len = need;
  view->watcher_pool_cap = self->watcher_pool_.capacity();
  return true;
}

bool Solver::cp_grow_watcher_trampoline(void* ctx, CpSolver* view, std::size_t list_index,
                                        std::uint32_t need_capacity, bool migrate) {
  auto* loader = static_cast<CpLoader*>(ctx);
  Solver* self = loader->solver;
  try {
    ClauseList& segment = self->watch_lists_[list_index].clauses;
    if (static_cast<std::uint64_t>(need_capacity) >
        std::numeric_limits<std::size_t>::max() / sizeof(Watcher))
      return false;
    if (migrate) {
      if (segment.direct()) return false;
      void* fresh = std::malloc(static_cast<std::size_t>(need_capacity) * sizeof(Watcher));
      if (fresh == nullptr) return false;
      auto* fresh_watchers = static_cast<Watcher*>(fresh);
      for (std::uint32_t i = 0; i < segment.size; ++i)
        fresh_watchers[i] = self->watcher_pool_[segment.begin + i];
      segment.data = fresh_watchers;
    } else {
      if (!segment.direct()) return false;
      void* next = std::realloc(segment.data,
                                static_cast<std::size_t>(need_capacity) * sizeof(Watcher));
      if (next == nullptr) return false;
      segment.data = static_cast<Watcher*>(next);
    }
    segment.capacity = need_capacity | ClauseList::kDirectBit;
    view->watch_lists = reinterpret_cast<CpWatchLists*>(self->watch_lists_.data());
    view->watcher_pool = reinterpret_cast<CpWatcher*>(self->watcher_pool_.data());
    view->watcher_pool_cap = self->watcher_pool_.capacity();
  } catch (...) {
    return false;
  }
  return true;
}

bool Solver::cp_reserve_trail_trampoline(void* ctx, CpSolver* view, std::size_t need) {
  auto* loader = static_cast<CpLoader*>(ctx);
  Solver* self = loader->solver;
  try {
    // Persistent sized extent (M5): grow the constructed extent to
    // need without touching the logical length (the core tracks
    // trail_len itself and syncs it back at exit via set_logical).
    self->trail_.ensure_sized(need);
  } catch (...) {
    return false;
  }
  view->trail = self->trail_.data();
  view->trail_sized = self->trail_.sized_extent();
  view->trail_cap = self->trail_.capacity();
  return true;
}

void Solver::cp_refresh_used_trampoline(void* ctx, CpSolver* view, int clause_id) {
  auto* loader = static_cast<CpLoader*>(ctx);
  Solver* self = loader->solver;
  try {
    self->refresh_used_clause(clause_id);
  } catch (...) {
    view->callback_oom = true;
    return;
  }
  view->arena = self->literal_arena_.data();
  view->arena_len = self->literal_arena_.size();
  view->arena_cap = self->literal_arena_.capacity();
}

int Solver::cp_native_reason_trampoline(void* ctx, CpSolver* view, int first_variable,
                                        int second_variable) {
  auto* loader = static_cast<CpLoader*>(ctx);
  Solver* self = loader->solver;
  try {
    const int reason = self->native_at_most_one_reason(first_variable, second_variable);
    // Reason creation appends to the clause arena (and may reallocate
    // it); sync every pool pointer the C core cached across the call.
    view->arena = self->literal_arena_.data();
    view->arena_len = self->literal_arena_.size();
    view->arena_cap = self->literal_arena_.capacity();
    view->watch_lists =
        reinterpret_cast<CpWatchLists*>(self->watch_lists_.data());
    view->binary_pool =
        reinterpret_cast<CpBinaryImplication*>(self->binary_pool_.data());
    view->binary_pool_cap = self->binary_pool_.capacity();
    view->watcher_pool = reinterpret_cast<CpWatcher*>(self->watcher_pool_.data());
    view->watcher_pool_cap = self->watcher_pool_.capacity();
    return reason;
  } catch (...) {
    view->callback_oom = true;
    return -1;
  }
}

// Propagation runs in the C17 core (cport/propagate.c) on a per-call view
// of solver-owned storage: values_/arena/trail are passed by pointer with
// trail_sized tracking the vector's sized extent, and the watch pools are
// the flat binary_pool_/watcher_pool_ arrays behind the offset segments
// in watch_lists_. Allocation growth inside the core goes through the
// reserve trampolines above (the vectors stay the owners); the native
// AMO reason, the tiered-LBD refresh, and the interrupt poll are
// callbacks with HEAD's exact return/counter semantics. On exit the
// view's queue_head, trail extent, pool extents, arena extent, and
// counters are synced back before any return (CP_OOM becomes bad_alloc,
// matching the old vector-throw behavior after state sync).
int Solver::propagate() {
  // The C and C++ layouts are the same by construction; pin that down so
  // the reinterpret_casts below are checked, not hoped for.
  static_assert(sizeof(WatchLists) == sizeof(CpWatchLists));
  static_assert(alignof(WatchLists) == alignof(CpWatchLists));
  static_assert(offsetof(WatchLists, binary) == offsetof(CpWatchLists, binary));
  static_assert(offsetof(WatchLists, clauses) == offsetof(CpWatchLists, clauses));
  static_assert(sizeof(WatchSegment) == sizeof(CpWatchSegment));
  static_assert(alignof(WatchSegment) == alignof(CpWatchSegment));
  static_assert(offsetof(WatchSegment, begin) == offsetof(CpWatchSegment, begin));
  static_assert(offsetof(WatchSegment, size) == offsetof(CpWatchSegment, size));
  static_assert(offsetof(WatchSegment, capacity) == offsetof(CpWatchSegment, capacity));
  static_assert(sizeof(BinaryImplication) == sizeof(CpBinaryImplication));
  static_assert(alignof(BinaryImplication) == alignof(CpBinaryImplication));
  static_assert(offsetof(BinaryImplication, implied) == offsetof(CpBinaryImplication, implied));
  static_assert(offsetof(BinaryImplication, reason) == offsetof(CpBinaryImplication, reason));
  static_assert(sizeof(Watcher) == sizeof(CpWatcher));
  static_assert(alignof(Watcher) == alignof(CpWatcher));
  static_assert(offsetof(Watcher, ref) == offsetof(CpWatcher, ref));
  static_assert(offsetof(Watcher, blocker) == offsetof(CpWatcher, blocker));
  static_assert(sizeof(VarInfo) == sizeof(CpVarInfo));
  static_assert(alignof(VarInfo) == alignof(CpVarInfo));
  static_assert(offsetof(VarInfo, level) == offsetof(CpVarInfo, level));
  static_assert(offsetof(VarInfo, reason) == offsetof(CpVarInfo, reason));
  static_assert(std::is_standard_layout_v<WatchLists> &&
                std::is_standard_layout_v<CpWatchLists>);
  static_assert(std::is_trivially_copyable_v<WatchLists> &&
                std::is_trivially_copyable_v<CpWatchLists>);
  static_assert(std::is_trivially_copyable_v<Watcher> &&
                std::is_trivially_copyable_v<CpWatcher>);
  static_assert(std::is_trivially_copyable_v<BinaryImplication> &&
                std::is_trivially_copyable_v<CpBinaryImplication>);
  const ElapsedTimer timing(phase_timing_ ? &stats_.propagate_ns : nullptr);
  if (queue_head_ == trail_.size()) return kNoConflict;
  const bool native = !native_at_most_one_constraints_.empty();
  if (native) ensure_amo_cache();
  CpLoader loader{this};
  // Narrow transfer (cintnarrow2 M1; Astra B1): fresh view with NO
  // whole-struct zero-init. Every field cp_propagate or a trampoline
  // reachable from it reads is explicitly assigned below: storage
  // pointers with their lengths/capacities, queue_head, the one
  // trail_limits field read (len = decision level), policy flags,
  // all callback pointers, the AMO CSR pointers (or explicit nulls),
  // callback_oom=false, and stats zeroed (the core flush-accumulates
  // into it; the owner adds the deltas once at sync-back).
  // Deliberately NOT assigned - proven unread by cp_propagate and
  // all reachable trampolines (in propagate.c these fields are read
  // only by cp_literal_value/cp_grow_values/cp_ensure_vars/cp_free
  // for value_capacity/value_storage, by cp_new_decision_level/
  // cp_free for the trail_limits pointer/capacity, and by
  // cp_attach_clause for clause_count; none is in the propagate
  // call graph): value_capacity, value_storage, trail_limits
  // (pointer), trail_limits_cap, clause_count.
  CpSolver view;
  view.stats = {};
  view.callback_oom = false;
  view.values = values_;
  view.watch_lists = reinterpret_cast<CpWatchLists*>(watch_lists_.data());
  view.watch_var_capacity = variable_count_;
  view.binary_pool = reinterpret_cast<CpBinaryImplication*>(binary_pool_.data());
  view.binary_pool_len = binary_pool_.size();
  view.binary_pool_cap = binary_pool_.capacity();
  view.watcher_pool = reinterpret_cast<CpWatcher*>(watcher_pool_.data());
  view.watcher_pool_len = watcher_pool_.size();
  view.watcher_pool_cap = watcher_pool_.capacity();
  view.arena = literal_arena_.data();
  view.arena_len = literal_arena_.size();
  view.arena_cap = literal_arena_.capacity();
  view.trail = trail_.data();
  view.trail_len = trail_.size();
  view.trail_cap = trail_.capacity();
  // M5: sized extent persists across calls (no sized reset); the
  // core's first append is in-extent whenever headroom remains.
  view.trail_sized = trail_.sized_extent();
  view.queue_head = queue_head_;
  view.trail_limits_len = trail_limits_.size();
  view.info = reinterpret_cast<CpVarInfo*>(var_info_.data());
  view.blocking = blocking_literals_;
  view.keep_satisfied_watch = vmtf_;
  view.ignored_ref = vivify_ignore_ref_;
  view.cb_ctx = &loader;
  // Exact callback signatures (see synsat.hpp): no casts needed.
  view.reserve_binary = &Solver::cp_reserve_binary_trampoline;
  view.reserve_watcher = &Solver::cp_reserve_watcher_trampoline;
  view.grow_watcher = &Solver::cp_grow_watcher_trampoline;
  view.reserve_trail = &Solver::cp_reserve_trail_trampoline;
  view.is_interrupted = &Solver::cp_poll_trampoline;
  view.refresh_used = reduce_policy_ == ReducePolicy::TieredLbd;
  view.refresh_used_clause = &Solver::cp_refresh_used_trampoline;
  if (native) {
    view.native_reason = &Solver::cp_native_reason_trampoline;
    view.amo_var_count = static_cast<std::uint32_t>(variable_count_);
    view.amo_occ_offsets = amo_occ_offsets_.data();
    view.amo_occ_entries = amo_occ_entries_.data();
    view.amo_con_offsets = amo_con_offsets_.data();
    view.amo_con_vars = amo_con_vars_.data();
  } else {
    // Explicit nulls: the core's validation reads these fields.
    view.native_reason = nullptr;
    view.amo_var_count = 0;
    view.amo_occ_offsets = nullptr;
    view.amo_occ_entries = nullptr;
    view.amo_con_offsets = nullptr;
    view.amo_con_vars = nullptr;
  }
  const std::int32_t result = cp_propagate(&view);
  queue_head_ = view.queue_head;
  // M5: sync the logical length only; the sized extent persists for
  // the next call (no sized reset, no re-shrink value-init cycle).
  trail_.set_logical(view.trail_len);
  if (binary_pool_.size() != view.binary_pool_len) binary_pool_.resize(view.binary_pool_len);
  if (watcher_pool_.size() != view.watcher_pool_len) watcher_pool_.resize(view.watcher_pool_len);
  if (literal_arena_.size() != view.arena_len) literal_arena_.resize(view.arena_len);
  stats_.propagations += view.stats.propagations;
  stats_.binary_visits += view.stats.binary_visits;
  stats_.binary_propagations += view.stats.binary_propagations;
  stats_.binary_conflicts += view.stats.binary_conflicts;
  stats_.watcher_visits += view.stats.watcher_visits;
  stats_.watcher_blocker_hits += view.stats.blocker_hits;
  stats_.watcher_clause_fetches += view.stats.watcher_clause_fetches;
  stats_.watcher_stale_entries += view.stats.watcher_stale_entries;
  stats_.watcher_relocations += view.stats.watcher_relocations;
  stats_.long_clause_literal_scans += view.stats.long_clause_literal_scans;
  stats_.reason_uses += view.stats.reason_uses;
  stats_.native_cardinality_propagations += view.stats.native_cardinality_propagations;
  stats_.native_cardinality_conflicts += view.stats.native_cardinality_conflicts;
  // CP_OOM is fatal (never an interruption): state was synced above,
  // but the solver must not be resumed - only destroyed. CP_CONFIG is
  // a programming error in view setup and is equally loud here.
  if (result == CP_OOM) throw std::bad_alloc();
  if (result == CP_CONFIG) throw std::logic_error("C17 propagate view misconfigured");
  return result;
}

void Solver::new_decision_level() { trail_limits_.push_back(static_cast<int>(trail_.size())); }

void Solver::cancel_until(int level) {
  if (decision_level() <= level) return;
  const std::size_t target = static_cast<std::size_t>(trail_limits_[static_cast<std::size_t>(level)]);
  // Locals, as in propagate (int8_t stores alias everything).
  const int* const trail = trail_.data();
  std::int8_t* const values = values_;
  std::int8_t* const phases = saved_phase_.data();
  VarInfo* const info = var_info_.data();
  const int* const heap_position = heap_position_.data();
  const bool vmtf = vmtf_;
  for (std::size_t i = trail_.size(); i > target; --i) {
    const int literal = trail[i - 1];
    const int variable = abs_literal(literal) - 1;
    phases[variable] = static_cast<std::int8_t>(literal > 0 ? 1 : -1);
    values[literal] = 0;
    values[-literal] = 0;
    info[variable] = VarInfo{};
    // The lazy heap usually still holds it; otherwise reinsert it.
    if (heap_position[variable] < 0) add_heap_entry(variable);
    if (vmtf) vmtf_note_unassigned(variable);
  }
  trail_.resize(target);
  trail_limits_.resize(static_cast<std::size_t>(level));
  queue_head_ = std::min(queue_head_, trail_.size());
}

void Solver::bump_variable(int variable) {
  variable_activity_[variable] += variable_increment_;
  if (heap_position_[static_cast<std::size_t>(variable)] >= 0) {
    const std::size_t position =
        static_cast<std::size_t>(heap_position_[static_cast<std::size_t>(variable)]);
    heap_storage_[position].score = branching_score(variable);
    sift_heap_up(position);
  }
  if (variable_activity_[variable] > 1e100) {
    for (double& activity : variable_activity_) activity *= 1e-100;
    variable_increment_ *= 1e-100;
    refresh_heap_scores();
    // Synthesis branching scores are m * (a + 0.001). Uniform scaling of a
    // does not preserve the order between variables with different m once
    // the constant prior dominates, so the heap must be rebuilt.
    if (synthesis_branching_) rebuild_heap();
  }
}

void Solver::diag_flush_mode_segment(std::chrono::steady_clock::time_point now) {
  if (!diag_timing_active_) return;
  const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now - diag_segment_start_).count();
  const std::uint64_t elapsed = ns > 0 ? static_cast<std::uint64_t>(ns) : 0;
  const std::uint64_t dconflicts = stats_.conflicts >= diag_segment_conflicts_
                                       ? stats_.conflicts - diag_segment_conflicts_
                                       : 0;
  const std::uint64_t dprops = stats_.propagations >= diag_segment_propagations_
                                   ? stats_.propagations - diag_segment_propagations_
                                   : 0;
  if (stable_) {
    stats_.stable_mode_ns += elapsed;
    stats_.stable_mode_conflicts += dconflicts;
    stats_.stable_mode_propagations += dprops;
  } else {
    stats_.focused_mode_ns += elapsed;
    stats_.focused_mode_conflicts += dconflicts;
    stats_.focused_mode_propagations += dprops;
  }
  diag_segment_start_ = now;
  diag_segment_conflicts_ = stats_.conflicts;
  diag_segment_propagations_ = stats_.propagations;
}

void Solver::diag_finalize_excursion() {
  if (!diag_excursion_pending_) return;
  if (diag_excursion_conflicts_ == 1) ++stats_.sc_decisions;
  else if (diag_excursion_conflicts_ >= 2) ++stats_.mc_decisions;
  else ++stats_.clean_decisions;
  diag_excursion_pending_ = false;
  diag_excursion_conflicts_ = 0;
}

void Solver::set_mode_variant(bool focused_vmtf, bool stable_only) {
  mode_focused_vmtf_ = focused_vmtf;
  mode_stable_only_ = stable_only;
}
void Solver::set_first_mode_phase_conflicts(std::uint64_t conflicts) {
  mode_conflicts_ = std::max<std::uint64_t>(conflicts, 1);
}
void Solver::set_rephase_kissat(bool enabled) { rephase_kissat_ = enabled; }
void Solver::set_mode_switching(bool enabled) {
  if (!enabled && diag_timing_active_) {
    diag_flush_mode_segment(std::chrono::steady_clock::now());
    diag_timing_active_ = false;
  }
  mode_switching_ = enabled;
  stable_ = false;
  if (enabled) {
    // Start focused, as CaDiCaL and Kissat do (or stable for stable only).
    stable_ = mode_stable_only_;
    vmtf_ = !stable_ && mode_focused_vmtf_;
    vmtf_search_ = vmtf_last_;
    mode_start_conflicts_ = stats_.conflicts;
    mode_start_propagations_ = stats_.propagations;
    next_rephase_at_ = stats_.conflicts + 1000;
  }
}
void Solver::decay_activities() {
  // Focused phases of mode switching do not bump VSIDS scores, so they must
  // not inflate the increment either (it would overflow).
  if (mode_switching_ && vmtf_) return;
  variable_increment_ *= 1.0 / 0.95;
  if (variable_increment_ > 1e100) {
    for (double& activity : variable_activity_) activity *= 1e-100;
    variable_increment_ *= 1e-100;
    refresh_heap_scores();
    if (synthesis_branching_) rebuild_heap();
  }
}

// The assignment below the conflict level is consistent. Target phases (in
// stable mode) and best phases keep the largest such assignment seen since
// the last rephase.
void Solver::update_target_phases() {
  const int level = decision_level();
  if (level == 0) return;
  const std::size_t consistent = static_cast<std::size_t>(trail_limits_[static_cast<std::size_t>(level - 1)]);
  const bool target = stable_ && consistent > target_assigned_;
  // Kissat snapshots both phase arrays in stable mode only; legacy mode
  // also refreshes best from focused-mode trails.
  const bool best = (!rephase_kissat_ || stable_) && consistent > best_assigned_;
  if (!target && !best) return;
  for (std::size_t i = 0; i < consistent; ++i) {
    const int literal = trail_[i];
    const std::int8_t phase = literal > 0 ? 1 : -1;
    const auto variable = static_cast<std::size_t>(abs_literal(literal) - 1);
    if (target) target_phase_[variable] = phase;
    if (best) best_phase_[variable] = phase;
  }
  if (target) target_assigned_ = consistent;
  if (best) best_assigned_ = consistent;
}

// Bounded walking local search for a Kissat 'W' rephase slot: greedily
// flip variables from the saved assignment to reduce the number of
// unsatisfied irredundant clauses, then export the result to
// saved_phase_ only on strict improvement (Kissat's walking_phase /
// save_final_minimum contract). Budget: at most `interval` flips (the
// conflicts elapsed since the last rephase) and at most 100000 flips,
// stopping early at a local minimum. Deterministic (no RNG draws):
// candidates come from unsatisfied clauses in clause order, ties keep
// the first candidate. Touches phases and stats only -- never the
// trail, watches, or any proof state.
void Solver::walking_rephase(std::uint64_t interval) {
  const std::size_t vars = static_cast<std::size_t>(variable_count_);
  if (vars == 0 || saved_phase_.size() < vars || clauses_.empty()) return;
  const std::size_t nlits = 2 * vars;
  // Irredundant universe: non-learned, non-deleted, non-native-reason
  // clauses, deduplicated per clause; tautologies dropped (always true,
  // and they would corrupt the flip-delta arithmetic).
  std::vector<std::vector<int>> uni;
  uni.reserve(clauses_.size());
  std::vector<std::uint32_t> lit_seen(nlits, 0);
  std::vector<std::int8_t> var_sign(vars, 0);
  std::uint32_t stamp = 0;
  std::vector<int> touched;
  std::vector<int> norm;
  for (std::size_t id = 0; id < clauses_.size(); ++id) {
    const Clause& clause = clauses_[id];
    if (clause.learned || clause.deleted || clause.native_reason || clause.size == 0)
      continue;
    if (++stamp == 0) {  // stamp wrap: unreachable in practice, stay correct
      std::fill(lit_seen.begin(), lit_seen.end(), 0);
      stamp = 1;
    }
    touched.clear();
    norm.clear();
    bool tautology = false;
    for (int literal : clause_span(static_cast<int>(id))) {
      const std::size_t variable = static_cast<std::size_t>(abs_literal(literal) - 1);
      const std::int8_t sign = literal > 0 ? 1 : -1;
      if (var_sign[variable] == -sign) { tautology = true; break; }
      const std::size_t index = static_cast<std::size_t>(literal_index(literal));
      if (lit_seen[index] == stamp) continue;
      if (var_sign[variable] == 0) touched.push_back(static_cast<int>(variable));
      var_sign[variable] = sign;
      lit_seen[index] = stamp;
      norm.push_back(literal);
    }
    for (int variable : touched) var_sign[static_cast<std::size_t>(variable)] = 0;
    if (!tautology && !norm.empty()) uni.push_back(norm);
  }
  if (uni.empty() || uni.size() > 0x7FFFFFFFu) return;
  const std::int32_t m = static_cast<std::int32_t>(uni.size());
  // Occurrence lists per literal over the universe.
  std::vector<std::vector<std::int32_t>> occ(nlits);
  for (std::int32_t ci = 0; ci < m; ++ci)
    for (int literal : uni[static_cast<std::size_t>(ci)])
      occ[static_cast<std::size_t>(literal_index(literal))].push_back(ci);
  // Start assignment: the saved phases (+1: variable true).
  std::vector<std::int8_t> assign(saved_phase_.begin(),
                                  saved_phase_.begin() + static_cast<std::ptrdiff_t>(vars));
  const auto lit_true = [&assign](int literal) {
    return (literal > 0) ==
           (assign[static_cast<std::size_t>(abs_literal(literal) - 1)] > 0);
  };
  std::vector<std::int32_t> sat_count(static_cast<std::size_t>(m), 0);
  std::vector<std::int32_t> unsat_list;
  std::vector<std::int32_t> unsat_pos(static_cast<std::size_t>(m), -1);
  for (std::int32_t ci = 0; ci < m; ++ci) {
    std::int32_t count = 0;
    for (int literal : uni[static_cast<std::size_t>(ci)])
      if (lit_true(literal)) ++count;
    sat_count[static_cast<std::size_t>(ci)] = count;
    if (count == 0) {
      unsat_pos[static_cast<std::size_t>(ci)] =
          static_cast<std::int32_t>(unsat_list.size());
      unsat_list.push_back(ci);
    }
  }
  const std::uint64_t initial_unsat = unsat_list.size();
  if (initial_unsat == 0) return;
  const std::uint64_t budget = std::min<std::uint64_t>(interval, 100000);
  std::vector<std::uint32_t> cand_seen(vars, 0);
  std::uint32_t cand_stamp = 0;
  std::vector<int> candidates;
  std::uint64_t flips = 0;
  while (!unsat_list.empty() && flips < budget) {
    candidates.clear();
    if (++cand_stamp == 0) {
      std::fill(cand_seen.begin(), cand_seen.end(), 0);
      cand_stamp = 1;
    }
    for (std::int32_t ci : unsat_list)
      for (int literal : uni[static_cast<std::size_t>(ci)]) {
        const int variable = abs_literal(literal) - 1;
        if (cand_seen[static_cast<std::size_t>(variable)] != cand_stamp) {
          cand_seen[static_cast<std::size_t>(variable)] = cand_stamp;
          candidates.push_back(variable);
        }
      }
    if (candidates.empty()) break;
    int best_variable = -1;
    long long best_delta = 0;
    for (int variable : candidates) {
      const bool positive = assign[static_cast<std::size_t>(variable)] > 0;
      const int becomes_true = positive ? -(variable + 1) : variable + 1;
      const int becomes_false = positive ? variable + 1 : -(variable + 1);
      long long delta = 0;
      for (std::int32_t ci : occ[static_cast<std::size_t>(literal_index(becomes_true))])
        if (sat_count[static_cast<std::size_t>(ci)] == 0) --delta;
      for (std::int32_t ci : occ[static_cast<std::size_t>(literal_index(becomes_false))])
        if (sat_count[static_cast<std::size_t>(ci)] == 1) ++delta;
      if (best_variable < 0 || delta < best_delta) {
        best_delta = delta;
        best_variable = variable;
      }
    }
    if (best_variable < 0 || best_delta >= 0) break;  // local minimum
    const bool positive = assign[static_cast<std::size_t>(best_variable)] > 0;
    const int becomes_true = positive ? -(best_variable + 1) : best_variable + 1;
    const int becomes_false = positive ? best_variable + 1 : -(best_variable + 1);
    for (std::int32_t ci : occ[static_cast<std::size_t>(literal_index(becomes_true))]) {
      std::int32_t& count = sat_count[static_cast<std::size_t>(ci)];
      if (count == 0) {  // leaves the unsatisfied set (swap-remove)
        const std::int32_t at = unsat_pos[static_cast<std::size_t>(ci)];
        const std::int32_t last = unsat_list.back();
        unsat_list[static_cast<std::size_t>(at)] = last;
        unsat_pos[static_cast<std::size_t>(last)] = at;
        unsat_list.pop_back();
        unsat_pos[static_cast<std::size_t>(ci)] = -1;
      }
      ++count;
    }
    for (std::int32_t ci : occ[static_cast<std::size_t>(literal_index(becomes_false))]) {
      std::int32_t& count = sat_count[static_cast<std::size_t>(ci)];
      if (--count == 0) {
        unsat_pos[static_cast<std::size_t>(ci)] =
            static_cast<std::int32_t>(unsat_list.size());
        unsat_list.push_back(ci);
      }
    }
    assign[static_cast<std::size_t>(best_variable)] = positive ? -1 : 1;
    ++flips;
  }
  stats_.walk_flips += flips;
  if (unsat_list.size() < initial_unsat) {
    std::copy(assign.begin(), assign.end(), saved_phase_.begin());
    ++stats_.walk_improved;
  }
}

// At a restart: switch between focused and stable mode when the phase is
// over, and rephase when due.
void Solver::maybe_switch_mode_or_rephase(int assumption_level) {
  const std::uint64_t conflicts = stats_.conflicts - mode_start_conflicts_;
  const std::uint64_t ticks = stats_.propagations - mode_start_propagations_;
  if (!mode_stable_only_ &&
      (mode_ticks_ == 0 ? conflicts >= mode_conflicts_ : ticks >= mode_ticks_)) {
    if (mode_ticks_ == 0) mode_ticks_ = std::max<std::uint64_t>(1, ticks);
    else if (stable_) mode_ticks_ *= 2;
    // Diagnostics: charge elapsed segment to the outgoing mode; the
    // cancel/rephase work below is charged to the incoming mode.
    diag_flush_mode_segment(std::chrono::steady_clock::now());
    cancel_until(assumption_level);
    stable_ = !stable_;
    vmtf_ = !stable_ && mode_focused_vmtf_;
    vmtf_search_ = vmtf_last_;  // the queue was not maintained under VSIDS
    target_assigned_ = 0;
    stable_luby_index_ = 1;
    stable_restart_interval_ = 1024;
    conflicts_since_restart_ = 0;
    mode_start_conflicts_ = stats_.conflicts;
    mode_start_propagations_ = stats_.propagations;
    ++stats_.mode_switches;
  }
  // Kissat rephasing fires in stable mode only; an overdue limit
  // waits for the first stable restart (the mode-switch block above may
  // have just entered stable mode in this same call).
  if (stats_.conflicts >= next_rephase_at_ && (!rephase_kissat_ || stable_)) {
    ++rephase_count_;
    const std::int8_t original = initial_polarity_ == InitialPolarity::Positive ? 1 : -1;
    if (rephase_kissat_) {
      // Kissat cadence (rephase.c reset_phases, kimits NLOG3N): the
      // interval after fire k is 1000*k*log10(k+9)^3 conflicts with k the
      // rephased count after increment, truncated to uint64 exactly like
      // Kissat's `uint64_t DELTA; DELTA *= SCALING`. The initial +1000 in
      // set_mode_switching matches Kissat's rephaseinit. Saturating adds
      // keep huge counts from wrapping the schedule.
      const double scaling = static_cast<double>(rephase_count_) *
          std::pow(std::log10(static_cast<double>(rephase_count_) + 9.0), 3.0);
      const double delta = 1000.0 * scaling;
      const std::uint64_t interval =
          delta >= 1.8e19 ? std::numeric_limits<std::uint64_t>::max()
                          : static_cast<std::uint64_t>(delta);
      next_rephase_at_ =
          interval > std::numeric_limits<std::uint64_t>::max() - stats_.conflicts
              ? std::numeric_limits<std::uint64_t>::max()
              : stats_.conflicts + interval;
      // Flush before firing (Kissat backtrack_propagate_and_flush_trail):
      // no restart-reused decision made under the old phases survives.
      // assumption_level is 0 without assumptions.
      cancel_until(assumption_level);
      char type = 'B';
      switch ((rephase_count_ - 1) % 6) {  // B, W, I, B, W, O
        case 0:
        case 3:  // best: partial overwrite, as Kissat rephase_best
          type = 'B';
          for (std::size_t v = 0; v < best_phase_.size(); ++v)
            if (best_phase_[v]) saved_phase_[v] = best_phase_[v];
          break;
        case 1:
        case 4:  // walking local search
          type = 'W';
          walking_rephase(interval);
          break;
        case 2:  // inverted
          type = 'I';
          std::fill(saved_phase_.begin(), saved_phase_.end(),
                    static_cast<std::int8_t>(-original));
          break;
        default:  // original
          type = 'O';
          std::fill(saved_phase_.begin(), saved_phase_.end(), original);
          break;
      }
      target_phase_ = saved_phase_;
      target_assigned_ = 0;                // every rephase (Kissat)
      if (type == 'B') best_assigned_ = 0;  // best survives W/I/O (Kissat)
    } else {
      next_rephase_at_ = stats_.conflicts + 1000 * (rephase_count_ + 1);
      switch (rephase_count_ % 4) {
        case 1: case 3:  // best
          for (std::size_t v = 0; v < best_phase_.size(); ++v)
            if (best_phase_[v]) saved_phase_[v] = best_phase_[v];
          break;
        case 2:  // original
          std::fill(saved_phase_.begin(), saved_phase_.end(), original);
          break;
        default:  // inverted
          std::fill(saved_phase_.begin(), saved_phase_.end(), static_cast<std::int8_t>(-original));
          break;
      }
      target_phase_ = saved_phase_;
      target_assigned_ = 0;
      best_assigned_ = 0;
    }
    ++stats_.rephases;
  }
}

void Solver::analyze(int conflict_clause, std::vector<int>& learned_clause,
                     int& backtrack_level, int& lbd) {
  learned_clause.clear();
  if (lrup_enabled_) lrup_binary_reasons_.clear();
  learned_clause.push_back(0); // asserting literal is filled at the end
  int paths_at_current_level = 0;
  int pivot = 0;
  int trail_index = static_cast<int>(trail_.size()) - 1;
  int clause_id = conflict_clause;
  std::vector<int>& touched = analyze_touched_;
  touched.clear();
  // SD0 Tier 2 (round2-04 s2): full-trail and original-conflict-clause
  // role counts at analyze() entry. Observational only (guarded by the
  // census flag; no solver state is touched).
  if (census_enabled_) {
    std::uint64_t* trail_fields[3] = {&stats_.sd0_trail_n_struct, &stats_.sd0_trail_n_sim,
                                      &stats_.sd0_trail_n_other};
    std::uint64_t* conf_fields[3] = {&stats_.sd0_conf_n_struct, &stats_.sd0_conf_n_sim,
                                     &stats_.sd0_conf_n_other};
    for (int lit : trail_) ++*trail_fields[sd0_role_class(variable_scope_, abs_literal(lit) - 1)];
    for (int lit : clause_span(conflict_clause))
      ++*conf_fields[sd0_role_class(variable_scope_, abs_literal(lit) - 1)];
  }
  const int current_level = decision_level();
  // Locals, as in propagate: stores to the uint8_t seen marks may alias any
  // object. Nothing here resizes these arrays.
  std::uint8_t* const seen = seen_.data();
  const VarInfo* const info = var_info_.data();
  const int* const trail = trail_.data();
  const bool bump = !vmtf_ && !inprocessing_active_;
  const bool mark_used =
      reduce_policy_ == ReducePolicy::Cadical || reduce_policy_ == ReducePolicy::Kissat;
  const auto clear_seen = [&] {
    for (int variable : touched) seen[variable] = 0;
  };

  do {
    if (mark_used) bump_reason_clause(clause_id);
    const Clause& clause = clauses_[static_cast<std::size_t>(clause_id)];
    const int* const literals = literal_arena_.data() + clause.offset;
    const std::uint32_t size = clause.size;
    const int pivot_variable_skip = pivot != 0 ? abs_literal(pivot) - 1 : -1;
    for (std::uint32_t i = 0; i < size; ++i) {
      const int literal = literals[i];
      const int variable = abs_literal(literal) - 1;
      if (variable == pivot_variable_skip || seen[variable]) continue;
      const int level = info[variable].level;
      if (level == 0) continue;
      seen[variable] = 1;
      touched.push_back(variable);
      if (bump) bump_variable(variable);
      if (level == current_level) {
        ++paths_at_current_level;
      } else {
        learned_clause.push_back(literal);
      }
    }

    while (trail_index >= 0 && !seen[abs_literal(trail[trail_index]) - 1]) --trail_index;
    if (trail_index < 0) {
      clear_seen();
      throw std::logic_error("CDCL conflict analysis exhausted the trail");
    }
    pivot = trail[trail_index--];
    const int pivot_variable = abs_literal(pivot) - 1;
    seen[pivot_variable] = 0;
    --paths_at_current_level;
    clause_id = info[pivot_variable].reason;
    if (paths_at_current_level > 0 && clause_id < 0) {
      clear_seen();
      throw std::logic_error("multiple decision variables at one CDCL level");
    }
  } while (paths_at_current_level > 0);

  learned_clause[0] = -pivot;
  clear_seen();

  stats_.learned_literals_before_minimization += learned_clause.size();
  // Kissat/CaDiCaL order: recursive minimization, then shrinking (which may
  // rely on minimization's redundancy marks), then binary strengthening,
  // whose LRUP hints assume the literals they rely on stay in the clause.
  if (clause_minimization_) minimize_learned_clause(learned_clause);
  if (clause_shrinking_) shrink_learned_clause(learned_clause);
  if (clause_minimization_) strengthen_learned_clause_binary(learned_clause);
  recompute_learned_quality(learned_clause, backtrack_level, lbd);
  if ((vmtf_ || reason_bumping_) && !inprocessing_active_) bump_analyzed(learned_clause);
}

// All-UIP shrinking (Feng & Bacchus, SAT 2020), conservative form. For each
// decision level below the conflict level with two or more literals in the
// clause, walk that level's trail segment backwards, resolving marked literals
// with their reasons until one open literal remains: the level's UIP. The
// level's literals are then replaced by the UIP's negation, provided every
// lower-level antecedent met on the way is implied by what remains: in the
// clause, removed from it by an earlier level's shrink or by minimization, or
// proven redundant by this conflict's minimization. The result follows from
// the clause by resolution, and the LRUP trace, which walks reasons back to
// the clause, justifies it unchanged.
void Solver::shrink_learned_clause(std::vector<int>& learned_clause) {
  if (learned_clause.size() <= 2) return;
  constexpr std::uint8_t kInClause = 1;
  constexpr std::uint8_t kOpen = 2;
  shrink_levels_.clear();
  shrink_variables_.clear();
  // Minimization ran this conflict: its removed literals and its proven
  // redundancy marks (epoch + 1) are implied by the clause.
  const bool minimized = clause_minimization_;
  const std::uint32_t removable = minimize_epoch_ + 1;
  if (minimized) {
    for (int variable : minimize_removed_) {
      shrink_mark_[static_cast<std::size_t>(variable)] = kInClause;
      shrink_variables_.push_back(variable);
    }
  }
  for (std::size_t i = 1; i < learned_clause.size(); ++i) {
    const int variable = abs_literal(learned_clause[i]) - 1;
    shrink_mark_[static_cast<std::size_t>(variable)] = kInClause;
    shrink_variables_.push_back(variable);
    shrink_levels_.emplace_back(var_info_[static_cast<std::size_t>(variable)].level, static_cast<int>(i));
  }
  std::sort(shrink_levels_.begin(), shrink_levels_.end());
  std::size_t removed = 0;
  for (std::size_t begin = 0; begin < shrink_levels_.size();) {
    const int level = shrink_levels_[begin].first;
    std::size_t end = begin + 1;
    while (end < shrink_levels_.size() && shrink_levels_[end].first == level) ++end;
    const std::size_t count = end - begin;
    if (count >= 2 && level > 0 && level < decision_level()) {
      shrink_marked_.clear();
      for (std::size_t j = begin; j < end; ++j) {
        const int variable = abs_literal(learned_clause[static_cast<std::size_t>(shrink_levels_[j].second)]) - 1;
        shrink_mark_[static_cast<std::size_t>(variable)] |= kOpen;
        shrink_marked_.push_back(variable);
      }
      std::size_t open = count;
      const int first = trail_limits_[static_cast<std::size_t>(level - 1)];
      int uip = 0;
      bool ok = true;
      for (int index = trail_limits_[static_cast<std::size_t>(level)] - 1; index >= first; --index) {
        const int literal = trail_[static_cast<std::size_t>(index)];
        const int variable = abs_literal(literal) - 1;
        if (!(shrink_mark_[static_cast<std::size_t>(variable)] & kOpen)) continue;
        if (open == 1) {
          uip = literal;
          break;
        }
        const int reason = var_info_[static_cast<std::size_t>(variable)].reason;
        if (reason < 0 || clauses_[static_cast<std::size_t>(reason)].deleted) {
          ok = false;
          break;
        }
        for (int antecedent : clause_span(reason)) {
          const int dependency = abs_literal(antecedent) - 1;
          const std::size_t d = static_cast<std::size_t>(dependency);
          if (dependency == variable || var_info_[d].level == 0) continue;
          if (var_info_[d].level == level) {
            if (!(shrink_mark_[d] & kOpen)) {
              shrink_mark_[d] |= kOpen;
              shrink_marked_.push_back(dependency);
              ++open;
            }
          } else if (!(shrink_mark_[d] & kInClause) &&
                     !(minimized && minimize_visit_[d] == removable)) {
            ok = false;
            break;
          }
        }
        if (!ok) break;
        --open;
      }
      for (int variable : shrink_marked_)
        shrink_mark_[static_cast<std::size_t>(variable)] &= static_cast<std::uint8_t>(~kOpen);
      if (ok && uip != 0) {
        learned_clause[static_cast<std::size_t>(shrink_levels_[begin].second)] = -uip;
        for (std::size_t j = begin + 1; j < end; ++j)
          learned_clause[static_cast<std::size_t>(shrink_levels_[j].second)] = 0;
        const int uip_variable = abs_literal(uip) - 1;
        if (!(shrink_mark_[static_cast<std::size_t>(uip_variable)] & kInClause)) {
          shrink_mark_[static_cast<std::size_t>(uip_variable)] = kInClause;
          shrink_variables_.push_back(uip_variable);
          bump_variable(uip_variable);  // as CaDiCaL: the UIP joins the analyzed set
        }
        removed += count - 1;
      }
    }
    begin = end;
  }
  for (int variable : shrink_variables_) shrink_mark_[static_cast<std::size_t>(variable)] = 0;
  if (removed == 0) return;
  learned_clause.erase(std::remove(learned_clause.begin() + 1, learned_clause.end(), 0),
                       learned_clause.end());
  stats_.learned_literals_shrunk += removed;
}

// Recursive minimization (Sorensson/Biere), iterative so deep implication
// chains cannot overflow the native stack. A literal is redundant when every
// antecedent in its reason is in the clause or recursively redundant.
//
// Soundness of the shared cache: reasons point strictly backwards on the
// trail, so the dependency graph is acyclic, and clause literals removed
// earlier may still count as present (MiniSat semantics). Hence "removable"
// and "failed" marks are valid for the whole conflict, not one candidate.
//
// Pruning: a non-member u can be redundant only if the level of u also occurs
// in the clause; otherwise its derivation needs that level's decision, which
// is absent. The exact test (level_seen_ stamp for this conflict) has no
// false negatives and no false positives; the legacy 32-bit abstraction
// (level & 31) also has no false negatives, but saturates once the clause
// spans ~32 levels and then never prunes.
bool Solver::literal_redundant(int root, std::uint32_t abstract_levels,
                               std::uint32_t level_stamp, bool exact_levels,
                               std::uint64_t& scans_left) {
  const std::uint32_t failed = minimize_epoch_;
  const std::uint32_t removable = minimize_epoch_ + 1;
  minimize_stack_.clear();
  minimize_visited_.clear();
  minimize_stack_.push_back(root);
  while (!minimize_stack_.empty()) {
    if (scans_left == 0) {
      // Budget abort: unproven optimistic marks are cleared exactly as on
      // failure, but nothing is marked failed -- the verdict is unknown.
      for (int visited : minimize_visited_)
        minimize_visit_[static_cast<std::size_t>(visited)] = 0;
      return false;
    }
    --scans_left;  // charge per pop
    const int variable = minimize_stack_.back();
    minimize_stack_.pop_back();
    const int reason = var_info_[static_cast<std::size_t>(variable)].reason;
    const Clause& clause = clauses_[static_cast<std::size_t>(reason)];
    const int* const literals = literal_arena_.data() + clause.offset;
    // Held in a local: the uint32_t mark stores below could alias clause.size.
    const std::uint32_t size = clause.size;
    for (std::uint32_t i = 0; i < size; ++i) {
      if (scans_left == 0) {
        for (int visited : minimize_visited_)
          minimize_visit_[static_cast<std::size_t>(visited)] = 0;
        return false;  // budget abort: keep the literal, mark nothing failed
      }
      --scans_left;  // charge per dependency literal
      const int dependency = abs_literal(literals[i]) - 1;
      const std::size_t d = static_cast<std::size_t>(dependency);
      const VarInfo dependency_info = var_info_[d];
      if (dependency == variable || dependency_info.level == 0) continue;
      if (minimize_membership_[d]) continue;
      std::uint32_t& mark = minimize_visit_[d];
      if (mark == removable) continue;
      const int dependency_reason = dependency_info.reason;
      // The level test runs before the deleted flag, whose clause
      // descriptor is often a cache miss on big formulas: the exact stamp
      // array is indexed by decision level (a few entries in cache), and
      // the mask needs no memory at all. All four tests are side-effect
      // free, so the order changes nothing. The bounds check makes a level
      // past the array (hence absent from the clause) prune instead of
      // reading out of bounds.
      const bool level_absent =
          exact_levels
              ? (static_cast<std::size_t>(dependency_info.level) >=
                     level_seen_.size() ||
                 level_seen_[static_cast<std::size_t>(dependency_info.level)] !=
                     level_stamp)
              : (((1U << (dependency_info.level & 31)) & abstract_levels) == 0);
      if (mark == failed || dependency_reason < 0 || level_absent ||
          clauses_[static_cast<std::size_t>(dependency_reason)].deleted) {
        // Optimistic marks from this search are unproven: clear them and
        // keep only the definite failure.
        for (int visited : minimize_visited_)
          minimize_visit_[static_cast<std::size_t>(visited)] = 0;
        mark = failed;
        return false;
      }
      mark = removable; // optimistic; proven once the stack drains
      minimize_visited_.push_back(dependency);
      minimize_stack_.push_back(dependency);
    }
  }
  return true;
}

void Solver::minimize_learned_clause(std::vector<int>& learned_clause) {
  const ElapsedTimer timing(phase_timing_ ? &stats_.minimize_ns : nullptr);
  minimize_removed_.clear();
  if (learned_clause.size() <= 1) return;
  if (minimize_epoch_ >= std::numeric_limits<std::uint32_t>::max() - 2) {
    std::fill(minimize_visit_.begin(), minimize_visit_.end(), 0);
    minimize_epoch_ = 0;
  }
  minimize_epoch_ += 2;
  const DwarfToggles& toggles = dwarf_toggles();
  std::uint32_t abstract_levels = 0;
  std::uint32_t level_stamp = 0;
  if (toggles.exact_levels) {
    // Exact level set for this conflict in the shared stamp array (same
    // overflow pattern as recompute_learned_quality): fresh stamp, grow
    // safely to trail depth. level_seen_ is already sized by variable
    // count, so the resize only fires if that invariant ever changes.
    if (++level_stamp_ == 0) {
      std::fill(level_seen_.begin(), level_seen_.end(), 0);
      level_stamp_ = 1;
    }
    level_stamp = level_stamp_;
    const std::size_t needed = static_cast<std::size_t>(decision_level()) + 1;
    if (level_seen_.size() < needed) level_seen_.resize(needed, 0);
  }
  for (int lit : learned_clause) {
    const std::size_t variable = static_cast<std::size_t>(abs_literal(lit) - 1);
    minimize_membership_[variable] = lit;
    const int level = var_info_[variable].level;
    if (toggles.exact_levels) {
      if (level > 0 && static_cast<std::size_t>(level) < level_seen_.size())
        level_seen_[static_cast<std::size_t>(level)] = level_stamp;
    } else {
      abstract_levels |= 1U << (level & 31);
    }
  }
  // Recursive-minimization work budget for this conflict: once spent,
  // remaining literals are kept and no further candidates are tried.
  const std::uint64_t budget = 4096 + 32 * static_cast<std::uint64_t>(learned_clause.size());
  std::uint64_t scans_left = budget;
  std::size_t write = 1;
  const auto try_literal = [&](int lit) {
    if (scans_left == 0) {  // budget spent: keep the remaining literals
      learned_clause[write++] = lit;
      return;
    }
    const int variable = abs_literal(lit) - 1;
    const int reason = var_info_[static_cast<std::size_t>(variable)].reason;
    if (reason >= 0 && !clauses_[static_cast<std::size_t>(reason)].deleted &&
        literal_redundant(variable, abstract_levels, level_stamp,
                          toggles.exact_levels, scans_left)) {
      minimize_removed_.push_back(variable);
      ++stats_.learned_literals_removed;
      return;
    }
    learned_clause[write++] = lit;
  };
  if (toggles.cheap_first) {
    // Cheap-first: snapshot the candidates bucketed by reason size
    // ascending (binary reasons first, then ternary, ...; size >= 8 and
    // no/deleted reasons share the last bucket -- those fail the reason
    // test in try_literal before any scan is charged, so their position
    // only affects survivor order). Counting sort, stable within a
    // bucket. The snapshot is required: permuted attempts cannot compact
    // in place without overwriting unvisited literals. Membership above
    // is built from the original clause, so attempt order cannot change
    // any verdict's soundness, only which candidates the budget reaches.
    constexpr std::size_t kBuckets = 9;  // reason sizes 0..7, and >= 8/none
    const auto reason_bucket = [&](int lit) {
      const int reason =
          var_info_[static_cast<std::size_t>(abs_literal(lit) - 1)].reason;
      if (reason < 0 || clauses_[static_cast<std::size_t>(reason)].deleted)
        return kBuckets - 1;
      const std::uint32_t size = clauses_[static_cast<std::size_t>(reason)].size;
      return size >= kBuckets - 1 ? kBuckets - 1 : static_cast<std::size_t>(size);
    };
    std::array<std::size_t, kBuckets> offsets{};
    for (std::size_t i = 1; i < learned_clause.size(); ++i)
      ++offsets[reason_bucket(learned_clause[i])];
    std::size_t running = 0;
    for (std::size_t& offset : offsets) {
      const std::size_t count = offset;
      offset = running;
      running += count;
    }
    minimize_order_.resize(learned_clause.size() - 1);
    for (std::size_t i = 1; i < learned_clause.size(); ++i) {
      const int lit = learned_clause[i];
      minimize_order_[offsets[reason_bucket(lit)]++] = lit;
    }
    for (int lit : minimize_order_) try_literal(lit);
  } else {
    for (std::size_t i = 1; i < learned_clause.size(); ++i)
      try_literal(learned_clause[i]);
  }
  stats_.dwarf_scans += budget - scans_left;
  learned_clause.resize(write);
  for (int variable : minimize_removed_)
    minimize_membership_[static_cast<std::size_t>(variable)] = 0;
  for (int lit : learned_clause)
    minimize_membership_[static_cast<std::size_t>(abs_literal(lit) - 1)] = 0;
}

// Binary strengthening: (l v y v R) and (-l v y) resolve to (y v R).
void Solver::strengthen_learned_clause_binary(std::vector<int>& learned_clause) {
  if (learned_clause.size() <= 1) return;
  const BinaryStrengtheningLimits& limits = binary_strengthening_;
  if (learned_clause.size() > limits.max_size) return;
  if (limits.max_lbd != BinaryStrengtheningLimits{}.max_lbd) {
    // Glue of the clause as it stands, stopping once it exceeds the limit.
    if (++level_stamp_ == 0) {
      std::fill(level_seen_.begin(), level_seen_.end(), 0);
      level_stamp_ = 1;
    }
    std::uint32_t glue = 0;
    for (int lit : learned_clause) {
      const int level = var_info_[static_cast<std::size_t>(abs_literal(lit) - 1)].level;
      if (level <= 0) continue;
      if (static_cast<std::size_t>(level) >= level_seen_.size())
        level_seen_.resize(static_cast<std::size_t>(level) + 1, 0);
      if (level_seen_[static_cast<std::size_t>(level)] == level_stamp_) continue;
      level_seen_[static_cast<std::size_t>(level)] = level_stamp_;
      if (++glue > limits.max_lbd) return;
    }
  }
  std::uint64_t scans_left = limits.max_scans;
  // Membership is tested once per binary implication of every clause literal:
  // on binary-heavy formulas over ten thousand tests per conflict. A byte per
  // signed literal makes each test one load with no index arithmetic. Same
  // test as a variable-indexed literal array: same first match and result.
  std::uint8_t* const marks = literal_marks_.data() + variable_count_;
  for (int lit : learned_clause) marks[lit] = 1;
  std::size_t write = 1;
  for (std::size_t i = 1; i < learned_clause.size(); ++i) {
    const int lit = learned_clause[i];
    if (scans_left == 0) {  // budget spent: keep the remaining literals
      learned_clause[write++] = lit;
      continue;
    }
    const auto binary = binary_list(static_cast<std::size_t>(literal_index(lit)));
    const BinaryImplication* const begin = binary.data();
    const std::uint64_t available = std::min<std::uint64_t>(binary.size(), scans_left);
    const BinaryImplication* const end = begin + available;
    const BinaryImplication* match = begin;
    while (match != end && !marks[match->implied]) ++match;
    // A match ends the scan after its own entry; no match spends them all.
    scans_left -= match != end ? static_cast<std::uint64_t>(match - begin) + 1 : available;
    if (match != end) {
      if (lrup_enabled_) lrup_binary_reasons_.emplace_back(lit, match->reason);
      marks[lit] = 0;
      ++stats_.learned_literals_removed;
    } else {
      learned_clause[write++] = lit;
    }
  }
  learned_clause.resize(write);
  for (int lit : learned_clause) marks[lit] = 0;
}

void Solver::recompute_learned_quality(std::vector<int>& learned_clause,
                                       int& backtrack_level, int& lbd) {
  backtrack_level = 0;
  std::size_t best = 1;
  if (++level_stamp_ == 0) {
    std::fill(level_seen_.begin(), level_seen_.end(), 0);
    level_stamp_ = 1;
  }
  lbd = 0;
  // Read each variable's level once for both glue and backjump selection.
  for (std::size_t i = 0; i < learned_clause.size(); ++i) {
    const int level = var_info_[abs_literal(learned_clause[i]) - 1].level;
    if (i != 0 && level > backtrack_level) {
      backtrack_level = level;
      best = i;
    }
    if (level > 0) {
      if (static_cast<std::size_t>(level) >= level_seen_.size())
        level_seen_.resize(static_cast<std::size_t>(level) + 1, 0);
      if (level_seen_[static_cast<std::size_t>(level)] != level_stamp_) {
        level_seen_[static_cast<std::size_t>(level)] = level_stamp_;
        ++lbd;
      }
    }
  }
  if (best != 1) std::swap(learned_clause[1], learned_clause[best]);
}

int Solver::pick_branch_variable() {
  if (sob_arm_ != 0) return sob_pick_branch_variable();  // SOB scratch A/B
  if (vmtf_) return vmtf_next_unassigned();
  // Lazy heap: fronts are removed as they are examined; assigned entries
  // stay in the heap until a pick discards them.
  while (!heap_storage_.empty()) {
    const int variable = heap_storage_.front().variable;
    remove_heap_entry(variable);
    if (variable_value(variable) == 0 &&
        variable_active_[static_cast<std::size_t>(variable)])
      return variable;
  }
  for (int variable = 0; variable < variable_count_; ++variable)
    if (variable_value(variable) == 0 && variable_active_[static_cast<std::size_t>(variable)])
      return variable;
  return -1;
}

void Solver::maybe_reorder_variables() {
  if (variable_reorder_ == VariableReorder::Off) return;
  const bool root_units = variable_reorder_ == VariableReorder::RootUnits;
  if (root_units ? (decision_level() != 0 || trail_.size() <= reordered_root_units_)
                 : (stats_.conflicts < next_reorder_at_)) return;
  if (decision_level() == 0) reordered_root_units_ = trail_.size();
  next_reorder_at_ = stats_.conflicts + 1024;

  std::vector<double>& scores = reorder_scores_;
  scores.assign(static_cast<std::size_t>(variable_count_), 0.0);
  for (std::size_t id = 0; id < clauses_.size(); ++id) {
    const auto& clause = clauses_[id];
    if (clause.deleted || clause.learned || clause.size < 2) continue;
    const auto literals = clause_span(static_cast<int>(id));
    int open = 0;
    for (int lit : literals) {
      const int value = fast_value(lit);
      if (value > 0) { open = 0; break; }
      open += value == 0;
    }
    if (open == 0 || open > 24) continue;
    const double weight = 1u << (24 - open);
    for (int lit : literals) scores[abs_literal(lit) - 1] += weight;
  }
  if (vmtf_) {
    std::vector<int> ordered;
    for (int variable = 0; variable < variable_count_; ++variable)
      if (variable_active_[variable] && scores[variable] > 0) ordered.push_back(variable);
    std::sort(ordered.begin(), ordered.end(), [&](int a, int b) {
      if (scores[a] != scores[b]) return scores[a] < scores[b];
      return vmtf_stamp_[a] < vmtf_stamp_[b];
    });
    for (int variable : ordered) {
      if (variable != vmtf_last_) {
        vmtf_dequeue(variable);
        vmtf_enqueue(variable);
      }
    }
    vmtf_search_ = vmtf_last_;
  } else if (!scores.empty()) {
    const double maximum = *std::max_element(scores.begin(), scores.end());
    if (maximum == 0) return;
    const double scale = variable_increment_ / maximum;
    for (int v = 0; v < variable_count_; ++v)
      if (variable_active_[v]) variable_activity_[v] += scores[v] * scale;
    rebuild_heap();
  }
}

namespace {
constexpr std::uint8_t kMaxClauseUsed = 31;  // CaDiCaL's max_used

// Reduction only needs the set of discarded clauses. A total ordering keeps
// that set deterministic. Preserve the serialized deletion order for proofs.
template <class Candidate, class Compare>
void select_for_deletion(std::vector<Candidate>& candidates, std::size_t count,
                         bool logging, Compare worse) {
  if (count == 0) return;
  const auto middle = candidates.begin() + count;
  if (middle != candidates.end())
    std::nth_element(candidates.begin(), middle, candidates.end(), worse);
  if (logging) std::sort(candidates.begin(), middle, worse);
}
}

// CaDiCaL's bump_clause: a learned clause met in conflict analysis is marked
// used, and its glue is recomputed (the literals are all assigned here).
void Solver::bump_reason_clause(int clause_id) {
  Clause& clause = clauses_[static_cast<std::size_t>(clause_id)];
  if (!clause.learned || clause.size <= 2) return;
  clause.used = kMaxClauseUsed;
  if (clause.lbd <= 1) return;
  if (++level_stamp_ == 0) {
    std::fill(level_seen_.begin(), level_seen_.end(), 0);
    level_stamp_ = 1;
  }
  int glue = 0;
  const int* literals = literal_arena_.data() + clause.offset;
  for (std::uint32_t i = 0; i < clause.size; ++i) {
    const int level = var_info_[static_cast<std::size_t>(abs_literal(literals[i]) - 1)].level;
    if (level <= 0) continue;
    if (static_cast<std::size_t>(level) >= level_seen_.size())
      level_seen_.resize(static_cast<std::size_t>(level) + 1, 0);
    if (level_seen_[static_cast<std::size_t>(level)] != level_stamp_) {
      level_seen_[static_cast<std::size_t>(level)] = level_stamp_;
      ++glue;
    }
  }
  if (glue == 0) glue = 1;
  if (glue < clause.lbd) {
    clause.lbd = glue;
    ++stats_.learned_lbd_updates;
  }
}

void Solver::reduce_database_cadical(const std::vector<std::uint8_t>& locked) {
  // Clause IDs follow learning order, including after compaction.
  std::vector<int> candidates;
  candidates.reserve(live_long_learned_.size());
  for (int id : live_long_learned_) {
    if (locked[static_cast<std::size_t>(id)]) continue;
    Clause& clause = clauses_[static_cast<std::size_t>(id)];
    const std::uint8_t used = clause.used;
    if (used) --clause.used;
    if (clause.lbd <= 2 && used) continue;
    if (clause.lbd <= 6 && used >= kMaxClauseUsed - 1) continue;
    candidates.push_back(id);
  }
  const auto worse = [&](int a, int b) {
    const Clause& c = clauses_[static_cast<std::size_t>(a)];
    const Clause& d = clauses_[static_cast<std::size_t>(b)];
    if (c.lbd != d.lbd) return c.lbd > d.lbd;
    if (c.size != d.size) return c.size > d.size;
    return a < b;
  };
  const bool kissat = reduce_policy_ == ReducePolicy::Kissat;
  const double percent =
      kissat ? 90.0 - 40.0 / std::log10(static_cast<double>(reduce_round_ + 1) + 9.0) : 75.0;
  const std::size_t remove_count =
      static_cast<std::size_t>(static_cast<double>(candidates.size()) * percent / 100.0);
  select_for_deletion(candidates, remove_count, proof_enabled_ || lrup_enabled_, worse);
  for (std::size_t i = 0; i < remove_count; ++i) {
    const int id = candidates[i];
    if (proof_enabled_) {
      const ElapsedTimer timing(proof_timing_ ? &stats_.proof_record_ns : nullptr);
      proof_steps_.push_back({copy_clause_literals(id), true});
      ++proof_deletions_;
    }
    if (lrup_enabled_) record_lrup_deletion(id);
    mark_clause_deleted(id);
    ++dead_clause_count_;
    dead_literal_count_ += clauses_[static_cast<std::size_t>(id)].size;
    --active_clause_count_;
    ++stats_.deleted;
  }
  live_long_learned_.erase(std::remove_if(live_long_learned_.begin(), live_long_learned_.end(),
      [&](int id) { return clauses_[static_cast<std::size_t>(id)].deleted; }),
      live_long_learned_.end());
  if (remove_count != 0) maybe_garbage_collect();
  ++reduce_round_;
  learned_since_reduce_ = 0;
  // CaDiCaL reduceopt=1: 25 * sqrt(conflicts), scaled up by log10(n / 1e4)
  // when there are more than 1e5 irredundant clauses.
  double delta = 25.0 * std::max(1.0, std::sqrt(static_cast<double>(stats_.conflicts)));
  const double irredundant = static_cast<double>(active_clause_count_) -
                             static_cast<double>(live_long_learned_.size());
  if (irredundant > 1e5) delta *= std::log10(irredundant / 1e4);
  // Kissat-like: 1000 * sqrt(reductions + 1), as benchmarked (2026-12-04).
  if (kissat) delta = 1000.0 * std::sqrt(static_cast<double>(reduce_round_ + 1));
  next_reduce_at_ = static_cast<std::uint64_t>(std::max(1.0, delta));
}

void Solver::reduce_database() {
  const ElapsedTimer timing(phase_timing_ ? &stats_.reduce_database_ns : nullptr,
                             proof_timing_ ? &stats_.proof_record_ns : nullptr);
  struct Candidate { int clause; int tier; double quality; double recent_activity; };
  std::vector<Candidate> candidates;
  std::vector<std::uint8_t> locked(clauses_.size(), 0);
  // Only assigned variables have reasons (cancel_until resets them), so the
  // trail lists every locked clause without a scan over all variables.
  for (int literal : trail_) {
    const int reason = var_info_[static_cast<std::size_t>(abs_literal(literal) - 1)].reason;
    if (reason >= 0 && static_cast<std::size_t>(reason) < locked.size())
      locked[static_cast<std::size_t>(reason)] = 1;
  }
  if (reduce_policy_ == ReducePolicy::Cadical || reduce_policy_ == ReducePolicy::Kissat) {
    reduce_database_cadical(locked);
    return;
  }
  if (reduce_policy_ == ReducePolicy::Scope) {
    if (structural_metadata_.size() < clauses_.size()) structural_metadata_.resize(clauses_.size());
    for (int id : live_long_learned_) {
      if (structural_metadata_[static_cast<std::size_t>(id)].role_kinds == 0)
        compute_clause_metadata(id);
    }
  }
  // Exponential decay gives recent propagation activity a stronger signal
  // than lifetime usage while retaining a small amount of longer history.
  candidates.reserve(live_long_learned_.size());
  for (int i : live_long_learned_) {
    flush_clause_uses(i);
    Clause& clause = clauses_[i];
    clause.recent_activity *= 0.5;
    if (locked[i]) continue;
    if (reduce_policy_ == ReducePolicy::TieredLbd && clause.tier == ClauseTier::Core) continue;
    const double size = static_cast<double>(clause.size);
    double quality = 0.0; // larger means more disposable
    if (reduce_policy_ == ReducePolicy::Lbd) {
      quality = static_cast<double>(clause.lbd);
    } else if (reduce_policy_ == ReducePolicy::TieredLbd) {
      quality = static_cast<double>(clause.lbd);
    } else if (reduce_policy_ == ReducePolicy::Size) {
      quality = size;
    } else {
      const ClauseStructuralMetadata& metadata = structural_metadata_[static_cast<std::size_t>(i)];
      const double structural_cost = 1.0 + metadata.gate_scope + metadata.row_scope + metadata.role_kinds;
      const double literal_count = static_cast<double>(clause.size);
      double role_concentration = 0.0;
      for (int count : metadata.role_histogram) {
        const double fraction = count / literal_count;
        role_concentration += fraction * fraction;
      }
      const double utility = (1.0 + clause.recent_activity) /
                             ((1.0 + clause.lbd) * (1.0 + size) * structural_cost *
                              (1.0 + role_concentration));
      quality = -utility;
    }
    candidates.push_back({static_cast<int>(i),
        reduce_policy_ == ReducePolicy::TieredLbd ? static_cast<int>(clause.tier) : 0,
        quality, clause.recent_activity});
  }
  const auto worse = [](const Candidate& a, const Candidate& b) {
    if (a.tier != b.tier) return a.tier > b.tier;
    if (a.quality != b.quality) return a.quality > b.quality;
    if (a.recent_activity != b.recent_activity)
      return a.recent_activity < b.recent_activity;
    return a.clause < b.clause;
  };
  const std::size_t remove_count = candidates.size() / 2;
  select_for_deletion(candidates, remove_count, proof_enabled_ || lrup_enabled_, worse);
  for (std::size_t i = 0; i < remove_count; ++i) {
    Clause& clause = clauses_[candidates[i].clause];
    // Log the deletion so a DRUP checker drops the clause too; the checker
    // otherwise propagates over every lemma ever learned.
    if (proof_enabled_) {
      const ElapsedTimer timing(proof_timing_ ? &stats_.proof_record_ns : nullptr);
      proof_steps_.push_back({copy_clause_literals(candidates[i].clause), true});
      ++proof_deletions_;
    }
    if (lrup_enabled_) record_lrup_deletion(candidates[i].clause);
    mark_clause_deleted(candidates[i].clause);
    ++dead_clause_count_;
    dead_literal_count_ += clause.size;
    --active_clause_count_;
    ++stats_.deleted;
  }
  live_long_learned_.erase(std::remove_if(live_long_learned_.begin(),live_long_learned_.end(),
      [&](int id) { return clauses_[id].deleted; }),live_long_learned_.end());
  if (remove_count != 0) maybe_garbage_collect();
  ++reduce_round_;
  learned_since_reduce_ = 0;
  next_reduce_at_ += reduce_increment_ != 0 ? reduce_increment_
                                            : std::max<std::uint64_t>(1, next_reduce_at_ / 2);
}

void Solver::garbage_collect() {
  const ElapsedTimer timing(phase_timing_ ? &stats_.garbage_collect_ns : nullptr);
  const std::size_t old_count = clauses_.size();
  std::vector<int> remap(old_count, -1);
  std::vector<Clause> compact_clauses;
  std::vector<ClauseStructuralMetadata> compact_metadata;
  std::vector<int> compact_literals;
  std::vector<ProofRef> compact_lrup_refs;
  compact_clauses.reserve(static_cast<std::size_t>(active_clause_count_));
  std::size_t live_literal_count = 0;
  for (const Clause& clause : clauses_)
    if (!clause.deleted) live_literal_count += kClauseHeader + clause.size;
  compact_literals.reserve(live_literal_count);
  if (!structural_metadata_.empty()) compact_metadata.reserve(static_cast<std::size_t>(active_clause_count_));
  if (lrup_enabled_) compact_lrup_refs.reserve(static_cast<std::size_t>(active_clause_count_));

  for (std::size_t old_id = 0; old_id < old_count; ++old_id) {
    const Clause& old_clause = clauses_[old_id];
    if (old_clause.deleted) continue;
    if (!structural_metadata_.empty())
      compact_metadata.push_back(structural_metadata_[old_id]);
    if (lrup_enabled_) compact_lrup_refs.push_back(lrup_refs_[old_id]);
    remap[old_id] = static_cast<int>(compact_clauses.size());
    compact_clauses.push_back(old_clause);
  }

  // Arena placement order (clause IDs keep their order). By default, as in
  // CaDiCaL's arenatype=3: walk the decision order (VMTF queue from its most
  // recent end, or VSIDS activity), and for each variable copy the clauses
  // watching the literal its saved phase would falsify, then the other
  // polarity, so clauses visited together sit together. Unwatched clauses
  // (binary ones) follow in ID order.
  std::vector<int> placement;
  placement.reserve(compact_clauses.size());
  if (arena_watch_order_) {
    std::vector<std::uint8_t> placed(old_count, 0);
    std::vector<int> order;
    order.reserve(static_cast<std::size_t>(variable_count_));
    if (vmtf_) {
      for (int v = vmtf_last_; v >= 0; v = vmtf_prev_[static_cast<std::size_t>(v)])
        order.push_back(v);
    }
    if (order.size() != static_cast<std::size_t>(variable_count_)) {
      order.clear();
      for (int v = 0; v < variable_count_; ++v) order.push_back(v);
      std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
        return variable_activity_[static_cast<std::size_t>(a)] >
               variable_activity_[static_cast<std::size_t>(b)];
      });
    }
    for (int sign = -1; sign <= 1; sign += 2) {
      for (int v : order) {
        const int likely = saved_phase_[static_cast<std::size_t>(v)] >= 0 ? v + 1 : -(v + 1);
        // The clauses watching sign * likely.
        for (const Watcher& watcher :
             watcher_list(static_cast<std::size_t>(literal_index(-sign * likely)))) {
          if (watcher.ref < kClauseHeader || watcher.ref >= literal_arena_.size()) continue;
          const int old_id = literal_arena_[watcher.ref - kClauseHeader];
          if (old_id < 0 || static_cast<std::size_t>(old_id) >= old_count) continue;
          if (placed[static_cast<std::size_t>(old_id)] || remap[static_cast<std::size_t>(old_id)] < 0)
            continue;
          placed[static_cast<std::size_t>(old_id)] = 1;
          placement.push_back(old_id);
        }
      }
    }
    for (std::size_t old_id = 0; old_id < old_count; ++old_id)
      if (remap[old_id] >= 0 && !placed[old_id]) placement.push_back(static_cast<int>(old_id));
  } else {
    for (std::size_t old_id = 0; old_id < old_count; ++old_id)
      if (remap[old_id] >= 0) placement.push_back(static_cast<int>(old_id));
  }
  for (int old_id : placement) {
    const Clause& old_clause = clauses_[static_cast<std::size_t>(old_id)];
    const int new_id = remap[static_cast<std::size_t>(old_id)];
    const int* old_header = literal_arena_.data() + old_clause.offset - kClauseHeader;
    compact_literals.push_back(new_id);
    compact_literals.push_back(old_header[1]);
    compact_literals.push_back(old_header[2]);
    compact_literals.push_back(old_header[kHeaderUses]);
    compact_clauses[static_cast<std::size_t>(new_id)].offset =
        static_cast<std::uint32_t>(compact_literals.size());
    const auto old_begin = literal_arena_.begin() + static_cast<std::ptrdiff_t>(old_clause.offset);
    compact_literals.insert(compact_literals.end(), old_begin,
                            old_begin + static_cast<std::ptrdiff_t>(old_clause.size));
  }

  // Validate every remap before mutating any state, so a failure here leaves
  // the solver untouched instead of with reasons pointing at wrong clauses.
  for (const VarInfo& info : var_info_) {
    if (info.reason < 0) continue;
    if (static_cast<std::size_t>(info.reason) >= remap.size() ||
        remap[static_cast<std::size_t>(info.reason)] < 0)
      throw std::logic_error("garbage collection found a reason referencing a deleted clause");
  }
  for (const int id : live_long_learned_) {
    if (id < 0 || static_cast<std::size_t>(id) >= remap.size() || remap[static_cast<std::size_t>(id)] < 0)
      throw std::logic_error("garbage collection found an invalid live learned clause");
  }
  for (const auto& entry : native_reason_clauses_) {
    const int old_id = entry.second;
    if (old_id < 0 || static_cast<std::size_t>(old_id) >= remap.size() ||
        remap[static_cast<std::size_t>(old_id)] < 0)
      throw std::logic_error("garbage collection found a deleted native reason");
  }
  // Pending root units whose clause was deleted are dropped, not an error:
  // learned units are logical consequences, so losing the early enqueue only
  // costs propagation order. Runs last, after every throwing invariant above,
  // so a failure there still leaves the solver untouched.
  pending_root_units_.erase(
      std::remove_if(pending_root_units_.begin(), pending_root_units_.end(),
                     [&](const std::pair<int, int>& unit) {
                       const int old_id = unit.second;
                       return old_id < 0 || static_cast<std::size_t>(old_id) >= remap.size() ||
                              remap[static_cast<std::size_t>(old_id)] < 0;
                     }),
      pending_root_units_.end());

  for (VarInfo& info : var_info_) {
    int& reason = info.reason;
    if (reason < 0) continue;
    if (static_cast<std::size_t>(reason) >= remap.size() || remap[static_cast<std::size_t>(reason)] < 0)
      throw std::logic_error("garbage collection found a reason referencing a deleted clause");
    reason = remap[static_cast<std::size_t>(reason)];
  }
  for (int& id : live_long_learned_) {
    if (id < 0 || static_cast<std::size_t>(id) >= remap.size() || remap[static_cast<std::size_t>(id)] < 0)
      throw std::logic_error("garbage collection found an invalid live learned clause");
    id = remap[static_cast<std::size_t>(id)];
  }
  for (auto& entry : native_reason_clauses_) {
    const int old_id = entry.second;
    if (old_id < 0 || static_cast<std::size_t>(old_id) >= remap.size() ||
        remap[static_cast<std::size_t>(old_id)] < 0)
      throw std::logic_error("garbage collection found a deleted native reason");
    entry.second = remap[static_cast<std::size_t>(old_id)];
  }
  for (auto& unit : pending_root_units_) {
    const int old_id = unit.second;
    if (old_id < 0 || static_cast<std::size_t>(old_id) >= remap.size() ||
        remap[static_cast<std::size_t>(old_id)] < 0)
      throw std::logic_error("garbage collection found a deleted pending root unit");
    unit.second = remap[static_cast<std::size_t>(old_id)];
  }

  clauses_.swap(compact_clauses);
  lrup_refs_.swap(compact_lrup_refs);
  literal_arena_.swap(compact_literals);
  if (!structural_metadata_.empty()) structural_metadata_.swap(compact_metadata);
  active_clause_count_ = static_cast<int>(clauses_.size());
  if (clause_subsumption_) rebuild_clause_occurrences();
  occ_cache_valid_ = false;  // P2 CSR: clause ids were remapped (design §2.4)

  // Compact each existing watch list in place. This preserves its order and
  // capacity while dropping stale entries and translating live descriptor
  // IDs. Rebuilding from clauses changes propagation order and needlessly
  // reallocates the lists after every collection.
  for (std::size_t list_index = 0; list_index < watch_lists_.size(); ++list_index) {
    ClauseList& segment = watch_lists_[list_index].clauses;
    if (segment.size == 0) continue;
    Watcher* const list = segment.direct() ? segment.data
                                           : watcher_pool_.data() + segment.begin;
    // The list is indexed by the negation of the literal its clauses watch.
    const int watched_literal = (list_index & 1U)
        ? static_cast<int>(list_index / 2 + 1)
        : -static_cast<int>(list_index / 2 + 1);
    std::size_t write = 0;
    for (std::size_t read = 0; read < segment.size; ++read) {
      const Watcher old = list[read];
      // compact_literals now holds the old arena.
      if (old.ref < kClauseHeader || old.ref >= compact_literals.size()) continue;
      const int old_id = compact_literals[old.ref - kClauseHeader];
      if (old_id < 0 || static_cast<std::size_t>(old_id) >= remap.size()) continue;
      const int new_id = remap[static_cast<std::size_t>(old_id)];
      if (new_id < 0) continue;
      Clause& clause = clauses_[static_cast<std::size_t>(new_id)];
      if (clause.size < 3) continue;
      const int* literals = literal_arena_.data() + clause.offset;
      int other = 0;
      if (literals[0] == watched_literal) other = literals[1];
      else if (literals[1] == watched_literal) other = literals[0];
      else continue; // stale watcher left behind after a prior watch move
      list[write++] = {clause.offset, other};
      ++stats_.watcher_clause_remaps;
    }
    segment.size = static_cast<std::uint32_t>(write);
  }
  for (std::size_t list_index = 0; list_index < watch_lists_.size(); ++list_index) {
    WatchSegment& segment = watch_lists_[list_index].binary;
    if (segment.size == 0) continue;
    BinaryImplication* const list = binary_pool_.data() + segment.begin;
    const int falsified_literal = (list_index & 1U)
        ? -static_cast<int>(list_index / 2 + 1)
        : static_cast<int>(list_index / 2 + 1);
    std::size_t write = 0;
    for (std::size_t read = 0; read < segment.size; ++read) {
      const BinaryImplication old = list[read];
      if (old.reason < 0 || static_cast<std::size_t>(old.reason) >= remap.size()) continue;
      const int new_id = remap[static_cast<std::size_t>(old.reason)];
      if (new_id < 0) continue;
      const Clause& clause = clauses_[static_cast<std::size_t>(new_id)];
      if (clause.size != 2) continue;
      const int first = clause_literal(new_id, 0);
      const int second = clause_literal(new_id, 1);
      const bool forward = -first == falsified_literal && second == old.implied;
      const bool reverse = -second == falsified_literal && first == old.implied;
      if (!forward && !reverse) continue;
      list[write++] = {old.implied, new_id};
      ++stats_.binary_clause_remaps;
    }
    segment.size = static_cast<std::uint32_t>(write);
  }
  dead_clause_count_ = 0;
  dead_literal_count_ = 0;
  ++stats_.garbage_collections;
  stats_.clauses_relocated += clauses_.size();
}

void Solver::maybe_garbage_collect() {
  // Collection resets every long watcher's blocker to the other watched
  // literal, so when it runs steers later watch moves and hence the search.
  // The trigger therefore still measures the payload in the original layout
  // (40-byte descriptors, 3-int headers): the 32-byte descriptors and the
  // header's use count change memory use, not search.
  constexpr std::size_t kClauseBytes = 40;
  constexpr std::size_t kHeaderInts = 3;
  const std::size_t metadata_bytes =
      structural_metadata_.empty() ? 0 : sizeof(ClauseStructuralMetadata);
  const std::size_t arena_ints =
      literal_arena_.size() - clauses_.size() * (kClauseHeader - kHeaderInts);
  const std::size_t total_bytes = clauses_.size() * kClauseBytes + arena_ints * sizeof(int) +
                                  structural_metadata_.size() * sizeof(ClauseStructuralMetadata);
  if (total_bytes == 0) return;
  // Running totals kept at each deletion; the same sum as a scan of clauses_.
  const std::size_t dead_bytes =
      dead_clause_count_ * (kClauseBytes + metadata_bytes) + dead_literal_count_ * sizeof(int);
  // Repack after roughly one quarter of the descriptor/arena payload has
  // become dead. Binary implication simplification still collects immediately
  // because binary watch entries are the propagation representation itself.
  if (dead_bytes >= (total_bytes + 3) / 4) garbage_collect();
}

void Solver::rebuild_clause_occurrences() {
  clause_occurrences_.assign(static_cast<std::size_t>(variable_count_) * 2, {});
  for (std::size_t id = 0; id < clauses_.size(); ++id) {
    const Clause& clause = clauses_[id];
    if (clause.deleted) continue;
    for (std::size_t position = 0; position < clause.size; ++position) {
      const int literal = clause_literal(static_cast<int>(id), position);
      clause_occurrences_[static_cast<std::size_t>(literal_index(literal))].push_back(
          static_cast<int>(id));
    }
  }
}

bool Solver::subsumed_by_existing(const std::vector<int>& literals) const {
  if (literals.empty()) return false;
  const std::vector<int>* candidates = nullptr;
  for (int literal : literals) {
    const auto& occurrences =
        clause_occurrences_[static_cast<std::size_t>(literal_index(literal))];
    if (!occurrences.empty() &&
        (!candidates || occurrences.size() < candidates->size()))
      candidates = &occurrences;
  }
  if (!candidates) return false;
  for (int id : *candidates) {
    const Clause& clause = clauses_[static_cast<std::size_t>(id)];
    if (clause.deleted || clause.size > literals.size()) continue;
    bool subset = true;
    for (std::size_t position = 0; position < clause.size; ++position) {
      const int literal = clause_literal(id, position);
      if (std::find(literals.begin(), literals.end(), literal) == literals.end()) {
        subset = false;
        break;
      }
    }
    if (subset) return true;
  }
  return false;
}

void Solver::simplify_binary_implications() {
  binary_implication_simplification_pending_ = false;
  struct Edge { int target; int clause; };
  const std::size_t node_count = watch_lists_.size();
  std::vector<std::vector<Edge>> graph(node_count);
  for (std::size_t id = 0; id < clauses_.size(); ++id) {
    const Clause& clause = clauses_[id];
    if (clause.deleted || clause.size != 2) continue;
    const int first = clause_literal(static_cast<int>(id), 0);
    const int second = clause_literal(static_cast<int>(id), 1);
    graph[static_cast<std::size_t>(literal_index(-first))].push_back(
        {literal_index(second), static_cast<int>(id)});
    graph[static_cast<std::size_t>(literal_index(-second))].push_back(
        {literal_index(first), static_cast<int>(id)});
  }
  // Stamped visit marks and one queue are reused by every BFS; allocating a
  // node_count-sized vector per binary clause dominated this pass.
  std::vector<std::uint32_t> seen(node_count, 0);
  std::uint32_t stamp = 0;
  std::vector<int> queue;
  queue.reserve(node_count);
  auto reachable_without = [&](int source, int target, int excluded_clause) {
    if (++stamp == 0) {
      std::fill(seen.begin(), seen.end(), 0);
      stamp = 1;
    }
    queue.clear();
    seen[static_cast<std::size_t>(source)] = stamp;
    queue.push_back(source);
    for (std::size_t head = 0; head < queue.size(); ++head) {
      const int node = queue[head];
      for (const Edge& edge : graph[static_cast<std::size_t>(node)]) {
        if (edge.clause == excluded_clause || clauses_[static_cast<std::size_t>(edge.clause)].deleted)
          continue;
        if (edge.target == target) return true;
        if (seen[static_cast<std::size_t>(edge.target)] != stamp) {
          seen[static_cast<std::size_t>(edge.target)] = stamp;
          queue.push_back(edge.target);
        }
      }
    }
    return false;
  };
  // One pass over reasons instead of an O(V) reason scan per clause.
  std::vector<std::uint8_t> locked(clauses_.size(), 0);
  for (int literal : trail_) {
    const int reason = var_info_[static_cast<std::size_t>(abs_literal(literal) - 1)].reason;
    if (reason >= 0) locked[static_cast<std::size_t>(reason)] = 1;
  }

  bool changed = false;
  for (std::size_t id = 0; id < clauses_.size(); ++id) {
    Clause& clause = clauses_[id];
    // Native reasons stay: native_reason_clauses_ maps to them, and deleting
    // one made garbage_collect throw "found a deleted native reason". They
    // remain valid edges because the native propagator enforces them.
    if (clause.deleted || clause.size != 2 || locked[id] || clause.native_reason) continue;
    const int first = clause_literal(static_cast<int>(id), 0);
    const int second = clause_literal(static_cast<int>(id), 1);
    // A path -first -> second or -second -> first is an implication proof of
    // the clause using only other binary clauses. The excluded clause ID is
    // omitted from both directions, so the check cannot justify itself.
    if (reachable_without(literal_index(-first), literal_index(second), static_cast<int>(id)) ||
        reachable_without(literal_index(-second), literal_index(first), static_cast<int>(id))) {
      if (lrup_enabled_) record_lrup_deletion(static_cast<int>(id));
      mark_clause_deleted(static_cast<int>(id));
      ++dead_clause_count_;
      dead_literal_count_ += clause.size;
      --active_clause_count_;
      ++stats_.binary_clauses_simplified;
      changed = true;
    }
  }
  if (changed) garbage_collect();
}

void Solver::begin_assumption_core_walk() {
  if (core_seen_.size() < static_cast<std::size_t>(variable_count_))
    core_seen_.resize(static_cast<std::size_t>(variable_count_), 0);
  if (++core_stamp_ == 0) {
    std::fill(core_seen_.begin(), core_seen_.end(), 0);
    core_stamp_ = 1;
  }
}

void Solver::collect_assumption_core_from_variable(int start) {
  // Explicit stack: the implication chain can be as long as the trail, which
  // overflowed the native stack when this walk was recursive.
  std::vector<int>& stack = core_stack_;
  stack.clear();
  stack.push_back(start);
  while (!stack.empty()) {
    const int variable = stack.back();
    stack.pop_back();
    if (variable < 0 || variable >= variable_count_ ||
        core_seen_[static_cast<std::size_t>(variable)] == core_stamp_) continue;
    core_seen_[static_cast<std::size_t>(variable)] = core_stamp_;
    const int level = var_info_[static_cast<std::size_t>(variable)].level;
    if (level <= 0) continue;
    const int reason = var_info_[static_cast<std::size_t>(variable)].reason;
    if (reason < 0) {
      if (static_cast<std::size_t>(level) < assumption_by_level_.size()) {
        const int assumption = assumption_by_level_[static_cast<std::size_t>(level)];
        if (assumption != 0) {
          // Stamp dedup (by literal_index) preserving walk order, which
          // assumption_core() reports; the stamp advances when the core is
          // cleared at the start of solve_internal.
          const std::size_t index = static_cast<std::size_t>(literal_index(assumption));
          const std::size_t seen_size = static_cast<std::size_t>(variable_count_) * 2;
          if (assumption_seen_.size() < seen_size) assumption_seen_.resize(seen_size, 0);
          if (assumption_seen_[index] != assumption_stamp_) {
            assumption_seen_[index] = assumption_stamp_;
            assumption_core_.push_back(assumption);
          }
        }
      }
      continue;
    }
    // Reverse push + mark-at-pop reproduces the recursive pre-order, so the
    // reported core keeps its previous order.
    for (int position = clause_size(reason) - 1; position >= 0; --position) {
      const int literal = clause_literal(reason, static_cast<std::size_t>(position));
      if (literal_value(literal) < 0) stack.push_back(abs_literal(literal) - 1);
    }
  }
}

void Solver::collect_assumption_core_from_clause(int clause) {
  if (clause < 0) return;
  begin_assumption_core_walk();  // one shared visited set per conflict clause
  for (int position = 0; position < clause_size(clause); ++position) {
    const int literal = clause_literal(clause, static_cast<std::size_t>(position));
    if (literal_value(literal) < 0)
      collect_assumption_core_from_variable(abs_literal(literal) - 1);
  }
}

Result Solver::solve(const std::vector<int>& assumptions) {
  // Clause-exchange and progress callbacks run inside solve_internal on this
  // thread; reentering from either would corrupt the search.
  if (in_clause_exchange_)
    throw std::logic_error("clause exchange callbacks must not reenter solve()");
  if (in_progress_callback_)
    throw std::logic_error("progress callbacks must not reenter solve()");
  if (!diag_timing_active_) {
    diag_timing_active_ = true;
    diag_segment_start_ = std::chrono::steady_clock::now();
    diag_segment_conflicts_ = stats_.conflicts;
    diag_segment_propagations_ = stats_.propagations;
  }
  const ElapsedTimer search_timing(proof_timing_ ? &stats_.search_ns : nullptr,
                                  proof_timing_ ? &stats_.proof_record_ns : nullptr);
  const DecisionCensus census_before = census_;
  const SobStats sob_before = sob_;
  for (int literal : assumptions) {
    if (literal < -kMaxVariable || literal > kMaxVariable)
      throw std::invalid_argument("assumption exceeds the supported watch index range");
    if (!extension_starts_.empty()) check_not_eliminated(literal);
  }
  Result result;
  try {
    result = solve_internal(assumptions);
  } catch (...) {
    diag_flush_mode_segment(std::chrono::steady_clock::now());
    diag_timing_active_ = false;
    diag_finalize_excursion();
    throw;
  }
  diag_flush_mode_segment(std::chrono::steady_clock::now());
  diag_timing_active_ = false;
  diag_finalize_excursion();
  if (census_enabled_) {
    const DecisionCensus& c = census_;
    std::fprintf(stderr,
        "SYNSAT_CENSUS total=%llu role_unknown=%llu role_gateop=%llu role_fanin=%llu "
        "role_truth=%llu role_gatearg=%llu role_read=%llu role_aux=%llu "
        "sim_total=%llu sim_i=%llu sim_ii_forced=%llu sim_prefix_complete=%llu "
        "sim_ancestor_complete=%llu sim_prefix_and_forced=%llu sim_iii=%llu "
        "sim_eval_skipped=%llu sim_eval_done=%llu "
        "sim_struct_all=%llu sim_struct_none=%llu vars=%d clauses=%zu "
        "stat_decisions=%llu stat_conflicts=%llu\n",
        (unsigned long long)(c.total - census_before.total),
        (unsigned long long)(c.by_role[0] - census_before.by_role[0]),
        (unsigned long long)(c.by_role[1] - census_before.by_role[1]),
        (unsigned long long)(c.by_role[2] - census_before.by_role[2]),
        (unsigned long long)(c.by_role[3] - census_before.by_role[3]),
        (unsigned long long)(c.by_role[4] - census_before.by_role[4]),
        (unsigned long long)(c.by_role[5] - census_before.by_role[5]),
        (unsigned long long)(c.by_role[6] - census_before.by_role[6]),
        (unsigned long long)(c.sim_total - census_before.sim_total),
        (unsigned long long)(c.sim_assigned_i - census_before.sim_assigned_i),
        (unsigned long long)(c.sim_ii_forced - census_before.sim_ii_forced),
        (unsigned long long)(c.sim_prefix_complete - census_before.sim_prefix_complete),
        (unsigned long long)(c.sim_ancestor_complete - census_before.sim_ancestor_complete),
        (unsigned long long)(c.sim_prefix_and_forced - census_before.sim_prefix_and_forced),
        (unsigned long long)(c.sim_iii - census_before.sim_iii),
        (unsigned long long)(c.sim_eval_skipped - census_before.sim_eval_skipped),
        (unsigned long long)(c.sim_eval_done - census_before.sim_eval_done),
        (unsigned long long)(c.sim_struct_all_assigned - census_before.sim_struct_all_assigned),
        (unsigned long long)(c.sim_struct_none_assigned - census_before.sim_struct_none_assigned),
        variable_count_, clauses_.size(),
        (unsigned long long)stats_.decisions,
        (unsigned long long)stats_.conflicts);
  }
  if (sob_arm_ != 0) {
    std::fprintf(stderr,
        "SYNSAT_SOB arm=%d fallback_invocations=%llu fallback_forced=%llu "
        "fallback_both_conflict=%llu stat_decisions=%llu stat_conflicts=%llu\n",
        sob_arm_,
        (unsigned long long)(sob_.fallback_invocations - sob_before.fallback_invocations),
        (unsigned long long)(sob_.fallback_forced - sob_before.fallback_forced),
        (unsigned long long)(sob_.fallback_both_conflict - sob_before.fallback_both_conflict),
        (unsigned long long)stats_.decisions,
        (unsigned long long)stats_.conflicts);
  }
  if (result != Result::Unsat || !proof_enabled_) return result;
  const ElapsedTimer proof_timing(proof_timing_ ? &stats_.proof_record_ns : nullptr);
  // Log what this UNSAT proves. Every UNSAT path in solve_internal ends in a
  // conflict found by propagating the assumptions over the clauses and the
  // remaining learned clauses, so the negated assumptions
  // form a RUP lemma. Without assumptions, or once the clauses themselves are
  // refuted, the lemma is the empty clause.
  std::vector<int> lemma;
  if (consistent_)
    for (int literal : assumptions)
      if (literal != 0) lemma.push_back(-literal);
  // Deduplicate in O(A log A) while preserving assumption order: the lemma
  // is written to the proof verbatim, so sorting it in place would change
  // the output. Membership is tested against one sorted copy.
  std::vector<int> unique_literals = lemma;
  std::sort(unique_literals.begin(), unique_literals.end());
  unique_literals.erase(std::unique(unique_literals.begin(), unique_literals.end()),
                         unique_literals.end());
  lemma.erase(std::remove_if(lemma.begin(), lemma.end(),
                             [&](int literal) {
                               return !std::binary_search(unique_literals.begin(),
                                                          unique_literals.end(), literal);
                             }),
              lemma.end());
  if (!proof_steps_.empty() && proof_steps_.back().literals.empty()) return result;
  proof_steps_.push_back({std::move(lemma), false});
  ++proof_extra_;
  return result;
}

Result Solver::solve_internal(const std::vector<int>& assumptions) {
  model_.clear();
  assumption_core_.clear();
  if (++assumption_stamp_ == 0) {
    std::fill(assumption_seen_.begin(), assumption_seen_.end(), 0);
    assumption_stamp_ = 1;
  }
  last_core_reference_ = 0;
  assumption_by_level_.assign(1, 0);
  last_call_unsat_ = false;
  last_result_ = static_cast<int>(Result::Unknown);
  if (!consistent_) {
    last_call_unsat_ = true;
    last_result_ = static_cast<int>(Result::Unsat);
    return Result::Unsat;
  }
  cancel_until(0);
  if (binary_implication_simplification_ && binary_implication_simplification_pending_)
    simplify_binary_implications();
  if (scope_metadata_dirty_) {
    for (std::size_t id = 0; id < clauses_.size(); ++id)
      compute_clause_metadata(static_cast<int>(id));
    scope_metadata_dirty_ = false;
  }
  const std::uint64_t start_conflicts = stats_.conflicts;
  std::uint64_t start_propagations = stats_.propagations;
  bool reapplied_after_exchange = false;
  if (stall_inprocess_) {
    // Arm the 256-conflict sampler once per solve (before the reapply label,
    // so a clause-exchange jump back does not reset the EMA). The legacy
    // path reads no clock here.
    stall_sample_conflicts_ = stats_.conflicts;
    stall_sample_time_ = std::chrono::steady_clock::now();
    stall_ema_rate_ = 0.0;
    stall_ema_valid_ = false;
    stall_seen_inprocess_round_ = inprocess_round_;
    stall_last_inprocess_conflicts_ = stats_.conflicts;
    next_stall_sample_at_ = stats_.conflicts > std::numeric_limits<std::uint64_t>::max() - 256
                                 ? std::numeric_limits<std::uint64_t>::max()
                                 : stats_.conflicts + 256;
  }

reapply_assumptions:
  if (!consistent_) {
    last_call_unsat_ = true;
    last_result_ = static_cast<int>(Result::Unsat);
    return Result::Unsat;
  }
  // Units learned under assumptions were undone by the last backtrack; they
  // are consequences of the clauses alone, so they hold at level 0.
  for (const auto& unit : pending_root_units_) {
    // The clause may have been deleted since it was learned; skipping it only
    // loses the early enqueue (a learned unit is a logical consequence).
    if (clauses_[static_cast<std::size_t>(unit.second)].deleted) continue;
    if (fast_value(unit.first) < 0) {
      if (lrup_enabled_) record_lrup_conflict(unit.second);
      consistent_ = false;
      last_call_unsat_ = true;
      last_result_ = static_cast<int>(Result::Unsat);
      pending_root_units_.clear();
      return Result::Unsat;
    }
    enqueue(unit.first, unit.second);
  }
  pending_root_units_.clear();
  if (!reapplied_after_exchange) start_propagations = stats_.propagations;
  int conflict = propagate();
  if (conflict == kInterrupted) return Result::Unknown;
  if (conflict >= 0) {
    if (lrup_enabled_) record_lrup_conflict(conflict);
    consistent_ = false;
    last_call_unsat_ = true;
    last_result_ = static_cast<int>(Result::Unsat);
    return Result::Unsat;
  }
  if (inprocessing_enabled() && (!preprocessed_ || stats_.conflicts >= next_inprocess_at_)) {
    // Assumption variables keep their meaning: never eliminate them.
    for (int literal : assumptions)
      if (literal != 0 && abs_literal(literal) <= variable_count_)
        frozen_[static_cast<std::size_t>(abs_literal(literal) - 1)] = 1;
    const bool preprocessing = !preprocessed_;
    preprocessed_ = true;
    if (!inprocess(preprocessing)) {
      last_call_unsat_ = true;
      last_result_ = static_cast<int>(Result::Unsat);
      return Result::Unsat;
    }
    if (interrupted_.load(std::memory_order_relaxed)) return Result::Unknown;
  }

  maybe_reorder_variables();
  for (int literal : assumptions) {
    if (literal == 0) continue;
    ensure_variable(abs_literal(literal));
    const int value = literal_value(literal);
    if (value > 0) continue;
    if (value < 0) {
      begin_assumption_core_walk();
      collect_assumption_core_from_variable(abs_literal(literal) - 1);
      assumption_core_.push_back(literal);
      // The reason forces -literal. Under the attempted assumption that
      // clause is false, once its other literals have been propagated.
      if (lrup_enabled_) record_lrup_conflict(var_info_[abs_literal(literal) - 1].reason, assumptions);
      cancel_until(0);
      last_call_unsat_ = true;
      last_result_ = static_cast<int>(Result::Unsat);
      return Result::Unsat;
    }
    new_decision_level();
    if (assumption_by_level_.size() <= static_cast<std::size_t>(decision_level()))
      assumption_by_level_.resize(static_cast<std::size_t>(decision_level()) + 1, 0);
    assumption_by_level_[static_cast<std::size_t>(decision_level())] = literal;
    if (!enqueue(literal, -1)) {
      assumption_core_.push_back(literal);
      if (lrup_enabled_) record_lrup_conflict(var_info_[abs_literal(literal) - 1].reason, assumptions);
      cancel_until(0);
      last_call_unsat_ = true;
      last_result_ = static_cast<int>(Result::Unsat);
      return Result::Unsat;
    }
    conflict = propagate();
    if (conflict == kInterrupted) {
      cancel_until(0);
      return Result::Unknown;
    }
    if (conflict >= 0) {
      collect_assumption_core_from_clause(conflict);
      if (lrup_enabled_) record_lrup_conflict(conflict, assumptions);
      cancel_until(0);
      last_call_unsat_ = true;
      last_result_ = static_cast<int>(Result::Unsat);
      return Result::Unsat;
    }
  }
  const int assumption_level = decision_level();
  conflicts_since_restart_ = 0;

  while (true) {
    if (interrupted_.load(std::memory_order_relaxed)) {
      cancel_until(0);
      return Result::Unknown;
    }
    conflict = propagate();
    if (conflict == kInterrupted) {
      cancel_until(0);
      return Result::Unknown;
    }
    if (conflict >= 0) {
      ++stats_.conflicts;
      ++conflicts_since_restart_;
      note_clause_use(conflict);
      if (decision_level() <= assumption_level) {
        // A level-0 conflict refutes the clauses themselves, including when
        // every assumption was already true and opened no level. Test the
        // level before backtracking: after cancel_until(0) it is always 0, and
        // testing it there marked the solver inconsistent after any conflict
        // under assumptions, so every later incremental solve returned UNSAT.
        const bool root_conflict = decision_level() == 0;
        collect_assumption_core_from_clause(conflict);
        if (lrup_enabled_) {
          if (root_conflict) record_lrup_conflict(conflict);
          else record_lrup_conflict(conflict, assumptions);
        }
        cancel_until(0);
        last_call_unsat_ = true;
        last_result_ = static_cast<int>(Result::Unsat);
        if (root_conflict) consistent_ = false;
        return Result::Unsat;
      }

      if (diag_excursion_pending_) ++diag_excursion_conflicts_;
      std::vector<int>& learned_clause = learned_scratch_;
      int backtrack_level = 0;
      int lbd = 0;
      analyze(conflict, learned_clause, backtrack_level, lbd);
      if (diag_excursion_pending_ && diag_excursion_conflicts_ == 1) {
        ++stats_.sc_learned;
        stats_.sc_learned_lbd_sum += static_cast<std::uint64_t>(lbd);
      } else if (diag_excursion_pending_ && diag_excursion_conflicts_ >= 2) {
        ++stats_.mc_learned;
        stats_.mc_learned_lbd_sum += static_cast<std::uint64_t>(lbd);
      }
      if (mode_switching_) {
        update_target_phases();
        if (stable_) ++stats_.stable_conflicts;
        if (vmtf_) ++stats_.focused_vmtf_conflicts;
      }
      const ProofRef proof_ref = lrup_enabled_
          ? record_lrup(learned_clause, clause_span(conflict), lrup_refs_[conflict], true)
          : 0;
      cancel_until(std::max(backtrack_level, assumption_level));
      const int learned_id = attach_clause(learned_clause, true, lbd, true, proof_ref);
      // SD0 Tier 1 + btlevel (round2-04 s2): final (post-minimisation)
      // learned clause classified by asserting-literal role. Census-only.
      if (census_enabled_ && !learned_clause.empty()) {
        const int c = sd0_role_class(variable_scope_, abs_literal(learned_clause[0]) - 1);
        std::uint64_t* n_f[3] = {&stats_.sd0_learned_n_struct, &stats_.sd0_learned_n_sim,
                                 &stats_.sd0_learned_n_other};
        std::uint64_t* lbd_f[3] = {&stats_.sd0_lbd_sum_struct, &stats_.sd0_lbd_sum_sim,
                                   &stats_.sd0_lbd_sum_other};
        std::uint64_t* le6_f[3] = {&stats_.sd0_lbd_le6_n_struct, &stats_.sd0_lbd_le6_n_sim,
                                   &stats_.sd0_lbd_le6_n_other};
        std::uint64_t* size_f[3] = {&stats_.sd0_size_sum_struct, &stats_.sd0_size_sum_sim,
                                    &stats_.sd0_size_sum_other};
        std::uint64_t* bt_f[3] = {&stats_.sd0_btlevel_sum_struct, &stats_.sd0_btlevel_sum_sim,
                                  &stats_.sd0_btlevel_sum_other};
        ++*n_f[c];
        *lbd_f[c] += static_cast<std::uint64_t>(lbd > 0 ? lbd : 0);
        if (lbd <= 6) ++*le6_f[c];
        *size_f[c] += static_cast<std::uint64_t>(learned_clause.size());
        *bt_f[c] += static_cast<std::uint64_t>(backtrack_level > 0 ? backtrack_level : 0);
      }
      record_learned_lbd(lbd);
      if (export_max_size_ > 0 && learned_clause.size() <= static_cast<std::size_t>(export_max_size_) &&
          (!export_max_lbd_ || lbd <= export_max_lbd_) &&
          (!export_literal_budget_ ||
           (export_literals_ < export_literal_budget_ &&
            learned_clause.size() <= export_literal_budget_ - export_literals_)) &&
          (!lrup_enabled_ || proof_ref < 0) &&
          std::all_of(learned_clause.begin(), learned_clause.end(), [&](int literal) {
            return abs_literal(literal) <= export_variable_limit_;
          })) {
        exported_clauses_.push_back(
            {learned_clause, lrup_enabled_ ? static_cast<std::uint64_t>(-proof_ref) : 0});
        export_literals_ += learned_clause.size();
        ++stats_.exported_clauses;
      }
      if (clause_size(learned_id) == 1) {
        if (decision_level() > 0)
          pending_root_units_.emplace_back(clause_literal(learned_id, 0), learned_id);
        if (!enqueue(clause_literal(learned_id, 0), learned_id)) {
          collect_assumption_core_from_clause(learned_id);
          if (lrup_enabled_) record_lrup_conflict(learned_id, assumptions);
          cancel_until(0);
          last_call_unsat_ = true;
          last_result_ = static_cast<int>(Result::Unsat);
          return Result::Unsat;
        }
      } else if (!enqueue(clause_literal(learned_id, 0), learned_id)) {
        collect_assumption_core_from_clause(learned_id);
        if (lrup_enabled_) record_lrup_conflict(learned_id, assumptions);
        cancel_until(0);
        last_call_unsat_ = true;
        last_result_ = static_cast<int>(Result::Unsat);
        return Result::Unsat;
      }
      decay_activities();

      if (learned_since_reduce_ >= next_reduce_at_) reduce_database();
      const bool stable_restart = mode_switching_ && stable_ &&
                                  conflicts_since_restart_ >= stable_restart_interval_;
      const bool dynamic_lbd_restart = !mode_switching_ && restart_policy_ == RestartPolicy::DynamicLbd &&
          conflicts_since_restart_ >= dynamic_restart_min_conflicts_ &&
          recent_lbd_count_ == recent_lbd_window_.size() &&
          static_cast<double>(recent_lbd_sum_) / static_cast<double>(recent_lbd_count_) >
              1.25 * global_lbd_average_;
      const bool scheduled_restart = !mode_switching_ && !vmtf_ &&
                                     restart_policy_ != RestartPolicy::DynamicLbd &&
                                     conflicts_since_restart_ >= restart_interval_;
      bool focused_restart = false;
      bool restarted = false;
      if (vmtf_ || (mode_switching_ && !stable_)) {
        // CaDiCaL focused mode: restart once the fast glue average exceeds
        // the slow one by 10%, at least 2 conflicts after the last restart.
        ++glue_samples_;
        const double n = static_cast<double>(glue_samples_);
        glue_fast_ += std::max(1.0 / 33.0, 1.0 / n) * (lbd - glue_fast_);
        glue_slow_ += std::max(1e-5, 1.0 / n) * (lbd - glue_slow_);
        focused_restart = conflicts_since_restart_ >= 2 && glue_fast_ > 1.10 * glue_slow_;
      }
      if (focused_restart) {
        restarted = true;
        cancel_until(reuse_trail_level(assumption_level));
        ++stats_.restarts;
        conflicts_since_restart_ = 0;
      } else if (stable_restart) {
        // Reluctant doubling: Luby sequence in units of 1024 conflicts.
        restarted = true;
        cancel_until(reuse_trail_level(assumption_level));
        ++stats_.restarts;
        conflicts_since_restart_ = 0;
        ++stable_luby_index_;
        stable_restart_interval_ = 1024 * std::min<std::uint64_t>(luby_value(stable_luby_index_), 1024);
      } else if (!vmtf_ && (dynamic_lbd_restart || scheduled_restart)) {
        restarted = true;
        cancel_until(reuse_trail_level(assumption_level));
        ++stats_.restarts;
        conflicts_since_restart_ = 0;
        if (restart_policy_ == RestartPolicy::Luby) {
          ++restart_index_;
          const std::uint64_t factor = luby_value(restart_index_);
          restart_interval_ = factor > std::numeric_limits<std::uint64_t>::max() / 100
                                  ? std::numeric_limits<std::uint64_t>::max()
                                  : 100 * factor;
        } else {
          restart_interval_ += std::max<std::uint64_t>(100, restart_interval_ / 2);
        }
      }
      if (restarted && mode_switching_) maybe_switch_mode_or_rephase(assumption_level);
      // Seeded FO cold restart, checked at this post-conflict restart point
      // (after backtracking/analyze, never mid-propagation) every
      // cold_restart_interval_ conflicts. Inert unless seeded, so the legacy
      // path and proof recording are unaffected (order only; no clause or
      // phase is touched). Scheduling from the current conflict count
      // absorbs any delay instead of firing a catch-up burst.
      if (seed_ != 0 && cold_restart_interval_ > 0 &&
          stats_.conflicts >= next_cold_restart_at_) {
        cold_restart_forget_order();
        const std::uint64_t limit = std::numeric_limits<std::uint64_t>::max();
        next_cold_restart_at_ = stats_.conflicts > limit - cold_restart_interval_
                                     ? limit
                                     : stats_.conflicts + cold_restart_interval_;
      }
      // Inprocessing needs decision level 0, so it runs only without
      // assumptions here; incremental solves run it at their start instead.
      // Only at restarts: an extra backtrack to level 0 changes the search
      // of this rarely restarting solver (rbsat: 6 s -> timeout).
      if ((restarted || inprocess_anytime_) && assumption_level == 0 &&
          stats_.conflicts >= next_inprocess_at_ && inprocessing_enabled()) {
        cancel_until(0);
        if (!inprocess(false)) {
          last_call_unsat_ = true;
          last_result_ = static_cast<int>(Result::Unsat);
          return Result::Unsat;
        }
      }
      if ((conflict_limit_ && stats_.conflicts - start_conflicts >= conflict_limit_) ||
          (propagation_limit_ && stats_.propagations - start_propagations >= propagation_limit_)) {
        cancel_until(0);
        return Result::Unknown;
      }
      // Stall sampling shares the clause-exchange poll cadence (every 256
      // conflicts) but runs whether or not clause exchange is configured.
      if (stall_inprocess_ && stats_.conflicts >= next_stall_sample_at_)
        sample_stall_inprocess_rate();
      bool exchanged = false;
      if (poll_clauses_ && stats_.conflicts >= next_clause_poll_) {
        next_clause_poll_ = stats_.conflicts + clause_poll_interval_;
        {
          // Clears on scope exit, including when a callback throws.
          struct ExchangeGuard {
            bool& active;
            explicit ExchangeGuard(bool& flag) : active(flag) { active = true; }
            ~ExchangeGuard() { active = false; }
          } exchange_guard{in_clause_exchange_};
          if (poll_clauses_()) {
            cancel_until(0);
            import_clauses_();
            assumption_by_level_.assign(1, 0);
            reapplied_after_exchange = true;
            exchanged = true;
          }
        }
      }
      if (progress_callback_ && stats_.conflicts >= next_progress_at_) {
        constexpr std::uint64_t interval = 4096;
        const auto max = std::numeric_limits<std::uint64_t>::max();
        next_progress_at_ = stats_.conflicts > max - interval
                                ? max
                                : stats_.conflicts + interval;
        struct ProgressGuard {
          bool& active;
          explicit ProgressGuard(bool& flag) : active(flag) { active = true; }
          ~ProgressGuard() { active = false; }
        } progress_guard{in_progress_callback_};
        try {
          // Copy before invocation so a callback can replace its registration
          // without destroying the callable that is currently on the stack.
          const ProgressCallback callback = progress_callback_;
          callback(stats_);
        } catch (...) {
          // Observability must never change the solver verdict or proof path.
        }
      }
      if (exchanged) goto reapply_assumptions;
      continue;
    }

    if ((conflict_limit_ && stats_.conflicts - start_conflicts >= conflict_limit_) ||
        (propagation_limit_ && stats_.propagations - start_propagations >= propagation_limit_)) {
      cancel_until(0);
      return Result::Unknown;
    }
    maybe_reorder_variables();
    const int variable = pick_branch_variable();
    if (variable < 0) {
      model_.resize(variable_count_);
      for (int v = 0; v < variable_count_; ++v)
        model_[v] = variable_value(v) > 0 ? v + 1 : -(v + 1);
      if (!extension_starts_.empty()) extend_model();
      cancel_until(0);
      last_result_ = static_cast<int>(Result::Sat);
      return Result::Sat;
    }
    diag_finalize_excursion();
    diag_excursion_pending_ = true;
    diag_excursion_conflicts_ = 0;
    ++stats_.decisions;
    if (census_enabled_) census_note_decision(variable);
    new_decision_level();
    const std::int8_t target = stable_ ? target_phase_[variable] : 0;
    std::int8_t sob_override = 0;  // arm-2 probing-forced polarity, if any
    if (sob_arm_ == 2 && variable >= 0 &&
        static_cast<std::size_t>(variable) < sob_polarity_override_.size()) {
      sob_override = sob_polarity_override_[static_cast<std::size_t>(variable)];
      sob_polarity_override_[static_cast<std::size_t>(variable)] = 0;
    }
    const int decision = sob_override > 0 ? variable + 1
        : sob_override < 0 ? -(variable + 1)
        : ((target ? target : saved_phase_[variable]) >= 0 ? variable + 1 : -(variable + 1));
    enqueue(decision, -1);
  }
}

void Solver::interrupt() { interrupted_.store(true, std::memory_order_relaxed); }
void Solver::clear_interrupt() { interrupted_.store(false, std::memory_order_relaxed); }
void Solver::backtrack_to_root() { cancel_until(0); }

int Solver::select_split_variable(const std::vector<int>& assumptions, int variable_limit,
                                  int candidates) {
  int largest_variable = 0;
  for (int literal : assumptions) {
    if (literal < -kMaxVariable || literal > kMaxVariable)
      throw std::invalid_argument("split assumption exceeds the supported watch index range");
    if (!extension_starts_.empty()) check_not_eliminated(literal);
    largest_variable = std::max(largest_variable, abs_literal(literal));
  }
  if (!consistent_) return 0;
  cancel_until(0);
  ensure_variable(largest_variable);
  const int limit = std::min(variable_limit, variable_count_);
  if (limit <= 0) return 0;
  const auto abandon = [&] {
    cancel_until(0);
    return 0;
  };
  if (propagate() != kNoConflict) return abandon();
  for (int literal : assumptions) {
    if (literal == 0) continue;
    const int value = literal_value(literal);
    if (value > 0) continue;
    if (value < 0) return abandon();
    new_decision_level();
    enqueue_unassigned(literal, -1);
    if (propagate() != kNoConflict) return abandon();
  }
  // The `candidates` best branching scores, as a min-heap on (score, -variable).
  const std::size_t keep = static_cast<std::size_t>(std::clamp(candidates, 1, limit));
  using Candidate = std::pair<double, int>;
  const auto worse = [](const Candidate& left, const Candidate& right) {
    if (left.first != right.first) return left.first > right.first;
    return left.second < right.second;  // ties prefer the lower variable
  };
  std::vector<Candidate> best;
  best.reserve(keep + 1);
  for (int variable = 0; variable < limit; ++variable) {
    if ((variable & 4095) == 0 && interrupted_.load(std::memory_order_relaxed))
      return abandon();
    if (variable_value(variable) != 0 || !variable_active_[static_cast<std::size_t>(variable)])
      continue;
    if (!extension_starts_.empty() && variable_eliminated(variable + 1)) continue;
    const Candidate candidate{branching_score(variable), variable};
    if (best.size() == keep && !worse(candidate, best.front())) continue;
    best.push_back(candidate);
    std::push_heap(best.begin(), best.end(), worse);
    if (best.size() > keep) {
      std::pop_heap(best.begin(), best.end(), worse);
      best.pop_back();
    }
  }
  if (best.empty()) return abandon();
  std::sort(best.begin(), best.end(), worse);  // best first
  const int base_level = decision_level();
  const std::size_t base_trail = trail_.size();
  int chosen = 0;
  double chosen_product = -1.0;
  for (const auto& [score, variable] : best) {
    double propagated[2] = {0.0, 0.0};
    bool failed = false;
    for (int side = 0; side < 2; ++side) {
      new_decision_level();
      enqueue_unassigned(side == 0 ? variable + 1 : -(variable + 1), -1);
      const int conflict = propagate();
      propagated[side] = static_cast<double>(trail_.size() - base_trail);
      cancel_until(base_level);
      if (conflict == kInterrupted) return abandon();
      if (conflict != kNoConflict) failed = true;
    }
    if (failed) continue;
    const double product = propagated[0] * propagated[1];
    if (product > chosen_product) {
      chosen_product = product;
      chosen = variable + 1;
    }
  }
  if (chosen == 0) chosen = best.front().second + 1;
  cancel_until(0);
  return chosen;
}
int Solver::variable_count() const { return variable_count_; }
int Solver::clause_count() const { return active_clause_count_; }
const std::vector<int>& Solver::model() const { return model_; }
const std::vector<int>& Solver::assumption_core() const { return assumption_core_; }
Stats Solver::stats() const {
  Stats out = stats_;
  // SD0 latches (round2-04 s2) live on the returned copy only: internal
  // counters and search state are untouched. Learned mismatch compares
  // role-attributed learned clauses (search attach only) against total
  // learned; inprocess root units legitimately break it (recorded, not
  // alarming there). Margin latch mirrors its stride-1 definition.
  if (census_enabled_) {
    const std::uint64_t role_sum = out.sd0_learned_n_struct + out.sd0_learned_n_sim +
                                   out.sd0_learned_n_other;
    if (role_sum != out.learned) out.sd0_anomaly_learned_mismatch = 1;
    if (census_eval_stride_ == 1 && census_.sim_total > 0 && out.sd0_margin_n == 0)
      out.sd0_anomaly_margin_zero = 1;
  }
  return out;
}

void Stats::add_stats(const Stats& other) {
  // One structured binding per field, in declaration order: adding a
  // field to Stats makes this declaration ill-formed until a binding
  // (and the matching += line below) is added. This is the compile-time
  // arity guard paired with kStatsFieldCount in synsat.hpp.
  auto& [f_conflicts, f_decisions, f_propagations, f_restarts,
         f_reused_levels, f_learned, f_deleted, f_reason_uses,
         f_watcher_blocker_hits, f_watcher_visits, f_watcher_clause_fetches, f_watcher_stale_entries,
         f_watcher_relocations, f_binary_visits, f_binary_propagations, f_binary_conflicts,
         f_learned_literals_before_minimization, f_learned_literals_removed, f_dwarf_scans, f_learned_literals_shrunk,
         f_garbage_collections, f_clauses_relocated, f_watcher_clause_remaps, f_binary_clause_remaps,
         f_native_cardinality_propagations, f_native_cardinality_conflicts, f_long_clause_literal_scans, f_learned_lbd_updates,
         f_subsumed_clauses, f_exported_clauses, f_imported_clauses, f_binary_clauses_simplified,
         f_inprocess_rounds, f_inprocess_propagations, f_root_simplified_clauses, f_probes,
         f_failed_literals, f_vivify_checks, f_vivified_clauses, f_vivified_literals,
         f_inprocess_subsumed, f_strengthened_clauses, f_eliminated_variables, f_resolvents,
         f_gates, f_substituted_variables, f_subsume_steps, f_eliminate_steps,
         f_gate_detection_steps, f_root_simplify_calls, f_root_simplify_scans, f_root_simplify_literals,
         f_slice_scan_steps, f_search_ns, f_proof_record_ns, f_mode_switches,
         f_stable_conflicts, f_rephases, f_cold_restarts, f_stall_triggers,
         f_focused_vmtf_conflicts, f_walk_flips, f_walk_improved,
         f_focused_mode_ns, f_stable_mode_ns, f_focused_mode_conflicts, f_stable_mode_conflicts,
         f_focused_mode_propagations, f_stable_mode_propagations, f_sc_decisions, f_mc_decisions,
         f_clean_decisions, f_sc_learned, f_mc_learned, f_sc_learned_lbd_sum, f_mc_learned_lbd_sum,
         f_sd0_learned_n_struct, f_sd0_learned_n_sim, f_sd0_learned_n_other,
         f_sd0_lbd_sum_struct, f_sd0_lbd_sum_sim, f_sd0_lbd_sum_other,
         f_sd0_lbd_le6_n_struct, f_sd0_lbd_le6_n_sim, f_sd0_lbd_le6_n_other,
         f_sd0_size_sum_struct, f_sd0_size_sum_sim, f_sd0_size_sum_other,
         f_sd0_trail_n_struct, f_sd0_trail_n_sim, f_sd0_trail_n_other,
         f_sd0_conf_n_struct, f_sd0_conf_n_sim, f_sd0_conf_n_other,
         f_sd0_btlevel_sum_struct, f_sd0_btlevel_sum_sim, f_sd0_btlevel_sum_other,
         f_sd0_margin_n, f_sd0_margin_hist0, f_sd0_margin_hist1, f_sd0_margin_hist2,
         f_sd0_margin_hist3, f_sd0_margin_hist4,
         f_sd0_anomaly_learned_mismatch, f_sd0_anomaly_margin_zero, f_sd0_census_enabled,
         f_ge_rows_touched, f_ge_row_entries_scanned, f_ge_wordops,
         f_ge_det_visits_prim, f_ge_det_visits_win,
         f_ge_abstain_cap_visits_prim, f_ge_abstain_cap_visits_win, f_ge_abstain_matrix_cap,
         f_propagate_ns, f_minimize_ns, f_reduce_database_ns, f_garbage_collect_ns,
         f_phase_timing_enabled] = *this;
  f_conflicts += other.conflicts;
  f_decisions += other.decisions;
  f_propagations += other.propagations;
  f_restarts += other.restarts;
  f_reused_levels += other.reused_levels;
  f_learned += other.learned;
  f_deleted += other.deleted;
  f_reason_uses += other.reason_uses;
  f_watcher_blocker_hits += other.watcher_blocker_hits;
  f_watcher_visits += other.watcher_visits;
  f_watcher_clause_fetches += other.watcher_clause_fetches;
  f_watcher_stale_entries += other.watcher_stale_entries;
  f_watcher_relocations += other.watcher_relocations;
  f_binary_visits += other.binary_visits;
  f_binary_propagations += other.binary_propagations;
  f_binary_conflicts += other.binary_conflicts;
  f_learned_literals_before_minimization += other.learned_literals_before_minimization;
  f_learned_literals_removed += other.learned_literals_removed;
  f_dwarf_scans += other.dwarf_scans;
  f_learned_literals_shrunk += other.learned_literals_shrunk;
  f_garbage_collections += other.garbage_collections;
  f_clauses_relocated += other.clauses_relocated;
  f_watcher_clause_remaps += other.watcher_clause_remaps;
  f_binary_clause_remaps += other.binary_clause_remaps;
  f_native_cardinality_propagations += other.native_cardinality_propagations;
  f_native_cardinality_conflicts += other.native_cardinality_conflicts;
  f_long_clause_literal_scans += other.long_clause_literal_scans;
  f_learned_lbd_updates += other.learned_lbd_updates;
  f_subsumed_clauses += other.subsumed_clauses;
  f_exported_clauses += other.exported_clauses;
  f_imported_clauses += other.imported_clauses;
  f_binary_clauses_simplified += other.binary_clauses_simplified;
  f_inprocess_rounds += other.inprocess_rounds;
  f_inprocess_propagations += other.inprocess_propagations;
  f_root_simplified_clauses += other.root_simplified_clauses;
  f_probes += other.probes;
  f_failed_literals += other.failed_literals;
  f_vivify_checks += other.vivify_checks;
  f_vivified_clauses += other.vivified_clauses;
  f_vivified_literals += other.vivified_literals;
  f_inprocess_subsumed += other.inprocess_subsumed;
  f_strengthened_clauses += other.strengthened_clauses;
  f_eliminated_variables += other.eliminated_variables;
  f_resolvents += other.resolvents;
  f_gates += other.gates;
  f_substituted_variables += other.substituted_variables;
  f_subsume_steps += other.subsume_steps;
  f_eliminate_steps += other.eliminate_steps;
  f_gate_detection_steps += other.gate_detection_steps;
  f_root_simplify_calls += other.root_simplify_calls;
  f_root_simplify_scans += other.root_simplify_scans;
  f_root_simplify_literals += other.root_simplify_literals;
  f_slice_scan_steps += other.slice_scan_steps;
  f_search_ns += other.search_ns;
  f_proof_record_ns += other.proof_record_ns;
  f_mode_switches += other.mode_switches;
  f_stable_conflicts += other.stable_conflicts;
  f_rephases += other.rephases;
  f_cold_restarts += other.cold_restarts;
  f_stall_triggers += other.stall_triggers;
  f_focused_vmtf_conflicts += other.focused_vmtf_conflicts;
  f_walk_flips += other.walk_flips;
  f_walk_improved += other.walk_improved;
  f_focused_mode_ns += other.focused_mode_ns;
  f_stable_mode_ns += other.stable_mode_ns;
  f_focused_mode_conflicts += other.focused_mode_conflicts;
  f_stable_mode_conflicts += other.stable_mode_conflicts;
  f_focused_mode_propagations += other.focused_mode_propagations;
  f_stable_mode_propagations += other.stable_mode_propagations;
  f_sc_decisions += other.sc_decisions;
  f_mc_decisions += other.mc_decisions;
  f_clean_decisions += other.clean_decisions;
  f_sc_learned += other.sc_learned;
  f_mc_learned += other.mc_learned;
  f_sc_learned_lbd_sum += other.sc_learned_lbd_sum;
  f_mc_learned_lbd_sum += other.mc_learned_lbd_sum;
  f_sd0_learned_n_struct += other.sd0_learned_n_struct;
  f_sd0_learned_n_sim += other.sd0_learned_n_sim;
  f_sd0_learned_n_other += other.sd0_learned_n_other;
  f_sd0_lbd_sum_struct += other.sd0_lbd_sum_struct;
  f_sd0_lbd_sum_sim += other.sd0_lbd_sum_sim;
  f_sd0_lbd_sum_other += other.sd0_lbd_sum_other;
  f_sd0_lbd_le6_n_struct += other.sd0_lbd_le6_n_struct;
  f_sd0_lbd_le6_n_sim += other.sd0_lbd_le6_n_sim;
  f_sd0_lbd_le6_n_other += other.sd0_lbd_le6_n_other;
  f_sd0_size_sum_struct += other.sd0_size_sum_struct;
  f_sd0_size_sum_sim += other.sd0_size_sum_sim;
  f_sd0_size_sum_other += other.sd0_size_sum_other;
  f_sd0_trail_n_struct += other.sd0_trail_n_struct;
  f_sd0_trail_n_sim += other.sd0_trail_n_sim;
  f_sd0_trail_n_other += other.sd0_trail_n_other;
  f_sd0_conf_n_struct += other.sd0_conf_n_struct;
  f_sd0_conf_n_sim += other.sd0_conf_n_sim;
  f_sd0_conf_n_other += other.sd0_conf_n_other;
  f_sd0_btlevel_sum_struct += other.sd0_btlevel_sum_struct;
  f_sd0_btlevel_sum_sim += other.sd0_btlevel_sum_sim;
  f_sd0_btlevel_sum_other += other.sd0_btlevel_sum_other;
  f_sd0_margin_n += other.sd0_margin_n;
  f_sd0_margin_hist0 += other.sd0_margin_hist0;
  f_sd0_margin_hist1 += other.sd0_margin_hist1;
  f_sd0_margin_hist2 += other.sd0_margin_hist2;
  f_sd0_margin_hist3 += other.sd0_margin_hist3;
  f_sd0_margin_hist4 += other.sd0_margin_hist4;
  f_sd0_anomaly_learned_mismatch += other.sd0_anomaly_learned_mismatch;
  f_sd0_anomaly_margin_zero += other.sd0_anomaly_margin_zero;
  f_sd0_census_enabled += other.sd0_census_enabled;
  f_ge_rows_touched += other.ge_rows_touched;
  f_ge_row_entries_scanned += other.ge_row_entries_scanned;
  f_ge_wordops += other.ge_wordops;
  f_ge_det_visits_prim += other.ge_det_visits_prim;
  f_ge_det_visits_win += other.ge_det_visits_win;
  f_ge_abstain_cap_visits_prim += other.ge_abstain_cap_visits_prim;
  f_ge_abstain_cap_visits_win += other.ge_abstain_cap_visits_win;
  f_ge_abstain_matrix_cap += other.ge_abstain_matrix_cap;
  f_propagate_ns += other.propagate_ns;
  f_minimize_ns += other.minimize_ns;
  f_reduce_database_ns += other.reduce_database_ns;
  f_garbage_collect_ns += other.garbage_collect_ns;
  f_phase_timing_enabled += other.phase_timing_enabled;
}

std::string Solver::format_proof() const {
  // Appends in place; format_clause built a temporary string per step.
  std::string proof;
  char buffer[16];
  for (const auto& step : proof_steps_) {
    if (step.deletion) proof += "d ";
    for (int literal : step.literals) {
      const auto end = std::to_chars(buffer, buffer + sizeof(buffer), literal).ptr;
      proof.append(buffer, end);
      proof.push_back(' ');
    }
    proof += "0\n";
  }
  return proof;
}

std::string Solver::drup_proof() const {
  if (!proof_enabled_ || !last_call_unsat_) return {};
  std::string proof = format_proof();
  // solve() logged the final lemma: the empty clause after a refutation without
  // assumptions, or the negated assumptions after a cube refutation.
  return proof;
}

std::string Solver::drup_lemmas() const { return format_proof(); }

void Solver::write_lrup(std::ostream& output) const {
  if (!lrup_enabled_ || !last_call_unsat_ || lrup_steps_.empty() ||
      lrup_steps_.last_is_deletion())
    throw std::logic_error("no complete LRUP refutation is available");
  write_lrup_steps(output, static_cast<std::size_t>(input_clause_count_), lrup_steps_);
}

void Solver::write_lrup_binary(std::ostream& output) const {
  if (!lrup_enabled_ || !last_call_unsat_ || lrup_steps_.empty() ||
      lrup_steps_.last_is_deletion())
    throw std::logic_error("no LRUP refutation available");
  write_lrup_binary_steps(output, static_cast<std::size_t>(input_clause_count_), lrup_steps_);
}

std::vector<DrupStep> Solver::take_drup_steps() && {
  proof_enabled_ = false;
  return std::move(proof_steps_);
}

LrupLog Solver::take_lrup_steps() && {
  lrup_enabled_ = false;
  return std::move(lrup_steps_);
}

LrupLog Solver::take_lrup_refutation() && {
  if (!lrup_enabled_ || !last_call_unsat_ || lrup_steps_.empty() ||
      lrup_steps_.last_is_deletion())
    throw std::logic_error("no complete LRUP refutation is available");
  return std::move(*this).take_lrup_steps();
}

} // namespace synsat
