# Timed A/B: SDP-MINIM (sequential cells) — report

## Verdict: NO-GO (do not promote)

Predeclared GO rule from the brief, applied literally: promote iff the best
scaled arm achieves >=15% props/conflict reduction vs default on SDP_106
AND mrpp within +/-5% AND zero verdict flips. Engagement failure = ABORT
loudly (did not occur; see Verification).

- Best scaled arm = **0** (among scaled arms 0.25 / 0; arm `1` is the
  identity control, drop 0.0000%), SDP_106 props/conflict improvement
  **9.2845%** (required >=15%) — **FAIL**.
- mrpp conflicts for arm 0: **30000 vs 30000 unset, delta +0.0000%**
  (within +/-5%) — PASS, but degenerate: every mrpp arm hit the
  30000-conflict cap (`s UNKNOWN`), so conflicts are identical by
  construction (see Caveats).
- Zero verdict flips — **PASS**: all 8 timed cells are `s UNKNOWN` (rc 0);
  tiny smoke all `s UNSATISFIABLE`.
- The impl-queue runner's own pre-registered verdict agrees:
  `NO-GO: minimization budget is not the SDP lever [arm0 drop=0.093
  mrpp_ratio=1.000 wins=False | arm0.25 drop=0.081 mrpp_ratio=1.000
  wins=False]`.
- Overall: **NO-GO under both the brief gate and the runner rule.**
  Minimization budget is not the SDP lever at these conflict caps: cutting
  it (0.25 / 0) buys only ~8-9% props/conflict on SDP_106, well under the
  15% bar, despite dwarf_scans falling to 0 at scale 0.

Engagement did **not** fail (print-config distinct per arm, arm `1`
bit-identical to unset on both instances, scale-0 dwarf_scans=0); this is
a completed sweep, not an abort.

## Setup

- Real repo (never edited/built): `C:\Users\Carson\Downloads\synsat`,
  HEAD `2f20c34e84e9c03d215de73197f5065e6115ec84` (Wave 63), clean tree
  (`git status --porcelain` empty) at both clone time and after the pass.
- Scratch clone: `%LOCALAPPDATA%\Temp\opencode\sdpminab\src`
  (`git clone --no-hardlinks` from the real repo), HEAD
  `2f20c34e84e9c03d215de73197f5065e6115ec84`.
- Patch: `%LOCALAPPDATA%\Temp\opencode\impl-queue\sdpmin\minbudget_head.patch`
  (rebased @4534d0e). Applied in scratch only (`--minimize-budget-scale`
  CLI arms per runner; default 1.0).
- Build (isolated, **before** any timed cell; no builds during cells):
  learnab-style — `cmd /c build.bat` calling VS2026 Community (18)
  `vcvars64.bat` (with `C:\Program Files (x86)\Microsoft Visual
  Studio\Installer` prepended to PATH for `vswhere.exe`), then the
  bundled CMake (VS18 `CommonExtensions\Microsoft\CMake\bin\cmake.exe`)
  with `-G Ninja -DCMAKE_BUILD_TYPE=Release` into
  `%LOCALAPPDATA%\Temp\opencode\sdpminab\build`, then
  `cmake --build ... -j`. rc 0 in ~42.5 s, 82/82 targets, `synsat.exe`
  linked. Log: `build.log`; command: `build.bat`.
- Binary: `%LOCALAPPDATA%\Temp\opencode\sdpminab\build\synsat.exe`
  - SHA-256: `4dd46444b117539704b5bf1ae4a3638cf377ed3ed7b3bb0941de82504e402f1d`
    (identical before cells and at final check)
  - Size: 1015296 bytes

## Patch-rebase notes (4534d0e -> 2f20c34)

`git apply --check -v` at HEAD 2f20c34 in scratch: **rc 0, all hunks
succeed with offsets only; no manual re-anchoring was needed and no
semantics were changed in scratch.** See `patch_apply_check.log`:

- `cdcl/main.cpp`: hunks succeeded at 507 (+125), 644 (+131), 905 (+131),
  1298 (+149), 1710 (+150)
- `cdcl/synsat.cpp`: 1135 (+6), 2385 (+16)
- `cdcl/synsat.hpp`: 282 (+10), 599 (+17)

Applied with `git apply` in scratch only. Verified after apply: the
+/- line sequence of the applied diff is **identical (39/39 lines)** to
`minbudget_head.patch`; anchors are decl after `binary_factor_gate_arg`
(main.cpp:510), parse before `--router-shadow` (654), help before
`--strategy`, `--print-config` line (1301:
`minimize_budget_scale=`), sequential configure call (1713:
`target.set_clause_minimization_budget_scale(...)`), setter
(synsat.cpp:1138) and budget-scale block (2393). Applied diff saved as
`minbudget_applied_2f20c34.patch` (3 files: cdcl/main.cpp,
cdcl/synsat.cpp, cdcl/synsat.hpp).

## Verification (engagement, before timed cells)

Full record: `smoke_tiny.json`.

- `--print-config` (tiny PHP CNF, scrubbed env):
  unset -> `minimize_budget_scale=1`; `--minimize-budget-scale 1` -> `=1`;
  `0.25` -> `=0.25`; `0` -> `=0` (each distinct, rc 0).
  `--minimize-budget-scale abc` -> rc 2 (loud rejection, no silent arm).
- Tiny UNSAT smoke per arm (generated PHP 5 pigeons / 4 holes,
  `tiny_php54.cnf`, 20 vars / 45 clauses): all four arms
  `s UNSATISFIABLE`, rc 20 — verdicts identical (zero flips).
  unset/1/0.25: conflicts 33, dwarf_scans 285, trust `unverified`;
  arm 0: conflicts 32, dwarf_scans **0**, minimized_literals 0.
  (0.25 is indistinguishable from unset on this tiny instance — the
  scaled budget still exceeds the per-conflict scan need there; the
  timed cells below show it binding at scale: SDP dwarf_scans
  60,884,073 -> 36,652,993 at 0.25.)
- Runner validity (in the timed sweep itself): arm `1` reproduces unset
  **exactly** on conflicts, propagations, learnt and dwarf_scans on both
  instances — the runner's INVALID check passes; no engagement abort.

## Pressure / environment

- Precheck before cells (`precheck_before_cells.txt`,
  2026-12-11T08:30): tasklist hits for synsat/kissat/cmake/ninja/cl =
  **NONE**; parent `SYNSAT_*`/`DWARF_*` env = **NONE**.
- Runner scrub verified in the copy used: `clean_child_env` removes every
  `SYNSAT_EXPERIMENT_*`, every `SYNSAT_DWARF_*`, and `SYNSAT_PROGRESS`
  per arm; no arm sets a dwarf/progress var, so all arms run at HEAD
  defaults. Bare `DWARF_*` vars must stay unset (solver reads only
  `SYNSAT_DWARF_EXACT`/`SYNSAT_DWARF_CHEAP_FIRST`, both default OFF =
  legacy dwarf since Wave 56) — parent had none, and the scrub removes
  any that leaked. Runner logged `removed 0` (parent was already clean).
- No builds during cells (build finished before the precheck; cmake/
  ninja/cl confirmed absent at precheck).
- Post-cell pressure check: no synsat/kissat/cmake/ninja processes.

## Protocol (impl-queue SDP runner, followed exactly)

Runner: copy of `impl-queue\sdpmin\run_ab_cli.py` at
`%LOCALAPPDATA%\Temp\opencode\sdpminab\run_ab_cli.py` (original SHA-256
`c81c52dd1cf7c7c179659d827f417eba7da50feb574836136dac281ed995dbdf`,
untouched). The copy differs only by recording augmentation in
`run_one` (+11 lines: `result`, `decisions`, `deleted`, `restarts`,
`trust_tier`, `certified`, `elapsed_s_stats`, `stats_full`; see
`runner_copy_diff.log`); argv, caps, order, env scrub and GO/validity
logic are unchanged in effect. `--self-test` 4/4 PASS on the copy.

Firing commands (dry-run rc 0 in `dry_run.log`; real run rc 0 in
`runner_cells.log`):

```
python sdpminab\run_ab_cli.py --self-test
python sdpminab\run_ab_cli.py --dry-run --exe sdpminab\build\synsat.exe --repo <repo> --out sdpminab\results.json --timeout 900
python sdpminab\run_ab_cli.py --exe sdpminab\build\synsat.exe --repo <repo> --out sdpminab\results.json --timeout 900
```

- Instances / caps / arms (runner protocol, unambiguous — therefore the
  brief's 200000-conflict fallback was **not** invoked):
  SDP_106 `--conflicts 20000`, mrpp `--conflicts 30000`; arms
  `unset` (no flag), `1`, `0.25`, `0` via `--minimize-budget-scale`.
  Frozen30 .xz inputs streamed-decompressed by the runner with SHA-256
  verified vs `tools/frozen30/manifest.json` (SDP 1,306,345 B hash-OK;
  mrpp 1,954,128 B hash-OK). Per-cell argv recorded per row in
  `results.json`.
- Order (runner loop, learnab precedent): SDP_106 unset,1,0.25,0 then
  mrpp unset,1,0.25,0 — sequential cells, no concurrent solves, no
  cross-instance interleaving. **No sentinel runs were inserted**
  (per learnab report: sentinel applies to the arm-major manual
  fallback; the runner protocol was followed exactly).
- Kill: runner per-run `--timeout 900` s passed explicitly (the
  runner's default safety kill). The brief's `cap+60s` shorthand has no
  separate wall cap in the runner protocol — the conflict cap is the
  primary budget, and every cell hit it in <=4.951 s, so no kill was
  approached and no cell was at risk of truncation in effect.
- Busy guard: runner's refuse-if-busy check (once at startup) passed;
  precheck above confirmed a quiet machine.

## Per-arm results (timed cells)

Source: `results.json` (each row also carries full `argv` and
`stats_full`). `dec` = decisions; `trust` = trust_tier.

| instance | arm | wall_s | rc | result | conflicts | propagations | props/conflict | dec | dwarf_scans | learnt | deleted | trust |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| SDP_106 | unset | 4.951 | 0 | s UNKNOWN | 20000 | 84390822 | 4219.5411 | 174783 | 60884073 | 20000 | 13286 | unknown |
| SDP_106 | 1 | 4.928 | 0 | s UNKNOWN | 20000 | 84390822 | 4219.5411 | 174783 | 60884073 | 20000 | 13286 | unknown |
| SDP_106 | 0.25 | 4.448 | 0 | s UNKNOWN | 20000 | 77521634 | 3876.0817 | 149475 | 36652993 | 20000 | 12497 | unknown |
| SDP_106 | 0 | 4.474 | 0 | s UNKNOWN | 20000 | 76555520 | 3827.7760 | 182775 | 0 | 20000 | 12588 | unknown |
| mrpp | unset | 1.197 | 0 | s UNKNOWN | 30000 | 10910828 | 363.6943 | 1311033 | 1673998 | 30000 | 14818 | unknown |
| mrpp | 1 | 1.187 | 0 | s UNKNOWN | 30000 | 10910828 | 363.6943 | 1311033 | 1673998 | 30000 | 14818 | unknown |
| mrpp | 0.25 | 1.198 | 0 | s UNKNOWN | 30000 | 10910828 | 363.6943 | 1311033 | 1673998 | 30000 | 14818 | unknown |
| mrpp | 0 | 0.978 | 0 | s UNKNOWN | 30000 | 9171342 | 305.7114 | 1014091 | 0 | 30000 | 15618 | unknown |

Runner table (walls informational) and verdict are in
`runner_cells.log`.

## Gate reading (literal)

| scaled arm | SDP props/conflict reduction vs unset | mrpp conflicts delta vs unset | verdict flips (timed) |
|---|---|---|---|
| 1 (identity control) | +0.0000% | +0.0000% | 0 |
| 0.25 | +8.1397% | +0.0000% | 0 |
| 0 | +9.2845% | +0.0000% | 0 |

- Best scaled arm by SDP props/conflict: **0** (3827.7760 vs unset
  4219.5411), reduction **9.2845%** < 15% required.
- mrpp guard: delta **+0.0000%** for every arm (all at the 30000 cap) —
  within +/-5%.
- Verdict flips: **none** (0 flips; all 8 cells `s UNKNOWN` rc 0;
  tiny-smoke all `s UNSATISFIABLE`).
- Validity: arm `1` == unset exactly on conflicts/propagations/learnt/
  dwarf_scans for both instances (runner INVALID check passes).
- **Decision: NO-GO — do not promote minimize-budget scaling (0.25 / 0)
  on this evidence.** The dose response is monotone (0.25: 8.14%, 0:
  9.28%) and dwarf_scans fall as designed (to 0 at scale 0), but even
  fully disabling recursive minimization buys only ~9.3% on SDP_106 —
  the budget is not the SDP lever at 20000 conflicts.

## Caveats

- Single sequential run per cell in runner order; no repeats and no
  cross-instance interleaving beyond the runner loop. Wall time was not
  part of either gate (counts only); walls are recorded per cell above.
- mrpp guard is degenerate at a fixed-conflict cap: all mrpp arms
  stopped at exactly 30000 conflicts (`s UNKNOWN`), so the +/-5%
  conflicts check passes by construction and carries almost no
  discriminating information. (Established fact from the numbers; a
  time-limited mrpp guard would be more informative, but that is not
  the pre-registered runner protocol.)
- Observed: mrpp arm 0.25 recorded counts (props, decisions,
  dwarf_scans, learnt, deleted, and full stats identity aside from
  elapsed) are identical to unset, while arm 0 differs. Engagement is
  proven by `--print-config` (0.25) and by SDP dwarf_scans dropping at
  0.25, so this is not a silent-uncapped artifact; the mechanism (the
  0.25x budget still exceeds mrpp's per-conflict scan need — hypothesis,
  not verified here) is the same one seen on the tiny smoke.
- As minimization is cut, SDP learned clauses get longer on average
  (learnt-avg post-min 78.87 unset -> 135.30 @0.25 -> 229.56 @0;
  pre-min avg 108.65 -> 165.95 -> 229.56): less minimization per clause,
  partially offsetting the saved scans in props/conflict. Descriptive
  only; not part of the gate.
- `trust_tier=unknown`, `certified=false` on all timed cells (expected:
  capped UNKNOWN verdicts, no proof requested/emitted). Tiny smoke:
  `trust_tier=unverified`, `certified=false` on all arms.
- Confidence: high for the gate reading (within-binary ratios and exact
  equality checks; engagement independently verified three ways).
  Unresolved: whether a larger SDP conflict cap (e.g. the brief's
  200000 fallback) would change the dose response — not tested, per the
  unambiguous runner protocol.

## Artifacts (all under sdpminab\)

- `report.md` (this file)
- `results.json` — per-cell rows (argv, wall, conflicts, props, dec,
  dwarf_scans, trust, full stats); written incrementally by the runner
- `runner_cells.log`, `dry_run.log`, `build.log`, `build.bat`,
  `precheck_before_cells.txt`, `patch_apply_check.log`
- `smoke_tiny.json`, `tiny_php54.cnf`
- `minbudget_applied_2f20c34.patch`, `run_ab_cli.py` (augmented runner
  copy), `runner_copy_diff.log`
- `src\` (scratch clone, patch applied), `build\synsat.exe`
  (SHA-256 above)

Real repo confirmed clean at HEAD
`2f20c34e84e9c03d215de73197f5065e6115ec84` after the pass; nothing was
built or edited under the real repo.
