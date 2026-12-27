# synsat library API (0.10.0)

`synsat` ships as a library as well as CLI executables. The consumer-facing
contract is:

- Targets: `synsat::synsat_core`, `synsat::synsat_certificates`, and (only
  when built with `SYNSAT_BUILD_SHARED_C_API=ON`) `synsat::synsat_c_api_shared`.
  Synthesis is merged into `synsat_core`; there is no separate synthesis
  target and no `SYNSAT_BUILD_SYNTHESIS` option.
- Headers installed flat under `include/synsat/`; include them as
  `<synsat/synsat.hpp>`, `<synsat/synsat_c_api.h>`, `<synsat/version.hpp>`, …
- CMake package: `find_package(synsat CONFIG REQUIRED)` (see Quickstart).
- C++20 is required for the C++ headers; the C API header is C11-clean.

Note on executables: the default `synsat.exe` is not built from this
library. It is the native C17 solver in `cfull/` (`SYNSAT_CFULL`
default ON). `synsat_core` is still linked into the checkers,
`synsat_synth` and the tools, and the C++ solver executable is built
from it only when `SYNSAT_CPP_SOLVER=ON` (output name `synsat_cpp`;
the C solver then keeps the name `synsat_cfull`).

## Quickstart

Installed package (`CMAKE_PREFIX_PATH` pointing at the install prefix, or
the package already on the search path):

```cmake
cmake_minimum_required(VERSION 3.20)
project(my_solver LANGUAGES CXX)
find_package(synsat 0.10 CONFIG REQUIRED)
add_executable(my_solver main.cpp)
target_link_libraries(my_solver PRIVATE synsat::synsat_core)
```

```sh
cmake -S . -B build -DCMAKE_PREFIX_PATH=/path/to/synsat-install
cmake --build build
```

FetchContent (no install step; the CLI defaults OFF because synsat is not
the top-level project in this mode, so only the libraries are built):

```cmake
include(FetchContent)
FetchContent_Declare(synsat
  GIT_REPOSITORY <your-synsat-repo-url>
  GIT_TAG v0.10.0)
FetchContent_MakeAvailable(synsat)
target_link_libraries(my_solver PRIVATE synsat::synsat_core)
```

For a local tree without network, use CMake's FetchContent source override
for the declared name upper-cased: with `FetchContent_Declare(synsat …)`,
configure with `-DFETCHCONTENT_SOURCE_DIR_SYNSAT=<path-to-synsat-src>`.
`find_package` against an install prefix is the primary, tested path
(`tests/consumer/`); FetchContent is documented here and was spot-checked
manually against a local source tree, not in CI. In FetchContent (build
tree) mode the headers are also reachable by their bare in-tree names
(`"synsat.hpp"`), as the in-tree examples use; installed packages accept
both `<synsat/synsat.hpp>` and bare spellings.

Examples: `examples/cpp_solver.cpp` (native C++, in-tree
`-DSYNSAT_BUILD_EXAMPLES=ON`), `examples/basic_solve.cpp` /
`examples/incremental.cpp` (C API), and the standalone consumer proof in
`tests/consumer/` (`cpp_solver.cpp`, `c_api.c`, plus one self-containment
TU per installed header).

## Header classification

Every header under `cdcl/`, `certificates/`, `synthesis/`, `bindings/`:

| Header | Tier | Notes |
| --- | --- | --- |
| `cdcl/synsat.hpp` | Public | `synsat::Solver`, `Stats`, policies. Depends on `lrup_proof.hpp`. |
| `bindings/synsat_c_api.h` | Public | C API (28 symbols). C11-clean. |
| `version.hpp` (generated) | Public | `SYNSAT_VERSION_MAJOR/MINOR/PATCH/STRING`; C++ constexprs in C++ mode. |
| `certificates/lrup_proof.hpp` | Public | LRUP step/log types; required by `synsat.hpp`. |
| `certificates/drup_check.hpp` | Public | DRUP/RAT checker, DIMACS reader. |
| `certificates/lrup_check.hpp` | Public | LRUP checker. Depends on `lrup_proof.hpp`. |
| `certificates/lrup_binary.hpp` | Public | Binary LRUP conversion. Depends on `lrup_proof.hpp`. |
| `certificates/cube_certificate.hpp` | Public | Cube-LRUP packages. Depends on `lrup_check.hpp`, `lrup_proof.hpp`. |
| `certificates/farkas.hpp` | Public | Partition-Farkas detector/checker (v1). |
| `certificates/gf2_dep_check.hpp` | Public | GF(2) dependency-certificate checker (Tier-C). |
| `certificates/math_certificate.hpp` | Public | Math-certificate types used by the standalone tool. |
| `cdcl/competitive_search.hpp` | Component | Portfolio lanes; merged into `synsat_core`. Depends on `synsat.hpp`. |
| `cdcl/binary_factor.hpp` | Component | Binary factorization. Depends on `competitive_search.hpp`. |
| `cdcl/cube_search.hpp` | Component | Cube-and-conquer search. Depends on `competitive_search.hpp`, `cube_certificate.hpp`, `synsat.hpp`. |
| `cdcl/xor_gauss.hpp` | Component | XOR/GF(2) detection. Depends on `competitive_search.hpp`, `lrup_proof.hpp`. |
| `cdcl/lp_guide.hpp` | Component | Env-gated LP-guidance prototype (Wave136). |
| `synthesis/synthesis.hpp` | Component | Exact AIG synthesis; merged into `synsat_core`. Depends on `synsat.hpp`. |
| `synthesis/aiger_export.hpp` | Component | AIGER export. Depends on `synthesis.hpp`. |
| `synthesis/complexity_bounds.hpp` | Component | Structural lower bounds. |
| `synthesis/constructive.hpp` | Component | Witness-only constructive search. Depends on `synthesis.hpp`. |
| `synthesis/multi_synthesis.hpp` | Component | Multi-output synthesis. Depends on `synsat.hpp`. |
| `certificates/math_certificate_store.hpp` | Component | Math-certificate store (in `synsat_core`). |
| `cdcl/decompress.hpp` | Internal | gzip input handling; not installed. |
| `cdcl/external_process.hpp` | Internal | Subprocess helper; not installed. |
| `cdcl/formula_id.hpp` | Internal | Verdict provenance hashing; not installed. |
| `cdcl/memory_info.hpp` | Internal | Process memory queries; not installed. |
| `cdcl/progress_output.hpp` | Internal | CLI diagnostics locking; not installed. |
| `cdcl/synsat_internal.hpp` | Internal | "Not part of the public API" (its own banner); not installed. |
| `cdcl/synsat_options.hpp` | Internal | CLI option registry; not installed. |
| `cdcl/temp_file.hpp` | Internal | Exclusive-create temp files; not installed. |
| `cdcl/worker_seed.hpp` | Internal | Worker seeding; not installed. |
| `synthesis/archived_bounds.hpp` | Internal | Generated historical table (`synsat::detail`); not installed. |
| `synthesis/enumerated_bounds4.hpp` | Internal | Generated enumeration table; not installed. |
| `synthesis/enumerated_witnesses.hpp` | Internal | Generated witness table; not installed. |
| `synthesis/supplemental_witnesses.hpp` | Internal | Generated witness table; not installed. |
| `synthesis/synthesis_options.hpp` | Internal | CLI option registry; not installed. |
| `certificates/lrat_isa/lrat_isa_export.h` | Internal | Opt-in verified-checker LLVM export; not installed. |

*Public* = intended consumer API. *Component* = installed because the
implementation is merged into `synsat_core`/`synsat_certificates`
(synthesis and lane headers); usable, but stability is best-effort within a
minor series. *Internal* = not installed; do not include.

Every installed header is self-contained (verified by the per-header TUs in
`tests/consumer/`).

## Trust tiers (library callers)

As it applies to library use (CLI wording:
[`docs/man/synsat.1`](man/synsat.1)):

- A **plain `synsat::Solver` UNSAT with no proof enabled is UNVERIFIED**:
  no checkable certificate against the original clauses was recorded.
  Enable proof recording (`set_proof_enabled(true)` for DRUP, or
  `enable_lrup()` / LRUP writing) to make UNSAT proof-backed, and check
  certificates with `synsat_certificates` (DRUP/LRUP checkers) or the
  standalone checker executables.
- Native at-most-one constraints (`add_native_at_most_one`) are
  **non-proof-only**: they have no explicit input clause for a proof to
  cite. Enabling proof recording afterwards (`set_proof_enabled(true)` or
  `enable_lrup()`) therefore throws `std::logic_error` while a stored
  constraint (two or more distinct variables; a 0/1-variable call stores
  nothing) is present, and `add_native_at_most_one` itself throws when
  DRUP or LRUP recording is already enabled. A rejected enablement
  leaves the solver usable without a proof (no DRUP text, no LRUP
  refutation); it can never produce a proof-backed UNSAT resting on a
  native constraint. For proof runs, add the pairwise CNF expansion
  (`{-a, -b}` for each pair) with `add_clause` instead.
- SAT answers are not certificates; check `model()` against your clauses
  if you need a verified witness (the CLI does this on some paths only).
- Modes that disable or fence off proof recording (competitive/transform
  lanes without a proof request, symmetry breaking, feature/binary
  transforms) produce UNVERIFIED UNSAT by design; see
  [`docs/man/synsat.1`](man/synsat.1) for the CLI wording.
  Bound-conditional claims (archived bounds,
  caller-supplied `--start`) rest on an assumed lower bound, not a proof.

## Thread safety

One thread per `Solver` (C++) / handle (C API) at a time, except
`interrupt()` / `clear_interrupt()` (`synsat_interrupt` /
`synsat_clear_interrupt`), which may run concurrently with a solve on
another thread. Destruction must not race with any other call on the same
object. Distinct solvers/handles may be used concurrently on distinct
threads.

## Stats ABI policy

`SynsatStats` is a fixed array of `uint64_t` counters (114 fields):
the **legacy layout is frozen** (`synsat_get_stats`
always writes exactly 912 bytes at the same offsets; removal no
earlier than 2.0). The C++ `synsat::Stats` has grown append-last to
119 fields (5 diag-only per-phase timers after the frozen prefix);
those fields are exposed only through the sized diag schema, never
through the legacy layout. `synsat_stats_size()` returns
`sizeof(SynsatStats)` for the library actually linked.
`synsat_version()` returns the linked library's version string; do not
free it.

New consumers should use the sized schemas
(`synsat_get_stats_sized(handle, kind, want_schema, out, capacity)`):
`SYNSAT_STATS_KIND_CORE` (header + 18 core counters, 176 B) freezes at
1.x; `SYNSAT_STATS_KIND_DIAG` (header + 58 diag + 38 scratch counters
+ 5 diag-only phase-timer counters, 840 B) may evolve minor-to-minor.
The sized getter returns the
required size, writes never beyond `capacity`, and writes the 4-word
header (`schema_version`, `struct_size`, `field_count`, `reserved0`)
first when capacity allows; check word 0 before reading fields.
Feature-detect via symbol presence plus
`synsat_stats_schema_version(kind)` (0 = unknown/absent), never by
version-string parsing. `--stats-json` carries additive
`"stats_schema":1` (flat legacy emission). Mirror drift is guarded by
`tools/check_stats_mirrors.py`.

## C API notes: cores, LRUP, empty clauses

Additive on top of the 25-symbol API (28 symbols total, no `Stats`
change): `synsat_copy_core` returns `Solver::assumption_core()` after
the last solve (subset of that call's assumptions responsible for an
UNSAT verdict; empty after SAT/UNKNOWN/no-assumption solves);
`synsat_enable_lrup` (before adding any clause; choose DRUP or LRUP)
plus `synsat_copy_lrup_proof` return the text LRUP refutation of the
last UNSAT solve without consuming it (the non-consuming equivalent of
`take_lrup_refutation()`).

WARNING -- empty clauses differ by entry point (intentional):
`synsat_add_clause` with no literals is a clean no-op returning 0 and
leaves the handle fully usable, while an empty clause parsed from
DIMACS input (`synsat_load_dimacs*`) makes the solver UNSAT. See the
contract block in `bindings/synsat_c_api.h`.

## Stability tiers inside `synsat.hpp`

Core solving (`add_clause`, `solve`, `model`, `stats`, limits, proof/LRUP
recording and readers, the main policy setters) is the stable surface
within a major version. Setters documented in the header as scratch,
env-gated A/B hooks, or prototypes (e.g. decision census
(`set_decision_census`), SOB arms (`set_sob_arm`,
`mark_sob_extra_structural`), stall-triggered inprocessing
(`set_stall_inprocess`), cold-restart seeding details, clause
export/exchange (`set_clause_export*`, `set_clause_exchange`,
`import_clause`), and mode-variant tuning (`set_mode_variant`,
`set_first_mode_phase_conflicts`, `set_rephase_kissat`)) are
**experimental and not promised**: they may change or disappear in a minor
release. Component-tier headers carry the same caveat.
