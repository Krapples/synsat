# Vendored Kissat — provenance

Vendored copy of [Kissat](https://github.com/arminbiere/kissat):

- Upstream: Kissat `rel-4.0.4`, commit
  `8af8e56f174b778aef3aa45af9f739b2a5f492c2` (tag `rel-4.0.4`),
  `VERSION` file = `4.0.4`.
- Source archive:
  `https://github.com/arminbiere/kissat/archive/8af8e56f174b778aef3aa45af9f739b2a5f492c2.tar.gz`,
  532,688 B, sha256
  `9268b6daaf76ea34ea9da503338beddc5539eb783d1a83a37a7af2a028f3b236`
  (540 entries; re-verified against the experiment copy when
  vendoring).
- `LICENSE` here is byte-exact upstream (1,316 B, sha256
  `0dbd8c6478aa03f62d720ed2256cf585cb93eba657201be1df217c4e920f162d`),
  identical to `../licenses/kissat/LICENSE`.
- Layout kept: `src/` (205 files: 93 `.c` + 112 `.h`, including the
  checked-in `src/config.h` stub), `LICENSE`, `VERSION`,
  `CMakeLists.txt` + `build.h.in` (synsat-side build integration,
  adapted from the vendoring-experiment prototype), and `patches/`.
- Excluded from the upstream archive: `.git` metadata, `test/`,
  `scripts/`, `configure`, `makefile.in`, `src/configure` (a symlink
  to `../configure`; the upstream build system is superseded by
  `CMakeLists.txt` here — TU lists were derived from
  `makefile.in`), and all other non-`src/` files. Nothing in `src/`
  needed by the library or the `kissat_vendored` executable is
  excluded.

## MSVC patchset (applied in-tree)

The vendored `src/` carries the 14-file MSVC patchset from the
vendoring experiment (`Temp/opencode/team-audit/kissat-vendor-report.md`
§2.3). The recorded diff is
[`patches/kissat-4.0.4-msvc.patchset.diff`](patches/kissat-4.0.4-msvc.patchset.diff)
(17,371 B, sha256
`94add95dba1e85093e93d7f995784066f51c51efd551b92adaf72bc08d8d0033`;
its paths are the experiment scratch paths — apply with path
stripping, or diff against the pristine tarball extraction).
Following the precedent of `../kissat-4.0.4-mingw.patchset/`, the
`cross6.sh` MinGW recipe remains the record for the external helper
binary; this patchset is its MSVC generalization plus MSVC-only
fixes. Every hunk is a guarded portability shim (bitfield ABI,
endian detection, missing headers/builtins); there are zero
algorithmic changes. Per-file justification is in the experiment
report §2.3 and in `../README.md` ("Kissat build recipe").

To re-derive the vendored tree from the archive: extract the
tarball, apply `patches/kissat-4.0.4-msvc.patchset.diff` (strip the
scratch-path prefixes to `src/`), then copy `src/`, `LICENSE` and
`VERSION` here, deleting the `src/configure` symlink.

## Build

Enabled by the root build with `-DSYNSAT_KISSAT_VENDORED=ON`
(default OFF). Targets: `kissat_lib` (static library, IPASIR) and
`kissat_vendored` (executable; output name deliberately not
`kissat`, so build-tree helper auto-discovery cannot silently
package it). See `../README.md` for the recipe and caveats
(compressed-input pipes are compiled out under MSVC upstream).
