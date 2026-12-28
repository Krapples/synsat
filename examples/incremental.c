/* incremental: assumptions + clause addition between solves on one
 * handle. Base formula: (1 OR 2). Steps 1-5 below; watch verdicts
 * change at step 5. Pure <synsat/synsat_c_api.h> consumer;
 * transliterated from the deleted C++ examples/incremental.cpp
 * (cea7a27). */
#include <synsat/synsat_c_api.h>

#include <stdio.h>
#include <stdlib.h>

static const char* verdict(int r) {
  return r == SYNSAT_SAT ? "SAT" : r == SYNSAT_UNSAT ? "UNSAT" : "UNKNOWN";
}

static void print_model(SynsatHandle* s, const char* label) {
  /* Signed vars: +v/-v. */
  size_t len = synsat_copy_model(s, NULL, 0);
  int* model = (int*)malloc((len != 0 ? len : 1) * sizeof(int));
  size_t i;
  if (model == NULL) return;
  synsat_copy_model(s, model, len);
  printf("%s model:", label);
  for (i = 0; i < len; ++i) printf(" %d", model[i]);
  printf("\n");
  free(model);
}

int main(void) {
  /* Step 1: create a handle (destroyed at scope exit below). */
  SynsatHandle* s = synsat_create(SYNSAT_REDUCE_LBD);
  int ok = 1;
  int result;
  if (!s) return 1;

  /* Step 2: load the base clause (1 OR 2) from DIMACS text. */
  ok &= synsat_load_dimacs_string(s, "p cnf 2 1\n1 2 0\n") == 1;
  printf("step 2: clauses=%d\n", synsat_clause_count(s));

  /* Step 3: assume -1; (1 OR 2) then forces 2 true, so SAT with
   * model -1, 2. */
  {
    const int minus1[] = {-1};
    result = synsat_solve(s, minus1, 1);
    printf("step 3 solve {-1}: %s\n", verdict(result));
    print_model(s, "step 3");
    ok &= result == SYNSAT_SAT;
  }

  /* Step 4: assume {-1, -2}; that contradicts (1 OR 2), so UNSAT. */
  {
    const int both_false[] = {-1, -2};
    result = synsat_solve(s, both_false, 2);
    printf("step 4 solve {-1,-2}: %s\n", verdict(result));
    ok &= result == SYNSAT_UNSAT;
  }

  /* Step 5: add unit (-2) between solves. Now {-1} flips to UNSAT
   * (step 3 was SAT), while the plain solve stays SAT with 1 forced
   * true. */
  {
    const int unit_minus2[] = {-2};
    const int minus1[] = {-1};
    ok &= synsat_add_clause(s, unit_minus2, 1) == 1;
    result = synsat_solve(s, minus1, 1);
    printf("step 5a add (-2), solve {-1}: %s\n", verdict(result));
    ok &= result == SYNSAT_UNSAT;
    result = synsat_solve(s, NULL, 0);
    printf("step 5b solve {}: %s\n", verdict(result));
    print_model(s, "step 5b");
    ok &= result == SYNSAT_SAT;
  }
  printf("%s\n", ok ? "incremental example: PASS" : "incremental example: FAIL");
  synsat_destroy(s);
  return ok ? 0 : 1;
}
