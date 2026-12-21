# ELIMSUB Timed Validation Panel - KILL

**Reading: KILL** (predeclared: PROMOTE-CANDIDATE iff ELIMSUB solves >=1 additional instance PLAIN times out on, zero PLAIN-solves flipped to timeout, AND mrpp ELIMSUB wall <=1.10x PLAIN; KILL iff 0 additional solves, or >=1 flip, or mrpp >1.10x; else INCONCLUSIVE)

## 1. Binary / repo
- HEAD: `2f20c34e84e9c03d215de73197f5065e6115ec84`
- Binary: `C:\Users\Carson\Downloads\synsat\build\synsat.exe` bytes=1014784
- sha256 start: `9bd10953b06c8c686a4119baefad402e755bd0f2ca7c1eecd867e62508e3045a`
- sha256 finish: `9bd10953b06c8c686a4119baefad402e755bd0f2ca7c1eecd867e62508e3045a` unchanged=True
- Start: 2026-12-11T08:08:25-07:00 Finish: 2026-12-11T08:23:55-07:00 total_wall=930.2s
- git status at start: clean

## 2. Protocol
- Identity ordering only, 5 frozen30 instances (decompressed, sha256_xz and sha256_decompressed verified vs manifest.json; exact xz names in meta.json manifest_entries).
- Arms per instance: PLAIN (`[]`) and ELIMSUB (`--eliminate --subsume`), order alternated per instance (idx0 PLAIN-first, idx1 ELIMSUB-first, ...). All cells `--time-limit 120 --stats --stats-json --no-progress`, external kill 180s, sequential.
- Precheck quiet before each cell (no synsat/kissat/cmake/cl offenders at spawn; waits up to 60s). Child env scrubbed of SYNSAT_* and DWARF_* (asserted absent in child; parent lists recorded per cell in results.jsonl/argv.json).
- Sentinel tiny SAT pre/post each instance block (i.e. between instances); >3x baseline median flags epoch (up to 3 retries after 5s, all attempts logged).
- Verdict UNKNOWN = internal --time-limit 120 expiry (exit 0) unless timed_out_external=true. SAT cells verified externally via satcomp_bench.verify_model against the solved identity file.

## 3. Sentinel stability
- Baseline (7 runs): walls [0.0181, 0.0179, 0.0192, 0.0196, 0.0189, 0.0181, 0.0189] -> median 0.0189 s
- In-block sentinel runs: 10 (incl retries); flagged >3x median attempts: 0
  - pre_idx0_gus-md5-08: wall=0.0192s ratio=1.02 flag=False quiet=True
  - post_idx0_gus-md5-08: wall=0.0179s ratio=0.95 flag=False quiet=True
  - pre_idx1_constraints_16_0.5_1: wall=0.0171s ratio=0.91 flag=False quiet=True
  - post_idx1_constraints_16_0.5_1: wall=0.0231s ratio=1.22 flag=False quiet=True
  - pre_idx2_schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2: wall=0.0188s ratio=1.00 flag=False quiet=True
  - post_idx2_schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2: wall=0.0206s ratio=1.09 flag=False quiet=True
  - pre_idx3_mrpp_8x8_20_14: wall=0.0430s ratio=2.28 flag=False quiet=True
  - post_idx3_mrpp_8x8_20_14: wall=0.0189s ratio=1.00 flag=False quiet=True
  - pre_idx4_SDP_96_14_3612: wall=0.0184s ratio=0.98 flag=False quiet=True
  - post_idx4_SDP_96_14_3612: wall=0.0176s ratio=0.93 flag=False quiet=True
- Machine quiet at spawn for all 10 cells: True.
- Sentinel file: `instances/sentinel_tiny_sat.cnf` sha256 `e0bc3dd020c852b637be5a4d98beb868d4f9b0726e1c054da658b4c64386f248` (352455 B), copied byte-for-byte from elimcal.

## 4. Results
Notes: props/conf = propagations/conflicts, scans/conf = long_clause_literal_scans/conflicts, dec/conf = decisions/conflicts, eliminated = eliminated_variables, subsumed = inprocess_subsumed (subsumed_clauses in results.jsonl).

| idx | instance | expected | arm (order) | verdict | wall s | conflicts | props/conf | scans/conf | dec/conf | eliminated | subsumed | trust_tier | model verify |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 0 | gus-md5-08 | UNSAT | PLAIN (seq 1; order PLAIN > ELIMSUB) | UNKNOWN | 120.033 | 21,144 | 21755.6 | 24062.6 | 3.927 | 0 | 0 | unknown | - |
| 0 | gus-md5-08 | UNSAT | ELIMSUB (seq 2; order PLAIN > ELIMSUB) | UNSAT | 74.884 | 25,595 | 10754.3 | 34712.6 | 3.367 | 43,785 | 342 | unverified | - |
| 1 | constraints_16_0.5_1 | UNSAT | PLAIN (seq 4; order ELIMSUB > PLAIN) | UNKNOWN | 120.037 | 894,006 | 194.9 | 20051.3 | 9.986 | 0 | 0 | unknown | - |
| 1 | constraints_16_0.5_1 | UNSAT | ELIMSUB (seq 3; order ELIMSUB > PLAIN) | UNKNOWN | 120.029 | 1,346,937 | 81.7 | 12451.6 | 9.889 | 1,372 | 0 | unknown | - |
| 2 | schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2 | SAT | PLAIN (seq 5; order PLAIN > ELIMSUB) | SAT | 110.764 | 442,392 | 1944.9 | 5401.6 | 506.881 | 0 | 0 | proof-backed | ok |
| 2 | schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2 | SAT | ELIMSUB (seq 6; order PLAIN > ELIMSUB) | UNKNOWN | 120.055 | 238,489 | 1823.1 | 3989.1 | 580.347 | 7,957 | 48 | unknown | - |
| 3 | mrpp_8x8_20_14 | SAT | PLAIN (seq 8; order ELIMSUB > PLAIN) | SAT | 7.683 | 196,642 | 306.1 | 603.5 | 19.264 | 0 | 0 | proof-backed | ok |
| 3 | mrpp_8x8_20_14 | SAT | ELIMSUB (seq 7; order ELIMSUB > PLAIN) | SAT | 26.670 | 641,122 | 117.9 | 999.7 | 9.861 | 5,855 | 7,599 | proof-backed | ok |
| 4 | SDP_96_14_3612 | SAT | PLAIN (seq 9; order PLAIN > ELIMSUB) | UNKNOWN | 120.029 | 345,400 | 3865.0 | 3478.8 | 5.820 | 0 | 0 | unknown | - |
| 4 | SDP_96_14_3612 | SAT | ELIMSUB (seq 10; order PLAIN > ELIMSUB) | SAT | 90.548 | 541,359 | 1475.0 | 6215.1 | 3.854 | 28,343 | 7,838 | proof-backed | ok |

### Per-instance deltas (ELIMSUB vs PLAIN)
| instance | verdict PLAIN -> ELIMSUB | wall ratio E/P | wall delta s | conflicts P -> E (ratio) | classification |
|---|---|---|---|---|---|
| gus-md5-08 | UNKNOWN -> UNSAT | 0.624 | -45.149 | 21,144 -> 25,595 (1.211) | ADDITIONAL SOLVE |
| constraints_16_0.5_1 | UNKNOWN -> UNKNOWN | 1.000 | -0.008 | 894,006 -> 1,346,937 (1.507) | neither solves |
| schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2 | SAT -> UNKNOWN | 1.084 | +9.292 | 442,392 -> 238,489 (0.539) | FLIP (plain solve lost) |
| mrpp_8x8_20_14 | SAT -> SAT | 3.471 | +18.987 | 196,642 -> 641,122 (3.260) | both solve |
| SDP_96_14_3612 | UNKNOWN -> SAT | 0.754 | -29.481 | 345,400 -> 541,359 (1.567) | ADDITIONAL SOLVE |

## 5. Reading (predeclared)
- Additional ELIMSUB solves (PLAIN timeout/UNKNOWN -> ELIMSUB solved): **2** ['gus-md5-08', 'SDP_96_14_3612']
- Flips (PLAIN solved -> ELIMSUB timeout/UNKNOWN): **1** ['schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2']
- mrpp wall: PLAIN 7.683s (SAT) -> ELIMSUB 26.670s (SAT) ; ratio ELIMSUB/PLAIN = 3.4714 (threshold 1.10)
- **KILL**
- Kill triggers: >=1 flip ['schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2']; mrpp ratio 3.4714 > 1.10.

## 6. Artifacts
- `results.jsonl` (one record per cell incl full stats, argv, precheck, env scrub, model_verify), `sentinel_log.jsonl`, `meta.json`, `runner.py`, `analyze.py`, `runner.log`, `logs/cell_*.{stdout,stderr,argv.json}`, `logs/sentinel_*`, `instances/*.cnf` (decompressed identity files, sha-verified).
- Context (not re-run here): elimGate found ELIMSUB solves SDP_106 identity @35.6s/146,938 conf (replicated), 0/3 perms solve either arm, bare --eliminate identity UNKNOWN; gate INCONCLUSIVE. This panel is identity-ordering only on the 5 listed instances.
