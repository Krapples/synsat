/* cf_util.h - internal shared helpers for cfcert (not installed):
 * checked allocation growth, integer parsing with std::from_chars
 * semantics, whitespace tokenisation over " \t\r" (the delimiters of
 * certificates/lrup_check.cpp token()), a buffered line reader with
 * std::getline semantics, and the canonical-clause byte count used by
 * the phi counters. */
#ifndef CFCERT_CF_UTIL_H
#define CFCERT_CF_UTIL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* fopen_s on Windows (C4996 under /WX), plain fopen elsewhere. */
FILE* cfcert_fopen(const char* path, const char* mode);
FILE* cfcert_tmpfile(void); /* tmpfile_s on Windows, tmpfile elsewhere */

/* Checked growth through cfp_realloc (cf_allocator.h): buffers grown
 * here are released via cfp_free. Failure leaves data and cap unchanged
 * (realloc contract), exactly as the former plain-realloc version. */
bool cfcert_grow(void** data, size_t* cap, size_t need, size_t elem);
bool cfcert_reserve_bytes(void** data, size_t* cap, size_t need_bytes);

bool cfcert_valid_literal(int32_t literal);
int32_t cfcert_lit_var(int32_t literal); /* caller ensures valid */
int cfcert_cmp_i32(const void* a, const void* b);
void cfcert_sort_dedup_i32(int32_t* data, size_t len, size_t* out_len);
int cfcert_cmp_clause(const int32_t* a, size_t an, const int32_t* b, size_t bn);
uint64_t cfcert_canonical_clause_bytes(const int32_t* clause, size_t len);
double cfcert_phi_ratio(uint64_t kept, uint64_t total);

/* std::from_chars-shaped strict integer parsing: optional '-' for the
 * signed forms (never '+'), digits only, whole token, overflow fails. */
bool cfcert_parse_i64(const char* tok, size_t len, int64_t* out);
bool cfcert_parse_u64(const char* tok, size_t len, uint64_t* out);
bool cfcert_parse_int(const char* tok, size_t len, int32_t* out);

uint64_t cfcert_now_ms(void);
/* Finer monotonic clock for CLI elapsed-seconds reporting (the deadline
 * contract itself is millisecond-grained). Windows QPF caches in both
 * clocks are CAS-published (cf_util.c, cf_now_ns pattern): safe for
 * concurrent first calls. */
uint64_t cfcert_now_ns(void);

/* Token cursor over one line; delimiters are exactly " \t\r", mirroring
 * token() in lrup_check.cpp. */
typedef struct {
  const char* p;
  const char* end;
} CfcertCursor;

bool cfcert_next_token(CfcertCursor* cur, const char** tok, size_t* tok_len);
bool cfcert_token_equals(const char* tok, size_t len, const char* word);

/* Buffered line reader with std::getline semantics: the '\n' delimiter is
 * stripped (a '\r' before it is kept), a final unterminated line still
 * counts, and a trailing newline does not yield an extra empty line. */
typedef struct {
  FILE* input;
  unsigned char buffer[65536];
  size_t position;
  size_t length;
  bool done; /* EOF reached */
  bool error; /* ferror observed */
  char* line;
  size_t line_cap;
} CfcertLineReader;

void cfcert_line_reader_init(CfcertLineReader* r, FILE* input);
void cfcert_line_reader_free(CfcertLineReader* r);
/* Returns true when a line was produced (*out, *out_len, NUL-terminated
 * scratch owned by the reader). False means EOF (or read/alloc error;
 * check r->error). */
bool cfcert_line_reader_next(CfcertLineReader* r, const char** out, size_t* out_len);

#endif /* CFCERT_CF_UTIL_H */
