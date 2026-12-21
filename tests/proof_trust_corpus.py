"""Proof-trust corpus (Astra rec4, first half): every proof format the
solver emits gets one valid artifact that its checker must accept and a
set of mutants its checker must reject, plus solver trust-tier
consistency where the tier is observable from the CLI.

Formats / checkers exercised (all artifacts generated fresh in a temp
dir inside the build tree, tiny instances only):
  DRUP text      synsat --proof        -> drup_check
  LRUP text      synsat --lrup         -> lrup_check
  LRUP binary    synsat --lrup-binary  -> lrup_check --binary
  Farkas v1      --specialists retain  -> farkas_check --verify
  Farkas staged  --specialists retain  -> farkas_check --staged --verify
  GF2 prim/super checked-in fixtures  -> gf2_dep_check (test_gf2_dep_check
                                         shapes; no CLI emits GF2DEP files)
  LRUP gauss     DEFINE+GAUSS text     -> lrup_check (R11 scaled-super
                                         shape from test_xor_gauss_proof)

Mutants per format: truncated, flipped row/literal/byte, wrong-CNF,
empty file, and an oversized-cap case where the format has a cheap
deterministic cap (Farkas multiplier bits = kMaxFarkasMultiplierBits,
GF2 prims/cites caps, and the R11 gauss aggregate scanned-clauses cap
kMaxGaussAggregateScannedClauses for LRUP text). Every mutant must be
rejected (checker exit 1, never a crash).

Tier consistency: a run with no accepted proof artifact must NOT be
reported proof-backed. Observable forms asserted here: plain UNSAT
without proof recording is unverified with the c UNVERIFIED stdout
line; a --xor-gauss run whose Tier-C GF2 certificate abstains is
unverified; valid DRUP/LRUP/Farkas generations are proof-backed with
their documented proof_recorded/proof_emitted flags; and rejected
artifacts fed to synsat --check-proof report verified:false. (The
GF2DEP tier predicate itself is unit-tested in test_gf2_dep_check.cpp;
there is no --check-proof format for GF2DEP files.)

Checker wall time is measured per case and peak RSS sampled best-effort
(Windows: psapi polling of PeakWorkingSetSize; POSIX: RUSAGE_CHILDREN).
Both are printed per case for the record only -- no timing or memory
asserts (observational, like the checkers' own counters).

Usage: proof_trust_corpus.py <build-dir>   (dir containing synsat,
drup_check, lrup_check, farkas_check, gf2_dep_check executables).
Registered as CTest test_proof_trust_corpus.
"""
import os
import pathlib
import subprocess
import sys
import tempfile
import threading
import time

EXE = ".exe" if os.name == "nt" else ""
TIMEOUT = 60

# --- best-effort peak-RSS sampling (observational only, never asserted) ---
_peak_sampler = None
if os.name == "nt":
    import ctypes

    _kernel32 = ctypes.windll.kernel32  # type: ignore[attr-defined]
    _psapi = ctypes.windll.psapi  # type: ignore[attr-defined]

    class _PMC(ctypes.Structure):
        _fields_ = [
            ("cb", ctypes.c_ulong),
            ("PageFaultCount", ctypes.c_ulong),
            ("PeakWorkingSetSize", ctypes.c_size_t),
            ("WorkingSetSize", ctypes.c_size_t),
            ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
            ("QuotaPagedPoolUsage", ctypes.c_size_t),
            ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
            ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
            ("PagefileUsage", ctypes.c_size_t),
            ("PeakPagefileUsage", ctypes.c_size_t),
        ]

    class _WinPeak:
        """Polls PeakWorkingSetSize while the child runs. The counter is
        the process-lifetime peak, so any sample taken after the child's
        peak allocation captures it even if later samples miss."""

        def __init__(self, pid):
            self.pid = pid
            self.peak = 0
            self._stop = threading.Event()
            self._thread = threading.Thread(target=self._poll, daemon=True)

        def start(self):
            self._thread.start()
            return self

        def _poll(self):
            handle = _kernel32.OpenProcess(0x0400 | 0x0010, False, self.pid)
            if not handle:
                return
            try:
                while not self._stop.is_set():
                    pmc = _PMC()
                    pmc.cb = ctypes.sizeof(_PMC)
                    if _psapi.GetProcessMemoryInfo(handle, ctypes.byref(pmc), pmc.cb):
                        self.peak = max(self.peak, pmc.PeakWorkingSetSize)
                    time.sleep(0.0005)
            finally:
                _kernel32.CloseHandle(handle)

        def finish(self):
            self._stop.set()
            self._thread.join(timeout=2)
            return self.peak // 1024 if self.peak else None

    _peak_sampler = _WinPeak
else:
    try:
        import resource
    except ImportError:  # pragma: no cover
        resource = None


def posix_child_peak_kb():
    if resource is None:
        return None
    rss = resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss
    # Linux reports KiB, macOS bytes.
    return rss if sys.platform.startswith("linux") else rss // 1024


FAILURES = []
CASES = 0


def run_timed(label, root, argv, env=None):
    """Run one command; print its wall/peak line; return CompletedProcess."""
    start = time.perf_counter()
    proc = subprocess.Popen(
        [str(a) for a in argv], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        text=True, env=env)
    sampler = _peak_sampler(proc.pid).start() if _peak_sampler else None
    out, err = proc.communicate(timeout=TIMEOUT)
    wall_ms = (time.perf_counter() - start) * 1000.0
    peak_kb = sampler.finish() if sampler else posix_child_peak_kb()
    peak_text = f"{peak_kb}" if peak_kb is not None else "n/a"
    print(f"CASE {label} rc={proc.returncode} wall_ms={wall_ms:.3f} peak_kb={peak_text}")
    proc.stdout_text, proc.stderr_text = out, err  # convenience attrs
    return proc


def expect(label, condition, detail):
    global CASES
    CASES += 1
    status = "ok" if condition else "FAIL"
    print(f"  -> {status} {label}: {detail}")
    if not condition:
        FAILURES.append(f"{label}: {detail}")


def expect_accept(label, proc, *needles):
    text = proc.stdout_text + proc.stderr_text
    ok = proc.returncode == 0 and all(n in text for n in needles)
    expect(label, ok,
           f"rc={proc.returncode} (want 0 + {needles}) out={text.strip()[:200]}")


def expect_reject(label, proc, *needles):
    text = proc.stdout_text + proc.stderr_text
    ok = proc.returncode == 1 and all(n in text for n in needles)
    expect(label, ok,
           f"rc={proc.returncode} (want 1 + {needles}) out={text.strip()[:200]}")


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def write_cnf(path, nvars, clauses):
    path.write_text(f"p cnf {nvars} {len(clauses)}\n" +
                    "".join(" ".join(map(str, c)) + " 0\n" for c in clauses))


def php(pigeons, holes):
    clauses = []
    for p in range(pigeons):
        clauses.append([p * holes + h + 1 for h in range(holes)])
    for h in range(1, holes + 1):
        for a in range(pigeons):
            for b in range(a + 1, pigeons):
                clauses.append([-(a * holes + h), -(b * holes + h)])
    return pigeons * holes, clauses


def truncated(data):
    return data[: len(data) // 2]


def flip_first_token_sign(text, token_index):
    lines = text.splitlines()
    toks = lines[0].split()
    toks[token_index] = str(-int(toks[token_index]))
    lines[0] = " ".join(toks)
    return ("\n".join(lines) + "\n").encode()


def flip_byte(data, offset):
    mutated = bytearray(data)
    mutated[offset] ^= 0xFF
    return bytes(mutated)


def mutate(path, name, data):
    target = path.with_name(name)
    target.write_bytes(data)
    return target


# R11 scaled-super shape (mirrors make_scaled_super_proof in
# tests/test_xor_gauss_proof.cpp): `copies` disjoint window-block systems
# over six OR supers each; equations cancel per copy, so the combined
# DEFINE+GAUSS proof refutes iff copies is odd. At 271 copies the gauss
# step's relevant-clause scans pass kMaxGaussAggregateScannedClauses.
def window_block(clauses, s1, s2, s3, rhs):
    sup = [s1, s2, s3]
    if rhs == 1:
        clauses.append([sup[0][0], sup[0][1], sup[1][0], sup[1][1],
                        sup[2][0], sup[2][1]])
        for j in range(2):
            for k in range(2):
                clauses.append([sup[0][0], sup[0][1], -sup[1][j], -sup[2][k]])
        for i in range(2):
            for k in range(2):
                clauses.append([-sup[0][i], sup[1][0], sup[1][1], -sup[2][k]])
        for i in range(2):
            for j in range(2):
                clauses.append([-sup[0][i], -sup[1][j], sup[2][0], sup[2][1]])
    else:
        for i in range(2):
            clauses.append([-sup[0][i], sup[1][0], sup[1][1], sup[2][0], sup[2][1]])
        for j in range(2):
            clauses.append([sup[0][0], sup[0][1], -sup[1][j], sup[2][0], sup[2][1]])
        for k in range(2):
            clauses.append([sup[0][0], sup[0][1], sup[1][0], sup[1][1], -sup[2][k]])
        for i in range(2):
            for j in range(2):
                for k in range(2):
                    clauses.append([-sup[0][i], -sup[1][j], -sup[2][k]])


def make_scaled_super(copies):
    clauses = []
    lines = []
    aux_base = 1000000
    for copy in range(copies):
        base = copy * 12
        pairs = [(base + 1, base + 2), (base + 3, base + 4), (base + 5, base + 6),
                 (base + 7, base + 8), (base + 9, base + 10), (base + 11, base + 12)]
        window_block(clauses, pairs[0], pairs[1], pairs[2], 0)
        window_block(clauses, pairs[0], pairs[3], pairs[4], 0)
        window_block(clauses, pairs[1], pairs[3], pairs[5], 0)
        window_block(clauses, pairs[2], pairs[4], pairs[5], 1)
        for s in range(6):
            lines.append(f"define {aux_base + copy * 6 + s + 1} or "
                         f"{pairs[s][0]} {pairs[s][1]}")
    gauss = f"gauss {copies * 4}"
    for copy in range(copies):
        aux = aux_base + copy * 6
        for rhs, eq in ((0, (1, 2, 3)), (0, (1, 4, 5)), (0, (2, 4, 6)), (1, (3, 5, 6))):
            gauss += f" {rhs} 3 " + " ".join(str(aux + e) for e in eq)
    lines.append(gauss + " 0")
    return clauses, ("\n".join(lines) + "\n").encode()


def main():
    if len(sys.argv) != 2:
        print("usage: proof_trust_corpus.py <build-dir>", file=sys.stderr)
        return 2
    root = pathlib.Path(sys.argv[1]).resolve()
    for exe in ("synsat", "drup_check", "lrup_check", "farkas_check", "gf2_dep_check"):
        require((root / (exe + EXE)).exists(), f"missing executable {exe}{EXE} in {root}")
    solver = root / ("synsat" + EXE)
    env = dict(os.environ)
    for key in ("SYNSAT_NO_FARKAS_CERT_RETAIN", "SYNSAT_NO_GF2_PROOF_RETAIN"):
        env[key] = ""  # retain paths on, as in tests/solver_cli.cmake

    def gen(label, *args):
        proc = run_timed(label, root, [solver, *args], env=env)
        require(proc.returncode == 20,
                f"generation {label} rc={proc.returncode}\n"
                f"{proc.stdout_text}\n{proc.stderr_text}")
        return proc

    def check(label, exe, *args):
        return run_timed(label, root, [root / (exe + EXE), *args])

    with tempfile.TemporaryDirectory(prefix="proof-corpus-", dir=root) as tmp:
        tmp = pathlib.Path(tmp)
        # --- instances (tiny/small only) ---
        tiny = tmp / "tiny.cnf"
        tiny.write_text("p cnf 1 2\n1 0\n-1 0\n")
        sat_tiny = tmp / "sat_tiny.cnf"  # wrong-CNF control (SAT)
        sat_tiny.write_text("p cnf 2 2\n1 2 0\n-1 0\n")
        php65 = tmp / "php65.cnf"
        n, cls = php(6, 5)
        write_cnf(php65, n, cls)
        php32 = tmp / "php32.cnf"
        n, cls = php(3, 2)
        write_cnf(php32, n, cls)
        rphp32 = tmp / "rphp32.cnf"  # staged mini (test_farkas shape)
        rphp32.write_text(
            "p cnf 18 30\n"
            "1 2 3 0\n4 5 6 0\n7 8 9 0\n"
            "-1 -4 0\n-1 -7 0\n-4 -7 0\n-2 -5 0\n-2 -8 0\n-5 -8 0\n"
            "-3 -6 0\n-3 -9 0\n-6 -9 0\n"
            "-1 16 0\n-4 16 0\n-7 16 0\n-2 17 0\n-5 17 0\n-8 17 0\n"
            "-3 18 0\n-6 18 0\n-9 18 0\n"
            "-16 10 11 0\n-17 12 13 0\n-18 14 15 0\n"
            "-16 -17 -10 -12 0\n-16 -17 -11 -13 0\n-16 -18 -10 -14 0\n"
            "-16 -18 -11 -15 0\n-17 -18 -12 -14 0\n-17 -18 -13 -15 0\n")
        # GF2 fixtures (test_gf2_dep_check.cpp shapes).
        gf2_prim_cnf = tmp / "gf2prim.cnf"
        gf2_prim_cnf.write_text("p cnf 2 4\n1 2 0\n-1 -2 0\n-1 2 0\n1 -2 0\n")
        gf2_prim = ("GF2DEP1\nsystem prim\n"
                    "eq 0 prim 1 2 1 2 cite 0 1\n"
                    "eq 1 prim 0 2 1 2 cite 2 3\ndep 0 1\nend\n").encode()
        gf2_super_cnf = tmp / "gf2super.cnf"
        gf2_super_cnf.write_text("p cnf 6 7\n1 0\n3 0\n5 0\n1 0\n3 0\n-5 0\n-6 0\n")
        gf2_super = ("GF2DEP1\nsystem super\n"
                     "eq 0 super 1 1 2 3 4 5 6 cite 0 1 2\n"
                     "eq 1 super 0 1 2 3 4 5 6 cite 3 4 5 6\n"
                     "dep 0 1\nend\n").encode()

        # --- generate valid artifacts ---
        drup_path = tmp / "php65.drup"
        gen("gen-span-drup", "--proof", drup_path, "--stats-json", php65)
        lrup_path = tmp / "php65.lrup"
        gen("gen-span-lrup", "--lrup", lrup_path, php65)
        lbin_path = tmp / "php65.lbin"
        gen("gen-span-lbin", "--lrup-binary", lbin_path, php65)
        farkas1_path = tmp / "php32.farkas"
        proc = gen("gen-span-farkas-v1-tier", "--specialists", "--lrup",
                   farkas1_path, "--stats-json", php32)
        farkas1_stats = proc.stderr_text
        staged_path = tmp / "rphp32.staged"
        proc = gen("gen-span-farkas-staged-tier", "--specialists", "--lrup",
                   staged_path, "--stats-json", rphp32)
        staged_stats = proc.stderr_text
        for label, path in (("drup", drup_path), ("lrup", lrup_path),
                            ("lbin", lbin_path), ("farkas-v1", farkas1_path),
                            ("farkas-staged", staged_path)):
            require(path.exists() and path.stat().st_size > 0,
                    f"generation {label} produced no artifact at {path}")

        drup = drup_path.read_bytes()
        lrup = lrup_path.read_bytes()
        lbin = lbin_path.read_bytes()
        farkas1 = farkas1_path.read_bytes()
        staged = staged_path.read_bytes()
        require(b"mult 0 1" in farkas1, "Farkas v1 cert shape changed (no 'mult 0 1')")
        require(b"row 0 T1 ge 1 1 2 3" in staged, "staged cert shape changed (row 0)")
        require(b"term 0 1" in staged, "staged cert shape changed (term 0 1)")

        # --- valid artifacts accepted ---
        expect_accept("drup-valid", check("chk-drup-valid", "drup_check", php65, drup_path),
                      '"ok":true', '"refuted":true')
        expect_accept("lrup-valid", check("chk-lrup-valid", "lrup_check", php65, lrup_path),
                      '"ok":true', '"refuted":true')
        expect_accept("lbin-valid",
                      check("chk-lbin-valid", "lrup_check", "--binary", php65, lbin_path),
                      '"ok":true', '"refuted":true')
        expect_accept("farkas-v1-valid",
                      check("chk-farkas-v1-valid", "farkas_check", "--verify", php32, farkas1_path),
                      '"ok":true', '"refuted":true')
        expect_accept("farkas-staged-valid",
                      check("chk-farkas-staged-valid", "farkas_check", "--staged",
                            "--verify", rphp32, staged_path),
                      '"staged":true', '"ok":true', '"refuted":true')
        # Solver --check-proof dispatch agrees on the generated artifacts.
        expect_accept("checkproof-drup-valid",
                      check("chk-cp-drup", "synsat", "--check-proof", php65, drup_path),
                      '"format":"drup"', '"verified":true')
        expect_accept("checkproof-lbin-valid",
                      check("chk-cp-lbin", "synsat", "--check-proof", php65, lbin_path),
                      '"format":"lrup-binary"', '"verified":true')
        expect_accept("checkproof-farkas-valid",
                      check("chk-cp-farkas", "synsat", "--check-proof", php32, farkas1_path),
                      '"format":"farkas"', '"verified":true')
        expect_accept("checkproof-staged-valid",
                      check("chk-cp-staged", "synsat", "--check-proof", rphp32, staged_path),
                      '"format":"farkas-staged"', '"verified":true')
        # GF2 fixtures accepted.
        gf2_prim_path = mutate(tmp, "gf2prim.cert", gf2_prim)
        gf2_super_path = mutate(tmp, "gf2super.cert", gf2_super)
        expect_accept("gf2-prim-valid",
                      check("chk-gf2-prim-valid", "gf2_dep_check", gf2_prim_cnf, gf2_prim_path),
                      '"ok":true', '"refuted":true', '"system":"prim"')
        expect_accept("gf2-super-valid",
                      check("chk-gf2-super-valid", "gf2_dep_check", gf2_super_cnf, gf2_super_path),
                      '"ok":true', '"refuted":true', '"system":"super"')
        # LRUP gauss control (odd copies refute, under the R11 cap).
        ctrl_clauses, ctrl_proof = make_scaled_super(3)
        ctrl_cnf, ctrl_path = tmp / "r11_ctrl.cnf", tmp / "r11_ctrl.lrup"
        write_cnf(ctrl_cnf, 36, ctrl_clauses)
        ctrl_path.write_bytes(ctrl_proof)
        expect_accept("lrup-gauss-valid",
                      check("chk-lrup-gauss-valid", "lrup_check", ctrl_cnf, ctrl_path),
                      '"ok":true', '"refuted":true', '"cap_exceeded":false')

        # --- mutants rejected: DRUP (php65) ---
        m = mutate(tmp, "m.drup", truncated(drup))
        expect_reject("drup-truncated", check("chk-drup-trunc", "drup_check", php65, m),
                      '"refuted":false')
        m = mutate(tmp, "m.drup", flip_first_token_sign(drup.decode(), 0))
        expect_reject("drup-flipped-literal", check("chk-drup-flip", "drup_check", php65, m),
                      '"refuted":false')
        # Wrong-CNF must be a SAT formula: against php32 (a subset UNSAT)
        # this very proof re-derives via RAT, so php32 is not a valid
        # wrong-CNF control for DRUP (probed; see corpus notes).
        expect_reject("drup-wrong-cnf", check("chk-drup-wrongcnf", "drup_check", sat_tiny, drup_path),
                      '"refuted":false')
        m = mutate(tmp, "m.drup", b"")
        expect_reject("drup-empty", check("chk-drup-empty", "drup_check", php65, m),
                      '"refuted":false')
        m = mutate(tmp, "m.drup", flip_first_token_sign(drup.decode(), 0))
        expect_reject("checkproof-drup-flipped",
                      check("chk-cp-drup-flip", "synsat", "--check-proof", php65, m),
                      '"verified":false')

        # --- mutants rejected: LRUP text (php65) ---
        m = mutate(tmp, "m.lrup", truncated(lrup))
        expect_reject("lrup-truncated", check("chk-lrup-trunc", "lrup_check", php65, m),
                      '"refuted":false')
        m = mutate(tmp, "m.lrup", flip_first_token_sign(lrup.decode(), 1))
        expect_reject("lrup-flipped-literal", check("chk-lrup-flip", "lrup_check", php65, m),
                      '"refuted":false')
        expect_reject("lrup-wrong-cnf", check("chk-lrup-wrongcnf", "lrup_check", sat_tiny, lrup_path),
                      '"refuted":false')
        m = mutate(tmp, "m.lrup", b"")
        expect_reject("lrup-empty", check("chk-lrup-empty", "lrup_check", php65, m),
                      '"refuted":false')

        # --- mutants rejected: LRUP binary (php65) ---
        m = mutate(tmp, "m.lbin", truncated(lbin))
        expect_reject("lbin-truncated",
                      check("chk-lbin-trunc", "lrup_check", "--binary", php65, m),
                      '"refuted":false')
        m = mutate(tmp, "m.lbin", flip_byte(lbin, len(lbin) // 2))
        expect_reject("lbin-flipped-byte",
                      check("chk-lbin-flip", "lrup_check", "--binary", php65, m),
                      '"refuted":false')
        expect_reject("lbin-wrong-cnf",
                      check("chk-lbin-wrongcnf", "lrup_check", "--binary", sat_tiny, lbin_path),
                      '"refuted":false')
        m = mutate(tmp, "m.lbin", b"")
        expect_reject("lbin-empty", check("chk-lbin-empty", "lrup_check", "--binary", php65, m),
                      '"refuted":false')
        m = mutate(tmp, "m.lbin", truncated(lbin))
        expect_reject("checkproof-lbin-truncated",
                      check("chk-cp-lbin-trunc", "synsat", "--check-proof", php65, m),
                      '"verified":false')

        # --- mutants rejected: Farkas v1 (php32) ---
        m = mutate(tmp, "m.farkas", truncated(farkas1))
        expect_reject("farkas-v1-truncated",
                      check("chk-fv1-trunc", "farkas_check", "--verify", php32, m),
                      '"refuted":false')
        m = mutate(tmp, "m.farkas", farkas1.replace(b"mult 0 1", b"mult 0 -1", 1))
        expect_reject("farkas-v1-flipped-mult",
                      check("chk-fv1-flip", "farkas_check", "--verify", php32, m),
                      '"refuted":false')
        expect_reject("farkas-v1-wrong-cnf",
                      check("chk-fv1-wrongcnf", "farkas_check", "--verify", rphp32, farkas1_path),
                      '"refuted":false')
        m = mutate(tmp, "m.farkas", b"")
        expect_reject("farkas-v1-empty",
                      check("chk-fv1-empty", "farkas_check", "--verify", php32, m),
                      '"refuted":false')
        # Oversized cap: multiplier of 2^129 exceeds kMaxFarkasMultiplierBits (128).
        m = mutate(tmp, "m.farkas",
                   farkas1.replace(b"mult 0 1", f"mult 0 {1 << 129}".encode(), 1))
        expect_reject("farkas-v1-oversized-mult",
                      check("chk-fv1-cap", "farkas_check", "--verify", php32, m),
                      '"refuted":false')

        # --- mutants rejected: Farkas staged (rphp32) ---
        m = mutate(tmp, "m.staged", truncated(staged))
        expect_reject("farkas-staged-truncated",
                      check("chk-fst-trunc", "farkas_check", "--staged", "--verify", rphp32, m),
                      '"refuted":false')
        m = mutate(tmp, "m.staged",
                   staged.replace(b"row 0 T1 ge 1 1 2 3", b"row 0 T1 ge 1 9 2 3", 1))
        expect_reject("farkas-staged-flipped-row",
                      check("chk-fst-rowflip", "farkas_check", "--staged", "--verify", rphp32, m),
                      '"refuted":false')
        expect_reject("checkproof-staged-flipped-row",
                      check("chk-cp-fst-rowflip", "synsat", "--check-proof", rphp32, m),
                      '"verified":false')
        m = mutate(tmp, "m.staged", staged.replace(b"term 0 1", b"term 0 -1", 1))
        expect_reject("farkas-staged-flipped-term",
                      check("chk-fst-termflip", "farkas_check", "--staged", "--verify", rphp32, m),
                      '"refuted":false')
        expect_reject("farkas-staged-wrong-cnf",
                      check("chk-fst-wrongcnf", "farkas_check", "--staged", "--verify",
                            php32, staged_path),
                      '"refuted":false')
        m = mutate(tmp, "m.staged", b"")
        expect_reject("farkas-staged-empty",
                      check("chk-fst-empty", "farkas_check", "--staged", "--verify", rphp32, m),
                      '"refuted":false')
        m = mutate(tmp, "m.staged",
                   staged.replace(b"term 0 1", f"term 0 {1 << 129}".encode(), 1))
        expect_reject("farkas-staged-oversized-term",
                      check("chk-fst-cap", "farkas_check", "--staged", "--verify", rphp32, m),
                      '"refuted":false')

        # --- mutants rejected: GF2 fixtures ---
        m = mutate(tmp, "m.gf2", truncated(gf2_prim))
        expect_reject("gf2-prim-truncated", check("chk-gf2p-trunc", "gf2_dep_check", gf2_prim_cnf, m),
                      '"refuted":false')
        m = mutate(tmp, "m.gf2", gf2_prim.replace(b"eq 0 prim 1", b"eq 0 prim 0"))
        expect_reject("gf2-prim-flipped-rhs", check("chk-gf2p-flip", "gf2_dep_check", gf2_prim_cnf, m),
                      '"refuted":false')
        expect_reject("gf2-prim-wrong-cnf",
                      check("chk-gf2p-wrongcnf", "gf2_dep_check", gf2_super_cnf, gf2_prim_path),
                      '"refuted":false')
        m = mutate(tmp, "m.gf2", b"")
        expect_reject("gf2-prim-empty", check("chk-gf2p-empty", "gf2_dep_check", gf2_prim_cnf, m),
                      '"refuted":false')
        # Oversized cap: 13 prims > kMaxGf2DepPrimsPerEq (12).
        prims13 = b" ".join(str(i % 6 + 1).encode() for i in range(13))
        m = mutate(tmp, "m.gf2", gf2_prim.replace(b"eq 0 prim 1 2 1 2", b"eq 0 prim 1 13 " + prims13))
        expect_reject("gf2-prim-oversized-prims", check("chk-gf2p-cap", "gf2_dep_check", gf2_prim_cnf, m),
                      "over prim cap")
        m = mutate(tmp, "m.gf2", gf2_super.replace(b"eq 0 super 1", b"eq 0 super 0"))
        expect_reject("gf2-super-flipped-rhs", check("chk-gf2s-flip", "gf2_dep_check", gf2_super_cnf, m),
                      '"refuted":false')
        expect_reject("gf2-super-wrong-cnf",
                      check("chk-gf2s-wrongcnf", "gf2_dep_check", gf2_prim_cnf, gf2_super_path),
                      '"refuted":false')
        m = mutate(tmp, "m.gf2", truncated(gf2_super))
        expect_reject("gf2-super-truncated", check("chk-gf2s-trunc", "gf2_dep_check", gf2_super_cnf, m),
                      '"refuted":false')
        # Oversized cap: 4097 cites > kMaxGf2DepCitedPerEq (4096).
        m = mutate(tmp, "m.gf2",
                   gf2_super.replace(b"cite 0 1 2", b"cite " + b" ".join(b"0" for _ in range(4097))))
        expect_reject("gf2-super-oversized-cites", check("chk-gf2s-cap", "gf2_dep_check", gf2_super_cnf, m),
                      "cited clause cap exceeded")

        # --- oversized cap: R11 gauss aggregate (LRUP text) ---
        over_clauses, over_proof = make_scaled_super(271)
        over_cnf, over_path = tmp / "r11_over.cnf", tmp / "r11_over.lrup"
        write_cnf(over_cnf, 271 * 12, over_clauses)
        over_path.write_bytes(over_proof)
        expect_reject("lrup-gauss-oversized-cap",
                      check("chk-lrup-gauss-cap", "lrup_check", over_cnf, over_path),
                      '"cap_exceeded":true', '"cap_name":"gauss aggregate scanned clauses"')

        # --- tier consistency (rejected/no proof => NOT proof-backed) ---
        proc = run_timed("tier-plain-noproof", root,
                         [solver, "--stats-json", tiny], env=env)
        expect("tier-plain-unverified",
               proc.returncode == 20
               and '"trust_tier":"unverified"' in proc.stderr_text
               and '"proof_recorded":false' in proc.stderr_text
               and "c UNVERIFIED:" in proc.stdout_text,
               f"rc={proc.returncode} err={proc.stderr_text.strip()[-160:]}")
        proc = run_timed("tier-drup-proof", root,
                         [solver, "--proof", tmp / "tier.drup", "--stats-json", php65], env=env)
        expect("tier-drup-proof-backed",
               proc.returncode == 20
               and '"trust_tier":"proof-backed"' in proc.stderr_text
               and '"proof_recorded":true' in proc.stderr_text
               and '"proof_emitted":true' in proc.stderr_text
               and "c UNVERIFIED:" not in proc.stdout_text,
               f"rc={proc.returncode} err={proc.stderr_text.strip()[-160:]}")
        expect("tier-farkas-v1-proof-backed",
               '"trust_tier":"proof-backed"' in farkas1_stats
               and '"proof_recorded":false' in farkas1_stats
               and "format=farkas-v1" in farkas1_stats,
               f"err={farkas1_stats.strip()[-160:]}")
        expect("tier-farkas-staged-proof-backed",
               '"trust_tier":"proof-backed"' in staged_stats
               and '"proof_recorded":false' in staged_stats
               and "format=farkas-staged" in staged_stats,
               f"err={staged_stats.strip()[-160:]}")
        # GF2/XOR: Tier-C abstains on the 0=1 prim cluster (unsupported
        # shape) -> unverified without a proof file; with --lrup the
        # LRUP builder proves and the tier is proof-backed.
        xor_cnf = tmp / "xor.cnf"
        xor_cnf.write_text("p cnf 2 4\n1 -2 0\n-1 2 0\n1 2 0\n-1 -2 0\n")
        proc = run_timed("tier-xor-gauss-abstain", root,
                         [solver, "--xor-gauss", "--stats-json", xor_cnf], env=env)
        expect("tier-xor-gauss-abstain-unverified",
               proc.returncode == 20
               and '"trust_tier":"unverified"' in proc.stderr_text
               and "c UNVERIFIED:" in proc.stdout_text,
               f"rc={proc.returncode} err={proc.stderr_text.strip()[-160:]}")
        xor_proof = tmp / "xor.lrup"
        proc = run_timed("tier-xor-gauss-lrup", root,
                         [solver, "--xor-gauss", "--lrup", xor_proof,
                          "--stats-json", xor_cnf], env=env)
        expect("tier-xor-gauss-lrup-proof-backed",
               proc.returncode == 20
               and '"trust_tier":"proof-backed"' in proc.stderr_text
               and xor_proof.exists(),
               f"rc={proc.returncode} err={proc.stderr_text.strip()[-160:]}")
        if xor_proof.exists():
            expect_accept("xor-gauss-lrup-valid",
                          check("chk-xor-lrup-valid", "lrup_check", xor_cnf, xor_proof),
                          '"ok":true', '"refuted":true')
            m = mutate(tmp, "m.xor.lrup", flip_first_token_sign(xor_proof.read_text(), 1))
            expect_reject("xor-gauss-lrup-flipped",
                          check("chk-xor-lrup-flip", "lrup_check", xor_cnf, m),
                          '"refuted":false')

    if FAILURES:
        print(f"proof_trust_corpus: {len(FAILURES)} FAILURES out of {CASES} expectations")
        for failure in FAILURES:
            print(f"  FAIL {failure}")
        return 1
    print(f"proof_trust_corpus: all {CASES} expectations passed "
          f"(valid artifacts accepted, mutants rejected, tiers consistent; "
          f"checker wall/peak recorded per CASE line above)")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except RuntimeError as error:
        print(f"proof_trust_corpus: FATAL {error}", file=sys.stderr)
        sys.exit(1)
