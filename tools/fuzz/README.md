# synsat_fuzz: standalone parser fuzz harness

> **Status (Phase 13): retired.** The C++ harness source and the
> `SYNSAT_BUILD_FUZZ` build block were deleted in 13A3 under the
> plan §8b fallback (port to C deferred); passing
> `-DSYNSAT_BUILD_FUZZ=ON` is now inert. Hostile-parser coverage is
> carried, more weakly, by the `test_cf_io` vectors and the cfcert
> malformed-input suites. The text below is retained as the
> historical record of the former harness (recoverable from git
> history / `legacy/cpp-synsat`); build and usage instructions in
> it no longer apply to this tree.

`synsat_fuzz` is a dependency-free mutational fuzzer for synsat's
hostile-input parsers. libFuzzer is unavailable under MSVC, so this
harness implements the same basic loop directly: an in-memory seed
corpus (constructed in code, no fixture files), a seeded
xorshift64* PRNG mutator, and drivers that feed mutated bytes to the
library parse/check entry points. The same source is intended to build
and run under ASan/UBSan on Linux, where a sanitizer abort on malformed
input is the finding. See the file header in `synsat_fuzz.cpp` for the
determinism contract.

## Build

Off by default; opt in with `-DSYNSAT_BUILD_FUZZ=ON`:

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DSYNSAT_BUILD_FUZZ=ON
cmake --build build --target synsat_fuzz
ctest --test-dir build -R fuzz --output-on-failure   # fixed-seed smoke per target
```

## Targets

| target | entry point(s) exercised |
| --- | --- |
| `dimacs` | `synsat::read_dimacs` (string + stream overloads, `certificates/drup_check.hpp`); every 8th input via the public C API `synsat_load_dimacs_string` (`bindings/synsat_c_api.h`, whose adapters add header-required / `%`-truncation / variable caps). the CLI's buffered `DimacsReader` in `cdcl/main.cpp` is internal to that TU and is not directly reachable from the library; the C API adapters replicate its acceptance rules on top of `read_dimacs`. |
| `gzip` | `synsat::open_cnf_file` / `synsat::open_cnf` (`cdcl/decompress.hpp`) over a temp input file, then the decompressed bytes are chained into `read_dimacs`, as real consumers do. Seeds include CPython-produced fixed- and dynamic-Huffman members, a stored-block member built in code, and multi-member concatenations. |
| `drup` | `synsat::check_drup` (with a 500 ms per-input deadline) and every 4th input `check_drup_backward`, against small fixed CNFs paired with each proof seed. |
| `lrup` | `synsat::check_lrup` (500 ms deadline) over ASCII LRUP, including `define`/`gauss` line shapes and sparse clause IDs. |
| `lrup-binary` | `synsat::check_lrup_binary` (the binary decode lives there; `certificates/lrup_binary.hpp` only writes/converts). Seeds are library-generated binary steps. |

Aliases: `cnf` → `dimacs`, `decompress` → `gzip`, `lrup-text` → `lrup`,
`lrup_binary` → `lrup-binary`.

## Usage

```sh
synsat_fuzz <target> <seed> <iterations> [--seconds N] [--case-dir DIR]
            [--max-decompressed-bytes N]
synsat_fuzz all <seed> <iterations> [same options]
synsat_fuzz replay <target> <file> [--cnf N] [--max-decompressed-bytes N]
synsat_fuzz --list
```

- `seed` is decimal or `0x` hex. The mutation stream depends only on
  `(target, seed)`: re-running the same arguments replays the identical
  byte sequence, so a crash reproduces deterministically.
- `--seconds N` is a wall-clock cap checked every 256 iterations;
  expiry stops the run early (`complete=false` in the final line).
  A single hung iteration cannot be interrupted by the harness itself;
  bound it externally (`ctest` TIMEOUT, CI `timeout`).
- `--case-dir DIR` writes the current mutated input to `current.bin`
  plus `meta.txt` (target/seed/iteration/cnf) before every iteration,
  so a crash leaves the exact testcase on disk. Off by default (I/O).
- `--max-decompressed-bytes N` (default 1 MiB) sets synsat's operator
  env-var cap for the gzip target so one iteration cannot inflate
  gigabytes to a temp file.
- `replay` runs one saved file through a target once. Exit 0 means the
  input was survived (accepted, rejected, or threw an ordinary parser
  exception); a crash never reaches the exit.

Mutations: byte flips/sets (including interesting byte values),
truncations, chunk splices from other corpus entries, length-field
pokes (interesting 1/2/4-byte LE values), arithmetic byte tweaks,
random insertions, in-place chunk duplication, and occasional pure
garbage. Mutated size is capped at 8 KiB.

Crashes are not caught: signals, aborts, and sanitizer errors
terminate the process with a nonzero status. Only ordinary C++
exceptions escaping a parser (its normal rejection path) are counted.

## CI sketch (ASan/UBSan job)

The existing CI already has UBSan-gating and ASan+UBSan (non-gating,
blocked on an unrelated intermittent ASan segfault) jobs that build the
whole tree; enabling the fuzz harness there needs only the option plus
a run step. Sketch for the ASan job (do not make it gating until the
ASan blocker noted in `.github/workflows/ci.yml` is resolved):

```yaml
- name: Configure (CMake, Ninja, Debug, ASan+UBSan, fuzz harness)
  run: >
    cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
    -DSYNSAT_BUILD_FUZZ=ON -DSYNSAT_WERROR=ON
    -DCMAKE_CXX_FLAGS='-fsanitize=address,undefined -fno-sanitize-recover=all'
    ...
- name: Build
  run: cmake --build build --parallel
- name: Fuzz smoke (ctest, halt on sanitizer error)
  run: ctest --test-dir build -R fuzz --output-on-failure
- name: Fuzz soak (per target; uploads current.bin/meta.txt on failure)
  run: |
    for t in dimacs gzip drup lrup lrup-binary; do
      timeout 600 ./build/synsat_fuzz $t 305419896 200000 \
        --seconds 540 --case-dir fuzz-cases/$t || exit 1
    done
```

On failure the reproducer is the `replay` command plus the saved
`fuzz-cases/<target>/current.bin` (see `meta.txt` for the cnf index);
the same `(target, seed, iterations)` arguments also replay the whole
sequence.
