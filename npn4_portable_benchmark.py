#!/usr/bin/env python3
"""Portable NPN4 solver runner; standard library only.

This file can be copied into another repository. It generates the same 220
nontrivial four-input NPN representatives used by the project's full-NPN4
comparison, launches a solver once per target (or once per target and budget),
and writes reproducible JSONL records.
Each truth table is a 16-bit integer printed as four hex digits; bit ``a`` is
the output for assignment ``a``, whose input index ``i`` is stored in bit ``i``.

Example: a solver that performs its own budget search and prints a conventional
SAT/UNSAT status line or a JSON ``status``/``final`` field:

  python npn4_portable_benchmark.py --solver path/to/solver \\
    --solver-arg=--n --solver-arg={n} \\
    --solver-arg=--tt --solver-arg={tt0x} \\
    --solver-arg=--start --solver-arg={min_budget} \\
    --solver-arg=--max --solver-arg={max_budget} \\
    --min-budget 1 --max-budget 12 --timeout 60 --workers 4 \\
    --output npn4-results.jsonl

For an exact-budget interface, add ``--budget-range 1:12`` and pass
``--solver-arg=--budget --solver-arg={budget}``. Solver arguments are passed
directly to subprocess (no shell); use repeated ``--solver-arg`` options. If a
solver reads its instance from standard input, ``--stdin-template`` can provide
that text with the same target placeholders.

Scheduling: ``--prior OLD.jsonl`` launches the jobs that took longest in an
earlier run first. If the solver arguments contain ``{threads}`` (for example
``--solver-arg=--cubes --solver-arg={threads}``), jobs predicted to outlast the
ideal makespan get more threads (powers of two up to ``--max-job-threads``),
and ``--thread-budget`` caps the threads in use at once (default ``--workers``).
On this project's 220 targets with 22 threads (2026-12-04), one thread per job
(``--cubes 0``) took 624 s wall, with one timeout at 600 s, because four
targets set the tail. With ``--prior`` and ``--cubes {threads}`` the same run
took 189 s with no timeout: those four got 2-8 threads.

Default status parsing recognizes common SAT, UNSAT, UNKNOWN, TIMEOUT and
ABORTED status lines or JSON ``status``/``final`` fields. Other formats can
provide ``--status-regex`` with a named ``status`` capture group. This runner
records solver-reported outcomes and timings. It does not verify witnesses or
proofs; use the solver's independent checker for those claims.
"""

from __future__ import annotations

import argparse
import datetime as _datetime
import itertools
import json
import math
import os
import platform
import queue
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path
from typing import BinaryIO


DEFAULT_STATUS_REGEX = (
    r'(?im)(?:^\s*(?:s\s+)?|["\']?(?:status|final)["\']?\s*[:=]\s*["\']?)'
    r'(?P<status>UNSATISFIABLE|UNSAT(?:_[A-Z0-9_]+)?|'
    r'SATISFIABLE|SAT(?:_[A-Z0-9_]+)?|UNKNOWN|TIMEOUT|ABORTED)\b'
)


def npn4_representatives() -> list[int]:
    """Return the 222 canonical NPN classes for four-input truth tables."""
    maps = []
    for permutation in itertools.permutations(range(4)):
        for negated_inputs in range(16):
            maps.append([
                sum((((row >> permutation[index]) & 1) ^
                     ((negated_inputs >> index) & 1)) << index
                    for index in range(4))
                for row in range(16)
            ])

    seen: set[int] = set()
    representatives = []
    for truth in range(1 << 16):
        if truth in seen:
            continue
        orbit = set()
        for mapping in maps:
            transformed = sum(((truth >> mapping[row]) & 1) << row
                              for row in range(16))
            orbit.add(transformed)
            orbit.add(transformed ^ 0xFFFF)
        seen.update(orbit)
        representatives.append(min(orbit))

    if len(representatives) != 222 or len(set(representatives)) != 222:
        raise RuntimeError(f"expected 222 total NPN4 classes, found {len(representatives)}")
    return sorted(representatives)


def essential_support(truth: int) -> int:
    """Count essential inputs while retaining the original four-bit table."""
    support = 0
    for bit in range(4):
        mask = 1 << bit
        for row in range(16):
            if row & mask:
                continue
            if ((truth >> row) & 1) != ((truth >> (row | mask)) & 1):
                support |= mask
                break
    return support.bit_count()


def make_targets(include_trivial: bool = False) -> list[dict]:
    targets = []
    for truth in npn4_representatives():
        support = essential_support(truth)
        if not include_trivial and support <= 1:
            continue
        tt = f"{truth:04x}"
        targets.append({
            "name": f"npn4-{tt}",
            "family": "npn4",
            "n": 4,
            "essential_inputs": support,
            "tt": tt,
            "tt0x": f"0x{tt}",
            "tt_int": truth,
            "care": "ffff",
            "source": "exhaustive four-input NPN orbit enumeration",
        })
    expected = 222 if include_trivial else 220
    if len(targets) != expected or len({target["tt"] for target in targets}) != expected:
        raise RuntimeError(f"expected {expected} unique targets, found {len(targets)}")
    return targets


def parse_budget_range(value: str) -> tuple[int, int]:
    try:
        left, right = value.split(":", 1)
        low, high = int(left), int(right)
    except (ValueError, TypeError):
        raise argparse.ArgumentTypeError("budget range must have the form MIN:MAX")
    if low < 0 or high < low:
        raise argparse.ArgumentTypeError("budget range must satisfy 0 <= MIN <= MAX")
    return low, high


def normalize_status(value: str) -> str:
    value = value.upper()
    if value.startswith("UNSAT"):
        return "UNSAT"
    if value.startswith("SAT"):
        return "SAT"
    if value in {"UNKNOWN", "TIMEOUT", "ABORTED"}:
        return "UNKNOWN"
    return "UNPARSED"


def as_text(text: str | bytes | None) -> str:
    if text is None:
        return ""
    if isinstance(text, bytes):
        return text.decode("utf-8", errors="replace")
    return text


def tail(text: str | bytes | None, limit: int) -> str:
    return as_text(text)[-limit:]


def _read_text_tail(handle: BinaryIO, limit: int) -> str:
    """Read the last ``limit`` chars from a binary capture file.

    Decodes like the previous text-mode capture (UTF-8, replacement on
    error, universal newlines). A UTF-8 character is at most four bytes,
    so reading ``4 * limit + 4`` bytes always covers the last ``limit``
    characters; the slack absorbs a character split at the window start,
    whose replacement char(s) the final slice drops.
    """
    if limit <= 0:
        return ""
    handle.seek(0, os.SEEK_END)
    size = handle.tell()
    amount = min(size, 4 * limit + 4)
    if amount <= 0:
        return ""
    handle.seek(size - amount)
    text = handle.read(amount).decode("utf-8", errors="replace")
    text = text.replace("\r\n", "\n").replace("\r", "\n")
    return text[-limit:]


def _kill_process(process: subprocess.Popen) -> None:
    """Kill a timed-out solver, its POSIX process group included if any."""
    try:
        if os.name == "posix":
            # start_new_session=True made the solver a group leader, so
            # its pid is also the process-group id.
            os.killpg(process.pid, signal.SIGKILL)
        else:
            process.kill()
    except OSError:
        try:
            process.kill()
        except OSError:
            pass


def template_values(target: dict, budget: int | None,
                    min_budget: int, max_budget: int, threads: int = 1) -> dict:
    values = dict(target)
    values.update({
        "budget": "" if budget is None else budget,
        "min_budget": min_budget,
        "max_budget": max_budget,
        "threads": threads,
    })
    return values


def make_command(solver: str, solver_args: list[str], target: dict,
                 budget: int | None, min_budget: int, max_budget: int,
                 threads: int = 1) -> list[str]:
    values = template_values(target, budget, min_budget, max_budget, threads)
    try:
        expanded = [argument.format_map(values) for argument in solver_args]
    except (KeyError, ValueError, IndexError, AttributeError, TypeError) as error:
        raise ValueError(f"invalid --solver-arg template: {error}") from error
    return [solver, *expanded]


def run_one(solver: str, solver_args: list[str], target: dict, budget: int | None,
            min_budget: int, max_budget: int, timeout: float, cwd: str | None,
            status_pattern: re.Pattern, max_output_chars: int,
            log_dir: Path | None, stdin_template: str | None, threads: int = 1) -> dict:
    command = make_command(solver, solver_args, target, budget, min_budget, max_budget,
                           threads)
    stdin_text = None
    if stdin_template is not None:
        values = template_values(target, budget, min_budget, max_budget, threads)
        try:
            stdin_text = stdin_template.format_map(values)
        except (KeyError, ValueError, IndexError, AttributeError, TypeError) as error:
            raise ValueError(f"invalid --stdin-template: {error}") from error
    started = time.perf_counter()
    returncode = None
    stdout = ""
    stderr = ""
    timed_out = False
    launch_error = None
    log_paths = None
    # Bounded capture: redirect stdout/stderr to temp files instead of
    # capture_output=True, which would buffer unbounded solver output in
    # runner RAM. Only the last ``max_output_chars`` chars are read back
    # (see _read_text_tail); with --log-dir the temp files are streamed
    # to the log paths, preserving the previous full-log behavior. The
    # environment is inherited (no env argument), as before.
    with tempfile.TemporaryFile() as stdout_file, \
            tempfile.TemporaryFile() as stderr_file:
        stdin_file = None
        process = None
        try:
            if stdin_text is not None:
                stdin_file = tempfile.TemporaryFile()
                stdin_file.write(stdin_text.encode("utf-8", errors="replace"))
                stdin_file.seek(0)
            process = subprocess.Popen(
                command, cwd=cwd, stdin=stdin_file, stdout=stdout_file,
                stderr=stderr_file, start_new_session=os.name == "posix",
            )
        except OSError as error:
            launch_error = f"{type(error).__name__}: {error}"
        finally:
            if stdin_file is not None:
                stdin_file.close()
        if process is not None:
            try:
                process.wait(timeout=timeout)
            except subprocess.TimeoutExpired:
                timed_out = True
                _kill_process(process)
                process.wait()
            if not timed_out:
                returncode = process.returncode
            stdout = _read_text_tail(stdout_file, max_output_chars)
            stderr = _read_text_tail(stderr_file, max_output_chars)
            if log_dir is not None:
                suffix = "" if budget is None else f"-k{budget}"
                stdout_path = log_dir / f"{target['name']}{suffix}.stdout.txt"
                stderr_path = log_dir / f"{target['name']}{suffix}.stderr.txt"
                stdout_file.seek(0)
                with stdout_path.open("wb") as log_handle:
                    shutil.copyfileobj(stdout_file, log_handle)
                stderr_file.seek(0)
                with stderr_path.open("wb") as log_handle:
                    shutil.copyfileobj(stderr_file, log_handle)
                log_paths = {"stdout": str(stdout_path), "stderr": str(stderr_path)}

    elapsed = time.perf_counter() - started
    if timed_out:
        status = "TIMEOUT"
    elif launch_error:
        status = "LAUNCH_ERROR"
    else:
        # Stdout is authoritative: use its last status match, and only
        # fall back to stderr when stdout has none, so trailing stderr
        # diagnostics cannot override the solver's reported result. A
        # nonzero returncode deliberately does not override a parsed
        # status: this portable runner has no solver-specific expected
        # exit codes, so returncode is recorded verbatim for auditing
        # (preserving existing semantics) instead of downgrading, say,
        # a text-parsed SAT.
        matches = list(status_pattern.finditer(stdout))
        if not matches:
            matches = list(status_pattern.finditer(stderr))
        status = normalize_status(matches[-1].group("status")) if matches else "UNPARSED"

    if log_dir is not None and log_paths is None:
        # Launch failed before there was a capture file to stream;
        # preserve the previous empty log files.
        suffix = "" if budget is None else f"-k{budget}"
        stdout_path = log_dir / f"{target['name']}{suffix}.stdout.txt"
        stderr_path = log_dir / f"{target['name']}{suffix}.stderr.txt"
        stdout_path.write_text(stdout, encoding="utf-8", errors="replace")
        stderr_path.write_text(stderr, encoding="utf-8", errors="replace")
        log_paths = {"stdout": str(stdout_path), "stderr": str(stderr_path)}

    row = {
        "record_type": "run",
        "target": target["name"],
        "n": target["n"],
        "essential_inputs": target["essential_inputs"],
        "tt": target["tt"],
        "care": target["care"],
        "budget": budget,
        "status": status,
        "returncode": returncode,
        "timeout_seconds": timeout,
        "elapsed_seconds": round(elapsed, 6),
        "threads": threads,
        "command": command,
        "witness_or_proof_verified": False,
        "stdout_tail": tail(stdout, max_output_chars),
        "stderr_tail": tail(stderr, max_output_chars),
    }
    if launch_error:
        row["launch_error"] = launch_error
    if timed_out:
        row["timed_out"] = True
    if log_paths:
        row["logs"] = log_paths
    return row


def plan_jobs(jobs: list, prior_path: str | None, thread_budget: int,
              max_job_threads: int, speedup_exponent: float,
              uses_threads: bool) -> list:
    """Return (target, budget, threads, predicted_seconds) in launch order.

    Without a prior run the order is unchanged and every job gets one thread.
    With one, jobs run longest first (by the prior elapsed time, scaled to one
    thread by the same model when the prior row records its threads, so a
    scheduled run can serve as the next prior; unseen jobs get the median).
    When {threads} appears in the solver arguments, a job whose
    predicted time exceeds the ideal makespan (total predicted time / thread
    budget) gets the smallest power-of-two thread count t whose modeled time
    predicted / t**speedup_exponent fits it, up to max_job_threads.
    """
    if not prior_path:
        return [(target, budget, 1, None) for target, budget in jobs]
    prior = {}
    with open(prior_path, encoding="utf-8") as handle:
        for line in handle:
            # Skip malformed prior lines (blank, bad JSON, non-object,
            # or missing/non-numeric/non-finite/negative timing fields)
            # instead of aborting the whole run; valid lines behave
            # exactly as before.
            if not line.strip():
                continue
            try:
                row = json.loads(line)
            except ValueError:
                continue
            if not isinstance(row, dict):
                continue
            if row.get("record_type") != "run" or "elapsed_seconds" not in row \
                    or "target" not in row:
                continue
            try:
                threads = max(1, int(row.get("threads") or 1))
                seconds = float(row["elapsed_seconds"]) * threads ** speedup_exponent
                if not math.isfinite(seconds) or seconds < 0:
                    continue
                prior[(row["target"], row.get("budget"))] = seconds
            except (TypeError, ValueError, OverflowError):
                continue
    known = sorted(prior.values())
    median = known[len(known) // 2] if known else 0.0
    predicted = [prior.get((target["name"], budget), median) for target, budget in jobs]
    makespan = sum(predicted) / max(1, thread_budget)
    cap = max(1, min(max_job_threads, thread_budget))
    planned = []
    for (target, budget), seconds in zip(jobs, predicted):
        threads = 1
        if uses_threads:
            while (threads < cap and makespan > 0 and
                   seconds / threads ** speedup_exponent > makespan):
                threads = min(cap, threads * 2)
        planned.append((target, budget, threads, seconds))
    planned.sort(key=lambda job: -job[3])
    return planned


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Run a solver over the 220 nontrivial four-input NPN representatives."
    )
    parser.add_argument("--solver", help="solver executable or script host (for example python)")
    parser.add_argument(
        "--solver-arg", action="append", default=[], metavar="ARG",
        help="argument passed directly to the solver; may use {name}, {n}, {tt}, {tt0x}, "
             "{tt_int}, {care}, {essential_inputs}, {budget}, {min_budget}, {max_budget}, "
             "{threads}; "
             "repeat this option for each argument",
    )
    parser.add_argument("--stdin-template",
                        help="optional text sent to solver stdin; supports the same placeholders")
    parser.add_argument("--min-budget", type=int, default=1)
    parser.add_argument("--max-budget", type=int, default=12)
    parser.add_argument("--budget-range", type=parse_budget_range,
                        help="run each target once per exact budget, inclusive, e.g. 1:12")
    parser.add_argument("--timeout", type=float, default=60.0,
                        help="wall-clock cap per solver invocation in seconds (default: 60)")
    parser.add_argument("--workers", type=int, default=1,
                        help="maximum concurrent solver processes (default: 1)")
    parser.add_argument("--thread-budget", type=int,
                        help="total solver threads in use at once (default: --workers); "
                             "each job holds its {threads} count")
    parser.add_argument("--prior",
                        help="JSONL from an earlier run: launch the longest jobs first and, "
                             "with {threads} in the solver arguments, give the jobs that "
                             "would set the tail more threads")
    parser.add_argument("--max-job-threads", type=int, default=8,
                        help="largest {threads} value given to one job (default: 8)")
    parser.add_argument("--speedup-exponent", type=float, default=0.6,
                        help="modeled speedup t**e of a job given t threads (default: 0.6)")
    parser.add_argument("--cwd", help="working directory for solver processes")
    parser.add_argument("--output", default="npn4-results.jsonl",
                        help="JSONL output path (default: npn4-results.jsonl)")
    parser.add_argument("--log-dir", help="optional directory for full per-run stdout/stderr")
    parser.add_argument("--status-regex", default=DEFAULT_STATUS_REGEX,
                        help="regex with named group 'status' for the solver's final status")
    parser.add_argument("--max-output-chars", type=int, default=2000,
                        help="maximum stdout/stderr tail chars stored per JSONL record")
    parser.add_argument("--include-trivial", action="store_true",
                        help="include the constant and single-literal orbits too (222 targets)")
    parser.add_argument("--list-targets", action="store_true",
                        help="print the target JSONL and exit without invoking a solver")
    parser.add_argument("--force", action="store_true", help="overwrite the output file")
    args = parser.parse_args()

    targets = make_targets(args.include_trivial)
    if args.list_targets:
        for target in targets:
            print(json.dumps(target, sort_keys=True))
        return 0

    if not args.solver:
        parser.error("--solver is required unless --list-targets is used")
    if args.timeout <= 0 or args.workers < 1 or args.max_output_chars < 1:
        parser.error("timeout, workers, and max output chars must be positive")
    if args.thread_budget is None:
        args.thread_budget = args.workers
    if args.thread_budget < 1 or args.max_job_threads < 1 or args.speedup_exponent <= 0:
        parser.error("thread budget, max job threads and speedup exponent must be positive")
    if args.min_budget < 0 or args.max_budget < args.min_budget:
        parser.error("budgets must satisfy 0 <= min-budget <= max-budget")
    if args.budget_range and not any("{budget}" in value for value in args.solver_arg):
        parser.error("--budget-range requires a --solver-arg containing {budget}")

    budget_values = (list(range(args.budget_range[0], args.budget_range[1] + 1))
                     if args.budget_range else [None])
    try:
        make_command(args.solver, args.solver_arg, targets[0], budget_values[0],
                     args.min_budget, args.max_budget)
        if args.stdin_template is not None:
            args.stdin_template.format_map(template_values(
                targets[0], budget_values[0], args.min_budget, args.max_budget))
    except (KeyError, ValueError, IndexError, AttributeError, TypeError) as error:
        parser.error(str(error))

    try:
        status_pattern = re.compile(args.status_regex)
    except re.error as error:
        parser.error(f"invalid --status-regex: {error}")
    if "status" not in status_pattern.groupindex:
        parser.error("--status-regex must define a named capture group called 'status'")

    output_path = Path(args.output)
    if output_path.exists() and not args.force:
        parser.error(f"output already exists (use --force to replace): {output_path}")
    output_path.parent.mkdir(parents=True, exist_ok=True)
    log_dir = Path(args.log_dir) if args.log_dir else None
    if log_dir is not None:
        log_dir.mkdir(parents=True, exist_ok=True)

    jobs = [(target, budget) for target in targets for budget in budget_values]
    uses_threads = any("{threads}" in value for value in args.solver_arg)
    plan = plan_jobs(jobs, args.prior, args.thread_budget, args.max_job_threads,
                     args.speedup_exponent, uses_threads)
    metadata = {
        "record_type": "manifest",
        "schema": "portable-npn4-solver-benchmark-v1",
        "target_count": len(targets),
        "runs_expected": len(jobs),
        "include_trivial": args.include_trivial,
        "budget_range": args.budget_range,
        "solver": args.solver,
        "solver_args_template": args.solver_arg,
        "stdin_template": args.stdin_template,
        "timeout_seconds": args.timeout,
        "workers": args.workers,
        "thread_budget": args.thread_budget,
        "prior": args.prior,
        "max_job_threads": args.max_job_threads,
        "speedup_exponent": args.speedup_exponent,
        "working_directory": args.cwd,
        "python": sys.version.split()[0],
        "platform": platform.platform(),
        "timestamp_utc": _datetime.datetime.now(_datetime.timezone.utc).isoformat(),
        "status_regex": args.status_regex,
        "witnesses_and_proofs_independently_verified": False,
    }

    def run_job(target: dict, budget: int | None, threads: int) -> dict:
        try:
            return run_one(args.solver, args.solver_arg, target, budget,
                           args.min_budget, args.max_budget, args.timeout, args.cwd,
                           status_pattern, args.max_output_chars, log_dir,
                           args.stdin_template, threads)
        except Exception as error:
            return {
                "record_type": "run",
                "target": target["name"],
                "n": target["n"],
                "essential_inputs": target["essential_inputs"],
                "tt": target["tt"],
                "budget": budget,
                "threads": threads,
                "status": "RUNNER_ERROR",
                "error": f"{type(error).__name__}: {error}",
                "witness_or_proof_verified": False,
            }

    # Jobs start in plan order whenever a process slot and their thread count
    # are free; a job waiting for threads holds back the ones after it.
    finished = queue.Queue()
    capacity = threading.Condition()
    state = {"threads": args.thread_budget, "processes": args.workers}

    def worker(target: dict, budget: int | None, threads: int) -> None:
        row = run_job(target, budget, threads)
        with capacity:
            state["threads"] += threads
            state["processes"] += 1
            capacity.notify_all()
        finished.put((target, row))

    def launcher() -> None:
        for target, budget, threads, _ in plan:
            with capacity:
                capacity.wait_for(lambda: state["processes"] >= 1 and
                                  state["threads"] >= threads)
                state["threads"] -= threads
                state["processes"] -= 1
            threading.Thread(target=worker, args=(target, budget, threads),
                             daemon=True).start()

    counts = {}
    done = 0
    with output_path.open("w", encoding="utf-8", newline="\n") as output:
        output.write(json.dumps(metadata, sort_keys=True) + "\n")
        output.flush()
        threading.Thread(target=launcher, daemon=True).start()
        while done < len(plan):
            target, row = finished.get()
            output.write(json.dumps(row, sort_keys=True) + "\n")
            output.flush()
            done += 1
            counts[row["status"]] = counts.get(row["status"], 0) + 1
            print(f"[{done}/{len(plan)}] {target['name']} status={row['status']} "
                  f"threads={row.get('threads', 1)}", file=sys.stderr, flush=True)

    print(f"targets={len(targets)} runs={done} statuses={json.dumps(counts, sort_keys=True)}", file=sys.stderr)
    print(f"results={output_path}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
