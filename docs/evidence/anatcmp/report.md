# Timed diagnostic: side-by-side anatomy — synsat vs kissat on SDP_106 and schooltt (frozen30)

- **Run window (local, UTC−07:00):** 2026-12-11 05:32:59 → 05:41:05 (−07:00), sequential, one solver at a time.
- **Working directory:** `C:\Users\Carson\Downloads\synsat` (no repo files edited, no rebuild; working tree clean per `git status --porcelain` at analysis time).
- **Report/artifacts dir:** `%LOCALAPPDATA%\Temp\opencode\anatcmp\` = `C:\Users\Carson\AppData\Local\Temp\opencode\anatcmp\`
  - Raw logs: `logs\<cell>.stdout.txt`, `logs\<cell>.stderr.txt`, `logs\<cell>.meta.json`; runner: `runner.py`.
- **Environment scrubbing:** child env had all `SYNSAT_*` / `SYNSAT_PROGRESS` keys stripped (kept `PATH` etc.). In fact the parent env contained **no** `SYNSAT_*` keys at all (`scrubbed_keys: []` in every meta file).
- **Precheck (before and after every cell):** Windows `Get-Process` filtered to `synsat|kissat|cmake` — empty (not busy) at every pre/post check recorded in the meta files. No cell was run while busy; **no `BLOCKED-BUSY` cells**. Caveat (see §7): the runner's WSL-side loop-form `pgrep` did not expand correctly under `wsl.exe`; literal `pgrep -x kissat` checks after each kissat cell and at the end all returned none (no orphans).

## 1. Binaries (stamps as observed)

| Solver | Path | Stamp observed |
|---|---|---|
| synsat | `C:\Users\Carson\Downloads\synsat\build\synsat.exe` (987,136 bytes, mtime 2026-12-11 05:21:12 local) | `--version` → `synsat version 1.0.0 git 1b514e6acdd46321fc28009ee0b42bd5a08b9e15 build Release` (exit 0). **Discrepancy vs task premise:** repo `git log -1` is `ea728f11e94f00596bd951824c2c2366d49ae81b` (2026-12-11T05:21:56−07:00, “Wave 49: promote binary-factor gate CLI default to 5”), but the binary's embedded git stamp is its immediate parent `1b514e6…` (Wave 48). The single intervening commit touches only `cdcl/competitive_search.hpp` + `cdcl/main.cpp` (gate default). That the binary *does* carry the Wave-49 default is evidenced by the SDP competitive log line `c binary-factor admission … gate=5`. I therefore report the binary as “embedded stamp 1b514e6, HEAD ea728f1, gate=5 in effect” and do **not** claim it was proven built from ea728f1. |
| kissat | WSL `DebianSlim` `/root/kissat/build/kissat` (546,552 bytes, mtime 2026-12-05 21:53:43 −0700 per WSL `stat`) | `--version` → `4.0.4`; `--id` → `8af8e56f174b778aef3aa45af9f739b2a5f492c2` (matches `/root/kissat` git HEAD “bumped VERSION”). Banner in logs: `Version 4.0.4 8af8e56f174b778aef3aa45af9f739b2a5f492c2`, gcc Debian 12.2.0 `-O3`. |

## 2. Instances (exact filenames from `tools\frozen30\manifest.json`)

Manifest expects both **SAT**.

| Label | Exact `.xz` filename (in `tools\frozen30\`) | Decompressed CNF | Vars / clauses (header = manifest) | Bytes decompressed |
|---|---|---|---|---|
| SDP | `37fa67bd34cc613f3fc6954cdee943c1-SDP_106_15_2616.sanitized.cnf.xz` | `…\anatcmp\instances\37fa67bd34cc613f3fc6954cdee943c1-SDP_106_15_2616.sanitized.cnf` and WSL `/tmp/37fa67bd34cc613f3fc6954cdee943c1-SDP_106_15_2616.sanitized.cnf` | 52,675 / 78,594 | 1,306,345 |
| schooltt | `5faba478cb08194407b5ec957ab08599-schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2.sanitized.cnf.xz` | `…\anatcmp\instances\5faba478cb08194407b5ec957ab08599-schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2.sanitized.cnf` and WSL `/tmp/5faba478cb08194407b5ec957ab08599-schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2.sanitized.cnf` | 70,581 / 1,424,854 | 27,908,912 |

Decompression: Windows copies via Python `lzma` into `anatcmp\instances\` (outside repo) for synsat.exe; WSL copies exactly as instructed — `cp /mnt/c/Users/Carson/Downloads/synsat/tools/frozen30/<file>.xz /tmp/ && xz -dkf /tmp/<file>.xz` — for kissat. Sizes/headers verified equal to manifest.

## 3. Exact commands and caps

Budget design: **200,000-conflict cap and 120 s cap** (whichever the solver enforces first), because `--conflicts` is supported by both solvers for plain/default search. External runner timeouts (synsat 170 s, kissat wrapper 190 s around an inner `timeout -k 10 160s`) were safety nets only and **never triggered**.

Synsat cells also used `--stats-json` in addition to `--stats` (deviation from the literal wording, noted for honesty): per `cdcl/main.cpp` it emits the identical human `--stats` lines **plus** one JSON line to stderr, which carries the exact `learned_literals_before_minimization` total needed for learned-size anatomy (not present in the human lines). JSON emission is one line at exit; wall impact <0.05 s (solver `elapsed` vs external wall agree to <0.05 s in all synsat cells).

```text
# SDP — synsat plain (conflict cap reached; 57.8 s < 120 s)
C:\Users\Carson\Downloads\synsat\build\synsat.exe --stats --stats-json --conflicts 200000 --time-limit 120 C:\Users\Carson\AppData\Local\Temp\opencode\anatcmp\instances\37fa67bd34cc613f3fc6954cdee943c1-SDP_106_15_2616.sanitized.cnf

# SDP — synsat competitive, FIRST ATTEMPT (REJECTED, see §7):
#   … --competitive --stats --stats-json --conflicts 200000 --time-limit 120 <SDP.cnf>
# SDP — synsat competitive, VALID (time-limit only; --conflicts is plain-CDCL-only):
C:\Users\Carson\Downloads\synsat\build\synsat.exe --competitive --stats --stats-json --time-limit 120 C:\Users\Carson\AppData\Local\Temp\opencode\anatcmp\instances\37fa67bd34cc613f3fc6954cdee943c1-SDP_106_15_2616.sanitized.cnf

# SDP — kissat (conflict cap reached)
wsl -d DebianSlim -- bash -c "timeout -k 10 160s /root/kissat/build/kissat -s -v --conflicts=200000 --time=120 /tmp/37fa67bd34cc613f3fc6954cdee943c1-SDP_106_15_2616.sanitized.cnf"

# schooltt — synsat plain
C:\Users\Carson\Downloads\synsat\build\synsat.exe --stats --stats-json --conflicts 200000 --time-limit 120 C:\Users\Carson\AppData\Local\Temp\opencode\anatcmp\instances\5faba478cb08194407b5ec957ab08599-schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2.sanitized.cnf

# schooltt — synsat competitive (time-limit only, as above)
C:\Users\Carson\Downloads\synsat\build\synsat.exe --competitive --stats --stats-json --time-limit 120 C:\Users\Carson\AppData\Local\Temp\opencode\anatcmp\instances\5faba478cb08194407b5ec957ab08599-schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2.sanitized.cnf

# schooltt — kissat
wsl -d DebianSlim -- bash -c "timeout -k 10 160s /root/kissat/build/kissat -s -v --conflicts=200000 --time=120 /tmp/5faba478cb08194407b5ec957ab08599-schooltt-5-7-11-2-4-1.4-2.6-0.8-0.9-seed2.sanitized.cnf"
```

Kissat flag notes (from `kissat --help`): `-s` = print all statistics (`--statistics`), `-v` = increase verbose level, `--conflicts=<limit>` and `--time=<seconds>` are the supported limits — so the conflict budget *is* directly supported.

### Stat-name mapping (verified by 100-conflict probes, not timing cells, plus source reads)

- **synsat:** stdout `s SATISFIABLE|UNKNOWN`; stderr `c conflicts … decisions … propagations … learned …` and JSON keys `conflicts, decisions, propagations, learned, learned_literals_before_minimization, minimized_literals, shrunk_literals, elapsed_s`. Learned-size derivation (source `cdcl/synsat.cpp:1884`: `learned_literals_before_minimization += learned_clause.size()` *before* minimization/shrink):  
  `avg_before_min = learned_literals_before_minimization / learned` (exact),  
  `avg_after_min ≈ (before_min_total − minimized_literals − shrunk_literals) / learned` (derived; `shrunk_literals = 0` in every synsat cell here).
- **kissat:** stdout `s SATISFIABLE|UNKNOWN`; stats lines `c conflicts:`, `c decisions:`, `c propagations:`, `c clauses_learned:` (= learned-clause count). **Careful:** kissat's `propagations` counter is *all* counted propagations, not search-only — source in `/root/kissat/src`: `propsearch.c` adds search props to `propagations` (+`search_propagations`), `proprobe.c`/`backbone.c`/`transitive.c`/`propdense.c`/`propinitially.c`/`propbeyond.c` also `ADD(propagations, …)`; kitten (sweep sub-solver) props are separate (`kitten_propagations`). Search-only props (`search_propagations`, `focused_propagations`/`stable_propagations`) and `literals_learned` are `METRIC`s which this build's statistics printer ignores (`statistics.h`: `METRIC IGNORE` unless `STATISTICS`), and indeed no `literals_learned:`/`search_propagations:` line appears even with `-s -v -v`. Hence kissat learned-average-size is **n/a (not emitted)** — an honest missing cell, not zero.
- **props/sec** in the table = `propagations / external wall` (runner `perf_counter`, includes process/WSL startup ≈0.1–0.3 s). Solver-internal elapsed agrees closely (synsat `elapsed_s`; kissat `process-time` 35.16 s / 15.15 s vs walls 35.287 s / 15.307 s).

## 4. Comparison table

† Competitive rows are **not** conflict-capped (CLI forbids it, §7): SDP competitive stats are the *aggregate sum across 8 parallel lanes* (solver prints `c competitive-aggregate stats are the sum across lanes, not a single trajectory`; lanes `seqbest-cdcl:222090 default-clone:226317 binary-factor:212748 portfolio-focused:218919 preprocessed-cdcl:413220 portfolio-stable:187783 symmetry-preprocessed-cdcl:327760 reassigned-cdcl:0`), so its props/conflict and especially props/sec (parallel sum ÷ wall) are **not** single-trajectory throughput and must not be compared as such. Schooltt competitive *solved*, so its row is the winning lane only (`c search_method seqbest-cdcl`); props/sec there is winning-lane props ÷ race wall while sibling lanes ran concurrently (uncounted in that line).

| Instance | Solver / config | Verdict (exit) | Wall (s) | Conflicts | props/conflict | dec/conflict | props/sec (wall) | Learned avg size | Learned count |
|---|---|---|---|---|---|---|---|---|---|
| SDP_106 | synsat plain | UNKNOWN (0) | 57.805 | 200,000 (cap) | **4,323.76** | 6.186 | **14,959,826** | before-min 129.52; after-min ≈78.07 | 200,000 |
| SDP_106 | synsat competitive† | UNKNOWN (0) | 120.169 (time cap) | 1,808,837 †agg | 3,343.63 †agg | 6.398 †agg | 50,329,799 †agg (parallel sum) | †agg before-min 136.01; after-min ≈65.10 | 1,841,585 †agg |
| SDP_106 | kissat default | UNKNOWN (0) | 35.287 | 200,000 (cap) | **1,750.67** | 5.354 | **9,922,396** | n/a — not emitted (`clauses_learned` only) | 198,334 |
| schooltt | synsat plain | UNKNOWN (0) | 47.222 | 200,000 (cap) | **1,975.72** | **576.594** | **8,367,719** | before-min 188.36; after-min ≈175.20 | 200,000 |
| schooltt | synsat competitive (winning lane `seqbest-cdcl`) | **SATISFIABLE (10)** | 111.193 | 428,260 (lane) | 1,925.96 | 422.469 | 7,417,838 (lane props ÷ race wall) | before-min 150.94; after-min ≈140.92 | 428,260 |
| schooltt | kissat default | **SATISFIABLE (10)** | 15.307 | 119,919 (< cap) | **759.81** | 51.505 | **5,952,425** | n/a — not emitted | 109,258 |

Raw counts behind the ratios — SDP: synsat plain props 864,751,670 / decisions 1,237,248; kissat props 350,134,190 / decisions 1,070,738 / `kitten_propagations` 37,756,011 / restarts 13,276 (synsat restarts 17,126). schooltt: synsat plain props 395,144,511 / decisions 115,318,786; competitive winning lane props 824,810,521 / decisions 180,926,579; kissat props 91,115,587 / decisions 6,176,437 / `kitten_propagations` 29,128,478 / restarts 2,226.

## 5. Interpretation

### (a) Is synsat's ~3,950 props/conflict on SDP also kissat's normal cost, or synsat-specific?

**Synsat-specific (high confidence on the counts).** Measured here, synsat plain SDP is **4,323.76 props/conflict** at the 200,000 cap (same order as the quoted ~3,950, but not identical — different binary/config/budget point presumably; do not treat 3,950 as reproduced). Kissat at the *same* 200,000-conflict cap counts **1,750.67 props/conflict** — synsat does **2.47×** kissat's counted propagations per conflict. And kissat's counter is the *generous* one for kissat: it includes probing/backbone/initial propagations on top of search (see mapping above), so kissat **search-only** props/conflict is ≤1,750.67, making the true search-cost gap ≥2.47×. Kissat also reaches the cap faster (35.3 s vs 57.8 s).

Observed structural contributors (evidence, causal weight medium): kissat eliminated **36,481 of 52,622 original variables (69%)** on SDP (`c eliminated: 36481 69% variables`, plus 1,691 units, gate extraction/BVE inprocessing), whereas synsat plain default runs with `inprocess=off` (`--print-config`) over the original variable set, and its learned clauses are large (after-min ≈78 literals average; minimization removes 39.7% of pre-min literals). Kissat's learned-size distribution is not emitted, so a learned-size causal comparison is **unresolved** from these logs.

### (b) Is synsat propagation throughput ≥0.6× kissat's?

**Yes, comfortably — synsat's counted propagation throughput is higher** (high confidence arithmetic; medium confidence on workload equivalence). Wall-based, plain vs default:

- SDP: synsat 14,959,826 props/s vs kissat 9,922,396 → **ratio 1.51×**.
- schooltt: synsat 8,367,719 props/s vs kissat 5,952,425 → **ratio 1.41×**.

Caveats: the counters are not identical workloads — kissat's numerator includes probing/backbone propagations performed on its preprocessed/eliminated formula (on schooltt, profiling shows only 40% of kissat time in search, 39% in probe/simplify), while synsat plain's numerator is CDCL-search propagations on the original formula. So “props/sec ≥0.6×” is satisfied under either counting convention available here, but it does **not** mean synsat reaches the same search state per second — per (a)/(c) it spends those propagations on longer trails / different trajectories. Competitive props/sec († parallel sum / winning-lane-under-contention) is excluded from this judgement.

### (c) Does kissat solve either instance inside budget where synsat doesn't? What anatomy differs at that point?

- **SDP_106: neither solves** inside 200k conflicts / 120 s. Synsat plain: UNKNOWN at exactly 200,000 conflicts in 57.8 s (864.8M props). Synsat competitive: UNKNOWN at the 120 s time cap (aggregate 1,808,837 lane-conflicts, 6,048,075,729 lane-props). Kissat: UNKNOWN at exactly 200,000 conflicts in 35.3 s (350.1M counted props). At the common 200k-conflict point the anatomy is: synsat 4,323.8 props/conflict & 6.19 dec/conflict vs kissat 1,750.7 & 5.35 — same decisions-per-conflict ballpark, ~2.5× propagation cost per conflict in synsat.
- **schooltt: kissat solves plainly and fast; synsat plain does not; synsat competitive solves late.** Kissat: SAT at 119,919 conflicts (< cap), 15.307 s wall, 91,115,587 props, 6,176,437 decisions. Synsat plain: UNKNOWN at 200,000 conflicts in 47.222 s. Synsat competitive: SAT via the `seqbest-cdcl` lane at 428,260 lane-conflicts in a 111.193 s race wall (824,810,521 lane-props) — i.e. **7.26× kissat's wall, 3.57× its conflicts, 9.05× its props**, albeit inside the same 120 s wall budget via parallelism.
  Anatomy at the solve point is dominated by **decisions**: dec/conflict synsat plain 576.6 / competitive-lane 422.5 vs kissat 51.5 (**11.2× / 8.2×**), i.e. props/decision synsat 3.43 / 4.56 vs kissat 14.75. Synsat learns enormous clauses on schooltt (after-min ≈175.2 plain / 140.9 competitive-lane; minimization removes only ~7% of pre-min literals, vs 39.7% removed on SDP). Kissat eliminated **46,995 of 70,581 variables (67%)** on schooltt. Consistent picture (hypothesis, medium confidence): schooltt's gap in synsat is a decision-trajectory/preprocessing gap — many cheap decisions between rare conflicts over the un-eliminated variable set — not a raw propagation-throughput gap (§5b shows synsat propagates counted assignments *faster*). A learned-size comparison for kissat cannot be made from emitted stats (n/a above).

## 6. Perfect-phase test feasibility (does synsat accept a phase/assignment seed?)

**No — not via the CLI as-is (high confidence).** Full `--help` and `--print-config` were inspected, and the CLI source (`cdcl/main.cpp`) confirms the only phase-related controls are:

- `--initial-polarity positive|negative` — a *single global* initial polarity (`enum class InitialPolarity { Positive, Negative }`, `cdcl/synsat.hpp:42`; setter `set_initial_polarity`, `:302`; CLI parse `main.cpp:474-477`; default/config `initial_polarity=positive`). It cannot encode a per-variable assignment.
- `--seed N` — RNG seed (config `seed=0`), not an assignment.

There is **no** `--phase-file`, assignment-input, warm-start, or per-variable polarity option in `--help`. (Internally the solver keeps a `saved_phase_` vector, but no CLI/API path was found to initialize it from an external model.) A perfect-phase test using kissat's model would therefore require a code change (new CLI option feeding per-variable initial phases), which was out of scope here (no repo edits).

**Captured kissat models:**
- schooltt: **captured** → `C:\Users\Carson\AppData\Local\Temp\opencode\anatcmp\kissat-model-schooltt.txt` (499,738 bytes, 6,305 `v` lines, all 70,581 variables assigned). Independently verified locally against the decompressed CNF: **0 unsatisfied clauses out of 1,424,854**.
- SDP: **not captured** → `…\anatcmp\kissat-model-sdp.txt` does not exist, because kissat returned UNKNOWN at the 200,000-conflict cap (no model emitted). (Synsat competitive's schooltt SAT model remains only inside `logs\schooltt_comp.stdout.txt`; it was not extracted — not requested.)

## 7. Anomalies, partial/rejected cells, and honesty notes

1. **Rejected first competitive attempt (preserved, then rerun):** `sdp_comp` with `--competitive … --conflicts 200000` exited 2 in 0.015 s with stderr `synsat_cli: --conflicts requires plain CDCL search`. Those logs are preserved as `logs\sdp_comp_conflicts_rejected.*`. The valid competitive cells therefore use `--time-limit 120` only (the task's fallback). Consequence: competitive cells are **time-budgeted races**, not 200k-conflict-capped single trajectories — flagged † throughout; do not compare their aggregate conflicts/props directly with the 200k-capped rows.
2. **All six intended cells completed** (`DONE`, post-checks not busy); no `BLOCKED-BUSY`, no external-timeout kills, no kissat orphans (`pgrep -x kissat` → none after each kissat cell and at the end). Internal caps: synsat plain & kissat SDP hit exactly 200,000 conflicts (<120 s); synsat competitive SDP hit 120 s; kissat & synsat-competitive schooltt solved **below** their caps (119,919 kissat conflicts; 428,260 winning-lane conflicts under a 120 s race).
3. **WSL precheck caveat:** the runner's WSL loop (`for n in …; do pgrep -x $n; done`) did not expand `$n` under `wsl.exe` (discovered on final recheck: `pgrep: no matching criteria specified`), so that specific check was ineffective as coded. Mitigations actually in evidence: Windows-side pre/post checks (the side synsat.exe runs on) functioned and were empty for every cell; literal `pgrep -x kissat` post-cell and final checks were clean; all solver cells self-terminated via their internal caps. Residual risk: an undetected *other* WSL process during a synsat cell cannot be fully excluded from these logs, though no evidence of contention was observed.
4. **Binary stamp discrepancy:** embedded `--version` git `1b514e6…` ≠ repo HEAD `ea728f1…` (parent→HEAD, see §1). No rebuild was performed per instructions.
5. **Kissat learned-average size is genuinely not emitted** by this binary's `-s -v` statistics (METRIC filtering, §3) — reported as n/a rather than estimated. Kissat search-only propagations likewise not separable from emitted output; only bounded (≤ total `propagations`).
6. **100-conflict probes** (synsat/kissat on SDP, <0.4 s each) were run solely to learn stat field names/mapping and are **not** timing cells; they are not in the table. (They already hinted at the mapping trap: kissat at 100 conflicts shows 3,366,499 total propagations — preprocessing-dominated — vs synsat 318,098 search propagations.)
7. Machine/timing note: single sequential run per cell on a quiet machine per prechecks; no repetitions/medians were taken (diagnostic run as specified), so wall/props-per-sec carry single-run noise (expected small relative to the 1.4–2.5× effects above, except possibly competitive race wall).

## 8. Bottom line

- SDP: nobody solves in-budget; synsat's ~4.3k props/conflict is **not** kissat's cost (kissat: 1,750.7 counted, ≤ that search-only) — a ~2.5× synsat-specific propagation-per-conflict cost at equal conflicts, despite synsat's higher counted props/sec (1.51×). Kissat's 69% variable elimination vs synsat-plain `inprocess=off` is the leading observed structural difference; learned-size causality unresolved (kissat size not emitted).
- schooltt: kissat solves in 15.3 s / 119,919 conflicts; synsat plain fails at cap; synsat competitive solves only via a parallel lane at 111.2 s / 428,260 lane-conflicts. The decisive anatomy is decisions/conflict (577 / 422 vs 51.5) and huge synsat learned clauses (≈175 after-min), not propagation throughput (synsat 1.41× kissat props/s).
- Perfect-phase test: **not possible with current synsat CLI** (global `--initial-polarity` only). Kissat schooltt model is captured and verified at `C:\Users\Carson\AppData\Local\Temp\opencode\anatcmp\kissat-model-schooltt.txt`; no SDP model exists (UNKNOWN).
