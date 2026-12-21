#include "synsat.hpp"

#include <cstdint>
#include <iostream>

// Distinct value per field (a = 1000 + index, b = 2000 + index, so the
// sum must be 3000 + 2*index) so a transposed, duplicated, or omitted
// += line in Stats::add_stats cannot pass. The field lists in this
// file, in synsat.hpp, and in Stats::add_stats are three independent
// enumerations; the structured-binding arity guard in synsat.cpp is
// the fourth check (compile time).
int main() {
  static_assert(synsat::kStatsFieldCount == 119);
  static_assert(sizeof(synsat::Stats) == 119 * sizeof(std::uint64_t));
  int failures = 0;
  const auto expect = [&failures](std::uint64_t actual, std::uint64_t expected,
                                  const char* name) {
    if (actual != expected) {
      std::cerr << "Stats::add_stats: " << name << " is " << actual
                << ", expected " << expected << '\n';
      ++failures;
    }
  };

  synsat::Stats a{}, b{};
  a.conflicts = 1000; b.conflicts = 2000;
  a.decisions = 1001; b.decisions = 2001;
  a.propagations = 1002; b.propagations = 2002;
  a.restarts = 1003; b.restarts = 2003;
  a.reused_levels = 1004; b.reused_levels = 2004;
  a.learned = 1005; b.learned = 2005;
  a.deleted = 1006; b.deleted = 2006;
  a.reason_uses = 1007; b.reason_uses = 2007;
  a.watcher_blocker_hits = 1008; b.watcher_blocker_hits = 2008;
  a.watcher_visits = 1009; b.watcher_visits = 2009;
  a.watcher_clause_fetches = 1010; b.watcher_clause_fetches = 2010;
  a.watcher_stale_entries = 1011; b.watcher_stale_entries = 2011;
  a.watcher_relocations = 1012; b.watcher_relocations = 2012;
  a.binary_visits = 1013; b.binary_visits = 2013;
  a.binary_propagations = 1014; b.binary_propagations = 2014;
  a.binary_conflicts = 1015; b.binary_conflicts = 2015;
  a.learned_literals_before_minimization = 1016; b.learned_literals_before_minimization = 2016;
  a.learned_literals_removed = 1017; b.learned_literals_removed = 2017;
  a.dwarf_scans = 1018; b.dwarf_scans = 2018;
  a.learned_literals_shrunk = 1019; b.learned_literals_shrunk = 2019;
  a.garbage_collections = 1020; b.garbage_collections = 2020;
  a.clauses_relocated = 1021; b.clauses_relocated = 2021;
  a.watcher_clause_remaps = 1022; b.watcher_clause_remaps = 2022;
  a.binary_clause_remaps = 1023; b.binary_clause_remaps = 2023;
  a.native_cardinality_propagations = 1024; b.native_cardinality_propagations = 2024;
  a.native_cardinality_conflicts = 1025; b.native_cardinality_conflicts = 2025;
  a.long_clause_literal_scans = 1026; b.long_clause_literal_scans = 2026;
  a.learned_lbd_updates = 1027; b.learned_lbd_updates = 2027;
  a.subsumed_clauses = 1028; b.subsumed_clauses = 2028;
  a.exported_clauses = 1029; b.exported_clauses = 2029;
  a.imported_clauses = 1030; b.imported_clauses = 2030;
  a.binary_clauses_simplified = 1031; b.binary_clauses_simplified = 2031;
  a.inprocess_rounds = 1032; b.inprocess_rounds = 2032;
  a.inprocess_propagations = 1033; b.inprocess_propagations = 2033;
  a.root_simplified_clauses = 1034; b.root_simplified_clauses = 2034;
  a.probes = 1035; b.probes = 2035;
  a.failed_literals = 1036; b.failed_literals = 2036;
  a.vivify_checks = 1037; b.vivify_checks = 2037;
  a.vivified_clauses = 1038; b.vivified_clauses = 2038;
  a.vivified_literals = 1039; b.vivified_literals = 2039;
  a.inprocess_subsumed = 1040; b.inprocess_subsumed = 2040;
  a.strengthened_clauses = 1041; b.strengthened_clauses = 2041;
  a.eliminated_variables = 1042; b.eliminated_variables = 2042;
  a.resolvents = 1043; b.resolvents = 2043;
  a.gates = 1044; b.gates = 2044;
  a.substituted_variables = 1045; b.substituted_variables = 2045;
  a.subsume_steps = 1046; b.subsume_steps = 2046;
  a.eliminate_steps = 1047; b.eliminate_steps = 2047;
  a.gate_detection_steps = 1048; b.gate_detection_steps = 2048;
  a.root_simplify_calls = 1049; b.root_simplify_calls = 2049;
  a.root_simplify_scans = 1050; b.root_simplify_scans = 2050;
  a.root_simplify_literals = 1051; b.root_simplify_literals = 2051;
  a.slice_scan_steps = 1052; b.slice_scan_steps = 2052;
  a.search_ns = 1053; b.search_ns = 2053;
  a.proof_record_ns = 1054; b.proof_record_ns = 2054;
  a.mode_switches = 1055; b.mode_switches = 2055;
  a.stable_conflicts = 1056; b.stable_conflicts = 2056;
  a.rephases = 1057; b.rephases = 2057;
  a.cold_restarts = 1058; b.cold_restarts = 2058;
  a.stall_triggers = 1059; b.stall_triggers = 2059;
  a.focused_vmtf_conflicts = 1060; b.focused_vmtf_conflicts = 2060;
  a.walk_flips = 1061; b.walk_flips = 2061;
  a.walk_improved = 1062; b.walk_improved = 2062;
  a.focused_mode_ns = 1063; b.focused_mode_ns = 2063;
  a.stable_mode_ns = 1064; b.stable_mode_ns = 2064;
  a.focused_mode_conflicts = 1065; b.focused_mode_conflicts = 2065;
  a.stable_mode_conflicts = 1066; b.stable_mode_conflicts = 2066;
  a.focused_mode_propagations = 1067; b.focused_mode_propagations = 2067;
  a.stable_mode_propagations = 1068; b.stable_mode_propagations = 2068;
  a.sc_decisions = 1069; b.sc_decisions = 2069;
  a.mc_decisions = 1070; b.mc_decisions = 2070;
  a.clean_decisions = 1071; b.clean_decisions = 2071;
  a.sc_learned = 1072; b.sc_learned = 2072;
  a.mc_learned = 1073; b.mc_learned = 2073;
  a.sc_learned_lbd_sum = 1074; b.sc_learned_lbd_sum = 2074;
  a.mc_learned_lbd_sum = 1075; b.mc_learned_lbd_sum = 2075;
  a.add_stats(b);
  expect(a.conflicts, 3000, "conflicts");
  expect(a.decisions, 3002, "decisions");
  expect(a.propagations, 3004, "propagations");
  expect(a.restarts, 3006, "restarts");
  expect(a.reused_levels, 3008, "reused_levels");
  expect(a.learned, 3010, "learned");
  expect(a.deleted, 3012, "deleted");
  expect(a.reason_uses, 3014, "reason_uses");
  expect(a.watcher_blocker_hits, 3016, "watcher_blocker_hits");
  expect(a.watcher_visits, 3018, "watcher_visits");
  expect(a.watcher_clause_fetches, 3020, "watcher_clause_fetches");
  expect(a.watcher_stale_entries, 3022, "watcher_stale_entries");
  expect(a.watcher_relocations, 3024, "watcher_relocations");
  expect(a.binary_visits, 3026, "binary_visits");
  expect(a.binary_propagations, 3028, "binary_propagations");
  expect(a.binary_conflicts, 3030, "binary_conflicts");
  expect(a.learned_literals_before_minimization, 3032, "learned_literals_before_minimization");
  expect(a.learned_literals_removed, 3034, "learned_literals_removed");
  expect(a.dwarf_scans, 3036, "dwarf_scans");
  expect(a.learned_literals_shrunk, 3038, "learned_literals_shrunk");
  expect(a.garbage_collections, 3040, "garbage_collections");
  expect(a.clauses_relocated, 3042, "clauses_relocated");
  expect(a.watcher_clause_remaps, 3044, "watcher_clause_remaps");
  expect(a.binary_clause_remaps, 3046, "binary_clause_remaps");
  expect(a.native_cardinality_propagations, 3048, "native_cardinality_propagations");
  expect(a.native_cardinality_conflicts, 3050, "native_cardinality_conflicts");
  expect(a.long_clause_literal_scans, 3052, "long_clause_literal_scans");
  expect(a.learned_lbd_updates, 3054, "learned_lbd_updates");
  expect(a.subsumed_clauses, 3056, "subsumed_clauses");
  expect(a.exported_clauses, 3058, "exported_clauses");
  expect(a.imported_clauses, 3060, "imported_clauses");
  expect(a.binary_clauses_simplified, 3062, "binary_clauses_simplified");
  expect(a.inprocess_rounds, 3064, "inprocess_rounds");
  expect(a.inprocess_propagations, 3066, "inprocess_propagations");
  expect(a.root_simplified_clauses, 3068, "root_simplified_clauses");
  expect(a.probes, 3070, "probes");
  expect(a.failed_literals, 3072, "failed_literals");
  expect(a.vivify_checks, 3074, "vivify_checks");
  expect(a.vivified_clauses, 3076, "vivified_clauses");
  expect(a.vivified_literals, 3078, "vivified_literals");
  expect(a.inprocess_subsumed, 3080, "inprocess_subsumed");
  expect(a.strengthened_clauses, 3082, "strengthened_clauses");
  expect(a.eliminated_variables, 3084, "eliminated_variables");
  expect(a.resolvents, 3086, "resolvents");
  expect(a.gates, 3088, "gates");
  expect(a.substituted_variables, 3090, "substituted_variables");
  expect(a.subsume_steps, 3092, "subsume_steps");
  expect(a.eliminate_steps, 3094, "eliminate_steps");
  expect(a.gate_detection_steps, 3096, "gate_detection_steps");
  expect(a.root_simplify_calls, 3098, "root_simplify_calls");
  expect(a.root_simplify_scans, 3100, "root_simplify_scans");
  expect(a.root_simplify_literals, 3102, "root_simplify_literals");
  expect(a.slice_scan_steps, 3104, "slice_scan_steps");
  expect(a.search_ns, 3106, "search_ns");
  expect(a.proof_record_ns, 3108, "proof_record_ns");
  expect(a.mode_switches, 3110, "mode_switches");
  expect(a.stable_conflicts, 3112, "stable_conflicts");
  expect(a.rephases, 3114, "rephases");
  expect(a.cold_restarts, 3116, "cold_restarts");
  expect(a.stall_triggers, 3118, "stall_triggers");
  expect(a.focused_vmtf_conflicts, 3120, "focused_vmtf_conflicts");
  expect(a.walk_flips, 3122, "walk_flips");
  expect(a.walk_improved, 3124, "walk_improved");
  expect(a.focused_mode_ns, 3126, "focused_mode_ns");
  expect(a.stable_mode_ns, 3128, "stable_mode_ns");
  expect(a.focused_mode_conflicts, 3130, "focused_mode_conflicts");
  expect(a.stable_mode_conflicts, 3132, "stable_mode_conflicts");
  expect(a.focused_mode_propagations, 3134, "focused_mode_propagations");
  expect(a.stable_mode_propagations, 3136, "stable_mode_propagations");
  expect(a.sc_decisions, 3138, "sc_decisions");
  expect(a.mc_decisions, 3140, "mc_decisions");
  expect(a.clean_decisions, 3142, "clean_decisions");
  expect(a.sc_learned, 3144, "sc_learned");
  expect(a.mc_learned, 3146, "mc_learned");
  expect(a.sc_learned_lbd_sum, 3148, "sc_learned_lbd_sum");
  expect(a.mc_learned_lbd_sum, 3150, "mc_learned_lbd_sum");

  // SD0/GE/phase-timer segment (fields 77..119, appended last): member-pointer table
  // keeps the segment compact; distinct per-index values (11000+2i) still
  // catch a transposed, duplicated, or omitted += line within the segment.
  const std::pair<std::uint64_t synsat::Stats::*, const char*> sd0_ge_fields[] = {
      {&synsat::Stats::sd0_learned_n_struct, "sd0_learned_n_struct"}, {&synsat::Stats::sd0_learned_n_sim, "sd0_learned_n_sim"},
      {&synsat::Stats::sd0_learned_n_other, "sd0_learned_n_other"}, {&synsat::Stats::sd0_lbd_sum_struct, "sd0_lbd_sum_struct"},
      {&synsat::Stats::sd0_lbd_sum_sim, "sd0_lbd_sum_sim"}, {&synsat::Stats::sd0_lbd_sum_other, "sd0_lbd_sum_other"},
      {&synsat::Stats::sd0_lbd_le6_n_struct, "sd0_lbd_le6_n_struct"}, {&synsat::Stats::sd0_lbd_le6_n_sim, "sd0_lbd_le6_n_sim"},
      {&synsat::Stats::sd0_lbd_le6_n_other, "sd0_lbd_le6_n_other"}, {&synsat::Stats::sd0_size_sum_struct, "sd0_size_sum_struct"},
      {&synsat::Stats::sd0_size_sum_sim, "sd0_size_sum_sim"}, {&synsat::Stats::sd0_size_sum_other, "sd0_size_sum_other"},
      {&synsat::Stats::sd0_trail_n_struct, "sd0_trail_n_struct"}, {&synsat::Stats::sd0_trail_n_sim, "sd0_trail_n_sim"},
      {&synsat::Stats::sd0_trail_n_other, "sd0_trail_n_other"}, {&synsat::Stats::sd0_conf_n_struct, "sd0_conf_n_struct"},
      {&synsat::Stats::sd0_conf_n_sim, "sd0_conf_n_sim"}, {&synsat::Stats::sd0_conf_n_other, "sd0_conf_n_other"},
      {&synsat::Stats::sd0_btlevel_sum_struct, "sd0_btlevel_sum_struct"}, {&synsat::Stats::sd0_btlevel_sum_sim, "sd0_btlevel_sum_sim"},
      {&synsat::Stats::sd0_btlevel_sum_other, "sd0_btlevel_sum_other"}, {&synsat::Stats::sd0_margin_n, "sd0_margin_n"},
      {&synsat::Stats::sd0_margin_hist0, "sd0_margin_hist0"}, {&synsat::Stats::sd0_margin_hist1, "sd0_margin_hist1"},
      {&synsat::Stats::sd0_margin_hist2, "sd0_margin_hist2"}, {&synsat::Stats::sd0_margin_hist3, "sd0_margin_hist3"},
      {&synsat::Stats::sd0_margin_hist4, "sd0_margin_hist4"}, {&synsat::Stats::sd0_anomaly_learned_mismatch, "sd0_anomaly_learned_mismatch"},
      {&synsat::Stats::sd0_anomaly_margin_zero, "sd0_anomaly_margin_zero"}, {&synsat::Stats::sd0_census_enabled, "sd0_census_enabled"},
      {&synsat::Stats::ge_rows_touched, "ge_rows_touched"}, {&synsat::Stats::ge_row_entries_scanned, "ge_row_entries_scanned"},
      {&synsat::Stats::ge_wordops, "ge_wordops"}, {&synsat::Stats::ge_det_visits_prim, "ge_det_visits_prim"},
      {&synsat::Stats::ge_det_visits_win, "ge_det_visits_win"}, {&synsat::Stats::ge_abstain_cap_visits_prim, "ge_abstain_cap_visits_prim"},
      {&synsat::Stats::ge_abstain_cap_visits_win, "ge_abstain_cap_visits_win"}, {&synsat::Stats::ge_abstain_matrix_cap, "ge_abstain_matrix_cap"},
      {&synsat::Stats::propagate_ns, "propagate_ns"}, {&synsat::Stats::minimize_ns, "minimize_ns"},
      {&synsat::Stats::reduce_database_ns, "reduce_database_ns"}, {&synsat::Stats::garbage_collect_ns, "garbage_collect_ns"},
      {&synsat::Stats::phase_timing_enabled, "phase_timing_enabled"},
  };
  synsat::Stats c{}, d{};
  std::uint64_t idx = 0;
  for (const auto& [member, name] : sd0_ge_fields) {
    (void)name;
    c.*member = 5000 + idx;
    d.*member = 6000 + idx;
    ++idx;
  }
  c.add_stats(d);
  idx = 0;
  for (const auto& [member, name] : sd0_ge_fields) {
    expect(c.*member, 11000 + 2 * idx, name);
    ++idx;
  }

  // Aliasing: self-add doubles every field (the old memcpy code copied
  // both operands first; per-field read-then-write must match it).
  synsat::Stats x{};
  x.conflicts = 3;
  x.search_ns = 5;
  x.walk_improved = 7;
  x.add_stats(x);
  expect(x.conflicts, 6, "alias conflicts");
  expect(x.search_ns, 10, "alias search_ns");
  expect(x.walk_improved, 14, "alias walk_improved");

  // Identity: adding a default Stats changes nothing (spot-check the
  // first field, the last field, and both timers).
  synsat::Stats y = a;
  y.add_stats(synsat::Stats{});
  expect(y.conflicts, a.conflicts, "identity conflicts");
  expect(y.search_ns, a.search_ns, "identity search_ns");
  expect(y.proof_record_ns, a.proof_record_ns, "identity proof_record_ns");
  expect(y.walk_improved, a.walk_improved, "identity walk_improved");

  // Wrapping: unsigned addition wraps modulo 2^64, as the memcpy loop did.
  synsat::Stats w{};
  w.conflicts = UINT64_MAX;
  w.decisions = 1;
  synsat::Stats v{};
  v.conflicts = 1;
  v.decisions = UINT64_MAX;
  w.add_stats(v);
  expect(w.conflicts, 0, "wrap conflicts");
  expect(w.decisions, 0, "wrap decisions");

  if (failures != 0) {
    std::cerr << "test_stats_add: " << failures << " field(s) mismatched\n";
    return 1;
  }
  return 0;
}
