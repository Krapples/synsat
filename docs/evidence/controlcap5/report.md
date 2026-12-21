# Timed control re-capture #5 — Wave 96 (42a25de)

Candidate capture only — **not promoted** into the repo manifest. The real repo `C:\Users\Carson\Downloads\synsat` was not edited or committed to.

## 1. Setup proofs

- Clone: fresh `git clone C:\Users\Carson\Downloads\synsat %LOCALAPPDATA%\Temp\opencode\controlcap5\src` at HEAD `42a25de65966a631e514b7ca737c9c0c81c8326b` (Wave 96), porcelain empty before and after (build dir gitignored). Real repo HEAD `42a25de65966a631e514b7ca737c9c0c81c8326b`, porcelain 'empty' at preflight.
- Build: isolated `controlcap5\src\build`, Ninja Release, VS 2026 (VS18 Community) bundled CMake cmake version 4.3.1-msvc1 / Ninja 1.13.2 under `vcvars64.bat` via `cmd /c`, VS Installer dir prepended to PATH for vswhere (`capture/build.bat`, log `capture/build.log`, rc=0, configured with `-DSYNSAT_SATSUMA_EXE=C:\Users\Carson\Downloads\synsat-bench\bin\satsuma.exe -DSYNSAT_KISSAT_EXE=C:\Users\Carson\AppData\Local\Temp\opencode\kissatlane\kissat.exe`).
- Exe: `controlcap5\src\build\synsat.exe`, 1,179,648 B, sha256 `5a2e6e177a7d910eda1747518d924982b9a6aa9e00eea599b4125583affd96ee`. `--version`: `synsat version 0.9.0 git 42a25de65966a631e514b7ca737c9c0c81c8326b build Release` — stamp equals 42a25de full HEAD exactly (STOP condition not triggered).
- Beside-exe packaging (POST_BUILD, both verified in build.log + on disk + sha): satsuma source `C:\Users\Carson\Downloads\synsat-bench\bin\satsuma.exe` sha256 `d1c7cea80b2cf58a64caaf31b9e22cdc0b5853319839d8aefafb16a7fe87b860` → beside `C:\Users\Carson\AppData\Local\Temp\opencode\controlcap5\src\build\satsuma.exe` sha256 `d1c7cea80b2cf58a64caaf31b9e22cdc0b5853319839d8aefafb16a7fe87b860` (match=True); kissat source `C:\Users\Carson\AppData\Local\Temp\opencode\kissatlane\kissat.exe` sha256 `3ad30131a30f0a8162180670e16c4fce22d738627ab78fd904eca5c3455269cf` → beside `C:\Users\Carson\AppData\Local\Temp\opencode\controlcap5\src\build\kissat.exe` sha256 `3ad30131a30f0a8162180670e16c4fce22d738627ab78fd904eca5c3455269cf` (match=True, beside `--version` `4.0.4`). Expected prefixes confirmed: satsuma `d1c7cea8…`, kissat `3ad30131…`.
- Runner: clone `tools/satcomp_bench.py` sha256 `d7ecb96228a7b0b1789e74b1750c8f68fa6bbe966423577d4c42983c2a3a47e8` (real-repo file identical: True). Gates: `--require-head 42a25de65966a631e514b7ca737c9c0c81c8326b --require-clean-tree --assert-satsuma --post-sentinel`, sentinel baseline unpatched 1.66s (band ±30%) unless recalibration was needed (it was not; see §1 sentinel lines and meta mode).
- Runner args actually used (watchdog cmd, `capture/run1_launch_meta.json`): `C:\Users\Carson\.pyenv\pyenv-win\versions\3.15.2\python.exe -u C:\Users\Carson\AppData\Local\Temp\opencode\controlcap5\src\tools\satcomp_bench.py --corpus C:\Users\Carson\AppData\Local\Temp\opencode\controlcap5\src\tools\frozen30 --work-dir C:\Users\Carson\AppData\Local\Temp\opencode\controlcap5\capture\run1 --instances-file C:\Users\Carson\AppData\Local\Temp\opencode\controlcap5\capture\frozen30_manifest_order.txt --manifest-caps C:\Users\Carson\AppData\Local\Temp\opencode\controlcap5\src\tools\frozen30\manifest.json --solvers synsat-default,synsat-competitive --competitive-style competitive-shadow --synsat C:\Users\Carson\AppData\Local\Temp\opencode\controlcap5\src\build\synsat.exe --satsuma C:\Users\Carson\AppData\Local\Temp\opencode\controlcap5\src\build\satsuma.exe --median-under-s 10 --median-reps 3 --no-permute-reps --stats-json --require-head 42a25de65966a631e514b7ca737c9c0c81c8326b --require-clean-tree --assert-satsuma --post-sentinel --output results.csv`. Note `--satsuma` points at the beside-exe copy itself, so the `--assert-satsuma` intended path equals the beside-exe prediction (source=beside-exe is the intended resolution, per task).
- Manifest: clone sha256 `b1381cc70edfb38c42bc3803fd56c3aa62a379859b1ebebdc89849a89bf38b88` (LF checkout) vs real worktree `be8bab2aa95c373c5a0fb5d9783a30846130f35daca30470abff757222220b33` (CRLF bytes; parsed JSON is the Wave-87 promoted baseline (controlcap3 candidate), `measured_at` 2026-12-11 (Wave 87 promotion, candidate controlcap3), binary git 2411226410deaf54879cf38da367ff06873c4a87; caps are the current Wave-78/87 promoted caps via `--manifest-caps`). Frozen30 xz sha verify at preflight: 30/30 verified against `sha256_xz`+`bytes_xz`, bad=[].
- Quiet prechecks: no synsat/kissat/cmake/cl/link/ninja/ctest processes (rc=1, empty); DebianSlim Stopped in `wsl --list --verbose` at preflight (2026-12-12T06:09:07-07:00), docker-desktop Running. WSL note: the runner's identity probe (`kissat_version='4.0.4'`) may start DebianSlim; post-campaign handling in §6. No SYNSAT_* env vars in parent env (keys=[]).

Sentinel lines from runner log:
- `[2026-12-12T06:09:39-07:00] sentinel PASS median=1.710s runs=[1.710, 1.740, 1.683] baseline=1.66s drift=+3.0% cnf=sentinel_php10_9.cnf PHP(10,9) seed=37037`
- `[2026-12-12T06:26:18-07:00] post-sentinel PASS median=1.485s runs=[1.526, 1.477, 1.485] baseline=1.66s drift=-10.6% (after campaign)`

## 2. Campaign protocol

- Campaign single segment: 2026-12-12T06:09:33-07:00 → 2026-12-12T06:26:18-07:00, runner pid=57004, rc=0, watchdog_killed=False, launcher elapsed 1005.0s, runner DONE wall=998.9s, mode=unpatched SENTINEL_BASELINE_S=1.66. No recalibration (no `recalibrated_baseline.txt`; pre-sentinel PASS on first attempt at 1.66s baseline). Log `capture/run1_runner.log`; raw outputs `capture/run1/` (results.csv, details.jsonl, notes.jsonl, summary.md).
- Arms: plain default `synsat.exe --stats --stats-json --time-limit <cap>`; competitive-shadow `synsat.exe --competitive --router-shadow --stats --stats-json --time-limit <cap>` (verified from per-row argv in details; kissat/satsuma lanes enter only via solver-side beside-exe resolution). Median-under-10 x3 identity: `--median-under-s 10 --median-reps 3 --no-permute-reps`. Caps: `--manifest-caps` (per-instance manifest caps). External watchdog: per-cell cap+60s kill (`capture/run_with_watchdog.py`); runner-internal kill at limit+25s. No watchdog kill occurred.

## 3. Headline counts (vs Wave-87 promoted baseline in manifest synsat_* fields (candidate previous_* = Wave-87))

| arm | Wave-87 prev | this candidate | proof-backed | unverified | other-tier solved | UNKNOWN | errors/missing | PAR-2 prev→this |
|---|---|---|---|---|---|---|---|---|
| default | 14/30 | **14/30** | 12 (SAT 12 + UNSAT 0) | 2 (SAT 0 + UNSAT 2) | 0 | 16 | 0 | 1162.698 → 1155.762 |
| competitive | 26/30 | **26/30** | 15 (SAT 15 + UNSAT 0) | 11 (SAT 0 + UNSAT 11) | 0 | 4 | 0 | 360.845 → 340.381 |

- PAR-2 vs recapture4 candidate: default 1166.481 (cap4) → 1155.762 (cap5); competitive 381.674 (cap4) → 340.381 (cap5).
- Expected-verdict mismatches among solved (unscoped, including both former self-oracle cells normally): default [], competitive []. **No mismatch to state explicitly** — both lists are empty. Wave-83 construction settlement: commit 984a849 settled `rphp_p25_r25` and `adv_gc_n50_k14` UNSAT by construction; the Wave-78 self-oracle exclusion is lifted, so these cells are included normally above and in all counts — no exclusion is applied anywhere in this report. Zero-mismatch claims are unscoped per Wave-83 settlements (noted, not narrowed).

### default deltas vs Wave-87 baseline
- Gains (UNKNOWN→solved, 0): none
- Losses (solved→UNKNOWN, 0): none
- Verdict flips SAT↔UNSAT (0): none
- >2x slower both-solved (0): none
- >2x faster both-solved (0): none

### competitive deltas vs Wave-87 baseline
- Gains (UNKNOWN→solved, 0): none
- Losses (solved→UNKNOWN, 0): none
- Verdict flips SAT↔UNSAT (0): none
- >2x slower both-solved (0): none
- >2x faster both-solved (2): `sembuster_4200.af_72` x0.41 (5.816 → 2.36s); `sembuster_7500.af_74` x0.33 (7.969 → 2.603s)

### Deltas vs recapture4 candidate (`candidate_control_4223889.json`)

#### default vs cap4
- Gains (UNKNOWN→solved, 0): none
- Losses (solved→UNKNOWN, 0): none
- Verdict flips SAT↔UNSAT (0): none
- Trust-tier flips both-solved (0): none
- >2x slower both-solved (0): none
- >2x faster both-solved (0): none

#### competitive vs cap4
- Gains (UNKNOWN→solved, 0): none
- Losses (solved→UNKNOWN, 0): none
- Verdict flips SAT↔UNSAT (0): none
- Trust-tier flips both-solved (0): none
- >2x slower both-solved (1): `SDP_96_14_3612` x4.17 (3.288 → 13.718s)
- >2x faster both-solved (5): `xor_op_n40_d3` x0.45 (2.247 → 1.006s); `adv_gc_n100_k10_UNSAT_s42` x0.44 (1.406 → 0.615s); `Medium-result_b14.af_285` x0.28 (14.546 → 4.009s); `sembuster_4200.af_72` x0.29 (8.269 → 2.36s); `sembuster_7500.af_74` x0.26 (10.036 → 2.603s)

Tasked watch instances:
`schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2` (exp SAT):
  - default: Wave-87 prev UNKNOWN — | cap4 UNKNOWN — (tier unknown) → cand5 UNKNOWN — (tier unknown, cap 30s, rep walls [30.056], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: Wave-87 prev SAT 17.755s | cap4 SAT 23.523s (tier proof-backed) → cand5 SAT 16.844s (tier proof-backed, cap 30s, rep walls [16.844], raw ['SAT'], methods ['kissat-lane'], verify ['ok'], failures [])

`factorize-1022117` (exp UNSAT):
  - default: Wave-87 prev UNKNOWN — | cap4 UNKNOWN — (tier unknown) → cand5 UNKNOWN — (tier unknown, cap 30s, rep walls [30.013], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: Wave-87 prev UNSAT 19.293s | cap4 UNSAT 25.89s (tier unverified) → cand5 UNSAT 19.072s (tier unverified, cap 60s, rep walls [19.072], raw ['UNSAT'], methods ['kissat-lane'], verify ['not-sat'], failures [])

`SDP_96_14_3612` (exp SAT):
  - default: Wave-87 prev UNKNOWN — | cap4 UNKNOWN — (tier unknown) → cand5 UNKNOWN — (tier unknown, cap 30s, rep walls [30.025], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: Wave-87 prev SAT 14.92s | cap4 SAT 3.288s (tier proof-backed) → cand5 SAT 13.718s (tier proof-backed, cap 60s, rep walls [13.718], raw ['SAT'], methods ['kissat-lane'], verify ['ok'], failures [])

`SDP_106_15_2616` (exp SAT):
  - default: Wave-87 prev UNKNOWN — | cap4 UNKNOWN — (tier unknown) → cand5 UNKNOWN — (tier unknown, cap 30s, rep walls [30.029], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: Wave-87 prev UNKNOWN — | cap4 UNKNOWN — (tier unknown) → cand5 UNKNOWN — (tier unknown, cap 30s, rep walls [30.227], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])

- **factorize competitive tier (tasked watch):** tier=`unverified`, verdict=UNSAT, wall=19.072s, methods=['kissat-lane'], cap=60s. Proof-backed conversion (expected sometimes) did **not** occur in this capture — the cell remains unverified via kissat-lane, same tier as Wave-87 (19.293s) and cap4 (25.89s, tier unverified). No tier flip vs cap4 or Wave-87 baseline tier field.

- Kissat-lane winner cells (methods containing 'kissat'): factorize-1022117/competitive UNSAT 19.072s methods=['kissat-lane']; adv_gc_n200_k12_UNSAT_s42/competitive UNSAT 13.162s methods=['kissat-lane']; adv_gc_n100_k10_UNSAT_s42/competitive UNSAT 0.615s methods=['kissat-lane', 'kissat-lane', 'kissat-lane']; SDP_96_14_3612/competitive SAT 13.718s methods=['kissat-lane']; schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2/competitive SAT 16.844s methods=['kissat-lane']; Medium-result_b14.af_285/competitive SAT 4.009s methods=['kissat-lane', 'kissat-lane', 'kissat-lane'].
- Satsuma-lane winner cells (methods containing 'satsuma'): toughsat_22bits_0/competitive SAT 8.095s methods=['satsuma-lane', 'portfolio-stable', 'satsuma-lane']; clique_n5_k10/competitive UNSAT 2.11s methods=['satsuma-lane', 'satsuma-lane', 'satsuma-lane']; homer20/competitive UNSAT 0.061s methods=['satsuma-lane', 'satsuma-lane', 'satsuma-lane']; rphp_p25_r25/competitive UNSAT 0.157s methods=['satsuma-lane', 'satsuma-lane', 'satsuma-lane']; php_sudoku_p20_h19/competitive UNSAT 0.078s methods=['satsuma-lane', 'satsuma-lane', 'satsuma-lane'].
- Winner-method tallies over all reps: {'': 56, 'feature-transform': 3, 'xor-gauss': 6, 'default-clone': 18, 'kissat-lane': 10, 'satsuma-lane': 14, 'portfolio-stable': 1, 'preprocessed-cdcl': 3, 'binary-factor': 3, 'seqbest-cdcl': 12}.

## 4. Per-instance results (candidate vs Wave-87 baseline, with recapture4 verdict/wall for reference)

| # | instance | exp | default this | default Wave-87 | default cap4 | competitive this | competitive Wave-87 | competitive cap4 |
|---|---|---|---|---|---|---|---|---|
| 1 | xor_op_n40_d3 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN | UNSAT 1.006 med3 (unverif.) [feature-transform] | UNSAT 1.69 | UNSAT 2.247 |
| 2 | or_randxor_k3_n600_m600 | UNSAT | UNKNOWN (unknown, cap 60s) | UNKNOWN — | UNKNOWN | UNSAT 0.028 med3 (unverif.) [xor-gauss] | UNSAT 0.028 | UNSAT 0.036 |
| 3 | lightsout_sat_23_unbounded_direct_random50_2_unsat | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN | UNSAT 0.019 med3 (unverif.) [xor-gauss] | UNSAT 0.024 | UNSAT 0.03 |
| 4 | simon-r22-1 | SAT | SAT 0.017 med3 (proof) | SAT 0.02 | SAT 0.018 | SAT 0.026 med3 (proof) [default-clone] | SAT 0.03 | SAT 0.027 |
| 5 | simon-r20-0 | SAT | SAT 0.014 med3 (proof) | SAT 0.021 | SAT 0.015 | SAT 0.024 med3 (proof) [default-clone] | SAT 0.027 | SAT 0.024 |
| 6 | factorize-1022117 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN | UNSAT 19.072 (unverif.) [kissat-lane] | UNSAT 19.293 | UNSAT 25.89 |
| 7 | toughsat_22bits_0 | SAT | SAT 12.772 (proof) | SAT 12.337 | SAT 12.284 | SAT 8.095 med3 (proof) [portfolio-stable,satsuma-lane] | SAT 8.267 | SAT 10.689 |
| 8 | gus-md5-08 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN |
| 9 | Carry_Bits_Fast_12 | SAT | UNKNOWN (unknown, cap 60s) | UNKNOWN — | UNKNOWN | SAT 2.5 med3 (proof) [preprocessed-cdcl] | SAT 2.951 | SAT 2.587 |
| 10 | clique_n5_k10 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN | UNSAT 2.11 med3 (unverif.) [satsuma-lane] | UNSAT 2.681 | UNSAT 2.818 |
| 11 | homer20 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN | UNSAT 0.061 med3 (unverif.) [satsuma-lane] | UNSAT 0.122 | UNSAT 0.077 |
| 12 | rphp_p25_r25 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN | UNSAT 0.157 med3 (unverif.) [satsuma-lane] | UNSAT 0.187 | UNSAT 0.205 |
| 13 | php_sudoku_p20_h19 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN | UNSAT 0.078 med3 (unverif.) [satsuma-lane] | UNSAT 0.094 | UNSAT 0.11 |
| 14 | adv_gc_n200_k12_UNSAT_s42 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN | UNSAT 13.162 (unverif.) [kissat-lane] | UNSAT 14.565 | UNSAT 18.221 |
| 15 | adv_gc_n300_k10_UNSAT_s42 | UNSAT | UNSAT 39.465 (unverif.) | UNSAT 43.391 | UNSAT 45.555 | UNSAT 1.765 med3 (unverif.) [binary-factor] | UNSAT 2.041 | UNSAT 2.326 |
| 16 | adv_gc_n100_k10_UNSAT_s42 | UNSAT | UNSAT 11.581 (unverif.) | UNSAT 12.625 | UNSAT 13.292 | UNSAT 0.615 med3 (unverif.) [kissat-lane] | UNSAT 0.782 | UNSAT 1.406 |
| 17 | SDP_96_14_3612 | SAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN | SAT 13.718 (proof) [kissat-lane] | SAT 14.92 | SAT 3.288 |
| 18 | SDP_106_15_2616 | SAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN |
| 19 | mrpp_8x8_20_14 | SAT | SAT 6.28 med3 (proof) | SAT 7.745 | SAT 7.915 | SAT 6.323 med3 (proof) [seqbest-cdcl] | SAT 7.217 | SAT 8.1 |
| 20 | adv_gc_n50_k14_UNSAT_s42 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN |
| 21 | ntil-90d-34 | SAT | SAT 0.68 med3 (proof) | SAT 0.689 | SAT 0.776 | SAT 0.966 med3 (proof) [default-clone] | SAT 0.928 | SAT 0.99 |
| 22 | schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2 | SAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN | SAT 16.844 (proof) [kissat-lane] | SAT 17.755 | SAT 23.523 |
| 23 | constraints_16_0.5_1 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN |
| 24 | Medium-result_b14.af_285 | SAT | SAT 1.138 med3 (proof) | SAT 1.243 | SAT 1.611 | SAT 4.009 med3 (proof) [kissat-lane] | SAT 7.902 | SAT 14.546 |
| 25 | sembuster_4200.af_72 | SAT | SAT 0.722 med3 (proof) | SAT 0.898 | SAT 0.907 | SAT 2.36 med3 (proof) [seqbest-cdcl] | SAT 5.816 | SAT 8.269 |
| 26 | Medium-result_b30.af_61 | SAT | SAT 0.621 med3 (proof) | SAT 0.906 | SAT 0.807 | SAT 1.866 med3 (proof) [seqbest-cdcl] | SAT 1.994 | SAT 2.297 |
| 27 | Medium-result_b29.af_78 | SAT | SAT 0.105 med3 (proof) | SAT 0.112 | SAT 0.126 | SAT 0.367 med3 (proof) [default-clone,seqbest-cdcl] | SAT 0.408 | SAT 0.486 |
| 28 | Medium-result_b30.af_80 | SAT | SAT 0.232 med3 (proof) | SAT 0.243 | SAT 0.301 | SAT 0.924 med3 (proof) [default-clone,seqbest-cdcl] | SAT 1.028 | SAT 1.356 |
| 29 | sum_of_3_cubes_50_bits_91 | SAT | SAT 1.46 med3 (proof) | SAT 1.674 | SAT 1.973 | SAT 1.683 med3 (proof) [default-clone] | SAT 2.126 | SAT 2.09 |
| 30 | sembuster_7500.af_74 | SAT | SAT 0.675 med3 (proof) | SAT 0.794 | SAT 0.901 | SAT 2.603 med3 (proof) [default-clone,seqbest-cdcl] | SAT 7.969 | SAT 10.036 |

## 5. SAT model verification

- SAT rows: 75 (default 34, competitive 41); verify=ok 75, non-ok 0, FAIL rows overall 0.
  - No SAT row with verify != ok.
- Candidate verify_failures (explicit, never dropped): []

## 6. Anomalies, lane displacement & watch items

- **Former self-oracle cells included normally:** rphp_p25_r25 competitive UNSAT 0.157s (Wave-87 prev 0.187s; tier unverified, methods ['satsuma-lane']) matches expected UNSAT and the Wave-83 construction proof; adv_gc_n50_k14 default UNKNOWN / competitive UNKNOWN at caps 30s/30s (no verdict claimed where UNKNOWN). Zero-mismatch statement in §3 is unscoped (all solved cells counted, Wave-83 settlements) — and no mismatch occurred to state.
- **Lane displacement / flips (default):** vs Wave-87 gains 0, losses 0, verdict flips 0, >2x slower 0, >2x faster 0; vs cap4 gains 0, losses 0, verdict flips 0, tier flips 0, >2x slower 0, >2x faster 0. Named items verbatim in §3.
- **Lane displacement / flips (competitive):** vs Wave-87 gains 0, losses 0, verdict flips 0, >2x slower 0, >2x faster 2; vs cap4 gains 0, losses 0, verdict flips 0, tier flips 0, >2x slower 1, >2x faster 5. Named items verbatim in §3.
`factorize-1022117` (exp UNSAT):
  - default: Wave-87 prev UNKNOWN — | cap4 UNKNOWN — (tier unknown) → cand5 UNKNOWN — (tier unknown, cap 30s, rep walls [30.013], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: Wave-87 prev UNSAT 19.293s | cap4 UNSAT 25.89s (tier unverified) → cand5 UNSAT 19.072s (tier unverified, cap 60s, rep walls [19.072], raw ['UNSAT'], methods ['kissat-lane'], verify ['not-sat'], failures [])
`SDP_96_14_3612` (exp SAT):
  - default: Wave-87 prev UNKNOWN — | cap4 UNKNOWN — (tier unknown) → cand5 UNKNOWN — (tier unknown, cap 30s, rep walls [30.025], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: Wave-87 prev SAT 14.92s | cap4 SAT 3.288s (tier proof-backed) → cand5 SAT 13.718s (tier proof-backed, cap 60s, rep walls [13.718], raw ['SAT'], methods ['kissat-lane'], verify ['ok'], failures [])
`SDP_106_15_2616` (exp SAT):
  - default: Wave-87 prev UNKNOWN — | cap4 UNKNOWN — (tier unknown) → cand5 UNKNOWN — (tier unknown, cap 30s, rep walls [30.029], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: Wave-87 prev UNKNOWN — | cap4 UNKNOWN — (tier unknown) → cand5 UNKNOWN — (tier unknown, cap 30s, rep walls [30.227], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
`schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2` (exp SAT):
  - default: Wave-87 prev UNKNOWN — | cap4 UNKNOWN — (tier unknown) → cand5 UNKNOWN — (tier unknown, cap 30s, rep walls [30.056], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: Wave-87 prev SAT 17.755s | cap4 SAT 23.523s (tier proof-backed) → cand5 SAT 16.844s (tier proof-backed, cap 30s, rep walls [16.844], raw ['SAT'], methods ['kissat-lane'], verify ['ok'], failures [])
`adv_gc_n50_k14_UNSAT_s42` (exp UNSAT):
  - default: Wave-87 prev UNKNOWN — | cap4 UNKNOWN — (tier unknown) → cand5 UNKNOWN — (tier unknown, cap 30s, rep walls [30.019], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: Wave-87 prev UNKNOWN — | cap4 UNKNOWN — (tier unknown) → cand5 UNKNOWN — (tier unknown, cap 30s, rep walls [30.065], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
`rphp_p25_r25` (exp UNSAT):
  - default: Wave-87 prev UNKNOWN — | cap4 UNKNOWN — (tier unknown) → cand5 UNKNOWN — (tier unknown, cap 30s, rep walls [30.028], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: Wave-87 prev UNSAT 0.187s | cap4 UNSAT 0.205s (tier unverified) → cand5 UNSAT 0.157s (tier unverified, cap 60s, rep walls [0.157, 0.171, 0.14], raw ['UNSAT', 'UNSAT', 'UNSAT'], methods ['satsuma-lane', 'satsuma-lane', 'satsuma-lane'], verify ['not-sat', 'not-sat', 'not-sat'], failures [])
`sembuster_7500.af_74` (exp SAT):
  - default: Wave-87 prev SAT 0.794s | cap4 SAT 0.901s (tier proof-backed) → cand5 SAT 0.675s (tier proof-backed, cap 60s, rep walls [0.675, 0.676, 0.67], raw ['SAT', 'SAT', 'SAT'], methods ['', '', ''], verify ['ok', 'ok', 'ok'], failures [])
  - competitive: Wave-87 prev SAT 7.969s | cap4 SAT 10.036s (tier proof-backed) → cand5 SAT 2.603s (tier proof-backed, cap 60s, rep walls [2.559, 2.659, 2.603], raw ['SAT', 'SAT', 'SAT'], methods ['default-clone', 'seqbest-cdcl', 'default-clone'], verify ['ok', 'ok', 'ok'], failures [])
- **Sentinels:** lines in §1 from runner log (pre + post); meta mode=unpatched SENTINEL_BASELINE_S=1.66; watchdog_killed=False; runner rc=0. Pre-sentinel PASS on first attempt (no recalibration used).
- **Kissat resolution proof:** no `--kissat` solver flag was passed (argv patterns in details are exactly the two documented shapes), parent env had no SYNSAT_KISSAT (env_scrubbed=[] on all 126 detail rows), and beside-exe `build\kissat.exe` (sha256 in §1) is the intended resolution. Kissat-related detail keys present: ['kissat_ms']; lane corroboration is via `search_method kissat[-proof]-lane` stats lines in stdout tails where present.
- **WSL DebianSlim:** Stopped at preflight. Runner identity probe (`kissat_version='4.0.4'` in runner identity line) may start DebianSlim; at post-campaign check it was already Stopped (idle shutdown after the probe). An explicit `wsl --terminate DebianSlim` was then issued post-campaign (rc=0) and Stopped verified again, docker-desktop untouched (Running throughout). No WSL kissat cells ran (solvers are the two native synsat arms only).
- Satsuma resolution distinct values in details: paths=['C:\\Users\\Carson\\AppData\\Local\\Temp\\opencode\\controlcap5\\src\\build\\satsuma.exe'], sources=['beside-exe'], shas=['d1c7cea80b2cf58a64caaf31b9e22cdc0b5853319839d8aefafb16a7fe87b860']. Kissat-related detail keys present: ['kissat_ms']

## 7. Timing accounting

- Campaign launcher elapsed: 1005.0s (2026-12-12T06:09:33-07:00 → 2026-12-12T06:26:18-07:00); runner DONE wall=998.9s. Single segment, no resume/interruption.
- Sum of solver walls, all reps: 929.552s by arm {'synsat-competitive': 289.242, 'synsat-default': 640.31}.
- Sentinel lines (see §1). Total rows 126.

## 8. Output files & repo state

- `capture/candidate_control_42a25de.json` (69,138 B, sha256 `4d54e201b7941af8252a4192be2524d4e085c17c68500bf1288e5faa0fe14b4b`): schema-identical to controlcap4 candidate (`candidate_control_4223889.json`; top-level/arm/instance key order verified identical in generation check, schema string updated to `candidate_control_42a25de`), NOT promoted.
- `capture/run1/results.csv` + `details.jsonl` + `notes.jsonl` + `summary.md`; `capture/run1_runner.log`; `capture/run1_launch_meta.json`; `capture/preflight.json`; `capture/build.log`; `capture/build.bat`; `capture/run_with_watchdog.py`; `capture/run_bench_patched.py` (staged for at-most-one recalibration, not used — meta mode is unpatched); `capture/gen_candidate.py`; `capture/gen_report.py`; `capture/launcher_stdout.log`; `capture/frozen30_manifest_order.txt`.
- Clone post-run (checked at report generation 2026-12-12T06:27:24-07:00): HEAD 42a25de65966a631e514b7ca737c9c0c81c8326b, porcelain 'empty'. Real repo post-run: HEAD 42a25de65966a631e514b7ca737c9c0c81c8326b, porcelain 'empty' — no edits/commits made there, and this candidate was **not promoted** into the repo manifest.
