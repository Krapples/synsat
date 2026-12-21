# Timed A/B: LEARNED-CAP (sequential cells) — report

## Verdict: NO-GO (do not promote)

Predeclared GO rule applied literally: promote iff the best capped arm
(64/32/16 by SDP_106 props/conflict) achieves >=15% props/conflict reduction
vs unset on SDP_106 AND mrpp conflicts within +/-5% of unset AND zero verdict
flips.

- Best capped arm = **N=32**, SDP props/conflict improvement **1.1846%**
  (required >=15%) — **FAIL**.
- mrpp conflicts delta for N=32 = **+0.0000%** (within +/-5%) — PASS, but
  degenerate: every mrpp arm hit the 30000-conflict cap (`s UNKNOWN`), so
  conflicts are identical by construction (see Caveats).
- Zero verdict flips — **PASS**: all 8 timed cells are `s UNKNOWN`.
- Overall: **NO-GO**. The runner's per-arm GO flags agree (all false).

Engagement assertion did **not** fail (see Verification); this is a completed
sweep, not an abort.

## Setup

- Real repo (never edited/built): `C:\Users\Carson\Downloads\synsat`, HEAD
  `2f20c34e84e9c03d215de73197f5065e6115ec84` (Wave 63), clean tree at start
  and end (`git status --porcelain` empty both times).
- Scratch clone: `C:\Users\Carson\AppData\Local\Temp\opencode\learnab\src` (`git clone --no-hardlinks` from repo HEAD).
- Patch: `C:\Users\Carson\AppData\Local\Temp\opencode\impl-queue\learncap\learncap_head.patch`
  (rebased @4534d0e). Applied in scratch only.
- Build (isolated, before any timed cell): Ninja Release into
  `C:\Users\Carson\AppData\Local\Temp\opencode\learnab\build` using VS2026 Community (18) bundled CMake 4.3.1-msvc1 under
  vcvars64.bat via `cmd /c`. Note: vcvars initially failed in this shell
  because `vswhere.exe` was not on PATH (`'vswhere.exe' is not recognized`,
  then CMake "No CMAKE_CXX_COMPILER could be found"); fixed by prepending
  `C:\Program Files (x86)\Microsoft Visual Studio\Installer` to PATH and
  using `call vcvars64.bat` — environment fix only, no source change.
  Build log: `build.log` (82/82 objects, `synsat.exe` linked last).
  No builds during timed cells.
- Binary: `C:\Users\Carson\AppData\Local\Temp\opencode\learnab\build\synsat.exe`
  - SHA-256: `e7d0ff881a8faa38f9c9f68d4253a29120a8033324e788708a46a487ac649631`
  - Size: 1016832 bytes

## Patch-rebase notes (4534d0e -> 2f20c34)

`git apply --check -v` at HEAD 2f20c34 in scratch: **rc 0, all hunks succeed
with offsets only; no manual re-anchoring was needed and no semantics were
changed in scratch.** Waves 57-60 shifted line numbers (notably main.cpp)
but every context block still matched verbatim. Offsets (succeeded-at in the
pre-patch file):

- `competitive_search.cpp`: 1394 (offset -16)
- `main.cpp`: 507 (+125), 644 (+131), 899 (+131), 984 (+134), 1004 (+134),
  1297 (+149), 1694 (+149)
- `synsat.cpp`: 648 (+6), 857 (+6), 1000 (+6), 2656 (+16), 2709 (+16),
  2738 (+16), 2764 (+16)
- `synsat.hpp`: 221 (+10), 494 (+17), 592 (+17)
- `competitive_search.hpp`, `doc/synsat.1`: exact

Verified after apply: insertion contexts are the intended anchors (decl
after `binary_factor_gate_arg`, parse before `--router-shadow`, help before
`--strategy`, competitive wiring, enable line, `--print-config` line,
sequential `target.set_learned_max_size(...)`). The +/- line sequence of
the applied diff is **identical (63/63 lines)** to
`learncap_head.patch`; arms are `--learned-max-size` unset/64/32/16 with
default 0=off. Applied diff saved as `learncap_applied_2f20c34.patch`
(6 files: competitive_search.cpp/.hpp, main.cpp, synsat.cpp/.hpp, doc/synsat.1).

## Verification (engagement, before timed cells)

- `--print-config`: unset -> `learned_max_size=0`; `--learned-max-size 32` ->
  `learned_max_size=32`; `--learned-max-size 64` -> `learned_max_size=64`
  (rc 0 each).
- Tiny UNSAT smoke per arm (generated PHP 5 pigeons / 4 holes,
  `tiny_php54.cnf`, 20 vars / 45 clauses; full record `smoke_tiny.json`):
  all four arms `s UNSATISFIABLE`, rc 20, conflicts 33 — verdicts identical.
  Capped arms printed the exact line
  `c learned-max-size enabled (--learned-max-size=<N>): ...`; unset did not.
- Runner probe (pre-sweep): `synsat.exe --print-config --learned-max-size 64
  <SDP_106.cnf>` rc 0 with `learned_max_size=64` (probe argv in
  `ab_results.json`); per-arm engagement assertion (rc in {0,10,20},
  capped enable line with exact N, unset without) passed for all 8 cells —
  no `engagement_error` key in results, runner exit 0.

## Pressure / environment

- Precheck before cells (`precheck_before_cells.txt`, 2026-12-11T08:27):
  tasklist hits for synsat/kissat/cmake/ninja/cl = **NONE**; parent
  `SYNSAT_*`/`DWARF_*` env = **NONE**.
- Runner scrub verified in the copy used: `clean_child_env` removes every
  `SYNSAT_EXPERIMENT_*`, every `SYNSAT_DWARF_*`, and `SYNSAT_PROGRESS`, then
  `run_arm` sets only `SYNSAT_PROGRESS=off` explicitly per arm. (Parents
  env had 0 vars to scrub; runner logged `removed 0`.) The solver reads
  dwarf env only via `SYNSAT_DWARF_EXACT`/`SYNSAT_DWARF_CHEAP_FIRST`
  (`cdcl/synsat.cpp:94-95` in scratch), both default OFF = legacy dwarf
  since Wave 56 — so all arms ran legacy dwarf. Bare `DWARF_*` vars are not
  read by the solver.
- Post-cell pressure check: no synsat/kissat/cmake/ninja processes.

## Protocol (impl-queue runner, followed exactly)

Runner: copy of `impl-queue\learncap\run_ab_cli.py` at
`C:\Users\Carson\AppData\Local\Temp\opencode\learnab\run_ab_cli.py` (original SHA-256 96e493ac764456176d61c22a2a49ba23c8e7d1ba6dd084939ce898a9c55dd251, untouched).
The copy differs only by recording augmentation in `run_arm` (+6 lines:
`dwarf_scans`, `trust_tier`, `certified`, `elapsed_s_stats`, `stats_full`);
argv, caps, order, env scrub, engagement assertion and GO logic are
byte-identical in effect. All outputs/logs are under `C:\Users\Carson\AppData\Local\Temp\opencode\learnab\`.

Firing commands (dry-run rc 0 in `dry_run.log`; real run rc 0 in
`runner_cells.log`):

```
python learnab\run_ab_cli.py --dry-run --exe learnab\build\synsat.exe --sdp <repo>\tools\frozen30\37fa67bd34cc613f3fc6954cdee943c1-SDP_106_15_2616.sanitized.cnf.xz --mrpp <repo>\tools\frozen30\09637d3bd641b4d733666a862e8918ea-mrpp_8x8_20_14.cnf.xz --conflicts 30000 --out learnab\ab_results.json
python learnab\run_ab_cli.py --exe learnab\build\synsat.exe --sdp <same> --mrpp <same> --conflicts 30000 --timeout 1800 --out learnab\ab_results.json
```

- Instances: SDP_106 (primary) + mrpp (guard), frozen30 .xz decompressed by
  the runner into `ab_work\` (SDP 1,306,345 B; mrpp 1,954,128 B).
- Caps: `--conflicts 30000` for **both** instances (runner/report §5c
  protocol; the prompt's 200000/120s fallback was not invoked because the
  runner protocol is unambiguous). Per-cell argv (with `--stats-json
  --no-model` and `--learned-max-size N` on capped arms) is recorded per row
  in `ab_results.json`.
- Order (runner loop): SDP_106 unset,64,32,16 then mrpp unset,64,32,16 —
  sequential cells, no concurrent solves. No sentinel runs were inserted
  (sentinel applies to the arm-major manual fallback; the runner protocol
  was followed exactly).
- Kill: runner per-solve `--timeout 1800` s (its default, passed
  explicitly). The conflict cap is the primary budget; 1800 s is the safety
  kill, and no cell approached it (max wall 7.836 s).
- Busy guard: runner's refuse-if-busy check passed before the sweep and
  before every cell (no `--force`).

## Per-arm results (timed cells)

Source: `ab_results.json` (each row also carries full `argv` and
`stats_full`). `dec` = decisions; `scans` = `dwarf_scans`.

| instance | arm | wall_s | rc | result | conflicts | propagations | props/conflict | dec | dwarf_scans | learned | deleted | trust |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| SDP_106 | unset | 7.178 | 0 | s UNKNOWN | 30000 | 117221868 | 3907.3956 | 208485 | 99446530 | 30000 | 21815 | unknown |
| SDP_106 | N=64 | 7.836 | 0 | s UNKNOWN | 30000 | 126886085 | 4229.5362 | 191829 | 95031901 | 30000 | 21792 | unknown |
| SDP_106 | N=32 | 7.052 | 0 | s UNKNOWN | 30000 | 115833311 | 3861.1104 | 184852 | 99067724 | 30000 | 21828 | unknown |
| SDP_106 | N=16 | 7.129 | 0 | s UNKNOWN | 30000 | 117470562 | 3915.6854 | 197429 | 87697926 | 30000 | 22744 | unknown |
| mrpp | unset | 1.198 | 0 | s UNKNOWN | 30000 | 10910828 | 363.6943 | 1311033 | 1673998 | 30000 | 14818 | unknown |
| mrpp | N=64 | 1.161 | 0 | s UNKNOWN | 30000 | 10910828 | 363.6943 | 1311033 | 1673998 | 30000 | 14818 | unknown |
| mrpp | N=32 | 1.195 | 0 | s UNKNOWN | 30000 | 10910828 | 363.6943 | 1311033 | 1673998 | 30000 | 14818 | unknown |
| mrpp | N=16 | 1.061 | 0 | s UNKNOWN | 30000 | 9949304 | 331.6435 | 1156481 | 3041785 | 30000 | 15533 | unknown |

Runner GO readings per capped arm are also in `ab_results.json:go_criteria`.

## Gate reading (literal)

| capped arm | SDP props/conflict improvement vs unset | mrpp conflicts delta vs unset | runner GO |
|---|---|---|---|
| N=64 | -8.2444% | +0.0000% | NO-GO (runner) |
| N=32 | +1.1846% | +0.0000% | NO-GO (runner) |
| N=16 | -0.2122% | +0.0000% | NO-GO (runner) |

- Best capped arm by SDP props/conflict: **N=32** (3861.1104
  vs unset 3907.3956), improvement **1.1846%** < 15% required.
- mrpp guard: delta **+0.0000%** for N=32 (and 0.0% for 64/32) —
  within +/-5%.
- Verdict flips: **none** (0 flips; all 8 cells `s UNKNOWN`;
  tiny-smoke all `s UNSATISFIABLE`).
- **Decision: NO-GO — do not promote learned-cap at 64/32/16 on this evidence.**
  N=64 worsens SDP props/conflict (-8.2444%),
  N=16 is a wash (-0.2122%), and even
  the best (N=32, +1.1846%) is an order of magnitude below the 15% bar.

## Caveats

- Single sequential run per cell in runner order; no repeats and no
  cross-instance interleaving beyond the runner loop. Wall time was not
  part of the gate.
- mrpp guard is degenerate at a fixed-conflict cap: all mrpp arms stopped
  at exactly 30000 conflicts (`s UNKNOWN`), so the +/-5% conflicts check
  passes by construction and carries almost no discriminating information.
  (Established fact from the numbers; a time-limited mrpp guard would be
  more informative, but that is not the pre-registered runner protocol.)
- Observed: mrpp N=64 and N=32 recorded counts (props, decisions,
  dwarf_scans, learned, deleted, restarts) are identical to unset, while
  N=16 differs. Engagement lines were asserted present for 64/32 by the
  runner, so this is not a silent-uncapped artifact; the mechanism
  (e.g. no retained learned clause >32 affected mrpp's trajectory) is a
  hypothesis, not verified here.
- `trust_tier=unknown` on all timed cells (expected: capped UNKNOWN
  verdicts, no proof was requested/emitted).
- No learned-size histogram exists in `--stats-json`; props/conflict is
  the primary metric per runner design.

## Artifacts (all under learnab\)

- `report.md` (this file)
- `ab_results.json` — per-cell rows (argv, wall, conflicts, props, dec,
  dwarf_scans, trust, full stats), probe argv, GO criteria
- `runner_cells.log`, `dry_run.log`, `build.log`, `precheck_before_cells.txt`
- `smoke_tiny.json`, `tiny_php54.cnf`
- `learncap_applied_2f20c34.patch`, `run_ab_cli.py` (augmented runner copy)
- `ab_work\` (decompressed SDP_106 / mrpp CNFs), `src\` (scratch clone,
  patch applied), `build\synsat.exe` (SHA-256 above)

Real repo confirmed clean at HEAD `2f20c34e84e9c03d215de73197f5065e6115ec84`
after the pass; nothing was built or edited under the real repo's `build\`.
