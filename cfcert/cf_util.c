/* cf_util.c - see cf_util.h. */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L /* clock_gettime/timespec/CLOCK_MONOTONIC under -std=c17 */
#endif
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include "cf_util.h"

#include "cf_allocator.h" /* cfp_realloc/cfp_free: defined once in cfull/cf_allocator.c */

#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

FILE* cfcert_fopen(const char* path, const char* mode) {
#if defined(_WIN32)
  FILE* f = NULL;
  if (fopen_s(&f, path, mode) != 0) return NULL;
  return f;
#else
  return fopen(path, mode);
#endif
}

FILE* cfcert_tmpfile(void) {
#if defined(_WIN32)
  FILE* f = NULL;
  if (tmpfile_s(&f) != 0) return NULL;
  return f;
#else
  return tmpfile();
#endif
}

bool cfcert_grow(void** data, size_t* cap, size_t need, size_t elem) {
  if (*cap >= need) return true;
  if (elem != 0 && need > SIZE_MAX / elem) return false;
  size_t grown = *cap != 0 ? *cap : 16;
  while (grown < need) {
    if (grown > SIZE_MAX / 2) {
      grown = need;
      break;
    }
    grown *= 2;
  }
  if (elem != 0 && grown > SIZE_MAX / elem) return false;
  void* next = cfp_realloc(*data, grown * elem); /* cfp-paired: release via cfp_free */
  if (next == NULL) return false;
  *data = next;
  *cap = grown;
  return true;
}

bool cfcert_reserve_bytes(void** data, size_t* cap, size_t need_bytes) {
  if (*cap >= need_bytes) return true;
  size_t grown = *cap != 0 ? *cap : 256;
  while (grown < need_bytes) {
    if (grown > SIZE_MAX / 2) {
      grown = need_bytes;
      break;
    }
    grown *= 2;
  }
  void* next = cfp_realloc(*data, grown); /* cfp-paired: release via cfp_free */
  if (next == NULL) return false;
  *data = next;
  *cap = grown;
  return true;
}

bool cfcert_valid_literal(int32_t literal) {
  return literal != 0 && literal != INT32_MIN;
}

int32_t cfcert_lit_var(int32_t literal) {
  return literal > 0 ? literal : -literal;
}

int cfcert_cmp_i32(const void* a, const void* b) {
  int32_t x = *(const int32_t*)a;
  int32_t y = *(const int32_t*)b;
  return (x > y) - (x < y);
}

void cfcert_sort_dedup_i32(int32_t* data, size_t len, size_t* out_len) {
  if (len > 1) qsort(data, len, sizeof(int32_t), cfcert_cmp_i32);
  size_t w = 0;
  for (size_t i = 0; i < len; i++) {
    if (w == 0 || data[i] != data[w - 1]) data[w++] = data[i];
  }
  *out_len = w;
}

int cfcert_cmp_clause(const int32_t* a, size_t an, const int32_t* b, size_t bn) {
  size_t n = an < bn ? an : bn;
  for (size_t i = 0; i < n; i++) {
    if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
  }
  if (an == bn) return 0;
  return an < bn ? -1 : 1;
}

uint64_t cfcert_canonical_clause_bytes(const int32_t* clause, size_t len) {
  uint64_t bytes = 2; /* the "0\n" terminator, also the empty clause */
  for (size_t i = 0; i < len; i++) {
    int32_t lit = clause[i];
    uint64_t magnitude =
        lit < 0 ? (uint64_t)(-(int64_t)lit) : (uint64_t)lit;
    uint64_t digits = 1;
    while (magnitude >= 10) {
      magnitude /= 10;
      ++digits;
    }
    bytes += digits + (lit < 0 ? 1u : 0u) + 1u;
  }
  return bytes;
}

double cfcert_phi_ratio(uint64_t kept, uint64_t total) {
  if (total == 0) return NAN;
  return (double)kept / (double)total;
}

bool cfcert_parse_i64(const char* tok, size_t len, int64_t* out) {
  if (len == 0) return false;
  size_t i = 0;
  bool negative = false;
  if (tok[0] == '-') {
    negative = true;
    i = 1;
    if (len == 1) return false;
  }
  const uint64_t limit = negative ? (uint64_t)INT64_MAX + 1u : (uint64_t)INT64_MAX;
  uint64_t magnitude = 0;
  for (; i < len; i++) {
    char c = tok[i];
    if (c < '0' || c > '9') return false;
    uint64_t digit = (uint64_t)(c - '0');
    if (magnitude > (limit - digit) / 10u) return false;
    magnitude = magnitude * 10u + digit;
  }
  if (negative) {
    if (magnitude == (uint64_t)INT64_MAX + 1u)
      *out = INT64_MIN;
    else
      *out = -(int64_t)magnitude;
  } else {
    *out = (int64_t)magnitude;
  }
  return true;
}

bool cfcert_parse_u64(const char* tok, size_t len, uint64_t* out) {
  if (len == 0) return false;
  uint64_t value = 0;
  for (size_t i = 0; i < len; i++) {
    char c = tok[i];
    if (c < '0' || c > '9') return false;
    uint64_t digit = (uint64_t)(c - '0');
    if (value > (UINT64_MAX - digit) / 10u) return false;
    value = value * 10u + digit;
  }
  *out = value;
  return true;
}

bool cfcert_parse_int(const char* tok, size_t len, int32_t* out) {
  int64_t value = 0;
  if (!cfcert_parse_i64(tok, len, &value)) return false;
  if (value < (int64_t)INT32_MIN || value > (int64_t)INT32_MAX) return false;
  *out = (int32_t)value;
  return true;
}

uint64_t cfcert_now_ns(void) {
#if defined(_WIN32)
  /* Thread-safe lazy QPF cache, CAS-published exactly like cf_now_ns
   * in cfull/cf_solver.c (Phase 11 pattern): racing first callers
   * each query and publish identical values; a failed query publishes
   * nothing (stays 0) so the clock() fallback below is preserved and
   * a later call retries, as before. */
  static volatile LONG64 freq_cache = 0;
  LONG64 freq = InterlockedCompareExchange64(&freq_cache, 0, 0);
  if (freq == 0) {
    LARGE_INTEGER f;
    LONG64 prev;
    if (QueryPerformanceFrequency(&f) != 0 && f.QuadPart > 0) {
      prev = InterlockedCompareExchange64(&freq_cache, f.QuadPart, 0);
      freq = prev != 0 ? prev : f.QuadPart;
    }
  }
  if (freq > 0) {
    LARGE_INTEGER ticks;
    QueryPerformanceCounter(&ticks);
    return (uint64_t)((long double)ticks.QuadPart * 1000000000.0L /
                      (long double)freq);
  }
  return (uint64_t)clock() * 1000000000u / (uint64_t)CLOCKS_PER_SEC;
#else
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
  return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
#endif
}

uint64_t cfcert_now_ms(void) {
#if defined(_WIN32)
  /* CAS-published QPF cache; see cfcert_now_ns above. */
  static volatile LONG64 freq_cache = 0;
  LONG64 freq = InterlockedCompareExchange64(&freq_cache, 0, 0);
  if (freq == 0) {
    LARGE_INTEGER f;
    LONG64 prev;
    if (QueryPerformanceFrequency(&f) != 0 && f.QuadPart > 0) {
      prev = InterlockedCompareExchange64(&freq_cache, f.QuadPart, 0);
      freq = prev != 0 ? prev : f.QuadPart;
    }
  }
  if (freq > 0) {
    LARGE_INTEGER ticks;
    QueryPerformanceCounter(&ticks);
    return (uint64_t)((long double)ticks.QuadPart * 1000.0L / (long double)freq);
  }
  return (uint64_t)clock() * 1000u / (uint64_t)CLOCKS_PER_SEC;
#else
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
  return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000L);
#endif
}

static bool cfcert_is_delim(char c) { return c == ' ' || c == '\t' || c == '\r'; }

bool cfcert_next_token(CfcertCursor* cur, const char** tok, size_t* tok_len) {
  const char* p = cur->p;
  while (p < cur->end && cfcert_is_delim(*p)) p++;
  if (p >= cur->end) {
    cur->p = cur->end;
    *tok = p;
    *tok_len = 0;
    return false;
  }
  const char* start = p;
  while (p < cur->end && !cfcert_is_delim(*p)) p++;
  cur->p = p;
  *tok = start;
  *tok_len = (size_t)(p - start);
  return true;
}

bool cfcert_token_equals(const char* tok, size_t len, const char* word) {
  size_t wlen = strlen(word);
  return len == wlen && memcmp(tok, word, len) == 0;
}

void cfcert_line_reader_init(CfcertLineReader* r, FILE* input) {
  memset(r, 0, sizeof(*r));
  r->input = input;
}

void cfcert_line_reader_free(CfcertLineReader* r) {
  cfp_free(r->line); /* cfcert_reserve_bytes buffer: cfp_realloc-grown */
  r->line = NULL;
  r->line_cap = 0;
}

static int cfcert_reader_getc(CfcertLineReader* r) {
  if (r->position >= r->length) {
    if (r->done || r->error) return -1;
    size_t n = fread(r->buffer, 1, sizeof(r->buffer), r->input);
    if (n == 0) {
      if (ferror(r->input))
        r->error = true;
      else
        r->done = true;
      return -1;
    }
    r->length = n;
    r->position = 0;
  }
  return r->buffer[r->position++];
}

bool cfcert_line_reader_next(CfcertLineReader* r, const char** out, size_t* out_len) {
  size_t len = 0;
  bool any = false;
  for (;;) {
    int c = cfcert_reader_getc(r);
    if (c < 0) break;
    any = true;
    if (c == '\n') break;
    if (!cfcert_reserve_bytes((void**)&r->line, &r->line_cap, len + 2)) {
      /* Allocation failure: stop and report through the error flag so the
       * caller fails closed rather than reading a truncated line. */
      r->error = true;
      return false;
    }
    r->line[len++] = (char)c;
  }
  if (!any) return false;
  if (!cfcert_reserve_bytes((void**)&r->line, &r->line_cap, len + 1)) {
    r->error = true;
    return false;
  }
  r->line[len] = '\0';
  *out = r->line;
  *out_len = len;
  return true;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
