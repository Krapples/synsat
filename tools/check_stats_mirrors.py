#!/usr/bin/env python3
"""Stats-mirror checker (REPORT.md s3.5): fail if any Stats enumeration drifts.

Asserts identical ordered field lists across:
  M1  C++ synsat::Stats            (cdcl/synsat.hpp)
  M2  Stats::add_stats             (cdcl/synsat.cpp: bindings + += lines)
  M3  C SynsatStats / SynsatCoreStats / SynsatDiagStats (bindings/synsat_c_api.h)
  M4  legacy copy-out + sized tables (bindings/synsat_c_api.cpp)
  M5  Python STATS_FIELDS / CORE_STATS_FIELDS / DIAG_STATS_FIELDS (synsat.py)
  M6  --stats-json unconditional keys (cdcl/main.cpp), with the known
      omission list explicit (slice_scan_steps, walk_flips, walk_improved)
Also pins per-field offsetof asserts in synsat_c_api.cpp and Python ctypes
offsets/sizes, and that CORE+DIAG partition the legacy fields preserving order.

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


def check(cond: bool, label: str, detail: str = "") -> None:
    print(f"[{'PASS' if cond else 'FAIL'}] {label}" + (f" -- {detail}" if detail and not cond else ""))
    if not cond:
        FAILURES.append(label)


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8", errors="ignore")


def fields_in_struct(text: str, typename: str) -> list[str]:
    m = re.search(rf"(?:typedef struct {typename} \{{.*?^}} {typename};)"
                  rf"|(?:struct {typename} \{{.*?^}};)", text, re.S | re.M)
    if not m:
        raise AssertionError(f"struct {typename} not found")
    return re.findall(r"uint64_t\s+(\w+)\s*;", m.group(0)) + \
        re.findall(r"std::uint64_t\s+(\w+)\s*=", m.group(0))


def is_subsequence(sub: list[str], full: list[str]) -> bool:
    it = iter(full)
    return all(any(x == y for y in it) for x in sub)


def main() -> int:
    hpp = read("cdcl/synsat.hpp")
    m1 = fields_in_struct(hpp, "Stats")
    check(len(m1) == 119, "M1 C++ Stats has 119 fields", f"got {len(m1)}")
    # Legacy SynsatStats is frozen at the first 114 fields; the 5
    # phase-timer fields appended to C++ Stats are diag-only.
    legacy = m1[:114]

    scpp = read("cdcl/synsat.cpp")
    i = scpp.find("void Stats::add_stats")
    seg = scpp[i:i + 30000]
    adds = re.findall(r"\+=\s*other\.(\w+)\s*;", seg)
    check(adds == m1, "M2 add_stats += lines identical order", f"{len(adds)} lines")
    bind = re.search(r"auto& \[(.*?)\] = \*this;", seg, re.S)
    check(bool(bind) and len(re.findall(r"f_\w+", bind.group(1))) == 119,
          "M2 add_stats structured bindings == 119")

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
          "CORE+DIAG partition C++ Stats fields")
    check(is_subsequence(core, m1) and is_subsequence(diag, m1),
          "CORE/DIAG preserve legacy order")

    cpp = read("bindings/synsat_c_api.cpp")
    assigns = re.findall(r"output->(\w+)\s*=\s*stats\.\w+\s*;", cpp)
    check(assigns == legacy, "M4 legacy copy-out assignments identical to frozen prefix", f"{len(assigns)}")
    for table, expected in (("kCoreStatsFields", core), ("kDiagStatsFields", diag)):
        m = re.search(rf"{table}\[\] = \{{(.*?)\}};", cpp, re.S)
        names = re.findall(r"&synsat::Stats::(\w+)", m.group(1)) if m else []
        check(names == expected, f"M4 {table} identical order", f"{len(names)} entries")
    for needle in ("offsetof(SynsatStats, conflicts)",
                   "offsetof(SynsatStats, ge_abstain_matrix_cap)",
                   "offsetof(SynsatCoreStats, conflicts)",
                   "offsetof(SynsatCoreStats, stable_mode_ns)",
                   "offsetof(SynsatDiagStats, watcher_blocker_hits)",
                   "offsetof(SynsatDiagStats, ge_abstain_matrix_cap)",
                   "offsetof(SynsatDiagStats, phase_timing_enabled)"):
        check(needle in cpp, f"offsetof pin present: {needle}")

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

    main_cpp = read("cdcl/main.cpp")
    # Unconditional block: from the json opener to the SD0 block comment.
    jstart = main_cpp.find('jnum("elapsed_s"')
    jend = main_cpp.find("// SD0 block", jstart)
    seg6 = main_cpp[jstart:jend] if jstart >= 0 and jend > jstart else ""
    ju = re.findall(r'jnum\("(\w+)"', seg6)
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
    check("stats_schema" in main_cpp and "stats_schema" in main_cpp[:jstart + 200],
          "M6 json carries stats_schema:1")

    if FAILURES:
        print(f"\nSTATS MIRRORS FAIL ({len(FAILURES)}): {FAILURES}")
        return 1
    print("\nSTATS MIRRORS PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
