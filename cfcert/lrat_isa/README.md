# `lrat_isa`

This directory holds the retained Isabelle/HOL LLVM export for SynSat's native
command-line integration of the verified LRUP checker. The C17 wrapper is
`cfcert/cf_lrat_glue.c` (Phase 12 port of the former C++ wrapper, which remains
untouched in `certificates/lrat_isa/` until the Phase 13 deletion; the export
copies in the two directories are duplicates during the transition, and this
`cfcert/lrat_isa/` copy is the one the C build compiles). The generated LLVM body
and support code are copied from `lammich/lrat_isa` at commit
[`99b832b501f473f7890f20b99755b5ace86eae48`](https://github.com/lammich/lrat_isa/tree/99b832b501f473f7890f20b99755b5ace86eae48);
the exported `.ll` file is kept byte-for-byte
unchanged (SHA-256 `AA7C8637968EAA749024B4CB85E59637FE4F0B7D2A00D4047EAE4FEA5BC8BCD1`). The
upstream MIT license is included here. Provenance (2026-12-27): the file was re-fetched from
`code/lrat_isa_export.ll` at the commit above
(`https://raw.githubusercontent.com/lammich/lrat_isa/99b832b501f473f7890f20b99755b5ace86eae48/code/lrat_isa_export.ll`)
and hashes identically to the checked-in copies; the hash recorded here before
that check (`6af98ec2...`) was stale.

## Native Windows build

The Windows wrapper uses `CreateFileMappingW` for read-only CNF mapping and streams the proof
through the exported `fread_from_proof` callback. It has no Boost or WSL dependency. The only
additional build tool is a native LLVM Clang compiler; Visual Studio supplies the C compiler
and linker for the wrapper. CMake compiles the unchanged LLVM export to a Windows x64 COFF object
with the MSVC target triple, then links it with the C glue (`cfcert/cf_lrat_glue.c`,
`lib_isabelle_llvm.c` compiled directly as C, the cfcert cube flattener via
`cfcert_lib`, and `cfull/cf_tempfile.c` for the cube-mode temporary proof). The C
glue requires `SYNSAT_CFULL=ON` (the default) in the root build; a standalone
`cmake -S cfcert -DSYNSAT_BUILD_LRAT_ISA=ON` build also works.

The native target was built and exercised with LLVM Clang 23.1.7 x64 and Visual Studio 18/MSVC.
The official LLVM archive SHA-256 used for that validation was
`525654af41500b4ead89a02f1657d23fc1351ffb3950a936155fd19bf77c5322` from the
[official LLVM 23.1.7 release](https://github.com/llvm/llvm-project/releases/tag/llvmorg-23.1.7).

```powershell
cmake -S synsat -B synsat/build `
  -DSYNSAT_BUILD_LRAT_ISA=ON `
  -DSYNSAT_LRAT_ISA_CLANG="C:/Program Files/LLVM/bin/clang.exe"
cmake --build synsat/build --config Release --target lrat_isa --parallel 8
ctest --test-dir synsat/build -C Release -R 'lrat_isa|cube_lrup_flatten'
```

Set `SYNSAT_LRAT_ISA_CLANG` to the path of the native `clang.exe` installation. The option is
off by default, so ordinary SynSat builds do not require LLVM.

## Native validation

The optional target built with the compiler above. Both CTest fixtures passed: the checker accepted
a valid proof and rejected a bad propagation hint. On the retained hard NPN4 `0x1669`, `k=9`
certificate, the native executable accepted the 197,736,228-byte binary proof and rejected the
full corrupted proof. Converting the 425,152,022-byte ASCII proof with SynSat's native converter
reproduced the checked binary proof SHA-256 exactly; `synsat_lrat_isa.exe` accepted that output.
Five proof-only CTests now cover valid/corrupted single-chain proofs and valid/corrupted cube
packages, plus the flattening API. The three retained 2,475-cube XOR4 `k=8` packages also passed
both `synsat_cube_check` and the native `lrat_isa` adapter. After removing a duplicate flattened
proof replay, removing an intermediate parser copy, and preserving safe worker deletions,
end-to-end Windows times were 1.869–2.273 s with 162.9–198.3 MiB peak RSS. Exact hashes,
before/after measurements, and Sol's review disposition are in the
native cube-package result record
(`benchmarks/results/synsat/proof-verification-baseline-20261203/cube-package-lratisa-native.json`,
not present in this tree).
No SAT solver was run for these checks.

## Checking a SynSat proof

For a single proof chain, the checker takes the exact CNF and binary LRUP proof paths:

```powershell
synsat/build/Release/lrat_isa.exe proofs/xor4.k8.cnf proofs/xor4.k8.lratb
```

To check a SynSat custom multi-cube package on Windows, use:

```powershell
synsat/build/Release/lrat_isa.exe --cube-lrup proofs/xor4.k8.cube-lrup
```

`synsat_synth --lrup-binary-prefix` writes the same package in binary (`.cube-lrupb`, header
`SYNSAT-CUBE-LRUP-B1`): about a quarter of the ASCII size and much faster to parse. The checker
detects the format from the header, so the command is the same.

After adaptive cube splitting, a package may list cubes of different depths: a cube of depth d
fixes only the first d selector groups. Such packages use format 2 (`SYNSAT-CUBE-LRUP-2`, or
`SYNSAT-CUBE-LRUP-B2` in binary), which lists each cube as its depth and index. The coverage
refutation then walks the cube tree: every prefix that no listed cube covers gets its exclusion
from its children's exclusions and the next group's at-least-one clause, down to the empty clause
at the root, so `lrat_isa` checks the same kind of steps as before.

With `--cube-share`, workers exchange short learned clauses over the common variables. Such
packages use format 3 (`SYNSAT-CUBE-LRUP-3`, or `-B3` in binary). That is format 2 plus an
import table per part: each import names the part's addition and the source part's addition with
the same clause. The imported step has no hints. Flattening interleaves the parts so that the
source's derivation comes first, points the importer's uses at that derivation, and drops
deletions of shared clauses. Cyclic or mismatched imports are rejected. `lrat_isa` therefore still
checks the derivation of every shared clause. A part that only exports may list no cubes.

The native adapter validates the package structure, clause references and exhaustive selector
coverage, gives each worker's private variables a disjoint range, builds the selector-coverage
refutation, serializes the flattened proof as binary LRUP to a temporary file, and checks the
resulting CNF/proof pair with the exported `lrat_isa` checker. It does not run SynSat's own
checker on each worker first: `lrat_isa` checks every flattened worker step itself
(`cube_certificate` still runs SynSat's checker on the whole package). The temporary proof is removed when the process exits. This
is an adapter into `lrat_isa`; the Isabelle-exported checker itself still accepts standard CNF and
binary LRUP, not SynSat's package syntax.

For an existing ASCII LRUP proof, convert it first with SynSat's converter:

```powershell
synsat/build/Release/lrup_binary.exe proofs/input.k8.lrat proofs/input.k8.lratb
synsat/build/Release/lrat_isa.exe proofs/input.k8.cnf proofs/input.k8.lratb
```

`lrat_isa` verifies the exact DIMACS CNF and binary LRUP certificate. That result does not prove
that a synthesis encoding matches a separately stated circuit model. The Isabelle proof theories
are the upstream formalization; this target compiles their checked-in LLVM export and does not
rebuild Isabelle.

Only the exported checker is covered by the Isabelle theorem. The native command-line wrapper and
OS file-mapping layer are ordinary C integration code; the CTest valid/corrupted controls and
large proof replay exercise that boundary. The exported checker binary itself was built from the
checked-in LLVM export; the Isabelle theories were not rebuilt for this integration.

Phase 12 (2026-12-27): the wrapper was ported from C++ (`certificates/lrat_isa/main.cpp`)
to C17 (`cfcert/cf_lrat_glue.c`) with identical CLI, output, and exit-code contract,
parity-checked against the C++ oracle build on the `tests/data/lrat_isa` goldens,
corrupt/truncated controls, stdin mode, and the XOR3 binary cube package (see the
Phase 12 lrat report). One documented divergence: argv paths go through the narrow
ANSI codepage on Windows (the C++ wrapper used wide `wmain` paths), matching the
rest of cfcert/cfull; ASCII test paths are unaffected.
