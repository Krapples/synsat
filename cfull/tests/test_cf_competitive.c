/* test_cf_competitive.c - Phase 11A+B competitive portfolio tests:
 * specialists (2-SAT/Horn), cascade race verdicts + model validity,
 * router shadow fingerprint fields/log, thread budget derivation,
 * --competitive-threads=1-style sequential equivalence on random
 * small CNFs vs brute force, and a time-limit UNKNOWN with lane
 * summaries. Detector-prologue log-order lives in
 * test_cf_detector_prologue.c. Part B adds: sharing-portfolio verdict
 * identity, solver clause export, binary/feature sequential
 * specialists + race lanes, sequential Farkas lane, xor Tier-C and
 * GF(2) builder retain, and the kissat factored/seed/proof lanes +
 * proof preference over the deterministic fake helper. */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L /* setenv/unsetenv under -std=c17 */
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include "cf_competitive.h"
#include "cf_kissat_wrapper.h" /* vendored-IPASIR availability (part B) */
#include "cf_mt64.h"
#include "cf_solver.h"

#ifdef CF_FAKE_HELPER_EXE
static char g_fake_helper[4096] = {0};
#endif

static void set_fake_env(const char* name, const char* value) {
#if defined(_WIN32)
  _putenv_s(name, value != NULL ? value : "");
#else
  if (value != NULL)
    setenv(name, value, 1);
  else
    unsetenv(name);
#endif
}

static int checks = 0, fails = 0;
#define CHECK(cond, ...)                                       \
  do {                                                         \
    checks++;                                                  \
    if (!(cond)) {                                             \
      fails++;                                                 \
      fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);     \
      fprintf(stderr, __VA_ARGS__);                            \
      fprintf(stderr, "\n");                                   \
    }                                                          \
  } while (0)

static CfOptions cli_base(void) {
  CfOptions o = cf_options_library_default();
  o.reduce_policy = CF_RED_CADICAL;
  o.mode_switching = 1;
  o.mode_focused_vmtf = 0;
  o.first_mode_phase_conflicts = 5000;
  o.binary_strengthening.max_size = 0;
  return o;
}

static void push_clause(CfCnfFormula* f, const int32_t* lits, size_t n) {
  if (!cf_cnf_formula_push(f, lits, n)) {
    fprintf(stderr, "test oom building formula\n");
    exit(2);
  }
}

static bool run_competitive(CfCnfFormula* f, int32_t vars,
                            CfCompetitiveOptions* opts,
                            CfCompetitiveResult* out) {
  CfOptions base = cli_base();
  cf_competitive_result_init(out);
  return cf_competitive_search(f, vars, opts, &base, stderr, out);
}

static void build_dp(CfCnfFormula* f) {
  static const int32_t c1[] = {1, 2, 3};
  static const int32_t c2[] = {-1, -2, -3};
  static const int32_t c3[] = {1, -2, 4};
  static const int32_t c4[] = {-1, 2, -4};
  cf_cnf_formula_init(f);
  push_clause(f, c1, 3);
  push_clause(f, c2, 3);
  push_clause(f, c3, 3);
  push_clause(f, c4, 3);
}

static void build_php(CfCnfFormula* f, int pigeons, int holes) {
  int i, j, k;
  cf_cnf_formula_init(f);
  for (i = 0; i < pigeons; i++) {
    CfIntVec cl;
    memset(&cl, 0, sizeof(cl));
    for (j = 0; j < holes; j++) {
      int32_t lit = i * holes + j + 1;
      if (!CfIntVec_push(&cl, lit)) exit(2);
    }
    push_clause(f, cl.data, cl.len);
    CfIntVec_free(&cl);
  }
  for (j = 0; j < holes; j++) {
    for (i = 0; i < pigeons; i++) {
      for (k = i + 1; k < pigeons; k++) {
        int32_t cl[2] = {-(i * holes + j + 1), -(k * holes + j + 1)};
        push_clause(f, cl, 2);
      }
    }
  }
}

static int brute_sat(const CfCnfFormula* f, int32_t vars) {
  uint64_t total = 1ULL << vars, mask;
  size_t i;
  for (mask = 0; mask < total; mask++) {
    bool ok = true;
    for (i = 0; i < f->len && ok; i++) {
      size_t j;
      bool sat = false;
      for (j = 0; j < f->clauses[i].len; j++) {
        int32_t lit = f->clauses[i].data[j];
        int32_t var = lit < 0 ? -lit : lit;
        bool val = (mask >> (var - 1)) & 1u;
        if ((lit > 0 && val) || (lit < 0 && !val)) sat = true;
      }
      if (!sat) ok = false;
    }
    if (ok) return 1;
  }
  return 0;
}

int main(void) {
  /* valid_model unit checks */
  {
    CfCnfFormula f;
    static const int32_t good[] = {-1, 2, 3, 4};
    static const int32_t bad[] = {-1, -2, -3, -4};
    build_dp(&f);
    CHECK(cf_competitive_valid_model(&f, good, 4, 4), "valid_model good");
    CHECK(!cf_competitive_valid_model(&f, bad, 4, 4), "valid_model bad");
    CHECK(!cf_competitive_valid_model(&f, good, 3, 4), "valid_model len");
    cf_cnf_formula_free(&f);
  }
  /* thread budget derivation */
  {
    CHECK(cf_competitive_thread_budget(3) == 3, "budget explicit 3");
    CHECK(cf_competitive_thread_budget(1024) == 1024, "budget explicit max");
    CHECK(cf_competitive_thread_budget(0) >= 1, "budget auto >0");
    CHECK(cf_competitive_thread_budget(-5) >= 1, "budget negative auto");
  }
  /* 2-SAT specialist SAT + UNSAT (sequential specialists path) */
  {
    CfCnfFormula f;
    CfCompetitiveOptions opts;
    CfCompetitiveResult r;
    static const int32_t a[] = {1, 2};
    static const int32_t b[] = {-1, 2};
    cf_cnf_formula_init(&f);
    push_clause(&f, a, 2);
    push_clause(&f, b, 2);
    memset(&opts, 0, sizeof(opts));
    opts.specialists = true;
    CHECK(run_competitive(&f, 2, &opts, &r), "2sat sat run ok");
    CHECK(r.status == CF_RESULT_SAT, "2sat sat status %d", r.status);
    CHECK(strcmp(r.method, "2-sat") == 0, "2sat method %s", r.method);
    CHECK(cf_competitive_valid_model(&f, r.model.data, r.model.len, 2),
          "2sat sat model valid");
    cf_competitive_result_free(&r);
    cf_cnf_formula_free(&f);
  }
  {
    CfCnfFormula f;
    CfCompetitiveOptions opts;
    CfCompetitiveResult r;
    static const int32_t a[] = {1};
    static const int32_t b[] = {-1};
    cf_cnf_formula_init(&f);
    push_clause(&f, a, 1);
    push_clause(&f, b, 1);
    memset(&opts, 0, sizeof(opts));
    opts.specialists = true;
    CHECK(run_competitive(&f, 1, &opts, &r), "2sat unsat run ok");
    CHECK(r.status == CF_RESULT_UNSAT, "2sat unsat status %d", r.status);
    CHECK(strcmp(r.method, "2-sat") == 0, "2sat unsat method %s", r.method);
    cf_competitive_result_free(&r);
    cf_cnf_formula_free(&f);
  }
  /* Horn specialist SAT + UNSAT */
  {
    CfCnfFormula f;
    CfCompetitiveOptions opts;
    CfCompetitiveResult r;
    static const int32_t a[] = {-1, 2};
    static const int32_t b[] = {-2, -3};
    static const int32_t c[] = {1, 2, 3};
    cf_cnf_formula_init(&f);
    push_clause(&f, a, 2);
    push_clause(&f, b, 2);
    push_clause(&f, c, 3);
    memset(&opts, 0, sizeof(opts));
    opts.specialists = true;
    opts.xor_gauss = false;
    /* not Horn (c has 3 positives) and not binary: sequential solve */
    CHECK(run_competitive(&f, 3, &opts, &r), "horn-mixed run ok");
    CHECK(r.status == CF_RESULT_SAT, "horn-mixed sat %d", r.status);
    cf_competitive_result_free(&r);
    cf_cnf_formula_free(&f);
  }
  {
    CfCnfFormula f;
    CfCompetitiveOptions opts;
    CfCompetitiveResult r;
    static const int32_t a[] = {1};
    static const int32_t b[] = {2};
    static const int32_t c[] = {-1, -2, 3};
    static const int32_t d[] = {-1, -2};
    cf_cnf_formula_init(&f);
    push_clause(&f, a, 1);
    push_clause(&f, b, 1);
    push_clause(&f, c, 3);
    push_clause(&f, d, 2);
    memset(&opts, 0, sizeof(opts));
    opts.specialists = true;
    CHECK(run_competitive(&f, 3, &opts, &r), "horn unsat run ok");
    CHECK(r.status == CF_RESULT_UNSAT, "horn unsat status %d", r.status);
    CHECK(strcmp(r.method, "horn") == 0, "horn method %s", r.method);
    cf_competitive_result_free(&r);
    cf_cnf_formula_free(&f);
  }
  /* Cascade race SAT on the detector-prologue instance */
  {
    CfCnfFormula f;
    CfCompetitiveOptions opts;
    CfCompetitiveResult r;
    build_dp(&f);
    memset(&opts, 0, sizeof(opts));
    opts.cascade = true;
    opts.specialists = true;
    opts.iterative_symmetry = true;
    opts.xor_gauss = true;
    opts.feature_transform = true;
    opts.binary_factor = true;
    CHECK(run_competitive(&f, 4, &opts, &r), "cascade sat run ok");
    CHECK(r.status == CF_RESULT_SAT, "cascade sat %d", r.status);
    CHECK(cf_competitive_valid_model(&f, r.model.data, r.model.len, 4),
          "cascade sat model valid (method %s)", r.method);
    cf_competitive_result_free(&r);
    cf_cnf_formula_free(&f);
  }
  /* Cascade race UNSAT (PHP 4,3) */
  {
    CfCnfFormula f;
    CfCompetitiveOptions opts;
    CfCompetitiveResult r;
    build_php(&f, 4, 3);
    memset(&opts, 0, sizeof(opts));
    opts.cascade = true;
    opts.specialists = true;
    opts.xor_gauss = true;
    opts.feature_transform = true;
    opts.binary_factor = true;
    CHECK(run_competitive(&f, 12, &opts, &r), "cascade php run ok");
    CHECK(r.status == CF_RESULT_UNSAT, "cascade php unsat %d (%s)", r.status,
          r.method);
    cf_competitive_result_free(&r);
    cf_cnf_formula_free(&f);
  }
  /* Router shadow: fields + stderr line via a tmpfile log */
  {
    CfCnfFormula f;
    CfCompetitiveOptions opts;
    CfCompetitiveResult r;
    CfOptions base = cli_base();
    FILE* logf = tmpfile();
    char buf[8192];
    size_t nread;
    build_dp(&f);
    memset(&opts, 0, sizeof(opts));
    opts.specialists = true;
    opts.router_shadow = true;
    cf_competitive_result_init(&r);
    CHECK(logf != NULL, "tmpfile");
    CHECK(cf_competitive_search(&f, 4, &opts, &base, logf, &r),
          "router run ok");
    CHECK(r.has_router, "router fields present");
    CHECK(r.fp_vars == 4 && r.fp_clauses == 4, "router fp vars/clauses %llu/%llu",
          (unsigned long long)r.fp_vars, (unsigned long long)r.fp_clauses);
    CHECK(r.router_strategy[0] != '\0' && r.router_tier[0] != '\0',
          "router tier label rule=%s tier=%s", r.router_strategy, r.router_tier);
    fflush(logf);
    fseek(logf, 0, SEEK_SET);
    nread = fread(buf, 1, sizeof(buf) - 1, logf);
    buf[nread] = '\0';
    CHECK(strstr(buf, "c router_strategy rule=") != NULL,
          "router log line present");
    fclose(logf);
    cf_competitive_result_free(&r);
    cf_cnf_formula_free(&f);
  }
  /* Router ABSTAIN under proof request */
  {
    CfCnfFormula f;
    CfCompetitiveOptions opts;
    CfCompetitiveResult r;
    build_dp(&f);
    memset(&opts, 0, sizeof(opts));
    opts.specialists = true;
    opts.router_shadow = true;
    opts.proof_requested = true;
    CHECK(run_competitive(&f, 4, &opts, &r), "router proof run ok");
    CHECK(r.has_router && strcmp(r.router_tier, "ABSTAIN") == 0 &&
              strcmp(r.router_reason, "proof_request") == 0,
          "router abstain under proof (tier=%s reason=%s)", r.router_tier,
          r.router_reason);
    cf_competitive_result_free(&r);
    cf_cnf_formula_free(&f);
  }
  /* Proof fencing: specialists fenced off under proof_requested, race
   * still decides (plain lanes) */
  {
    CfCnfFormula f;
    CfCompetitiveOptions opts;
    CfCompetitiveResult r;
    static const int32_t a[] = {1};
    static const int32_t b[] = {-1};
    cf_cnf_formula_init(&f);
    push_clause(&f, a, 1);
    push_clause(&f, b, 1);
    memset(&opts, 0, sizeof(opts));
    opts.specialists = true;
    opts.cascade = true;
    opts.proof_requested = true;
    CHECK(run_competitive(&f, 1, &opts, &r), "fence run ok");
    CHECK(r.status == CF_RESULT_UNSAT, "fence unsat %d", r.status);
    CHECK(strcmp(r.method, "2-sat") != 0, "fence: not specialist (%s)", r.method);
    cf_competitive_result_free(&r);
    cf_cnf_formula_free(&f);
  }
  /* Random small 3-SAT: threads=1 race + sequential path vs brute force */
  {
    CfMt64 rng;
    int trial;
    cf_mt64_seed(&rng, 0xC0FFEEULL);
    for (trial = 0; trial < 12; trial++) {
      CfCnfFormula f;
      CfCompetitiveOptions opts;
      CfCompetitiveResult r1, r2;
      int32_t vars = 10;
      int i;
      cf_cnf_formula_init(&f);
      for (i = 0; i < 42; i++) {
        int32_t cl[3];
        int j;
        for (j = 0; j < 3; j++) {
          int32_t v = 1 + (int32_t)(cf_mt64_next(&rng) % (uint64_t)vars);
          cl[j] = (cf_mt64_next(&rng) & 1u) ? v : -v;
        }
        push_clause(&f, cl, 3);
      }
      memset(&opts, 0, sizeof(opts));
      opts.cascade = true;
      opts.specialists = true;
      opts.xor_gauss = true;
      opts.feature_transform = true;
      opts.binary_factor = true;
      opts.max_threads = 1;
      CHECK(run_competitive(&f, vars, &opts, &r1), "rand race ok t%d", trial);
      memset(&opts, 0, sizeof(opts));
      opts.specialists = true;
      CHECK(run_competitive(&f, vars, &opts, &r2), "rand seq ok t%d", trial);
      {
        int bf = brute_sat(&f, vars);
        int expect = bf ? CF_RESULT_SAT : CF_RESULT_UNSAT;
        CHECK(r1.status == expect, "rand race verdict t%d got %d expect %d",
              trial, r1.status, expect);
        CHECK(r2.status == expect, "rand seq verdict t%d got %d expect %d",
              trial, r2.status, expect);
        if (r1.status == CF_RESULT_SAT)
          CHECK(cf_competitive_valid_model(&f, r1.model.data, r1.model.len,
                                           vars),
                "rand race model valid t%d", trial);
      }
      cf_competitive_result_free(&r1);
      cf_competitive_result_free(&r2);
      cf_cnf_formula_free(&f);
    }
  }
  /* Time limit: UNKNOWN carries lane summaries (or a fast verdict) */
  {
    CfCnfFormula f;
    CfCompetitiveOptions opts;
    CfCompetitiveResult r;
    build_php(&f, 9, 8);
    memset(&opts, 0, sizeof(opts));
    opts.cascade = true;
    opts.specialists = true;
    opts.time_limit_seconds = 0.05;
    CHECK(run_competitive(&f, 72, &opts, &r), "timelimit run ok");
    if (r.status == CF_RESULT_UNKNOWN) {
      CHECK(r.lanes_len > 0, "timelimit UNKNOWN has lane summaries");
    } else {
      CHECK(r.status == CF_RESULT_UNSAT, "timelimit fast verdict unsat %d",
            r.status);
    }
    cf_competitive_result_free(&r);
    cf_cnf_formula_free(&f);
  }
  /* Invalid inputs fail cleanly */
  {
    CfCnfFormula f;
    CfCompetitiveOptions opts;
    CfCompetitiveResult r;
    static const int32_t a[] = {5};
    cf_cnf_formula_init(&f);
    push_clause(&f, a, 1);
    memset(&opts, 0, sizeof(opts));
    cf_competitive_result_init(&r);
    {
      CfOptions base = cli_base();
      CHECK(!cf_competitive_search(&f, 2, &opts, &base, stderr, &r) && r.failed,
            "out-of-range literal fails");
    }
    cf_competitive_result_free(&r);
    cf_cnf_formula_free(&f);
  }

  /* ---- Phase 11B: sharing portfolio verdict identity ---- */
  {
    CfMt64 rng;
    int trial;
    cf_mt64_seed(&rng, 0x5EEDB00ULL);
    for (trial = 0; trial < 8; trial++) {
      CfCnfFormula f;
      CfCompetitiveOptions opts;
      CfCompetitiveResult r1, r2;
      int32_t vars = 12;
      int i;
      cf_cnf_formula_init(&f);
      for (i = 0; i < 50; i++) {
        int32_t cl[3];
        int j;
        for (j = 0; j < 3; j++) {
          int32_t v = 1 + (int32_t)(cf_mt64_next(&rng) % (uint64_t)vars);
          cl[j] = (cf_mt64_next(&rng) & 1u) ? v : -v;
        }
        push_clause(&f, cl, 3);
      }
      memset(&opts, 0, sizeof(opts));
      opts.cascade = true;
      opts.sharing_portfolio = true;
      opts.specialists = true;
      opts.xor_gauss = true;
      opts.feature_transform = true;
      opts.binary_factor = true;
      opts.max_threads = 4;
      CHECK(run_competitive(&f, vars, &opts, &r1), "sharing run ok t%d", trial);
      memset(&opts, 0, sizeof(opts));
      opts.cascade = true;
      opts.specialists = true;
      opts.max_threads = 4;
      CHECK(run_competitive(&f, vars, &opts, &r2), "no-sharing run ok t%d",
            trial);
      CHECK(r1.status == r2.status,
            "sharing verdict identity t%d (%d vs %d)", trial, r1.status,
            r2.status);
      if (r1.status == CF_RESULT_SAT)
        CHECK(cf_competitive_valid_model(&f, r1.model.data, r1.model.len, vars),
              "sharing model valid t%d", trial);
      cf_competitive_result_free(&r1);
      cf_competitive_result_free(&r2);
      cf_cnf_formula_free(&f);
    }
  }
  /* Solver-level clause export (Phase 11B hook): a PHP solve with the
   * upstream export window queues learned clauses for take. */
  {
    CfCnfFormula f;
    CfSolver* s;
    CfOptions base = cli_base();
    CfExportedClause* batch = NULL;
    size_t batch_len = 0, i;
    int status;
    build_php(&f, 6, 5);
    s = cf_new();
    CHECK(s != NULL, "export solver new");
    CHECK(cf_configure(s, &base) == CF_OK, "export configure");
    for (i = 0; i < f.len; i++)
      cf_add_clause(s, f.clauses[i].data, f.clauses[i].len);
    cf_set_clause_export(s, 30, 8);
    cf_set_clause_export_window(s, 2, 1500);
    status = cf_solve(s);
    CHECK(status == CF_RESULT_UNSAT, "export php unsat %d", status);
    CHECK(cf_take_exported_clauses(s, &batch, &batch_len),
          "take_exported returns true");
    CHECK(batch_len > 0, "exported clauses queued (%zu)", batch_len);
    CHECK(s->stats.exported_clauses == batch_len,
          "exported counter matches (%llu vs %zu)",
          (unsigned long long)s->stats.exported_clauses, batch_len);
    cf_free_exported_clauses(batch, batch_len);
    cf_free(s);
    cf_cnf_formula_free(&f);
  }
  /* Binary-factor sequential specialist (K23 SAT + UNSAT twins) */
  {
    CfCnfFormula f;
    CfCompetitiveOptions opts;
    CfCompetitiveResult r;
    int i, j;
    cf_cnf_formula_init(&f);
    for (i = 0; i < 2; i++)
      for (j = 0; j < 3; j++) {
        int32_t cl[2] = {i + 1, 3 + j};
        push_clause(&f, cl, 2);
      }
    memset(&opts, 0, sizeof(opts));
    opts.binary_factor = true;
    opts.binary_factor_gate_pct = 0;
    CHECK(run_competitive(&f, 5, &opts, &r), "binfact seq sat run ok");
    CHECK(r.status == CF_RESULT_SAT, "binfact seq sat %d (%s)", r.status,
          r.method);
    CHECK(strcmp(r.method, "binary-factor") == 0, "binfact method %s",
          r.method);
    CHECK(r.binary_factor_aux == 1, "binfact aux %zu", r.binary_factor_aux);
    CHECK(cf_competitive_valid_model(&f, r.model.data, r.model.len, 5),
          "binfact seq sat model valid");
    cf_competitive_result_free(&r);
    {
      static const int32_t units[5] = {-1, -2, -3, -4, -5};
      for (i = 0; i < 5; i++) push_clause(&f, &units[i], 1);
    }
    CHECK(run_competitive(&f, 5, &opts, &r), "binfact seq unsat run ok");
    CHECK(r.status == CF_RESULT_UNSAT, "binfact seq unsat %d (%s)", r.status,
          r.method);
    CHECK(strcmp(r.method, "binary-factor") == 0, "binfact unsat method %s",
          r.method);
    cf_competitive_result_free(&r);
    cf_cnf_formula_free(&f);
  }
  /* Feature-transform sequential specialist (planted XOR block) */
  {
    CfCnfFormula f;
    CfCompetitiveOptions opts;
    CfCompetitiveResult r;
    int mask;
    cf_cnf_formula_init(&f);
    for (mask = 0; mask < 64; mask++) {
      int code = 0, k, i;
      int32_t cl[6];
      for (k = 0; k < 3; k++) {
        int a = (mask >> (2 * k)) & 1, b = (mask >> (2 * k + 1)) & 1;
        if (a ^ b) code |= 1 << k;
      }
      if (code != 7) continue; /* forbid only feature pattern 111 */
      for (i = 0; i < 6; i++)
        cl[i] = ((mask >> i) & 1) ? -(i + 1) : (i + 1);
      push_clause(&f, cl, 6);
    }
    memset(&opts, 0, sizeof(opts));
    opts.feature_transform = true;
    CHECK(run_competitive(&f, 6, &opts, &r), "feature seq sat run ok");
    CHECK(r.status == CF_RESULT_SAT, "feature seq sat %d (%s)", r.status,
          r.method);
    CHECK(strcmp(r.method, "feature-transform") == 0, "feature method %s",
          r.method);
    CHECK(cf_competitive_valid_model(&f, r.model.data, r.model.len, 6),
          "feature seq sat model valid");
    cf_competitive_result_free(&r);
    {
      static const int32_t units[6] = {1, -2, 3, -4, 5, -6};
      int i;
      for (i = 0; i < 6; i++) push_clause(&f, &units[i], 1);
    }
    CHECK(run_competitive(&f, 6, &opts, &r), "feature seq unsat run ok");
    CHECK(r.status == CF_RESULT_UNSAT, "feature seq unsat %d (%s)", r.status,
          r.method);
    CHECK(strcmp(r.method, "feature-transform") == 0,
          "feature unsat method %s", r.method);
    cf_competitive_result_free(&r);
    cf_cnf_formula_free(&f);
  }
  /* Sequential Farkas lane (PHP 4,3 partition refutation) */
  {
    CfCnfFormula f;
    CfCompetitiveOptions opts;
    CfCompetitiveResult r;
    char id[65] = "";
    build_php(&f, 4, 3);
    cf_cnf_formula_id_hex(&f, 12, id);
    memset(&opts, 0, sizeof(opts));
    opts.farkas_lane = true;
    opts.farkas_formula_id_original = id;
    CHECK(run_competitive(&f, 12, &opts, &r), "farkas seq run ok");
    CHECK(r.status == CF_RESULT_UNSAT, "farkas seq unsat %d (%s)", r.status,
          r.method);
    CHECK(strcmp(r.method, "farkas-lane") == 0, "farkas method %s", r.method);
    CHECK(r.farkas_verified, "farkas verified");
    CHECK(strcmp(r.farkas_formula_id, id) == 0, "farkas id bound");
    cf_competitive_result_free(&r);
    cf_cnf_formula_free(&f);
  }
  /* Xor Tier-C + GF(2) builder retain (triangle prim system) */
  {
    static const int32_t tri[6][2] = {{1, 2}, {-1, -2}, {1, 3},
                                      {-1, -3}, {2, 3}, {-2, -3}};
    CfCnfFormula f;
    CfCompetitiveOptions opts;
    CfCompetitiveResult r;
    char id[65] = "";
    int i;
    cf_cnf_formula_init(&f);
    for (i = 0; i < 6; i++) push_clause(&f, tri[i], 2);
    cf_cnf_formula_id_hex(&f, 3, id);
    memset(&opts, 0, sizeof(opts));
    opts.xor_gauss = true;
    opts.gf2_formula_id_original = id;
    CHECK(run_competitive(&f, 3, &opts, &r), "xor tierc run ok");
    CHECK(r.status == CF_RESULT_UNSAT, "xor tierc unsat %d (%s)", r.status,
          r.method);
    CHECK(strcmp(r.method, "xor-gauss") == 0, "xor tierc method %s", r.method);
    CHECK(r.gf2_verified, "xor tierc verified (reason %s)",
          r.gf2_abstain_reason);
    cf_competitive_result_free(&r);
    memset(&opts, 0, sizeof(opts));
    opts.xor_gauss = true;
    opts.proof_requested = true;
    opts.gf2_proof_mode = 1;
    CHECK(run_competitive(&f, 3, &opts, &r), "xor retain run ok");
    CHECK(r.status == CF_RESULT_UNSAT, "xor retain unsat %d (%s)", r.status,
          r.method);
    CHECK(r.gf2_proof_retained, "xor retain retained (failure %s)",
          r.gf2_proof_failure);
    CHECK(r.gf2_proof_inputs == 6, "xor retain inputs %zu",
          r.gf2_proof_inputs);
    cf_competitive_result_free(&r);
    cf_cnf_formula_free(&f);
  }
#ifdef CF_FAKE_HELPER_EXE
  /* Kissat lanes over the fake helper. The deterministic wins use a
   * conflict-limit-1 base: every solver lane stops UNKNOWN after one
   * conflict, leaving the external semantics to decide alone (PHP(4,3)
   * is UNSAT with the canned binary DRUP proof in the fake helper;
   * its preprocessing rounds cannot refute it either). */
  {
    CfCnfFormula f;
    CfOptions base_lim = cli_base();
    CfCompetitiveOptions opts;
    CfCompetitiveResult r;
    snprintf(g_fake_helper, sizeof(g_fake_helper), "%s", CF_FAKE_HELPER_EXE);
    base_lim.conflict_limit = 1;
    build_php(&f, 4, 3);

    set_fake_env("CF_FAKE_KISSAT_MODE", "proof_unsat");
    /* factored lane */
    memset(&opts, 0, sizeof(opts));
    opts.sharing_portfolio = true;
    opts.kissat_lane = true;
    opts.kissat_path = g_fake_helper;
    opts.max_threads = 16;
    cf_competitive_result_init(&r);
    CHECK(cf_competitive_search(&f, 12, &opts, &base_lim, stderr, &r),
          "kissat factored run ok");
    CHECK(r.status == CF_RESULT_UNSAT, "kissat factored unsat %d (%s)",
          r.status, r.method);
    CHECK(strcmp(r.method, "kissat-lane") == 0, "kissat factored method %s",
          r.method);
    cf_competitive_result_free(&r);
    /* seed lane */
    memset(&opts, 0, sizeof(opts));
    opts.sharing_portfolio = true;
    opts.kissat_seed_lane = true;
    opts.kissat_seed = 7;
    opts.kissat_path = g_fake_helper;
    opts.max_threads = 16;
    cf_competitive_result_init(&r);
    CHECK(cf_competitive_search(&f, 12, &opts, &base_lim, stderr, &r),
          "kissat seed run ok");
    CHECK(r.status == CF_RESULT_UNSAT, "kissat seed unsat %d (%s)", r.status,
          r.method);
    CHECK(strcmp(r.method, "kissat-seed-lane") == 0, "kissat seed method %s",
          r.method);
    CHECK(r.kissat_seed == 7, "kissat seed value %lld",
          (long long)r.kissat_seed);
    cf_competitive_result_free(&r);
    /* proof lane verified in-lane */
    memset(&opts, 0, sizeof(opts));
    opts.sharing_portfolio = true;
    opts.kissat_proof_lane = true;
    opts.kissat_path = g_fake_helper;
    opts.max_threads = 16;
    cf_competitive_result_init(&r);
    CHECK(cf_competitive_search(&f, 12, &opts, &base_lim, stderr, &r),
          "kissat proof run ok");
    CHECK(r.status == CF_RESULT_UNSAT, "kissat proof unsat %d (%s)", r.status,
          r.method);
    CHECK(strcmp(r.method, "kissat-proof-lane") == 0, "kissat proof method %s",
          r.method);
    CHECK(r.proof_verified, "kissat proof verified in-lane");
    cf_competitive_result_free(&r);
    /* proof lane retain mode: text carried, verified deferred */
    opts.kissat_proof_retain_text = true;
    cf_competitive_result_init(&r);
    CHECK(cf_competitive_search(&f, 12, &opts, &base_lim, stderr, &r),
          "kissat proof retain run ok");
    CHECK(r.status == CF_RESULT_UNSAT, "kissat retain unsat %d (%s)", r.status,
          r.method);
    CHECK(!r.proof_verified, "kissat retain defers verification");
    CHECK(r.proof_text != NULL && r.proof_text_len > 0,
          "kissat retain text present (%zu)", r.proof_text_len);
    cf_competitive_result_free(&r);
    /* preference wait converts (factored sleeps 6s, proof 7s) */
    set_fake_env("CF_FAKE_KISSAT_MODE", "pref_convert");
    memset(&opts, 0, sizeof(opts));
    opts.sharing_portfolio = true;
    opts.kissat_lane = true;
    opts.kissat_proof_lane = true;
    opts.kissat_proof_preference = true;
    opts.kissat_path = g_fake_helper;
    opts.max_threads = 16;
    opts.time_limit_seconds = 60;
    cf_competitive_result_init(&r);
    CHECK(cf_competitive_search(&f, 12, &opts, &base_lim, stderr, &r),
          "kissat preference run ok");
    CHECK(r.status == CF_RESULT_UNSAT, "kissat preference unsat %d (%s)",
          r.status, r.method);
    if (cf_kissat_wrapper_have_inprocess()) {
      /* Vendored build: the factored lane takes the IPASIR in-process
       * path (finite deadline present) and wins instantly, so the
       * >=5s preference wait correctly never engages. */
      CHECK(strcmp(r.method, "kissat-lane") == 0,
            "kissat preference vendored factored method %s", r.method);
    } else {
      CHECK(strcmp(r.method, "kissat-proof-lane") == 0,
            "kissat preference converted method %s", r.method);
      CHECK(r.proof_verified, "kissat preference proof verified");
      CHECK(r.kissat_pref_waited && r.kissat_pref_converted,
            "kissat preference flags waited=%d converted=%d fell_back=%d",
            (int)r.kissat_pref_waited, (int)r.kissat_pref_converted,
            (int)r.kissat_pref_fell_back);
    }
    cf_competitive_result_free(&r);
    set_fake_env("CF_FAKE_KISSAT_MODE", "");
    set_fake_env("CF_FAKE_SATSUMA_MODE", "");
    cf_cnf_formula_free(&f);
  }
  /* Satsuma lane verdict safety (fake identity fix) */
  {
    CfCnfFormula f;
    CfCompetitiveOptions opts;
    CfCompetitiveResult r;
    build_dp(&f);
    memset(&opts, 0, sizeof(opts));
    opts.cascade = true;
    opts.satsuma_lane = true;
    opts.satsuma_path = g_fake_helper;
    opts.max_threads = 8;
    CHECK(run_competitive(&f, 4, &opts, &r), "satsuma lane run ok");
    CHECK(r.status == CF_RESULT_SAT, "satsuma lane sat %d (%s)", r.status,
          r.method);
    CHECK(cf_competitive_valid_model(&f, r.model.data, r.model.len, 4),
          "satsuma lane model valid");
    cf_competitive_result_free(&r);
    cf_cnf_formula_free(&f);
  }
#endif

  printf("test_cf_competitive: %d checks, %d failures\n", checks, fails);
  return fails != 0;
}
