/* cf_dimacs.c - buffered streaming DIMACS reader (1 MiB blocks). */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include "cf_dimacs.h"
#include "cf_vec.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  FILE* input;
  char* buffer;
  size_t position, length;
  bool done;
} CfReader;

static bool cf_refill(CfReader* r) {
  if (r->done) return false;
  size_t n = fread(r->buffer, 1, 1u << 20, r->input);
  r->length = n;
  r->position = 0;
  if (n == 0) r->done = true;
  return n != 0;
}
static int cf_peek(CfReader* r) {
  if (r->position == r->length && !cf_refill(r)) return -1;
  return (unsigned char)r->buffer[r->position];
}
static int cf_get(CfReader* r) {
  int c = cf_peek(r);
  if (c >= 0) r->position++;
  return c;
}
static bool cf_is_space(int c) { return c == ' ' || (c >= 9 && c <= 13); }

static bool cf_read_integer(CfReader* r, long long* value) {
  int c = cf_get(r);
  bool negative = false;
  if (c == '-' || c == '+') { negative = c == '-'; c = cf_get(r); }
  if (c < '0' || c > '9') return false;
  long long magnitude = 0;
  while (c >= '0' && c <= '9') {
    magnitude = magnitude * 10 + (c - '0');
    if (magnitude > INT_MAX) return false;
    c = cf_get(r);
  }
  if (c >= 0 && !cf_is_space(c)) return false;
  *value = negative ? -magnitude : magnitude;
  return true;
}

static int cf_skip_space(CfReader* r) {
  int c = cf_peek(r);
  while (c >= 0 && cf_is_space(c)) { cf_get(r); c = cf_peek(r); }
  return c;
}

bool cf_read_dimacs(FILE* input, int32_t* declared_out, const CfDimacsCallbacks* cb) {
  CfReader reader;
  reader.input = input;
  reader.buffer = (char*)cfp_malloc(1u << 20);
  reader.position = 0; reader.length = 0; reader.done = false;
  if (reader.buffer == NULL) return false;
  long long declared_clauses = -1;
  long long actual_clauses = 0;
  int32_t declared_variables = 0;
  bool have_header = false;
  int32_t* clause = NULL;
  size_t clause_len = 0, clause_cap = 0;
  bool ok = false;

  for (;;) {
    int c = cf_skip_space(&reader);
    if (c < 0) break;
    if (c == 'c') {
      int d = cf_get(&reader);
      while (d >= 0 && d != 10) d = cf_get(&reader);
      continue;
    }
    if (c == 'p') {
      if (have_header) goto done;
      cf_get(&reader);
      if (!cf_is_space(cf_peek(&reader))) goto done;
      cf_skip_space(&reader);
      char format[16];
      size_t flen = 0;
      while (cf_peek(&reader) >= 0 && !cf_is_space(cf_peek(&reader))) {
        if (flen < sizeof(format) - 1) format[flen] = (char)cf_get(&reader);
        else cf_get(&reader);
        flen++;
      }
      format[flen < sizeof(format) ? flen : sizeof(format) - 1] = '\0';
      long long variables = -1;
      cf_skip_space(&reader);
      if (strcmp(format, "cnf") != 0 || !cf_read_integer(&reader, &variables)) goto done;
      cf_skip_space(&reader);
      if (!cf_read_integer(&reader, &declared_clauses)) goto done;
      if (variables < 0 || declared_clauses < 0) goto done;
      declared_variables = (int32_t)variables;
      have_header = true;
      if (cb && cb->on_header && !cb->on_header(cb->ctx, declared_variables)) goto done;
      continue;
    }
    if (!have_header) goto done;
    if (c == '%') break;
    long long literal = 0;
    if (!cf_read_integer(&reader, &literal)) goto done;
    if (literal == 0) {
      if (actual_clauses == declared_clauses) goto done;
      if (cb && cb->on_clause && !cb->on_clause(cb->ctx, clause, clause_len)) goto done;
      clause_len = 0;
      actual_clauses++;
    } else {
      long long variable = literal < 0 ? -literal : literal;
      if (variable > declared_variables) goto done;
      if (clause_len == clause_cap) {
        size_t grown = clause_cap ? clause_cap * 2 : 16;
        int32_t* next = (int32_t*)cfp_realloc(clause, grown * sizeof(int32_t));
        if (next == NULL) goto done;
        clause = next; clause_cap = grown;
      }
      clause[clause_len++] = (int32_t)literal;
    }
  }
  if (ferror(input) || !have_header || clause_len != 0 || actual_clauses != declared_clauses) goto done;
  if (declared_out) *declared_out = declared_variables;
  ok = true;
done:
  free(clause);
  free(reader.buffer);
  return ok;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

