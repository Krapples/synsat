# synsat library API (0.10.0)

`synsat` ships as a library as well as CLI executables. The
consumer-facing contract (13A4 export set; this replaces the former
`synsat::synsat_core` / `synsat::synsat_certificates` targets, a
breaking change within 0.x):

| Target | Replaces | Notes |
| --- | --- | --- |
| `synsat::cfull_lib` | solver half of `synsat_core` | C17 solver core (PUBLIC Threads, LibLZMA iff XZ, `m` non-MSVC). |
| `synsat::cfcert_lib` | `synsat_certificates` | Proof checkers / certificate types; PUBLIC-links `cfull_lib`. |
| `synsat::synth_c_lib` | synthesis half of `synsat_core` | Synthesis + math store; PUBLIC-links `cfull_lib`. |
| `synsat::synsat_c_api` | C-API symbols formerly in `synsat_core` | Static C API (`bindings/synsat_c_api.c`, 30 symbols); PUBLIC `cfull_lib`, PUBLIC `SYNSAT_STATIC`. |
| `synsat::synsat_c_api_shared` | unchanged | Opt-in shared C API library (`SYNSAT_BUILD_SHARED_C_API=ON`), name preserved for Python/ctypes. |

- Headers installed flat under `include/synsat/`; include them as
  `<synsat/synsat_c_api.h>`, `<synsat/version.h>`, `<synsat/cf_solver.h>`, …
- CMake package: `find_package(synsat CONFIG REQUIRED)` (see Quickstart).
- The build is C-only: C11 for the C API header, C17 for the
  component (`cf_*.h` / `cs_*.h`) headers.

**Co-link restriction:** do not link `cfcert_lib` and `synth_c_lib`
into one consumer executable (their objects overlap: duplicate
`cf_lrup`/`cf_drup`/`cf_math`/`cf_tempfile` translation units). Each
consumer executable links one primary library — `synsat` = cfull
only, checkers = cfcert only, `synsat_synth` = synth + cfull,
C-API consumer = `synsat_c_api` — which is safe via archive member
selection. The standalone consumer in `tests/consumer/` follows
this shape by construction (its header-self-containment OBJECT
library links all three only for include directories and pulls no
symbols).

Note on executables: the default `synsat.exe` is the native C17
solver in `cfull/` from `cfull_lib`. There is no C++ solver and no
separate opt-in solver switch; library-only builds use
`-DSYNSAT_BUILD_CLI=OFF`.

## Quickstart

Installed package (`CMAKE_PREFIX_PATH` pointing at the install prefix, or
the package already on the search path), C11 against the stable C API:

```cmake
cmake_minimum_required(VERSION 3.20)
project(my_solver LANGUAGES C)
find_package(synsat 0.10 CONFIG REQUIRED)
add_executable(my_solver main.c)
set_target_properties(my_solver PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_link_libraries(my_solver PRIVATE synsat::synsat_c_api)
```

```sh
cmake -S . -B build -DCMAKE_PREFIX_PATH=/path/to/synsat-install
cmake --build build
```

For the component-tier C solver API instead, link
`synsat::cfull_lib` (C17) and include `<synsat/cf_solver.h>`; see
`tests/consumer/cf_solver.c`.

FetchContent (no install step; the CLI defaults OFF because synsat is not
the top-level project in this mode, so only the libraries are built):

```cmake
include(FetchContent)
FetchContent_Declare(synsat
  GIT_REPOSITORY <your-synsat-repo-url>
  GIT_TAG v0.10.0)
FetchContent_MakeAvailable(synsat)
target_link_libraries(my_solver PRIVATE synsat::synsat_c_api)
```

For a local tree without network, use CMake's FetchContent source override
for the declared name upper-cased: with `FetchContent_Declare(synsat …)`,
configure with `-DFETCHCONTENT_SOURCE_DIR_SYNSAT=<path-to-synsat-src>`.
`find_package` against an install prefix is the primary, tested path
(`tests/consumer/`); FetchContent is documented here and was spot-checked
manually against a local source tree, not in CI. In FetchContent (build
tree) mode the headers are also reachable by their bare in-tree names
(`"cf_solver.h"`), as the in-tree code uses; installed packages accept
both `<synsat/cf_solver.h>` and bare spellings.

The standalone consumer proof in `tests/consumer/` (`cf_solver.c`,
`c_api.c`, plus one self-containment TU per installed header) is the
tested installed-package shape.

## Header classification

Every header under `bindings/`, `cfull/`, `cfcert/`, `csynth/`:

| Header | Tier | Notes |
| --- | --- | --- |
| `bindings/synsat_c_api.h` | Public | C API (30 symbols). C11-clean. |
| `version.h` (generated) | Public | `SYNSAT_VERSION_MAJOR/MINOR/PATCH/STRING` macros only. |
| `cfull/cf_allocator.h` | Component | Allocator function pointers (`cfp_*`); in `cfull_lib`. |
| `cfull/cf_binary_factor.h` | Component | Binary factorization. |
| `cfull/cf_competitive.h` | Component | Portfolio lanes. |
| `cfull/cf_cube_search.h` | Component | Cube-and-conquer search. |
| `cfull/cf_decompress.h` | Component | gzip / padded input handling. |
| `cfull/cf_dimacs.h` | Component | DIMACS parsing. |
| `cfull/cf_external.h` | Component | External-helper process handling. |
| `cfull/cf_feature_transform.h` | Component | Feature transforms. |
| `cfull/cf_inprocess.h` | Component | Inprocessing lanes. |
| `cfull/cf_kissat_wrapper.h` | Component | Kissat helper / vendored-IPASIR wrapper. |
| `cfull/cf_lp_guide.h` | Component | Env-gated LP-guidance prototype. |
| `cfull/cf_memory_info.h` | Component | Memory-limit probing. |
| `cfull/cf_mt64.h` | Component | MT19937-64 RNG. |
| `cfull/cf_options.h` | Component | `CfOptions` / solver configuration. |
| `cfull/cf_propagate.h` | Component | Propagation hot-core types. |
| `cfull/cf_registry.h` | Component | CLI option registry. |
| `cfull/cf_sha256.h` | Component | SHA-256. |
| `cfull/cf_solver.h` | Component | `CfSolver` owned-state solver API (`cf_new`/`cf_add_clause`/`cf_solve`/…). |
| `cfull/cf_stats.h` | Component | `CfStats` counters (119 fields). |
| `cfull/cf_symmetry.h` | Component | Symmetry breaking. |
| `cfull/cf_tempfile.h` | Component | Exclusive-create temp files. |
| `cfull/cf_thread.h` | Component | Thread shim. |
| `cfull/cf_vec.h` | Component | Typed vectors + `cf_grow_bytes`. |
| `cfull/cf_xor_gauss.h` | Component | XOR/GF(2) detection. |
| `cfcert/cf_check_proof.h` | Component | `--check-proof` dispatch. |
| `cfcert/cf_cnf.h` | Component | In-memory CNF for checkers. |
| `cfcert/cf_cube.h` | Component | Cube-LRUP packages. |
| `cfcert/cf_drup.h` | Component | DRUP/RAT checker. |
| `cfcert/cf_farkas.h` | Component | Partition-Farkas detector/checker. |
| `cfcert/cf_gf2dep.h` | Component | GF(2) dependency-certificate checker. |
| `cfcert/cf_lrat_glue.h` | Component | LRAT (verified checker) glue declarations. |
| `cfcert/cf_lrup.h` | Component | LRUP checker. |
| `cfcert/cf_lrup_binary.h` | Component | Binary LRUP conversion. |
| `cfcert/cf_lrup_log.h` | Component | Chunked LRUP log (producer side). |
| `cfcert/cf_math.h` | Component | Math-certificate types/checker. |
| `cfcert/cf_util.h` | Component | Checker utilities. |
| `csynth/cs_aiger.h` | Component | AIGER export. |
| `csynth/cs_bounds.h` | Component | Structural lower bounds. |
| `csynth/cs_constructive.h` | Component | Constructive synthesis. |
| `csynth/cs_math_store.h` | Component | Math-certificate store (in `synth_c_lib`). |
| `csynth/cs_multi.h` | Component | Multi-output synthesis. |
| `csynth/cs_synth.h` | Component | Synthesis front end. |
| `csynth/cs_synthesis.h` | Component | Exact synthesis search. |
| `csynth/cs_data.h` | Internal | Generated data tables; not installed. |
| `cfcert/lrat_isa/lrat_isa_export.h` | Internal | Opt-in verified-checker LLVM export; not installed. |

*Public* = intended consumer API. *Component* = installed because
the implementation is split across `cfull_lib` / `cfcert_lib` /
`synth_c_lib` (+ `synsat_c_api` over `cfull_lib`); usable, but
stability is best-effort within a minor series. *Internal* = not
installed; do not include.

Every installed header is self-contained (verified by the per-header
TUs in `tests/consumer/`).

## Trust tiers (library callers)

As it applies to library use (CLI wording:
[`docs/man/synsat.1`](man/synsat.1)):

- A **plain UNSAT with no proof enabled is UNVERIFIED**: no checkable
  certificate against the original clauses was recorded. Enable
  proof recording (`cf_set_proof_enabled` / `synsat_set_proof_enabled`
  for DRUP, or `cf_enable_lrup` / `synsat_enable_lrup` for LRUP
  writing) to make UNSAT proof-backed, and check certificates with
  the `cfcert_lib` checkers or the standalone checker executables.
- SAT answers are not certificates; check the model against your
  clauses if you need a verified witness (the CLI does this on some
  paths only).
- Modes that disable or fence off proof recording (competitive/
  transform lanes without a proof request, symmetry breaking,
  feature/binary transforms) produce UNVERIFIED UNSAT by design; see
  [`docs/man/synsat.1`](man/synsat.1) for the CLI wording.
  Bound-conditional claims (archived bounds, caller-supplied
  `--start`) rest on an assumed lower bound, not a proof.
- Native at-most-one constraints are not offered (the former C++
  library API was dropped with the C++ tree); use a pairwise CNF
  expansion instead.

## Opt-in CLI profiles (not library defaults)

The competition-grade profile `synsat --inprocess --substitute <cnf>`
and the large-ID direct admission flag
`synsat --large-id-engine ABS_PATH <cnf>` are **opt-in CLI features**.
Neither changes the library API, the default solver trajectory, the
C/Python API stats layout, or the proof/trust-tier contract. In
particular, `--inprocess --substitute` only requests existing
`CfOptions.inprocess` lanes on the CLI and does not make an unverified
UNSAT certified; `--large-id-engine` bypasses dense internal solving
only for over-cap inputs when explicitly supplied with an absolute
executable path, emits SAT only after an independent all-clause check
of the external model, and refuses external UNSAT as UNKNOWN (exit 0).
See [`docs/man/synsat.1`](man/synsat.1) and `README.md` for the exact
semantics.

## Thread safety

One thread per `CfSolver` (component API) / handle (C API) at a
time, except `cf_solver_interrupt` / `cf_clear_interrupt`
(`synsat_interrupt` / `synsat_clear_interrupt`), which may run
concurrently with a solve on another thread. Destruction must not
race with any other call on the same object. Distinct
solvers/handles may be used concurrently on distinct threads.

## Stats ABI policy

`SynsatStats` is a fixed array of `uint64_t` counters (114 fields):
the **legacy layout is frozen** (`synsat_get_stats`
always writes exactly 912 bytes at the same offsets; removal no
earlier than 2.0). The component `cf_stats.h` `CfStats` has grown
append-last to 119 fields (5 diag-only per-phase timers after the
frozen prefix); those fields are exposed only through the sized
diag schema, never through the legacy layout.
`synsat_stats_size()` returns `sizeof(SynsatStats)` for the library
actually linked. `synsat_version()` returns the linked library's
version string; do not free it.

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

Additive on top of the 25-symbol API (30 symbols total, no `Stats`
change): `synsat_copy_core` returns the assumption core after the
last solve (subset of that call's assumptions responsible for an
UNSAT verdict; empty after SAT/UNKNOWN/no-assumption solves);
`synsat_enable_lrup` (before adding any clause; choose DRUP or LRUP)
plus `synsat_copy_lrup_proof` return the text LRUP refutation of the
last UNSAT solve without consuming it.

WARNING -- empty clauses differ by entry point (intentional):
`synsat_add_clause` with no literals is a clean no-op returning 0 and
leaves the handle fully usable, while an empty clause parsed from
DIMACS input (`synsat_load_dimacs*`) makes the solver UNSAT. See the
contract block in `bindings/synsat_c_api.h`.

## Stability tiers inside `cf_solver.h`

Core solving (`cf_add_clause`, `cf_solve`, `cf_model`, stats
snapshot, limits, proof/LRUP recording and readers, the main policy
setters) is the stable surface within a major version. Setters
documented in the header as scratch, env-gated A/B hooks, or
prototypes (e.g. decision census (`cf_set_decision_census`), SOB
arms (`cf_set_sob_arm`, `cf_mark_sob_extra_structural`),
stall-triggered inprocessing (`set_stall_inprocess` in `CfOptions`),
cold-restart seeding details, clause export/exchange
(`cf_set_clause_export*`, `cf_set_clause_exchange`,
`cf_import_clause`), and mode-variant tuning
(`first_mode_phase_conflicts`, `rephase_kissat` in `CfOptions`) are
**experimental and not promised**: they may change
or disappear in a minor release. Component-tier headers carry the
same caveat. In the synthesizer, the SD0 decision census and SOB
arms are additionally exposed through environment knobs
(`SYNSAT_DECISION_CENSUS`, `SYNSAT_SOB_ARM`, …) applied per encoder;
those knobs are experimental on the same terms.
