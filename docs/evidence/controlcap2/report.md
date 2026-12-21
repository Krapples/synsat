# Timed control re-capture — Wave 77 (348dc6e)

Candidate capture only — **not promoted** into the repo manifest. The real repo `C:\Users\Carson\Downloads\synsat` was not edited or committed to (HEAD unchanged at `348dc6e…`; its only status entry before and after the capture was the pre-existing untracked `?? nul`, untouched).

## 1. Setup proofs

- Clone: `git clone --no-hardlinks C:\Users\Carson\Downloads\synsat %LOCALAPPDATA%\Temp\opencode\controlcap2\src` at `348dc6e91752c67b5d8e67e13c7a59d63532a176` (Wave 77), porcelain status empty (build dir gitignored). Post-campaign clone HEAD/status re-verified clean.
- Build: isolated `controlcap2\src\build`, Ninja Release, VS 2026 (VS18 Community) bundled CMake under `vcvars64.bat` via `cmd /c` (`capture/build.bat`, log `capture/build.log`, rc=0, 84/84 targets). VS Installer dir prepended to PATH for configure; vcvars printed the same non-fatal `'vswhere.exe' is not recognized` before the prepend took effect (build unaffected, as in Wave 67).
- Exe: `controlcap2\src\build\synsat.exe`, 1,026,048 B, sha256 `b38dcfc335d2b879bd0b693a41b4f213b9cc71f74970384b948f143bf2088608`. `--version`: `synsat version 0.9.0 git 348dc6e91752c67b5d8e67e13c7a59d63532a176 build Release` — stamp matches HEAD exactly (stale-binary STOP condition not triggered).
- Runner: clone `tools/satcomp_bench.py` sha256 `d7ecb96228a7b0b1789e74b1750c8f68fa6bbe966423577d4c42983c2a3a47e8` (identical to real-repo file and to the Wave 67 capture runner). Gates honored: `--require-head 348dc6e91752c67b5d8e67e13c7a59d63532a176...`, `--require-clean-tree`, `--assert-satsuma`, env scrub default (no `--env-allow`), no `--skip-sentinel`, no `--no-verify`, no `--wall-budget-min`, no `--limit` override.
- Manifest caps: clone manifest sha256 `6943a3c926b573a4b66131ab6ffc24e52873e2e750417a345e70d99527dd5e7c` (LF checkout); real-repo worktree bytes are CRLF (`339d2d4e72f1e6d181a45764365e50cf04b5eb99139dc76e3b22272b855fd159`) — parsed JSON verified equal (`json.loads(clone) == json.loads(real)`), all 30 `.cnf.xz` sha256s verified against the manifest in preflight (30/30). Applied cap matched the manifest on all 122 rows (0 mismatches). Runner identity `limit_s=manifest:6943a3c926b5` (per-row `limit_s` values are the applied 30/60 caps).
- **Satsuma packaging (explicit step, absent in the Wave 67 control):** copied `C:\Users\Carson\Downloads\synsat\build\satsuma.exe` (892,416 B, sha256 `d1c7cea80b2cf58a64caaf31b9e22cdc0b5853319839d8aefafb16a7fe87b860` — matches the tasked `d1c7cea8…`) beside the fresh exe at `controlcap2\src\build\satsuma.exe` (dest sha256 identical, verified after copy) so the Wave 75 auto-satsuma lane resolves beside-exe. The runner was told the intended path is exactly that beside-exe copy via `--satsuma C:\Users\Carson\AppData\Local\Temp\opencode\controlcap2\src\build\satsuma.exe` together with `--assert-satsuma` (no `--env-allow`; parent env contained no `SYNSAT_*` keys, and the runner's default scrub was left in force), so the assertion compares beside-exe against the same intended path and does not false-fail on the deliberate placement. Campaign prediction line: `satsuma predicted resolution: path=...\controlcap2\src\build\satsuma.exe source=beside-exe exists=True sha256=d1c7cea8… env_scrubbed=[]`. Per-row (all 122 rows, results.csv + details.jsonl): `satsuma_path` = that beside-exe path, resolution source = `beside-exe`, exists = True, sha256 = `d1c7cea8…` on every row. Actual lane admission (parsed `c satsuma-lane` / winner method `satsuma-lane`) is reported per-instance in §4 — prediction ≠ admission.
- Prechecks (`capture/preflight.json`, 2026-12-11T15:43:04-07:00): no synsat/kissat/cmake/cl/link/ninja/ctest processes; `wsl.exe --list --verbose` (list only — no distro command run by the precheck) showed DebianSlim Stopped. **WSL note:** no flag exists at this HEAD to skip the runner's identity probe (`kissat_version_string()` is called unconditionally in `compute_identity`, recorded `4.0.4`), so — exactly as in the Wave 67 control — the probe necessarily brought DebianSlim up at campaign start even though kissat is excluded from the solvers; kissat ran no cells (all 122 rows are the two native synsat arms). Post-campaign `wsl --list --verbose` (~16:04) again showed DebianSlim Stopped (idle shutdown; no terminate needed, docker-desktop untouched). Not starting DebianSlim ourselves was honored to the extent the unmodified runner allows; this deviation-by-probe is disclosed rather than hidden by a PATH hack.
- Sentinel (pre, attempt 1 vs 1.66s baseline): **PASS** median=1.943s runs=[1.627, 1.943, 2.931] drift=+17.1% (band 1.162–2.158s on the median). No recalibration needed or used (unpatched launcher; `capture/run_bench_patched.py` was staged but never invoked; no `recalibrated_baseline.txt` exists). Post-sentinel: **PASS** median=1.672s runs=[1.649, 1.672, 1.777] drift=+0.7%.
- Python: runner = pyenv 3.15.2 (numpy 2.5.4 present — fast SAT checker active).

## 2. Campaign protocol

- Launch 2026-12-11T15:43:22-07:00 → 2026-12-11T16:04:09-07:00, runner rc=0, launcher elapsed 1247.0s (runner DONE wall=1239.3s incl. post-sentinel/summary). Runner log `capture/run1_runner.log`; raw outputs in `capture/run1/` (results.csv, details.jsonl, notes.jsonl, summary.md).
- Exact runner command (from `capture/run1_launch_meta.json`, watchdog cmd): `C:\Users\Carson\.pyenv\pyenv-win\versions\3.15.2\python.exe -u C:\Users\Carson\AppData\Local\Temp\opencode\controlcap2\src\tools\satcomp_bench.py --corpus C:\Users\Carson\AppData\Local\Temp\opencode\controlcap2\src\tools\frozen30 --work-dir C:\Users\Carson\AppData\Local\Temp\opencode\controlcap2\capture\run1 --instances-file C:\Users\Carson\AppData\Local\Temp\opencode\controlcap2\capture\frozen30_manifest_order.txt --manifest-caps C:\Users\Carson\AppData\Local\Temp\opencode\controlcap2\src\tools\frozen30\manifest.json --solvers synsat-default,synsat-competitive --competitive-style competitive-shadow --synsat C:\Users\Carson\AppData\Local\Temp\opencode\controlcap2\src\build\synsat.exe --satsuma C:\Users\Carson\AppData\Local\Temp\opencode\controlcap2\src\build\satsuma.exe --median-under-s 10 --median-reps 3 --no-permute-reps --stats-json --require-head 348dc6e91752c67b5d8e67e13c7a59d63532a176 --require-clean-tree --assert-satsuma --post-sentinel --output results.csv`
- Arms (verified from per-row argv in details.jsonl — exactly 4 argv patterns: plain × {30,60}, competitive-shadow × {30,60}, 0 mismatches): plain default = `synsat.exe --stats --stats-json --time-limit <cap>`; competitive-shadow = `synsat.exe --competitive --router-shadow --stats --stats-json --time-limit <cap>`. The satsuma lane enters only through the solver's own beside-exe resolution (no `--symmetry` arm, no explicit `--satsuma` solver flag).
- Corpus/order: all 30 frozen30 instances in current-manifest order (`capture/frozen30_manifest_order.txt`), sequential, one solver at a time; per instance default arm then competitive arm. Median semantics: rep1 solves <10s → up to 3 identity reps (`--no-permute-reps`; perm_seed empty/None on all rows), baseline = median wall; otherwise single rep. Observed: 122 rows / 60 cells — 31 cells med-of-3, 29 single-rep, no other rep counts, no rep disagreements.
- Caps: manifest per-instance caps applied on every row (0 mismatches vs `baseline_cap_*_s`): default {60s×16, 30s×14}, competitive {60s×23, 30s×7} at instance level.
- Kills/timeouts: runner-internal synsat kill at limit+25s per rep; external watchdog (`capture/run_with_watchdog.py`) armed per-cell at cap+60s — **never triggered** (no `watchdog_kill.json`, rc=0). Runner TIMEOUT rows (24: default 17, competitive 7, all single-rep cells) are recorded as UNKNOWN verdicts in the candidate with timeout_cap = applied cap.
- Identity (all rows): exe sha256 `b38dcfc335d2b879bd0b693a41b4f213b9cc71f74970384b948f143bf2088608`, git_head `348dc6e91752c67b5d8e67e13c7a59d63532a176`, flags `solvers=synsat-default+synsat-competitive;competitive-style=competitive-shadow;median-under-s=10;median-reps=3;manifest-caps;stats-json;assert-satsuma;require-head;require-clean-tree;post-sentinel`. Env scrubbed keys: `[]` on all 122 rows.

## 3. Headline counts (candidate vs previous manifest and vs Wave 67 candidate)

| arm | prev manifest | Wave 67 candidate | this candidate | proof-backed solved | unverified solved | UNKNOWN | PAR-2 manifest → W67 → this |
|---|---|---|---|---|---|---|---|
| plain default | 14/30 | 14/30 | **13/30** | 12 (SAT 12 + UNSAT 0) | 1 (SAT 0 + UNSAT 1) | 17 | 1156.599 → 1158.538 → 1251.746 |
| competitive-shadow | 19/30 | 20/30 | **23/30** | 13 (SAT 13 + UNSAT 0) | 10 (SAT 0 + UNSAT 10) | 7 | 1063.131 → 882.986 → 626.903 |

- Trust split (never merged silently): competitive wins = 23 solved, of which proof-backed 13 (all SAT) and **unverified 10 (all UNSAT)**; plain wins = 13 solved, proof-backed 12 (all SAT), unverified 1 (all UNSAT). No solved row lacked a trust tier.
- **Scoped zero-mismatch claim (explicit):** excluding the two unresolved self-oracle instances `rphp_p25_r25` and `adv_gc_n50_k14_UNSAT_s42` (see oracle report — neither expectation was independently verified; adv_gc_n50 produced no solve here, and rphp's competitive UNSAT below is a satsuma-lane unverified-tier result that agrees with the manifest label but is **not** independent confirmation of it), there are **zero verdict mismatches vs expected** among solved cells in either arm (13/13 default and 23/23 competitive solved cells match `expected_verdict` once those two instances are excluded; equivalently the raw candidate summary also lists none, but that unscoped count must not be read as validating the rphp expectation). SAT model-check failures are zero dealt with in §6.

### Flips vs Wave 67 candidate (plain 14/30, competitive 20/30)

- Default, one flip (loss): `adv_gc_n300_k10_UNSAT_s42` UNSAT 40.119s (unverified) → UNKNOWN (timeout at 60s cap). No default gains. 14 → 13.
- Competitive, five flips (4 gains + 1 loss), net 20 → 23:
  - **Gain `clique_n5_k10`:** UNKNOWN → UNSAT 3.730s med3, unverified, winner method `satsuma-lane` on all 3 reps. (Expected auto-satsuma gain — verified per-instance.)
  - **Gain `homer20.shuffled`:** UNKNOWN → UNSAT 0.274s med3, unverified, `satsuma-lane` ×3. (Expected gain — verified.)
  - **Gain `rphp_p25_r25`:** UNKNOWN → UNSAT 0.267s med3, unverified, `satsuma-lane` ×3. Counted in the raw 23/30; **excluded from every zero-mismatch/confirmation claim** per the scoped-claim rule above (unresolved self-oracle cell).
  - **Gain `php_sudoku_p20_h19`:** UNKNOWN → UNSAT 0.635s med3, unverified, `satsuma-lane` ×3. (Additional satsuma-lane gain beyond the tasked expectation list.)
  - **Loss `factorize-1022117`:** UNSAT 46.972s (unverified, W67 near the 60s cap) → UNKNOWN (timeout at 60s).
  - **Not gained: `SDP_96_14_3612`** — UNKNOWN in both arms at both captures (competitive timeout 60.35s here); the tasked expectation of an SDP_96 auto-satsuma gain did **not** materialize for this instance (`SDP_106_15_2616` likewise UNKNOWN both arms). No `satsuma-lane` win was recorded on either SDP instance.
  - Non-flip satsuma effect: `toughsat_22bits_0` competitive SAT 14.383s (W67) → 9.641s med3 here, with `satsuma-lane` winning reps 2–3 (the median rep) and `portfolio-focused` rep 1; tier proof-backed.
- Flips vs previous manifest (as recorded in the candidate JSON): default — `adv_gc_n300…` UNSAT→UNKNOWN only. Competitive — `factorize-1022117` UNSAT→UNKNOWN, and UNKNOWN→solved for `clique_n5_k10`, `homer20.shuffled`, `rphp_p25_r25`, `php_sudoku_p20_h19`, `Medium-result_b14.af_285` (the last already gained in Wave 67).

### Regressions >2× (named, both bases)

- **Vs Wave 67 candidate baselines (both-solved cells):** default — `ntil-90d-34` ×4.08 (0.714 → 2.912s med3). Competitive — `ntil-90d-34` ×2.57 (0.926 → 2.381s med3), `adv_gc_n200_k12_UNSAT_s42` ×2.04 (12.952 → 26.468s single-rep), `sembuster_4200.af_72` ×2.04 (2.379 → 4.852s med3). Largest sub-threshold: default `mrpp_8x8_20_14` ×1.91 (6.777 → 12.973s).
- **Vs previous-manifest baselines (candidate JSON `gt2x_vs_previous_baseline`):** default — `ntil-90d-34` ×4.43 (0.657 → 2.912s). Competitive — `xor_op_n40_d3` ×2.38 (0.658 → 1.566s med3), `adv_gc_n200_k12_UNSAT_s42` ×2.07 (12.786 → 26.468s), `ntil-90d-34` ×2.01 (1.184 → 2.381s).
- The two flip-losses (`factorize-1022117` competitive, `adv_gc_n300…` default) are regressions to UNKNOWN rather than ratios and are named above; both were near-cap unverified UNSAT solves at Wave 67 (46.972s/60s and 40.119s/60s).

## 4. Per-instance results (this candidate; W67 = Wave 67 candidate baseline)

| # | instance | exp | default this | default W67 | competitive this | competitive W67 |
|---|---|---|---|---|---|---|
| 1 | xor_op_n40_d3.cnf.xz | UNSAT | UNKNOWN — (unknown, cap 30s) | UNKNOWN — | UNSAT 1.566 med3 (unverif.) | UNSAT 0.988 |
| 2 | or_randxor_k3_n600_m600.cnf.xz | UNSAT | UNKNOWN — (unknown, cap 60s) | UNKNOWN — | UNSAT 0.036 med3 (unverif.) | UNSAT 0.029 |
| 3 | lightsout_sat_23_unbounded_direct_random50_2_unsat.sanitized.cnf.xz | UNSAT | UNKNOWN — (unknown, cap 30s) | UNKNOWN — | UNSAT 0.037 med3 (unverif.) | UNSAT 0.023 |
| 4 | simon-r22-1.sanitized.cnf.xz | SAT | SAT 0.029 med3 (proof) | SAT 0.02 | SAT 0.043 med3 (proof) | SAT 0.027 |
| 5 | simon-r20-0.sanitized.cnf.xz | SAT | SAT 0.027 med3 (proof) | SAT 0.02 | SAT 0.036 med3 (proof) | SAT 0.026 |
| 6 | factorize-1022117.sanitized.cnf.xz | UNSAT | UNKNOWN — (unknown, cap 30s) | UNKNOWN — | UNKNOWN — (unknown, cap 60s) | UNSAT 46.972 |
| 7 | toughsat_22bits_0.cnf.xz | SAT | SAT 13.833 (proof) | SAT 13.623 | SAT 9.641 med3 (proof) | SAT 14.383 |
| 8 | gus-md5-08.cnf.xz | UNSAT | UNKNOWN — (unknown, cap 30s) | UNKNOWN — | UNKNOWN — (unknown, cap 30s) | UNKNOWN — |
| 9 | Carry_Bits_Fast_12.cnf.cnf.xz | SAT | UNKNOWN — (unknown, cap 60s) | UNKNOWN — | SAT 3.818 med3 (proof) | SAT 2.371 |
| 10 | clique_n5_k10.sanitized.cnf.xz | UNSAT | UNKNOWN — (unknown, cap 30s) | UNKNOWN — | UNSAT 3.73 med3 (unverif.) | UNKNOWN — |
| 11 | homer20.shuffled.cnf.xz | UNSAT | UNKNOWN — (unknown, cap 30s) | UNKNOWN — | UNSAT 0.274 med3 (unverif.) | UNKNOWN — |
| 12 | rphp_p25_r25.cnf.xz | UNSAT | UNKNOWN — (unknown, cap 30s) | UNKNOWN — | UNSAT 0.267 med3 (unverif.) | UNKNOWN — |
| 13 | php_sudoku_p20_h19.sanitized.cnf.xz | UNSAT | UNKNOWN — (unknown, cap 30s) | UNKNOWN — | UNSAT 0.635 med3 (unverif.) | UNKNOWN — |
| 14 | adv_gc_n200_k12_UNSAT_s42.sanitized.cnf.xz | UNSAT | UNKNOWN — (unknown, cap 30s) | UNKNOWN — | UNSAT 26.468 (unverif.) | UNSAT 12.952 |
| 15 | adv_gc_n300_k10_UNSAT_s42.sanitized.cnf.xz | UNSAT | UNKNOWN — (unknown, cap 60s) | UNSAT 40.119 | UNSAT 2.747 med3 (unverif.) | UNSAT 1.72 |
| 16 | adv_gc_n100_k10_UNSAT_s42.sanitized.cnf.xz | UNSAT | UNSAT 14.994 (unverif.) | UNSAT 11.643 | UNSAT 1.656 med3 (unverif.) | UNSAT 1.156 |
| 17 | SDP_96_14_3612.sanitized.cnf.xz | SAT | UNKNOWN — (unknown, cap 30s) | UNKNOWN — | UNKNOWN — (unknown, cap 60s) | UNKNOWN — |
| 18 | SDP_106_15_2616.sanitized.cnf.xz | SAT | UNKNOWN — (unknown, cap 30s) | UNKNOWN — | UNKNOWN — (unknown, cap 30s) | UNKNOWN — |
| 19 | mrpp_8x8_20_14.cnf.xz | SAT | SAT 12.973 (proof) | SAT 6.777 | SAT 10.501 (proof) | SAT 6.203 |
| 20 | adv_gc_n50_k14_UNSAT_s42.sanitized.cnf.xz | UNSAT | UNKNOWN — (unknown, cap 30s) | UNKNOWN — | UNKNOWN — (unknown, cap 30s) | UNKNOWN — |
| 21 | ntil-90d-34.sanitized.cnf.xz | SAT | SAT 2.912 med3 (proof) | SAT 0.714 | SAT 2.381 med3 (proof) | SAT 0.926 |
| 22 | schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2.sanitized.cnf.xz | SAT | UNKNOWN — (unknown, cap 30s) | UNKNOWN — | UNKNOWN — (unknown, cap 30s) | UNKNOWN — |
| 23 | constraints_16_0.5_1.sanitized.cnf.xz | UNSAT | UNKNOWN — (unknown, cap 30s) | UNKNOWN — | UNKNOWN — (unknown, cap 30s) | UNKNOWN — |
| 24 | Medium-result_b14.af_285.sanitized.cnf.xz | SAT | SAT 1.616 med3 (proof) | SAT 1.2 | SAT 7.893 med3 (proof) | SAT 4.722 |
| 25 | sembuster_4200.af_72.sanitized.cnf.xz | SAT | SAT 1.359 med3 (proof) | SAT 0.773 | SAT 4.852 med3 (proof) | SAT 2.379 |
| 26 | Medium-result_b30.af_61.sanitized.cnf.xz | SAT | SAT 0.867 med3 (proof) | SAT 0.665 | SAT 2.702 med3 (proof) | SAT 1.915 |
| 27 | Medium-result_b29.af_78.sanitized.cnf.xz | SAT | SAT 0.133 med3 (proof) | SAT 0.118 | SAT 0.52 med3 (proof) | SAT 0.397 |
| 28 | Medium-result_b30.af_80.sanitized.cnf.xz | SAT | SAT 0.284 med3 (proof) | SAT 0.271 | SAT 1.206 med3 (proof) | SAT 1.078 |
| 29 | sum_of_3_cubes_50_bits_91.cnf.xz | SAT | SAT 1.865 med3 (proof) | SAT 1.832 | SAT 2.251 med3 (proof) | SAT 2.037 |
| 30 | sembuster_7500.af_74.sanitized.cnf.xz | SAT | SAT 0.854 med3 (proof) | SAT 0.763 | SAT 3.643 med3 (proof) | SAT 2.682 |

## 5. SAT model verification

- Runner checker (no `--no-verify`): 69 SAT rows (default 32, competitive 37) — **69/69 verify=ok, 0 FAIL, 0 no-model**. UNSAT/TIMEOUT rows carry verify=not-sat (53 rows) as expected; UNSAT proofs are not checked by this harness (fleet2/impl-bench residual, unchanged). Explicit verify-failure list in the candidate JSON: empty for both arms (`verify_failures: []` on all 60 cells). **SAT verify-failure list: none.**
- Scope note: the two excluded self-oracle instances have no SAT cells in this capture (rphp: default UNKNOWN / competitive UNSAT-unverified; adv_gc_n50: UNKNOWN both arms), so the SAT-checker zero-failure statement is unaffected by the exclusion; the exclusion applies to verdict/expected-agreement claims for those cells (§3).

## 6. Anomalies & watch items

1. **`factorize-1022117` competitive loss** — W67 solved UNSAT unverified at 46.972s (60s cap); here timeout at 60.08s. Near-cap cells of this class flip under binary/machine drift; named here as the sole competitive loss vs Wave 67.
2. **`adv_gc_n300_k10` default loss** — W67 default UNSAT unverified 40.119s; here timeout at 60.05s. The competitive arm retains the instance (UNSAT 2.747s med3, `binary-factor` ×3). Default-arm unverified UNSAT count falls 2 → 1 (only `adv_gc_n100_k10`, 14.994s, remains).
3. **`ntil-90d-34` >2× in both arms vs both bases** — default 0.714 (W67) → 2.912s med3; competitive 0.926 → 2.381s med3. Absolute scale is small (≤2.9s) but the ratio exceeds 2× on every base; watch item, not a cap risk.
4. **SDP expectation not met** — `SDP_96_14_3612` (and `SDP_106_15_2616`) remain UNKNOWN in both arms; no satsuma-lane win recorded. The auto-satsuma gains that did materialize are clique/homer20/rphp/php_sudoku (all competitive, all `satsuma-lane`, all unverified UNSAT), plus the toughsat median rep.
5. **Pre-sentinel spread** — median passed at +17.1% but the third rep (2.931s) exceeded the band; post-sentinel was tight (1.649–1.777s, +0.7%). No recalibration was used; a future capture on a noisier machine should expect the one permitted recalibration may be needed.
6. **WSL DebianSlim identity-probe start** — see §1. Kissat ran no cells; pre/post sentinels passed; distro Stopped again after the campaign.
7. **Manifest sha identity** — runner stamped `manifest:6943a3c926b5` (clone LF bytes) vs `339d2d4e72f1…` for the CRLF real-repo worktree; parsed JSON identical, caps verified equal on every row.
8. No watchdog kills, no recalibration, no reruns, no rep disagreements, no odd rep counts, no cap deviations, no missing cells (objectively: 60/60 cells × expected reps present in results.csv/details.jsonl, 122 rows).

## 7. Timing accounting

- Whole capture: clone ~15:40:52-07:00 → campaign end 16:04:09-07:00 (~23 min incl. build).
- Build (configure+compile, isolated clone): finished 15:42:08-07:00, rc=0 (`capture/build.log`).
- Campaign: launcher elapsed 1247.0s (2026-12-11T15:43:22-07:00 → 2026-12-11T16:04:09-07:00); runner DONE wall=1239.3s (loop incl. post-sentinel/summary).
- Sum of solver walls, all reps: 1133.430s (default 675.816s + competitive 457.614s).
- Sentinels: pre 1.943s median (+17.1%), post 1.672s median (+0.7%) vs 1.66s — within band, no drift abort.

## 8. Output files & repo state

- `capture/candidate_control_348dc6e.json` (70,453 B, sha256 `2dfec186ec9b780a7bdcca8846e5a0e23c6f65353db1a3d03e67f62352fd93da`): same schema/top-level and per-arm keys as `candidate_control_7ff520e.json` (verified key-for-key); per-instance verdict, baseline wall (median rule), all rep walls/statuses/verify/trust_tiers, applied + manifest caps echoed, timeout_cap, previous (manifest) verdict/baseline/runs, verify_failures (empty), methods, and trust-split/PAR-2/flip/>2× summaries vs the previous manifest.
- `capture/run1/results.csv` + `details.jsonl` + `notes.jsonl` + `summary.md` (runner raw outputs, 122 rows); `capture/run1_runner.log` (timestamped tee); `capture/run1_launch_meta.json`; `capture/preflight.json`; `capture/build.log`; `capture/build.bat`; `capture/run_with_watchdog.py`; `capture/gen_candidate.py`.
- Clone post-run: HEAD `348dc6e91752c67b5d8e67e13c7a59d63532a176`, status clean. Real repo post-run: HEAD unchanged, status showing only the pre-existing untracked `nul` — no edits/commits made there, and **this candidate was not promoted into the repo manifest**.
