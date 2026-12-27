"""cfull equivalence runner (plan 3.6.2): E0 verdict/rc, E1 model validity
+ stdout byte-equality, E2 101 non-timing --stats-json fields identical.

Usage:
  python cmp_runner.py --base EXE --cand EXE --cnf-dir DIR [--cap 5000]
                       [--out REPORT.json] [--timeout 300]
                       [--only NAME [NAME ...]] [--extra-flag F ...]
Edge mode: --edge-dir DIR compares rc + stdout only (no stats-json expected
on parse failures; if JSON appears it is also compared).
"""
import argparse, json, pathlib, subprocess, sys

def parse_cnf(path):
    clauses = []
    cur = []
    declared = 0
    text = pathlib.Path(path).read_text(errors="replace")
    for tok in text.split():
        if tok == "c":
            continue
        # crude DIMACS token walk sufficient for frozen + handmade CNFs
        clauses_tokens = None
        break
    # proper line-aware parse
    clauses = []
    cur = []
    in_header = False
    for line in text.splitlines():
        s = line.strip()
        if not s:
            continue
        if s.startswith("c"):
            continue
        if s.startswith("p "):
            parts = s.split()
            if len(parts) >= 3:
                declared = int(parts[2])
            in_header = True
            continue
        if s.startswith("%"):
            break
        for tok in s.split():
            try:
                v = int(tok)
            except ValueError:
                continue
            if v == 0:
                clauses.append(cur); cur = []
            else:
                cur.append(v)
    return declared, clauses

def validate_model(cnf_path, stdout):
    """Return (ok, detail). Model must satisfy every clause whose vars are
    all present in the emitted model; SAT frozen instances emit all
    declared vars, so this is a full check there."""
    verdict = next((l.strip() for l in stdout.splitlines() if l.startswith("s ")), None)
    if verdict != "s SATISFIABLE":
        return True, "not SAT"
    model = {}
    for line in stdout.splitlines():
        if line.startswith("v ") or line == "v":
            for tok in line[1:].split():
                try: v = int(tok)
                except ValueError: continue
                if v != 0:
                    model[abs(v)] = v > 0
    declared, clauses = parse_cnf(cnf_path)
    for i, cl in enumerate(clauses):
        if not cl:
            return False, f"empty clause {i} unsatisfied"
        sat = False
        known = True
        for lit in cl:
            var = abs(lit)
            if var not in model:
                known = False; continue
            if model[var] == (lit > 0):
                sat = True; break
        if known and not sat:
            return False, f"clause {i} unsatisfied: {cl[:8]}"
        if not known and not sat:
            # unknown var: cannot prove unsat; treat as failure only if no
            # unknown literal could satisfy (unknown -> assume ok)
            pass
    return True, "model valid"

def run(exe, cnf, cap, extra, timeout):
    argv = [str(exe)] + list(extra) + ["--phase-timing", "--stats-json", str(cnf), "--conflicts", str(cap)]
    r = subprocess.run(argv, capture_output=True, text=True, timeout=timeout)
    js = None
    for line in (r.stdout + r.stderr).splitlines():
        line = line.strip()
        if line.startswith("{"):
            try: js = json.loads(line)
            except Exception: pass
    verdict = next((l.strip() for l in r.stdout.splitlines() if l.startswith("s ")), None)
    return {"rc": r.returncode, "verdict": verdict, "stats": js,
            "stdout": r.stdout, "stderr": r.stderr}

def counters(js):
    if js is None: return None
    return {k: v for k, v in js.items() if not k.endswith("_ns") and k != "elapsed_s"}

def compare_one(name, cnf, base_exe, cand_exe, cap, extra, timeout):
    b = run(base_exe, cnf, cap, extra, timeout)
    c = run(cand_exe, cnf, cap, extra, timeout)
    e0 = (b["rc"] == c["rc"] and b["verdict"] == c["verdict"])
    stdout_eq = (b["stdout"] == c["stdout"])
    valid_b, det_b = validate_model(cnf, b["stdout"]) if b["verdict"] == "s SATISFIABLE" else (True, "base not SAT")
    valid_c, det_c = validate_model(cnf, c["stdout"]) if c["verdict"] == "s SATISFIABLE" else (True, "cand not SAT")
    e1 = stdout_eq and valid_b and valid_c
    cb, cc = counters(b["stats"]), counters(c["stats"])
    diffs = {}
    if cb is None or cc is None:
        e2 = (cb is cc)
        if not e2: diffs = {"_json_present": (cb is not None, cc is not None)}
        nfields = 0
    else:
        diffs = {k: (cb.get(k), cc.get(k)) for k in set(cb) | set(cc) if cb.get(k) != cc.get(k)}
        e2 = not diffs
        nfields = len(cb)
    ok = e0 and e1 and e2
    rec = {"name": name, "cnf": str(cnf), "ok": ok, "E0": e0, "E1": e1, "E2": e2,
           "nfields": nfields, "diffs": diffs,
           "base_rc": b["rc"], "cand_rc": c["rc"],
           "base_verdict": b["verdict"], "cand_verdict": c["verdict"],
           "stdout_equal": stdout_eq, "model_valid_base": valid_b,
           "model_valid_cand": valid_c, "model_detail_base": det_b,
           "model_detail_cand": det_c,
           "base_stats": b["stats"], "cand_stats": c["stats"]}
    return rec

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--base", required=True)
    ap.add_argument("--cand", required=True)
    ap.add_argument("--cnf-dir", required=True)
    ap.add_argument("--cap", type=int, default=5000)
    ap.add_argument("--out", default=None)
    ap.add_argument("--timeout", type=int, default=300)
    ap.add_argument("--only", nargs="*", default=None)
    ap.add_argument("--extra-flag", action="append", default=[])
    ap.add_argument("--edge-dir", default=None)
    a = ap.parse_args()
    cnf_dir = pathlib.Path(a.cnf_dir)
    files = sorted(cnf_dir.glob("*.cnf"))
    if a.only:
        files = [f for f in files if f.name in a.only or f.stem in a.only or any(o in f.name for o in a.only)]
    results = []
    for f in files:
        if a.edge_dir:
            # edge mode: extra flags not forced; caller passes cnf file directly
            b = subprocess.run([a.base, str(f)], capture_output=True, text=True, timeout=a.timeout)
            c = subprocess.run([a.cand, str(f)], capture_output=True, text=True, timeout=a.timeout)
            ok = (b.returncode == c.returncode and b.stdout == c.stdout)
            rec = {"name": f.name, "ok": ok, "base_rc": b.returncode, "cand_rc": c.returncode,
                   "stdout_equal": b.stdout == c.stdout,
                   "base_stdout": b.stdout, "cand_stdout": c.stdout,
                   "base_stderr": b.stderr, "cand_stderr": c.stderr}
            print(f"{f.name} edge ok={ok} base_rc={b.returncode} cand_rc={c.returncode} stdout_eq={b.stdout==c.stdout}", flush=True)
        else:
            rec = compare_one(f.name, f, a.base, a.cand, a.cap, a.extra_flag, a.timeout)
            print(f"{f.name} ok={rec['ok']} E0={rec['E0']} E1={rec['E1']} E2={rec['E2']} nfields={rec['nfields']} diffs={len(rec['diffs'])} base={rec['base_verdict']} cand={rec['cand_verdict']}", flush=True)
            if rec["diffs"]:
                print("  diffs:", {k: rec["diffs"][k] for k in list(rec["diffs"])[:10]}, flush=True)
        results.append(rec)
    summary = {"total": len(results), "passed": sum(1 for r in results if r["ok"]),
               "all_ok": all(r["ok"] for r in results), "cap": a.cap,
               "base": a.base, "cand": a.cand, "results": results}
    if a.out:
        pathlib.Path(a.out).write_text(json.dumps(summary, indent=1))
        print(f"WROTE {a.out} passed={summary['passed']}/{summary['total']}")
    else:
        print(f"SUMMARY passed={summary['passed']}/{summary['total']} all_ok={summary['all_ok']}")
    return 0 if summary["all_ok"] else 1

if __name__ == "__main__":
    sys.exit(main())
