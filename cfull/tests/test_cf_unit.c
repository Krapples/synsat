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

/* ---- lazy Phase 2a storage + progress observer (Astra follow-up #3) ---- */
static void* lazy_fail_malloc(size_t n) { (void)n; return NULL; }
static void* lazy_fail_calloc(size_t a, size_t b) { (void)a; (void)b; return NULL; }
static void* lazy_fail_realloc(void* p, size_t n) { (void)p; (void)n; return NULL; }

static void test_lazy_storage(void) {
  printf("test_lazy_storage\n");
  /* Reserve allocates none of the lazy arrays; defaults read through. */
  {
    CfSolver* s = cf_new();
    CHECK(s != NULL, "lazy cf_new");
    CHECK(cf_ensure_variable(s, 1000, true) == CF_OK, "lazy ensure 1000");
    CHECK(s->variable_scope == NULL && s->variable_scope_len == 0,
          "scope absent after reserve len=%zu ptr=%p", s->variable_scope_len,
          (void*)s->variable_scope);
    CHECK(s->core_seen.data == NULL && s->core_seen.len == 0, "core_seen absent after reserve");
    CHECK(s->assumption_seen.data == NULL && s->assumption_seen.len == 0,
          "assumption_seen absent after reserve");
    CHECK(s->level_seen.data == NULL && s->level_seen.len == 0,
          "level_seen absent after reserve");
    CHECK(s->assumption_by_level.data == NULL && s->assumption_by_level.len == 0,
          "assumption_by_level absent after reserve");
    const int32_t c1[] = {1, 2};
    const int32_t c2[] = {-1, 2};
    CHECK(cf_add_clause(s, c1, 2) == 1, "lazy add c1");
    CHECK(cf_add_clause(s, c2, 2) == 1, "lazy add c2");
    CHECK(cf_solve(s) == CF_RESULT_SAT, "lazy plain SAT");
    CHECK(s->variable_scope_len == 0, "scope still absent after plain SAT");
    CHECK(s->core_seen.len == 0 && s->assumption_seen.len == 0,
          "stamps still absent after plain SAT core=%zu assump=%zu",
          s->core_seen.len, s->assumption_seen.len);
    CHECK(s->level_seen.len < (size_t)s->variable_count,
          "level_seen depth-sized not var-sized len=%zu", s->level_seen.len);
    /* Late scope after a solve allocates the prefix once, gap defaults. */
    CHECK(cf_set_variable_scope(s, 1000, CF_ROLE_AUXILIARY, 9, 3) == CF_OK,
          "late scope var1000");
    CHECK(s->variable_scope_len == 1000, "scope prefix sized len=%zu", s->variable_scope_len);
    CHECK(s->variable_scope[999].role == CF_ROLE_AUXILIARY &&
              s->variable_scope[999].gate == 9 && s->variable_scope[999].row == 3,
          "late scope stored");
    CHECK(s->variable_scope[0].role == CF_ROLE_UNKNOWN &&
              s->variable_scope[0].gate == -1 && s->variable_scope[0].row == -1,
          "gap scope defaults Unknown/-1/-1");
    CHECK(cf_solve(s) == CF_RESULT_SAT, "re-solve after late scope SAT");
    cf_free(s);
  }
  /* Plain UNSAT at the root conflict skips the core walk entirely. */
  {
    CfSolver* s = cf_new();
    CHECK(cf_ensure_variable(s, 100, true) == CF_OK, "lazy ensure 100 (plain)");
    const int32_t c[4][2] = {{1, 2}, {1, -2}, {-1, 2}, {-1, -2}};
    for (int i = 0; i < 4; i++) CHECK(cf_add_clause(s, c[i], 2) == 1, "plain add %d", i);
    CHECK(cf_solve(s) == CF_RESULT_UNSAT, "plain-shape UNSAT");
    CHECK(s->assumption_core.len == 0, "plain UNSAT core empty");
    CHECK(s->core_seen.len == 0 && s->assumption_seen.len == 0,
          "plain UNSAT walk skipped core_len=%zu assump_len=%zu",
          s->core_seen.len, s->assumption_seen.len);
    cf_free(s);
  }
  /* First assumption walk sizes stamps to the variable count; level
   * storage stays depth-sized. */
  {
    CfSolver* s = cf_new();
    CHECK(cf_ensure_variable(s, 100, true) == CF_OK, "lazy ensure 100 (assump)");
    const int32_t c1[] = {1, 2};
    const int32_t c2[] = {-1, 2};
    CHECK(cf_add_clause(s, c1, 2) == 1, "assump add c1");
    CHECK(cf_add_clause(s, c2, 2) == 1, "assump add c2");
    const int32_t a[] = {-1, -2};
    CHECK(cf_solve_with_assumptions(s, a, 2) == CF_RESULT_UNSAT, "assume {-1,-2} UNSAT");
    CHECK(s->core_seen.len == 100, "core_seen sized on first walk len=%zu", s->core_seen.len);
    CHECK(s->assumption_seen.len == 200, "assumption_seen sized on first use len=%zu",
          s->assumption_seen.len);
    /* {-1} opens level 1; {-2} is already false there, so depth is 2. */
    CHECK(s->assumption_by_level.len == 2, "assumption_by_level depth-sized len=%zu",
          s->assumption_by_level.len);
    CHECK(s->level_seen.len <= 3 && s->level_seen.len < (size_t)s->variable_count,
          "level_seen depth-sized len=%zu", s->level_seen.len);
    CHECK(s->assumption_core.len == 2, "core len=%zu", s->assumption_core.len);
    cf_free(s);
  }
  /* Rollback with absent allocations: a failed ensure fabricates no
   * lazy prefix entries and leaves the sticky terminal error set. */
  {
    CfSolver* s = cf_new();
    CHECK(cf_set_variable_scope(s, 3, CF_ROLE_GATE_OPERATION, 1, 2) == CF_OK,
          "rollback seed scope");
    CHECK(s->variable_count == 3 && s->variable_scope_len == 3, "rollback seed state");
    void* (*save_malloc)(size_t) = cfp_malloc;
    void* (*save_calloc)(size_t, size_t) = cfp_calloc;
    void* (*save_realloc)(void*, size_t) = cfp_realloc;
    cfp_malloc = lazy_fail_malloc;
    cfp_calloc = lazy_fail_calloc;
    cfp_realloc = lazy_fail_realloc;
    CfStatus st = cf_ensure_variable(s, 50, true);
    cfp_malloc = save_malloc;
    cfp_calloc = save_calloc;
    cfp_realloc = save_realloc;
    CHECK(st == CF_OOM, "failed ensure reports OOM st=%d", (int)st);
    CHECK(s->variable_count == 3, "rollback keeps count=%d", (int)s->variable_count);
    CHECK(s->variable_scope_len == 3, "rollback keeps scope_len=%zu", s->variable_scope_len);
    CHECK(s->core_seen.len == 0 && s->core_seen.data == NULL, "rollback core absent");
    CHECK(s->assumption_seen.len == 0 && s->assumption_seen.data == NULL,
          "rollback assumption stamps absent");
    CHECK(s->level_seen.len == 0, "rollback level_seen absent len=%zu", s->level_seen.len);
    CHECK(s->assumption_by_level.len == 0, "rollback assumption_by_level absent len=%zu",
          s->assumption_by_level.len);
    CHECK(s->terminal_error, "rollback failure is sticky terminal");
    cf_free(s);
  }
}

typedef struct {
  CfSolver* solver;
  uint64_t fire_conflicts[8];
  int fires;
  uint64_t last_now;
  bool mono_ok;
  bool sane_ok;
  int reentry_result;
  bool reentry_done;
} CfObserverProbe;

static void cf_observer_probe(void* ctx, CfProgressSnapshot snap) {
  CfObserverProbe* p = (CfObserverProbe*)ctx;
  if (p->fires < 8) p->fire_conflicts[p->fires] = snap.conflicts;
  p->fires++;
  if (snap.now_ns < p->last_now) p->mono_ok = false;
  p->last_now = snap.now_ns;
  if (snap.learned > snap.conflicts || snap.decisions == 0) p->sane_ok = false;
  if (p->solver != NULL && !p->reentry_done) {
    p->reentry_done = true;
    p->reentry_result = cf_solve(p->solver); /* must be rejected pre-state-change */
  }
}

static CfSolver* make_php_solver(int holes, int pigeons) {
  CfSolver* s = cf_new();
  int32_t clause[64];
  for (int p = 0; p < pigeons; p++) {
    int n = 0;
    for (int h = 0; h < holes; h++) clause[n++] = p * holes + h + 1;
    cf_add_clause(s, clause, (size_t)n);
  }
  for (int h = 0; h < holes; h++)
    for (int p = 0; p < pigeons; p++)
      for (int q = p + 1; q < pigeons; q++) {
        clause[0] = -(p * holes + h + 1);
        clause[1] = -(q * holes + h + 1);
        cf_add_clause(s, clause, 2);
      }
  return s;
}

static void test_progress_observer(void) {
  printf("test_progress_observer\n");
  CfSolver* s = make_php_solver(11, 12);
  CHECK(s != NULL, "observer cf_new php");
  CfObserverProbe probe;
  memset(&probe, 0, sizeof(probe));
  probe.solver = s;
  probe.mono_ok = true;
  probe.sane_ok = true;
  probe.reentry_result = 999;
  /* Enabled: fires exactly at 4096 multiples; reentry rejected. */
  cf_set_progress_observer(s, cf_observer_probe, &probe);
  cf_set_limits(s, 20000, 0);
  int r = cf_solve(s);
  CHECK(r == CF_RESULT_UNKNOWN, "observer php capped UNKNOWN r=%d", r);
  CHECK(s->stats.conflicts == 20000, "observer conflicts=%llu",
        (unsigned long long)s->stats.conflicts);
  CHECK(probe.fires == 4, "observer fires=%d want 4", probe.fires);
  for (int i = 0; i < 4 && i < probe.fires; i++)
    CHECK(probe.fire_conflicts[i] == (uint64_t)(4096 * (i + 1)),
          "observer fire[%d]=%llu want %d", i,
          (unsigned long long)probe.fire_conflicts[i], 4096 * (i + 1));
  CHECK(probe.reentry_result == CF_PROP_CONFIG,
        "observer reentry rejected r=%d", probe.reentry_result);
  CHECK(probe.mono_ok && probe.sane_ok, "observer snapshots sane/monotonic");
  /* Disabled: >9000 further conflicts, zero firings (one NULL compare). */
  cf_set_progress_observer(s, NULL, NULL);
  probe.fires = 0;
  cf_set_limits(s, 9000, 0);
  r = cf_solve(s);
  CHECK(r == CF_RESULT_UNKNOWN, "observer disabled capped UNKNOWN r=%d", r);
  CHECK(probe.fires == 0, "disabled observer fired %d times", probe.fires);
  CHECK(s->stats.conflicts == 29000, "disabled conflicts=%llu",
        (unsigned long long)s->stats.conflicts);
  /* Re-registering re-arms at current conflicts + 4096 exactly. */
  cf_set_progress_observer(s, cf_observer_probe, &probe);
  probe.fires = 0;
  cf_set_limits(s, 5000, 0);
  r = cf_solve(s);
  CHECK(r == CF_RESULT_UNKNOWN, "observer re-armed UNKNOWN r=%d", r);
  CHECK(probe.fires == 1 && probe.fire_conflicts[0] == 33096,
        "re-armed fire count=%d first=%llu want 33096", probe.fires,
        (unsigned long long)(probe.fires > 0 ? probe.fire_conflicts[0] : 0ULL));
  cf_free(s);
}

/* Mode-switching lifecycle (13B follow-up #18a): transliterated from
 * the deleted C++ tests/test_solver_options.cpp
 * mode_switching_lifecycle() (cea7a27) onto CfOptions +
 * CfStats.mode_switches. PHP(8,7) is UNSAT and, with mode switching
 * on, takes ~6.8k conflicts (default 1000-conflict first phase),
 * far past the default first phase while still solving in well
 * under a second. The bounded runs make the mechanism assertions
 * trajectory-robust rather than dependent on the exact total
 * conflict count:
 *   - tiny first phase (1 conflict): the switch condition is checked
 *     at focused-mode restarts, which fire every few conflicts on
 *     PHP, so at least one switch occurs well inside a
 *     5000-conflict budget;
 *   - huge first phase (10^6 conflicts) under the same
 *     5000-conflict budget: the switch condition (conflicts since
 *     phase start >= 10^6) is unreachable whatever the trajectory,
 *     so exactly zero switches occur and the run stops UNKNOWN at
 *     the budget (the unbounded huge-phase solve needs >5000
 *     conflicts).
 * counter_budgets cases are all mode_switches:0 and do not cover
 * the switching branch. */
static CfSolver* make_mode_php87(const CfOptions* o, int* bad_add) {
  CfSolver* s = cf_new();
  int32_t clause[16];
  int p, h, q, n;
  *bad_add = 0;
  if (s == NULL) return NULL;
  if (cf_configure(s, o) != CF_OK) {
    cf_free(s);
    return NULL;
  }
  for (p = 0; p < 8; p++) {
    n = 0;
    for (h = 0; h < 7; h++) clause[n++] = p * 7 + h + 1;
    if (cf_add_clause(s, clause, (size_t)n) < 0) *bad_add = 1;
  }
  for (h = 0; h < 7; h++)
    for (p = 0; p < 8; p++)
      for (q = p + 1; q < 8; q++) {
        clause[0] = -(p * 7 + h + 1);
        clause[1] = -(q * 7 + h + 1);
        if (cf_add_clause(s, clause, 2) < 0) *bad_add = 1;
      }
  return s;
}

static void test_mode_switching_lifecycle(void) {
  uint64_t tiny_switches = 0;
  printf("test_mode_switching_lifecycle\n");
  /* Library-default variant (focused VMTF): every focused conflict
   * is VMTF-searched, across switches. */
  {
    CfOptions o = cf_options_library_default();
    int bad_add = 0;
    CfSolver* s;
    uint64_t conflicts, stable, focused_vmtf, switches;
    int r;
    o.mode_switching = 1; /* library default first phase: 1000 */
    s = make_mode_php87(&o, &bad_add);
    CHECK(s != NULL, "mode-switch default cf_new/configure");
    if (s == NULL) return;
    CHECK(!bad_add, "mode-switch default php87 adds");
    r = cf_solve(s);
    conflicts = s->stats.conflicts;
    stable = s->stats.stable_conflicts;
    focused_vmtf = s->stats.focused_vmtf_conflicts;
    switches = s->stats.mode_switches;
    printf("  mode-switch default: conflicts=%llu switches=%llu stable=%llu "
           "focused_vmtf=%llu\n",
           (unsigned long long)conflicts, (unsigned long long)switches,
           (unsigned long long)stable, (unsigned long long)focused_vmtf);
    CHECK(r == CF_RESULT_UNSAT, "mode-switch default PHP(8,7) UNSAT r=%d", r);
    CHECK(conflicts > 1000,
          "mode-switch default must pass the default first phase conflicts=%llu",
          (unsigned long long)conflicts);
    CHECK(switches >= 1, "mode-switch default first phase must switch switches=%llu",
          (unsigned long long)switches);
    CHECK(focused_vmtf == conflicts - stable - 1 || focused_vmtf == conflicts - stable,
          "mode-switch default VMTF must cover every focused conflict "
          "focused=%llu conflicts=%llu stable=%llu",
          (unsigned long long)focused_vmtf, (unsigned long long)conflicts,
          (unsigned long long)stable);
    cf_free(s);
  }
  /* VSIDS-focused variant (the CLI default): no focused conflict is
   * VMTF. */
  {
    CfOptions o = cf_options_library_default();
    int bad_add = 0;
    CfSolver* s;
    int r;
    o.mode_focused_vmtf = 0;
    o.mode_stable_only = 0;
    o.mode_switching = 1;
    s = make_mode_php87(&o, &bad_add);
    CHECK(s != NULL, "mode-switch VSIDS cf_new/configure");
    if (s == NULL) return;
    CHECK(!bad_add, "mode-switch VSIDS php87 adds");
    r = cf_solve(s);
    printf("  mode-switch VSIDS: conflicts=%llu switches=%llu focused_vmtf=%llu\n",
           (unsigned long long)s->stats.conflicts,
           (unsigned long long)s->stats.mode_switches,
           (unsigned long long)s->stats.focused_vmtf_conflicts);
    CHECK(r == CF_RESULT_UNSAT, "mode-switch VSIDS PHP(8,7) UNSAT r=%d", r);
    CHECK(s->stats.focused_vmtf_conflicts == 0 && s->stats.mode_switches >= 1,
          "mode-switch VSIDS must not count VMTF across switches focused=%llu "
          "switches=%llu",
          (unsigned long long)s->stats.focused_vmtf_conflicts,
          (unsigned long long)s->stats.mode_switches);
    cf_free(s);
  }
  /* VMTF-focused variant: every focused (non-stable) conflict is
   * searched with the VMTF queue, across mode switches. */
  {
    CfOptions o = cf_options_library_default();
    int bad_add = 0;
    CfSolver* s;
    uint64_t conflicts, stable, focused_vmtf, switches;
    int r;
    o.mode_focused_vmtf = 1;
    o.mode_stable_only = 0;
    o.mode_switching = 1;
    s = make_mode_php87(&o, &bad_add);
    CHECK(s != NULL, "mode-switch VMTF cf_new/configure");
    if (s == NULL) return;
    CHECK(!bad_add, "mode-switch VMTF php87 adds");
    r = cf_solve(s);
    conflicts = s->stats.conflicts;
    stable = s->stats.stable_conflicts;
    focused_vmtf = s->stats.focused_vmtf_conflicts;
    switches = s->stats.mode_switches;
    printf("  mode-switch VMTF: conflicts=%llu switches=%llu stable=%llu "
           "focused_vmtf=%llu\n",
           (unsigned long long)conflicts, (unsigned long long)switches,
           (unsigned long long)stable, (unsigned long long)focused_vmtf);
    CHECK(r == CF_RESULT_UNSAT, "mode-switch VMTF PHP(8,7) UNSAT r=%d", r);
    CHECK(switches >= 1, "mode-switch VMTF run must switch switches=%llu",
          (unsigned long long)switches);
    CHECK(focused_vmtf > 0 && conflicts - stable - focused_vmtf <= 1,
          "mode-switch VMTF must cover every focused conflict focused=%llu "
          "conflicts=%llu stable=%llu",
          (unsigned long long)focused_vmtf, (unsigned long long)conflicts,
          (unsigned long long)stable);
    cf_free(s);
  }
  /* Tiny first phase. The C++ fixture calls
   * set_first_mode_phase_conflicts() on the library-default (VMTF)
   * variant; the C port has no such setter -- cf_configure forwards
   * first_mode_phase_conflicts only on the VSIDS path (cf_solver.c
   * guard !mode_focused_vmtf), and the VSIDS trajectory solves
   * PHP(8,7) inside the 5000 budget, which would break the bounded
   * pair's UNKNOWN premise. Assign the mode_conflicts field directly
   * (the exact field the C++ setter writes; this test already
   * inspects solver internals) to keep the default-variant
   * trajectory. */
  {
    CfOptions o = cf_options_library_default();
    int bad_add = 0;
    CfSolver* s;
    o.mode_focused_vmtf = 1;
    o.mode_switching = 1;
    s = make_mode_php87(&o, &bad_add);
    CHECK(s != NULL, "mode-switch tiny cf_new/configure");
    if (s == NULL) return;
    CHECK(!bad_add, "mode-switch tiny php87 adds");
    s->mode_conflicts = 1; /* set_first_mode_phase_conflicts(1) */
    cf_set_limits(s, 5000, 0);
    (void)cf_solve(s); /* UNSAT within budget, or UNKNOWN at the cap */
    tiny_switches = s->stats.mode_switches;
    printf("  mode-switch tiny: conflicts=%llu switches=%llu\n",
           (unsigned long long)s->stats.conflicts,
           (unsigned long long)tiny_switches);
    CHECK(tiny_switches >= 1,
          "mode-switch tiny first phase must switch almost immediately switches=%llu",
          (unsigned long long)tiny_switches);
    cf_free(s);
  }
  {
    CfOptions o = cf_options_library_default();
    int bad_add = 0;
    CfSolver* s;
    int r;
    o.mode_focused_vmtf = 1;
    o.mode_switching = 1;
    s = make_mode_php87(&o, &bad_add);
    CHECK(s != NULL, "mode-switch huge cf_new/configure");
    if (s == NULL) return;
    CHECK(!bad_add, "mode-switch huge php87 adds");
    s->mode_conflicts = 1000000; /* set_first_mode_phase_conflicts(10^6) */
    cf_set_limits(s, 5000, 0);
    r = cf_solve(s);
    printf("  mode-switch huge: conflicts=%llu switches=%llu r=%d\n",
           (unsigned long long)s->stats.conflicts,
           (unsigned long long)s->stats.mode_switches, r);
    CHECK(r == CF_RESULT_UNKNOWN,
          "mode-switch huge first phase must still be running at the 5000 budget r=%d",
          r);
    CHECK(s->stats.mode_switches == 0,
          "mode-switch huge first phase cannot switch within 5000 conflicts "
          "switches=%llu",
          (unsigned long long)s->stats.mode_switches);
    CHECK(s->stats.conflicts == 5000,
          "mode-switch bounded run must stop exactly at the conflict budget "
          "conflicts=%llu",
          (unsigned long long)s->stats.conflicts);
    cf_free(s);
  }
  CHECK(tiny_switches > 0, "mode-switch tiny phase switches strictly earlier than huge");
}

/* F1 regression (team audit r1-correctness): GC under the scope reduce
 * policy swapped scope_meta to the compact buffer without syncing
 * scope_meta_cap, so the next learned clause wrote one entry past the
 * compact allocation (heap-buffer-overflow, php109 --reduce scope
 * --conflicts 20000: ASan WRITE at cf_solver.c cf_compute_clause_metadata
 * via cf_attach_clause). Deterministic cover: php109 under scope policy
 * at a 20000-conflict cap -- GC must run, solving must continue past the
 * first GC (learned clauses keep attaching), the cap verdict is UNKNOWN,
 * and the scope_meta ptr/len/cap triple must be consistent afterwards.
 * Under ASan the pre-fix code aborts inside cf_solve; the cap/len checks
 * pin the invariant without relying on the crash. */
static void test_scope_gc_regression(void) {
  printf("test_scope_gc_regression\n");
  CfSolver* s = cf_new();
  CHECK(s != NULL, "scope-gc cf_new");
  CfOptions o = cf_options_library_default();
  o.reduce_policy = CF_RED_SCOPE;
  o.conflict_limit = 20000;
  CHECK(cf_configure(s, &o) == CF_OK, "scope-gc configure");
  const int holes = 9, pigeons = 10;
  int32_t clause[64];
  int bad_add = 0;
  for (int p = 0; p < pigeons; p++) {
    int n = 0;
    for (int h = 0; h < holes; h++) clause[n++] = p * holes + h + 1;
    if (cf_add_clause(s, clause, (size_t)n) < 0) bad_add = 1;
  }
  for (int h = 0; h < holes; h++)
    for (int p = 0; p < pigeons; p++)
      for (int q = p + 1; q < pigeons; q++) {
        clause[0] = -(p * holes + h + 1);
        clause[1] = -(q * holes + h + 1);
        if (cf_add_clause(s, clause, 2) < 0) bad_add = 1;
      }
  CHECK(!bad_add, "scope-gc php109 adds");
  int r = cf_solve(s);
  CHECK(r == CF_RESULT_UNKNOWN, "scope-gc capped UNKNOWN r=%d", r);
  CHECK(!s->terminal_error, "scope-gc terminal_error clear");
  CHECK(s->stats.conflicts == 20000, "scope-gc conflicts=%llu",
        (unsigned long long)s->stats.conflicts);
  CHECK(s->stats.garbage_collections > 0, "scope-gc GC ran gc=%llu",
        (unsigned long long)s->stats.garbage_collections);
  CHECK(s->stats.learned > 1000, "scope-gc learned past GC=%llu",
        (unsigned long long)s->stats.learned);
  CHECK(s->scope_meta_len == s->clauses_len, "scope-gc meta len=%zu clauses=%zu",
        s->scope_meta_len, s->clauses_len);
  CHECK(s->scope_meta_cap >= s->clauses_len, "scope-gc meta cap=%zu clauses=%zu",
        s->scope_meta_cap, s->clauses_len);
  CHECK(s->scope_meta_cap >= s->scope_meta_len, "scope-gc meta cap>=len %zu>=%zu",
        s->scope_meta_cap, s->scope_meta_len);
  cf_free(s);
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
  test_lazy_storage();
  test_progress_observer();
  test_mode_switching_lifecycle();
  test_scope_gc_regression();
  printf("unit checks=%d failures=%d\n", checks, fails);
  int rc1 = oracle_main();
  int rc2 = extra_main();
  printf("oracle_main=%d extra_main=%d unit_fails=%d\n", rc1, rc2, fails);
  return (fails == 0 && rc1 == 0 && rc2 == 0) ? 0 : 1;
}
