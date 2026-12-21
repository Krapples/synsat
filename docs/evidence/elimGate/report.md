# Timed paired gate — ELIMSUB vs PLAIN on SDP_106 (identity + 3 perms)

Replication only — promotion NOT decided here. Predeclared reading applied exactly as specified.

## 0. Predeclared reading (applied)

**Reading: INCONCLUSIVE**

- ELIMSUB solves where PLAIN does not (extra orderings): **1** ['identity']
- PLAIN solves that ELIMSUB does not (flips): **0** []
- Both SAT: 0 []; neither SAT: 3 ['perm1', 'perm2', 'perm3']
- GO iff ELIMSUB SAT on ≥2 of 4 orderings where PLAIN times out AND zero PLAIN-solves flip to timeout under ELIMSUB.
- KILL iff ELIMSUB solves 0 extra orderings, OR any PLAIN solve flips to timeout under ELIMSUB.
- Otherwise INCONCLUSIVE (no promotion).

## 1. Binary / repo

- Binary: `C:\Users\Carson\Downloads\synsat\build\synsat.exe`
- SHA-256 at start: `9bd10953b06c8c686a4119baefad402e755bd0f2ca7c1eecd867e62508e3045a` (1,014,784 bytes)
- SHA-256 at finish (runner): `9bd10953b06c8c686a4119baefad402e755bd0f2ca7c1eecd867e62508e3045a` unchanged=True
- SHA-256 re-verified at analysis: `9bd10953b06c8c686a4119baefad402e755bd0f2ca7c1eecd867e62508e3045a` unchanged_vs_start=True
- Git HEAD at start: `2f20c34e84e9c03d215de73197f5065e6115ec84`
- Git status porcelain at start: `''`
- Start: 2026-12-11T07:47:53-07:00; runner finish: 2026-12-11T08:06:54-07:00; **total wall (runner): 1141.0 s**
- No edits, no rebuilds. All artifacts under elimGate/.
- Interruption/resume: harness background-shell 600 s timeout SIGTERM'd runner1 during cell 6 (after cells 1–5 recorded); orphan synsat (cell-6 cmdline verified) killed; `resume_runner.py` ran cells 6–9 with a fresh sentinel before cell 6 (`pre_resume_cell6_perm2_ELIMSUB`). See `interruptions.jsonl`. Total wall is start→finish wall-clock incl. gap (`meta.json: total_wall_s`); resume segment wall also recorded there.
- Resume note in meta: runner1 killed by 600s harness shell timeout during cell6; orphan PID47172 killed; resume_runner ran cells 6-9. See interruptions.jsonl.
- Aborted attempt archived: 1 record(s) in `aborted_attempts.jsonl` (cell-6 first try killed at 89.12 s by taskkill of orphaned synsat after harness timeout; recorded ERROR_rc1/no stats by surviving parent; archived and rerun).

## 2. Protocol

- Arms: PLAIN = (no flags); ELIMSUB = `--eliminate --subsume`; ELIM (bare, isolation reference, identity only, last) = `--eliminate`.
- Every main cell: `--time-limit 120 --stats --stats-json --no-progress <cnf>`. External kill 180 s/cell (subprocess timeout).
- Order per ordering index alternates to cancel drift: idx0 identity PLAIN→ELIMSUB; idx1 perm1 ELIMSUB→PLAIN; idx2 perm2 PLAIN→ELIMSUB; idx3 perm3 ELIMSUB→PLAIN. Bare-ELIM identity last.
- Precheck before every cell and sentinel: tasklist scan for synsat/kissat/cmake/cl, poll ≤60 s until quiet. Recorded per cell.
- Env: child env strips all SYNSAT_* and DWARF_*; asserted after scrub. Parent SYNSAT_*/DWARF_* recorded per cell.
- Sentinel: tiny planted SAT (elimcal file, byte-identical copy, sha in §4 table) between blocks (pre/post each ordering block + bare-ELIM block). Baseline = 7 runs before blocks; flag ratio >3× median. Pre-block >3× → wait 5 s, retry ≤3 before block (flagged in log if still >3×). Post-block >3× flagged.
- SAT model verification: `satcomp_bench.verify_model` against the exact file solved (permuted file itself for perms). Exit 10 + trust_tier from --stats-json also recorded. No map-back to original variables (permute_cnf saves no inverse map; only var_perm_sha256_16) — see §3.

## 3. Permutations (satcomp_bench.permute_cnf, imported)

- Source xz: `37fa67bd34cc613f3fc6954cdee943c1-SDP_106_15_2616.sanitized.cnf.xz` from tools/frozen30; manifest sha256_xz=2c2a96379219a1db32a108a2f7124c1f348423f285ab38d518e658a6ed51c9af actual=2c2a96379219a1db32a108a2f7124c1f348423f285ab38d518e658a6ed51c9af ok=True.
- Decompressed identity sha256=963d927756577512429473068fe0a0153d24ea255c4577b05ccf4a5d6a0750f5 ok_vs_manifest=True bytes=1,306,345 (manifest nvars=52675, nclauses=78594, expected SAT).
- Seed rule: `permute_seed_for(xz.name, rep, seed_base=0)` → base = first 4 bytes LE of sha256(xz.name), seed=(base+1000003·rep) & 0x7FFFFFFF. Reps 1,2,3. Clause order shuffled, literals shuffled within clauses, seeded variable renaming (signs preserved).
- Map-back: **unavailable** — permute_cnf returns only var_perm_sha256_16; no inverse var map is saved. SAT models verified against the permuted file itself via satcomp_bench.verify_model.

| ordering | rep | seed | file | sha256 | bytes | nvars | nclauses | var_perm_sha256_16 |
|---|---:|---:|---|---|---:|---:|---:|---|
| identity | — | — | `identity_SDP_106_15_2616.cnf` | `963d927756577512429473068fe0a0153d24ea255c4577b05ccf4a5d6a0750f5` | 1,306,345 | 52,675 | 78,594 | — |
| perm1 | 1 | 304077306 | `perm1_SDP_106_15_2616.cnf` | `8f366485012e1f62b93a400621d3d7ee4bd308548363a25ed14547d8ab789a00` | 1,400,902 | 52,675 | 78,594 | `a0ef3750e37b5b15` |
| perm2 | 2 | 305077309 | `perm2_SDP_106_15_2616.cnf` | `43327cdf1c45bd39ac6d04e5875f4dc847f2aef46a0fb9195b7fb4dc2fd88792` | 1,401,614 | 52,675 | 78,594 | `9e05a0c07df8f94c` |
| perm3 | 3 | 306077312 | `perm3_SDP_106_15_2616.cnf` | `7a956bb5de74cc70c9343813712d8421831516527452eba80c7cd1ad6df666aa` | 1,400,600 | 52,675 | 78,594 | `94a3e6b1e80a6ad6` |

Full manifest: `perm_manifest.json`. Permuted files in `instances/`.

## 4. Sentinel stability

- Baseline (7 runs): walls [0.018, 0.0177, 0.0192, 0.0194, 0.0183, 0.0183, 0.019] → median 0.0183 s
- In-block sentinels: 11 runs; flagged >3× median: **0**

| label | wall (s) | ratio to baseline median | >3×? | rc |
|---|---:|---:|:---:|---:|
| pre_ord0_identity | 0.0180 | 0.98 | no | 10 |
| post_ord0_identity | 0.0191 | 1.04 | no | 10 |
| pre_ord1_perm1 | 0.0177 | 0.96 | no | 10 |
| post_ord1_perm1 | 0.0197 | 1.07 | no | 10 |
| pre_ord2_perm2 | 0.0184 | 1.00 | no | 10 |
| pre_resume_cell6_perm2_ELIMSUB | 0.0216 | 1.18 | no | 10 |
| post_ord2_perm2 | 0.0180 | 0.98 | no | 10 |
| pre_ord3_perm3 | 0.0176 | 0.96 | no | 10 |
| post_ord3_perm3 | 0.0181 | 0.99 | no | 10 |
| pre_bareELIM_identity | 0.0169 | 0.92 | no | 10 |
| post_bareELIM_identity | 0.0403 | 2.20 | no | 10 |

- Machine quiet at spawn for all 9 cells: True. Initial offenders any: False.
- Sentinel file: `sentinel_tiny_sat.cnf` sha256 `e0bc3dd020c852b637be5a4d98beb868d4f9b0726e1c054da658b4c64386f248` (352,455 B), copied byte-for-byte from elimcal.

## 5. Results

| seq | ordering | arm | verdict | wall (s) | conflicts | props/conf | dec/conf | scans/conf | elim. vars | inproc. subsumed | subsumed_clauses | trust_tier | model verify |
|---:|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---|---|
| 1 | identity | PLAIN | UNKNOWN (rc 0) | 120.036 | 321,762 | 4488.2 | 5.83 | 3931.5 | 0 | 0 | 0 | unknown | — |
| 2 | identity | ELIMSUB | SAT (rc 10) | 35.634 | 146,938 | 2220.5 | 4.32 | 8005.6 | 35,274 | 3,454 | 0 | proof-backed | ok (78594 cl.) |
| 3 | perm1 | ELIMSUB | UNKNOWN (rc 0) | 120.040 | 627,522 | 1661.6 | 3.54 | 7141.6 | 36,261 | 8,177 | 0 | unknown | — |
| 4 | perm1 | PLAIN | UNKNOWN (rc 0) | 120.053 | 251,477 | 4495.8 | 6.78 | 3795.6 | 0 | 0 | 0 | unknown | — |
| 5 | perm2 | PLAIN | UNKNOWN (rc 0) | 120.037 | 280,296 | 4646.9 | 7.10 | 4066.0 | 0 | 0 | 0 | unknown | — |
| 6 | perm2 | ELIMSUB | UNKNOWN (rc 0) | 120.047 | 506,067 | 1951.5 | 5.28 | 7878.2 | 36,431 | 9,941 | 0 | unknown | — |
| 7 | perm3 | ELIMSUB | UNKNOWN (rc 0) | 120.049 | 605,277 | 1629.8 | 3.43 | 7238.0 | 36,438 | 12,786 | 0 | unknown | — |
| 8 | perm3 | PLAIN | UNKNOWN (rc 0) | 120.036 | 289,421 | 4465.8 | 6.16 | 3950.8 | 0 | 0 | 0 | unknown | — |
| 9 | identity | ELIM | UNKNOWN (rc 0) | 120.044 | 520,105 | 2378.5 | 4.62 | 9147.2 | 31,887 | 0 | 0 | unknown | — |

Notes: verdict UNKNOWN = internal --time-limit 120 expiry (exit 0) unless timed_out_external=true. SAT cells verified externally (model verify column) in addition to exit 10.

### Paired table

| ordering | PLAIN | ELIMSUB | extra/flip |
|---|---|---|---|
| identity | UNKNOWN 120.0s conf=321,762 | SAT 35.6s conf=146,938 | ELIMSUB extra |
| perm1 | UNKNOWN 120.1s conf=251,477 | UNKNOWN 120.0s conf=627,522 | neither |
| perm2 | UNKNOWN 120.0s conf=280,296 | UNKNOWN 120.0s conf=506,067 | neither |
| perm3 | UNKNOWN 120.0s conf=289,421 | UNKNOWN 120.0s conf=605,277 | neither |

## 6. Bare-ELIM isolation reference (identity, last)

- ELIM identity: UNKNOWN wall 120.044 s, conflicts 520,105, props/conf 2378.5, dec/conf 4.62, scans/conf 9147.2, elim vars 31,887, inproc subsumed 0. Compare §5 identity PLAIN/ELIMSUB rows. (Reference only; not part of paired reading.)

## 7. Caveats / unresolved

- Permutation changes search trajectory arbitrarily; extra solves count orderings, not a mechanism claim. Promotion is NOT decided by this gate (validation panel decides).
- UNKNOWN cells are censored at 120 s internal limit; conflict counts at censoring are recorded but time-to-SAT for UNSOLVED arms is >120 s, unresolved.
- If any block sentinel flagged >3×, its cells are flagged in §4 (pre-block flags were retried before cells ran; post-block flags do not per se invalidate but are recorded).
- Model verification is against the permuted file solved; no map-back to original SDP_106 variables is available from permute_cnf outputs (see §3). A SAT on a permuted copy still proves the original SAT by construction (bijection), but the assignment itself was not translated back.

## 8. Files

- `report.md` (this file), `results.jsonl` (per-cell records incl. full stats), `sentinel_log.jsonl`, `perm_manifest.json`, `meta.json`, `runner.py`, `resume_runner.py`, `analyze.py`, `runner.log`, `resume.log`, `interruptions.jsonl`.
- `instances/` identity + perm1/2/3 CNFs + sentinel copy. `logs/` per-cell stdout/stderr/argv.json.
- Total wall (runner): 1141.0 s. Binary sha unchanged start→finish→analysis: True.
