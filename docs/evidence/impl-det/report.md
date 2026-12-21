# Detector prologue fix (P1 debate #1) — implementation report

Scratch: `%LOCALAPPDATA%\Temp\opencode\impl-det\src` (clone of
`C:\Users\Carson\Downloads\synsat`, HEAD `5461470`, `--no-hardlinks`).
Real repo untouched (verified: `git status` clean there after all work).
Patch: `%LOCALAPPDATA%\Temp\opencode\impl-det\det.patch`
(staged-but-uncommitted in scratch; `git apply --check` against the real
repo at HEAD passes, exit 0).

Build: VS2026 bundled CMake/Ninja under vcvars64 via `.\build.ps1`
(scratch-local `build-impldet`, Ninja Release, IPO on).

## Problem (recap)

`competitive_search()` ran all synchronous detector stages (xor-gauss,
feature-transform, binary-factor, specialize) on the calling thread
*before* launching any race lane. On easy instances the baseline
trajectory paid the full detector latency as dead time
(sembuster_7500: plain 0.73 s vs competitive 20.5 s pre-fix on this
machine, detector_seconds 18.5 s), and with no time limit the detector
deadline is `time_point::max()`, so the tax was unbounded.

## Design (chosen structure)

Simpler-correct hybrid of E (delay non-baseline lanes) and D (detectors
overlap): **baseline lanes launch before the detectors; detectors run
concurrently on the calling thread and are cooperatively cancelled on a
baseline win; specialist lanes launch after the detectors finish** (the
earliest point their admission decision can be made — no artificial
1.5 s hold, so fast specialists are not delayed).

Changes, by file:

### `cdcl/competitive_search.cpp` (main change)

- The whole race scaffolding is hoisted above the detector stages
  (mechanical block move, verified by a line-multiset audit: every
  removed HEAD line is one of the intended gate/call/comment edits):
  thread-budget computation, admission mutex/CV/queue, all lane
  `Solver` declarations, `stop_all()`, the deadline watchdog (now
  started *before* the detectors), seqbest/default-clone/original
  configuration, race result state (`winner`/`error`/`collected_lanes`/
  `lane_aggregate`), and the `launch()` lambda.
- Immediately after the scaffolding (still after validation and the
  router fingerprint, whose exceptions therefore still precede any
  worker), in race mode only (`cascade || sharing_portfolio`):
  `launch("seqbest-cdcl", …)` and `launch("default-clone", …)` — the
  original slots 1–2, reserved synchronously on the calling thread
  exactly as before — plus one observability line:
  `c baseline_lanes_started seqbest-cdcl default-clone elapsed=<s>`.
- Detector stages otherwise unchanged in order and gating, except:
  - each stage gate also requires `!stop` (skip remaining detectors
    once a baseline lane has won / deadline fired / lane errored);
  - each detector receives `&stop` as a cooperative cancel flag;
  - xor-gauss and specialize early returns now `stop_all()` +
    `join_workers()` before returning and let an already-decided
    baseline verdict take precedence (sequential mode: no workers
    exist, no-op — the sequential specialist returns for
    feature/binary are only reachable when no race was launched, so
    they are untouched).
- A small `RaceUnwindGuard` (RAII, fires only when
  `std::uncaught_exceptions() > 0`) stops and joins baseline workers if
  a detector stage throws (e.g. bad_alloc) — previously impossible
  since no workers existed during detectors; without it, jthread
  destructors would block joining an uninterrupted solve.
- The later launch block keeps its exact order minus the two baseline
  launches (comment added); a stray deletion of
  `if (binary_factor_ready) {` during the scripted move was caught by
  the compiler/brace audit and restored.
- `c detector_seconds …` is still emitted at the same logical point
  with the same format (value: entry → detector-stages-complete; in
  race mode the baseline now overlaps that window, and a baseline win
  cancels the rest, so it is no longer pure prologue tax).

### Cooperative cancel in the detectors (DET-HARD preserved)

The by-value `deadline` parameter cannot be moved after a call starts,
so cancellation rides the *existing* wave-47/48 in-loop deadline checks
as an additional predicate — bail behaviour is literally identical
(partial results discarded):

- `cdcl/xor_gauss.hpp/.cpp`: internal `DetectorDeadline` alias becomes
  a small struct `{time_point at; const atomic<bool>* cancel;}` with an
  implicit `time_point` constructor (all 4 internal signatures and
  every `detector_past_deadline()` bail site are unchanged);
  `analyze_xor_gauss` / `analyze_feature_transform` gain a trailing
  `const std::atomic<bool>* cancel = nullptr` (source-compatible for
  all existing callers in main/tests, verified by grep).
- `cdcl/binary_factor.hpp/.cpp`: same trailing parameter; the
  `past_deadline()` lambda also checks the flag, so a cancel bail sets
  `deadline_exceeded` and discards the partial transform exactly like
  a DET-HARD deadline bail (hence no binary-factor admission log line
  on cancel — same as on deadline bail today).
- `specialize()` / `xor_gauss_specialist()` (local to
  competitive_search.cpp): same treatment.

Detector budget/deadline semantics are otherwise untouched: finite
limits still cap detectors at
`min(0.5·limit, limit−reserve, 2.0s)` with hard in-loop bails; the
unlimited case is now bounded in practice by baseline-win cancellation
plus each detector's internal visit budgets.

### `CMakeLists.txt` + `tests/detector_prologue.cmake` (new test)

Deterministic regression test (no wall-clock): both
`c baseline_lanes_started` and `c detector_seconds` are emitted by the
calling thread in program order, so their stderr order is timing-proof.
The test asserts, for `--competitive` on a tiny SAT instance: verdict
SAT and baseline-marker index < detector_seconds index; for sequential
`--specialists`: no baseline marker, detector_seconds still recorded;
and tiny UNSAT via the 2-SAT detector early return with baseline
workers live (exercises stop+join, no hang).

## Preserved invariants (checklist)

- Detector budget/deadline (DET-HARD): unchanged formula, unchanged
  in-loop bail semantics; cancel reuses the same bail paths.
- Admission logging: binary-factor admission line unchanged (emitted
  on completed detection, gate `%` and aux≥100 rule untouched);
  satsuma small-formula gate log unchanged.
- Binary-factor gate: untouched.
- Proof discard logic: untouched in main.cpp; fence (`certified` /
  proof-requested) path verified by smoke (`--competitive --certified`
  tiny UNSAT correct, detectors fenced, baseline still races).
- Lane stats: launch wrapper, `collected_lanes`, aggregate-on-UNKNOWN
  untouched; existing wave-45 test (binary-factor lane work on UNKNOWN
  with `max_threads=3`) passes.

## Thread budget

Lane admission is unchanged: `launch()` reserves tickets synchronously
on the calling thread in launch order; seqbest/default-clone still
hold slots 1–2; at most `competitive.max_threads` lane threads solve
at once. One documented deviation in *peak runnable threads*: during
the detector window the calling thread runs detectors concurrently
with up to `thread_budget` admitted lanes (today the calling thread
ran detectors alone before any lane existed). This mirrors the
existing accounting for `solve_bounded()` timer threads and the
watchdog thread, which are also not counted. Strict
`max_threads=1` total-concurrency would be incompatible with
"baseline + detectors concurrent" by construction (it needs ≥2
runnable threads); smoke with `--competitive-threads 1` still behaves
correctly (seqbest admitted, clone queued, detectors cancelled on
win).

## Thread-safety argument

- `cnf` is `const&` and never mutated during the search; detectors and
  baseline lanes now read it concurrently (lanes already read it
  concurrently with each other).
- Single-writer objects: detector result objects,
  `feature_transform`/`binary_factor` ready flags, and router values
  are written only by the calling thread; specialist lane lambdas read
  them only after `launch()` creates the worker thread
  (creation synchronizes-with worker start).
- `winner`/`error` writes stay under the race mutex (unchanged launch
  wrapper); the calling thread reads `winner` only under that mutex
  (early-return precedence checks) or after joining workers
  (happens-after). `collected_lanes`/`lane_aggregate` remain
  mutex-guarded and are untouched.
- `stop` is `std::atomic<bool>` (relaxed loads in detectors at the
  existing ≤1024-unit check cadence); `stop_all()` behaviour and lock
  order (race mutex → admission mutex) unchanged; detector thread
  holds no locks while polling.
- Non-baseline `Solver` objects are configured on the calling thread
  while baseline workers solve on *their own* Solver objects — no
  shared Solver state. `Solver::interrupt()` from worker/watchdog
  threads is the pre-existing mechanism, unchanged.
- Destruction order on every return path: workers (joined explicitly
  or by jthread dtor) are destroyed before the watchdog (declared
  earlier), whose destructor halts/joins its thread; the unwind guard
  (declared after workers) runs first during unwinding. Early
  detector returns explicitly stop+join before returning.

Residual races/cancellation risks:

- Cancel latency is bounded by one detector check interval (≤1024
  clauses/units, 64 windows for xor) plus the pre-existing binary-factor
  teardown residual documented at DET-HARD (hash-map teardown
  proportional to built nodes). No new unbounded path is introduced;
  on an already-decided race the detectors are pure waste CPU until
  their next check, then discarded.
- Memory-bandwidth contention: the detector thread (especially
  binary-factor adjacency building) competes with baseline lanes
  during the overlap window. This is the accepted E/D trade-off
  (overlap can slow the baseline); see sembuster numbers below.
- If a baseline lane errors (exception), `stop` is set, detectors bail,
  remaining lanes abort at admission, and the existing
  rethrow-if-no-winner logic applies (unchanged).
- Watchdog now also fires during detectors (deadline path): it sets
  `stop`, detectors bail via cancel; sequential specialist solves
  remain bounded by `solve_bounded()`'s own timer as before.

## Test / smoke evidence (this machine, scratch binary)

Full CTest: **20/20 pass** (the original 19 plus the new
`test_detector_prologue`), 14.1 s, zero compiler warnings.
`test_incremental_solver` (incl. wave-45 lane-stats test),
`test_solver_cli` (incl. competitive proof discard), `test_binary_factor`,
`test_feature_transform`, `test_xor_gauss_proof` all pass.

sembuster_7500 (`tools/frozen30/…sembuster_7500….cnf.xz`, decompressed
117 MB, 6.26M clauses), median of 3 runs:

| run | before | after |
|---|---|---|
| plain | 0.72 s | 0.72 s (unchanged binary path) |
| `--competitive` (no limit) | 20.49 s, detector_seconds 18.48 | **1.37 s**, detector_seconds 0.62, `baseline_lanes_started elapsed=0.018` |
| `--competitive --time-limit 60` | 4.66 s, detector_seconds 2.71 | **1.37 s** |

i.e. competitive wall 20.5 s → 1.4 s (≪ the 23.7 s reference), ratio to
plain ≈1.8× on this instance (target ideal was ≤1.5×; see attribution
below). sembuster_4200: plain 0.88 s vs competitive 1.29 s (1.47×).

Attribution for the residual sembuster_7500 gap (ablations, median of
3): `--competitive-threads 1` → 1.32 s, `threads 2` → 1.32 s, default
(hardware) → 1.37 s. So the second baseline lane's clause copy is
*not* the driver; the remaining ~0.6 s over plain is competitive-mode
CNF materialization (vector-of-vectors + per-lane clause copies,
pre-existing) plus detector memory-bandwidth contention during the
~0.6 s overlap before cancellation. The no-harm gate (median ≤1.05×
for <10 s-plain instances) is a portfolio-level measurement for the
coordinator to run; single-instance smokes here cannot establish it,
and small-instance overhead is ~0 (tiny smokes below are at timer
resolution, detector_seconds ≈ 0.0002 s).

Other smokes (scratch binary, all verdicts correct):

- tiny SAT: plain SAT, competitive SAT, `c detector_seconds` recorded
  under `--stats` (and baseline marker precedes it).
- tiny UNSAT (contradictory units): plain UNSAT, competitive UNSAT;
  `--competitive --certified` UNSAT (fenced path, detector_seconds
  recorded).
- php65 `--competitive --stats`: UNSAT won by the binary-factor
  specialist lane (admission line `aux=5 … admitted=1 gate=5`
  preserved, `c search_method binary-factor`).
- sembuster_7500 `--competitive --time-limit 1`: `s UNKNOWN`
  (detector budget 0 → detectors skipped, watchdog bounds the race);
  `--time-limit 3 --stats`: SAT in 1.38 s, detector_seconds 0.62.

## Risks / open items for the coordinator

1. Median no-harm gate (≤1.05× on <10 s-plain instances) not measured
   here — needs the frozen30/easy-set median run on a quiet machine.
   Expected risk concentrated in huge-CNF easy instances where
   detector memory traffic contends with the baseline (sembuster
   class, ~1.5–1.8× single-point); if the gate set includes such
   instances at weight, consider a short detector-start grace
   (letting the baseline run alone for the first ~1.5 s, i.e. E's
   literal hold) as a follow-up — trivially layered on this change by
   delaying the detector stages, at the cost of delaying fast
   specialists on hard instances.
2. Peak runnable threads = lane budget + calling (detector) thread
   during the detector window (documented above). If a future harness
   enforces a hard thread cap externally, this +1 can oversubscribe
   by one thread for ≤ detector-cancellation latency.
3. The new CTest entry makes the suite 20 tests (was 19); integration
   should expect `20/20`.
4. `detector_seconds` semantics in race mode now include overlap with
   a running baseline (value ≈ time until detectors finish or are
   cancelled). Format unchanged; interpretation note added in-code.
   Downstream log parsers that treat it as pure pre-race tax will see
   smaller values on easy instances — that is the fix working.
