/* cf_lrup_binary.c - see cf_lrup_binary.h. Conversion mirrors
 * convert_lrup_to_binary in lrup_binary.cpp token-for-token, including
 * its quirks: DEFINE/GAUSS lines fail the clause-ID parse, addition
 * values may be any int64 (negative hints included), deletion values
 * must be >= 0, and the 64 KiB flush cadence. */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include "cf_lrup_binary.h"

#include "cf_util.h"

#include <limits.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#define CF_BINARY_BUFFER_BYTES 65536u

static void cf_set_err(char* err, size_t err_cap, const char* fmt, ...) {
  if (err == NULL || err_cap == 0) return;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(err, err_cap, fmt, ap);
  va_end(ap);
}

static bool cf_encode_integer(int64_t value, uint64_t* encoded) {
  if (value >= 0) {
    *encoded = (uint64_t)value * 2u;
    return true;
  }
  uint64_t magnitude = (uint64_t)(-(value + 1)) + 1u;
  if (magnitude > (UINT64_MAX - 1u) / 2u) return false;
  *encoded = magnitude * 2u + 1u;
  return true;
}

typedef struct {
  unsigned char* data;
  size_t len;
  size_t cap;
  FILE* output;
  char* err;
  size_t err_cap;
} CfBinaryBuffer;

static bool cf_buffer_flush(CfBinaryBuffer* b) {
  if (b->len == 0) return true;
  if (fwrite(b->data, 1, b->len, b->output) != b->len) {
    cf_set_err(b->err, b->err_cap, "failed writing binary LRUP output");
    return false;
  }
  b->len = 0;
  return true;
}

static bool cf_buffer_push_byte(CfBinaryBuffer* b, unsigned char byte) {
  if (!cfcert_reserve_bytes((void**)&b->data, &b->cap, b->len + 1)) {
    cf_set_err(b->err, b->err_cap, "failed writing binary LRUP output");
    return false;
  }
  b->data[b->len++] = byte;
  return true;
}

static bool cf_append_varint(CfBinaryBuffer* b, int64_t value) {
  uint64_t encoded = 0;
  if (!cf_encode_integer(value, &encoded)) {
    cf_set_err(b->err, b->err_cap, "LRUP integer is too large for binary encoding");
    return false;
  }
  while (encoded >= 128u) {
    if (!cf_buffer_push_byte(b, (unsigned char)(128u | (encoded & 127u)))) return false;
    encoded >>= 7;
  }
  return cf_buffer_push_byte(b, (unsigned char)encoded);
}

static bool cf_buffer_maybe_flush(CfBinaryBuffer* b) {
  if (b->len >= CF_BINARY_BUFFER_BYTES) return cf_buffer_flush(b);
  return true;
}

bool cf_convert_lrup_to_binary(FILE* input, FILE* output, char* err, size_t err_cap) {
  CfBinaryBuffer buffer;
  memset(&buffer, 0, sizeof(buffer));
  buffer.output = output;
  buffer.err = err;
  buffer.err_cap = err_cap;
  CfcertLineReader reader;
  cfcert_line_reader_init(&reader, input);
  size_t line_number = 0;
  bool ok = true;
  const char* line = NULL;
  size_t line_len = 0;
  while (ok && cfcert_line_reader_next(&reader, &line, &line_len)) {
    line_number++;
    CfcertCursor cur;
    cur.p = line;
    cur.end = line + line_len;
    const char* token = NULL;
    size_t token_len = 0;
    if (!cfcert_next_token(&cur, &token, &token_len)) continue;
    if (cfcert_token_equals(token, token_len, "c")) continue;
    int64_t id = 0;
    if (!cfcert_parse_i64(token, token_len, &id) || id <= 0) {
      cf_set_err(err, err_cap, "invalid LRUP clause ID on line %llu",
                 (unsigned long long)line_number);
      ok = false;
      break;
    }
    const char* second = NULL;
    size_t second_len = 0;
    bool has_second = cfcert_next_token(&cur, &second, &second_len);
    bool deletion = has_second && cfcert_token_equals(second, second_len, "d");
    if (deletion) {
      if (!cf_buffer_push_byte(&buffer, (unsigned char)'d')) {
        ok = false;
        break;
      }
      bool found_zero = false;
      while (cfcert_next_token(&cur, &token, &token_len)) {
        int64_t value = 0;
        if (!cfcert_parse_i64(token, token_len, &value) || value < 0) {
          cf_set_err(err, err_cap, "invalid LRUP deletion ID on line %llu",
                     (unsigned long long)line_number);
          ok = false;
          break;
        }
        if (!cf_append_varint(&buffer, value)) {
          ok = false;
          break;
        }
        if (value == 0) {
          found_zero = true;
          break;
        }
      }
      if (!ok) break;
      if (!found_zero || cfcert_next_token(&cur, &token, &token_len)) {
        cf_set_err(err, err_cap, "malformed LRUP deletion on line %llu",
                   (unsigned long long)line_number);
        ok = false;
        break;
      }
    } else {
      if (!cf_buffer_push_byte(&buffer, (unsigned char)'a') ||
          !cf_append_varint(&buffer, id)) {
        ok = false;
        break;
      }
      bool found_clause_end = false;
      bool found_hint_end = false;
      const char* current = has_second ? second : NULL;
      size_t current_len = has_second ? second_len : 0;
      for (;;) {
        if (current == NULL) {
          if (!cfcert_next_token(&cur, &current, &current_len)) break;
        }
        int64_t value = 0;
        if (!cfcert_parse_i64(current, current_len, &value)) {
          cf_set_err(err, err_cap, "invalid LRUP literal or hint on line %llu",
                     (unsigned long long)line_number);
          ok = false;
          break;
        }
        if (!cf_append_varint(&buffer, value)) {
          ok = false;
          break;
        }
        if (value == 0) {
          if (!found_clause_end) {
            found_clause_end = true;
          } else {
            found_hint_end = true;
            break;
          }
        }
        current = NULL;
        current_len = 0;
      }
      if (!ok) break;
      if (!found_clause_end || !found_hint_end ||
          cfcert_next_token(&cur, &token, &token_len)) {
        cf_set_err(err, err_cap, "malformed LRUP addition on line %llu",
                   (unsigned long long)line_number);
        ok = false;
        break;
      }
    }
    if (!cf_buffer_maybe_flush(&buffer)) ok = false;
  }
  if (ok && reader.error) {
    cf_set_err(err, err_cap, "failed reading ASCII LRUP input");
    ok = false;
  }
  if (ok && !cf_buffer_flush(&buffer)) ok = false;
  free(buffer.data);
  cfcert_line_reader_free(&reader);
  return ok;
}

bool cf_write_lrup_binary_steps(FILE* output, uint64_t input_clauses,
                                const CfLrupStep* steps, size_t n_steps, char* err,
                                size_t err_cap) {
  if (input_clauses > (uint64_t)INT64_MAX) {
    cf_set_err(err, err_cap, "too many input clauses for binary LRUP IDs");
    return false;
  }
  CfBinaryBuffer buffer;
  memset(&buffer, 0, sizeof(buffer));
  buffer.output = output;
  buffer.err = err;
  buffer.err_cap = err_cap;
  uint64_t last_id = input_clauses;
  bool ok = true;
  for (size_t i = 0; i < n_steps && ok; i++) {
    const CfLrupStep* step = &steps[i];
    if (step->deletion != 0) {
      uint64_t deleted = cf_lrup_clause_id(input_clauses, step->deletion);
      if (deleted > (uint64_t)INT64_MAX) {
        cf_set_err(err, err_cap, "LRUP deletion ID is too large for binary encoding");
        ok = false;
        break;
      }
      if (!cf_buffer_push_byte(&buffer, (unsigned char)'d') ||
          !cf_append_varint(&buffer, (int64_t)deleted) || !cf_append_varint(&buffer, 0))
        ok = false;
    } else {
      if (last_id == (uint64_t)INT64_MAX) {
        cf_set_err(err, err_cap, "LRUP addition ID is too large for binary encoding");
        ok = false;
        break;
      }
      last_id++;
      if (!cf_buffer_push_byte(&buffer, (unsigned char)'a') ||
          !cf_append_varint(&buffer, (int64_t)last_id))
        ok = false;
      for (size_t j = 0; ok && j < step->n_literals; j++) {
        if (step->literals[j] == 0) {
          cf_set_err(err, err_cap, "zero literal in LRUP step");
          ok = false;
          break;
        }
        if (!cf_append_varint(&buffer, (int64_t)step->literals[j])) ok = false;
      }
      if (ok && !cf_append_varint(&buffer, 0)) ok = false;
      for (size_t j = 0; ok && j < step->n_hints; j++) {
        if (step->hints[j] == 0) {
          cf_set_err(err, err_cap, "zero hint in LRUP step");
          ok = false;
          break;
        }
        uint64_t hint_id = cf_lrup_clause_id(input_clauses, step->hints[j]);
        if (hint_id > (uint64_t)INT64_MAX) {
          cf_set_err(err, err_cap, "LRUP hint ID is too large for binary encoding");
          ok = false;
          break;
        }
        if (!cf_append_varint(&buffer, (int64_t)hint_id)) ok = false;
      }
      if (ok && !cf_append_varint(&buffer, 0)) ok = false;
    }
    if (ok && !cf_buffer_maybe_flush(&buffer)) ok = false;
  }
  if (ok && !cf_buffer_flush(&buffer)) ok = false;
  free(buffer.data);
  return ok;
}

typedef struct {
  char* data;
  size_t len;
  size_t cap;
  FILE* output;
  char* err;
  size_t err_cap;
} CfTextBuffer;

static bool cf_text_flush(CfTextBuffer* b) {
  if (b->len == 0) return true;
  if (fwrite(b->data, 1, b->len, b->output) != b->len) {
    cf_set_err(b->err, b->err_cap, "failed writing LRUP output");
    return false;
  }
  b->len = 0;
  return true;
}

static bool cf_text_append(CfTextBuffer* b, const char* text, size_t len) {
  if (!cfcert_reserve_bytes((void**)&b->data, &b->cap, b->len + len)) {
    cf_set_err(b->err, b->err_cap, "failed writing LRUP output");
    return false;
  }
  memcpy(b->data + b->len, text, len);
  b->len += len;
  return true;
}

static bool cf_text_append_u64(CfTextBuffer* b, uint64_t value) {
  char tmp[32];
  int n = snprintf(tmp, sizeof(tmp), "%llu ", (unsigned long long)value);
  if (n < 0) return false;
  return cf_text_append(b, tmp, (size_t)n);
}

static bool cf_text_append_i64(CfTextBuffer* b, int64_t value) {
  char tmp[32];
  int n = snprintf(tmp, sizeof(tmp), "%lld ", (long long)value);
  if (n < 0) return false;
  return cf_text_append(b, tmp, (size_t)n);
}

bool cf_write_lrup_steps(FILE* output, uint64_t input_clauses, const CfLrupStep* steps,
                         size_t n_steps, char* err, size_t err_cap) {
  CfTextBuffer buffer;
  memset(&buffer, 0, sizeof(buffer));
  buffer.output = output;
  buffer.err = err;
  buffer.err_cap = err_cap;
  uint64_t last_id = input_clauses;
  bool ok = true;
  for (size_t i = 0; i < n_steps && ok; i++) {
    const CfLrupStep* step = &steps[i];
    if (step->deletion != 0) {
      if (!cf_text_append_u64(&buffer, last_id) || !cf_text_append(&buffer, "d ", 2) ||
          !cf_text_append_u64(&buffer, cf_lrup_clause_id(input_clauses, step->deletion)))
        ok = false;
    } else {
      last_id++;
      if (!cf_text_append_u64(&buffer, last_id)) ok = false;
      for (size_t j = 0; ok && j < step->n_literals; j++) {
        if (step->literals[j] == 0) {
          cf_set_err(err, err_cap, "zero literal in LRUP step");
          ok = false;
          break;
        }
        if (!cf_text_append_i64(&buffer, (int64_t)step->literals[j])) ok = false;
      }
      if (ok && !cf_text_append(&buffer, "0 ", 2)) ok = false;
      for (size_t j = 0; ok && j < step->n_hints; j++) {
        if (step->hints[j] == 0) {
          cf_set_err(err, err_cap, "zero hint in LRUP step");
          ok = false;
          break;
        }
        if (!cf_text_append_u64(&buffer,
                                cf_lrup_clause_id(input_clauses, step->hints[j])))
          ok = false;
      }
    }
    if (ok && !cf_text_append(&buffer, "0\n", 2)) ok = false;
    if (ok && buffer.len >= CF_BINARY_BUFFER_BYTES && !cf_text_flush(&buffer)) ok = false;
  }
  if (ok && !cf_text_flush(&buffer)) ok = false;
  free(buffer.data);
  return ok;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
