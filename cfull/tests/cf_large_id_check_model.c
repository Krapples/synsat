/* cf_large_id_check_model.c - CLI wrapper over the independent all-clause
 * model validator (cf_large_id_check_emitted_model), used by the
 * large-ID admission and --inprocess --substitute profile CLI tests. */
#include <stdio.h>
#include <string.h>

#include "cf_large_id.h"

int main(int argc, char** argv) {
  char diag[256];
  uint64_t clauses = 0;
  bool ok;
  if (argc != 3) {
    fprintf(stderr, "usage: cf_large_id_check_model CNF SOLVER_STDOUT\n");
    return 2;
  }
  diag[0] = '\0';
  ok = cf_large_id_check_emitted_model(argv[1], argv[2], diag, sizeof(diag),
                                       &clauses);
  if (ok) {
    printf("CHECKED_OK: all %llu clauses satisfied\n",
           (unsigned long long)clauses);
    return 0;
  }
  printf("CHECK_FAILED: %s\n", diag[0] != '\0' ? diag : "invalid model");
  return 1;
}
