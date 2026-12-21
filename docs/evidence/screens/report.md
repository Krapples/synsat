# Timed screens — sequential report (HEAD 76f7bda)

Date: 2026-12-11. Runner: `screens\runner.py` (one cell per invocation, sequential).
Logs: `screens\logs\<cell>.stdout.txt` / `.stderr.txt`; machine rows: `screens\results.jsonl`.

## Setup / preconditions

- Repo HEAD: `76f7bda847f68f265c57da9da863afa4dc38003b` (re-verified at start).
- Binary: `C:\Users\Carson\Downloads\synsat\build\synsat.exe`, size **1,014,784 B**,
  mtime **2026-12-11T07:00:27.13 local**. `--version` prints
  `synsat version 1.0.0 git 25804c55f6983fe6dab5ad4eef591724987f5e73 build Release`.
  **Discrepancy noted:** the version-string git hash (25804c5…) ≠ repo HEAD (76f7bda…).
  No rebuild was performed (per instructions), so binary↔HEAD correspondence rests on
  the task's "rebuilt at Wave 60" statement plus behavioral evidence: the SDP plain
  cell (4-P3-A0) reproduces anatcmp's plain counters *exactly* (864,751,670 props /
  1,237,248 decisions at 200k conflicts — see below). Confidence: medium-high that the
  plain path tested is the intended one; the stale version string should be checked by
  whoever owns the build.
- Precheck (before cell 1, at the start of every cell in the runner, and after the last
  cell): `tasklist` scan for synsat/kissat/cmake/ninja/cl/clang/msbuild — **none found
  at any check; no BLOCKED-BUSY**. Harness python (the runner itself) excluded per spec.
  Debate agents were stated to be reading files (light). No material CPU contention is
  suspected: SDP A0 counters are bit-identical to the anatcmp run and its wall is within
  +3.2% of that run's (59.64 s vs 57.81 s), consistent with ordinary machine variance.
- Env: runner strips **all** `SYNSAT_*` from the child env and asserts
  `SYNSAT_DWARF_EXACT` / `SYNSAT_DWARF_CHEAP_FIRST` are unset (dwarf legacy default at
  HEAD, per task; recorded `false/false` in every results row).
- Instances decompressed (lzma) from `tools\frozen30\*.xz` into `screens\instances\`:
  - `5faba478…-schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2.sanitized.cnf` (27,908,912 B,
    sha256[:16] `10b750580edcbcc7`)
  - `37fa67bd…-SDP_106_15_2616.sanitized.cnf` (1,306,345 B, sha256[:16] `963d927756577512`)
  Both hashes match the pre-existing `anatcmp\instances\` copies exactly.
- Model: `%LOCALAPPDATA%\Temp\opencode\anatcmp\kissat-model-schooltt.txt` (499,738 B);
  solver confirms `c initial-phases=… vars=70581 pos=2140 neg=68441 declared=70581`.
- Flags verified against `--help` first: `--binary-strengthen-budget N` exists with
  exactly that spelling (also `--vivify`, `--inprocess-anytime`, `--initial-phases`,
  `--no-modes`, `--conflicts`, `--time-limit`). No renaming was needed.
- **One addition to every cell argv:** `--stats-json` alongside the specified `--stats`.
  It is observability-only (implies `--stats`, emits one JSON line to stderr at exit);
  needed because `dwarf_scans` is JSON-only (`cdcl\main.cpp:2735`) and both the P3 and
  P4 specs prescribe JSON metrics. No solver flag was otherwise added/removed.
- External kill: 150 s (= 120 + 30) on every cell. The SDP cells carry no
  `--time-limit` (conflict-capped by design), so 150 s was the safety bound there too.
  **No run was killed** (no TIMEOUT-KILLED anywhere).
- Cell 6 (P4-A0) was **not rerun**: reused cell 4 (P3-A0) numbers, identical config
  (plain SDP `--conflicts 200000`), as instructed.
- Single run per arm (task design). The P3 spec asked for median-of-3; counters at
  fixed conflicts are deterministic (seedless), and every gate margin below is large,
  but wall ratios are single-sample. Flagged where relevant.

## Per-cell results

Wall = solver `elapsed_s` (external wall agrees within 0.15 s on every cell; external
values in `results.jsonl`). props/conf and dec/conf are n/a at 0 conflicts (cells 1, 3).

| # | Cell | Verdict (exit) | Wall s | Conflicts | props/conf | dec/conf |
|---|------|----------------|--------|-----------|------------|----------|
| 1 | PERFECT-NOMODES schooltt | **SATISFIABLE (10)** | **0.35** | 0 | n/a (21,456 props total) | n/a (49,125 dec total) |
| 2 | BASE-NOMODES schooltt | UNKNOWN (0) @120 s cap | 120.02 | 1,150,223 | 263.10 | 87.62 |
| 3 | PERFECT-MODES schooltt | **SATISFIABLE (10)** | **0.54** | 0 | n/a (21,456 total) | n/a (49,125 total) |
| 4 | P3-A0 SDP plain | UNKNOWN (0) @200k cap | 59.64 | 200,000 | 4,323.76 | 6.186 |
| 5 | P3-A1 SDP `--binary-strengthen-budget 1024` | UNKNOWN (0) @200k cap | 70.50 | 200,000 | 4,523.96 | 6.781 |
| 6 | P4-A0 (= cell 4 reused) | UNKNOWN (0) @200k cap | 59.64 | 200,000 | 4,323.76 | 6.186 |
| 7 | P4-A1 SDP `--vivify` | UNKNOWN (0) @200k cap | 105.85 | 200,000 | 4,921.31 | 7.007 |
| 8 | P4-A2 SDP `--vivify --inprocess-anytime` | UNKNOWN (0) @200k cap | 109.19 | 200,000 | 5,154.49 | 7.312 |

Cross-check: cell 4 counters (864,751,670 props; 1,237,248 dec; 17,126 restarts) are
exactly those in `anatcmp\report.md:79` for synsat-plain SDP — deterministic
reproducibility confirmed, no trajectory contamination between cells.

## Gate 1 — Perfect-phase (fleet2-phase spec, §2 bands + interpretation matrix)

Pre-registered bands: **FAST** = SAT ≤ 30 s; **SOLVES** = SAT in (30, 120] s;
**TIMEOUT** = UNKNOWN at cap.

- **Cell 1 PERFECT-NOMODES: FAST** — SAT in 0.35 s, 0 conflicts (guided straight down
  the model: 49,125 decisions, 21,456 props, mode switches 0).
- **Cell 2 BASE-NOMODES: TIMEOUT** — UNKNOWN at the 120 s cap (1,150,223 conflicts).
- **Cell 3 PERFECT-MODES (secondary): FAST** — SAT in 0.54 s with counters identical
  to cell 1 (solved before any conflict, so modes never engage: switches 0, rephases 0).
  Against the panel's modes-on BASE UNKNOWN@120 this is the same FAST-vs-TIMEOUT pair.

**Interpretation-matrix outcome:** the spec's first rule fires verbatim —
"PERFECT-NOMODES FAST/SOLVES while BASE-NOMODES TIMEOUT → initial phase guidance is
the load-bearing gap for schooltt: with correct signs synsat's own ordering/learning
suffices. Invest in phase machinery…". The "solves only with modes on/off" interaction
case does **not** apply (it solves in both, identically). Margin is not borderline
(0.35 s vs >120 s, 0 conflicts), so the spec's ">100 s SOLVES → repeat once" caveat is
moot. NEGATED control was not in the assigned cell set (spec marks it optional) — the
FAST result is an oracle-phase existence proof; per the spec's own caveat it proves
phases *would* help, not that a production phase source exists. Confidence: high.

## Gate 2 — P3 Stage 0 binary-strengthen screen (fleet2-p3 spec §3.2–3.3)

Spec thresholds (exact): **KILL** the whole lever if A1 wall > 1.02×A0 **or**
A1 removals/conflict − A0 < 0.20. **Proceed** only if A1 wall ≤ 0.98×A0, or
(wall within ±2% **and** removals/conf gain ≥ 1.0).

Measured (A0 = cell 4, A1 = cell 5, both exactly 200,000 conflicts):

| Metric | A0 | A1 | Δ / ratio |
|--------|----|----|-----------|
| Wall s | 59.64 | 70.50 | **×1.182** |
| learned_literals_removed/conf | 51.4495 | 51.1690 | **−0.2806** |
| learned_before_min/conf | 129.52 | 131.96 | +2.44 |
| learned_shrunk/conf | 0 | 0 | 0 |
| dwarf_scans/conf | 3,430.66 | 3,696.53 | ×1.077 |
| props/conf | 4,323.76 | 4,523.96 | +4.6% |
| dec/conf | 6.186 | 6.781 | +9.6% |

**Both KILL triggers fire independently**: wall ×1.182 > ×1.02, and removals/conf gain
−0.28 < 0.20. Neither "proceed" path is met. The task brief's looser summary
(gain ≥ 0.20 **and** wall ≤ ~1.10) also fails on both terms (−0.28; ×1.18).

**Reading: P3 Stage 0 = KILL whole lever. Do not implement ternary strengthening.**
Binary strengthening at budget 1024 finds no net removals on SDP_106 (its home-profile
instance per the spec) and pays +18% wall; the trajectory also degrades (restarts
20,063 vs 17,126; mode switches 9 vs 8).

Counter-availability note (task asked for the removed split "if counters allow"):
the stats JSON has **no separate binary-strengthened-literals counter** —
`minimized_literals` ≡ `learned_literals_removed` in every row, and
`strengthened_clauses` (the inprocess counter) is 0 in both arms. So the
removals/conf difference above is the spec's own prescribed metric ("A1−A0 ≈ binary
removals until trajectory divergence", §3.2), with the spec's pre-registered caveat
that searches diverge after the first differently-strengthened clause. The total
removed count is deterministic at fixed conflicts, so the −0.28 mechanism reading is
not a wall-clock artifact. Single-run caveat applies to the wall ratio only; the
×1.18 margin is far outside plausible run-to-run noise for this deterministic binary.

## Gate 3 — P4 Step 0 vivify screen (fleet2-p4 spec §7)

Baselines: A0 = cell 6 (= cell 4): props/conf 4,323.76, dec/conf 6.186, wall/conf
298.19 µs. Spec Step-0 rulings and the Step-1 GO/KILL bars (props/conf −15% or better,
wall/conf ≤1.05×, dec/conf ≤+10%, vivified_literals>0 = GO; KILL on props improvement
<5%, wall/conf >1.15×, vivified≈0, verdict flip, or mean literals removed/check <1.0)
were both applied, as the task asked for the spec's exact ruling.

**Cell 7 (P4-A1, `--vivify`): vivify is active but counterproductive.**
17 rounds; 212,696 checks; 11,896 vivified clauses; **254,317 vivified literals**
(1.196/check — passes the <1.0/check size kill sub-criterion); 87,854,728 inprocess
props (439.27/conf, +10.2% of total props). But vs A0:

- props/conf **+13.8%** (4,921.31) — improvement −13.8%, not even the −5% thin band;
  search-only props/conf (total − inprocess) is still **+3.7%** worse (4,482.04),
  so this is not merely accounting overhead — vivified clauses hurt the search itself.
- wall/conf **×1.775** (529.23 µs) — far past the ×1.15 kill, past ×1.05 GO.
- dec/conf **+13.3%** (7.007) — past the +10% GO bound.

Step-0 ruling: not "checks≈0" (active), not "active-but-thin −5…15%" (props went the
wrong way), not "A1≈A0". **Step-1 bars applied to A1: KILL** (props improvement <5%
and wall >1.15× both trigger; GO fails on all three quantitative terms).

**Cell 8 (P4-A2, `--vivify --inprocess-anytime`; spec's Step-0 "A3"): also KILL.**
18 rounds (vs 17 — anytime cadence changed almost nothing), 211,255 checks,
213,730 vivified literals (1.012/check), 94,803,434 inprocess props. Vs A0:
props/conf **+19.2%**, wall/conf **×1.831**, dec/conf **+18.2%**; search-only
props/conf +8.3%. The cadence-starved hypothesis is rejected: A3 is active at
essentially the same cadence as A1 and performs worse, satisfying the spec's
"KILL if A3 also flat" (here worse than flat).

**Reading: P4 Step 0 = KILL the scoped-vivify direction on SDP_106.** Stock vivify
fires (254k literals) but costs +78% wall and *increases* both total and search-only
props/conflict. The task summary's formulation agrees: vivified_literals>0 holds, but
props improvement is <5% (it is −13.8%) and wall/conflict >1.15× ⇒ KILL. Confidence:
high on counters (deterministic); wall single-sample but ×1.78 vs ×1.15 bar is not
marginal. Note the spec's scope guards (mrpp/schooltt smaller caps) were not in the
assigned cell set; this KILL is an SDP_106 screen reading, per spec §7 Step 0 design.

## Summary of gate readings

| Gate | Reading |
|------|---------|
| Perfect-phase | **FAST (0.35 s) vs TIMEOUT** → phases are the load-bearing gap for schooltt; invest case per spec matrix (oracle caveat stands) |
| P3 Stage 0 (binary strengthen) | **KILL** — wall ×1.182 (>1.02), removals/conf gain −0.28 (<0.20); both spec triggers, and fails the brief's looser bar too. No ternary build. |
| P4 Step 0 (vivify / vivify+anytime) | **KILL** — vivify active (254,317 literals; 1.20/check) but props/conf +13.8%, wall/conf ×1.78, dec/conf +13.3%; anytime variant worse (+19.2%, ×1.83), cadence hypothesis rejected. |

## Unresolved / caveats

1. `--version` git hash (25804c5…) ≠ HEAD (76f7bda…): version string presumably not
   refreshed by the Wave 60 rebuild, or the binary predates HEAD. Counter-exact
   reproduction of anatcmp's plain SDP run mitigates, but binary↔HEAD identity was
   not independently provable without a (forbidden) rebuild.
2. Single run per arm (no median-of-3): wall ratios are single samples; all gate
   outcomes rest on margins (×1.18 vs 1.02 bar; ×1.78 vs 1.15 bar; 0.35 s vs 120 s)
   that dwarfs that uncertainty. Mechanism counters (removals/conf, vivify counts)
   are deterministic at fixed conflicts.
3. P3 has no separate binary-removal counter in existing stats; the spec's total-
   removed difference was used, trajectory caveat included.
4. NEGATED phase control and P4 guard instances (mrpp/schooltt vivify) were outside
   the assigned cell set and were not run.
5. All SDP verdicts UNKNOWN at exactly 200,000 conflicts as expected at cap; no
   verdict flips in any cell.

## Artifacts

- `screens\report.md` (this file)
- `screens\results.jsonl` — one row per executed cell (argv, exit, verdict, external
  wall, full `--stats-json` object, derived per-conflict values)
- `screens\logs\1-PERFECT-NOMODES.*` … `8-P4-A2.*` — stdout/stderr per cell
  (cell 6 has no log; it reuses cell 4)
- `screens\instances\` — decompressed frozen30 CNFs (hash-verified vs anatcmp copies)
- `screens\runner.py` — the sequential single-cell runner used
