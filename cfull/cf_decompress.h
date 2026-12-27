/* cf_decompress.h - native gzip CNF input (RFC 1952/1951), transliterated
 * from cdcl/decompress.cpp (the gzip path; the .xz path under
 * SYNSAT_HAVE_LIBLZMA, and the baseline reject-with-remedy behaviour of
 * the default SYNSAT_WITH_XZ=OFF build for .xz)
 * plus cdcl/temp_file.cpp exclusive-create temp files. Format is
 * dispatched by magic bytes. Error strings are byte-identical to the
 * baseline's (decompress.cpp), so cf_main can print them verbatim. */
#ifndef CFULL_CF_DECOMPRESS_H
#define CFULL_CF_DECOMPRESS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* Cumulative decompressed-size cap default (2 GiB) and its env override
 * name; mirrors decompress.hpp:22-25. */
#define CF_DEFAULT_MAX_DECOMPRESSED_BYTES (UINT64_C(1) << 31)

/* Decoder memory bound for .xz input (SYNSAT_WITH_XZ builds only):
 * caps header-driven dictionary allocation. 256 MiB covers every
 * shipped liblzma encoder preset (preset 9 dict = 64 MiB); streams
 * needing more fail closed with a named error. Mirrors
 * decompress.hpp kXzDecoderMemLimitBytes. */
#define CF_XZ_DECODER_MEM_LIMIT_BYTES (UINT64_C(256) << 20)

extern const char cf_max_decompressed_bytes_env_var[];

/* Inflate every gzip member of `input` to `output` (streaming, bounded
 * window, per-member CRC32/ISIZE trailer checks, cumulative cap across
 * members read fresh from SYNSAT_MAX_DECOMPRESSED_BYTES on every call).
 * On failure returns false and writes a baseline-identical diagnostic
 * into error[0..error_cap). */
bool cf_decompress_gzip_stream(FILE* input, FILE* output, char* error, size_t error_cap);

#ifdef SYNSAT_HAVE_LIBLZMA
/* Inflate every .xz stream in `input` to `output` (streaming,
 * LZMA_CONCATENATED, per-stream integrity checks always verified,
 * cumulative cap across all streams read fresh from
 * SYNSAT_MAX_DECOMPRESSED_BYTES on every call, decoder memory capped
 * at CF_XZ_DECODER_MEM_LIMIT_BYTES). Transliteration of decompress_xz
 * in cdcl/decompress.cpp, including its observable error strings.
 * On failure returns false and writes a baseline-identical diagnostic
 * into error[0..error_cap). */
bool cf_decompress_xz_stream(FILE* input, FILE* output, char* error, size_t error_cap);
#endif /* SYNSAT_HAVE_LIBLZMA */

/* Owned CNF input: the named file for plain input, a decompressed
 * temporary file for gzip input (deleted by cf_close_cnf_input). */
typedef struct {
  FILE* file;
  bool is_temporary;
  /* Raised 1024 -> 8192 alongside CF_TEMP_PATH_FALLBACK (cf_tempfile.h)
   * so a long temp directory cannot truncate the stored path. */
  char temp_path[8192];
} CfCnfInput;

/* Open `path` (plain, gzip or -- under SYNSAT_HAVE_LIBLZMA -- .xz
 * DIMACS, by magic bytes; .xz rejected with the baseline remedy when
 * liblzma support is not compiled in). On success out owns the stream.
 * On failure returns false, out is empty, no temp file remains, and
 * error holds the baseline one-line diagnostic. */
bool cf_open_cnf_input(const char* path, CfCnfInput* out, char* error, size_t error_cap);

/* Close the stream and, for gzip/.xz input, delete the temporary file. */
void cf_close_cnf_input(CfCnfInput* in);

#endif /* CFULL_CF_DECOMPRESS_H */
