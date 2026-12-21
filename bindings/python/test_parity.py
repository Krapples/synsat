#!/usr/bin/env python3
"""Parity test: Python ctypes bindings vs. the synsat CLI binary.

Standalone (also registered as ctest ``test_python_parity`` when
``SYNSAT_BUILD_SHARED_C_API=ON`` and a Python interpreter is found)::

    cmake -S . -B build -DSYNSAT_BUILD_SHARED_C_API=ON
    cmake --build build --target synsat synsat_c_api_shared
    python bindings/python/test_parity.py --lib <shared-lib> --cli <synsat-exe>

``--lib`` defaults to ``$SYNSAT_LIB`` / auto-discovery in synsat.py;
``--cli`` defaults to a ``synsat`` executable next to the library, then
next to this file's repo ``build/`` dirs. If no CLI is found the CLI
comparisons are skipped (the ctypes-only checks still run) and the
script says so -- pass ``--cli`` for the full parity run.

Checks: verdict + model validity on tiny SAT / UNSAT / PHP(4,3)
instances, incremental assumptions, failed-assumption cores, LRUP copy
(via the CLI checker when available), the IPASIR shim subset including
``ipasir_status``, the empty-clause C contract (add_clause no-op vs
DIMACS UNSAT), the F15 CWD-planted-DLL negative test, sized core/diag
stats (schema/header/canary + optional-symbol fallback), and SynsatStats
sanity (0xFF-sentinel:
every one of the 114 uint64 fields must be overwritten by
``synsat_get_stats``). CLI ``--stats-json`` counters are sanity-checked
only, *not* required to equal the ctypes counters: the CLI applies its
own preprocessing/configuration before plain CDCL, so search-trajectory
counters can legitimately diverge (observed on PHP(4,3): ctypes
decisions=10/propagations=77 vs. CLI 9/74, while conflicts/learned
agree). Verdicts and model validity are the parity invariants; timing
fields (``search_ns`` etc.) are never compared.
"""

from __future__ import annotations

import argparse
import ctypes
import json
import os
import shutil
import subprocess
import sys
import tempfile
import types
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import synsat  # noqa: E402

UINT64_SENTINEL = 2**64 - 1
FAILURES: list[str] = []


def check(cond: bool, label: str, detail: str = "") -> None:
    status = "PASS" if cond else "FAIL"
    print(f"[{status}] {label}" + (f" -- {detail}" if detail and not cond else ""))
    if not cond:
        FAILURES.append(label)


def satisfies(clauses: list[list[int]], model: list[int]) -> bool:
    assign = {abs(lit): lit > 0 for lit in model}
    return all(
        any(assign.get(abs(lit), False) == (lit > 0) for lit in clause)
        for clause in clauses
    )


def dimacs(clauses: list[list[int]], nvars: int) -> str:
    lines = [f"p cnf {nvars} {len(clauses)}"]
    lines += [" ".join(str(l) for l in c) + " 0" for c in clauses]
    return "\n".join(lines) + "\n"


def php43_clauses() -> tuple[list[list[int]], int]:
    # x(pigeon, hole) = pigeon * 3 + hole + 1; 4 pigeons, 3 holes -> UNSAT.
    clauses: list[list[int]] = []
    for p in range(4):
        clauses.append([p * 3 + h + 1 for h in range(3)])
    for h in range(3):
        for p in range(4):
            for q in range(p + 1, 4):
                clauses.append([-(p * 3 + h + 1), -(q * 3 + h + 1)])
    return clauses, 12


def run_cli(cli: Path, cnf_text: str, tmp: Path) -> tuple[int, list[int], dict]:
    cnf = tmp / "instance.cnf"
    cnf.write_text(cnf_text)
    proc = subprocess.run(
        [str(cli), str(cnf), "--stats-json"],
        capture_output=True,
        text=True,
        timeout=60,
    )
    verdict = synsat.SYNSAT_UNKNOWN
    model: list[int] = []
    for line in proc.stdout.splitlines():
        if line.startswith("s SATISFIABLE"):
            verdict = synsat.SYNSAT_SAT
        elif line.startswith("s UNSATISFIABLE"):
            verdict = synsat.SYNSAT_UNSAT
        elif line.startswith("s UNKNOWN"):
            verdict = synsat.SYNSAT_UNKNOWN
        elif line.startswith("v "):
            model += [int(t) for t in line.split()[1:] if t != "0"]
    stats: dict = {}
    for line in proc.stderr.splitlines():
        if line.startswith("{"):
            stats = json.loads(line)
    return verdict, model, stats


def find_cli(explicit: str | None, lib_path: str | None) -> Path | None:
    names = ("synsat.exe", "synsat") if sys.platform == "win32" else ("synsat",)
    candidates: list[Path] = []
    if explicit:
        candidates.append(Path(explicit))
    if lib_path:
        candidates.append(Path(lib_path).resolve().parent)
    here = Path(__file__).resolve().parent
    repo = here.parents[1]
    candidates += [Path.cwd(), repo / "build", repo / "build" / "Release"]
    for directory in candidates:
        if directory.is_file():
            if directory.name in names:
                return directory
            continue
        for name in names:
            candidate = directory / name
            if candidate.is_file():
                return candidate
    return None


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lib", default=None, help="shared C API library path")
    parser.add_argument("--cli", default=None, help="synsat CLI executable path")
    args = parser.parse_args()

    lib = synsat.load_library(args.lib)
    print(f"library: {getattr(lib, '_name', args.lib)}")

    # Struct-size pin (no C sizeof accessor exists; see synsat.py).
    check(
        ctypes.sizeof(synsat.SynsatStats) == synsat.SYNSAT_STATS_FIELD_COUNT * 8,
        f"SynsatStats sizeof == {synsat.SYNSAT_STATS_FIELD_COUNT}*8",
        f"got {ctypes.sizeof(synsat.SynsatStats)}",
    )

    tiny_sat = [[1, 2]]
    tiny_unsat = [[1], [-1]]
    php, php_vars = php43_clauses()
    instances = [
        ("tiny-sat", tiny_sat, 2, synsat.SYNSAT_SAT),
        ("tiny-unsat", tiny_unsat, 1, synsat.SYNSAT_UNSAT),
        ("php43", php, php_vars, synsat.SYNSAT_UNSAT),
    ]

    cli = find_cli(args.cli, args.lib or os.environ.get("SYNSAT_LIB"))
    if cli is None:
        print("[SKIP] CLI parity (no synsat executable found; pass --cli)")
    else:
        print(f"cli: {cli}")

    with tempfile.TemporaryDirectory() as tmpname:
        tmp = Path(tmpname)
        for name, clauses, nvars, expected in instances:
            text = dimacs(clauses, nvars)

            # ctypes path (DIMACS string + file + clauses must agree).
            verdict, model = synsat.solve_cnf_bytes(text, lib_path=args.lib)
            check(verdict == expected, f"{name}: ctypes verdict",
                  f"expected {expected}, got {verdict}")
            if expected == synsat.SYNSAT_SAT:
                check(model is not None and satisfies(clauses, model),
                      f"{name}: ctypes model satisfies clauses", f"model={model}")
            cnf = tmp / f"{name}.cnf"
            cnf.write_text(text)
            v2, m2 = synsat.solve_file(cnf, lib_path=args.lib)
            check(v2 == expected and (m2 is None or satisfies(clauses, m2)),
                  f"{name}: solve_file agrees")
            v3, _ = synsat.solve_clauses(clauses, lib_path=args.lib)
            check(v3 == expected, f"{name}: solve_clauses agrees")

            # Stats sentinel: every field must be written by synsat_get_stats.
            with synsat.Solver(lib=lib) as solver:
                check(solver.load_dimacs_string(text) == 1, f"{name}: load ok")
                sverdict = solver.solve()
                stats = synsat.SynsatStats()
                ctypes.memset(ctypes.byref(stats), 0xFF, ctypes.sizeof(stats))
                ok = lib.synsat_get_stats(solver.handle, ctypes.byref(stats))
                unwritten = [f for f in synsat.STATS_FIELDS
                             if getattr(stats, f) == UINT64_SENTINEL]
                check(ok == 1 and not unwritten,
                      f"{name}: stats sentinel overwritten (114 fields)",
                      f"ret={ok} unwritten={unwritten}")
                check(sverdict == expected, f"{name}: solver verdict")

            # CLI parity.
            if cli is not None:
                cverdict, cmodel, cstats = run_cli(cli, text, tmp)
                check(cverdict == expected, f"{name}: CLI verdict",
                      f"expected {expected}, got {cverdict} rc-output differs")
                if expected == synsat.SYNSAT_SAT:
                    check(satisfies(clauses, cmodel),
                          f"{name}: CLI model satisfies clauses", f"model={cmodel}")
                if cstats:
                    # Sanity only (see docstring): counters need not match
                    # cross-path. PHP(4,3) must show real search on both.
                    core = ("conflicts", "decisions", "propagations", "learned")
                    check(all(isinstance(cstats.get(k), int) and cstats[k] >= 0
                              for k in core),
                          f"{name}: CLI stats-json core counters sane",
                          f"cli={ {k: cstats.get(k) for k in core} }")
                    if name == "php43":
                        check(stats.conflicts > 0 and cstats["conflicts"] > 0
                              and stats.learned > 0 and cstats["learned"] > 0,
                              "php43: search activity on both paths",
                              f"ctypes conflicts/learned="
                              f"{stats.conflicts}/{stats.learned} "
                              f"cli={cstats['conflicts']}/{cstats['learned']}")
                else:
                    check(False, f"{name}: CLI --stats-json present")

    # Incremental assumptions (mirrors examples/incremental.cpp).
    with synsat.Solver(lib=lib) as s:
        s.load_dimacs_string("p cnf 2 1\n1 2 0\n")
        check(s.solve([-1]) == synsat.SYNSAT_SAT, "incremental: solve {-1} SAT")
        check(s.copy_model() == [-1, 2], "incremental: model [-1, 2]",
              f"got {s.copy_model()}")
        check(s.solve([-1, -2]) == synsat.SYNSAT_UNSAT,
              "incremental: solve {-1,-2} UNSAT")
        check(s.add_clause([-2]) == 1, "incremental: add (-2)")
        check(s.solve([-1]) == synsat.SYNSAT_UNSAT,
              "incremental: after add, solve {-1} UNSAT")
        check(s.solve() == synsat.SYNSAT_SAT, "incremental: plain solve SAT")
        check(s.clause_count() == 2 and s.variable_count() >= 2,
              "incremental: counts")

    # Failed-assumption cores (synsat_copy_core), mirroring the C++
    # assumption_core cases in tests/test_solver_options.cpp.
    with synsat.Solver(lib=lib) as s:
        s.add_clause([1, 2])
        check(s.solve([-1, -2]) == synsat.SYNSAT_UNSAT, "core: {-1,-2} UNSAT")
        check(set(s.copy_core()) == {-1, -2}, "core: {-1,-2} reported",
              f"got {s.copy_core()}")
        check(lib.synsat_copy_core(s.handle, None, 0) == 2,
              "core: raw size query == 2")
        check(s.solve([-1]) == synsat.SYNSAT_SAT and s.copy_core() == [],
              "core: empty after SAT")
        check(s.solve() == synsat.SYNSAT_SAT and s.copy_core() == [],
              "core: empty after no-assumption SAT")
        check(s.solve([-1, -2, 3]) == synsat.SYNSAT_UNSAT
              and set(s.copy_core()) == {-1, -2},
              "core: unrelated assumption 3 excluded",
              f"got {s.copy_core()}")
    with synsat.Solver(lib=lib) as s:
        s.add_clause([1])
        check(s.solve([-1]) == synsat.SYNSAT_UNSAT
              and set(s.copy_core()) == {-1}, "core: root-unit core {-1}")
    with synsat.Solver(lib=lib) as s:
        s.add_clause([-1, 2])
        s.add_clause([-2])
        check(s.solve([1]) == synsat.SYNSAT_UNSAT
              and set(s.copy_core()) == {1}, "core: propagated core {1}")

    # Sized core/diag stats: schema version, header, values vs legacy,
    # stats_dicts, raw canary (header-only + sub-header capacities).
    check(ctypes.sizeof(synsat.SynsatCoreStats) == 22 * 8
          and ctypes.sizeof(synsat.SynsatDiagStats) == 105 * 8,
          "sized: ctypes sizes 176/840")
    has_sized = bool(getattr(lib, "_synsat_has_sized_stats", False))
    check(synsat.synsat_stats_schema_version(synsat.SYNSAT_STATS_KIND_CORE, lib=lib)
          == (1 if has_sized else 0)
          and synsat.synsat_stats_schema_version(99, lib=lib) == 0,
          "sized: schema_version reporting")
    if has_sized:
        with synsat.Solver(lib=lib) as s:
            s.add_clause([1, 2])
            check(s.solve() == synsat.SYNSAT_SAT, "sized: solve SAT")
            legacy = s.stats_dict()
            core = s.get_core_stats()
            diag = s.get_diag_stats()
            check(core.schema_version == 1 and core.struct_size == 176
                  and core.field_count == 22 and core.reserved0 == 0
                  and diag.schema_version == 1 and diag.struct_size == 840
                  and diag.field_count == 105,
                  "sized: header words sane",
                  f"core=({core.schema_version},{core.struct_size},{core.field_count}) "
                  f"diag=({diag.schema_version},{diag.struct_size},{diag.field_count})")
            check(all(getattr(core, f) == legacy[f] for f in synsat.CORE_STATS_FIELDS)
                  and all(getattr(diag, f) == legacy[f]
                          for f in synsat.DIAG_STATS_FIELDS if f in legacy),
                  "sized: core/diag values match legacy stats_dict")
            check(all(getattr(diag, f) == 0 for f in synsat._PHASE_TIMER_FIELDS),
                  "sized: diag-only phase timers zero with timing off")
            cd, dd = s.stats_dicts()
            check(cd["conflicts"] == legacy["conflicts"]
                  and dd["ge_abstain_matrix_cap"] == legacy["ge_abstain_matrix_cap"]
                  and cd["schema_version"] == 1,
                  "sized: stats_dicts agrees")
            # Raw canary: header-only capacity writes only the header.
            buf = (ctypes.c_uint64 * 8)(*([UINT64_SENTINEL] * 8))
            req = lib.synsat_get_stats_sized(
                s.handle, synsat.SYNSAT_STATS_KIND_CORE, 0, buf, 32)
            check(req == 176 and buf[0] == 1 and buf[4] == UINT64_SENTINEL,
                  "sized: raw header-only capacity canary",
                  f"req={req} buf0={buf[0]} buf4={buf[4]}")
            # Sub-header capacity writes nothing.
            req = lib.synsat_get_stats_sized(
                s.handle, synsat.SYNSAT_STATS_KIND_CORE, 0, buf, 8)
            check(req == 176 and buf[0] == 1,
                  "sized: raw sub-header writes nothing (buf unchanged)")
            check(len(s.get_core_stats(99).as_dict()) == 22
                  and s.get_core_stats(99).schema_version == 1,
                  "sized: future want_schema reports library current")
    else:
        print("[SKIP] sized core/diag (library lacks sized symbols)")

    # Optional-symbol fallback: a stub library without the sized symbols
    # must still configure; explicit sized requests raise clearly while
    # the legacy path remains the fallback.
    _required = (
        "synsat_version", "synsat_stats_size", "synsat_create",
        "synsat_destroy", "synsat_add_clause", "synsat_load_dimacs",
        "synsat_load_dimacs_string", "synsat_set_variable_scope",
        "synsat_set_reduce_interval", "synsat_set_restart_policy",
        "synsat_set_synthesis_branching", "synsat_set_clause_subsumption",
        "synsat_set_binary_implication_simplification",
        "synsat_set_blocking_literals", "synsat_set_clause_minimization",
        "synsat_set_proof_enabled", "synsat_enable_lrup",
        "synsat_set_limits", "synsat_solve", "synsat_copy_model",
        "synsat_copy_core", "synsat_copy_proof", "synsat_copy_lrup_proof",
        "synsat_get_stats", "synsat_variable_count", "synsat_clause_count",
        "synsat_interrupt", "synsat_clear_interrupt",
    )
    fake = types.SimpleNamespace(**{name: (lambda *a: 0) for name in _required})
    synsat._configure(fake)  # must not raise despite missing sized symbols
    fake_solver = synsat.Solver.__new__(synsat.Solver)
    fake_solver._lib = fake
    fake_solver._handle = 1
    fake_solver._closed = False
    try:
        fake_solver.get_core_stats()
        check(False, "sized fallback: old-library sized request raises")
    except RuntimeError:
        check(not getattr(fake, "_synsat_has_sized_stats", True),
              "sized fallback: _configure marks sized symbols absent; "
              "explicit sized request raises")

    # Empty-clause C contract: clean no-op, handle stays usable.
    with synsat.Solver(lib=lib) as s:
        check(s.add_clause([]) == 0 and s.add_clause([0, 0]) == 0,
              "empty clause: add_clause returns 0")
        check(s.clause_count() == 0, "empty clause: count unchanged")
        s.add_clause([1])
        check(s.solve() == synsat.SYNSAT_SAT, "empty clause: handle usable")

    # Empty-clause contrast (documented WARNING in synsat_c_api.h): an
    # empty clause in DIMACS input loads successfully and is UNSAT,
    # unlike the add_clause no-op above.
    with synsat.Solver(lib=lib) as s:
        check(s.load_dimacs_string("p cnf 1 2\n1 0\n0\n") == 1,
              "empty clause: DIMACS empty clause loads")
        check(s.solve() == synsat.SYNSAT_UNSAT,
              "empty clause: DIMACS empty clause is UNSAT")

    # Every remaining setter + interrupt + proof, exercised once (signature
    # smoke): a wrong argtype would raise or corrupt here.
    with synsat.Solver(lib=lib) as s:
        s.set_variable_scope(1, 0, -1, -1)
        s.set_reduce_interval(100)
        s.set_restart_policy(0)
        s.set_synthesis_branching(True)
        s.set_clause_subsumption(True)
        s.set_binary_implication_simplification(True)
        s.set_blocking_literals(True)
        s.set_clause_minimization(True)
        s.set_proof_enabled(True)
        s.set_limits(0, 0)
        s.interrupt()
        s.clear_interrupt()
        check(True, "setters/interrupt smoke (no crash)")
    with synsat.Solver(lib=lib) as s:
        s.set_proof_enabled(True)
        for clause in php:
            s.add_clause(clause)
        check(s.solve() == synsat.SYNSAT_UNSAT, "proof: php43 UNSAT")
        proof = s.copy_proof()
        check(len(proof) > 0 and proof.rstrip().endswith(b"0"),
              "proof: DRUP text non-empty, 0-terminated",
              f"len={len(proof)} head={proof[:40]!r}")

    # LRUP accessor: enable before clauses (instead of DRUP), copy is
    # repeatable/non-consuming, and the text verifies with the CLI
    # checker (--check-proof) when a CLI is available. The same bytes
    # are checker-verified in-process by tests/test_c_api.cpp.
    with synsat.Solver(lib=lib) as s:
        s.enable_lrup()
        for clause in php:
            s.add_clause(clause)
        check(s.solve() == synsat.SYNSAT_UNSAT, "lrup: php43 UNSAT")
        check(s.copy_core() == [], "lrup: root UNSAT core empty")
        lrup = s.copy_lrup_proof()
        check(len(lrup) > 0, "lrup: copy non-empty",
              f"len={len(lrup)} head={lrup[:40]!r}")
        check(s.copy_lrup_proof() == lrup, "lrup: copy repeatable")
        if cli is not None:
            with tempfile.TemporaryDirectory() as td:
                cnf_path = Path(td) / "php43.cnf"
                proof_path = Path(td) / "php43.lrup"
                cnf_path.write_text(dimacs(php, php_vars))
                proof_path.write_bytes(lrup)
                proc = subprocess.run(
                    [str(cli), "--check-proof", str(cnf_path), str(proof_path)],
                    capture_output=True, text=True, timeout=60,
                )
                check(proc.returncode == 0 and '"verified":true' in proc.stdout,
                      "lrup: CLI --check-proof verifies copy",
                      f"rc={proc.returncode} out={proc.stdout[:200]!r}")
        else:
            print("[SKIP] lrup: CLI --check-proof (no CLI; C++ test covers checker)")
    with synsat.Solver(lib=lib) as s:
        s.add_clause([1])
        s.add_clause([-1])
        check(s.solve() == synsat.SYNSAT_UNSAT, "lrup: tiny UNSAT w/o LRUP")
        check(s.copy_lrup_proof() == b"", "lrup: empty when never enabled")

    # IPASIR shim subset + documented gaps.
    ip = synsat.ipasir_init(lib=lib)
    try:
        for lit in (1, 2, 0):
            synsat.ipasir_add(ip, lit)
        synsat.ipasir_assume(ip, -1)
        check(synsat.ipasir_solve(ip) == synsat.SYNSAT_SAT, "ipasir: solve SAT")
        check(synsat.ipasir_val(ip, 1) == -1 and synsat.ipasir_val(ip, 2) == 2,
              "ipasir: val(1)==-1, val(2)==2",
              f"got {synsat.ipasir_val(ip, 1)}, {synsat.ipasir_val(ip, 2)}")
        check(synsat.ipasir_status(ip, -1) == 0,
              "ipasir_status: 0 after SAT (no core)")
        synsat.ipasir_assume(ip, -1)
        synsat.ipasir_assume(ip, -2)
        check(synsat.ipasir_solve(ip) == synsat.SYNSAT_UNSAT,
              "ipasir_status: solve {-1,-2} UNSAT")
        check(synsat.ipasir_status(ip, -1) == 1
              and synsat.ipasir_status(ip, -2) == 1,
              "ipasir_status: assumed core literals return 1",
              "got "
              f"{synsat.ipasir_status(ip, -1)}, {synsat.ipasir_status(ip, -2)}")
        check(synsat.ipasir_status(ip, 1) == 0
              and synsat.ipasir_status(ip, 2) == 0
              and synsat.ipasir_status(ip, 3) == 0,
              "ipasir_status: negations/non-assumptions return 0")
        check(synsat.ipasir_failed(ip, -1) == 1,
              "ipasir_failed: canonical alias agrees")
        synsat.ipasir_assume(ip, -1)
        check(synsat.ipasir_solve(ip) == synsat.SYNSAT_SAT
              and synsat.ipasir_status(ip, -1) == 0,
              "ipasir_status: cleared after next SAT solve")
        for fn, label in (
            (lambda: synsat.ipasir_set_learn(ip), "ipasir_set_learn gap"),
            (lambda: synsat.ipasir_set_terminate(ip), "ipasir_set_terminate gap"),
            (lambda: synsat.ipasir_add(ip, 0), "ipasir empty-clause gap"),
        ):
            try:
                fn()
                check(False, label, "expected NotImplementedError/ValueError")
            except (NotImplementedError, ValueError):
                check(True, label)
    finally:
        synsat.ipasir_release(ip)

    # F15: a library planted in the CWD must NOT be loaded implicitly.
    # Subprocess with cwd = a temp dir holding copies of the real library
    # under every well-known name, $SYNSAT_LIB unset: discovery must skip
    # the CWD (either loading a build/module-dir copy, or not finding any
    # library at all) and must never return a planted path.
    real_lib = None
    if args.lib:
        real_lib = Path(args.lib).resolve()
    elif os.environ.get("SYNSAT_LIB"):
        real_lib = Path(os.environ["SYNSAT_LIB"]).resolve()
    if real_lib is not None and real_lib.is_file():
        with tempfile.TemporaryDirectory() as td:
            planted_dir = Path(td)
            planted = planted_dir / synsat._candidate_names()[0]
            for name in synsat._candidate_names():
                shutil.copyfile(real_lib, planted_dir / name)
            script = (
                "import synsat\n"
                "from pathlib import Path\n"
                "cwd = Path.cwd().resolve()\n"
                "print('cwd_in_dirs=' + str(any("
                "d.resolve() == cwd for d in synsat._candidate_dirs())))\n"
                "lib = synsat.load_library()\n"
                "print(getattr(lib, '_name', ''))\n"
            )
            env = dict(os.environ)
            env.pop("SYNSAT_LIB", None)
            here = str(Path(__file__).resolve().parent)
            env["PYTHONPATH"] = here + os.pathsep + env.get("PYTHONPATH", "")
            proc = subprocess.run(
                [sys.executable, "-c", script],
                cwd=td, env=env, capture_output=True, text=True, timeout=60,
            )
            out_lines = proc.stdout.splitlines()
            cwd_ok = "cwd_in_dirs=False" in out_lines
            loaded = out_lines[-1].strip() if proc.returncode == 0 and out_lines else ""
            loaded_not_planted = (
                not loaded
                or Path(loaded).resolve() != planted.resolve()
            )
            not_found_ok = proc.returncode != 0 and (
                "not found" in proc.stderr.lower()
            )
            check(cwd_ok and loaded_not_planted and (proc.returncode == 0 or not_found_ok),
                  "F15: CWD-planted DLL not loaded",
                  f"rc={proc.returncode} loaded={loaded!r} "
                  f"planted={str(planted)!r} err={proc.stderr[:200]!r}")
    else:
        print("[SKIP] F15 CWD-planted DLL (no --lib/$SYNSAT_LIB to plant)")

    if FAILURES:
        print(f"\nPARITY FAIL ({len(FAILURES)}): {FAILURES}")
        return 1
    print("\nPARITY PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
