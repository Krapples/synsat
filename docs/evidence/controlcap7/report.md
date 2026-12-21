# Timed control re-capture #7 — Wave 108 (20fa80a)

Candidate capture only — **not promoted** into the repo manifest. The real repo `C:\Users\Carson\Downloads\synsat` was not edited or committed to.

## 1. Setup proofs

- Clone: fresh `git clone C:\Users\Carson\Downloads\synsat %LOCALAPPDATA%\Temp\opencode\controlcap7\src` at HEAD `20fa80a59cdc81c54290de1498c4f76a98effba0` (Wave 108), porcelain empty before and after (build dir gitignored). Real repo HEAD `20fa80a59cdc81c54290de1498c4f76a98effba0`, porcelain 'empty' at preflight.
- Build: isolated `controlcap7\src\build`, Ninja Release, VS 2026 (VS18 Community) bundled CMake cmake version 4.3.1-msvc1 / Ninja 1.13.2 under `vcvars64.bat` via `cmd /c`, VS Installer dir prepended to PATH for vswhere (`capture/build.bat`, log `capture/build.log`, rc=0, configured with `-DSYNSAT_SATSUMA_EXE=C:\Users\Carson\Downloads\synsat-bench\bin\satsuma.exe -DSYNSAT_KISSAT_EXE=C:\Users\Carson\AppData\Local\Temp\opencode\kissatlane\kissat.exe`).
- Exe: `controlcap7\src\build\synsat.exe`, 1,264,640 B, sha256 `2ad22c6787c3de0fb066f6fb140be3819ecd1e1f01ab1c0a50cca2a07da5d408`. `--version`: `synsat version 0.9.0 git 20fa80a59cdc81c54290de1498c4f76a98effba0 build Release` — stamp equals 20fa80a full HEAD exactly (STOP condition not triggered).
- Beside-exe packaging (POST_BUILD, both verified in build.log + on disk + sha): satsuma source `C:\Users\Carson\Downloads\synsat-bench\bin\satsuma.exe` sha256 `d1c7cea80b2cf58a64caaf31b9e22cdc0b5853319839d8aefafb16a7fe87b860` → beside `C:\Users\Carson\AppData\Local\Temp\opencode\controlcap7\src\build\satsuma.exe` sha256 `d1c7cea80b2cf58a64caaf31b9e22cdc0b5853319839d8aefafb16a7fe87b860` (match=True); kissat source `C:\Users\Carson\AppData\Local\Temp\opencode\kissatlane\kissat.exe` sha256 `3ad30131a30f0a8162180670e16c4fce22d738627ab78fd904eca5c3455269cf` → beside `C:\Users\Carson\AppData\Local\Temp\opencode\controlcap7\src\build\kissat.exe` sha256 `3ad30131a30f0a8162180670e16c4fce22d738627ab78fd904eca5c3455269cf` (match=True, beside `--version` `4.0.4`). Expected prefixes confirmed: satsuma `d1c7cea8…`, kissat `3ad30131…`.
- Runner: clone `tools/satcomp_bench.py` sha256 `d7ecb96228a7b0b1789e74b1750c8f68fa6bbe966423577d4c42983c2a3a47e8` (real-repo file identical: True). Gates: `--require-head 20fa80a59cdc81c54290de1498c4f76a98effba0 --require-clean-tree --assert-satsuma --post-sentinel`, sentinel baseline unpatched 1.66s (band ±30%) unless recalibration was needed (see §1 sentinel lines and meta mode).
- Runner args actually used (watchdog cmd, `capture/run1_launch_meta.json`): `C:\Users\Carson\.pyenv\pyenv-win\versions\3.15.2\python.exe -u C:\Users\Carson\AppData\Local\Temp\opencode\controlcap7\src\tools\satcomp_bench.py --corpus C:\Users\Carson\AppData\Local\Temp\opencode\controlcap7\src\tools\frozen30 --work-dir C:\Users\Carson\AppData\Local\Temp\opencode\controlcap7\capture\run1 --instances-file C:\Users\Carson\AppData\Local\Temp\opencode\controlcap7\capture\frozen30_manifest_order.txt --manifest-caps C:\Users\Carson\AppData\Local\Temp\opencode\controlcap7\src\tools\frozen30\manifest.json --solvers synsat-default,synsat-competitive --competitive-style competitive-shadow --synsat C:\Users\Carson\AppData\Local\Temp\opencode\controlcap7\src\build\synsat.exe --satsuma C:\Users\Carson\AppData\Local\Temp\opencode\controlcap7\src\build\satsuma.exe --median-under-s 10 --median-reps 3 --no-permute-reps --stats-json --require-head 20fa80a59cdc81c54290de1498c4f76a98effba0 --require-clean-tree --assert-satsuma --post-sentinel --output results.csv`. Note `--satsuma` points at the beside-exe copy itself, so the `--assert-satsuma` intended path equals the beside-exe prediction (source=beside-exe is the intended resolution, per task).
- Manifest: clone sha256 `b1381cc70edfb38c42bc3803fd56c3aa62a379859b1ebebdc89849a89bf38b88` (LF checkout) vs real worktree `be8bab2aa95c373c5a0fb5d9783a30846130f35daca30470abff757222220b33` (CRLF bytes; parsed JSON is the Wave-87 promoted baseline (controlcap3 candidate), `measured_at` 2026-12-11 (Wave 87 promotion, candidate controlcap3), binary git 2411226410deaf54879cf38da367ff06873c4a87; caps are the current Wave-78/87 promoted caps via `--manifest-caps`). Frozen30 xz sha verify at preflight: 30/30 verified against `sha256_xz`+`bytes_xz`, bad=[].
- Quiet prechecks: no synsat/kissat/cmake/cl/link/ninja/ctest processes (rc=1, empty); DebianSlim Stopped in `wsl --list --verbose` at preflight (2026-12-12T10:10:50-07:00), docker-desktop per preflight wsl list (see preflight.json). WSL note: the runner's identity probe (`kissat_version='4.0.4'`) may start DebianSlim; post-campaign handling in §6. No SYNSAT_* env vars in parent env (keys=[]).

Sentinel lines from runner log:
- `[2026-12-12T10:11:01-07:00] sentinel PASS median=1.550s runs=[1.591, 1.544, 1.550] baseline=1.66s drift=-6.6% cnf=sentinel_php10_9.cnf PHP(10,9) seed=37037`
- `[2026-12-12T10:29:40-07:00] post-sentinel PASS median=1.666s runs=[1.666, 1.684, 1.661] baseline=1.66s drift=+0.4% (after campaign)`

## 2. Campaign protocol

- Campaign single segment: 2026-12-12T10:10:54-07:00 → 2026-12-12T10:29:40-07:00, runner pid=14360, rc=0, watchdog_killed=False, launcher elapsed 1125.7s, runner DONE wall=1118.1s, mode=unpatched SENTINEL_BASELINE_S=1.66. unpatched 1.66s baseline, pre-sentinel PASS on first attempt (no recalibrated_baseline.txt). Log `capture/run1_runner.log`; raw outputs `capture/run1/` (results.csv, details.jsonl, notes.jsonl, summary.md).
- Arms: plain default `synsat.exe --stats --stats-json --time-limit <cap>`; competitive-shadow `synsat.exe --competitive --router-shadow --stats --stats-json --time-limit <cap>` (verified from per-row argv in details; kissat/satsuma lanes enter only via solver-side beside-exe resolution). Median-under-10 x3 identity: `--median-under-s 10 --median-reps 3 --no-permute-reps`. Caps: `--manifest-caps` (per-instance manifest caps). External watchdog: per-cell cap+60s kill (`capture/run_with_watchdog.py`); runner-internal kill at limit+25s. No watchdog kill occurred.

## 3. Headline counts (vs Wave-87 promoted baseline in manifest synsat_* fields (candidate previous_* = Wave-87))

| arm | Wave-87 prev | this candidate | proof-backed | unverified | other-tier solved | UNKNOWN | errors/missing | PAR-2 prev→this |
|---|---|---|---|---|---|---|---|---|
| default | 14/30 | **14/30** | 12 (SAT 12 + UNSAT 0) | 2 (SAT 0 + UNSAT 2) | 0 | 16 | 0 | 1162.698 → 1173.266 |
| competitive | 26/30 | **26/30** | 15 (SAT 15 + UNSAT 0) | 11 (SAT 0 + UNSAT 11) | 0 | 4 | 0 | 360.845 → 379.694 |

- PAR-2 vs recapture5 candidate: default 1155.762 (cap5) → 1173.266 (cap7); competitive 340.381 (cap5) → 379.694 (cap7).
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
- >2x slower both-solved (1): `factorize-1022117` x3.11 (19.293 → 60.091s)
- >2x faster both-solved (4): `Carry_Bits_Fast_12` x0.38 (2.951 → 1.119s); `SDP_96_14_3612` x0.16 (14.92 → 2.346s); `sembuster_4200.af_72` x0.50 (5.816 → 2.905s); `sembuster_7500.af_74` x0.43 (7.969 → 3.407s)

### Deltas vs recapture5 candidate (`candidate_control_42a25de.json`)

#### default vs cap5
- Gains (UNKNOWN→solved, 0): none
- Losses (solved→UNKNOWN, 0): none
- Verdict flips SAT↔UNSAT (0): none
- Trust-tier flips both-solved (0): none
- >2x slower both-solved (0): none
- >2x faster both-solved (0): none

#### competitive vs cap5
- Gains (UNKNOWN→solved, 0): none
- Losses (solved→UNKNOWN, 0): none
- Verdict flips SAT↔UNSAT (0): none
- Trust-tier flips both-solved (0): none
- >2x slower both-solved (1): `factorize-1022117` x3.15 (19.072 → 60.091s)
- >2x faster both-solved (2): `Carry_Bits_Fast_12` x0.45 (2.5 → 1.119s); `SDP_96_14_3612` x0.17 (13.718 → 2.346s)

Tasked watch instances:
`schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2` (exp SAT):
  - default: Wave-87 prev UNKNOWN — | cap5 UNKNOWN — (tier unknown) → cand7 UNKNOWN — (tier unknown, cap 30s, rep walls [30.058], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: Wave-87 prev SAT 17.755s | cap5 SAT 16.844s (tier proof-backed) → cand7 SAT 19.915s (tier proof-backed, cap 30s, rep walls [19.915], raw ['SAT'], methods ['kissat-seed-lane'], verify ['ok'], failures [])

`factorize-1022117` (exp UNSAT):
  - default: Wave-87 prev UNKNOWN — | cap5 UNKNOWN — (tier unknown) → cand7 UNKNOWN — (tier unknown, cap 30s, rep walls [30.028], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: Wave-87 prev UNSAT 19.293s | cap5 UNSAT 19.072s (tier unverified) → cand7 UNSAT 60.091s (tier unverified, cap 60s, rep walls [60.091], raw ['UNSAT'], methods ['kissat-seed-lane'], verify ['not-sat'], failures [])

`SDP_96_14_3612` (exp SAT):
  - default: Wave-87 prev UNKNOWN — | cap5 UNKNOWN — (tier unknown) → cand7 UNKNOWN — (tier unknown, cap 30s, rep walls [30.03], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: Wave-87 prev SAT 14.92s | cap5 SAT 13.718s (tier proof-backed) → cand7 SAT 2.346s (tier proof-backed, cap 60s, rep walls [2.346, 2.393, 2.339], raw ['SAT', 'SAT', 'SAT'], methods ['kissat-proof-lane', 'kissat-proof-lane', 'kissat-proof-lane'], verify ['ok', 'ok', 'ok'], failures [])

`SDP_106_15_2616` (exp SAT):
  - default: Wave-87 prev UNKNOWN — | cap5 UNKNOWN — (tier unknown) → cand7 UNKNOWN — (tier unknown, cap 30s, rep walls [30.029], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: Wave-87 prev UNKNOWN — | cap5 UNKNOWN — (tier unknown) → cand7 UNKNOWN — (tier unknown, cap 30s, rep walls [30.178], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])

- **factorize competitive tier (tasked watch):** tier=`unverified`, verdict=UNSAT, wall=60.091s, methods=['kissat-seed-lane'], cap=60s. Proof-backed conversion did **not** occur in this capture: cap7 tier=unverified verdict=UNSAT wall=60.091s methods=['kissat-seed-lane'] rep_walls=[60.091] cap=60s; preference stats=[factorize-1022117 rep1 method=kissat-seed-lane tier=unverified status=UNSAT wall=60.091s waited=True converted=False fell_back=True wait_s=38.7349669 est_s=38.6777176]; vs cap5 tier=unverified verdict=UNSAT wall=19.072s; vs Wave-87 prev verdict=UNSAT wall=19.293s. Wave-108 emit path (verified Kissat proofs emitted instead of discard+re-solve) is the mechanism under test at the 60s cap; in-corpus outcome is as stated here (pref rows above are the stats-field evidence, converted/fell_back counted corpus-wide in §3).

- **Proof-lane preference conversions corpus-wide (from stats fields):** stats_json kissat_proof_preference_*: rows_with_any_pref_field=1 (waited=1, converted=0, fell_back=1); converted_rows=[none]; all_pref_rows=[factorize-1022117 rep1 method=kissat-seed-lane tier=unverified status=UNSAT wall=60.091s waited=True converted=False fell_back=True wait_s=38.7349669 est_s=38.6777176]; stderr_tail converted=1 cross-check count=0 (agree_with_stats=True); direct kissat-proof-lane wins (distinct from preference conversions) rows=8 [Carry_Bits_Fast_12 rep1 SAT tier=proof-backed wall=1.031s; Carry_Bits_Fast_12 rep2 SAT tier=proof-backed wall=1.119s; Carry_Bits_Fast_12 rep3 SAT tier=proof-backed wall=1.134s; SDP_96_14_3612 rep1 SAT tier=proof-backed wall=2.346s; SDP_96_14_3612 rep2 SAT tier=proof-backed wall=2.393s; SDP_96_14_3612 rep3 SAT tier=proof-backed wall=2.339s; Medium-result_b14.af_285 rep1 SAT tier=proof-backed wall=4.979s; Medium-result_b14.af_285 rep3 SAT tier=proof-backed wall=4.93s].
- Kissat-lane winner cells (methods containing 'kissat'): factorize-1022117/competitive UNSAT 60.091s methods=['kissat-seed-lane']; Carry_Bits_Fast_12/competitive SAT 1.119s methods=['kissat-proof-lane', 'kissat-proof-lane', 'kissat-proof-lane']; adv_gc_n100_k10_UNSAT_s42/competitive UNSAT 0.656s methods=['kissat-lane', 'kissat-lane', 'kissat-seed-lane']; SDP_96_14_3612/competitive SAT 2.346s methods=['kissat-proof-lane', 'kissat-proof-lane', 'kissat-proof-lane']; schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2/competitive SAT 19.915s methods=['kissat-seed-lane']; Medium-result_b14.af_285/competitive SAT 4.93s methods=['kissat-proof-lane', 'kissat-lane', 'kissat-proof-lane'].
- Satsuma-lane winner cells (methods containing 'satsuma'): toughsat_22bits_0/competitive SAT 9.215s methods=['satsuma-lane', 'satsuma-lane', 'satsuma-lane']; clique_n5_k10/competitive UNSAT 2.502s methods=['satsuma-lane', 'satsuma-lane', 'satsuma-lane']; homer20/competitive UNSAT 0.061s methods=['satsuma-lane', 'satsuma-lane', 'satsuma-lane']; rphp_p25_r25/competitive UNSAT 0.155s methods=['satsuma-lane', 'satsuma-lane', 'satsuma-lane']; php_sudoku_p20_h19/competitive UNSAT 0.076s methods=['satsuma-lane', 'satsuma-lane', 'satsuma-lane'].
- Winner-method tallies over all reps: {'': 56, 'feature-transform': 3, 'xor-gauss': 6, 'default-clone': 19, 'kissat-seed-lane': 3, 'satsuma-lane': 15, 'kissat-proof-lane': 8, 'binary-factor': 4, 'kissat-lane': 3, 'seqbest-cdcl': 11}.

## 4. Per-instance results (candidate vs Wave-87 baseline, with recapture5 verdict/wall for reference)

| # | instance | exp | default this | default Wave-87 | default cap5 | competitive this | competitive Wave-87 | competitive cap5 |
|---|---|---|---|---|---|---|---|---|
| 1 | xor_op_n40_d3 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN | UNSAT 0.984 med3 (unverif.) [feature-transform] | UNSAT 1.69 | UNSAT 1.006 |
| 2 | or_randxor_k3_n600_m600 | UNSAT | UNKNOWN (unknown, cap 60s) | UNKNOWN — | UNKNOWN | UNSAT 0.027 med3 (unverif.) [xor-gauss] | UNSAT 0.028 | UNSAT 0.028 |
| 3 | lightsout_sat_23_unbounded_direct_random50_2_unsat | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN | UNSAT 0.019 med3 (unverif.) [xor-gauss] | UNSAT 0.024 | UNSAT 0.019 |
| 4 | simon-r22-1 | SAT | SAT 0.017 med3 (proof) | SAT 0.02 | SAT 0.017 | SAT 0.025 med3 (proof) [default-clone] | SAT 0.03 | SAT 0.026 |
| 5 | simon-r20-0 | SAT | SAT 0.016 med3 (proof) | SAT 0.021 | SAT 0.014 | SAT 0.025 med3 (proof) [default-clone] | SAT 0.027 | SAT 0.024 |
| 6 | factorize-1022117 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN | UNSAT 60.091 (unverif.) [kissat-seed-lane] | UNSAT 19.293 | UNSAT 19.072 |
| 7 | toughsat_22bits_0 | SAT | SAT 14.614 (proof) | SAT 12.337 | SAT 12.772 | SAT 9.215 med3 (proof) [satsuma-lane] | SAT 8.267 | SAT 8.095 |
| 8 | gus-md5-08 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN |
| 9 | Carry_Bits_Fast_12 | SAT | UNKNOWN (unknown, cap 60s) | UNKNOWN — | UNKNOWN | SAT 1.119 med3 (proof) [kissat-proof-lane] | SAT 2.951 | SAT 2.5 |
| 10 | clique_n5_k10 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN | UNSAT 2.502 med3 (unverif.) [satsuma-lane] | UNSAT 2.681 | UNSAT 2.11 |
| 11 | homer20 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN | UNSAT 0.061 med3 (unverif.) [satsuma-lane] | UNSAT 0.122 | UNSAT 0.061 |
| 12 | rphp_p25_r25 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN | UNSAT 0.155 med3 (unverif.) [satsuma-lane] | UNSAT 0.187 | UNSAT 0.157 |
| 13 | php_sudoku_p20_h19 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN | UNSAT 0.076 med3 (unverif.) [satsuma-lane] | UNSAT 0.094 | UNSAT 0.078 |
| 14 | adv_gc_n200_k12_UNSAT_s42 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN | UNSAT 15.79 (unverif.) [binary-factor] | UNSAT 14.565 | UNSAT 13.162 |
| 15 | adv_gc_n300_k10_UNSAT_s42 | UNSAT | UNSAT 52.292 (unverif.) | UNSAT 43.391 | UNSAT 39.465 | UNSAT 1.857 med3 (unverif.) [binary-factor] | UNSAT 2.041 | UNSAT 1.765 |
| 16 | adv_gc_n100_k10_UNSAT_s42 | UNSAT | UNSAT 11.808 (unverif.) | UNSAT 12.625 | UNSAT 11.581 | UNSAT 0.656 med3 (unverif.) [kissat-lane,kissat-seed-lane] | UNSAT 0.782 | UNSAT 0.615 |
| 17 | SDP_96_14_3612 | SAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN | SAT 2.346 med3 (proof) [kissat-proof-lane] | SAT 14.92 | SAT 13.718 |
| 18 | SDP_106_15_2616 | SAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN |
| 19 | mrpp_8x8_20_14 | SAT | SAT 6.302 med3 (proof) | SAT 7.745 | SAT 6.28 | SAT 6.691 med3 (proof) [seqbest-cdcl] | SAT 7.217 | SAT 6.323 |
| 20 | adv_gc_n50_k14_UNSAT_s42 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN |
| 21 | ntil-90d-34 | SAT | SAT 0.719 med3 (proof) | SAT 0.689 | SAT 0.68 | SAT 1.029 med3 (proof) [default-clone] | SAT 0.928 | SAT 0.966 |
| 22 | schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2 | SAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN | SAT 19.915 (proof) [kissat-seed-lane] | SAT 17.755 | SAT 16.844 |
| 23 | constraints_16_0.5_1 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN |
| 24 | Medium-result_b14.af_285 | SAT | SAT 1.905 med3 (proof) | SAT 1.243 | SAT 1.138 | SAT 4.93 med3 (proof) [kissat-lane,kissat-proof-lane] | SAT 7.902 | SAT 4.009 |
| 25 | sembuster_4200.af_72 | SAT | SAT 1.143 med3 (proof) | SAT 0.898 | SAT 0.722 | SAT 2.905 med3 (proof) [seqbest-cdcl] | SAT 5.816 | SAT 2.36 |
| 26 | Medium-result_b30.af_61 | SAT | SAT 0.965 med3 (proof) | SAT 0.906 | SAT 0.621 | SAT 2.354 med3 (proof) [seqbest-cdcl] | SAT 1.994 | SAT 1.866 |
| 27 | Medium-result_b29.af_78 | SAT | SAT 0.167 med3 (proof) | SAT 0.112 | SAT 0.105 | SAT 0.438 med3 (proof) [default-clone,seqbest-cdcl] | SAT 0.408 | SAT 0.367 |
| 28 | Medium-result_b30.af_80 | SAT | SAT 0.372 med3 (proof) | SAT 0.243 | SAT 0.232 | SAT 1.145 med3 (proof) [default-clone] | SAT 1.028 | SAT 0.924 |
| 29 | sum_of_3_cubes_50_bits_91 | SAT | SAT 1.656 med3 (proof) | SAT 1.674 | SAT 1.46 | SAT 1.932 med3 (proof) [default-clone] | SAT 2.126 | SAT 1.683 |
| 30 | sembuster_7500.af_74 | SAT | SAT 1.29 med3 (proof) | SAT 0.794 | SAT 0.675 | SAT 3.407 med3 (proof) [default-clone] | SAT 7.969 | SAT 2.603 |

## 5. SAT model verification

- SAT rows: 77 (default 34, competitive 43); verify=ok 77, non-ok 0, FAIL rows overall 0.
  - No SAT row with verify != ok.
- Candidate verify_failures (explicit, never dropped): []

## 6. Anomalies, lane displacement & watch items

- **Former self-oracle cells included normally:** rphp_p25_r25 competitive UNSAT 0.155s (Wave-87 prev 0.187s; tier unverified, methods ['satsuma-lane']) matches expected UNSAT and the Wave-83 construction proof; adv_gc_n50_k14 default UNKNOWN / competitive UNKNOWN at caps 30s/30s (no verdict claimed where UNKNOWN). Zero-mismatch statement in §3 is unscoped (all solved cells counted, Wave-83 settlements) — **No mismatch to state explicitly** — both lists are empty..
- **Lane displacement / flips (default):** vs Wave-87 gains 0, losses 0, verdict flips 0, >2x slower 0, >2x faster 0; vs cap5 gains 0, losses 0, verdict flips 0, tier flips 0, >2x slower 0, >2x faster 0. Named items verbatim in §3.
- **Lane displacement / flips (competitive):** vs Wave-87 gains 0, losses 0, verdict flips 0, >2x slower 1, >2x faster 4; vs cap5 gains 0, losses 0, verdict flips 0, tier flips 0, >2x slower 1, >2x faster 2. Named items verbatim in §3.
- **Slot-displacement check vs cap5 (solved in cap5 -> UNKNOWN in cap7, named): default: solved_in_cap5_but_UNKNOWN_now=none; competitive: solved_in_cap5_but_UNKNOWN_now=none.**
`factorize-1022117` (exp UNSAT):
  - default: Wave-87 prev UNKNOWN — | cap5 UNKNOWN — (tier unknown) → cand7 UNKNOWN — (tier unknown, cap 30s, rep walls [30.028], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: Wave-87 prev UNSAT 19.293s | cap5 UNSAT 19.072s (tier unverified) → cand7 UNSAT 60.091s (tier unverified, cap 60s, rep walls [60.091], raw ['UNSAT'], methods ['kissat-seed-lane'], verify ['not-sat'], failures [])
`SDP_96_14_3612` (exp SAT):
  - default: Wave-87 prev UNKNOWN — | cap5 UNKNOWN — (tier unknown) → cand7 UNKNOWN — (tier unknown, cap 30s, rep walls [30.03], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: Wave-87 prev SAT 14.92s | cap5 SAT 13.718s (tier proof-backed) → cand7 SAT 2.346s (tier proof-backed, cap 60s, rep walls [2.346, 2.393, 2.339], raw ['SAT', 'SAT', 'SAT'], methods ['kissat-proof-lane', 'kissat-proof-lane', 'kissat-proof-lane'], verify ['ok', 'ok', 'ok'], failures [])
`SDP_106_15_2616` (exp SAT):
  - default: Wave-87 prev UNKNOWN — | cap5 UNKNOWN — (tier unknown) → cand7 UNKNOWN — (tier unknown, cap 30s, rep walls [30.029], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: Wave-87 prev UNKNOWN — | cap5 UNKNOWN — (tier unknown) → cand7 UNKNOWN — (tier unknown, cap 30s, rep walls [30.178], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
`schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2` (exp SAT):
  - default: Wave-87 prev UNKNOWN — | cap5 UNKNOWN — (tier unknown) → cand7 UNKNOWN — (tier unknown, cap 30s, rep walls [30.058], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: Wave-87 prev SAT 17.755s | cap5 SAT 16.844s (tier proof-backed) → cand7 SAT 19.915s (tier proof-backed, cap 30s, rep walls [19.915], raw ['SAT'], methods ['kissat-seed-lane'], verify ['ok'], failures [])
`adv_gc_n50_k14_UNSAT_s42` (exp UNSAT):
  - default: Wave-87 prev UNKNOWN — | cap5 UNKNOWN — (tier unknown) → cand7 UNKNOWN — (tier unknown, cap 30s, rep walls [30.028], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: Wave-87 prev UNKNOWN — | cap5 UNKNOWN — (tier unknown) → cand7 UNKNOWN — (tier unknown, cap 30s, rep walls [30.082], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
`rphp_p25_r25` (exp UNSAT):
  - default: Wave-87 prev UNKNOWN — | cap5 UNKNOWN — (tier unknown) → cand7 UNKNOWN — (tier unknown, cap 30s, rep walls [30.03], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: Wave-87 prev UNSAT 0.187s | cap5 UNSAT 0.157s (tier unverified) → cand7 UNSAT 0.155s (tier unverified, cap 60s, rep walls [0.205, 0.155, 0.122], raw ['UNSAT', 'UNSAT', 'UNSAT'], methods ['satsuma-lane', 'satsuma-lane', 'satsuma-lane'], verify ['not-sat', 'not-sat', 'not-sat'], failures [])
`sembuster_7500.af_74` (exp SAT):
  - default: Wave-87 prev SAT 0.794s | cap5 SAT 0.675s (tier proof-backed) → cand7 SAT 1.29s (tier proof-backed, cap 60s, rep walls [1.431, 1.29, 1.255], raw ['SAT', 'SAT', 'SAT'], methods ['', '', ''], verify ['ok', 'ok', 'ok'], failures [])
  - competitive: Wave-87 prev SAT 7.969s | cap5 SAT 2.603s (tier proof-backed) → cand7 SAT 3.407s (tier proof-backed, cap 60s, rep walls [3.407, 3.397, 3.439], raw ['SAT', 'SAT', 'SAT'], methods ['default-clone', 'default-clone', 'default-clone'], verify ['ok', 'ok', 'ok'], failures [])
- **Sentinels:** lines in §1 from runner log (pre + post); meta mode=unpatched SENTINEL_BASELINE_S=1.66; watchdog_killed=False; runner rc=0. unpatched 1.66s baseline, pre-sentinel PASS on first attempt (no recalibrated_baseline.txt).
- **Kissat resolution proof:** no `--kissat` solver flag was passed (argv patterns in details are exactly the two documented shapes), parent env had no SYNSAT_KISSAT (env_scrubbed=[] on all 128 detail rows), and beside-exe `build\kissat.exe` (sha256 in §1) is the intended resolution. Kissat-related detail keys present: ['kissat_ms']; lane corroboration is via `search_method kissat[-proof]-lane` stats lines in stdout tails where present.
- **WSL DebianSlim:** Stopped at preflight. Runner identity probe (`kissat_version='4.0.4'` in runner identity line) may start DebianSlim; post-campaign check (capture/wsl_postcheck.json, 2026-12-12T10:29:55-07:00) found DebianSlim 'Stopped' before an explicit `wsl --terminate DebianSlim` (rc=0), after which state='Stopped' in `wsl --list --verbose`, docker-desktop untouched (see json). No WSL kissat cells ran (solvers are the two native synsat arms only).
- Satsuma resolution distinct values in details: paths=['C:\\Users\\Carson\\AppData\\Local\\Temp\\opencode\\controlcap7\\src\\build\\satsuma.exe'], sources=['beside-exe'], shas=['d1c7cea80b2cf58a64caaf31b9e22cdc0b5853319839d8aefafb16a7fe87b860']. Kissat-related detail keys present: ['kissat_ms']

## 7. Timing accounting

- Campaign launcher elapsed: 1125.7s (2026-12-12T10:10:54-07:00 → 2026-12-12T10:29:40-07:00); runner DONE wall=1118.1s. Single segment, no resume/interruption.
- Sum of solver walls, all reps: 1011.743s by arm {'synsat-competitive': 348.492, 'synsat-default': 663.251}.
- Sentinel lines (see §1). Total rows 128.

## 8. Output files & repo state

- `capture/candidate_control_20fa80a.json` (69,605 B, sha256 `b60754aabe1a1f6db67704a90590682d01a77c5a7558ee273c9cbdfc4ff59f3a`): schema-identical to controlcap5 candidate (`candidate_control_42a25de.json`; top-level/arm/instance key order verified identical, schema string updated to `candidate_control_20fa80a`), NOT promoted.
- `capture/run1/results.csv` + `details.jsonl` + `notes.jsonl` + `summary.md`; `capture/run1_runner.log`; `capture/run1_launch_meta.json`; `capture/preflight.json`; `capture/build.log`; `capture/build.bat`; `capture/run_with_watchdog.py`; `capture/run_bench_patched.py` (staged for at-most-one recalibration, not used — meta mode is unpatched); `capture/gen_candidate.py`; `capture/gen_report.py`; `capture/launcher_stdout.log`; `capture/frozen30_manifest_order.txt`; `capture/wsl_postcheck.py` + `capture/wsl_postcheck.json`.
- Clone post-run (checked at report generation 2026-12-12T10:31:38-07:00): HEAD 20fa80a59cdc81c54290de1498c4f76a98effba0, porcelain 'empty'. Real repo post-run: HEAD 20fa80a59cdc81c54290de1498c4f76a98effba0, porcelain 'empty' — no edits/commits made there, and this candidate was **not promoted** into the repo manifest.
