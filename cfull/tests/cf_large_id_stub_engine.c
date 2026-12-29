/* cf_large_id_stub_engine.c - deterministic stub external engine for the
 * opt-in large-ID admission CLI test. Emits canned `s`/`v` lines selected
 * by CF_LARGE_ID_STUB_MODE; never touches the CNF argument so the test
 * needs no real external solver. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char** argv) {
  const char* mode = getenv("CF_LARGE_ID_STUB_MODE");
  (void)argv;
  if (argc < 2) return 2;
  if (mode == NULL) mode = "valid";
  printf("c cf_large_id_stub_engine mode=%s\n", mode);
  if (strcmp(mode, "unsat") == 0) {
    printf("s UNSATISFIABLE\n");
    return 20;
  }
  if (strcmp(mode, "crash") == 0) {
    printf("s SATISFIABLE\n");
    return 1;
  }
  printf("s SATISFIABLE\n");
  if (strcmp(mode, "valid") == 0 || strcmp(mode, "partial") == 0) {
    printf("v 1 16777217 0\n");
    return 10;
  }
  if (strcmp(mode, "bad") == 0) {
    printf("v -1 -16777217 0\n");
    return 10;
  }
  if (strcmp(mode, "truncated") == 0) {
    printf("v 1 0\n");
    return 10;
  }
  if (strcmp(mode, "conflict") == 0) {
    printf("v 1 16777217 -1 0\n");
    return 10;
  }
  if (strcmp(mode, "nozero") == 0) {
    printf("v 1 16777217\n");
    return 10;
  }
  if (strcmp(mode, "garbage") == 0) {
    printf("v 1 nope 16777217 0\n");
    return 10;
  }
  printf("v 1 0\n");
  return 10;
}
