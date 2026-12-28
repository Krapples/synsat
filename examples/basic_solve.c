/* basic_solve: PHP(4,3) (4 pigeons, 3 holes) is UNSAT. Load it from
 * DIMACS text via the C API, solve it, and show a model-check snippet.
 * Pure <synsat/synsat_c_api.h> consumer; transliterated from the
 * deleted C++ examples/basic_solve.cpp (cea7a27). */
#include <synsat/synsat_c_api.h>

#include <stdio.h>
#include <stdlib.h>

#define PHP43_PIGEONS 4
#define PHP43_HOLES 3
#define PHP43_CLAUSES 22 /* 4 pigeon clauses + 3*6 hole-pair clauses */

typedef struct {
  int lits[3];
  int len;
} Clause;

/* x(pigeon, hole) = pigeon * 3 + hole + 1 (0-based); clauses kept for
 * checking. */
static size_t php43_clauses(Clause clauses[PHP43_CLAUSES]) {
  size_t n = 0;
  int p, h, q;
  for (p = 0; p < PHP43_PIGEONS; ++p) {
    clauses[n].len = 3;
    for (h = 0; h < PHP43_HOLES; ++h)
      clauses[n].lits[h] = p * PHP43_HOLES + h + 1;
    ++n;
  }
  for (h = 0; h < PHP43_HOLES; ++h) /* No hole holds two pigeons. */
    for (p = 0; p < PHP43_PIGEONS; ++p)
      for (q = p + 1; q < PHP43_PIGEONS; ++q) {
        clauses[n].len = 2;
        clauses[n].lits[0] = -(p * PHP43_HOLES + h + 1);
        clauses[n].lits[1] = -(q * PHP43_HOLES + h + 1);
        ++n;
      }
  return n;
}

/* Model check: copy_model yields signed variables (+v true, -v false),
 * so literal lit holds exactly when model[|lit| - 1] == lit. */
static int satisfies_all(const Clause* clauses, size_t n_clauses,
                         const int* model, size_t model_len) {
  size_t c;
  int j;
  for (c = 0; c < n_clauses; ++c) {
    int clause_ok = 0;
    for (j = 0; j < clauses[c].len; ++j) {
      int lit = clauses[c].lits[j];
      int v = lit < 0 ? -lit : lit;
      if (v <= (int)model_len && model[v - 1] == lit) clause_ok = 1;
    }
    if (!clause_ok) return 0;
  }
  return 1;
}

int main(void) {
  Clause clauses[PHP43_CLAUSES];
  size_t n_clauses = php43_clauses(clauses);
  char text[4096];
  size_t used = 0;
  size_t c;
  int j;
  SynsatHandle* handle = synsat_create(SYNSAT_REDUCE_LBD);
  int result;
  int checked;
  int* model = NULL;
  size_t model_len = 0;

  if (!handle) return 1;
  /* 12 variables: 4 x 3. */
  used += (size_t)snprintf(text + used, sizeof(text) - used, "p cnf %d %zu\n",
                           PHP43_PIGEONS * PHP43_HOLES, n_clauses);
  for (c = 0; c < n_clauses; ++c) {
    for (j = 0; j < clauses[c].len; ++j)
      used += (size_t)snprintf(text + used, sizeof(text) - used, "%d ",
                               clauses[c].lits[j]);
    used += (size_t)snprintf(text + used, sizeof(text) - used, "0\n");
  }
  if (!synsat_load_dimacs_string(handle, text)) {
    fprintf(stderr, "load_dimacs_string failed\n");
    synsat_destroy(handle);
    return 1;
  }
  printf("loaded %d clauses, %d variables\n", synsat_clause_count(handle),
         synsat_variable_count(handle));
  result = synsat_solve(handle, NULL, 0);
  printf("verdict: %s (%d)\n",
         result == SYNSAT_UNSAT ? "UNSAT"
                                : result == SYNSAT_SAT ? "SAT" : "UNKNOWN",
         result);
  if (result != SYNSAT_SAT) { /* UNSAT: there is no model to check. */
    printf("model check: skipped (UNSAT has no model)\n");
    synsat_destroy(handle);
    return result == SYNSAT_UNSAT ? 0 : 1;
  }
  model_len = synsat_copy_model(handle, NULL, 0);
  model = (int*)malloc((model_len != 0 ? model_len : 1) * sizeof(int));
  if (model == NULL) {
    synsat_destroy(handle);
    return 1;
  }
  synsat_copy_model(handle, model, model_len);
  checked = satisfies_all(clauses, n_clauses, model, model_len);
  printf("model check: %s\n", checked ? "PASS" : "FAIL");
  free(model);
  synsat_destroy(handle);
  return checked ? 0 : 1;
}
