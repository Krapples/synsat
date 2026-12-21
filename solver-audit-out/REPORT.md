# Solver weakness audit (phase 1, audit only)

Scope: `cdcl/`, `certificates/`, `synthesis/`, `bindings/`, plus
`docs/EVIDENCE.md` open/deferred items and the README trust contract.
Tree state at audit time: HEAD `f51c30d` plus unintegrated squad hunks
(grouped-help, print-config helper paths, docs split, ci flags).
No source files changed by this audit; all findings are `file:line`
evidence read from the tree above.

Moratorium compliance (applies to every performance finding below):
solver tuning is closed (`docs/EVIDENCE.md:143-145` — reopen only with
counter evidence predicting >=20% effect on >=20 instances);
promotion requires solve-at-cap evidence on >=20 instances
(`docs/EVIDENCE.md:165-166`); GPU is archived
(`docs/EVIDENCE.md:157-158`) and AMO native-path work is NO-GO final.
Tuning ideas are flagged with their evidence bar, not implemented.

Categories: correctness / proof / performance / feature / robustness.

## Ranked findings

### F1 [proof, high] Default UNSAT verdicts are UNVERIFIED — proof recording is opt-in

- Evidence: `README.md:80` (plain CDCL, no proof flag => UNVERIFIED,
  tier `unverified`, `c UNVERIFIED` on stdout);
  `cdcl/main.cpp:236-239` (`derive_trust_tier` returns Unverified
  unless a proof was recorded/verified); `docs/LIBRARY_API.md:117-118`
  (plain `synsat::Solver` UNSAT with no proof enabled is UNVERIFIED).
- Impact guess: the load-bearing claim of a SAT solver is UNSAT, and
  the default/library-default path produces an unchecked verdict.
  Users who script exit code 20 as "proved UNSAT" get an unverified
  answer unless they discover `--lrup`/`--certified`. Competitors
  (CaDiCaL/Kissat) emit DRUP/LRAT proofs as a first-class default
  workflow; here the safe path is a flag buried in the trust matrix.
- Improvement: make proof recording the default for the CLI plain
  path (or at minimum print the stats-json `trust_tier` prominently
  and add a `--require-proof` alias documented in quickstart).
  Moratorium note: flipping the default is performance-affecting;
  measure proof overhead (`proof_record_ns`, `cdcl/synsat.hpp:127`)
  on frozen30 first — bar: >=20 instances, and if overhead is
  >=20% anywhere, keep opt-in but fix discoverability instead.

### F2 [proof/feature, high] Transform lanes refuse proof options instead of fencing and re-solving

- Evidence: `README.md:85-87` (`--symmetry`, `--feature-transform`,
  `--binary-factor`: proof options refused, exit 2, UNSAT UNVERIFIED);
  `cdcl/synsat_options.hpp:345,354` (same refusal in help text);
  contrast `cdcl/main.cpp:2581-2601` where `--certified` fences these
  lanes off and solves proof-backed instead of refusing.
- Impact guess: a user who runs `--symmetry --lrup` (a natural
  combination: fast symmetry breaking + certificate) gets a usage
  error rather than a proof-backed answer. The competitive path
  already implements the better UX (discard + re-solve,
  `cdcl/main.cpp:2684`); the sequential transform modes do not
  inherit it.
- Improvement: unify sequential transform modes with the
  `--certified` fencing semantics (warn, fence, proof-solve) rather
  than exit 2. Not tuning; no moratorium bar. Longer term, a
  checker-verifiable transformation certificate for symmetry
  breaking would close the gap properly, but that is a research
  item, not a quick flag change.

### F3 [performance/proof, high] Proof-requested competitive UNSAT wins are discarded and re-solved from scratch

- Evidence: `README.md:82,234-238` (competitive UNSAT candidates
  discarded, re-solved with proof recording; portfolio speed traded
  away by design); `cdcl/main.cpp:2769-2770` ("LRUP requests keep the
  discard+re-solve path (no DRUP->LRUP conversion exists in-tree)");
  `cdcl/main.cpp:3994-4058` (only Farkas/GF(2)-verified and
  kissat-proof-lane wins are retained; other lanes re-solve).
- Impact guess: on instances where a specialist/transform lane wins
  in seconds, a `--lrup` request throws the win away and the
  sequential proof solve may time out — the user pays full price
  for asking for a certificate. This is the single largest
  trust-vs-speed cliff in the product.
- Improvement: (a) DRUP->LRUP transcoding in-tree (named missing at
  `main.cpp:2770`); (b) retain verified lane proofs generally, as
  already done for Farkas (`main.cpp:4005-4020`) and GF(2)
  (`main.cpp:4663-4667`), for lanes that can produce checkable
  derivations. Moratorium note: infrastructure, not tuning;
  evidence bar is round-trip checker tests (existing
  `tests/lrat_isa_roundtrip.cmake` pattern), not solve counts.

### F4 [performance, high — moratorium-gated] Plain CDCL is far behind competitive mode; clean builds silently lose the kissat lane

- Evidence: `README.md:243-245` (frozen30: competitive 27/30,
  plain sequential 14/30); `docs/EVIDENCE.md:161-164` (audit grades
  solver C, "zero net plain solves in 31 waves");
  `CMakeLists.txt:418-425` (missing kissat helper is a WARNING only;
  build succeeds, lane unavailable); `CMakeLists.txt:370-372` same.
- Impact guess: a fresh builder gets the 14/30 solver while docs
  headline 27/30. The headline number requires two external helpers
  (`README.md:240-243` precondition) that a default build does not
  package (kissat) or packages only from a sibling bench dir
  (satsuma, `README.md:121`).
- Improvement candidates are exactly the OPEN items moratorium
  already lists — `docs/EVIDENCE.md:75-76`: shrink >56, faithful FO,
  LRB A2/A3, gated vivify-only, reuse-alone, substitute lane-scoped
  (gus 0.8085x, below bar). **Each reopens only with counter
  evidence predicting >=20% effect on >=20 instances**
  (`docs/EVIDENCE.md:143-145`) and solve-at-cap promotion evidence
  (`docs/EVIDENCE.md:165-166`). Do not implement on spec.
  Non-tuning fix available now: make a helper-less build's
  `--print-config`/help state the degraded lane set loudly (lane
  booleans are requested-previews, not admission).

### F5 [feature/correctness, medium-high] C API and Python bindings cannot return UNSAT cores or LRUP proofs; IPASIR shim is partial

- Evidence: C++ `Solver` exposes `assumption_core()`
  (`cdcl/synsat.hpp:530`), `last_core_reference()` (`:534`) and
  `take_lrup_refutation()` (`:567-570`), but the 25-function C API
  (`bindings/synsat_c_api.h:213-236`) has no core/LRUP accessor —
  only DRUP text via `synsat_copy_proof` (`:231`);
  `bindings/python/synsat.py:27-29` ("the C API has no LRUP
  accessor"); IPASIR gaps documented at `synsat.py:619-626` and
  `NotImplementedError` bodies at `:703-719`
  (`ipasir_status`, `set_learn`, `set_terminate`).
- Impact guess: library embedders doing incremental solving (the
  main reason to embed a solver) cannot retrieve failed-assumption
  cores and cannot obtain compact LRUP proofs — only bulky DRUP
  text. CaDiCaL/Kissat IPASIR exposes cores and learn callbacks;
  embedders comparing solvers will find synsat feature-incomplete.
  Related footgun: C-API empty clause is a silent no-op
  (`bindings/synsat_c_api.h:170-176`) while a DIMACS empty clause
  makes the solver UNSAT — same input shape, opposite semantics.
- Improvement: add `synsat_copy_core` / LRUP accessor to the C API
  (additive, fits the 0.x ABI policy at
  `bindings/synsat_c_api.h:196-207`), mirror in Python, implement
  `ipasir_status` on top. Not tuning.

### F6 [feature, medium] `.xz` CNF input is rejected; the project's own frozen corpus ships `.cnf.xz`

- Evidence: `cdcl/decompress.hpp:38-42` (`.xz` detected and rejected,
  no liblzma by design); `README.md:190-192,280-281` (corpus files
  must be decompressed externally before solving).
- Impact guess: every frozen30 run starts with an external
  `xz -d` step; users cannot pipe the corpus format directly.
  Competitor toolchains and benchmark harnesses standardise on
  `.cnf.xz`, so synsat is the odd one out in its own benchmark
  pipeline (gzip is handled natively, `decompress.hpp:27-36`).
- Improvement: optional `SYNSAT_WITH_XZ` CMake option linking
  liblzma (off by default to keep the no-dependency build), or
  spawn `xz -d` via the existing `external_process` machinery.
  Not tuning.

### F7 [proof/robustness, medium] The formally verified checker is off by default; default trust rests on self-check

- Evidence: `CMakeLists.txt:498-499` (`SYNSAT_BUILD_LRAT_ISA` OFF;
  needs clang, `:515` fatal if missing); `README.md:178` same;
  round-trip checker tests exist only under that option
  (`CMakeLists.txt:642-661`).
- Impact guess: "proof-backed" in the default build means the
  solver's own C++ checker (`certificates/lrup_check.*`) accepted
  the proof — the Isabelle-verified `lrat_isa` checker that would
  make the claim independent is opt-in and rarely built. Audit
  grade "trust C+ external" (`docs/EVIDENCE.md:161-162`) reflects
  exactly this.
- Improvement: build `lrat_isa` in release packaging (helpers are
  already packaged beside the exe, `README.md:121-123`) and run
  the round-trip tests in CI. Infrastructure, not tuning.

### F8 [proof, medium] Synthesis minima can rest on archived, unchecked solver verdicts

- Evidence: `synthesis/synthesis.hpp:222-223` ("Historical
  >=4-input solver verdicts are NOT proof checked. Explicit
  opt-in."); `README.md:89-90` (minimum search without proof
  prefixes is "Search-conditional"; `--trust-archived-bounds` is
  "Bound-conditional ... not checked proofs"); caller-supplied
  `--start` must be a proved lower bound (`synthesis.hpp:119-121`,
  `357-359`).
- Impact guess: `synsat_synth` can report a "minimum" whose
  minimality rests on historical verdicts nobody re-checked.
  The JSON output carries `archived_bounds_enabled`
  (`synthesis/synthesis_cli.cpp:739,1181`) but no trust-tier
  field analogous to the solver's `trust_tier`, so downstream
  consumers can miss the conditionality.
- Improvement: emit an explicit `trust_tier` in synth JSON
  (proof-backed / search-conditional / bound-conditional), and
  default CLI minimum runs to requiring proof prefixes or a math
  certificate (`README.md:91`) for the reported floor. Not tuning.

### F9 [correctness, medium] Synthesis symmetry pruning is proved only inside a narrow option scope

- Evidence: `synthesis/synthesis.hpp:132-139` (symvar proved
  compatible with default breaks; combination with other opt-in
  pruning "unproved"; auto-on only inside the proved scope);
  `:141-143` (signed symmetry, `n > 6` searches unsigned
  permutations only); scope predicate
  `symmetry_options_proved_compatible` at `:351-355`.
- Impact guess: correctness currently depends on an auto-disable
  predicate (`symmetric_input_order = -1` auto,
  `synthesis.hpp:137-139`); a future option added without updating
  the predicate silently unsounds the search. For `n > 6` the
  signed-symmetry speedup silently disappears.
- Improvement: surface the applied symmetry scope in synth JSON
  (like F8's trust tier) and add a test pinning
  `symmetry_options_proved_compatible` against every
  pruning-related option (fail-closed when a new option appears).
  Not tuning.

### F10 [performance/proof, medium] DRUP proof mode disables all inprocessing

- Evidence: `cdcl/synsat.hpp:297` ("DRUP logging disables it");
  `cdcl/inprocess.cpp:57-61` (`inprocessing_enabled()` false when
  `proof_enabled_`, i.e. DRUP recording).
- Impact guess: `--proof FILE` users lose probe/vivify/subsume/
  eliminate/substitute entirely, on top of proof-recording cost.
  `--lrup` keeps inprocessing (RUP-logged), but the oldest/most
  discoverable flag is `--proof`, so the slowest combination is
  the easiest to choose.
- Improvement: steer docs/quickstart to `--lrup` for proof runs
  (partially done), and consider a DRUP-inprocessing logging mode.
  Moratorium note: any inprocessing *tuning* reopens only under
  the EVIDENCE:143-145 bar (gated vivify-only is an OPEN item,
  `docs/EVIDENCE.md:75`); DRUP logging for existing techniques is
  infrastructure, not tuning.

### F11 [robustness, medium-low] Public Stats ABI is a 114-field triple mirror carrying scratch diagnostics

- Evidence: `cdcl/synsat.hpp:249-252` (`kStatsFieldCount = 114`,
  static_asserts); `bindings/synsat_c_api.h:31`
  (`SYNSAT_STATS_FIELD_COUNT 114`) and `:196-207` (layout may
  change in any 0.x release; prebuilt consumers overflow);
  `bindings/python/synsat.py:85,183` (third mirror, assert-pinned);
  scratch census/SOB/GE counters live in the shipped struct
  (`cdcl/synsat.hpp:174-236`).
- Impact guess: every new counter must be added in three places in
  lockstep; the 1.x freeze (`docs/LIBRARY_API.md:142-149`) will
  fossilise experimental SD0/GE diagnostics into the stable ABI.
- Improvement: before 1.0, split diagnostics out of `Stats` (or
  generate the C/Python mirrors from one source) and freeze only
  the core counters. Process/infrastructure, not tuning.

### F12 [proof/robustness, low-medium] DEFINE+GAUSS checker caps reject large valid proofs fail-closed

- Evidence: `certificates/lrup_check.hpp:41-42`
  (`kMaxGaussAggregateScannedClauses = 20000000`,
  `kMaxGaussAggregateEvaluatedAssignments = 200000000`);
  rationale and step-local cache limitation at `:30-40`.
- Impact guess: a large but valid XOR proof can be rejected by the
  aggregate budget even though every step checks — the checker,
  not the solver, becomes the completeness limit for parity-heavy
  UNSAT. Fail-closed is the right default, but the caps are
  silent in the verdict (`message` only).
- Improvement: incremental relevant-clause cache with invalidation
  on clause-database growth (noted as the blocker at
  `lrup_check.hpp:31-33`), or raise caps with a documented
  memory bound. Not tuning.

### F13 [feature/robustness, low] Dense variable cap (2^24) truncates models and caps lanes

- Evidence: `cdcl/synsat.cpp:108` (`kMaxDenseVariable = 1 << 24`);
  `cdcl/main.cpp:86,4616,4897-4898` (SAT above cap => truncated
  model => UNVERIFIED tier, `c UNVERIFIED: SAT model truncated`);
  `cdcl/competitive_search.cpp:2136` (lane discards verdicts above
  `1 << 24`).
- Impact guess: instances with >16.7M variables get unverified SAT
  tiers or discarded lane verdicts with only a stderr/c-line note.
  Rare today, but benchmark suites trending larger will hit it.
- Improvement: sparse model emission for over-cap SAT, or an
  explicit up-front diagnostic at parse time (declared count >
  cap) instead of a post-solve tier downgrade. Not tuning.

### F14 [robustness, low] Dormant experiment lanes and stale comments accumulate

- Evidence: `docs/EVIDENCE.md:151-153` (COMBO lane KILLED as queued
  item, code "env-gated dormant; deletion decision deferred");
  `cdcl/competitive_search.hpp:67-119` (combo/elimsub experiment
  lanes, env-wired scratch paths); `docs/LIBRARY_API.md:156-164`
  (experimental setters "may change or disappear");
  stale-comment examples: `cdcl/competitive_search.hpp:31`
  ("not read by main.cpp yet" — main now wires it,
  `cdcl/main.cpp:1634`) and `cdcl/main.cpp:181-185` ("No current
  path sets these" for Farkas fields — competitive lanes do set
  them, `cdcl/competitive_search.cpp:530,547,566`, consumed at
  `cdcl/main.cpp:4649`).
- Impact guess: each dormant lane is compile/test surface with no
  owner; stale comments actively mislead the next auditor (this
  audit initially flagged Farkas wiring as dead based on the
  comment).
- Improvement: delete or quarantine dormant lanes to the research
  archive (GPU precedent, `docs/EVIDENCE.md:157-158`), fix the two
  stale comments. Not tuning.

### F15 [robustness/security, low] Python bindings load the shared library from the current directory

- Evidence: `bindings/python/synsat.py:223-232` (candidate dirs
  include `Path.cwd()` before `build/`); contrast the C++ side
  hardening at `cdcl/main.cpp:266-268` (skip "." on PATH to avoid
  planted-binary execution) and `:292-295` (module-path based
  beside-exe resolution, never CWD).
- Impact guess: running a Python script from an untrusted directory
  can load a planted `synsat_c_api_shared.dll` — the exact attack
  the C++ helper resolution was hardened against.
- Improvement: drop CWD from search dirs (explicit `lib_path` /
  `SYNSAT_LIB` already take priority, `synsat.py:10-14`). Not
  tuning.

### F16 [proof, low] Native at-most-one constraints are silently unprovable

- Evidence: `cdcl/synsat.hpp:346-349` (`add_native_at_most_one`
  "intended for non-proof runs; proof runs should use its pairwise
  CNF expansion").
- Impact guess: a library caller who adds native constraints and
  later enables proof recording gets UNSAT verdicts with no
  warning at the API level; the restriction lives only in a header
  comment. (Synthesis uses native constraints internally —
  `synthesis.hpp:271` `native_cardinality_used` — but synth proof
  prefixes exist, F8.)
- Improvement: guard/assert in `enable_lrup()`/`set_proof_enabled()`
  when native constraints are present, or auto-expand. Not tuning.

## Deferred / open items carried (not solver-core)

- PowerShell completion, hosted CI first run (no git remote blocks
  it), print-config helper paths: `docs/EVIDENCE.md:439-440,450-451`.
  Hosted CI is also the missing external-validation evidence behind
  F7 (`docs/EVIDENCE.md:161-164`).
- `release.yml` still passes stale GPU flags (squad task
  `release-stale-gpu-flags`); GPU itself stays archived
  (`docs/EVIDENCE.md:157-158`) — do not reopen.
- OPEN tuning items (`docs/EVIDENCE.md:75-76`) are listed under F4
  with their reopening bar; none should be implemented from this
  audit alone.

## Method / verification

Audit only: directory listings and targeted reads/greps of
`cdcl/`, `certificates/`, `synthesis/`, `bindings/`, `README.md`,
`docs/EVIDENCE.md`, `docs/LIBRARY_API.md`, `CMakeLists.txt`.
Every finding above cites lines read in this session. No source
files were edited; `git status` deltas in the tree belong to
concurrent squad tasks. No builds or test runs were needed for
an evidence-citation audit, and none are claimed.
