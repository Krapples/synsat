#include "drup_check.hpp"
#include "synsat.hpp"
#include "synsat_c_api.h"
#include "synsat/version.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

struct SynsatHandle {
  synsat::Solver solver;
  // Latched when an operation fails internally. A failure can leave the
  // solver mid-update, so a poisoned handle refuses further work (except
  // interrupt/clear/destroy) instead of risking use of inconsistent state.
  bool failed = false;
};

namespace {
synsat::Solver* get(SynsatHandle* handle) {
  return handle && !handle->failed ? &handle->solver : nullptr;
}
void fail(SynsatHandle* handle) {
  if (handle) handle->failed = true;
}
template <class Action>
void guarded(SynsatHandle* handle, Action&& action) {
  if (auto* solver = get(handle)) {
    try {
      action(*solver);
    } catch (...) {
      fail(handle);
    }
  }
}

// DIMACS loading reuses synsat::read_dimacs (certificates/drup_check.cpp,
// declared in certificates/drup_check.hpp), already linked into every
// synsat_core consumer via synsat_certificates. The CLI parser (cdcl/main.cpp) is in an anonymous
// namespace inside the executable and cannot be linked from here, so the
// small adapters below bring the reused parser to the CLI's acceptance
// rules: a header is required (the reused parser also accepts headerless
// clause lists for its checker callers), a '%' token ends the input
// (the CLI breaks there; the reused parser rejects '%'), and literals
// are capped at the solver's dense budget before anything is added.
// The reused parser itself enforces the exact declared clause count and
// the declared variable bound whenever a header is present.
constexpr int kDimacsMaxVariable = 1 << 24;       // Solver dense budget.
constexpr int kDimacsHeaderReserveCap = 1 << 20;  // CLI header reserve cap.

std::string_view dimacs_before_percent(std::string_view text) {
  bool line_start = true;  // Only whitespace seen so far on this line.
  bool in_comment = false;
  const auto is_space = [](char ch) {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\v' || ch == '\f';
  };
  for (std::size_t i = 0; i < text.size(); ++i) {
    const char ch = text[i];
    if (in_comment) {
      if (ch == '\n') { in_comment = false; line_start = true; }
      continue;
    }
    if (ch == '\n') { line_start = true; continue; }
    if (ch == '%') {
      const bool token_start =
          line_start || i == 0 || is_space(text[i - 1]) || text[i - 1] == '\n';
      if (token_start) return text.substr(0, i);
      line_start = false;
      continue;
    }
    if (is_space(ch)) continue;  // line_start survives leading whitespace.
    if (line_start && ch == 'c') in_comment = true;
    line_start = false;
  }
  return text;
}

bool parse_dimacs_text(std::string_view text,
                       std::vector<std::vector<int>>& clauses, int& declared) {
  clauses.clear();
  declared = -1;
  const std::string_view body = dimacs_before_percent(text);
  std::istringstream input{std::string(body)};
  try {
    clauses = synsat::read_dimacs(input, declared);
  } catch (...) {
    return false;
  }
  if (declared < 0) return false;  // Headerless input: the CLI requires one.
  for (const auto& clause : clauses) {
    for (const int literal : clause) {
      long long variable = literal;
      if (variable < 0) variable = -variable;
      if (variable > kDimacsMaxVariable) return false;
    }
  }
  return true;
}

int add_parsed_clauses(SynsatHandle* handle,
                       const std::vector<std::vector<int>>& clauses,
                       int declared) {
  auto* solver = get(handle);
  if (!solver) return 0;
  try {
    if (declared > 0)
      solver->reserve_inactive_variables(
          std::min(declared, kDimacsHeaderReserveCap));
    for (const auto& clause : clauses) {
      // Bypass synsat_add_clause's empty-clause no-op: a DIMACS empty
      // clause (or contradictory units) must make the solver UNSAT,
      // exactly as when the CLI feeds clauses to Solver::add_clause.
      // AddClause reporting false for such clauses is not a load error.
      (void)solver->add_clause(
          std::span<const int>(clause.data(), clause.size()));
    }
  } catch (...) {
    fail(handle);
    return 0;
  }
  return 1;
}

// Sized-schema field tables (step 1). Order must match SynsatCoreStats /
// SynsatDiagStats in synsat_c_api.h and the Python tuples in
// bindings/python/synsat.py; tools/check_stats_mirrors.py pins all three.
using StatsMember = uint64_t synsat::Stats::*;
constexpr StatsMember kCoreStatsFields[] = {
    &synsat::Stats::conflicts,
    &synsat::Stats::decisions,
    &synsat::Stats::propagations,
    &synsat::Stats::restarts,
    &synsat::Stats::reused_levels,
    &synsat::Stats::learned,
    &synsat::Stats::deleted,
    &synsat::Stats::reason_uses,
    &synsat::Stats::binary_propagations,
    &synsat::Stats::binary_conflicts,
    &synsat::Stats::garbage_collections,
    &synsat::Stats::search_ns,
    &synsat::Stats::proof_record_ns,
    &synsat::Stats::mode_switches,
    &synsat::Stats::stable_conflicts,
    &synsat::Stats::rephases,
    &synsat::Stats::focused_mode_ns,
    &synsat::Stats::stable_mode_ns,
};
constexpr StatsMember kDiagStatsFields[] = {
    &synsat::Stats::watcher_blocker_hits,
    &synsat::Stats::watcher_visits,
    &synsat::Stats::watcher_clause_fetches,
    &synsat::Stats::watcher_stale_entries,
    &synsat::Stats::watcher_relocations,
    &synsat::Stats::binary_visits,
    &synsat::Stats::learned_literals_before_minimization,
    &synsat::Stats::learned_literals_removed,
    &synsat::Stats::dwarf_scans,
    &synsat::Stats::learned_literals_shrunk,
    &synsat::Stats::clauses_relocated,
    &synsat::Stats::watcher_clause_remaps,
    &synsat::Stats::binary_clause_remaps,
    &synsat::Stats::native_cardinality_propagations,
    &synsat::Stats::native_cardinality_conflicts,
    &synsat::Stats::long_clause_literal_scans,
    &synsat::Stats::learned_lbd_updates,
    &synsat::Stats::subsumed_clauses,
    &synsat::Stats::exported_clauses,
    &synsat::Stats::imported_clauses,
    &synsat::Stats::binary_clauses_simplified,
    &synsat::Stats::inprocess_rounds,
    &synsat::Stats::inprocess_propagations,
    &synsat::Stats::root_simplified_clauses,
    &synsat::Stats::probes,
    &synsat::Stats::failed_literals,
    &synsat::Stats::vivify_checks,
    &synsat::Stats::vivified_clauses,
    &synsat::Stats::vivified_literals,
    &synsat::Stats::inprocess_subsumed,
    &synsat::Stats::strengthened_clauses,
    &synsat::Stats::eliminated_variables,
    &synsat::Stats::resolvents,
    &synsat::Stats::gates,
    &synsat::Stats::substituted_variables,
    &synsat::Stats::subsume_steps,
    &synsat::Stats::eliminate_steps,
    &synsat::Stats::gate_detection_steps,
    &synsat::Stats::root_simplify_calls,
    &synsat::Stats::root_simplify_scans,
    &synsat::Stats::root_simplify_literals,
    &synsat::Stats::slice_scan_steps,
    &synsat::Stats::cold_restarts,
    &synsat::Stats::stall_triggers,
    &synsat::Stats::focused_vmtf_conflicts,
    &synsat::Stats::walk_flips,
    &synsat::Stats::walk_improved,
    &synsat::Stats::focused_mode_conflicts,
    &synsat::Stats::stable_mode_conflicts,
    &synsat::Stats::focused_mode_propagations,
    &synsat::Stats::stable_mode_propagations,
    &synsat::Stats::sc_decisions,
    &synsat::Stats::mc_decisions,
    &synsat::Stats::clean_decisions,
    &synsat::Stats::sc_learned,
    &synsat::Stats::mc_learned,
    &synsat::Stats::sc_learned_lbd_sum,
    &synsat::Stats::mc_learned_lbd_sum,
    &synsat::Stats::sd0_learned_n_struct,
    &synsat::Stats::sd0_learned_n_sim,
    &synsat::Stats::sd0_learned_n_other,
    &synsat::Stats::sd0_lbd_sum_struct,
    &synsat::Stats::sd0_lbd_sum_sim,
    &synsat::Stats::sd0_lbd_sum_other,
    &synsat::Stats::sd0_lbd_le6_n_struct,
    &synsat::Stats::sd0_lbd_le6_n_sim,
    &synsat::Stats::sd0_lbd_le6_n_other,
    &synsat::Stats::sd0_size_sum_struct,
    &synsat::Stats::sd0_size_sum_sim,
    &synsat::Stats::sd0_size_sum_other,
    &synsat::Stats::sd0_trail_n_struct,
    &synsat::Stats::sd0_trail_n_sim,
    &synsat::Stats::sd0_trail_n_other,
    &synsat::Stats::sd0_conf_n_struct,
    &synsat::Stats::sd0_conf_n_sim,
    &synsat::Stats::sd0_conf_n_other,
    &synsat::Stats::sd0_btlevel_sum_struct,
    &synsat::Stats::sd0_btlevel_sum_sim,
    &synsat::Stats::sd0_btlevel_sum_other,
    &synsat::Stats::sd0_margin_n,
    &synsat::Stats::sd0_margin_hist0,
    &synsat::Stats::sd0_margin_hist1,
    &synsat::Stats::sd0_margin_hist2,
    &synsat::Stats::sd0_margin_hist3,
    &synsat::Stats::sd0_margin_hist4,
    &synsat::Stats::sd0_anomaly_learned_mismatch,
    &synsat::Stats::sd0_anomaly_margin_zero,
    &synsat::Stats::sd0_census_enabled,
    &synsat::Stats::ge_rows_touched,
    &synsat::Stats::ge_row_entries_scanned,
    &synsat::Stats::ge_wordops,
    &synsat::Stats::ge_det_visits_prim,
    &synsat::Stats::ge_det_visits_win,
    &synsat::Stats::ge_abstain_cap_visits_prim,
    &synsat::Stats::ge_abstain_cap_visits_win,
    &synsat::Stats::ge_abstain_matrix_cap,
    &synsat::Stats::propagate_ns,
    &synsat::Stats::minimize_ns,
    &synsat::Stats::reduce_database_ns,
    &synsat::Stats::garbage_collect_ns,
    &synsat::Stats::phase_timing_enabled,
};
static_assert(sizeof(kCoreStatsFields) / sizeof(kCoreStatsFields[0]) ==
              SYNSAT_CORE_STATS_FIELD_COUNT);
static_assert(sizeof(kDiagStatsFields) / sizeof(kDiagStatsFields[0]) ==
              SYNSAT_DIAG_STATS_FIELD_COUNT);
}  // namespace

extern "C" {
const char* synsat_version(void) { return SYNSAT_VERSION_STRING; }

uint32_t synsat_stats_size(void) {
  return static_cast<uint32_t>(sizeof(SynsatStats));
}

SynsatHandle* synsat_create(int reduce_policy) {
  try {
    auto handle = std::make_unique<SynsatHandle>();
    if (reduce_policy >= SYNSAT_REDUCE_LBD && reduce_policy <= SYNSAT_REDUCE_KISSAT)
      handle->solver.set_reduce_policy(static_cast<synsat::ReducePolicy>(reduce_policy));
    return handle.release();
  } catch (...) { return nullptr; }
}

void synsat_destroy(SynsatHandle* handle) { delete handle; }

int synsat_add_clause(SynsatHandle* handle, const int* literals, size_t count) {
  auto* solver = get(handle);
  if (!solver || count == 0) return 0;
  if (!literals) return 0;
  // An empty or all-zero clause is a clean no-op at this layer: return 0
  // without installing a clause or latching the solver UNSAT. A zero
  // embedded in a non-empty clause falls through; the solver strips it.
  if (std::all_of(literals, literals + count, [](int lit) { return lit == 0; }))
    return 0;
  try {
    return solver->add_clause(std::span<const int>(literals, count)) ? 1 : 0;
  }
  catch (...) {
    fail(handle);
    return 0;
  }
}

int synsat_load_dimacs_string(SynsatHandle* handle, const char* text) {
  if (!get(handle) || !text) return 0;
  std::vector<std::vector<int>> clauses;
  int declared = -1;
  if (!parse_dimacs_text(text, clauses, declared)) return 0;
  return add_parsed_clauses(handle, clauses, declared);
}

int synsat_load_dimacs(SynsatHandle* handle, const char* path) {
  if (!get(handle) || !path) return 0;
  std::ifstream input(path, std::ios::binary);
  if (!input) return 0;
  const std::string text{std::istreambuf_iterator<char>(input),
                         std::istreambuf_iterator<char>()};
  if (input.bad()) return 0;
  std::vector<std::vector<int>> clauses;
  int declared = -1;
  if (!parse_dimacs_text(text, clauses, declared)) return 0;
  return add_parsed_clauses(handle, clauses, declared);
}

void synsat_set_variable_scope(SynsatHandle* handle, int variable, int role, int gate, int row) {
  auto* solver = get(handle);
  if (!solver || role < 0 || role > 6) return;
  // An out-of-range variable or allocation failure must stay inside the C++
  // implementation.
  try {
    solver->set_variable_scope(variable, {static_cast<synsat::VarRole>(role), gate, row});
  } catch (...) {
    fail(handle);
  }
}

void synsat_set_reduce_interval(SynsatHandle* handle, uint64_t learned_clause_interval) {
  guarded(handle, [learned_clause_interval](synsat::Solver& solver) {
    solver.set_reduce_interval(learned_clause_interval);
  });
}

void synsat_set_restart_policy(SynsatHandle* handle, int restart_policy) {
  if (restart_policy < 0 || restart_policy > 2) return;
  guarded(handle, [restart_policy](synsat::Solver& solver) {
    solver.set_restart_policy(static_cast<synsat::RestartPolicy>(restart_policy));
  });
}

void synsat_set_synthesis_branching(SynsatHandle* handle, int enabled) {
  guarded(handle, [enabled](synsat::Solver& solver) {
    solver.set_synthesis_branching(enabled != 0);
  });
}

void synsat_set_clause_subsumption(SynsatHandle* handle, int enabled) {
  guarded(handle, [enabled](synsat::Solver& solver) {
    solver.set_clause_subsumption(enabled != 0);
  });
}

void synsat_set_binary_implication_simplification(SynsatHandle* handle, int enabled) {
  guarded(handle, [enabled](synsat::Solver& solver) {
    solver.set_binary_implication_simplification(enabled != 0);
  });
}

void synsat_set_blocking_literals(SynsatHandle* handle, int enabled) {
  guarded(handle, [enabled](synsat::Solver& solver) {
    solver.set_blocking_literals(enabled != 0);
  });
}

void synsat_set_clause_minimization(SynsatHandle* handle, int enabled) {
  guarded(handle, [enabled](synsat::Solver& solver) {
    solver.set_clause_minimization(enabled != 0);
  });
}

void synsat_set_proof_enabled(SynsatHandle* handle, int enabled) {
  guarded(handle, [enabled](synsat::Solver& solver) {
    solver.set_proof_enabled(enabled != 0);
  });
}

void synsat_enable_lrup(SynsatHandle* handle) {
  // Throws (poisoning via guarded) when clauses already exist or DRUP
  // recording is on, exactly like Solver::enable_lrup requires.
  guarded(handle, [](synsat::Solver& solver) { solver.enable_lrup(); });
}

void synsat_set_limits(SynsatHandle* handle, uint64_t conflict_limit, uint64_t propagation_limit) {
  guarded(handle, [conflict_limit, propagation_limit](synsat::Solver& solver) {
    solver.set_limits(conflict_limit, propagation_limit);
  });
}

int synsat_solve(SynsatHandle* handle, const int* assumptions, size_t count) {
  auto* solver = get(handle);
  if (!solver || (count && !assumptions)) return SYNSAT_UNKNOWN;
  try {
    std::vector<int> input;
    if (count) input.assign(assumptions, assumptions + count);
    return static_cast<int>(solver->solve(input));
  } catch (...) {
    fail(handle);
    return SYNSAT_UNKNOWN;
  }
}

size_t synsat_copy_model(SynsatHandle* handle, int* output, size_t capacity) {
  auto* solver = get(handle);
  if (!solver) return 0;
  const auto& model = solver->model();
  if (output) std::copy_n(model.begin(), std::min(capacity, model.size()), output);
  return model.size();
}

size_t synsat_copy_core(SynsatHandle* handle, int* output, size_t capacity) {
  auto* solver = get(handle);
  if (!solver) return 0;
  const auto& core = solver->assumption_core();
  if (output) std::copy_n(core.begin(), std::min(capacity, core.size()), output);
  return core.size();
}

size_t synsat_copy_lrup_proof(SynsatHandle* handle, char* output, size_t capacity) {
  auto* solver = get(handle);
  if (!solver) return 0;
  std::string proof;
  try {
    // Non-consuming equivalent of take_lrup_refutation(): write_lrup
    // serializes the same steps under the same completeness condition,
    // but the handle stays usable and the copy is repeatable.
    std::ostringstream stream;
    solver->write_lrup(stream);
    proof = stream.str();
  } catch (const std::logic_error&) {
    // No complete LRUP refutation (LRUP off, last solve not UNSAT, or no
    // steps recorded): an empty proof, required size 1 incl. NUL. This
    // is not an internal failure -- mirror synsat_copy_proof's empty
    // proof instead of poisoning the handle.
    return 1;
  } catch (...) {
    fail(handle);
    return 0;
  }
  const size_t required = proof.size() + 1;
  if (output && capacity) {
    const size_t copied = std::min(proof.size(), capacity - 1);
    std::copy_n(proof.data(), copied, output);
    output[copied] = '\0';
  }
  return required;
}

size_t synsat_copy_proof(SynsatHandle* handle, char* output, size_t capacity) {
  auto* solver = get(handle);
  if (!solver) return 0;
  std::string proof;
  try {
    proof = solver->drup_proof();
  } catch (...) {
    fail(handle);
    return 0;
  }
  const size_t required = proof.size() + 1;
  if (output && capacity) {
    const size_t copied = std::min(proof.size(), capacity - 1);
    std::copy_n(proof.data(), copied, output);
    output[copied] = '\0';
  }
  return required;
}

static_assert(sizeof(SynsatStats) ==
              SYNSAT_STATS_FIELD_COUNT * sizeof(std::uint64_t));
// Legacy is frozen at 114 fields: it is a strict prefix of the C++
// Stats (119 after the diag-only phase timers), never grown again.
// The legacy writer below therefore stays byte-identical while the
// sized diag schema carries the appended fields.
static_assert(synsat::kStatsFieldCount == 119);
static_assert(SYNSAT_STATS_FIELD_COUNT == 114);
static_assert(offsetof(synsat::Stats, ge_abstain_matrix_cap) ==
              (SYNSAT_STATS_FIELD_COUNT - 1) * sizeof(std::uint64_t));
static_assert(offsetof(synsat::Stats, phase_timing_enabled) ==
              (synsat::kStatsFieldCount - 1) * sizeof(std::uint64_t));
static_assert(sizeof(synsat::Stats) ==
              synsat::kStatsFieldCount * sizeof(std::uint64_t));
// Per-field offset pins (first/middle/last per struct): a transposition
// keeps total size, so size alone cannot catch it. The full ordered lists
// are pinned by tools/check_stats_mirrors.py against every mirror.
static_assert(offsetof(SynsatStats, conflicts) == 0);
static_assert(offsetof(SynsatStats, search_ns) == 53 * sizeof(std::uint64_t));
static_assert(offsetof(SynsatStats, ge_abstain_matrix_cap) ==
              113 * sizeof(std::uint64_t));
static_assert(offsetof(SynsatCoreStats, conflicts) == 4 * sizeof(std::uint64_t));
static_assert(offsetof(SynsatCoreStats, stable_mode_ns) ==
              21 * sizeof(std::uint64_t));
static_assert(offsetof(SynsatDiagStats, watcher_blocker_hits) ==
              4 * sizeof(std::uint64_t));
static_assert(offsetof(SynsatDiagStats, ge_abstain_matrix_cap) ==
              99 * sizeof(std::uint64_t));
static_assert(offsetof(SynsatDiagStats, phase_timing_enabled) ==
              104 * sizeof(std::uint64_t));
static_assert(sizeof(SynsatCoreStats) ==
              (4u + SYNSAT_CORE_STATS_FIELD_COUNT) * sizeof(std::uint64_t));
static_assert(sizeof(SynsatDiagStats) ==
              (4u + SYNSAT_DIAG_STATS_FIELD_COUNT) * sizeof(std::uint64_t));

int synsat_get_stats(SynsatHandle* handle, SynsatStats* output) {
  auto* solver = get(handle);
  if (!solver || !output) return 0;
  const synsat::Stats stats = solver->stats();
  // Field-by-field (not a positional aggregate), in Stats order.
  output->conflicts = stats.conflicts;
  output->decisions = stats.decisions;
  output->propagations = stats.propagations;
  output->restarts = stats.restarts;
  output->reused_levels = stats.reused_levels;
  output->learned = stats.learned;
  output->deleted = stats.deleted;
  output->reason_uses = stats.reason_uses;
  output->watcher_blocker_hits = stats.watcher_blocker_hits;
  output->watcher_visits = stats.watcher_visits;
  output->watcher_clause_fetches = stats.watcher_clause_fetches;
  output->watcher_stale_entries = stats.watcher_stale_entries;
  output->watcher_relocations = stats.watcher_relocations;
  output->binary_visits = stats.binary_visits;
  output->binary_propagations = stats.binary_propagations;
  output->binary_conflicts = stats.binary_conflicts;
  output->learned_literals_before_minimization = stats.learned_literals_before_minimization;
  output->learned_literals_removed = stats.learned_literals_removed;
  output->dwarf_scans = stats.dwarf_scans;
  output->learned_literals_shrunk = stats.learned_literals_shrunk;
  output->garbage_collections = stats.garbage_collections;
  output->clauses_relocated = stats.clauses_relocated;
  output->watcher_clause_remaps = stats.watcher_clause_remaps;
  output->binary_clause_remaps = stats.binary_clause_remaps;
  output->native_cardinality_propagations = stats.native_cardinality_propagations;
  output->native_cardinality_conflicts = stats.native_cardinality_conflicts;
  output->long_clause_literal_scans = stats.long_clause_literal_scans;
  output->learned_lbd_updates = stats.learned_lbd_updates;
  output->subsumed_clauses = stats.subsumed_clauses;
  output->exported_clauses = stats.exported_clauses;
  output->imported_clauses = stats.imported_clauses;
  output->binary_clauses_simplified = stats.binary_clauses_simplified;
  output->inprocess_rounds = stats.inprocess_rounds;
  output->inprocess_propagations = stats.inprocess_propagations;
  output->root_simplified_clauses = stats.root_simplified_clauses;
  output->probes = stats.probes;
  output->failed_literals = stats.failed_literals;
  output->vivify_checks = stats.vivify_checks;
  output->vivified_clauses = stats.vivified_clauses;
  output->vivified_literals = stats.vivified_literals;
  output->inprocess_subsumed = stats.inprocess_subsumed;
  output->strengthened_clauses = stats.strengthened_clauses;
  output->eliminated_variables = stats.eliminated_variables;
  output->resolvents = stats.resolvents;
  output->gates = stats.gates;
  output->substituted_variables = stats.substituted_variables;
  output->subsume_steps = stats.subsume_steps;
  output->eliminate_steps = stats.eliminate_steps;
  output->gate_detection_steps = stats.gate_detection_steps;
  output->root_simplify_calls = stats.root_simplify_calls;
  output->root_simplify_scans = stats.root_simplify_scans;
  output->root_simplify_literals = stats.root_simplify_literals;
  output->slice_scan_steps = stats.slice_scan_steps;
  output->search_ns = stats.search_ns;
  output->proof_record_ns = stats.proof_record_ns;
  output->mode_switches = stats.mode_switches;
  output->stable_conflicts = stats.stable_conflicts;
  output->rephases = stats.rephases;
  output->cold_restarts = stats.cold_restarts;
  output->stall_triggers = stats.stall_triggers;
  output->focused_vmtf_conflicts = stats.focused_vmtf_conflicts;
  output->walk_flips = stats.walk_flips;
  output->walk_improved = stats.walk_improved;
  output->focused_mode_ns = stats.focused_mode_ns;
  output->stable_mode_ns = stats.stable_mode_ns;
  output->focused_mode_conflicts = stats.focused_mode_conflicts;
  output->stable_mode_conflicts = stats.stable_mode_conflicts;
  output->focused_mode_propagations = stats.focused_mode_propagations;
  output->stable_mode_propagations = stats.stable_mode_propagations;
  output->sc_decisions = stats.sc_decisions;
  output->mc_decisions = stats.mc_decisions;
  output->clean_decisions = stats.clean_decisions;
  output->sc_learned = stats.sc_learned;
  output->mc_learned = stats.mc_learned;
  output->sc_learned_lbd_sum = stats.sc_learned_lbd_sum;
  output->mc_learned_lbd_sum = stats.mc_learned_lbd_sum;
  output->sd0_learned_n_struct = stats.sd0_learned_n_struct;
  output->sd0_learned_n_sim = stats.sd0_learned_n_sim;
  output->sd0_learned_n_other = stats.sd0_learned_n_other;
  output->sd0_lbd_sum_struct = stats.sd0_lbd_sum_struct;
  output->sd0_lbd_sum_sim = stats.sd0_lbd_sum_sim;
  output->sd0_lbd_sum_other = stats.sd0_lbd_sum_other;
  output->sd0_lbd_le6_n_struct = stats.sd0_lbd_le6_n_struct;
  output->sd0_lbd_le6_n_sim = stats.sd0_lbd_le6_n_sim;
  output->sd0_lbd_le6_n_other = stats.sd0_lbd_le6_n_other;
  output->sd0_size_sum_struct = stats.sd0_size_sum_struct;
  output->sd0_size_sum_sim = stats.sd0_size_sum_sim;
  output->sd0_size_sum_other = stats.sd0_size_sum_other;
  output->sd0_trail_n_struct = stats.sd0_trail_n_struct;
  output->sd0_trail_n_sim = stats.sd0_trail_n_sim;
  output->sd0_trail_n_other = stats.sd0_trail_n_other;
  output->sd0_conf_n_struct = stats.sd0_conf_n_struct;
  output->sd0_conf_n_sim = stats.sd0_conf_n_sim;
  output->sd0_conf_n_other = stats.sd0_conf_n_other;
  output->sd0_btlevel_sum_struct = stats.sd0_btlevel_sum_struct;
  output->sd0_btlevel_sum_sim = stats.sd0_btlevel_sum_sim;
  output->sd0_btlevel_sum_other = stats.sd0_btlevel_sum_other;
  output->sd0_margin_n = stats.sd0_margin_n;
  output->sd0_margin_hist0 = stats.sd0_margin_hist0;
  output->sd0_margin_hist1 = stats.sd0_margin_hist1;
  output->sd0_margin_hist2 = stats.sd0_margin_hist2;
  output->sd0_margin_hist3 = stats.sd0_margin_hist3;
  output->sd0_margin_hist4 = stats.sd0_margin_hist4;
  output->sd0_anomaly_learned_mismatch = stats.sd0_anomaly_learned_mismatch;
  output->sd0_anomaly_margin_zero = stats.sd0_anomaly_margin_zero;
  output->sd0_census_enabled = stats.sd0_census_enabled;
  output->ge_rows_touched = stats.ge_rows_touched;
  output->ge_row_entries_scanned = stats.ge_row_entries_scanned;
  output->ge_wordops = stats.ge_wordops;
  output->ge_det_visits_prim = stats.ge_det_visits_prim;
  output->ge_det_visits_win = stats.ge_det_visits_win;
  output->ge_abstain_cap_visits_prim = stats.ge_abstain_cap_visits_prim;
  output->ge_abstain_cap_visits_win = stats.ge_abstain_cap_visits_win;
  output->ge_abstain_matrix_cap = stats.ge_abstain_matrix_cap;
  return 1;
}

uint32_t synsat_stats_schema_version(uint32_t kind) {
  if (kind == SYNSAT_STATS_KIND_CORE) return SYNSAT_CORE_STATS_SCHEMA_VERSION;
  if (kind == SYNSAT_STATS_KIND_DIAG) return SYNSAT_DIAG_STATS_SCHEMA_VERSION;
  return 0;
}

size_t synsat_get_stats_sized(SynsatHandle* handle, uint32_t kind,
                              uint32_t want_schema, void* out,
                              size_t capacity) {
  auto* solver = get(handle);
  if (!solver) return 0;
  const StatsMember* fields = nullptr;
  size_t field_count = 0;
  uint32_t current = 0;
  if (kind == SYNSAT_STATS_KIND_CORE) {
    fields = kCoreStatsFields;
    field_count = SYNSAT_CORE_STATS_FIELD_COUNT;
    current = SYNSAT_CORE_STATS_SCHEMA_VERSION;
  } else if (kind == SYNSAT_STATS_KIND_DIAG) {
    fields = kDiagStatsFields;
    field_count = SYNSAT_DIAG_STATS_FIELD_COUNT;
    current = SYNSAT_DIAG_STATS_SCHEMA_VERSION;
  } else {
    return 0;
  }
  const size_t required = (4 + field_count) * sizeof(uint64_t);
  if (!out || capacity == 0) return required;
  if (capacity < 4 * sizeof(uint64_t)) return required;  // no partial header
  const uint32_t used_schema =
      want_schema == 0 ? current : std::min(want_schema, current);
  // Append-only schemas: a caller asking for an older schema gets only
  // the fields that schema had. Schema 1 is the first schema of each
  // kind, so want_schema < current has no earlier field set to serve
  // yet (future bumps add per-version counts here); header still
  // reports the full current required size.
  const size_t fields_to_write = (used_schema == current) ? field_count : 0;
  const synsat::Stats stats = solver->stats();
  std::vector<uint64_t> words(4 + field_count, 0);
  words[0] = used_schema;
  words[1] = required;
  words[2] = 4 + field_count;
  words[3] = 0;
  for (size_t i = 0; i < fields_to_write; ++i) words[4 + i] = stats.*fields[i];
  const size_t to_copy = std::min(capacity, required);
  std::memcpy(out, words.data(), to_copy);  // never beyond capacity
  return required;
}

int synsat_variable_count(SynsatHandle* handle) {
  auto* solver = get(handle);
  return solver ? solver->variable_count() : 0;
}

int synsat_clause_count(SynsatHandle* handle) {
  auto* solver = get(handle);
  return solver ? solver->clause_count() : 0;
}

void synsat_interrupt(SynsatHandle* handle) {
  if (handle) handle->solver.interrupt();
}

void synsat_clear_interrupt(SynsatHandle* handle) {
  if (handle) handle->solver.clear_interrupt();
}
} // extern "C"
