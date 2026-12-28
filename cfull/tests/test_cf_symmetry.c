/* test_cf_symmetry.c - Phase 10b cf_symmetry tests: helper
 * resolution (explicit > beside-exe > env > PATH), satsuma fix runs
 * against the portable fake helper child (cf_fake_helper_child.c,
 * mode via CF_FAKE_SATSUMA_MODE) covering applied/refuted/failed/
 * empty/timeout/missing shapes, the shared --dump-transformed-cnf
 * helpers (clauses byte format, verbatim file copy, overwrite
 * guard, open/read failures), and the symmetry model projection. */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cf_symmetry.h"

#if defined(_WIN32)
#include <windows.h>
#include <io.h>
#else
#include <unistd.h>
#endif

static int g_checks = 0;
static int g_fails = 0;
#define CHECK(cond, ...)                                       \
  do {                                                         \
    g_checks++;                                                \
    if (!(cond)) {                                             \
      g_fails++;                                               \
      printf("FAIL %s:%d: ", __FILE__, __LINE__);              \
      printf(__VA_ARGS__);                                     \
      printf("\n");                                            \
    }                                                          \
  } while (0)

static char g_fake[4096];

static bool cf_file_exists_test(const char* path) {
  if (path == NULL || path[0] == '\0') return false;
#if defined(_WIN32)
  return _access(path, 0) == 0;
#else
  return access(path, F_OK) == 0;
#endif
}

static FILE* cf_open_test(const char* path, const char* mode) {
#if defined(_WIN32)
  FILE* file = NULL;
  return fopen_s(&file, path, mode) == 0 ? file : NULL;
#else
  return fopen(path, mode);
#endif
}

static bool cf_write_text(const char* path, const char* text) {
  FILE* file = cf_open_test(path, "wb");
  if (file == NULL) return false;
  fputs(text, file);
  return fclose(file) == 0;
}

/* Whole-file read into a caller buffer (NUL-terminated). */
static bool cf_read_text(const char* path, char* buf, size_t cap, size_t* out_len) {
  FILE* file = cf_open_test(path, "rb");
  size_t n;
  if (file == NULL) return false;
  n = fread(buf, 1, cap - 1, file);
  fclose(file);
  buf[n] = '\0';
  if (out_len != NULL) *out_len = n;
  return true;
}

static char* cf_dup_env_value(const char* name) {
  const char* value = getenv(name);
  char* copy;
  size_t len;
  if (value == NULL) return NULL;
  len = strlen(value) + 1;
  copy = (char*)malloc(len);
  if (copy != NULL) memcpy(copy, value, len);
  return copy;
}

static void cf_set_env_test(const char* name, const char* value) {
#if defined(_WIN32)
  _putenv_s(name, value != NULL ? value : "");
#else
  if (value != NULL) {
    setenv(name, value, 1);
  } else {
    unsetenv(name);
  }
#endif
}

static void cf_restore_env_test(const char* name, char* saved) {
  cf_set_env_test(name, saved);
  free(saved);
}

/* Beside-this-executable helper path (mirrors the documented
 * resolution order so env/missing cases stay deterministic even on
 * a machine with a packaged helper). Empty when absent. */
static void cf_beside_path(const char* helper_name, const char* argv0, char* out,
                           size_t cap) {
  out[0] = '\0';
#if defined(_WIN32)
  {
    char module_path[MAX_PATH];
    DWORD length = GetModuleFileNameA(NULL, module_path, (DWORD)sizeof(module_path));
    if (length > 0 && length < (DWORD)sizeof(module_path)) {
      char* sep = strrchr(module_path, '\\');
      if (sep != NULL) {
        *sep = '\0';
        snprintf(out, cap, "%s\\%s", module_path, helper_name);
      }
    }
  }
  (void)argv0;
#else
  if (argv0 != NULL) {
    const char* sep = strrchr(argv0, '/');
    if (sep != NULL && sep != argv0) {
      size_t dir_len = (size_t)(sep - argv0);
      if (dir_len + 1 + strlen(helper_name) < cap) {
        memcpy(out, argv0, dir_len);
        out[dir_len] = '/';
        strcpy(out + dir_len + 1, helper_name);
      }
    }
  }
#endif
  if (!cf_file_exists_test(out)) out[0] = '\0';
}

static void cf_resolve_fake_path(const char* argv0) {
  g_fake[0] = '\0';
#ifdef CF_FAKE_HELPER_EXE
  snprintf(g_fake, sizeof(g_fake), "%s", CF_FAKE_HELPER_EXE);
  if (cf_file_exists_test(g_fake)) return;
#endif
  cf_beside_path(
#if defined(_WIN32)
      "cf_fake_helper_child.exe",
#else
      "cf_fake_helper_child",
#endif
      argv0, g_fake, sizeof(g_fake));
  if (g_fake[0] != '\0') return;
#if defined(_WIN32)
  snprintf(g_fake, sizeof(g_fake), ".\\cf_fake_helper_child.exe");
#else
  snprintf(g_fake, sizeof(g_fake), "./cf_fake_helper_child");
#endif
}

static void cf_test_resolve(const char* argv0) {
  const char* env_name = "SYNSAT_SATSUMA";
  const char* helper = cf_satsuma_helper_name();
  char* saved_env = cf_dup_env_value(env_name);
  char* saved_path = cf_dup_env_value("PATH");
  char out[1024];
  char beside[1024];
  bool resolved;
#if defined(_WIN32)
  CHECK(strcmp(helper, "satsuma.exe") == 0, "helper name win (%s)", helper);
#else
  CHECK(strcmp(helper, "satsuma") == 0, "helper name posix (%s)", helper);
#endif
  cf_beside_path(helper, argv0, beside, sizeof(beside));

  /* explicit wins as given, even when nonexistent */
  cf_set_env_test(env_name, "/env/bogus");
  resolved = cf_resolve_satsuma("/explicit/bogus-satsuma", argv0, out, sizeof(out));
  CHECK(resolved, "explicit resolved");
  CHECK(strcmp(out, "/explicit/bogus-satsuma") == 0, "explicit as given (%s)", out);

  /* env next (beside-exe beats env when a packaged helper sits there) */
  cf_set_env_test(env_name, "/env/bogus-satsuma");
  cf_set_env_test("PATH", "/nonexistent_dir_xyz");
  resolved = cf_resolve_satsuma("", argv0, out, sizeof(out));
  CHECK(resolved, "env/beside resolved");
  if (beside[0] != '\0') {
    CHECK(strcmp(out, beside) == 0, "beside beats env (%s want %s)", out, beside);
  } else {
    CHECK(strcmp(out, "/env/bogus-satsuma") == 0, "env as given (%s)", out);
  }

  /* nothing anywhere: unresolved + bare name for the log line */
  cf_set_env_test(env_name, NULL);
  cf_set_env_test("PATH", "");
  resolved = cf_resolve_satsuma(NULL, argv0, out, sizeof(out));
  if (beside[0] != '\0') {
    CHECK(resolved && strcmp(out, beside) == 0, "missing falls back to beside (%s)",
          out);
  } else {
    CHECK(!resolved, "missing unresolved");
    CHECK(strcmp(out, helper) == 0, "missing log name (%s)", out);
  }

  cf_restore_env_test(env_name, saved_env);
  cf_restore_env_test("PATH", saved_path);
}

static void cf_run_fake_case(const char* mode, double limit, bool resolved,
                             const char* satsuma_path, const char* input_path,
                             CfSatsumaFixResult* result) {
  cf_set_env_test("CF_FAKE_SATSUMA_MODE", mode);
  cf_run_satsuma_fix(satsuma_path, resolved, input_path, limit, "synsat-symmetry-",
                     result);
  cf_set_env_test("CF_FAKE_SATSUMA_MODE", NULL);
}

static void cf_cleanup_fix(CfSatsumaFixResult* result) {
  if (result->output_path[0] != '\0') remove(result->output_path);
}

static void cf_test_fix_runs(void) {
  const char* input_path = "cf_sym_test_input.cnf";
  const char* input_text = "p cnf 2 2\n1 2 0\n-1 0\n";
  CfSatsumaFixResult result;
  char buf[8192];
  size_t len = 0;

  CHECK(cf_write_text(input_path, input_text), "write symmetry test input");
  CHECK(cf_file_exists_test(g_fake), "fake helper found at %s", g_fake);
  if (!cf_file_exists_test(g_fake)) {
    remove(input_path);
    return;
  }

  /* identity: applied, output is the input verbatim, not refuted */
  cf_run_fake_case("identity", 10, true, g_fake, input_path, &result);
  CHECK(cf_satsuma_fix_applied(&result), "identity applied");
  CHECK(cf_satsuma_fix_why(&result) == NULL, "identity why NULL");
  CHECK(result.started && !result.timed_out && result.exit_code == 0,
        "identity run shape");
  CHECK(!result.refuted, "identity not refuted");
  CHECK(cf_read_text(result.output_path, buf, sizeof(buf), &len) &&
            len == strlen(input_text) && memcmp(buf, input_text, len) == 0,
        "identity output verbatim");
  cf_cleanup_fix(&result);

  /* refute: applied + refuted (lone empty clause under 4096 bytes) */
  cf_run_fake_case("refute", 10, true, g_fake, input_path, &result);
  CHECK(cf_satsuma_fix_applied(&result), "refute applied");
  CHECK(result.refuted, "refute detected");
  CHECK(cf_cnf_file_has_empty_clause(result.output_path), "refute file empty clause");
  cf_cleanup_fix(&result);

  /* apply_sat: applied with the canned rewrite */
  cf_run_fake_case("apply_sat", 10, true, g_fake, input_path, &result);
  CHECK(cf_satsuma_fix_applied(&result) && !result.refuted, "apply_sat applied");
  CHECK(cf_read_text(result.output_path, buf, sizeof(buf), &len) &&
            strcmp(buf, "p cnf 2 3\n1 2 0\n-1 0\n2 0\n") == 0,
        "apply_sat output exact");
  cf_cleanup_fix(&result);

  /* fail: exit 3 -> "satsuma failed" */
  cf_run_fake_case("fail", 10, true, g_fake, input_path, &result);
  CHECK(!cf_satsuma_fix_applied(&result), "fail not applied");
  CHECK(result.started && result.exit_code == 3, "fail exit 3 (got %d)",
        result.exit_code);
  CHECK(strcmp(cf_satsuma_fix_why(&result), "satsuma failed") == 0, "fail why");
  cf_cleanup_fix(&result);

  /* empty_ok: exit 0, no bytes -> "satsuma wrote no formula" */
  cf_run_fake_case("empty_ok", 10, true, g_fake, input_path, &result);
  CHECK(strcmp(cf_satsuma_fix_why(&result), "satsuma wrote no formula") == 0,
        "empty why");
  cf_cleanup_fix(&result);

  /* garbage: applied (bytes exist), but no empty-clause refutation */
  cf_run_fake_case("garbage", 10, true, g_fake, input_path, &result);
  CHECK(cf_satsuma_fix_applied(&result), "garbage applied");
  CHECK(!result.refuted, "garbage not refuted");
  CHECK(!cf_cnf_file_has_empty_clause(result.output_path), "garbage probe false");
  cf_cleanup_fix(&result);

  /* sleep with a 0.5s limit -> killed at the limit */
  cf_run_fake_case("sleep", 0.5, true, g_fake, input_path, &result);
  CHECK(result.started && result.timed_out && result.exit_code == -1,
        "sleep timeout shape");
  CHECK(strcmp(cf_satsuma_fix_why(&result), "satsuma hit its time limit") == 0,
        "sleep why");
  CHECK(result.seconds >= 0.4 && result.seconds < 5.0, "sleep prompt (%g)",
        result.seconds);
  cf_cleanup_fix(&result);

  /* unresolved: no process started, zero seconds */
  cf_run_fake_case("identity", 10, false, "satsuma", input_path, &result);
  CHECK(!result.started && result.seconds == 0.0, "unresolved not started");
  CHECK(strcmp(cf_satsuma_fix_why(&result), "could not start satsuma") == 0,
        "unresolved why");
  cf_cleanup_fix(&result);

  /* explicit missing helper path: resolved=true but cannot start */
  cf_run_fake_case("identity", 10, true, "/definitely/missing/satsuma_xyz_12345",
                   input_path, &result);
  CHECK(!result.started, "missing helper not started");
  CHECK(strcmp(cf_satsuma_fix_why(&result), "could not start satsuma") == 0,
        "missing why");
  cf_cleanup_fix(&result);

  remove(input_path);
}

static void cf_test_dump(void) {
  const char* input_path = "cf_sym_dump_input.cnf";
  const char* dump_path = "cf_sym_dump_out.cnf";
  const char* src_path = "cf_sym_dump_src.cnf";
  CfCnfFormula formula;
  char err[9000];
  char buf[8192];
  size_t len = 0;
  int rc;
  static const int32_t c0[] = {6, 1};
  static const int32_t c1[] = {6, 2};
  static const int32_t c2[] = {-6, 3};
  static const int32_t c3[] = {-6, 4};
  static const int32_t c4[] = {-6, 5};

  CHECK(cf_write_text(input_path, "p cnf 5 6\n1 3 0\n"), "write dump input");
  cf_cnf_formula_init(&formula);
  CHECK(cf_cnf_formula_push(&formula, c0, 2), "push c0");
  CHECK(cf_cnf_formula_push(&formula, c1, 2), "push c1");
  CHECK(cf_cnf_formula_push(&formula, c2, 2), "push c2");
  CHECK(cf_cnf_formula_push(&formula, c3, 2), "push c3");
  CHECK(cf_cnf_formula_push(&formula, c4, 2), "push c4");

  /* clauses dump: byte-exact upstream DIMACS rendering */
  remove(dump_path);
  rc = cf_dump_transformed_clauses(dump_path, input_path, &formula, 6, err,
                                   sizeof(err));
  CHECK(rc == CF_DUMP_OK, "clauses dump ok (rc=%d err=%s)", rc, err);
  CHECK(cf_read_text(dump_path, buf, sizeof(buf), &len) &&
            strcmp(buf, "p cnf 6 5\n6 1 0\n6 2 0\n-6 3 0\n-6 4 0\n-6 5 0\n") == 0,
        "clauses dump bytes exact (got [%s])", buf);
  remove(dump_path);

  /* overwrite guard: same file (also via a ./ spelling) */
  err[0] = '\0';
  rc = cf_dump_transformed_clauses(input_path, input_path, &formula, 6, err,
                                   sizeof(err));
  CHECK(rc == CF_DUMP_GUARD, "guard same path rc=%d", rc);
  CHECK(strcmp(err, "dump_transformed_cnf would overwrite the input CNF") == 0,
        "guard message (%s)", err);
#if defined(_WIN32)
  {
    char dotted[8192];
    snprintf(dotted, sizeof(dotted), ".\\%s", input_path);
    rc = cf_dump_transformed_clauses(dotted, input_path, &formula, 6, err,
                                     sizeof(err));
    CHECK(rc == CF_DUMP_GUARD, "guard dotted spelling rc=%d", rc);
  }
#else
  {
    char dotted[8192];
    snprintf(dotted, sizeof(dotted), "./%s", input_path);
    rc = cf_dump_transformed_clauses(dotted, input_path, &formula, 6, err,
                                     sizeof(err));
    CHECK(rc == CF_DUMP_GUARD, "guard dotted spelling rc=%d", rc);
  }
#endif

  /* open failure: parent directory does not exist */
  err[0] = '\0';
  rc = cf_dump_transformed_clauses("cf_sym_no_such_dir_xyz/out.cnf", input_path,
                                   &formula, 6, err, sizeof(err));
  CHECK(rc == CF_DUMP_OPEN, "open fail rc=%d", rc);
  CHECK(strncmp(err, "cannot open dump_transformed_cnf output: ", 41) == 0,
        "open fail message (%s)", err);

  /* file copy: verbatim bytes */
  CHECK(cf_write_text(src_path, "p cnf 1 1\n0\n"), "write dump source");
  remove(dump_path);
  rc = cf_dump_transformed_file(dump_path, input_path, src_path, err, sizeof(err));
  CHECK(rc == CF_DUMP_OK, "file dump ok (rc=%d)", rc);
  CHECK(cf_read_text(dump_path, buf, sizeof(buf), &len) &&
            strcmp(buf, "p cnf 1 1\n0\n") == 0,
        "file dump verbatim");
  remove(dump_path);

  /* file copy read failure */
  err[0] = '\0';
  rc = cf_dump_transformed_file(dump_path, input_path, "cf_sym_missing_src_xyz.cnf",
                                err, sizeof(err));
  CHECK(rc == CF_DUMP_READ, "read fail rc=%d", rc);
  CHECK(strncmp(err, "cannot read transformed CNF: ", 29) == 0,
        "read fail message (%s)", err);

  cf_cnf_formula_free(&formula);
  remove(input_path);
  remove(src_path);
}

static void cf_test_projection_and_counts(void) {
  const char* input_path = "cf_sym_proj_input.cnf";
  CfCnfFormula original;
  CfIntVec assignment;
  int32_t used = 0;
  int projected;
  static const int32_t a0[] = {1, 2};
  static const int32_t a1[] = {-1};
  static const int32_t good_model[] = {-1, 2};
  static const int32_t bad_model[] = {1, -2};
  static const int32_t stray_model[] = {7};
  uint32_t vars = 0, clauses = 0;

  cf_cnf_formula_init(&original);
  memset(&assignment, 0, sizeof(assignment));
  CHECK(cf_cnf_formula_push(&original, a0, 2), "push a0");
  CHECK(cf_cnf_formula_push(&original, a1, 1), "push a1");

  projected = cf_symmetry_project_model(&original, good_model, 2, &assignment, &used);
  CHECK(projected == 1 && used == 2, "good model projects (used=%d)", used);
  CHECK(assignment.len == 2 && assignment.data[0] == -1 && assignment.data[1] == 2,
        "good assignment indexed");

  projected = cf_symmetry_project_model(&original, bad_model, 2, &assignment, &used);
  CHECK(projected == 0, "bad model rejected");

  /* a stray high variable widens `used` but cannot satisfy clauses */
  projected = cf_symmetry_project_model(&original, stray_model, 1, &assignment, &used);
  CHECK(projected == 0 && used == 7, "stray var widens used (%d)", used);
  CHECK(assignment.len == 7 && assignment.data[6] == 7, "stray assignment indexed");

  CfIntVec_free(&assignment);
  cf_cnf_formula_free(&original);

  CHECK(cf_write_text(input_path, "p cnf 2 2\n1 2 0\n-1 0\n"), "write counts input");
  CHECK(cf_cnf_file_counts(input_path, &vars, &clauses) && vars == 2 && clauses == 2,
        "counts (%u/%u)", vars, clauses);
  vars = 99;
  clauses = 99;
  CHECK(!cf_cnf_file_counts("cf_sym_missing_counts_xyz.cnf", &vars, &clauses) &&
            vars == 0 && clauses == 0,
        "counts missing -> false/zero");
  CHECK(!cf_cnf_file_has_empty_clause(input_path), "no empty clause in sat input");
  CHECK(cf_cnf_file_has_empty_clause(input_path) == false, "probe repeat");
  remove(input_path);
}

int main(int argc, char** argv) {
  cf_resolve_fake_path(argc > 0 ? argv[0] : NULL);
  cf_test_resolve(argc > 0 ? argv[0] : NULL);
  cf_test_fix_runs();
  cf_test_dump();
  cf_test_projection_and_counts();
  printf("test_cf_symmetry: fake=%s (%d checks, %d failures)\n", g_fake, g_checks,
         g_fails);
  return g_fails == 0 ? 0 : 1;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
