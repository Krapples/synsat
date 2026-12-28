#!/usr/bin/env python3
"""Frozen-30 regression check: rerun synsat against tools/frozen30 baselines.

Runs one synsat process at a time (sequential only) over the instances in
``tools/frozen30/manifest.json``, decompressing each ``.cnf.xz`` to a temp
file, verifying its decompressed SHA-256, running synsat with the same
per-config cap used for the baseline measurement, checking any SAT model
against every clause, and classifying each instance/config as PASS, WARN
or FAIL.

Usage:
    python tools/regression_check.py [--synsat PATH]
    python tools/regression_check.py --config competitive --only simon-r22-1,xor_op
    python tools/regression_check.py --config default --only mrpp
    python tools/regression_check.py --cap-scale 0.5 --ratio 2.0 --strict
    python tools/regression_check.py --json-out results.json --md-out results.md

Arguments:
    --manifest PATH   Manifest JSON (default: tools/frozen30/manifest.json
                      under the repo root, i.e. this script's parent's
                      parent). Instance .cnf.xz files are resolved relative
                      to the manifest's directory.
    --synsat PATH     synsat binary (default: first existing of
                      <repo>/build/cfull/synsat.exe, <repo>/build/synsat.exe).
    --config VALUE    competitive | default | both (default: both).
                      competitive adds --competitive; default omits it.
    --only LIST       Comma-separated substrings; an instance is selected
                      when any substring occurs in its `file` name
                      (case-insensitive). Default: all instances.
    --cap-scale N     Multiply every manifest cap by N (default: 1.0).
                      The synsat --time-limit AND the subprocess kill
                      timeout both use the scaled cap.
    --ratio N         Time-regression alarm multiplier (default: 2.0).
    --strict          Treat WARN as failure for the exit code.
    --json-out PATH   Also write structured results as JSON.
    --md-out PATH     Also write a Markdown results table.

Classification (per instance/config; first matching rule wins):
    FAIL  decompressed SHA-256 mismatch (or undecompressible/missing .xz;
          solver is not run on unverified content);
          crash (exit code other than 0/10/20, or s-line contradicting the
          exit code; a killed subprocess at cap+10 is a timeout, see WARN);
          solved verdict opposite to `expected_verdict`;
          SAT verdict with a missing/invalid model.
    WARN  baseline was a solve (synsat_{config}_baseline_s is a number, or
          synsat_{config}_verdict is SAT/UNSAT) but the rerun is UNKNOWN
          at the applied cap (solver --time-limit expiry, rc 0, or the
          subprocess timeout kill at cap+10s); or the rerun solved but its
          wall time is > --ratio x baseline_s. The ratio test applies only
          when baseline_s is a number; it is skipped for null baselines.
    PASS  everything else, including: UNKNOWN matching a null baseline
          (pass-by-timeout) and solving inside the cap where the baseline
          was null (an improvement, not a failure).

Exit status: 0 = no FAIL (and no WARN when --strict); 1 = any FAIL (or any
WARN with --strict); 2 = usage/preflight/output error (unreadable manifest,
no instances selected, missing synsat binary, unwritable --json-out/--md-out).
Preflight errors print one clean line to stderr; per-instance failures are
reported as FAIL rows. Neither path prints a Python traceback as a result.

Semantics and caveats:
    * Runs are strictly sequential, one solver process at a time. Timing
      comparisons against single-machine sequential baselines are only
      meaningful without contention; parallel runs would inflate walls.
    * Absolute times are machine-class dependent. The 2x rule is an alarm,
      not proof of regression. Baselines >=10s are single runs (below 10s
      they are median-of-3) and competitive mode is a portfolio whose walls
      vary (manifest/README note e.g. SDP_96), so treat a single excursion
      there as "investigate", not a proven regression. Tiny (<0.1s)
      baselines are dominated by process-startup noise.
    * Cap applied per instance/config is `baseline_cap_{config}_s` from the
      manifest (falling back to `synsat_{config}_timeout_cap_s` when the
      baseline is null, then the instance `cap_s`, then the manifest
      top-level `cap_s`, then 60), multiplied by --cap-scale, and passed
      as synsat --time-limit. PASS-by-timeout therefore means "not solved
      within the applied (possibly trimmed, possibly scaled) cap", e.g. a
      trimmed 30s timeout does not establish "not solved in 60s".
      --cap-scale <1 shrinks every budget, so baseline solves may now hit
      UNKNOWN and WARN; --cap-scale >1 gives null-baseline instances more
      time than they had at baseline time, so solving is an improvement.
    * Verdict parsing mirrors tools/satcomp_bench.py: the stdout s-line is
      authoritative (s SATISFIABLE / s UNSATISFIABLE / s UNKNOWN), rc 10 =
      SAT, 20 = UNSAT, 0 = UNKNOWN-at-limit; rc 0 carrying an s SAT/UNSAT
      line is normalised to that verdict, while an s-line contradicting a
      10/20 exit code is a FAIL (inconsistent/crash). A subprocess killed
      at cap+10s (synsat hang past its own --time-limit) counts as UNKNOWN.
    * SAT models are checked with the same clause-scan semantics as
      satcomp_bench.verify_model: a variable assigned both signs fails,
      a clause falsified under the model fails, clauses touched only by
      unassigned (free) variables count as optimistically satisfied, and a
      SAT verdict with no v-line literals fails ("no-model").
    * Hash verification streams the .xz once through lzma, hashing the
      decompressed chunks (1 MiB) while writing the temp .cnf -- the same
      pattern as fetch_corpus.decompressed_sha256 / satcomp_bench.decompress,
      inlined so this script is self-contained. The temp file is deleted
      after each instance.

Requires only the Python standard library. No network access.
"""

import argparse
import hashlib
import json
import lzma
import os
import re
import subprocess
import sys
import tempfile
import time
from datetime import datetime, timezone
from pathlib import Path

CONFIGS = ("competitive", "default")

# Per-config manifest field names.
FIELDS = {
    "competitive": {
        "baseline_s": "synsat_competitive_baseline_s",
        "baseline_verdict": "synsat_competitive_verdict",
        "baseline_cap_s": "baseline_cap_competitive_s",
        "timeout_cap_s": "synsat_competitive_timeout_cap_s",
    },
    "default": {
        "baseline_s": "synsat_default_baseline_s",
        "baseline_verdict": "synsat_default_verdict",
        "baseline_cap_s": "baseline_cap_default_s",
        "timeout_cap_s": "synsat_default_timeout_cap_s",
    },
}

S_LINE_RE = re.compile(r"^s\s+(SATISFIABLE|UNSATISFIABLE|UNKNOWN)\b", re.M)


def repo_root() -> Path:
    return Path(__file__).resolve().parent.parent


def default_synsat_path(root: Path) -> Path:
    # Root builds place the solver under build/cfull/; build/synsat.*
    # is kept as a fallback for other layouts (Phase 13D).
    candidates = [
        root / "build" / "cfull" / "synsat.exe",
        root / "build" / "cfull" / "synsat",
        root / "build" / "synsat.exe",
        root / "build" / "synsat",
    ]
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    return candidates[0]


def is_number(value) -> bool:
    return isinstance(value, (int, float)) and not isinstance(value, bool)


def norm_verdict(value):
    """Normalize a verdict string to SAT / UNSAT / UNKNOWN, else None."""
    if not isinstance(value, str):
        return None
    v = value.strip().upper()
    if v in ("SAT", "SATISFIABLE"):
        return "SAT"
    if v in ("UNSAT", "UNSATISFIABLE"):
        return "UNSAT"
    if v == "UNKNOWN":
        return "UNKNOWN"
    return None


def fmt_num(value, digits=3):
    if value is None:
        return "null"
    return f"{value:.{digits}f}"


def fmt_cap_arg(cap: float) -> str:
    """Format a (possibly scaled) cap for synsat --time-limit."""
    if float(cap).is_integer():
        return str(int(cap))
    return ("%f" % cap).rstrip("0").rstrip(".")


def applied_cap(inst, cfg, manifest_cap, cap_scale):
    """Return (raw_manifest_cap_s, scaled_cap_s) for one instance/config.

    Precedence: baseline_cap_{cfg}_s; then {cfg}_timeout_cap_s when the
    baseline is a timeout (null); then instance cap_s; then the manifest
    top-level cap_s; then 60.
    """
    f = FIELDS[cfg]
    raw = None
    if is_number(inst.get(f["baseline_cap_s"])):
        raw = float(inst[f["baseline_cap_s"]])
    elif inst.get(f["baseline_s"]) is None and is_number(inst.get(f["timeout_cap_s"])):
        raw = float(inst[f["timeout_cap_s"]])
    elif is_number(inst.get("cap_s")):
        raw = float(inst["cap_s"])
    elif is_number(manifest_cap):
        raw = float(manifest_cap)
    else:
        raw = 60.0
    return raw, raw * cap_scale


def decompress_and_hash(xz_path: Path, out_path: Path):
    """Stream-decompress xz_path to out_path; return (sha256_hex, nbytes)."""
    h = hashlib.sha256()
    total = 0
    with lzma.open(xz_path, "rb") as fin, open(out_path, "wb") as fout:
        while True:
            chunk = fin.read(1 << 20)
            if not chunk:
                break
            h.update(chunk)
            fout.write(chunk)
            total += len(chunk)
    return h.hexdigest(), total


# ---------------------------------------------------------------- model check
# Same semantics as satcomp_bench.parse_model_lits / verify_model (see module
# docstring): free variables satisfy a clause optimistically; both-signs
# assignment or an all-false clause fails; no v-literals is "no-model".

def parse_model_lits(model_text: str):
    lits = []
    for raw in (model_text or "").splitlines():
        line = raw.strip()
        if not line.startswith("v"):
            continue
        rest = line[1:].strip()
        if not rest:
            continue
        for tok in rest.split():
            try:
                lit = int(tok)
            except ValueError:
                continue
            if lit == 0:
                break
            lits.append(lit)
    return lits


def verify_model(cnf_path: Path, model_text: str, nvars_hint=None):
    """Return (result, detail, clauses_checked); result in ok|FAIL|no-model."""
    lits = parse_model_lits(model_text)
    if not lits:
        return "no-model", "no v-lines/literals in solver stdout", 0
    size = 0
    if nvars_hint:
        try:
            size = int(nvars_hint)
        except (TypeError, ValueError):
            size = 0
    size = max(size, max(abs(x) for x in lits))
    assign = bytearray(size + 1)  # 0=free, 1=true, 2=false
    for lit in lits:
        v = abs(lit)
        val = 1 if lit > 0 else 2
        if assign[v] not in (0, val):
            return ("FAIL",
                    f"model assigns variable {v} both signs; model_lits={len(lits)}", 0)
        assign[v] = val
    state = {"checked": 0, "free_ok": 0, "first_bad": None}

    def evaluate(clause):
        state["checked"] += 1
        has_free = False
        for lit in clause:
            v = abs(lit)
            a = assign[v] if v < len(assign) else 0
            if a == 0:
                has_free = True
            elif (a == 1) == (lit > 0):
                return  # satisfied
        if has_free:
            state["free_ok"] += 1
        elif state["first_bad"] is None:
            state["first_bad"] = (state["checked"], list(clause[:24]))

    clause = []
    stopped = False
    with open(cnf_path, "r", errors="replace") as fh:
        for line in fh:
            if stopped:
                break
            s = line.strip()
            if not s or s.startswith("c") or s.startswith("p "):
                continue
            if s.startswith("%"):
                stopped = True
                break
            for tok in s.split():
                if tok == "%":
                    stopped = True
                    break
                try:
                    lit = int(tok)
                except ValueError:
                    continue
                if lit == 0:
                    evaluate(clause)
                    clause = []
                else:
                    clause.append(lit)
    if clause and not stopped:
        evaluate(clause)  # tolerate unterminated final clause
    n_checked = state["checked"]
    if state["first_bad"] is not None:
        idx, bad = state["first_bad"]
        return ("FAIL",
                f"clause #{idx} falsified: {bad}; clauses_checked={n_checked} "
                f"model_lits={len(lits)} free_only_satisfied={state['free_ok']}",
                n_checked)
    return ("ok",
            f"clauses_checked={n_checked} model_lits={len(lits)} "
            f"free_only_satisfied={state['free_ok']}", n_checked)


# ------------------------------------------------------------------- verdicts

def parse_verdict(stdout: str, stderr: str, rc, timed_out: bool):
    """Classify one solver run. Returns dict(verdict, crash, timed_out).

    Mirrors satcomp_bench.run_synsat/status_of: s-line authoritative, rc
    10/20/0 mapped when no s-line, rc 0 + s SAT/UNSAT normalised to the
    s-line verdict. An s-line contradicting a 10/20 rc, or any other rc,
    is a crash. A subprocess timeout kill is UNKNOWN (timed_out=True).
    """
    if timed_out:
        return {"verdict": "UNKNOWN", "crash": False, "timed_out": True}
    m = S_LINE_RE.search(stdout or "")
    if not m:
        m = S_LINE_RE.search((stdout or "") + (stderr or ""))
    s_verdict = norm_verdict(m.group(1)) if m else None
    if s_verdict is not None:
        if rc == 0:
            return {"verdict": s_verdict, "crash": False, "timed_out": False}
        if (rc == 10 and s_verdict == "SAT") or (rc == 20 and s_verdict == "UNSAT"):
            return {"verdict": s_verdict, "crash": False, "timed_out": False}
        if s_verdict == "UNKNOWN" and rc == 0:
            return {"verdict": s_verdict, "crash": False, "timed_out": False}
        # s-line contradicts the exit code, or rc is unexpected altogether.
        return {"verdict": s_verdict, "crash": True, "timed_out": False}
    by_rc = {10: "SAT", 20: "UNSAT", 0: "UNKNOWN"}.get(rc)
    if by_rc is not None:
        return {"verdict": by_rc, "crash": False, "timed_out": False}
    return {"verdict": "ERROR", "crash": True, "timed_out": False}


def classify(expected, baseline_s, baseline_verdict, actual, crash, timed_out,
             model_status, wall_s, cap_s, ratio):
    """Return (status, reason) for one instance/config. See module docstring."""
    solved_at_baseline = is_number(baseline_s) or baseline_verdict in ("SAT", "UNSAT")
    if crash:
        return "FAIL", "crash/inconsistent exit (see rc/detail)"
    if expected in ("SAT", "UNSAT") and actual in ("SAT", "UNSAT") and actual != expected:
        return "FAIL", f"verdict opposite to expected (got {actual}, expected {expected})"
    if actual == "SAT" and model_status != "ok":
        return "FAIL", f"SAT with invalid model ({model_status})"
    if actual == "UNKNOWN":
        if solved_at_baseline:
            how = "subprocess timeout kill at cap+10s" if timed_out else "UNKNOWN at cap"
            base_txt = fmt_num(baseline_s) if is_number(baseline_s) else "solved"
            return ("WARN",
                    f"expected solved at baseline ({base_txt}s) but now {how} "
                    f"(cap {fmt_cap_arg(cap_s)}s applied)")
        return ("PASS",
                f"pass-by-timeout: baseline null (UNKNOWN at cap), still UNKNOWN "
                f"at applied cap {fmt_cap_arg(cap_s)}s")
    if actual in ("SAT", "UNSAT"):
        if is_number(baseline_s) and baseline_s > 0 and wall_s is not None \
                and wall_s > ratio * baseline_s:
            return ("WARN",
                    f"time {wall_s:.3f}s > {ratio:g}x baseline {baseline_s:.3f}s "
                    f"({wall_s / baseline_s:.2f}x)")
        if not solved_at_baseline:
            return ("PASS",
                    f"solved within applied cap {fmt_cap_arg(cap_s)}s where baseline "
                    f"was null (improvement)")
        return "PASS", "solved, verdict agrees, within time ratio"
    return "FAIL", f"unclassified actual verdict {actual!r}"


# ---------------------------------------------------------------------- runner

def run_one(synsat: Path, cfg: str, cnf_path: Path, cap_s: float):
    """Run synsat once. Returns dict(rc, wall_s, verdict, crash, timed_out, stdout)."""
    cmd = [str(synsat)]
    if cfg == "competitive":
        cmd.append("--competitive")
    cmd += ["--time-limit", fmt_cap_arg(cap_s), str(cnf_path)]
    t0 = time.perf_counter()
    try:
        p = subprocess.run(cmd, capture_output=True, text=True,
                           errors="replace", timeout=cap_s + 10)
        rc, out, err = p.returncode, p.stdout or "", p.stderr or ""
        timed_out = False
    except subprocess.TimeoutExpired as e:
        out = e.stdout if isinstance(e.stdout, str) else \
            (e.stdout.decode(errors="replace") if isinstance(e.stdout, bytes) else "")
        err = e.stderr if isinstance(e.stderr, str) else \
            (e.stderr.decode(errors="replace") if isinstance(e.stderr, bytes) else "")
        rc = 124
        timed_out = True
    wall = time.perf_counter() - t0
    parsed = parse_verdict(out, err, rc, timed_out)
    return {"rc": rc, "wall_s": wall, "stdout": out, "stderr_tail": (err or "")[-500:],
            **parsed}


def process_instance(inst, idx, total, cfg_list, manifest_dir, manifest_cap,
                     synsat, ratio, cap_scale):
    """Process one manifest instance; returns one result row per config."""
    fname = inst.get("file") if isinstance(inst, dict) else None
    label = f"[{idx}/{total}] {fname if fname else '<instance without file>'}"
    rows = []

    def fail_rows(reason, verdict="NOT_RUN", wall_s=None, extra=None):
        for cfg in cfg_list:
            f = FIELDS[cfg]
            raw_cap, scaled_cap = applied_cap(inst, cfg, manifest_cap, cap_scale) \
                if isinstance(inst, dict) else (None, None)
            row = {
                "instance": fname, "config": cfg,
                "expected_verdict": norm_verdict(inst.get("expected_verdict"))
                if isinstance(inst, dict) else None,
                "baseline_s": inst.get(f["baseline_s"]) if isinstance(inst, dict) else None,
                "baseline_verdict": norm_verdict(inst.get(f["baseline_verdict"]))
                if isinstance(inst, dict) else None,
                "manifest_cap_s": raw_cap, "cap_s_applied": scaled_cap,
                "time_s": wall_s, "verdict": verdict, "status": "FAIL",
                "reason": reason, "rc": None, "timed_out": False,
                "model_check": None, "model_detail": None, "sha256_ok": False,
            }
            if extra:
                row.update(extra)
            rows.append(row)
        return rows

    if not isinstance(inst, dict) or not fname:
        print(f"{label}: FAIL (manifest entry without a file field)", flush=True)
        return fail_rows("manifest entry without a file field")

    xz_path = manifest_dir / os.path.basename(str(fname))
    expected_hash = inst.get("sha256_decompressed")
    tmp_path = None
    try:
        print(f"{label}: decompressing ...", flush=True)
        if not xz_path.is_file():
            print(f"{label}: FAIL (missing .cnf.xz: {xz_path})", flush=True)
            return fail_rows(f"missing .xz file: {xz_path}")
        fd, tmp_name = tempfile.mkstemp(prefix="regression_check_", suffix=".cnf")
        os.close(fd)
        tmp_path = Path(tmp_name)
        actual_hash, nbytes = decompress_and_hash(xz_path, tmp_path)
        if isinstance(expected_hash, str) and expected_hash:
            sha_ok = actual_hash.lower() == expected_hash.lower()
        else:
            sha_ok = None  # no expected hash recorded: check skipped
        if sha_ok is False:
            reason = (f"sha256_decompressed mismatch: expected "
                      f"{str(expected_hash).lower()} got {actual_hash.lower()}")
            print(f"{label}: FAIL ({reason}); solver not run", flush=True)
            return fail_rows(reason, extra={"sha256_ok": False})
        hash_note = "hash ok" if sha_ok else "no expected hash in manifest (skipped)"
        print(f"{label}: decompressed {nbytes} bytes, {hash_note}", flush=True)

        expected = norm_verdict(inst.get("expected_verdict"))
        for cfg in cfg_list:
            f = FIELDS[cfg]
            baseline_s = inst.get(f["baseline_s"])
            baseline_verdict = norm_verdict(inst.get(f["baseline_verdict"]))
            raw_cap, scaled_cap = applied_cap(inst, cfg, manifest_cap, cap_scale)
            run = run_one(synsat, cfg, tmp_path, scaled_cap)
            model_status, model_detail, clauses_checked = None, None, None
            if run["verdict"] == "SAT" and not run["timed_out"]:
                model_status, model_detail, clauses_checked = verify_model(
                    tmp_path, run["stdout"], inst.get("nvars"))
            status, reason = classify(
                expected, baseline_s, baseline_verdict, run["verdict"],
                run["crash"], run["timed_out"], model_status,
                run["wall_s"], scaled_cap, ratio)
            if run["crash"]:
                reason = (f"crash/inconsistent exit rc={run['rc']} "
                          f"verdict={run['verdict']}: {reason}")
            elif model_status not in (None, "ok"):
                reason = f"{reason}; model {model_status}: {model_detail}"
            row = {
                "instance": fname, "config": cfg,
                "expected_verdict": expected,
                "baseline_s": baseline_s if is_number(baseline_s) else None,
                "baseline_verdict": baseline_verdict,
                "manifest_cap_s": raw_cap, "cap_s_applied": round(scaled_cap, 6),
                "time_s": round(run["wall_s"], 6), "verdict": run["verdict"],
                "status": status, "reason": reason, "rc": run["rc"],
                "timed_out": run["timed_out"],
                "model_check": model_status, "model_detail": model_detail,
                "clauses_checked": clauses_checked,
                "sha256_ok": sha_ok, "decompressed_bytes": nbytes,
            }
            rows.append(row)
            print(f"{label} {cfg}: {run['verdict']} in {run['wall_s']:.3f}s "
                  f"(cap {fmt_cap_arg(scaled_cap)}s, rc={run['rc']}) -> {status}: {reason}",
                  flush=True)
        return rows
    except (OSError, lzma.LZMAError) as e:
        print(f"{label}: FAIL (decompress/hash error: {e})", flush=True)
        return fail_rows(f"cannot decompress/verify .xz: {e}")
    except Exception as e:  # per-instance isolation: report FAIL, keep going
        print(f"{label}: FAIL (error handling instance: {type(e).__name__}: {e})",
              flush=True)
        return fail_rows(f"error handling instance: {type(e).__name__}: {e}")
    finally:
        if tmp_path is not None:
            try:
                tmp_path.unlink(missing_ok=True)
            except OSError:
                pass


# --------------------------------------------------------------------- outputs

def md_table(rows):
    def cell(v):
        return str(v).replace("|", "/").replace("\n", " ")
    lines = [
        "| instance | config | expected | baseline_s | time_s | verdict | status | detail |",
        "|---|---|---|---|---|---|---|---|",
    ]
    for r in rows:
        lines.append(
            f"| {cell(r['instance'])} | {r['config']} | {cell(r['expected_verdict'])} "
            f"| {fmt_num(r['baseline_s'])} | {fmt_num(r['time_s'])} "
            f"| {cell(r['verdict'])} | {r['status']} | {cell(r['reason'])} |")
    return "\n".join(lines)


def write_md(path: Path, meta, rows, summary):
    path.parent.mkdir(parents=True, exist_ok=True)
    lines = [
        "# frozen30 regression check",
        "",
        f"- manifest: `{meta['manifest']}`",
        f"- synsat: `{meta['synsat']}`",
        f"- config: {meta['config']}; cap_scale: {meta['cap_scale']:g}; "
        f"ratio: {meta['ratio']:g}; strict: {meta['strict']}",
        f"- generated: {meta['generated_at']}",
        f"- summary: PASS={summary['PASS']} WARN={summary['WARN']} "
        f"FAIL={summary['FAIL']} total={summary['total']}",
        "",
        md_table(rows),
        "",
        "Baseline `null` = timeout at the manifest cap (see manifest "
        "`baseline_cap_*_s`). PASS-by-timeout means not solved within the "
        "applied (possibly trimmed/scaled) cap. Times are machine-class "
        "dependent; >ratio x baseline is an alarm, not proof of regression.",
        "",
    ]
    path.write_text("\n".join(lines), encoding="utf-8")


def write_json(path: Path, meta, rows, summary):
    path.parent.mkdir(parents=True, exist_ok=True)
    payload = {"meta": meta, "summary": summary, "results": rows}
    path.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")


# ------------------------------------------------------------------------ main

def build_parser():
    root = repo_root()
    ap = argparse.ArgumentParser(
        description="Rerun synsat over the frozen30 corpus and classify "
                    "PASS/WARN/FAIL against manifest baselines.")
    ap.add_argument("--manifest", default=None,
                    help="manifest.json path (default: %(default)s)",
                    )
    ap.add_argument("--synsat", default=None,
                    help="synsat binary path (default: %(default)s)")
    ap.add_argument("--config", choices=("competitive", "default", "both"),
                    default="both", help="solver config to run (default: both)")
    ap.add_argument("--only", default=None,
                    help="comma-separated substrings matched (case-insensitively) "
                         "against instance file names; default: all instances")
    ap.add_argument("--cap-scale", type=float, default=1.0,
                    help="multiply manifest caps (default: 1.0)")
    ap.add_argument("--ratio", type=float, default=2.0,
                    help="time-regression alarm multiplier (default: 2.0)")
    ap.add_argument("--strict", action="store_true",
                    help="treat WARN as failure for the exit code")
    ap.add_argument("--json-out", default=None, help="write structured results JSON")
    ap.add_argument("--md-out", default=None, help="write a Markdown results table")
    # Fill repo-anchored defaults into help text after construction.
    ap.set_defaults(_manifest_default=str(root / "tools" / "frozen30" / "manifest.json"),
                    _synsat_default=str(default_synsat_path(root)))
    for a in ap._actions:
        if a.dest == "manifest":
            a.help = a.help % {"default": ap.get_default("_manifest_default")}
        elif a.dest == "synsat":
            a.help = a.help % {"default": ap.get_default("_synsat_default")}
    return ap


def main(argv=None):
    ap = build_parser()
    args = ap.parse_args(argv)
    if args.cap_scale <= 0:
        ap.error("--cap-scale must be > 0")
    if args.ratio <= 0:
        ap.error("--ratio must be > 0")

    root = repo_root()
    manifest_path = Path(args.manifest).resolve() if args.manifest else \
        Path(ap.get_default("_manifest_default"))
    synsat_path = Path(args.synsat).resolve() if args.synsat else \
        Path(ap.get_default("_synsat_default"))

    try:
        with open(manifest_path, encoding="utf-8") as fh:
            manifest = json.load(fh)
    except (OSError, ValueError) as e:
        print(f"error: cannot read manifest {manifest_path}: {e}", file=sys.stderr)
        return 2
    instances = manifest.get("instances") if isinstance(manifest, dict) else manifest
    if not isinstance(instances, list) or not instances:
        print(f"error: manifest {manifest_path} has no instances list", file=sys.stderr)
        return 2
    manifest_cap = manifest.get("cap_s") if isinstance(manifest, dict) else None
    manifest_dir = manifest_path.parent

    substrings = None
    selected = instances
    if args.only is not None:
        substrings = [s.strip().lower() for s in args.only.split(",") if s.strip()]
        selected = [inst for inst in instances
                    if isinstance(inst, dict) and isinstance(inst.get("file"), str)
                    and any(s in inst["file"].lower() for s in substrings)]
        if not selected:
            print(f"error: --only {args.only!r} matched no instances in "
                  f"{manifest_path}", file=sys.stderr)
            return 2

    if not synsat_path.is_file():
        print(f"error: synsat binary not found: {synsat_path} "
              f"(pass --synsat PATH or build it there)", file=sys.stderr)
        return 2

    cfg_list = list(CONFIGS) if args.config == "both" else [args.config]
    meta = {
        "manifest": str(manifest_path), "synsat": str(synsat_path),
        "config": args.config, "cap_scale": args.cap_scale,
        "ratio": args.ratio, "strict": bool(args.strict),
        "generated_at": datetime.now(timezone.utc).isoformat(),
        "manifest_cap_s": manifest_cap,
    }
    print(f"regression_check: manifest={manifest_path} synsat={synsat_path} "
          f"config={args.config} cap_scale={args.cap_scale:g} "
          f"ratio={args.ratio:g} strict={args.strict} "
          f"instances={len(selected)}/{len(instances)}", flush=True)

    rows = []
    for idx, inst in enumerate(selected, 1):
        rows.extend(process_instance(
            inst, idx, len(selected), cfg_list, manifest_dir, manifest_cap,
            synsat_path, args.ratio, args.cap_scale))

    summary = {"PASS": 0, "WARN": 0, "FAIL": 0, "total": len(rows)}
    for r in rows:
        summary[r["status"]] += 1

    print("")
    print(md_table(rows))
    print("")
    print(f"summary: PASS={summary['PASS']} WARN={summary['WARN']} "
          f"FAIL={summary['FAIL']} total={summary['total']}")

    try:
        if args.json_out:
            write_json(Path(args.json_out), meta, rows, summary)
            print(f"wrote {args.json_out}")
        if args.md_out:
            write_md(Path(args.md_out), meta, rows, summary)
            print(f"wrote {args.md_out}")
    except OSError as e:
        print(f"error: cannot write output: {e}", file=sys.stderr)
        return 2

    if summary["FAIL"] or (args.strict and summary["WARN"]):
        why = "FAIL" if summary["FAIL"] else "WARN (strict)"
        print(f"result: {why} present -> exit 1")
        return 1
    print("result: no FAIL" + (" (warnings allowed)" if summary["WARN"] else "") +
          " -> exit 0")
    return 0


if __name__ == "__main__":
    sys.exit(main())
