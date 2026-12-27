# Research findings (exploratory record)

Exploratory findings split out of [`docs/EVIDENCE.md`](EVIDENCE.md), which
remains the ledger of load-bearing measurements behind shipped defaults
and rejections. The sections below are moved **verbatim** (headings and
body unchanged) from EVIDENCE.md; no section or finding is dropped, and
the original `Temp/opencode/...` provenance strings are preserved as-is
(they name the author's local scratch space, not shipped artifacts).
Outcomes that changed a shipped default are summarised in EVIDENCE.md
under `## Research findings` there: Farkas lane default-ON (Wave122),
weighted-Farkas lane default-ON confirmed (Wave129), and the
proof-partition sweep keeping the 0.7 fraction (Wave135 knob, default
unchanged). Full archived measurement reports are in
[`docs/evidence/`](evidence/INDEX.md).

Current-state note (added after the C-default swap): the findings
below are historical records measured with the C++ solver, which was
the default `synsat.exe` at the time. On current `master` that solver
is opt-in (`SYNSAT_CPP_SOLVER=ON`, built as `synsat_cpp.exe`) and the
default `synsat.exe` is the C solver, which accepts none of the
competitive/cube/proof/`--diagnose` flags used in these experiments.
The moved sections themselves are unchanged.

## Treewidth survey (frozen30 subset, offline; Temp/opencode/treewidth/report.md)
- 19/30 measured (MD all; MF16 n<=6000; MF16/64 supplementary SDP_96/SDP_106/gus). Completed
  ordering certifies tw<=width; aborted runs certify nothing.
- Routing certificates <=20: EMPTY; also <=50 EMPTY. Smallest completed width 65 (lightsout).
  <=100 group (all bucket-infeasible 2^66..2^99): lightsout 65, factorize 75, toughsat 84,
  Carry_Bits 95, SDP_96 98 (MF64).
- No UB (abort): schooltt partial 254, mrpp 675, adv_gc_n100 656, constraints 610.
- Rigorous clause-clique lower bounds: constraints tw>=454 (only >100-certified),
  schooltt >=53, clique_n5 >=44.
- Small width does not predict tractability (medium conf): Spearman rho(width_ub, competitive
  time) -0.26 solved-only (n=12), +0.007 censored@60s (n=15); median solved time width<=100
  group 8.27s vs >100 group 0.094s. Original-CNF primal width is blind to preprocessing/XOR lanes.

## T-A Kissat single-component knockouts (probeTA, 36 cells @120s, 4.0.4)
Same-session BASE ratios (load-bearing = timeout@120 or >3x). All six options exist.
- schooltt: FACTOR-OFF 5.76x (73.64s, 11.5x conflicts, eliminated 46,995->8,394). Others <=1.50x.
- clique_n5_k10: FACTOR-OFF timeout AND CONGRUENCE-OFF timeout (unpredicted; factored preserved
  434, units 137->0; interaction/trajectory caveat, combo cell owed). Backbone 0.85x null.
- homer20.shuffled: FACTOR-OFF timeout. Backbone 0.96x perfect null.
- gus-md5: NO single carrier (all 0.82-1.19x; substitute 14,629->0 yet 0.93x) => PROBE effect on
  gus is a bundle interaction, not congruence/substitute alone.
- SDP_96 control: backbone 4.55x / congruence 10.38x / substitute 7.37x off-ratios BUT base
  congruence/substitute output = 0 and factor-off speeds up (0.16x) => trajectory sensitivity, no clean read.
Adjudication: factor hypothesis CONFIRMED (schooltt/clique/homer); backbone/transitive carriers
REFUTED; gus congruence->substitute single-carrier REFUTED. Caveat: Kissat factoring trajectory
effect does not automatically transfer to synsat --binary-factor (prior audit: 1.41% net saving,
f pristine-factored export solved by synsat); mechanism may be factoring x elim/probe interaction
inside Kissat, or synsat's binary-only factoring differs in form/gates.

## Constructive prototypes P1/P2/P3 (Temp/opencode/p1-enum, p2-affine, p3-residual; synthetic scales)
- P1 plain structural enumeration FALSIFIED as baseline: bit-parallel DFS ~200M leaves/s;
  parity4 k8 space 3.09e15 (60s covers 3.9e-6; ~177d conditional) vs CDCL 122,886 dec/2.36s;
  k9 no witness in 11B leaves; memo k6 exhausts 30.3s, k7 unfinished. Needs >=2.6e5-6.5e6x pruning.
- P2 affine census (same-support extraction k<=6, exact GF(2)): 1 inconsistent (lightsout q=515,
  100% cov); 0 enumeration-small (min consistent n-q=568 toughsat); 19 zero-eq incl randxor/xor_op
  under same-support (synsat transform uses richer extraction); 10 factor-only (gus n-q=40,813).
  2^{n-q} enumeration bites only via inconsistency on frozen30.
- P3 residual width F|B (policies hitter/edge/random, b<=48, plain+UP): NO live UB<=50 anywhere.
  Constraints hitter: LBres 454->12, UB 112 (b16); live repaired b15 UB113 (certified drop >=341);
  grid cubes dead (fragile: 17/18 repairs fail). Clique plain drop exactly |B|=48 (UB241 b48);
  LBres 44->1 != width collapse. Schooltt all abort, LBres 53 unmoved.
  => tw(F|B)>=tw(F)-|B| false for CNF simplification (satisfied clauses delete edges); strong-plain
  backdoor demand proof (adversarial beta) restores b>=434 for constraints at width<=20 only.

## Farkas lane prototype (Temp/opencode/farkas; python exact-rational, not yet integrated)
Detector v2 (polarity-aware AMO cliques incl. transposes/blocks via exhaustive Bron-Kerbosch,
missing-pair completeness re-checked) + partition Farkas certificates (ALO +1 / AMO-partition -1):
- php_sudoku_p20_h19: REFUTED (20 ALO w19, holes 19/19; RHS 1; D_used=7600, Z=760, R=39).
- clique_n5_k10: REFUTED (REVISES seat06 CE5 verdict): 9 size-50 block cliques partition 450 vars,
  RHS 10-9=1; x=1/45 fractional witness violates blocks. D=22500, Z=900, R=19.
- homer20: REFUTED in literal space (REVISES seat06 NO-v1): 22 disjoint K20 literal cliques
  transversal to 40 ALO groups, RHS 18. D=8800, Z=880, R=62.
- rphp_p25: LP-FEASIBLE, abstains (RHS 0; witness x=1/25 layer-1; staged layer-2 UNVERIFIED).
All certificates independently re-verified from raw CNF with Fraction arithmetic (42/42 PASS).
Checker spec: native exact checker (LRUP translation exp-class); v1 needs NO DEFINE change;
farkas_verified trust input gated on formula_id_original match. Integration prototype pending.

## P2b solver-grade XOR extraction census (Temp/opencode/p2b; synsat counters, 60s caps)
Prim rank/eq counts are in stdout text (c xor-gauss blocks=... prim_rank=...), NOT stats-json.
- randxor: P2 same-support 0 eqs -> solver window/super blocks=600, super_vars=572, rank=566,
  inconsistent=1 (prim 0). Refuted at 0 conflicts (seq xor-gauss + competitive, method=xor-gauss).
- lightsout: P2 529 eqs/q515 inconsistent == solver prim 529/529/515 identical.
- xor_op: xor-gauss window/prim all 0, UNKNOWN@60s (4.33M conflicts); feature-transform lane does
  the work (blocks=60100 = P2 partial groups, correctly not promoted; clauses 477,680->66,340).
- toughsat prim 35/90/35 (P2 32/86/32, +3); factorize 865/1684/865 (+46); gus 28728/43640/28728 (+144).
  All consistent: no enumeration shortcut (n-q remains huge); value = GE-in-CDCL component only.
- Anomaly: toughsat shadow fp_prim_inconsistent=1 despite SAT (model verified 16802/16802) =>
  that shadow field is unreliable, mechanism unresolved. Do not gate on it.

## Bench2: T-A combo cells + kappa ladder (Temp/opencode/bench2, sequential quiet polls)
- Clique both-off (congruence=0+factor=0): TIMEOUT@120, stats track factor-off exactly
  (factored 0/elim 50) while congruence-off alone preserved factored 434/elim 641 => REDUNDANT/
  masking interaction, not additive. Homer both-off = factor-off phenotype (congruence inert).
  T-A interaction question closed: factor is the carrier; congruence-off timeout on clique is
  trajectory masking under factoring presence, no synergy when both off.
- Kappa ladder (7 competitive-solved, ABAB threads 8/12, 28 cells all SAT, quiet polls):
  median wall8/wall12 = 0.980, median 12/8 = 1.021, PAR-2 t8 25.603s vs t12 26.521s (ratio 0.965).
  Predictions were 0.667 (knee k=8) / 0.851-0.880 (linear) / >=0.95 (headline-dead): result is
  HEADLINE-DEAD branch. Same-method subset (n=4) median 0.976 unchanged. => seat08 kappa PAR-2
  improvement claim (379.7->333) NOT supported; thread budget 8 vs 12 is a wash on this panel.
  No default change (current auto budget stands; no evidence to move it either way).

## SOB 3-arm A/B (scratch, Temp/opencode/sob-ab; conflicts primary, walls not claimed)
Arms (env SYNSAT_SOB_ARM): 1 sim-last, 2 hard-never+failed-literal fallback, 3 gate-blocked.
Arm0 bit-matches census on all 3 (89,657 / 273,315 / 41,738 conflicts).
- Arms1/2 conflicts vs control: p4k8 UNSAT 5.08x, p4k9 SAT 1.86x, x4n5k9 SAT 38.51x. NEGATIVE everywhere.
- Arm2 == Arm1 bit-for-bit; fallback_invocations=0 everywhere (also 8+ diagnostics): once structural
  vars assigned, UP derives all sim vars (A2a mechanism confirmed; probing fallback unexercised).
- Arm3 gate-blocked: 180s timeout on all 3 (0 sim decisions at 100k conflicts).
- Engagement: arms1/2 role_truth=0 (zero sim decisions) vs 43-55% control; prefix-complete share 0/0.
=> Hard structural-only branching FALSIFIED on conflict metric: sim decisions do useful trajectory
work (learning guidance), decision-share upper bound (43-55%) does not convert to saving.
Patch (env-gated, +246 lines) NOT merged: archived at sob-ab/sob-ab.patch (applies clean vs HEAD
18bca74) for possible soft-priority variants; mainline keeps control picker + Wave119 counters.

## P3-v2 residual backdoors (Temp/opencode/p3-v2; 103 records, signed policies, UP eff-charged)
- Consistency-aware hitter on constraints b=15: LIVE at greedy stage (0 flips), kills all 39,218
  >=21-var clauses, LBres 12, MD UB 113 (systematic reproduction of P3 post-hoc probe).
  CA b=16 fails (dead); CA b=48 LIVE only by destroying 3,355 targets. Clique CA fails joint
  target (7-8/10 remain); schooltt CA48 LIVE with 669/697 targets remaining.
- Adversarial-beta premise HOLDS for every tested B (orig hitter + CA, b=15/16, all instances;
  every max-distinct clause: 16/16, 10/10, 697/697): live falsifiers LBres 449/43-44/53 =>
  graph-sb_tw<=20 AND sb_tw^eff<=20 REFUTED for those B sets (R2-03 repaired lemma).
- Weak <=20/<=50: UNDECIDED, no live exhibit <=50 anywhere (best live plain UBs 113/241/none;
  best live UP clique 64 at eff=350 charged). Schooltt still no completed UB (non-finding).
- sb_UP refuted for B sets with exhibited UP-undecided beta (clique adv-live, schooltt edge/random).
- Packing demand (any B, graph w=20): constraints >=518, clique >=240, schooltt >=23,001.
=> Assignment-induced simplification is real and policy-dependent on constraints; strong/UP
backdoors at usable sizes refuted for tested sets; weak-backdoor existence remains open.

## Farkas lane default-flip gate (frozen30 OFF vs ON, interleaved, Temp/opencode/farkas-gate)
GO on all pre-registered criteria: solved ON 26 == OFF 26 (baseline recaptured); 3 proof-backed
UNSAT conversions (clique D22500/Z900, homer D8800/Z880, php_sudoku D7600/Z760; all via
farkas-lane, OFF were satsuma unverified); ZERO verdict flips; ZERO SAT->UNKNOWN; fast-set
median wall ON/OFF 0.9466 (n=23, <=1.05 bar); no Farkas-caused timeout (detector <=0.054s,
27/30 abstain + 3 refute). Tail slowdowns (toughsat/sembuster_4200/Medium_b30_61) resolved by reps:
medians ON/OFF 1.04/0.99/1.02 (race-winner variance, abstain cost ~0.001s). => Wave122:
Farkas lane DEFAULT ON in competitive (kill SYNSAT_NO_FARKAS_LANE=1). Competitive baseline
now 26/30 with PB-UNSAT count +3 vs Wave118-era trust harvest (PB recount 15 PB SAT + 3 PB UNSAT = 18; cf. gate recount)
expected at recapture; verify at next control capture).

## F-burst emission histogram (Temp/opencode/fburst; Kissat DRUP --flushproof=1, 75ms sampling)
- factorize: wall 20.78s, 384,336 conf, 72.1MB proof, 850,320 records; quantiles t25/50/75/90 =
  0.223/0.485/0.765/0.900 (near-uniform). alpha(beta=0.1)=0.099.
- gus-md5: wall 55.13s, 49,784 conf (probeTA BASE trajectory), 58.7MB, 960,142 records;
  front-loaded (t50=0.295; 41.8% records in first 0.83s + mid burst 16.1-16.5s). alpha=0.028.
- Verdict: burst FALSIFIER NOT TRIGGERED (alpha << 0.3 threshold, canary 0.5 absent). Implied
  n_c = ceil(rho)=2 binding (tail 0 at n_c=2 all variants); no burst tail owed for factoring/gus bursts.
- Caveat: --flushproof=1 REQUIRED (else curve = stdio buffering). gus rhoB unmeasured, not fabricated.

## Overlap census on residuals (Temp/opencode/overlap; same-support k<=6, validator 160/160)
o_primary = q_same - q_incr with q_incr=q_eff-q_fix (no FUNC stage; simplify-only, sigma not UP-closed).
- constraints (q_root=0): CA15 live q_incr=6 (o_vs_root=-6, creation); random same-B dead leaves 4/2/1;
  adversarial live 6. Root has no equations to fix.
- toughsat (q_root=32): depth8/16 q_fix=32 (monotone), q_same 31, q_incr +2/+3, o_primary 29/28.
- factorize (q_root=819): depth8/16 q_incr +4/+7, o_primary 819 (all root rank overlaps fresh).
F-R1 (q_incr>0): passes 9/9 sampled sigmas incl max-|U| branches (small magnitudes). F-R2: toughsat
complete fresh yield 31 (not ~0); 0/9 inconsistent (F-R3 not subtree-weighted, no traversal).
Destruction: 0 rows pushed >6 vars (restriction-only; substitution gadget rate not measured).
Pivot intersections coincide with o_primary same-order but mixed-order bases disagree sharply
(factorize root 246 vs o=819); pivot intersection measures basis choice, as predicted (seat05).
Root q cross-checks vs P2 exact (0/32/819).

## E1' UP-tree exhaustive on constraints CA15 (Temp/opencode/e1prime; 32,768 leaves, validated)
Tree: 331 nodes, 32,717 conflict / 51 undecided leaves (half pruned at depth 1; eff p50/p95/max
95/474/479). Incremental UP single-run wall 4.64s (T_UP 14.0ms/node).
K03-1 KILL via undecided bar (Bar A passes 4.64s << 60s): 51 undecided residuals near-original
(edges 194k-208k/216,700, LBres 221-449); size-scaled Sigma T_CDCL est. 2,106-2,854s >> C_dir;
win needs <=1.09s/leaf implausible. => P-UP-tree FALSIFIED on constraints.
E1b live-density: CA15 live 40/1024 (all LBres 449) => realized TAB-VE >= 40*2^450 ~ 2^455.32
conditional (>=2^450 proven); orig15 live 512/1024 => >=2^459. Graph-sum 2^460 not realized.
DP fold NOT triggered: P_B aborts pair-cap at step 3 (547M pairs); greedy P_pi aborts 1.5M-clause
cap after 1,525 steps (4.3% budget). Neither UP-tree nor DP elimination owns constraints.
=> Weak-backdoor residual solving on constraints: dead end via both routes measured. Abstain stands.

## Weighted-Farkas LP scout (Temp/opencode/wlpscout; exact rational simplex, all-30)
Self-test PASS (php R39/B1/D7600/Z760, clique R19/B1/D22500/Z900 controls via simplex path).
- adv_gc x4 INFEASIBLE non-partition B=1 (weighted-feasible, words=1): n50_k14 R29/D3150/Z420,
  n100_k10 R21/D1210/Z220, n200_k12 R25/D2028/Z312, n300_k10 R21/D1210/Z220; multipliers +-1,
  margin 1; pattern = (k+1)-vertex ALO vs k per-colour clique subsystem. Certs independently
  re-verified from raw CNFs. Seat08 flip condition MET (4x): weighted Farkas -> rank #2.
  Producer-side detector extension remains (certs already valid v1 format).
- Named abstainers all LP-FEASIBLE [proven]: rphp x=1/25 layer-1, lightsout x=1 (0 AMO rows),
  toughsat x=1/2 SAT control.
- Sweep: 22 FEASIBLE / 7 INFEASIBLE (3 partition + 4 adv_gc) / 1 UNVERIFIED (gus, tableau cap).
  FEASIBLE scoped to detected-row systems under caps; INFEASIBLE unconditional.

## D0 SD0 readout (Temp/opencode/sd0-read; merged binary, census conflicts exact 89657/273315/41738)
Blocker: merged synsat_synth has SD0 counters but NO SYNSAT_SOB_ARM (arms unmerged in sob-ab patch),
so control-vs-arm1 HLG reads are UNDECIDED. Within-control per-role analogue (same thresholds):
- HLG-A (sim-asserting clauses higher quality) REFUTED all 3: dMeanLBD(sim-struct)=+0.035/+0.199/+1.453
  (needs <=-0.5), LBD<=6 share -8.5/-9.5/-18.3pp (needs >=+5pp); gap survives btlevel normalisation (+20/+15/+28%).
- HLG-B (activity focus) UNDECIDED/split: margin r in [1,1.43) for 88.5-89.5% of sim picks (dose-0.7 flips ~89%).
- HLG-C (trajectory chaos) UNDECIDED. Anomalies 0; census-off bit-identical (89,657).
Interpretation: sim decisions do NOT help via learned-clause quality (analogue); hard-arm harm must come
from activity/trajectory channels or analogue!=arm-read gap. Soft-dose programme needs SOB arms merged.

## Farkas weighted-lane frozen30 gate (Temp/opencode/farkas-gate2; OFF=kill vs ON=default v1+staged+weighted)
Solved ON 27 vs OFF 26 (adv_gc_n50: OFF TIMEOUT@30 -> ON UNSAT proof-backed 0.065s).
8 proof-backed conversions vs OFF: clique, homer, rphp(staged), php_sudoku, adv_gc_n200/n300/n100/n50.
Only verdict difference is idx20 gain (UNKNOWN->UNSAT); ZERO SAT<->UNSAT flips, zero SAT losses.
Fast-set median wall ON/OFF 1.012 (n=22 <=1.05 bar). PB harvest now 15 SAT + 8 UNSAT = 23 expected.
=> Weighted lane default-ON CONFIRMED by panel gate (Wave129 stands). Saturation: remaining
PB-UNSAT headroom on frozen30 = UNSAT instances still unverified/timeout (gus, constraints, factorize...).

## SOB dose ladder V1 (scratch, Temp/opencode/sobb-dose; conflicts vs control, bit-match verified)
dose 0.7/0.4/0.1 sim-penalty multipliers: p4k8 1.96x/3.93x/4.44x, p4k9 1.06x/1.25x/4.05x,
x4n5k9 9.46x/TIMEOUT/TIMEOUT (arm1 hard: 5.09x/1.86x/38.51x). Stage bars: medians all >=0.95
falsifier; dose 0.7 already has 9.46x cliff => R-dose-3(b) family-dead. Monotone harm, no inversion.
Decay exploratory: p4k9 0.35x but x4 16.2x (chaos-shaped, no claim). HLG-A proper split (mean-LBD
leg holds p4/arm1, reverses x4-0.7; <=6 leg fails p4k9 throughout).
=> Soft sim-penalty guidance FALSIFIED on these instances. Patch archived unmerged (applies clean).
Structural-branching programme (hard + soft) closed negative; sim-variable branching is load-bearing
for trajectory for reasons beyond clause quality (HLG-B/C undecided but dose response is monotone harm).

## V3a probe-only synthesis (scratch, Temp/opencode/v3a; census control = NO inprocessing)
Correction: census/SOB control arm0 had no inprocessing (brief erred saying bundle); both controls run.
Conflicts vs census control: probe_only 1.071x/0.680x/12.419x (median 1.071 FAIL stage-1 bar),
probe_sim 1.023x/0.172x/5.622x (median 1.023 FAIL). Yield falsifier FIRES: assert_sim ~0 on all cells
(pooled 3/534 worst cell); root probing harvests structural units, essentially no sim units.
Vs bundle control probe_sim median 0.746 would pass but unattributable (assert_sim 0/0/3; likely
root_simplify side-effects) and fails vs census. Bit-identical default, CTest 5/5 scratch.
=> V3 FALSIFIED. Patch archived unmerged (probe-only wiring + sd0_probe_* counters in patch only).
Structural guidance programme fully closed: hard arms, dose ladder, probe completion all negative.

## Rho_syn replay screen (Temp/opencode/rhosyn; PHP ladders DPLL+UP, n=6..12)
Cross-instance rho_syn FALSIFIED: exact-component reuse 0.0000 and proper-subset psi(G) subset F|beta
0.0000 at n=6,7,8,9 (incl largest exhausted n=9 PHP10,9 T=725,759); both kill reads fire (<0.5).
Within-instance memoisation rho rises 0.397->0.897 (aggregate 0.883) but cross-instance contributes 0.
Structural block: residual never splits (>1 component nodes = 0 all runs); caching degenerates to
whole-residual memo; identity embedding blocked by 100% top-pigeon anchoring invariant (best near-miss
203/204 clauses). Static-ordering positive control: cross_subset 0.4591 at n=7 (still <0.5, n=8 capped).
n=10,11,12 NODE_CAP capped/non-diagnostic. => Cross-instance component reuse dead on PHP ladders.

## Planned: generalized LP-relaxation subsystem detector (fleet-brief motivated, 2026-12-13)
Hypothesis [conjecture]: exact-cover/maximality CNFs (fleet AG25 shape: HiGHS decisive via native
LP/MILP where all CNF lanes UNKNOWN) may admit small LP-infeasible subsystems over detector rows
(T1 ALO / T2 AMO) beyond partition + transversal patterns: i.e. generalized weighted-Farkas
subsystem search as a detector lane (exact checker already accepts general multipliers, B<=63 int64).
First scout (Temp/opencode/lpgen): gus-md5 (wlpscout UNVERIFIED, tableau cap), factorize,
constraints: B=1 subsystem search first, exact Fraction verification of any cert. Producer
implementation only after a cert is found outside known patterns. Fleet CNFs not available locally
(Documents/PNP has findings text, zero .cnf files), so scoping is on frozen30 abstainers.

## Fleet AG25 field report (external, as reported 2026-12-13; not reproduced here)
Source: PNP fleet brief + solver table (their runs, their numbers; CNFs not supplied, findings
text exists locally at Documents/PNP/*-findings.md, fleet-claims.md 1.8MB).
- SynSAT 9 mentions / 0 decisive: every substantial run UNKNOWN (80ff 6070v/62k clauses 65s;
  f2d2 competitive 240s; 0ca3 5346v/477k clauses 240s; ec9b 120s, Kissat lane sublimit ~84s;
  5178 corrected CNF 120s UNKNOWN vs standalone Kissat relaxed-encoding UNSAT 118.8s).
- HiGHS was the workhorse (148 mentions/24 decisive: exact LP bounds, fractional covers, MILP
  infeasibility, UNSAT cores) by expressing maximality/quota/global constraints natively;
  greedy/python screens 411 mentions/45 decisive (fast negative results).
- Fleet's one SynSAT "win" was their own CNF sign error (spurious instant UNSAT on 5178),
  caught by their independent validation; not a SynSAT bug.
Lessons adopted: encoding expressiveness (not search) was the bottleneck on that workload;
budget slicing can starve the best lane invisibly (now measurable via Wave132 lane walls:
gus 3s smoke shows kissat lanes at 1.39s vs baselines 2.83s); certified mode fences the fast
unverified lanes exactly when proof is needed (mitigated only for Farkas/GF2 families);
findings shipped without instance files = not reproducible (contrast our hash-archived reports).
Actions taken: Wave132 lane/encoding/satsuma observability, README mode-choice guidance,
LP-generalization scout above. Open: fleet CNF request (instances would let LP scout + lane
allocation be tested on the actual workload); adaptive lane allocation design after
lane-delay measurement on frozen30 timeouts.

## Lane-delay analysis + fleet instances 80ff/5178 (Wave132 binary; Temp/opencode/lanedelay, fleet80ff)
- Fleet "84s of 120s" explained: kissat-proof-lane 70% partition by design (remaining*0.7,
  competitive_search.cpp:2089; measured ratio 0.7004-0.7007 all UNKNOWN runs); NOT start delay.
- Auto budget (24 threads): no admission starvation; post-detector lanes lose only detector_seconds
  (0.27-2.05s) + <=1s lag; zero aborted_queued. At --competitive-threads 4 FIFO starvation exact:
  kissat-seed waited for proof 70% expiry (21.84s of 30s cap), ran 8.365s (27.9%); trio aborted_queued.
- Wave133 fix: kissat-seed launched BEFORE kissat-proof. Verified gus@t4 seed wall 27.90s (falsifier
  <15s not triggered), factorize@t4 UNSAT 22.1s via kissat-lane (<=35s falsifier not triggered),
  auto spot n50 farkas win unchanged. Satsuma before/after now carried in lane summaries (was winner-only).
- Fleet regenerated instances (SHA verified): 80ff-base.cnf (6070/62158) competitive@120 UNKNOWN
  (reproduces fleet): all lanes ~full cap except proof 83.8s (70%); satsuma telemetry: vars 6070->6070,
  clauses 62158->62138 (lane active 119.7s, removed ~nothing; active-but-insufficient, now measurable).
  5178-corrected-relaxed.cnf (6732/23487, sha 417495ea...) competitive@120 UNKNOWN: kissat-lane full
  119.9s did not finish (fleet standalone Kissat repro UNSAT 216.4s this time vs 118.8s original;
  ordering/load discrepancy theirs to note). enc: 80ff fracbin .887 maxlen30; 5178 fracbin .594 len8+ 2754.

## Runtime profile (perf 6.1, WSL Linux Release build, plain sequential 60s; Temp/opencode/perf/)
- gus-md5: propagate 56.7% self, analyze 26.1%, VSIDS heap (sift_up 7.5% + bump 3.3% + sift_down 2.2%)
  ~13%, remainder inlined (unknown 7.8% children over bump/sift/literal_redundant).
- schooltt: propagate 45.3%, sift_heap_down 28.3%, sift_heap_up 6.4% (heap ~35% combined),
  cancel_until 3.6%, literal_redundant ~5.8% incl. inlined unknown. Heap share correlates with
  schooltt's 577 decisions/conflict (pop-max per decision).
- Bottleneck order: propagation first everywhere; conflict analysis second on gus-class;
  VSIDS heap third but dominant-second on high-decision instances. Function-level only (no -g lines).
  Linux build: WSL DebianSlim clone+cmake Ninja Release (g++), linux-perf installed (nvidia-dkms err noise).
- perf stat (15s plain): gus IPC 0.35, cache-misses 414.6M = 31.34% of 1.32B refs, branch-miss 7.37%,
  page-faults 13,013 (935/s). schooltt IPC 1.23, cache-miss 34.51% of 1.84B refs, branch-miss 2.63%.
  Cache-miss sampling (gus 30s): misses track cycle hot spots (propagate 52%, analyze 28.8%); no
  separate miss hotspot; both instances are cache-miss-heavy (~1/3 of refs miss) at opposite IPCs.

## Generalized LP subsystem scout (Temp/opencode/lpgen; exact Fraction, verifier 24/24 PASS)
Controls reproduced via new SeedRuleA path (php R39/B1, adv_gc_n100 R21/B1, margin 1).
- gus-md5: LP-FEASIBLE both tiers proven (Tier-A CG witness denom 100; Tier-B 225-row subsystem
  converged) => NO Farkas subsystem exists at any R/B over detector rows. Hypothesis falsified for gus.
- factorize: LP-feasible both tiers (UP+1/2). constraints: Tier-A feasible proven; Tier-B UNVERIFIED
  under named caps (CG row cap 260 @iter8, 608 violated pending; triangle BFS truncated); not a claim.
- Fleet 80ff + 5178: LP-FEASIBLE both tiers proven (exact witnesses over all rows; 5178: 2611 UP-forced).
  Cross-checks: 80ff fleet geometric LP bounds ~10.407-10.973 <=11 [external]; agreement feasible-side,
  no numeric reproduction claimed (different LP); 5178 feasibility consistent with LP-relaxation gap
  vs Kissat Boolean UNSAT. => Generalized detector-row LP subsystem hypothesis FALSIFIED at template scope;
  HiGHS decisiveness on fleet shape comes from objective bounds + MILP branching over richer rows, not
  pure LP infeasibility over ALO/AMO templates. Producer prototype NOT triggered (no cert outside patterns).

## Proof-partition sweep (Temp/opencode/pfactor; fractions 0.5/0.7/0.85/1.0, 5 instances)
Verdict/trust identical in every arm. Proof-winner median wall ratios vs 0.7: +7.7%/+8.0%/+4.2%
(<20% bar). Knob binds exactly (gus@60 proof walls 29.0/40.3/49.2/57.9s) but SAT winners solve
in 1-5s (cap never binds) and factorize is check-bound. => KEEP 0.7 (evidence LOW, n=1/cell).
Wave135 ships env knob SYNSAT_KISSAT_PROOF_FRACTION (default 0.7) for future tuning.

## Native AMO lane prototype (scratch, Temp/opencode/amo; NO-GO as accelerator, patch unmerged)
Detector-fed add_native_at_most_one (39 PHP groups on php_sudoku in 0.0015s; cost <=0.070% wall).
A/B all UNKNOWN both arms (efficacy inconclusive, no flips). Native propagations replace binary
propagations (14.0M vs 14.8M php) but binary visits remain => additive double-scan overhead
(~half throughput on adv_gc at 2048-group cap, medium conf). Detector flaw: degree-descending
seeds burn work cap on triangle-poor hubs (80ff: 0 groups, cap_work).
KEY SEMANTICS: native_at_most_one_reason SYNTHESISES the reason clause unwatched (pair clause need
not be in DB) => REPLACEMENT design feasible (drop covered pair clauses; proof-off by construction,
throws in proof/LRUP mode). Next prototype: replacement + fair per-seed detector budget (share
Wave134 diagnose greedy cover) + conflict-budget throughput evaluation. Fleet note: 80ff diagnose
scout found groups_ge3=0 (847 pairs only) => replacement expected-null there; PHP/clique/adv_gc are targets.

## LP-guidance prototype (Wave136; Temp/opencode/onto; env-gated, inconclusive A/B)
Float simplex over detector template rows (ALO>=1, AMO clique rows <=1, full cliques not pairs),
phases from LP solution applied sequential-only under SYNSAT_LP_GUIDE=1 (default off bit-identical,
verified 153 conflicts php65). Probes: php infeasible abstains; fleet feasible engages (330/360 phases).
60s A/B all UNKNOWN both modes: fleet conflicts 80ff +1.47%, 5178 -14.19%: falsifier (worse both)
not triggered but abstain-instance swings up to +39% show timeout-conflict noise dominates; no help/harm
claim. adv_gc abstains cap_vars/cap_bk_cliques (subsystem statement, not global LP under caps).
Merged as experimentation platform only; no default change.

## AMO replacement v2 (scratch, Temp/opencode/amo2; NO-GO promotion, patch unmerged)
Replacement (erase covered pair clauses, native-only): php 39 groups/7030 erased, clique 55/20025,
adv200 2048-cap/7564, adv50 784/11900; fleet 80ff+5178 zero groups>=3 (inert, bitwise-identical counts).
Detector <=0.011s everywhere. Eval (--seed 1, scrubbed): php replace +2.2% wall-cap conflicts, wash at
conflicts-cap (identical trajectories); clique -8.0% wall-cap; adv200 -11.8% (heavy-overlap native scans);
zeroing binary_visits (195M->0 php) buys ~nothing: reason-cache hashmap + group scans eat the saving.
Falsifier (php below control) NOT triggered; promotion NO-GO as-is. Fix experiments listed in report S7:
reason-cache indexing + occurrence-scan layout are the overhead suspects. Patch archived (apply-check ok).

## AMO native-path optimization (scratch, Temp/opencode/amo3; NO-GO-final, unmerged)
Attribution: already-false visits 67-93% of native scans; hash lookups 1/native-prop (2.99M php,
4.66M clique, 17.4M adv50); duplicate pair visits 2.82x clique. E1 pair->reason index: php -4.1%.
E3 first-seen dedup+E1: php -7.2% adv50 -10.4% trajectory preserved. E3s sorted+E1 (final):
clique -14.3% adv200 +9.1% (inherited trajectory cost). True-count early-exit rejected analytically
(O(degree)/assignment ~3.6B ops/30s clique to skip <1% visits).
Final eval (interleaved replicates +-1%): php +9.38%, clique +6.21% conflicts@30s wall-cap,
pooled median +7.85% < 10% pre-registered bar => NO-GO-final (mechanism works, early +15-19%
pilots did not replicate = session variance, excluded per bar.md). Zero verdict changes, models
verified, GC-remap exercised (59-61 GCs solved-PHP panel). AMO direction closed; patches archived.
