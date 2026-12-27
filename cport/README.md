# cport — C17 port of the v2 `Solver::propagate` hot core

Integrated (c-integration-run): `propagate.c` is compiled into
`synsat_core` by the root CMake build (C17, MSVC `/std:c17` or clang-cl),
and `Solver::propagate()` is a thin wrapper that hands the C core a
per-call view of solver-owned storage (see `cdcl/synsat.cpp`). The old
C++ v2 prototype was backed up to
`solver-audit-out/v2-cpp-prototype.patch` and reverted before this
integration. No promotion claim is made here (moratorium/G3).

## Files

| File | Contents |
|---|---|
| `propagate.h` | Layout types: `CpWatcher` (`uint32_t ref; int32_t blocker;`, 8 B), `CpBinaryImplication` (`implied`, `reason`, 8 B), `CpWatchSegment` (12 B), `CpWatchLists` (two segments, 24 B, asserted), clause arena `[id, size, scan_pos, uses]` headers + literals, middle-indexed `int8_t` values, subset stats counters. |
| `propagate.c` | `cp_propagate()` mirroring prototype `cdcl/synsat.cpp:1927-2217`: two-stage prefetch (directory 8 ahead, segment data 3 ahead), binary scan, long watcher scan with blocker-hit fast path (incl. redundant self-store skip), satisfied-other retention, circular scan from `header[2]` with the `+1` qualifier rule, watcher relocation append with segment growth/rebase, keep-satisfied-watch path (`keep_satisfied_watch`, the C++ `vmtf_` flag), conflict return with tail preservation, local counters flushed on every exit (`watcher_clause_fetches = watcher_visits - blocker_hits`, `reason_uses = propagations`). Offset-based `cp_append_binary_implication` / `cp_append_watcher` growth mirrors the C++ flat pools. |
| `test_propagate.c` | Oracle scenarios SS1–SS7 from `solver-audit-out/cport-oracle-expectations.md` (8 functions incl. 6a/6b; 437 checks). Written by the `c-port-tests` worker; sole owner of this file. |
| `test_extra.c` | Extra scenarios outside the oracle 7: keep-satisfied-watch, both stale-entry branches, relocation into a full segment (growth + rebase mid-scan), binary segment growth order (160 checks). |

Integrated scope: native at-most-one (flattened CSR in the view, reason
via callback), interrupt polling (1024-countdown, AMO visited counter,
4096-entry poll_at cursors), and tiered-LBD refresh (callback instead of
the header use count) are ported with HEAD's exact return/counter
semantics. Allocation growth goes through reserve callbacks into the
owner's vectors when set (standalone tests: realloc). `CP_OOM` is fatal
(the C++ wrapper throws `std::bad_alloc` after syncing; the solver must
not be resumed) and `CP_CONFIG` is a loud misconfiguration error. The
vivify `ignored_ref` check is kept. Scalar blocker-x4 (toggle
`CP_BLOCKER_X4`, CMake `SYNSAT_CP_BLOCKER_X4`) and the watched-selection
ablation (toggle `CP_BRANCHLESS_WATCHED`, CMake
`SYNSAT_CP_BRANCHLESS_WATCHED`, default both-loads branchless) are
observably identical to the scalar paths. Extra integration scenarios
live in `test_integration.c`.

Counter contract (per `propagate()` call, flushed locals):
`binary_visits` = full scan size, or conflict index + 1;
`watcher_visits` = list size on normal completion, consumed prefix
(`read - begin`) on conflict; `long_clause_literal_scans` = rejected
false literals examined + 1 iff a qualifier (`value >= 0`) was found;
`header[2]` = qualifier index `k` when found, else
`scan_start + 1` circular to 2; clamped to 2 when `< 2` or `>= n`
before scanning; unchanged on blocker-hit / satisfied-other / stale.

## Build and run (C17)

Run under the VS2026 `vcvars64` environment (import it exactly as
`build.ps1` `Import-VcVars64` does), from the worktree root.

Primary proof — clang-cl 23.1.7
(`C:\Users\Carson\AppData\Local\Temp\opencode\llvmdl\clang+llvm-23.1.7-x86_64-pc-windows-msvc\bin\clang-cl.exe`,
LLVM 23.1.7, 275,136,225 B archive, SHA256
`525654af41500b4ead89a02f1657d23fc1351ffb3950a936155fd19bf77c5322`;
details in `solver-audit-out/cport-toolchain.md`):

```
clang-cl /std:c17 -O2 -Wall -Wextra /Fe:cport\test_propagate.exe cport\propagate.c cport\test_propagate.c
cport\test_propagate.exe
clang-cl /std:c17 -O2 -Wall -Wextra /Fe:cport\test_extra.exe cport\propagate.c cport\test_extra.c
cport\test_extra.exe
```

Second build — MSVC 19.52.37032 (`cl` via vcvars64):

```
cl /std:c17 /O2 /W4 /WX /Fe:cport\test_propagate.exe cport\propagate.c cport\test_propagate.c
cl /std:c17 /O2 /W4 /WX /Fe:cport\test_extra.exe cport\propagate.c cport\test_extra.c
```

Results on this machine (Ryzen 9 5900X host, 2026-12-23):

- MSVC: both builds exit 0, zero warnings under `/W4 /WX`;
  `test_propagate`: 8 scenarios, 437 checks, 0 failed;
  `test_extra`: 160 checks, 0 failed.
- clang-cl `-Wall -Wextra`: both builds exit 0, all tests pass.
  Remaining warnings are documented lint classes only: clang 23's
  pre-standard compat lint fires on each `_Static_assert` line even
  under `/std:c17` (4 per translation unit in `propagate.h`), and the
  concurrent `test_propagate.c` adds the raw-pointer idiom lints.
  Inherent-class lints (unsafe buffer usage on the signed-literal
  indexed values, declaration-after-statement which is standard C17,
  struct padding on the cold solver state) are suppressed in
  `propagate.c`/`propagate.h`/`test_extra.c` behind
  `#if defined(__clang__)` diagnostic pragmas with justification
  comments; MSVC ignores them. Note MSVC `/std:c17` rejects
  `<stdatomic.h>`/`_Atomic` on this toolchain (toolchain study);
  this port uses no atomics and builds on both compilers.

## Failure log (every failure hit and its fix)

1. **Zig download (original brief) — stopped and deleted per owner
   correction.** Started `Invoke-WebRequest` of
   `https://ziglang.org/download/0.15.1/zig-x86_64-windows-0.15.1.zip`
   to `C:\Users\Carson\AppData\Local\Temp\opencode\zigdl\zig.zip`
   (incomplete, 0 bytes, locked by the download process when the stop
   order arrived). Fix: killed the download process tree, deleted
   `C:\Users\Carson\AppData\Local\Temp\opencode\zigdl` recursively,
   verified `Test-Path` = False. Zig was never installed, run, or
   used for any build; no version/hash exists to report.
2. **First MSVC build invocation failed on shell quoting**
   (`'C:\Program' is not recognized...`) when calling `vcvars64.bat`
   through `cmd.exe` from PowerShell. Fix: import the vcvars64
   environment in PowerShell (same method as `build.ps1`
   `Import-VcVars64`), then invoke `cl`/`clang-cl` directly. All
   later builds used this form.
3. **Early self-authored harness: 5 failing checks, all traced to
   wrong expectations, port correct.** (a) Blocker-hit scenario
   enqueued `2, 1` (both true) expecting 2 hits — oracle logic scans
   the list of the assigned literal, so no watcher is visited;
   corrected to enqueue `2, -1` (1 hit, fetches 0). (b) Relocation
   swap indices were mis-traced as `[4,2,1,3,5]`; oracle swap of
   positions 0 and 3 gives `[4,2,3,1,5]`; expectation fixed.
   (c) Exhaustion-conflict scenario expected the conflict on the
   `-1` watch with `queue_head=2`; the `-2` watch is processed first
   and conflicts there with `queue_head=0`; expectation fixed. The
   C++ code was treated as oracle in each re-trace; no port change
   resulted. (This early harness was subsequently superseded in
   `test_propagate.c` by the `c-port-tests` oracle harness — see 4 —
   and the corrected extra scenarios live in `test_extra.c`.)
4. **Concurrent overwrite of `test_propagate.c`.** While adding
   oracle scenarios to my own harness, the `c-port-tests` worker
   (sole owner of that file by its brief) replaced it with the
   SS1–SS7 oracle harness adapted to this API; one of my edits then
   failed to match. Fix: kept their harness untouched as
   `test_propagate.c`, moved my additional scenarios (keep-satisfied,
   stale, growth/rebase) to the new `test_extra.c`. No edits to
   `test_propagate.c` after that point.
5. **clang-cl warning flood under `-Wall -Wextra`** (102 warnings in
   `propagate.c` alone: unsafe-buffer-usage on every raw-pointer
   access of the oracle idiom, declaration-after-statement,
   `-Wpadded` on `CpSolver`, plus the compat lint above). Fix:
   guarded clang diagnostic pragmas for the inherent classes in my
   files (see Builds); the `_Static_assert` compat lint is left
   visible and documented (exit 0). MSVC `/W4 /WX` was and remains
   warning-free.
6. **Integration build failures (fixed iteratively, final state
   46/46 CTest on both MSVC and clang-cl).** (a) `CpSolver` callback
   fields referenced the enclosing typedef before it was named:
   forward-declared `typedef struct CpSolver CpSolver;` with a named
   struct. (b) MSVC C++ rejected `_Static_assert` when `synsat.cpp`
   included this header: `CP_STATIC_ASSERT` shim (C++ `static_assert`).
   (c) C++ mangling of `cp_propagate`: declarations wrapped in
   `extern "C"`. (d) Layout `static_assert`s in an anonymous namespace
   could not name `Solver`'s private types: moved into
   `Solver::propagate()`. (e) Callback signatures took `void*` view:
   now name `::CpSolver*` exactly (forward-declared in `synsat.hpp`),
   no function-pointer casts. (f) Integration-test traces for the
   poll-boundary/blocker-lane scenarios were wrong (the blockers'
   own assignments never scan the falsified-literal list); corrected
   expectations to the traced HEAD semantics, port unchanged.
