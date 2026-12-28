/* test_c_api.c - C API test (13B follow-up): transliteration of the
 * deleted C++ tests/test_c_api.cpp (recoverable at cea7a27) onto the
 * C17 bindings/synsat_c_api.h surface.
 *
 * Coverage carried over from the C++ original:
 *   - synsat_version / synsat_stats_size sanity;
 *   - incremental solve under all 6 reduce policies;
 *   - failed-handle poisoning latch (oversized variable scope);
 *   - synsat_copy_core size query + subset contents, cleared by SAT;
 *   - LRUP proof copy: repeatable/non-consuming, checked in memory
 *     against PHP(4,3) (cf_xgchk_check_lrup, the cfull_lib renamed
 *     checker copy -- see the macro block below);
 *   - LRUP unavailable on a non-LRUP handle, and enable-after-clauses
 *     poisoning;
 *   - DIMACS empty-clause contrast (loads and makes UNSAT);
 *   - legacy SynsatStats completeness (every word written);
 *   - sized core/diag stats: size query, 4-word header, canary
 *     guards, header-only and sub-header capacities, future
 *     want_schema, null/unknown/poisoned handles.
 *
 * Links synsat_c_api only (which PUBLIC-links cfull_lib). The LRUP
 * checker is the cf_xgchk_* renamed copy compiled into cfull_lib
 * (cfull/CMakeLists.txt), reached through the same macro-renaming
 * declarations test_cf_inprocess.c uses; linking cfcert_lib as well
 * would co-link cfull_lib+cfcert_lib, which is unsupported (their
 * duplicated cf_util/cf_dimacs/cf_lrup_log objects -- see
 * cfull/CMakeLists.txt). */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "synsat_c_api.h"

/* Renamed LRUP checker declarations (cfull_lib compiles cf_lrup.c
 * with every export renamed cf_xgchk_*; see cfull/CMakeLists.txt).
 * The cf_cnf_* link symbols come from cf_xor_gauss.c in cfull_lib. */
#define cf_cancel_flag_init cf_xgchk_cancel_flag_init
#define cf_cancel_set cf_xgchk_cancel_set
#define cf_cancel_is_set cf_xgchk_cancel_is_set
#define cf_now_ms cf_xgchk_now_ms
#define cf_deadline_from_now_ms cf_xgchk_deadline_from_now_ms
#define cf_deadline_poll cf_xgchk_deadline_poll
#define cf_lrup_clause_id cf_xgchk_lrup_clause_id
#define cf_lrup_result_init cf_xgchk_lrup_result_init
#define cf_check_lrup cf_xgchk_check_lrup
#define cf_check_lrup_binary cf_xgchk_check_lrup_binary
#define cf_check_lrup_steps cf_xgchk_check_lrup_steps
#define cf_check_lrup_steps_source cf_xgchk_check_lrup_steps_source
#include "cf_cnf.h"
#include "cf_lrup.h"
#undef cf_cancel_flag_init
#undef cf_cancel_set
#undef cf_cancel_is_set
#undef cf_now_ms
#undef cf_deadline_from_now_ms
#undef cf_deadline_poll
#undef cf_lrup_clause_id
#undef cf_lrup_result_init
#undef cf_check_lrup
#undef cf_check_lrup_binary
#undef cf_check_lrup_steps
#undef cf_check_lrup_steps_source
#include "cf_util.h" /* cfcert_tmpfile (tmpfile_s on Windows) */

_Static_assert(sizeof(SynsatStats) ==
                   SYNSAT_STATS_FIELD_COUNT * sizeof(uint64_t),
               "SynsatStats size");
_Static_assert(sizeof(SynsatCoreStats) == 22 * sizeof(uint64_t),
               "SynsatCoreStats size");
_Static_assert(sizeof(SynsatDiagStats) == 105 * sizeof(uint64_t),
               "SynsatDiagStats size");
_Static_assert(offsetof(SynsatCoreStats, stable_mode_ns) ==
                   21 * sizeof(uint64_t),
               "SynsatCoreStats stable_mode_ns offset");
_Static_assert(offsetof(SynsatDiagStats, ge_abstain_matrix_cap) ==
                   99 * sizeof(uint64_t),
               "SynsatDiagStats ge_abstain_matrix_cap offset");
_Static_assert(offsetof(SynsatDiagStats, propagate_ns) ==
                   100 * sizeof(uint64_t),
               "SynsatDiagStats propagate_ns offset");
_Static_assert(offsetof(SynsatDiagStats, phase_timing_enabled) ==
                   104 * sizeof(uint64_t),
               "SynsatDiagStats phase_timing_enabled offset");

#define CHECK_FAIL(...)                                                    \
  do {                                                                     \
    fprintf(stderr, "test_c_api: ");                                       \
    fprintf(stderr, __VA_ARGS__);                                          \
    fputc('\n', stderr);                                                   \
    return 1;                                                              \
  } while (0)

/* PHP(4,3) clause table shared by the LRUP round-trip: 4 pigeon
 * clauses of length 3, then 18 hole-pair clauses of length 2. */
enum { PHP43_VARS = 12, PHP43_CLAUSES = 22 };
static void build_php43(int lits[PHP43_CLAUSES][3], size_t lens[PHP43_CLAUSES]) {
  size_t n = 0;
  int p, h, q;
  for (p = 0; p < 4; ++p) {
    lits[n][0] = p * 3 + 1;
    lits[n][1] = p * 3 + 2;
    lits[n][2] = p * 3 + 3;
    lens[n++] = 3;
  }
  for (h = 0; h < 3; ++h)
    for (p = 0; p < 4; ++p)
      for (q = p + 1; q < 4; ++q) {
        lits[n][0] = -(p * 3 + h + 1);
        lits[n][1] = -(q * 3 + h + 1);
        lens[n++] = 2;
      }
}

static int test_policies(void) {
  int policy;
  for (policy = SYNSAT_REDUCE_LBD; policy <= SYNSAT_REDUCE_KISSAT; ++policy) {
    SynsatHandle* s = synsat_create(policy);
    const int clause[] = {1, 2};
    const int assumptions[] = {-1, -2};
    int model[2] = {0, 0};
    int ok = s != NULL && synsat_add_clause(s, clause, 2) &&
             synsat_solve(s, assumptions, 2) == SYNSAT_UNSAT &&
             synsat_solve(s, assumptions, 1) == SYNSAT_SAT &&
             synsat_copy_model(s, model, 2) == 2 && model[0] == -1 &&
             model[1] == 2;
    if (!ok) {
      synsat_destroy(s);
      CHECK_FAIL("C API incremental solve failed for policy %d", policy);
    }
    synsat_destroy(s);
  }
  return 0;
}

/* An oversized variable scope fails inside the solver; the handle must
 * be poisoned (later calls fail cleanly) rather than left half-grown. */
static int test_poison_latch(void) {
  SynsatHandle* s = synsat_create(0);
  const int clause[] = {1, 2};
  int ok;
  if (s == NULL) CHECK_FAIL("C API create failed (poison latch)");
  synsat_set_variable_scope(s, 100000000, 0, -1, -1);
  synsat_interrupt(s); /* still safe on a poisoned handle */
  synsat_clear_interrupt(s);
  ok = synsat_add_clause(s, clause, 2) == 0 &&
       synsat_solve(s, NULL, 0) == SYNSAT_UNKNOWN &&
       synsat_copy_model(s, NULL, 0) == 0 && synsat_variable_count(s) == 0;
  synsat_destroy(s);
  if (!ok) CHECK_FAIL("C API failed-handle poisoning did not latch");
  return 0;
}

/* synsat_copy_core: subset of the last assumptions behind an UNSAT
 * verdict, empty otherwise; size query must not copy when short. */
static int test_copy_core(void) {
  SynsatHandle* s = synsat_create(0);
  const int clause[] = {1, 2};
  const int both_false[] = {-1, -2};
  const int one_false[] = {-1};
  int core[2] = {0, 0};
  int ok;
  if (s == NULL) CHECK_FAIL("C API create failed (copy_core)");
  ok = synsat_add_clause(s, clause, 2) &&
       synsat_copy_core(s, NULL, 0) == 0 &&
       synsat_solve(s, both_false, 2) == SYNSAT_UNSAT &&
       synsat_copy_core(s, NULL, 0) == 2 &&
       synsat_copy_core(s, core, 1) == 2 /* required size, not copied */ &&
       synsat_copy_core(s, core, 2) == 2;
  if (!ok) {
    synsat_destroy(s);
    CHECK_FAIL("C API synsat_copy_core size query failed");
  }
  /* Order is not contractual; the C++ original sorted before comparing. */
  if (core[0] > core[1]) {
    int tmp = core[0];
    core[0] = core[1];
    core[1] = tmp;
  }
  if (core[0] != -2 || core[1] != -1) {
    synsat_destroy(s);
    CHECK_FAIL("C API synsat_copy_core {-1,-2} mismatch");
  }
  /* SAT afterwards clears the core; a no-assumption solve has none. */
  ok = synsat_solve(s, one_false, 1) == SYNSAT_SAT &&
       synsat_copy_core(s, NULL, 0) == 0 &&
       synsat_solve(s, NULL, 0) == SYNSAT_SAT &&
       synsat_copy_core(s, NULL, 0) == 0;
  synsat_destroy(s);
  if (!ok) CHECK_FAIL("C API synsat_copy_core not empty after SAT");
  return 0;
}

/* LRUP emptiness + checker round-trip: synsat_copy_lrup_proof must
 * verify in memory, be repeatable (non-consuming), and be empty
 * (required size 1) when LRUP was never enabled. */
static int test_lrup_roundtrip(void) {
  int lits[PHP43_CLAUSES][3];
  size_t lens[PHP43_CLAUSES];
  const int32_t* ptrs[PHP43_CLAUSES];
  size_t cnf_lens[PHP43_CLAUSES];
  SynsatHandle* s;
  CfCnf cnf;
  FILE* proof = NULL;
  char* buffer = NULL;
  char* again = NULL;
  CfLrupResult check;
  size_t required;
  size_t i;
  int ok;
  build_php43(lits, lens);
  s = synsat_create(0);
  if (s == NULL) CHECK_FAIL("C API create failed (LRUP round-trip)");
  synsat_enable_lrup(s); /* before any clause, instead of DRUP */
  ok = 1;
  for (i = 0; i < PHP43_CLAUSES; ++i)
    ok = ok && synsat_add_clause(s, lits[i], lens[i]) == 1;
  ok = ok && synsat_solve(s, NULL, 0) == SYNSAT_UNSAT;
  required = ok ? synsat_copy_lrup_proof(s, NULL, 0) : 0;
  if (!ok || synsat_copy_core(s, NULL, 0) != 0 /* root UNSAT: no assumptions */ ||
      required <= 1 || synsat_copy_lrup_proof(s, NULL, 0) != required) {
    synsat_destroy(s);
    CHECK_FAIL("C API LRUP setup/size query failed");
  }
  buffer = (char*)malloc(required);
  again = (char*)malloc(required);
  if (buffer == NULL || again == NULL ||
      synsat_copy_lrup_proof(s, buffer, required) != required ||
      synsat_copy_lrup_proof(s, again, required) != required ||
      memcmp(buffer, again, required) != 0 || buffer[required - 1] != '\0') {
    free(buffer);
    free(again);
    synsat_destroy(s);
    CHECK_FAIL("C API LRUP copy is not repeatable/non-consuming");
  }
  synsat_destroy(s);
  for (i = 0; i < PHP43_CLAUSES; ++i) {
    ptrs[i] = lits[i];
    cnf_lens[i] = lens[i];
  }
  cf_cnf_init(&cnf);
  if (!cf_cnf_from_clauses(ptrs, cnf_lens, PHP43_CLAUSES, -1, &cnf)) {
    free(buffer);
    free(again);
    CHECK_FAIL("C API LRUP checker CNF build failed");
  }
  proof = cfcert_tmpfile();
  if (proof == NULL || fwrite(buffer, 1, required - 1, proof) != required - 1) {
    if (proof != NULL) fclose(proof);
    cf_cnf_free(&cnf);
    free(buffer);
    free(again);
    CHECK_FAIL("C API LRUP proof tmpfile write failed");
  }
  rewind(proof);
  cf_xgchk_lrup_result_init(&check);
  check = cf_xgchk_check_lrup(&cnf, proof, NULL, 0, CF_NO_DEADLINE);
  fclose(proof);
  cf_cnf_free(&cnf);
  ok = check.ok && check.refuted;
  if (!ok)
    fprintf(stderr, "test_c_api: C API LRUP copy failed check_lrup: %s\n",
            check.message);
  free(buffer);
  free(again);
  if (!ok) return 1;
  return 0;
}

static int test_lrup_unavailable(void) {
  SynsatHandle* s = synsat_create(0);
  const int pos[] = {1};
  const int neg[] = {-1};
  int order_ok;
  int ok;
  if (s == NULL) CHECK_FAIL("C API create failed (LRUP unavailable)");
  /* The contradictory unit (-1) need not report 1 (root conflict), but
   * the formula is UNSAT either way. */
  order_ok = synsat_add_clause(s, pos, 1) == 1;
  (void)synsat_add_clause(s, neg, 1);
  ok = order_ok && synsat_solve(s, NULL, 0) == SYNSAT_UNSAT &&
       synsat_copy_lrup_proof(s, NULL, 0) == 1 /* LRUP not enabled */;
  if (!ok) {
    synsat_destroy(s);
    CHECK_FAIL("C API LRUP unavailable must be an empty proof (size 1)");
  }
  /* Enabling LRUP after clauses exist fails internally and poisons. */
  synsat_enable_lrup(s);
  ok = synsat_solve(s, NULL, 0) == SYNSAT_UNKNOWN &&
       synsat_copy_core(s, NULL, 0) == 0 &&
       synsat_copy_lrup_proof(s, NULL, 0) == 0;
  synsat_destroy(s);
  if (!ok) CHECK_FAIL("C API enable_lrup after clauses did not poison");
  return 0;
}

/* Empty-clause contrast (documented in synsat_c_api.h): an empty
 * clause via synsat_add_clause is a no-op (count 0 returns 0 here by
 * construction of the check below), but an empty clause in DIMACS
 * input loads and makes the solver UNSAT. */
static int test_dimacs_empty_clause(void) {
  SynsatHandle* s = synsat_create(0);
  int ok;
  if (s == NULL) CHECK_FAIL("C API create failed (DIMACS empty clause)");
  ok = synsat_load_dimacs_string(s, "p cnf 1 2\n1 0\n0\n") == 1 &&
       synsat_solve(s, NULL, 0) == SYNSAT_UNSAT;
  synsat_destroy(s);
  if (!ok) CHECK_FAIL("C API DIMACS empty clause must load and be UNSAT");
  return 0;
}

/* SynsatStats completeness: synsat_get_stats must write every field.
 * Prefill with 0xFF so any field the writer skips stays UINT64_MAX;
 * this fails if a field is added to the struct but not copied out. */
static int test_legacy_stats(void) {
  SynsatHandle* s = synsat_create(0);
  const int clause[] = {1, 2};
  SynsatStats stats;
  const uint64_t* words = (const uint64_t*)&stats;
  size_t i;
  int ok;
  if (s == NULL) CHECK_FAIL("C API create failed (legacy stats)");
  memset(&stats, 0xFF, sizeof(stats));
  ok = synsat_add_clause(s, clause, 2) &&
       synsat_solve(s, NULL, 0) == SYNSAT_SAT && synsat_get_stats(s, &stats);
  synsat_destroy(s);
  if (!ok) CHECK_FAIL("C API stats solve/get failed");
  for (i = 0; i < SYNSAT_STATS_FIELD_COUNT; ++i) {
    if (words[i] == UINT64_MAX)
      CHECK_FAIL("C API SynsatStats field %zu was not written", i);
  }
  if (stats.decisions == 0)
    CHECK_FAIL("C API stats.decisions unexpectedly zero after a solve");
  /* Final legacy field canary (adapted from the C++ original's
   * walk_improved check: the frozen 114-field layout ends at
   * ge_abstain_matrix_cap; the loop above already covers it). */
  if (stats.ge_abstain_matrix_cap == UINT64_MAX)
    CHECK_FAIL("C API SynsatStats last field was not written");
  return 0;
}

/* Sized core/diag API: size query, header, sentinel, canary/guard,
 * undersized/sub-header, future want_schema, null/poisoned/unknown. */
static int test_sized_stats(void) {
  SynsatHandle* s = synsat_create(0);
  const int clause[] = {1, 2};
  SynsatStats legacy;
  uint64_t buf[24];
  SynsatDiagStats diag;
  uint64_t small[8];
  uint64_t untouched[4];
  const SynsatCoreStats* core;
  size_t i;
  int ok;
  if (s == NULL) CHECK_FAIL("C API create failed (sized stats)");
  if (synsat_stats_schema_version(SYNSAT_STATS_KIND_CORE) != 1 ||
      synsat_stats_schema_version(SYNSAT_STATS_KIND_DIAG) != 1 ||
      synsat_stats_schema_version(99) != 0) {
    synsat_destroy(s);
    CHECK_FAIL("C API sized schema_version mismatch");
  }
  memset(&legacy, 0xFF, sizeof(legacy));
  ok = synsat_add_clause(s, clause, 2) &&
       synsat_solve(s, NULL, 0) == SYNSAT_SAT && synsat_get_stats(s, &legacy) &&
       synsat_get_stats_sized(s, SYNSAT_STATS_KIND_CORE, 0, NULL, 0) ==
           sizeof(SynsatCoreStats) &&
       synsat_get_stats_sized(s, SYNSAT_STATS_KIND_DIAG, 0, NULL, 0) ==
           sizeof(SynsatDiagStats) &&
       synsat_get_stats_sized(s, 99, 0, NULL, 0) == 0;
  if (!ok) {
    synsat_destroy(s);
    CHECK_FAIL("C API sized size query failed");
  }
  /* Full-size with guards after the struct: guards stay 0xA5..., every
   * struct word is overwritten. */
  {
    const uint64_t kGuard = UINT64_C(0xA5A5A5A5A5A5A5A5);
    for (i = 0; i < 24; ++i) buf[i] = kGuard;
    for (i = 0; i < 22; ++i) buf[i] = UINT64_MAX;
    ok = synsat_get_stats_sized(s, SYNSAT_STATS_KIND_CORE, 0, buf,
                                22 * sizeof(uint64_t)) ==
             sizeof(SynsatCoreStats) &&
         buf[0] == 1 && buf[1] == sizeof(SynsatCoreStats) && buf[2] == 22 &&
         buf[3] == 0 && buf[22] == kGuard && buf[23] == kGuard;
    if (!ok) {
      synsat_destroy(s);
      CHECK_FAIL("C API sized core header/guard mismatch");
    }
    for (i = 0; i < 22; ++i) {
      if (buf[i] == UINT64_MAX) {
        synsat_destroy(s);
        CHECK_FAIL("C API sized core word %zu not written", i);
      }
    }
    core = (const SynsatCoreStats*)buf;
    ok = core->conflicts == legacy.conflicts && core->learned == legacy.learned &&
         core->binary_propagations == legacy.binary_propagations &&
         core->search_ns == legacy.search_ns &&
         core->focused_mode_ns == legacy.focused_mode_ns &&
         core->stable_mode_ns == legacy.stable_mode_ns;
    if (!ok) {
      synsat_destroy(s);
      CHECK_FAIL("C API sized core values != legacy");
    }
    /* Diag values match legacy for sampled diag+scratch fields. */
    memset(&diag, 0, sizeof(diag));
    ok = synsat_get_stats_sized(s, SYNSAT_STATS_KIND_DIAG, 99, &diag,
                                sizeof(diag)) == sizeof(SynsatDiagStats) &&
         diag.schema_version == 1 && diag.struct_size == sizeof(diag) &&
         diag.field_count == 105 &&
         diag.watcher_visits == legacy.watcher_visits &&
         diag.slice_scan_steps == legacy.slice_scan_steps &&
         diag.walk_flips == legacy.walk_flips &&
         diag.sd0_census_enabled == legacy.sd0_census_enabled &&
         diag.ge_abstain_matrix_cap == legacy.ge_abstain_matrix_cap &&
         /* Diag-only phase timers: C API exposes no setter, so off-state
          * values stay zero (legacy 114-field layout is untouched). */
         diag.propagate_ns == 0 && diag.minimize_ns == 0 &&
         diag.reduce_database_ns == 0 && diag.garbage_collect_ns == 0 &&
         diag.phase_timing_enabled == 0;
    if (!ok) {
      synsat_destroy(s);
      CHECK_FAIL("C API sized diag (future want_schema) mismatch");
    }
    /* Header-only capacity: only the 4 header words written. */
    for (i = 0; i < 8; ++i) small[i] = UINT64_MAX;
    ok = synsat_get_stats_sized(s, SYNSAT_STATS_KIND_CORE, 0, small,
                                4 * sizeof(uint64_t)) ==
             sizeof(SynsatCoreStats) &&
         small[0] == 1 && small[3] == 0 && small[4] == UINT64_MAX;
    if (!ok) {
      synsat_destroy(s);
      CHECK_FAIL("C API sized header-only capacity mismatch");
    }
    /* Sub-header capacity: nothing written. */
    for (i = 0; i < 8; ++i) small[i] = UINT64_MAX;
    ok = synsat_get_stats_sized(s, SYNSAT_STATS_KIND_CORE, 0, small, 8) ==
             sizeof(SynsatCoreStats) &&
         small[0] == UINT64_MAX && small[4] == UINT64_MAX;
    if (!ok) {
      synsat_destroy(s);
      CHECK_FAIL("C API sized sub-header must write nothing");
    }
    /* Null / unknown kind: 0 and buffer untouched. */
    for (i = 0; i < 4; ++i) untouched[i] = kGuard;
    ok = synsat_get_stats_sized(NULL, SYNSAT_STATS_KIND_CORE, 0, untouched,
                                sizeof(untouched)) == 0 &&
         synsat_get_stats_sized(s, 99, 0, untouched, sizeof(untouched)) == 0 &&
         untouched[0] == kGuard;
    if (!ok) {
      synsat_destroy(s);
      CHECK_FAIL("C API sized null/unknown must write nothing");
    }
  }
  synsat_destroy(s);
  /* Poisoned handle: sized getter returns 0, buffer untouched. */
  {
    SynsatHandle* poisoned = synsat_create(0);
    uint64_t words[4] = {7, 7, 7, 7};
    if (poisoned == NULL) CHECK_FAIL("C API create failed (sized poisoned)");
    synsat_set_variable_scope(poisoned, 100000000, 0, -1, -1);
    ok = synsat_get_stats_sized(poisoned, SYNSAT_STATS_KIND_CORE, 0, words,
                                sizeof(words)) == 0 &&
         words[0] == 7;
    synsat_destroy(poisoned);
    if (!ok) CHECK_FAIL("C API sized poisoned handle must fail untouched");
  }
  return 0;
}

int main(void) {
  if (!synsat_version() || synsat_version()[0] == '\0' ||
      synsat_stats_size() != sizeof(SynsatStats)) {
    fprintf(stderr, "C API synsat_version/synsat_stats_size failed\n");
    return 1;
  }
  if (test_policies() != 0) return 1;
  if (test_poison_latch() != 0) return 1;
  if (test_copy_core() != 0) return 1;
  if (test_lrup_roundtrip() != 0) return 1;
  if (test_lrup_unavailable() != 0) return 1;
  if (test_dimacs_empty_clause() != 0) return 1;
  if (test_legacy_stats() != 0) return 1;
  if (test_sized_stats() != 0) return 1;
  printf("test_c_api: PASS\n");
  return 0;
}
