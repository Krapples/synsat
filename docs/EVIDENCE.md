# Evidence ledger (curated in-repo record)

This file preserves the load-bearing measurements behind defaults and
rejections, so they survive outside agent scratch space. Exploratory
research findings (prototypes, censuses, scouts, surveys) are split to
[`docs/RESEARCH.md`](RESEARCH.md); full reports live in
`%LOCALAPPDATA%\Temp\opencode\` (fleet reports); key numbers are copied
here verbatim. Metric definitions matter: most walls below are single runs
unless stated; conflict-fixed counters are deterministic per seed.

Current-state note (added after the C-default swap): the entries below
are dated measurement records made with the then-default C++ solver.
On current `master` the default `synsat.exe` is the native C solver
(`cfull/`, plain CDCL only) and the C++ solver is opt-in
(`SYNSAT_CPP_SOLVER=ON` / `build.ps1 -CppSolver`, built as
`synsat_cpp.exe`). "Default"/"competitive"/"plain" results below
therefore describe the historical C++ binary, not the current default
executable; see `README.md` for the present build picture.

## Scoreboard (frozen30: tools/frozen30, 16 SAT / 14 UNSAT)

- Plain default: 14/30 solved. Competitive: 19/30 in current manifest
  (20/30 in unpromoted Wave-43 candidate; zero verdict mismatches either way;
  all SAT models verified). Manifest still pre-dates Waves 50-60; re-baseline
  (median-of-perms) is queued, see debate synthesis.
- Hard-17 vs Kissat: competitive config 5W/1T/11L; best-config vs Kissat
  5W/2T/10L; best-config vs satsuma+kissat pipeline 8W/2T/7L.
- Wins vs Kissat concentrate in reduction lanes (xor_op ~0.5s, randxor,
  lightsout via xor-gauss with verified proofs; homer20 via satsuma lane).
  Losses are general instances: schooltt, SDP_106, gus-md5, constraints_16.

## Anatomy comparison (anatcmp, 200k-conflict/120s caps, sequential)

- Throughput is NOT the gap: synsat plain 1.51x Kissat counted props/sec on
  SDP_106, 1.41x on schooltt (counter workloads differ; Kissat counts probe props).
- SDP_106 props/conflict: synsat 4,324 vs Kissat <=1,751 (2.47x, synsat-specific).
  Kissat eliminated 36,481/52,622 vars (69%); synsat plain inprocess off.
- schooltt dec/conflict: synsat 577 plain / 422 competitive-lane vs Kissat 51.5.
  Kissat solves 15.3s/119,919 conflicts; synsat competitive lane 111s SAT.
- SDP_106 input: 66.8% binary / 33.2% ternary, nothing longer; learned clauses
  avg 81.5 lits are the only long clauses (<1% of propagations).

## Timed panel A/B (panelAB, 5 instances x 3 arms @120s plain, HEAD 1036b5f)

PAR-2: BASE 966.691 / REPHASE-kissat 989.699 / dwarf-legacy 825.340.
- Rephase port (--rephase-kissat): NO-GO. mrpp conflicts +293.42%
  (773,625 vs 196,642); mrpp wall 29.699s vs BASE 6.691s.
- Dwarf exact stamps: default KILL (gate ratio 1.171 > 1.02 keep bar);
  schooltt solved only by legacy (97.851s SAT vs UNKNOWN). On mrpp (identical
  counters both arms) exact was faster: 6.691s vs legacy 7.489s; single-cell
  generalization is low-medium confidence; default reverted Wave 56,
  mechanism behind SYNSAT_DWARF_EXACT=1.
- SDP_106/gus/constraints: UNKNOWN all arms @120s (no discrimination).

## Elimination (impl-elim scratch, conflict-fixed counters)

- Stock `--eliminate` schooltt@20k: 6,595 eliminated / 4,441 resolvents.
- Stock elim-only SDP@30k: 29,373 eliminated, props/conf 0.673x plain, but
  long scans/conflict 2.68x plain.
- ELIM-CADENCE v1: KILL both clauses; schooltt 6,689 elim (1.014x control,
  GO bar 13,190); SDP scans 3.55x plain (>=2x kills direction). Not merged.

## Gate promotions on record

- Wave 49 binary-factor gate default 5: GATEPASS 30/30, PAR-2 +1.05%
  (neutral band), zero flips; noted by debate as promotion-by-neutrality
  precedent; not repeated without stronger evidence.
- Waves 53/54 defaults did NOT survive their gates (above). Wave 52/57 trust
  tiers and Wave 58-59 Stats/C-API are correctness infrastructure, not tuning.

## Kissat ablation facts (KABL/KREP, 4.0.4)

Rephase strong (off -> timeouts schooltt/SDP/gus); factoring schooltt
2.47-5.4x (two distinct cells); vivify SDP-only; elimination SDP/gus/
constraints timeouts but schooltt 1.08x; chrono/trail-reuse not load-bearing.
Kissat eliminates 67-69% of vars on schooltt/SDP_106 (pipeline outcome).

## Standing rejections (summary; detail in Temp coresearch-rejected)

KILL: substitute unconditional, elimination strengthening, deletion-only
cascade, LRB-as-tested, shrink >32, inprocess-unconditional, gus XOR append,
DWARF-as-schooltt-fix, VMTF A-variants, reuse-trail default, FO cold restart
(jitter variant), chrono (shelved), R3 rescale (never A/B'd, unit mismatch).
OPEN: shrink >56, faithful FO, LRB A2/A3, gated vivify-only, reuse-alone,
substitute lane-scoped (gus 0.8085x, below bar).

## Screens (screens/, SDP_106 @200k conflicts unless noted)

- P3 binary-strengthen budget 1024: KILL (wall x1.182 plain, removals/conf
  -0.28; dwarf scans rose). No ternary build.
- P4 stock vivify: KILL (active: 254,317 vivified literals / 17 rounds, but
  props/conf +13.8%, wall/conf x1.78; --inprocess-anytime worse). No build.
- Perfect phases schooltt: SAT 0.35s@0conf (NOMODES) / 0.54s (modes) vs
  BASE-NOMODES UNKNOWN@120 (1,150,223 conf, 87.62 dec/conf).

## Dose-response (doseresp/, schooltt --no-modes, 120s caps)

Cliff-edge: 100% seed -> SAT 0.32s/0conf; 90%/70%/50%/negated all UNKNOWN@120,
medians indistinguishable, dec/conf 90-135 vs base 87.62 (90% already worse
than base). Pre-registered rule (cliff at <=10% flips -> kill phases) FIRED:
phase direction closed. Mechanism: saved_phase_ seeding only; cancel_until
overwrites on backtrack (synsat.cpp:1744); rephases 0 throughout.

## Elim wall artifact (G1 devil + perf-skeptic recomputation)

Impl-elim Phase-0 walls are contention artifacts: plain SDP 857us/conf vs idle
289-298us/conf (screens/anatcmp); elim arm 260us/conf ~ idle plain. Within-
harness placebo: schooltt elim counters predict wall ratio [0.93,1.04], observed
0.285 (3.5x bias); SDP feasible interval [0.659,2.676], observed 0.297 below
floor. Counter effects remain real (props/conf 0.673x, scans 2.68x @30k).
Kissat-source (G1-G): Kissat elimination interleaves forward subsumption every
round (default ON) + kitten definitions; synsat --eliminate never enables
subsume: scan pollution is the missing-cleanup signature. Retest as
--eliminate --subsume on idle machine with interleaving/calibration (elimcal).

## Elim calibration + gates (elimcal/elimGate/elimPanel, idle machine)

- Calibration credible (plain SDP CV 12.6% @30k, counters bit-identical).
- ELIMSUB (--eliminate --subsume): @30k wall 0.942x median (paired 1.027x,
  bar 0.85 FAIL), scans 2.23-2.44x (bar 1.5x FAIL). Bare ELIM @200k wall 0.560x,
  scans 2.34x.
- Paired gate (SDP x4 orderings @120s): INCONCLUSIVE: ELIMSUB solves identity
  @35.6s/146,938conf (exact replication), 0/3 perms either arm, 0 flips.
  Bare ELIM identity UNKNOWN (subsume load-bearing for identity solve).
- Validation panel (@120s): ELIMSUB solves gus (UNSAT unverified tier) and
  SDP_96 (SAT ok), but schooltt flips SAT->UNKNOWN and mrpp 3.471x slower
  (641,122 vs 196,642 conflicts) -> KILL on two predeclared triggers.
  Elimination-as-default closed; survives only as future lane hypothesis.

## Learned-cap / SDP-minimization A/Bs (scratch builds, engagement verified)

- LEARNED-CAP (--learned-max-size 64/32/16): NO-GO. SDP props/conflict
  -8.2% / +1.2% / -0.2% vs unset (bar >=15% reduction). mrpp degenerate (cap).
- SDP-MINIM (--minimize-budget-scale .25/0): NO-GO. Best (scale 0) SDP
  props/conflict -9.28% @20k (bar 15%); scale 0.25 -8.1%; dwarf_scans -> 0
  at scale 0. Zero flips both A/Bs. Neither patch promoted.

## Frozen control capture (controlcap/, HEAD 7ff520e, Wave 62 hardened runner)

Fresh isolated build (stamp==HEAD verified), manifest caps, median-of-3 <10s,
satsuma asserted unresolved (no shadow), sentinel PASS pre/post (1.532s/1.515s
vs 1.66s), 71/71 SAT models verify ok, zero verdict mismatches:
- plain default: 14/30 (PAR-2 1158.538; 12 proof-backed SAT + 2 unverified UNSAT)
- competitive-shadow: 20/30 (PAR-2 882.986; 13 proof-backed + 7 unverified UNSAT)
  vs manifest 19/30: one gain (Medium-result_b14 UNKNOWN->SAT 4.722s), no losses.
Candidate only (Temp controlcap/candidate_control_7ff520e.json); manifest
promotion deferred to release pin per debate synthesis. Detector-prologue fix
(Wave 67) is included in this HEAD.

## Audit decisions (5-agent audit debate, Waves 69-72 execution)

- **Solver-tuning moratorium:** general CDCL tuning cycle closed. Reopen only
  with counter evidence predicting >=20% effect tested on >=20 instances
  (D reopen rule, adopted). Kill-wording discipline: kills are scoped to
  what was measured ("dead for what was measured"), not whole directions;
  rephase/dose-response kills cover oracle-seeding plumbing + ported design,
  not all phase ideas; dwarf-exact is precautionary-reverted, not proven
  harmful in general; learned-cap/SDP-min below-bar at tested caps, not
  falsified at solve-at-cap.
- **COMBO lane A/B: KILLED as queued item** (write-not-run since Wave 46,
  runner stale after Wave 67; siblings all NO-GO). Lane code remains
  env-gated dormant; deletion decision deferred, no run scheduled.
- **Elimination-as-lane backlog item: KILLED** (panel KILL on flip+mrpp;
  re-enter only as new mechanism pre-registration with interleaving delta
  vs ELIMSUB written down).
- **GPU: archived** to attic/gpu (Wave 72); P2 reopen measurement superseded
  by audit archive-now consensus.
- **CaDiCaL backend: off roadmap** (toy-scale SAT-share metric cannot decide
  it; revisit only with representative synthesis workload measurement).
- **Grades (audit consensus):** solver C, trust C+ external / B+ self-trust,
  process C+. Plain frozen30 trajectory 14/30 at W37, W43, W68; zero net
  plain solves in 31 waves. Grades are self-assessed; external validation
  (remote/CI/stranger test) still owed.
- **Promotion rule going forward:** no promotion-by-neutrality; performance
  defaults require solve-at-cap evidence on >=20 instances (G3 protocol).

## Coverage batch (Waves 74-75 + screens, Temp reports archived)

- Oracle recheck: rphp_p25 + adv_gc_n50 expected UNSATs UNRESOLVED after
  4x300s attempts each (Kissat, proof-synsat, cubes, certified all timeout);
  excluded from zero-mismatch claims in any promotion.
- Abstraction (mipmap) Phase-0: KILL vacuous: SDP_106 has 0 non-trivial
  SCCs, schooltt merges 71/70,581 vars (0.1%); relaxed counters identical.
- Errors-vs-erasures: all 12 cells UNKNOWN@120 (erased-10%, random-10%,
  correct-99%, correct-97%); phase direction closed (cliff in (99,100]).
- Shadow retention: prev-interval use-rate beats LBD family by +0.39
  Spearman predicting future use (SDP survivors, single instance).
  Live prevrate A/B: KILL: SDP props/conflict +8.55% worse, mrpp conflicts
  +95.6%. Prediction quality does not transfer to eviction policy.
- Factoring audit (learned clauses): net saving 1.41% < 5% bar; NO-GO-yet.
- RD retention (lbd+size / lbd*size): 30k smoke counters negative
  (+3.5%/+10.3% props/conflict); timed screen not run (superseded by shadow).
- Xengine: Kissat 4.0.4 has no simplified-CNF export; anatcmp 67-69%
  elimination is cumulative in-search. On synsat-factored export kissat
  solves schooltt (240,665 conf) vs synsat UNKNOWN >411,693; factoring
  transfer is not the gap; elimination component untested (patched dump owed).
- Stage-0 virtual portfolio: STOP seeded cold-restart racing; best-of-8
  net -1 solve (mrpp variants 1.9-3.4x worse; schooltt plain SAT, all seeds
  timeout). Seed inert without cold-restart armed.
- SDP_96 solve-rate @HEAD (Wave75, auto-satsuma): 8/10 SAT@60s competitive,
  satsuma lane wins 7/8 at identical 111,400-conflict trajectory; misses =
  scheduling near cap. Wave 44 exonerated (parent also UNKNOWN 3/3).
- Coverage arithmetic at frozen caps: pipeline solves 3 of the 7 Kissat-only
  (clique, homer, SDP_96); synsat competitive expected 23/30 post-Wave75
  (20 control + homer + clique + SDP_96) vs pipeline ~21/30 at same caps.

## W67 no-harm gate (noharm/noharm2/noharm3, quiet-machine protocol)

- Competitive vs plain on 11 fast (<10s) plain-solved instances: median wall
  ratio 1.2994 (quiet rerun) and 1.4318 with detector-priority patch; both
  FAIL the ≤1.05 predeclared gate; zero plain-solve→competitive-timeout flips
  in both runs (11/11 both arms solve).
- Detector-priority patch (BELOW_NORMAL during detector window): NO-GO,
  do not merge (median worse; detector_seconds uncorrelated with ratio,
  ρ=0.20, overhead is lane startup/materialization, not detector time).
- Adjudication: Wave 67 retained (serial-detector alternative measured 10x+
  worse on sembuster class: 23.7s frozen record). Competitive fast-instance
  overhead ~1.3x median documented as known opt-in cost; coverage (zero
  flips) is the binding metric and passes. Gate revised by evidence, not waived.

## Sanitizers (asan/tsan investigations, WSL)

- UBSan-only (gcc Debug): clean 21/21 locally; gating CI job added (Wave 80).
- ASan intermittent SIGSEGV (~25% of runs incl. --help, gcc+clang) root-caused
  as ENVIRONMENTAL: WSL wide PIE ASLR x sanitizer shadow mappings fault pre-main;
  hello-world reproduces; setarch -R / -no-pie fully clean. Not synsat code.
- TSan hunt: zero races (21/22 ctest under setarch; sole failure bundle-test
  timeout slowness). ASan CI job added non-gating pending native-runner
  qualification (standard ASLR expected clean, unproven until first push).
- Bundle CNF hash pin: Release-only enforcement (Debug/sanitizer encodings
  legitimately differ); counts + proof checks apply in all build types.

## Knockout + hard-5 (knockout/, probe/, rephase2/, hard5/)

- Kissat component knockouts on the 7 Kissat-only instances (64 cells):
  PROBE load-bearing 6/7, stable-mode presence 5/7 (focused-only fails),
  REPHASE 3/7, ELIM 2/7 (SDP pair only), VIVIFY 2/7, SWEEP 2/7, CHRONO 0/7
  (chrono defaults ON in 4.0.4; off ≈ base). Constraints: nothing load-bearing.
  Elimination does NOT carry >=3 of hard-4 (1/4: SDP_96).
- Synsat probe-only screen: KILL (0 forward flips; ~0 failed literals
  harvested on homer/clique/schooltt; K4/5 props/conflict worse). Synsat's
  probe != Kissat's probe pipeline.
- Synsat --rephase-kissat on carrier instances: KILL all forms (0/3 forward
  solves on schooltt/SDP_96/SDP_106; mechanism fired, thousands of walks).
- SDP_106 elimsub profile: NO-GO no-plausible-cut (inprocess excess 21-26%
  of solve wall but load-bearing: halving rounds or dropping subsume loses
  the solve; preprocessing ceiling 8.7% < 16% needed for 30s cap).
- Hard-5 @300s multithreaded competitive (12 threads): ALL SOLVED.
  schooltt SAT 166.0s (seqbest, proof-backed), SDP_106 SAT 70.8s
  (elimsub-cdcl lane, 146,938 conf; COMP alone UNKNOWN@300s),
  gus UNSAT 115.3s (preprocessed-cdcl, unverified), constraints UNSAT
  273.5s (portfolio-stable, unverified), SDP_96 SAT 38.7s (satsuma-lane).
  Kissat refs on same: 10.7/43.0/40.3/49.7/11.2s; synsat 3-15x slower
  but coverage-complete at 300s caps. SAT models all re-verified.

## Multi-rep credibility (multirep/, HEAD 2920761, Wave-75 code)

- frozen30 competitive-shadow ×3 corpus reps: 25/30 every rep (median-row),
  PAR-2 median 14.431 (manifest baseline PAR-2 20.897 at promotion).
  Per-instance: 25 instances 3/3, 5 instances 0/3 (gus, SDP_106,
  adv_gc_n50, schooltt, constraints @30-60s caps), NO 1-2/3 flips.
  Gains vs Wave-78 promotion: factorize + SDP_96 both 3/3 (walls 36-56s,
  cap-proximate/method-variable). Promotion recheck NOT flagged (median>=22).
- Hard-17 (satcomp6 HC-6 subset of frozen30) ×3 @60s: 13/17 every rep
  (4 consistent misses: SDP_106, constraints, gus, schooltt).
  Vs cited pipeline times: 7W/3T/7L per rep (HC-6 era was 8W/2T/7L;
  delta SDP_96 WIN->LOSS on cited cross-era times; caveat documented).
- Trust splits stable every rep: frozen30 14 proof-backed SAT / 11
  unverified UNSAT / 5 unknown; Hard-17 5/8/4.

## Post-promotion batch (heldout2/pipeline/elimlane/recapture4)

- Held-out v2 (31 fresh, disjoint): synsat 28/31 vs Kissat 24/31 raw;
  4 synsat-only wins are unverified satsuma-lane PHP refutations
  (construction-certain, no checker agreement); both-agree accounting
  24/24. 61% of set saturated <=1s (still too easy).
- Pipeline baseline at frozen caps (9-instance adversarial subset):
  satsuma->kissat 6/9 extension-verified (5/9 end-to-end own cap),
  IDENTICAL instances to synsat competitive 6/9 on same subset.
- Elimsub lane frozen-cap check: 0 flips (wins exceed 30-60s caps);
  lane value only at long caps (hard5: SDP_106 SAT via lane @70.8s/300s).
- Kissat proof lane (Wave 88) + preference (Wave 89): factorize
  proof-backed win 52.7-53.6s standalone; in-corpus recapture4 factorize
  still unverified (factored lane wins first, preference estimate declines
  or falls back at 60s cap); trust-split improvement not yet realized
  in corpus setting.
- Control recapture #4 (HEAD 4223889, resumed after stop): competitive
  26/30, plain 14/30; zero gains/losses/flips vs Wave-87 baseline;
  PAR-2 381.674 vs 360.845 (variance). Candidate NOT promoted (identical
  solved set); archived in docs/evidence/controlcap4/.

## Wrapper T2 + heldout3 + constraints diag (t2wrap/heldout3/constrdiag)

- T2 devil-bar (frozen30, frozen caps, wrapper vs stock vs oracle-tuned
  best-of-5 Kissat configs): strict within-cap counting: wrapper 26/30,
  tuned 21/30, zero losses, PAR-2 ratio 0.398 => PASS. As-run reading with
  tuned cap+15 grace: FAIL zero-loss only (gus/SDP_106 tuned solved at
  35.1/43.8s beyond 30s frozen cap; wrapper kissat slice had 28.3/29.8s).
  Tuned oracle never beat default (24/24 wins via --default; configs
  solved 0 extra). Proof-backed-only accounting: wrapper PB 15/30 (all SAT;
  PB UNSAT 0 in default wrapper mode; gf2 builders only under proof-
  required) vs tuned PB undefined (tuned arm ran no proofs); PB-vs-tuned
  claim remains unmeasured both ways; do not cite T2 for PB superiority.
- Held-out v3 frontier (15 fresh @300s): synsat 9/15 vs Kissat 6/15;
  synsat-only = PHP16/18/20 via satsuma lane (unverified, construction-
  certain); both-agree 6/6 identical; 61% of v1-style cells still saturate.
- Constraints lane diagnosis: standalone MinGW Kissat needs 60.19s quiet
  (WSL ELF ~67.6s extrapolated); the 49.7s prescreen ref was a faster
  epoch (>=20% cross-session rate variance). Orchestration costs (~2s temp
  write, fixed by Wave 93 passthrough to ~0.8s; proof-lane core burn fixed
  by >=90s admission) are second-order; even perfect orchestration is a
  coin-flip at the 60s frozen cap on today's rates.

## Recapture #5 confirmation (controlcap5/, HEAD 42a25de)

Identical solved sets to Wave-87 baseline (plain 14/30, competitive 26/30;
PAR-2 comp 340.381 vs 360.845; variance). Zero gains/losses/flips both arms,
75/75 SAT verify ok. Factorize competitive UNSAT remains unverified tier
in-corpus (proof preference declines/falls back at 60s cap; standalone
conversion verified at 120s). Candidate archived, NOT promoted (no change).
Baseline stability across three captures (W67/W78/W87 codebases) confirmed.

## Recapture #7 (controlcap7/, HEAD 20fa80a Wave 108)

Identical solved sets to Wave-87 baseline (plain 14/30, competitive 26/30;
PAR-2 comp 379.694). Factorize competitive UNSAT remains unverified in-corpus:
seed-lane win at 60.09s after a 38.7s preference wait fell back (proof lane
did not finish solve+check within bound under in-race contention; standalone
conversion verified at 120s cap, 52.7s). Candidate archived, NOT promoted.
Baseline stability across W67/W78/W87/W108 codebases confirmed (26/30 thrice).

## Debate outcome (5-agent, rounds 1-2, Temp debate/)

Consensus sequence: (0) hygiene/evidence/remote/0.x honesty; (1) frozen
control capture at current HEAD; (2) zero-code falsification batch
(dose-response phases with permutations, binary-strengthen screen, vivify
screen, LEARNED-CAP/SDP-MINIM rebased runners ready in Temp impl-queue);
(3) at most one survivor build through rebuilt instrument; (4) synthesis
replayable-certificate bundle as release milestone; (5) release-pin
re-baseline with trust splits. Kissat-dial transplants stopped.

## Debate2 outcome (G1/G2/G3 + devils + injected seats, Temp debate2-*)

- G1 (solver bet): phase direction closed by dose-response cliff; elim bet
  re-specified as calibrated idle test of --eliminate --subsume (wall evidence
  voided as artifact); niche is base plan; at most one survivor build.
- G2 (release): 0.9.0 now; false proof_checked:true is gate #1 (hours fix);
  gzip cumulative cap + ASan/UBSan gating slice; bundle = research
  milestone/ctest first (audience unproven, devil); 1.0 reserved for public
  release with hosted-CI replay; CaDiCaL gated on elapsed SAT-share.
- G3 (measurement): ranking hierarchy = #solved, PAR-2 (n>=20 sets), speed on
  common-solved; cactus plots; identity instances primary, perms adjudicate
  near-cap disputes; frozen30 identity manifest at pin (median-of-perms dead);
  screens detect only ≳20% effects at n=8-12 (power computed); no-op
  calibration measures jitter only (perm spread needs positive controls).

## Research findings (detail in docs/RESEARCH.md)

Exploratory prototypes, censuses, scouts, surveys and fleet reports
formerly recorded here now live verbatim in
[`docs/RESEARCH.md`](RESEARCH.md). This ledger keeps the outcomes
that changed (or closed) a shipped default:

- Farkas lane default-ON in competitive (Wave122): gate 26/30 ON == OFF, 3 proof-backed UNSAT conversions (clique/homer/php_sudoku), zero flips; see [Farkas lane default-flip gate](RESEARCH.md#farkas-lane-default-flip-gate-frozen30-off-vs-on-interleaved-tempopencodefarkas-gate).
- Weighted-Farkas lane default-ON confirmed (Wave129): gate 27 vs 26 solved, 8 proof-backed conversions vs the OFF (kill-switch) arm, zero SAT<->UNSAT flips; see [Farkas weighted-lane frozen30 gate](RESEARCH.md#farkas-weighted-lane-frozen30-gate-tempopencodefarkas-gate2-offkill-vs-ondefault-v1stagedweighted).
- Proof-partition sweep: KEEP 0.7 (all arms identical verdict/trust, wall ratios <20% bar, evidence LOW n=1/cell; Wave135 ships the `SYNSAT_KISSAT_PROOF_FRACTION` knob with the default unchanged); see [Proof-partition sweep](RESEARCH.md#proof-partition-sweep-tempopencodepfactor-fractions-050708510-5-instances).
- AMO native lane and structural-branching (SOB hard/soft/probe) programmes: promotion NO-GO / falsified on the tested instances, patches unmerged; see the AMO and SOB sections in [`docs/RESEARCH.md`](RESEARCH.md).

Moved sections (verbatim headings, in original order):

- [Treewidth survey (frozen30 subset, offline; Temp/opencode/treewidth/report.md)](RESEARCH.md#treewidth-survey-frozen30-subset-offline-tempopencodetreewidthreportmd)
- [T-A Kissat single-component knockouts (probeTA, 36 cells @120s, 4.0.4)](RESEARCH.md#t-a-kissat-single-component-knockouts-probeta-36-cells-120s-404)
- [Constructive prototypes P1/P2/P3 (Temp/opencode/p1-enum, p2-affine, p3-residual; synthetic scales)](RESEARCH.md#constructive-prototypes-p1p2p3-tempopencodep1-enum-p2-affine-p3-residual-synthetic-scales)
- [Farkas lane prototype (Temp/opencode/farkas; python exact-rational, not yet integrated)](RESEARCH.md#farkas-lane-prototype-tempopencodefarkas-python-exact-rational-not-yet-integrated)
- [P2b solver-grade XOR extraction census (Temp/opencode/p2b; synsat counters, 60s caps)](RESEARCH.md#p2b-solver-grade-xor-extraction-census-tempopencodep2b-synsat-counters-60s-caps)
- [Bench2: T-A combo cells + kappa ladder (Temp/opencode/bench2, sequential quiet polls)](RESEARCH.md#bench2-t-a-combo-cells--kappa-ladder-tempopencodebench2-sequential-quiet-polls)
- [SOB 3-arm A/B (scratch, Temp/opencode/sob-ab; conflicts primary, walls not claimed)](RESEARCH.md#sob-3-arm-ab-scratch-tempopencodesob-ab-conflicts-primary-walls-not-claimed)
- [P3-v2 residual backdoors (Temp/opencode/p3-v2; 103 records, signed policies, UP eff-charged)](RESEARCH.md#p3-v2-residual-backdoors-tempopencodep3-v2-103-records-signed-policies-up-eff-charged)
- [Farkas lane default-flip gate (frozen30 OFF vs ON, interleaved, Temp/opencode/farkas-gate)](RESEARCH.md#farkas-lane-default-flip-gate-frozen30-off-vs-on-interleaved-tempopencodefarkas-gate)
- [F-burst emission histogram (Temp/opencode/fburst; Kissat DRUP --flushproof=1, 75ms sampling)](RESEARCH.md#f-burst-emission-histogram-tempopencodefburst-kissat-drup---flushproof1-75ms-sampling)
- [Overlap census on residuals (Temp/opencode/overlap; same-support k<=6, validator 160/160)](RESEARCH.md#overlap-census-on-residuals-tempopencodeoverlap-same-support-k6-validator-160160)
- [E1' UP-tree exhaustive on constraints CA15 (Temp/opencode/e1prime; 32,768 leaves, validated)](RESEARCH.md#e1-up-tree-exhaustive-on-constraints-ca15-tempopencodee1prime-32768-leaves-validated)
- [Weighted-Farkas LP scout (Temp/opencode/wlpscout; exact rational simplex, all-30)](RESEARCH.md#weighted-farkas-lp-scout-tempopencodewlpscout-exact-rational-simplex-all-30)
- [D0 SD0 readout (Temp/opencode/sd0-read; merged binary, census conflicts exact 89657/273315/41738)](RESEARCH.md#d0-sd0-readout-tempopencodesd0-read-merged-binary-census-conflicts-exact-8965727331541738)
- [Farkas weighted-lane frozen30 gate (Temp/opencode/farkas-gate2; OFF=kill vs ON=default v1+staged+weighted)](RESEARCH.md#farkas-weighted-lane-frozen30-gate-tempopencodefarkas-gate2-offkill-vs-ondefault-v1stagedweighted)
- [SOB dose ladder V1 (scratch, Temp/opencode/sobb-dose; conflicts vs control, bit-match verified)](RESEARCH.md#sob-dose-ladder-v1-scratch-tempopencodesobb-dose-conflicts-vs-control-bit-match-verified)
- [V3a probe-only synthesis (scratch, Temp/opencode/v3a; census control = NO inprocessing)](RESEARCH.md#v3a-probe-only-synthesis-scratch-tempopencodev3a-census-control--no-inprocessing)
- [Rho_syn replay screen (Temp/opencode/rhosyn; PHP ladders DPLL+UP, n=6..12)](RESEARCH.md#rho_syn-replay-screen-tempopencoderhosyn-php-ladders-dpllup-n612)
- [Planned: generalized LP-relaxation subsystem detector (fleet-brief motivated, 2026-12-13)](RESEARCH.md#planned-generalized-lp-relaxation-subsystem-detector-fleet-brief-motivated-2026-12-13)
- [Fleet AG25 field report (external, as reported 2026-12-13; not reproduced here)](RESEARCH.md#fleet-ag25-field-report-external-as-reported-2026-12-13-not-reproduced-here)
- [Lane-delay analysis + fleet instances 80ff/5178 (Wave132 binary; Temp/opencode/lanedelay, fleet80ff)](RESEARCH.md#lane-delay-analysis--fleet-instances-80ff5178-wave132-binary-tempopencodelanedelay-fleet80ff)
- [Runtime profile (perf 6.1, WSL Linux Release build, plain sequential 60s; Temp/opencode/perf/)](RESEARCH.md#runtime-profile-perf-61-wsl-linux-release-build-plain-sequential-60s-tempopencodeperf)
- [Generalized LP subsystem scout (Temp/opencode/lpgen; exact Fraction, verifier 24/24 PASS)](RESEARCH.md#generalized-lp-subsystem-scout-tempopencodelpgen-exact-fraction-verifier-2424-pass)
- [Proof-partition sweep (Temp/opencode/pfactor; fractions 0.5/0.7/0.85/1.0, 5 instances)](RESEARCH.md#proof-partition-sweep-tempopencodepfactor-fractions-050708510-5-instances)
- [Native AMO lane prototype (scratch, Temp/opencode/amo; NO-GO as accelerator, patch unmerged)](RESEARCH.md#native-amo-lane-prototype-scratch-tempopencodeamo-no-go-as-accelerator-patch-unmerged)
- [LP-guidance prototype (Wave136; Temp/opencode/onto; env-gated, inconclusive A/B)](RESEARCH.md#lp-guidance-prototype-wave136-tempopencodeonto-env-gated-inconclusive-ab)
- [AMO replacement v2 (scratch, Temp/opencode/amo2; NO-GO promotion, patch unmerged)](RESEARCH.md#amo-replacement-v2-scratch-tempopencodeamo2-no-go-promotion-patch-unmerged)
- [AMO native-path optimization (scratch, Temp/opencode/amo3; NO-GO-final, unmerged)](RESEARCH.md#amo-native-path-optimization-scratch-tempopencodeamo3-no-go-final-unmerged)

## Phase B release verification + Linux fixes (Wave137; Temp/opencode/phaseb, recapture-head)
Phase A recapture @HEAD~6f26721 (quiet, 65/65): competitive 27/30 (15 PB SAT/11 PB UNSAT/1 unv),
plain 14/30, zero flips/mismatches, models 30/30; hard5 5/5 (gus now PB 160.9s, schooltt 17.6s PB).
Only >2x alarm: factorize 54.8s vs 19.3s baseline (solved correctly).
Phase B: B1 Windows clean clone CTest 28/28 PASS; B2 Linux FAIL 26/28 (2 tests, below); B3 stranger PASS
(build.ps1 unaided 28/28 x2, corpus 3/3, bundle replay exact; friction F1-F7 in phaseb report).
Linux fixes (Wave137, both suites 28/28 after; solver_cli 3x repeat PASS on Linux):
1. synthesis_bundle hash: write_cnf text-mode CRLF on Windows vs LF on Linux (proven: LF-normalize
   Windows bytes = Linux hash 3d1aa327). Fix: binary-mode ofstream + pin updated to LF hash (README too).
2. solver_cli kill-switch identity: stdout embeds race winner (seqbest vs 2-sat flips on Linux).
   Fix: normalize_race_stdout (winner token + model line) at all 8 comparisons in 4 kill blocks.
3. Product bug behind masked failure at :945: POSIX exec failure reported parse-failed (fork ok,
   exec fails, exit127 indistinguishable). Fix: CLOEXEC exec-error pipe in external_process.cpp;
   started=false on exec failure => could-not-start on Linux too (verified direct probe).
Stale CMake cache SYNSAT_KISSAT_EXE -> deleted Temp path broke packaging copy; repointed to
build/kissat.exe (env issue, not code). Release read: Windows ready; Linux now green locally;
hosted CI still unrun (no remote), version still 0.9.0.

## Fresh-eyes audits + fixes (Wave138-139; Temp/opencode/fresh-eyes, librel)
Two first-contact audits (library embedder + solver user) converged: no quickstart/embedding answer
up front, doc contradictions (man 1.0.0 vs 0.9.0, completions 79 flags, python README 76 fields),
attic dominating tracked files, untested hosted CI. Wave138 (librel scratch, merged): exported
synsat:: targets, install/find_package + version file, BUILD_TESTING, header classification in
docs/LIBRARY_API.md, generated version.hpp, synsat_version()+synsat_stats_size() (912), consumer
project (prefix-only verified by coordinator), cpp_solver example, CHANGELOG/RELEASING/release.yml,
version 0.10.0. Synthesis stays merged in synsat_core (user decision; no opt-in split).
Wave139 fixes: Farkas banner gated to competitive races (was printing on plain runs, verified live);
synsat_cli->synsat and synsat_synth_cli->synsat_synth (usage + error prefixes + tests); help exit
line gains code 1; gf2_dep_check installed; doc/synsat.1 -> docs/man/synsat.1 with 69 generated
OPTION entries (registry-synced, version 0.10.0) + completions regenerated (91 flags) + new
test_flag_parity; README quickstart before trust matrix, mode decision table (cubes-vs-certified
resolved), streams contract, honest frozen30 lines (comp 27/30 PB26, plain 14/30); examples tiny CNFs.
Attic relocation (17ef279): attic/gpu moved out of repo to ../synsat-archive/attic (229 files),
GPU CMake blocks removed; tracked files 446->228. Both suites 29/29 (Windows + Linux).
Deferred: grouped --help restructure, PowerShell completion, hosted CI.

## Fresh-eyes round 2 + residuals (Wave140; Temp/opencode/fresh-eyes/report-a2/b2)
A2 (embedder): P0-1/2/3/5 FIXED, P0-4 PARTIAL (library quickstart buried), P0-7 PARTIAL (hosted CI).
B2 (solver user, literal runs): P0-2/P0-4 FIXED, P0-1/3/5 PARTIAL, no regressions. Residuals fixed Wave140:
quickstart exe path + exact UNSAT stdout (UNVERIFIED line), recapture pin 6f26721 + helper precondition
stated, Stats ABI contradiction aligned (header now matches LIBRARY_API 0.x policy), diagnose suggested-
command line, man split (docs/man/synsat_synth.1, synsat.1 keeps solver + pointer), dedicated entries
for --strategy/--certified/--symmetry/--probe/--vivify/--subsume/--eliminate/--shrink, parity test
strengthened to entry-heads (caught --certified/--shrink prose-only after split), examples switched to
<synsat/...> includes via build-tree staging shim (same source in-tree and installed).
Both suites 29/29 (Windows + Linux). Grouped --help landed: synsat options now print under 11
headed groups (usage and exit-codes lines unchanged; body wrapped at 100 columns);
tests/test_synsat_options.cpp pins the 122-line shape, headers, pieces and wrap width.
PowerShell completion landed: `completions/synsat.ps1` registers a completer when
dot-sourced, covering all 91 flags plus the `--stats=json` alias, with enum/file/numeric
value handling mirroring bash/zsh; `tests/check_flag_parity.py` pins it.
Print-config helper paths landed: `--print-config` now reports the wiring-resolved
helper paths (`satsuma=`, `competitive_satsuma_path=`, `competitive_kissat_path=`,
`competitive_kissat_proof_path=`, `competitive_kissat_seed_path=`, `kissat_wrapper_path=`)
via the shared `resolve_helper_path()` in `cdcl/main.cpp` (explicit > beside-exe-if-exists
> env > PATH; empty = unresolved) instead of raw flag text; lane booleans remain
requested-previews, so consumers must read the path keys.
Deferred still:
hosted CI first run (no remote).

## Research split (docs/RESEARCH.md)

The deferred docs/research-evidence split (Wave138-139 ledger above) is
done: the exploratory sections formerly between `## Debate2 outcome` and
`## Phase B release verification` here (Treewidth survey through AMO
native-path optimization) moved verbatim to
[`docs/RESEARCH.md`](RESEARCH.md), indexed from `## Research findings`
above; load-bearing defaults/rejections stay in this ledger. Remaining
deferred item: hosted CI first run (no remote). Print-config helper paths
landed in the same squad round (see Wave140 tail above).

## PowerShell completion (completions/synsat.ps1)

Done: dot-sourcing `completions/synsat.ps1` registers a
`Register-ArgumentCompleter` for `synsat` (PowerShell has no
auto-discovered completion directory, so there is nothing to install
into a conventional path; the script ships under
`share/synsat/completions` like the bash/zsh files). It offers all 91
registry flags plus the `--stats=json` alias, completes the enum values
for `--strategy`/`--reduce`/`--restart`/`--initial-polarity` and files
for the eight file-valued flags and the positional DIMACS input, and
offers nothing for numeric values (an echo result suppresses
PowerShell's filename fallback there). Flag presence/staleness is pinned
by `tests/check_flag_parity.py` alongside bash/zsh. Verified live in
pwsh (`TabExpansion2` cases for flags, enums, alias, files, numerics);
no solver code or behaviour changed.

## Squad integration (integrate-final, on f51c30d lineage)

Integrated worker outputs: grouped `--help` (11 groups, 122 lines),
print-config resolved helper paths, PowerShell completion, docs/research
split (`docs/RESEARCH.md`), and removal of stale `SYNSAT_BUILD_GPU_*=OFF`
flags from both `.github/workflows/ci.yml` and `release.yml`. Solver-tuning
moratorium (`## Audit decisions`, above: reopen only with counter evidence
predicting >=20% effect on >=20 instances) and GPU-archived / AMO NO-GO
decisions are untouched: no solver defaults, heuristics, or GPU/AMO code
changed; C++ diff is help assembly and print-config/wiring helper-path
resolution only.

Final verification (Windows, VS2026 env via `build.ps1`):

- `.\build.ps1` -> `build.ps1: build and tests succeeded`;
  CTest `100% tests passed, 0 tests failed out of 29` (25.71s; the usual
  CMake warning that no kissat helper is packaged beside synsat in this
  build tree remains, satsuma.exe is packaged).
- `build\synsat.exe examples\tiny_sat.cnf` -> `s SATISFIABLE`, `v -1 2 0`, exit 10.
- `build\synsat.exe examples\tiny_unsat.cnf` ->
  `c UNVERIFIED: UNSAT without proof recording ...`, `s UNSATISFIABLE`, exit 20.
- `--competitive --print-config` -> `satsuma=` and
  `competitive_satsuma_path=` resolve to the packaged `build\satsuma.exe`;
  kissat path keys empty (no kissat in this build tree), matching runtime.
- `--help` -> 122 lines; usage and exit-codes lines unchanged.
- `python tests/check_flag_parity.py .` ->
  `flag parity OK: 91 registry flags present in bash/zsh/PowerShell completions and man page`.
- `git remote -v` is empty: **hosted CI first run remains blocked (no
  remote) and is not claimed as passing.** That is the sole remaining
  deferred item from this round.
