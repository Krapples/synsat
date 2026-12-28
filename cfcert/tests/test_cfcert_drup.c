/* test_cfcert_drup.c - cfcert DRUP checker tests. Ports the intent of
 * the C++ checker-level suites (tests/test_drup_backward.cpp hand
 * cases, tests/test_drup_deadline.cpp, tests/test_drup_rat.cpp and the
 * test_drup_hash_collision.cpp deletion logic) to the C API, plus the
 * in-memory cf_check_drup_steps contract. Expectations (messages,
 * counts, phi fields) were cross-checked against the C++
 * drup_check oracle on identical inputs.
 *
 * Not ported: the random solver-proof differential in
 * test_drup_backward.cpp (needs the C++ Solver producer, Phase 5) and
 * the threaded cancel-during-RAT timing case in test_drup_rat.cpp
 * (cfcert has no thread shim; the pre-set cancel token and a
 * deterministic deadline on an oversized RAT attempt cover the same
 * poll/abort paths). The string overloads have no C counterpart; the
 * FILE* (stream) path is exercised via tmpfiles throughout. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cf_drup.h"
#include "cf_util.h"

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

static FILE* tmp_from_string(const char* text) {
  FILE* f = cfcert_tmpfile();
  if (f == NULL) return NULL;
  fputs(text, f);
  rewind(f);
  return f;
}

static CfCnf load_cnf_from_string(const char* text, bool* ok_out) {
  CfCnf cnf;
  FILE* f = tmp_from_string(text);
  *ok_out = f != NULL && cf_cnf_load(f, &cnf);
  if (f) fclose(f);
  if (!*ok_out) cf_cnf_init(&cnf);
  return cnf;
}

static CfDrupResult check_forward(const CfCnf* cnf, const char* text,
                                  CfDeadline deadline) {
  FILE* f = tmp_from_string(text);
  CfDrupResult r;
  cf_drup_result_init(&r);
  if (f != NULL) {
    r = cf_check_drup(cnf, f, deadline);
    fclose(f);
  } else {
    CHECK(false, "tmpfile for forward proof");
  }
  return r;
}

static CfDrupResult check_backward(const CfCnf* cnf, const char* text) {
  FILE* f = tmp_from_string(text);
  CfDrupResult r;
  cf_drup_result_init(&r);
  if (f != NULL) {
    r = cf_check_drup_backward(cnf, f);
    fclose(f);
  } else {
    CHECK(false, "tmpfile for backward proof");
  }
  return r;
}

static bool refutes(const CfDrupResult* r) { return r->ok && r->refuted; }

static const char* XOR5_CNF = "p cnf 3 5\n1 2 0\n1 -2 0\n-1 2 0\n-1 -2 0\n1 2 3 0\n";
static const char* XOR4_CNF = "p cnf 2 4\n1 2 0\n1 -2 0\n-1 2 0\n-1 -2 0\n";

static void test_forward_hand(void) {
  bool loaded = false;
  CfCnf cnf = load_cnf_from_string(XOR5_CNF, &loaded);
  CHECK(loaded, "xor5 cnf load");
  CfDrupResult r = check_forward(&cnf, "1 0\n0\n", CF_NO_DEADLINE);
  CHECK(refutes(&r), "valid forward refutation msg=%s", r.message);
  CHECK(r.lemmas == 2 && r.checked_lemmas == 2 && r.deletions == 0 &&
            r.failed_lemma == 0 && r.rat_steps == 0,
        "valid forward counts lemmas=%zu checked=%zu", r.lemmas, r.checked_lemmas);
  CHECK(r.phi_lemmas_total == 2 && r.lemmas_kept == 2, "valid forward phi lemmas");
  CHECK(r.sum_lits_total == 1 && r.sum_lits_kept == 1, "valid forward phi lits");
  CHECK(r.phi_P == 1.0 && r.phi_S == 1.0 && r.phi_c == 1.0, "forward phi ratios");

  /* Deleting (1 2) makes unit 1 non-RUP (and non-RAT here). */
  r = check_forward(&cnf, "d 1 2 0\n1 0\n0\n", CF_NO_DEADLINE);
  CHECK(!r.ok && !r.refuted && r.failed_lemma == 1 && r.deletions == 1,
        "corrupted forward rejected del=%zu failed=%zu msg=%s", r.deletions,
        r.failed_lemma, r.message);
  CHECK(strcmp(r.message, "lemma is not RUP or RAT") == 0, "corrupted msg=%s",
        r.message);

  /* Accepted lemmas but no refutation: ok stays true forward. */
  r = check_forward(&cnf, "1 0\n", CF_NO_DEADLINE);
  CHECK(r.ok && !r.refuted && r.lemmas == 1, "no-empty forward ok/not-refuted");
  r = check_forward(&cnf, "0\n", CF_NO_DEADLINE);
  CHECK(!r.ok && r.failed_lemma == 1 &&
            strcmp(r.message, "empty clause is not RUP") == 0,
        "empty-without-conflict msg=%s", r.message);
  r = check_forward(&cnf, "", CF_NO_DEADLINE);
  CHECK(r.ok && !r.refuted && r.lemmas == 0, "empty proof forward");

  /* A step after the empty clause is rejected before counting. */
  r = check_forward(&cnf, "1 0\n0\n1 0\n", CF_NO_DEADLINE);
  CHECK(!r.ok && r.failed_lemma == 3 && r.lemmas == 2 &&
            strcmp(r.message, "unexpected step after the empty clause") == 0,
        "post-empty step failed=%zu lemmas=%zu msg=%s", r.failed_lemma, r.lemmas,
        r.message);

  /* Parser edges (stream semantics). */
  r = check_forward(&cnf, "1 x 0\n", CF_NO_DEADLINE);
  CHECK(!r.ok && strcmp(r.message, "unexpected character in clause text") == 0,
        "bad char msg=%s", r.message);
  r = check_forward(&cnf, "1x 0\n", CF_NO_DEADLINE);
  CHECK(!r.ok &&
            strcmp(r.message, "clause integers must be separated by whitespace") ==
                0,
        "separator msg=%s", r.message);
  r = check_forward(&cnf, "1\n", CF_NO_DEADLINE);
  CHECK(!r.ok &&
            strcmp(r.message, "clause text ends without a terminating 0") == 0,
        "unterminated clause msg=%s", r.message);
  r = check_forward(&cnf, "-2147483648 0\n", CF_NO_DEADLINE);
  CHECK(!r.ok && strcmp(r.message, "literal out of range") == 0,
        "range msg=%s", r.message);
  r = check_forward(&cnf, "p cnf 1 1\n0\n", CF_NO_DEADLINE);
  CHECK(!r.ok && strcmp(r.message, "unexpected problem line in clause text") == 0,
        "p-line msg=%s", r.message);
  r = check_forward(&cnf, "c comment\n1 0\n0\n", CF_NO_DEADLINE);
  CHECK(refutes(&r), "comment line proof msg=%s", r.message);
  r = check_forward(&cnf, "1-1 0\n", CF_NO_DEADLINE);
  CHECK(!r.ok &&
            strcmp(r.message, "clause integers must be separated by whitespace") ==
                0,
        "adjacent signed integers msg=%s", r.message);
  cf_cnf_free(&cnf);

  /* Duplicate clauses: deleting one copy keeps the other live; deleting
   * both copies (plus an absent third) then fails (test_solver_options). */
  CfCnf dup = load_cnf_from_string(
      "p cnf 3 5\n1 2 0\n1 2 0\n1 -2 0\n-1 3 0\n-1 -3 0\n", &loaded);
  CHECK(loaded, "dup cnf load");
  r = check_forward(&dup, "d 2 1 0\n1 0\n0\n", CF_NO_DEADLINE);
  CHECK(refutes(&r) && r.deletions == 1, "dup deletion keeps one copy del=%zu",
        r.deletions);
  r = check_forward(&dup, "d 2 1 0\nd 1 2 0\nd 1 2 0\n1 0\n0\n", CF_NO_DEADLINE);
  CHECK(!r.ok && r.deletions == 2 && r.failed_lemma == 1,
        "dup double deletion del=%zu failed=%zu msg=%s", r.deletions,
        r.failed_lemma, r.message);
  cf_cnf_free(&dup);
}

static void test_hash_collision_logic(void) {
  /* Logic of tests/test_drup_hash_collision.cpp re-pointed at the C
   * checker (exact-equality deletion; also run under a constant-hash
   * build of cf_drup.c when CF_TEST_CONSTANT_DRUP_HASH is defined). */
  bool loaded = false;
  CfCnf cnf = load_cnf_from_string(XOR5_CNF, &loaded);
  CHECK(loaded, "hash cnf load");
  CfDrupResult r = check_forward(&cnf, "d 1 2 0\n1 0\n0\n", CF_NO_DEADLINE);
  CHECK(!refutes(&r) && r.failed_lemma == 1,
        "colliding deletion corrupted trace accepted msg=%s", r.message);
  r = check_forward(&cnf, "d 99 0\n1 0\n0\n", CF_NO_DEADLINE);
  CHECK(refutes(&r) && r.deletions == 0, "absent deletion changed database");
  r = check_forward(&cnf, "d\n", CF_NO_DEADLINE);
  CHECK(!r.ok && strcmp(r.message, "deletion line ends without a terminating 0") ==
                     0,
        "unterminated deletion msg=%s", r.message);
  cf_cnf_free(&cnf);

  CfCnf units = load_cnf_from_string("p cnf 1 2\n1 0\n-1 0\n", &loaded);
  CHECK(loaded, "units cnf load");
  r = check_forward(&units, "1\nc comment inside a wrapped clause\n0\n0\n",
                    CF_NO_DEADLINE);
  CHECK(refutes(&r), "multiline comment proof msg=%s", r.message);
  cf_cnf_free(&units);
}

static void test_backward_hand(void) {
  bool loaded = false;
  CfCnf cnf = load_cnf_from_string(XOR5_CNF, &loaded);
  CHECK(loaded, "backward xor cnf load");
  CfDrupResult r = check_backward(&cnf, "1 0\n0\n");
  CHECK(refutes(&r) && r.checked_lemmas == 1 && r.lemmas == 2 && r.rat_steps == 0,
        "valid backward checked=%zu lemmas=%zu msg=%s", r.checked_lemmas, r.lemmas,
        r.message);
  r = check_backward(&cnf, "d 1 2 0\n1 0\n0\n");
  CHECK(!refutes(&r) && r.failed_lemma == 1 && r.deletions == 1,
        "backward used non-RUP failed=%zu msg=%s", r.failed_lemma, r.message);
  r = check_backward(&cnf, "d 99 0\n1 0\n0\n");
  CHECK(refutes(&r) && r.deletions == 0, "backward absent deletion");
  r = check_backward(&cnf, "1 0\n");
  CHECK(!r.ok && strcmp(r.message, "proof does not derive the empty clause") == 0,
        "backward no-empty msg=%s", r.message);
  r = check_backward(&cnf, "0\n");
  CHECK(!r.ok && r.failed_lemma == 1 &&
            strcmp(r.message, "empty clause is not RUP") == 0,
        "backward empty-no-conflict msg=%s", r.message);
  r = check_backward(&cnf, "d\n");
  CHECK(!r.ok, "backward unterminated deletion accepted");
  /* Steps after the empty clause lie outside the cone forward-accepted
   * backward (unlike forward mode). */
  r = check_backward(&cnf, "1 0\n0\n1 0\n");
  CHECK(refutes(&r) && r.lemmas == 3, "backward post-empty lemmas=%zu msg=%s",
        r.lemmas, r.message);
  cf_cnf_free(&cnf);

  /* Unused bad lemma: forward rejects, backward cone skips it. */
  CfCnf four = load_cnf_from_string(
      "p cnf 5 6\n1 2 0\n1 -2 0\n-1 2 0\n-1 -2 0\n-3 5 0\n-4 5 0\n", &loaded);
  CHECK(loaded, "backward four cnf load");
  CfDrupResult f = check_forward(&four, "3 4 0\n1 0\n0\n", CF_NO_DEADLINE);
  CHECK(!f.ok, "forward accepted unused bad lemma");
  r = check_backward(&four, "3 4 0\n1 0\n0\n");
  CHECK(refutes(&r) && r.checked_lemmas == 1 && r.lemmas == 3 && r.rat_steps == 0,
        "backward skipped unused lemma checked=%zu", r.checked_lemmas);
  CHECK(r.phi_lemmas_total == 2 && r.lemmas_kept == 1,
        "backward phi totals=%zu kept=%zu", r.phi_lemmas_total, r.lemmas_kept);
  cf_cnf_free(&four);

  /* Persistent root units on both engines. */
  CfCnf units = load_cnf_from_string("p cnf 3 4\n1 2 0\n-2 0\n-1 3 0\n-1 -3 0\n",
                                     &loaded);
  CHECK(loaded, "persistent cnf load");
  f = check_forward(&units, "d -2 0\n0\n", CF_NO_DEADLINE);
  CHECK(refutes(&f), "persistent forward msg=%s", f.message);
  r = check_backward(&units, "d -2 0\n0\n");
  CHECK(refutes(&r), "persistent backward msg=%s", r.message);
  cf_cnf_free(&units);

  CfCnf pair = load_cnf_from_string("p cnf 1 2\n1 0\n-1 0\n", &loaded);
  CHECK(loaded, "pair cnf load");
  r = check_backward(&pair, "1\nc comment inside a wrapped clause\n0\n0\n");
  CHECK(refutes(&r), "backward multiline comment msg=%s", r.message);
  cf_cnf_free(&pair);
}

static void test_rat(void) {
  bool loaded = false;
  CfCnf four = load_cnf_from_string(XOR4_CNF, &loaded);
  CHECK(loaded, "rat four cnf load");
  CfDrupResult r = check_forward(&four, "3 0\n1 0\n0\n", CF_NO_DEADLINE);
  CHECK(refutes(&r) && r.rat_steps == 1 && r.lemmas == 3 && r.checked_lemmas == 3,
        "fresh-unit RAT rat=%zu msg=%s", r.rat_steps, r.message);
  /* Backward is RUP-only but the RAT lemma is unused here: cone leniency
   * accepts with only the RUP core lemma checked. */
  CfDrupResult b = check_backward(&four, "3 0\n1 0\n0\n");
  CHECK(refutes(&b) && b.checked_lemmas == 1 && b.rat_steps == 0,
        "fresh-unit backward checked=%zu msg=%s", b.checked_lemmas, b.message);
  r = check_forward(&four, "1 0\n0\n", CF_NO_DEADLINE);
  CHECK(refutes(&r) && r.rat_steps == 0, "pure RUP rat_steps");
  cf_cnf_free(&four);

  /* Factoring burst miniature (test_drup_rat.cpp). */
  CfCnf burst = load_cnf_from_string(
      "p cnf 99 6\n-8 35 34 0\n-8 35 23 0\n-34 50 0\n-23 51 0\n8 40 0\n-35 41 0\n",
      &loaded);
  CHECK(loaded, "burst cnf load");
  r = check_forward(&burst,
                    "99 34 0\n99 23 0\n-99 -8 35 0\nd -8 35 34 0\nd -8 35 23 0\n",
                    CF_NO_DEADLINE);
  CHECK(r.ok && !r.refuted && r.rat_steps == 3 && r.lemmas == 3 && r.deletions == 2,
        "factoring burst rat=%zu lemmas=%zu del=%zu msg=%s", r.rat_steps, r.lemmas,
        r.deletions, r.message);
  cf_cnf_free(&burst);

  /* Tautological resolvent skipped. */
  CfCnf taut = load_cnf_from_string("p cnf 5 3\n-5 1 0\n-5 2 0\n-1 2 0\n", &loaded);
  CHECK(loaded, "taut cnf load");
  r = check_forward(&taut, "5 -1 0\n", CF_NO_DEADLINE);
  CHECK(r.ok && !r.refuted && r.rat_steps == 1, "taut resolvent RAT msg=%s",
        r.message);
  cf_cnf_free(&taut);

  /* Not RAT on its only literal. */
  CfCnf nonrat = load_cnf_from_string("p cnf 2 2\n1 2 0\n-1 2 0\n", &loaded);
  CHECK(loaded, "nonrat cnf load");
  r = check_forward(&nonrat, "-2 0\n", CF_NO_DEADLINE);
  CHECK(!r.ok && r.failed_lemma == 1 && r.rat_steps == 0, "non-RAT accepted");
  cf_cnf_free(&nonrat);

  /* Root-trail non-manufacture regression (test_drup_rat.cpp). */
  CfCnf root = load_cnf_from_string("p cnf 2 2\n1 2 0\n1 -2 0\n", &loaded);
  CHECK(loaded, "root-trail cnf load");
  r = check_forward(&root, "1 0\nd 1 0\nd 1 2 0\nd 1 -2 0\n-1 -2 0\n2 0\n0\n",
                    CF_NO_DEADLINE);
  CHECK(!r.ok && !r.refuted && r.failed_lemma == 3 && r.rat_steps == 1 &&
            r.deletions == 2,
        "RAT manufactured refutation failed=%zu rat=%zu del=%zu msg=%s",
        r.failed_lemma, r.rat_steps, r.deletions, r.message);
  cf_cnf_free(&root);
}

static void test_backward_rat_trace(void) {
  /* Burst clauses plus root units {-35} and {-40}. Lemmas 1, 2 and 4 are
   * RUP (through the originals and the units), lemma 3 {-99,-8,35} is
   * genuine RAT on -99, and lemma 5 {99,-34} is neither RUP nor RAT in
   * either engine: its resolvent through lemma 3, {-34,-8,35}, assigns
   * 8 (satisfying {8,40}) rather than falsifying it, so it is not RUP.
   * Both engines reject the trace (forward at lemma 5; backward because
   * no root conflict / empty clause is reached), with the backward phi
   * totals over the five replayed lemma items and no cone. Expectations
   * cross-checked against the C++ drup_check oracle. */
  bool loaded = false;
  CfCnf cnf = load_cnf_from_string(
      "p cnf 99 8\n-8 35 34 0\n-8 35 23 0\n-34 50 0\n-23 51 0\n8 40 0\n-35 41 "
      "0\n-35 0\n-40 0\n",
      &loaded);
  CHECK(loaded, "rat-trace cnf load");
  const char* proof = "99 34 0\n99 23 0\n-99 -8 35 0\n-99 0\n99 -34 0\n";
  CfDrupResult f = check_forward(&cnf, proof, CF_NO_DEADLINE);
  CHECK(!f.ok && !f.refuted && f.failed_lemma == 5 && f.rat_steps == 1 &&
            f.lemmas == 5 && f.lemmas_kept == 4,
        "rat-trace forward failed=%zu rat=%zu kept=%zu msg=%s", f.failed_lemma,
        f.rat_steps, f.lemmas_kept, f.message);
  CfDrupResult b = check_backward(&cnf, proof);
  CHECK(!b.ok && !b.refuted && b.failed_lemma == 0 && b.rat_steps == 0 &&
            b.phi_lemmas_total == 5 && b.lemmas_kept == 0 &&
            b.backward_check_work == 0,
        "rat-trace backward failed=%zu phi_total=%zu msg=%s", b.failed_lemma,
        b.phi_lemmas_total, b.message);
  CHECK(strcmp(b.message, "proof does not derive the empty clause") == 0,
        "rat-trace backward msg=%s", b.message);
  cf_cnf_free(&cnf);
}

static CfCnf build_repeated_cnf(size_t copies_a, size_t copies_b) {
  static const int32_t clause_a[] = {1, 2};
  static const int32_t clause_b[] = {-1, 2};
  size_t total = copies_a + copies_b;
  const int32_t** ptrs = (const int32_t**)malloc(total * sizeof(int32_t*));
  size_t* lens = (size_t*)malloc(total * sizeof(size_t));
  CfCnf cnf;
  cf_cnf_init(&cnf);
  if (ptrs == NULL || lens == NULL) {
    free(ptrs);
    free(lens);
    CHECK(false, "repeated cnf arrays");
    return cnf;
  }
  for (size_t i = 0; i < copies_a; i++) {
    ptrs[i] = clause_a;
    lens[i] = 2;
  }
  for (size_t i = 0; i < copies_b; i++) {
    ptrs[copies_a + i] = clause_b;
    lens[copies_a + i] = 2;
  }
  bool ok = cf_cnf_from_clauses(ptrs, lens, total, 2, &cnf);
  free(ptrs);
  free(lens);
  CHECK(ok, "repeated cnf build");
  return cnf;
}

static CfCnf build_sparse_repeated_cnf(size_t copies_a, size_t copies_b) {
  static const int32_t clause_a[] = {2000001, 2000002};
  static const int32_t clause_b[] = {-2000001, 2000002};
  size_t total = copies_a + copies_b;
  const int32_t** ptrs = (const int32_t**)malloc(total * sizeof(int32_t*));
  size_t* lens = (size_t*)malloc(total * sizeof(size_t));
  CfCnf cnf;
  cf_cnf_init(&cnf);
  if (ptrs == NULL || lens == NULL) {
    free(ptrs);
    free(lens);
    CHECK(false, "sparse repeated cnf arrays");
    return cnf;
  }
  for (size_t i = 0; i < copies_a; i++) {
    ptrs[i] = clause_a;
    lens[i] = 2;
  }
  for (size_t i = 0; i < copies_b; i++) {
    ptrs[copies_a + i] = clause_b;
    lens[copies_a + i] = 2;
  }
  bool ok = cf_cnf_from_clauses(ptrs, lens, total, 2000002, &cnf);
  free(ptrs);
  free(lens);
  CHECK(ok, "sparse repeated cnf build");
  return cnf;
}

static void test_sparse_watch_reuse(void) {
  /* Sparse-ID (>= dense limit) refutation in both engines: exercises the
   * sparse watch tables and, backward, the sparse slot/epoch watches.
   * Expectations cross-checked on the C++ drup_check oracle. */
  bool loaded = false;
  CfCnf cnf = load_cnf_from_string(
      "p cnf 2000003 5\n2000001 2000002 0\n2000001 -2000002 0\n-2000001 "
      "2000002 0\n-2000001 -2000002 0\n2000001 2000002 2000003 0\n",
      &loaded);
  CHECK(loaded, "sparse xor cnf load");
  CfDrupResult r =
      check_forward(&cnf, "2000001 0\n0\n", CF_NO_DEADLINE);
  CHECK(refutes(&r) && r.lemmas == 2 && r.checked_lemmas == 2 &&
            r.sum_work_total == 2,
        "sparse xor forward lemmas=%zu work=%llu msg=%s", r.lemmas,
        (unsigned long long)r.sum_work_total, r.message);
  r = check_backward(&cnf, "2000001 0\n0\n");
  CHECK(refutes(&r) && r.checked_lemmas == 1 && r.backward_check_work == 5,
        "sparse xor backward checked=%zu work=%llu msg=%s", r.checked_lemmas,
        (unsigned long long)r.backward_check_work, r.message);
  cf_cnf_free(&cnf);

  /* Watch move to a not-yet-watched sparse literal (creates a sparse
   * watch entry while the falsified list is being compacted), followed
   * by a kept entry that must still be assigned from the same list.
   * Lemma {2000001,2000002} is RUP: its check moves the first clause's
   * watch to 2000003, assigns 2000004 from the next entry, then
   * conflicts on {-2000003,-2000004}. Cross-checked on the oracle. */
  CfCnf move = load_cnf_from_string(
      "p cnf 2000004 3\n2000001 2000002 2000003 0\n2000001 2000004 "
      "0\n-2000003 -2000004 0\n",
      &loaded);
  CHECK(loaded, "sparse move cnf load");
  static const int32_t move_lemma[] = {2000001, 2000002};
  CfDrupStep move_step = {move_lemma, 2, false};
  CfClauseRef move_req = {move_lemma, 2};
  r = cf_check_drup_steps(&move, &move_step, 1, &move_req, 1);
  CHECK(r.ok && !r.refuted && r.lemmas == 1 && r.lemmas_kept == 1 &&
            r.sum_work_total == 4,
        "sparse move steps ok=%d kept=%zu work=%llu msg=%s", r.ok, r.lemmas_kept,
        (unsigned long long)r.sum_work_total, r.message);
  cf_cnf_free(&move);

  /* Sparse twin of test_rat_budget: the RAT resolvent checks run over
   * long sparse watch lists whose conflict tails must survive intact
   * for the next resolvent, until the 4096-check cap fails closed. */
  CfCnf repeated = build_sparse_repeated_cnf(5000, 5000);
  r = check_forward(&repeated, "2000001 0\n", CF_NO_DEADLINE);
  CHECK(!r.ok && !r.refuted && r.failed_lemma == 1 && r.rat_steps == 0 &&
            strcmp(r.message, "lemma is not RUP or RAT (RAT budget exceeded)") == 0,
        "sparse rat budget msg=%s", r.message);
  cf_cnf_free(&repeated);
}

static CfCnf build_sparse_chain_cnf(size_t n_vars, int32_t stride) {
  /* {V0}, {-Vi Vi+1}..., {-Vlast} with Vi = 2000001 + stride*i: a long
   * sparse implication chain that root-propagates to a conflict. */
  size_t nclauses = n_vars + 1;
  const int32_t** ptrs =
      (const int32_t**)malloc(nclauses * sizeof(int32_t*));
  size_t* lens = (size_t*)malloc(nclauses * sizeof(size_t));
  CfCnf cnf;
  cf_cnf_init(&cnf);
  if (ptrs == NULL || lens == NULL) {
    free(ptrs);
    free(lens);
    CHECK(false, "sparse chain cnf arrays");
    return cnf;
  }
  for (size_t i = 0; i < nclauses; i++) {
    int32_t* clause = (int32_t*)malloc(2 * sizeof(int32_t));
    if (clause == NULL) {
      for (size_t k = 0; k < i; k++) free((void*)ptrs[k]);
      free(ptrs);
      free(lens);
      CHECK(false, "sparse chain clause");
      return cnf;
    }
    if (i == 0) {
      clause[0] = 2000001;
      lens[i] = 1;
    } else if (i + 1 == nclauses) {
      clause[0] = -(2000001 + stride * (int32_t)(n_vars - 1));
      lens[i] = 1;
    } else {
      clause[0] = -(2000001 + stride * (int32_t)(i - 1));
      clause[1] = 2000001 + stride * (int32_t)i;
      lens[i] = 2;
    }
    ptrs[i] = clause;
  }
  bool ok = cf_cnf_from_clauses(ptrs, lens, nclauses,
                                2000001 + stride * (int32_t)(n_vars - 1), &cnf);
  for (size_t i = 0; i < nclauses; i++) free((void*)ptrs[i]);
  free(ptrs);
  free(lens);
  CHECK(ok, "sparse chain cnf build");
  return cnf;
}

static void test_sparse_index(void) {
  /* Sparse-index parity battery over variables at/above the dense
   * limit (and straddling it). Every expectation was verified
   * identically against the pre-index C checker and the C++ drup_check
   * oracle on the same inputs (verdict, exit class, failed position,
   * counters). */
  bool loaded = false;
  CfDrupResult r;

  /* Dense-limit boundary: 1048575 is the last dense variable,
   * 1048576 the first sparse one; one replay uses both tables. */
  CfCnf boundary = load_cnf_from_string(
      "p cnf 1048576 4\n1048575 1048576 0\n1048575 -1048576 0\n-1048575 "
      "1048576 0\n-1048575 -1048576 0\n",
      &loaded);
  CHECK(loaded, "sparse boundary cnf load");
  r = check_forward(&boundary, "1048576 0\n0\n", CF_NO_DEADLINE);
  CHECK(refutes(&r) && r.lemmas == 2 && r.checked_lemmas == 2,
        "sparse boundary forward refutes msg=%s", r.message);
  r = check_backward(&boundary, "1048576 0\n0\n");
  CHECK(refutes(&r) && r.checked_lemmas == 1,
        "sparse boundary backward refutes checked=%zu msg=%s",
        r.checked_lemmas, r.message);
  cf_cnf_free(&boundary);

  /* Sparse gap and INT32_MAX, the latter mixed with dense variable 1
   * in one replay. */
  CfCnf gap = load_cnf_from_string(
      "p cnf 2000000000 4\n2000001 2000000000 0\n2000001 -2000000000 "
      "0\n-2000001 2000000000 0\n-2000001 -2000000000 0\n",
      &loaded);
  CHECK(loaded, "sparse gap cnf load");
  r = check_forward(&gap, "2000001 0\n0\n", CF_NO_DEADLINE);
  CHECK(refutes(&r) && r.lemmas == 2, "sparse gap forward msg=%s", r.message);
  r = check_backward(&gap, "2000001 0\n0\n");
  CHECK(refutes(&r) && r.checked_lemmas == 1, "sparse gap backward msg=%s",
        r.message);
  cf_cnf_free(&gap);

  CfCnf huge = load_cnf_from_string(
      "p cnf 2147483647 4\n1 2147483647 0\n1 -2147483647 0\n-1 "
      "2147483647 0\n-1 -2147483647 0\n",
      &loaded);
  CHECK(loaded, "int32max cnf load");
  r = check_forward(&huge, "1 0\n0\n", CF_NO_DEADLINE);
  CHECK(refutes(&r) && r.lemmas == 2, "int32max forward msg=%s", r.message);
  r = check_backward(&huge, "1 0\n0\n");
  CHECK(refutes(&r) && r.checked_lemmas == 1, "int32max backward msg=%s",
        r.message);
  cf_cnf_free(&huge);

  /* RAT over sparse occurrence lists: a fresh sparse unit, and a
   * tautological-resolvent RAT lemma that backward (RUP-only, no empty
   * clause derived) rejects. */
  CfCnf xor4 = load_cnf_from_string(
      "p cnf 2000003 4\n2000001 2000002 0\n2000001 -2000002 "
      "0\n-2000001 2000002 0\n-2000001 -2000002 0\n",
      &loaded);
  CHECK(loaded, "sparse rat xor cnf load");
  r = check_forward(&xor4, "2000003 0\n2000001 0\n0\n", CF_NO_DEADLINE);
  CHECK(refutes(&r) && r.rat_steps == 1 && r.lemmas == 3,
        "sparse fresh RAT forward rat=%zu msg=%s", r.rat_steps, r.message);
  r = check_backward(&xor4, "2000003 0\n2000001 0\n0\n");
  CHECK(refutes(&r) && r.rat_steps == 0 && r.checked_lemmas == 1,
        "sparse fresh RAT backward checked=%zu msg=%s", r.checked_lemmas,
        r.message);

  /* Sparse deletion: corrupting (forward and backward fail at the same
   * lemma) and persistent root unit (accepted in both). */
  CfCnf xor5s = load_cnf_from_string(
      "p cnf 2000003 5\n2000001 2000002 0\n2000001 -2000002 "
      "0\n-2000001 2000002 0\n-2000001 -2000002 0\n2000001 2000002 "
      "2000003 0\n",
      &loaded);
  CHECK(loaded, "sparse del cnf load");
  r = check_forward(&xor5s, "d 2000001 2000002 0\n2000001 0\n0\n",
                    CF_NO_DEADLINE);
  CHECK(!r.ok && !r.refuted && r.failed_lemma == 1 && r.deletions == 1 &&
            strcmp(r.message, "lemma is not RUP or RAT") == 0,
        "sparse del forward failed=%zu del=%zu msg=%s", r.failed_lemma,
        r.deletions, r.message);
  r = check_backward(&xor5s, "d 2000001 2000002 0\n2000001 0\n0\n");
  CHECK(!r.ok && r.failed_lemma == 1 && r.deletions == 1 &&
            strcmp(r.message, "lemma is not RUP") == 0,
        "sparse del backward failed=%zu del=%zu msg=%s", r.failed_lemma,
        r.deletions, r.message);
  cf_cnf_free(&xor5s);

  CfCnf persist = load_cnf_from_string(
      "p cnf 2000003 4\n2000001 2000002 0\n-2000002 0\n-2000001 "
      "2000003 0\n-2000001 -2000003 0\n",
      &loaded);
  CHECK(loaded, "sparse persistent cnf load");
  r = check_forward(&persist, "d -2000002 0\n0\n", CF_NO_DEADLINE);
  CHECK(refutes(&r) && r.lemmas == 1, "sparse persistent forward msg=%s",
        r.message);
  r = check_backward(&persist, "d -2000002 0\n0\n");
  CHECK(refutes(&r) && r.checked_lemmas == 0,
        "sparse persistent backward checked=%zu msg=%s", r.checked_lemmas,
        r.message);
  cf_cnf_free(&persist);

  /* Steps API over sparse ids: RUP lemma with its required exclusion
   * present, a RAT-only lemma rejected (steps are RUP-only), and a
   * corrupting sparse deletion failing the next lemma. */
  static const int32_t sparse_one[] = {2000001};
  static const int32_t sparse_three[] = {2000003};
  static const int32_t sparse_pair[] = {2000001, 2000002};
  CfDrupStep step_one = {sparse_one, 1, false};
  CfDrupStep step_rat = {sparse_three, 1, false};
  CfDrupStep step_delete = {sparse_pair, 2, true};
  CfClauseRef req_one = {sparse_one, 1};
  CfClauseRef req_three = {sparse_three, 1};
  r = cf_check_drup_steps(&xor4, &step_one, 1, &req_one, 1);
  CHECK(r.ok && !r.refuted && r.lemmas == 1 && r.lemmas_kept == 1,
        "sparse steps RUP ok msg=%s", r.message);
  r = cf_check_drup_steps(&xor4, &step_rat, 1, &req_three, 1);
  CHECK(!r.ok && r.failed_lemma == 1 && r.rat_steps == 0,
        "sparse steps RAT rejected failed=%zu msg=%s", r.failed_lemma,
        r.message);
  CfDrupStep step_del_then_one[2] = {step_delete, step_one};
  r = cf_check_drup_steps(&xor4, step_del_then_one, 2, NULL, 0);
  CHECK(!r.ok && r.failed_lemma == 1 && r.deletions == 1,
        "sparse steps deletion failed=%zu del=%zu msg=%s", r.failed_lemma,
        r.deletions, r.message);
  cf_cnf_free(&xor4);

  /* Tautological-resolvent RAT and non-RAT sparse lemmas. */
  CfCnf taut = load_cnf_from_string(
      "p cnf 2000005 3\n-2000005 2000001 0\n-2000005 2000002 "
      "0\n-2000001 2000002 0\n",
      &loaded);
  CHECK(loaded, "sparse taut cnf load");
  r = check_forward(&taut, "2000005 -2000001 0\n", CF_NO_DEADLINE);
  CHECK(r.ok && !r.refuted && r.rat_steps == 1 && r.lemmas == 1,
        "sparse taut RAT forward rat=%zu msg=%s", r.rat_steps, r.message);
  r = check_backward(&taut, "2000005 -2000001 0\n");
  CHECK(!r.ok && !r.refuted && r.failed_lemma == 0 &&
            strcmp(r.message, "proof does not derive the empty clause") == 0,
        "sparse taut backward msg=%s", r.message);
  cf_cnf_free(&taut);

  CfCnf nonrat = load_cnf_from_string(
      "p cnf 2000002 2\n2000001 2000002 0\n-2000001 2000002 0\n", &loaded);
  CHECK(loaded, "sparse nonrat cnf load");
  r = check_forward(&nonrat, "-2000002 0\n", CF_NO_DEADLINE);
  CHECK(!r.ok && r.failed_lemma == 1 && r.rat_steps == 0 &&
            strcmp(r.message, "lemma is not RUP or RAT") == 0,
        "sparse nonrat forward msg=%s", r.message);
  r = check_backward(&nonrat, "-2000002 0\n");
  CHECK(!r.ok && r.failed_lemma == 0 &&
            strcmp(r.message, "proof does not derive the empty clause") == 0,
        "sparse nonrat backward msg=%s", r.message);
  cf_cnf_free(&nonrat);

  /* Long sparse chains: many distinct sparse variables force repeated
   * index growth/rehash; strides 1000 and 65536 (same low bits) probe
   * clustering. The chain root-propagates to a conflict, so the empty
   * clause alone refutes in both engines. */
  CfCnf chain = build_sparse_chain_cnf(200, 1000);
  r = check_forward(&chain, "0\n", CF_NO_DEADLINE);
  CHECK(refutes(&r) && r.lemmas == 1, "sparse chain200 forward msg=%s",
        r.message);
  r = check_backward(&chain, "0\n");
  CHECK(refutes(&r) && r.lemmas == 1 && r.checked_lemmas == 0,
        "sparse chain200 backward checked=%zu msg=%s", r.checked_lemmas,
        r.message);
  cf_cnf_free(&chain);

  CfCnf stride = build_sparse_chain_cnf(64, 65536);
  r = check_forward(&stride, "0\n", CF_NO_DEADLINE);
  CHECK(refutes(&r) && r.lemmas == 1, "sparse stride64 forward msg=%s",
        r.message);
  r = check_backward(&stride, "0\n");
  CHECK(refutes(&r) && r.lemmas == 1 && r.checked_lemmas == 0,
        "sparse stride64 backward checked=%zu msg=%s", r.checked_lemmas,
        r.message);
  cf_cnf_free(&stride);

  /* Chain without the closing unit: the empty clause is not RUP. */
  CfCnf open_chain = load_cnf_from_string(
      "p cnf 2001001 2\n2000001 0\n-2000001 2001001 0\n", &loaded);
  CHECK(loaded, "sparse open chain load");
  r = check_forward(&open_chain, "0\n", CF_NO_DEADLINE);
  CHECK(!r.ok && r.failed_lemma == 1 &&
            strcmp(r.message, "empty clause is not RUP") == 0,
        "sparse open chain forward msg=%s", r.message);
  r = check_backward(&open_chain, "0\n");
  CHECK(!r.ok && r.failed_lemma == 1 &&
            strcmp(r.message, "empty clause is not RUP") == 0,
        "sparse open chain backward msg=%s", r.message);
  cf_cnf_free(&open_chain);
}

static void test_rat_budget(void) {
  /* 5000 copies each of {1,2} and {-1,2}: lemma {1} needs 5000 resolvent
   * checks, exceeding the 4096 cap; fail closed with the budget message. */
  CfCnf cnf = build_repeated_cnf(5000, 5000);
  CfDrupResult r = check_forward(&cnf, "1 0\n", CF_NO_DEADLINE);
  CHECK(!r.ok && !r.refuted && r.failed_lemma == 1 && r.rat_steps == 0 &&
            strcmp(r.message, "lemma is not RUP or RAT (RAT budget exceeded)") == 0,
        "rat budget msg=%s", r.message);
  cf_cnf_free(&cnf);
}

static bool is_abort(const CfDrupResult* r) {
  return r->aborted && !r->ok && !r->refuted && r->failed_lemma == 0 &&
         !r->cancelled && strcmp(r->message, "deadline exceeded") == 0;
}

static bool is_cancelled(const CfDrupResult* r) {
  return r->aborted && r->cancelled && !r->ok && !r->refuted &&
         r->failed_lemma == 0 && strcmp(r->message, "cancelled") == 0;
}

static void test_deadline_cancel(void) {
  bool loaded = false;
  CfCnf cnf = load_cnf_from_string(XOR5_CNF, &loaded);
  CHECK(loaded, "deadline cnf load");
  CfDeadline past;
  past.deadline_ms = 1;
  past.cancel = NULL;
  CfDrupResult r = check_forward(&cnf, "1 0\n0\n", past);
  CHECK(is_abort(&r), "past deadline abort msg=%s", r.message);

  CfDeadline future;
  future.deadline_ms = cf_deadline_from_now_ms(60000);
  future.cancel = NULL;
  r = check_forward(&cnf, "1 0\n0\n", future);
  CHECK(refutes(&r) && !r.aborted, "future deadline verifies");

  CfCnf nonrat = load_cnf_from_string("p cnf 2 2\n1 2 0\n-1 2 0\n", &loaded);
  CHECK(loaded, "deadline nonrat cnf load");
  r = check_forward(&nonrat, "-2 0\n", future);
  CHECK(!r.ok && !r.aborted && r.failed_lemma == 1 && r.rat_steps == 0,
        "non-RUP under future deadline msg=%s", r.message);
  cf_cnf_free(&nonrat);

  CfCancelFlag cancel;
  cf_cancel_flag_init(&cancel);
  CfDeadline with_cancel;
  with_cancel.deadline_ms = cf_deadline_from_now_ms(60000);
  with_cancel.cancel = &cancel;
  r = check_forward(&cnf, "1 0\n0\n", with_cancel);
  CHECK(refutes(&r) && !r.cancelled && r.message[0] == '\0',
        "unset cancel verifies");
  cf_cancel_set(&cancel);
  r = check_forward(&cnf, "1 0\n0\n", with_cancel);
  CHECK(is_cancelled(&r), "pre-set cancel msg=%s", r.message);

  CfCancelFlag unset;
  cf_cancel_flag_init(&unset);
  CfDeadline past_unset;
  past_unset.deadline_ms = 1;
  past_unset.cancel = &unset;
  r = check_forward(&cnf, "1 0\n0\n", past_unset);
  CHECK(is_abort(&r), "past deadline wins over unset cancel");

  /* RAT proof under past/future deadlines (entry poll). */
  CfCnf four = load_cnf_from_string(XOR4_CNF, &loaded);
  CHECK(loaded, "deadline four cnf load");
  r = check_forward(&four, "3 0\n1 0\n0\n", past);
  CHECK(is_abort(&r), "past-deadline RAT abort");
  r = check_forward(&four, "3 0\n1 0\n0\n", future);
  CHECK(refutes(&r) && r.rat_steps == 1 && !r.aborted, "future-deadline RAT");
  cf_cnf_free(&four);
  cf_cnf_free(&cnf);

  /* Mid-proof expiry: 250k add/delete pairs ahead of the refutation. */
  CfCnf xor5 = load_cnf_from_string(XOR5_CNF, &loaded);
  CHECK(loaded, "mid-proof cnf load");
  FILE* f = cfcert_tmpfile();
  CHECK(f != NULL, "mid-proof tmpfile");
  if (f != NULL) {
    for (int i = 0; i < 250000; i++) fputs("1 2 0\nd 1 2 0\n", f);
    fputs("1 0\n0\n", f);
    rewind(f);
    CfDeadline soon;
    soon.deadline_ms = cf_deadline_from_now_ms(2);
    soon.cancel = NULL;
    r = cf_check_drup(&xor5, f, soon);
    fclose(f);
    CHECK(is_abort(&r), "mid-proof deadline abort msg=%s", r.message);
    CHECK(r.lemmas < 250000 && r.deletions < 250000,
          "mid-proof abort scanned whole proof lemmas=%zu del=%zu", r.lemmas,
          r.deletions);
  }
  cf_cnf_free(&xor5);

  /* Oversized RAT attempt under a short deadline aborts distinctly
   * (during CNF loading or inside RAT polling) instead of running to
   * its 4096-check budget verdict. */
  CfCnf big = build_repeated_cnf(50000, 50000);
  CfDeadline short_dl;
  short_dl.deadline_ms = cf_deadline_from_now_ms(2);
  short_dl.cancel = NULL;
  r = check_forward(&big, "1 0\n", short_dl);
  CHECK(is_abort(&r) && r.lemmas <= 1, "oversized RAT deadline abort lemmas=%zu msg=%s",
        r.lemmas, r.message);
  cf_cnf_free(&big);
}

static void test_steps(void) {
  bool loaded = false;
  CfCnf cnf = load_cnf_from_string("p cnf 1 2\n1 0\n-1 0\n", &loaded);
  CHECK(loaded, "steps cnf load");
  static const int32_t one[] = {1};
  static const int32_t two[] = {2};
  static const int32_t zero_lit[] = {0};
  static const int32_t clause_99[] = {99};
  CfDrupStep lemma_one = {one, 1, false};
  CfDrupStep deletion_99 = {clause_99, 1, true};
  CfDrupStep empty_step = {NULL, 0, false};
  CfDrupResult r = cf_check_drup_steps(&cnf, &lemma_one, 1, NULL, 0);
  CHECK(r.ok && !r.refuted && r.lemmas == 1, "steps lemma ok msg=%s", r.message);

  CfClauseRef req_one = {one, 1};
  r = cf_check_drup_steps(&cnf, &lemma_one, 1, &req_one, 1);
  CHECK(r.ok && !r.refuted, "steps required present");
  CfClauseRef req_two = {two, 1};
  r = cf_check_drup_steps(&cnf, &lemma_one, 1, &req_two, 1);
  CHECK(!r.ok && strcmp(r.message, "proof is missing a required cube exclusion") ==
                     0,
        "steps required missing msg=%s", r.message);

  CfDrupStep steps_refute[3] = {lemma_one, deletion_99, empty_step};
  r = cf_check_drup_steps(&cnf, steps_refute, 3, &req_one, 1);
  CHECK(refutes(&r) && r.deletions == 0 && r.lemmas == 2,
        "steps refutation del=%zu lemmas=%zu msg=%s", r.deletions, r.lemmas,
        r.message);
  r = cf_check_drup_steps(&cnf, steps_refute, 3, &req_two, 1);
  CHECK(refutes(&r), "steps required covered by refutation");

  CfClauseRef req_bad = {zero_lit, 1};
  r = cf_check_drup_steps(&cnf, &lemma_one, 1, &req_bad, 1);
  CHECK(!r.ok && strcmp(r.message, "invalid required exclusion literal") == 0,
        "steps bad required msg=%s", r.message);

  CfDrupStep bad_step = {zero_lit, 1, false};
  r = cf_check_drup_steps(&cnf, &bad_step, 1, NULL, 0);
  CHECK(!r.ok && r.failed_lemma == 1 &&
            strcmp(r.message, "invalid proof literal") == 0,
        "steps bad literal msg=%s", r.message);
  cf_cnf_free(&cnf);

  /* RUP-only: a RAT-only clause must not count as a verified exclusion,
   * and the steps entry point rejects it outright. */
  CfCnf four = load_cnf_from_string(XOR4_CNF, &loaded);
  CHECK(loaded, "steps four cnf load");
  static const int32_t three[] = {3};
  CfDrupStep rat_step = {three, 1, false};
  CfClauseRef req_three = {three, 1};
  r = cf_check_drup_steps(&four, &rat_step, 1, &req_three, 1);
  CHECK(!r.ok && r.failed_lemma == 1 && r.rat_steps == 0,
        "steps RAT rejected failed=%zu rat=%zu msg=%s", r.failed_lemma, r.rat_steps,
        r.message);
  cf_cnf_free(&four);

  /* Invalid CNF literal through the in-memory builder. */
  static const int32_t bad_lit[] = {0};
  const int32_t* bad_clauses[1] = {bad_lit};
  size_t bad_lens[1] = {1};
  CfCnf bad;
  CHECK(cf_cnf_from_clauses(bad_clauses, bad_lens, 1, 1, &bad), "bad cnf build");
  r = cf_check_drup_steps(&bad, &lemma_one, 1, NULL, 0);
  CHECK(!r.ok && strcmp(r.message, "invalid CNF literal") == 0,
        "steps bad cnf msg=%s", r.message);
  cf_cnf_free(&bad);

  /* Worker-proof cases from tests/test_solver_options.cpp. */
  CfCnf worker = load_cnf_from_string("p cnf 2 2\n1 2 0\n1 -2 0\n", &loaded);
  CHECK(loaded, "worker cnf load");
  CfDrupStep checked_one = {one, 1, false};
  CfDrupStep checked_two = {two, 1, false};
  CfDrupStep delete_one = {one, 1, true};
  CfClauseRef req12[2] = {{one, 1}, {two, 1}};
  r = cf_check_drup_steps(&worker, &checked_one, 1, &req_one, 1);
  CHECK(r.ok && !r.refuted, "worker required {1} present");
  r = cf_check_drup_steps(&worker, &checked_one, 1, req12, 2);
  CHECK(!r.ok && strcmp(r.message, "proof is missing a required cube exclusion") ==
                     0,
        "worker required {1},{2} msg=%s", r.message);
  r = cf_check_drup_steps(&worker, &checked_two, 1, &req_two, 1);
  CHECK(!r.ok && r.failed_lemma == 1, "worker non-RUP exclusion rejected");
  r = cf_check_drup_steps(&worker, &delete_one, 1, &req_one, 1);
  CHECK(!r.ok && r.deletions == 0, "worker deletion counts no exclusion");
  cf_cnf_free(&worker);

  CfCnf empty_cover = load_cnf_from_string("p cnf 1 2\n1 0\n-1 0\n", &loaded);
  CHECK(loaded, "empty-cover cnf load");
  r = cf_check_drup_steps(&empty_cover, &empty_step, 1, &req_two, 1);
  CHECK(refutes(&r), "worker empty clause covers required");
  cf_cnf_free(&empty_cover);

  static const int32_t int_min_lit[] = {INT32_MIN};
  const int32_t* min_clauses[1] = {int_min_lit};
  CfCnf minbad;
  CHECK(cf_cnf_from_clauses(min_clauses, bad_lens, 1, 1, &minbad),
        "intmin cnf build");
  r = cf_check_drup_steps(&minbad, NULL, 0, NULL, 0);
  CHECK(!r.ok && strcmp(r.message, "invalid CNF literal") == 0,
        "steps INT_MIN cnf msg=%s", r.message);
  cf_cnf_free(&minbad);
}

int main(void) {
  test_forward_hand();
  test_hash_collision_logic();
  test_backward_hand();
  test_rat();
  test_backward_rat_trace();
  test_sparse_watch_reuse();
  test_sparse_index();
  test_rat_budget();
  test_deadline_cancel();
  test_steps();
  printf("cfcert drup checks=%d failures=%d\n", checks, fails);
  return fails == 0 ? 0 : 1;
}
