/* cf_symmetry.c - see cf_symmetry.h. Transliteration of the
 * main.cpp file-local satsuma/dump machinery noted there. */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L /* stat declarations under -std=c17 */
#endif
#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700 /* realpath declaration under -std=c17 (glibc gates it on __USE_XOPEN_EXTENDED) */
#endif
#include "cf_symmetry.h"

#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif

#include "cf_decompress.h"
#include "cf_external.h"
#include "cf_tempfile.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <sys/stat.h>
#else
#include <sys/stat.h>
#endif

const char* cf_satsuma_helper_name(void) {
#if defined(_WIN32)
  return "satsuma.exe";
#else
  return "satsuma";
#endif
}

bool cf_resolve_satsuma(const char* explicit_path, const char* argv0, char* out,
                        size_t cap) {
  const char* name = cf_satsuma_helper_name();
  if (out == NULL || cap == 0) return false;
  out[0] = '\0';
  if (explicit_path != NULL && explicit_path[0] != '\0') {
    snprintf(out, cap, "%s", explicit_path);
    return true;
  }
  cf_resolve_helper_path("", "SYNSAT_SATSUMA", name, argv0, out, cap);
  if (out[0] != '\0') return true;
  snprintf(out, cap, "%s", name); /* bare name, for the log line only */
  return false;
}

void cf_satsuma_fix_result_init(CfSatsumaFixResult* result) {
  if (result == NULL) return;
  memset(result, 0, sizeof(*result));
  result->exit_code = -1;
}

const char* cf_satsuma_fix_why(const CfSatsumaFixResult* result) {
  if (result == NULL) return "could not start satsuma";
  if (!result->started) return "could not start satsuma";
  if (result->timed_out) return "satsuma hit its time limit";
  if (result->exit_code != 0) return "satsuma failed";
  if (!result->size_ok || result->output_size == 0) return "satsuma wrote no formula";
  return NULL;
}

bool cf_satsuma_fix_applied(const CfSatsumaFixResult* result) {
  return cf_satsuma_fix_why(result) == NULL;
}

bool cf_file_size_bytes(const char* path, uint64_t* out_size) {
  if (path == NULL || path[0] == '\0' || out_size == NULL) return false;
#if defined(_WIN32)
  {
    struct _stati64 st;
    if (_stati64(path, &st) != 0) return false;
    *out_size = (uint64_t)st.st_size;
    return true;
  }
#else
  {
    struct stat st;
    if (stat(path, &st) != 0) return false;
    *out_size = (uint64_t)st.st_size;
    return true;
  }
#endif
}

static FILE* cf_open_binary_read(const char* path) {
  FILE* file = NULL;
#if defined(_WIN32)
  if (fopen_s(&file, path, "rb") != 0) return NULL;
#else
  file = fopen(path, "rb");
#endif
  return file;
}

static FILE* cf_open_binary_write(const char* path) {
  FILE* file = NULL;
#if defined(_WIN32)
  if (fopen_s(&file, path, "wb") != 0) return NULL;
#else
  file = fopen(path, "wb");
#endif
  return file;
}

/* Exclusive pre-create (main.cpp:2823): the file stays behind (empty)
 * for satsuma's --out-file truncation to land on a file we created;
 * on loop exhaustion path_out holds the last candidate, exactly as
 * upstream leaves it. cf_create_exclusive_temp_file needs an open
 * FILE* out; close it here (the name reservation is the create). */
static void cf_precreate_satsuma_temp(const char* temp_prefix, char* path_out,
                                      size_t path_cap) {
  FILE* created = NULL;
  const char* prefix = temp_prefix != NULL ? temp_prefix : "synsat-symmetry-";
  if (path_out != NULL && path_cap > 0) path_out[0] = '\0';
  if (cf_create_exclusive_temp_file(prefix, ".cnf", path_out, path_cap, &created) &&
      created != NULL) {
    fclose(created);
  }
}

void cf_run_satsuma_fix(const char* satsuma_path, bool resolved,
                        const char* input_path, double limit_seconds,
                        const char* temp_prefix, CfSatsumaFixResult* result) {
  CfExternalRun run;
  if (result == NULL) return;
  cf_satsuma_fix_result_init(result);
  cf_precreate_satsuma_temp(temp_prefix, result->output_path,
                            sizeof(result->output_path));
  cf_external_run_init(&run);
  if (resolved && satsuma_path != NULL && satsuma_path[0] != '\0' &&
      input_path != NULL) {
    const char* argv[] = {satsuma_path, "fix", "--file", input_path, "--out-file",
                          result->output_path, NULL};
    run = cf_external_run(argv, limit_seconds);
  }
  result->started = run.started;
  result->timed_out = run.timed_out;
  result->exit_code = run.exit_code;
  result->seconds = run.seconds;
  cf_external_run_free(&run);
  result->size_ok = cf_file_size_bytes(result->output_path, &result->output_size);
  if (cf_satsuma_fix_applied(result) && result->output_size < 4096) {
    result->refuted = cf_cnf_file_has_empty_clause(result->output_path);
  }
}

bool cf_cnf_file_has_empty_clause(const char* path) {
  FILE* input = cf_open_binary_read(path);
  CfCnfFormula formula;
  int32_t declared = 0;
  int load_rc;
  bool found = false;
  size_t i;
  if (input == NULL) return false;
  cf_cnf_formula_init(&formula);
  load_rc = cf_cnf_load_dimacs(input, &formula, &declared);
  fclose(input);
  if (load_rc == CF_CNF_LOAD_OK) {
    for (i = 0; i < formula.len; i++) {
      if (formula.clauses[i].len == 0) {
        found = true;
        break;
      }
    }
  }
  cf_cnf_formula_free(&formula);
  return found;
}

bool cf_cnf_formula_id_from_file(const char* path, int32_t* declared_out,
                                 char out_hex[65]) {
  FILE* input = cf_open_binary_read(path);
  CfCnfFormula formula;
  int32_t declared = 0;
  int load_rc;
  bool ok = false;
  if (out_hex != NULL) out_hex[0] = '\0';
  if (input == NULL || out_hex == NULL) return false;
  cf_cnf_formula_init(&formula);
  load_rc = cf_cnf_load_dimacs(input, &formula, &declared);
  fclose(input);
  if (load_rc == CF_CNF_LOAD_OK) {
    cf_cnf_formula_id_hex(&formula, declared, out_hex);
    if (declared_out != NULL) *declared_out = declared;
    ok = true;
  }
  cf_cnf_formula_free(&formula);
  return ok;
}

bool cf_cnf_file_counts(const char* path, uint32_t* vars_out, uint32_t* clauses_out) {
  CfCnfInput input;
  CfCnfFormula formula;
  char error[256];
  int32_t declared = 0;
  int load_rc;
  bool ok = false;
  if (vars_out != NULL) *vars_out = 0;
  if (clauses_out != NULL) *clauses_out = 0;
  if (path == NULL || path[0] == '\0') return false;
  memset(&input, 0, sizeof(input));
  error[0] = '\0';
  if (!cf_open_cnf_input(path, &input, error, sizeof(error))) return false;
  cf_cnf_formula_init(&formula);
  load_rc = cf_cnf_load_dimacs(input.file, &formula, &declared);
  cf_close_cnf_input(&input);
  if (load_rc == CF_CNF_LOAD_OK) {
    if (vars_out != NULL) *vars_out = (uint32_t)declared;
    if (clauses_out != NULL) *clauses_out = (uint32_t)formula.len;
    ok = true;
  }
  cf_cnf_formula_free(&formula);
  return ok;
}

int cf_symmetry_project_model(const CfCnfFormula* original, const int32_t* model,
                              size_t model_len, CfIntVec* assignment_out,
                              int32_t* used_out) {
  int32_t used;
  size_t i;
  if (original == NULL || assignment_out == NULL) return -1;
  used = cf_cnf_max_variable(original);
  if (model != NULL) {
    for (i = 0; i < model_len; i++) {
      int32_t lit = model[i];
      int32_t var = lit == INT32_MIN ? INT32_MAX : (lit < 0 ? -lit : lit);
      if (var > used) used = var;
    }
  }
  if (used_out != NULL) *used_out = used;
  return cf_cnf_project_model(original, model, model_len, used, assignment_out);
}

/* ---- dump helpers ---- */

static void cf_dump_set_error(char* err, size_t err_cap, const char* text) {
  if (err != NULL && err_cap > 0) snprintf(err, err_cap, "%s", text);
}

static void cf_dump_set_error_path(char* err, size_t err_cap, const char* prefix,
                                   const char* path) {
  if (err != NULL && err_cap > 0) snprintf(err, err_cap, "%s%s", prefix, path);
}

/* device+inode identity (std::filesystem::equivalent on the platforms
 * cf_tempfile already targets); both paths must stat successfully.
 * Windows uses GetFileInformationByHandle (volume serial + file
 * index): the CRT _stat st_ino is 0 for every file, which would
 * falsely equate any two existing paths. */
static bool cf_paths_same_file_stat(const char* a, const char* b) {
#if defined(_WIN32)
  HANDLE ha;
  HANDLE hb;
  BY_HANDLE_FILE_INFORMATION ia;
  BY_HANDLE_FILE_INFORMATION ib;
  bool same;
  ha = CreateFileA(a, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  if (ha == INVALID_HANDLE_VALUE) return false;
  hb = CreateFileA(b, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  if (hb == INVALID_HANDLE_VALUE) {
    CloseHandle(ha);
    return false;
  }
  if (GetFileInformationByHandle(ha, &ia) == FALSE ||
      GetFileInformationByHandle(hb, &ib) == FALSE) {
    CloseHandle(ha);
    CloseHandle(hb);
    return false;
  }
  same = ia.dwVolumeSerialNumber == ib.dwVolumeSerialNumber &&
         ia.nFileIndexHigh == ib.nFileIndexHigh &&
         ia.nFileIndexLow == ib.nFileIndexLow;
  CloseHandle(ha);
  CloseHandle(hb);
  return same;
#else
  struct stat sta;
  struct stat stb;
  if (stat(a, &sta) != 0 || stat(b, &stb) != 0) return false;
  return sta.st_dev == stb.st_dev && sta.st_ino == stb.st_ino;
#endif
}

/* canonical-path equality fallback (absolute, symlink-resolved where
 * the platform offers it cheaply). False when either side cannot be
 * canonicalized. */
static bool cf_paths_same_canonical(const char* a, const char* b) {
#if defined(_WIN32)
  char ra[8192];
  char rb[8192];
  if (_fullpath(ra, a, sizeof(ra)) == NULL || _fullpath(rb, b, sizeof(rb)) == NULL)
    return false;
  return _stricmp(ra, rb) == 0;
#else
  char* ra = realpath(a, NULL);
  char* rb = realpath(b, NULL);
  bool same;
  if (ra == NULL || rb == NULL) {
    free(ra);
    free(rb);
    return false;
  }
  same = strcmp(ra, rb) == 0;
  free(ra);
  free(rb);
  return same;
#endif
}

int cf_dump_guard_overwrite(const char* input_path, const char* dump_path, char* err,
                            size_t err_cap) {
  uint64_t size_a = 0, size_b = 0;
  if (dump_path == NULL || dump_path[0] == '\0' || input_path == NULL ||
      input_path[0] == '\0')
    return CF_DUMP_OK;
  if (!cf_file_size_bytes(dump_path, &size_b) ||
      !cf_file_size_bytes(input_path, &size_a))
    return CF_DUMP_OK; /* upstream: both must exist for equivalent() */
  if (cf_paths_same_file_stat(dump_path, input_path) ||
      cf_paths_same_canonical(dump_path, input_path)) {
    cf_dump_set_error(err, err_cap, "dump_transformed_cnf would overwrite the input CNF");
    return CF_DUMP_GUARD;
  }
  return CF_DUMP_OK;
}

bool cf_write_dimacs_formula(FILE* out, int32_t vars_count, const CfCnfFormula* clauses) {
  size_t i;
  if (out == NULL || clauses == NULL) return false;
  if (fprintf(out, "p cnf %" PRId32 " %zu\n", vars_count, clauses->len) < 0) return false;
  for (i = 0; i < clauses->len; i++) {
    size_t j;
    for (j = 0; j < clauses->clauses[i].len; j++) {
      if (fprintf(out, "%" PRId32 " ", clauses->clauses[i].data[j]) < 0) return false;
    }
    if (fprintf(out, "0\n") < 0) return false;
  }
  return !ferror(out);
}

int cf_dump_transformed_clauses(const char* dump_path, const char* input_path,
                                const CfCnfFormula* clauses, int32_t vars_count,
                                char* err, size_t err_cap) {
  int guard = cf_dump_guard_overwrite(input_path, dump_path, err, err_cap);
  FILE* out;
  bool wrote;
  int close_rc;
  if (guard != CF_DUMP_OK) return guard;
  out = cf_open_binary_write(dump_path);
  if (out == NULL) {
    cf_dump_set_error_path(err, err_cap, "cannot open dump_transformed_cnf output: ",
                           dump_path);
    return CF_DUMP_OPEN;
  }
  wrote = cf_write_dimacs_formula(out, vars_count, clauses);
  close_rc = fclose(out);
  if (!wrote || close_rc != 0) {
    cf_dump_set_error_path(err, err_cap, "cannot finish dump_transformed_cnf output: ",
                           dump_path);
    return CF_DUMP_FINISH;
  }
  return CF_DUMP_OK;
}

int cf_dump_transformed_file(const char* dump_path, const char* input_path,
                             const char* source_path, char* err, size_t err_cap) {
  int guard = cf_dump_guard_overwrite(input_path, dump_path, err, err_cap);
  FILE* in;
  FILE* out;
  bool ok = true;
  int close_in;
  int close_out;
  char buffer[65536];
  size_t n;
  if (guard != CF_DUMP_OK) return guard;
  in = cf_open_binary_read(source_path);
  if (in == NULL) {
    cf_dump_set_error_path(err, err_cap, "cannot read transformed CNF: ", source_path);
    return CF_DUMP_READ;
  }
  out = cf_open_binary_write(dump_path);
  if (out == NULL) {
    fclose(in);
    cf_dump_set_error_path(err, err_cap, "cannot open dump_transformed_cnf output: ",
                           dump_path);
    return CF_DUMP_OPEN;
  }
  while ((n = fread(buffer, 1, sizeof(buffer), in)) > 0) {
    if (fwrite(buffer, 1, n, out) != n) {
      ok = false;
      break;
    }
  }
  if (ferror(in)) ok = false;
  close_out = fclose(out);
  close_in = fclose(in);
  if (!ok || close_out != 0 || close_in != 0) {
    cf_dump_set_error_path(err, err_cap, "cannot finish dump_transformed_cnf output: ",
                           dump_path);
    return CF_DUMP_FINISH;
  }
  return CF_DUMP_OK;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
