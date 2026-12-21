# P2 synthesis — GPU (coordinator)

Seats: A (Ember), D (Opus), E (Sol), Devil. All round-2 papers in. Unanimous direction.

## Verdict: archive gpu/ — with one bounded reopen-only measurement

On current evidence GPU does not help synsat in any form worth its cost:
- Measured record: 0 GPU-attributed wins in 48 hybrid rows; priority sweep
  0/15 both arms; UNSAT PAR-2 +17.4% no-backoff / +3.8% final tuned in-sample
  (slower on all 5 jointly-solved, +0.9%..+58.1%); ntil "win" confounded by
  walk=0-internal vs --walk=1-control (clean walk=0 control: 30.1s beat hybrid
  38.5s at zero pulses); dose-response cliff contradicts pulse channel.
- Structural: synsat bottlenecks are trajectory/preprocessing (props/conf,
  dec/conf), GPU adds throughput — wrong resource. Reduction lanes already
  capture synsat's wins; GPU SLS targets random dense SAT not in its market.

Immediate (no measurement needed):
- Kill permanently: phase pulses, GPU propagation offload (no BCP offload
  exists — do not build one), CUDA in default build/core, Windows port pursuit.
- Stop citing ntil/SDP as GPU wins (README/EVIDENCE correction).
- gpu/ frozen opt-in; CI stays hard-OFF.

One last measurement (≤half day, reopen-only; D's design as amended by A/E/devil):
- Targets: satisfiable frozen30 instances never used in GPU tuning
  (verify disjointness from tuning sets explicitly).
- Arms: (1) GPU search alone, pinned build/toolchain; (2) synsat CPU local
  search 8 threads raised budget; (3) fresh synsat --competitive.
- Protocol: median-of-3 seeds @120s, host startup/upload/verify charged to GPU.
- Reopen iff GPU verified-solves ≥2 targets ≥25% faster than BOTH controls,
  or solves where both controls timeout. Random-3-SAT-only wins do NOT reopen.
- Fail (D estimates ~85%): archive gpu/ permanently (move to attic/, keep
  ablation reports as negative-result documentation).
- If the test cannot be built to these terms in ~1 day: archive now by forfeit (A).

## Surviving disagreements (narrow)

- A keeps a held-out-targets variant of the test; E froze GPU outright then
  conceded reopen-only-if-held-out-win; devil archive-now. Adjudicated:
  D's single measurement with A's disjointness + E's hygiene (charged costs,
  provenance) — one shot, predeclared pass bar, no iterations.
- Expected value if passed: 0-1 extra solves/30 (A/D) — even success is a
  niche lane, never default, and must cost ≤2% on UNSAT controls."
