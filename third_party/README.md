# Third-party helpers — provenance

`synsat` can package two optional external helper executables beside
the C++ solver executable (see "satsuma packaging" / "kissat packaging"
in the root `CMakeLists.txt`). Packaging happens only in
`SYNSAT_CPP_SOLVER=ON` builds, beside `synsat_cpp` (output name in
such a build); the default build (C solver as `synsat.exe`) packages
no helpers. The helpers are **not** built from this tree and their
binaries are **never committed** (`*.exe` is gitignored); they are passed
in explicitly (`-DSYNSAT_SATSUMA_EXE=...` / `-DSYNSAT_KISSAT_EXE=...`) or
auto-discovered from `../synsat-bench/bin/`, `build/`, or a pre-seeded
build tree. Both helpers are MIT-licensed upstream — neither is copyleft
and neither imposes a source-offer or relicensing obligation on synsat
(itself MIT, see root `LICENSE`). This file records provenance, the
vendored license texts, and build-from-source recipes; the summary
notices shipped beside a packaged C++ solver executable are in
`../THIRD_PARTY_NOTICES.md`.

Provenance evidence is the 2026-12-12 audit (binary self-reports, binary
strings, sha256 of the local binaries, and upstream tag/license lookups).
Statements marked "unverifiable" below could not be established from the
available evidence and are not guessed at.

## Provenance table

| Helper / component | Upstream | Version (evidence) | License | Shipped binary sha256 | Build recipe |
| --- | --- | --- | --- | --- | --- |
| `satsuma.exe` | [satsuma](https://github.com/markusa4/satsuma), Markus Anders | Self-reports `satsuma_version=1.4` (banner on a real run; CLI has no working `--version`). Tag `v1.4` = `d47721e53252c63a96a7db10383c4d55e296a03d`. The binary embeds no commit hash, so "built exactly from tag v1.4" is consistent but **unverifiable**. | MIT ©2026 Markus Anders — [`licenses/satsuma/LICENSE`](licenses/satsuma/LICENSE) (blob `2cdc2c355f288d9b00525263d7817475492b4579` at `v1.4`) | `d1c7cea80b2cf58a64caaf31b9e22cdc0b5853319839d8aefafb16a7fe87b860` (892,416 B; the copy at `build/satsuma.exe` is byte-identical to `../synsat-bench/bin/satsuma.exe`) | [Satsuma build recipe](#satsuma-build-recipe) |
| └ embedded `dejavu` | [dejavu](https://github.com/markusa4/dejavu), Markus Anders | Self-reports `dejavu_version=2.1`. Tag `v2.1` = `89365be6a1c080f5795a4d8e7bfd5b8133cdaaef`. Compiled into `satsuma.exe` (no separate binary). | MIT ©2025 Markus Anders — [`licenses/dejavu/LICENSE`](licenses/dejavu/LICENSE) (blob `d6c4b3c3354d4cbd0006dd1ddf74eb4c2cdf9bb5` at `v2.1`) | n/a (compiled in) | Pinned by the satsuma recipe below |
| └ embedded tsl robin headers | tsl `robin_map` / `robin_set`, Thibaut Goetghebuer-Planchon, vendored in satsuma `src/tsl/` (`robin_hash.h` / `robin_growth_policy.h` also present; the latter self-identifies as TSL_RH 1.3.0) | (vendored headers in satsuma `v1.4`; no separate upstream tag recorded) | MIT ©2017 Thibaut Goetghebuer-Planchon — [`licenses/tsl-robin/LICENSE`](licenses/tsl-robin/LICENSE), extracted from the `robin_map.h` header notice (see below) | n/a (header-only, compiled in) | Part of the satsuma tree at `v1.4` |
| `kissat.exe` | [Kissat](https://github.com/arminbiere/kissat), Armin Biere et al. | `4.0.4` (`--version`). Tag `rel-4.0.4` = `8af8e56f174b778aef3aa45af9f739b2a5f492c2` (2025-10-16); the WSL source clone used for the local build also describes as `rel-4.0.4` at that commit. | MIT (four copyright lines in the LICENSE file) — [`licenses/kissat/LICENSE`](licenses/kissat/LICENSE), byte-exact copy of the WSL clone's `LICENSE` | `3ad30131a30f0a8162180670e16c4fce22d738627ab78fd904eca5c3455269cf` (791,278 B) | [Kissat build recipe](#kissat-build-recipe) (MinGW cross-build) |

Notes:

- The recorded sha256 values identify the specific local binaries
  audited on 2026-12-12. A rebuilt helper will have a different hash;
  CMake prints the sha256 of whatever helper it actually packages in a
  `STATUS` line at configure time — trust that line for a given build.
- satsuma's `src/proof.h` (proof logging) is by Markus Anders and
  Wietze Koops, under the same satsuma MIT LICENSE.
- Neither binary carries `THIRD_PARTY_NOTICES.md` by itself: CMake copies
  `../THIRD_PARTY_NOTICES.md` beside the C++ solver executable whenever
  a helper is packaged (`SYNSAT_CPP_SOLVER=ON` builds only). Do not
  redistribute a helper bundle without it.

## Vendored license texts

| File | Source | sha256 of vendored file |
| --- | --- | --- |
| `licenses/kissat/LICENSE` (1,316 B) | WSL clone `/root/kissat/LICENSE` at `rel-4.0.4` (`8af8e56...`), copied byte-exact via the `/mnt/c/...` path; cross-checked identical to the lane copy at `kissatlane/kissat-src/LICENSE` | `0dbd8c6478aa03f62d720ed2256cf585cb93eba657201be1df217c4e920f162d` |
| `licenses/satsuma/LICENSE` (1,070 B, LF) | `git show HEAD:LICENSE` in a clone of https://github.com/markusa4/satsuma at tag `v1.4` (`d47721e...`, LICENSE blob `2cdc2c35...`) | `db45a9d3975e12d4482601a53c2b43342d6ef1bd2e10a888b294b8599b997ec3` |
| `licenses/dejavu/LICENSE` (1,070 B, LF) | `git show HEAD:LICENSE` in a clone of https://github.com/markusa4/dejavu at tag `v2.1` (`89365be...`, LICENSE blob `d6c4b3c3...`) | `46943ff10eb29930e7c9b7bd1f1ed882adf78a33ea06108dde3826c77d6f6d94` |
| `licenses/tsl-robin/LICENSE` (1,102 B, LF) | Mechanically extracted from the MIT header notice at the top of satsuma `v1.4` `src/tsl/robin_map.h` (comment markers stripped; the notices in `robin_set.h`, `robin_hash.h`, and `robin_growth_policy.h` are byte-identical after the same extraction) | `4d8849e7bee25575eed771fe93cf7a9d1f7c462fe421dbd3e3385746c28837d9` |

The kissat LICENSE file has no separate "MIT License" title line and
lists four copyright lines; use the file text (not `kissat --copyright`,
which lists only two lines) in notices.

## Satsuma build recipe

The shipped binary's original build tree (`../satsuma-src/`) no longer
exists, and its compiler/flags are **unverifiable** (empty PE
VersionInfo; no toolchain strings), so the recipe below rebuilds a
satsuma 1.4 from upstream rather than reproducing the audited binary
byte-for-byte.

1. Clone satsuma at tag `v1.4`:
   `git clone --branch v1.4 https://github.com/markusa4/satsuma.git`
2. Pin dejavu. Upstream's CMake fetches dejavu unpinned
   (`FetchContent_Declare(dejavu GIT_REPOSITORY .../dejavu.git GIT_TAG "origin/main" SOURCE_DIR src/dejavu)`).
   Override it to tag `v2.1` (commit
   `89365be6a1c080f5795a4d8e7bfd5b8133cdaaef`) — e.g. clone dejavu
   `v2.1` and pass `-DFETCHCONTENT_SOURCE_DIR_DEJAVU=<path-to-dejavu>`,
   or pre-seed `src/dejavu`, or patch `GIT_TAG` locally in your own
   clone. Do not silently edit upstream files in a tracked tree.
3. Build with upstream's CMake flow for your toolchain, then record
   the sha256 of the resulting `satsuma.exe`.
4. Package it with
   `cmake -DSYNSAT_SATSUMA_EXE=<path-to-satsuma.exe> ...` (see the root
   README "Building options" section; packaging requires
   `SYNSAT_CPP_SOLVER=ON`).

Caveat: upstream has an off-by-default `CLIQUES` CMake option that
requires user-supplied `src/cliquer/` sources (absent from the `v1.4`
tree). Audit evidence weighs toward Cliquer **not** being compiled into
the shipped binary (a `__CLIQUER` CLI token is present, as it is upstream
with the option disabled, but no cliquer function-name strings were
found), though this is **unverifiable from the binary alone** and
Cliquer's license terms were not determined. Do not enable `CLIQUES`
for a packaged helper without checking Cliquer's license first.

## Kissat build recipe

The packaged `kissat.exe` is a local MinGW cross-build of Kissat
`rel-4.0.4` (commit `8af8e56f174b778aef3aa45af9f739b2a5f492c2`) with a
small `__MINGW32__` patch set. Describe it as a locally patched build,
not pristine upstream. The final reproducible recipe is vendored at
[`kissat-4.0.4-mingw.patchset/cross6.sh`](kissat-4.0.4-mingw.patchset/cross6.sh)
(copied from the kissat-lane scratch tree, with a provenance header;
that lane's `report.md` §1b identifies `cross6.sh` as the final recipe).

Recipe outline (as in `cross6.sh`, run in WSL DebianSlim):

1. Clone Kissat at `rel-4.0.4` (the lane used the WSL clone `/root/kissat`).
2. Install the MinGW-w64 cross compiler:
   `apt-get install -y --no-install-recommends gcc-mingw-w64-x86-64`
   (GCC 12 in the lane).
3. Run `cross6.sh` (adjust its hardcoded lane paths — `/root/kissat`
   source, `/tmp/kx<SUFFIX>` scratch copies, and the final
   `/mnt/c/.../kissatlane` output copy — for a fresh reuse). It copies
   the source to a scratch tree, applies the embedded python3 patch
   block to six files, shims `x86_64-w64-mingw32-ar` as `ar` on `PATH`
   (upstream `configure` only picks the cross-ar for
   `*-linux-gnu-gcc` compilers), then runs
   `CC=x86_64-w64-mingw32-gcc ./configure --static` and
   `make -j3 kissat` (`-O3 -DNDEBUG` in the release lane build).
4. Record the sha256 of the resulting `kissat.exe` and package it with
   `cmake -DSYNSAT_KISSAT_EXE=<path-to-kissat.exe> ...`.

The patch set (all in `cross6.sh`'s embedded python3 block; POSIX paths
untouched) patches, per the kissat-lane report §1b:

| File | Patch | Why |
| --- | --- | --- |
| `src/handle.c` | Guard 3 uses of `SIGALRM` with `#ifndef __MINGW32__` | MinGW has no `SIGALRM` (upstream `handle.h` already guards the name table, but `handle.c` uses it unguarded) |
| `src/application.c` | No-op `alarm()` stub under `#ifdef __MINGW32__` | MinGW has no `alarm()`; side effect: kissat `--time=` is a no-op in this build — enforce time budgets by killing the subprocess |
| `src/resources.c` | Guard `<sys/resource.h>` / `getrusage` (return 0); RSS stub | Stats-only code unavailable under MinGW |
| `src/watch.h` | `bool binary : 1` → `unsigned binary : 1` (×2 structs) | MS bitfield ABI: a `bool` bitfield gets its own storage unit, breaking raw tag punning |
| `src/clause.h` | 8× `bool flag : 1` → `unsigned flag : 1` in `struct clause` | Same cause: the header word must pack into one `unsigned` |
| `src/file.c` | `fopen(..., "r"/"w")` → `"rb"/"wb"` (incl. pipe modes) | Windows text mode inserts `0x0D` before `0x0A` in binary proof output |

Nothing in the patch set is WSL-specific; a Windows-native MinGW
(MSYS2/WinLibs) reproduction needs only the same patches plus that
toolchain's `sh`/GNU-make.

### Vendored build (`SYNSAT_KISSAT_VENDORED=ON`)

When the root option `SYNSAT_KISSAT_VENDORED` is ON (default OFF),
Kissat `rel-4.0.4` is built from the vendored sources in
[`kissat/`](kissat/README.md) instead of needing the MinGW
cross-build above; this recipe supersedes the MinGW cross-build
when the option is ON. Provenance: upstream commit
`8af8e56f174b778aef3aa45af9f739b2a5f492c2`, source tarball (532,688 B)
sha256
`9268b6daaf76ea34ea9da503338beddc5539eb783d1a83a37a7af2a028f3b236`,
vendored `kissat/LICENSE` byte-exact (sha256
`0dbd8c6478aa03f62d720ed2256cf585cb93eba657201be1df217c4e920f162d`,
identical to `licenses/kissat/LICENSE`). The vendored `src/` carries
the 14-file MSVC patchset applied in-tree (recorded at
`kissat/patches/kissat-4.0.4-msvc.patchset.diff`); following the
`kissat-4.0.4-mingw.patchset/` precedent, that directory is the
provenance record for the in-tree build while `cross6.sh` remains
the record for the external helper binary. Build with
`cmake -DSYNSAT_KISSAT_VENDORED=ON ...`: it produces `kissat_lib`
(static, IPASIR; the kissat-wrapper main slice solves in-process
through it and needs no helper binary) and `kissat_vendored` (the
upstream executable, output name deliberately not `kissat` so
build-tree helper auto-discovery cannot silently package it;
MSVC builds need its `/STACK:8388608` link option). Proof-emitting
lanes stay on a kissat binary (IPASIR has no proof sink), and the
default OFF build is unchanged (subprocess discovery as above).
Caveats: vendored TUs build `/W4` without `/WX` (MSVC) / `-Wall`
without `-Werror` (GCC) by design — upstream `/W4` noise must not
be fatal; under MSVC the vendored exe reads plain CNF only
(upstream compiles the compressed-input pipes out there; synsat
decompresses before invoking helpers anyway).

## Unverifiable from available evidence (do not guess)

1. Exact satsuma upstream commit / dejavu commit baked into the shipped
   binary (it self-reports 1.4/2.1 only; upstream's dejavu fetch is
   unpinned `origin/main`; the local `satsuma-src` tree is gone). Tag
   match is consistent, not proven.
2. Compiler/flags used for the shipped `satsuma.exe` (no toolchain
   strings; empty PE VersionInfo; only `KERNEL32.dll` import strings).
3. Whether satsuma was built with optional Cliquer support (evidence
   weighs against; cannot be excluded from the binary alone). Cliquer
   license NOT determined.
4. Statically linked runtime-library notices for both shipped exes
   (MinGW/libstdc++/CRT etc.) — needs a dedicated runtime-provenance
   check before any public binary release.
5. The original satsuma build recipe (see above); the kissat patch set
   **is** recovered (`cross6.sh`, above).

## Sources

- Audit: local binaries (`--help`/`--version`/`--copyright`, banner
  probes, strings, sha256), local WSL clone `/root/kissat`
  (`rel-4.0.4` @ `8af8e56...`), kissat-lane scratch tree
  (`cross6.sh`, lane `report.md` §1b), upstream GitHub tag/license
  lookups at the tags cited above.
- Upstream: https://github.com/markusa4/satsuma ,
  https://github.com/markusa4/dejavu , https://github.com/arminbiere/kissat
