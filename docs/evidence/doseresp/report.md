# Timed dose-response experiment: initial-phase fidelity vs. solve outcome (schooltt)

Sequential single-process cells, plain CDCL, `--no-modes`, seeded only via
`--initial-phases`. Question: how much phase correctness (agreement with a
known satisfying assignment) does synsat need before seeded phases help at
all, measured on an instance that is otherwise UNKNOWN@120s?

## Setup / provenance

- Repo HEAD: `b8455ce1f6942d4e9053177208a66d6f61aa6e6b` (short `b8455ce`).
  No repo edits, no rebuilds.
- Binary: `C:\Users\Carson\Downloads\synsat\build\synsat.exe`,
  size 1,014,784 B, mtime 2026-12-11T07:00:27.128574-07:00,
  sha256 `9bd10953b06c8c686a4119baefad402e755bd0f2ca7c1eecd867e62508e3045a`
  (Wave-60 build; Wave 61 docs-only, code-identical for plain search).
- Instance: `tools/frozen30/5faba478cb08194407b5ec957ab08599-schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2.sanitized.cnf.xz`
  decompressed to `%LOCALAPPDATA%\Temp\opencode\doseresp\instances\schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2.sanitized.cnf`.
  Decompressed size 27,908,912 B, sha256
  `10b750580edcbcc7e126cec49d9278ed27d661f2199bf0fe7cbd7f4706b793c5` —
  **exact match** with `tools/frozen30/manifest.json` `sha256_decompressed`
  (expected SAT; 70,581 vars / 1,424,854 clauses).
- Source phases: captured Kissat model
  `%LOCALAPPDATA%\Temp\opencode\anatcmp\kissat-model-schooltt.txt`,
  sha256 `e7c38856538ab891dc712b1957fb21e92264ba3b9a0a55cabd8218801a736084`,
  70,581 variables (pos 2,140 / neg 68,441), vars 1..70581 exactly once.
- Reference BASE-NOMODES (supplied, **not rerun** per instructions):
  UNKNOWN@120s, 1,150,223 conflicts, dec/conf 87.62.

## Phase-file generation (documented, deterministic)

Generator: `%LOCALAPPDATA%\Temp\opencode\doseresp\generate_phases.py`;
outputs in `...\doseresp\phases\` (+ `phases/manifest.json` with SHA-256s).

- `correct100.txt`: byte-exact copy of the Kissat model (positive control).
- `correct90_mask{1,2,3}_seed{1,2,3}.txt`: flip exactly
  `floor(0.10*N + 0.5) = 7,058` distinct variables →
  realised agreement 63,523/70,581 = 0.900001.
- `correct70_*`: flip `floor(0.30*N + 0.5) = 21,174` → agreement 0.700004.
- `correct50_*`: flip `floor(0.50*N + 0.5) = 35,291` → agreement 0.499993.
- `correct0_negated.txt`: flip all 70,581 → agreement 0.000000.

Selection: `random.Random(seed).sample(vars_in_model_order, n_flip)`,
seeds 1, 2, 3 for masks 1, 2, 3 at every flipped level. Original per-line
token grouping and CRLF endings preserved. Every output was re-parsed and
its agreement fraction verified by the generator and independently
re-counted (all match the figures above). The model is heavily
negative-polarity (97.0% of vars negative), so "agreement" is dominated by
negative vars; see Limitations.

## Cell protocol

Order (as prescribed): correct100 first, then 90/70/50 masks 1–3, negated last.

```
synsat.exe --no-modes --initial-phases <phasefile> --time-limit 120 --stats --stats-json <schooltt.cnf>
```

- Precheck before **every** cell (exact process names
  `synsat.exe/kissat.exe/cmake.exe/cl.exe` via Win32_Process): all 11
  prechecks and postchecks empty — no BLOCKED-BUSY, no contention from any
  solver/build process. Cells ran strictly sequentially, one at a time.
- Child environment: all `SYNSAT_*` and `DWARF_*` keys scrubbed; asserted no
  `DWARF_*` remained (legacy dwarf default). The parent environment in fact
  contained no such keys (`scrubbed_env_keys: []` on every record).
- External kill at cap+30s (150s): never triggered. Every timeout cell
  exited via synsat's own 120s limit at wall ≈120.06s; exit code 0 (UNKNOWN).
  The SAT cell exited 10 (SATISFIABLE).
- Every cell's stderr contains synsat's `c initial-phases=... vars=70581`
  consumption line and a parseable stats JSON (`stats_found: true` ×11);
  mask-to-mask trajectory differences confirm the differing files were
  actually consumed, not ignored.

## Results

Bands (predeclared): FAST ≤30s / SOLVES ≤120s / TIMEOUT.
dec/conf and props/conf are undefined (n/a, division by zero conflicts) for
the 0-conflict control cell.

| Level | Cell | Verdict | Wall (s) | Conflicts | dec/conf | props/conf | Band |
|---|---|---|---|---|---|---|---|
| 100% | correct100 | SATISFIABLE | 0.321 | 0 | n/a | n/a | FAST |
| 90% | mask1 (seed1) | UNKNOWN | 120.062 | 1,298,932 | 99.17 | 216.0 | TIMEOUT |
| 90% | mask2 (seed2) | UNKNOWN | 120.063 | 1,030,084 | 101.32 | 295.0 | TIMEOUT |
| 90% | mask3 (seed3) | UNKNOWN | 120.084 | 943,830 | 131.42 | 280.8 | TIMEOUT |
| 70% | mask1 (seed1) | UNKNOWN | 120.058 | 1,144,206 | 93.41 | 217.5 | TIMEOUT |
| 70% | mask2 (seed2) | UNKNOWN | 120.086 | 1,173,611 | 97.16 | 229.9 | TIMEOUT |
| 70% | mask3 (seed3) | UNKNOWN | 120.065 | 1,147,691 | 111.64 | 267.1 | TIMEOUT |
| 50% | mask1 (seed1) | UNKNOWN | 120.062 | 1,259,464 | 90.45 | 230.3 | TIMEOUT |
| 50% | mask2 (seed2) | UNKNOWN | 120.061 | 1,057,726 | 134.73 | 313.0 | TIMEOUT |
| 50% | mask3 (seed3) | UNKNOWN | 120.065 | 1,225,547 | 95.76 | 221.5 | TIMEOUT |
| 0% | negated | UNKNOWN | 120.067 | 994,924 | 95.10 | 217.3 | TIMEOUT |
| — | BASE-NOMODES (reference, not rerun) | UNKNOWN@120 | 120 | 1,150,223 | 87.62 | — | TIMEOUT |

Per-level summary (medians):

| Level | Solve rate @120s | Median wall | Median conflicts | Median dec/conf | Median props/conf |
|---|---|---|---|---|---|
| 100% | 1/1 | 0.321s | 0 | n/a | n/a |
| 90% | 0/3 | 120.063s | 1,030,084 | 101.32 | 280.8 |
| 70% | 0/3 | 120.065s | 1,147,691 | 97.16 | 229.9 |
| 50% | 0/3 | 120.062s | 1,225,547 | 95.76 | 230.3 |
| 0% (negated) | 0/1 | 120.067s | 994,924 | 95.10 | 217.3 |

Control sanity: correct100 solved with **0 conflicts, 0 restarts, 0 learnt
clauses, 49,125 decisions, 21,456 propagations** in 0.321s wall — the
positive control behaves exactly as expected for exact model phases.
Raw records: `logs/results.jsonl`; per-cell `logs/<label>.stdout.txt` /
`logs/<label>.stderr.txt`.

## Interpretation

### (a) Graceful degradation or cliff-edge? — Cliff-edge, between 100% and 90%.

There is no dose-response gradient at all below 100%. Solve rate drops from
1/1 at 100% to 0/3 at 90%, 0/3 at 70%, 0/3 at 50%, 0/1 at 0%, and every
flipped level produces statistically indistinguishable trajectories:
median conflicts 1.03M–1.23M at the 120s cap, medians non-monotonic in dose
(90% median conflicts is the *lowest* flipped median), all dec/conf in
90.4–134.7. A 50%-correct file, a 90%-correct file and the fully negated
model are the same experiment outcome. Guidance does not degrade
gracefully; it is all-or-nothing at this dose resolution.

Mechanism (grounded in source, `cdcl/synsat.cpp`): `--initial-phases` only
*seeds* `saved_phase_` at variable allocation (`synsat.cpp:230-234`);
decisions read `saved_phase_` (`synsat.cpp:3618`), and `cancel_until`
**overwrites `saved_phase_` with the last-assigned polarity on every
backtrack** (`synsat.cpp:1731-1744`). Stats confirm no periodic rephase in
these cells (`rephases: 0`, `mode_switches: 0` on all 11). So the oracle
seed survives only until a variable is assigned and backtracked over. At
100% there are zero backtracks (0 conflicts) — the seed is never touched
and the solver walks straight down the model. With ≥7,058 wrong phases,
wrong decisions conflict almost immediately; backtracking then overwrites
the seeded phases along forced trails with the search's own (wrong-region)
polarities, and later decisions re-read those corrupted saved phases.
After ~1M conflicts the initial file's information is gone, replaced by
self-referential phase saving indistinguishable from the unguided run —
except the early trajectory was perturbed into a possibly worse basin
(see (b)). The seed is a one-shot, self-erasing hint, not persistent
guidance; partial correctness buys only a slightly different wrong start.

### (b) At what correctness does seeding stop helping vs. BASE-NOMODES (dec/conf 87.62)?

At or before 90% — i.e. somewhere in (90%, 100%]; this grid cannot
localise it further (a 95% / 97.5% / 99% probe would be needed; 99% still
means ~706 flipped vars). At 90% seeding has already crossed from
"instant solve" to **measurably worse than no seeding**:

- Every one of the 10 flipped cells has dec/conf (90.4–134.7) **above**
  the BASE-NOMODES 87.62; per-level medians are 101.3 (90%), 97.2 (70%),
  95.8 (50%), 95.1 (negated) vs. 87.62 baseline. By the trajectory metric
  the task predeclares, corrupted phases do not merely fail to help —
  they deepen the decision stacks per conflict relative to unguided
  search (more decisions burned per conflict).
- Conflicts-at-cap are *not* evidence of progress (they measure
  throughput in 120s). Flipped medians (1.03–1.23M) bracket the base
  1,150,223 with no dose ordering, consistent with "same thrash,
  reshuffled", not with partial approach to a solution.

So the helping region is a narrow spike at (near-)exact fidelity. 90%
global agreement — which sounds high — is already on the flat,
no-benefit side of the cliff.

### (c) Is the phase-choice bottleneck confirmed, at what fidelity — and could a realistic heuristic reach it?

Confirmed, in its strongest form: with branching order, restarts,
learning and clause management held fixed (plain `--no-modes`), swapping
only initial polarities moves the instance from UNKNOWN@120s /
~1.15M conflicts to SAT in 0.32s / 0 conflicts. Nothing about variable
*ordering* needs to change; the solver's own order plus exact polarities
is a perfect decision path (49,125 decisions, all consistent). Polarity
choice along the traversed order is the binding constraint.

But the fidelity bar is essentially oracle-grade: >90% global agreement
(nominal; decision-weighted agreement was not instrumented — see
Limitations), plausibly far above 90%, because the seed is erased by the
first backtracks (mechanism in (a)). A realistic phase heuristic —
Kissat-style target phases, best-phase saving, or a rephase schedule
(B/W/I/O rotations) — derives its phases from the search's **own**
trails. On this instance the unguided trajectory never gets near a
satisfying trail (94M–143M decisions, ~1.1M conflicts, dec/conf worse
than base even when handed 90% of the true model), so self-derived
phases have no source of near-model information to amplify: a target/
best/rephase cycle would operate at best like the 50% cell (reshuffled
polarities, no measurable trajectory improvement), because the
information a near-exact seed would need is precisely the solution the
search cannot find. (The codebase's target/best machinery,
`synsat.cpp:2036-2070`, is in any case inactive in `--no-modes`:
`rephases: 0` throughout.)

Caveat against over-reading: Kissat itself solves schooltt in ~10.7s
(manifest `kissat_ref_s`), so the instance is not hard for a full
portfolio solver. This experiment isolates *phase seeding alone* inside
plain CDCL: it shows phase fidelity is a sufficient lever (exact →
trivial solve) but that no phase-only heuristic plausibly reaches the
required fidelity here — reaching it would mean the heuristic had
effectively found a (near-)model itself (local search, probing-to-model,
etc.), at which point phase seeding is downstream of solving, not a
substitute for it. What the dose curve rules out is the middle ground:
"mostly-correct phases help a lot" is false on this instance at every
dose tested ≤90%.

## Limitations / unresolved

- Single instance (schooltt, SAT). Threshold location (90–100%) and the
  cliff shape may differ on other families; schooltt's encoding (many
  small exactly-one groups, 97% negative model vars) may be unusually
  brittle to random flips.
- Nominal agreement is global over all 70,581 vars, not weighted by
  decision criticality. Wrong flips on never-decided (unit-implied) vars
  are harmless; the effective dose on the 49,125 decision vars of the
  clean run is unmeasured. The true critical-fidelity threshold could be
  lower (if most of the 7,058 flips at 90% hit irrelevant vars, the
  decision-weighted dose that broke it is smaller than 10%) — that would
  make the cliff sharper, not shallower.
- Coarse dose grid: nothing between 90% and 100%. Locating the cliff
  needs 99% / 97.5% / 95% / 92.5% probes (and/or decision-weighted flips).
- BASE-NOMODES is the supplied screens-worker reference, not rerun here
  (per instructions); dec/conf comparisons inherit any machine-state
  differences of that measurement. Within-experiment comparisons
  (100% vs. flipped) are same-session and unaffected.
- Conflicts-at-cap conflate throughput with progress; used here only as
  a trajectory descriptor alongside dec/conf, not as a closeness measure.

## Anomalies / corrections

- None in solver behaviour (no UNSAT, no crashes, no external kills, no
  orphan processes; postchecks empty throughout).
- Bookkeeping: the first record's band was initially misclassified
  TIMEOUT because synsat's verdict token is `SATISFIABLE`, not `SAT`;
  `run_cell.py` band logic was fixed and the record corrected to FAST
  (noted in `logs/results.jsonl` as `band_correction`). No cell was rerun
  for this.

## Timing / contention

- Total solver wall (sum of cell walls): **1,200.994s** (~20.0 min).
- Cell span (first cell start → last cell finish): 2026-12-11T07:15:12.83-07:00
  → 07:36:03.28-07:00 = 1,250.4s, including per-cell precheck/spawn overhead.
- Contention: precheck and postcheck found no synsat/kissat/cmake/cl
  processes at any point; cells ran strictly sequentially → **no runner
  contention**. Other unrelated desktop processes existed on the machine
  (not measured, normal for this workstation); since 10 of 11 cells are
  bound by synsat's internal 120s limit, any such load would show up only
  as conflicts-throughput variance (mask spread 0.94M–1.30M), not as a
  verdict risk. No BLOCKED-BUSY events.

## Artifacts

- `%LOCALAPPDATA%\Temp\opencode\doseresp\report.md` (this file)
- `%LOCALAPPDATA%\Temp\opencode\doseresp\logs\results.jsonl` (11 records)
- `%LOCALAPPDATA%\Temp\opencode\doseresp\logs\<label>.stdout.txt/.stderr.txt`
- `%LOCALAPPDATA%\Temp\opencode\doseresp\generate_phases.py`, `run_cell.py`
- `%LOCALAPPDATA%\Temp\opencode\doseresp\phases\` (11 phase files + `manifest.json`)
- `%LOCALAPPDATA%\Temp\opencode\doseresp\instances\schooltt-....cnf` (decompressed, SHA-verified)
