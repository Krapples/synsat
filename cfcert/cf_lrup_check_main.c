/* cf_lrup_check_main.c - lrup_check_cf driver; mirrors
 * certificates/lrup_check_main.cpp (usage string, JSON field order and
 * shape, exit codes 0/1/2). The executable is named lrup_check_cf to
 * avoid colliding with the C++ lrup_check target during transition. */
#include "cf_lrup.h"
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
  const bool binary = argc == 4 && strcmp(argv[1], "--binary") == 0;
  const int offset = binary ? 1 : 0;
  if ((!binary && argc != 3) || (binary && argc != 4)) {
    fprintf(stderr, "usage: synsat_lrup_check [--binary] CNF LRAT\n");
    return 2;
  }
  const uint64_t begin = cfcert_now_ns();
  FILE* cnf_input = cfcert_fopen(argv[1 + offset], "rb");
  FILE* proof_input = cfcert_fopen(argv[2 + offset], "rb");
  if (cnf_input == NULL || proof_input == NULL) {
    fprintf(stderr, "error: cannot open CNF or proof\n");
    if (cnf_input != NULL) fclose(cnf_input);
    if (proof_input != NULL) fclose(proof_input);
    return 2;
  }
  CfCnf cnf;
  if (!cf_cnf_load(cnf_input, &cnf)) {
    /* cf_read_dimacs reports failure without a reason string; the exit
     * code (2) matches the C++ exception path, the message is generic. */
    fprintf(stderr, "error: invalid DIMACS input\n");
    fclose(cnf_input);
    fclose(proof_input);
    return 2;
  }
  CfLrupResult check = binary ? cf_check_lrup_binary(&cnf, proof_input, NULL, 0)
                              : cf_check_lrup(&cnf, proof_input, NULL, 0, CF_NO_DEADLINE);
  const double seconds = (double)(cfcert_now_ns() - begin) / 1000000000.0;
  printf("{\"ok\":%s", check.ok ? "true" : "false");
  printf(",\"refuted\":%s", check.refuted ? "true" : "false");
  printf(",\"clauses\":%zu", cf_cnf_clause_count(&cnf));
  printf(",\"lemmas\":%zu", check.lemmas);
  printf(",\"deletions\":%zu", check.deletions);
  printf(",\"failed_line\":%zu", check.failed_line);
  printf(",\"phi_lemmas_total\":%zu", check.phi_lemmas_total);
  printf(",\"lemmas_kept\":%zu", check.lemmas_kept);
  printf(",\"sum_lits_total\":%llu", (unsigned long long)check.sum_lits_total);
  printf(",\"sum_lits_kept\":%llu", (unsigned long long)check.sum_lits_kept);
  printf(",\"sum_bytes_total\":%llu", (unsigned long long)check.sum_bytes_total);
  printf(",\"sum_bytes_kept\":%llu", (unsigned long long)check.sum_bytes_kept);
  printf(",\"sum_work_total\":%llu", (unsigned long long)check.sum_work_total);
  printf(",\"sum_work_kept\":%llu", (unsigned long long)check.sum_work_kept);
  printf(",\"encoded_proof_words\":%llu", (unsigned long long)check.encoded_proof_words);
  printf(",\"phi_undefined\":%zu", check.phi_undefined);
  printf(",\"phi_P\":");
  print_json_fraction(check.phi_P);
  printf(",\"phi_S\":");
  print_json_fraction(check.phi_S);
  printf(",\"phi_c\":");
  print_json_fraction(check.phi_c);
  printf(",\"lambda_expansion\":");
  print_json_fraction(check.lambda_expansion);
  printf(",\"cap_exceeded\":%s", check.cap_exceeded ? "true" : "false");
  printf(",\"cap_name\":\"");
  print_json_escaped(check.cap_name);
  printf("\",\"seconds\":%g", seconds);
  printf(",\"message\":\"");
  print_json_escaped(check.message);
  printf("\"}\n");
  cf_cnf_free(&cnf);
  fclose(cnf_input);
  fclose(proof_input);
  return (check.ok && check.refuted) ? 0 : 1;
}
