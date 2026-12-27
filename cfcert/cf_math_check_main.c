/* cf_math_check_main.c - math_certificate_cf CLI driver (C port of
 * certificates/math_certificate_main.cpp): same usage/error strings and
 * exit codes (0 verified, 1 invalid certificate, 2 usage/open). */
#include "cf_math.h"
#include "cf_util.h"

#include <stdio.h>

int main(int argc, char **argv) {
  FILE *input;
  CfMathBound bound;
  char err[256];
  if (argc != 2) {
    fprintf(stderr, "usage: synsat_math_check CERTIFICATE\n");
    return 2;
  }
  input = cfcert_fopen(argv[1], "rb");
  if (!input) {
    fprintf(stderr, "cannot open certificate: %s\n", argv[1]);
    return 2;
  }
  err[0] = '\0';
  if (cf_check_math_certificate(input, NULL, &bound, err, sizeof(err)) != 0) {
    fprintf(stderr, "invalid mathematical certificate: %s\n",
            err[0] ? err : "invalid mathematical certificate");
    fclose(input);
    return 1;
  }
  fclose(input);
  printf("{\"verified\":true,\"n\":%d,\"truth\":\"%llx\",\"care\":\"%llx\","
         "\"lower_bound\":%d}\n",
         bound.target.inputs, (unsigned long long)bound.target.truth,
         (unsigned long long)bound.target.care, bound.lower);
  return 0;
}
