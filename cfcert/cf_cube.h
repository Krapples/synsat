/* cf_cube.h - cube-and-conquer LRUP package checker/writer/flattener
 * (C port of certificates/cube_certificate.{hpp,cpp}). ASCII formats
 * SYNSAT-CUBE-LRUP-1/2/3 and binary B1/B2/B3 parse and write; coverage
 * over the mixed-radix selector tree (depth may stop above the last
 * group) is verified exhaustively; flattening merges the parts with
 * disjoint private-variable renumbering and topological import
 * interleaving (cycles rejected, shared-clause deletions dropped).
 *
 * Memory design (the brief's streaming requirement): worker proofs
 * are CfLrupLog chunked logs, never step vectors (see cf_lrup_log.h).
 * Binary packages are decoded streaming from the FILE* (no whole-file
 * buffer; counts are never used to preallocate, every record is read
 * for real). ASCII parts are parsed line-by-line into the chunked
 * log. The unavoidable in-memory parts are the clause lists
 * (base/selectors/extensions: the checker database needs random
 * access, and the C++ keeps the same vectors) and the flattened CNF
 * (sum of all extensions, exactly as the C++ FlattenedCubeLrup);
 * flattening's per-part state is one reused decoded step plus small
 * maps (runs/imports/coverage sets), all proportional to the number
 * of cubes/additions named in import and required-coverage tables. */
#ifndef CFCERT_CF_CUBE_H
#define CFCERT_CF_CUBE_H

#include "cf_cnf.h"
#include "cf_lrup.h"
#include "cf_lrup_log.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define CF_CUBE_MAX_CUBES ((size_t)1 << 18)
#define CF_CUBE_MAX_PRODUCT ((uint64_t)1 << 40)

typedef struct {
  uint64_t addition; /* 1-based, this part's additions only */
  size_t source_part;
  uint64_t source_addition;
} CfCubeImport;

typedef struct {
  CfCnf extension; /* this worker's clauses after the common base */
  CfLrupLog proof; /* chunked worker LRUP log (relative refs) */
  size_t* cubes;
  size_t n_cubes;
  size_t cubes_cap;
  size_t* cube_depths; /* 0 entries (n_depths==0): every cube full depth */
  size_t n_depths;
  size_t depths_cap;
  CfCubeImport* imports; /* increasing addition order */
  size_t n_imports;
  size_t imports_cap;
} CfCubePart;

typedef struct {
  int32_t base_variables;
  CfCnf base;      /* common base clauses (clause list) */
  CfCnf selectors; /* one clause per selector group */
  CfCubePart* parts;
  size_t n_parts;
  size_t parts_cap;
} CfCubeCertificate;

typedef struct {
  int32_t variables;
  size_t covered_cubes;
  CfCnf cnf;
  CfLrupLog proof;
} CfFlattenedCube;

void cf_cube_part_init(CfCubePart* part);
void cf_cube_part_free(CfCubePart* part);
void cf_cube_certificate_init(CfCubeCertificate* certificate);
void cf_cube_certificate_free(CfCubeCertificate* certificate);
void cf_flattened_cube_init(CfFlattenedCube* flattened);
void cf_flattened_cube_free(CfFlattenedCube* flattened);

/* Builders (ownership: append_part takes over *part's storage). */
bool cf_cube_part_append_cube(CfCubePart* part, size_t cube, bool has_depth, size_t depth);
bool cf_cube_part_append_import(CfCubePart* part, CfCubeImport import);
bool cf_cube_certificate_append_part(CfCubeCertificate* certificate, CfCubePart* part);
/* Splits a worker CNF at the common base (exact prefix required);
 * cubes/depths are copied in. The proof log starts empty. */
bool cf_cube_make_part(const CfCnf* base, const CfCnf* cnf, const size_t* cubes,
                       size_t n_cubes, const size_t* depths, size_t n_depths,
                       CfCubePart* out, char* err, size_t err_cap);

/* Parse (ASCII or binary, sniffed from the header) / write. Parse
 * initialises *out and, on failure, leaves it reset to empty with the
 * C++ exception message in err. Writers pick format 1/2/3 (ASCII) or
 * B1/B2/B3 (binary) from depths/imports exactly like the C++. */
bool cf_cube_parse(FILE* input, CfCubeCertificate* out, char* err, size_t err_cap);
bool cf_cube_write_text(FILE* output, const CfCubeCertificate* certificate, char* err,
                        size_t err_cap);
bool cf_cube_write_binary(FILE* output, const CfCubeCertificate* certificate, char* err,
                           size_t err_cap);

/* The part's cube exclusion clauses as a clause list. */
bool cf_cube_exclusions(const CfCubeCertificate* certificate, const CfCubePart* part,
                        CfCnf* out, char* err, size_t err_cap);

/* One part's LRUP log against base+extension, exclusions required,
 * imports assumed. Runs out of structural validity return a result
 * with ok=false and the C++ message. */
CfLrupResult cf_cube_check_part(const CfCubeCertificate* certificate,
                                const CfCubePart* part);

/* Common-base/selector checks plus exhaustive coverage; on success
 * *listed_out is the number of listed cubes. */
bool cf_cube_check_coverage(const CfCubeCertificate* certificate, size_t* listed_out,
                            char* err, size_t err_cap);

/* Merge + renumber + interleave imports + coverage fold, mirroring
 * flatten_cube_lrup. With check_worker_logs each part is checked
 * first (earlier, more specific errors). *out is initialised here
 * and reset to empty on failure. */
bool cf_cube_flatten(const CfCubeCertificate* certificate, bool check_worker_logs,
                     CfFlattenedCube* out, char* err, size_t err_cap);

/* Whole-package verification (check_cube_lrup): imports flatten and
 * the flattened proof is checked; otherwise per-part checks plus
 * coverage. */
bool cf_cube_check(FILE* input, size_t* covered_out, char* err, size_t err_cap);

/* check_cnf_cube_lrup: bind the package to an original CNF (fresh
 * binary selector groups right after it, consistent path-conditioned
 * split definitions in every extension), then verify as above. */
bool cf_cube_check_cnf(FILE* input, const CfCnf* original, int32_t original_variables,
                       size_t* covered_out, char* err, size_t err_cap);

#endif /* CFCERT_CF_CUBE_H */
