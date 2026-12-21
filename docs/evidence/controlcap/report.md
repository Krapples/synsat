# Timed control capture — Wave 67 (7ff520e)

Candidate capture only — **not promoted** into the repo manifest. The real repo
`C:\Users\Carson\Downloads\synsat` was not edited or committed to (post-run `git status` clean, HEAD unchanged; see §8).

## 1. Setup proofs

- Clone: `git clone --no-hardlinks C:\Users\Carson\Downloads\synsat %LOCALAPPDATA%\Temp\opencode\controlcap\src` at `7ff520e8d7e95ac11e03b0930ce261b06eb8f982` (Wave 67), porcelain status empty (build dir gitignored via `/build*/`).
- Build: isolated `controlcap\src\build`, Ninja Release, VS 2026 (VS18 Community) bundled CMake under `vcvars64.bat` via `cmd /c` (capture/build.bat, log capture/build.log, rc=0). VS Installer dir prepended to PATH for configure; vcvars itself printed a non-fatal `'vswhere.exe' is not recognized` before the prepend took effect (build unaffected).
- Exe: `controlcap\src\build\synsat.exe`, 1,020,416 B, sha256 `b6919d93d7e5d8a8a3579008a4ccdee37dd9d4b4fe5cb102b09dbf2416185486`. `--version`: `synsat version 0.9.0 git 7ff520e8d7e95ac11e03b0930ce261b06eb8f982 build Release` — stamp matches HEAD exactly (stale-binary STOP condition not triggered).
- Runner: clone `tools/satcomp_bench.py` sha256 `d7ecb96228a7b0b1789e74b1750c8f68fa6bbe966423577d4c42983c2a3a47e8` (identical to real-repo file). Gates honored: `--require-head 7ff520e8d7e95ac11e03b0930ce261b06eb8f982`, `--require-clean-tree`, `--assert-satsuma`, env scrub default (no `--env-allow`), no `--skip-sentinel`, no `--no-verify`, no `--wall-budget-min`, no `--limit` override.
- Manifest caps: clone manifest sha256 `6943a3c926b573a4b66131ab6ffc24e52873e2e750417a345e70d99527dd5e7c` (LF checkout per `.gitattributes eol=lf`); real-repo worktree bytes are CRLF (`339d2d4e72f1e6d181a45764365e50cf04b5eb99139dc76e3b22272b855fd159`) — parsed JSON identical and all 30 `.cnf.xz` sha256s verified against the manifest. Runner identity `limit_s=manifest:6943a3c926b5`.
- Satsuma: no beside-exe satsuma in the fresh build dir (no shadow → no STOP). Intended default `C:\Users\Carson\Downloads\synsat-bench\bin\satsuma.exe` (892,416 B, sha256 `d1c7cea80b2cf58a64caaf31b9e22cdc0b5853319839d8aefafb16a7fe87b860`) is not on PATH and `SYNSAT_SATSUMA` was unset. Runner campaign + per-row prediction (all 116 rows): `path=satsuma.exe source=unresolved exists=False sha256=""`. The satsuma lane is not invoked by either arm (no `--symmetry`); competitive winner methods contained no `satsuma-lane` wins.
- Prechecks (capture/preflight.json, 2026-12-11T08:50:22-0700): no synsat/kissat/cmake/cl/link/ninja/ctest processes; WSL DebianSlim Stopped. Note: the runner's unconditional identity probe (`kissat_version_string()` → WSL `kissat --version`, recorded `4.0.4`) necessarily brought DebianSlim up at campaign start even though kissat is excluded from the solvers; kissat never ran a cell. Post-campaign check (~09:15) found DebianSlim already Stopped again (idle timeout); a subsequent `wsl --terminate DebianSlim` left it Stopped. Pre/post sentinels passed.
- Sentinel (pre, attempt 1 vs 1.66s): **PASS** median=1.532s runs=[1.597, 1.501, 1.532] drift=-7.7% (band 1.162–2.158s). No recalibration needed or used (capture/run_bench_patched.py was prepared but never invoked; no recalibrated_baseline.txt exists). Post-sentinel: **PASS** median=1.515s runs=[1.514, 1.515, 1.517] drift=-8.8%.
- Python: runner = pyenv 3.15.2 (numpy 2.5.4 present — fast SAT checker active; max inter-rep verify gap observed 3.28s).

## 2. Campaign protocol

- Launch 2026-12-11T08:50:25-07:00 → 2026-12-11T09:11:40-07:00, runner rc=0, launcher elapsed 1274.4s. Runner log `capture/run1_runner.log`; raw outputs in `capture/run1/` (results.csv, details.jsonl, notes.jsonl, summary.md).
- Exact runner command (from capture/run1_launch_meta.json):
  `python -u src/tools/satcomp_bench.py --corpus src/tools/frozen30 --work-dir capture/run1 --instances-file capture/frozen30_manifest_order.txt --manifest-caps src/tools/frozen30/manifest.json --solvers synsat-default,synsat-competitive --competitive-style competitive-shadow --synsat src/build/synsat.exe --median-under-s 10 --median-reps 3 --no-permute-reps --stats-json --require-head 7ff520e… --require-clean-tree --assert-satsuma --post-sentinel --output results.csv`
- Arms (verified from per-row argv in details.jsonl, 0 mismatches): plain default = `synsat.exe --stats --stats-json --time-limit <cap>`; competitive-shadow = `synsat.exe --competitive --router-shadow --stats --stats-json --time-limit <cap>`.
- Corpus/order: all 30 frozen30 instances in current-manifest order (capture/frozen30_manifest_order.txt), sequential, one solver at a time; per instance default arm then competitive arm. Median semantics: rep1 solves <10s → up to 3 identity reps (`--no-permute-reps`; perm_seed empty on all rows), baseline = median wall; otherwise single rep. Observed: 116 rows / 60 cells — 28 cells med-of-3, 32 single-rep, no other rep counts.
- Caps: manifest per-instance caps applied on every row (0 mismatches vs baseline_cap_*_s): default {60s×16, 30s×14}, competitive {60s×23, 30s×7} at instance level (row limit_s counts differ due to med3 reps).
- Kills/timeouts: runner-internal synsat kill at limit+25s per rep; external watchdog (capture/run_with_watchdog.py) armed per-cell at cap+60s — **never triggered** (no watchdog_kill.json, rc=0). Runner TIMEOUT rows (26: default 16, competitive 10, all single-rep cells) are recorded as UNKNOWN verdicts in the candidate with timeout_cap = applied cap.
- Identity (all rows): exe sha256 `b6919d93d7e5d8a8…`, git_head `7ff520e8d7e95ac11e03b0930ce261b06eb8f982`, flags `solvers=synsat-default+synsat-competitive;competitive-style=competitive-shadow;median-under-s=10;median-reps=3;manifest-caps;stats-json;assert-satsuma;require-head;require-clean-tree;post-sentinel`. Env scrubbed keys: `[]` on all rows (parent env contained no SYNSAT_* vars).

## 3. Headline counts (candidate vs current manifest baselines)

| arm | previous manifest | candidate | proof-backed solved | unverified solved | UNKNOWN | PAR-2 (prev → cand) |
|---|---|---|---|---|---|---|
| plain default | 14/30 | **14/30** | 12 (SAT 12 + UNSAT 0) | 2 (SAT 0 + UNSAT 2) | 16 | 1156.599 → 1158.538 |
| competitive-shadow | 19/30 | **20/30** | 13 (SAT 13 + UNSAT 0) | 7 (SAT 0 + UNSAT 7) | 10 | 1063.131 → 882.986 |

- Trust split (never merged silently): competitive wins = 20 solved, of which proof-backed 13 (all SAT) and **unverified 7 (all UNSAT)**; plain wins = 14 solved, proof-backed 12 (all SAT), unverified 2 (all UNSAT). No solved row lacked a trust tier.
- Flips vs previous manifest: default — none. Competitive — exactly one lost/gained change: `Medium-result_b14.af_285` UNKNOWN → SAT (4.722s med3, proof-backed), which accounts for 19→20. No lost solves in either arm (no confirmatory rerun needed under the fleet2 flip rules for a new solve; promotion decision remains with the parent).
- Verdict mismatches vs expected: none (all 14 plain and 20 competitive solves match expected_verdict).
- >2× rule: **no >2× regressions** in either arm (both-solved walls). Largest ratios: competitive factorize-1022117 ×1.57 (29.951→46.972s, still UNSAT-solved at 60s cap) and competitive xor_op_n40_d3 ×1.50 (0.658→0.988s med3, +0.33s absolute).
- Notable improvements (competitive, vs W37-era manifest baselines; arm also differs — --router-shadow/--stats-json/Wave-67 binary — so not attributed to a single wave): Medium/sembuster family ×0.08–0.12 (sembuster_4200 28.654→2.379s med3; sembuster_7500 23.734→2.682s med3; Medium_b30.af_61 17.672→1.915s med3; Medium_b30.af_80 8.995→1.078s med3; Medium_b29 3.237→0.397s med3), Carry_Bits_Fast_12 ×0.28 (8.480→2.371s med3).

## 4. Per-instance results (candidate baselines; prev = current manifest)

| # | instance | exp | default candidate | default prev | competitive candidate | competitive prev |
|---|---|---|---|---|---|---|
| 1 | xor_op_n40_d3 | UNSAT | UNKNOWN — (unknown, cap 30s) | UNKNOWN — | UNSAT 0.988 med3 (unverif., cap 60s) | UNSAT 0.658 |
| 2 | or_randxor_k3_n600_m600 | UNSAT | UNKNOWN — (unknown, cap 60s) | UNKNOWN — | UNSAT 0.029 med3 (unverif., cap 60s) | UNSAT 0.027 |
| 3 | lightsout_sat_23_unbounded_direct_random50_2_unsat | UNSAT | UNKNOWN — (unknown, cap 30s) | UNKNOWN — | UNSAT 0.023 med3 (unverif., cap 60s) | UNSAT 0.023 |
| 4 | simon-r22-1 | SAT | SAT 0.020 med3 (proof, cap 60s) | SAT 0.022 | SAT 0.027 med3 (proof, cap 60s) | SAT 0.058 |
| 5 | simon-r20-0 | SAT | SAT 0.020 med3 (proof, cap 60s) | SAT 0.023 | SAT 0.026 med3 (proof, cap 60s) | SAT 0.055 |
| 6 | factorize-1022117 | UNSAT | UNKNOWN — (unknown, cap 30s) | UNKNOWN — | UNSAT 46.972 (unverif., cap 60s) | UNSAT 29.951 |
| 7 | toughsat_22bits_0 | SAT | SAT 13.623 (proof, cap 60s) | SAT 12.883 | SAT 14.383 (proof, cap 60s) | SAT 14.58 |
| 8 | gus-md5-08 | UNSAT | UNKNOWN — (unknown, cap 30s) | UNKNOWN — | UNKNOWN — (unknown, cap 30s) | UNKNOWN — |
| 9 | Carry_Bits_Fast_12.cnf | SAT | UNKNOWN — (unknown, cap 60s) | UNKNOWN — | SAT 2.371 med3 (proof, cap 60s) | SAT 8.48 |
| 10 | clique_n5_k10 | UNSAT | UNKNOWN — (unknown, cap 30s) | UNKNOWN — | UNKNOWN — (unknown, cap 30s) | UNKNOWN — |
| 11 | homer20.shuffled | UNSAT | UNKNOWN — (unknown, cap 30s) | UNKNOWN — | UNKNOWN — (unknown, cap 30s) | UNKNOWN — |
| 12 | rphp_p25_r25 | UNSAT | UNKNOWN — (unknown, cap 30s) | UNKNOWN — | UNKNOWN — (unknown, cap 60s) | UNKNOWN — |
| 13 | php_sudoku_p20_h19 | UNSAT | UNKNOWN — (unknown, cap 30s) | UNKNOWN — | UNKNOWN — (unknown, cap 60s) | UNKNOWN — |
| 14 | adv_gc_n200_k12_UNSAT_s42 | UNSAT | UNKNOWN — (unknown, cap 30s) | UNKNOWN — | UNSAT 12.952 (unverif., cap 60s) | UNSAT 12.786 |
| 15 | adv_gc_n300_k10_UNSAT_s42 | UNSAT | UNSAT 40.119 (unverif., cap 60s) | UNSAT 39.15 | UNSAT 1.720 med3 (unverif., cap 60s) | UNSAT 1.723 |
| 16 | adv_gc_n100_k10_UNSAT_s42 | UNSAT | UNSAT 11.643 (unverif., cap 60s) | UNSAT 11.496 | UNSAT 1.156 med3 (unverif., cap 60s) | UNSAT 1.121 |
| 17 | SDP_96_14_3612 | SAT | UNKNOWN — (unknown, cap 30s) | UNKNOWN — | UNKNOWN — (unknown, cap 60s) | UNKNOWN — |
| 18 | SDP_106_15_2616 | SAT | UNKNOWN — (unknown, cap 30s) | UNKNOWN — | UNKNOWN — (unknown, cap 30s) | UNKNOWN — |
| 19 | mrpp_8x8_20_14 | SAT | SAT 6.777 med3 (proof, cap 60s) | SAT 6.825 | SAT 6.203 med3 (proof, cap 60s) | SAT 6.639 |
| 20 | adv_gc_n50_k14_UNSAT_s42 | UNSAT | UNKNOWN — (unknown, cap 30s) | UNKNOWN — | UNKNOWN — (unknown, cap 30s) | UNKNOWN — |
| 21 | ntil-90d-34 | SAT | SAT 0.714 med3 (proof, cap 60s) | SAT 0.657 | SAT 0.926 med3 (proof, cap 60s) | SAT 1.184 |
| 22 | schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2 | SAT | UNKNOWN — (unknown, cap 30s) | UNKNOWN — | UNKNOWN — (unknown, cap 30s) | UNKNOWN — |
| 23 | constraints_16_0.5_1 | UNSAT | UNKNOWN — (unknown, cap 30s) | UNKNOWN — | UNKNOWN — (unknown, cap 30s) | UNKNOWN — |
| 24 | Medium-result_b14.af_285 | SAT | SAT 1.200 med3 (proof, cap 60s) | SAT 1.376 | SAT 4.722 med3 (proof, cap 60s) | UNKNOWN — |
| 25 | sembuster_4200.af_72 | SAT | SAT 0.773 med3 (proof, cap 60s) | SAT 0.778 | SAT 2.379 med3 (proof, cap 60s) | SAT 28.654 |
| 26 | Medium-result_b30.af_61 | SAT | SAT 0.665 med3 (proof, cap 60s) | SAT 0.708 | SAT 1.915 med3 (proof, cap 60s) | SAT 17.672 |
| 27 | Medium-result_b29.af_78 | SAT | SAT 0.118 med3 (proof, cap 60s) | SAT 0.122 | SAT 0.397 med3 (proof, cap 60s) | SAT 3.237 |
| 28 | Medium-result_b30.af_80 | SAT | SAT 0.271 med3 (proof, cap 60s) | SAT 0.257 | SAT 1.078 med3 (proof, cap 60s) | SAT 8.995 |
| 29 | sum_of_3_cubes_50_bits_91 | SAT | SAT 1.832 med3 (proof, cap 60s) | SAT 1.557 | SAT 2.037 med3 (proof, cap 60s) | SAT 3.554 |
| 30 | sembuster_7500.af_74 | SAT | SAT 0.763 med3 (proof, cap 60s) | SAT 0.745 | SAT 2.682 med3 (proof, cap 60s) | SAT 23.734 |

## 5. SAT model verification

- Runner checker (no `--no-verify`): 71 SAT rows (default 34, competitive 37) — **71/71 verify=ok, 0 FAIL, 0 no-model**. UNSAT/TIMEOUT rows carry verify=not-sat (45 rows) as expected; UNSAT proofs are not checked by this harness (fleet2/impl-bench residual, unchanged). Promotion gate `verify!=ok` on SAT rows: none triggered. Explicit verify-failure list in the candidate JSON: empty for both arms.

## 6. Anomalies & watch items

1. **factorize-1022117 (competitive) ×1.57 regression** — 46.972s single-rep UNSAT (unverified) vs previous 29.951s. Solved within cap; largest both-solved ratio. Watch item for promotion, not a >2× alarm.
2. **xor_op_n40_d3 (competitive) med3 ×1.50** — 0.658→0.988s; sub-second noise scale, absolute +0.330s.
3. **Default-arm unverified UNSATs (2)** — adv_gc_n300_k10 (40.119s) and adv_gc_n100_k10 (11.643s) solved UNSAT with tier=unverified in the plain arm (winner method field empty on all default rows, so the specific lane is not named by the harvest; tier itself is present and counted above).
4. **WSL DebianSlim identity-probe start** — see §1. Kissat ran no cells; sentinels passed pre/post; distro found Stopped again after the campaign and left Stopped (docker-desktop untouched).
5. **Manifest sha identity** — runner stamped `manifest:6943a3c926b5` (clone LF bytes) vs `339d2d4e72f1…` for the CRLF real-repo worktree; JSON content identical, caps verified equal on every row.
6. **Build warning** — vcvars emitted `vswhere.exe is not recognized` (Installer dir prepended after vcvars entry, before CMake configure); build rc=0 and exe stamp/sha prove the intended source.
7. No watchdog kills, no recalibration, no reruns, no rep disagreements, no odd rep counts, no cap deviations, no missing cells (objectively: 60/60 cells × expected reps present in results.csv/details.jsonl).

## 7. Timing accounting

- Whole capture: clone 08:47:48-07:00 → campaign end 09:11:40-07:00 (~24 min incl. build).
- Build (configure+compile, isolated clone): 08:47:57→08:48:41 (~44s, capture/build.log).
- Campaign: launcher elapsed 1274.4s (2026-12-11T08:50:25-07:00 → 2026-12-11T09:11:40-07:00); runner DONE wall=1268.0s (loop incl. post-sentinel/summary).
- Sum of solver walls, all reps: 1196.721s (default 645.194s + competitive 551.527s), vs previous-manifest solver_wall_total 1333.4s (arm definition differs, descriptive only).
- Sentinels: pre 1.532s median, post 1.515s median (−7.7% / −8.8% vs 1.66s) — within band, no drift abort.

## 8. Output files & repo state

- `capture/candidate_control_7ff520e.json` (67,856 B, sha256 `e1f956aaa3681023650e69c3715ad31b06db1750d3fee9353a3ee6abba2998d0`): per-instance verdict, baseline wall (median rule), all rep walls/statuses/verify/trust_tiers, applied + manifest caps echoed, timeout_cap, previous verdict/baseline/runs, verify_failures (empty), and trust-split/PAR-2/flip/>2× summaries.
- `capture/run1/results.csv` + `details.jsonl` + `notes.jsonl` + `summary.md` (runner raw outputs, 116 rows); `capture/run1_runner.log` (timestamped tee); `capture/run1_launch_meta.json`; `capture/preflight.json`; `capture/build.log`.
- Clone post-run: HEAD `7ff520e8d7e95ac11e03b0930ce261b06eb8f982`, status clean. Real repo post-run: HEAD unchanged, status clean — no edits/commits made there.
- Fleet2 global-abort checklist against this candidate: verdict mismatches none; SAT verify failures none; exe SHA matches §1; all rc normalized to SAT/UNSAT/TIMEOUT; sentinel pre/post within ±30%; HEAD/tree unchanged; no trimmed caps (applied = manifest on all rows). One new competitive solve (Medium_b14) to highlight if the parent promotes.

