# synsat

[![CI](https://github.com/Krapples/synsat/actions/workflows/ci.yml/badge.svg)](https://github.com/Krapples/synsat/actions/workflows/ci.yml)

`synsat` is a proof-producing CDCL SAT solver for DIMACS CNF formulas.
It can emit DRUP and LRUP UNSAT certificates that standalone checkers
verify, and it includes `synsat_synth`, an exact AIG synthesis tool that
searches increasing gate budgets from a proved lower bound for a
smallest circuit. The solver, checkers, and synthesis tool are built on
the `synsat_core` C++ library, which is also installed for use in other
projects.

`synsat --help` and the man page are authoritative for all flags and
options.

## Features

- CDCL solving with SAT models, UNSAT certificates, and UNKNOWN results
  under resource limits.
- DRUP/LRUP proof recording and checking, including in-process checking
  with `--check-proof` and standalone checker executables.
- Plain sequential, competitive portfolio, and cube-and-conquer search
  modes.
- Input from a file argument or standard input, including
  gzip-compressed CNF.
- Exact AIG synthesis in `synsat_synth`: find a smallest AIG for a truth
  table within a stated gate budget, starting from a proved lower bound.
- Installable `synsat_core` library with C++ and C headers for embedding
  the solver in other programs.

## Quick start

Prerequisites: CMake 3.20 or newer and a C++20 compiler.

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

Mode-by-mode trust rules are documented in the man page and in
[`docs/LIBRARY_API.md`](docs/LIBRARY_API.md).

## Library

Install the libraries, then use the `synsat` CMake package:

```sh
cmake --install build --prefix <prefix>
```

```cmake
find_package(synsat 0.10.0 CONFIG REQUIRED)
target_link_libraries(my_solver PRIVATE synsat::synsat_core)
```

Installed headers live under `include/synsat/`. Start with
`<synsat/synsat.hpp>` for C++ or `<synsat/synsat_c_api.h>` for C. The
full library contract is in
[`docs/LIBRARY_API.md`](docs/LIBRARY_API.md), and runnable code is in
[`examples/`](examples/).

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

- `SYNSAT_WITH_XZ=ON` reads `.xz`-compressed CNF natively via liblzma.
  It is off by default, and the default build rejects `.xz` input. On
  Windows, `.\build.ps1 -WithXz -XzToolchainFile <path-to-vcpkg.cmake>`
  enables it.
- Pass `-DSYNSAT_SATSUMA_EXE=<path>` or `-DSYNSAT_KISSAT_EXE=<path>` to
  copy your own satsuma or kissat helper beside the built `synsat`.
  See [`third_party/README.md`](third_party/README.md) for build notes.
- `SYNSAT_BUILD_LRAT_ISA=ON` builds the verified `lrat_isa` LRUP
  checker from the checked-in LLVM export. It needs clang; set
  `SYNSAT_LRAT_ISA_CLANG` if clang is not found automatically.

`synsat` is MIT licensed. See [`LICENSE`](LICENSE).
