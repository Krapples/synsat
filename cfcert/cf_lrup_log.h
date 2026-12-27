/* cf_lrup_log.h - chunked append-only LRUP step log (C port of
 * certificates/lrup_proof.hpp LrupLog + lrup_log.cpp) plus the
 * read_lrup_steps text parser (lrup_check.cpp) writing into it, and the
 * text/binary step writers consuming it.
 *
 * Steps are stored in the binary LRUP encoding itself ('a', literals,
 * 0, hints, 0 / 'd', reference; LEB128 sign-varints, exactly the
 * LrupLog::put encoding), packed into chunks that start at 4 KiB,
 * double up to 4 MiB, and never split a step (an oversize step gets a
 * chunk of its own). Iteration decodes into one reused step, so a
 * step's arrays are valid only until the next advance. This is the
 * memory design the C++ carries for multi-GB packages: a
 * vector<LrupStep> costs ~3.5x the encoded size (64-bit hints plus two
 * allocations per step; the header comment in lrup_proof.hpp records a
 * 1.6 GB package held as 5.9 GB). The log costs its encoded size plus
 * chunk slack (at most one partially-filled tail chunk per log, plus
 * doubling overallocation inside a chunk), never per-step overhead.
 *
 * This header also lands the P1-deferred read_lrup_steps text parser:
 * cube certificate ASCII parts are exactly this grammar, parsed with
 * an exact line count into a part's log. Line counting mirrors
 * read_lrup_steps_impl: every getline counts (blank/comment lines
 * included), a deletion line yields one step per reference. */
#ifndef CFCERT_CF_LRUP_LOG_H
#define CFCERT_CF_LRUP_LOG_H

#include "cf_lrup.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef struct {
  unsigned char* data;
  size_t size;
  size_t capacity;
} CfLrupLogChunk;

typedef struct {
  CfLrupLogChunk* chunks;
  size_t nchunks;
  size_t chunks_cap;
  size_t steps;
  size_t additions;
  bool last_is_deletion;
} CfLrupLog;

void cf_lrup_log_init(CfLrupLog* log);
void cf_lrup_log_free(CfLrupLog* log);
void cf_lrup_log_clear(CfLrupLog* log);

size_t cf_lrup_log_size(const CfLrupLog* log);
size_t cf_lrup_log_additions(const CfLrupLog* log);
bool cf_lrup_log_last_is_deletion(const CfLrupLog* log);
size_t cf_lrup_log_encoded_bytes(const CfLrupLog* log);
size_t cf_lrup_log_chunk_count(const CfLrupLog* log);
/* Chunk i's encoded bytes (for streaming a binary package out). */
bool cf_lrup_log_chunk(const CfLrupLog* log, size_t index, const unsigned char** data,
                       size_t* size);

/* Append one addition/deletion. Fail (false, log unchanged for that
 * step) on a zero literal/hint, a zero deletion reference, or
 * INT64_MIN (the one value the sign-varint cannot encode), mirroring
 * the C++ throws. */
bool cf_lrup_log_add(CfLrupLog* log, const int32_t* literals, size_t n_literals,
                     const int64_t* hints, size_t n_hints);
bool cf_lrup_log_add_deletion(CfLrupLog* log, int64_t reference);
/* push_back dispatch: a deletion step carrying literals/hints fails. */
bool cf_lrup_log_add_step(CfLrupLog* log, const CfLrupStep* step);
bool cf_lrup_log_from_steps(CfLrupLog* log, const CfLrupStep* steps, size_t n_steps);
/* Step-for-step equality via concurrent iteration. Allocation failure
 * during iteration reports false (fail closed, like a mismatch). */
bool cf_lrup_log_equal(const CfLrupLog* a, const CfLrupLog* b);

/* Iterating cursor: decodes into reused literal/hint arrays. */
typedef struct {
  const CfLrupLog* log;
  size_t chunk;
  size_t next_offset;
  int32_t* literals;
  size_t n_literals;
  size_t literals_cap;
  int64_t* hints;
  size_t n_hints;
  size_t hints_cap;
  int64_t deletion;
  bool error; /* decode failed (truncated/overflowing chunk bytes) */
} CfLrupLogIter;

void cf_lrup_log_iter_init(CfLrupLogIter* iter, const CfLrupLog* log);
void cf_lrup_log_iter_free(CfLrupLogIter* iter);
/* Fills *out with views into the iterator's reused arrays (valid until
 * the next call). Returns false at the end or on decode error (check
 * iter->error / cf_lrup_log_iter_error). */
bool cf_lrup_log_iter_next(CfLrupLogIter* iter, CfLrupStep* out);
bool cf_lrup_log_iter_error(const CfLrupLogIter* iter);
/* True when no step remains (the C++ iterator == end() test). */
bool cf_lrup_log_iter_at_end(const CfLrupLogIter* iter);

/* Writers consuming a log, mirroring write_lrup_steps /
 * write_lrup_binary_steps (text form uses absolute clause IDs).
 * Error strings mirror the C++ exception messages. */
bool cf_lrup_log_write_binary(FILE* output, const CfLrupLog* log, char* err, size_t err_cap);
bool cf_lrup_log_write_text(FILE* output, uint64_t input_clauses, const CfLrupLog* log,
                            char* err, size_t err_cap);

/* read_lrup_steps port: parse ASCII steps from proof (absolute IDs
 * translated to relative references) into out (cleared first).
 * line_count < 0 reads to EOF; otherwise exactly line_count lines are
 * consumed, leaving the stream positioned at the next record (the
 * multi-part cube reader relies on this). DEFINE/GAUSS lines fail
 * closed. On failure returns false with the C++ message in err. */
bool cf_read_lrup_steps(FILE* proof, uint64_t input_clauses, int64_t line_count,
                        CfLrupLog* out, char* err, size_t err_cap);

#endif /* CFCERT_CF_LRUP_LOG_H */
