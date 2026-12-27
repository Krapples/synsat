/* cf_lrup_log.c - see cf_lrup_log.h. Chunk growth, the sign-varint
 * encoding, and the decode bounds mirror LrupLog in lrup_log.cpp;
 * read_lrup_steps mirrors read_lrup_steps_impl in lrup_check.cpp
 * (messages and line counting included). */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include "cf_lrup_log.h"

#include "cf_util.h"

#include <limits.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#define CF_LRUP_LOG_FIRST_CHUNK ((size_t)1 << 12)
#define CF_LRUP_LOG_MAX_CHUNK ((size_t)1 << 22)

static void cf_log_set_err(char* err, size_t err_cap, const char* fmt, ...) {
  if (err == NULL || err_cap == 0) return;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(err, err_cap, fmt, ap);
  va_end(ap);
}

/* ---------------- chunked log ---------------- */

void cf_lrup_log_init(CfLrupLog* log) { memset(log, 0, sizeof(*log)); }

void cf_lrup_log_clear(CfLrupLog* log) {
  for (size_t i = 0; i < log->nchunks; i++) free(log->chunks[i].data);
  free(log->chunks);
  cf_lrup_log_init(log);
}

void cf_lrup_log_free(CfLrupLog* log) { cf_lrup_log_clear(log); }

size_t cf_lrup_log_size(const CfLrupLog* log) { return log->steps; }
size_t cf_lrup_log_additions(const CfLrupLog* log) { return log->additions; }
bool cf_lrup_log_last_is_deletion(const CfLrupLog* log) { return log->last_is_deletion; }

size_t cf_lrup_log_encoded_bytes(const CfLrupLog* log) {
  size_t bytes = 0;
  for (size_t i = 0; i < log->nchunks; i++) bytes += log->chunks[i].size;
  return bytes;
}

size_t cf_lrup_log_chunk_count(const CfLrupLog* log) { return log->nchunks; }

bool cf_lrup_log_chunk(const CfLrupLog* log, size_t index, const unsigned char** data,
                       size_t* size) {
  if (index >= log->nchunks) return false;
  *data = log->chunks[index].data;
  *size = log->chunks[index].size;
  return true;
}

/* LrupLog::put: 2v for v >= 0, 2*(-(v+1))+3 for v < 0. Callers reject
 * INT64_MIN (unencodable) before reserving. */
static unsigned char* cf_log_put(unsigned char* out, int64_t value) {
  uint64_t encoded =
      value >= 0 ? (uint64_t)value * 2u : (uint64_t)(-(value + 1)) * 2u + 3u;
  while (encoded >= 128u) {
    *out++ = (unsigned char)(128u | (encoded & 127u));
    encoded >>= 7;
  }
  *out++ = (unsigned char)encoded;
  return out;
}

static unsigned char* cf_log_reserve_step(CfLrupLog* log, size_t integers, bool* ok) {
  *ok = false;
  if (integers > (SIZE_MAX - 3) / 10) return NULL;
  size_t need = 3 + 10 * integers;
  if (log->nchunks == 0 || log->chunks[log->nchunks - 1].capacity -
                                   log->chunks[log->nchunks - 1].size <
                               need) {
    size_t previous = log->nchunks == 0 ? 0 : log->chunks[log->nchunks - 1].capacity;
    size_t grown = previous > SIZE_MAX / 2 ? previous : previous * 2;
    size_t capacity = grown;
    if (capacity < CF_LRUP_LOG_FIRST_CHUNK) capacity = CF_LRUP_LOG_FIRST_CHUNK;
    if (capacity > CF_LRUP_LOG_MAX_CHUNK && previous <= CF_LRUP_LOG_MAX_CHUNK)
      capacity = CF_LRUP_LOG_MAX_CHUNK;
    if (capacity < need) capacity = need;
    if (!cfcert_grow((void**)&log->chunks, &log->chunks_cap, log->nchunks + 1,
                     sizeof(CfLrupLogChunk)))
      return NULL;
    CfLrupLogChunk* chunk = &log->chunks[log->nchunks++];
    chunk->data = (unsigned char*)malloc(capacity);
    if (chunk->data == NULL) {
      log->nchunks--;
      return NULL;
    }
    chunk->size = 0;
    chunk->capacity = capacity;
  }
  *ok = true;
  return log->chunks[log->nchunks - 1].data + log->chunks[log->nchunks - 1].size;
}

static void cf_log_finish_step(CfLrupLog* log, unsigned char* end, bool deletion) {
  CfLrupLogChunk* chunk = &log->chunks[log->nchunks - 1];
  chunk->size = (size_t)(end - chunk->data);
  log->steps++;
  if (!deletion) log->additions++;
  log->last_is_deletion = deletion;
}

bool cf_lrup_log_add(CfLrupLog* log, const int32_t* literals, size_t n_literals,
                     const int64_t* hints, size_t n_hints) {
  for (size_t i = 0; i < n_literals; i++)
    if (literals[i] == 0) return false;
  for (size_t i = 0; i < n_hints; i++)
    if (hints[i] == 0 || hints[i] == INT64_MIN) return false;
  bool ok = false;
  unsigned char* out = cf_log_reserve_step(log, n_literals + n_hints, &ok);
  if (!ok) return false;
  *out++ = (unsigned char)'a';
  for (size_t i = 0; i < n_literals; i++) out = cf_log_put(out, (int64_t)literals[i]);
  *out++ = 0;
  for (size_t i = 0; i < n_hints; i++) out = cf_log_put(out, hints[i]);
  *out++ = 0;
  cf_log_finish_step(log, out, false);
  return true;
}

bool cf_lrup_log_add_deletion(CfLrupLog* log, int64_t reference) {
  if (reference == 0 || reference == INT64_MIN) return false;
  bool ok = false;
  unsigned char* out = cf_log_reserve_step(log, 1, &ok);
  if (!ok) return false;
  *out++ = (unsigned char)'d';
  out = cf_log_put(out, reference);
  cf_log_finish_step(log, out, true);
  return true;
}

bool cf_lrup_log_add_step(CfLrupLog* log, const CfLrupStep* step) {
  if (step->deletion != 0) {
    if (step->n_literals != 0 || step->n_hints != 0) return false;
    return cf_lrup_log_add_deletion(log, step->deletion);
  }
  return cf_lrup_log_add(log, step->literals, step->n_literals, step->hints, step->n_hints);
}

bool cf_lrup_log_from_steps(CfLrupLog* log, const CfLrupStep* steps, size_t n_steps) {
  cf_lrup_log_clear(log);
  for (size_t i = 0; i < n_steps; i++)
    if (!cf_lrup_log_add_step(log, &steps[i])) return false;
  return true;
}

/* ---------------- iterator ---------------- */

void cf_lrup_log_iter_init(CfLrupLogIter* iter, const CfLrupLog* log) {
  memset(iter, 0, sizeof(*iter));
  iter->log = log;
}

void cf_lrup_log_iter_free(CfLrupLogIter* iter) {
  free(iter->literals);
  free(iter->hints);
  iter->literals = NULL;
  iter->hints = NULL;
  iter->n_literals = iter->literals_cap = 0;
  iter->n_hints = iter->hints_cap = 0;
}

bool cf_lrup_log_iter_error(const CfLrupLogIter* iter) { return iter->error; }

bool cf_lrup_log_iter_at_end(const CfLrupLogIter* iter) {
  size_t chunk = iter->chunk;
  size_t offset = iter->next_offset;
  while (chunk < iter->log->nchunks && offset >= iter->log->chunks[chunk].size) {
    chunk++;
    offset = 0;
  }
  return chunk >= iter->log->nchunks;
}

static bool cf_log_get_unsigned(const unsigned char* data, size_t size, size_t* at,
                                uint64_t* out) {
  uint64_t value = 0;
  for (int shift = 0;; shift += 7) {
    if (*at >= size) return false;
    unsigned char byte = data[(*at)++];
    if (shift >= 63 && !(shift == 63 && byte <= 1)) return false;
    value |= (uint64_t)(byte & 127) << shift;
    if (byte < 128) {
      *out = value;
      return true;
    }
  }
}

static bool cf_log_get_signed(const unsigned char* data, size_t size, size_t* at,
                              int64_t* out) {
  uint64_t encoded = 0;
  if (!cf_log_get_unsigned(data, size, at, &encoded)) return false;
  uint64_t magnitude = encoded >> 1;
  *out = (encoded & 1) ? -(int64_t)magnitude : (int64_t)magnitude;
  return true;
}

bool cf_lrup_log_iter_next(CfLrupLogIter* iter, CfLrupStep* out) {
  if (iter->error) return false;
  const CfLrupLog* log = iter->log;
  while (iter->chunk < log->nchunks && iter->next_offset >= log->chunks[iter->chunk].size) {
    iter->chunk++;
    iter->next_offset = 0;
  }
  if (iter->chunk >= log->nchunks) return false;
  const unsigned char* data = log->chunks[iter->chunk].data;
  size_t chunk_size = log->chunks[iter->chunk].size;
  size_t at = iter->next_offset;
  iter->n_literals = 0;
  iter->n_hints = 0;
  iter->deletion = 0;
  if (data[at++] == (unsigned char)'d') {
    if (!cf_log_get_signed(data, chunk_size, &at, &iter->deletion)) {
      iter->error = true;
      return false;
    }
  } else {
    for (;;) {
      int64_t literal = 0;
      if (!cf_log_get_signed(data, chunk_size, &at, &literal)) {
        iter->error = true;
        return false;
      }
      if (literal == 0) break;
      if (!cfcert_grow((void**)&iter->literals, &iter->literals_cap, iter->n_literals + 1,
                       sizeof(int32_t))) {
        iter->error = true;
        return false;
      }
      iter->literals[iter->n_literals++] = (int32_t)literal;
    }
    for (;;) {
      int64_t hint = 0;
      if (!cf_log_get_signed(data, chunk_size, &at, &hint)) {
        iter->error = true;
        return false;
      }
      if (hint == 0) break;
      if (!cfcert_grow((void**)&iter->hints, &iter->hints_cap, iter->n_hints + 1,
                       sizeof(int64_t))) {
        iter->error = true;
        return false;
      }
      iter->hints[iter->n_hints++] = hint;
    }
  }
  iter->next_offset = at;
  out->literals = iter->literals;
  out->n_literals = iter->n_literals;
  out->hints = iter->hints;
  out->n_hints = iter->n_hints;
  out->deletion = iter->deletion;
  return true;
}

static bool cf_steps_equal(const CfLrupStep* a, const CfLrupStep* b) {
  if (a->deletion != b->deletion || a->n_literals != b->n_literals ||
      a->n_hints != b->n_hints)
    return false;
  for (size_t i = 0; i < a->n_literals; i++)
    if (a->literals[i] != b->literals[i]) return false;
  for (size_t i = 0; i < a->n_hints; i++)
    if (a->hints[i] != b->hints[i]) return false;
  return true;
}

bool cf_lrup_log_equal(const CfLrupLog* a, const CfLrupLog* b) {
  if (a->steps != b->steps) return false;
  CfLrupLogIter ia;
  CfLrupLogIter ib;
  cf_lrup_log_iter_init(&ia, a);
  cf_lrup_log_iter_init(&ib, b);
  bool equal = true;
  CfLrupStep sa;
  CfLrupStep sb;
  for (;;) {
    bool na = cf_lrup_log_iter_next(&ia, &sa);
    bool nb = cf_lrup_log_iter_next(&ib, &sb);
    if (ia.error || ib.error || na != nb || (na && !cf_steps_equal(&sa, &sb))) {
      equal = false;
      break;
    }
    if (!na) break;
  }
  cf_lrup_log_iter_free(&ia);
  cf_lrup_log_iter_free(&ib);
  return equal;
}

/* ---------------- writers ---------------- */

bool cf_lrup_log_write_binary(FILE* output, const CfLrupLog* log, char* err, size_t err_cap) {
  for (size_t i = 0; i < log->nchunks; i++) {
    if (log->chunks[i].size != 0 &&
        fwrite(log->chunks[i].data, 1, log->chunks[i].size, output) !=
            log->chunks[i].size) {
      cf_log_set_err(err, err_cap, "failed writing binary LRUP output");
      return false;
    }
  }
  return true;
}

bool cf_lrup_log_write_text(FILE* output, uint64_t input_clauses, const CfLrupLog* log,
                            char* err, size_t err_cap) {
  if (input_clauses > (uint64_t)INT64_MAX) {
    cf_log_set_err(err, err_cap, "too many input clauses for LRUP references");
    return false;
  }
  CfLrupLogIter iter;
  cf_lrup_log_iter_init(&iter, log);
  uint64_t last_id = input_clauses;
  bool ok = true;
  CfLrupStep step;
  char line[64];
  while (ok && cf_lrup_log_iter_next(&iter, &step)) {
    unsigned long long head = 0;
    const char* tail = NULL;
    if (step.deletion != 0) {
      head = (unsigned long long)last_id;
      snprintf(line, sizeof(line), "%llu d %llu ", (unsigned long long)last_id,
               (unsigned long long)cf_lrup_clause_id(input_clauses, step.deletion));
      if (fputs(line, output) == EOF) ok = false;
      if (ok && fputs("0\n", output) == EOF) ok = false;
    } else {
      last_id++;
      head = (unsigned long long)last_id;
      snprintf(line, sizeof(line), "%llu ", (unsigned long long)last_id);
      if (fputs(line, output) == EOF) ok = false;
      for (size_t j = 0; ok && j < step.n_literals; j++) {
        if (step.literals[j] == 0) {
          cf_log_set_err(err, err_cap, "zero literal in LRUP step");
          ok = false;
          break;
        }
        snprintf(line, sizeof(line), "%lld ", (long long)step.literals[j]);
        if (fputs(line, output) == EOF) ok = false;
      }
      if (ok && fputs("0 ", output) == EOF) ok = false;
      for (size_t j = 0; ok && j < step.n_hints; j++) {
        if (step.hints[j] == 0) {
          cf_log_set_err(err, err_cap, "zero hint in LRUP step");
          ok = false;
          break;
        }
        snprintf(line, sizeof(line), "%llu ",
                 (unsigned long long)cf_lrup_clause_id(input_clauses, step.hints[j]));
        if (fputs(line, output) == EOF) ok = false;
      }
      if (ok && fputs("0\n", output) == EOF) ok = false;
    }
    (void)head;
    (void)tail;
  }
  if (ok && iter.error) {
    cf_log_set_err(err, err_cap, "failed reading LRUP log");
    ok = false;
  }
  if (ok && ferror(output)) {
    cf_log_set_err(err, err_cap, "failed writing LRUP output");
    ok = false;
  }
  cf_lrup_log_iter_free(&iter);
  return ok;
}

/* ---------------- read_lrup_steps ---------------- */

/* fgetc-based line reader (getline semantics: '\n' stripped, '\r'
 * kept, a final unterminated line counts). Deliberately no buffered
 * over-read beyond stdio's own buffer, so a following multi-part
 * reader on the same FILE* sees the next record intact. Returns 1
 * for a line, 0 at EOF with no characters, -1 on read/alloc error. */
static int cf_log_read_line(FILE* input, char** buffer, size_t* cap, size_t* out_len) {
  size_t len = 0;
  bool any = false;
  for (;;) {
    int c = fgetc(input);
    if (c == EOF) break;
    any = true;
    if (c == '\n') break;
    if (!cfcert_reserve_bytes((void**)buffer, cap, len + 2)) return -1;
    (*buffer)[len++] = (char)c;
  }
  if (!any) return ferror(input) ? -1 : 0;
  if (!cfcert_reserve_bytes((void**)buffer, cap, len + 1)) return -1;
  (*buffer)[len] = '\0';
  *out_len = len;
  return 1;
}

typedef struct {
  uint64_t id;
  int64_t reference;
} CfLearnedRef;

static bool cf_translate(const CfLearnedRef* learned, size_t n_learned, uint64_t input_clauses,
                         uint64_t id, int64_t* out, const char** message) {
  if (id == 0) {
    *message = "invalid zero LRUP reference";
    return false;
  }
  if (id <= input_clauses) {
    *out = (int64_t)id;
    return true;
  }
  /* Learned IDs were appended in strictly increasing order, so the
   * table stays sorted and binary-searchable. */
  size_t lo = 0;
  size_t hi = n_learned;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (learned[mid].id < id)
      lo = mid + 1;
    else if (learned[mid].id > id)
      hi = mid;
    else {
      *out = learned[mid].reference;
      return true;
    }
  }
  *message = "LRUP reference precedes its clause addition";
  return false;
}

bool cf_read_lrup_steps(FILE* proof, uint64_t input_clauses, int64_t line_count,
                        CfLrupLog* out, char* err, size_t err_cap) {
  cf_lrup_log_clear(out);
  if (input_clauses > (uint64_t)INT64_MAX) {
    cf_log_set_err(err, err_cap, "too many input clauses for LRUP references");
    return false;
  }
  CfLearnedRef* learned = NULL;
  size_t n_learned = 0;
  size_t learned_cap = 0;
  int32_t* literals = NULL;
  size_t n_literals = 0;
  size_t literals_cap = 0;
  int64_t* hints = NULL;
  size_t n_hints = 0;
  size_t hints_cap = 0;
  char* line = NULL;
  size_t line_cap = 0;
  uint64_t last_id = input_clauses;
  uint64_t addition_count = 0;
  uint64_t line_number = 0;
  bool ok = true;

  while (ok && (line_count < 0 || line_number < (uint64_t)line_count)) {
    size_t line_len = 0;
    int got = cf_log_read_line(proof, &line, &line_cap, &line_len);
    if (got == 0) {
      if (line_count >= 0) {
        cf_log_set_err(err, err_cap, "truncated LRUP trace after %llu of %llu lines",
                       (unsigned long long)line_number,
                       (unsigned long long)line_count);
        ok = false;
      }
      break;
    }
    if (got < 0) {
      cf_log_set_err(err, err_cap, "failed reading LRUP proof");
      ok = false;
      break;
    }
    line_number++;
    CfcertCursor cur;
    cur.p = line;
    cur.end = line + line_len;
    const char* token = NULL;
    size_t token_len = 0;
    bool have = cfcert_next_token(&cur, &token, &token_len);
    if (!have || cfcert_token_equals(token, token_len, "c")) continue;
    if (cfcert_token_equals(token, token_len, "define") ||
        cfcert_token_equals(token, token_len, "gauss")) {
      cf_log_set_err(err, err_cap,
                     "DEFINE/GAUSS steps cannot be read as LRUP steps on line %llu",
                     (unsigned long long)line_number);
      ok = false;
      break;
    }
    uint64_t id = 0;
    if (!cfcert_parse_u64(token, token_len, &id) || id == 0) {
      cf_log_set_err(err, err_cap, "invalid LRUP step ID on line %llu",
                     (unsigned long long)line_number);
      ok = false;
      break;
    }
    const char* word = NULL;
    size_t word_len = 0;
    bool have_word = cfcert_next_token(&cur, &word, &word_len);
    if (have_word && cfcert_token_equals(word, word_len, "d")) {
      if (id != last_id) {
        cf_log_set_err(err, err_cap, "LRUP deletion is not anchored at the latest clause");
        ok = false;
        break;
      }
      bool terminated = false;
      while (cfcert_next_token(&cur, &token, &token_len)) {
        uint64_t deleted = 0;
        if (!cfcert_parse_u64(token, token_len, &deleted)) {
          cf_log_set_err(err, err_cap, "invalid LRUP deletion ID on line %llu",
                         (unsigned long long)line_number);
          ok = false;
          break;
        }
        if (deleted == 0) {
          terminated = true;
          break;
        }
        int64_t reference = 0;
        const char* message = NULL;
        if (!cf_translate(learned, n_learned, input_clauses, deleted, &reference, &message)) {
          cf_log_set_err(err, err_cap, "%s", message);
          ok = false;
          break;
        }
        if (!cf_lrup_log_add_deletion(out, reference)) {
          cf_log_set_err(err, err_cap, "failed reading LRUP proof");
          ok = false;
          break;
        }
      }
      if (!ok) break;
      const char* extra = NULL;
      size_t extra_len = 0;
      if (!terminated || cfcert_next_token(&cur, &extra, &extra_len)) {
        cf_log_set_err(err, err_cap, "malformed LRUP deletion on line %llu",
                       (unsigned long long)line_number);
        ok = false;
      }
      continue;
    }
    if (id <= last_id) {
      cf_log_set_err(err, err_cap, "LRUP addition IDs must increase on line %llu",
                     (unsigned long long)line_number);
      ok = false;
      break;
    }
    n_literals = 0;
    n_hints = 0;
    const char* lit_token = have_word ? word : NULL;
    size_t lit_token_len = have_word ? word_len : 0;
    bool lit_have = have_word;
    for (;;) {
      if (!lit_have) lit_have = cfcert_next_token(&cur, &lit_token, &lit_token_len);
      if (!lit_have) {
        cf_log_set_err(err, err_cap, "invalid LRUP literal on line %llu",
                       (unsigned long long)line_number);
        ok = false;
        break;
      }
      int64_t literal = 0;
      if (!cfcert_parse_i64(lit_token, lit_token_len, &literal)) {
        cf_log_set_err(err, err_cap, "invalid LRUP literal on line %llu",
                       (unsigned long long)line_number);
        ok = false;
        break;
      }
      lit_have = false;
      if (literal == 0) break;
      if (literal < (int64_t)INT32_MIN || literal > (int64_t)INT32_MAX) {
        cf_log_set_err(err, err_cap, "LRUP literal out of range on line %llu",
                       (unsigned long long)line_number);
        ok = false;
        break;
      }
      if (!cfcert_grow((void**)&literals, &literals_cap, n_literals + 1, sizeof(int32_t))) {
        cf_log_set_err(err, err_cap, "failed reading LRUP proof");
        ok = false;
        break;
      }
      literals[n_literals++] = (int32_t)literal;
    }
    if (!ok) break;
    for (;;) {
      const char* hint_token = NULL;
      size_t hint_len = 0;
      if (!cfcert_next_token(&cur, &hint_token, &hint_len)) {
        cf_log_set_err(err, err_cap, "invalid LRUP hint on line %llu",
                       (unsigned long long)line_number);
        ok = false;
        break;
      }
      uint64_t hint = 0;
      if (!cfcert_parse_u64(hint_token, hint_len, &hint)) {
        cf_log_set_err(err, err_cap, "invalid LRUP hint on line %llu",
                       (unsigned long long)line_number);
        ok = false;
        break;
      }
      if (hint == 0) break;
      int64_t reference = 0;
      const char* message = NULL;
      if (!cf_translate(learned, n_learned, input_clauses, hint, &reference, &message)) {
        cf_log_set_err(err, err_cap, "%s", message);
        ok = false;
        break;
      }
      if (!cfcert_grow((void**)&hints, &hints_cap, n_hints + 1, sizeof(int64_t))) {
        cf_log_set_err(err, err_cap, "failed reading LRUP proof");
        ok = false;
        break;
      }
      hints[n_hints++] = reference;
    }
    if (!ok) break;
    {
      const char* extra = NULL;
      size_t extra_len = 0;
      if (cfcert_next_token(&cur, &extra, &extra_len)) {
        cf_log_set_err(err, err_cap, "malformed LRUP addition on line %llu",
                       (unsigned long long)line_number);
        ok = false;
        break;
      }
    }
    if (addition_count == (uint64_t)INT64_MAX) {
      cf_log_set_err(err, err_cap, "too many LRUP additions for relative references");
      ok = false;
      break;
    }
    addition_count++;
    if (!cfcert_grow((void**)&learned, &learned_cap, n_learned + 1, sizeof(CfLearnedRef))) {
      cf_log_set_err(err, err_cap, "failed reading LRUP proof");
      ok = false;
      break;
    }
    learned[n_learned].id = id;
    learned[n_learned].reference = -(int64_t)addition_count;
    n_learned++;
    last_id = id;
    if (!cf_lrup_log_add(out, literals, n_literals, hints, n_hints)) {
      cf_log_set_err(err, err_cap, "failed reading LRUP proof");
      ok = false;
      break;
    }
  }
  if (ok && ferror(proof)) {
    cf_log_set_err(err, err_cap, "failed reading LRUP proof");
    ok = false;
  }
  free(learned);
  free(literals);
  free(hints);
  free(line);
  if (!ok) cf_lrup_log_clear(out);
  return ok;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
