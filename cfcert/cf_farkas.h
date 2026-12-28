/* cf_farkas.h - partition-Farkas certificates: v1 exact checker +
 * partition/weighted detectors, staged v2 checker + detector (C port
 * of certificates/farkas.{hpp,cpp} and farkas_main.cpp). Semantics,
 * message texts, budget caps and JSON-relevant counters mirror the
 * C++ implementation.
 *
 * Math (v1): every clause (l1 v ... v lk) yields the T1 row
 * sum val(li) >= 1 and every literal set S whose C(|S|,2) pair clauses
 * (-li v -lj) ALL occur in the CNF yields the T2 row sum val(li) <= 1,
 * where val(+v)=x_v and val(-v)=1-x_v. A partition certificate cites
 * ALO (T1) groups and AMO (T2) groups that both partition the SAME
 * literal set, with multipliers +1 on T1 rows and -1 on T2 rows. The
 * checker re-derives every row from the original CNF (exact clause
 * match for T1, all-pairs present for T2), so soundness never depends
 * on the detector.
 *
 * Certificate text format (v1):
 *   c farkas-cert v1
 *   c formula_id_original <hex>
 *   c bounds R=<int> Z=<int> D=<int> B=<int>
 *   row <id> T1 ge 1 <lit>...
 *   row <id> T2 le 1 <lit>...
 *   mult <row_id> <int>
 *   end
 * Multiplier sign discipline (soundness): multiplier > 0 only on T1
 * (ge) rows, < 0 only on T2 (le) rows; anything else is rejected.
 * D = cited literal occurrences (T1: |S|, T2: 2*C(|S|,2)); Z = sum |S|
 * over rows; R = row count; B = max bit-length of |multiplier|.
 * Work W = D + Z * ceil(B/64). Caps fail closed: R<=10^6, D<=10^8,
 * Z<=2*10^7, B<=128. Aggregation is exact signed 128-bit via a
 * portable two-limb accumulator (no __int128: MSVC/clang-cl must
 * compile), with per-addition overflow rejection; there is no bignum.
 *
 * Staged v2 (see the C++ farkas.hpp for the full shape): square-core
 * rphp pattern, layer-1 hole equalities, the integer-only T-EQ1 fix
 * template, restricts, layer-2 T2D rows over derived binaries, and a
 * final refute segment. Accounting: R = stored records, Z = sum of
 * record nnz, D = D_scan over distinct cited original clauses,
 * B = max segment-multiplier bit-length, Zeff = sum over segment
 * terms of nnz(referenced record), W = D_scan + Zeff*ceil(B/64),
 * Zeff <= 10^8.
 *
 * Deadline/cancel: the C++ Farkas checkers expose neither; none is
 * invented here (caps are the fail-closed bound, as upstream).
 *
 * Thread safety: the checkers and all three detectors (partition,
 * weighted, staged) may be called concurrently from different
 * threads - one owning thread per CfCnf/certificate/detection at a
 * time. The qsort context pointers in cf_farkas.c are thread-local
 * (the Phase 11 pattern; test_cfcert_thread covers concurrent
 * detector+checker calls against sequential oracles). The cfp_*
 * allocator pointers keep the freeze-after-init contract in
 * cf_solver.h/cf_allocator.h. */
#ifndef CFCERT_CF_FARKAS_H
#define CFCERT_CF_FARKAS_H

#include "cf_cnf.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define CF_MAX_FARKAS_ROWS ((uint64_t)1000000)
#define CF_MAX_FARKAS_D ((uint64_t)100000000)
#define CF_MAX_FARKAS_Z ((uint64_t)20000000)
#define CF_MAX_FARKAS_MULT_BITS ((uint64_t)128)
#define CF_MAX_FARKAS_STAGED_ZEFF ((uint64_t)100000000)

/* ------------------------------------------------------------------ */
/* v1                                                                  */
/* ------------------------------------------------------------------ */

typedef enum {
  CF_FARKAS_T1 = 0, /* at-least-one (ge) */
  CF_FARKAS_T2 = 1  /* at-most-one (le) */
} CfFarkasTemplate;

typedef struct {
  CfFarkasTemplate templ;
  int32_t* literals;
  size_t n_literals;
  size_t literals_cap;
  int64_t multiplier; /* valid (sign-checked) only after parse/check */
} CfFarkasRow;

typedef struct {
  bool has_formula_id;
  char* formula_id_original; /* owned, NULL when absent */
  bool has_bounds;
  uint64_t declared_rows;  /* R */
  uint64_t declared_nnz;   /* Z */
  uint64_t declared_cited; /* D */
  uint64_t declared_bits;  /* B */
  CfFarkasRow* rows;
  size_t n_rows;
  size_t rows_cap;
} CfFarkasCertificate;

typedef struct {
  bool ok;
  bool refuted;
  char message[256];
  uint64_t rows;  /* R, assigned only after the row loop completes */
  uint64_t cited; /* D */
  uint64_t nnz;   /* Z */
  uint64_t bits;  /* B */
  uint64_t work;  /* W = D + Z*ceil(B/64) */
  int64_t margin; /* aggregated RHS - constant, saturated */
  /* Echoed cert binding (truncated at 255 chars), if any. */
  char formula_id_original[256];
} CfFarkasCheckResult;

void cf_farkas_certificate_init(CfFarkasCertificate* cert);
void cf_farkas_certificate_free(CfFarkasCertificate* cert);
bool cf_farkas_certificate_copy(CfFarkasCertificate* dst, const CfFarkasCertificate* src);
/* Appends a row, copying the literals. Returns false on OOM. */
bool cf_farkas_certificate_add_row(CfFarkasCertificate* cert, CfFarkasTemplate templ,
                                   const int32_t* literals, size_t n_literals,
                                   int64_t multiplier);
/* Sets/replaces the formula_id_original binding (copies the string). */
bool cf_farkas_bind_formula_id(CfFarkasCertificate* cert, const char* formula_id);

/* Parses the v1 text format. On failure returns false and writes the
 * C++ parse error text into err (if provided); *cert is reset to
 * empty. Semantic validation is cf_check_farkas' job. */
bool cf_parse_farkas_certificate(FILE* input, CfFarkasCertificate* cert, char* err,
                                 size_t err_cap);
bool cf_parse_farkas_certificate_text(const char* text, size_t len,
                                      CfFarkasCertificate* cert, char* err, size_t err_cap);

/* Serialises a certificate (with its declared bounds line) to the v1
 * text format on out. Pure formatting: no validation. False on I/O or
 * allocation failure. */
bool cf_write_farkas_certificate(FILE* out, const CfFarkasCertificate* cert);

/* Native exact checker. When expected_formula_id is non-NULL and
 * non-empty the certificate must carry exactly that
 * formula_id_original or the check fails closed. */
CfFarkasCheckResult cf_check_farkas(const CfCnf* cnf, const CfFarkasCertificate* cert,
                                    const char* expected_formula_id);
CfFarkasCheckResult cf_check_farkas_file(const CfCnf* cnf, FILE* cert_text,
                                         const char* expected_formula_id);
CfFarkasCheckResult cf_check_farkas_text(const CfCnf* cnf, const char* text, size_t len,
                                         const char* expected_formula_id);

/* ------------------------------------------------------------------ */
/* Detectors (v1 partition + weighted subsystem)                       */
/* ------------------------------------------------------------------ */

/* Detector limits. Any overflow makes the detector abstain (never a
 * partial/wrong verdict): Bron-Kerbosch truncation abstains the whole
 * detection, as upstream. */
typedef struct {
  uint64_t max_primary_literals; /* literal-graph nodes */
  uint64_t max_bk_cliques;
  uint64_t max_bk_work; /* bitset word operations */
  size_t max_clique_size;
  uint64_t max_weighted_groups; /* primary ALO family size m bound */
  uint64_t max_weighted_work;   /* charged pair lookups + scans */
} CfFarkasLimits;

void cf_farkas_limits_init(CfFarkasLimits* limits); /* the C++ defaults */

typedef enum {
  CF_FARKAS_DETECT_ABSTAIN = 0,
  CF_FARKAS_DETECT_REFUTED = 1
} CfFarkasDetectionKind;

typedef struct {
  CfFarkasDetectionKind kind;
  char reason[256]; /* "partition:<source>" / "weighted:<source>" on
                       refutation, else the abstain reason */
  CfCnf alo_groups; /* one clause per group, empty on abstain */
  CfCnf amo_groups;
  CfFarkasCertificate certificate; /* caller binds the formula id */
  uint64_t cited;                  /* D */
  uint64_t nnz;                    /* Z */
  uint64_t rows;                   /* R */
  uint64_t bits;                   /* B */
  int64_t rhs_diff;                /* |ALO| - |AMO| (1 when weighted) */
  bool bk_truncated;
  size_t primary_groups;
  size_t primary_literals;
  size_t weighted_coordinates; /* 0 for partition detections */
  uint64_t weighted_work;
} CfFarkasDetection;

void cf_farkas_detection_free(CfFarkasDetection* det);

/* Primary ALO family = max-width clauses (all-positive preferred,
 * else mixed, else all-negative). AMO channels: same-set,
 * position-transpose, literal-graph components, capped
 * Bron-Kerbosch maximal cliques (each re-verified by the exact
 * missing-pair test). When the BK enumeration TRUNCATES under a cap,
 * a bounded max-clique seed-assemble fallback (reason
 * "partition:max-clique-seed") may refute from a SUB-universe core:
 * a large literal-graph clique
 * (greedy-seeded, then bounded Tomita MCS on the BK bitsets) seeds
 * the T1 groups, a greedy clique cover of their union supplies the
 * T2 rows, and the exact checker must verify the assembled
 * certificate internally before REFUTED is returned. Failure
 * preserves the original abstain reason (the BK cap reason). A
 * COMPLETED BK enumeration never invokes the seed: its
 * no_partition / rhs_nonpositive verdicts are preserved exactly.
 * The seed search carries its own internal
 * work/node budgets, scaled down by max_bk_work when that is
 * smaller; max_bk_cliques caps only the BK enumeration, so a small
 * max_bk_cliques no longer forces abstention when a verified seed
 * core exists (bk_truncated still reports the truncation).
 * limits may be NULL for the defaults. */
CfFarkasDetection cf_detect_partition_farkas(const CfCnf* cnf,
                                             const CfFarkasLimits* limits);

/* Weighted subsystem detector: emits ordinary v1 certificates. The
 * primary ALO family must partition its literal universe; a
 * coordinate alignment (position-transpose, then
 * graph-components-transpose) plus a meta-clique of size f+1 yields
 * f+1 T1 rows and f T2 rows over the same sub-universe (margin 1).
 * Abstain reasons carry the "weighted_" prefix as upstream. */
CfFarkasDetection cf_detect_weighted_farkas(const CfCnf* cnf,
                                            const CfFarkasLimits* limits);

/* LP-template row extraction (extract_lp_template_rows upstream) is
 * NOT ported in this slice: it has no farkas_check CLI exposure and
 * its consumer is the LP guide (Phase 9 lane). The capped
 * Bron-Kerbosch machinery it needs is landed here. */

/* Trust-tier predicate: only original-bound verification backs a
 * proof-backed tier. */
bool cf_farkas_backs_proof_backed_tier(bool farkas_verified, const char* farkas_formula_id,
                                       const char* formula_id_original);

/* ------------------------------------------------------------------ */
/* Staged v2                                                           */
/* ------------------------------------------------------------------ */

typedef enum {
  CF_FARKAS_STAGE_T1 = 0,
  CF_FARKAS_STAGE_T2 = 1,
  CF_FARKAS_STAGE_T2D = 2,   /* AMO over derived binaries */
  CF_FARKAS_STAGE_DERIVED = 3,
  CF_FARKAS_STAGE_FIX = 4,     /* T-EQ1 unit record {+t} */
  CF_FARKAS_STAGE_RESTRICT = 5
} CfFarkasStagedKind;

typedef struct {
  int64_t id;
  int64_t mult;
} CfFarkasTerm;

typedef struct {
  int64_t id;
  CfFarkasStagedKind kind;
  bool ge; /* sense in val() form */
  int64_t rhs; /* val()-form RHS (1 for detector records) */
  int32_t* literals;
  size_t n_literals;
  size_t literals_cap;
  /* kDerived only: segment terms. */
  CfFarkasTerm* terms;
  size_t n_terms;
  size_t terms_cap;
  /* kFix only: eq_ge/eq_le cite the derived >= row and the <= row. */
  int64_t eq_ge_id;
  int64_t eq_le_id;
  /* kRestrict only: cited original clause and cited fix records. */
  int32_t* src_literals;
  size_t n_src;
  size_t src_cap;
  int64_t* fix_ids;
  size_t n_fix_ids;
  size_t fix_ids_cap;
} CfFarkasStagedRecord;

typedef struct {
  bool has_formula_id;
  char* formula_id_original;
  bool has_bounds;
  uint64_t declared_rows;    /* R */
  uint64_t declared_nnz;     /* Z */
  uint64_t declared_cited;   /* D_scan */
  uint64_t declared_bits;    /* B */
  uint64_t declared_eff_nnz; /* Zeff */
  uint64_t declared_work;    /* W */
  CfFarkasStagedRecord* records; /* topological order */
  size_t n_records;
  size_t records_cap;
  bool has_refute;
  CfFarkasTerm* refute_terms;
  size_t n_refute_terms;
  size_t refute_terms_cap;
} CfFarkasStagedCertificate;

typedef struct {
  bool ok;
  bool refuted;
  char message[256];
  uint64_t rows;    /* R */
  uint64_t cited;   /* D_scan */
  uint64_t nnz;     /* Z */
  uint64_t eff_nnz; /* Zeff */
  uint64_t bits;    /* B */
  uint64_t work;    /* W */
  int64_t margin;   /* final segment RHS, saturated */
  char formula_id_original[256];
} CfFarkasStagedCheckResult;

void cf_farkas_staged_certificate_init(CfFarkasStagedCertificate* cert);
void cf_farkas_staged_certificate_free(CfFarkasStagedCertificate* cert);
bool cf_farkas_staged_certificate_copy(CfFarkasStagedCertificate* dst,
                                       const CfFarkasStagedCertificate* src);
bool cf_farkas_staged_bind_formula_id(CfFarkasStagedCertificate* cert,
                                      const char* formula_id);

/* Structural parse only; semantic validation is the checker's job. */
bool cf_parse_farkas_staged_certificate(FILE* input, CfFarkasStagedCertificate* cert,
                                        char* err, size_t err_cap);
bool cf_parse_farkas_staged_certificate_text(const char* text, size_t len,
                                             CfFarkasStagedCertificate* cert, char* err,
                                             size_t err_cap);
bool cf_write_farkas_staged_certificate(FILE* out, const CfFarkasStagedCertificate* cert);

CfFarkasStagedCheckResult cf_check_farkas_staged(const CfCnf* cnf,
                                                 const CfFarkasStagedCertificate* cert,
                                                 const char* expected_formula_id);
CfFarkasStagedCheckResult cf_check_farkas_staged_file(const CfCnf* cnf, FILE* cert_text,
                                                      const char* expected_formula_id);
CfFarkasStagedCheckResult cf_check_farkas_staged_text(const CfCnf* cnf, const char* text,
                                                      size_t len,
                                                      const char* expected_formula_id);

typedef enum {
  CF_FARKAS_STAGED_DETECT_ABSTAIN = 0,
  CF_FARKAS_STAGED_DETECT_REFUTED = 1
} CfFarkasStagedDetectionKind;

typedef struct {
  CfFarkasStagedDetectionKind kind;
  char reason[256]; /* "staged:<shape>" on refutation, else abstain reason */
  CfFarkasStagedCertificate certificate; /* caller binds the formula id */
  uint64_t rows;
  uint64_t cited;
  uint64_t nnz;
  uint64_t eff_nnz;
  uint64_t bits;
  uint64_t work;
  int64_t margin; /* N - K */
  size_t pigeons;
  size_t holes;
  size_t slots;
  CfCnf alo_groups;
  CfCnf hole_groups;
  int32_t* s_vars;
  size_t n_s_vars;
  size_t s_vars_cap;
  CfCnf y_groups;
  CfCnf slot_groups;
} CfFarkasStagedDetection;

void cf_farkas_staged_detection_free(CfFarkasStagedDetection* det);

/* Staged producer: discovers the exact rphp-shaped pattern (all-
 * positive core ALO partition, hole-AMO graph components, one s var
 * per hole linked from every hole var, one (-s v Y) clause per hole,
 * every width-4 pair clause). Any missing piece abstains. */
CfFarkasStagedDetection cf_detect_staged_farkas(const CfCnf* cnf,
                                                const CfFarkasLimits* limits);

/* ------------------------------------------------------------------ */
/* Shared helpers (formula id, cert-version sniff)                     */
/* ------------------------------------------------------------------ */

/* Hex formula id over cnf: CfFormulaIdBuilder with the declared
 * variable count when the CNF carries one, else the max variable
 * occurring (mirrors formula_id_for in farkas_main.cpp). */
void cf_farkas_formula_id_hex(const CfCnf* cnf, char out_hex[65]);

/* Sniffs the first "c farkas-cert <version>" line exactly like
 * farkas_main.cpp (tokenised like the parsers; only selects a
 * parser). Writes the version token ("" when unknown/missing) into
 * out and rewinds the stream to position 0. */
void cf_farkas_sniff_version(FILE* input, char* out, size_t out_cap);

#endif /* CFCERT_CF_FARKAS_H */
