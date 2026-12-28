#!/usr/bin/env python3
"""Stats-mirror checker (REPORT.md s3.5): fail if any Stats enumeration drifts.

Asserts identical ordered field lists across the C mirrors:
  M1  CfStats                        (cfull/cf_stats.h) vs the embedded
      expected order (the pre-repoint M1 order, frozen here so any
      CfStats reorder is caught against a list outside the struct)
  M2  cf_stats_add                   (cfull/cf_stats.h: flat loop over
      CF_STATS_FIELD_COUNT, no per-field list) + the distinct-value
      unit test cfull/tests/test_cf_stats.c registered in
      cfull/CMakeLists.txt as the live accumulation pin
  M3  C SynsatStats / SynsatCoreStats / SynsatDiagStats (bindings/synsat_c_api.h)
  M4  legacy frozen-prefix memcpy + sized offsetof tables and
      _Static_assert pins (bindings/synsat_c_api.c)
  M5  Python STATS_FIELDS / CORE_STATS_FIELDS / DIAG_STATS_FIELDS (synsat.py)
  M6  --stats-json unconditional keys (cfull/cf_main.c JNUM emitter,
      stats_schema opener to the conditional-GE anchor), with the
      known omission list explicit (slice_scan_steps, walk_flips,
      walk_improved)
Also pins the C offsetof asserts in synsat_c_api.c and Python ctypes
offsets/sizes, and that CORE+DIAG partition the fields preserving order.
The CORE/DIAG partitions are derived from the M3 header structs
(SynsatCoreStats / SynsatDiagStats fields past their 4-word headers).

This checker reads only C sources (no dual-read of the former C++
mirrors). The small CfStats parser below is local to this file on
purpose: tools/counter_budgets.py's COMPARED_FIELDS is a budget
allowlist, not a struct parser, so no helper is shared with it.

Read-only. Exit 0 = PASS, 1 = drift. Run:
    python tools/check_stats_mirrors.py
"""

from __future__ import annotations

import ctypes
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FAILURES: list[str] = []

# Expected CfStats order: the former M1 field order, extracted before
# the tooling repoint and embedded here so CfStats is checked against
# a list that lives outside the struct itself.
EXPECTED_FIELDS = [
    "conflicts", "decisions", "propagations", "restarts",
    "reused_levels", "learned", "deleted", "reason_uses",
    "watcher_blocker_hits", "watcher_visits", "watcher_clause_fetches", "watcher_stale_entries",
    "watcher_relocations", "binary_visits", "binary_propagations", "binary_conflicts",
    "learned_literals_before_minimization", "learned_literals_removed", "dwarf_scans", "learned_literals_shrunk",
    "garbage_collections", "clauses_relocated", "watcher_clause_remaps", "binary_clause_remaps",
    "native_cardinality_propagations", "native_cardinality_conflicts", "long_clause_literal_scans", "learned_lbd_updates",
    "subsumed_clauses", "exported_clauses", "imported_clauses", "binary_clauses_simplified",
    "inprocess_rounds", "inprocess_propagations", "root_simplified_clauses", "probes",
    "failed_literals", "vivify_checks", "vivified_clauses", "vivified_literals",
    "inprocess_subsumed", "strengthened_clauses", "eliminated_variables", "resolvents",
    "gates", "substituted_variables", "subsume_steps", "eliminate_steps",
    "gate_detection_steps", "root_simplify_calls", "root_simplify_scans", "root_simplify_literals",
    "slice_scan_steps", "search_ns", "proof_record_ns", "mode_switches",
    "stable_conflicts", "rephases", "cold_restarts", "stall_triggers",
    "focused_vmtf_conflicts", "walk_flips", "walk_improved", "focused_mode_ns",
    "stable_mode_ns", "focused_mode_conflicts", "stable_mode_conflicts", "focused_mode_propagations",
    "stable_mode_propagations", "sc_decisions", "mc_decisions", "clean_decisions",
    "sc_learned", "mc_learned", "sc_learned_lbd_sum", "mc_learned_lbd_sum",
    "sd0_learned_n_struct", "sd0_learned_n_sim", "sd0_learned_n_other", "sd0_lbd_sum_struct",
    "sd0_lbd_sum_sim", "sd0_lbd_sum_other", "sd0_lbd_le6_n_struct", "sd0_lbd_le6_n_sim",
    "sd0_lbd_le6_n_other", "sd0_size_sum_struct", "sd0_size_sum_sim", "sd0_size_sum_other",
    "sd0_trail_n_struct", "sd0_trail_n_sim", "sd0_trail_n_other", "sd0_conf_n_struct",
    "sd0_conf_n_sim", "sd0_conf_n_other", "sd0_btlevel_sum_struct", "sd0_btlevel_sum_sim",
    "sd0_btlevel_sum_other", "sd0_margin_n", "sd0_margin_hist0", "sd0_margin_hist1",
    "sd0_margin_hist2", "sd0_margin_hist3", "sd0_margin_hist4", "sd0_anomaly_learned_mismatch",
    "sd0_anomaly_margin_zero", "sd0_census_enabled", "ge_rows_touched", "ge_row_entries_scanned",
    "ge_wordops", "ge_det_visits_prim", "ge_det_visits_win", "ge_abstain_cap_visits_prim",
    "ge_abstain_cap_visits_win", "ge_abstain_matrix_cap", "propagate_ns", "minimize_ns",
    "reduce_database_ns", "garbage_collect_ns", "phase_timing_enabled",
]


def check(cond: bool, label: str, detail: str = "") -> None:
    print(f"[{'PASS' if cond else 'FAIL'}] {label}" + (f" -- {detail}" if detail and not cond else ""))
    if not cond:
        FAILURES.append(label)


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8", errors="ignore")


def squash(text: str) -> str:
    return re.sub(r"\s+", " ", text)


def fields_in_struct(text: str, typename: str) -> list[str]:
    m = re.search(rf"(?:typedef struct {typename} \{{.*?^}} {typename};)"
                  rf"|(?:struct {typename} \{{.*?^}};)", text, re.S | re.M)
    if not m:
        raise AssertionError(f"struct {typename} not found")
    return re.findall(r"uint64_t\s+(\w+)\s*;", m.group(0))


def cf_stats_fields(text: str) -> list[str]:
    # CfStats is an anonymous typedef struct: `typedef struct { ... } CfStats;`
    m = re.search(r"typedef struct \{(.*?)\} CfStats;", text, re.S)
    if not m:
        raise AssertionError("CfStats not found")
    return re.findall(r"uint64_t\s+(\w+)\s*;", m.group(1))


def is_subsequence(sub: list[str], full: list[str]) -> bool:
    it = iter(full)
    return all(any(x == y for y in it) for x in sub)


def main() -> int:
    cfh = read("cfull/cf_stats.h")
    m1 = cf_stats_fields(cfh)
    check(len(m1) == 119 and len(EXPECTED_FIELDS) == 119,
          "M1 CfStats has 119 fields", f"got {len(m1)}")
    check(m1 == EXPECTED_FIELDS, "M1 CfStats identical to expected order")
    check("#define CF_STATS_FIELD_COUNT 119" in squash(cfh),
          "M1 CF_STATS_FIELD_COUNT is 119")
    # Legacy SynsatStats is frozen at the first 114 fields; the 5
    # phase-timer fields appended to CfStats are diag-only.
    legacy = m1[:114]

    # M2(a): cf_stats_add is a single flat loop over every word -- no
    # per-field enumeration exists (or can drift) in the function.
    i = cfh.find("cf_stats_add")
    seg = cfh[i:i + 500] if i >= 0 else ""
    check(bool(re.search(r"for\s*\(\s*size_t i = 0;\s*i < CF_STATS_FIELD_COUNT;"
                         r"\s*i\+\+\s*\)\s*d\[i\] \+= s\[i\];", seg)),
          "M2 cf_stats_add is a single flat loop over CF_STATS_FIELD_COUNT")
    check(seg.count("+=") == 1, "M2 cf_stats_add has exactly one += (the loop)")
    named = [f for f in EXPECTED_FIELDS if re.search(rf"\b{f}\b", seg)]
    check(not named, "M2 cf_stats_add has no per-field list", f"named={named}")
    # M2(b): the distinct-value unit test is the live accumulation pin
    # for the flat loop, and it must stay registered.
    test_c = squash(read("cfull/tests/test_cf_stats.c"))
    check("cf_stats_add(&a, &b)" in test_c
          and "wa[i] = 1000 + i" in test_c
          and "wb[i] = 2000 + i" in test_c
          and "3000 + 2 * (uint64_t)i" in test_c
          and "CF_STATS_FIELD_COUNT" in test_c,
          "M2 test_cf_stats distinct-value pin present")
    cmake = read("cfull/CMakeLists.txt")
    check("add_executable(test_cf_stats" in cmake
          and "add_test(NAME test_cf_stats" in cmake,
          "M2 test_cf_stats registered in cfull/CMakeLists.txt")

    ch = read("bindings/synsat_c_api.h")
    m3 = fields_in_struct(ch, "SynsatStats")
    check(m3 == legacy, "M3 C SynsatStats identical to frozen legacy prefix", f"{len(m3)} fields")
    core_c = fields_in_struct(ch, "SynsatCoreStats")
    diag_c = fields_in_struct(ch, "SynsatDiagStats")
    header = ["schema_version", "struct_size", "field_count", "reserved0"]
    check(core_c[:4] == header and len(core_c) == 22, "M3 CoreStats header+18", f"{core_c[:4]} len={len(core_c)}")
    check(diag_c[:4] == header and len(diag_c) == 105, "M3 DiagStats header+101", f"{diag_c[:4]} len={len(diag_c)}")
    core, diag = core_c[4:], diag_c[4:]
    check(sorted(core + diag) == sorted(m1) and not (set(core) & set(diag)),
          "CORE+DIAG partition CfStats fields")
    check(is_subsequence(core, m1) and is_subsequence(diag, m1),
          "CORE/DIAG preserve legacy order")

    c_api = read("bindings/synsat_c_api.c")
    c_api_flat = squash(c_api)
    # Legacy copy-out is the frozen-prefix memcpy: SynsatStats is the
    # first 114 CfStats words (M1/M3 order equality + the offset pins
    # below), so the memcpy writes exactly the legacy layout.
    check("memcpy(output, &solver->stats, sizeof(SynsatStats))" in c_api_flat,
          "M4 legacy copy-out is frozen-prefix memcpy")
    for table, expected in (("kCoreStatsOffsets", core), ("kDiagStatsOffsets", diag)):
        m = re.search(rf"{table}\[\] = \{{(.*?)\}};", c_api, re.S)
        names = re.findall(r"offsetof\(CfStats,\s*(\w+)\)", m.group(1)) if m else []
        check(names == expected, f"M4 {table} identical order", f"{len(names)} entries")
    # _Static_assert pins: first / middle / last-legacy anchors pin the
    # CfStats<->SynsatStats prefix, the last pin places the diag-only
    # phase timers appended last; the table-size pins bind the offset
    # tables to the header field counts. Presence and order asserted.
    pins = [
        "_Static_assert(offsetof(CfStats, conflicts) == offsetof(SynsatStats, conflicts),",
        "_Static_assert(offsetof(CfStats, search_ns) == offsetof(SynsatStats, search_ns),",
        "_Static_assert(offsetof(CfStats, ge_abstain_matrix_cap) == offsetof(SynsatStats, ge_abstain_matrix_cap),",
        "_Static_assert(offsetof(CfStats, phase_timing_enabled) == (CF_STATS_FIELD_COUNT - 1) * sizeof(uint64_t),",
        "_Static_assert(sizeof(kCoreStatsOffsets) / sizeof(kCoreStatsOffsets[0]) == SYNSAT_CORE_STATS_FIELD_COUNT,",
        "_Static_assert(sizeof(kDiagStatsOffsets) / sizeof(kDiagStatsOffsets[0]) == SYNSAT_DIAG_STATS_FIELD_COUNT,",
    ]
    pin_at = [c_api_flat.find(p) for p in pins]
    for needle, at in zip(pins, pin_at):
        check(at >= 0, f"_Static_assert pin present: {needle}")
    check(all(at >= 0 for at in pin_at) and pin_at == sorted(pin_at),
          "_Static_assert pins present in anchoring order")

    sys.path.insert(0, str(ROOT / "bindings/python"))
    import synsat  # noqa: E402
    check(list(synsat.STATS_FIELDS) == legacy, "M5 Python STATS_FIELDS identical to frozen legacy prefix")
    check(list(synsat.CORE_STATS_FIELDS) == core, "M5 Python CORE_STATS_FIELDS identical")
    check(list(synsat.DIAG_STATS_FIELDS) == diag, "M5 Python DIAG_STATS_FIELDS identical")
    check(list(synsat.STATS_HEADER_FIELDS) == header, "M5 Python header fields")
    for cls, names, label in (
        (synsat.SynsatStats, legacy, "legacy"),
        (synsat.SynsatCoreStats, header + core, "core"),
        (synsat.SynsatDiagStats, header + diag, "diag"),
    ):
        bad = [n for idx, n in enumerate(names) if getattr(cls, n).offset != idx * 8]
        check(ctypes.sizeof(cls) == len(names) * 8 and not bad,
              f"M5 Python {label} ctypes offsets/sizes", f"bad={bad} sizeof={ctypes.sizeof(cls)}")

    main_c = read("cfull/cf_main.c")
    # Unconditional block: from the stats_schema opener to the
    # conditional-GE anchor. elapsed_s rides in the fprintf opener
    # (not a JNUM call), so it is prepended to keep the key sequence
    # comparable; the block must end at mc_learned_lbd_sum.
    jstart = main_c.find("stats_schema")
    jend = main_c.find("if (s->ge_det_visits_prim", jstart) if jstart >= 0 else -1
    seg6 = main_c[jstart:jend] if jstart >= 0 and jend > jstart else ""
    ju_jnum = re.findall(r'JNUM\("(\w+)"', seg6)
    ju = (["elapsed_s"] if "elapsed_s" in seg6[:200] else []) + ju_jnum
    check(bool(ju_jnum) and ju_jnum[-1] == "mc_learned_lbd_sum",
          "M6 unconditional block ends at mc_learned_lbd_sum",
          f"last={ju_jnum[-1] if ju_jnum else None}")
    omitted = [f for f in m1[:76] if f not in ju]
    check(omitted == ["slice_scan_steps", "walk_flips", "walk_improved"],
          "M6 json unconditional omissions are the known three",
          f"omitted={omitted}")
    expected_extra = {"elapsed_s", "learnt", "blocker_hits", "clause_fetches",
                      "stale_watchers", "watch_moves", "minimized_literals",
                      "shrunk_literals", "gc_runs", "lbd_updates"}
    extra = {k for k in ju if k not in m1}
    check(extra == expected_extra, "M6 json non-field keys are the known aliases+elapsed",
          f"extra={sorted(extra)}")
    check(bool(re.search(r'stats_schema\\?":1', seg6[:200])),
          "M6 json carries stats_schema:1")

    if FAILURES:
        print(f"\nSTATS MIRRORS FAIL ({len(FAILURES)}): {FAILURES}")
        return 1
    print("\nSTATS MIRRORS PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
