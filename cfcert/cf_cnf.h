/* cf_cnf.h - random-access CNF clause database for cfcert, built over
 * the cfull streaming DIMACS reader (cfull/cf_dimacs.h) via its clause
 * callbacks. Clause IDs are the 1-based positions in file order, exactly
 * the ordinals the C++ read_dimacs + Replay database uses. Clauses are
 * stored raw (as parsed, duplicates kept); the LRUP replay copies and
 * deduplicates them internally, mirroring certificates/lrup_check.cpp.
 *
 * Note: cf_read_dimacs enforces a "p cnf" header with exact clause and
 * variable bounds (its documented semantics); headerless clause lists,
 * which the C++ read_dimacs accepts, are rejected here. See the slice
 * report's divergence list. */
#ifndef CFCERT_CF_CNF_H
#define CFCERT_CF_CNF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef struct {
  int32_t* lits; /* flat concatenation of every clause, in file order */
  uint64_t* offsets; /* nclauses + 1 entries; clause i is
                        lits[offsets[i] .. offsets[i+1]) */
  size_t nclauses;
  size_t nlits;
  size_t lits_cap;
  size_t offsets_cap;
  int32_t declared_vars; /* header variable count, -1 when unset */
} CfCnf;

void cf_cnf_init(CfCnf* cnf);
void cf_cnf_free(CfCnf* cnf);

/* Load from an already-open stream with cf_read_dimacs semantics.
 * Returns false on any parse/alloc failure with *cnf reset to empty. */
bool cf_cnf_load(FILE* input, CfCnf* cnf);

/* Convenience: open path in binary mode, load, close. */
bool cf_cnf_load_file(const char* path, CfCnf* cnf);

/* Build from caller-owned clause arrays (copied). clauses[i] may be NULL
 * only when lens[i] is 0. Returns false on allocation failure. */
bool cf_cnf_from_clauses(const int32_t* const* clauses, const size_t* lens,
                         size_t nclauses, int32_t declared_vars, CfCnf* out);

static inline size_t cf_cnf_clause_count(const CfCnf* cnf) { return cnf->nclauses; }

static inline const int32_t* cf_cnf_clause(const CfCnf* cnf, size_t index, size_t* len_out) {
  if (index >= cnf->nclauses) {
    if (len_out) *len_out = 0;
    return NULL;
  }
  if (len_out) *len_out = (size_t)(cnf->offsets[index + 1] - cnf->offsets[index]);
  return cnf->lits + (size_t)cnf->offsets[index];
}

#endif /* CFCERT_CF_CNF_H */
