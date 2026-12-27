# Releasing synsat

Checklist for a `vX.Y.Z` release. The `release.yml` workflow automates
the build/package/upload steps on tag push; this file is the human gate
around it.

## 1. Before tagging

- [ ] Tree green on a clean top-level build:
      `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release`,
      `cmake --build build`, `ctest --test-dir build --output-on-failure`
      (Windows: `.\build.ps1`). Record the test count.
- [ ] Library-only path green: configure with `-DSYNSAT_BUILD_CLI=OFF`,
      build, run the (reduced) ctest subset.
- [ ] Install smoke: `cmake --install build --prefix <prefix>`, then
      configure `tests/consumer/` with `-DCMAKE_PREFIX_PATH=<prefix>`
      only, build, and run `cpp_solver` / `c_api` (version and
      stats-size output must match the release version).
- [ ] Shared C API spot-check (when the C API surface changed):
      `-DSYNSAT_BUILD_SHARED_C_API=ON`, list DLL exports
      (`dumpbin /EXPORTS` on MSVC) and confirm the expected symbol set.
- [ ] `CHANGELOG.md`: move `[Unreleased]` entries under a new
      `[X.Y.Z] - YYYY-MM-DD` heading; keep the Keep-a-Changelog format.

## 2. Version bump

- [ ] `project(synsat VERSION X.Y.Z …)` in `CMakeLists.txt` (single
      source; `<synsat/version.hpp>`, `synsat_version()`, the CMake
      package version file, and CPack all derive from it).
- [ ] Note the default `synsat.exe` is the C solver (`cfull/`), whose
      `--version` output is a hardcoded string in `cfull/cf_main.c`
      (`synsat version 0.1.0 git unknown build unknown`) that does NOT
      derive from `project(... VERSION ...)`; the C++ solver's
      (`synsat_cpp`) does. Decide whether the C string needs updating
      for this release.
- [ ] Grep the tree for the old version string. Update live pins only;
      historical evidence (frozen-corpus manifest, evidence reports)
      stays as recorded.
- [ ] If `Stats` fields were added/removed, bump
      `kStatsFieldCount` for C++ `Stats` (the `static_assert`s enforce
      the arity; `SYNSAT_STATS_FIELD_COUNT` stays at the frozen legacy
      114), run `tools/check_stats_mirrors.py`
      (must PASS), classify any new field core/diag (sized-schema bump
      rules in `docs/LIBRARY_API.md`; legacy 114 never grows), and note
      the ABI change in the changelog.

## 3. Tag and publish

- [ ] Commit the bump + changelog on the release branch; merge per repo
      practice. No tags are cut from a dirty or untested tree.
- [ ] `git tag -a vX.Y.Z -m "synsat X.Y.Z"` and push the tag.
- [ ] Confirm the `release.yml` run: Windows + Linux build/test, install,
      CPack archives (TGZ on Linux, ZIP on Windows), SHA-256 sums, and
      the GitHub release created with the changelog section as notes.
- [ ] Download one archive per platform, install it to a scratch prefix,
      and re-run the consumer proof against it before announcing.

## Rollback

- If a release is bad: delete the GitHub release and the `vX.Y.Z` tag,
  fix forward in a new patch version. Never move a published tag.
  Consumers pin `find_package(synsat X.Y)` (SameMajorVersion), so a
  corrected `X.Y.(Z+1)` is picked up without CMake changes.
