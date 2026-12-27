# synsat

[![CI](https://github.com/Krapples/synsat/actions/workflows/ci.yml/badge.svg)](https://github.com/Krapples/synsat/actions/workflows/ci.yml)

`synsat` is a CDCL SAT solver for DIMACS CNF formulas, and the tree
also includes `synsat_synth`, an exact AIG synthesis tool that searches
increasing gate budgets from a proved lower bound for a smallest
circuit.

The default build's `synsat.exe` is the native C17 solver in `cfull/`
(plain CDCL; it does not emit proofs). The proof-producing C++ solver
— which can emit DRUP and LRUP UNSAT certificates that the standalone
checkers verify — is opt-in: build with `.\build.ps1 -CppSolver`
(`-DSYNSAT_CPP_SOLVER=ON`) to also get it as `synsat_cpp.exe` (the C
solver is then named `synsat_cfull.exe`). The checkers and the
synthesis tool are built on the `synsat_core` C++ library, which is
also installed for use in other projects; `-NoCfull` without
`-CppSolver` builds no `synsat` solver executable at all.

Run `--help` on the executable you built: the default C `synsat`
accepts a plain-CDCL subset of flags (proof, competitive, cube and
inprocessing flags exit 2 as unsupported), while the man page lists
the C++ solver's full option set.

## Features

- CDCL solving with SAT models, UNSAT certificates (C++ solver), and
  UNKNOWN results under resource limits.
- DRUP/LRUP proof recording and checking in the C++ solver, including
  in-process checking with `--check-proof` and standalone checker
  executables. The default C `synsat.exe` emits no certificates.
- Plain sequential search (both solvers), plus competitive portfolio
  and cube-and-conquer modes in the C++ solver.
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

The default build produces `synsat` (the C solver), `synsat_synth`
and the standalone checkers. Add `-CppSolver` to `build.ps1`
(or `-DSYNSAT_CPP_SOLVER=ON` to CMake) for the additional C++ solver
as `synsat_cpp` (the C solver is then `synsat_cfull`); `-NoCfull`
alone builds no solver executable. See
[Building options](#building-options) below.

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

Proof emission and `--check-proof` are C++-solver features: build the
opt-in solver (`.\build.ps1 -CppSolver`) and use `synsat_cpp` below.
The default C `synsat.exe` rejects `--proof`, `--lrup`,
`--check-proof`, `--certified` and `--require-proof` with exit 2
(`unsupported in cfull prototype: <flag>`).

Write an LRUP proof for an UNSAT instance, then check it:

```sh
synsat_cpp --lrup proof.lrat examples/tiny_unsat.cnf
synsat_cpp --check-proof examples/tiny_unsat.cnf proof.lrat
```

The first command exits 20 when it proves UNSAT. The second prints a
JSON verdict to stdout and exits 0 when the proof verifies, 1 when it
rejects the proof, and 2 on a usage or I/O error. Prefer `--lrup FILE`
for a proof file: it keeps inprocessing enabled, while `--proof FILE`
(DRUP) disables it.

To require a proof-backed UNSAT verdict without writing a proof file,
add `--require-proof`: `synsat_cpp --require-proof examples/tiny_unsat.cnf`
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

Mode-by-mode trust rules for the C++ solver are documented in its
man page and in [`docs/LIBRARY_API.md`](docs/LIBRARY_API.md).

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
| C++ solver man page | [`docs/man/synsat.1`](docs/man/synsat.1) |
| Library API | [`docs/LIBRARY_API.md`](docs/LIBRARY_API.md) |
| Benchmark evidence | [`docs/EVIDENCE.md`](docs/EVIDENCE.md) |
| Research notes | [`docs/RESEARCH.md`](docs/RESEARCH.md) |
| Regression corpus | [`tools/frozen30/`](tools/frozen30/) |
| Shell completions | [`completions/`](completions/) |
| Helper provenance | [`third_party/README.md`](third_party/README.md) |
| Third-party notices | [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) |
| License | [`LICENSE`](LICENSE) |

## Building options

- Solver selection: `SYNSAT_CFULL` (CMake default ON; `build.ps1
  -NoCfull` for OFF) builds the C solver, which is `synsat.exe` by
  default. `SYNSAT_CPP_SOLVER` (default OFF; `build.ps1 -CppSolver`)
  additionally builds the legacy C++ solver as `synsat_cpp.exe` and
  renames the C solver to `synsat_cfull.exe`. With both OFF
  (`-NoCfull` alone) no solver executable is built, though
  `synsat_synth`, the checkers and the libraries still are.
- `SYNSAT_WITH_XZ=ON` makes the C++ solver/library read
  `.xz`-compressed CNF natively via liblzma. It is off by default, the
  default C `synsat.exe` rejects `.xz` input, and the C++ path rejects
  it too while the option is off. On Windows,
  `.\build.ps1 -WithXz -CppSolver -XzToolchainFile <path-to-vcpkg.cmake>`
  enables it for the C++ solver.
- In C++-solver builds only (`SYNSAT_CPP_SOLVER=ON`), pass
  `-DSYNSAT_SATSUMA_EXE=<path>` or `-DSYNSAT_KISSAT_EXE=<path>` to copy
  your own satsuma or kissat helper beside `synsat_cpp`; the default
  build packages no helpers. See
  [`third_party/README.md`](third_party/README.md) for build notes.
- `SYNSAT_BUILD_LRAT_ISA=ON` builds the verified `lrat_isa` LRUP
  checker from the checked-in LLVM export. It needs clang; set
  `SYNSAT_LRAT_ISA_CLANG` if clang is not found automatically.

`synsat` is MIT licensed. See [`LICENSE`](LICENSE).
