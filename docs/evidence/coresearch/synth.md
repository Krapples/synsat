# Core-search redesign synthesis (wave 49 fleet, HEAD ea728f1)

Sources: coresearch-anatomy, coresearch-kissat (Kissat 4.0.4 source),
coresearch-plan, coresearch-rejected, coresearch-lit, coresearch-opus (free),
coresearch-sol (free). ANATOMY-CMP pending at time of writing.

## Consensus (independent convergence)

1. The core loop is not the problem statement; phase trajectory + learned-
   clause quality + missing in-search simplification are. (Opus, Sol, planner,
   anatomy all land here from different angles.)
2. SDP_106: 66.8% binary / 33.2% ternary input, nothing longer. Learned
   clauses avg 81.5 lits = the ONLY long clauses, <1% of propagations.
   Dwarf is the only active reducer under CLI defaults; 3315 scans/conflict,
   mod-32 level abstraction saturates on wide clauses.
3. Rephase in synsat: B,O,B,I schedule, linear 1000*k cadence, unconditional
   best-reset, no walk step, restart-coupled only, starved in stable mode,
   unreachable under --no-modes. Kissat: B,W,I,B,W,O, interval
   1000*k*log10(k+9)^3 conflicts, stable-only gate, flush-to-level-0,
   best survives W/I/O (resets only on B), walking = local-search phase
   diversify. K5 ablation: rephase load-bearing (schooltt/SDP/gus timeout
   when off; mrpp ~3x).
4. Vivify: Kissat runs it inside probe(), effort 100 per-mille of ticks since
   last probe, split tier1:tier2:tier3:irredundant = 3:3:1:3 by dynamic glue
   tiers, prioritized-clause carry-over, irredundant delay on low yield,
   BEFORE factor/eliminate. Synsat vivify has effort budgets but no dynamic
   tiers, vivified flag semantics differ, vivify sits after eliminate.
5. Factoring: Kissat in-search, last in probe(), gated by rounds + new-literal
   watermark, bound = elimination bound. Synsat's is a one-shot binary
   preprocessing transform (keep lane; stage in-search variant separately).
   Proof limit stands: factored UNSAT not DRUP/LRUP-certifiable (RUP-only
   checkers) — proof-ineligible with unfactored fallback unless/until a
   RAT-capable format lands.
6. Inprocess-default-ON measured worse mechanistically: on SDP, BCP/conflict
   3907->3164 but long scans/conflict 2500->6813, dec/conflict ~unchanged.
   Blanket inprocessing stays off; SCOPED vivify-only rounds are the open form.
7. Diagnosis before surgery: ANATOMY-CMP (props/sec, props/conflict,
   learned size, both solvers) + perfect-phase test (SAT pair: schooltt,
   SDP_106 — both SAT; gus/constraints UNSAT so phase work is worthless there)
   + lit's restart-replay measurement (propagation discarded/replayed per restart).

## Ranked core-change program (impact order, not risk order)

P1. REPHASE-REDESIGN (synsat.cpp phase machinery): port Kissat schedule
    B,W,I,B,W,O with conflict interval 1000*k*log10(k+9)^3, stable-mode gate,
    flush-to-level-0, best-survives-WI/O semantics, ADD walking step
    (bounded local search over current assignment for phase setting).
    Attacks: schooltt + SDP_106 (SAT), mrpp guard. Proof-safe (phases never
    in proofs). Decisive test: panel @120s plain (SDP/schooltt/gus/constraints/
    mrpp) PAR-2 -10% + solved-at-cap, mrpp conflicts ±5%, zero flips.
P2. DWARF-EXACT (anatomy C1+C3): replace mod-32 level mask with exact
    level_seen_ stamp (verdict-preserving), cheap-first reason ordering +
    per-candidate budget cap reusing existing abort semantics.
    Attacks: 3315 scans/conflict directly. Decisive: SDP_106 props/conflict
    and wall at fixed conflicts (200k), verdict-identical trajectory check.
P3. SMALL-CLAUSE-STRENGTHEN (anatomy C2): enable/binary-strengthen in analyze
    (existing code, CLI-off today) + NEW ternary resolvent step.
    Attacks: SDP binary/ternary incidence, learned quality. Proof: derived
    clauses via RUP-logged resolvents (existing discipline), verify roundtrip.
P4. VIVIFY-SCOPED (planner VIVIFY-LONG-LEARNED + Kissat cadence): vivify-only
    rounds on learned clauses >=16 lits, effort as per-mille of search since
    last round, positioned probe-like (before eliminate/factor), later dynamic
    glue tiers 3:3:1:3 + prioritized carry-over. NOT blanket inprocess.
    Attacks: SDP_106 (K8), learned quality. Decisive: panel PAR-2 + SDP props/conf.
P5. TERNARY-FAST-PATH (Sol): size-3 clause specialization bypassing general
    circular watcher search. Attacks: ~1719 ternary fetches/conflict on SDP.
    Decisive: props/sec on SDP_106 fixed-conflict run, verdict-identical.
P6. RESTART-REPLAY (lit): measure discarded/replayed original-clause
    propagation per restart first; only then design (e.g. trail-phase
    retention variants). Measurement ships before any change.
P7. Queued A/Bs (already prepped, run on idle machine in order):
    COMBO lane A/B, SDP minimization budget (--minimize-budget-scale patch
    ready, NOT applied), learned-size cap (--learned-max-size patch ready,
    arms 64/32/16; env-runner hazard noted in registry §20 — adapt to CLI).
    Registry open candidates folded in where panel allows: shrink >56,
    faithful FO, LRB RSR-off A2 / CHB-lite A3, reuse-alone, gated vivify-only
    (= P4), substitute lane-scoped (gus-only 0.8085x, below bar — stays off).

## Sequencing

1. ANATOMY-CMP lands -> fix P1/P5 expectations (props/sec ratio; if synsat
   <0.6x kissat props/sec, P5 jumps the queue).
2. Scratch implementations P1, P2 (disjoint-ish regions of synsat.cpp;
   isolated temp builds, ctest + smokes, diffs reported, NO promotion).
3. Idle-machine timed panel A/Bs with pre-registered GO/KILL (planner §2):
   PAR-2 -10% + solved-at-cap, mrpp ±5%, zero flips, frozen30 no-regression,
   proof roundtrips. Promote one revertible commit at a time.
4. P3/P4 scratch next; P6 measurement early (cheap, informs restart policy).
5. REBASE-PREP (median-of-3 frozen30) remains last, on final HEAD.

## Open questions

- ANATOMY-CMP: props/sec ratio + whether kissat solves schooltt/SDP_106
  inside budgets synsat times out at, and its anatomy there.
- Perfect-phase test feasibility (phase-seeding option in synsat --help).
- Whether earlier inprocess-OFF test ever covered vivify-learned-only
  (registry: gated/vivify-only listed OPEN — treat as untested).
- Kissat exact CLI to disable walk-keep-rephase (for ablation completeness).
