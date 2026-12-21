# synsat

`synsat` is a proof-producing CDCL SAT solver (`cdcl/`, executable
`synsat`) with DRUP/LRUP UNSAT certificates and standalone checkers
(`certificates/`), plus an exact (minimum-only) AIG synthesis front end
(`synthesis/`, executable `synsat_synth`): given a truth table it searches
increasing gate budgets from a proved lower bound for a smallest AIG.
The core library is `synsat_core`. `synsat --help` is the authoritative
option list; `docs/man/synsat.1` is the man page for the solver.

## Quickstart

Embedding synsat as a library in your own project? Jump to
[Library quickstart](#library-quickstart) below (contract in
[`docs/LIBRARY_API.md`](docs/LIBRARY_API.md)).

Build (Windows one-command flow, or generic CMake):

```powershell
.\build.ps1        # Windows (VS 2026): configure + build + test
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build
```

Try it on the tiny bundled instances (`examples/tiny_sat.cnf` is
`(1 ∨ 2) ∧ (¬1)`; `examples/tiny_unsat.cnf` is `(1) ∧ (¬1)`):

```
$ .\build\synsat.exe examples/tiny_sat.cnf
s SATISFIABLE
v -1 2 0
```
(exit 10; model on `v` lines unless `--no-model`; the binary is named
`synsat` once built, installed, or on your `PATH`). The UNSAT instance
prints exactly these two stdout lines and exits 20:

```
c UNVERIFIED: UNSAT without proof recording (no --proof/--lrup certificate emitted and --certified/--require-proof not given)
s UNSATISFIABLE
```

Timeout and other undecided runs print exactly `s UNKNOWN` and exit 0.

Proof workflow (UNSAT certificates):

```
synsat --lrup proof.lrat examples/tiny_unsat.cnf   # exit 20, proof-backed
synsat --check-proof examples/tiny_unsat.cnf proof.lrat
# prints a JSON verdict to stdout; exit 0 = verified, 1 = rejected
```

Prefer `--lrup FILE` (over `--proof FILE`) when you need a proof *file*:
`--proof` (DRUP) disables inprocessing, while `--lrup` keeps it
(inprocessing steps are RUP-logged), so `--lrup` is the faster proof path
on instances where inprocessing helps.
When you only need the guarantee that an emitted UNSAT verdict is
proof-backed (no file), ask for it by name:

```
synsat --require-proof examples/tiny_unsat.cnf    # exit 20 only if proof-backed; else UNKNOWN/exit 0
```

`--require-proof` is an exact alias of `--certified` (same internal
requirement; `--stats-json`/`--print-config` additionally report
`require_proof`). The guarantee is UNSAT-only; see the trust matrix
below for the SAT `--no-model` caveat.

First look at a hard instance, without solving it:

```
synsat --diagnose big.cnf   # encoding histogram + detector scout counts
```

Library use is covered under [Library quickstart](#library-quickstart)
below and in [`docs/LIBRARY_API.md`](docs/LIBRARY_API.md).

## Trust matrix

UNSAT is the load-bearing claim. **Proof-backed** means the winning path
recorded a checkable derivation against the original formula (a certificate
file is written when a proof flag is given; with `--certified`/`--require-proof` alone the
recording is internal and no file is emitted; `--stats-json` reports
`proof_recorded`/`proof_emitted` separately); **UNVERIFIED** means the
UNSAT verdict has no recorded checkable certificate against the original
clauses (every unverified UNSAT verdict prints `c UNVERIFIED` on stdout);
**bound-conditional** means the claim rests on an assumed lower bound
instead of a proof.
SAT answers are not certificates: a model is printed as `v` lines unless
`--no-model` is given (the `--symmetry` path additionally checks the model
against the original formula before printing it). With `--no-model`, or
when the model is truncated at the variable cap, the tier is `unverified`
(no complete witness emitted; see `model_emitted`/`model_truncated`).

| Mode / flags | UNSAT trust | Notes |
| --- | --- | --- |
| Plain CDCL (default, `--strategy cdcl`) with `--proof FILE` (DRUP), `--lrup FILE`, or `--lrup-binary FILE` | Proof-backed | Certificate written for the original CNF. For proof runs prefer `--lrup`/`--lrup-binary`: `--proof` (DRUP) disables inprocessing, LRUP keeps it. |
| Plain CDCL, no proof flag | UNVERIFIED (no certificate emitted) | No proof recording occurs; tier `unverified`, `proof_recorded`/`proof_emitted` false, stdout `c UNVERIFIED`. |
| `--require-proof` (≡ `--certified`), no proof file | Proof-backed UNSAT, or UNKNOWN | Exact alias of `--certified` (same fencing/discard+re-solve; `--stats-json` reports `require_proof:true`). **UNSAT guarantee only:** exit 20 implies tier `proof-backed`; if a lane ever produced an UNSAT without a proof-backed tier it is demoted to `s UNKNOWN`/exit 0 (`require_proof_demoted:true`, no proof file written). SAT is unchanged: exit 10 proof-backed only with a complete emitted model; SAT `--no-model`/truncated stays **unverified** exit 10 (`model_emitted:false`), so require `model_emitted:true` for a witness guarantee. Proof-backed still does not imply a file: Farkas-cert and verified-external wins are proof-backed with `proof_recorded`/`proof_emitted` false (add `--lrup FILE` for a file). |
| `--cubes N` with `--cube-lrup FILE` | Proof-backed | Binary cube-LRUP package; `--proof`/`--lrup` are refused with `--cubes`, and `--cube-lrup` is checked with `lrat_isa --cube-lrup`. Without `--cube-lrup`, no certificate file is written. |
| `--competitive`, `--strategy auto\|competitive`, or the specialist/cascade/sharing flags, **with** a proof flag (`--proof`/`--lrup`/`--lrup-binary`) | Proof-backed | Competitive UNSAT candidates are discarded and re-solved with proof recording, except the retained lanes below; the satsuma lane is disabled when a proof is requested. |
| `--competitive` Farkas lane with a text `--proof FILE` / `--lrup FILE` request | Proof-backed (Farkas certificate) | The verified Farkas certificate text is written to the requested file and re-checked on the written bytes (stderr `c farkas-lane cert emitted ... format=farkas-v1\|farkas-staged`); the file is a Farkas certificate, **not** DRUP/LRUP, so `proof_recorded`/`proof_emitted` stay false; verify it with `synsat --check-proof` (formats `farkas`/`farkas-staged`) or `farkas_check --verify`. `--lrup-binary` keeps the discard + recorded re-solve. `SYNSAT_NO_FARKAS_CERT_RETAIN=1` restores the discard. |
| `--competitive` xor-gauss (GF(2)) specialist with `--lrup FILE` / `--lrup-binary FILE` | Proof-backed | The specialist is unfenced for LRUP requests and returns a verdict only when a self-checked builder succeeds under the race deadline (prim: LRUP text/binary; super-only: DEFINE+GAUSS text); the proof is written to the file and re-checked on the written bytes (`proof_recorded`/`proof_emitted` true). `--proof` (DRUP) and `--certified`-only keep the fencing. `SYNSAT_NO_GF2_PROOF_RETAIN=1` restores the fencing. |
| `--competitive` / `--strategy auto\|competitive` **without** a proof flag | UNVERIFIED | Every competitive UNSAT win prints `c UNVERIFIED` on stdout (transform-lane wins additionally name the transform). |
| `--xor-gauss` (sequential) | **Conditional** | No LRUP requested: GF(2)-elimination refutations are UNVERIFIED. Prim-affine refutation with `--lrup`/`--lrup-binary`: self-checked LRUP proof. Super-only (window) refutation with `--lrup`: self-checked DEFINE+GAUSS text certificate. Super-only with `--lrup-binary`: falls through to a proof-recording CDCL solve. `--proof`/`--cube-lrup` are refused. |
| `--symmetry` (`--satsuma PATH`, external `satsuma fix`; also `--strategy symmetry`) | UNVERIFIED without a proof request; proof-backed with one | Symmetry-breaking clauses have no RUP proof, so an unfenced sequential `--symmetry` UNSAT is unverified (SAT models are checked against the original formula). With `--proof`/`--lrup`/`--lrup-binary` or `--certified`, the sequential transform is fenced off (stderr notice) and the original CNF is solved with proof recording, writing the proof file when one was requested. `--cube-lrup` stays refused (exit 2). |
| `--feature-transform` (also `--strategy feature-transform`) | UNVERIFIED without a proof request; proof-backed with one | The transformed CNF has no proof against the original clauses, so an unfenced UNSAT is unverified (formulas with no factoring blocks fall through to the normal solve). With `--proof`/`--lrup`/`--lrup-binary` or `--certified`, the transform is fenced off (stderr notice) and the original CNF is solved with proof recording. `--cube-lrup` stays refused (exit 2). |
| `--binary-factor` (also `--strategy binary-factor`) | UNVERIFIED without a proof request; proof-backed with one | The factored CNF has no proof against the original clauses, so an unfenced UNSAT is unverified (formulas with no factoring blocks fall through to the normal solve). With `--proof`/`--lrup`/`--lrup-binary` or `--certified`, the transform is fenced off (stderr notice) and the original CNF is solved with proof recording. `--cube-lrup` stays refused (exit 2). |
| `synsat_synth` minimum search with `--proof-prefix` / `--lrup-prefix` / `--lrup-binary-prefix` | Proof-backed budget refutations | Certificates for UNSAT budgets; `--check-proofs` checks every UNSAT budget's certificate with the independent checker before it is reported. Every synth JSON line carries `trust_tier` (`proof-backed` here) plus the applied-symmetry fields below. |
| `synsat_synth` minimum search without proof prefixes | Search-conditional | Minimality rests on the solver's UNSAT budgets and on `--start`, which must be a proved lower bound supplied by the caller. `trust_tier` is `search-conditional` (SAT budget lines are `proof-backed`: their gates are simulation-checked against the cared rows). |
| `synsat_synth --trust-archived-bounds` | Bound-conditional | Archived four-input lower bounds are conditional on historical solver verdicts, not checked proofs; a warning is printed. Affects `--bound-only`/`--complexity-bounds` floors; minimum-search JSON reports `trust_tier` `bound-conditional` in non-proof mode. Proof mode bypasses the archived floor (only the certified floor skips budgets), so it stays `proof-backed`. |
| `synsat_synth --math-certificate PATH` / `--math-certificate-db DIR` (with `--certified-enum4`) | Proof-backed lower bound | The generated math certificate is checked against the target before its floor is relied on; `certified_math_lower_bound` is reported and the bound/prelude lines carry `trust_tier` `proof-backed`. |
| `synsat_synth --construct-only` / `--constructive` | Upper bound only | Emits a witness AIG when found; proves no minimality (construct-only cannot generate UNSAT proofs), so its lines are `search-conditional` (`bound-conditional` under `--trust-archived-bounds`). |

Every `synsat_synth` JSON line carries an explicit `trust_tier`
(`proof-backed` / `bound-conditional` / `search-conditional` / `unknown`)
naming what the reported claim rests on. Main-search lines also surface
the applied symmetry scope: `symmetry_scope`
(`proved-compatible` / `unproved` / `off`),
`symmetry_options_proved_compatible`, `symmetric_input_order_applied`, and
`signed_symmetry_order_applied`: the symvar/symgroup orders are proved
only inside a narrow option scope, so an applied-but-unproved scope is
visible in the JSON instead of silent.

Independently, `synsat --check-proof CNF PROOF` verifies a DRUP/LRUP
(incl. binary LRUP) proof (and the `farkas` / `farkas-staged`
certificates the competitive Farkas retain emits to a text proof path),
in-process, prints a JSON verdict to stdout,
and exits 0 if verified, 1 if rejected, 2 on usage/I/O error. The
standalone `drup_check`, `lrup_check`, and `lrup_binary` executables do
the same job outside the solver; `math_certificate` and
`cube_certificate` are the standalone certificate tools.

## Build and test

Prerequisites: CMake >= 3.20 and a C++20 compiler.

On Windows, the one-command flow (VS 2026 or newer, loads `vcvars64`,
uses the VS-bundled CMake/Ninja, then runs CTest):

```powershell
.\build.ps1
.\build.ps1 -BuildDir build-release -Jobs 8 -SkipTests
```

Optional XZ (`SYNSAT_WITH_XZ`, off by default) via the vcpkg toolchain
with the static triplet, so the resulting `synsat.exe` needs no separate
liblzma install:

```powershell
$env:VCPKG_TARGET_TRIPLET = 'x64-windows-static-md'
.\build.ps1 -WithXz -XzToolchainFile <path-to-vcpkg>\scripts\buildsystems\vcpkg.cmake
```

Generic flow (as documented in `CMakeLists.txt`):

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

Optional satsuma lane: pass `-DSYNSAT_SATSUMA_EXE=<path-to-satsuma.exe>` at configure time, pointing at your own copy of the helper, to copy satsuma beside the built `synsat`; without it the build succeeds but that build tree has no packaged satsuma copy, so the competitive auto-satsuma lane is unavailable there unless satsuma resolves at runtime (beside the executable, via `SYNSAT_SATSUMA`, on `PATH`, or via `--satsuma PATH`).

Optional kissat lane: pass `-DSYNSAT_KISSAT_EXE=<path-to-kissat.exe>` at configure time, pointing at your own copy of the helper, to copy kissat beside the built `synsat`; without it the build succeeds but that build tree has no packaged kissat copy, so the competitive kissat lane is unavailable there unless kissat resolves at runtime (beside the executable, via `SYNSAT_KISSAT`, on `PATH`, or via `--kissat PATH`). When either helper is packaged, CMake also copies `THIRD_PARTY_NOTICES.md` beside `synsat.exe` (and prints the helper's sha256 at configure time).

#### Helper provenance and licenses

Both helpers are MIT-licensed upstream (no copyleft, no source-offer
obligation); their binaries are never committed to this repo; they are
user-built or supplied externally. Full provenance (upstream tags/commits,
vendored license texts under `third_party/licenses/`, the audited binaries'
sha256 values, unverifiable items, and build-from-source recipes) is in
[`third_party/README.md`](third_party/README.md); the notices file copied
beside a packaged `synsat.exe` is
[`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md). In short:

- **satsuma** ([markusa4/satsuma](https://github.com/markusa4/satsuma),
  self-reports 1.4; tag `v1.4` = `d47721e...`): MIT ©2026 Markus Anders,
  including its embedded **dejavu** 2.1 (MIT ©2025 Markus Anders; tag
  `v2.1` = `89365be...`) and tsl robin headers (MIT ©2017 Thibaut
  Goetghebuer-Planchon). Build from source by cloning tag `v1.4` and
  pinning dejavu to `v2.1` commit `89365be...` (upstream's CMake fetches
  dejavu `origin/main` unpinned; override it, e.g. via
  `FETCHCONTENT_SOURCE_DIR_DEJAVU`); see `third_party/README.md`.
- **kissat** ([arminbiere/kissat](https://github.com/arminbiere/kissat),
  tag `rel-4.0.4` = `8af8e56...`): MIT (see
  `third_party/licenses/kissat/LICENSE` for the four copyright lines).
  The packaged binary is a local MinGW cross-build
  (`x86_64-w64-mingw32-gcc -O3 -DNDEBUG`) of `rel-4.0.4` with the small
  `__MINGW32__` patch set vendored at
  `third_party/kissat-4.0.4-mingw.patchset/cross6.sh`: a locally
  patched build, not pristine upstream.

This builds `synsat`, `synsat_synth`, the certificate checkers/tools,
and the `enumerate_*` tools under `tools/`.

### Library quickstart

Install the libraries (`cmake --install build --prefix <prefix>`), then:

```cmake
find_package(synsat 0.10 CONFIG REQUIRED)
target_link_libraries(my_solver PRIVATE synsat::synsat_core)
```

Headers are installed flat under `include/synsat/` (`<synsat/synsat.hpp>`,
`<synsat/synsat_c_api.h>`, `<synsat/version.hpp>`). With `-DSYNSAT_BUILD_CLI=OFF`
(or via FetchContent, where synsat is not the top-level project) only the
libraries and headers are built/installed. Full contract (header tiers,
trust tiers for library callers, thread safety, and the `Stats` ABI
policy) is in [`docs/LIBRARY_API.md`](docs/LIBRARY_API.md); examples are in
`examples/` (`cpp_solver.cpp` native C++, `basic_solve.cpp` via the C API).

### Optional features

| Option | What it needs |
| --- | --- |
| GPU experiments | Archived out of this repo: CUDA SLS/hybrid work, frozen after negative ablations. Not built or installed; no CUDA dependency in the default build. |
| `SYNSAT_BUILD_LRAT_ISA` | `clang` (`SYNSAT_LRAT_ISA_CLANG` if not found automatically; 64-bit, MSVC ABI on Windows); builds the verified `lrat_isa` LRUP checker from the checked-in LLVM export in `certificates/lrat_isa/`. Off by default. |
| `SYNSAT_BUILD_CLI` | Builds the command-line executables. ON by default top-level, OFF when synsat is embedded (FetchContent/subdirectory). Off = libraries only. |
| `SYNSAT_BUILD_EXAMPLES` | Builds the examples in `examples/` (C API + native C++ `cpp_solver`). Off by default. |
| `SYNSAT_WITH_XZ` | Reads `.xz`-compressed CNF natively via liblzma (`find_package(LibLZMA 5.2 REQUIRED)`; e.g. vcpkg `liblzma:x64-windows-static` on Windows, distro `liblzma-dev` on Linux), under the same cumulative 2 GiB cap as gzip. Off by default: the default build is dependency-free and detects+rejects `.xz` (decompress first). |

## Solver usage and exit codes

```
synsat [OPTIONS] [FILE.cnf]
```

With no file, DIMACS is read from standard input. Input formats:
plain DIMACS CNF; gzip-compressed DIMACS file input (`.cnf.gz`, detected
by magic bytes and inflated in-process); `.xz` file input is read
natively when built with `SYNSAT_WITH_XZ` (liblzma), otherwise detected
and **rejected** (decompress first, e.g. `xz -d` or `7z x`, then solve
the `.cnf`; or supply the `.gz` twin, which is read natively).

| Exit | Meaning |
| --- | --- |
| 10 | SATISFIABLE (model printed unless `--no-model`) |
| 20 | UNSATISFIABLE |
| 0 | UNKNOWN (e.g. `--time-limit`/`--conflicts` reached, or an UNSAT demoted by `--certified`/`--require-proof` for lack of a proof-backed tier), or successful `--help`/`--version` |
| 1 | Only from `--check-proof`: proof rejected |
| 2 | Usage or I/O error (incl. invalid DIMACS and refused flag combinations) |

Streams: stdout carries the `s` verdict line, `v` model lines, any
`c UNVERIFIED` notices, the `--check-proof` JSON verdict, `--diagnose`
report lines, and `--print-config` output. Stderr carries `c` progress
and lane diagnostic comments, the `--stats` summary, and the
`--stats-json` JSON line. An undecided run prints exactly `s UNKNOWN`
(exit 0).

`synsat_synth` instead prints JSON (`"final":"SAT"`, `"UNSAT_WITHIN_RANGE"`,
or `"UNKNOWN"`) and exits 0 when decided, 1 on UNKNOWN/no witness, 2 on error.
Its input is `--n N` plus `--tt HEX [--care HEX]` or `--table-file PATH`,
`--start LB`, and `--max K`; bit `t` of the truth table is the value at
assignment row `t`, and input `i` is bit `i` of `t`.

### Choosing a mode for hard instances

Decision table (shape/requirement → command):

| Shape / requirement | Command | Notes |
| --- | --- | --- |
| First look, seconds | `synsat --diagnose FILE.cnf` | No solving: encoding histogram, fingerprint tier, detector scout counts |
| Unknown/mixed shape, max coverage | `synsat --competitive FILE.cnf` | Portfolio race; UNKNOWN reports show per-lane walls/conflicts |
| UNSAT proof file, sequential | `synsat --lrup proof.lrat FILE.cnf` | Verify with `synsat --check-proof FILE.cnf proof.lrat` (exit 0 = verified) |
| Large suspected UNSAT, proof file | `synsat --cubes <threads> --cube-lrup pkg.bin FILE.cnf` | `<threads>` = worker thread count (e.g. your core count); one worker solves the whole formula by default |
| Proof-backed verdict, no file | `synsat --require-proof FILE.cnf` (≡ `--certified`) | Fences unverified lanes and re-solves proof-backed; emits **no file by itself** (add `--lrup FILE` for one). UNSAT exit 20 ⇒ proof-backed tier, else UNKNOWN/exit 0 |
| XOR/parity-heavy | `synsat --competitive FILE.cnf` or `--xor-gauss` | GF(2) specialist included in competitive; verified proofs when recording |
| Exact-cover/coloring, weak propagation | `--diagnose` first, then `--cubes` (suspected UNSAT) or `--competitive` | See notes below |

Equivalences: `--competitive` ≡ `--strategy competitive` ≡
`--strategy auto` (auto additionally prints the router shadow label;
shadow tiers are observability only) ≡ the bundle
`--specialists --iterative-symmetry --preprocess-race --sharing-portfolio`.
Plain sequential CDCL is the default with no strategy flag
(`--strategy cdcl`). Proof flags (`--proof`/`--lrup`/`--lrup-binary`)
fence off unverified lanes: competitive UNSAT candidates are then
discarded and re-solved with proof recording, so proof-requested runs
trade the portfolio's speed for certificates by design; that is the
`--cubes --cube-lrup` vs `--certified` choice in the table above.

Honest competitive picture (frozen30 corpus, manifest caps; recapture
pin `6f26721`, Dec 2026; competitive numbers assume the packaged
kissat/satsuma helpers beside the exe or resolvable via
`SYNSAT_KISSAT`/`SYNSAT_SATSUMA`/`PATH`): competitive solves **27/30**
(26 of them proof-backed), plain sequential **14/30**; a
satsuma→Kissat pipeline was previously measured at ~21/30 over a
subset (estimate). Wins concentrate in the specialist/Farkas lanes;
general instances (gus-md5, constraints at short caps) remain the
losses. Numbers and provenance: [`docs/EVIDENCE.md`](docs/EVIDENCE.md),
exploratory findings in [`docs/RESEARCH.md`](docs/RESEARCH.md), and
[`tools/frozen30/`](tools/frozen30/).

- **Mixed/unknown shape:** `--competitive` (the portfolio race) is the
  default recommendation. On UNKNOWN it reports per-lane work
  (`c competitive-lanes ...` on stderr and a `lanes` array in
  `--stats-json` with per-lane conflicts/wall/outcome) plus an encoding
  summary (`enc_*` keys: sizes and clause-length histogram), so you can
  see which lanes engaged instead of guessing from a bare timeout.
- **Suspected UNSAT, proof needed:** `--cubes N --cube-lrup` (cube-and-
  conquer with a checkable LRUP certificate) or `--certified`. The
  certified/proof modes fence off the fast unverified lanes by design;
  the trust tier in `--stats-json` (`trust_tier`) tells you which regime
  a verdict came from.
- **Exact-cover / coloring encodings with weak propagation:** these are
  the hardest shape for every lane (long clauses, little unit
  propagation). Try `--cubes` for suspected UNSAT (splitting exposes
  propagation the encoding hides) and `--competitive` otherwise; check
  the `enc_*` histogram and lane outcomes before burning a long budget
  on either. Standalone Kissat on a *relaxed* encoding can also differ
  sharply from the raced lanes; the portfolio splits wall-clock across
  lanes, so a single-lane run is a legitimate comparison point.
- **Parity/XOR-heavy:** competitive already includes the xor-gauss
  specialist (verified proofs via GF(2) dependency certificates on
  inconsistent systems).

## Regression corpus

`tools/frozen30/` holds a frozen set of 30 `.cnf.xz` instances with a
SHA-256 `manifest.json` (expected verdicts and measured baselines) and a
README describing how the baselines were taken; `tools/fetch_corpus.py`
verifies/restores the set. In the default build the `.xz` files must be
decompressed before `synsat` will read them; a `SYNSAT_WITH_XZ` build
reads them directly (see above).

Man page: `docs/man/synsat.1`. Shell completions: `completions/synsat.bash`,
`completions/synsat.zsh`, `completions/synsat.ps1` (PowerShell: dot-source it
to register `synsat` completion). Library examples: `examples/README.md`.
