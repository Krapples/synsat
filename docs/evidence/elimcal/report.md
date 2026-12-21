# Timed ELIM calibration (sequential, interleaved arms) — SDP_106 + schooltt

Date: 2026-12-11 (local, -07:00, cells 07:39–07:45)
Binary: `C:\Users\Carson\Downloads\synsat\build\synsat.exe`
SHA-256: `9bd10953b06c8c686a4119baefad402e755bd0f2ca7c1eecd867e62508e3045a` (1,014,784 bytes; re-hashed after all cells, unchanged)

No repo edits, no rebuilds. All artefacts under `%LOCALAPPDATA%\Temp\opencode\elimcal\` (`report.md`, `results.jsonl`, `summary.json`, `meta.json`, `sentinel_log.jsonl`, `block_attempts.jsonl`, `runner.py`, `analyze.py`, `logs\`).

## 0. Calibration credibility (read first, per predeclared reading)

**Verdict: walls CREDIBLE (not INCONCLUSIVE).** Plain-arm wall CV across repeats is well under the 25% threshold, sentinel behaviour is stable apart from one pre-block spike that the gate handled before any cell ran, and every cell spawned on a verified-quiet machine.

- SDP_106 PLAIN at `--conflicts 30000`, x3 repeats: walls **9.270 s, 10.495 s, 8.151 s** → median 9.270 s.
  - Sample CV = **12.6%**; population CV = 10.3%. Wall/conflict CV is identical (all three hit exactly 30,000 conflicts): median **309.0 µs/conf** — close to the previously reported idle plain rate (289–298 µs/conf) and far from the contention artefact (~857 µs/conf), consistent with an idle machine.
  - Counters are bit-identical across repeats per arm (deterministic trajectory); only wall varies. So wall noise is timing noise, not trajectory divergence.
- Sentinel (see §3): baseline median 0.0187 s (n=7). In-block sentinels: pre/post 30k = 0.94x / 2.54x median; pre-200k first try 4.54x → **gate waited and retried before any 200k cell** (retry 1.88x, pass); post-200k 1.04x; pre/post schooltt 1.13x / 0.99x. No post-block sentinel exceeded 3x, so no block restart was triggered. The 2.54x post-30k value is below the 3x rule but is recorded as the largest in-block sentinel ratio.
- Machine-quiet: **all 15 cells `machine_quiet=true` at spawn, initial offender list empty, precheck wait 0.0 s** (see §2).

Confidence: high for counters (exact-repeat determinism); medium-high for 30k walls (n=3/arm, CV 12.6%); medium for 200k walls (n=1/arm and a censoring asymmetry, §5.2).

## 1. Binary / repo state

- At task start `git log` showed HEAD `5109ad7` (Wave 62) on `b8455ce` (Wave 61), clean tree.
- By setup (07:39) HEAD had advanced to `2f20c34` (Wave 63, evidence ledger) — committed by another session during this task, not by this runner. Working tree clean at setup and at finish.
- `git diff --name-only 76f7bda..HEAD` (Wave 60 → HEAD) = only `docs/EVIDENCE.md` and `tools/satcomp_bench.py`. So solver code is the Wave 60 tree, consistent with the task premise ("code = Wave 60 tree, docs/python-only changes since"). Binary SHA above was identical at start, at setup, and after all cells.
- Default invocation is plain CDCL: `--print-config` (no flags) gives `strategy=cdcl`, `competitive=false`, `inprocess=off`. Arms therefore need no `--strategy` flag.

## 2. Protocol

- **Flags verified via `--help` before any cell, exact spelling:** `--eliminate` and `--subsume` (also `--conflicts N`, `--stats-json`, `--no-progress`). `--print-config` confirms: ELIM → `inprocess=on, inprocess_eliminate=true`, all other inprocess flags false; ELIMSUB → additionally `inprocess_subsume=true`.
- **Arms:** PLAIN = (no flags); ELIM = `--eliminate`; ELIMSUB = `--eliminate --subsume`. All cells add `--conflicts N --stats-json --no-progress <cnf>`.
- **Interleave / rotation (arms rotate per repeat):**
  - SDP_106 @30k, repeats r0/r1/r2: `PLAIN, ELIM, ELIMSUB` / `ELIM, ELIMSUB, PLAIN` / `ELIMSUB, PLAIN, ELIM`.
  - SDP_106 @200k x1: `PLAIN, ELIM, ELIMSUB`.
  - schooltt @20k x1: `ELIMSUB, PLAIN, ELIM`.
- **Precheck before every cell (and sentinel):** `tasklist` scan for `synsat.exe|kissat.exe|cmake.exe|cl.exe`; poll up to 60 s until none. Recorded per cell in `results.jsonl` (`machine_quiet`, `precheck_offenders_initial`, `precheck_wait_s`). Result: **15/15 quiet at spawn, 0 initial offenders, 0.0 s wait on every cell.**
- **Env scrub:** child env removes all `SYNSAT_*` and `DWARF_*`; asserted after scrub. Parent env at spawn had **no `SYNSAT_*` and no `DWARF_*`** keys for any cell (`env_scrubbed_synsat_parent=[]`, `dwarf_parent_present=[]`, `dwarf_child_present=[]` in every record).
- **External kill cap+60s:** internal cap 120 s (≤30k conflicts) / 300 s (200k) → external kill 180 s / 360 s via subprocess timeout. **No cell timed out.**
- **Sentinel:** tiny planted SAT CNF (2,000 vars, 22,000 clauses: unit + implication chain forcing all-true + 20,000 random positive triples; SHA-256 `e0bc3dd020c852b637be5a4d98beb868d4f9b0726e1c054da658b4c64386f248`), exit 10. Baseline = 7 runs before SDP_30k: walls 0.0376, 0.0187, 0.0185, 0.0183, 0.0193, 0.0204, 0.0182 s → **median 0.0187 s**. One sentinel run before and after each instance block (30k block, 200k block, schooltt block), i.e. also between SDP and schooltt. Rule implemented: pre-block sentinel >3x median → wait 5 s and retry (block start restarted) up to 3 retries; post-block sentinel >3x → flag and re-run that block once as a new attempt. Only the pre-200k sentinel ever exceeded 3x (4.54x, before any 200k cell); its retry passed (1.88x), so no cells were run in a flagged epoch and no block was re-run.
- **Instances** decompressed from `tools/frozen30` to `instances\`, SHA-256 verified against `manifest.json` (xz and decompressed):
  - SDP_106: `37fa67bd34cc613f3fc6954cdee943c1-SDP_106_15_2616.sanitized.cnf.xz`, decompressed SHA `963d927756577512429473068fe0a0153d24ea255c4577b05ccf4a5d6a0750f5`, 1,306,345 B, 52,675 vars / 78,594 clauses (manifest).
  - schooltt: `5faba478cb08194407b5ec957ab08599-schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2.sanitized.cnf.xz`, decompressed SHA `10b750580edcbcc7e126cec49d9278ed27d661f2199bf0fe7cbd7f4706b793c5`, 27,908,912 B, 70,581 vars / 1,424,854 clauses (manifest).
- Per-cell recording: wall (perf_counter), exit code, and `--stats-json` counters incl. conflicts, decisions, propagations, `long_clause_literal_scans`, `eliminated_variables`, `resolvents`, `vivified_*`, `inprocess_subsumed`, `subsumed_clauses`, rounds/steps. Derived per-conflict ratios in `results.jsonl` / `summary.json`. Per-cell stdout/stderr/argv in `logs\cell_NNN_…`.
- Note on pilots: a few 2,000-conflict parse/timing pilots were run before the numbered cells to validate the stats parser (first reads included cold-cache effects). They are **not** in `results.jsonl` and are not used in any ratio below.

## 3. Sentinel log (all runs)

| label | wall (s) | ratio to baseline median | >3x? |
|---|---:|---:|:---:|
| baseline x7 | 0.0182–0.0376 | — | median 0.0187 |
| pre_SDP_106_30000 | 0.0176 | 0.94 | no |
| post_SDP_106_30000 | 0.0475 | 2.54 | no |
| pre_SDP_106_200000 (1st) | 0.0847 | 4.54 | **yes → gate retry** |
| pre_SDP_106_200000 retry1 | 0.0352 | 1.88 | no |
| post_SDP_106_200000 | 0.0195 | 1.04 | no |
| pre_schooltt_20000 | 0.0210 | 1.13 | no |
| post_schooltt_20000 | 0.0186 | 0.99 | no |

At ~19 ms scale, a >3x ratio is ~56 ms of startup jitter; the one breach was caught pre-block (no cell ran), which is exactly what the gate is for. All sentinel runs quiet at spawn, exit 10.

## 4. Results — SDP_106 @ 30,000 conflicts (x3 interleaved repeats)

All cells hit the 30,000-conflict limit, exit 0 (UNKNOWN). Counters identical across repeats within each arm.

| Arm | walls (s) (r0, r1, r2) | median wall | µs/conf | props/conf | dec/conf | scans/conf | elim. vars | resolvents | vivified cl. | inproc. subsumed | rounds |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| PLAIN | 9.270, 10.495, 8.151 | 9.270 | 309.0 | 3907.4 | 6.95 | 2500.3 | 0 | 0 | 0 | 0 | 0 |
| ELIM | 8.842, 9.438, 8.785 | 8.842 | 294.7 | 2631.0 | 4.58 | 6688.5 | 29,373 | 79,276 | 0 | 0 | 5 |
| ELIMSUB | 9.524, 8.157, 8.729 | 8.729 | 291.0 | 2340.9 | 3.54 | 5573.0 | 31,098 | 88,977 | 0 | 489 | 5 |

Ratios vs PLAIN (median-of-repeats; paired same-repeat medians in parentheses):

- ELIM wall ratio **0.954** (paired 0.954; per-repeat 0.954 / 0.899 / 1.078)
- ELIMSUB wall ratio **0.942** (paired 1.027; per-repeat 1.027 / 0.777 / 1.071)
- ELIM scans/conf ratio **2.68x**; ELIMSUB scans/conf ratio **2.23x**
- props/conf drops with elimination: ELIM 0.673x, ELIMSUB 0.599x of PLAIN. dec/conf also drops (4.58 / 3.54 vs 6.95).

Reading: at 30k, elimination buys a large props/conf reduction but pays for it in long-clause scans and inprocess rounds; net wall is essentially PLAIN-parity (~0.94–0.95 median, paired ELIMSUB actually >1). There is no 15%-class wall win at 30k for either arm.

## 5. Results — SDP_106 @ 200,000 conflicts (x1 per arm)

| Arm | wall (s) | conflicts | exit | µs/conf | props/conf | dec/conf | scans/conf | elim. vars | resolvents | vivified cl. | inproc. subsumed | rounds |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| PLAIN | 85.593 | 200,000 | 0 UNKNOWN | 428.0 | 4323.8 | 6.19 | 3283.9 | 0 | 0 | 0 | 0 | 0 |
| ELIM | 47.929 | 200,000 | 0 UNKNOWN | 239.6 | 2051.6 | 2.71 | 7668.6 | 31,887 | 126,957 | 0 | 0 | 12 |
| ELIMSUB | 35.337 | 146,938 | **10 SAT** | 240.5 | 2220.5 | 4.32 | 8005.6 | 35,274 | 157,205 | 0 | 3,454 | 10 |

Ratios vs PLAIN:

- ELIM: nominal wall **0.560**, µs/conf **0.560**, scans/conf **2.34x**, props/conf 0.474x.
- ELIMSUB: nominal wall **0.413**, µs/conf **0.562**, scans/conf **2.44x**, props/conf 0.514x.

**Censoring warning (load-bearing):** ELIMSUB *solved SAT at 146,938 conflicts*, while PLAIN and ELIM were cut off UNKNOWN at the 200,000 limit. The nominal 0.413 wall ratio therefore compares time-to-SAT against a censored PLAIN budget — favourable to ELIMSUB but not like-for-like. The µs/conf ratio (0.562) normalises for conflicts actually done and is the fairer per-work figure; both are reported and the verdict below is robust to either (§6). PLAIN's time-to-SAT on SDP_106 is unresolved (>200k conflicts).

## 6. Predeclared ELIMSUB verdict (toward Gate-1 paired test)

Criterion: GO iff wall ratio vs PLAIN ≤ 0.85 at **both** 30k and 200k **and** scans/conf ≤ 1.5x PLAIN at 200k.

| Criterion | Observed | Pass? |
|---|---|---|
| Wall ratio ≤0.85 @ 30k | 0.942 median (1.027 paired-median) | **no** |
| Wall ratio ≤0.85 @ 200k | 0.413 nominal / 0.562 per-conflict (SAT-censored, §5) | yes (either reading) |
| Scans/conf ≤1.5x PLAIN @ 200k | **2.44x** (8005.6 vs 3283.9) | **no** |

**ELIMSUB GO = NO.** It fails two of three conjuncts: no ≤0.85 wall win at 30k, and scans/conf at 200k is 2.44x PLAIN (also 2.23x at 30k). This verdict does not hinge on the 200k SAT censoring or on wall noise: the scans criterion is a counter (valid regardless of wall credibility), and at 30k both median and paired-median wall ratios exceed 0.85. Do **not** advance ELIMSUB to a Gate-1 paired test on this evidence.

What ELIMSUB does show, for the record: much lower props/conf (0.60x @30k, 0.51x @200k) and dec/conf, 489 subsumed @30k / 3,454 @200k inprocess, and the only SAT solve inside the 200k budget. The scan pathology is the blocker, not search-trajectory quality.

## 7. Bare ELIM (isolation arm)

ELIM exhibits the expected scan pathology in isolation, with real trajectory benefits underneath:

- Scans/conf: **2.68x** PLAIN @30k, **2.34x** @200k — the worst of the three arms at 30k.
- Wall: 0.954x @30k (no win), but **0.560x @200k** at equal 200k-conflict budget (both UNKNOWN) — the cleanest like-for-like wall win in this calibration, driven by props/conf 0.474x and dec/conf 2.71 vs 6.19, despite scans.
- Eliminated vars 29,373 @30k / 31,887 @200k; resolvents 79,276 / 126,957; 5 / 12 rounds. Vivified = 0 (vivify not enabled in any arm), inprocess_subsumed = 0 by construction.

So "ELIM alone omits subsume" is not the whole story at 200k: bare ELIM already wins on wall at equal budget. Adding subsume (ELIMSUB) further lowers scans/conf @30k (5573 vs 6688) and props/conf, and reaches SAT @200k — but at 200k its scans/conf (8006) ends *above* bare ELIM (7669) once trajectories diverge. The scan cost scales with elimination work in both arms.

## 8. schooltt @ 20,000 conflicts (x1; counters/placebo)

All hit 20,000 conflicts, exit 0 (UNKNOWN). Order was ELIMSUB, PLAIN, ELIM.

| Arm | wall (s) | props/conf | dec/conf | scans/conf | elim. vars | resolvents | vivified cl. | inproc. subsumed | rounds | elim_steps | subsume_steps |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| PLAIN | 9.936 | 2541.0 | 1396.2 | 4192.4 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| ELIM | 11.984 | 2646.9 | 1303.7 | 3956.1 | 6,595 | 4,441 | 0 | 0 | 4 | 47,670,322 | 0 |
| ELIMSUB | 12.193 | 2640.3 | 1355.1 | 3890.4 | 6,593 | 4,403 | 0 | 12 | 4 | 47,187,192 | 28,631,838 |

Counter ratios vs PLAIN: ELIM props/conf 1.042x, scans/conf 0.944x; ELIMSUB props/conf 1.039x, scans/conf 0.928x. Wall ratios: ELIM 1.206x, ELIMSUB 1.227x.

Placebo reading: on schooltt, elimination does **not** reproduce the SDP signature (no props/conf drop, no scan blow-up; subsume adds only 12 inprocess-subsumed). ELIM and ELIMSUB counters are near-identical (elim. vars 6595 vs 6593, resolvents 4441 vs 4403, same 4 rounds) and their walls differ by only 1.7%, i.e. the ~21–23% wall premium over PLAIN is shared by both elimination arms and tracks the inprocess work that is *not* in props/scans counters (47M elim_steps, 6590 vars eliminated, 4 rounds) — a counter-feasible overhead explanation. Epoch bias is **not** flagged: sentinels pre/post were 1.13x/0.99x, all three cells quiet at spawn, and walls are not monotone in run order (12.19, 9.94, 11.98). Caveat: n=1 per arm, so this placebo check is low-resolution; it can rule out an SDP-style scan pathology on schooltt, but cannot tightly bound a ±20% wall effect.

## 9. Unresolved / caveats

1. PLAIN time-to-SAT on SDP_106 (>200k conflicts) unknown; ELIMSUB's 200k "win" is partly censoring (§5). A Gate-1-style paired test would need equal-budget *and* time-to-solution accounting — but per §6 it is not triggered anyway.
2. 200k and schooltt are n=1 per arm (by design); 30k wall ratios rest on n=3 with CV 12.6% (plain). The NO-GO does not depend on n=1 walls: it fails on the 30k median/paired ratios and on deterministic counters.
3. Sentinel is a ~19 ms process-startup probe; >3x there is ~56 ms. One pre-200k breach (4.54x) was gated before cells ran; the post-30k 2.54x did not breach. Sentinel stability is supporting evidence, with plain-arm CV as the primary credibility signal.
4. HEAD moved from Wave 62 to Wave 63 (docs/python-only, §1) during the task window by another session; binary SHA unchanged throughout, solver code = Wave 60 tree.
5. `dec/conf` values as emitted by `--stats-json` are reported as-is (schooltt dec/conf ≈ 1.3–1.4k reflects its mode-switching trajectory at this budget; not used in any verdict).

## 10. Files

- `results.jsonl` — 15 cell records (seq 1–15) with per-cell fields above plus full stats object.
- `summary.json` — aggregated medians/CVs/ratios and verdict booleans (from `analyze.py`).
- `sentinel_log.jsonl`, `block_attempts.jsonl`, `meta.json` — sentinel/gate audit trail, instance+binary SHA records.
- `logs\` — per-cell `.stdout.txt/.stderr.txt/.argv.json` (87 files incl. sentinel runs).
- `runner.py` — the exact sequential interleaved runner used for all numbered cells.
