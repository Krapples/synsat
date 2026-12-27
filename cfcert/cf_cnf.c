/* cf_cnf.c - see cf_cnf.h. */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include "cf_cnf.h"

#include "cf_dimacs.h"
#include "cf_util.h"
#include "cf_vec.h"

#include <stdlib.h>
#include <string.h>

/* Allocator indirection shared with cfull (cf_vec.h): cfull_lib defines
 * these in cf_solver.c; cfcert_lib compiles ../cfull/cf_dimacs.c itself
 * (per the slice brief) and therefore provides the defaults here. They
 * are the plain stdlib functions, exactly cfull's cf_def_* defaults, so
 * OOM-injection repointing in a cfull-linked binary would need the same
 * treatment as any other duplicate-symbol resolution at that time. */
static void* cfcert_def_malloc(size_t n) { return malloc(n); }
static void* cfcert_def_calloc(size_t n, size_t size) { return calloc(n, size); }
static void* cfcert_def_realloc(void* p, size_t n) { return realloc(p, n); }
void* (*cfp_malloc)(size_t) = cfcert_def_malloc;
void* (*cfp_calloc)(size_t, size_t) = cfcert_def_calloc;
void* (*cfp_realloc)(void*, size_t) = cfcert_def_realloc;

void cf_cnf_init(CfCnf* cnf) {
  memset(cnf, 0, sizeof(*cnf));
  cnf->declared_vars = -1;
}

void cf_cnf_free(CfCnf* cnf) {
  free(cnf->lits);
  free(cnf->offsets);
  cf_cnf_init(cnf);
}

typedef struct {
  CfCnf* cnf;
  uint64_t nlits_so_far;
} CfCnfBuild;

static bool cf_cnf_on_header(void* ctx, int32_t declared_variables) {
  CfCnfBuild* b = (CfCnfBuild*)ctx;
  b->cnf->declared_vars = declared_variables;
  return true;
}

static bool cf_cnf_on_clause(void* ctx, const int32_t* clause, size_t n) {
  CfCnfBuild* b = (CfCnfBuild*)ctx;
  CfCnf* cnf = b->cnf;
  size_t need_lits = cnf->nlits + n;
  if (need_lits < cnf->nlits) return false;
  if (!cfcert_grow((void**)&cnf->lits, &cnf->lits_cap, need_lits, sizeof(int32_t)))
    return false;
  if (!cfcert_grow((void**)&cnf->offsets, &cnf->offsets_cap, cnf->nclauses + 2,
                   sizeof(uint64_t)))
    return false;
  cnf->offsets[cnf->nclauses] = (uint64_t)cnf->nlits;
  if (n != 0) memcpy(cnf->lits + cnf->nlits, clause, n * sizeof(int32_t));
  cnf->nlits = need_lits;
  cnf->nclauses++;
  cnf->offsets[cnf->nclauses] = (uint64_t)cnf->nlits;
  return true;
}

bool cf_cnf_load(FILE* input, CfCnf* cnf) {
  cf_cnf_init(cnf);
  CfCnfBuild build;
  build.cnf = cnf;
  build.nlits_so_far = 0;
  CfDimacsCallbacks cb;
  cb.ctx = &build;
  cb.on_header = cf_cnf_on_header;
  cb.on_clause = cf_cnf_on_clause;
  int32_t declared = -1;
  if (!cf_read_dimacs(input, &declared, &cb)) {
    cf_cnf_free(cnf);
    return false;
  }
  if (cnf->offsets != NULL) {
    /* offsets[0] was written by the first clause append; for an empty
     * clause list there are no entries at all. */
  } else if (!cfcert_grow((void**)&cnf->offsets, &cnf->offsets_cap, 1, sizeof(uint64_t))) {
    cf_cnf_free(cnf);
    return false;
  }
  if (cnf->nclauses == 0) cnf->offsets[0] = 0;
  return true;
}

bool cf_cnf_load_file(const char* path, CfCnf* cnf) {
  FILE* f = cfcert_fopen(path, "rb");
  if (f == NULL) {
    cf_cnf_init(cnf);
    return false;
  }
  bool ok = cf_cnf_load(f, cnf);
  fclose(f);
  return ok;
}

bool cf_cnf_from_clauses(const int32_t* const* clauses, const size_t* lens,
                         size_t nclauses, int32_t declared_vars, CfCnf* out) {
  cf_cnf_init(out);
  out->declared_vars = declared_vars;
  CfCnfBuild build;
  build.cnf = out;
  build.nlits_so_far = 0;
  for (size_t i = 0; i < nclauses; i++) {
    if (!cf_cnf_on_clause(&build, clauses != NULL ? clauses[i] : NULL, lens != NULL ? lens[i] : 0)) {
      cf_cnf_free(out);
      return false;
    }
  }
  if (out->offsets == NULL) {
    if (!cfcert_grow((void**)&out->offsets, &out->offsets_cap, 1, sizeof(uint64_t))) {
      cf_cnf_free(out);
      return false;
    }
    out->offsets[0] = 0;
  }
  return true;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
