# Raw fleet tally (10 unguided reports) + guided-fleet cross-check

Raw fleet: rawfleet-01..08, rawfleet-opus, rawfleet-sol. Identical minimal
brief, no steering. Reports in %LOCALAPPDATA%\Temp\opencode\rawfleet-*/report.md.

## Unanimous / near-unanimous raw findings (10/10 unless noted)

1. IDENTITY: three (four in 04) products in one tree — CDCL solver +
   competitive portfolio, DRUP/LRUP certificate stack with vendored
   Isabelle-verified lrat_isa, exact minimum-AIG synthesis frontend
   (+ GPU/CUDA hybrid, cube-and-conquer, C API). 43 commits / 1 week /
   single author, "waves" to 49.
2. STRONGEST ASSET: proof/correctness discipline — UNVERIFIED labelling,
   proof-request discard+resolve, model re-verification, frozen30 honesty
   (MEDIUM-confidence verdicts flagged), differential audit vs brute-force
   oracle, negative results (GPU ablations) published not buried.
3. WORST PROBLEMS: no LICENSE (10/10); 27-line README that never says what
   the tool is for (10/10); flag sprawl 86 solver + 117 synthesis flags,
   man page covers 29/86 (04); god files (synthesis.cpp ~3.9k lines,
   main.cpp ~2.4k with hand-maintained lane x proof eligibility matrix);
   memcpy-summed Stats guarded only by comments (9/10); Windows-only CI
   that admits it has never run, no Linux/sanitizer/fuzz evidence (10/10);
   evidence/provenance living in gitignored %TEMP%/research (458MB),
   corpus verifier defaults to local F:\SATSolver path (01).
4. TRUST BOUNDARY: verdict provenance does not reach primary output —
   proof-backed and unverified UNSAT look identical (04 headline; 01, 03,
   05, 06, 07 concur). Mixed-trust tables: proof_checked_bounds4.hpp is an
   empty stub (certifier never added), archived_bounds explicitly NOT
   proof-checked feed an opt-in flag (01, 03, 06, 07).
5. COMPETITIVE PATHOLOGY: portfolio slower on easy instances (sembuster_7500
   23.7s vs 0.7s default; detector-lane tax; waves 46-48 are patches) (01,
   opus). GPU hybrid never wins a control in its own ablations (01).
6. DEFAULTS EVIDENCE: flipped on 30-instance single-machine corpus, mostly
   single runs >10s (opus); oracle partly the solver's own unverified mode
   (04). Library vs CLI defaults diverge in >=3 places incl. HEAD's
   --binary-factor-gate 5 (CLI) vs 0 (library) (01, 08).
7. SECURITY/HARDENING GAPS (07, 06): hand-rolled gzip inflater with no
   decompressed-size cap, TOCTOU temp files, zero decompress tests; three
   divergent DIMACS parsers; no sanitizer/TSan despite threading.

## Raw fleet prescriptions (convergent core)

- Pick identity: proof-carrying exact-synthesis/checking toolkit, NOT a
  Kissat racer (01, 03, 06, 07, 08, opus, sol). Sol: flagship = one
  end-to-end synthesis+proof example proving small circuits minimal.
- Freeze lane accretion / fence unverified lanes behind explicit opt-in
  (--experimental-unverified or --certified mode) (01, 03, 04, 05, 06, 07).
- Legitimacy week: LICENSE, trust-matrix README, machine-readable trust
  tier on every verdict, push to remote, green CI incl. Linux job,
  publish frozen30/NPN4 evidence in-repo (all 10 in some form).
- Structural: split synsat_core into solver/certificates/synthesis libs;
  replace memcpy Stats with explicit add; table-driven lane proof policy;
  collapse flags into named profiles (01, 03, 05, opus).
- Corpus: portable instances/URLs, independent re-oracle, drop/re-derive
  MEDIUM-confidence verdicts (01, 04).
- Divergence: opus alone suggests CaDiCaL backend for general-SAT strength;
  02 suggests splitting publishable core from research; 05 praises current
  conservative defaults (outlier vs opus/04 weak-evidence critique).

## Guided fleet cross-check (solver side, same week)

- ANATOMY-CMP: synsat propagation throughput fine (1.51x kissat counted
  props/sec SDP, 1.41x schooltt). Gap = formula size (kissat eliminates
  67-69% of vars; synsat inprocess off) + phase trajectory (schooltt
  dec/conflict 576 plain / 422 lane vs kissat 51.5) + learned-clause
  quality (SDP learned 81.5 lits = only long clauses; schooltt ~175).
- coresearch-synth program P1-P7 stands for solver work: rephase redesign
  (B,W,I,B,W,O + walk), dwarf-exact, small-clause strengthening, scoped
  vivify, restart-replay measurement, queued COMBO/SDPMIN/LEARN CAP A/Bs.
- No contradiction with raw fleet: guided work says HOW to close solver
  gap; raw fleet says solver-vs-kissat may be the wrong product goal.
  Both agree evidence/provenance infrastructure is the differentiator.

## Combined recommendation (coordinator)

Two tracks, no conflict:
A. Legitimacy/prune track (raw fleet): LICENSE (owner's legal pick —
   only decision reserved), README trust matrix, verdict trust tier in
   output (s-line adjacent JSON/stats + --certified mode), fence
   unverified lanes opt-in behind profiles, in-repo ADR/evidence dir,
   Linux CI job, clean root litter (obj/build trees are generated —
   verify before deleting), portable corpus manifest.
B. Solver track (guided fleet): P1 rephase redesign + P2 dwarf-exact
   scratch implementations now; timed panel A/Bs on idle machine;
   queued COMBO/SDPMIN/LEARN CAP after. Bold core changes authorized.
Track A items that change defaults (fencing unverified lanes) get the
same timed A/B + regression discipline as solver changes — freeze means
no NEW lanes, not abandoning measured ones.
