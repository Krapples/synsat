# Changelog

All notable changes to synsat are documented here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/); versioning
follows [Semantic Versioning](https://semver.org/spec/v2.0.0.html) with
the 0.x caveat in `docs/LIBRARY_API.md` (the `Stats` layout may change in
any 0.x release). Release procedure: `docs/RELEASING.md`.

## [Unreleased]

### Added

- Opt-in `--exploratory-symmetry ABS_PATH` exploratory symmetry mode and
  `--exploratory-report FILE` (requires `--exploratory-symmetry`).
  `ABS_PATH` must be an absolute existing executable path to a
  Satsuma-compatible helper (relative or PATH-only names exit 2); no
  helper is bundled. Before internal CDCL, the helper runs on the
  original CNF (`fix --file <cnf> --out-file <temp>`), with its stdout
  streamed to a temp file and all temp files cleaned up. Only helper
  success plus a parseable empty-clause rewrite counts as an unverified
  refutation: `synsat` then prints `s UNKNOWN` (exit 0),
  `trust_tier:"unknown"`, no proof artifact, and one stderr line
  `c exploratory-symmetry: ... UNVERIFIED REFUTATION (SR/VeriPB proof, no contracted DRUP/LRUP replay)`.
  It never emits exit 20 or proof-backed/certified status from an
  exploratory refutation, even under `--certified`/`--proof`. A
  SAT/non-empty rewrite, helper error, timeout or missing helper falls
  through to the unchanged internal solve. The optional report writes
  one structured JSON line with helper path, outcome, transform stats,
  `proof_file:null` and elapsed time. Without the flag, every behavior,
  exit code, stderr, stdout, JSON key set/order, stats, proof flags and
  golden tests remain byte-identical; the flags are outside the frozen
  93-name registry and appear in separate `--help` sections.

- Opt-in `--large-id-engine ABS_PATH` direct external admission for
  DIMACS inputs exceeding the `1<<24` dense-variable cap. Engages only
  when the flag is supplied with an absolute executable path AND the
  declared header count or a clause literal exceeds the cap, detected
  before dense internal state is allocated; the engine receives the
  original CNF bytes (stdin is stream-copied to a temporary file and
  cleaned up). A SAT model is emitted (exit 10) only after an
  independent streaming check against every clause of the original CNF;
  external UNSAT, uncertified verdicts, bad models, missing engines and
  timeouts report `s UNKNOWN` (exit 0), never exit 20. JSON keys/order,
  exits, stats and default dense-cap behavior (warning + exit 2) are
  unchanged when the flag is absent; with admission engaged, internal
  counters are zero (opt-in Level B divergence) and admission telemetry
  goes to stderr. The flag is outside the frozen 93-name registry, so
  `--help` gains a separate opt-in section and registry/completion
  parity tests stay unchanged.
- Documented the opt-in competition-grade profile `synsat --inprocess
  --substitute <cnf>` in the README, man page (`OPT-IN PROFILES`) and
  `docs/LIBRARY_API.md`. No new aggregate flag: both flags already
  exist and the default trajectory/proof semantics are untouched.
- Per-phase ns timers behind opt-in `--phase-timing` (plain CDCL only;
  default off, no search/default change): `CfStats` grows
  append-last 114 -> 119 with `propagate_ns`, `minimize_ns`,
  `reduce_database_ns` (inclusive of GC, exclusive of proof recording),
  `garbage_collect_ns` (subset of reduce; never sum the two), and the
  `phase_timing_enabled` latch. `--stats-json` emits the 5 keys iff
  the latch is set, so off-state output is unchanged. The fields are
  diag-only in the sized C/Python API (diag 96 -> 101 fields, 840 B);
  the legacy 114-field `SynsatStats`/`synsat_get_stats` stays frozen.
- Sized stats C API: `synsat_get_stats_sized` +
  `synsat_stats_schema_version` serving frozen core (18 fields) and
  evolvable diag (101 fields incl. the phase timers above) schemas behind a 4-word header; legacy
  114-field `SynsatStats`/`synsat_get_stats` frozen byte-for-byte.
  Python: optional-symbol loading, `get_core_stats()` /
  `get_diag_stats()` / `stats_dicts()`. `--stats-json` gains additive
  `"stats_schema":1`. No search/default change.
- `--require-proof` CLI alias of `--certified` (same internal
  proof-backed requirement, plus reporting-only `require_proof` in
  `--stats-json`/`--print-config`). The guarantee is UNSAT-only: under
  `--certified`/`--require-proof` an UNSAT without a proof-backed tier
  is demoted to UNKNOWN/exit 0 (`require_proof_demoted:true` in
  stats-json, no proof file written) instead of being emitted
  unverified; SAT `--no-model`/truncated stays exit 10 unverified
  (check `model_emitted:true` for a witness). No default or library/
  ABI change; no new exit codes.

### Removed

- The legacy C++ solver, libraries, checker programs, synthesis
  frontend and tests (`cdcl/`, `certificates/`, `synthesis/`,
  `bindings/synsat_c_api.cpp`, the C++ test files and examples) are
  deleted; the build is C-only (`project(... LANGUAGES C)`).
  `synsat.exe`, `synsat_synth` and all seven checkers are the C
  implementations under their canonical names. The pre-deletion
  tree remains on branch `legacy/cpp-synsat`.
- Options removed: `SYNSAT_CPP_SOLVER`, `SYNSAT_CFULL`, `SYNSAT_CP_*`,
  `SYNSAT_WERROR` (the C targets build warnings-as-errors by
  default). `build.ps1 -CppSolver` / `-NoCfull` are deprecated
  no-op stubs for one release (they warn and build the default).
  Native at-most-one constraints are no longer offered (use the
  pairwise CNF expansion); synthesis `--portfolio>1`, fence flags,
  `--auto` and cube-proof packages remain unimplemented (exit 2,
  as in the C build before this change). The standalone C++ fuzz
  harness (`tools/fuzz/`) was dropped with the tree; hostile-parser
  coverage is the `test_cf_io` vectors and cfcert malformed suites.

### Changed

- Library export break (13A4): the exported CMake targets are now
  `synsat::cfull_lib`, `synsat::cfcert_lib`, `synth_c_lib` (as
  `synsat::synth_c_lib`) and the static `synsat::synsat_c_api`
  (plus the unchanged opt-in `synsat::synsat_c_api_shared`), replacing
  `synsat::synsat_core` / `synsat::synsat_certificates`; the generated
  version header is `<synsat/version.h>` (macros only). `build.ps1
  -CppSolver` / `-NoCfull` are deprecated no-op stubs (warn and build
  the default C-only build). See `docs/LIBRARY_API.md`.
- Docs split: exploratory research findings moved verbatim from
  `docs/EVIDENCE.md` to new `docs/RESEARCH.md` (indexed from
  `docs/EVIDENCE.md`); the load-bearing ledger content is unchanged.

## [0.10.0] - 2026-12-19

First release packaged as a library (see `docs/LIBRARY_API.md`), seeded
from the Wave 119–137 feature waves.

### Added

- Library packaging: exported CMake targets `synsat::synsat_core` and
  `synsat::synsat_certificates` (plus `synsat::synsat_c_api_shared` when
  `SYNSAT_BUILD_SHARED_C_API=ON`), installed headers flat under
  `include/synsat/`, generated `<synsat/version.hpp>`, and a
  `synsatConfig.cmake` package (`find_package(synsat CONFIG REQUIRED)`).
  Synthesis stays merged into `synsat_core` (no separate target/option).
- `SYNSAT_BUILD_CLI` option (default ON top-level, OFF when embedded via
  FetchContent/subdirectory) guarding all executables and their
  packaging; `BUILD_TESTING` now comes from `include(CTest)`.
- C API additions (additive, 25 symbols total): `synsat_version()` and
  `synsat_stats_size()`, with Python `ctypes` wrappers of the same names.
- Partition-Farkas family as a competitive lane, default ON (Wave 121–122;
  kill switch `SYNSAT_NO_FARKAS_LANE=1`), including the weighted Farkas
  producer/lane (Waves 127/129) and the staged Farkas lane (Waves 123/125).
- GF(2) Tier-C dependency certificates: standalone checker (Wave 130) and
  xor-gauss producer wiring so GF(2) inconsistency refutations are
  proof-backed (Wave 131).
- Lane observability in `--stats-json` (per-lane conflicts/wall/outcome,
  `enc_*` encoding summary, satsuma telemetry; Waves 132–133) and the
  `--diagnose` screen mode (Wave 134).
- `SYNSAT_KISSAT_PROOF_FRACTION` env knob for the proof-lane partition
  (default 0.7 unchanged; Wave 135).
- LP-guidance platform: env-gated (`SYNSAT_LP_GUIDE`) prototype wiring
  (Wave 136; default off, bit-identical when off).
- Observational counters: SD0 role census counters, GE work counters and
  Farkas abstain histogram (Wave 124), phi/lambda checker counters
  (Wave 126), and the env-gated structural decision census (Wave 119).
  All are additive `Stats` fields; verdicts unchanged.

### Fixed

- Linux test fixes (Wave 137): binary-mode CNF writer + LF hash pin in
  the test harness, exec-error pipe for could-not-start, and race-winner
  stdout normalization. Both Windows and Linux suites green (28/28).

### Notes

- Historical evidence/artifacts that record the 0.9.0 binary (e.g.
  `tools/frozen30/manifest.json`, `docs/EVIDENCE.md`) are intentionally
  unchanged: they describe the binary they were measured with.
