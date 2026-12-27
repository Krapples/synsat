/* cf_gf2dep.h - GF(2) dependency-certificate checker (C port of
 * certificates/gf2_dep_check.{hpp,cpp}), semantics, work counters and
 * reason strings mirroring the C++ checker exactly.
 *
 * Certificate (text, v1; clause ids are 0-based in CNF file order):
 *   GF2DEP1
 *   system prim|super
 *   eq <id> prim <rhs> <k> <var...> cite <cid...>
 *   eq <id> super <rhs> <a1> <b1> <a2> <b2> <a3> <b3> cite <cid...>
 *   dep <eqid...>
 *   end
 *
 * The checker trusts nothing in the certificate: it re-derives every
 * cited equation from the cited CNF clauses only (prim: syntactic
 * exact-encoding test; super: exhaustive test over the 6 pair prims
 * restricted to cited clauses), then runs its own sparse
 * symmetric-difference GF(2) elimination over the dep equations and
 * verifies the dep combination sums to 0 = 1. The elimination here is
 * deliberately independent of the producer elimination in
 * cdcl/xor_gauss.cpp (dense bitset): sparse sorted-vector rows,
 * smallest-column pivots, per-examination visit counters. Do not share
 * elimination code/design with that producer (independence is the
 * Tier-C evidence, cert R5).
 *
 * Work accounting (mirrors the C++ prototype counters):
 *   D_used  = sum of widths of distinct cited clauses
 *   D_clauses = number of distinct cited clauses
 *   W_elim  = sparse elimination examinations (initial row elements
 *             + pivot lookups + basis-row sizes summed over reductions)
 *   W_exh   = (assignment, clause) evaluations for super equations,
 *             charged stop-at-first-unsatisfied-clause; 0 for prim
 *   W       = D_used + W_elim + W_exh
 *
 * The CLI keys its exit code on `ok` (not ok && refuted), exactly as
 * the C++ gf2_dep_check_main.cpp. */
#ifndef CFCERT_CF_GF2DEP_H
#define CFCERT_CF_GF2DEP_H

#include "cf_cnf.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CF_MAX_GF2DEP_EQUATIONS ((size_t)100000)
#define CF_MAX_GF2DEP_PRIMS_PER_EQ ((size_t)12)
#define CF_MAX_GF2DEP_CITED_PER_EQ ((size_t)4096)

typedef struct {
  bool ok;        /* certificate parsed and every check passed */
  bool refuted;   /* dep system verified inconsistent (0 = 1) */
  char reason[256]; /* fail-closed reason when !ok, else "ok" */
  char system[16];  /* "prim" or "super" ("" on parse failure) */
  uint64_t equations;
  uint64_t dep_size;
  uint64_t rank;    /* rank of the dep system */
  uint64_t d_used;
  uint64_t d_clauses;
  uint64_t w_elim;
  uint64_t w_exh;
  uint64_t exh_assignments;
  uint64_t combo_visits;
  uint64_t work;    /* W = D_used + W_elim + W_exh */
} CfGf2DepResult;

void cf_gf2dep_result_init(CfGf2DepResult* result);

/* In-memory entry point (unit tests, in-process self-check). cert_text
 * need not be NUL-terminated; cert_len bytes are read. */
CfGf2DepResult cf_check_gf2_dep(const CfCnf* clauses, const char* cert_text,
                                size_t cert_len);

/* Stream entry point: reads the whole stream as the certificate text. */
CfGf2DepResult cf_check_gf2_dep_stream(const CfCnf* clauses, FILE* cert);

/* File entry points, mirroring check_gf2_dep_files: an unreadable or
 * empty CNF/cert file yields reason "cannot read CNF file" /
 * "cannot read cert file" (ok=false, exit-code path of the CLI), and
 * the CNF is parsed with the lenient read_dimacs_text grammar below. */
CfGf2DepResult cf_check_gf2_dep_files(const char* cnf_path, const char* cert_path);

/* Lenient CNF text reader mirroring read_dimacs_text in
 * gf2_dep_check.cpp: lines whose first token starts with 'c' or 'p'
 * are skipped, every other token must be an integer, 0 terminates a
 * clause, and a trailing unterminated clause is still pushed. No
 * header is required. Returns false with err set ("non-integer token
 * in CNF" / "out of memory") and *out reset to empty. */
bool cf_read_dimacs_text(const char* text, size_t len, CfCnf* out, char* err,
                         size_t err_cap);

/* Trust-tier predicate (mirror of farkas_backs_proof_backed_tier in
 * farkas.hpp): a verified GF(2) Tier-C result backs a proof-backed
 * tier only when bound to the ORIGINAL formula id. */
static inline bool cf_gf2_backs_proof_backed_tier(bool gf2_verified,
                                                  const char* gf2_formula_id,
                                                  const char* formula_id_original) {
  return gf2_verified && gf2_formula_id != NULL && gf2_formula_id[0] != '\0' &&
         formula_id_original != NULL &&
         strcmp(gf2_formula_id, formula_id_original) == 0;
}

#endif /* CFCERT_CF_GF2DEP_H */
