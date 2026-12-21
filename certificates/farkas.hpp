#pragma once

// Partition-Farkas v1: detector (producer) + native exact checker.
//
// Math (farkas/report.md sections 1-2, construct2/round2-06.md section 3):
// every clause (l1 v ... v lk) yields the T1 row  sum val(li) >= 1  and
// every literal set S whose C(|S|,2) pair clauses (-li v -lj) ALL occur in
// the CNF yields the T2 row  sum val(li) <= 1, where val(+v)=x_v and
// val(-v)=1-x_v.  A partition certificate cites ALO (T1) groups and AMO
// (T2) groups that both partition the SAME literal set, with multipliers
// +1 on T1 rows and -1 on T2 rows.  The x-coefficients and the constant
// then cancel exactly and the aggregate reads  0 >= |ALO| - |AMO|;  a
// positive RHS is a refutation.  The checker below re-derives every row
// from the original CNF (exact clause match for T1, all-pairs present
// for T2), so soundness never depends on the detector.  No DEFINE/LRUP
// involvement (farkas/report.md 3.2: v1 Farkas needs no DEFINE change).
//
// Certificate text format (v1):
//   c farkas-cert v1
//   c formula_id_original <hex>
//   c bounds R=<int> Z=<int> D=<int> B=<int>
//   row <id> T1 ge 1 <lit>...
//   row <id> T2 le 1 <lit>...
//   mult <row_id> <int>
//   end
// Multiplier sign discipline (soundness): the multiplier multiplies the
// row in its stated sense, so the aggregated >= implication is valid
// only for multiplier > 0 on T1 (ge) rows and multiplier < 0 on T2 (le)
// rows; the checker rejects any other sign.  D = cited literal
// occurrences (T1: |S|, T2: 2*C(|S|,2)); Z = sum |S| over rows;
// R = row count; B = max bit-length of |multiplier| (bit-length of 1
// is 1).  Work estimate W = D + Z * ceil(B/64), the M(B)=1 word-op case
// of W = D + Z*M(B) when B <= 64.
//
// All checker caps fail closed (reject), never truncate.  Aggregation
// is exact signed 128-bit (portable two-limb accumulator; MSVC x64
// has no __int128) with per-addition overflow rejection; there is no
// bignum (premise P-BIT: B <= 128).

#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <string>
#include <vector>

namespace synsat {

// Checker budgets, single-sourced here like the Gauss budgets in
// lrup_check.hpp.  Exceeding any cap rejects the certificate.
inline constexpr std::uint64_t kMaxFarkasRows = 1000000;
inline constexpr std::uint64_t kMaxFarkasD = 100000000;
inline constexpr std::uint64_t kMaxFarkasZ = 20000000;
inline constexpr std::uint64_t kMaxFarkasMultiplierBits = 128;

enum class FarkasTemplate { kAtLeastOne, kAtMostOne };

struct FarkasRow {
  FarkasTemplate templ = FarkasTemplate::kAtLeastOne;
  std::vector<int> literals;
  std::int64_t multiplier = 0;  // valid (sign-checked) only after parse/check
};

struct FarkasCertificate {
  bool has_formula_id = false;
  std::string formula_id_original;
  bool has_bounds = false;
  std::uint64_t declared_rows = 0;
  std::uint64_t declared_nnz = 0;
  std::uint64_t declared_cited = 0;
  std::uint64_t declared_bits = 0;
  std::vector<FarkasRow> rows;
};

struct FarkasCheckResult {
  bool ok = false;
  bool refuted = false;
  std::string message;
  std::uint64_t rows = 0;
  std::uint64_t cited = 0;    // D
  std::uint64_t nnz = 0;      // Z
  std::uint64_t bits = 0;     // B
  std::uint64_t work = 0;     // W = D + Z*ceil(B/64), saturated at caps
  std::int64_t margin = 0;    // aggregated RHS - constant, saturated
  std::string formula_id_original;  // echoed cert binding, if any
};

// Parses the v1 text format.  On failure returns false and sets error;
// the certificate is then not usable.  Semantic validation (row
// re-derivation, signs, caps, aggregation) is check_farkas' job.
bool parse_farkas_certificate(std::istream& input, FarkasCertificate& cert,
                              std::string& error);

// Serialises a certificate (with its declared bounds line) to the v1
// text format.  Pure formatting: no validation.
std::string write_farkas_certificate(const FarkasCertificate& cert);

// Native exact checker.  Re-derives every row from cnf (original
// clauses only), recomputes R/Z/D/B/W and compares them against the
// declared bounds when present, enforces multiplier signs and caps,
// and accumulates the rows in exact __int128 arithmetic.  When
// expected_formula_id is non-empty the certificate must carry exactly
// that formula_id_original or the check fails closed.
FarkasCheckResult check_farkas(const std::vector<std::vector<int>>& cnf,
                               const FarkasCertificate& cert,
                               const std::string& expected_formula_id = {});
FarkasCheckResult check_farkas(const std::vector<std::vector<int>>& cnf,
                               std::istream& cert_text,
                               const std::string& expected_formula_id = {});

// Detector limits.  Any overflow makes the detector abstain (never a
// partial/wrong verdict): Bron-Kerbosch truncation discards the BK
// channel and, per the v1 fail-closed rule, the whole detection.
struct FarkasLimits {
  std::uint64_t max_primary_literals = 20000;   // literal-graph nodes
  std::uint64_t max_bk_cliques = 5000;          // scout.py parity
  std::uint64_t max_bk_work = 100000000;        // bitset word operations
  std::size_t max_clique_size = 1024;
  // Weighted-subsystem detector budgets (see detect_weighted_farkas):
  // max_weighted_groups bounds the primary ALO family size m (meta-graph
  // construction is O(m^2 * coords)); max_weighted_work bounds charged
  // pair lookups plus greedy/exact candidate scans.  Exceeding either
  // abstains fail-closed, never truncates into a partial certificate.
  std::uint64_t max_weighted_groups = 5000;
  std::uint64_t max_weighted_work = 20000000;
};

enum class FarkasDetectionKind { kRefuted, kAbstain };

struct FarkasDetection {
  FarkasDetectionKind kind = FarkasDetectionKind::kAbstain;
  // Machine-readable reason: "partition:<source>" on refutation, else
  // e.g. "no_partition", "rhs_nonpositive", "cap_bk_cliques",
  // "alo_not_literal_partition".
  std::string reason;
  std::vector<std::vector<int>> alo_groups;
  std::vector<std::vector<int>> amo_groups;
  FarkasCertificate certificate;  // rows+multipliers; caller binds the id
  std::uint64_t cited = 0;        // D
  std::uint64_t nnz = 0;          // Z
  std::uint64_t rows = 0;         // R
  std::uint64_t bits = 0;         // B
  std::int64_t rhs_diff = 0;      // |ALO| - |AMO|
  bool bk_truncated = false;
  std::size_t primary_groups = 0;
  std::size_t primary_literals = 0;
  // Weighted-subsystem channel only (0 for v1 partition detections):
  // coordinates f in the (f+1)-vs-f pattern and charged detector work.
  std::size_t weighted_coordinates = 0;
  std::uint64_t weighted_work = 0;
};

// Producer side.  Primary ALO family = max-width clauses (all-positive
// preferred, else mixed, else all-negative), exactly as scout.py.
// AMO candidate channels: same-set, position-transpose, literal-graph
// components, and capped Bron-Kerbosch maximal cliques (each candidate
// clique re-verified by the exact missing-pair test).  A channel whose
// cliques partition the primary literal set with RHS > 0 yields a
// certificate; anything else abstains.  The CNF type is spelled
// concretely (synsat::CnfFormula is an alias for it) so this header
// stays free of solver headers, mirroring formula_id.hpp.
FarkasDetection detect_partition_farkas(const std::vector<std::vector<int>>& cnf,
                                        const FarkasLimits& limits = {});

// Weighted subsystem detector (prototype): an additional producer channel
// emitting ordinary v1 certificates (T1/T2 rows, rhs 1, multipliers +1/-1);
// the v1 checker above needs no format extension for it (it re-derives
// every cited row and never required a global partition).
//
// Pattern extracted from the wlpscout adv_gc certificates (all B=1):
// the primary ALO family (max-width, as in detect_partition_farkas) must
// partition its literal universe U.  A coordinate alignment assigns each
// ALO group exactly one literal per coordinate q=1..f (f = group width).
// Two alignments are searched, in this order:
//   (a) position-transpose: coordinate = position in the CNF clause;
//   (b) graph-components-transpose: coordinate = literal-graph connected
//       component (requires each ALO group to meet each component once).
// Meta-adjacency: groups i,j are adjacent iff at every coordinate their
// aligned literals are var-distinct and the AMO pair clause (-a v -b) is
// present.  A meta-clique A' of size a=f+1 yields T1 rows for A' (+1) and
// f T2 rows, one per coordinate over the aligned literals (-1); both
// families partition the same sub-universe U' = union(A'), so the
// aggregate is 0 >= a-f = 1 (soundness template: sub-partition counting,
// margin a-f>0 with multipliers +-1; see the prototype report).
// Search: seeded deterministic greedy meta-cliques (wlpscout parity),
// then an exact target-clique search, both under charged work caps.
// Refutation reason: "weighted:position-transpose" or
// "weighted:graph-components-transpose".  Abstain reasons:
// "weighted_alo_not_literal_partition", "weighted_alo_repeated_variable",
// "weighted_cap_primary_literals", "weighted_cap_groups",
// "weighted_cap_work", "weighted_cap_subsystem" (coordinate/cert caps),
// "weighted_no_alignment" (no applicable alignment), and
// "weighted_no_subsystem" (applicable alignments exhausted under caps).
FarkasDetection detect_weighted_farkas(const std::vector<std::vector<int>>& cnf,
                                       const FarkasLimits& limits = {});

// LP-guidance row extraction (prototype): the detector's primary ALO
// family (max-width clauses, all-positive > mixed > all-negative as in
// detect_partition_farkas) plus AMO groups from the Bron-Kerbosch
// maximal-clique channel over the primary literal graph (edges from
// binary clauses (-a v -b)), each re-verified by missing_pairs().
// Unlike the certificate detectors this does NOT require the ALO
// family to partition its literals (partition is a counting-certificate
// requirement, not an LP-row requirement); duplicate groups are
// dropped. Any cap/repeated-variable failure abstains fail-closed
// (ok=false, reason set, groups empty) -- never a partial row set.
struct LpTemplateExtraction {
  bool ok = false;
  std::string reason;
  std::vector<std::vector<int>> alo_groups;
  std::vector<std::vector<int>> amo_groups;  // size >= 2, sorted/deduped
  std::size_t primary_groups = 0;
  std::size_t primary_literals = 0;  // incl. repeats across groups
  std::size_t union_vars = 0;
  bool bk_truncated = false;
};
LpTemplateExtraction extract_lp_template_rows(
    const std::vector<std::vector<int>>& cnf,
    const FarkasLimits& limits = {}, std::size_t max_vars = 2000,
    std::size_t max_template_rows = 2000);

// Trust-tier predicate (farkas/report.md 3.5): a verified Farkas result
// backs a proof-backed tier only when bound to the ORIGINAL formula id.
// cdcl/main.cpp's VerdictInputs carries these fields and its
// derive_trust_tier delegates to this tested predicate.
bool farkas_backs_proof_backed_tier(bool farkas_verified,
                                    const std::string& farkas_formula_id,
                                    const std::string& formula_id_original);

// ---------------------------------------------------------------------------
// Staged Farkas v2 (prototype, construct3 round1-01 A1-A7 + round2-01 pin):
// an ADDITIONAL certificate kind; the v1 API/format above is unchanged.
//
// Shape (square core, P pigeons = H holes = N):
//   layer 1: N all-positive ALO (T1) clauses over core vars X partition X;
//            N hole-AMO (T2) groups partition X;  per hole h the segment
//            (all ALO +1) - (hole-AMO for h' != h) derives SUM_{x in hole_h} x >= 1,
//            which with that hole's T2 row is the equality SUM = 1.
//   T-EQ1:   from SUM_{i in S} x_i = 1 (integer points) and a binary
//            (-x_i v t) for EVERY i in S, conclude t = 1.  Integer-only:
//            section round1-01 A3 gives a counterexample per dropped
//            premise, and the LP relaxation satisfies every linear premise
//            with t = 1/|S|, so this is a named integer template, never an
//            LP consequence.  The checker re-derives S from the cited rows
//            and enumeration-checks ALL binaries itself (missing one
//            rejects); it does not trust the producer's list.
//   layer 2: restrict each hole's mixed clause (-s_h v Y_h) by s_h = 1 to a
//            derived ALO row over Y_h (K slots); restrict each width-4
//            clause (-s_a v -s_b v -y_{a,k} v -y_{b,k}) by s_a = s_b = 1 to a
//            derived binary; per slot all C(N,2) such binaries give a
//            derived AMO row over {y_{h,k}}.  The final segment
//            (yALO +1) - (slot AMO -1) aggregates to 0 >= N - K > 0.
//
// Certificate text format (v2-staged; records in topological order, every
// reference must point to a strictly earlier record):
//   c farkas-cert v2-staged
//   c formula_id_original <hex>
//   c farkas_staged 1
//   c bounds R=<int> Z=<int> D=<int> B=<int> Zeff=<int> W=<int>
//   row <id> T1 ge 1 <lit>...            original-clause row (D: the clause)
//   row <id> T2 le 1 <lit>...            original pair-binary AMO row
//   row <id> T2D le 1 <lit>...           AMO over derived binaries (layer 2)
//   seg <id> derive <ge|le> <rhs> <lit>...
//   term <row_id> <mult>
//   ...
//   endseg
//   fix <id> <t> eq_ge=<row_id> eq_le=<row_id>     T-EQ1 unit record {+t}
//   restrict <id> ge 1 <out lit>... src <lit>... by <fix_id>...
//   seg refute
//   term <row_id> <mult>
//   ...
//   endseg
//   end
// A "row" in val() form means SUM val(lit) (ge|le) rhs, as in v1.
//
// Accounting (round2-01 pin of the v1 units):
//   R     = stored row records (template + derived + fix + restrict),
//   Z     = sum of record nnz (distinct vars per record),
//   D     = D_scan: sum of widths over DISTINCT original clauses cited by
//           any record or step, each once,
//   B     = max bit-length over SEGMENT multipliers (fix/restrict are
//           multiplier-free; no rounding steps in the T-EQ1 route),
//   Zeff  = sum over segments of sum over terms of nnz(referenced record),
//   W     = D_scan + Zeff * ceil(B/64)   (+ W_round = 0 here).
// For rphp_p25_r25: R=149, Z=3100, D=46300, B=1, Zeff=31825, W=78125.

inline constexpr std::uint64_t kMaxFarkasStagedZeff = 100000000;

enum class FarkasStagedKind { kT1, kT2, kT2Derived, kDerived, kFix, kRestrict };

struct FarkasStagedRecord {
  std::int64_t id = 0;
  FarkasStagedKind kind = FarkasStagedKind::kT1;
  bool ge = true;              // sense in val() form
  std::int64_t rhs = 1;        // val()-form RHS (1 for all detector records)
  std::vector<int> literals;   // val()-form support (fix: the singleton {+t})
  // kDerived only: segment terms (record id, multiplier on the premise in
  // its stated sense: >0 for ge premises, <0 for le premises).
  std::vector<std::pair<std::int64_t, std::int64_t>> terms;
  // kFix only (T-EQ1): t is literals[0] (positive); eq_ge/eq_le cite the
  // derived >= row and the <= row over the same positive support S.
  std::int64_t eq_ge_id = -1;
  std::int64_t eq_le_id = -1;
  // kRestrict only: src_literals is the cited original clause; the cited
  // fix records' vars t_i occur in it as -t_i and are removed; what remains
  // must equal `literals` as a set.
  std::vector<int> src_literals;
  std::vector<std::int64_t> restrict_fix_ids;
};

struct FarkasStagedCertificate {
  bool has_formula_id = false;
  std::string formula_id_original;
  bool has_bounds = false;
  std::uint64_t declared_rows = 0;    // R
  std::uint64_t declared_nnz = 0;     // Z
  std::uint64_t declared_cited = 0;   // D_scan
  std::uint64_t declared_bits = 0;    // B
  std::uint64_t declared_eff_nnz = 0; // Zeff
  std::uint64_t declared_work = 0;    // W
  std::vector<FarkasStagedRecord> records;  // topological order
  bool has_refute = false;
  std::vector<std::pair<std::int64_t, std::int64_t>> refute_terms;
};

struct FarkasStagedCheckResult {
  bool ok = false;
  bool refuted = false;
  std::string message;
  std::uint64_t rows = 0;     // R
  std::uint64_t cited = 0;    // D_scan
  std::uint64_t nnz = 0;      // Z
  std::uint64_t eff_nnz = 0;  // Zeff
  std::uint64_t bits = 0;     // B
  std::uint64_t work = 0;     // W
  std::int64_t margin = 0;    // final segment RHS, saturated
  std::string formula_id_original;
};

// Parses the v2-staged text format.  Structural only: semantic validation
// (row re-derivation, segment aggregation, T-EQ1 premise enumeration,
// caps, bounds) is check_farkas_staged's job.
bool parse_farkas_staged_certificate(std::istream& input,
                                     FarkasStagedCertificate& cert,
                                     std::string& error);
std::string write_farkas_staged_certificate(const FarkasStagedCertificate& cert);

// Native exact staged checker: verifies records/segments sequentially in
// topological order, each segment recomputed in exact 128-bit arithmetic
// from earlier records, T-EQ1 premises enumerated from the CNF, restrict
// steps checked literal-by-literal, D_scan over distinct cited clauses.
FarkasStagedCheckResult check_farkas_staged(
    const std::vector<std::vector<int>>& cnf,
    const FarkasStagedCertificate& cert,
    const std::string& expected_formula_id = {});
FarkasStagedCheckResult check_farkas_staged(
    const std::vector<std::vector<int>>& cnf, std::istream& cert_text,
    const std::string& expected_formula_id = {});

enum class FarkasStagedDetectionKind { kRefuted, kAbstain };

struct FarkasStagedDetection {
  FarkasStagedDetectionKind kind = FarkasStagedDetectionKind::kAbstain;
  // "staged:<shape>" on refutation, else e.g. "staged_no_core",
  // "staged_not_square", "staged_no_s_link", "staged_no_yalo",
  // "staged_width4_missing", "staged_layer2_not_refuting".
  std::string reason;
  FarkasStagedCertificate certificate;  // caller binds the formula id
  std::uint64_t rows = 0;      // R
  std::uint64_t cited = 0;     // D_scan
  std::uint64_t nnz = 0;       // Z
  std::uint64_t eff_nnz = 0;   // Zeff
  std::uint64_t bits = 0;      // B
  std::uint64_t work = 0;      // W
  std::int64_t margin = 0;     // N - K
  std::size_t pigeons = 0;     // core ALO groups (layer-1 pigeons)
  std::size_t holes = 0;       // hole groups = s vars
  std::size_t slots = 0;       // K, y vars per hole
  std::vector<std::vector<int>> alo_groups;
  std::vector<std::vector<int>> hole_groups;
  std::vector<int> s_vars;                        // per hole, hole order
  std::vector<std::vector<int>> y_groups;         // per hole, clause order
  std::vector<std::vector<int>> slot_groups;      // per slot, hole order
};

// Staged producer: discovers the exact rphp-shaped pattern above (all-
// positive core ALO partition, hole-AMO graph components, one s var per
// hole linked from every hole var, one (-s v Y) clause per hole present
// disjointly, every width-4 pair clause).  Any missing piece abstains;
// soundness never depends on this detector (the checker re-derives all).
FarkasStagedDetection detect_staged_farkas(
    const std::vector<std::vector<int>>& cnf,
    const FarkasLimits& limits = {});

}  // namespace synsat
