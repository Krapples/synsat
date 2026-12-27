/* cf_stats.h - CfStats: 119 uint64_t fields transliterated from
 * cdcl/synsat.hpp Stats (plan 3.1/3.2). Field order preserved so
 * add_stats is a flat per-field add. */
#ifndef CFULL_CF_STATS_H
#define CFULL_CF_STATS_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wpre-c11-compat"
#endif

typedef struct {
  uint64_t conflicts;
  uint64_t decisions;
  uint64_t propagations;
  uint64_t restarts;
  uint64_t reused_levels;
  uint64_t learned;
  uint64_t deleted;
  uint64_t reason_uses;
  uint64_t watcher_blocker_hits;
  uint64_t watcher_visits;
  uint64_t watcher_clause_fetches;
  uint64_t watcher_stale_entries;
  uint64_t watcher_relocations;
  uint64_t binary_visits;
  uint64_t binary_propagations;
  uint64_t binary_conflicts;
  uint64_t learned_literals_before_minimization;
  uint64_t learned_literals_removed;
  uint64_t dwarf_scans;
  uint64_t learned_literals_shrunk;
  uint64_t garbage_collections;
  uint64_t clauses_relocated;
  uint64_t watcher_clause_remaps;
  uint64_t binary_clause_remaps;
  uint64_t native_cardinality_propagations;
  uint64_t native_cardinality_conflicts;
  uint64_t long_clause_literal_scans;
  uint64_t learned_lbd_updates;
  uint64_t subsumed_clauses;
  uint64_t exported_clauses;
  uint64_t imported_clauses;
  uint64_t binary_clauses_simplified;
  uint64_t inprocess_rounds;
  uint64_t inprocess_propagations;
  uint64_t root_simplified_clauses;
  uint64_t probes;
  uint64_t failed_literals;
  uint64_t vivify_checks;
  uint64_t vivified_clauses;
  uint64_t vivified_literals;
  uint64_t inprocess_subsumed;
  uint64_t strengthened_clauses;
  uint64_t eliminated_variables;
  uint64_t resolvents;
  uint64_t gates;
  uint64_t substituted_variables;
  uint64_t subsume_steps;
  uint64_t eliminate_steps;
  uint64_t gate_detection_steps;
  uint64_t root_simplify_calls;
  uint64_t root_simplify_scans;
  uint64_t root_simplify_literals;
  uint64_t slice_scan_steps;
  uint64_t search_ns;
  uint64_t proof_record_ns;
  uint64_t mode_switches;
  uint64_t stable_conflicts;
  uint64_t rephases;
  uint64_t cold_restarts;
  uint64_t stall_triggers;
  uint64_t focused_vmtf_conflicts;
  uint64_t walk_flips;
  uint64_t walk_improved;
  uint64_t focused_mode_ns;
  uint64_t stable_mode_ns;
  uint64_t focused_mode_conflicts;
  uint64_t stable_mode_conflicts;
  uint64_t focused_mode_propagations;
  uint64_t stable_mode_propagations;
  uint64_t sc_decisions;
  uint64_t mc_decisions;
  uint64_t clean_decisions;
  uint64_t sc_learned;
  uint64_t mc_learned;
  uint64_t sc_learned_lbd_sum;
  uint64_t mc_learned_lbd_sum;
  uint64_t sd0_learned_n_struct;
  uint64_t sd0_learned_n_sim;
  uint64_t sd0_learned_n_other;
  uint64_t sd0_lbd_sum_struct;
  uint64_t sd0_lbd_sum_sim;
  uint64_t sd0_lbd_sum_other;
  uint64_t sd0_lbd_le6_n_struct;
  uint64_t sd0_lbd_le6_n_sim;
  uint64_t sd0_lbd_le6_n_other;
  uint64_t sd0_size_sum_struct;
  uint64_t sd0_size_sum_sim;
  uint64_t sd0_size_sum_other;
  uint64_t sd0_trail_n_struct;
  uint64_t sd0_trail_n_sim;
  uint64_t sd0_trail_n_other;
  uint64_t sd0_conf_n_struct;
  uint64_t sd0_conf_n_sim;
  uint64_t sd0_conf_n_other;
  uint64_t sd0_btlevel_sum_struct;
  uint64_t sd0_btlevel_sum_sim;
  uint64_t sd0_btlevel_sum_other;
  uint64_t sd0_margin_n;
  uint64_t sd0_margin_hist0;
  uint64_t sd0_margin_hist1;
  uint64_t sd0_margin_hist2;
  uint64_t sd0_margin_hist3;
  uint64_t sd0_margin_hist4;
  uint64_t sd0_anomaly_learned_mismatch;
  uint64_t sd0_anomaly_margin_zero;
  uint64_t sd0_census_enabled;
  uint64_t ge_rows_touched;
  uint64_t ge_row_entries_scanned;
  uint64_t ge_wordops;
  uint64_t ge_det_visits_prim;
  uint64_t ge_det_visits_win;
  uint64_t ge_abstain_cap_visits_prim;
  uint64_t ge_abstain_cap_visits_win;
  uint64_t ge_abstain_matrix_cap;
  uint64_t propagate_ns;
  uint64_t minimize_ns;
  uint64_t reduce_database_ns;
  uint64_t garbage_collect_ns;
  uint64_t phase_timing_enabled;
} CfStats;

#define CF_STATS_FIELD_COUNT 119
_Static_assert(sizeof(CfStats) == CF_STATS_FIELD_COUNT * sizeof(uint64_t),
               "CfStats must be 119 uint64_t fields");

static inline void cf_stats_add(CfStats* dst, const CfStats* src) {
  uint64_t* d = (uint64_t*)dst;
  const uint64_t* s = (const uint64_t*)src;
  for (size_t i = 0; i < CF_STATS_FIELD_COUNT; i++) d[i] += s[i];
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#endif /* CFULL_CF_STATS_H */
