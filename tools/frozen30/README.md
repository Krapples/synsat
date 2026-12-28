# frozen30 — frozen 30-instance regression corpus

A fixed set of 30 SAT instances (exact-byte `.cnf.xz` copies from the local
corpus `F:\SATSolver`, read-only during construction) with a SHA-256
manifest and quiescent-machine `synsat` baselines, built 2026-12-10
(W37-B, EVAL-2 design). Purpose: regression detection — any future build can
be run against this set and compared instance-by-instance.

- Instances: 30 (see table below; full filenames in `manifest.json`)
- Total xz size: 7,366,804 bytes (7.37 MB); every file ≤ 2 MB
  (largest: `Medium-result_b14.af_285`, 1,013,076 bytes xz)
- Total decompressed size: 490,270,245 bytes
- Families: `xor_affine` 5, `factorization_circuit` 4, `symmetry_php` 4,
  `crafted_graph` 7, `industrial_scheduling` 6, `trivial_sanity` 4
- Known-hard targets included (4): `adv_gc_n200_k12`, `clique_n5_k10`,
  `homer20`, `xor_op_n40_d3` (flagged `hard_target` in the manifest)

Historical-baseline label (Phase 13D): the baselines below are
historical evidence measured on 2026-12-10/11 with the C++ 0.9.0
`synsat` binary quoted in "How the baselines were measured". The
C++ tree has since been deleted; `synsat.exe` is now the C solver
(`cfull/`), which accepts the same `--competitive` / plain configs,
but neither baseline is a like-for-like measurement of the current
C executable and neither is a C gate target. Current C gates are
`tools/counter_budgets.*` (`test_counter_budgets`) and the
differential audit (`test_differential_audit`). The measured table
and `manifest.json` are unchanged historical records.

## Files

- `*.cnf.xz` — the 30 instances, byte-identical copies of the corpus files
  (copy integrity was verified by xz SHA-256 in `manifest.json`).
- `manifest.json` — per instance: `file`, `family_tag`,
  `sha256_decompressed`, `bytes_decompressed`, `expected_verdict`,
  `expected_source`, `kissat_ref_s` (+ source), both synsat baselines,
  `cap_s=60`, per-config caps actually used, observed verdicts, run walls.
- `tools/fetch_corpus.py` — verifier/restorer (see below).

## Selection

Preference was for instances with a prior kissat solve in the 2–60 s band in
the satcomp prescreen/results data
(`%TEMP%/opencode/satcomp{2,3,4,5}/prescreen.csv`, `…/results.csv`, plus
satcomp/satcomp6 results for the hard targets). That band is thin — e.g.
satcomp2's funnel kept only 4 of 40 prescreened instances in-band — so after
the known-band picks were exhausted, same-family substitutes with known
verdicts were used:

- `trivial_sanity`: kissat solves in <1 s (runtime-trivial band).
- `adv_gc_n50_k14_UNSAT_s42` (crafted_graph substitute): all known-band
  adv_gc instances are already used; this prescreened instance
  (kissat TIMEOUT@20 s, satcomp3) fills the 7th crafted slot. Its expected
  UNSAT rests on the `_UNSAT_s42` construction label shared with
  kissat-verified adv_gc siblings — confidence MEDIUM (noted per-instance).
- `rphp_p25_r25` (symmetry_php): the corpus holds only three PHP-named files
  (`rphp_p25_r25`, `php_sudoku_p15_h14`, `php_sudoku_p20_h19`). Expected UNSAT
  rests on a prior `synsat --symmetry` UNSAT (satcomp, 0.122 s; unverified
  symmetry mode) — confidence MEDIUM, noted per-instance.
  `php_sudoku_p20_h19` by contrast was verified this session to contain the
  full PHP(20,19) subformula (all 20 width-19 pigeon clauses and all 3,610
  per-hole pairwise clauses), so its UNSAT label is proven, not assumed.
- `mrpp_8x8_20_14` is tagged `crafted_graph` (path-planning graph encoding);
  `ntil-90d-34` and the `Medium-*`/`sembuster_*` verification instances are
  grouped under `industrial_scheduling` per the EVAL-2 buckets;
  `simon-r20-0`/`simon-r22-1` are the `xor_affine` representatives (Simon is
  an XOR-heavy ARX encoding) beyond `xor_op_n40_d3`, `or_randxor…`, and the
  affine Lights-Out instance.
- One kissat-time conflict is recorded in the manifest:
  `adv_gc_n300_k10` was 9.258 s in satcomp2 but 2.452 s in satcomp3/satcomp6;
  the later agreed value is used.

Every filename was verified present in `F:\SATSolver` before copying; the
four hard targets exist there under their hashed corpus names (see manifest).

## How the baselines were measured

- Binary: `build/synsat.exe` (757,760 bytes, mtime 2026-12-10 20:25:17
  −07:00). Presumed built from tree `2677aea…` (Wave 36, committed
  20:26:04); the binary was not rebuilt for this task. (Repo HEAD later
  advanced to `c13dcac…` during measurement by a parallel harness-only
  commit — `tools/satcomp_bench.py` + CI workflow, no solver code, verified
  via `git diff --stat`; the binary file itself never changed.)
- Date: 2026-12-10, evening (−07:00), machine otherwise idle; runs were
  strictly sequential, one solver process at a time.
- Per instance: decompress to a temp `.cnf`, then run
  `synsat --competitive --time-limit <cap>` and plain `synsat --time-limit
  <cap>` (default), record wall time and verdict (`s` line / exit code
  10=SAT, 20=UNSAT, 0 with `s UNKNOWN` at time-limit expiry).
- Median protocol: if a run solves in <10 s, it is repeated twice more and
  the median wall is the baseline; solves ≥10 s and timeouts are single-run.
- Caps: 60 s normally (manifest `cap_s=60`). A 30 s cap was used for a
  config only where a solve within 60 s was not plausible — kissat ref
  >20 s/timeout plus prior synsat TIMEOUT@60/120, or repeated prior
  synsat-default TIMEOUT@60 (per-instance caps and reasons in
  `manifest.json`). A trimmed timeout therefore means "not solved in 30 s",
  not "not solved in 60 s".
- Timeout encoding: baseline is `null`, with the cap in
  `baseline_cap_*_s` / `*_timeout_cap_s`; observed verdict is `UNKNOWN`.
- Verification: every SAT model was checked against the decompressed CNF
  with an inline Python clause check (set-membership semantics as in
  `tests/differential_audit.py:84-86`; numpy-vectorized, validated against a
  brute-force checker). Every solved verdict was asserted equal to
  `expected_verdict`. Result: competitive solved 19/30, default solved
  14/30, **zero verdict mismatches, zero model failures**.
- Wall accounting (honest): sum of all solver run walls = 1,333.4 s. Total
  batch elapsed was ~1,678 s (~28.0 min, over the ≤25 min target): one batch
  was aborted at 520 s by a tool timeout during a slow first-pass model
  check on a 130 MB CNF (instances 21–23 had completed and were saved;
  instance 24 was re-measured cleanly after the checker was optimized from
  ~90 s to ~2 s per parse and re-validated). Per-instance walls including
  decompression/checking sum to 1,623.1 s over the saved results.

Notable measurement outcomes (baselines are as-measured, not as-prior):
`SDP_96_14_3612` competitive timed out at 60 s here despite 0.5–3.3 s solves
in satcomp2/satcomp6, and on `Medium-*`/`sembuster_*` the competitive config
was 10–40× slower than default (e.g. sembuster_7500: 23.7 s vs 0.7 s).
Treat competitive baselines on those instances as unstable/alarmed, not
precise (see Caveats).

## Baseline table (seconds; null = timeout at the cap noted in manifest.json)

| instance | family | expected | kissat_ref | synsat_competitive | synsat_default |
|---|---|---|---|---|---|
| xor_op_n40_d3.cnf.xz | xor_affine | UNSAT | null | 0.658 | null |
| or_randxor_k3_n600_m600.cnf.xz | xor_affine | UNSAT | 11 | 0.027 | null |
| lightsout_sat_23_unbounded_direct_random50_2_unsat.sanitized.cnf.xz | xor_affine | UNSAT | null | 0.023 | null |
| simon-r22-1.sanitized.cnf.xz | xor_affine | SAT | 0.017 | 0.058 | 0.022 |
| simon-r20-0.sanitized.cnf.xz | xor_affine | SAT | 0.01 | 0.055 | 0.023 |
| factorize-1022117.sanitized.cnf.xz | factorization_circuit | UNSAT | 17.115 | 29.951 | null |
| toughsat_22bits_0.cnf.xz | factorization_circuit | SAT | 13.394 | 14.58 | 12.883 |
| gus-md5-08.cnf.xz | factorization_circuit | UNSAT | 40.271 | null | null |
| Carry_Bits_Fast_12.cnf.cnf.xz | factorization_circuit | SAT | 0.32 | 8.48 | null |
| clique_n5_k10.sanitized.cnf.xz | symmetry_php | UNSAT | 7.5 | null | null |
| homer20.shuffled.cnf.xz | symmetry_php | UNSAT | 45.6 | null | null |
| rphp_p25_r25.cnf.xz | symmetry_php | UNSAT | null | null | null |
| php_sudoku_p20_h19.sanitized.cnf.xz | symmetry_php | UNSAT | null | null | null |
| adv_gc_n200_k12_UNSAT_s42.sanitized.cnf.xz | crafted_graph | UNSAT | 15.196 | 12.786 | null |
| adv_gc_n300_k10_UNSAT_s42.sanitized.cnf.xz | crafted_graph | UNSAT | 2.452 | 1.723 | 39.15 |
| adv_gc_n100_k10_UNSAT_s42.sanitized.cnf.xz | crafted_graph | UNSAT | 0.459 | 1.121 | 11.496 |
| SDP_96_14_3612.sanitized.cnf.xz | crafted_graph | SAT | 11.165 | null | null |
| SDP_106_15_2616.sanitized.cnf.xz | crafted_graph | SAT | 42.976 | null | null |
| mrpp_8x8_20_14.cnf.xz | crafted_graph | SAT | 3.735 | 6.639 | 6.825 |
| adv_gc_n50_k14_UNSAT_s42.sanitized.cnf.xz | crafted_graph | UNSAT | null | null | null |
| ntil-90d-34.sanitized.cnf.xz | industrial_scheduling | SAT | 4.491 | 1.184 | 0.657 |
| schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2.sanitized.cnf.xz | industrial_scheduling | SAT | 10.703 | null | null |
| constraints_16_0.5_1.sanitized.cnf.xz | industrial_scheduling | UNSAT | 49.723 | null | null |
| Medium-result_b14.af_285.sanitized.cnf.xz | industrial_scheduling | SAT | 1.169 | null | 1.376 |
| sembuster_4200.af_72.sanitized.cnf.xz | industrial_scheduling | SAT | 0.571 | 28.654 | 0.778 |
| Medium-result_b30.af_61.sanitized.cnf.xz | industrial_scheduling | SAT | 0.525 | 17.672 | 0.708 |
| Medium-result_b29.af_78.sanitized.cnf.xz | trivial_sanity | SAT | 0.102 | 3.237 | 0.122 |
| Medium-result_b30.af_80.sanitized.cnf.xz | trivial_sanity | SAT | 0.273 | 8.995 | 0.257 |
| sum_of_3_cubes_50_bits_91.cnf.xz | trivial_sanity | SAT | 0.725 | 3.554 | 1.557 |
| sembuster_7500.af_74.sanitized.cnf.xz | trivial_sanity | SAT | 0.925 | 23.734 | 0.745 |

## Pass criteria for a future run

1. **Verdict agreement is mandatory.** Any SAT/UNSAT answer must equal
   `expected_verdict`, and any SAT model must pass a clause check against
   the decompressed CNF. A mismatch is a correctness failure regardless
   of timing.
2. **Time ≤ 2× baseline is the regression alarm.** For each config with a
   non-null baseline, investigate if wall time exceeds 2× the baseline.
   This is an alarm threshold, not a proof: baselines are single-machine
   measurements (median-of-3 only for <10 s solves; single-run otherwise)
   and absolute times are machine-class dependent. Compare like-for-like
   hardware and a quiescent machine.
3. **Null (timeout) baselines:** continued `UNKNOWN` at the same cap is a
   pass-by-timeout; solving within the cap is an improvement to note, not
   a failure. No time alarm is possible against a null baseline.

## Re-baselining

1. Restore/verify the corpus first: `python tools/fetch_corpus.py`
   (see below).
2. Rebuild the binary and record its path, size/mtime, and `git rev-parse
   HEAD` in `manifest.json`'s binary block.
3. On a quiescent machine, sequentially for each instance: decompress to
   temp, run competitive and default with the same caps and
   median-of-3-for-<10 s protocol, verify SAT models, assert verdicts.
   Use the current C `synsat.exe`; a re-baseline produced this way is
   a new C-baseline corpus version, not a continuation of the
   historical C++ numbers above.
4. Update only the baseline/verdict/run fields and the measurement block
   (date, wall accounting, cap trims with reasons). Do not change instance
   files, hashes, or expected verdicts as part of a re-baseline; changing
   the instance set is a new corpus version.

## fetch_corpus.py

`python tools/fetch_corpus.py [--manifest P] [--dir P] [--corpus P]`

Verifies SHA-256 of decompressed content for every manifest file present
in the frozen directory (default: `tools/frozen30/` next to the script).
Missing files are searched by exact filename under `--corpus` (default
`F:\SATSolver`), copied byte-for-byte, and verified. Present-but-corrupt
files are reported and left untouched. Exit 0 = all verify, 1 = any
missing/mismatched, 2 = usage/manifest error. **There is no network
fetch: the corpus is local by design**, so a missing file with no local
corpus copy is an error, not a download.

Smoke-tested 2026-12-10: full run over `tools/frozen30/` against
`F:\SATSolver` passes 30/30 (exit 0); a missing-file copy test from
`F:\SATSolver` reproduces the source xz SHA-256 exactly; corrupting a
present file yields exit 1 with a hash mismatch.

## Caveats

- Baselines ≥10 s are single runs; competitive mode is a portfolio and its
  wall times vary (see SDP_96 and Medium/sembuster notes above). Re-measure
  before treating a single 2× excursion on those as a proven regression.
- Trimmed 30 s timeouts are weaker than 60 s timeouts by construction.
- Expected-verdict confidence is MEDIUM for `rphp_p25_r25` and
  `adv_gc_n50_k14_UNSAT_s42` (see Selection); both timed out in both configs
  here, so this measurement neither confirms nor refutes them. All other
  expected verdicts trace to a kissat verdict, a prior campaign solve, a
  filename construction label shared with kissat-verified siblings, or —
  for `php_sudoku_p20_h19` — a verified UNSAT subformula.
- Machine exclusivity: runs were sequential and the machine was otherwise
  idle, but a parallel agent committed a harness-only change during the
  session (see above); no solver process ran concurrently with baselines.

## regression_check.py

`python tools/regression_check.py [--config competitive|default|both]
[--only SUBSTR[,SUBSTR...]] [--cap-scale N] [--ratio N] [--strict]
[--synsat PATH] [--manifest PATH] [--json-out PATH] [--md-out PATH]`

(The `competitive` config runs the C `synsat.exe` with
`--competitive`; the script's default path searches
`build/cfull/synsat.exe` first, then `build/synsat.exe`. Baselines
in the manifest remain the historical C++ measurements labelled
above.)

Sequentially reruns synsat over (a subset of) the corpus: decompresses each
`.cnf.xz` to a temp file (deleted afterwards), verifies the decompressed
SHA-256, runs with the manifest per-config cap (`--competitive` for the
competitive config, omitted for default), verifies any SAT model clause by
clause, and classifies each instance/config PASS/WARN/FAIL (verdict mismatch,
bad model, hash mismatch, or crash = FAIL; baseline-solved instance now
UNKNOWN, or solved slower than `--ratio`×baseline (default 2.0, skipped for
null baselines) = WARN; UNKNOWN matching a null baseline = PASS-by-timeout at
the applied cap). Exit 1 on any FAIL (or WARN with `--strict`), 0 otherwise,
2 on usage/preflight errors. See the script docstring for full semantics and
caveats (machine dependence; trimmed/scaled caps mean "not solved in cap").
