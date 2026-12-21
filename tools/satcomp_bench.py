#!/usr/bin/env python3
"""
satcomp_bench.py -- SAT Competition corpus benchmark harness (wave 37).

Merged/promoted from the campaign forks (hc4: synsat-competitive + --stats
winner-method + details.jsonl; hc6: exe-sha logging concept, promoted here to
full per-row identity) onto the wave-9 repo harness. The hc4 prescreen /
seed-kissat and the hc6 satsuma+kissat pipeline runner were campaign-specific
(hard-coded instance lists / machine-specific binary paths) and are
intentionally NOT promoted; see "Not promoted" below.

Races, SEQUENTIALLY (one solver at a time), on a stratified sample of
<corpus>/*.cnf.xz :

  kissat              WSL DebianSlim, /root/kissat/build/kissat via kissat_run.sh
  synsat-default      synsat.exe --stats [--stats-json] --time-limit <cap>
  synsat-competitive  synsat.exe --competitive --router-shadow --stats
                      [--stats-json] --time-limit <cap>
                      (default arm style; see --competitive-style below)
  synsat-symmetry     synsat.exe --symmetry --stats [--stats-json]
                      --time-limit <cap> (env SYNSAT_SATSUMA=<satsuma>)

Runner hardening (opt-in flags preserve the legacy invocation shape where
feasible; campaign identity records the new mode in limit_s/flags):

  * --median-under-s N [--median-reps K] [--permute-reps]: solves faster
    than N seconds get up to K reps. By default each rep runs on a PERMUTED
    copy of the instance (clause order shuffled, variables renamed by a
    recorded permutation seed -- see permute_cnf()); --no-permute-reps
    restores identical repeats. A rep stops the sequence when the verdict
    is not SAT/UNSAT or its wall >= N. Rows carry rep/perm_seed.
  * --manifest-caps PATH: per-instance/per-config caps from a frozen30-style
    manifest (baseline_cap_{config}_s precedence; see load_manifest_caps).
    --limit, when explicitly given, overrides manifest caps. Identity
    limit_s becomes manifest:<sha256[:12]>.
  * --require-head [SHA] [--require-clean-tree]: exit 2 before the sentinel
    unless git HEAD matches SHA (short SHA ok; omitted = any known HEAD),
    HEAD is not "unknown", and the tree is clean. Legacy runs without the
    flag keep stamping "unknown" when git is unavailable.
  * --competitive-style {competitive-shadow,competitive,auto} (D1 default:
    competitive-shadow = --competitive --router-shadow).
  * Solver harvest (Wave 57): `c trust_tier`, `c conflicts`,
    `c detector_seconds`, `c router_strategy rule=/tier=`, search_method
    and the `--stats-json` line (trust_tier/search_method/router_*/
    conflicts keys win over the text lines) are parsed before tail
    truncation and recorded per rep.
  * SYNSAT_SATSUMA is ASSERTED, not assumed: the solver resolves satsuma
    as explicit --satsuma, then beside-exe, then $SYNSAT_SATSUMA, then
    PATH (cdcl/main.cpp resolve_satsuma). For the symmetry arm (whose
    intended --satsuma path the runner advertises via the env var), a
    beside-exe satsuma that would SHADOW that path fails the campaign
    exit 2 before any results (--no-assert-satsuma opts out of even
    that). --assert-satsuma additionally asserts a parent-env
    SYNSAT_SATSUMA against beside-exe shadowing; without it a leaked
    parent SYNSAT_SATSUMA is scrubbed (env scrub below). The
    resolved path/hash predicted for the child env is recorded per
    row/details (prediction is not admission: the parsed
    `c satsuma-lane` line, when the solver emits it, is the actual).
  * Child env scrub: every SYNSAT_* variable is stripped from solver (and
    sentinel) subprocesses except names listed in --env-allow (plus
    SYNSAT_SATSUMA on symmetry runs). Scrubbed keys are recorded.
  * Fast SAT model checker: verify_model() is the numpy-vectorized port
    of the rebase30 checker adapted to the EXISTING semantics (free
    variables optimistic, both-signs FAIL, empty clause FAIL); the pure
    Python checker remains as fallback. Verdict/checked-count equivalence
    is validated on synthetic cases (see impl-bench report).
  * --post-sentinel (opt-in): repeat the contention sentinel after the
    last instance; drift/abort still writes summary.md, then exits 3.
    The pre-run sentinel behaviour (exit 3, nothing written) is unchanged.

Never writes/decompresses in the corpus dir. Per instance: stream-decompress
the .xz with the lzma module to <work-dir>/tmp_current.cnf just before its
races, delete it afterwards. Resumable: (instance,solver) pairs already in
the output CSV are skipped -- subject to the identity check below.

Outputs (in --work-dir):
  results.csv   one row per (instance,solver) race. Columns:
      instance        full .cnf.xz filename (md5 prefix kept for traceability)
      family          classify_family() bucket
      size_bytes      compressed .xz size
      solver          kissat|synsat-default|synsat-competitive|synsat-symmetry
      status          SAT|UNSAT|TIMEOUT|UNKNOWN|ERROR(rc)|ERROR (model mismatch)
      seconds         LEGACY alias, kept for backward-readable CSVs: external
                      wall time for synsat; for kissat the in-WSL elapsed
                      (KISSAT_ELAPSED_MS/1000, wsl.exe startup excluded) when
                      available, else external wall. Prefer wall_s for
                      comparisons (symmetric across solvers).
      wall_s          external wall time measured by this harness around the
                      subprocess, for BOTH solvers (same definition).
      kissat_ms       integer ms parsed from kissat_run.sh's KISSAT_ELAPSED_MS
                      stderr tag (in-WSL elapsed, excludes wsl.exe startup);
                      empty for synsat or if the tag is missing.
      synsat_s        synsat-internal seconds parsed from --stats output IF a
                      whole-solve time field is present (see
                      parse_synsat_internal_s); empty otherwise. NOTE: as of
                      2026-12-10 synsat --stats emits only counters (plus a
                      symmetry-preprocessing seconds figure on the symmetry
                      line, which is NOT a solve time and is excluded), so
                      this column is normally empty. wall_s is the timing
                      of record for synsat.
      winner_method   `c search_method <m>` parsed from synsat --stats output
                      (or stats-json search_method; competitive portfolio
                      lane that won; empty for default/symmetry/kissat or
                      when absent).
      rep             median rep index (1-based; 1 for non-median runs)
      perm_seed       permutation seed for this rep (empty = original CNF)
      trust_tier      Wave-57 trust tier (proof-backed|unverified|unknown)
      conflicts       `c conflicts <n>` / stats-json conflicts
      detector_seconds `c detector_seconds <x>`
      router_rule     router_strategy rule= (or stats-json router_strategy)
      router_tier     router_strategy tier= (or stats-json router_tier)
      satsuma_lane    parsed `c satsuma-lane <state>` (requested|disabled)
      satsuma_path    satsuma path predicted for the child env (beside-exe
                      first; see resolve_satsuma_prediction)
      satsuma_sha256  sha256 of satsuma_path if it is an existing file
      verify          SAT model verification result (see below):
                      ok|FAIL|no-model|skipped|not-sat
      exe_sha256      FULL sha256 of the synsat exe at campaign start
                      ("missing" if the exe file does not exist)
      git_head        `git -C <repo> rev-parse HEAD` ("unknown" if unavailable)
      kissat_version  first line of WSL `kissat --version` ("unknown" if the
                      call fails)
      limit_s         actual cap for THIS row: --limit / explicit override,
                      or the per-instance manifest cap in --manifest-caps
                      mode (identity limit_s is then manifest:<sha12>)
      flags           solver/flag string for the campaign, e.g.
                      "solvers=kissat+synsat-default" plus ";skip-sentinel",
                      ";no-verify", ";kill-orphans" when those flags are set
  notes.jsonl   one line per race batch: decompressed size, p-line, flags
  details.jsonl one line per race: timings, method, verify detail, stdout/err tails
  summary.md    per-instance table, solved counts, PAR-2 (cap=limit),
                HARD TARGETS, disagreements, solver-error counts

Identity / resume safety (exit 2):
  At campaign start the harness computes exe_sha256, git_head, kissat_version,
  limit_s and flags and writes them on EVERY row. If an existing results.csv
  has rows whose exe_sha256, git_head or limit_s differ from the current
  campaign (including old-format CSVs that carry no identity columns at
  all), the harness REFUSES to resume (exit 2, nothing appended). Pass
  --force-new-run to archive the old CSV to results.<sha8>.csv (sha8 = first
  8 hex chars of the archived campaign's exe_sha256, or of the file's own
  sha256 if it has none) and start a fresh results.csv. --summarize-only
  never performs this check and can summarize old-format CSVs.

Contention sentinel (exit 3):
  Unless --skip-sentinel is given, before any results are written the harness
  generates a deterministic PHP(10,9) pigeonhole CNF (fixed seed, shuffled
  clauses/literals; 90 vars) in the work dir as sentinel_php10_9.cnf and runs
  synsat-default on it 3 times (same command shape as calibration:
  --time-limit 30 --stats). The median wall time must be within
  SENTINEL_DRIFT_TOLERANCE (30%) of SENTINEL_BASELINE_S and each run must
  return UNSAT; otherwise the campaign aborts with exit 3 and no results are
  written (a pending --force-new-run archive is NOT performed either).
  --skip-sentinel bypasses this entirely (noted in summary.md); use it only
  when you accept uncontrolled machine-load variance. The sentinel median is
  recorded in summary.md.

SAT model verification:
  For synsat SAT results the harness captures stdout, parses the `v` lines,
  reconstructs the assignment, and checks EVERY clause of the decompressed
  CNF. Variables not mentioned in the model are FREE: a clause with no true
  literal but at least one free literal is optimistic-satisfied (counted in
  the details), a clause whose literals are all assigned false is a hard
  mismatch. A mismatch (or a self-contradictory model) flips the row status
  to ERROR (verify=FAIL), counted as a solver error in summary.md; the
  campaign continues. Kissat SAT is verified the same way WHEN a v-model is
  present in its output -- empirically kissat 4.0.4 under -q still emits
  s/v lines (probed 2026-12-10), so in practice kissat is verified too; if a
  future kissat suppresses the model under -q the row stays time-only with
  verify=no-model. That residual asymmetry is noted in summary.md.
  UNSAT proof-checking is deliberately NOT done here (prohibitively
  expensive per race); ctest's test_differential_audit and the lrat checks
  cover proof correctness on small cases.
  --no-verify skips model checking (verify=skipped) for very large CNFs
  where the Python clause scan would dominate the race.

Kill safety / orphans:
  synsat runs are self-terminating via --time-limit (plus a harness timeout
  of limit+25s), kissat via `timeout -k 5` inside kissat_run.sh. After each
  WSL kissat run the harness runs `pgrep -a kissat` in the distro and prints
  a warning if a leftover kissat process exists. It does NOT kill leftovers
  by default; pass --kill-orphans to `pkill -x kissat` them (then re-list).

Exit codes: 0 ok, 2 resume-identity refusal / --require-head /
            --manifest-caps / satsuma assertion / bad CLI selection,
            3 sentinel abort (pre-run: nothing written; --post-sentinel:
            summary still written, then exit 3).

Not promoted from the forks: hc4 --prescreen/--seed-kissat-file (instance-
specific campaign hacks that conflict with a single per-campaign limit) and
hc6's satsuma+kissat pipeline solver (separate script with machine-specific
binary paths; remains in the hc6 fork).

Usage:
  python satcomp_bench.py [--corpus F:\\SATSolver] [--work-dir .]
      [--limit 30] [--instances-file sample16.txt]
      [--instances name1.cnf.xz,name2.cnf.xz] [--sample16]
      [--solvers kissat,synsat-default,synsat-competitive,synsat-symmetry]
      [--max-size-mib 60] [--synsat PATH] [--satsuma PATH]
      [--skip-sentinel] [--no-verify] [--kill-orphans]
      [--force-new-run] [--no-resume] [--no-summary] [--summarize-only]
      [--median-under-s N] [--median-reps K] [--(no-)permute-reps]
      [--permute-seed-base N] [--manifest-caps PATH]
      [--competitive-style competitive-shadow|competitive|auto]
      [--(no-)stats-json] [--env-allow SYNSAT_X,...] [--(no-)assert-satsuma]
      [--require-head [SHA]] [--require-clean-tree] [--post-sentinel]
"""
import argparse, csv, hashlib, json, lzma, os, random, re, shutil, statistics, subprocess, sys, time
from datetime import datetime, timezone
from pathlib import Path

# --------------------------------------------------------------------------
# Contention sentinel calibration (wave 37, measured 2026-12-10 on the
# campaign host: Windows, synsat.exe sha256
# 15b583cf014b406e3713edf906f8f601b1817fdac2dcb5da6dc898d0c49c423b).
# PHP(10,9) generated by generate_sentinel_cnf() below (seed 37037, shuffled
# clauses and literals), run as: synsat --time-limit 30 --stats <cnf>.
# Two independent median-of-3 calibrations: 1.642s ([1.638, 1.642, 1.673])
# and 1.687s ([1.759, 1.656, 1.687]). Baseline is set between them; the
# +-30% acceptance band (~1.16s..2.16s) is far wider than run-to-run jitter
# (~3%) yet tight enough to catch a meaningfully contended machine.
# PHP(11,10) already takes ~27s with this solver, so (10,9) is the largest
# size that lands in the target 0.5-3s window.
SENTINEL_PIGEONS = 10
SENTINEL_HOLES = 9
SENTINEL_SEED = 37037
SENTINEL_RUNS = 3
SENTINEL_TIME_LIMIT_S = 30
SENTINEL_BASELINE_S = 1.66
SENTINEL_DRIFT_TOLERANCE = 0.30
SENTINEL_FILENAME = "sentinel_php10_9.cnf"

WSL_DISTRO = "DebianSlim"
KISSAT_BINARY = "/root/kissat/build/kissat"

RESULT_COLUMNS = ["instance", "family", "size_bytes", "solver", "status",
                  "seconds", "wall_s", "kissat_ms", "synsat_s",
                  "winner_method", "verify", "exe_sha256", "git_head",
                  "kissat_version", "limit_s", "flags",
                  # hardening extensions (appended; old CSVs are migrated)
                  "rep", "perm_seed", "trust_tier", "conflicts",
                  "detector_seconds", "router_rule", "router_tier",
                  "satsuma_lane", "satsuma_path", "satsuma_sha256"]
IDENTITY_FIELDS = ("exe_sha256", "git_head", "limit_s")
KNOWN_SOLVERS = ("kissat", "synsat-default", "synsat-competitive", "synsat-symmetry")
# Legacy default satsuma path (pre-hardening --satsuma default), applied via
# SYNSAT_SATSUMA on symmetry runs when --satsuma is not given explicitly.
DEFAULT_SATSUMA_PATH = r"C:\Users\Carson\Downloads\synsat-bench\bin\satsuma.exe"
DEFAULT_GLOBAL_LIMIT_S = 30
# Sentinel for --require-head given without a SHA argument.
REQUIRE_HEAD_ANY = "__REQUIRE_HEAD_ANY__"


class SentinelAbort(Exception):
    pass


# ---------------------------------------------------------------- families
def strip_name(fname: str) -> str:
    m = re.sub(r"^[0-9a-f]{32}-", "", fname)
    for suf in (".sanitized.cnf.xz", ".cnf.xz", ".smt2.cnf.xz"):
        if m.endswith(suf):
            m = m[: -len(suf)]; break
    return m

def classify_family(fname: str) -> str:
    s = strip_name(fname).lower()
    raw = fname.lower()
    # order matters: most specific first
    if ".smt2" in raw or s.endswith(".smt2"):
        return "smt2-derived"
    if any(k in s for k in ("schooltt", "timetable", "exam_", "socialgolf", "sgp_", "openstacks")):
        return "scheduling"
    if any(k in s for k in ("rphp", "php_", "php-", "pigeon")) or s.startswith("php"):
        return "pigeonhole-like"
    if "cbmc" in s:
        return "industrial/verification"
    if any(k in s for k in ("sha1", "sha", "md5", "simon", "ascon", "grain", "hitag", "aes", "satcoin", "xorshift", "grain", "toughsat", "preimage", "sum_of_3_cubes", "factorize", "fermat")):
        return "crypto/sha"
    if any(k in s for k in ("xor_op", "randxor", "mod2", "linvr", "xu", "rand")) and "xor" in s or "randxor" in s or "mod2" in s:
        return "random/xor"
    if any(k in s for k in ("xor",)):
        return "random/xor"
    if any(k in s for k in ("adv_gc", "clique", "clqcl", "vdw", "greentao", "green_tao", "miles", "col.", "color", "stable-", "seg_%d", "latin_square", "quasigroup", "sudoku", "lightsout", "puzzle")):
        return "crafted/graph"
    if any(k in s for k in ("circuit", "multiplier", "divs_", "smulo", "booth", "carry", "snw_", "oski", "edp", "connected", "stconn")):
        return "industrial/circuit"
    if any(k in s for k in ("ntil", "j30", "aprove", "cabp", "as-p", "scc_", "crusti", "af_", "seed", "bench", "case", "constraints", "reconf", "sgb", "mulsol", "fpsol", "zeroin", "inithx", "lru", "core", "linked_list", "cbmc")):
        return "industrial/verification"
    if any(k in s for k in ("mrpp", "mexam", "count_", "chnl", "mdp-", "bdm", "bdom", "bwod", "sbdp", "two-trees", "ws_500", "scpc", "kp", "g2-", "t9")):
        return "crafted/combinatorial"
    return "other/crafted"

def bucket(size: int) -> str:
    if size < 200_000: return "<200KB"
    if size < 2_000_000: return "200KB-2MB"
    return "2-20MB"

# the wave-9 sample (see sample16.txt for the rationale); used by --sample16
PREFERRED16 = [
    "e430acf720b63044e5c825a00a76b0eb-rphp_p25_r25.cnf.xz",
    "7cbc3ce2052ba7c5b501f75af58ab3c4-simon-r22-1.sanitized.cnf.xz",
    "9fbe200523c648000d71b2c739093aa2-adv_gc_n100_k13_UNSAT_s42.sanitized.cnf.xz",
    "9aa85c5c114245c182ed6afbe3d8daed-schooltt-5-3-8-2-4-5-10-0.1-0.2-seed4.sanitized.cnf.xz",
    "a45aefde8bb26edb9634004146d0de89-Circuit_multiplier36.cnf.xz",
    "043c91001968a1fbd1ef419540fcb396-miles1500.72.sanitized.cnf.xz",
    "09e0775d2b51c49ec1ec4d214ee7c8c8-ntil-90d-37.sanitized.cnf.xz",
    "0aea4286a11d91ee8fa356d5db046373-gus-md5-08.cnf.xz",
    "6cfd9ef85d9f6e62dcbb9a4fd9334c90-GreenTao_2-4-5_4231.cnf.xz",
    "22c8d6aa86d51e15ef5ab37479eda22b-xor_op_n40_d3.cnf.xz",
    "5faba478cb08194407b5ec957ab08599-schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2.sanitized.cnf.xz",
    "276c46723eeb15ec37be224fbbd67574-sha1__zeroOut_18__freeIn_22__seed_0.cnf.xz",
    "9ba8145e0d02318dea5507fc3ba03472-latin_square_10.15.sanitized.cnf.xz",
    "5553fec254b32349e0e48c7ee1e2d6c7-post-cbmc-aes-ee-r2.cnf.xz",
    "b69132879ed9ea0c8af1bc1e478d6ec3-128.smt2.cnf.xz",
    "30e8b47741a4104c01eeea1d00bbce9e-aes_equiv_encry_3_rounds.debugged.cnf.xz",
]
KNOWN4 = ("mrpp_8x8_20_14", "clique_n5_k10", "homer20", "or_randxor")

def generic_stratified(corpus: Path, n=16, max_bytes=60*1024*1024):
    """Deterministic fallback: median-size file per (bucket,family) round-robin."""
    files = [p for p in sorted(corpus.glob("*.cnf.xz"))
             if p.stat().st_size <= max_bytes and not any(k in p.name for k in KNOWN4)]
    by = {}
    for p in files:
        by.setdefault((bucket(p.stat().st_size), classify_family(p.name)), []).append(p)
    for v in by.values(): v.sort(key=lambda p: p.stat().st_size)
    picked, used_fam = [], set()
    keys = sorted(by.keys())
    while len(picked) < n:
        progress = False
        for k in keys:
            if len(picked) >= n: break
            cand = [p for p in by[k] if p not in picked]
            if not cand: continue
            med = cand[len(cand)//2]
            if med in picked: continue
            picked.append(med); progress = True
        if not progress: break
    return picked

def win_to_mnt(p) -> str:
    s = str(p).replace("\\", "/")
    m = re.match(r"^([A-Za-z]):/(.*)$", s)
    if m: return f"/mnt/{m.group(1).lower()}/{m.group(2)}"
    return s

def status_of(rc):
    return {10: "SAT", 20: "UNSAT", 124: "TIMEOUT", 0: "UNKNOWN"}.get(rc, f"ERROR({rc})")

def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk: break
            h.update(chunk)
    return h.hexdigest()

def decompress(xz_path: Path, out_path: Path) -> int:
    total = 0
    with lzma.open(xz_path, "rb") as fin, open(out_path, "wb") as fout:
        while True:
            chunk = fin.read(1024*1024)
            if not chunk: break
            fout.write(chunk); total += len(chunk)
    return total

def header_notes(cnf_path: Path, xz_name: str, decomp_size: int) -> dict:
    note = {"instance": xz_name, "decompressed_bytes": decomp_size,
            "p_line": None, "vars": None, "clauses_hdr": None,
            "first_lines": [], "flags": []}
    try:
        with open(cnf_path, "rb") as f:
            for i in range(30):
                line = f.readline()
                if not line: break
                try: txt = line.decode("ascii", "replace").rstrip("\n\r")
                except Exception: txt = repr(line[:120])
                if i < 6: note["first_lines"].append(txt[:160])
                if txt.startswith("p "):
                    note["p_line"] = txt
                    parts = txt.split()
                    if len(parts) >= 4 and parts[1] == "cnf":
                        try:
                            note["vars"] = int(parts[2]); note["clauses_hdr"] = int(parts[3])
                        except ValueError: note["flags"].append("bad-p-line-counts")
                    break
                if txt and not txt.startswith("c"):
                    note["flags"].append(f"non-comment-before-p:line{i+1}:{txt[:60]!r}")
            if note["p_line"] is None: note["flags"].append("no-p-line-in-first-30-lines")
            # tail probe for old-DIMACS '%' terminator
            f.seek(0, os.SEEK_END); sz = f.tell()
            f.seek(max(0, sz-2048)); tail = f.read().decode("ascii", "replace")
            if "\n%" in tail or tail.lstrip().startswith("%"): note["flags"].append("percent-terminator-in-tail")
    except Exception as e:
        note["flags"].append(f"header-read-error:{e}")
    if ".smt2" in xz_name.lower(): note["flags"].append("smt2-derived-name")
    if "sanitized" in xz_name.lower(): note["flags"].append("sanitized-name")
    return note

# ---------------------------------------------------------------- identity
def git_head_of_repo() -> str:
    repo = Path(__file__).resolve().parent.parent
    git = shutil.which("git")
    if not git:
        return "unknown"
    try:
        p = subprocess.run([git, "-C", str(repo), "rev-parse", "HEAD"],
                           capture_output=True, text=True, timeout=15)
    except Exception:
        return "unknown"
    head = (p.stdout or "").strip()
    return head if p.returncode == 0 and re.fullmatch(r"[0-9a-f]{7,64}", head or "") else "unknown"

def repo_root() -> Path:
    return Path(__file__).resolve().parent.parent

def git_status_porcelain(repo=None):
    """(ok, text): ok=False when git is unavailable/fails (cannot prove clean)."""
    git = shutil.which("git")
    if not git:
        return False, ""
    try:
        p = subprocess.run([git, "-C", str(repo or repo_root()), "status", "--porcelain"],
                           capture_output=True, text=True, timeout=30)
    except Exception:
        return False, ""
    if p.returncode != 0:
        return False, (p.stderr or "").strip()
    return True, (p.stdout or "").strip("\n")

def validate_require_head(required, head, clean_required, status_ok, status_text):
    """Pure --require-head gate; returns an error string or None.

    `required` is None (no gate), REQUIRE_HEAD_ANY (any known HEAD), or a
    full/short SHA. "unknown" HEAD always fails a gate (previously accepted).
    """
    if required is None and not clean_required:
        return None
    if required is not None:
        if not head or head == "unknown":
            return "git HEAD is unknown (git unavailable or not a repository)"
        if required != REQUIRE_HEAD_ANY:
            want = str(required).strip().lower()
            if head.lower() != want and not head.lower().startswith(want):
                return f"git HEAD {head} != required {required}"
    if clean_required:
        if not status_ok:
            return f"cannot verify clean tree (git status failed: {status_text[:200]})"
        if status_text.strip():
            first = status_text.strip().splitlines()[:5]
            return "git tree is not clean: " + "; ".join(first)
    return None

def check_require_head(required, clean_required, head=None, repo=None):
    """Wrapper around validate_require_head() using the live repo git state."""
    if required is None and not clean_required:
        return None
    if head is None:
        head = git_head_of_repo()
    status_ok, status_text = (True, "")
    # --require-head implies a clean tree (stamped hash must describe the
    # exact source, not a dirty working copy).
    if clean_required or required is not None:
        status_ok, status_text = git_status_porcelain(repo)
    return validate_require_head(required, head, True, status_ok, status_text) \
        if (clean_required or required is not None) else None

def fmt_cap(cap) -> str:
    """Format a cap like the legacy int form when integral (30.0 -> '30')."""
    try:
        f = float(cap)
    except (TypeError, ValueError):
        return str(cap)
    return str(int(f)) if float(f).is_integer() else ("%f" % f).rstrip("0").rstrip(".")

def cap_value(cap):
    f = float(cap)
    return int(f) if float(f).is_integer() else f

def _wsl_bash(script: str, timeout=30):
    return subprocess.run(["wsl.exe", "-d", WSL_DISTRO, "--", "bash", "-lc", script],
                          capture_output=True, text=True, timeout=timeout)

def kissat_version_string() -> str:
    try:
        p = _wsl_bash(f"{KISSAT_BINARY} --version", timeout=30)
    except Exception:
        return "unknown"
    if p.returncode != 0:
        return "unknown"
    for line in (p.stdout or "").splitlines():
        line = line.strip()
        if line:
            return line[:120]
    return "unknown"

def build_flags_string(args, solvers) -> str:
    parts = ["solvers=" + "+".join(solvers)]
    if getattr(args, "skip_sentinel", False): parts.append("skip-sentinel")
    if getattr(args, "no_verify", False): parts.append("no-verify")
    if getattr(args, "kill_orphans", False): parts.append("kill-orphans")
    # Hardening tokens only when the corresponding mode is active/non-legacy,
    # so pre-hardening flag strings stay byte-identical in legacy mode.
    style = getattr(args, "competitive_style", None)
    if style and style != "competitive":
        parts.append(f"competitive-style={style}")
    if getattr(args, "median_under_s", 0):
        med = (f"median-under-s={fmt_cap(args.median_under_s)};"
               f"median-reps={getattr(args, 'median_reps', 3)}")
        parts.append(med)
        if getattr(args, "permute_reps", True):
            parts.append("permute-reps")
    if getattr(args, "manifest_caps", None):
        parts.append("manifest-caps")
    if getattr(args, "stats_json", False):
        parts.append("stats-json")
    if getattr(args, "env_allow", None):
        parts.append("env-allow=" + str(args.env_allow).replace(",", "+"))
    if getattr(args, "assert_satsuma", None) is True:
        parts.append("assert-satsuma")
    elif getattr(args, "assert_satsuma", None) is False:
        parts.append("no-assert-satsuma")
    if getattr(args, "require_head", None) is not None:
        parts.append("require-head")
    if getattr(args, "require_clean_tree", False):
        parts.append("require-clean-tree")
    if getattr(args, "post_sentinel", False):
        parts.append("post-sentinel")
    return ";".join(parts)

def _manifest_sha12(manifest_path, known_sha12=None) -> str:
    if known_sha12:
        return str(known_sha12)[:12]
    try:
        return sha256_file(Path(manifest_path))[:12]
    except Exception:
        return "unreadable"

def effective_global_limit(args):
    """Global cap when --limit was given, else the legacy default (30)."""
    lim = getattr(args, "limit", None)
    return cap_value(lim) if lim is not None else DEFAULT_GLOBAL_LIMIT_S

def compute_identity(args, solvers, manifest_sha12=None) -> dict:
    exe = Path(args.synsat)
    if exe.exists():
        try:
            exe_sha = sha256_file(exe)
        except Exception:
            exe_sha = "unreadable"
    else:
        exe_sha = "missing"
    if getattr(args, "manifest_caps", None):
        limit_s = "manifest:" + _manifest_sha12(args.manifest_caps, manifest_sha12)
        if getattr(args, "limit", None) is not None:
            limit_s += ";override=" + fmt_cap(args.limit)
    else:
        limit_s = fmt_cap(getattr(args, "limit", None) if getattr(args, "limit", None) is not None
                          else DEFAULT_GLOBAL_LIMIT_S)
    return {
        "exe_sha256": exe_sha,
        "git_head": git_head_of_repo(),
        "kissat_version": kissat_version_string(),
        "limit_s": limit_s,
        "flags": build_flags_string(args, solvers),
    }

# ------------------------------------------------------- env scrub / satsuma
def _env_get(env, name):
    """Case-insensitive env lookup (Windows getenv is case-insensitive)."""
    if name in env:
        return env[name]
    low = name.lower()
    for k, v in env.items():
        if k.lower() == low:
            return v
    return None

def parse_env_allow(spec) -> list:
    """'SYNSAT_A, synsat_b' -> ['SYNSAT_A', 'SYNSAT_B'] (SYNSAT_* names only)."""
    if not spec:
        return []
    if isinstance(spec, (list, tuple, set)):
        toks = []
        for item in spec:
            toks += str(item).split(",")
    else:
        toks = str(spec).split(",")
    out = []
    for tok in toks:
        name = tok.strip().upper()
        if name.startswith("SYNSAT_") and name not in out:
            out.append(name)
    return out

def build_child_env(base_env=None, allowlist=(), extra=None):
    """Copy env stripping every SYNSAT_* var except an explicit allowlist.

    Returns (env, scrubbed_keys). `extra` overrides are applied last (the
    runner uses this only for the symmetry SYNSAT_SATSUMA it sets itself).
    Non-SYNSAT variables (PATH, SystemRoot, ...) always pass through.
    """
    src = dict(os.environ if base_env is None else base_env)
    allow = {str(a).strip().upper() for a in (allowlist or ())}
    env, scrubbed = {}, []
    for k, v in src.items():
        if k.upper().startswith("SYNSAT_") and k.upper() not in allow:
            scrubbed.append(k)
        else:
            env[k] = v
    for k, v in (extra or {}).items():
        if v is not None:
            env[k] = str(v)
    return env, sorted(scrubbed)

def _sha256_cached(path, cache={}):
    try:
        st = Path(path).stat()
    except Exception:
        return ""
    key = (str(path), st.st_mtime_ns, st.st_size)
    if key not in cache:
        try:
            cache[key] = sha256_file(Path(path))
        except Exception:
            cache[key] = ""
    return cache[key]

def satsuma_name() -> str:
    return "satsuma.exe" if os.name == "nt" else "satsuma"

def _norm_path(p) -> str:
    try:
        return os.path.normcase(str(Path(p).resolve()))
    except Exception:
        return os.path.normcase(str(p))

def resolve_satsuma_prediction(exe_path, child_env, explicit=None) -> dict:
    """Mirror solver resolution (main.cpp resolve_satsuma) for a child env:
    explicit --satsuma, then beside-exe, then $SYNSAT_SATSUMA, then PATH."""
    name = satsuma_name()
    found = {"path": "", "source": "unresolved", "exists": False, "sha256": ""}
    cand = None
    if explicit:
        cand, found["source"] = str(explicit), "explicit"
    else:
        exe = Path(exe_path) if exe_path else Path("")
        parent = exe.parent
        beside = (parent / name) if str(parent) else Path(name)
        if beside.exists():
            cand, found["source"] = str(beside), "beside-exe"
        else:
            env_val = _env_get(child_env or {}, "SYNSAT_SATSUMA")
            if env_val:
                cand, found["source"] = str(env_val), "env:SYNSAT_SATSUMA"
            else:
                on_path = shutil.which(name, path=_env_get(child_env or {}, "PATH"))
                if on_path:
                    cand, found["source"] = str(on_path), "PATH"
    if cand is None:
        found["path"] = name  # solver's bare fallback name (log line only)
        return found
    found["path"] = cand
    found["exists"] = Path(cand).exists()
    if found["exists"] and Path(cand).is_file():
        found["sha256"] = _sha256_cached(cand)
    return found

def satsuma_shadow_error(exe_path, intended, child_env=None, explicit=None):
    """Error string iff a beside-exe satsuma would shadow `intended`.

    This is the ONLY asserted failure condition (per spec): other
    resolutions (env/PATH/unresolved, even a missing intended file) are
    recorded in run metadata and left to the solver run itself to surface.
    """
    if not intended:
        return None
    pred = resolve_satsuma_prediction(exe_path, child_env or {}, explicit=explicit)
    if pred["source"] == "beside-exe" and _norm_path(pred["path"]) != _norm_path(intended):
        return (f"SYNSAT_SATSUMA={intended} would be shadowed by beside-exe "
                f"satsuma {pred['path']} (solver prefers beside-exe over env)")
    return None

def intended_satsuma_path(args):
    """The satsuma path the symmetry arm will advertise via SYNSAT_SATSUMA."""
    return str(getattr(args, "satsuma", None) or DEFAULT_SATSUMA_PATH)

# ------------------------------------------------------------- manifest caps
_MANIFEST_FIELDS = {
    "competitive": ("baseline_cap_competitive_s", "synsat_competitive_timeout_cap_s",
                    "synsat_competitive_baseline_s"),
    "default": ("baseline_cap_default_s", "synsat_default_timeout_cap_s",
                "synsat_default_baseline_s"),
    "symmetry": ("baseline_cap_symmetry_s", "synsat_symmetry_timeout_cap_s",
                 "synsat_symmetry_baseline_s"),
}
_SOLVER_TO_CONFIG = {"synsat-competitive": "competitive", "synsat-default": "default",
                     "synsat-symmetry": "symmetry", "competitive": "competitive",
                     "default": "default", "symmetry": "symmetry"}

def _is_number(v):
    return isinstance(v, (int, float)) and not isinstance(v, bool)

def load_manifest_caps(path):
    """Load per-instance caps. Returns (caps, top_cap, sha12) where caps maps
    instance filename -> {config: cap}. Accepts the frozen30 schema
    ({"instances":[{file, baseline_cap_<cfg>_s, cap_s, ...}], "cap_s": N}),
    a bare instance list, or a {filename: {<cfg>_cap_s|cap_s}} mapping.
    Precedence mirrors regression_check.applied_cap (unscaled).
    Raises ValueError on a malformed/empty manifest."""
    p = Path(path)
    data = json.loads(p.read_text(encoding="utf-8"))
    sha12 = sha256_file(p)[:12]
    top_cap = data.get("cap_s") if isinstance(data, dict) else None
    if isinstance(data, dict) and isinstance(data.get("instances"), list):
        entries = data["instances"]
    elif isinstance(data, list):
        entries = data
    elif isinstance(data, dict):
        entries = []
        for fname, spec in data.items():
            if fname in ("instances", "cap_s"):
                continue
            if isinstance(spec, dict):
                e = dict(spec); e.setdefault("file", fname); entries.append(e)
    else:
        raise ValueError("manifest must be an object with 'instances' or a list")
    caps = {}
    for inst in entries:
        if not isinstance(inst, dict):
            continue
        fname = inst.get("file") or inst.get("instance") or inst.get("filename") or inst.get("name")
        if not fname:
            continue
        per = {}
        for cfg, (cap_key, timeout_key, baseline_key) in _MANIFEST_FIELDS.items():
            raw = None
            for key in (cap_key, f"{cfg}_cap_s", f"cap_{cfg}_s", f"{cfg}_limit_s"):
                if _is_number(inst.get(key)):
                    raw = float(inst[key]); break
            if raw is None and inst.get(baseline_key) is None and _is_number(inst.get(timeout_key)):
                raw = float(inst[timeout_key])
            if raw is None and _is_number(inst.get("cap_s")):
                raw = float(inst["cap_s"])
            if raw is None and _is_number(top_cap):
                raw = float(top_cap)
            if raw is not None:
                per[cfg] = raw
        caps[str(fname)] = per
    if not caps:
        raise ValueError(f"no usable instance caps found in manifest {p}")
    return caps, (float(top_cap) if _is_number(top_cap) else None), sha12

def manifest_cap_for(caps, top_cap, instance_name, solver, fallback):
    """(cap, source) for one (instance, solver); caps=None -> fallback."""
    if caps is None:
        return fallback, "global-limit"
    cfg = _SOLVER_TO_CONFIG.get(solver, solver)
    per = caps.get(instance_name)
    if per is None:  # tolerate stem-only manifest keys
        per = caps.get(strip_name(instance_name))
    if per is None:
        per = {}
        for key, val in caps.items():
            if strip_name(key) == strip_name(instance_name):
                per = val; break
    if cfg in per:
        return cap_value(per[cfg]), f"manifest:{cfg}"
    if top_cap is not None:
        return cap_value(top_cap), "manifest:top-cap_s"
    return fallback, "global-limit(no-manifest-cap)"

def read_existing_results(csv_path: Path):
    """Return (fieldnames|None, rows, done_set) for an existing results.csv."""
    if not csv_path.exists() or csv_path.stat().st_size == 0:
        return None, [], set()
    with open(csv_path, newline="") as f:
        reader = csv.DictReader(f)
        fieldnames = reader.fieldnames or []
        rows = list(reader)
    done = {(r.get("instance"), r.get("solver")) for r in rows
            if r.get("instance") and r.get("solver")}
    return fieldnames, rows, done

def _rep_of_row(r) -> int:
    try:
        return int(r.get("rep") or 1)
    except (TypeError, ValueError):
        return 1

def migrate_results_csv(csv_path: Path, rows) -> None:
    """Rewrite an old-header results.csv with RESULT_COLUMNS (missing = '')."""
    tmp = csv_path.with_suffix(csv_path.suffix + ".migrate.tmp")
    with open(tmp, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=RESULT_COLUMNS, extrasaction="ignore")
        w.writeheader()
        for r in rows:
            w.writerow({k: (r.get(k) or "") for k in RESULT_COLUMNS})
    tmp.replace(csv_path)

def identity_mismatches(existing_rows, identity: dict):
    """List of (field, sorted_existing_values, current) for differing fields."""
    if not existing_rows:
        return []
    mism = []
    for field in IDENTITY_FIELDS:
        vals = sorted({(r.get(field) or "") for r in existing_rows})
        if field == "limit_s" and str(identity[field]).startswith("manifest:"):
            # Per-row limit_s carries the ACTUAL cap in manifest mode; the
            # campaign identity is manifest:<sha12>. Accept numeric (actual
            # cap) or manifest: rows -- anything else is a real mismatch.
            def _ok(v):
                if v.startswith("manifest:"):
                    return True
                try:
                    float(v); return True
                except ValueError:
                    return False
            if vals and all(_ok(v) for v in vals):
                continue
        if vals != [identity[field]]:
            mism.append((field, vals, identity[field]))
    return mism

# ---------------------------------------------------------------- sentinel
def generate_sentinel_cnf(cnf_path: Path) -> Path:
    """Deterministic PHP(10,9): fixed seed, shuffled clauses and literals.

    This exact construction is what SENTINEL_BASELINE_S was calibrated
    against -- do not change the seed/shuffle order without recalibrating.
    """
    import random
    rnd = random.Random(SENTINEL_SEED)
    clauses = []
    def var(p, h): return p * SENTINEL_HOLES + h + 1
    for p in range(SENTINEL_PIGEONS):
        clauses.append([var(p, h) for h in range(SENTINEL_HOLES)])
    for h in range(SENTINEL_HOLES):
        for p1 in range(SENTINEL_PIGEONS):
            for p2 in range(p1 + 1, SENTINEL_PIGEONS):
                clauses.append([-var(p1, h), -var(p2, h)])
    rnd.shuffle(clauses)
    for c in clauses:
        rnd.shuffle(c)
    with open(cnf_path, "w") as f:
        f.write(f"p cnf {SENTINEL_PIGEONS * SENTINEL_HOLES} {len(clauses)}\n")
        for c in clauses:
            f.write(" ".join(map(str, c)) + " 0\n")
    return cnf_path

def run_sentinel(exe_path: Path, work: Path):
    """Run synsat-default on the sentinel CNF SENTINEL_RUNS times.

    Returns (median_s, times_list, cnf_path). Raises SentinelAbort on any
    failure (exe unrunnable, non-UNSAT verdict, timeout). Drift vs the
    baseline constant is judged by the caller.
    """
    cnf_path = generate_sentinel_cnf(work / SENTINEL_FILENAME)
    # Sentinel calibration command shape is unchanged, but its child env is
    # fully SYNSAT_*-scrubbed so an inherited experiment lane cannot shift
    # the calibration (allowlist never applies to the sentinel).
    sentinel_env, _ = build_child_env()
    times = []
    for i in range(SENTINEL_RUNS):
        cmd = [str(exe_path), "--time-limit", str(SENTINEL_TIME_LIMIT_S),
               "--stats", str(cnf_path)]
        t0 = time.perf_counter()
        try:
            p = subprocess.run(cmd, capture_output=True, text=True, env=sentinel_env,
                               timeout=SENTINEL_TIME_LIMIT_S + 25)
        except FileNotFoundError as e:
            raise SentinelAbort(f"synsat exe not runnable: {exe_path} ({e})") from e
        except subprocess.TimeoutExpired as e:
            raise SentinelAbort(f"sentinel run {i+1}/{SENTINEL_RUNS} hit harness timeout "
                                f"({SENTINEL_TIME_LIMIT_S + 25}s); treating as contention abort") from e
        secs = time.perf_counter() - t0
        out = p.stdout or ""
        if p.returncode != 20 or "s UNSATISFIABLE" not in out:
            raise SentinelAbort(
                f"sentinel run {i+1}/{SENTINEL_RUNS} did not return UNSAT "
                f"(rc={p.returncode}, {secs:.3f}s, stdout={out[:200]!r}); "
                f"possible wrong exe or gross contention")
        times.append(secs)
    return statistics.median(times), times, cnf_path

# ------------------------------------------------------- permuted instances
def permute_seed_for(instance_name: str, rep: int, seed_base: int = 0) -> int:
    """Deterministic per-(instance,rep) seed; paired across solvers."""
    if seed_base:
        base = int(seed_base)
    else:
        base = int.from_bytes(hashlib.sha256(str(instance_name).encode()).digest()[:4], "little")
    return (base + 1000003 * int(rep)) & 0x7FFFFFFF

def _parse_cnf_clauses(cnf_path: Path):
    """(nvars_hint, clauses) tolerating comments, %-terminator, split clauses."""
    nvars_hint = None
    clauses, clause = [], []
    with open(cnf_path, "r", errors="replace") as f:
        stopped = False
        for line in f:
            if stopped:
                break
            s = line.strip()
            if not s or s.startswith("c"):
                continue
            if s.startswith("p "):
                parts = s.split()
                if len(parts) >= 4 and parts[1] == "cnf":
                    try: nvars_hint = int(parts[2])
                    except ValueError: pass
                continue
            if s == "%" or s.startswith("%"):
                stopped = True; clause = []; break
            for tok in s.split():
                if tok == "%":
                    stopped = True; clause = []; break
                try:
                    lit = int(tok)
                except ValueError:
                    continue
                if lit == 0:
                    clauses.append(clause); clause = []
                else:
                    clause.append(lit)
    if clause:
        clauses.append(clause)
    return nvars_hint, clauses

def permute_cnf(in_path: Path, out_path: Path, seed: int) -> dict:
    """Write a permuted copy: clause order shuffled, literals shuffled
    within clauses, variables renamed by one seeded permutation (signs
    preserved). Satisfiability is invariant by construction; the seed and
    a hash of the variable permutation are recorded by the caller.
    Clauses are materialised in memory (median reps only; see report)."""
    rnd = random.Random(int(seed))
    nvars_hint, clauses = _parse_cnf_clauses(Path(in_path))
    maxvar = nvars_hint or 0
    for cl in clauses:
        for lit in cl:
            if abs(lit) > maxvar: maxvar = abs(lit)
    perm = list(range(1, maxvar + 1))
    rnd.shuffle(perm)  # old var v (1-based) -> perm[v-1]
    rnd.shuffle(clauses)
    out_clauses = []
    for cl in clauses:
        new_cl = [(perm[abs(l) - 1] if l > 0 else -perm[abs(l) - 1]) for l in cl]
        rnd.shuffle(new_cl)
        out_clauses.append(new_cl)
    perm_hash = hashlib.sha256(bytes(perm.__len__().to_bytes(8, "little")) +
                               b"".join(int(x).to_bytes(8, "little", signed=False) for x in perm)
                               ).hexdigest()[:16] if maxvar else ""
    with open(out_path, "w") as f:
        f.write(f"p cnf {maxvar} {len(out_clauses)}\n")
        for cl in out_clauses:
            f.write(" ".join(map(str, cl)) + (" 0\n" if cl else "0\n"))
    return {"seed": int(seed), "nvars": maxvar, "nclauses": len(out_clauses),
            "var_perm_sha256_16": perm_hash}

# ------------------------------------------------------------ model verify
def parse_model_lits(model_text: str):
    """Ints from `v` lines (each line's tokens up to the terminating 0)."""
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

def _cnf_nvars_hint(cnf_path: Path, hint):
    if hint:
        return int(hint)
    try:
        with open(cnf_path, "r", errors="replace") as f:
            for i, line in enumerate(f):
                if i > 100: break
                parts = line.split()
                if len(parts) >= 4 and parts[0] == "p" and parts[1] == "cnf":
                    try: return int(parts[2])
                    except ValueError: return None
                if parts and parts[0] not in ("c", "p"):
                    break
    except Exception:
        return None
    return None

def _verify_model_numpy(cnf_path: Path, model_text: str, nvars_hint=None):
    """Numpy-vectorized checker (rebase30 port, semantics preserved).

    Returns the same (result, detail, clauses_checked) tuple as the pure
    checker, or None to request the pure fallback (numpy unavailable,
    comments/non-integer tokens after the p-line, unparseable body).
    Semantics are the EXISTING ones -- free variables satisfy a clause
    optimistically (the rebase30 original treated absent vars as false;
    that divergence is deliberately NOT adopted) -- implemented as
    per-clause true/free counts via cumulative sums over the literal
    stream, which also handles empty clauses correctly.
    """
    try:
        import numpy as np
    except Exception:
        return None
    lits = parse_model_lits(model_text)
    if not lits:
        return "no-model", "no v-lines/literals in solver stdout", 0
    try:
        data = Path(cnf_path).read_bytes()
    except Exception:
        return None
    hp = data.find(b"\np cnf")
    start = 0
    if hp >= 0:
        start = hp + 1
    elif data.startswith(b"p cnf"):
        start = 0
    else:
        return None  # no header to anchor the fast parse; pure path is exact
    nl = data.find(b"\n", start)
    if nl < 0:
        return None
    body = data[nl + 1:]
    # Any comment / repeated header line in the body goes to the exact pure
    # path (a numeric-only comment would otherwise parse as literals here,
    # while the pure checker skips comment lines).
    if body.startswith((b"c", b"p ")) or b"\nc" in body or b"\np " in body:
        return None
    toks = body.split()
    if b"%" in toks:
        toks = toks[:toks.index(b"%")]
    if not toks:
        # Header-only CNF: zero clauses (pure path agrees) unless model is
        # self-contradictory, which is checked below via the empty path.
        arr = np.zeros(0, dtype=np.int64)
    else:
        try:
            arr = np.array(toks, dtype=np.int64)
        except Exception:
            return None  # comment words / stray tokens: exact pure path
    # --- assignment, identical both-signs rule to the pure checker
    size = _cnf_nvars_hint(Path(cnf_path), nvars_hint) or 0
    size = max(size, max(abs(x) for x in lits))
    cnf_maxvar = int(np.max(np.abs(arr))) if arr.size else 0
    full_size = max(size, cnf_maxvar)
    assign = np.zeros(full_size + 1, dtype=np.int8)  # 0 free, 1 true, 2 false
    for lit in lits:
        v = abs(lit); val = 1 if lit > 0 else 2
        if assign[v] not in (0, val):
            return ("FAIL",
                    f"model assigns variable {v} both signs; model_lits={len(lits)}", 0)
        assign[v] = val
    if arr.size == 0:
        return ("ok", f"clauses_checked=0 model_lits={len(lits)} "
                      f"free_vars={int(np.sum(assign[1:size + 1] == 0))} "
                      f"free_only_satisfied=0", 0)
    zero_idx = np.flatnonzero(arr == 0)
    if zero_idx.size:
        lens = np.diff(zero_idx, prepend=-1).astype(np.int64) - 1
        trailing = int(arr.size - (int(zero_idx[-1]) + 1))
    else:
        lens = np.array([arr.size], dtype=np.int64)  # unterminated final clause
        trailing = 0
    if trailing:
        lens = np.concatenate([lens, [trailing]])
    nz = arr[arr != 0]
    if nz.size:
        state = assign[np.abs(nz)]
        lit_true = ((state == 1) & (nz > 0)) | ((state == 2) & (nz < 0))
        lit_free = state == 0
    else:
        lit_true = np.zeros(0, dtype=bool); lit_free = np.zeros(0, dtype=bool)
    true_cum = np.concatenate([[0], np.cumsum(lit_true, dtype=np.int64)])
    free_cum = np.concatenate([[0], np.cumsum(lit_free, dtype=np.int64)])
    starts = np.zeros(len(lens), dtype=np.int64)
    if len(lens) > 1:
        starts[1:] = np.cumsum(lens)[:-1]
    ends = starts + lens
    true_per = true_cum[ends] - true_cum[starts]
    free_per = free_cum[ends] - free_cum[starts]
    n_checked = int(len(lens))
    n_free_ok = int(np.sum((true_per == 0) & (free_per > 0)))
    bad = np.flatnonzero((true_per == 0) & (free_per == 0))
    free_vars = int(np.sum(assign[1:size + 1] == 0)) if size else 0
    if bad.size:
        idx = int(bad[0]) + 1
        s0, e0 = int(starts[bad[0]]), int(ends[bad[0]])
        bad_lits = [int(x) for x in nz[s0:e0][:24]]
        return ("FAIL",
                f"clause #{idx} falsified: {bad_lits}; clauses_checked={n_checked} "
                f"model_lits={len(lits)} free_only_satisfied={n_free_ok}", n_checked)
    return ("ok",
            f"clauses_checked={n_checked} model_lits={len(lits)} "
            f"free_vars={free_vars} free_only_satisfied={n_free_ok}", n_checked)

def verify_model(cnf_path: Path, model_text: str, nvars_hint=None):
    """Verify a SAT model (numpy fast path, pure-Python fallback). See
    _verify_model_numpy/_verify_model_pure for the shared semantics."""
    fast = _verify_model_numpy(cnf_path, model_text, nvars_hint)
    if fast is not None:
        return fast
    return _verify_model_pure(cnf_path, model_text, nvars_hint)

def _verify_model_pure(cnf_path: Path, model_text: str, nvars_hint=None):
    """Verify a SAT model against every clause of a DIMACS CNF.

    Returns (result, detail, clauses_checked) where result is one of
    "ok" | "FAIL" | "no-model". Variables absent from the model are FREE:
    a clause with no true literal but >=1 free literal counts as
    optimistically satisfied (counted in detail, not a failure); only a
    clause whose literals are ALL assigned false is a hard mismatch.
    A variable assigned both signs in the model is an immediate FAIL.
    Clauses may span lines; comment (`c`) and `p cnf` lines are skipped and
    an old-DIMACS `%` terminator line stops the scan.
    """
    lits = parse_model_lits(model_text)
    if not lits:
        return "no-model", "no v-lines/literals in solver stdout", 0
    nvars = _cnf_nvars_hint(Path(cnf_path), nvars_hint) or 0
    max_model_var = max(abs(x) for x in lits)
    size = max(nvars, max_model_var)
    assign = bytearray(size + 1)  # 0=free/unassigned, 1=true, 2=false
    for lit in lits:
        v = abs(lit)
        val = 1 if lit > 0 else 2
        if assign[v] not in (0, val):
            return ("FAIL",
                    f"model assigns variable {v} both signs; model_lits={len(lits)}", 0)
        assign[v] = val
    n_checked = 0
    n_free_ok = 0
    first_violated = None
    clause = []
    stopped = False
    def evaluate(cl):
        nonlocal n_checked, n_free_ok, first_violated
        n_checked += 1
        has_free = False
        for lit in cl:
            v = abs(lit)
            a = assign[v] if v < len(assign) else 0
            if a == 0:
                has_free = True
            elif (a == 1) == (lit > 0):
                return  # satisfied
        if has_free:
            n_free_ok += 1
        elif first_violated is None:
            first_violated = (n_checked, list(cl[:24]))
    with open(cnf_path, "r", errors="replace") as f:
        for line in f:
            if stopped: break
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
    if first_violated is not None:
        idx, lits_bad = first_violated
        return ("FAIL",
                f"clause #{idx} falsified: {lits_bad}; clauses_checked={n_checked} "
                f"model_lits={len(lits)} free_only_satisfied={n_free_ok}", n_checked)
    return ("ok",
            f"clauses_checked={n_checked} model_lits={len(lits)} "
            f"free_vars={sum(1 for a in assign[1:] if a == 0)} "
            f"free_only_satisfied={n_free_ok}", n_checked)

# ---------------------------------------------------------------- runners
def parse_method(text):
    m = re.search(r"c search_method\s+(\S+)", text or "")
    return m.group(1) if m else ""

def _last_match(pattern, text):
    hits = list(re.finditer(pattern, text or "", re.M))
    return hits[-1] if hits else None

def parse_trust_tier(text):
    m = _last_match(r"^c trust_tier\s+(\S+)", text)
    return m.group(1) if m else ""

def parse_conflicts(text):
    m = _last_match(r"^c conflicts\s+(\d+)", text)
    return int(m.group(1)) if m else None

def parse_detector_seconds(text):
    m = _last_match(r"^c detector_seconds\s+([0-9.eE+-]+)", text)
    if not m:
        return None
    try:
        return float(m.group(1))
    except ValueError:
        return None

def parse_router(text):
    """{rule,tier,reason,raw} from `c router_strategy rule=.. tier=.. ..`."""
    out = {"rule": "", "tier": "", "reason": "", "raw": ""}
    m = _last_match(r"^c router_strategy\s+(.+)$", text)
    if not m:
        return out
    out["raw"] = m.group(1).strip()
    for kv in out["raw"].split():
        if kv.startswith("rule="): out["rule"] = kv[5:]
        elif kv.startswith("tier="): out["tier"] = kv[5:]
        elif kv.startswith("reason="): out["reason"] = kv[7:]
    return out

def parse_satsuma_lane(text):
    """{state,path,raw} from the resolution line `c satsuma-lane <state>
    ... satsuma <path>` (error lines are not the resolution line)."""
    out = {"state": "", "path": "", "raw": ""}
    for line in (text or "").splitlines():
        s = line.strip()
        if not s.startswith("c satsuma-lane ") or " error:" in s:
            continue
        out["raw"] = s
        rest = s[len("c satsuma-lane "):].strip()
        out["state"] = rest.split()[0] if rest.split() else ""
        m = re.search(r"\bsatsuma\s+(\S+)", rest)
        out["path"] = m.group(1) if m else ""
    return out

def parse_stats_json(text):
    """Last single-line JSON stats object (Wave 57 --stats-json) or {}.
    A dict must look like solver stats (version/trust_tier present)."""
    found = {}
    for line in (text or "").splitlines():
        s = line.strip()
        if not (s.startswith("{") and s.endswith("}")):
            continue
        try:
            obj = json.loads(s)
        except Exception:
            continue
        if isinstance(obj, dict) and ("trust_tier" in obj or obj.get("version") == 1):
            found = obj
    return found

def parse_solver_harvest(text):
    """All per-run harvest fields. Stats-json keys (Wave 57) win over the
    `c ...` text lines for trust_tier/search_method/router/conflicts;
    detector_seconds has no stats-json key (fp_seconds is different) and
    always comes from the text line. Parse FULL combined output (before
    any tail truncation) -- callers do that."""
    text = text or ""
    router = parse_router(text)
    sj = parse_stats_json(text)
    def pick(json_key, text_val):
        v = sj.get(json_key)
        return v if v not in (None, "") else text_val
    conflicts = sj.get("conflicts")
    if not isinstance(conflicts, (int, float)) or isinstance(conflicts, bool):
        conflicts = parse_conflicts(text)
    return {
        "trust_tier": str(pick("trust_tier", parse_trust_tier(text)) or ""),
        "method": str(pick("search_method", parse_method(text)) or ""),
        "conflicts": int(conflicts) if isinstance(conflicts, (int, float)) else None,
        "detector_seconds": parse_detector_seconds(text),
        "router_rule": str(pick("router_strategy", router["rule"]) or ""),
        "router_tier": str(pick("router_tier", router["tier"]) or ""),
        "router_reason": str(pick("router_reason", router["reason"]) or ""),
        "router_raw": router["raw"],
        "satsuma_lane": parse_satsuma_lane(text),
        "stats_json": sj,
    }

def parse_synsat_internal_s(text):
    """Whole-solve internal seconds from synsat --stats text, or None.

    Verified 2026-12-10 against current --stats output: it emits counters
    only (no elapsed/wall/solve-time field), plus, on the symmetry lane, a
    `c symmetry satsuma ... seconds <x> applied` preprocessing figure that
    is NOT a solve time. Lines mentioning "symmetry" or "time-limit" are
    therefore excluded; only an explicit whole-solve field
    (elapsed/wall_time/solve_time/total_time/running_time, or a bare
    `c time <seconds>` line) is recorded.
    """
    pats = [
        re.compile(r"\b(?:wall_time|wallclock(?:_time)?|elapsed(?:_time)?|solve_time|total_time|running_time)\s+([0-9]+(?:\.[0-9]*)?(?:[eE][-+]?[0-9]+)?)"),
        re.compile(r"^\s*c\s+time\s+([0-9]+(?:\.[0-9]*)?(?:[eE][-+]?[0-9]+)?)\b"),
    ]
    for line in (text or "").splitlines():
        low = line.lower()
        if "symmetry" in low or "time-limit" in low:
            continue
        for pat in pats:
            m = pat.search(line)
            if m:
                try:
                    return float(m.group(1))
                except ValueError:
                    continue
    return None

def list_kissat_processes():
    """WSL `pgrep -a kissat` lines, [] if none, None if the check failed."""
    try:
        p = _wsl_bash("pgrep -a kissat || true", timeout=20)
    except Exception:
        return None
    lines = [ln.strip() for ln in (p.stdout or "").splitlines() if ln.strip()]
    return [ln for ln in lines if "kissat" in ln and "pgrep" not in ln]

def kill_kissat_processes():
    try:
        _wsl_bash("pkill -x kissat || true", timeout=20)
    except Exception:
        pass

def check_kissat_orphans(kill=False):
    """Warn-and-optionally-kill leftover kissat processes after a kissat run.

    Returns the list of leftover `pgrep -a kissat` lines still present
    afterwards ([] = none, None = check unavailable).
    """
    procs = list_kissat_processes()
    if procs is None:
        print("  WARN orphan check unavailable (wsl pgrep failed)", flush=True)
        return None
    if procs:
        print(f"  WARN leftover kissat process(es) after run: {procs}", flush=True)
        if kill:
            kill_kissat_processes()
            procs = list_kissat_processes() or []
            print(f"  --kill-orphans: pkill sent; remaining: {procs}", flush=True)
    return procs

def run_kissat(args, cnf_win: Path, limit=None):
    """Returns (rc, wall_s, kissat_ms|None, info). Stdout is kept in
    info["stdout"] for model verification (kissat -q emits v-lines)."""
    limit = args.limit if limit is None else limit
    script_mnt = win_to_mnt(args.kissat_script)
    cnf_mnt = win_to_mnt(cnf_win)
    cmd = ["wsl.exe", "-d", WSL_DISTRO, "--", "bash", script_mnt, cnf_mnt, str(limit)]
    child_env, scrubbed = build_child_env(allowlist=parse_env_allow(getattr(args, "env_allow", "")))
    t0 = time.perf_counter()
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=limit + 60, env=child_env)
        rc, out, err = p.returncode, p.stdout or "", p.stderr or ""
    except subprocess.TimeoutExpired:
        return 124, time.perf_counter() - t0, None, {
            "stdout": "", "stderr_tail": "", "stdout_tail": "", "method": "",
            "harvest": parse_solver_harvest(""), "env_scrubbed": scrubbed,
            "satsuma_resolution": resolve_satsuma_prediction(getattr(args, "synsat", ""), child_env),
            "argv": cmd}
    wall = time.perf_counter() - t0
    m = re.search(r"KISSAT_ELAPSED_MS=(\d+)", err + out)
    kissat_ms = int(m.group(1)) if m else None
    # Fall back to the s-line if the exit code was mangled by wsl.exe.
    if rc not in (10, 20, 124):
        if "s SATISFIABLE" in out: rc = 10
        elif "s UNSATISFIABLE" in out: rc = 20
    info = {"stdout": out, "stdout_tail": out[-3000:], "stderr_tail": err[-3000:],
            "method": "", "harvest": parse_solver_harvest(out + err),
            "env_scrubbed": scrubbed, "argv": cmd,
            "satsuma_resolution": resolve_satsuma_prediction(getattr(args, "synsat", ""), child_env)}
    return rc, wall, kissat_ms, info

def run_synsat(args, cnf_win: Path, mode: str = "default", limit=None):
    """Returns (rc, wall_s, info). `mode` is default|competitive|symmetry
    (legacy bool True/False from the wave-9 harness is also accepted).
    Stdout is kept in info["stdout"] for model verification."""
    if mode is True: mode = "symmetry"
    elif mode is False: mode = "default"
    if limit is None:
        limit = getattr(args, "limit", None)
        if limit is None: limit = DEFAULT_GLOBAL_LIMIT_S
    limit = cap_value(limit)
    cmd = [str(args.synsat)]
    if mode == "symmetry":
        cmd.append("--symmetry")
    elif mode == "competitive":
        style = getattr(args, "competitive_style", "competitive-shadow") or "competitive-shadow"
        if style == "competitive":
            cmd.append("--competitive")
        elif style == "competitive-shadow":
            cmd += ["--competitive", "--router-shadow"]
        elif style == "auto":
            cmd += ["--strategy", "auto"]
        else:
            raise ValueError(f"unknown competitive style {style!r}")
    elif mode != "default":
        raise ValueError(f"unknown synsat mode {mode!r}")
    cmd += ["--stats"]
    if getattr(args, "stats_json", True):
        cmd.append("--stats-json")
    cmd += ["--time-limit", fmt_cap(limit), str(cnf_win)]
    # Env scrub: strip every SYNSAT_* (incl. SYNSAT_PROGRESS, whose I/O an
    # inherited force-on would add to the race) except the explicit
    # --env-allow list; symmetry runs get SYNSAT_SATSUMA set by the runner.
    allow = parse_env_allow(getattr(args, "env_allow", ""))
    extra = {}
    if mode == "symmetry":
        extra["SYNSAT_SATSUMA"] = intended_satsuma_path(args)
    env, scrubbed = build_child_env(allowlist=allow, extra=extra)
    satsuma_pred = resolve_satsuma_prediction(args.synsat, env)
    t0 = time.perf_counter()
    t0 = time.perf_counter()
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=limit + 25, env=env)
        rc, out, err = p.returncode, p.stdout or "", p.stderr or ""
    except subprocess.TimeoutExpired as e:
        out = (e.stdout or b"").decode(errors="replace") if isinstance(e.stdout, bytes) else (e.stdout or "")
        err_txt = (e.stderr or b"").decode(errors="replace") if isinstance(getattr(e, "stderr", None), bytes) else (getattr(e, "stderr", None) or "")
        harvest = parse_solver_harvest(out + err_txt)
        return 124, time.perf_counter() - t0, {
            "stdout": out, "stdout_tail": out[-3000:], "stderr_tail": "", "method": harvest["method"],
            "synsat_s": None, "harvest": harvest, "env_scrubbed": scrubbed,
            "satsuma_resolution": satsuma_pred, "argv": cmd}
    except FileNotFoundError:
        return 127, time.perf_counter() - t0, {
            "stdout": "", "stdout_tail": "", "stderr_tail": "", "method": "",
            "synsat_s": None, "harvest": parse_solver_harvest(""),
            "env_scrubbed": scrubbed, "satsuma_resolution": satsuma_pred, "argv": cmd}
    wall = time.perf_counter() - t0
    combined = out + err
    # synsat prints s SATISFIABLE/UNSATISFIABLE and exits 10/20; at its
    # internal time limit it exits 0 (UNKNOWN in wave-9). Normalise limit-hit
    # to 124 (hc4/hc6 behaviour).
    if rc == 0 and wall >= limit - 1.0:
        rc = 124
    elif rc == 0 and "s SATISFIABLE" in combined: rc = 10
    elif rc == 0 and "s UNSATISFIABLE" in combined: rc = 20
    harvest = parse_solver_harvest(combined)  # full text, before truncation
    info = {"stdout": out, "method": harvest["method"],
            "synsat_s": parse_synsat_internal_s(combined),
            "harvest": harvest, "env_scrubbed": scrubbed,
            "satsuma_resolution": satsuma_pred, "argv": cmd,
            "stdout_tail": out[-3000:], "stderr_tail": err[-3000:]}
    return rc, wall, info

# ---------------------------------------------------------------- summary
def _row_time(r):
    for k in ("wall_s", "seconds"):
        v = r.get(k)
        if v not in (None, ""):
            try: return float(v)
            except (TypeError, ValueError): pass
    return None

def _row_cap(r, fallback):
    v = (r or {}).get("limit_s")
    try:
        return float(v)
    except (TypeError, ValueError):
        return float(fallback) if fallback is not None else float(DEFAULT_GLOBAL_LIMIT_S)

def _rep_rows(rows):
    """Group rows by (instance,solver) -> representative (median-wall) row.
    Single-rep rows are their own representative (legacy behaviour)."""
    groups = {}
    for r in rows:
        groups.setdefault((r.get("instance", "?"), r.get("solver")), []).append(r)
    reps = {}
    for key, grp in groups.items():
        if len(grp) == 1:
            reps[key] = grp[0]; continue
        timed = sorted(grp, key=lambda r: (_row_time(r) is None, _row_time(r) or 0.0))
        reps[key] = timed[len(timed) // 2]
    return groups, reps

def summarize(csv_path: Path, out_md: Path, cap=None, corpus_note="", sentinel_note="", post_sentinel_note=""):
    if cap is None:
        cap = DEFAULT_GLOBAL_LIMIT_S
    rows = list(csv.DictReader(open(csv_path, newline=""))) if csv_path.exists() else []
    solvers = []
    for r in rows:
        if r.get("solver") and r["solver"] not in solvers:
            solvers.append(r["solver"])
    rep_groups, rep_map = _rep_rows(rows)
    by_inst = {}
    for (inst, sol), r in rep_map.items():
        by_inst.setdefault(inst, {})[sol] = r
    def solved(r): return bool(r) and (r.get("status") or "") in ("SAT", "UNSAT")
    def is_error(r): return bool(r) and (r.get("status") or "").startswith("ERROR")
    def par2(r):
        t = _row_time(r) if r else None
        return t if (solved(r) and t is not None) else 2 * _row_cap(r, cap)
    lines = [f"# SATCOMP summary (cap={cap}s global fallback; PAR-2 uses per-row limit_s)", ""]
    if rows and rows[0].get("exe_sha256"):
        first = rows[0]
        lines.append(f"exe_sha256: {first.get('exe_sha256')}")
        lines.append(f"git_head: {first.get('git_head')}")
        lines.append(f"kissat_version: {first.get('kissat_version')}")
        lines.append(f"limit_s: {first.get('limit_s')}   flags: {first.get('flags')}")
        manifest_mode = any(str(r.get("limit_s") or "").startswith("manifest:")
                            or "manifest-caps" in str(r.get("flags") or "") for r in rows)
        if manifest_mode:
            distinct = {(r.get("exe_sha256"), r.get("git_head")) for r in rows}
            if len(distinct) > 1:
                lines.append(f"NOTE: {len(distinct)} distinct (exe_sha256,git_head) "
                             f"identities in this CSV (per-row limit_s varies by design "
                             f"in manifest-caps mode).")
        else:
            distinct = {(r.get("exe_sha256"), r.get("git_head"), r.get("limit_s")) for r in rows}
            if len(distinct) > 1:
                lines.append(f"NOTE: {len(distinct)} distinct (exe_sha256,git_head,limit_s) "
                             f"identities in this CSV (mixed/legacy file; racing refuses to append).")
        lines.append("")
    if sentinel_note:
        lines += [f"Sentinel: {sentinel_note}", ""]
    if post_sentinel_note:
        lines += [f"Post-sentinel: {post_sentinel_note}", ""]
    lines += [
        "Timing: `wall_s` is external harness wall for both solvers and is used "
        "for comparisons when present; `seconds` is the legacy column (kissat: "
        "in-WSL KISSAT_ELAPSED_MS/1000, synsat: wall). `kissat_ms`/`synsat_s` "
        "keep the solver-internal figures when available (synsat_s is normally "
        "empty: current --stats has no whole-solve time field).",
        "",
        "Model verification: synsat SAT models are checked against every clause "
        "of the CNF (see `verify` column; mismatch => ERROR). Kissat SAT is "
        "verified when a v-model is present in its -q output (kissat 4.0.4 -q "
        "does emit v lines, probed 2026-12-10); otherwise the kissat row is "
        "time-only (verify=no-model) -- that residual asymmetry is inherent to "
        "the -q invocation. UNSAT proofs are NOT checked by this harness "
        "(ctest test_differential_audit / lrat checks cover small cases).",
        "",
    ]
    if corpus_note: lines += [corpus_note, ""]
    lines.append("## Per-instance")
    lines.append("| instance (stem) | family | size | " + " | ".join(solvers) + " | beats vs kissat |")
    lines.append("|---|---|---|---|---|---|---|")
    beats = {s: [] for s in solvers if s != "kissat"}
    disagree = []
    for inst in by_inst:  # first-appearance (sample) order in results.csv
        d = by_inst[inst]
        fam = next((v.get("family") for v in d.values() if v.get("family")), "?")
        size = next((v.get("size_bytes") or v.get("size") for v in d.values()
                     if (v.get("size_bytes") or v.get("size"))), "?")
        def cell(sol):
            r = d.get(sol)
            if not r: return "-"
            t = _row_time(r)
            nreps = len(rep_groups.get((inst, sol), [r]))
            med = f" (med{nreps})" if nreps > 1 else ""
            return f"{r.get('status')} {t:.2f}s{med}" if t is not None else f"{r.get('status')}{med}"
        verdicts = []
        kr = d.get("kissat")
        for sol in [s for s in solvers if s != "kissat"]:
            r = d.get(sol)
            if r and kr:
                if solved(r) and solved(kr) and r.get("status") != kr.get("status"):
                    disagree.append(f"{inst} {sol}={r.get('status')} vs kissat={kr.get('status')}")
                rt, kt = _row_time(r), _row_time(kr)
                if solved(r) and not solved(kr):
                    v = f"{sol}:WIN(solved, kissat unsolved)"
                    beats[sol].append(inst)
                elif solved(r) and solved(kr) and rt is not None and kt is not None:
                    wins = rt < kt - 1e-9
                    v = f"{sol}:{'WIN' if wins else 'loss' if rt > kt + 1e-9 else 'tie'} ({r.get('status')} vs {kr.get('status')})"
                    if wins and r.get("status") == kr.get("status"): beats[sol].append(inst)
                elif not solved(r) and solved(kr):
                    v = f"{sol}:loss(kissat solved)"
                else:
                    v = f"{sol}:both-unsolved"
                verdicts.append(v)
        stem = strip_name(inst)
        lines.append(f"| {stem} | {fam} | {size} | " + " | ".join(cell(s) for s in solvers) + f" | {'; '.join(verdicts)} |")
    lines += ["", "## Totals"]
    lines.append("| solver | solved | errors | PAR-2 mean | mean solved-time |")
    lines.append("|---|---|---|---|---|")
    for sol in solvers:
        # Totals count each (instance,solver) once, via its median rep.
        rs = [rep_map[k] for k in rep_map if k[1] == sol]
        if not rs: continue
        nsolved = sum(1 for r in rs if solved(r))
        nerr = sum(1 for r in rs if is_error(r))
        p2 = sum(par2(r) for r in rs)/len(rs)
        st = [t for r in rs if solved(r) for t in [_row_time(r)] if t is not None]
        lines.append(f"| {sol} | {nsolved}/{len(rs)} | {nerr} | {p2:.3f} | {(sum(st)/len(st) if st else float('nan')):.3f} |")
    tier_rows = [r for r in rep_map.values() if r.get("trust_tier")]
    if tier_rows:
        lines += ["", "## Trust tiers (median reps; Wave 57)"]
        for sol in solvers:
            tiers = {}
            for r in rep_map.values():
                if r.get("solver") == sol and r.get("trust_tier"):
                    tiers[r["trust_tier"]] = tiers.get(r["trust_tier"], 0) + 1
            if tiers:
                lines.append(f"- {sol}: " + ", ".join(f"{k}={tiers[k]}" for k in sorted(tiers)))
    err_rows = [r for r in rows if is_error(r)]
    if err_rows:
        lines += ["", "## Solver errors (status=ERROR*)"] + [
            f"- {r.get('instance')} {r.get('solver')} status={r.get('status')} verify={r.get('verify','')}"
            for r in err_rows]
    lines += ["", "## Where synsat beats kissat"]
    for sol, lst in beats.items():
        lines.append(f"- {sol}: {len(lst)} instance(s): " + (", ".join(strip_name(x) for x in lst) if lst else "none"))
    hard = []
    for inst, d in by_inst.items():
        kr = d.get("kissat")
        if kr and solved(kr):
            syn = [d[s] for s in solvers if s != "kissat" and s in d]
            if syn and all(not solved(r) for r in syn):
                hard.append(f"{strip_name(inst)} [{next((v.get('family') for v in d.values() if v.get('family')),'?')}] kissat={kr.get('status')} {_row_time(kr)}s; synsat best: "
                            + ", ".join(f"{r.get('solver')}={r.get('status')} {_row_time(r)}s" for r in syn))
    if hard:
        lines += ["", "## HARD TARGETS (kissat solved, ALL synsat configs unsolved at cap)"] + ["- " + h for h in hard]
    if disagree:
        lines += ["", "## STATUS DISAGREEMENTS (investigate!)"] + ["- " + d for d in disagree]
    out_md.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return lines

# ---------------------------------------------------------------- main
def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    here = Path(__file__).resolve().parent
    ap.add_argument("--corpus", default=r"F:\SATSolver")
    ap.add_argument("--work-dir", default=str(here))
    ap.add_argument("--limit", type=float, default=None,
                    help="global per-run cap seconds. Default None = legacy 30s, "
                         "or per-instance manifest caps with --manifest-caps. "
                         "An explicit --limit overrides manifest caps.")
    ap.add_argument("--instances-file")
    ap.add_argument("--instances", help="comma-separated .cnf.xz filenames (or substrings)")
    ap.add_argument("--sample16", action="store_true", help="use the built-in wave-9 sample (default selection)")
    ap.add_argument("--solvers", default="kissat,synsat-default,synsat-competitive,synsat-symmetry")
    ap.add_argument("--max-size-mib", type=float, default=60.0)
    ap.add_argument("--synsat", default=r"C:\Users\Carson\Downloads\synsat\build\synsat.exe")
    ap.add_argument("--satsuma", default=None,
                    help="satsuma path advertised via SYNSAT_SATSUMA on symmetry runs "
                         f"(default: {DEFAULT_SATSUMA_PATH}). Asserted against the "
                         "solver's beside-exe-first resolution; see --assert-satsuma.")
    ap.add_argument("--kissat-script", default=str(here / "kissat_run.sh"))
    ap.add_argument("--output", default="results.csv")
    ap.add_argument("--no-resume", action="store_true",
                    help="ignore existing (instance,solver) rows when deciding what to run "
                         "(identity check still applies; use --force-new-run to archive instead)")
    ap.add_argument("--force-new-run", action="store_true",
                    help="archive an identity-mismatched results.csv to results.<sha8>.csv "
                         "and start fresh (instead of refusing to resume, exit 2)")
    ap.add_argument("--skip-sentinel", action="store_true",
                    help="bypass the PHP(10,9) contention sentinel (exit 3 on >30%% drift); "
                         "documented in summary.md. Use only when accepting load variance.")
    ap.add_argument("--no-verify", action="store_true",
                    help="skip SAT model verification against the CNF (verify=skipped)")
    ap.add_argument("--kill-orphans", action="store_true",
                    help="pkill leftover kissat processes found by the post-run orphan check "
                         "(default: warn only, never kill)")
    ap.add_argument("--wall-budget-min", type=float, default=0.0,
                    help="stop starting new instances after N minutes (0=unlimited)")
    ap.add_argument("--summarize-only", action="store_true")
    ap.add_argument("--no-summary", action="store_true", help="skip writing summary.md")
    # --- hardening flags (see module docstring) ---
    ap.add_argument("--median-under-s", type=float, default=0.0, metavar="N",
                    help="median-of-perms: if a rep solves in <N seconds, run up to "
                         "--median-reps reps (0=off, legacy single run)")
    ap.add_argument("--median-reps", type=int, default=3, metavar="K",
                    help="max reps in median mode (default 3)")
    ap.add_argument("--permute-reps", action=argparse.BooleanOptionalAction, default=True,
                    help="median reps run on permuted CNF copies (default on; "
                         "--no-permute-reps = identical repeats on the original CNF)")
    ap.add_argument("--permute-seed-base", type=int, default=0, metavar="N",
                    help="base for per-(instance,rep) permutation seeds (0=derived "
                         "deterministically from the instance filename)")
    ap.add_argument("--manifest-caps", "--manifest", dest="manifest_caps", default=None, metavar="PATH",
                    help="frozen30-style manifest JSON; per-instance/per-config caps "
                         "(baseline_cap_<config>_s). Excludes kissat. An explicit "
                         "--limit overrides these caps.")
    ap.add_argument("--competitive-style", choices=("competitive-shadow", "competitive", "auto"),
                    default="competitive-shadow",
                    help="synsat-competitive arm (D1 default competitive-shadow = "
                         "--competitive --router-shadow; competitive = legacy "
                         "--competitive only; auto = --strategy auto)")
    ap.add_argument("--stats-json", action=argparse.BooleanOptionalAction, default=True,
                    help="pass --stats-json (Wave 57 JSON stats line, parsed per run; "
                         "default on, --no-stats-json for legacy --stats only)")
    ap.add_argument("--env-allow", "--env-allowlist", dest="env_allow", default="", metavar="SYNSAT_A,SYNSAT_B",
                    help="SYNSAT_* child-env variables to KEEP (comma-separated); all "
                         "other SYNSAT_* variables are stripped from solver/sentinel "
                         "subprocesses")
    ap.add_argument("--assert-satsuma", action=argparse.BooleanOptionalAction, default=None,
                    help="strictly assert a parent-env SYNSAT_SATSUMA is not shadowed by "
                         "a beside-exe satsuma (exit 2). By default (no flag) only the "
                         "symmetry arm's intended --satsuma path is asserted that way; "
                         "--no-assert-satsuma disables even that assertion")
    ap.add_argument("--require-head", nargs="?", const=REQUIRE_HEAD_ANY, default=None, metavar="SHA",
                    help="fail exit 2 unless git HEAD == SHA (full/short; omit SHA for "
                         "any known HEAD) and the tree is clean; 'unknown' HEAD fails")
    ap.add_argument("--require-clean-tree", action="store_true",
                    help="fail exit 2 unless `git status --porcelain` is empty "
                         "(implied by --require-head)")
    ap.add_argument("--post-sentinel", action="store_true",
                    help="re-run the contention sentinel after all instances; drift "
                         "still writes summary.md, then exits 3")
    args = ap.parse_args()

    work = Path(args.work_dir); work.mkdir(parents=True, exist_ok=True)
    corpus = Path(args.corpus)
    csv_path = work / args.output
    notes_path = work / "notes.jsonl"
    details_path = work / "details.jsonl"
    if args.summarize_only:
        summarize(csv_path, work / "summary.md",
                  args.limit if args.limit is not None else DEFAULT_GLOBAL_LIMIT_S)
        print((work/"summary.md").read_text(encoding="utf-8")); return 0

    # --- select instances (deterministic, never writes to corpus)
    if args.instances_file:
        names = [ln.strip() for ln in Path(args.instances_file).read_text().splitlines()
                 if ln.strip() and not ln.strip().startswith("#")]
        paths = [corpus / n for n in names]
    elif args.instances:
        paths = []
        allf = {p.name: p for p in corpus.glob("*.cnf.xz")}
        for tok in args.instances.split(","):
            tok = tok.strip()
            if tok in allf: paths.append(allf[tok])
            else:
                hits = [p for n, p in allf.items() if tok in n]
                if len(hits) != 1: print(f"WARN substring {tok!r} -> {len(hits)} hits {hits}", flush=True)
                paths += hits
    elif args.sample16:
        paths = [corpus / n for n in PREFERRED16 if (corpus / n).exists()]
        missing = [n for n in PREFERRED16 if not (corpus / n).exists()]
        if missing: print(f"WARN sample16 missing in corpus: {missing}", flush=True)
    else:
        paths = generic_stratified(corpus, max_bytes=int(args.max_size_mib*1024*1024))
    max_bytes = int(args.max_size_mib*1024*1024)
    paths = [p for p in paths if p.exists() and p.stat().st_size <= max_bytes]
    solvers = [s.strip() for s in args.solvers.split(",") if s.strip()]
    unknown = [s for s in solvers if s not in KNOWN_SOLVERS]
    if unknown:
        print(f"ERROR unknown solver(s) {unknown}; known: {KNOWN_SOLVERS}", file=sys.stderr, flush=True)
        return 2
    if not solvers:
        print("ERROR --solvers selects nothing", file=sys.stderr, flush=True)
        return 2
    if args.median_reps < 1:
        print("ERROR --median-reps must be >= 1", file=sys.stderr, flush=True)
        return 2
    # --- manifest caps (loaded before identity; kissat has no manifest cap) ---
    manifest_caps_map, manifest_top_cap, manifest_sha12 = None, None, None
    if args.manifest_caps:
        if "kissat" in solvers:
            print("ERROR --manifest-caps mode excludes kissat (no manifest cap for it); "
                  "drop kissat from --solvers or drop --manifest-caps", file=sys.stderr, flush=True)
            return 2
        try:
            manifest_caps_map, manifest_top_cap, manifest_sha12 = load_manifest_caps(args.manifest_caps)
        except Exception as e:
            print(f"ERROR --manifest-caps {args.manifest_caps}: {e}", file=sys.stderr, flush=True)
            return 2
    global_limit = effective_global_limit(args)
    print(f"corpus={corpus} work={work} limit={fmt_cap(global_limit)}s instances={len(paths)} solvers={solvers} "
          f"manifest_caps={args.manifest_caps or '-'} median_under_s={args.median_under_s} "
          f"competitive_style={args.competitive_style}", flush=True)
    for p in paths:
        print(f"  {p.stat().st_size:>10}  [{bucket(p.stat().st_size)}] [{classify_family(p.name)}] {p.name}", flush=True)

    # --- identity (computed once, written on every row)
    identity = compute_identity(args, solvers, manifest_sha12=manifest_sha12)
    print(f"identity exe_sha256={identity['exe_sha256']} git_head={identity['git_head']} "
          f"kissat_version={identity['kissat_version']!r} limit_s={identity['limit_s']} "
          f"flags={identity['flags']!r}", flush=True)

    # --- --require-head / clean-tree gate (before sentinel, nothing written)
    head_err = check_require_head(args.require_head, args.require_clean_tree,
                                  head=identity["git_head"])
    if head_err:
        print(f"REQUIRE-HEAD REFUSAL: {head_err}. No results written.", file=sys.stderr, flush=True)
        return 2

    # --- SYNSAT_SATSUMA assertion + predicted resolution (before sentinel)
    env_allow_list = parse_env_allow(args.env_allow)
    _probe_extra = ({"SYNSAT_SATSUMA": intended_satsuma_path(args)}
                    if "synsat-symmetry" in solvers else {})
    _probe_env, _probe_scrubbed = build_child_env(allowlist=env_allow_list, extra=_probe_extra)
    satsuma_pred_campaign = resolve_satsuma_prediction(args.synsat, _probe_env)
    print(f"satsuma predicted resolution: path={satsuma_pred_campaign['path']} "
          f"source={satsuma_pred_campaign['source']} exists={satsuma_pred_campaign['exists']} "
          f"sha256={satsuma_pred_campaign['sha256'] or '-'} env_scrubbed={_probe_scrubbed}", flush=True)
    if args.assert_satsuma is not False:
        sat_errs = []
        if "synsat-symmetry" in solvers:
            intended = intended_satsuma_path(args)
            err = satsuma_shadow_error(args.synsat, intended, child_env=_probe_env)
            if err: sat_errs.append(err)
        parent_satsuma = _env_get(os.environ, "SYNSAT_SATSUMA")
        if args.assert_satsuma is True and parent_satsuma:
            # Strict mode only: assert against the PRE-scrub env -- would
            # the solver have used the advertised env path, or does
            # beside-exe shadow it? (Default mode scrubs a leaked parent
            # SYNSAT_SATSUMA instead of failing the campaign for it.)
            err = satsuma_shadow_error(args.synsat, parent_satsuma,
                                       child_env=dict(os.environ))
            if err: sat_errs.append(err)
        if sat_errs:
            for err in sat_errs:
                print(f"SATSUMA ASSERTION REFUSAL: {err}", file=sys.stderr, flush=True)
            print("No results written. Remove/rename the beside-exe satsuma, fix "
                  "--satsuma/SYNSAT_SATSUMA, or pass --no-assert-satsuma to accept "
                  "the solver's actual resolution (recorded per row).",
                  file=sys.stderr, flush=True)
            return 2

    # --- resume / identity gate (before sentinel: fast fail, nothing written)
    fieldnames_old, existing_rows, done_existing = read_existing_results(csv_path)
    mismatches = identity_mismatches(existing_rows, identity)
    if mismatches and not args.force_new_run:
        detail = "; ".join(
            f"{field}: existing={vals} != current={cur!r}" for field, vals, cur in mismatches)
        print(f"REFUSING TO RESUME {csv_path}: identity mismatch ({detail}). "
              f"Re-run with the original exe/git/limit, or pass --force-new-run to archive "
              f"this CSV as {csv_path.stem}.<sha8>.csv and start fresh.", file=sys.stderr, flush=True)
        return 2

    # --- contention sentinel (before any results are written or archived)
    sentinel_note = "skipped (--skip-sentinel)"
    if not args.skip_sentinel:
        try:
            median, times, sentinel_cnf = run_sentinel(Path(args.synsat), work)
        except SentinelAbort as e:
            print(f"SENTINEL ABORT: {e}. No results written. "
                  f"Re-run on a quieter machine, fix the exe, or pass --skip-sentinel "
                  f"to bypass (not recommended).", file=sys.stderr, flush=True)
            return 3
        drift = abs(median - SENTINEL_BASELINE_S) / SENTINEL_BASELINE_S
        signed_drift = (median - SENTINEL_BASELINE_S) / SENTINEL_BASELINE_S
        runs_str = ", ".join(f"{t:.3f}" for t in times)
        if drift > SENTINEL_DRIFT_TOLERANCE:
            print(f"SENTINEL ABORT: median {median:.3f}s drifts {signed_drift:+.1%} from baseline "
                  f"{SENTINEL_BASELINE_S}s (> {SENTINEL_DRIFT_TOLERANCE:.0%}); runs=[{runs_str}]s "
                  f"cnf={sentinel_cnf}. Machine is likely contended (or the exe changed "
                  f"speed legitimately). No results written. Re-run when quiet, or pass "
                  f"--skip-sentinel to bypass.", file=sys.stderr, flush=True)
            return 3
        sentinel_note = (f"median={median:.3f}s runs=[{runs_str}] baseline={SENTINEL_BASELINE_S}s "
                         f"drift={signed_drift:+.1%} cnf={SENTINEL_FILENAME} "
                         f"PHP({SENTINEL_PIGEONS},{SENTINEL_HOLES}) seed={SENTINEL_SEED}")
        print(f"sentinel PASS {sentinel_note}", flush=True)

    # --- --force-new-run: archive mismatched (or any existing) CSV, start fresh
    if args.force_new_run and csv_path.exists() and csv_path.stat().st_size > 0:
        old_sha = (existing_rows[0].get("exe_sha256") or "") if existing_rows else ""
        if re.fullmatch(r"[0-9a-f]{8,64}", old_sha or ""):
            sha8 = old_sha[:8]
        else:
            sha8 = sha256_file(csv_path)[:8]
        archive = work / f"{csv_path.stem}.{sha8}.csv"
        if archive.exists():
            archive = work / f"{csv_path.stem}.{sha8}.{time.strftime('%Y%m%d%H%M%S')}.csv"
        csv_path.rename(archive)
        print(f"force-new-run: archived {csv_path.name} -> {archive.name}", flush=True)
        existing_rows, done_existing, fieldnames_old = [], set(), None

    # Rep-level resume map: (instance, solver, rep) -> existing row. Legacy
    # rows without a rep column count as rep 1 (see _rep_of_row).
    rep_done = {} if args.no_resume else {
        (r.get("instance"), r.get("solver"), _rep_of_row(r)): r
        for r in existing_rows if r.get("instance") and r.get("solver")}
    done = set() if args.no_resume else set(done_existing)
    if rep_done: print(f"resume: {len(rep_done)} (instance,solver,rep) rows already in {csv_path.name}", flush=True)

    # Header handling: fresh/zero-byte/header-only files get the current
    # header; an old-header file WITH rows (identity gate already passed)
    # is migrated in place (new columns padded empty) instead of truncated.
    need_header = True
    if csv_path.exists() and csv_path.stat().st_size > 0:
        cur_fields, cur_rows, _ = read_existing_results(csv_path)
        if cur_fields == RESULT_COLUMNS and cur_rows:
            need_header = False
        elif cur_rows:
            migrate_results_csv(csv_path, cur_rows)
            existing_rows = cur_rows
            print(f"migrated {csv_path.name} header to current columns ({len(cur_rows)} row(s) preserved)", flush=True)
            need_header = False
        else:
            csv_path.write_bytes(b"")  # header-only legacy file: rewrite header
    fout = open(csv_path, "a", newline="")
    w = csv.DictWriter(fout, fieldnames=RESULT_COLUMNS)
    if need_header:
        w.writeheader(); fout.flush()

    def solver_needs_run(inst_name, sol):
        """True if any rep still has to run (median potential included)."""
        if args.no_resume:
            return True
        r1 = rep_done.get((inst_name, sol, 1))
        if r1 is None:
            return True
        if not args.median_under_s:
            return False
        # Median mode: more reps only if rep1 solved fast enough.
        try:
            w1 = float(r1.get("wall_s") or r1.get("seconds") or "inf")
        except ValueError:
            return False
        if (r1.get("status") or "") not in ("SAT", "UNSAT") or w1 >= args.median_under_s:
            return False
        return any((inst_name, sol, rep) not in rep_done
                   for rep in range(2, args.median_reps + 1))

    def cap_for_solver(inst_name, sol):
        """(cap, source): explicit --limit > manifest cap > global default."""
        if args.limit is not None:
            return cap_value(args.limit), "limit-override"
        if manifest_caps_map is not None:
            return manifest_cap_for(manifest_caps_map, manifest_top_cap, inst_name, sol, global_limit)
        return global_limit, "global-limit"

    tmp_cnf = work / "tmp_current.cnf"
    wall0 = time.perf_counter()
    for idx, xz in enumerate(paths, 1):
        if args.wall_budget_min and (time.perf_counter() - wall0) > args.wall_budget_min * 60:
            print(f"[{idx}/{len(paths)}] WALL BUDGET {args.wall_budget_min}min exceeded -> STOP starting new instances", flush=True)
            break
        fam, size = classify_family(xz.name), xz.stat().st_size
        todo = [s for s in solvers if solver_needs_run(xz.name, s)]
        if not todo:
            print(f"[{idx}/{len(paths)}] SKIP (done) {xz.name}", flush=True); continue
        print(f"[{idx}/{len(paths)}] {fam} {size}B {xz.name} -> decompress ...", flush=True)
        t0 = time.perf_counter()
        try:
            dsz = decompress(xz, tmp_cnf)
        except Exception as e:
            print(f"  DECOMPRESS ERROR {e}", flush=True); continue
        note = header_notes(tmp_cnf, xz.name, dsz)
        with open(notes_path, "a", encoding="utf-8") as nf: nf.write(json.dumps(note) + "\n")
        print(f"  decompressed {dsz}B in {time.perf_counter()-t0:.2f}s p_line={note['p_line']!r} flags={note['flags']}", flush=True)
        perm_files = {}
        def perm_path_for(rep):
            # Paired design: same seed (hence same file) across solvers per rep.
            if rep not in perm_files:
                seed = permute_seed_for(xz.name, rep, args.permute_seed_base)
                pp = work / f"tmp_perm_rep{rep}.cnf"
                perm_files[rep] = (pp, permute_cnf(tmp_cnf, pp, seed))
            return perm_files[rep]
        try:
            for sol in todo:  # strictly sequential
                cap_s, cap_source = cap_for_solver(xz.name, sol)
                row_limit_s = fmt_cap(cap_s)
                max_reps = args.median_reps if args.median_under_s else 1
                do_permute = bool(args.median_under_s and args.permute_reps)
                for rep in range(1, max_reps + 1):
                    if not args.no_resume and (xz.name, sol, rep) in rep_done:
                        er = rep_done[(xz.name, sol, rep)]
                        try:
                            ew = float(er.get("wall_s") or er.get("seconds") or "inf")
                        except ValueError:
                            ew = float("inf")
                        if not args.median_under_s: break
                        if (er.get("status") or "") not in ("SAT", "UNSAT") or ew >= args.median_under_s:
                            break
                        continue
                    run_cnf, perm_info, perm_seed_str = tmp_cnf, None, ""
                    if do_permute:
                        run_cnf, perm_info = perm_path_for(rep)
                        perm_seed_str = str(perm_info["seed"])
                    kissat_ms = None
                    synsat_s = None
                    method = ""
                    orphans = None
                    harvest = parse_solver_harvest("")
                    satsuma_pred = satsuma_pred_campaign
                    argv = []
                    run_started = datetime.now(timezone.utc).astimezone().isoformat()
                    if sol == "kissat":
                        rc, wall, kissat_ms, info = run_kissat(args, run_cnf, limit=cap_s)
                        orphans = check_kissat_orphans(kill=args.kill_orphans)
                        seconds = (kissat_ms / 1000.0) if kissat_ms is not None else wall
                    elif sol in ("synsat-default", "synsat-competitive", "synsat-symmetry"):
                        mode = {"synsat-default": "default",
                                "synsat-competitive": "competitive",
                                "synsat-symmetry": "symmetry"}[sol]
                        rc, wall, info = run_synsat(args, run_cnf, mode=mode, limit=cap_s)
                        seconds = wall
                        method = info.get("method", "")
                        synsat_s = info.get("synsat_s")
                    else:  # unreachable (validated above), kept for symmetry with wave-9
                        print(f"  unknown solver {sol}", flush=True); break
                    run_finished = datetime.now(timezone.utc).astimezone().isoformat()
                    harvest = info.get("harvest") or parse_solver_harvest(
                        (info.get("stdout", "") or "") + (info.get("stderr_tail", "") or ""))
                    satsuma_pred = info.get("satsuma_resolution") or satsuma_pred_campaign
                    argv = info.get("argv") or []
                    st = status_of(rc)
                    # --- SAT model verification (synsat always; kissat when a
                    # v-model is present in its -q output) against the CNF
                    # actually run (permuted copy in median-perm mode)
                    verify = "not-sat"
                    verify_detail = ""
                    if args.no_verify:
                        verify = "skipped"
                    elif st == "SAT":
                        hint = perm_info["nvars"] if perm_info else note.get("vars")
                        result, verify_detail, n_checked = verify_model(
                            run_cnf, info.get("stdout", ""), nvars_hint=hint)
                        verify = result
                        if result == "FAIL":
                            print(f"  MODEL VERIFY FAIL {sol} {xz.name}: {verify_detail}", flush=True)
                            st = "ERROR"
                        elif result == "no-model":
                            print(f"  MODEL VERIFY no-model {sol} {xz.name} (time-only row)", flush=True)
                    sl = harvest.get("satsuma_lane") or {}
                    row = {
                        "instance": xz.name, "family": fam, "size_bytes": size,
                        "solver": sol, "status": st,
                        "seconds": f"{seconds:.3f}", "wall_s": f"{wall:.3f}",
                        "kissat_ms": (str(kissat_ms) if kissat_ms is not None else ""),
                        "synsat_s": (f"{synsat_s:.3f}" if isinstance(synsat_s, (int, float)) else ""),
                        "winner_method": method, "verify": verify,
                        "exe_sha256": identity["exe_sha256"], "git_head": identity["git_head"],
                        "kissat_version": identity["kissat_version"],
                        "limit_s": row_limit_s, "flags": identity["flags"],
                        "rep": rep, "perm_seed": perm_seed_str,
                        "trust_tier": harvest.get("trust_tier", ""),
                        "conflicts": (str(harvest["conflicts"]) if harvest.get("conflicts") is not None else ""),
                        "detector_seconds": (("%g" % harvest["detector_seconds"]) if harvest.get("detector_seconds") is not None else ""),
                        "router_rule": harvest.get("router_rule", ""),
                        "router_tier": harvest.get("router_tier", ""),
                        "satsuma_lane": sl.get("state", "") if isinstance(sl, dict) else "",
                        "satsuma_path": satsuma_pred.get("path", ""),
                        "satsuma_sha256": satsuma_pred.get("sha256", ""),
                    }
                    w.writerow(row); fout.flush()
                    done.add((xz.name, sol))
                    rep_done[(xz.name, sol, rep)] = row
                    with open(details_path, "a", encoding="utf-8") as df:
                        df.write(json.dumps({
                            "instance": xz.name, "solver": sol, "status": st,
                            "rep": rep, "perm_seed": (perm_info["seed"] if perm_info else None),
                            "permute": perm_info,
                            "seconds": round(seconds, 3), "wall_s": round(wall, 3),
                            "kissat_ms": kissat_ms, "synsat_s": synsat_s,
                            "limit_s": row_limit_s, "cap_s": cap_s, "cap_source": cap_source,
                            "identity_limit_s": identity["limit_s"], "method": method,
                            "trust_tier": harvest.get("trust_tier", ""),
                            "conflicts": harvest.get("conflicts"),
                            "detector_seconds": harvest.get("detector_seconds"),
                            "router_rule": harvest.get("router_rule", ""),
                            "router_tier": harvest.get("router_tier", ""),
                            "router_reason": harvest.get("router_reason", ""),
                            "satsuma_lane_parsed": sl,
                            "satsuma_resolution": satsuma_pred,
                            "stats_json": harvest.get("stats_json", {}),
                            "harvest": {k: v for k, v in harvest.items() if k != "stats_json"},
                            "env_scrubbed": info.get("env_scrubbed", []),
                            "env_allow": env_allow_list,
                            "argv": [str(a) for a in argv],
                            "started_local": run_started, "finished_local": run_finished,
                            "verify": verify, "verify_detail": verify_detail,
                            "orphans_after": orphans,
                            "stdout_tail": info.get("stdout_tail", ""),
                            "stderr_tail": info.get("stderr_tail", ""),
                        }) + "\n")
                    extra = f"method={method or '-'} verify={verify} rep={rep}"
                    if perm_seed_str: extra += f" perm_seed={perm_seed_str}"
                    if harvest.get("trust_tier"): extra += f" tier={harvest['trust_tier']}"
                    if kissat_ms is not None: extra += f" kissat_ms={kissat_ms}"
                    if synsat_s is not None: extra += f" synsat_s={synsat_s}"
                    print(f"  {sol:<18} {st:<10} wall={wall:7.3f}s rc={rc} {extra} (cum {time.perf_counter()-wall0:.1f}s)", flush=True)
                    if not args.median_under_s: break
                    if st not in ("SAT", "UNSAT"): break
                    if wall >= args.median_under_s: break
        finally:
            try: tmp_cnf.unlink()
            except FileNotFoundError: pass
            for _pp, _pi in perm_files.values():
                try: _pp.unlink()
                except FileNotFoundError: pass
    fout.close()
    # --- opt-in post-sentinel (existing pre-sentinel behaviour unchanged) ---
    post_sentinel_note = ""
    post_exit = 0
    if args.post_sentinel:
        try:
            pmed, ptimes, _pcnf = run_sentinel(Path(args.synsat), work)
            pdrift = (pmed - SENTINEL_BASELINE_S) / SENTINEL_BASELINE_S
            pruns = ", ".join(f"{t:.3f}" for t in ptimes)
            post_sentinel_note = (f"median={pmed:.3f}s runs=[{pruns}] baseline={SENTINEL_BASELINE_S}s "
                                  f"drift={pdrift:+.1%} (after campaign)")
            if abs(pdrift) > SENTINEL_DRIFT_TOLERANCE:
                post_sentinel_note += " DRIFT-ABORT"
                post_exit = 3
                print(f"POST-SENTINEL ABORT: {post_sentinel_note}; walls in this campaign are suspect.",
                      file=sys.stderr, flush=True)
            else:
                print(f"post-sentinel PASS {post_sentinel_note}", flush=True)
        except SentinelAbort as e:
            post_sentinel_note = f"ABORT {e} (after campaign)"
            post_exit = 3
            print(f"POST-SENTINEL ABORT: {e}; walls in this campaign are suspect.",
                  file=sys.stderr, flush=True)
    if not args.no_summary:
        summarize(csv_path, work / "summary.md", global_limit,
                  sentinel_note=sentinel_note, post_sentinel_note=post_sentinel_note)
    print(f"\nDONE wall={time.perf_counter()-wall0:.1f}s results={csv_path} summary={work/'summary.md'} notes={notes_path}", flush=True)
    if not args.no_summary: print((work/"summary.md").read_text(encoding="utf-8"))
    return post_exit

if __name__ == "__main__":
    sys.exit(main())
