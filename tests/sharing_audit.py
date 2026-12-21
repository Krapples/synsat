"""Cube clause-sharing audit (manual long test, not registered in CTest):
PHP(holes+1, holes) cube runs with/without --no-cube-root, verified by both
cube_certificate and (when built) lrat_isa. Promoted from the orphaned
build-audit-20261205 sharing scripts.

Usage: sharing_audit.py <build-dir> [holes] [split-seconds]
"""
import itertools
import os
import pathlib
import subprocess
import sys
import tempfile

EXE = ".exe" if os.name == "nt" else ""


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def main():
    if len(sys.argv) < 2:
        print("usage: sharing_audit.py <build-dir> [holes] [split-seconds]", file=sys.stderr)
        return 2
    root = pathlib.Path(sys.argv[1]).resolve()
    holes = int(sys.argv[2]) if len(sys.argv) > 2 else 8
    split_seconds = sys.argv[3] if len(sys.argv) > 3 else "0"
    pigeons = holes + 1
    lit = lambda p, h: 1 + p * holes + h

    def run(exe, *args, timeout=120):
        return subprocess.run([str(root / (exe + EXE)), *map(str, args)],
                              timeout=timeout, capture_output=True, text=True)

    with tempfile.TemporaryDirectory(prefix="synsat-sharing-", dir=root) as temp:
        temp = pathlib.Path(temp)
        cnf = temp / "p.cnf"
        proof = temp / "p.cube-lrupb"
        clauses = [[lit(p, h) for h in range(holes)] for p in range(pigeons)]
        clauses += [[-lit(a, h), -lit(b, h)] for h in range(holes)
                    for a, b in itertools.combinations(range(pigeons), 2)]
        cnf.write_text(f"p cnf {pigeons * holes} {len(clauses)}\n" +
                       "".join(" ".join(map(str, c)) + " 0\n" for c in clauses))
        for mode in ((), ("--no-cube-root",)):
            r = run("synsat", "--cubes", "4", "--cube-split-seconds", split_seconds,
                    "--cube-depth", "10", "--cube-lrup", proof, "--stats", *mode, cnf)
            require(r.returncode == 20, f"mode {mode}: rc={r.returncode}\n{r.stdout}\n{r.stderr}")
            lines = r.stderr.splitlines()
            print(lines[0] if lines else "(no stats line)")
            checkers = [("cube_certificate", ("--cnf", cnf, proof))]
            if (root / ("lrat_isa" + EXE)).exists():
                checkers.append(("lrat_isa", ("--cube-lrup", proof)))
            for exe, args in checkers:
                r = run(exe, *args, timeout=60)
                require(r.returncode == 0, f"mode {mode} checker {exe} rc={r.returncode}\n{r.stdout}\n{r.stderr}")
                print(r.stdout.strip())
    return 0


if __name__ == "__main__":
    sys.exit(main())
