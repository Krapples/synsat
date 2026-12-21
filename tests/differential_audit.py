"""Randomized differential audit: brute-force oracle vs synsat verdicts and
proof checkers, across solver mode sets (inprocess/shrink, vmtf, competitive,
cubes). Promoted from the orphaned build-audit-20261205 script (2026-12-08
fleet wave 4); interfaces re-verified against current CLIs.

Usage: differential_audit.py <build-dir>   (dir containing synsat/lrup_check/
cube_certificate executables; lrat_isa is used for the final PHP case only
when present). Registered as CTest test_differential_audit.
"""
import itertools
import os
import pathlib
import random
import subprocess
import sys
import tempfile

EXE = ".exe" if os.name == "nt" else ""


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def main():
    if len(sys.argv) != 2:
        print("usage: differential_audit.py <build-dir>", file=sys.stderr)
        return 2
    root = pathlib.Path(sys.argv[1]).resolve()

    def run(name, *args, timeout=15):
        return subprocess.run([str(root / (name + EXE)), *map(str, args)],
                              capture_output=True, text=True, timeout=timeout)

    def write(path, n, cnf):
        path.write_text(f"p cnf {n} {len(cnf)}\n" +
                        "".join(" ".join(map(str, c)) + " 0\n" for c in cnf))

    modes = [
        ("--inprocess", "--shrink", "--reduce", "tiered-lbd", "--lrup-binary"),
        ("--inprocess", "--vmtf", "--reduce", "kissat", "--lrup-binary"),
        ("--competitive", "--lrup-binary"),
        ("--cubes", "3", "--cube-split-seconds", "0", "--cube-depth", "6", "--cube-lrup"),
    ]
    rng = random.Random(20261205)
    cases = sat_cases = unsat_cases = proofs = 0
    with tempfile.TemporaryDirectory(prefix="synsat-fuzz-", dir=root) as tmp:
        cnf_path = pathlib.Path(tmp) / "p.cnf"
        proof_path = pathlib.Path(tmp) / "proof"
        for i in range(96):
            n = rng.randrange(2, 10)
            flavor = i % 6
            cnf = []
            for _ in range(rng.randrange(n, n * 8)):
                width = rng.choice((1, 2)) if flavor == 0 else (
                    rng.choice((2, 3, 4)) if flavor <= 2 else rng.choice((2, 3, 3, 4, 5)))
                clause = [rng.choice((-1, 1)) * rng.randrange(1, n + 1) for _ in range(width)]
                if flavor == 2:
                    clause = [-abs(lit) for lit in clause]
                    if rng.getrandbits(1):
                        clause[-1] = -clause[-1]
                if flavor == 5:
                    clause = list(dict.fromkeys(clause))
                cnf.append(clause)
            if i % 17 == 0:
                cnf.append([])
            expected = any(all(any(bool(mask & (1 << (abs(lit) - 1))) == (lit > 0)
                                   for lit in c) for c in cnf)
                           for mask in range(1 << n))
            sat_cases += expected
            unsat_cases += not expected
            write(cnf_path, n, cnf)
            for mode in modes:
                r = run("synsat", *mode, proof_path, cnf_path)
                require(r.returncode == (10 if expected else 20),
                        f"case {i} mode {mode}: rc={r.returncode}\n{r.stdout}\n{r.stderr}\n{cnf}")
                if expected:
                    model = [int(field) for line in r.stdout.splitlines()
                             if line.startswith("v")
                             for field in line.split()[1:] if field != "0"]
                    require(list(map(abs, model)) == list(range(1, n + 1)),
                            f"case {i} mode {mode}: incomplete model {model}")
                    values = set(model)
                    require(all(any(lit in values for lit in c) for c in cnf),
                            f"case {i} mode {mode}: model does not satisfy {cnf}")
                else:
                    if mode[-1] == "--cube-lrup":
                        check = run("cube_certificate", "--cnf", cnf_path, proof_path)
                    else:
                        check = run("lrup_check", "--binary", cnf_path, proof_path)
                    require(check.returncode == 0,
                            f"case {i} mode {mode}: proof rejected\n{check.stdout}\n{check.stderr}")
                    proofs += 1
                cases += 1
        print(f"{cases} solver runs across {sat_cases} SAT and {unsat_cases} UNSAT "
              f"formulas. {proofs} proofs checked.")
        holes = 7
        pigeons = holes + 1
        atom = lambda p, h: 1 + p * holes + h
        harder = [[atom(p, h) for h in range(holes)] for p in range(pigeons)]
        harder += [[-atom(a, h), -atom(b, h)] for h in range(holes)
                   for a, b in itertools.combinations(range(pigeons), 2)]
        write(cnf_path, pigeons * holes, harder)
        r = run("synsat", "--cubes", "4", "--cube-split-seconds", "0", "--cube-depth", "10",
                "--cube-lrup", proof_path, "--stats", cnf_path, timeout=30)
        require(r.returncode == 20, f"PHP cube case rc={r.returncode}\n{r.stdout}\n{r.stderr}")
        lines = r.stderr.splitlines()
        print(lines[0] if lines else "(no stats line)")
        checkers = [("cube_certificate", "--cnf", cnf_path, proof_path)]
        if (root / ("lrat_isa" + EXE)).exists():
            checkers.append(("lrat_isa", "--cube-lrup", proof_path))
        else:
            print("lrat_isa not built in this tree; skipping its cube check "
                  "(build with -DSYNSAT_BUILD_LRAT_ISA=ON to include it)")
        for checker in checkers:
            check = run(*checker, timeout=30)
            require(check.returncode == 0,
                    f"PHP cube checker {checker[0]} rc={check.returncode}\n"
                    f"{check.stdout}\n{check.stderr}")
            print(check.stdout.strip())
    return 0


if __name__ == "__main__":
    sys.exit(main())
