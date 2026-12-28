/* test_cf_kissat_wrapper.c - Phase 10b cf_kissat_wrapper tests:
 * helper resolution, slice-env parsing (budgets + GF(2) proof kill
 * switch), the strict kissat -q output parser battery (mirroring
 * parse_kissat_wrapper_output in cdcl/main.cpp), the dense-model
 * clause check, the capture-cap formula, and fake-helper capture
 * runs through cf_external. */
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

#include "cf_external.h"
#include "cf_kissat_wrapper.h"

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
  const char* env_name = "SYNSAT_KISSAT";
  const char* helper = cf_kissat_helper_name();
  char* saved_env = cf_dup_env_value(env_name);
  char* saved_path = cf_dup_env_value("PATH");
  char out[1024];
  char beside[1024];
  bool resolved;
#if defined(_WIN32)
  CHECK(strcmp(helper, "kissat.exe") == 0, "helper name win (%s)", helper);
#else
  CHECK(strcmp(helper, "kissat") == 0, "helper name posix (%s)", helper);
#endif
  cf_beside_path(helper, argv0, beside, sizeof(beside));

  cf_set_env_test(env_name, "/env/bogus");
  resolved = cf_resolve_kissat("/explicit/bogus-kissat", argv0, out, sizeof(out));
  CHECK(resolved && strcmp(out, "/explicit/bogus-kissat") == 0,
        "explicit as given (%s)", out);

  cf_set_env_test(env_name, "/env/bogus-kissat");
  cf_set_env_test("PATH", "/nonexistent_dir_xyz");
  resolved = cf_resolve_kissat("", argv0, out, sizeof(out));
  CHECK(resolved, "env/beside resolved");
  if (beside[0] != '\0') {
    CHECK(strcmp(out, beside) == 0, "beside beats env (%s want %s)", out, beside);
  } else {
    CHECK(strcmp(out, "/env/bogus-kissat") == 0, "env as given (%s)", out);
  }

  cf_set_env_test(env_name, NULL);
  cf_set_env_test("PATH", "");
  resolved = cf_resolve_kissat(NULL, argv0, out, sizeof(out));
  if (beside[0] != '\0') {
    CHECK(resolved && strcmp(out, beside) == 0, "missing falls back to beside (%s)",
          out);
  } else {
    CHECK(!resolved && strcmp(out, helper) == 0, "missing unresolved + log name (%s)",
          out);
  }

  cf_restore_env_test(env_name, saved_env);
  cf_restore_env_test("PATH", saved_path);
}

static void cf_test_slice_env(void) {
  static const char* const names[] = {"SYNSAT_KWRAP_GF2_S", "SYNSAT_KWRAP_SATSUMA_S",
                                      "SYNSAT_KWRAP_FEATURE_S",
                                      "SYNSAT_KWRAP_GF2_PROOF"};
  char* saved[4];
  double value = 0;
  bool proof = false;
  int i;
  for (i = 0; i < 4; i++) saved[i] = cf_dup_env_value(names[i]);

  /* unset (empty on Windows) -> fallback */
  cf_set_env_test("SYNSAT_KWRAP_GF2_S", NULL);
  CHECK(cf_kwrap_parse_slice_env("SYNSAT_KWRAP_GF2_S", 1.0, &value) && value == 1.0,
        "gf2 unset fallback (%g)", value);
  cf_set_env_test("SYNSAT_KWRAP_GF2_S", "");
  CHECK(cf_kwrap_parse_slice_env("SYNSAT_KWRAP_GF2_S", 1.0, &value) && value == 1.0,
        "gf2 empty fallback");
  cf_set_env_test("SYNSAT_KWRAP_GF2_S", "0");
  CHECK(cf_kwrap_parse_slice_env("SYNSAT_KWRAP_GF2_S", 1.0, &value) && value == 0.0,
        "gf2 zero disables");
  cf_set_env_test("SYNSAT_KWRAP_GF2_S", "2.5");
  CHECK(cf_kwrap_parse_slice_env("SYNSAT_KWRAP_GF2_S", 1.0, &value) && value == 2.5,
        "gf2 2.5 (%g)", value);
  cf_set_env_test("SYNSAT_KWRAP_GF2_S", "banana");
  CHECK(!cf_kwrap_parse_slice_env("SYNSAT_KWRAP_GF2_S", 1.0, &value), "gf2 banana");
  cf_set_env_test("SYNSAT_KWRAP_GF2_S", "-1");
  CHECK(!cf_kwrap_parse_slice_env("SYNSAT_KWRAP_GF2_S", 1.0, &value), "gf2 negative");
  cf_set_env_test("SYNSAT_KWRAP_GF2_S", "1x");
  CHECK(!cf_kwrap_parse_slice_env("SYNSAT_KWRAP_GF2_S", 1.0, &value), "gf2 trailing");
  cf_set_env_test("SYNSAT_KWRAP_GF2_S", "inf");
  CHECK(!cf_kwrap_parse_slice_env("SYNSAT_KWRAP_GF2_S", 1.0, &value), "gf2 inf");
  cf_set_env_test("SYNSAT_KWRAP_SATSUMA_S", "0.25");
  CHECK(cf_kwrap_parse_slice_env("SYNSAT_KWRAP_SATSUMA_S", 0.5, &value) &&
            value == 0.25,
        "satsuma slice 0.25");

  cf_set_env_test("SYNSAT_KWRAP_GF2_PROOF", NULL);
  CHECK(cf_kwrap_parse_gf2_proof_env(&proof) && proof, "gf2_proof unset on");
  cf_set_env_test("SYNSAT_KWRAP_GF2_PROOF", "");
  CHECK(cf_kwrap_parse_gf2_proof_env(&proof) && proof, "gf2_proof empty on");
  cf_set_env_test("SYNSAT_KWRAP_GF2_PROOF", "1");
  CHECK(cf_kwrap_parse_gf2_proof_env(&proof) && proof, "gf2_proof 1 on");
  cf_set_env_test("SYNSAT_KWRAP_GF2_PROOF", "0");
  CHECK(cf_kwrap_parse_gf2_proof_env(&proof) && !proof, "gf2_proof 0 off");
  cf_set_env_test("SYNSAT_KWRAP_GF2_PROOF", "banana");
  CHECK(!cf_kwrap_parse_gf2_proof_env(&proof), "gf2_proof banana refused");
  cf_set_env_test("SYNSAT_KWRAP_GF2_PROOF", "2");
  CHECK(!cf_kwrap_parse_gf2_proof_env(&proof), "gf2_proof 2 refused");

  for (i = 0; i < 4; i++) cf_restore_env_test(names[i], saved[i]);
}

static void cf_test_capture_cap(void) {
  CHECK(cf_kwrap_kissat_capture_cap(0) == (size_t)8 * 1024 * 1024, "cap vars=0");
  CHECK(cf_kwrap_kissat_capture_cap(-3) == (size_t)8 * 1024 * 1024, "cap negative");
  CHECK(cf_kwrap_kissat_capture_cap(100) == (size_t)8 * 1024 * 1024 + 1600,
        "cap vars=100");
  CHECK(cf_kwrap_kissat_capture_cap(1 << 24) == (size_t)256 * 1024 * 1024,
        "cap vars=1<<24 saturates");
  CHECK(cf_kwrap_kissat_capture_cap((1 << 24) + 1) == (size_t)8 * 1024 * 1024,
        "cap above dense bound is base only");
}

static void cf_expect_parse(const char* label, const char* text, int32_t variables,
                            bool expect_ok, int expect_status,
                            const int32_t* expect_model, size_t expect_model_len) {
  CfIntVec model;
  int status = -99;
  bool ok;
  size_t i;
  memset(&model, 0, sizeof(model));
  ok = cf_parse_kissat_wrapper_output(text, strlen(text), variables, &status, &model);
  CHECK(ok == expect_ok, "%s: ok=%d want %d", label, ok ? 1 : 0, expect_ok ? 1 : 0);
  if (ok && expect_ok) {
    CHECK(status == expect_status, "%s: status %d want %d", label, status,
          expect_status);
    CHECK(model.len == expect_model_len, "%s: model len %zu want %zu", label,
          model.len, expect_model_len);
    if (expect_model != NULL && model.len == expect_model_len) {
      for (i = 0; i < expect_model_len; i++) {
        CHECK(model.data[i] == expect_model[i], "%s: model[%zu]=%d want %d", label, i,
              model.data[i], expect_model[i]);
      }
    }
  }
  if (!ok) CHECK(model.len == 0, "%s: failed parse leaves empty model", label);
  CfIntVec_free(&model);
}

static void cf_test_parse_battery(void) {
  static const int32_t model_m1_p2[] = {-1, 2};
  cf_expect_parse("sat simple", "s SATISFIABLE\nv -1 2 0\n", 2, true, 10, model_m1_p2,
                  2);
  cf_expect_parse("sat multiline", "c comment\ns SATISFIABLE\nv -1\nv 2 0\n", 2, true,
                  10, model_m1_p2, 2);
  cf_expect_parse("sat blanks", "s SATISFIABLE\n\nv -1 2 0\n\n", 2, true, 10,
                  model_m1_p2, 2);
  cf_expect_parse("sat v before s", "v -1 2 0\ns SATISFIABLE\n", 2, true, 10,
                  model_m1_p2, 2);
  cf_expect_parse("sat dup same lit", "s SATISFIABLE\nv -1 -1 2 0\n", 2, true, 10,
                  model_m1_p2, 2);
  cf_expect_parse("sat signed zero term", "s SATISFIABLE\nv -1 2 -0\n", 2, true, 10,
                  model_m1_p2, 2);
  cf_expect_parse("sat crlf", "s SATISFIABLE\r\nv -1 2 0\r\n", 2, true, 10, model_m1_p2,
                  2);
  cf_expect_parse("unsat", "s UNSATISFIABLE\n", 2, true, 20, NULL, 0);
  cf_expect_parse("unknown", "s UNKNOWN\n", 2, true, 0, NULL, 0);
  cf_expect_parse("unknown no newline", "s UNKNOWN", 2, true, 0, NULL, 0);
  cf_expect_parse("vars0 sat", "s SATISFIABLE\nv 0\n", 0, true, 10, NULL, 0);
  cf_expect_parse("empty", "", 2, false, 0, NULL, 0);
  cf_expect_parse("model only", "v -1 2 0\n", 2, false, 0, NULL, 0);
  cf_expect_parse("dup verdict", "s UNKNOWN\ns UNKNOWN\n", 2, false, 0, NULL, 0);
  cf_expect_parse("bad verdict", "s FOO\n", 2, false, 0, NULL, 0);
  cf_expect_parse("extra after verdict", "s SATISFIABLE x\nv -1 2 0\n", 2, false, 0,
                  NULL, 0);
  cf_expect_parse("sat no model", "s SATISFIABLE\n", 2, false, 0, NULL, 0);
  cf_expect_parse("sat no terminator", "s SATISFIABLE\nv -1 2\n", 2, false, 0, NULL, 0);
  cf_expect_parse("sat missing var", "s SATISFIABLE\nv -1 0\n", 2, false, 0, NULL, 0);
  cf_expect_parse("sat conflict", "s SATISFIABLE\nv -1 1 2 0\n", 2, false, 0, NULL, 0);
  cf_expect_parse("sat out of range", "s SATISFIABLE\nv -1 3 0\n", 2, false, 0, NULL, 0);
  cf_expect_parse("trailing after 0", "s SATISFIABLE\nv -1 2 0 5\n", 2, false, 0, NULL,
                  0);
  cf_expect_parse("v after done", "s SATISFIABLE\nv -1 2 0\nv 1 0\n", 2, false, 0, NULL,
                  0);
  cf_expect_parse("model on unsat", "s UNSATISFIABLE\nv -1 0\n", 2, false, 0, NULL, 0);
  cf_expect_parse("garbage tag", "x foo\ns UNKNOWN\n", 2, false, 0, NULL, 0);
  cf_expect_parse("bad int", "v abc 0\ns SATISFIABLE\n", 2, false, 0, NULL, 0);
  cf_expect_parse("int overflow", "s SATISFIABLE\nv 99999999999999999999 0\n", 2, false,
                  0, NULL, 0);
  cf_expect_parse("bare int line", "-1 2 0\ns SATISFIABLE\n", 2, false, 0, NULL, 0);
}

static void cf_test_model_satisfies(void) {
  CfCnfFormula formula;
  static const int32_t a0[] = {1, 2};
  static const int32_t a1[] = {-1};
  static const int32_t good[] = {-1, 2};
  static const int32_t bad[] = {1, -2};
  static const int32_t b0[] = {5};
  CfCnfFormula empty_clause;
  cf_cnf_formula_init(&formula);
  CHECK(cf_cnf_formula_push(&formula, a0, 2), "push a0");
  CHECK(cf_cnf_formula_push(&formula, a1, 1), "push a1");
  CHECK(cf_kwrap_model_satisfies(&formula, good, 2), "good satisfies");
  CHECK(!cf_kwrap_model_satisfies(&formula, bad, 2), "bad rejected");
  CHECK(!cf_kwrap_model_satisfies(&formula, good, 0), "empty model rejected");
  cf_cnf_formula_free(&formula);

  cf_cnf_formula_init(&empty_clause);
  CHECK(cf_cnf_formula_push(&empty_clause, NULL, 0), "push empty clause");
  CHECK(!cf_kwrap_model_satisfies(&empty_clause, good, 2), "empty clause unsatisfied");
  cf_cnf_formula_free(&empty_clause);

  cf_cnf_formula_init(&formula);
  CHECK(cf_cnf_formula_push(&formula, b0, 1), "push b0");
  CHECK(!cf_kwrap_model_satisfies(&formula, good, 2), "var beyond model rejected");
  cf_cnf_formula_free(&formula);
}

static void cf_test_fake_capture(void) {
  CfCnfFormula formula;
  static const int32_t a0[] = {1, 2};
  static const int32_t a1[] = {-1};
  const char* argv_kissat[] = {g_fake, "-q", "ignored.cnf", NULL};
  CfExternalRun run;
  CfIntVec model;
  int status = -1;
  bool ok;
  cf_cnf_formula_init(&formula);
  CHECK(cf_cnf_formula_push(&formula, a0, 2), "push a0");
  CHECK(cf_cnf_formula_push(&formula, a1, 1), "push a1");
  CHECK(cf_file_exists_test(g_fake), "fake helper found at %s", g_fake);
  if (!cf_file_exists_test(g_fake)) {
    cf_cnf_formula_free(&formula);
    return;
  }
  memset(&model, 0, sizeof(model));

  cf_set_env_test("CF_FAKE_KISSAT_MODE", "sat");
  run = cf_external_run_capture(argv_kissat, 10, 1 << 20, NULL);
  cf_set_env_test("CF_FAKE_KISSAT_MODE", NULL);
  CHECK(run.started && run.exit_code == 10, "fake sat exit (%d)", run.exit_code);
  ok = cf_parse_kissat_wrapper_output(run.stdout_text, run.stdout_len, 2, &status,
                                      &model);
  CHECK(ok && status == 10, "fake sat parses (status=%d)", status);
  CHECK(cf_kwrap_model_satisfies(&formula, model.data, model.len),
        "fake sat model verifies");
  cf_external_run_free(&run);
  CfIntVec_free(&model);
  memset(&model, 0, sizeof(model));

  cf_set_env_test("CF_FAKE_KISSAT_MODE", "unsat");
  run = cf_external_run_capture(argv_kissat, 10, 1 << 20, NULL);
  cf_set_env_test("CF_FAKE_KISSAT_MODE", NULL);
  CHECK(run.started && run.exit_code == 20, "fake unsat exit (%d)", run.exit_code);
  ok = cf_parse_kissat_wrapper_output(run.stdout_text, run.stdout_len, 2, &status,
                                      &model);
  CHECK(ok && status == 20, "fake unsat parses (status=%d)", status);
  cf_external_run_free(&run);

  cf_set_env_test("CF_FAKE_KISSAT_MODE", "garbage");
  run = cf_external_run_capture(argv_kissat, 10, 1 << 20, NULL);
  cf_set_env_test("CF_FAKE_KISSAT_MODE", NULL);
  ok = cf_parse_kissat_wrapper_output(run.stdout_text, run.stdout_len, 2, &status,
                                      &model);
  CHECK(!ok, "fake garbage rejected");
  cf_external_run_free(&run);

  cf_set_env_test("CF_FAKE_KISSAT_MODE", "sleep");
  run = cf_external_run_capture(argv_kissat, 0.5, 1 << 20, NULL);
  cf_set_env_test("CF_FAKE_KISSAT_MODE", NULL);
  CHECK(run.started && run.timed_out && run.exit_code == -1, "fake sleep times out");
  CHECK(run.seconds >= 0.4 && run.seconds < 5.0, "fake sleep prompt (%g)", run.seconds);
  cf_external_run_free(&run);

  CfIntVec_free(&model);
  cf_cnf_formula_free(&formula);
}

int main(int argc, char** argv) {
  cf_resolve_fake_path(argc > 0 ? argv[0] : NULL);
  cf_test_resolve(argc > 0 ? argv[0] : NULL);
  cf_test_slice_env();
  cf_test_capture_cap();
  cf_test_parse_battery();
  cf_test_model_satisfies();
  cf_test_fake_capture();
  printf("test_cf_kissat_wrapper: fake=%s (%d checks, %d failures)\n", g_fake,
         g_checks, g_fails);
  return g_fails == 0 ? 0 : 1;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
