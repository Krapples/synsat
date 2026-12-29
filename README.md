# synsat

[![CI](https://github.com/Krapples/synsat/actions/workflows/ci.yml/badge.svg)](https://github.com/Krapples/synsat/actions/workflows/ci.yml)

`synsat` is a CDCL SAT solver for DIMACS CNF formulas, and the tree
also includes `synsat_synth`, an exact AIG synthesis tool that searches
increasing gate budgets from a proved lower bound for a smallest
circuit.

The build is C-only (C17): `synsat.exe` is the native C solver in
`cfull/`, including DRUP/LRUP proof emission that the standalone
checkers verify (see [Proofs](#proofs)). The checkers are the C
implementations in `cfcert/`, the synthesis tool is `synsat_synth`
(`csynth/`), and the libraries are installed for use in other
projects (see [Library](#library)). The former C++ solver and
libraries were removed; `build.ps1 -CppSolver` / `-NoCfull` remain
only as deprecated no-op stubs that warn and build the default
C-only build.

Run `synsat --help` for the solver's flags; the man page lists the
same option set. A few synthesis-only options of the former C++
synthesizer remain unimplemented and exit 2 (portfolio > 1, fence
flags, `--auto`, cube-proof packages); see `synsat_synth --help`.

## Features

- CDCL solving with SAT models, UNSAT certificates, and UNKNOWN
  results under resource limits.
- DRUP/LRUP proof recording and checking in `synsat`, including
  in-process checking with `--check-proof` and standalone checker
  executables.
- Plain sequential search, plus competitive portfolio and
  cube-and-conquer modes.
- Input from a file argument or standard input, including
  gzip-compressed CNF (and `.xz` with `SYNSAT_WITH_XZ=ON`).
- Exact AIG synthesis in `synsat_synth`: find a smallest AIG for a truth
  table within a stated gate budget, starting from a proved lower bound.
- Installable C libraries (`synsat::synsat_c_api` and the component
  `cfull_lib` / `cfcert_lib` / `synth_c_lib`) with C headers for
  embedding the solver in other programs.

## Quick start

Prerequisites: CMake 3.20 or newer and a C17 compiler.

On Windows, the one-command build configures, builds, and runs the
tests (Visual Studio 2026 or newer is required):

```powershell
.\build.ps1
```

With a generic CMake and Ninja installation:

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

The default build produces `synsat` (the C solver), `synsat_synth`
and the standalone checkers. For a library-only build use
`-DSYNSAT_BUILD_CLI=OFF`. See [Building options](#building-options)
below.

Try the bundled tiny instances. On Windows, use `.\build\synsat.exe`
in place of `./build/synsat`:

```sh
# SAT: prints "s SATISFIABLE" and a model; exit 10
./build/synsat examples/tiny_sat.cnf
# UNSAT: prints "s UNSATISFIABLE"; exit 20
./build/synsat examples/tiny_unsat.cnf
```

An undecided run prints `s UNKNOWN` and exits 0.

## Proofs

Proof emission and `--check-proof` are built into `synsat`:

Write an LRUP proof for an UNSAT instance, then check it:

```sh
synsat --lrup proof.lrat examples/tiny_unsat.cnf
synsat --check-proof examples/tiny_unsat.cnf proof.lrat
```

The first command exits 20 when it proves UNSAT. The second prints a
JSON verdict to stdout and exits 0 when the proof verifies, 1 when it
rejects the proof, and 2 on a usage or I/O error. Prefer `--lrup FILE`
for a proof file: it keeps inprocessing enabled, while `--proof FILE`
(DRUP) disables it.

To require a proof-backed UNSAT verdict without writing a proof file,
add `--require-proof`: `synsat --require-proof examples/tiny_unsat.cnf`
exits 20 only when the UNSAT verdict is proof-backed, and otherwise
reports UNKNOWN with exit 0. The guarantee is UNSAT-only: SAT is
unchanged, so SAT with `--no-model` or a truncated model stays exit 10
unverified (`model_emitted:false` in stats-json).

Trust tiers, in short:

- **Proof-backed:** the UNSAT verdict rests on a recorded derivation
  that a checker can verify against the original formula.
- **Unverified:** no checkable certificate was recorded. A plain UNSAT
  run prints a `c UNVERIFIED` notice; a SAT answer is supported by its
  emitted model, not by a certificate.
- **Conditional:** the claim rests on a lower bound supplied or trusted
  by the caller, as in some `synsat_synth` searches. The synthesis JSON
  names the tier for each result: `bound-conditional` for trusted
  archived bounds (`--trust-archived-bounds`, not proof-checked), or
  `search-conditional` for a plain minimum search (solver UNSAT budgets
  without certificates, and the caller-supplied `--start` bound).

Mode-by-mode trust rules for the solver are documented in its man
page and in [`docs/LIBRARY_API.md`](docs/LIBRARY_API.md).

## Opt-in profiles

These profiles are strictly opt-in; none changes the default
`synsat <cnf>` trajectory, exit codes, JSON keys or proof requirements.

- **Competition-grade inprocessing profile:** `synsat --inprocess
  --substitute <cnf>`. Combines the existing `--inprocess` lanes
  (probing, vivification, subsumption, elimination) with `--substitute`
  for an inprocessing-heavy search. It is opt-in and does not alter
  default proof, trust-tier or UNKNOWN semantics; an UNSAT from this
  profile is unverified unless a contracted DRUP/LRUP proof was
  recorded and independently replayed.
- **Large-ID direct admission:** `synsat --large-id-engine ABS_PATH
  <cnf>` (stdin also supported). Engages only when the flag is given
  and the input exceeds the `1<<24` (16,777,216) dense-variable cap
  (declared header count or an over-cap literal), detected before any
  dense internal allocation. `ABS_PATH` must be an existing executable
  absolute path; relative or PATH-only names exit 2. The supplied engine
  runs directly on the original CNF bytes (stdin is stream-copied to a
  temporary file and cleaned up). A SAT verdict is emitted (exit 10)
  only after an independent streaming check of the engine's model
  against every clause of the original CNF; unassigned declared
  variables default to false as in normal emission. An external UNSAT,
  an uncertified verdict, a falsifying/truncated model, a missing engine
  or a timeout reports `s UNKNOWN` (exit 0), never exit 20 and never an
  unchecked SAT/UNSAT. Stats/JSON keep their exact key set and order
  (internal counters are zero when admission engages); stderr carries
  a `c large-id-engine:` telemetry line. Without the flag, legacy
  dense-cap behavior (warning + exit 2) is byte-identical.
- **Exploratory symmetry (unverified diagnostics only):**
  `synsat --exploratory-symmetry ABS_PATH <cnf>` (stdin also supported).
  `ABS_PATH` must be an existing executable absolute path to a
  Satsuma-compatible helper (relative or PATH-only names exit 2); no
  helper is bundled. Before internal CDCL, the helper is invoked as
  `<ABS_PATH> fix --file <original cnf> --out-file <temp>` with its
  stdout streamed to a temp file and all temp files cleaned up. Only
  helper success plus a parseable DIMACS rewrite containing an empty
  clause counts as an unverified refutation; in that case `synsat`
  prints `s UNKNOWN` (exit 0), `trust_tier:"unknown"`, no proof
  artifact, and one stderr line
  `c exploratory-symmetry: ... UNVERIFIED REFUTATION (SR/VeriPB proof, no contracted DRUP/LRUP replay)`.
  It never emits exit 20 or proof-backed/certified status from an
  exploratory refutation, even when `--certified` or `--proof` is
  supplied. A SAT/non-empty rewrite, helper error, timeout or missing
  helper falls through to the unchanged internal solve. Optional
  `--exploratory-report FILE` (requires `--exploratory-symmetry`)
  writes one structured JSON line with helper path, outcome, transform
  stats, `proof_file:null` and elapsed time. Outside this opt-in flag,
  all behavior is byte-identical to HEAD.

## Library

Install the libraries, then use the `synsat` CMake package:

```sh
cmake --install build --prefix <prefix>
```

```cmake
find_package(synsat 0.10 CONFIG REQUIRED)
target_link_libraries(my_solver PRIVATE synsat::synsat_c_api)
```

Installed headers live under `include/synsat/`. Start with
`<synsat/synsat_c_api.h>` (C11 stable API) or `<synsat/cf_solver.h>`
(component C17 API). The full library contract is in
[`docs/LIBRARY_API.md`](docs/LIBRARY_API.md), and the tested consumer
shape is in [`tests/consumer/`](tests/consumer/); `examples/` holds
the tiny CNF instances used above.

## Exit codes

| Code | Meaning |
| --- | --- |
| 10 | SATISFIABLE |
| 20 | UNSATISFIABLE |
| 0 | UNKNOWN, or successful `--help` / `--version` |
| 1 | Proof rejected (only from `--check-proof`) |
| 2 | Usage or I/O error |

`synsat_synth` uses different exit codes; see
[`docs/man/synsat_synth.1`](docs/man/synsat_synth.1) and
`synsat_synth --help`.

## Documentation

| Topic | Document |
| --- | --- |
| Solver man page | [`docs/man/synsat.1`](docs/man/synsat.1) |
| Library API | [`docs/LIBRARY_API.md`](docs/LIBRARY_API.md) |
| Benchmark evidence | [`docs/EVIDENCE.md`](docs/EVIDENCE.md) |
| Research notes | [`docs/RESEARCH.md`](docs/RESEARCH.md) |
| Regression corpus | [`tools/frozen30/`](tools/frozen30/) |
| Shell completions | [`completions/`](completions/) |
| Helper provenance | [`third_party/README.md`](third_party/README.md) |
| Third-party notices | [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) |
| License | [`LICENSE`](LICENSE) |

## Building options

- Solver selection: the C solver (`synsat.exe`) is always built in a
  CLI build; there is no solver-selection option. `build.ps1
  -CppSolver` / `-NoCfull` are deprecated no-op stubs (they warn and
  build the default). For a library-only build use
  `-DSYNSAT_BUILD_CLI=OFF`.
- `SYNSAT_WITH_XZ=ON` makes the solver read `.xz`-compressed CNF
  natively via liblzma (off by default; while off, `.xz` input is
  rejected). On Windows, determine liblzma availability with your
  toolchain (for example vcpkg) and enable the option accordingly.
- Pass `-DSYNSAT_SATSUMA_EXE=<path>` or `-DSYNSAT_KISSAT_EXE=<path>`
  to copy your own satsuma or kissat helper beside `synsat`; helpers
  are otherwise auto-discovered or absent. See
  [`third_party/README.md`](third_party/README.md) for build notes.
- `SYNSAT_KISSAT_VENDORED=ON` builds the vendored Kissat IPASIR
  wrapper in-tree instead of needing an external kissat helper
  (off by default).
- `SYNSAT_BUILD_LRAT_ISA=ON` builds the verified `lrat_isa` LRUP
  checker from the checked-in LLVM export. It needs clang; set
  `SYNSAT_LRAT_ISA_CLANG` if clang is not found automatically.

`synsat` is MIT licensed. See [`LICENSE`](LICENSE).
