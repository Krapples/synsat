/* cf_drup.h - DRUP checker (C port of certificates/drup_check.{hpp,cpp}).
 * Forward mode: every lemma must be RUP (negate + unit propagation to a
 * conflict); on RUP failure a RAT fallback accepts the lemma when some
 * literal l of it is a RAT witness: for every clause D containing -l in
 * the current formula the resolvent (lemma \ {l}) u (D \ {-l}) is RUP
 * (tautological resolvents skipped; a root-true -l counts as an opposing
 * unit). RAT additions are satisfiability-preserving, not entailed, so a
 * RAT-only lemma never promotes a literal to the permanent root trail
 * and never sets a root conflict. Deletion lines drop the most recent
 * live clause with the same normalized literal set in both the
 * propagation database and the RAT opposing-clause index; deleting an
 * absent clause is a no-op. Hashing is only an index: exact literal
 * equality resolves collisions, so deletion replay matches the proof.
 * Root-level units persist after their clauses are deleted.
 *
 * Backward mode (cf_check_drup_backward) is a separate core-first cone
 * engine, RUP-only by design: it replays the proof to the first root
 * conflict, then RUP-checks only the lemmas the refutation depends on.
 * An unused bad lemma is accepted there; a RAT step in the core is
 * rejected. Without an empty clause it never reports ok.
 *
 * cf_check_drup_steps is the in-memory entry point (C++ check_drup_steps):
 * RUP-only, duplicate-free additions, and unless it refutes the CNF every
 * required clause must appear among its verified additions.
 *
 * Deadline/cancel plumbing (CfDeadline, from cf_lrup.h) mirrors the C++
 * checker: an entry poll before any CNF work, a poll every 1024 proof
 * records and inside RAT work, expiry aborting with aborted=true,
 * failed_lemma=0 and message "deadline exceeded" (or "cancelled" for a
 * cancel token firing before the deadline). The backward checker takes
 * no deadline, exactly like the C++ check_drup_backward.
 *
 * The CLI driver (cf_drup_check_main.c) emits the same JSON shape/order
 * and exit codes (0 only for a checked refutation, 1 reject, 2 usage /
 * open / parse error) as certificates/drup_check_main.cpp. */
#ifndef CFCERT_CF_DRUP_H
#define CFCERT_CF_DRUP_H

#include "cf_cnf.h"
#include "cf_lrup.h" /* CfDeadline, CfClauseRef */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* Per-lemma RAT work caps (fail closed), single-sourced in
 * certificates/drup_check.cpp (RupChecker): at most this many resolvent
 * RUP checks, and at most this many work units per lemma (occurrence
 * scans, resolvent literals and watch visits, plus one per check). */
#define CF_RAT_MAX_RESOLVENT_CHECKS 4096ULL
#define CF_RAT_MAX_WORK (1ULL << 24)

/* In-memory DRUP step (mirrors synsat::DrupStep): one lemma clause, or a
 * deletion of the named clause when deletion is true. literals may be
 * NULL only when n_literals is 0 (the empty clause). */
typedef struct {
  const int32_t* literals;
  size_t n_literals;
  bool deletion;
} CfDrupStep;

typedef struct {
  bool ok; /* every checked lemma was RUP or RAT (forward) / the cone
              checked RUP (backward) */
  bool refuted; /* the empty clause was derived */
  size_t lemmas; /* lemmas read (backward: records up to and past the
                    conflict, including post-conflict records) */
  size_t deletions; /* deletion lines that removed a clause */
  size_t failed_lemma; /* 1-based first failing lemma, 0 if none */
  size_t checked_lemmas; /* lemmas checked (backward: the refutation core) */
  size_t rat_steps; /* lemmas accepted by the RAT fallback (not RUP) */
  char message[256];
  bool aborted; /* deadline/cancel stopped the check before a verdict */
  bool cancelled; /* aborted because the cancel token fired */
  /* Observational phi counters; never influence the verdict. Definitions
   * are exactly DrupCheckResult's in drup_check.hpp (forward work model
   * and the backward construction-work model are kept separate). */
  size_t phi_lemmas_total;
  size_t lemmas_kept;
  uint64_t sum_lits_total;
  uint64_t sum_lits_kept;
  uint64_t sum_bytes_total;
  uint64_t sum_bytes_kept;
  uint64_t sum_work_total;
  uint64_t sum_work_kept;
  size_t phi_undefined;
  double phi_P;
  double phi_S;
  double phi_c;
  uint64_t backward_check_work; /* backward mode only */
} CfDrupResult;

void cf_drup_result_init(CfDrupResult* result);

/* Forward checker over a proof stream. */
CfDrupResult cf_check_drup(const CfCnf* cnf, FILE* proof, CfDeadline deadline);

/* Backward (core-first) cone checker; RUP-only, no deadline parameter,
 * mirroring the C++ signature. */
CfDrupResult cf_check_drup_backward(const CfCnf* cnf, FILE* proof);

/* In-memory steps checker (RUP-only); required may be NULL when
 * n_required is 0. */
CfDrupResult cf_check_drup_steps(const CfCnf* cnf, const CfDrupStep* steps,
                                 size_t n_steps, const CfClauseRef* required,
                                 size_t n_required);

#endif /* CFCERT_CF_DRUP_H */
