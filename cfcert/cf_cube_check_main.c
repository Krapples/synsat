/* cf_cube_check_main.c - driver mirroring certificates/
 * cube_certificate_main.cpp: usage, JSON shape, exit codes (0
 * verified, 1 any check/open failure, 2 usage). */
#include "cf_cube.h"
#include "cf_util.h"

#include <stdio.h>
#include <string.h>

int main(int argc, char** argv) {
  bool bind_cnf = argc == 4 && strcmp(argv[1], "--cnf") == 0;
  if (argc != 2 && !bind_cnf) {
    fprintf(stderr, "usage: cube_certificate [--cnf DIMACS.cnf] CUBE_LRUP_FILE\n");
    return 2;
  }
  char err[512];
  err[0] = '\0';
  FILE* proof = cfcert_fopen(argv[bind_cnf ? 3 : 1], "rb");
  if (proof == NULL) {
    fprintf(stderr, "error: cannot open cube LRUP proof\n");
    return 1;
  }
  size_t covered = 0;
  bool ok = false;
  if (bind_cnf) {
    FILE* cnf_file = cfcert_fopen(argv[2], "rb");
    if (cnf_file == NULL) {
      fprintf(stderr, "error: cannot open original CNF\n");
      fclose(proof);
      return 1;
    }
    CfCnf original;
    bool loaded = cf_cnf_load(cnf_file, &original);
    fclose(cnf_file);
    if (!loaded || original.declared_vars < 0) {
      cf_cnf_free(&original);
      fprintf(stderr, "error: original CNF needs a DIMACS header\n");
      fclose(proof);
      return 1;
    }
    ok = cf_cube_check_cnf(proof, &original, original.declared_vars, &covered, err,
                           sizeof(err));
    cf_cnf_free(&original);
  } else {
    ok = cf_cube_check(proof, &covered, err, sizeof(err));
  }
  fclose(proof);
  if (!ok) {
    fprintf(stderr, "error: %s\n", err[0] != '\0' ? err : "cube LRUP check failed");
    return 1;
  }
  printf("{\"verified\":true,\"covered_cubes\":%zu}\n", covered);
  return 0;
}
