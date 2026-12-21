# Timed Panel A/B — synsat @ HEAD 1036b5f (sequential, single-run cells)

Date (local -07:00): 2026-12-11. First cell start 06:21:47.599, last cell end 06:46:57.533.
No repo edits, no rebuilds (`git status --porcelain` clean at end, HEAD unchanged).

## Binary / repo identity

- Repo: `C:\Users\Carson\Downloads\synsat`
- HEAD: `1036b5f27b561ffc6952b18a638d284035c1914f` ("Wave 55: Linux test fixes…")
- Binary used as-is: `build\synsat.exe`
  - `--version` stamp: `synsat version 1.0.0 git 1b514e6acdd46321fc28009ee0b42bd5a08b9e15 build Release`
  - Stamp hash differs from HEAD (as anticipated: stamp may embed a parent/build hash; not investigated further, and no rebuild was permitted). Recorded here so the panel is attributable to the binary actually run, not assumed-HEAD.
  - mtime: `2026-12-11T06:20:27.4204548-07:00`, size: `998912` bytes.

## Prechecks (quiet-machine protocol)

- Before start: `tasklist` / `Get-Process` showed **no** `synsat`, `kissat`, `cmake`, `ninja`, `cl`, `clang`, `clang-cl`, or `msbuild` processes.
- Between cells: the runner re-checked `tasklist /FO CSV` for that same process set before **every** cell; any hit would have aborted with `BLOCKED-BUSY`. No cell was blocked; no busy process was observed at any check (initial, between cells, or post-panel at 06:47:03).
- Child environment: runner constructs env from the parent env with **all `SYNSAT_*` scrubbed**, then sets per-arm env explicitly:
  - BASE: no `SYNSAT_*` set.
  - REPHASE: no `SYNSAT_*` set.
  - DWARFLEG: only `SYNSAT_DWARF_EXACT=0`.
  - Runner asserts `SYNSAT_DWARF_CHEAP_FIRST` and `SYNSAT_PROGRESS` are unset in every child (both are covered by the `SYNSAT_*` scrub; parent shell also had no `SYNSAT_*` vars at precheck).
- WSL: `wsl.exe --list --running` (does not start a distro) listed only `docker-desktop (Default)`. **DebianSlim was not running**; WSL was not started, so no in-distro `pgrep` was run — with DebianSlim stopped there can be no kissat process inside it. No Windows kissat was present either (tasklist clean).

### Contention / anomaly observed

- No competing solver/build processes were observed at any pre-cell check.
- One harness anomaly (not machine contention): during the schooltt chunk, the foreground shell call returned exit 1 after printing the REPHASE start line, while the runner process (PID 536) continued orphaned, completed and logged schooltt REPHASE (end 06:32:46.251), then died before starting DWARFLEG (no DWARFLEG log/results entry exists from that attempt — consistent with a broken stdout pipe on the next print). Verified no `synsat.exe` remained, then ran **only** the missing schooltt DWARFLEG cell as a single-cell invocation (start 06:33:03.982, 17.7s after REPHASE ended). Arm order per instance is still BASE → REPHASE → DWARFLEG for every instance. Subsequent chunks redirected runner output to files in the panel dir.
- Caveat: exactly one run per cell (per protocol); UNKNOWN cells are cap-dominated (~120.0s wall). Wall differences on solved cells should be read with single-run noise in mind; conflict counters are deterministic given identical argv/env/instance.

## Instances

Decompressed with Python `lzma` from `tools/frozen30/*.xz` into
`%LOCALAPPDATA%\Temp\opencode\panelAB\instances\`. Every decompressed file's SHA-256 and byte size **match `tools/frozen30/manifest.json`** (`sha256_decompressed` / `bytes_decompressed`).

| Label | Expected (manifest) | Source `.xz` in repo | Decompressed file | Bytes |
|---|---|---|---|---|
| SDP_106_15_2616 | SAT | `tools/frozen30/37fa67bd34cc613f3fc6954cdee943c1-SDP_106_15_2616.sanitized.cnf.xz` | `instances\SDP_106_15_2616.sanitized.cnf` | 1306345 |
| schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9 | SAT | `tools/frozen30/5faba478cb08194407b5ec957ab08599-schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2.sanitized.cnf.xz` | `instances\schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2.sanitized.cnf` | 27908912 |
| gus-md5-08 | UNSAT | `tools/frozen30/0aea4286a11d91ee8fa356d5db046373-gus-md5-08.cnf.xz` | `instances\gus-md5-08.cnf` | 4183434 |
| constraints_16_0.5_1 | UNSAT | `tools/frozen30/6add7e416c1126607afeb2666af330ac-constraints_16_0.5_1.sanitized.cnf.xz` | `instances\constraints_16_0.5_1.sanitized.cnf` | 18665922 |
| mrpp_8x8_20_14 | SAT | `tools/frozen30/09637d3bd641b4d733666a862e8918ea-mrpp_8x8_20_14.cnf.xz` | `instances\mrpp_8x8_20_14.cnf` | 1954128 |

mrpp choice: a repo-wide glob for `*mrpp*` returns exactly **one** file — the one above — also referenced in `tools/frozen30/README.md`, `tools/frozen30/manifest.json`, and `tools/satcomp_bench.py` (`KNOWN4`). It is therefore the mrpp instance used in prior panels; no fabrication/selection ambiguity. (Corroboration: this panel's BASE mrpp conflicts = 196,642, matching the "mrpp default 196,642c" figure noted in `cdcl/main.cpp`.) A textual "~1.2x kissat conflicts" reference was not located by grep; uniqueness of the file made the choice unambiguous regardless. mrpp is **present**, not MISSING — panel is 5 instances × 3 arms = 15 cells.

## Arms / invocation

Plain sequential search, per cell: `build\synsat.exe [extra] --time-limit 120 --stats <cnf>`

- BASE: no extra flags (dwarf exact ON default, rephase-kissat OFF), no `SYNSAT_*` env.
- REPHASE: `--rephase-kissat`, no `SYNSAT_*` env.
- DWARFLEG: no extra flags, env `SYNSAT_DWARF_EXACT=0` (only).

Order per instance: BASE, REPHASE, DWARFLEG (interleaved to spread machine drift). Instance execution order: mrpp first (fast; also validates the stats format), then SDP_106_15_2616, schooltt, gus-md5-08, constraints_16_0.5_1 in the listed order (schooltt DWARFLEG re-run singly after the anomaly above; still third for that instance).

Kill-switch: external 150s timeout per run with process-tree kill (`taskkill /T /F`). **Never triggered** — no TIMEOUT-KILLED cells; every UNKNOWN exited 0 at the internal 120s limit (~120.02–120.05s external wall), every SAT exited 10.

## Results (15 cells)

Wall = external wall (runner `perf_counter`, seconds). Verdict from solver `s …` line in the raw log. dec/conf = decisions/conflicts, props/conf = propagations/conflicts (from the `c conflicts …` stats line). "Learned-after-min avg" is **n/a for every cell**: no such field appears in any cell's stats output (searched all logs). Walk flips printed only in REPHASE cells (BASE/DWARFLEG print no walk line).

| Instance | Arm | Verdict | Wall (s) | Conflicts | Propagations | dec/conf | props/conf | Learned-after-min avg | Walk flips |
|---|---|---|---|---|---|---|---|---|---|
| SDP_106_15_2616 | BASE | UNKNOWN | 120.030 | 372136 | 1873959539 | 8.06 | 5035.68 | n/a | — |
| SDP_106_15_2616 | REPHASE | UNKNOWN | 120.038 | 389052 | 1862994263 | 6.68 | 4788.55 | n/a | flips 5820 improved 5 |
| SDP_106_15_2616 | DWARFLEG | UNKNOWN | 120.039 | 375374 | 1789477715 | 7.12 | 4767.19 | n/a | — |
| schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9 | BASE | UNKNOWN | 120.054 | 555077 | 873841899 | 447.66 | 1574.27 | n/a | — |
| schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9 | REPHASE | UNKNOWN | 120.052 | 633623 | 866301576 | 347.88 | 1367.22 | n/a | flips 4167 improved 7 |
| schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9 | DWARFLEG | **SAT** | 97.851 | 442392 | 860413964 | 506.88 | 1944.91 | n/a | — |
| gus-md5-08 | BASE | UNKNOWN | 120.030 | 20507 | 473766902 | 3.72 | 23102.69 | n/a | — |
| gus-md5-08 | REPHASE | UNKNOWN | 120.033 | 18678 | 460468935 | 2.38 | 24653.01 | n/a | flips 366 improved 1 |
| gus-md5-08 | DWARFLEG | UNKNOWN | 120.043 | 17430 | 355436976 | 4.51 | 20392.25 | n/a | — |
| constraints_16_0.5_1 | BASE | UNKNOWN | 120.024 | 1080964 | 212546405 | 11.46 | 196.63 | n/a | — |
| constraints_16_0.5_1 | REPHASE | UNKNOWN | 120.025 | 840146 | 173949794 | 12.40 | 207.05 | n/a | flips 219 improved 6 |
| constraints_16_0.5_1 | DWARFLEG | UNKNOWN | 120.032 | 1044152 | 205004075 | 11.24 | 196.34 | n/a | — |
| mrpp_8x8_20_14 | BASE | SAT | 6.691 | 196642 | 60194346 | 19.26 | 306.11 | n/a | — |
| mrpp_8x8_20_14 | REPHASE | SAT | 29.699 | 773625 | 225216426 | 12.35 | 291.12 | n/a | flips 3053 improved 7 |
| mrpp_8x8_20_14 | DWARFLEG | SAT | 7.489 | 196642 | 60194346 | 19.26 | 306.11 | n/a | — |

Notes:
- Solved cells agree with manifest expected verdicts (mrpp SAT ×3; schooltt DWARFLEG SAT). All other cells are UNKNOWN (not verdict disagreements).
- mrpp BASE and DWARFLEG stats are numerically identical (196642 conflicts etc.); walls 6.691s vs 7.489s. On the UNKNOWN instances BASE vs DWARFLEG counters differ, so the env is not inert in general.
- UNAVERAGED single runs; gus-md5-08 conflicts at cap are very low (~17–21k) with very high propagations — it is/progresses slowly under all arms here.

## PAR-2 (cap 120: solved = wall, UNKNOWN = 240)

| Arm | Solved instances | PAR-2 (s) |
|---|---|---|
| BASE | mrpp only (1/5) | **966.691** |
| REPHASE | mrpp only (1/5) | **989.699** |
| DWARFLEG | mrpp, schooltt (2/5) | **825.340** |

Ratios: REPHASE/BASE = 1.024 (REPHASE worse). BASE/DWARFLEG = 1.171 (BASE worse than DWARFLEG by 17.1%).

## Pre-registered gates (applied literally)

### REPHASE promotion: **NO-GO**

GO required ALL of:
1. `PAR-2(REPHASE) ≤ 0.90 × PAR-2(BASE)` → 989.699 ≤ 870.022? **FAIL** (ratio 1.024).
2. Zero solved→UNKNOWN flips REPHASE vs BASE → **PASS** (none; both arms solve only mrpp).
3. mrpp conflicts within ±5% (mrpp present and solved in both) → 773,625 vs 196,642 = **+293.42%** → **FAIL**.
4. Zero SAT/UNSAT disagreements among solved cells → **PASS** (none anywhere in the panel).

Two of four criteria fail, including the deterministic mrpp conflict counter (+293%, not a wall-noise effect). **Verdict: NO-GO — do not promote `--rephase-kissat`.**

### DWARF exact keep-ON: **KILL** (recommend revert default)

Keep-ON required ALL of:
1. `PAR-2(BASE) ≤ 1.02 × PAR-2(DWARFLEG)` → 966.691 ≤ 841.847? **FAIL** (966.691 / 825.340 = 1.171).
2. Zero flips → BASE-solved→DWARFLEG-UNKNOWN flips: **0** (strict one-direction reading passes). But there is exactly **1** solved-status difference: DWARFLEG solves schooltt (SAT 97.851s) where BASE is UNKNOWN@120 — a flip in DWARFLEG's favour, so under an any-difference reading this criterion also fails.

Either reading of "flips", criterion 1 alone fails. **Verdict: KILL — recommend reverting the dwarf-exact default (i.e., default to the legacy behaviour exercised by DWARFLEG).**

Fragility disclosure (does not change the literal gate verdict): the DWARF PAR-2 advantage comes entirely from **one** cell — schooltt SAT at 97.851s vs UNKNOWN@120, a single unrepeated run near the cap — while the other four instances are UNKNOWN at cap under every arm, so PAR-2 is cap-dominated (240s penalties). Gate arithmetic confidence: high. Generalisation confidence ("dwarf exact is harmful in general"): low-to-medium, resting on that one schooltt cell plus the mrpp wall being slightly worse with exact ON (6.691s vs 7.489s DWARFLEG, at identical counters). If a repeat of schooltt richly matters, a targeted re-run of that single cell pair is the cheapest confirmation.

## Totals

- Sum of cell walls: **1462.130 s** (24.37 min).
- First-cell-start → last-cell-end span: **1509.934 s** (25.17 min; includes inter-cell gaps and the schooltt anomaly gap).
- TIMEOUT-KILLED cells: 0 / 15. BLOCKED-BUSY cells: 0 / 15.

## Raw artifacts

Panel root: `%LOCALAPPDATA%\Temp\opencode\panelAB\` (`C:\Users\Carson\AppData\Local\Temp\opencode\panelAB\`)

- `instances\` — 5 decompressed CNFs (table above).
- `logs\<instance>__<ARM>.log` — one raw log per cell (header: argv, env set, timestamps, wall, exit code; then full STDOUT incl. model lines, then STDERR incl. stats):
  - `logs\SDP_106_15_2616__BASE.log`, `logs\SDP_106_15_2616__REPHASE.log`, `logs\SDP_106_15_2616__DWARFLEG.log`
  - `logs\schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9__BASE.log`, `logs\schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9__REPHASE.log`, `logs\schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9__DWARFLEG.log`
  - `logs\gus-md5-08__BASE.log`, `logs\gus-md5-08__REPHASE.log`, `logs\gus-md5-08__DWARFLEG.log`
  - `logs\constraints_16_0.5_1__BASE.log`, `logs\constraints_16_0.5_1__REPHASE.log`, `logs\constraints_16_0.5_1__DWARFLEG.log`
  - `logs\mrpp_8x8_20_14__BASE.log`, `logs\mrpp_8x8_20_14__REPHASE.log`, `logs\mrpp_8x8_20_14__DWARFLEG.log`
- `results.jsonl` — one machine record per cell (argv, env, start/end, wall, exit, timeout flag, log path).
- `parsed.json` — per-cell parsed stats/verdicts used for the tables and PAR-2 above.
- `run_instance.py` — sequential cell runner (outside the repo; env scrub + pre-cell busy check + 150s kill-switch).
- `runner_*.log` — runner stdout logs for the redirected chunks (incl. the schooltt DWARFLEG single-cell re-run).
- This report: `report.md`.
