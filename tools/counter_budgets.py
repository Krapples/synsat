#!/usr/bin/env python3
"""Deterministic counter-trajectory budgets for synsat (--stats-json).

Machine-independent strict perf gate (team quality N4): for each case in
the budgets file, run the solver once in a fresh process with fixed
flags (conflict caps / seeds are part of the case) and compare the
deterministic ``--stats-json`` integer counters *exactly*.  No
wall-clock value is ever asserted: ``--timeout`` is only a hang guard
that kills a stuck process, never a comparison.  Timing fields
(``*_ns``, ``elapsed_s``) are excluded by construction -- only the
explicit ``COMPARED_FIELDS`` allowlist below is ever compared.

Usage:
    python3 tools/counter_budgets.py --exe PATH --budgets PATH
                                     [--timeout SECONDS] [--repeat N]
    python3 tools/counter_budgets.py --exe PATH --budgets PATH --update

Budgets file: a JSON list of cases (a ``{"cases": [...]}`` object is
also accepted on read and preserved on update), each case::

    {"name": "...",                  # unique, human-readable
     "instance": "tests/data/...",  # repo-relative plain CNF path
     "args": ["--stats-json", "--conflicts", "100"],
     "expected_exit": 0,            # solver exit code (10 SAT / 20 UNSAT / 0 UNKNOWN)
     "expected_verdict": "UNKNOWN", # SAT / UNSAT / UNKNOWN (stdout s-line)
     "counters": {"conflicts": 100, ...}}   # exact COMPARED_FIELDS values

Instances are checked-in plain (or gzip) CNFs under the repo root
(``--root``, default: this script's parent's parent).  The instance
path is appended after ``args``; ``--stats-json`` is added if a case
omits it.  Only single-process plain-CDCL configurations belong here:
lanes that race on wall clock (competitive / cubes portfolios) have
non-deterministic counters by construction and are deliberately
excluded.

Update workflow (intentional trajectory changes only):
    1. Edit cases in the budgets file if instances/args change (a new
       case only needs name/instance/args).
    2. Regenerate from a freshly built exe:
       ``--update`` reruns every case and rewrites
       expected_exit/expected_verdict/counters in place.
    3. Review the git diff of ``counter_budgets.json`` like a perf
       report ("conflicts +12% on php65-reduce-scope-gc") before
       committing it with the change that moved the trajectory.
       Never blind-update to hide a divergence you have not explained
       -- in particular a Windows-vs-Linux counter difference on the
       same budgets is a finding to investigate, not a re-baseline.

Determinism self-check: ``--repeat 2`` runs every case twice
back-to-back and requires both runs to match the budgets (the CTest
registration uses it).  Exit codes: 0 = all cases match, 1 = a case
mismatched/timed out, 2 = usage/preflight error (missing exe,
budgets, or instance; malformed budgets file).
"""
import argparse
import json
import os
import subprocess
import sys
from pathlib import Path

# The ONLY stats-json fields ever compared, in emitter order.  This is
# the unconditional integer core of the --stats-json line (cf_main.c):
# every field here is emitted on every plain run, so a budget must
# pin exactly this set (when present in the actual output).  Timing
# fields (search_ns, proof_record_ns, *_mode_ns, elapsed_s) and the
# conditional ge_*/phase-timing groups are deliberately absent.
COMPARED_FIELDS = [
    "conflicts",
    "decisions",
    "propagations",
    "restarts",
    "reused_levels",
    "learned",
    "deleted",
    "reason_uses",
    "watcher_blocker_hits",
    "watcher_visits",
    "watcher_clause_fetches",
    "watcher_stale_entries",
    "watcher_relocations",
    "binary_visits",
    "binary_propagations",
    "binary_conflicts",
    "learned_literals_before_minimization",
    "learned_literals_removed",
    "dwarf_scans",
    "learned_literals_shrunk",
    "garbage_collections",
    "clauses_relocated",
    "watcher_clause_remaps",
    "binary_clause_remaps",
    "native_cardinality_propagations",
    "native_cardinality_conflicts",
    "long_clause_literal_scans",
    "learned_lbd_updates",
    "subsumed_clauses",
    "exported_clauses",
    "imported_clauses",
    "binary_clauses_simplified",
    "inprocess_rounds",
    "inprocess_propagations",
    "root_simplified_clauses",
    "probes",
    "failed_literals",
    "vivify_checks",
    "vivified_clauses",
    "vivified_literals",
    "inprocess_subsumed",
    "strengthened_clauses",
    "eliminated_variables",
    "resolvents",
    "gates",
    "substituted_variables",
    "subsume_steps",
    "eliminate_steps",
    "gate_detection_steps",
    "root_simplify_calls",
    "root_simplify_scans",
    "root_simplify_literals",
    "mode_switches",
    "stable_conflicts",
    "rephases",
    "cold_restarts",
    "stall_triggers",
    "focused_vmtf_conflicts",
    "focused_mode_conflicts",
    "stable_mode_conflicts",
    "focused_mode_propagations",
    "stable_mode_propagations",
    "sc_decisions",
    "mc_decisions",
    "clean_decisions",
    "sc_learned",
    "mc_learned",
    "sc_learned_lbd_sum",
    "mc_learned_lbd_sum",
]
_COMPARED_SET = frozenset(COMPARED_FIELDS)

_VERDICTS = ("SAT", "UNSAT", "UNKNOWN")


class PreflightError(Exception):
    """Usage/preflight failure -> exit 2."""


def case_name(case, idx):
    name = case.get("name")
    return name if isinstance(name, str) and name else f"case{idx}"


def load_budgets(path):
    """Return (top_level, cases); top_level preserves list vs object."""
    try:
        with open(path, encoding="utf-8") as fh:
            data = json.load(fh)
    except (OSError, ValueError) as e:
        raise PreflightError(f"cannot read budgets {path}: {e}")
    if isinstance(data, list):
        return data, data
    if isinstance(data, dict) and isinstance(data.get("cases"), list):
        return data, data["cases"]
    raise PreflightError(
        f"budgets {path}: top level must be a JSON list of cases "
        f"(or an object with a 'cases' list)")


def validate_cases(cases, root, need_counters):
    seen = set()
    for idx, case in enumerate(cases):
        label = f"case {idx}"
        if not isinstance(case, dict):
            raise PreflightError(f"{label}: not an object")
        name = case_name(case, idx)
        label = f"case '{name}'"
        if name in seen:
            raise PreflightError(f"{label}: duplicate case name")
        seen.add(name)
        inst = case.get("instance")
        if not isinstance(inst, str) or not inst:
            raise PreflightError(f"{label}: missing/invalid 'instance'")
        inst_path = Path(inst)
        if inst_path.is_absolute() or ".." in inst_path.parts:
            raise PreflightError(
                f"{label}: instance must be a repo-relative path: {inst!r}")
        resolved = (root / inst_path)
        if not resolved.is_file():
            raise PreflightError(
                f"{label}: instance not found under root {root}: {inst}")
        args = case.get("args", [])
        if not isinstance(args, list) or not all(isinstance(a, str) for a in args):
            raise PreflightError(f"{label}: 'args' must be a list of strings")
        if need_counters:
            counters = case.get("counters")
            if not isinstance(counters, dict) or not counters:
                raise PreflightError(
                    f"{label}: missing/empty 'counters' "
                    f"(run with --update to generate them)")
            for key, val in counters.items():
                if key not in _COMPARED_SET:
                    raise PreflightError(
                        f"{label}: counter '{key}' is not in COMPARED_FIELDS "
                        f"(timing/unknown fields are never budgeted)")
                if type(val) is not int:  # exact int; bool is excluded too
                    raise PreflightError(
                        f"{label}: counter '{key}' is not an integer: {val!r}")
            if "expected_exit" not in case or type(case["expected_exit"]) is not int:
                raise PreflightError(f"{label}: missing integer 'expected_exit'")
            if case.get("expected_verdict") not in _VERDICTS:
                raise PreflightError(
                    f"{label}: 'expected_verdict' must be one of {_VERDICTS}")


def parse_verdict(stdout):
    for line in (stdout or "").splitlines():
        s = line.strip()
        if s.startswith("s "):
            word = s[2:].strip().upper()
            if word.startswith("SATISFIABLE"):
                return "SAT"
            if word.startswith("UNSATISFIABLE"):
                return "UNSAT"
            if word.startswith("UNKNOWN"):
                return "UNKNOWN"
            return None
    return None


def parse_stats_json(stderr):
    stats = None
    for line in (stderr or "").splitlines():
        s = line.strip()
        if s.startswith("{"):
            try:
                obj = json.loads(s)
            except ValueError:
                continue
            if isinstance(obj, dict):
                stats = obj
    return stats


def extract_counters(stats):
    return {k: stats[k] for k in COMPARED_FIELDS
            if type(stats.get(k)) is int}


def run_case(exe, root, case, timeout):
    """Run one case once. Returns dict(ok, detail, counters, verdict, rc)."""
    args = list(case.get("args", []))
    if "--stats-json" not in args and "--stats=json" not in args:
        args.append("--stats-json")
    inst_path = root / case["instance"]
    argv = [str(exe)] + args + [str(inst_path)]
    env = dict(os.environ)
    env["SYNSAT_PROGRESS"] = "off"
    try:
        proc = subprocess.run(argv, capture_output=True, text=True,
                              errors="replace", timeout=timeout, env=env,
                              cwd=str(root))
    except subprocess.TimeoutExpired:
        return {"ok": False,
                "detail": f"timeout after {timeout:g}s (hang guard; "
                          f"no wall-clock comparison is made)",
                "counters": None, "verdict": None, "rc": None}
    except OSError as e:
        return {"ok": False, "detail": f"cannot launch solver: {e}",
                "counters": None, "verdict": None, "rc": None}
    stats = parse_stats_json(proc.stderr)
    if stats is None:
        tail = (proc.stderr or "").strip().splitlines()[-3:]
        return {"ok": False,
                "detail": f"no --stats-json line on stderr (rc="
                          f"{proc.returncode}); stderr tail: {tail}",
                "counters": None, "verdict": parse_verdict(proc.stdout),
                "rc": proc.returncode}
    return {"ok": True, "detail": "", "counters": extract_counters(stats),
            "verdict": parse_verdict(proc.stdout), "rc": proc.returncode}


def build_parser():
    ap = argparse.ArgumentParser(
        description="Deterministic counter-trajectory budgets "
                    "(exact --stats-json integer comparison).")
    ap.add_argument("--exe", required=True, help="path to the synsat binary")
    ap.add_argument("--budgets", required=True,
                    help="path to counter_budgets.json")
    ap.add_argument("--root", default=None,
                    help="repo root for instance paths (default: this "
                         "script's parent's parent)")
    ap.add_argument("--timeout", type=float, default=30.0,
                    help="per-case hang-guard timeout in seconds "
                         "(default: 30; never asserted as a budget)")
    ap.add_argument("--repeat", type=int, default=1,
                    help="run each case this many times; every run must "
                         "match (default: 1; use 2 as the determinism "
                         "self-check)")
    ap.add_argument("--update", action="store_true",
                    help="regenerate expected_exit/expected_verdict/"
                         "counters in the budgets file from --exe "
                         "(review the diff before committing)")
    return ap


def main(argv=None):
    args = build_parser().parse_args(argv)
    if args.timeout <= 0:
        print("error: --timeout must be > 0", file=sys.stderr)
        return 2
    if args.repeat < 1:
        print("error: --repeat must be >= 1", file=sys.stderr)
        return 2

    root = Path(args.root).resolve() if args.root else \
        Path(__file__).resolve().parent.parent
    if not root.is_dir():
        print(f"error: repo root not found: {root}", file=sys.stderr)
        return 2
    exe = Path(args.exe)
    if not exe.is_file():
        print(f"error: solver binary not found: {exe}", file=sys.stderr)
        return 2
    budgets_path = Path(args.budgets)
    try:
        top, cases = load_budgets(budgets_path)
        if not cases:
            raise PreflightError(f"budgets {budgets_path}: no cases")
        validate_cases(cases, root, need_counters=not args.update)
    except PreflightError as e:
        print(f"error: {e}", file=sys.stderr)
        return 2

    failures = 0
    first_runs = []
    for idx, case in enumerate(cases):
        name = case_name(case, idx)
        first = None
        for rep in range(args.repeat):
            run = run_case(exe, root, case, args.timeout)
            where = f"[{idx + 1}/{len(cases)}] {name}"
            if rep:
                where += f" (repeat {rep + 1}/{args.repeat})"
            if not run["ok"]:
                failures += 1
                print(f"{where}: FAIL ({run['detail']})", flush=True)
                continue
            if first is None:
                first = run
            if args.update:
                if run["counters"] != first["counters"] or \
                        run["verdict"] != first["verdict"] or \
                        run["rc"] != first["rc"]:
                    failures += 1
                    print(f"{where}: FAIL (repeat run differs from first "
                          f"run; refusing to write budgets)", flush=True)
                else:
                    print(f"{where}: run ok (verdict={run['verdict']}, "
                          f"rc={run['rc']})", flush=True)
                continue
            problems = []
            if run["rc"] != case["expected_exit"]:
                problems.append(
                    f"exit {run['rc']} != expected {case['expected_exit']}")
            if run["verdict"] != case["expected_verdict"]:
                problems.append(
                    f"verdict {run['verdict']} != expected "
                    f"{case['expected_verdict']}")
            budget = case["counters"]
            actual = run["counters"]
            if set(actual) != set(budget):
                missing = sorted(set(budget) - set(actual))
                extra = sorted(set(actual) - set(budget))
                if missing:
                    problems.append(f"budgeted fields absent from output: "
                                    f"{missing}")
                if extra:
                    problems.append(f"output fields not budgeted (stale "
                                    f"budgets? run --update and review): "
                                    f"{extra}")
            diffs = {k: (budget[k], actual[k]) for k in budget
                     if k in actual and actual[k] != budget[k]}
            if diffs:
                shown = dict(list(diffs.items())[:12])
                problems.append(
                    f"counter drift in {len(diffs)} field(s) "
                    f"(budgeted, actual): {shown}")
            if problems:
                failures += 1
                print(f"{where}: FAIL ({'; '.join(problems)})", flush=True)
            else:
                print(f"{where}: PASS (verdict={run['verdict']}, "
                      f"rc={run['rc']}, {len(actual)} counters exact)",
                      flush=True)
        first_runs.append(first)

    if args.update:
        if failures or any(r is None for r in first_runs):
            print(f"update aborted: {failures} failing run(s); budgets "
                  f"file untouched", flush=True)
            return 1
        for idx, case in enumerate(cases):
            run = first_runs[idx]
            fresh = {"name": case_name(case, idx),
                     "instance": case["instance"],
                     "args": list(case.get("args", [])),
                     "expected_exit": run["rc"],
                     "expected_verdict": run["verdict"],
                     "counters": run["counters"]}
            # Preserve any extra authored keys, in authored order last.
            for key, val in case.items():
                if key not in fresh:
                    fresh[key] = val
            cases[idx] = fresh
        text = json.dumps(top, indent=2) + "\n"
        try:
            budgets_path.write_text(text, encoding="utf-8")
        except OSError as e:
            print(f"error: cannot write budgets {budgets_path}: {e}",
                  file=sys.stderr)
            return 2
        print(f"updated {budgets_path}: {len(cases)} case(s) regenerated "
              f"from {exe}; review the diff before committing")
        return 0

    if failures:
        print(f"FAIL: {failures} failing run(s) across {len(cases)} "
              f"case(s) ({args.repeat} run(s) each)")
        return 1
    print(f"PASS: {len(cases)} case(s) x {args.repeat} run(s), all "
          f"counters exact (no wall-clock assertions)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
