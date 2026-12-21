# Timed control re-capture #4 — Wave 89 (4223889)

Candidate capture only — **not promoted** into the repo manifest. The real repo `C:\Users\Carson\Downloads\synsat` was not edited or committed to.

## 1. Setup proofs

- Clone: fresh `git clone C:\Users\Carson\Downloads\synsat %LOCALAPPDATA%\Temp\opencode\controlcap4\src` at HEAD `4223889eb3112df9e264a48d50a343bfd9159efe` (Wave 89), porcelain empty before and after (build dir gitignored). Real repo HEAD `4223889eb3112df9e264a48d50a343bfd9159efe`, porcelain `empty`.
- Build: isolated `controlcap4\src\build`, Ninja Release, VS 2026 (VS18 Community) bundled CMake 4.3.1-msvc1 / Ninja 1.13.2 under `vcvars64.bat` via `cmd /c` (`capture/build.bat`, log `capture/build.log`, rc=0 on final incremental retry (first attempt: synsat linked 83/84, one test exe LNK1105 transient lock; retry rc=0 — see build.log)). VS Installer dir prepended to PATH in build.bat (`PATH_HEAD` line is the first line after vcvars); vcvars printed the non-fatal `'vswhere.exe' is not recognized` before the prepend took effect (build unaffected, as in prior captures). Configure args: `-DSYNSAT_SATSUMA_EXE=C:\Users\Carson\Downloads\synsat-bench\bin\satsuma.exe -DSYNSAT_KISSAT_EXE=C:\Users\Carson\AppData\Local\Temp\opencode\kissatlane\kissat.exe` (CMakeCache.txt records both FILEPATHs).
- Exe: `controlcap4\src\build\synsat.exe`, 1,140,736 B, sha256 `8b244436735cf97b0bc09effa68d406e18ea81ad1895a5c040a5ab4f53f12666`. `--version`: `synsat version 0.9.0 git 4223889eb3112df9e264a48d50a343bfd9159efe build Release` — stamp equals 4223889 HEAD exactly (STOP condition not triggered).
- Beside-exe packaging (POST_BUILD, both verified in build.log + on disk + sha): satsuma source `C:\Users\Carson\Downloads\synsat-bench\bin\satsuma.exe` sha256 `d1c7cea80b2cf58a64caaf31b9e22cdc0b5853319839d8aefafb16a7fe87b860` → beside `C:\Users\Carson\AppData\Local\Temp\opencode\controlcap4\src\build\satsuma.exe` sha256 `d1c7cea80b2cf58a64caaf31b9e22cdc0b5853319839d8aefafb16a7fe87b860` (match=True); kissat source `C:\Users\Carson\AppData\Local\Temp\opencode\kissatlane\kissat.exe` sha256 `3ad30131a30f0a8162180670e16c4fce22d738627ab78fd904eca5c3455269cf` → beside `C:\Users\Carson\AppData\Local\Temp\opencode\controlcap4\src\build\kissat.exe` sha256 `3ad30131a30f0a8162180670e16c4fce22d738627ab78fd904eca5c3455269cf` (match=True, beside `--version` = `4.0.4`). Build-log packaging lines quote both source shas.
- Runner: clone `tools/satcomp_bench.py` sha256 `d7ecb96228a7b0b1789e74b1750c8f68fa6bbe966423577d4c42983c2a3a47e8` (real-repo file identical: True). Gates: `--require-head 4223889eb3112df9e264a48d50a343bfd9159efe --require-clean-tree --assert-satsuma --post-sentinel`, no `--env-allow`, no `--skip-sentinel`, no `--no-verify`, no `--limit` override. Parent env had no `SYNSAT_*` keys (preflight `env_SYNSAT_star_keys=[]`).
- Runner args actually used (watchdog cmd, `capture/run1_launch_meta.json`): `C:\Users\Carson\.pyenv\pyenv-win\versions\3.15.2\python.exe -u C:\Users\Carson\AppData\Local\Temp\opencode\controlcap4\src\tools\satcomp_bench.py --corpus C:\Users\Carson\AppData\Local\Temp\opencode\controlcap4\src\tools\frozen30 --work-dir C:\Users\Carson\AppData\Local\Temp\opencode\controlcap4\capture\run1 --instances-file C:\Users\Carson\AppData\Local\Temp\opencode\controlcap4\capture\frozen30_manifest_order.txt --manifest-caps C:\Users\Carson\AppData\Local\Temp\opencode\controlcap4\src\tools\frozen30\manifest.json --solvers synsat-default,synsat-competitive --competitive-style competitive-shadow --synsat C:\Users\Carson\AppData\Local\Temp\opencode\controlcap4\src\build\synsat.exe --satsuma C:\Users\Carson\AppData\Local\Temp\opencode\controlcap4\src\build\satsuma.exe --median-under-s 10 --median-reps 3 --no-permute-reps --stats-json --require-head 4223889eb3112df9e264a48d50a343bfd9159efe --require-clean-tree --assert-satsuma --post-sentinel --output results.csv`. Note `--satsuma` points at the beside-exe copy itself, so the `--assert-satsuma` intended path equals the beside-exe prediction (source=beside-exe is the intended resolution, not a shadow failure; strict assert only additionally checks a leaked parent `SYNSAT_SATSUMA`, of which there was none). There is no runner `--kissat` arg (only `--kissat-script` for the separate WSL kissat solver, not selected); the synsat kissat lane resolves inside the solver as explicit `--kissat` (none) → beside-exe kissat.exe → `$SYNSAT_KISSAT` (unset) → PATH, per `cdcl/main.cpp` resolve_kissat (~L1617-1764). Satsuma likewise resolves beside-exe first inside the solver.
- Manifest: clone sha256 `b1381cc70edfb38c42bc3803fd56c3aa62a379859b1ebebdc89849a89bf38b88` (LF checkout) vs real worktree `be8bab2aa95c373c5a0fb5d9783a30846130f35daca30470abff757222220b33` (CRLF bytes; parsed JSON is the Wave-87 promoted baseline (controlcap3 candidate), `measured_at` 2026-12-11 Wave 87 promotion, binary git 2411226; caps unchanged from that promotion). All 30 frozen30 `.cnf.xz` sha256s verified in preflight (30/30). Applied caps matched manifest on all 121 rows (mismatches=0).
- Quiet prechecks: no synsat/kissat/cmake/cl/link/ninja/ctest processes; DebianSlim Stopped in `wsl --list --verbose` at preflight (2026-12-12T00:57:41-07:00). WSL note: the runner's `compute_identity` calls `kissat_version_string()` unconditionally (WSL `/root/kissat/build/kissat --version`), so the identity probe necessarily starts DebianSlim even though the WSL kissat solver arm is not selected — acceptable per tasking/prior captures; post-campaign distro handling is recorded in §6. The beside-exe Windows kissat.exe lane is separate from that probe. Resume precheck (before relaunch, 2026-12-12T01:12:16-07:00): no synsat/kissat/cmake/cl/satsuma/ninja/link/ctest processes, no SYNSAT_* env keys in the launching shell, clone and real-repo HEAD both 4223889eb3112df9e264a48d50a343bfd9159efe with empty porcelain, exe sha256s unchanged (synsat 8b244436735cf97b0bc09effa68d406e18ea81ad1895a5c040a5ab4f53f12666, satsuma d1c7cea80b2cf58a64caaf31b9e22cdc0b5853319839d8aefafb16a7fe87b860, kissat 3ad30131a30f0a8162180670e16c4fce22d738627ab78fd904eca5c3455269cf), DebianSlim Stopped before resume; pre-resume snapshot in capture/resume_backup_pre/ + capture/resume_pre_state.json (38 data rows, instances 1-10 complete, interrupt mid-instance 11).

Sentinel lines from runner log:
- `[2026-12-12T00:57:57-07:00] sentinel PASS median=1.586s runs=[2.090, 1.586, 1.553] baseline=1.66s drift=-4.4% cnf=sentinel_php10_9.cnf PHP(10,9) seed=37037`
- `[2026-12-12T01:12:23-07:00] sentinel PASS median=1.589s runs=[1.664, 1.589, 1.566] baseline=1.66s drift=-4.3% cnf=sentinel_php10_9.cnf PHP(10,9) seed=37037`
- `[2026-12-12T01:24:16-07:00] post-sentinel PASS median=1.688s runs=[1.688, 1.697, 1.635] baseline=1.66s drift=+1.7% (after campaign)`

## 2. Campaign protocol

- Campaign in two segments (user-stop interrupt + native resume into the same run1 outputs): segment 1 (original) started 2026-12-12T00:57:47-07:00 pid=26692, interrupted mid-instance 11/30 after 38 data rows (instances 1-10 complete; preserved snapshot capture/resume_backup_pre/, state capture/resume_pre_state.json); segment 2 (resume) 2026-12-12T01:12:16-07:00 → 2026-12-12T01:24:16-07:00, runner rc=0, watchdog_killed=False, launcher elapsed 719.7s (resume segment only); runner DONE wall=712.3s (resume segment). Resume was native via run_with_watchdog.py with identical argv (no --force-new-run/--no-resume/--skip-sentinel, unpatched SENTINEL_BASELINE_S=1.66): identity gate passed (same exe_sha256/git_head/kissat_version/limit_s/flags as existing rows), fresh pre-resume sentinel PASS (see §1), runner printed 'resume: 38 (instance,solver,rep) rows already in results.csv' and SKIP (done) for instances 1-10, so no completed cell was rerun (fallback manual continuation was not needed). notes.jsonl contains 31 lines with exactly one duplicate instance (instance 11 decompressed in both segments; runner-native on resume, results.csv/details.jsonl unaffected at 121 rows each). No watchdog kill in either segment; no recalibration (no recalibrated_baseline.txt). Log `capture/run1_runner.log`; raw outputs `capture/run1/` (results.csv, details.jsonl, notes.jsonl, summary.md). External watchdog: per-cell cap+60s kill (`capture/run_with_watchdog.py`); runner-internal kill at limit+25s.
- Arms: plain default `synsat.exe --stats --stats-json --time-limit <cap>`; competitive-shadow `synsat.exe --competitive --router-shadow --stats --stats-json --time-limit <cap>` (verified from per-row argv in details; kissat/satsuma lanes enter only via solver-side beside-exe resolution). Frozen30 manifest caps, manifest order (`capture/frozen30_manifest_order.txt`), median-under-10 x3 identity reps (`--median-under-s 10 --median-reps 3 --no-permute-reps`). Cells 60 (30 instances x 2 arms), rows = 121.

## 3. Headline counts (vs Wave-87 promoted baseline in manifest synsat_* fields (candidate previous_* = Wave-87))

| arm | Wave-87 prev | this candidate | proof-backed | unverified | other-tier solved | UNKNOWN | errors/missing | PAR-2 prev→this |
|---|---|---|---|---|---|---|---|---|
| default | 14/30 | **14/30** | 12 (SAT 12 + UNSAT 0) | 2 (SAT 0 + UNSAT 2) | 0 | 16 | 0 | 1162.698 → 1166.481 |
| competitive | 26/30 | **26/30** | 15 (SAT 15 + UNSAT 0) | 11 (SAT 0 + UNSAT 11) | 0 | 4 | 0 | 360.845 → 381.674 |

- Expected-verdict mismatches among solved (unscoped, now including both former self-oracle cells normally): default [], competitive []. Wave-83 construction settlement: commit 984a849 settled `rphp_p25_r25` (exact relativized-pigeonhole decode, set equality/counting contradiction) and `adv_gc_n50_k14` (verified 15-clique (k+1) in parsed graph) UNSAT by construction (`docs/evidence/oracle2/report.md` in clone); the Wave-78 self-oracle exclusion is lifted, so these cells are included normally above and in all counts — no exclusion is applied anywhere in this report.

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
- >2x faster both-solved (1): `SDP_96_14_3612` x0.22 (14.92 → 3.288s)

Tasked watch instances:
`schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2` (exp SAT):
  - default: prev UNKNOWN — → cand UNKNOWN — (tier unknown, cap 30s, rep walls [30.051], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: prev SAT 17.755s → cand SAT 23.523s (tier proof-backed, cap 30s, rep walls [23.523], raw ['SAT'], methods ['kissat-lane'], verify ['ok'], failures [])

`factorize-1022117` (exp UNSAT):
  - default: prev UNKNOWN — → cand UNKNOWN — (tier unknown, cap 30s, rep walls [30.023], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: prev UNSAT 19.293s → cand UNSAT 25.89s (tier unverified, cap 60s, rep walls [25.89], raw ['UNSAT'], methods ['kissat-lane'], verify ['not-sat'], failures [])

`SDP_96_14_3612` (exp SAT):
  - default: prev UNKNOWN — → cand UNKNOWN — (tier unknown, cap 30s, rep walls [30.031], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: prev SAT 14.92s → cand SAT 3.288s (tier proof-backed, cap 60s, rep walls [3.288, 17.278], raw ['SAT', 'SAT'], methods ['kissat-proof-lane', 'kissat-lane'], verify ['ok', 'ok'], failures [])

`SDP_106_15_2616` (exp SAT):
  - default: prev UNKNOWN — → cand UNKNOWN — (tier unknown, cap 30s, rep walls [30.022], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: prev UNKNOWN — → cand UNKNOWN — (tier unknown, cap 30s, rep walls [30.162], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])

- Kissat-lane winner cells (methods containing 'kissat'): factorize-1022117/competitive UNSAT 25.89s methods=['kissat-lane']; Carry_Bits_Fast_12/competitive SAT 2.587s methods=['preprocessed-cdcl', 'kissat-proof-lane', 'preprocessed-cdcl']; SDP_96_14_3612/competitive SAT 3.288s methods=['kissat-proof-lane', 'kissat-lane']; schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2/competitive SAT 23.523s methods=['kissat-lane'].
- Satsuma-lane winner cells (methods containing 'satsuma'): toughsat_22bits_0/competitive SAT 10.689s methods=['satsuma-lane']; clique_n5_k10/competitive UNSAT 2.818s methods=['satsuma-lane', 'satsuma-lane', 'satsuma-lane']; homer20/competitive UNSAT 0.077s methods=['satsuma-lane', 'satsuma-lane', 'satsuma-lane']; rphp_p25_r25/competitive UNSAT 0.205s methods=['satsuma-lane', 'satsuma-lane', 'satsuma-lane']; php_sudoku_p20_h19/competitive UNSAT 0.11s methods=['satsuma-lane', 'satsuma-lane', 'satsuma-lane'].
- Winner-method tallies over all reps: {'': 56, 'feature-transform': 3, 'xor-gauss': 6, 'default-clone': 17, 'kissat-lane': 3, 'satsuma-lane': 13, 'preprocessed-cdcl': 2, 'kissat-proof-lane': 2, 'binary-factor': 7, 'seqbest-cdcl': 12}.

## 4. Per-instance results (candidate vs Wave-87 baseline)

| # | instance | exp | default this | default Wave-87 | competitive this | competitive Wave-87 |
|---|---|---|---|---|---|---|
| 1 | xor_op_n40_d3 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNSAT 2.247 med3 (unverif.) [feature-transform] | UNSAT 1.69 |
| 2 | or_randxor_k3_n600_m600 | UNSAT | UNKNOWN (unknown, cap 60s) | UNKNOWN — | UNSAT 0.036 med3 (unverif.) [xor-gauss] | UNSAT 0.028 |
| 3 | lightsout_sat_23_unbounded_direct_random50_2_unsat | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNSAT 0.03 med3 (unverif.) [xor-gauss] | UNSAT 0.024 |
| 4 | simon-r22-1 | SAT | SAT 0.018 med3 (proof) | SAT 0.02 | SAT 0.027 med3 (proof) [default-clone] | SAT 0.03 |
| 5 | simon-r20-0 | SAT | SAT 0.015 med3 (proof) | SAT 0.021 | SAT 0.024 med3 (proof) [default-clone] | SAT 0.027 |
| 6 | factorize-1022117 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNSAT 25.89 (unverif.) [kissat-lane] | UNSAT 19.293 |
| 7 | toughsat_22bits_0 | SAT | SAT 12.284 (proof) | SAT 12.337 | SAT 10.689 (proof) [satsuma-lane] | SAT 8.267 |
| 8 | gus-md5-08 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN (unknown, cap 30s) | UNKNOWN — |
| 9 | Carry_Bits_Fast_12 | SAT | UNKNOWN (unknown, cap 60s) | UNKNOWN — | SAT 2.587 med3 (proof) [kissat-proof-lane,preprocessed-cdcl] | SAT 2.951 |
| 10 | clique_n5_k10 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNSAT 2.818 med3 (unverif.) [satsuma-lane] | UNSAT 2.681 |
| 11 | homer20 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNSAT 0.077 med3 (unverif.) [satsuma-lane] | UNSAT 0.122 |
| 12 | rphp_p25_r25 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNSAT 0.205 med3 (unverif.) [satsuma-lane] | UNSAT 0.187 |
| 13 | php_sudoku_p20_h19 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNSAT 0.11 med3 (unverif.) [satsuma-lane] | UNSAT 0.094 |
| 14 | adv_gc_n200_k12_UNSAT_s42 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNSAT 18.221 (unverif.) [binary-factor] | UNSAT 14.565 |
| 15 | adv_gc_n300_k10_UNSAT_s42 | UNSAT | UNSAT 45.555 (unverif.) | UNSAT 43.391 | UNSAT 2.326 med3 (unverif.) [binary-factor] | UNSAT 2.041 |
| 16 | adv_gc_n100_k10_UNSAT_s42 | UNSAT | UNSAT 13.292 (unverif.) | UNSAT 12.625 | UNSAT 1.406 med3 (unverif.) [binary-factor] | UNSAT 0.782 |
| 17 | SDP_96_14_3612 | SAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | SAT 3.288 (proof) [kissat-lane,kissat-proof-lane] | SAT 14.92 |
| 18 | SDP_106_15_2616 | SAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN (unknown, cap 30s) | UNKNOWN — |
| 19 | mrpp_8x8_20_14 | SAT | SAT 7.915 med3 (proof) | SAT 7.745 | SAT 8.1 med3 (proof) [seqbest-cdcl] | SAT 7.217 |
| 20 | adv_gc_n50_k14_UNSAT_s42 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN (unknown, cap 30s) | UNKNOWN — |
| 21 | ntil-90d-34 | SAT | SAT 0.776 med3 (proof) | SAT 0.689 | SAT 0.99 med3 (proof) [default-clone] | SAT 0.928 |
| 22 | schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2 | SAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | SAT 23.523 (proof) [kissat-lane] | SAT 17.755 |
| 23 | constraints_16_0.5_1 | UNSAT | UNKNOWN (unknown, cap 30s) | UNKNOWN — | UNKNOWN (unknown, cap 30s) | UNKNOWN — |
| 24 | Medium-result_b14.af_285 | SAT | SAT 1.611 med3 (proof) | SAT 1.243 | SAT 14.546 (proof) [default-clone] | SAT 7.902 |
| 25 | sembuster_4200.af_72 | SAT | SAT 0.907 med3 (proof) | SAT 0.898 | SAT 8.269 med3 (proof) [default-clone,seqbest-cdcl] | SAT 5.816 |
| 26 | Medium-result_b30.af_61 | SAT | SAT 0.807 med3 (proof) | SAT 0.906 | SAT 2.297 med3 (proof) [seqbest-cdcl] | SAT 1.994 |
| 27 | Medium-result_b29.af_78 | SAT | SAT 0.126 med3 (proof) | SAT 0.112 | SAT 0.486 med3 (proof) [default-clone,seqbest-cdcl] | SAT 0.408 |
| 28 | Medium-result_b30.af_80 | SAT | SAT 0.301 med3 (proof) | SAT 0.243 | SAT 1.356 med3 (proof) [default-clone,seqbest-cdcl] | SAT 1.028 |
| 29 | sum_of_3_cubes_50_bits_91 | SAT | SAT 1.973 med3 (proof) | SAT 1.674 | SAT 2.09 med3 (proof) [default-clone] | SAT 2.126 |
| 30 | sembuster_7500.af_74 | SAT | SAT 0.901 med3 (proof) | SAT 0.794 | SAT 10.036 (proof) [seqbest-cdcl] | SAT 7.969 |

## 5. SAT model verification

- SAT rows: 70 (default 34, competitive 36); verify=ok 70, non-ok 0, FAIL rows overall 0.
- Candidate verify_failures (explicit, never dropped): []

## 6. Anomalies, lane displacement & watch items

- **Former self-oracle cells included normally:** rphp_p25_r25 competitive UNSAT 0.205s med3 this capture (Wave-87 prev 0.187s; unverified, satsuma-lane) matches expected and the Wave-83 construction proof; adv_gc_n50_k14 is UNKNOWN in both arms at 30s caps (no verdict claimed). Zero-mismatch statement in §3 is unscoped (40/40 solved cells match expected) precisely because Wave 83 settled both by construction — neither cell is excluded anywhere.
- **Lane displacement / flips (default):** gains 0, losses (solved→UNKNOWN) 0, verdict flips 0, >2x slower 0, >2x faster 0. Losses/flips/gt2 verbatim in §3.
- **Lane displacement / flips (competitive):** gains 0, losses (solved→UNKNOWN) 0, verdict flips 0, >2x slower 0, >2x faster 1. Losses/flips/gt2 verbatim in §3.
`factorize-1022117` (exp UNSAT):
  - default: prev UNKNOWN — → cand UNKNOWN — (tier unknown, cap 30s, rep walls [30.023], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: prev UNSAT 19.293s → cand UNSAT 25.89s (tier unverified, cap 60s, rep walls [25.89], raw ['UNSAT'], methods ['kissat-lane'], verify ['not-sat'], failures [])
`SDP_96_14_3612` (exp SAT):
  - default: prev UNKNOWN — → cand UNKNOWN — (tier unknown, cap 30s, rep walls [30.031], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: prev SAT 14.92s → cand SAT 3.288s (tier proof-backed, cap 60s, rep walls [3.288, 17.278], raw ['SAT', 'SAT'], methods ['kissat-proof-lane', 'kissat-lane'], verify ['ok', 'ok'], failures [])
`SDP_106_15_2616` (exp SAT):
  - default: prev UNKNOWN — → cand UNKNOWN — (tier unknown, cap 30s, rep walls [30.022], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: prev UNKNOWN — → cand UNKNOWN — (tier unknown, cap 30s, rep walls [30.162], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
`schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2` (exp SAT):
  - default: prev UNKNOWN — → cand UNKNOWN — (tier unknown, cap 30s, rep walls [30.051], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: prev SAT 17.755s → cand SAT 23.523s (tier proof-backed, cap 30s, rep walls [23.523], raw ['SAT'], methods ['kissat-lane'], verify ['ok'], failures [])
`adv_gc_n50_k14_UNSAT_s42` (exp UNSAT):
  - default: prev UNKNOWN — → cand UNKNOWN — (tier unknown, cap 30s, rep walls [30.067], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: prev UNKNOWN — → cand UNKNOWN — (tier unknown, cap 30s, rep walls [30.076], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
`rphp_p25_r25` (exp UNSAT):
  - default: prev UNKNOWN — → cand UNKNOWN — (tier unknown, cap 30s, rep walls [30.028], raw ['TIMEOUT'], methods [''], verify ['not-sat'], failures [])
  - competitive: prev UNSAT 0.187s → cand UNSAT 0.205s (tier unverified, cap 60s, rep walls [0.188, 0.205, 0.266], raw ['UNSAT', 'UNSAT', 'UNSAT'], methods ['satsuma-lane', 'satsuma-lane', 'satsuma-lane'], verify ['not-sat', 'not-sat', 'not-sat'], failures [])
`sembuster_7500.af_74` (exp SAT):
  - default: prev SAT 0.794s → cand SAT 0.901s (tier proof-backed, cap 60s, rep walls [0.906, 0.89, 0.901], raw ['SAT', 'SAT', 'SAT'], methods ['', '', ''], verify ['ok', 'ok', 'ok'], failures [])
  - competitive: prev SAT 7.969s → cand SAT 10.036s (tier proof-backed, cap 60s, rep walls [10.036], raw ['SAT'], methods ['seqbest-cdcl'], verify ['ok'], failures [])
- **Sentinels:** lines above from runner log (pre + post); meta mode=unpatched SENTINEL_BASELINE_S=1.66; watchdog_killed=False; runner rc=0.
- **Kissat resolution proof:** no `--kissat` solver flag was passed (argv patterns in details are exactly the two documented shapes), parent env had no SYNSAT_KISSAT (env_scrubbed=[] on all 121 detail rows), and `where kissat`/`shutil.which` find no kissat on PATH — so beside-exe `build\kissat.exe` (sha256 in §1) is the only possible resolution source for the kissat-lane wins (direct path fragment `...\build\kissat.exe` appears in the schooltt-5-7-11 kissat-lane row's stderr tail; other kissat-method rows corroborate via `search_method kissat[-proof]-lane` stats lines in stdout tails).
- **WSL DebianSlim:** identity probe (`kissat_version='4.0.4'` in runner identity line) started DebianSlim as expected; at post-campaign check it was already Stopped (idle shutdown after the probe); an explicit `wsl --terminate DebianSlim` was then issued after the resume segment (rc=0) and Stopped verified again, docker-desktop untouched (Running throughout). The resume identity probe restarted DebianSlim (it was Stopped at the pre-resume check), so the terminate-if-started condition applied to the resume segment; the original segment's probe had likewise started it before the interrupt. No WSL kissat cells ran (solvers are the two native synsat arms only).
- Satsuma resolution distinct values in details: paths=['C:\\Users\\Carson\\AppData\\Local\\Temp\\opencode\\controlcap4\\src\\build\\satsuma.exe'], sources=['beside-exe'], shas=['d1c7cea80b2cf58a64caaf31b9e22cdc0b5853319839d8aefafb16a7fe87b860']. Kissat-related detail keys present: ['kissat_ms']

## 7. Timing accounting

- Campaign launcher elapsed (resume segment): 719.7s (2026-12-12T01:12:16-07:00 → 2026-12-12T01:24:16-07:00); runner DONE wall=712.3s (resume segment). Original segment started 2026-12-12T00:57:47-07:00 and was interrupted at instance 11 (last preserved write 2026-12-12T01:04:14-07:00; its runner never printed DONE); the gap to the resume start is the user-stop + verification interval, not solver wall time.
- Sum of solver walls, all reps: 1011.949s by arm {'synsat-competitive': 353.356, 'synsat-default': 658.593}.
- Sentinel lines (see §1). Total rows 121.

## 8. Output files & repo state

- `capture/candidate_control_4223889.json` (68,628 B, sha256 `135839acb06efd5793653596898a54981888335932e470656d896b39938c9de2`): schema-identical to controlcap3 candidate (`candidate_control_2411226.json`, schema string updated to 4223889), NOT promoted.
- `capture/run1/results.csv` + `details.jsonl` + `notes.jsonl` + `summary.md`; `capture/run1_runner.log`; `capture/run1_launch_meta.json`; `capture/preflight.json`; `capture/build.log`; `capture/build.bat`; `capture/run_with_watchdog.py`; `capture/run_bench_patched.py` (staged for at-most-one recalibration, used only if named in meta mode); `capture/gen_candidate.py`; `capture/gen_report.py` (adapted for the two-segment resume, incl. dynamic post-run git check above); `capture/resume_pre_state.json`; `capture/resume_completion.json`; `capture/resume_backup_pre/` (pre-resume snapshot of run1_launch_meta.json/results.csv/details.jsonl/notes.jsonl/run1_runner.log); `capture/resume_launcher_stdout.log` + `capture/resume_launcher_stderr.log` (resume watchdog launcher stdout/stderr).
- Clone post-run (checked at report generation 2026-12-12T01:26:25-07:00): HEAD 4223889eb3112df9e264a48d50a343bfd9159efe, porcelain 'empty'. Real repo post-run: HEAD 4223889eb3112df9e264a48d50a343bfd9159efe, porcelain 'empty' — no edits/commits made there, and this candidate was **not promoted** into the repo manifest.
