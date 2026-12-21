#pragma once

#include "synsat.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace synsat {

using CnfFormula = std::vector<std::vector<int>>;

struct CompetitiveSearchOptions {
  bool specialists = false;
  bool iterative_symmetry = false;
  bool cascade = false;
  bool sharing_portfolio = false;
  double time_limit_seconds = 0;  // give up (Unknown) after this long; 0: none
  bool xor_gauss = false;  // OR-pair XOR + GF(2) specialist (unverified UNSAT)
  bool feature_transform = false;  // pair-feature transform lane (unverified UNSAT)
  bool binary_factor = false;  // binary-clause factorization lane (unverified UNSAT)
  // Cap on simultaneously RUNNING lane threads in the competitive race.
  // 0 (or negative): auto = std::thread::hardware_concurrency(), falling
  // back to 4 when the hardware count is unknown (0). Lanes beyond the
  // budget queue in priority order (see competitive_search.cpp) and start
  // only when a running lane finishes. Sequential paths are unaffected
  // (they run on the calling thread). main.cpp wires this from
  // --competitive-threads, re-applying it after --competitive resets
  // the options and again after option parsing.
  int max_threads = 0;
  // External satsuma lane (appended last): when satsuma_lane is set and
  // satsuma_path is non-empty, the race runs satsuma `fix` on a temp copy
  // of the CNF in a dedicated lane and solves the transformed CNF. The
  // lane is proof-ineligible: transformed UNSAT is unverified (method
  // "satsuma-lane", no LRUP proof can certify the symmetry-breaking
  // clauses), so callers that need a proof must discard such a verdict
  // and re-solve with proof recording (main.cpp does exactly that via
  // its method-agnostic competitive fallback, and disables the lane
  // outright when a proof is requested). SAT is only claimed after the
  // model is projected and verified against the original CNF.
  std::string satsuma_path;
  bool satsuma_lane = false;
  // Router shadow (appended last): when router_shadow is set, a fused
  // fingerprint scan of the CNF labels the instance (rule/tier/reason,
  // see competitive_search.cpp) and the label is logged to stderr and
  // carried on CnfSearchResult. This is observability only -- the race
  // runs exactly as without it (no lane is added, removed, or reordered).
  // proof_requested forces the label to ABSTAIN (proof-eligible runs
  // never take a router shortcut decision, even a future committing one).
  // certified (appended last) forces the same ABSTAIN label.
  bool router_shadow = false;
  bool proof_requested = false;
  // Shared solver-thread progress hook. Configured search lanes receive it
  // through `configure`; repair solves that construct a fresh Solver use it
  // directly.
  ProgressCallback progress_callback;
  std::uint64_t seed = 0;  // 0 preserves the legacy seeds
  // Binary-factor admission gate (percent): when > 0, the binary-factor
  // transform is admitted (sequential specialist and race lane alike) only
  // if its binary-clause reduction percentage is >= this value OR it
  // introduces at least 100 aux vars. 0 admits every transform,
  // preserving legacy behavior. The admission decision is logged either way.
  // (Library default stays 0; the CLI default is 5 after the GATEPASS GO.)
  double binary_factor_gate_pct = 0;
  // EXPERIMENT (wave 46 combo lane, appended last): when combo_lane is
  // set, the preprocessed-cdcl lane runs the FLAG-ABL kissat-shaped
  // combo (--modes-vmtf --reuse-trail --bump-reasons --inprocess
  // --substitute; no --shrink, which R2c found dominated) instead of
  // its stock configuration. main.cpp wires this from
  // SYNSAT_EXPERIMENT_COMBO_LANE=1 for scratch evaluation. Proof
  // eligibility is unchanged from the stock preprocessed lane (see
  // competitive_search.cpp): lane verdicts carry no proof either way,
  // and main.cpp discards a competitive UNSAT when a proof output is
  // requested and re-solves sequentially with proof recording.
  bool combo_lane = false;
  // Binary-factor + inprocessing lane (wave 47, appended last): when set,
  // a distinct lane solves the same gate-admitted factored CNF as the
  // stock binary-factor lane but with inprocessing enabled (preprocessed-
  // lane configuration; substitute stays off), launched only under
  // binary_factor_ready. Proof-ineligible exactly like the stock lane
  // (method "binary-factor-inprocess"; main.cpp discards a proof-
  // requested UNSAT and re-solves). SAT is only claimed after the model
  // is projected and verified against the original CNF. main.cpp wires
  // this from SYNSAT_EXPERIMENT_FACTOR_ELIM=1 for scratch evaluation.
  bool binary_factor_inprocess_lane = false;
  // Certified mode (appended last): when set (or proof_requested is set),
  // specialist lanes whose UNSAT carries no RUP derivation against the
  // original clauses are fenced off -- the xor-gauss pre-check, the
  // feature/binary transform detectors and lanes, the 2-sat/horn
  // specialize shortcut, the symmetry/reassigned reduced-formula lanes,
  // and the satsuma lane. Plain CDCL lanes still race on the original
  // CNF; callers that need a checkable verdict discard any competitive
  // UNSAT under proof_requested||certified and re-solve with proof
  // recording (main.cpp does exactly that). Default off: behavior is
  // unchanged when neither flag is set.
  bool certified = false;
  // EXPERIMENT (elimsub race lane, appended last): when set, a distinct
  // "elimsub-cdcl" lane races on the ORIGINAL CNF with the sequential
  // solver configuration (plain configure(), exactly like the
  // default-clone lane -- no mode/heuristic overrides) plus
  // --eliminate --subsume inprocessing only (probe/vivify/substitute
  // forced off, eliminate_per_round uncapped, matching a sequential
  // `--eliminate --subsume` run). Detector-independent: it launches
  // with the baseline lanes, before any detector stage, at admission
  // priority 3 (after seqbest-cdcl and default-clone; see
  // competitive_search.cpp), and respects the thread budget through
  // the usual launch() admission queue (queued lanes abort cleanly on
  // stop if no slot frees). Proof-ineligible exactly like every other
  // competitive lane: the lane records no proof (elimination is only
  // LRUP-logged under proof recording, which lanes never enable), so
  // main.cpp's method-agnostic discard throws away a proof-requested
  // UNSAT from this lane and re-solves with proof recording; SAT is
  // claimed only after the existing lane verification against the
  // original CNF. main.cpp wires this from
  // SYNSAT_EXPERIMENT_ELIMSUB_LANE=1 for scratch evaluation. Default
  // off: behavior is unchanged when unset.
  bool elimsub_lane = false;
  // External kissat lane (appended last, after the satsuma lane): when
  // kissat_lane is set and kissat_path is non-empty, the race runs the
  // external kissat binary on a temp DIMACS copy of the ORIGINAL CNF in a
  // dedicated lane (method "kissat-lane"), appended after the satsuma
  // lane in admission priority and subject to the same thread-budget
  // launch() machinery (a queued lane that never gets a slot aborts
  // cleanly, exactly like every other lane). Unlike satsuma there is no
  // small_formula gate -- kissat's value is on large/hard formulas -- and
  // the lane is NOT fenced under proof_backed_required: a kissat SAT
  // verdict is only claimed after the captured model verifies against
  // the original CNF with valid_model (proof-grade, like every lane
  // SAT), while a kissat UNSAT is unverified (the lane requests no
  // proof; v1 never runs kissat with --factor=false or checks a proof)
  // and is accepted only through the caller's existing competitive
  // discard: under proof_requested||certified main.cpp discards it and
  // re-solves sequentially with proof recording. main.cpp wires this
  // from a competitive race when a kissat binary resolves (explicit
  // --kissat, else beside-exe, else $SYNSAT_KISSAT, else PATH), unless
  // SYNSAT_NO_KISSAT_LANE=1 kills it. Default off in the library:
  // behavior is unchanged when unset.
  std::string kissat_path;
  bool kissat_lane = false;
  // External kissat proof lane (appended after the kissat lane): when
  // kissat_proof_lane is set and kissat_path is non-empty (the SAME
  // resolved binary as kissat_lane -- main.cpp resolves one path for
  // both lanes), a second lane runs kissat as
  // `kissat -q --factor=false <tmp.cnf> <tmp.binary-proof>` (method
  // "kissat-proof-lane"), appended after the factored kissat lane in
  // admission priority and subject to the same launch() thread budget
  // (queued lanes abort cleanly). --factor=false keeps every proof
  // literal inside the original variable set (stock factoring adds aux
  // vars that no DRUP checker can verify against the original CNF).
  // SAT is claimed only after model verification, exactly like the
  // factored lane. On UNSAT the lane transcodes the binary DRUP proof
  // to text (transcode_kissat_binary_proof below) and verifies it
  // in-core with check_drup against the ORIGINAL CNF, all within the
  // remaining race budget (the solve subprocess gets at most 70% of
  // the budget remaining at lane start; the check is only attempted
  // when a conservative throughput estimate fits in what is left).
  // A verified UNSAT sets CnfSearchResult::proof_verified; a check
  // that is skipped for budget returns the UNSAT unverified
  // (proof_verified=false), and a proof that fails transcoding or
  // checking discards the lane verdict to UNKNOWN. main.cpp's
  // method-agnostic discard is unchanged for every other winner: under
  // proof_requested||certified a verified proof-lane UNSAT is kept
  // only when main.cpp can emit its retained DRUP text (a --proof
  // request, re-checked on the written bytes) or needs no file
  // (--certified); LRUP requests and emit failures still discard and
  // re-solve with proof recording. main.cpp wires this from a
  // competitive race when the kissat binary resolves, unless
  // SYNSAT_NO_KISSAT_PROOF_LANE=1 kills it (independently of the
  // factored lane's kill switch). Default off in the library.
  bool kissat_proof_lane = false;
  // Original-path passthrough for all kissat lanes (appended last):
  // when non-empty, the lanes pass this file path DIRECTLY to the kissat
  // subprocess instead of writing a temp DIMACS copy of `cnf` (the copy
  // costs ~1-2s of per-literal ostream formatting on multi-million-
  // literal instances, measured in the constraints_16 diagnostic, while
  // the race's other lanes are already solving). Contract (caller
  // obligation): the file must be a plain (uncompressed) DIMACS CNF whose
  // formula is EXACTLY the `cnf`/`variables` handed to competitive_search
  // -- no transforms applied in between -- and must stay unmodified for
  // the race duration. main.cpp sets this only when the formula handed
  // to the race was parsed from that very path (solve_path == input_path,
  // sequential symmetry not applied) and the file is plain DIMACS with
  // no '%' terminator (kissat rejects '%', synsat stops there); stdin,
  // .gz/.xz, transformed and '%' inputs fall back to the temp copy.
  // Empty (default): temp copy, exactly as before.
  std::string kissat_input_path;
  // Kissat proof-lane preference (appended last): when a factored
  // kissat-lane UNSAT win (unverified) arrives while the proof lane is
  // still running inside its own budget partition (solve capped at 70%
  // of the remaining-at-lane-start budget; check gated on the lane's
  // records/20000 estimate), defer the win and stop every other lane
  // instead of stopping the whole race, so the proof lane can finish
  // within the race deadline. A verified proof-lane finish (or a
  // model-verified SAT, which contradicts the factored UNSAT and is
  // stronger evidence) replaces the factored winner; any other proof
  // outcome keeps the factored verdict and records the fallback. The
  // wait never extends past the race deadline (the deadline watchdog
  // cancels the proof lane through its dedicated token; the factored
  // verdict already in hand is then declared), and since the wait-bound
  // fix it is additionally capped at
  // min(remaining-to-deadline, max(5s, 2.0 * factored-win-wall)): no
  // wait is entered at all for a factored win cheaper than 5s, and at
  // the cap the factored worker sets the proof lane's stop token, so
  // the lane aborts (external solve killed, transcode/check polls)
  // and the wait resolves fell_back with the honest wait_seconds.
  // The fell-back log line then carries "(preference wait bound
  // expired)", distinguishing bound expiry from a checker deadline
  // abort or a proof-lane verdict failure. No wait when the race
  // has no finite deadline (no budget partition exists to estimate
  // against), when the proof lane already finished unverified/failed,
  // under proof_backed_required unless the caller marked the run
  // emit-eligible (kissat_proof_emit_eligible below: main.cpp then
  // emits/accepts the verified win instead of discarding it),
  // or when SYNSAT_NO_KISSAT_PROOF_PREFERENCE=1 (checked in
  // competitive_search as well as wired by main.cpp). SAT wins by the
  // factored lane are unaffected. Default ON in the library whenever
  // both kissat lanes are enabled; main.cpp kills it via the env var.
  bool kissat_proof_preference = true;
  // External kissat seed lane (appended last): when kissat_seed_lane is
  // set and kissat_path is non-empty (the SAME resolved binary as the
  // other kissat lanes), a third lane runs stock kissat with the
  // factored lane's default configuration plus `--seed=<kissat_seed>`
  // (method "kissat-seed-lane"), appended after the kissat-proof lane
  // in admission priority and subject to the same launch() thread
  // budget (queued lanes abort cleanly). Kissat's own default seed is
  // 0, so the library/main default of 1 makes this an independent-ish
  // second draw of the same search (seed sweeps: gus solves 5/10 seeds
  // @60s, SDP_106 3/10). Trust is exactly the factored lane's: SAT only
  // after model verification against the original CNF, UNSAT
  // unverified (no proof requested; main.cpp's method-agnostic
  // discard re-solves it under proof_requested||certified). It uses
  // the regular race stop token (not the proof lane's dedicated one):
  // the proof-preference selective stop cancels it like every
  // non-proof lane, which is correct because the preference wrapper
  // only adopts proof-lane outcomes during a wait. kissat_seed must
  // be in kissat's documented range [0, 2147483647]; an out-of-range
  // value disables the lane (logged). main.cpp wires this from a
  // competitive race when the kissat binary resolves, unless
  // SYNSAT_NO_KISSAT_SEED_LANE=1 (alias
  // SYNSAT_EXPERIMENT_NO_KISSAT_SEED_LANE=1) kills it, and parses
  // SYNSAT_KISSAT_SEED (default 1) into kissat_seed. Default off in
  // the library: behavior is unchanged when unset.
  bool kissat_seed_lane = false;
  std::int64_t kissat_seed = 1;
  // Kissat proof-text retention (appended last): when set, a
  // kissat-proof-lane UNSAT win carries the transcoded DRUP text in
  // CnfSearchResult::proof_text (up to a 256 MiB cap in the lane) so the
  // caller can emit it as the requested --proof artifact (or check it
  // directly under file-less --certified) instead of discarding the win
  // and re-solving. In this mode the lane defers verification to the
  // caller's check of the written artifact
  // (proof_verified stays false until the caller checks and sets it),
  // so exactly one check runs; the preference converter treats
  // retained text as convertible. Default off: the lane checks
  // in-core and its temp text proof is deleted on return, as before.
  bool kissat_proof_retain_text = false;
  // Verified-win acceptance (appended last): when set, the caller will
  // accept a verified kissat-proof-lane UNSAT without a sequential
  // re-solve (pure DRUP --proof emission, or --certified with no file).
  // This re-enables the proof preference under proof_backed_required
  // for exactly those runs: a factored kissat-lane win is deferred for
  // the still-running proof lane instead of cancelling it, so the
  // verified win can be produced. LRUP requests never set it.
  bool kissat_proof_emit_eligible = false;
  // Partition-Farkas lane (appended last): when farkas_lane is set, a
  // detector+checker lane (method "farkas-lane") races on the ORIGINAL
  // CNF handed to competitive_search: detect_partition_farkas
  // (certificates/farkas.hpp; hard FarkasLimits caps, ABSTAIN on any
  // overflow) then check_farkas bound to farkas_formula_id_original --
  // the caller-computed id of that exact CNF (main.cpp:
  // formula_id_hex(variables, cnf) over the cnf passed to this call).
  // When the v1 detector abstains, the SAME lane (same gate, no new
  // flag: staged runs iff farkas_lane is on) falls back to
  // detect_staged_farkas + check_farkas_staged under the same caps and
  // the same formula_id_original binding; a staged win sets
  // farkas_staged plus the R/B/Zeff/W audit fields on the result.
  // When staged also abstains, the same lane falls back to
  // detect_weighted_farkas (v1 certs, same caps/binding, verdict only
  // on the existing check_farkas PASS); a weighted win sets
  // farkas_weighted plus its reason/coordinates/work audit fields.
  // SYNSAT_NO_FARKAS_LANE kills the whole lane (all three channels).
  // Only a checker PASS returns a verdict (UNSAT, farkas_verified);
  // every other outcome abstains (UNKNOWN, xor-gauss-style). Unlike
  // xor-gauss this lane is proof-ELIGIBLE: a verified win backs a
  // proof-backed tier (VerdictInputs farkas fields in main.cpp), so it
  // is NOT fenced under proof_backed_required. It launches with the
  // baseline lanes (elimsub precedent), so detector cost never delays
  // seqbest/default-clone (admission slots 1-2 unaffected).
  bool farkas_lane = false;
  std::string farkas_formula_id_original;
  // GF(2) Tier-C binding for the xor-gauss specialist (appended last): the
  // caller-computed formula_id_hex of the exact CNF handed to
  // competitive_search (main.cpp, mirroring farkas_formula_id_original).
  // When non-empty, an inconsistent xor-gauss specialist additionally runs
  // the Tier-C producer (build_gf2_tierc_certificate) and the in-process
  // gf2_dep_check on the race CNF; only a checker PASS bound to this id
  // sets CnfSearchResult::gf2_verified, which is the ONLY path by which a
  // competitive xor-gauss verdict becomes proof-backed (VerdictInputs gf2
  // fields in main.cpp). Empty (every non-main caller) preserves the
  // historical unverified specialist behaviour exactly. The specialist
  // stays fenced under proof_backed_required (certified/proof runs
  // discard-and-resolve as before); Tier-C applies to no-proof runs.
  std::string gf2_formula_id_original;
  // Step-1 retain (appended last): when farkas_retain_cert_text is set, a
  // farkas-lane checker PASS also serializes the certificate (v1 channels
  // incl. weighted via write_farkas_certificate, staged via
  // write_farkas_staged_certificate) capped at 256 MiB (kissat retain
  // precedent), so main.cpp can emit it to a text --proof/--lrup path and
  // re-check the written bytes caller-side. Empty when retention is off
  // or over cap (the win is then discarded exactly as before this wiring).
  bool farkas_retain_cert_text = false;
  // GF(2) builder retain mode (appended last, step 1): kNone keeps the
  // xor-gauss specialist fenced under proof_backed_required (today's
  // behavior, incl. --proof/--certified). kLrupText/kLrupBinary unfence
  // ONLY the xor-gauss specialist for a --lrup request: the specialist
  // runs the self-checked sequential builders (prim -> LRUP log,
  // text or binary; super -> DEFINE+GAUSS text, text only) under the
  // race deadline and returns a verdict only on builder success.
  enum class Gf2ProofMode { kNone = 0, kLrupText = 1, kLrupBinary = 2 };
  Gf2ProofMode gf2_proof_mode = Gf2ProofMode::kNone;
};

// Per-lane work summary for observability on UNKNOWN (timeout/stop) results.
// wall_s is the lane's search() wall (steady_clock around the launch
// wrapper's call; 0 for a lane aborted while queued, whose search never
// ran). outcome is one of "sat", "unsat", "unknown", "aborted_queued",
// "exception" (empty only on a default-constructed summary).
struct CompetitiveLaneSummary {
  std::string method;
  std::uint64_t conflicts = 0;
  double wall_s = 0;
  std::string outcome;
  // Satsuma symmetry telemetry copied from the lane's CnfSearchResult
  // (0 when the lane is not the symmetry lane): lets UNKNOWN reports
  // distinguish "symmetry lane inactive" from "active but insufficient".
  std::uint64_t satsuma_vars_before = 0;
  std::uint64_t satsuma_vars_after = 0;
  std::uint64_t satsuma_clauses_before = 0;
  std::uint64_t satsuma_clauses_after = 0;
};

struct CnfSearchResult {
  Result status = Result::Unknown;
  std::vector<int> model;
  // On a winner this is that lane's Stats. On UNKNOWN from the parallel
  // lanes (deadline/stop with no winner) this is the SUM across finished
  // lanes: an aggregate across workers, not a single trajectory.
  Stats stats;
  const char* method = "cdcl";
  // Non-empty only on UNKNOWN results that carry lane work (see stats);
  // empty on every winner path, so winner reporting is unchanged.
  std::vector<CompetitiveLaneSummary> lanes;
  // Set only when method == "xor-gauss" (the GF(2) refutation that won).
  std::size_t xor_blocks = 0;
  std::size_t xor_super_vars = 0;
  std::size_t xor_rank = 0;
  std::size_t xor_prim_blocks = 0;
  std::size_t xor_prim_vars = 0;
  std::size_t xor_prim_rank = 0;
  // Set only when method == "feature-transform" (the pair-feature
  // transform lane that won).
  std::size_t feature_blocks = 0;
  std::size_t feature_supers = 0;
  // Set only when method == "binary-factor" (or "binary-factor-
  // inprocess", which solves the same factored CNF).
  std::size_t binary_factor_aux = 0;
  std::size_t binary_factor_binary_before = 0;
  std::size_t binary_factor_binary_after = 0;
  // Router shadow label + fingerprint (appended last; empty/zero unless
  // CompetitiveSearchOptions::router_shadow was set). Sequential paths
  // never populate these.
  std::string router_strategy;
  std::string router_tier;
  std::string router_reason;
  std::uint64_t fp_vars = 0;
  std::uint64_t fp_clauses = 0;
  std::uint64_t fp_lits = 0;
  double fp_avglen = 0;
  double fp_fracbin = 0;
  std::uint64_t fp_xor3 = 0;
  std::uint64_t fp_xor2 = 0;
  std::uint64_t fp_occmax = 0;
  std::uint64_t fp_occmed = 0;
  std::uint64_t fp_pairmax = 0;
  bool fp_paircapped = false;
  bool fp_small = false;
  bool fp_prim_inconsistent = false;
  double fp_seconds = 0;
  // Set only when method == "kissat-proof-lane" and the lane won UNSAT
  // with a binary DRUP proof that transcoded and verified (in-core
  // check_drup, ok+refuted) against the original CNF within budget.
  // SAT winners never set it (model verification is their witness).
  // This lane emits no synsat proof artifact, so main.cpp reports it
  // as trust_tier=proof-backed WITHOUT proof_recorded (see main.cpp).
  bool proof_verified = false;
  // Kissat proof-preference outcome (appended after proof_verified;
  // zero/false unless the preference fired in this race). waited: a
  // factored kissat-lane UNSAT win was deferred for the still-running
  // proof lane. converted: the returned winner is the proof lane's
  // result (verified UNSAT, or model-verified SAT contradicting the
  // factored UNSAT) -- adopted after a wait, or immediately when the
  // proof lane had already finished verified at decision time (then
  // waited=false and wait_seconds=0). fell_back: a wait happened but
  // the factored verdict was kept. estimated_seconds is the
  // remaining-budget estimate recorded at decision time (the proof
  // lane's budget-partition worst case, or its records/20000 check
  // estimate in the checking phase); wait_seconds is decision ->
  // proof-lane resolution. A wait is entered only for a factored win
  // of >=5s and is capped at min(remaining-to-deadline,
  // max(5s, 2.0 * factored-win-wall)); at the cap the proof lane is
  // cancelled through its stop token and the wait resolves
  // fell_back (the stderr fell-back line then says "(preference
  // wait bound expired)"). wait_seconds always records the actual
  // decision -> resolution wall, bound overshoot included.
  bool kissat_proof_preference_waited = false;
  bool kissat_proof_preference_converted = false;
  bool kissat_proof_preference_fell_back = false;
  double kissat_proof_preference_wait_seconds = 0;
  double kissat_proof_preference_estimated_seconds = 0;
  // Canonical SHA-256 id (cdcl/formula_id.hpp) of the TRANSFORMED CNF a
  // transform lane actually solved, set only by the feature/binary/
  // satsuma lane finishes on a verdict. Empty for every other lane and
  // for UNKNOWN/no-verdict results; empty therefore means "the CNF handed
  // to competitive_search" to the caller (cdcl/main.cpp binds the
  // verdict's formula_id_solved this way).
  std::string formula_id_solved;
  // Set only when method == "kissat-seed-lane": the --seed value the
  // winning (or returning) lane ran with. Zero for every other method,
  // so a seed-lane SAT with --seed=0 is still identified by `method`.
  std::int64_t kissat_seed = 0;
  // Transcoded DRUP text of a kissat-proof-lane UNSAT win, retained
  // only when CompetitiveSearchOptions::kissat_proof_retain_text was
  // set and the text fits the lane cap (256 MiB); empty otherwise. In
  // retain mode the lane skips its in-core check (proof_verified
  // false): the caller owns emission to any --proof path AND the
  // verification check of the written bytes.
  std::string proof_text;
  // Partition-Farkas lane outcome (appended last): set only when
  // method == "farkas-lane" and the native checker passed (ok+refuted)
  // bound to farkas_formula_id_original. farkas_seconds is the
  // detector+checker wall of that lane run (0 for every other method).
  bool farkas_verified = false;
  std::string farkas_formula_id;
  std::string farkas_formula_id_original;
  std::uint64_t farkas_cited = 0;   // D (checker-recomputed)
  std::uint64_t farkas_nnz = 0;     // Z (checker-recomputed)
  std::int64_t farkas_margin = 0;   // aggregated RHS - constant
  double farkas_seconds = 0;
  // Farkas lane abstain (appended last; observational): detector reason
  // code (FarkasDetection::reason, or lane pre-gate codes) and count.
  // Set only when the farkas lane abstained; then stats-json emits the
  // per-code histogram (construct3 round2-02 s3).
  std::string farkas_abstain_reason;
  std::uint64_t farkas_abstain_n = 0;
  // Staged Farkas audit (appended last; set only on a staged checker
  // PASS in the same lane): farkas_rows=R, farkas_bits=B,
  // farkas_eff_nnz=Zeff, farkas_work=W (round2-01 accounting pin).
  // The trust-relevant fields above keep v1 semantics (staged D/Z/
  // margin map onto cited/nnz/margin), so main.cpp's construction
  // site is unchanged.
  bool farkas_staged = false;
  std::uint64_t farkas_rows = 0;      // R (staged checker-recomputed)
  std::uint64_t farkas_bits = 0;      // B (staged checker-recomputed)
  std::uint64_t farkas_eff_nnz = 0;   // Zeff (staged checker-recomputed)
  std::uint64_t farkas_work = 0;      // W (staged checker-recomputed)
  // Weighted Farkas audit (appended last; detector runs only after
  // v1+staged abstain in the same lane): farkas_weighted on a v1-checker
  // PASS, farkas_weighted_reason is the detector reason
  // ("weighted:<alignment>" on PASS, else the weighted_* abstain code),
  // plus coordinates f and charged detector work. Trust fields keep v1
  // semantics, so main.cpp's VerdictInputs site is unchanged.
  bool farkas_weighted = false;
  std::string farkas_weighted_reason;
  std::size_t farkas_weighted_coordinates = 0;
  std::uint64_t farkas_weighted_work = 0;
  // GF(2) Tier-C xor-gauss specialist outcome (appended last): set only
  // when method == "xor-gauss", the Tier-C producer emitted a certificate,
  // and the in-process gf2_dep_check passed bound to
  // gf2_formula_id_original. gf2_work/gf2_dependency_size are
  // checker-recomputed (W, |D|); gf2_abstain_reason is observational and
  // set when the specialist won UNSAT but Tier-C abstained/was rejected
  // (the verdict then stays unverified, exactly as before this wiring).
  bool gf2_verified = false;
  std::string gf2_formula_id;
  std::string gf2_formula_id_original;
  std::string gf2_system;  // "prim" | "super"
  std::size_t gf2_dependency_size = 0;
  std::uint64_t gf2_work = 0;
  std::string gf2_abstain_reason;
  // Satsuma symmetry telemetry (appended last; observational only): sizes
  // of the CNF handed to satsuma `fix` (before) and of its loaded output
  // (after), set by satsuma_lane_search on a lane that loaded a transformed
  // formula. Zero unless that lane ran, so vars_before > 0 identifies the
  // satsuma lane's work in --stats-json. Never parsed from satsuma stdout.
  std::uint64_t satsuma_vars_before = 0;
  std::uint64_t satsuma_vars_after = 0;
  std::uint64_t satsuma_clauses_before = 0;
  std::uint64_t satsuma_clauses_after = 0;
  // Step-1 Farkas cert-text retain (appended last): serialized certificate
  // text of a farkas-lane checker PASS, present only when
  // CompetitiveSearchOptions::farkas_retain_cert_text was set and the
  // text fits the retain cap. farkas_cert_format is "farkas-v1" (v1 and
  // weighted channels) or "farkas-staged". The lane checker PASS already
  // ran in-core; main.cpp re-checks the WRITTEN bytes before accepting.
  std::string farkas_cert_text;
  std::string farkas_cert_format;
  // Step-1 GF(2) builder retain (appended last): set only when method ==
  // "xor-gauss", the specialist ran a self-checked builder in
  // CompetitiveSearchOptions::gf2_proof_mode, and it succeeded.
  // gf2_proof_kind is "prim" (gf2_proof_log holds the LRUP steps,
  // gf2_proof_inputs the input clause count) or "super"
  // (gf2_super_text holds the DEFINE+GAUSS text). gf2_proof_failure is
  // observational (builder abstain reason) on a retained-win race where
  // another lane won instead. main.cpp owns emission + written-bytes
  // re-check, mirroring the kissat-proof retain pattern.
  bool gf2_proof_retained = false;
  std::string gf2_proof_kind;
  LrupLog gf2_proof_log;
  std::size_t gf2_proof_inputs = 0;
  std::string gf2_super_text;
  std::string gf2_proof_failure;
};

struct KissatProofTranscodeResult {
  bool ok = false;  // the whole binary proof decoded cleanly
  std::uint64_t records = 0;   // 'a'/'d' records decoded
  std::uint64_t literals = 0;  // non-terminator literals decoded
  std::string message;         // failure reason when !ok
};

// Transcodes a kissat binary DRUP proof to text DRUP, streaming both
// files. Binary format (empirically verified, kissatlane feasibility
// report section 2): per record one byte 'a' (addition) or 'd'
// (deletion), then zigzag-varint literals (v>0 -> 2v, v<0 -> -2v+1,
// i.e. odd x decodes to -((x-1)/2); 7-bit little-endian groups with
// 0x80 continuation), then a 0x00 terminator varint. Text format: one
// record per line, "lit ... 0" for additions, "d lit ... 0" for
// deletions (an empty record becomes "0" / "d 0"). Fails with ok=false
// and a message on: unreadable input or output, a bad opcode, a
// truncated or overlong (>64-bit) varint, zigzag value 1 (decodes to
// literal 0), or a literal whose variable exceeds `variables` (an
// aux/factored variable -- such a proof can never verify against a
// CNF over `variables` variables). On failure the text file may be
// partial; callers discard it. On success records/literals count the
// whole proof (the lane uses records for its check-budget estimate).
// Optional cancel token: polled every 1024 records; when set the
// transcode stops with ok=false and message "cancelled" (the proof
// lane passes its stop token so a preference-wait bound or a
// race-ending stop aborts a long transcode promptly). The default
// (nullptr) never fires, preserving the previous behaviour.
KissatProofTranscodeResult transcode_kissat_binary_proof(
    const std::string& binary_path, const std::string& text_path, int variables,
    const std::atomic<bool>* cancel = nullptr);

// Standalone CNF strategies. Models are checked against the original CNF.
// This search does not log proofs; callers can replay UNSAT on the input.
CnfSearchResult competitive_search(const CnfFormula& cnf, int variables,
                                   const CompetitiveSearchOptions& options,
                                   const std::function<void(Solver&)>& configure);

}  // namespace synsat
