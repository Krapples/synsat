# GATEPASS-RELAUNCH (wave 48) — binary-factor gate deciding pass, run 2

Repo: `C:\Users\Carson\Downloads\synsat` @ `1b514e6` (clean before and after; no repo edits, no commits)
Runner outputs (runner-written, this run): `gatepass_results.json`, `summary.md`, `results.jsonl` (30 lines, one per instance × 2 arms), `logs\` (60 logs) in `%LOCALAPPDATA%\Temp\opencode\gatepass\`
This report: `report-run2.md` (does not overwrite `report-run.md`, the earlier BLOCKED-BUSY report)

## VERDICT: GO

Pre-registered rule (task + gatepass README): promote gate=5 iff PAR-2 improves or is neutral within ~2% AND zero solve→UNKNOWN flips A→B.

- PAR-2: A (gate off) **891.932**, B (`--binary-factor-gate 5`) **901.292**, Δ(B−A) = **+9.36 = +1.05%** → neutral within ~2%. Benign cause identified (below): 8.503 of the 9.36 comes from one gate-inert cell (idx05, no admission line in either arm, same method/verdict). Excluding idx05: Δ = +0.857 (+0.10%). On the gate-relevant subset (B admission line present, n=13): Δ = +0.630 (+0.09%).
- Solve→UNKNOWN flips A→B: **zero**. SAT↔UNSAT flips: **zero**. All 30 verdict pairs identical.
- No binary-factor winner flipped out: idx13/14/15 are `binary-factor` in both arms, admitted in both, UNSAT in both.
- Aux-leg cells (idx16 SDP_96, idx17 SDP_106): admitted in B via aux-leg, UNKNOWN in both arms at cap — no verdict/wall loss observable (PAR-2 penalty identical at 2×cap); see undecidable note per-cell.
- Data completeness: 30/30 records, `complete=true`, exit 0. SHA-256 (decompressed) match 30/30, bytes match 30/30, zero crashes/exceptions, runner `flags` empty on all rows.
- Model verification: all 26 SAT cells (13 instances × 2 arms) `model_check=ok`, zero FAILs. Solved verdicts match manifest `expected_verdict` in all 20 solved cells per arm (13 SAT + 7 UNSAT); remaining 10 per arm are UNKNOWN. Verdict mismatches vs rebase30 candidate: 0 for A, 0 for B (runner summary).

**Residual undecidable cells (explicit — admission effect cannot be evaluated there, no evidence fabricated):**
idx07, idx21 (schooltt), idx23, idx24, idx25, idx26, idx27, idx29 — no `c binary-factor admission` line in *either* arm; and idx28 arm B only (arm A has a line). Common cause in the logs: `detector_seconds` ≥ ~2.0s (the 2s detector cap at HEAD≥f4127f2 truncates the binary-factor scan before aux/admission is computed; router reports `aux=0`, source `router-aux-only`). On every such cell the observed verdict is identical in A and B and the winning method is never `binary-factor`, so these cells provide no flip evidence in either direction — they are undecidable *for the admission decision*, not evidence of harm or benefit. If the decider applies README item 5 literally ("admission lines present wherever binary-factor was considered" on every cell) as a hard gate, these 9 cell-instances are the residual risk and would need a detector-cap fix + targeted rerun; under the pre-registered GO rule as stated for this wave (PAR-2 within ~2% AND zero solve→UNKNOWN flips), the pass is GO.

Note the anticipated adv_gc truncation did **not** occur here: idx13/14/15/19 all have canonical admission lines in both arms (detector 0.049–0.395s ≪ 2s), adv_gc binary-factor wins are decidable (below). Schooltt (idx21) is the opposite: detector 2.264s (A) / 2.231s (B), aux=0, no admission line in either arm — the expected schooltt admission diagnostic is absent in this run, reported as data, not reconstructed.

## STEP 0 — idle precheck (re-verified by this session before launch)

- `tasklist` filtered for synsat/cmake/ninja/cl.exe/kissat: **no matches**.
- Python processes: one, PID 26380, `...Temp\ctx-exec-Xq3SHK\code.py` — harness sandbox (this agent's tool runner), not a solver / not the SUBREGATE runner. Command line inspected per instructions.
- WSL kissat: `wsl -d DebianSlim -e sh -c 'pgrep -a kissat'` → exit 1 (no match; distro stopped). Default distro is `docker-desktop` (no `bash` binary — execvpe failure on `bash`, used `sh`): `pgrep -a kissat` → exit 1. No kissat anywhere.
- `git rev-parse --short HEAD` = `1b514e6`, `git status --porcelain` empty.
- Runner `--require-head` passed (not exit 2): meta `exe_git_stamp = repo_head = 1b514e6acdd46321fc28009ee0b42bd5a08b9e15`.

Machine idle → proceed. Nothing killed, nothing launched before this check.

## STEP 1 — run

Command (exact, sequential, no `--force`):

```
python "$env:LOCALAPPDATA\Temp\opencode\gatepass\gate_pass.py" --exe C:\Users\Carson\Downloads\synsat\build\synsat.exe --require-head --baseline-caps
```

- Arms: A = gate off (`--strategy auto --time-limit <cap> --stats`), B = A + `--binary-factor-gate 5`. Caps mode: `baseline-caps (regression_check precedence)`. Symmetry off (exact rebase30 argv).
- Env scrubbing: meta `env_scrubbed_removed = 0` (no `SYNSAT_PROGRESS`/`SYNSAT_EXPERIMENT_*` present in child env to remove).
- Runner wall (meta `started_at`→`finished_at`): 2026-12-11T05:01:12.911−07:00 → 05:18:51.013−07:00 = **1058.1 s (17m38s)**, well inside the ~1.5h bound. Exit code 0. Post-run idle recheck: no synsat/cmake/ninja/cl, no WSL kissat, repo still clean @1b514e6.
- 30 instances × 2 arms = 60 planned runs, 60 executed, 30/30 records.
- Resume command (not needed — run complete; runner is resumable via `results.jsonl` if a future replay is interrupted): the exact command above.

## PAR-2 (recomputed independently from `gatepass_results.json`; matches runner summary)

PAR-2 = Σ solved walls + Σ 2×cap for UNKNOWN, at applied (baseline) caps.

| subset | n | A | B | Δ(B−A) | Δ% |
|---|---|---|---|---|---|
| all 30 | 30 | 891.932 | 901.292 | +9.360 | +1.05% |
| B admission line present | 13 | 685.718 | 686.348 | +0.630 | +0.09% |
| any-arm admission line | 14 | 690.265 | 690.794 | +0.529 | +0.08% |
| all except idx05 (largest mover) | 29 | 851.688 | 852.545 | +0.857 | +0.10% |
| binary-factor winner (either arm) | 3 | 17.906 | 18.250 | +0.344 | +1.92% (abs ≤0.46s/cell) |
| no admission in either arm | 16 | 201.667 | 210.498 | +8.831 | +4.38% (gate-inert; dominated by idx05) |

Largest per-cell PAR-2 deltas (B−A): idx05 **+8.503** (40.244→48.747s, UNSAT both, `portfolio-stable` both, det≈0.016s, no admission in either arm — gate cannot act on this cell; B wall 48.747 ≈ candidate wall 48.676, so arm A was the fast outlier: wall jitter, not a gate effect), idx29 +0.493, idx13 +0.456, idx18 +0.395, idx06 +0.215, idx08 +0.123; all other |Δ| ≤0.11s or 0.000 (both-UNKNOWN cap cells). No cell moved >2×.

## Flip list with cause attribution

Verdict flips (solve→UNKNOWN, UNKNOWN→solve, SAT↔UNSAT): **none, any cell**.

Method flips A→B (runner lists 3; all SAT→SAT, walls within 0.02–0.49s): **lane-race noise, not gate-caused** — no admission line in either arm (`aux=0`, `router-aux-only`), detector ≥2.0s in both arms, so `--binary-factor-gate 5` is never consulted on these cells; which competitive lane reports the model first is timing jitter:

| idx | instance | A | B | attribution |
|---|---|---|---|---|
| 26 | Medium-result_b29.af_78 | SAT 2.358s `seqbest-cdcl`, det 2.082 | SAT 2.377s `default-clone`, det 2.079 | lane race (gate-inert, no admission) |
| 27 | Medium-result_b30.af_80 | SAT 2.780s `seqbest-cdcl`, det 2.240 | SAT 2.844s `default-clone`, det 2.181 | lane race (gate-inert, no admission) |
| 29 | sembuster_7500.af_74 | SAT 4.366s `seqbest-cdcl`, det 2.029 | SAT 4.859s `default-clone`, det 2.035 | lane race (gate-inert, no admission); +0.493s is the cell wall jitter, not a gate effect |

Admission-decision flip (the only true gate-caused decision change):
- idx22 `constraints_16_0.5_1`: A admitted=1 (gate=0, aux=8, reduction 3.3%) → B **admitted=0, leg=`gated-out`** (gate=5). Both arms UNKNOWN at 30s cap (30.144/30.121s, competitive lanes present both). Gate functioning as designed; no solve lost (A did not solve it either). Whether gating-out helps or hurts beyond the cap on this cell is undecidable from a both-UNKNOWN outcome — stated, not assumed.

Admission-presence flip, not a gate decision:
- idx28 `sum_of_3_cubes_50_bits_91`: A has admission line (aux=999, 44597→38825, reduction 12.9%, admitted=1, det=1.872s); B has none (aux=0 router-only, det=2.016s ≥2s cap). Verdict/method identical (SAT, `default-clone`, model ok both). B admission outcome **undecidable** (scan truncated); not counted as gated-out.

Competitive-lane cells flagged separately (per instructions):
- idx16 `SDP_96_14_3612` (and idx17 SDP_106): competitive UNKNOWNs at cap in both arms; admission data identical between arms (aux=151, 41647→41185, reduction 1.1%; aux=180, 52475→51867, 1.2%); B admits via aux-leg (`aux≥100` despite reduction <5). Lane conflict totals differ between arms (competitive nondeterminism), verdicts/walls at cap unchanged. No gate-caused flip; aux-leg benefit/harm beyond "no flip at cap" is undecidable on a both-UNKNOWN cell.

Binary-factor winners (README rule 3): idx13 adv_gc_n200_k12, idx14 adv_gc_n300_k10, idx15 adv_gc_n100_k10 — `binary-factor` winner in both arms, admitted=1 in both (reduction-leg in B: 24.7% / 14.9% / 24.9%), UNSAT both, Δ +0.456 / +0.015 / −0.127s. None flipped out, none slowed materially.

## Admission-line table (per cell)

`adm` = admitted flag from canonical `c binary-factor admission` line (A gate=0, B gate=5); `—` = no line emitted (runner source `router-aux-only`, aux=0). B leg from runner (`reduction-leg` / `aux-leg` / `gated-out` / `unknown`); arm A leg not recorded by runner.

| idx | instance (short) | det A/B (s) | A verdict/wall/method | A adm (aux, red%, adm) | B verdict/wall/method | B adm (aux, red%, adm, leg) | rule applied |
|---|---|---|---|---|---|---|---|
| 0 | xor_op_n40_d3 | 0.652/0.602 | UNSAT 0.877 feature-transform | — (0,—,?) | UNSAT 0.825 feature-transform | — (0,—,?,unknown) | same, no flip |
| 1 | or_randxor_k3_n600 | —/— | UNSAT 0.028 xor-gauss | — | UNSAT 0.049 xor-gauss | — unknown | same |
| 2 | lightsout_sat_23 | —/— | UNSAT 0.022 xor-gauss | — | UNSAT 0.023 xor-gauss | — unknown | same |
| 3 | simon-r22-1 | 0.033/0.029 | SAT 0.066 default-clone | — | SAT 0.062 default-clone | — unknown | same |
| 4 | simon-r20-0 | 0.025/0.025 | SAT 0.055 default-clone | — | SAT 0.056 default-clone | — unknown | same |
| 5 | factorize-1022117 | 0.016/0.015 | UNSAT 40.244 portfolio-stable | — | UNSAT 48.747 portfolio-stable | — unknown | same verdict/method; +8.503s gate-inert jitter (no admission either arm) |
| 6 | toughsat_22bits_0 | 0.022/0.022 | SAT 14.356 default-clone | — | SAT 14.571 default-clone | — unknown | same |
| 7 | gus-md5-08 | 2.040/2.034 | UNKNOWN 30.170 (30s cap) | — | UNKNOWN 30.176 | — unknown | same; **undecidable admission** (det≥2s both) |
| 8 | Carry_Bits_Fast_12 | 0.053/0.052 | SAT 2.405 preprocessed-cdcl | — | SAT 2.528 preprocessed-cdcl | — unknown | same |
| 9 | clique_n5_k10 | 0.052/0.049 | UNKNOWN 30.064 | 338, 90.7%, 1 | UNKNOWN 30.059 | 338, 90.7%, 1, reduction-leg | same; admitted both |
| 10 | homer20.shuffled | 0.010/0.010 | UNKNOWN 30.050 | 198, 71.6%, 1 | UNKNOWN 30.047 | 198, 71.6%, 1, reduction-leg | same; admitted both |
| 11 | rphp_p25_r25 | 0.024/0.049 | UNKNOWN 60.132 | 350, 77.8%, 1 | UNKNOWN 60.138 | 350, 77.8%, 1, reduction-leg | same; admitted both |
| 12 | php_sudoku_p20_h19 | 0.021/0.020 | UNKNOWN 60.061 | 331, 70.9%, 1 | UNKNOWN 60.062 | 331, 70.9%, 1, reduction-leg | same; admitted both |
| 13 | adv_gc_n200_k12 | 0.265/0.395 | UNSAT 14.707 binary-factor | 3076, 24.7%, 1 | UNSAT 15.163 binary-factor | 3076, 24.7%, 1, reduction-leg | same; bf winner retained |
| 14 | adv_gc_n300_k10 | 0.254/0.254 | UNSAT 1.851 binary-factor | 2861, 14.9%, 1 | UNSAT 1.866 binary-factor | 2861, 14.9%, 1, reduction-leg | same; bf winner retained |
| 15 | adv_gc_n100_k10 | 0.074/0.069 | UNSAT 1.348 binary-factor | 987, 24.9%, 1 | UNSAT 1.221 binary-factor | 987, 24.9%, 1, reduction-leg | same; bf winner retained |
| 16 | SDP_96_14_3612 | 0.154/0.162 | UNKNOWN 60.157 | 151, 1.1%, 1 | UNKNOWN 60.141 | 151, 1.1%, 1, **aux-leg** | same; competitive UNKNOWN, lane-race cell, no flip |
| 17 | SDP_106_15_2616 | 0.275/0.258 | UNKNOWN 30.174 | 180, 1.2%, 1 | UNKNOWN 30.135 | 180, 1.2%, 1, **aux-leg** | same; aux-leg, no flip |
| 18 | mrpp_8x8_20_14 | 0.207/0.232 | SAT 6.458 seqbest-cdcl | 1861, 43.9%, 1 | SAT 6.853 seqbest-cdcl | 1861, 43.9%, 1, reduction-leg | same |
| 19 | adv_gc_n50_k14 | 0.049/0.072 | UNKNOWN 30.050 | 714, 53.5%, 1 | UNKNOWN 30.063 | 714, 53.5%, 1, reduction-leg | same; admitted both (decidable, det≪2s) |
| 20 | ntil-90d-34 | 0.318/0.302 | SAT 1.354 default-clone | 46, 16.0%, 1 | SAT 1.245 default-clone | 46, 16.0%, 1, reduction-leg | same |
| 21 | schooltt-5-7-11-…-seed2 | 2.264/2.231 | UNKNOWN 30.437 | — (aux=0) | UNKNOWN 30.454 | — (aux=0, unknown) | same verdict; **undecidable admission — schooltt diagnostic absent (det≥2s both arms)** |
| 22 | constraints_16_0.5_1 | 0.165/0.156 | UNKNOWN 30.144 | 8, 3.3%, 1 (gate=0) | UNKNOWN 30.121 | 8, 3.3%, **0, gated-out** (gate=5) | only true gate decision change; no solve lost (both UNKNOWN) |
| 23 | Medium-result_b14.af_285 | 2.025/2.031 | SAT 6.410 default-clone | — | SAT 5.864 default-clone | — unknown | same; undecidable admission (det≥2s) |
| 24 | sembuster_4200.af_72 | 2.016/2.043 | SAT 4.213 seqbest-cdcl | — | SAT 4.271 seqbest-cdcl | — unknown | same; undecidable admission |
| 25 | Medium-result_b30.af_61 | 2.016/2.001 | SAT 3.487 seqbest-cdcl | — | SAT 3.422 seqbest-cdcl | — unknown | same; undecidable admission |
| 26 | Medium-result_b29.af_78 | 2.082/2.079 | SAT 2.358 seqbest-cdcl | — | SAT 2.377 default-clone | — unknown | method flip = lane race; undecidable admission |
| 27 | Medium-result_b30.af_80 | 2.240/2.181 | SAT 2.780 seqbest-cdcl | — | SAT 2.844 default-clone | — unknown | method flip = lane race; undecidable admission |
| 28 | sum_of_3_cubes_50_bits_91 | 1.872/2.016 | SAT 4.547 default-clone | 999, 44597→38825, 12.9%, 1 | SAT 4.446 default-clone | — (aux=0) unknown | same verdict/method; **B undecidable** (det crosses 2s only in B) |
| 29 | sembuster_7500.af_74 | 2.029/2.035 | SAT 4.366 seqbest-cdcl | — | SAT 4.859 default-clone | — unknown | method flip = lane race; undecidable admission |

Admission-line presence totals (runner): A 14/30, B 13/30 (difference is idx28 B truncation). Canonical `gate=` values verified in raw lines (A gate=0, B gate=5 wherever present). All admission counts (aux, binary_before/after, reduction_pct) are identical between arms on every cell where both lines are present, including the gated-out cell idx22 — the gate changes only the admitted flag at gate=5, exactly as designed.

## Caveats / unresolved

- Single-run walls, no internal noise estimate (per README). The +1.05% aggregate is within the pre-registered ~2% neutral band and is explained by idx05 jitter on a gate-inert cell; a median-of-3 on movers (idx05 first) would tighten this, but the pre-registered rule does not require it at Δ≤2% with zero flips.
- Both-UNKNOWN cells (idx09–12, 16, 17, 19, 22 competitive; idx07, 21 truncated) cannot show gate benefit/harm beyond "no flip at cap" — in particular aux-leg cells 16/17 and gated-out cell 22 are undecidable beyond that statement.
- Admission-undecidable cells (7, 21, 23–27, 29 both arms; 28 arm B) share `detector_seconds` ≥2.0s. This is a detector-cap/logging limitation at this HEAD, not evidence about gate=5. A future pass after a detector-cap change could rerun just those instances (`--only` substrings) on an idle machine; not done here (no repo/binary changes in scope).
- Candidate (rebase30) PAR-2 figures in summary (1012.408 at applied caps / 832.408 at own caps) are context only; per README, candidate walls are not directly comparable — decision rests on A-vs-B at HEAD 1b514e6.

## Bottom line

**GO** — promote `--binary-factor-gate 5` under the pre-registered rule: PAR-2 B−A = +9.36 (+1.05%, ≤2% neutral; +0.09% on gate-relevant cells, remainder is one gate-inert jitter cell), zero solve→UNKNOWN flips, zero SAT↔UNSAT flips, binary-factor winners (adv_gc idx13–15) retained admitted in both arms, sole gated-out cell (idx22) solved in neither arm, aux-leg cells (16/17) unchanged at cap. Undecidable-for-admission cells: idx07, idx21 schooltt, idx23, idx24, idx25, idx26, idx27, idx29 (both arms, detector ≥2s) and idx28 arm B — listed explicitly above; verdicts identical in A/B on all of them.
