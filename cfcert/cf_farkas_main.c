/* cf_farkas_main.c - farkas_check_cf driver; mirrors
 * certificates/farkas_main.cpp exactly (argument handling, mode
 * dispatch incl. header sniffing, JSON field order/shape, cert-out
 * behaviour, exit codes 0 verified / 1 abstain-or-reject / 2 usage or
 * open error). The executable is named farkas_check_cf to avoid
 * colliding with the C++ farkas_check target during transition. */
#include "cf_farkas.h"
#include "cf_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void print_json_escaped(const char* text) {
  static const char kHex[] = "0123456789abcdef";
  const unsigned char* p;
  if (text == NULL) return;
  for (p = (const unsigned char*)text; *p != '\0'; p++) {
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
          (void)snprintf(buf, sizeof(buf), "\\u00%c%c", kHex[ch >> 4], kHex[ch & 0x0f]);
          fputs(buf, stdout);
        } else {
          fputc((int)ch, stdout);
        }
        break;
    }
  }
}

static bool cert_out_nonempty(const char* cert_out) {
  return cert_out != NULL && cert_out[0] != '\0';
}

static int farkas_usage(void) {
  fprintf(stderr,
          "usage: farkas_check [--staged|--weighted] [--cert-out FILE] CNF | "
          "farkas_check [--staged|--weighted] --verify CNF CERT\n");
  return 2;
}

int main(int argc, char** argv) {
  bool verify = false;
  bool staged = false;   /* explicit v2-staged selector (wins over sniffing) */
  bool weighted = false; /* explicit weighted selector (v1 checker; wins) */
  const char* cert_out = NULL;
  const char** positional = NULL;
  size_t n_positional = 0;
  int i;
  uint64_t begin;
  FILE* cnf_input;
  CfCnf cnf;
  char formula_id[65];

  positional = (const char**)malloc((size_t)(argc > 0 ? argc : 1) * sizeof(char*));
  if (positional == NULL) return 2;
  for (i = 1; i < argc; ++i) {
    const char* arg = argv[i];
    if (strcmp(arg, "--verify") == 0) {
      verify = true;
    } else if (strcmp(arg, "--staged") == 0) {
      staged = true;
    } else if (strcmp(arg, "--weighted") == 0) {
      weighted = true;
    } else if (strcmp(arg, "--cert-out") == 0 && i + 1 < argc) {
      cert_out = argv[++i];
    } else if (arg[0] != '\0' && arg[0] == '-') {
      free(positional);
      return farkas_usage();
    } else {
      positional[n_positional++] = arg;
    }
  }
  if ((!verify && n_positional != 1) || (verify && n_positional != 2) ||
      (verify && cert_out_nonempty(cert_out)) || (staged && weighted)) {
    free(positional);
    return farkas_usage();
  }

  begin = cfcert_now_ns();
  cnf_input = cfcert_fopen(positional[0], "rb");
  if (cnf_input == NULL) {
    fprintf(stderr, "error: cannot open CNF: %s\n", positional[0]);
    free(positional);
    return 2;
  }
  if (!cf_cnf_load(cnf_input, &cnf)) {
    /* cf_read_dimacs reports failure without a reason string; the exit
     * code (2) matches the C++ exception path, the message is generic
     * (documented cf_dimacs divergence inherited from cfcert P1). */
    fprintf(stderr, "error: invalid DIMACS input\n");
    fclose(cnf_input);
    free(positional);
    return 2;
  }
  fclose(cnf_input);
  cf_farkas_formula_id_hex(&cnf, formula_id);

  if (verify) {
    FILE* cert_input = cfcert_fopen(positional[1], "rb");
    bool use_staged;
    double seconds;
    int rc;
    if (cert_input == NULL) {
      fprintf(stderr, "error: cannot open CERT: %s\n", positional[1]);
      cf_cnf_free(&cnf);
      free(positional);
      return 2;
    }
    if (staged) {
      use_staged = true;
    } else if (weighted) {
      use_staged = false;
    } else {
      char version[128];
      cf_farkas_sniff_version(cert_input, version, sizeof(version));
      use_staged = strcmp(version, "v2-staged") == 0;
    }
    if (use_staged) {
      CfFarkasStagedCheckResult check =
          cf_check_farkas_staged_file(&cnf, cert_input, formula_id);
      seconds = (double)(cfcert_now_ns() - begin) / 1000000000.0;
      printf("{\"mode\":\"verify\",\"staged\":true,\"ok\":%s,\"refuted\":%s,"
             "\"rows\":%llu,\"D\":%llu,\"Z\":%llu,\"Zeff\":%llu,\"B\":%llu,"
             "\"W\":%llu,\"margin\":%lld,\"formula_id_original\":\"",
             check.ok ? "true" : "false", check.refuted ? "true" : "false",
             (unsigned long long)check.rows, (unsigned long long)check.cited,
             (unsigned long long)check.nnz, (unsigned long long)check.eff_nnz,
             (unsigned long long)check.bits, (unsigned long long)check.work,
             (long long)check.margin);
      print_json_escaped(formula_id);
      printf("\",\"seconds\":%g,\"message\":\"", seconds);
      print_json_escaped(check.message);
      printf("\"}\n");
      rc = (check.ok && check.refuted) ? 0 : 1;
    } else if (weighted) {
      CfFarkasCheckResult check = cf_check_farkas_file(&cnf, cert_input, formula_id);
      seconds = (double)(cfcert_now_ns() - begin) / 1000000000.0;
      printf("{\"mode\":\"verify\",\"weighted\":true,\"ok\":%s,\"refuted\":%s,"
             "\"rows\":%llu,\"D\":%llu,\"Z\":%llu,\"B\":%llu,"
             "\"W\":%llu,\"margin\":%lld,\"formula_id_original\":\"",
             check.ok ? "true" : "false", check.refuted ? "true" : "false",
             (unsigned long long)check.rows, (unsigned long long)check.cited,
             (unsigned long long)check.nnz, (unsigned long long)check.bits,
             (unsigned long long)check.work, (long long)check.margin);
      print_json_escaped(formula_id);
      printf("\",\"seconds\":%g,\"message\":\"", seconds);
      print_json_escaped(check.message);
      printf("\"}\n");
      rc = (check.ok && check.refuted) ? 0 : 1;
    } else {
      CfFarkasCheckResult check = cf_check_farkas_file(&cnf, cert_input, formula_id);
      seconds = (double)(cfcert_now_ns() - begin) / 1000000000.0;
      printf("{\"mode\":\"verify\",\"ok\":%s,\"refuted\":%s,"
             "\"rows\":%llu,\"D\":%llu,\"Z\":%llu,\"B\":%llu,"
             "\"W\":%llu,\"margin\":%lld,\"formula_id_original\":\"",
             check.ok ? "true" : "false", check.refuted ? "true" : "false",
             (unsigned long long)check.rows, (unsigned long long)check.cited,
             (unsigned long long)check.nnz, (unsigned long long)check.bits,
             (unsigned long long)check.work, (long long)check.margin);
      print_json_escaped(formula_id);
      printf("\",\"seconds\":%g,\"message\":\"", seconds);
      print_json_escaped(check.message);
      printf("\"}\n");
      rc = (check.ok && check.refuted) ? 0 : 1;
    }
    fclose(cert_input);
    cf_cnf_free(&cnf);
    free(positional);
    return rc;
  }

  if (staged) {
    CfFarkasStagedDetection det = cf_detect_staged_farkas(&cnf, NULL);
    bool sverified = false;
    uint64_t srows = det.rows, scited = det.cited, snnz = det.nnz, seff = det.eff_nnz,
             sbits = det.bits, swork = det.work;
    int64_t smargin = det.margin;
    char smessage[256];
    double seconds;
    int rc;
    (void)snprintf(smessage, sizeof(smessage), "%s", det.reason);
    if (det.kind == CF_FARKAS_STAGED_DETECT_REFUTED) {
      CfFarkasStagedCheckResult scheck;
      if (!cf_farkas_staged_bind_formula_id(&det.certificate, formula_id)) {
        fprintf(stderr, "error: out of memory\n");
        cf_farkas_staged_detection_free(&det);
        cf_cnf_free(&cnf);
        free(positional);
        return 2;
      }
      scheck = cf_check_farkas_staged(&cnf, &det.certificate, formula_id);
      sverified = scheck.ok && scheck.refuted;
      srows = scheck.rows;
      scited = scheck.cited;
      snnz = scheck.nnz;
      seff = scheck.eff_nnz;
      sbits = scheck.bits;
      swork = scheck.work;
      smargin = scheck.margin;
      (void)snprintf(smessage, sizeof(smessage), "%s", scheck.message);
      if (cert_out_nonempty(cert_out)) {
        FILE* out = cfcert_fopen(cert_out, "wb");
        bool wrote;
        if (out == NULL) {
          fprintf(stderr, "error: cannot open cert-out: %s\n", cert_out);
          cf_farkas_staged_detection_free(&det);
          cf_cnf_free(&cnf);
          free(positional);
          return 2;
        }
        wrote = cf_write_farkas_staged_certificate(out, &det.certificate);
        fclose(out);
        if (!wrote) {
          fprintf(stderr, "error: cannot write cert-out: %s\n", cert_out);
          cf_farkas_staged_detection_free(&det);
          cf_cnf_free(&cnf);
          free(positional);
          return 2;
        }
      }
    }
    seconds = (double)(cfcert_now_ns() - begin) / 1000000000.0;
    printf("{\"mode\":\"detect\",\"staged\":true,\"verdict\":\"%s\","
           "\"farkas_verified\":%s,\"rows\":%llu,\"D\":%llu,\"Z\":%llu,\"Zeff\":%llu,"
           "\"B\":%llu,\"W\":%llu,\"margin\":%lld,\"pigeons\":%zu,\"holes\":%zu,"
           "\"slots\":%zu,\"formula_id_original\":\"",
           det.kind == CF_FARKAS_STAGED_DETECT_REFUTED ? "REFUTE" : "ABSTAIN",
           sverified ? "true" : "false", (unsigned long long)srows,
           (unsigned long long)scited, (unsigned long long)snnz,
           (unsigned long long)seff, (unsigned long long)sbits,
           (unsigned long long)swork, (long long)smargin, det.pigeons, det.holes,
           det.slots);
    print_json_escaped(formula_id);
    printf("\",\"seconds\":%g,\"message\":\"", seconds);
    print_json_escaped(smessage);
    printf("\"}\n");
    rc = sverified ? 0 : 1;
    cf_farkas_staged_detection_free(&det);
    cf_cnf_free(&cnf);
    free(positional);
    return rc;
  }

  if (weighted) {
    CfFarkasDetection det = cf_detect_weighted_farkas(&cnf, NULL);
    bool wverified = false;
    uint64_t wcited = det.cited, wnnz = det.nnz, wrows = det.rows, wbits = det.bits,
             wwork = 0;
    int64_t wmargin = 0;
    char wmessage[256];
    double seconds;
    int rc;
    (void)snprintf(wmessage, sizeof(wmessage), "%s", det.reason);
    if (det.kind == CF_FARKAS_DETECT_REFUTED) {
      CfFarkasCheckResult wcheck;
      if (!cf_farkas_bind_formula_id(&det.certificate, formula_id)) {
        fprintf(stderr, "error: out of memory\n");
        cf_farkas_detection_free(&det);
        cf_cnf_free(&cnf);
        free(positional);
        return 2;
      }
      wcheck = cf_check_farkas(&cnf, &det.certificate, formula_id);
      wverified = wcheck.ok && wcheck.refuted;
      wcited = wcheck.cited;
      wnnz = wcheck.nnz;
      wrows = wcheck.rows;
      wbits = wcheck.bits;
      wwork = wcheck.work;
      wmargin = wcheck.margin;
      (void)snprintf(wmessage, sizeof(wmessage), "%s", wcheck.message);
      if (cert_out_nonempty(cert_out)) {
        FILE* out = cfcert_fopen(cert_out, "wb");
        bool wrote;
        if (out == NULL) {
          fprintf(stderr, "error: cannot open cert-out: %s\n", cert_out);
          cf_farkas_detection_free(&det);
          cf_cnf_free(&cnf);
          free(positional);
          return 2;
        }
        wrote = cf_write_farkas_certificate(out, &det.certificate);
        fclose(out);
        if (!wrote) {
          fprintf(stderr, "error: cannot write cert-out: %s\n", cert_out);
          cf_farkas_detection_free(&det);
          cf_cnf_free(&cnf);
          free(positional);
          return 2;
        }
      }
    }
    seconds = (double)(cfcert_now_ns() - begin) / 1000000000.0;
    printf("{\"mode\":\"detect\",\"weighted\":true,\"verdict\":\"%s\","
           "\"farkas_verified\":%s,\"rows\":%llu,\"D\":%llu,\"Z\":%llu,\"B\":%llu,"
           "\"W\":%llu,\"margin\":%lld,\"rhs_diff\":%lld,"
           "\"weighted_coordinates\":%zu,\"weighted_work\":%llu,"
           "\"primary_groups\":%zu,\"primary_literals\":%zu,"
           "\"formula_id_original\":\"",
           det.kind == CF_FARKAS_DETECT_REFUTED ? "REFUTE" : "ABSTAIN",
           wverified ? "true" : "false", (unsigned long long)wrows,
           (unsigned long long)wcited, (unsigned long long)wnnz,
           (unsigned long long)wbits, (unsigned long long)wwork,
           (long long)wmargin, (long long)det.rhs_diff, det.weighted_coordinates,
           (unsigned long long)det.weighted_work, det.primary_groups,
           det.primary_literals);
    print_json_escaped(formula_id);
    printf("\",\"seconds\":%g,\"reason\":\"", seconds);
    print_json_escaped(det.reason);
    printf("\",\"message\":\"");
    print_json_escaped(wmessage);
    printf("\"}\n");
    rc = wverified ? 0 : 1;
    cf_farkas_detection_free(&det);
    cf_cnf_free(&cnf);
    free(positional);
    return rc;
  }

  {
    CfFarkasDetection detection = cf_detect_partition_farkas(&cnf, NULL);
    bool verified = false;
    uint64_t cited = detection.cited, nnz = detection.nnz, rows = detection.rows,
             bits = detection.bits, work = 0;
    int64_t margin = 0;
    char message[256];
    double seconds;
    int rc;
    (void)snprintf(message, sizeof(message), "%s", detection.reason);
    if (detection.kind == CF_FARKAS_DETECT_REFUTED) {
      CfFarkasCheckResult check;
      if (!cf_farkas_bind_formula_id(&detection.certificate, formula_id)) {
        fprintf(stderr, "error: out of memory\n");
        cf_farkas_detection_free(&detection);
        cf_cnf_free(&cnf);
        free(positional);
        return 2;
      }
      check = cf_check_farkas(&cnf, &detection.certificate, formula_id);
      verified = check.ok && check.refuted;
      cited = check.cited;
      nnz = check.nnz;
      rows = check.rows;
      bits = check.bits;
      work = check.work;
      margin = check.margin;
      (void)snprintf(message, sizeof(message), "%s", check.message);
      if (cert_out_nonempty(cert_out)) {
        FILE* out = cfcert_fopen(cert_out, "wb");
        bool wrote;
        if (out == NULL) {
          fprintf(stderr, "error: cannot open cert-out: %s\n", cert_out);
          cf_farkas_detection_free(&detection);
          cf_cnf_free(&cnf);
          free(positional);
          return 2;
        }
        wrote = cf_write_farkas_certificate(out, &detection.certificate);
        fclose(out);
        if (!wrote) {
          fprintf(stderr, "error: cannot write cert-out: %s\n", cert_out);
          cf_farkas_detection_free(&detection);
          cf_cnf_free(&cnf);
          free(positional);
          return 2;
        }
      }
    }
    seconds = (double)(cfcert_now_ns() - begin) / 1000000000.0;
    printf("{\"mode\":\"detect\",\"verdict\":\"%s\",\"farkas_verified\":%s,"
           "\"rows\":%llu,\"D\":%llu,\"Z\":%llu,\"B\":%llu,\"W\":%llu,"
           "\"margin\":%lld,\"rhs_diff\":%lld,\"bk_truncated\":%s,"
           "\"primary_groups\":%zu,\"formula_id_original\":\"",
           detection.kind == CF_FARKAS_DETECT_REFUTED ? "REFUTE" : "ABSTAIN",
           verified ? "true" : "false", (unsigned long long)rows,
           (unsigned long long)cited, (unsigned long long)nnz,
           (unsigned long long)bits, (unsigned long long)work, (long long)margin,
           (long long)detection.rhs_diff,
           detection.bk_truncated ? "true" : "false", detection.primary_groups);
    print_json_escaped(formula_id);
    printf("\",\"seconds\":%g,\"message\":\"", seconds);
    print_json_escaped(message);
    printf("\"}\n");
    rc = verified ? 0 : 1;
    cf_farkas_detection_free(&detection);
    cf_cnf_free(&cnf);
    free(positional);
    return rc;
  }
}
