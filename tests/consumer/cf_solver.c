/* Consumer C proof: installed <synsat/cf_solver.h> only, linked only
 * against synsat::cfull_lib via find_package. Mirrors the former
 * C++ cpp_solver consumer's two-CNF proof (UNSAT then SAT). */
#include <synsat/cf_solver.h>
#include <synsat/version.h>

#include <stdio.h>
#include <string.h>

int main(void) {
  printf("synsat version header: %s (%d.%d.%d)\n", SYNSAT_VERSION_STRING,
         SYNSAT_VERSION_MAJOR, SYNSAT_VERSION_MINOR, SYNSAT_VERSION_PATCH);
  if (SYNSAT_VERSION_MAJOR == 0 && SYNSAT_VERSION_MINOR == 0 &&
      SYNSAT_VERSION_PATCH == 0) {
    return 1;
  }
  {
    CfSolver *solver = cf_new();
    const int c1[] = {1, 2};
    const int c2[] = {-1};
    const int c3[] = {-2};
    int result;
    if (!solver) return 1;
    if (cf_add_clause(solver, c1, 2) != 1 ||
        cf_add_clause(solver, c2, 1) != 1 ||
        cf_add_clause(solver, c3, 1) != 1) {
      cf_free(solver);
      return 1;
    }
    result = cf_solve(solver);
    printf("cnf1 (UNSAT expected): %d\n", result);
    cf_free(solver);
    if (result != CF_RESULT_UNSAT) return 1;
  }
  {
    CfSolver *solver = cf_new();
    const int c1[] = {1, 2};
    int result;
    if (!solver) return 1;
    if (cf_add_clause(solver, c1, 2) != 1) {
      cf_free(solver);
      return 1;
    }
    result = cf_solve(solver);
    printf("cnf2 (SAT expected): %d\n", result);
    cf_free(solver);
    if (result != CF_RESULT_SAT) return 1;
  }
  printf("consumer cf_solver: PASS\n");
  return 0;
}
