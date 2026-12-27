/* cf_lrup.h - LRUP text/binary checker (C port of
 * certificates/lrup_check.{hpp,cpp}), semantics, messages, phi/lambda
 * counters, DEFINE+GAUSS aggregate caps and JSON-relevant result fields
 * mirror the C++ checker. The CLI drivers (cf_lrup_check_main.c) emit
 * the same JSON shape/order as certificates/lrup_check_main.cpp. */
#ifndef CFCERT_CF_LRUP_H
#define CFCERT_CF_LRUP_H

#include "cf_cnf.h"

#include <stdbool.h>
#if !defined(_WIN32)
#include <stdatomic.h> /* POSIX cancel flag below; MSVC cl defines
                         __STDC_NO_ATOMICS__, so _WIN32 (cfull pattern in
                         cf_main.c) uses a volatile long + Interlocked* */
#endif
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* Aggregate DEFINE+GAUSS budgets, single-sourced in lrup_check.hpp:
 * scanned clauses are charged once per database clause examined while
 * collecting relevant clauses for a distinct primitive set; evaluated
 * assignments once per (assignment, relevant clause) evaluation.
 * Exceeding either fails closed with cap_exceeded set. */
#define CF_MAX_GAUSS_AGGREGATE_SCANNED_CLAUSES 20000000ULL
#define CF_MAX_GAUSS_AGGREGATE_EVALUATED_ASSIGNMENTS 200000000ULL

/* Deadline/cancel plumbing: deadline_ms is a cf_now_ms() monotonic
 * millisecond deadline (0 = no deadline). cancel, when non-NULL, is
 * polled on the same cadence. Polling points mirror the C++ checker:
 * on entry, every 1024 text/steps records, and inside DEFINE+GAUSS on
 * the aggregate counters (every 1024 charges). Expiry fails closed with
 * message "deadline exceeded"; a fired cancel (when no deadline has
 * expired) with "cancelled". CfLrupResult.aborted/cancelled mirror the
 * DRUP result's discrimination; LRUP C++ encodes them in message only. */
/* Cancel token: a flag the caller sets from another thread. On POSIX it
 * is an atomic_bool (store with cf_cancel_set, or atomic_store directly);
 * on Windows a volatile long driven by Interlocked* inside cf_lrup.c
 * (same observable semantics as cfull's watchdog flag). */
#if defined(_WIN32)
typedef struct {
  volatile long flag;
} CfCancelFlag;
#else
typedef atomic_bool CfCancelFlag;
#endif
typedef const CfCancelFlag* CfCancelToken;

void cf_cancel_flag_init(CfCancelFlag* flag);
void cf_cancel_set(CfCancelFlag* flag);
bool cf_cancel_is_set(const CfCancelFlag* flag);

typedef struct {
  uint64_t deadline_ms;
  CfCancelToken cancel;
} CfDeadline;

#define CF_NO_DEADLINE ((CfDeadline){0, NULL})

uint64_t cf_now_ms(void);
uint64_t cf_deadline_from_now_ms(uint64_t delay_ms);
/* 0 = neither, 1 = deadline expired, 2 = cancelled (deadline wins ties,
 * mirroring DrupCheckResult's cancelled = cancel && !deadline). */
int cf_deadline_poll(const CfDeadline* deadline);

/* A caller-owned clause view, used for required exclusions. */
typedef struct {
  const int32_t* lits;
  size_t len;
} CfClauseRef;

/* In-memory LRUP step (relative references, mirroring synsat::LrupStep):
 * positive references are 1-based input clause ordinals, negative
 * references are minus the 1-based ordinal of a proof addition.
 * deletion != 0 marks a deletion step (literals/hints must be empty). */
typedef struct {
  const int32_t* literals;
  size_t n_literals;
  const int64_t* hints;
  size_t n_hints;
  int64_t deletion;
} CfLrupStep;

typedef struct {
  bool ok;
  bool refuted;
  size_t lemmas;
  size_t deletions;
  size_t failed_line;
  char message[256];
  bool cap_exceeded;
  char cap_name[64];
  bool aborted; /* deadline or cancel stopped the check (extension) */
  bool cancelled; /* aborted because the cancel token fired */
  /* Observational phi/lambda counters; never influence the verdict.
   * Definitions are exactly LrupCheckResult's in lrup_check.hpp. */
  size_t phi_lemmas_total;
  size_t lemmas_kept;
  uint64_t sum_lits_total;
  uint64_t sum_lits_kept;
  uint64_t sum_bytes_total;
  uint64_t sum_bytes_kept;
  uint64_t sum_work_total;
  uint64_t sum_work_kept;
  size_t phi_undefined;
  uint64_t encoded_proof_words;
  double phi_P;
  double phi_S;
  double phi_c;
  double lambda_expansion;
} CfLrupResult;

void cf_lrup_result_init(CfLrupResult* result);

/* Text LRUP checker (ASCII steps, DEFINE and GAUSS extensions included).
 * required may be NULL when n_required is 0, as in the C++ default. */
CfLrupResult cf_check_lrup(const CfCnf* cnf, FILE* proof,
                           const CfClauseRef* required, size_t n_required,
                           CfDeadline deadline);

/* Binary LRUP checker. Mirrors the C++ signature, which takes no
 * deadline: records are not polled, and DEFINE/GAUSS steps (which the
 * binary grammar cannot express) are rejected as invalid records. */
CfLrupResult cf_check_lrup_binary(const CfCnf* cnf, FILE* proof,
                                  const CfClauseRef* required, size_t n_required);

/* In-memory steps checker over one input CNF (relative references).
 * assumed lists 1-based addition ordinals stored without a RUP check;
 * it may be NULL when n_assumed is 0. The C++ base+extension split is
 * deferred to the cube slice; concatenate into one CfCnf meanwhile. */
CfLrupResult cf_check_lrup_steps(const CfCnf* cnf, const CfLrupStep* steps,
                                 size_t n_steps, const CfClauseRef* required,
                                 size_t n_required, const uint64_t* assumed,
                                 size_t n_assumed, CfDeadline deadline);

/* Iterator-fed form of cf_check_lrup_steps (the C++ LrupLog overload):
 * next() fills *out with a step whose arrays stay valid until the next
 * call and returns false at the end. This is what lets a chunked
 * CfLrupLog be checked without materialising a step vector. */
typedef struct {
  void* ctx;
  bool (*next)(void* ctx, CfLrupStep* out);
} CfLrupStepSource;

CfLrupResult cf_check_lrup_steps_source(const CfCnf* cnf, CfLrupStepSource source,
                                        const CfClauseRef* required, size_t n_required,
                                        const uint64_t* assumed, size_t n_assumed,
                                        CfDeadline deadline);

/* Absolute clause ID for a relative reference (input_clauses is the
 * input clause count): ref >= 0 stays ref, ref < 0 counts additions. */
uint64_t cf_lrup_clause_id(uint64_t input_clauses, int64_t reference);

#endif /* CFCERT_CF_LRUP_H */
