/* test_cf_unit.c - cfull unit tests (plan 3.6.1): vec growth/zero-init,
 * heap tie-breaks, luby table, normalize (<=8 and >8 paths, tautology),
 * SHA256/formula-id golden vectors, small solve smoke tests, plus the
 * ported propagate oracle scenarios (437 + 160 checks, expectations
 * unchanged from cport/test_propagate.c + test_extra.c). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cf_solver.h"
#include "cf_sha256.h"
#include "cf_mt64.h"

int oracle_main(void);
int extra_main(void);

static int checks = 0;
static int fails = 0;
#define CHECK(cond, ...)                                                     \
  do {                                                                       \
    ++checks;                                                                \
    if (!(cond)) {                                                           \
      ++fails;                                                               \
      printf("  FAIL line %d: ", __LINE__);                                  \
      printf(__VA_ARGS__);                                                   \
      putchar('\n');                                                         \
    }                                                                        \
  } while (0)

static void test_vec(void) {
  CfIntVec v;
  memset(&v, 0, sizeof(v));
  for (int32_t i = 0; i < 1000; i++) CHECK(CfIntVec_push(&v, i * 3), "push %d", (int)i);
  CHECK(v.len == 1000, "len=%zu", v.len);
  int bad = 0;
  for (int32_t i = 0; i < 1000; i++) if (v.data[i] != i * 3) bad = 1;
  CHECK(!bad, "vec contents");
  /* resize zero-grows only the gap */
  CHECK(cf_intvec_resize(&v, 1005), "resize grow");
  for (int i = 1000; i < 1005; i++) CHECK(v.data[i] == 0, "zero-init at %d", i);
  CHECK(cf_intvec_resize(&v, 10), "resize shrink");
  CHECK(v.len == 10 && v.data[9] == 27, "shrink keeps prefix");
  CfIntVec_free(&v);

  CfU32Vec u;
  memset(&u, 0, sizeof(u));
  CHECK(cf_u32vec_resize(&u, 5), "u32 resize");
  CHECK(u.len == 5 && u.data[0] == 0 && u.data[4] == 0, "u32 zero-init");
  CfU32Vec_free(&u);

  /* trail sized extent: reserve grows by chunk, logical len tracked */
  CfSolver* s = cf_new();
  CHECK(s != NULL, "cf_new");
  CHECK(cf_ensure_variable(s, 3, true) == CF_OK, "ensure 3");
  CHECK(cf_enqueue_pub(s, 1, -1), "enqueue 1");
  CHECK(s->trail_len == 1 && s->trail[0] == 1, "trail");
  cf_free(s);
}

static void test_luby(void) {
  static const uint64_t want[] = {1, 1, 2, 1, 1, 2, 4, 1, 1, 2, 1, 1, 2, 4, 8};
  for (uint64_t i = 1; i <= 15; i++)
    CHECK(cf_luby_value_pub(i) == want[i - 1], "luby(%llu)=%llu want %llu",
          (unsigned long long)i, (unsigned long long)cf_luby_value_pub(i),
          (unsigned long long)want[i - 1]);
}

static void test_heap_ties(void) {
  /* Creation-order tie-break: equal activities -> lowest variable first.
   * Bump var 5, then var 3 (in that order); pick must return 3 (lower
   * index wins the tie between 3 and 5 after both are bumped to the
   * same activity... activities: bump increments by 1 each. */
  CfSolver* s = cf_new();
  CHECK(cf_ensure_variable(s, 6, true) == CF_OK, "ensure 6");
  cf_bump_variable_pub(s, 5); /* var index 5 (id 6), activity 1 */
  cf_bump_variable_pub(s, 3); /* var index 3 (id 4), activity 1 */
  int32_t picked = cf_pick_branch_pub(s);
  CHECK(picked == 3, "heap tie: picked %d want 3 (lower index wins equal activity)",
        (int)picked);
  cf_free(s);
}

static void test_normalize(void) {
  CfIntVec out;
  memset(&out, 0, sizeof(out));
  /* <=8 insertion path: sort + dedup */
  const int32_t in1[] = {5, -2, 5, 3, -2};
  CHECK(cf_normalize_pub(in1, 5, &out) == 1, "norm dedup ok");
  CHECK(out.len == 3 && out.data[0] == -2 && out.data[1] == 3 && out.data[2] == 5,
        "norm dedup order len=%zu", out.len);
  /* tautology <=8 */
  const int32_t in2[] = {4, -4, 7};
  CHECK(cf_normalize_pub(in2, 3, &out) == 0, "norm tautology");
  /* zeros dropped */
  const int32_t in3[] = {0, 9, 0, -1};
  CHECK(cf_normalize_pub(in3, 4, &out) == 1 && out.len == 2 && out.data[0] == -1 &&
            out.data[1] == 9,
        "norm zeros");
  /* >8 path: sort by (var,lit), dedup */
  const int32_t in4[] = {20, -3, 7, 7, -11, 2, 20, -5, 1, 9, -3};
  CHECK(cf_normalize_pub(in4, 11, &out) == 1, "norm >8 ok");
  CHECK(out.len == 8 && out.data[0] == 1 && out.data[7] == 20, "norm >8 len=%zu", out.len);
  /* >8 tautology */
  const int32_t in5[] = {1, 2, 3, 4, 5, 6, 7, 8, -8};
  CHECK(cf_normalize_pub(in5, 9, &out) == 0, "norm >8 tautology");
  CfIntVec_free(&out);
}

static void test_sha256(void) {
  CfSha256 h;
  cf_sha256_reset(&h);
  cf_sha256_update(&h, (const uint8_t*)"abc", 3);
  char hex[65];
  cf_sha256_final_hex(&h, hex);
  CHECK(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0,
        "sha256(abc)=%s", hex);
  /* formula-id: SYNSAT-FORMULA-V1\0 || u64(2) || u64(2)||i32(1)||i32(-2) || u64(1)||i32(2)
   * golden computed independently with Python hashlib in the test run log
   * (see report); here we pin the empty-formula structure via determinism
   * and sensitivity to clause order. */
  CfFormulaIdBuilder b1, b2;
  const int32_t c1[] = {1, -2};
  const int32_t c2[] = {2};
  memset(&b1, 0, sizeof(b1));
  memset(&b2, 0, sizeof(b2));
  cf_formula_id_reset(&b1, 2);
  cf_formula_id_add_clause(&b1, c1, 2);
  cf_formula_id_add_clause(&b1, c2, 1);
  cf_formula_id_reset(&b2, 2);
  cf_formula_id_add_clause(&b2, c2, 1);
  cf_formula_id_add_clause(&b2, c1, 2);
  char h1[65], h2[65];
  cf_formula_id_finish_hex(&b1, h1);
  cf_formula_id_finish_hex(&b2, h2);
  CHECK(strcmp(h1, h2) != 0, "formula id order sensitivity");
  CHECK(strlen(h1) == 64, "formula id len");
  /* golden computed independently with Python hashlib over the
   * canonical serialization (cfullp1/golden.py) */
  CHECK(strcmp(h1, "ab8fe78332a345cef183fa7d9f92632adc8ddf18dd19d344f293f5e4a83d5246") == 0,
        "formula id golden %s", h1);
  printf("  formula_id golden (vars=2, [1,-2],[2]): %s\n", h1);
}

static void test_solve_smoke(void) {
  /* (1 v 2) (-1 v 2) -> SAT */
  CfSolver* s = cf_new();
  CfOptions o = cf_options_library_default();
  o.reduce_policy = CF_RED_CADICAL;
  o.mode_switching = 1;
  o.mode_focused_vmtf = 0;
  o.first_mode_phase_conflicts = 5000;
  cf_configure(s, &o);
  const int32_t c1[] = {1, 2};
  const int32_t c2[] = {-1, 2};
  CHECK(cf_add_clause(s, c1, 2) == 1, "add c1");
  CHECK(cf_add_clause(s, c2, 2) == 1, "add c2");
  int r = cf_solve(s);
  CHECK(r == CF_RESULT_SAT, "smoke SAT r=%d", r);
  CHECK(s->model.len == 2, "model len=%zu", s->model.len);
  cf_free(s);

  /* (1) (-1) -> UNSAT */
  s = cf_new();
  cf_configure(s, &o);
  const int32_t u1[] = {1};
  const int32_t u2[] = {-1};
  CHECK(cf_add_clause(s, u1, 1) == 1, "add u1");
  CHECK(cf_add_clause(s, u2, 1) == 0, "add u2 inconsistent");
  r = cf_solve(s);
  CHECK(r == CF_RESULT_UNSAT, "smoke UNSAT r=%d", r);
  cf_free(s);

  /* empty clause -> UNSAT (add returns 0) */
  s = cf_new();
  cf_configure(s, &o);
  CHECK(cf_add_clause(s, NULL, 0) == 0, "empty clause rejected-inconsistent");
  r = cf_solve(s);
  CHECK(r == CF_RESULT_UNSAT, "empty UNSAT r=%d", r);
  cf_free(s);

  /* tautology accepted, formula SAT */
  s = cf_new();
  cf_configure(s, &o);
  const int32_t t1[] = {1, -1, 2};
  CHECK(cf_add_clause(s, t1, 3) == 1, "tautology accepted");
  r = cf_solve(s);
  CHECK(r == CF_RESULT_SAT, "tautology SAT r=%d", r);
  cf_free(s);
}

/* MT19937-64 golden vectors from MSVC std::mt19937_64 (C:\Users\Carson\
 * AppData\Local\Temp\opencode\cfullp3seed\mt_dump.cpp, 2026-12-26):
 * indices 0-4 (first twist), 310-315 and 622-625 (twist boundaries). */
static void test_mt64(void) {
  static const struct { uint64_t seed; uint64_t want[5]; } first5[] = {
      {0ULL, {0x28e837c5cb41dc3eULL, 0xfdfd3a7c3e40f98bULL, 0x0a213217f032e8b9ULL,
              0x98f56903cee3fceeULL, 0x8ad330133b0725acULL}},
      {1ULL, {0x2245bd5fbb686f68ULL, 0x22eb92502318fa4eULL, 0x7382d1e77ae6459aULL,
              0x0561d8057935c08eULL, 0x59d47572ecfc6738ULL}},
      {42ULL, {0xc151df7d6ee5e2d6ULL, 0xa3978fb9b92502a8ULL, 0xc08c967f0e5e7b0aULL,
               0x22e2c43f8a1ad34eULL, 0xe73ca28e4d361955ULL}},
      {12345ULL, {0x5b8d9f1be2220cbaULL, 0x6683684820ff4079ULL, 0xb07b6cd0ef5508fdULL,
                  0x8f4ad4924fbdc522ULL, 0x930f3d70d6db09a4ULL}},
      {7ULL, {0xc11f6531eb66d9a7ULL, 0xf30567547a34c162ULL, 0x1e0edcc1206967ceULL,
              0xe4546c04d9ff7cf6ULL, 0x242a5f87d0a7deddULL}},
  };
  size_t s;
  for (s = 0; s < sizeof(first5) / sizeof(first5[0]); s++) {
    CfMt64 rng;
    int i;
    cf_mt64_seed(&rng, first5[s].seed);
    for (i = 0; i < 5; i++)
      CHECK(cf_mt64_next(&rng) == first5[s].want[i],
            "mt seed=%llu draw%d", (unsigned long long)first5[s].seed, i);
  }
  /* twist-boundary draws for seed 1 */
  {
    CfMt64 rng;
    uint64_t at310 = 0, at311 = 0, at312 = 0, at622 = 0, at623 = 0, at624 = 0;
    int i;
    cf_mt64_seed(&rng, 1ULL);
    for (i = 0; i < 625; i++) {
      uint64_t v = cf_mt64_next(&rng);
      if (i == 310) at310 = v;
      else if (i == 311) at311 = v;
      else if (i == 312) at312 = v;
      else if (i == 622) at622 = v;
      else if (i == 623) at623 = v;
      else if (i == 624) at624 = v;
    }
    CHECK(at310 == 0xab3c7491546a9c90ULL, "mt seed1 [310]");
    CHECK(at311 == 0x61dd049eaa2604f0ULL, "mt seed1 [311]");
    CHECK(at312 == 0x3ec46ef5cca3110bULL, "mt seed1 [312]");
    CHECK(at622 == 0x24b012fa25ddbd03ULL, "mt seed1 [622]");
    CHECK(at623 == 0xfbfad860a1ea2dcdULL, "mt seed1 [623]");
    CHECK(at624 == 0x0085b264bc7f8110ULL, "mt seed1 [624]");
  }
  /* configure wiring: seed+interval arms next_cold_restart_at at interval
   * (conflicts=0); seed alone leaves it 0; interval alone stores but inert */
  {
    CfSolver* solver = cf_new();
    CfOptions o = cf_options_library_default();
    CHECK(solver != NULL, "mt cf_new");
    o.seed = 42;
    o.cold_restart_interval = 997;
    cf_configure(solver, &o);
    CHECK(solver->seed == 42, "configure seed stored");
    CHECK(solver->cold_restart_interval == 997, "configure interval stored");
    CHECK(solver->next_cold_restart_at == 997, "configure armed next=%llu",
          (unsigned long long)solver->next_cold_restart_at);
    CHECK(cf_mt64_next(&solver->rng) == 0xc151df7d6ee5e2d6ULL,
          "configure rng seeded (first draw untouched by configure)");
    cf_free(solver);

    solver = cf_new();
    o = cf_options_library_default();
    o.seed = 7;
    cf_configure(solver, &o);
    CHECK(solver->seed == 7 && solver->next_cold_restart_at == 0,
          "seed-alone armed next=%llu", (unsigned long long)solver->next_cold_restart_at);
    cf_free(solver);

    solver = cf_new();
    o = cf_options_library_default();
    o.cold_restart_interval = 1000;
    cf_configure(solver, &o);
    CHECK(solver->seed == 0 && solver->cold_restart_interval == 1000 &&
              solver->next_cold_restart_at == 0,
          "interval-alone inert");
    cf_free(solver);
  }
}

/* P3 slice 2 gate scenarios (expected counts cross-checked against the
 * C++ baseline synsat.exe on identical inputs, 2026-12-26). */
static void test_subsumption_gates(void) {
  /* clause subsumption: (1 2) then (1 2 3) is subsumed, (-1 2) is not,
   * a duplicate (1 2) is subsumed by the equal clause */
  {
    CfSolver* s = cf_new();
    CfOptions o = cf_options_library_default();
    const int32_t c1[] = {1, 2};
    const int32_t c2[] = {1, 2, 3};
    const int32_t c3[] = {-1, 2};
    CHECK(s != NULL, "subs cf_new");
    o.clause_subsumption = 1;
    CHECK(cf_configure(s, &o) == CF_OK, "subs configure");
    CHECK(s->clause_subsumption, "subs flag stored");
    CHECK(cf_add_clause(s, c1, 2) == 1, "subs add c1");
    CHECK(s->clauses_len == 1 && s->stats.subsumed_clauses == 0, "subs c1 stored");
    CHECK(cf_add_clause(s, c2, 3) == 1, "subs add c2");
    CHECK(s->clauses_len == 1 && s->stats.subsumed_clauses == 1,
          "subs c2 subsumed clauses=%zu sub=%llu", s->clauses_len,
          (unsigned long long)s->stats.subsumed_clauses);
    CHECK(cf_add_clause(s, c3, 2) == 1, "subs add c3");
    CHECK(s->clauses_len == 2 && s->stats.subsumed_clauses == 1, "subs c3 stored");
    CHECK(cf_add_clause(s, c1, 2) == 1, "subs add dup");
    CHECK(s->clauses_len == 2 && s->stats.subsumed_clauses == 2, "subs dup subsumed");
    CHECK(cf_solve(s) == CF_RESULT_SAT, "subs solve SAT");
    cf_free(s);
  }
  /* toggle: enable rebuilds occurrences from existing clauses, disable
   * clears them; re-enable rebuilds again (synsat.cpp:1648-1653) */
  {
    CfSolver* s = cf_new();
    CfOptions o = cf_options_library_default();
    const int32_t c1[] = {1, 2};
    const int32_t c2[] = {1, 2, 3};
    const int32_t c4[] = {1, 2, 3, 4};
    cf_configure(s, &o);
    CHECK(cf_add_clause(s, c1, 2) == 1, "toggle add c1");
    CHECK(cf_set_clause_subsumption(s, true), "toggle enable");
    CHECK(cf_add_clause(s, c2, 3) == 1 && s->stats.subsumed_clauses == 1 &&
              s->clauses_len == 1,
          "toggle c2 subsumed after enable");
    CHECK(cf_set_clause_subsumption(s, false), "toggle disable");
    CHECK(cf_add_clause(s, c2, 3) == 1 && s->stats.subsumed_clauses == 1 &&
              s->clauses_len == 2,
          "toggle c2 stored while disabled");
    CHECK(cf_set_clause_subsumption(s, true), "toggle re-enable");
    CHECK(cf_add_clause(s, c4, 4) == 1 && s->stats.subsumed_clauses == 2 &&
              s->clauses_len == 2,
          "toggle c4 subsumed after re-enable");
    cf_free(s);
  }
  /* binary simplification: (-1 2), (-2 3) imply (-1 3) by transitivity,
   * so exactly that clause is simplified and GC runs once (baseline
   * counters on this input: simplified=1, gc_runs=1, remaps=4) */
  {
    CfSolver* s = cf_new();
    CfOptions o = cf_options_library_default();
    const int32_t b1[] = {-1, 2};
    const int32_t b2[] = {-2, 3};
    const int32_t b3[] = {-1, 3};
    o.binary_implication_simplification = 1;
    cf_configure(s, &o);
    CHECK(s->binary_implication_simplification &&
              s->binary_implication_simplification_pending,
          "binsimp setter arms pending");
    CHECK(cf_add_clause(s, b1, 2) == 1, "binsimp add b1");
    CHECK(cf_add_clause(s, b2, 2) == 1, "binsimp add b2");
    CHECK(cf_add_clause(s, b3, 2) == 1, "binsimp add b3");
    CHECK(cf_solve(s) == CF_RESULT_SAT, "binsimp solve SAT");
    CHECK(s->stats.binary_clauses_simplified == 1, "binsimp simplified=%llu",
          (unsigned long long)s->stats.binary_clauses_simplified);
    CHECK(s->stats.garbage_collections == 1, "binsimp gc=%llu",
          (unsigned long long)s->stats.garbage_collections);
    CHECK(s->clauses_len == 2, "binsimp clauses left=%zu", s->clauses_len);
    CHECK(!s->binary_implication_simplification_pending, "binsimp pending cleared");
    CHECK(s->model.len == 3, "binsimp model len=%zu", s->model.len);
    cf_free(s);
  }
  /* attach of a non-learned clause arms pending even while disabled
   * (synsat.cpp:791); the disabled solve never consumes it */
  {
    CfSolver* s = cf_new();
    CfOptions o = cf_options_library_default();
    const int32_t b1[] = {1, 2};
    cf_configure(s, &o);
    CHECK(!s->binary_implication_simplification_pending, "pending initially 0");
    CHECK(cf_add_clause(s, b1, 2) == 1, "pending add");
    CHECK(s->binary_implication_simplification_pending, "attach arms pending");
    CHECK(cf_solve(s) == CF_RESULT_SAT, "pending solve SAT");
    CHECK(s->binary_implication_simplification_pending, "disabled keeps pending");
    CHECK(s->stats.binary_clauses_simplified == 0, "disabled never simplifies");
    cf_free(s);
  }
}

int main(void) {
  test_subsumption_gates();
  test_mt64();
  test_vec();
  test_luby();
  test_heap_ties();
  test_normalize();
  test_sha256();
  test_solve_smoke();
  printf("unit checks=%d failures=%d\n", checks, fails);
  int rc1 = oracle_main();
  int rc2 = extra_main();
  printf("oracle_main=%d extra_main=%d unit_fails=%d\n", rc1, rc2, fails);
  return (fails == 0 && rc1 == 0 && rc2 == 0) ? 0 : 1;
}
