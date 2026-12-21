# ELIM-CADENCE Phase 0+1 — implementation worker report

- **Scratch:** `%LOCALAPPDATA%\Temp\opencode\impl-elim\src`, clone of
  `C:\Users\Carson\Downloads\synsat` at pinned HEAD
  `4534d0ee167eed7fb87be7dda41969eaebe86a29` (Wave 56). **Uncommitted** (5 modified
  files, no commits in scratch). Real repo never edited by this worker.
- **Patch:** `%LOCALAPPDATA%\Temp\opencode\impl-elim\elim.patch` (34,346 B,
  5 files, +373/−28). Verified `git apply --check` **clean vs 4534d0e** (scratch
  worktree at that commit). Byte-identical to current scratch `git diff`.
- **Head drift warning:** real HEAD advanced 4534d0e → `76f7bda` (Waves 57–60) during
  this work. The patch does **not** apply cleanly there (`cdcl/main.cpp`,
  `cdcl/synsat.hpp` churn; Wave 58 replaced memcpy stats summation with explicit
  `Stats::add_stats`, which would need the 10 new fields added on rebase). Rebase is
  the integrator's step; not attempted here per pinned-HEAD instruction.
- **Build:** isolated Ninja Release in `%LOCALAPPDATA%\Temp\opencode\impl-elim\build`,
  VS2026 bundled CMake/Ninja under `vcvars64.bat` via `cmd /c`, `--parallel 4`.
- **Instances:** decompressed from `tools/frozen30` to scratch `instances/`
  (schooltt-5-7-11…, SDP_106_15_2616). All solver runs sequential, single process.

## Verdict (self-assessment)

**KILL cadence+reslice as specified — both §8.3 KILL clauses trigger** (detail §5).
schooltt eliminated ratio 1.014× control (< 1.3× KILL bar, ≪ 2× GO bar 13,190);
SDP scan guard fails at 3.55× plain (≥2× = "KILL the direction entirely" clause)
despite props/conf improving. No crashes/verdict flips. Timed confirmation on an
idle machine remains outstanding for walls (machine shared), but every GO/KILL
quantity except wall is a conflict-fixed counter and load-independent, so the KILL
does not hinge on it.

---

## 1. Phase 0 (stock binary, `--eliminate` only) vs spec predictions

Harness calibration first: plain SDP @30k reproduces sdpprof exactly
(props/conf 3907.4, dec/conf 6.949, long scans/conf 2500.3), which confirms
`long_clause_literal_scans` **is** the sdpprof long-scan metric at this HEAD (no
proxy substitution needed, contra spec §8.1 hedge).

| Run | elim | resolvents | rounds | props/conf | dec/conf | scans/conf | wall* |
|---|---|---|---|---|---|---|---|
| schooltt plain @20k | 0 | 0 | 0 | 2540.97 | 1396.234 | 4192.37 | 44.5s |
| schooltt `--eliminate` @20k | **6595** | 4441 | 4 | 2646.89 | 1303.738 | 3956.08 | 12.7s |
| SDP plain @30k | 0 | 0 | 0 | 3907.40 | 6.949 | 2500.30 | 25.7s |
| SDP `--eliminate` @30k | **29373** | 79276 | 5 | 2631.00 | 4.580 | 6688.47 | 7.8s |

\* walls provisional — shared machine, sequential single runs; counters are exact.

- **schooltt control reproduces exactly: 6,595 eliminated / 4,441 resolvents / 4
  rounds** (elim2 control). Harness valid. ✓ spec §8.1 calibration passed.
- **SDP elim-only baseline (previously unknown): 29,373 eliminated** = 94.2% of
  blanket `--inprocess` (31,181, sdpprof), consistent with the "22,028 in first call"
  claim (synsat.hpp comment). Spec §7 prediction for cadence was 31–37k by 30k.
- SDP elim-only props/conf 2631 = **0.673× plain** — better than spec's predicted
  cadence band (−10…−19%). But scans/conf 6688 = **2.68× plain**, essentially the
  blanket figure (6813, 2.73×) and **above** spec §7's predicted cadence band
  (+50…+150% ⇒ 1.5–2.5×). First evidence (before any new code) that elim-only does
  **not** remove the scan pathology: the ~79k elimination resolvents themselves are
  the scan driver, not the non-elimination derived share (spec §3 point 2 falsified
  on this instance).

## 2. Phase 1 implementation (deviations in §4)

Behind `--elim-cadence` (default OFF; also `--no-elim-cadence`), spec §4 as written:

- **Elimination-only cadence rounds** (`Solver::eliminate_cadence_round`,
  cdcl/inprocess.cpp): no probe/substitute/subsume/vivify, no root_simplify before;
  root_simplify after iff trail grew (mirrors stock eliminate block).
- **Dedicated clock:** preprocessing cadence call at solve start (existing
  synsat.cpp dispatch, assumption vars frozen first); in-search fires at the
  existing restart-point gate (synsat.cpp:3518ff area, level 0,
  `assumption_level==0`, `--inprocess-anytime` honoured) when
  `conflicts >= next_eliminate_at_`. First fire 500 conflicts; after each call
  `gap = 500·√k·(1+delay)`, k = completed cadence rounds (preprocessing = round 1).
- **Budget:** in-search `max(props_since_last_cadence_call, 1M)` steps (new props
  mark); preprocessing `max(arena,100k)+1M` (see deviation D1). No 10% share, no
  per-round cap (explicit `--eliminate-per-round` still honoured if user sets it).
- **Slice rebuilds** in `eliminate_variables`: candidate snapshot factored into a
  `build_candidates` lambda (same ≤100/polarity filter, same `pos·neg` stable sort);
  every 256 eliminations in cadence mode, at candidate-loop top (no CSR span held,
  after `ensure_occ_cache()` repair), rebuild from live counts and drop retry-memo
  entries whose `occ_total` changed (unchanged entries retained). Steps carry
  across slices; deferred unit asserts untouched. Loop restructured range→index;
  **cadence-off path verified counter-identical** (§3).
- **Adaptive delay:** yield = eliminated/active-at-call-start; budget-stop &
  yield<0.1% ⇒ delay++; yield≥1% ⇒ delay/=2; 3 consecutive budget-stop calls with
  <100 eliminations ⇒ delay floor 3 (gap×4, permanent).
- **Bound progression unchanged** (shared `eliminate_round_`: 0,1,2,4,8,16).
- **Proof:** LRUP add-before-delete inside `eliminate_variables` untouched (resolvents
  LRUP-added with both antecedents live, then antecedents deleted; units deferred).
  DRUP stays off via `inprocessing_enabled()`; CLI **fails closed (exit 2)** for
  `--elim-cadence` + `--proof` and + `--cube-lrup` (all three spellings tested).
  `--lrup/--lrup-binary` is the certified combination.
- **Instrumentation (§4.7, mostly):** appended Stats fields (memcpy-safe at this
  HEAD): calls, budget/unit/cap stops, exhausted, slice rebuilds, gate abandons,
  give-up split limit/too-long/root-assigned; emitted in text+JSON **only when
  cadence ran** (default stats output byte-identical). Exit reason recorded per
  call on every `eliminate_variables` exit path.
- Regular `inprocess()` eliminate dispatch skipped when cadence owns elimination;
  pure-cadence runs also suppress regular rounds entirely (see D3).

## 3. Phase 1 results (arm C vs A plain / B `--eliminate`)

| Run | elim | resolvents | rounds/calls | props/conf | dec/conf | scans/conf | wall* |
|---|---|---|---|---|---|---|---|
| schooltt cadence @20k | **6689** | 6299 | 6 calls (6 budget-stop, 24 rebuilds) | 2648.98 | 1516.382 | 4004.93 | 39.0s |
| SDP cadence @30k | **31513** | 128428 | 11 calls (9 budget-stop, 2 exhausted, 119 rebuilds) | 2879.91 | 7.842 | 8866.69 | 20.6s |

Counter-derived facts:

- schooltt: eliminated ratio vs B = **1.014×** (6689/6595). Rebuilds fired (24,
  ≈6689/256) yet yield ≈ stock. giveup_limit=24,169; eliminate_steps 59.7M vs
  stock 47.7M; slice_scan_steps=655M. dec/conf **rose** vs B (1516 vs 1304).
- SDP: eliminated 31,513 (1.073× B, 1.011× blanket) — inside spec §7's 31–37k
  prediction, but stock elim-only already gets 29,373. props/conf ratio to plain
  **0.737** (passes ≤0.90; better than spec band, worse than stock elim-only 0.673).
  scans/conf ratio **3.55×** plain (8867 vs 2500; stock elim-only 2.68×) — guard
  failure, worse than both predictions and stock. Resolvents 128,428 vs stock
  79,276 (+62%): bound reaches 16 by call 5 while firings are early/dense, plus
  slice retries re-attempt candidates (giveup_limit=68,359, giveup_root=9,453).
  dec/conf 7.84 vs plain 6.95 (predicted ~unchanged). Budget-stop fraction
  9/11 = **82%**.
- **Adaptive delay stretched the clock hard:** 6 calls schooltt / 11 SDP at caps
  vs ~15/~32 undelayed (√ law alone). In-search calls budget-stop with <0.1%
  yield (<70 vars schooltt) ⇒ delay grows each call ⇒ gaps multiply. Mechanism
  (established from counters): short intervals ⇒ small props-since budgets
  (1M floor binds) ⇒ per-call yield collapses ⇒ delay suppresses further calls.
  This is spec §4.3+§4.5 interacting as written, not an implementation accident.
- Cadence-off invariance: modified binary, stock `--eliminate` schooltt @20k =
  6595/4441/47,670,322 steps/scans/decisions **identical** to Phase 0 stock binary.

## 4. Design deviations (implementation vs spec text)

- **D1 (minor):** preprocessing budget `max(arena,100000)+1M` (stock `reference+1M`)
  vs spec §4.3 text `arena+1M`. Identical for both test instances (arena ≫100k);
  differs only on tiny formulas. Stock parity chosen deliberately.
- **D2 (ambiguity resolved):** preprocessing counts as cadence round 1 for the √
  law; first in-search fire = 500 conflicts when preproc delay=0 (both test
  instances), >500 if the preproc call itself budget-stops with <0.1% yield.
- **D3 (mixed-flag semantics, spec silent):** with cadence on, regular rounds fire
  only if a non-eliminate technique is also enabled; pure `--elim-cadence` runs no
  regular (root_simplify-only) rounds. Mixed runs (e.g. cadence+probe) keep both
  clocks, cadence owning elimination.
- **D4 (§4.7 partial):** per-call steps/budget and eliminated_this_call are not
  exported as cumulative stats (exit-reason *counts* + give-up/gate/slice counts
  are; last call's steps held in `elim_last_steps_`). Decision-irrelevant here.
- **D5:** exit classification priority budget > unit > cap > exhausted; delay's
  budget_stop = classified budget. Spec's `steps>=budget at exit` maps to this
  except when a unit-stop coincides with over-budget steps.
- **D6:** cadence option rides the existing `configure` lambda into
  competitive/cube solver construction exactly like stock `--eliminate` (no new
  lane wiring, no lane fence added). Measurements here are plain CDCL. Cube
  interaction untested. `--certified` (no proof file) + cadence: cadence inert on
  the proof solver (DRUP recording disables inprocessing) — fail-safe direction,
  not CLI-refused (spec mandated refusal only for `--proof`/`--cube-lrup`).
- **D7:** memo-drop at rebuild compares snapshot occ (filtered_count, exact
  ≤100) against memo occ (collect list sizes) — equivalent at/below limit.

## 5. GO/KILL self-assessment per spec §8.3 (literal)

1. schooltt GO needs C ≥13,190: **6689 ✗**. KILL cadence+reslice iff C <1.3×B
   (<8,574): **triggered** (1.014×).
2. SDP needs props/conf ≤0.90×A **and** scans ≤1.3×A: props 0.737 ✓, scans 3.55× ✗.
   "KILL the direction entirely iff scan guard fails at ≥2× even if props improve
   ≥10%": **triggered**.
3. No verdict flips/crashes ✓; but SDP budget-stops 9/11=82% >80% ⇒ criterion 3
   also fails (marginal), schooltt 6/6=100%.

**Self-assessment: KILL.** Per §8.3, do not iterate cadence variants (interval
constants, slice sizes, bound rules, delay tweaks) without new evidence (e.g.
FACTOR-EXP H-ORD); registry §14's deprioritisation of full heap rescoring stands.
The honest mechanistic read (medium-high confidence): slice rescore is not the
unlock (rebuilds fired, yield flat); SDP scan pollution is elimination-intrinsic
at synsat's watcher economics, already present in stock elim-only and aggravated
by cadence's earlier bound-16 + retries; and the spec's own delay×small-budget
interaction suppresses the very frequency the design wanted to test on schooltt.
A delay-off/larger-floor variant would be a *new* experiment needing new spec
sign-off, not a fix within this one.

Timed confirmation on an idle machine is still owed before any promotion decision
by the parent (walls above are shared-machine provisional; cadence walls 39.0s/
20.6s vs stock-elim 12.7s/7.8s are corroborated in direction by the deterministic
slice_scan_steps counters 655M/485M, spec §9 risk 3). It cannot resurrect GO:
eliminated/props/scans/budget-stop quantities are conflict-fixed.

## 6. Test evidence

- **Full CTest: 18/18 passed** (scratch build, `--parallel 4`, incl.
  test_incremental_solver with new `elim_cadence_smoke`: 300 pure vars eliminated
  in cadence preprocessing forcing ≥1 slice rebuild, model satisfies original
  formula; LRUP+cadence UNSAT proof checks via `check_lrup`).
- CLI smokes: tiny SAT cadence exit 10 (2 eliminated, 1 call, exhausted);
  tiny UNSAT exit 20 (unit-stop); `--elim-cadence --proof` exit 2,
  `--cubes 1 --cube-lrup` exit 2, `--cube-lrup` alone exit 2 (fail-closed);
  `--print-config` shows `elim_cadence=true`; plain run JSON carries no cadence
  keys (default OFF, stats byte-identical).
- **LRUP round-trips with cadence on:** tiny UNSAT (`--check-proof` ok, refuted,
  additions before deletions visible) and frozen30 `adv_gc_n100_k10_UNSAT`
  (UNSAT 23.5s shared-machine, checker ok — 550,437 lemmas verified, 4.18s).
  Note: adv_gc run had no `--stats`, so its in-search cadence call count is not
  claimed; tiny/unit cases exercise the preprocessing cadence+LRUP path and the
  slice path through the identical `eliminate_variables` code.
- Stock-path invariance: §3 (modified binary `--eliminate` counters identical).

## 7. Files (scratch, uncommitted)

- `cdcl/synsat.hpp` — Stats cadence fields (appended), `InprocessOptions::eliminate_cadence`, state members (`next_eliminate_at_=500`, round/delay/streak/marks, last-exit scratch).
- `cdcl/inprocess.cpp` — `inprocessing_enabled` cadence bit; `build_candidates` lambda + index loop + slice rebuild + exit/give-up/gate accounting in `eliminate_variables`; regular eliminate dispatch cadence guard; new `eliminate_cadence_round`.
- `cdcl/synsat.cpp` — preprocessing routing to cadence round; restart-point cadence fire; regular-round suppression for pure cadence.
- `cdcl/main.cpp` — `--elim-cadence`/`--no-elim-cadence` parse (`--no-eliminate` clears cadence), usage, print-config `elim_cadence=`, fail-closed `--proof`/`--cube-lrup` refusal, conditional text/JSON cadence stats.
- `tests/test_incremental_solver.cpp` — `elim_cadence_smoke()` registered in main.

Raw per-run JSON/text: `results/phase{0,1}_*.json` beside this report.
