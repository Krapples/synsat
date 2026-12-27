/* cf_drup_check_main.c - drup_check_cf driver; mirrors
 * certificates/drup_check_main.cpp (usage string, JSON field order and
 * shape, exit codes 0/1/2). The executable is named drup_check_cf to
 * avoid colliding with the C++ drup_check target during transition. */
#include "cf_drup.h"
#include "cf_util.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static void print_json_escaped(const char* text) {
  static const char kHex[] = "0123456789abcdef";
  for (const unsigned char* p = (const unsigned char*)text; *p != '\0'; p++) {
    unsigned char ch = *p;
    switch (ch) {
      case '"': fputs("\\\"", stdout); break;
      case '\\': fputs("\\\\", stdout); break;
      case '\n': fputs("\\n", stdout); break;
      case '\r': fputs("\\r", stdout); break;
      case '\t': fputs("\\t", stdout); break;
      default:
        if (ch < 0x20) {
          char buf[8];
          snprintf(buf, sizeof(buf), "\\u00%c%c", kHex[ch >> 4], kHex[ch & 0x0f]);
          fputs(buf, stdout);
        } else {
          fputc((int)ch, stdout);
        }
        break;
    }
  }
}

static void print_json_fraction(double value) {
  if (!isfinite(value)) {
    fputs("null", stdout);
    return;
  }
  char buffer[32];
  snprintf(buffer, sizeof(buffer), "%.17g", value);
  fputs(buffer, stdout);
}

int main(int argc, char** argv) {
  bool backward = false;
  int first = 1;
  if (argc == 4 && strcmp(argv[1], "--backward") == 0) {
    backward = true;
    first = 2;
  } else if (argc == 4 && strcmp(argv[1], "--forward") == 0) {
    first = 2;
  }
  if (argc - first != 2) {
    fprintf(stderr, "usage: synsat_drup_check [--forward|--backward] CNF DRUP\n");
    return 2;
  }
  const uint64_t begin = cfcert_now_ns();
  FILE* cnf_input = cfcert_fopen(argv[first], "rb");
  FILE* proof_input = cfcert_fopen(argv[first + 1], "rb");
  if (cnf_input == NULL || proof_input == NULL) {
    fprintf(stderr, "error: cannot open CNF or proof\n");
    if (cnf_input != NULL) fclose(cnf_input);
    if (proof_input != NULL) fclose(proof_input);
    return 2;
  }
  CfCnf cnf;
  if (!cf_cnf_load(cnf_input, &cnf)) {
    /* cf_read_dimacs reports failure without a reason string; the exit
     * code (2) matches the C++ exception path, the message is generic
     * (the documented cf_dimacs divergence inherited from cfcert P1). */
    fprintf(stderr, "error: invalid DIMACS input\n");
    fclose(cnf_input);
    fclose(proof_input);
    return 2;
  }
  CfDrupResult result = backward ? cf_check_drup_backward(&cnf, proof_input)
                                 : cf_check_drup(&cnf, proof_input, CF_NO_DEADLINE);
  const double seconds = (double)(cfcert_now_ns() - begin) / 1000000000.0;
  printf("{\"ok\":%s", result.ok ? "true" : "false");
  printf(",\"refuted\":%s", result.refuted ? "true" : "false");
  printf(",\"clauses\":%zu", cf_cnf_clause_count(&cnf));
  printf(",\"lemmas\":%zu", result.lemmas);
  printf(",\"deletions\":%zu", result.deletions);
  printf(",\"failed_lemma\":%zu", result.failed_lemma);
  printf(",\"checked_lemmas\":%zu", result.checked_lemmas);
  printf(",\"rat_steps\":%zu", result.rat_steps);
  printf(",\"phi_lemmas_total\":%zu", result.phi_lemmas_total);
  printf(",\"lemmas_kept\":%zu", result.lemmas_kept);
  printf(",\"sum_lits_total\":%llu", (unsigned long long)result.sum_lits_total);
  printf(",\"sum_lits_kept\":%llu", (unsigned long long)result.sum_lits_kept);
  printf(",\"sum_bytes_total\":%llu", (unsigned long long)result.sum_bytes_total);
  printf(",\"sum_bytes_kept\":%llu", (unsigned long long)result.sum_bytes_kept);
  printf(",\"sum_work_total\":%llu", (unsigned long long)result.sum_work_total);
  printf(",\"sum_work_kept\":%llu", (unsigned long long)result.sum_work_kept);
  printf(",\"backward_check_work\":%llu", (unsigned long long)result.backward_check_work);
  printf(",\"phi_undefined\":%zu", result.phi_undefined);
  printf(",\"phi_P\":");
  print_json_fraction(result.phi_P);
  printf(",\"phi_S\":");
  print_json_fraction(result.phi_S);
  printf(",\"phi_c\":");
  print_json_fraction(result.phi_c);
  printf(",\"mode\":\"%s\"", backward ? "backward" : "forward");
  printf(",\"seconds\":%g", seconds);
  printf(",\"message\":\"");
  print_json_escaped(result.message);
  printf("\"}\n");
  cf_cnf_free(&cnf);
  fclose(cnf_input);
  fclose(proof_input);
  return (result.ok && result.refuted) ? 0 : 1;
}
