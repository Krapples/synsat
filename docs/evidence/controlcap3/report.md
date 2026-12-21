# Timed control re-capture #3 — Wave 86 (2411226)

Candidate capture only — **not promoted** into the repo manifest. The real repo `C:\Users\Carson\Downloads\synsat` was not edited or committed to.

## 1. Setup proofs

- Clone: fresh `git clone C:\Users\Carson\Downloads\synsat %LOCALAPPDATA%\Temp\opencode\controlcap3\src` at HEAD `2411226410deaf54879cf38da367ff06873c4a87` (Wave 86), porcelain empty before and after (build dir gitignored). Real repo HEAD `2411226410deaf54879cf38da367ff06873c4a87`, porcelain `empty`.
- Build: isolated `controlcap3\src\build`, Ninja Release, VS 2026 (VS18 Community) bundled CMake 4.3.1-msvc1 / Ninja 1.13.2 under `vcvars64.bat` via `cmd /c` (`capture/build.bat`, log `capture/build.log`, rc=0, 84/84). VS Installer dir prepended to PATH in build.bat (`PATH_HEAD` line is the first line after vcvars); vcvars printed the non-fatal `'vswhere.exe' is not recognized` before the prepend took effect (build unaffected, as in prior captures). Configure args: `-DSYNSAT_SATSUMA_EXE=C:\Users\Carson\Downloads\synsat-bench\bin\satsuma.exe -DSYNSAT_KISSAT_EXE=C:\Users\Carson\AppData\Local\Temp\opencode\kissatlane\kissat.exe` (CMakeCache.txt records both FILEPATHs).
- Exe: `controlcap3\src\build\synsat.exe`, 1,049,600 B, sha256 `5d47f2b9786042c8cb9cac1a8c8f530a30dd96635217d94b0f5ac34a6c2b1d77`. `--version`: `synsat version 0.9.0 git 2411226410deaf54879cf38da367ff06873c4a87 build Release` — stamp equals 2411226 HEAD exactly (STOP condition not triggered).
- Beside-exe packaging (POST_BUILD, both verified in build.log + on disk + sha): satsuma source `C:\Users\Carson\Downloads\synsat-bench\bin\satsuma.exe` sha256 `d1c7cea80b2cf58a64caaf31b9e22cdc0b5853319839d8aefafb16a7fe87b860` → beside `C:\Users\Carson\AppData\Local\Temp\opencode\controlcap3\src\build\satsuma.exe` sha256 `d1c7cea80b2cf58a64caaf31b9e22cdc0b5853319839d8aefafb16a7fe87b860` (match=True); kissat source `C:\Users\Carson\AppData\Local\Temp\opencode\kissatlane\kissat.exe` sha256 `3ad30131a30f0a8162180670e16c4fce22d738627ab78fd904eca5c3455269cf` → beside `C:\Users\Carson\AppData\Local\Temp\opencode\controlcap3\src\build\kissat.exe` sha256 `3ad30131a30f0a8162180670e16c4fce22d738627ab78fd904eca5c3455269cf` (match=True, beside `--version` = `4.0.4`). Build-log packaging lines quote both source shas.
- Runner: clone `tools/satcomp_bench.py` sha256 `d7ecb96228a7b0b1789e74b1750c8f68fa6bbe966423577d4c42983c2a3a47e8` (real-repo file identical: True). Gates: `--require-head 2411226410deaf54879cf38da367ff06873c4a87 --require-clean-tree --assert-satsuma --post-sentinel`, no `--env-allow`, no `--skip-sentinel`, no `--no-verify`, no `--limit` override. Parent env had no `SYNSAT_*` keys (preflight `env_SYNSAT_star_keys=[]`).
- Runner args actually used (watchdog cmd, `capture/run1_launch_meta.json`): `C:\Users\Carson\.pyenv\pyenv-win\versions\3.15.2\python.exe -u C:\Users\Carson\AppData\Local\Temp\opencode\controlcap3\src\tools\satcomp_bench.py --corpus C:\Users\Carson\AppData\Local\Temp\opencode\controlcap3\src\tools\frozen30 --work-dir C:\Users\Carson\AppData\Local\Temp\opencode\controlcap3\capture\run1 --instances-file C:\Users\Carson\AppData\Local\Temp\opencode\controlcap3\capture\frozen30_manifest_order.txt --manifest-caps C:\Users\Carson\AppData\Local\Temp\opencode\controlcap3\src\tools\frozen30\manifest.json --solvers synsat-default,synsat-competitive --competitive-style competitive-shadow --synsat C:\Users\Carson\AppData\Local\Temp\opencode\controlcap3\src\build\synsat.exe --satsuma C:\Users\Carson\AppData\Local\Temp\opencode\controlcap3\src\build\satsuma.exe --median-under-s 10 --median-reps 3 --no-permute-reps --stats-json --require-head 2411226410deaf54879cf38da367ff06873c4a87 --require-clean-tree --assert-satsuma --post-sentinel --output results.csv`. Note `--satsuma` points at the beside-exe copy itself, so the `--assert-satsuma` intended path equals the beside-exe prediction (source=beside-exe is the intended resolution, not a shadow failure; strict assert only additionally checks a leaked parent `SYNSAT_SATSUMA`, of which there was none). There is no runner `--kissat` arg (only `--kissat-script` for the separate WSL kissat solver, not selected); the synsat kissat lane resolves inside the solver as explicit `--kissat` (none) → beside-exe kissat.exe → `$SYNSAT_KISSAT` (unset) → PATH, per `cdcl/main.cpp` resolve_kissat (~L1617-1764). Satsuma likewise resolves beside-exe first inside the solver.
- Manifest: clone sha256 `62391d2ef1a3c2232897a0d1643b156e2c7e7b515038d934295f5b9a8553dbf8` (LF checkout) vs real worktree `5f68cc34cf1261c82cc660abe2ddd8312e0e415ea8f4e2b938c40aab85b4dbd6` (CRLF bytes; parsed JSON is the Wave-78 promoted baseline, `measured_at` 2026-12-11 Wave 78 promotion, binary git 348dc6e). All 30 frozen30 `.cnf.xz` sha256s verified in preflight (30/30). Applied caps matched manifest on all 126 rows (mismatches=0).
- Quiet prechecks: no synsat/kissat/cmake/cl/link/ninja/ctest processes; DebianSlim Stopped in `wsl --list --verbose` at preflight (2026-12-11T22:27:31-07:00). WSL note: the runner's `compute_identity` calls `kissat_version_string()` unconditionally (WSL `/root/kissat/build/kissat --version`), so the identity probe necessarily starts DebianSlim even though the WSL kissat solver arm is not selected — acceptable per tasking/prior captures; post-campaign distro handling is recorded in §6. The beside-exe Windows kissat.exe lane is separate from that probe.

Sentinel lines from runner log:
- `[2026-12-11T22:27:59-07:00] sentinel PASS median=1.541s runs=[1.628, 1.541, 1.518] baseline=1.66s drift=-7.2% cnf=sentinel_php10_9.cnf PHP(10,9) seed=37037`
- `[2026-12-11T22:45:54-07:00] post-sentinel PASS median=1.532s runs=[1.584, 1.532, 1.507] baseline=1.66s drift=-7.7% (after campaign)`

## 2. Campaign protocol

- Launch 2026-12-11T22:27:54-07:00 → 2026-12-11T22:45:54-07:00, runner rc=0, watchdog_killed=False, launcher elapsed 1080.8s; runner DONE wall=1075.0s. Log `capture/run1_runner.log`; raw outputs `capture/run1/` (results.csv, details.jsonl, notes.jsonl, summary.md). External watchdog: per-cell cap+60s kill (`capture/run_with_watchdog.py`); runner-internal kill at limit+25s.
- Arms: plain default `synsat.exe --stats --stats-json --time-limit <cap>`; competitive-shadow `synsat.exe --competitive --router-shadow --stats --stats-json --time-limit <cap>` (verified from per-row argv in details; kissat/satsuma lanes enter only via solver-side beside-exe resolution). Frozen30 manifest caps, manifest order (`capture/frozen30_manifest_order.txt`), median-under-10 x3 identity reps (`--median-under-s 10 --median-reps 3 --no-permute-reps`). Cells 60 (30 instances x 2 arms), rows = 126.

## 3. Headline counts (vs Wave-78 promoted baseline in manifest previous_* fields)

| arm | Wave-78 prev | this candidate | proof-backed | unverified | other-tier solved | UNKNOWN | errors/missing | PAR-2 prev→this |
|---|---|---|---|---|---|---|---|---|
| default | 13/30 | **14/30** | 12 (SAT 12 + UNSAT 0) | 2 (SAT 0 + UNSAT 2) | 0 | 16 | 0 | 1251.746 → 1162.698 |
| competitive | 23/30 | **26/30** | 15 (SAT 15 + UNSAT 0) | 11 (SAT 0 + UNSAT 11) | 0 | 4 | 0 | 626.903 → 360.845 |

- Expected-verdict mismatches among solved (unscoped, now including both former self-oracle cells normally): default [], competitive []. Wave-83 construction settlement: commit 984a849 settled `rphp_p25_r25` (exact relativized-pigeonhole decode, set equality/counting contradiction) and `adv_gc_n50_k14` (verified 15-clique (k+1) in parsed graph) UNSAT by construction (`docs/evidence/oracle2/report.md` in clone); the Wave-78 self-oracle exclusion is lifted, so these cells are included normally above and in all counts — no exclusion is applied anywhere in this report.

### default deltas vs Wave-78 baseline
- Gains (UNKNOWN→solved, 1): `adv_gc_n300_k10_UNSAT_s42` UNKNOWN → UNSAT 43.391s (unverified, methods [''])
- Losses (solved→UNKNOWN, 0): none
- Verdict flips SAT↔UNSAT (0): none
- >2x slower both-solved (0): none
- >2x faster both-solved (1): `ntil-90d-34` x0.24 (2.912 → 0.689s)

### competitive deltas vs Wave-78 baseline
- Gains (UNKNOWN→solved, 3): `factorize-1022117` UNKNOWN → UNSAT 19.293s (unverified, methods ['kissat-lane']); `SDP_96_14_3612` UNKNOWN → SAT 14.92s (proof-backed, methods ['kissat-lane']); `schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2` UNKNOWN → SAT 17.755s (proof-backed, methods ['kissat-lane'])
- Losses (solved→UNKNOWN, 0): none
- Verdict flips SAT↔UNSAT (0): none
- >2x slower both-solved (1): `sembuster_7500.af_74` x2.19 (3.643 → 7.969s)
- >2x faster both-solved (4): `homer20` x0.45 (0.274 → 0.122s); `php_sudoku_p20_h19` x0.15 (0.635 → 0.094s); `adv_gc_n100_k10_UNSAT_s42` x0.47 (1.656 → 0.782s); `ntil-90d-34` x0.39 (2.381 → 0.928s)

Tasked watch instances:
`schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2` (exp SAT):
  - default: prev UNKNOWN — → cand UNKNOWN — (tier unknown, cap 30s, rep walls [30.058], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: prev UNKNOWN — → cand SAT 17.755s (tier proof-backed, cap 30s, rep walls [17.755], raw ['SAT'], methods ['kissat-lane'], verify ['ok'], failures [])

`factorize-1022117` (exp UNSAT):
  - default: prev UNKNOWN — → cand UNKNOWN — (tier unknown, cap 30s, rep walls [30.019], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: prev UNKNOWN — → cand UNSAT 19.293s (tier unverified, cap 60s, rep walls [19.293], raw ['UNSAT'], methods ['kissat-lane'], verify ['not-sat'], failures [])

`SDP_96_14_3612` (exp SAT):
  - default: prev UNKNOWN — → cand UNKNOWN — (tier unknown, cap 30s, rep walls [30.039], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: prev UNKNOWN — → cand SAT 14.92s (tier proof-backed, cap 60s, rep walls [14.92], raw ['SAT'], methods ['kissat-lane'], verify ['ok'], failures [])

`SDP_106_15_2616` (exp SAT):
  - default: prev UNKNOWN — → cand UNKNOWN — (tier unknown, cap 30s, rep walls [30.051], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: prev UNKNOWN — → cand UNKNOWN — (tier unknown, cap 30s, rep walls [30.198], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])

- Kissat-lane winner cells (methods containing 'kissat'): factorize-1022117/competitive UNSAT 19.293s methods=['kissat-lane']; adv_gc_n100_k10_UNSAT_s42/competitive UNSAT 0.782s methods=['kissat-lane', 'kissat-lane', 'kissat-lane']; SDP_96_14_3612/competitive SAT 14.92s methods=['kissat-lane']; schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2/competitive SAT 17.755s methods=['kissat-lane'].
- Satsuma-lane winner cells (methods containing 'satsuma'): toughsat_22bits_0/competitive SAT 8.267s methods=['satsuma-lane', 'satsuma-lane', 'satsuma-lane']; clique_n5_k10/competitive UNSAT 2.681s methods=['satsuma-lane', 'satsuma-lane', 'satsuma-lane']; homer20/competitive UNSAT 0.122s methods=['satsuma-lane', 'satsuma-lane', 'satsuma-lane']; rphp_p25_r25/competitive UNSAT 0.187s methods=['satsuma-lane', 'satsuma-lane', 'satsuma-lane']; php_sudoku_p20_h19/competitive UNSAT 0.094s methods=['satsuma-lane', 'satsuma-lane', 'satsuma-lane'].
- Winner-method tallies over all reps: {'': 56, 'feature-transform': 3, 'xor-gauss': 6, 'default-clone': 18, 'kissat-lane': 6, 'satsuma-lane': 15, 'preprocessed-cdcl': 3, 'binary-factor': 4, 'seqbest-cdcl': 15}.

## 4. Per-instance results (candidate vs Wave-78 baseline)

| # | instance | exp | default this | default Wave-78 | competitive this | competitive Wave-78 |
|---|---|---|---|---|---|---|
| 1 | xor_op_n40_d3 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNSAT 1.69 med3 (unverif.) [feature-transform] | UNSAT 1.566 |
| 2 | or_randxor_k3_n600_m600 | UNSAT | UNKNOWN (unknown, cap 60s) | UNKNOWN — | UNSAT 0.028 med3 (unverif.) [xor-gauss] | UNSAT 0.036 |
| 3 | lightsout_sat_23_unbounded_direct_random50_2_unsat | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNSAT 0.024 med3 (unverif.) [xor-gauss] | UNSAT 0.037 |
| 4 | simon-r22-1 | SAT | SAT 0.02 med3 (proof) | SAT 0.029 | SAT 0.03 med3 (proof) [default-clone] | SAT 0.043 |
| 5 | simon-r20-0 | SAT | SAT 0.021 med3 (proof) | SAT 0.027 | SAT 0.027 med3 (proof) [default-clone] | SAT 0.036 |
| 6 | factorize-1022117 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNSAT 19.293 (unverif.) [kissat-lane] | UNKNOWN — |
| 7 | toughsat_22bits_0 | SAT | SAT 12.337 (proof) | SAT 13.833 | SAT 8.267 med3 (proof) [satsuma-lane] | SAT 9.641 |
| 8 | gus-md5-08 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN (unknown, cap 30s) | UNKNOWN — |
| 9 | Carry_Bits_Fast_12 | SAT | UNKNOWN (unknown, cap 60s) | UNKNOWN — | SAT 2.951 med3 (proof) [preprocessed-cdcl] | SAT 3.818 |
| 10 | clique_n5_k10 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNSAT 2.681 med3 (unverif.) [satsuma-lane] | UNSAT 3.73 |
| 11 | homer20 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNSAT 0.122 med3 (unverif.) [satsuma-lane] | UNSAT 0.274 |
| 12 | rphp_p25_r25 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNSAT 0.187 med3 (unverif.) [satsuma-lane] | UNSAT 0.267 |
| 13 | php_sudoku_p20_h19 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNSAT 0.094 med3 (unverif.) [satsuma-lane] | UNSAT 0.635 |
| 14 | adv_gc_n200_k12_UNSAT_s42 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNSAT 14.565 (unverif.) [binary-factor] | UNSAT 26.468 |
| 15 | adv_gc_n300_k10_UNSAT_s42 | UNSAT | UNSAT 43.391 (unverif.) | UNKNOWN — | UNSAT 2.041 med3 (unverif.) [binary-factor] | UNSAT 2.747 |
| 16 | adv_gc_n100_k10_UNSAT_s42 | UNSAT | UNSAT 12.625 (unverif.) | UNSAT 14.994 | UNSAT 0.782 med3 (unverif.) [kissat-lane] | UNSAT 1.656 |
| 17 | SDP_96_14_3612 | SAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | SAT 14.92 (proof) [kissat-lane] | UNKNOWN — |
| 18 | SDP_106_15_2616 | SAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN (unknown, cap 30s) | UNKNOWN — |
| 19 | mrpp_8x8_20_14 | SAT | SAT 7.745 med3 (proof) | SAT 12.973 | SAT 7.217 med3 (proof) [seqbest-cdcl] | SAT 10.501 |
| 20 | adv_gc_n50_k14_UNSAT_s42 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN (unknown, cap 30s) | UNKNOWN — |
| 21 | ntil-90d-34 | SAT | SAT 0.689 med3 (proof) | SAT 2.912 | SAT 0.928 med3 (proof) [default-clone] | SAT 2.381 |
| 22 | schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2 | SAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | SAT 17.755 (proof) [kissat-lane] | UNKNOWN — |
| 23 | constraints_16_0.5_1 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN (unknown, cap 30s) | UNKNOWN — |
| 24 | Medium-result_b14.af_285 | SAT | SAT 1.243 med3 (proof) | SAT 1.616 | SAT 7.902 med3 (proof) [default-clone,seqbest-cdcl] | SAT 7.893 |
| 25 | sembuster_4200.af_72 | SAT | SAT 0.898 med3 (proof) | SAT 1.359 | SAT 5.816 med3 (proof) [seqbest-cdcl] | SAT 4.852 |
| 26 | Medium-result_b30.af_61 | SAT | SAT 0.906 med3 (proof) | SAT 0.867 | SAT 1.994 med3 (proof) [seqbest-cdcl] | SAT 2.702 |
| 27 | Medium-result_b29.af_78 | SAT | SAT 0.112 med3 (proof) | SAT 0.133 | SAT 0.408 med3 (proof) [default-clone] | SAT 0.52 |
| 28 | Medium-result_b30.af_80 | SAT | SAT 0.243 med3 (proof) | SAT 0.284 | SAT 1.028 med3 (proof) [default-clone,seqbest-cdcl] | SAT 1.206 |
| 29 | sum_of_3_cubes_50_bits_91 | SAT | SAT 1.674 med3 (proof) | SAT 1.865 | SAT 2.126 med3 (proof) [default-clone] | SAT 2.251 |
| 30 | sembuster_7500.af_74 | SAT | SAT 0.794 med3 (proof) | SAT 0.854 | SAT 7.969 med3 (proof) [seqbest-cdcl] | SAT 3.643 |

## 5. SAT model verification

- SAT rows: 75 (default 34, competitive 41); verify=ok 75, non-ok 0, FAIL rows overall 0.
- Candidate verify_failures (explicit, never dropped): []

## 6. Anomalies, lane displacement & watch items

- **No lane-displacement loss:** there are zero solved→UNKNOWN losses in either arm. All three competitive gains (factorize-1022117, SDP_96_14_3612, schooltt) are `kissat-lane` wins; the fourth kissat-lane cell (adv_gc_n100_k10 competitive, UNSAT med3 0.782s vs prev 1.656s) was already solved and got faster. No previously-solved cell was displaced to UNKNOWN by the new lane.
- **factorize-1022117 margin (watch item, now comfortable):** competitive UNSAT 19.293s single-rep at 60s cap (margin 40.7s), `kissat-lane`, unverified tier (kissat UNSAT has no proof against original formula; stdout carries the explicit UNVERIFIED kissat-subprocess line). This replaces the Wave-67 near-cap solve (46.972s) / Wave-78 UNKNOWN flip-flop with a solid-margin solve.
- **SDP_96 margin (watch item, now solved):** competitive SAT 14.920s single-rep at 60s cap (margin 45.1s), `kissat-lane`, proof-backed (runner verify=ok on the returned model). SDP_106_15_2616 remains UNKNOWN in both arms (competitive timeout wall 30.198s at 30s cap) — the genuine remaining SDP watch item.
- **schooltt margin (expected kissat-lane gain, materialized):** competitive SAT 17.755s single-rep at 30s cap (margin 12.2s — the thinnest of the three gains), `kissat-lane`, proof-backed verify=ok. Gained as tasked, but margin is moderate; a future capture should re-check it.
- **adv_gc_n300_k10 default gain (thin, flip-flop history):** plain default UNSAT 43.391s at 60s cap (margin 16.6s), unverified. Wave-78 baseline was UNKNOWN here; this cell has flip-flopped across captures near cap (solved at Wave 67, UNKNOWN at Wave 78, solved now) — treat as near-cap unstable, not a stable gain. Competitive arm holds it comfortably (UNSAT 2.041s med3, binary-factor).
- **sembuster_7500 competitive >2x (only gt2x cell):** prev 3.643s → candidate median 7.969s (x2.19), but rep1 was 2.760s (faster than prev baseline) with reps 2–3 at 7.969/8.190s, all `seqbest-cdcl`; satsuma lane disabled by small_formula gate and kissat did not win any rep. This reads as within-cell rep variance of the seqbest lane, not kissat/satsuma lane displacement (no kissat method on any rep; default arm on same instance is 0.794s med3, faster than its prev 0.854s). Named watch item for next capture.
- **Former self-oracle cells included normally:** rphp_p25_r25 competitive UNSAT 0.187s med3 (unverified, satsuma-lane) matches expected and the Wave-83 construction proof; adv_gc_n50_k14 is UNKNOWN in both arms at 30s caps (no verdict claimed). Zero-mismatch statement in §3 is unscoped (40/40 solved cells match expected) precisely because Wave 83 settled both by construction — neither cell is excluded anywhere.
- **Kissat resolution proof:** no `--kissat` solver flag was passed (argv patterns in details are exactly the two documented shapes), parent env had no SYNSAT_KISSAT (env scrubbed=[] on all 126 rows), and `where kissat`/`shutil.which` find no kissat on PATH — so beside-exe `build\kissat.exe` (sha256 in §1) is the only possible resolution source for the kissat-lane wins, corroborated by kissat.exe path fragments in solver stdout tails.
- **WSL DebianSlim:** identity probe (`kissat_version='4.0.4'` in runner identity line) started DebianSlim as expected; at post-campaign check (2026-12-11T22:45:58-07:00) it was Stopped again (idle shutdown — no terminate needed), docker-desktop untouched (Running throughout). No WSL kissat cells ran (solvers are the two native synsat arms only).
- **Sentinels:** pre PASS attempt 1, median 1.541s drift -7.2% (no recalibration; meta mode = unpatched, no recalibrated_baseline.txt); post PASS median 1.532s drift -7.7%. No watchdog kills, no reruns, no rep disagreements, no errors/missing cells (60/60 cells, 126 rows: 33 med3 + 27 single-rep).
- Satsuma resolution distinct values in details: paths=['C:\\Users\\Carson\\AppData\\Local\\Temp\\opencode\\controlcap3\\src\\build\\satsuma.exe'], sources=['beside-exe'], shas=['d1c7cea80b2cf58a64caaf31b9e22cdc0b5853319839d8aefafb16a7fe87b860']. Kissat-related detail keys present: ['kissat_ms']

## 7. Timing accounting

- Campaign launcher elapsed: 1080.8s (2026-12-11T22:27:54-07:00 → 2026-12-11T22:45:54-07:00); runner DONE wall=1075.0s.
- Sum of solver walls, all reps: 996.906s by arm {'synsat-competitive': 344.855, 'synsat-default': 652.051}.
- Sentinel lines (see §1). Total rows 126.

## 8. Output files & repo state

- `capture/candidate_control_2411226.json` (70,049 B, sha256 `6adcc2d48c454e8836c78123134391f8923ba5dc7d1b748843c9d924805e1974`): same schema as controlcap2 candidate (`candidate_control_348dc6e.json`, schema string updated), NOT promoted.
- `capture/run1/results.csv` + `details.jsonl` + `notes.jsonl` + `summary.md`; `capture/run1_runner.log`; `capture/run1_launch_meta.json`; `capture/preflight.json`; `capture/build.log`; `capture/build.bat`; `capture/run_with_watchdog.py`; `capture/run_bench_patched.py` (staged for at-most-one recalibration, used only if named in meta mode); `capture/gen_candidate.py`; `capture/gen_report.py`.
- Clone post-run (2026-12-11T22:45:58-07:00): HEAD 2411226410deaf54879cf38da367ff06873c4a87, porcelain empty. Real repo post-run: HEAD 2411226410deaf54879cf38da367ff06873c4a87, porcelain empty — no edits/commits made there, and this candidate was **not promoted** into the repo manifest.
