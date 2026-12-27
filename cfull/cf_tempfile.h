/* cf_tempfile.h - exclusive-create temporary files, transliterated
 * from cdcl/temp_file.hpp/.cpp (Wave-66 hardening): atomically create a
 * brand-new file (never truncate/follow a pre-planted file or symlink),
 * retrying with fresh random names in the OS temp directory. */
#ifndef CFULL_CF_TEMPFILE_H
#define CFULL_CF_TEMPFILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

typedef enum {
  CF_TEMP_CREATED = 0,
  CF_TEMP_ALREADY_EXISTS = 1,
  CF_TEMP_FAILED = 2
} CfTempCreateStatus;

/* Buffer bound for temp paths (directories plus generated names).
 * Raised 1024->4096->8192 (the Win32 MAX_PATH-adjacent long-path bound
 * used for the narrow path buffers); see cf_tempfile.c for the
 * residual narrow-codepage limitation. */
enum { CF_TEMP_PATH_FALLBACK = 8192 };

/* Atomically create `path` as a brand-new file for binary writing.
 * On Created, *out is open ("wb", 64 KiB buffering); *out is NULL on
 * any failure. AlreadyExists lets the caller retry a fresh name. */
CfTempCreateStatus cf_fopen_binary_exclusive_create(const char* path, FILE** out);

/* The OS temp directory (std::filesystem::temp_directory_path parity):
 * writes it NUL-terminated into out[0..cap). False when unavailable or
 * the directory string does not fit. */
bool cf_temp_directory(char* out, size_t cap);

/* Retry-with-fresh-name exclusive creation under the temp directory:
 * temp_directory / (prefix + <unique-decimal> + suffix), 100 bounded
 * attempts (the decompressor bound preserved from cdcl/temp_file.cpp).
 * On success returns true with the file open and path_out holding the
 * created path; on failure path_out holds the last candidate tried
 * (or "" when the directory itself was unavailable) and *out is NULL. */
bool cf_create_exclusive_temp_file(const char* prefix, const char* suffix,
                                   char* path_out, size_t path_cap, FILE** out);

/* Best-effort removal (no error report), cf. remove_quietly. */
void cf_remove_file_quietly(const char* path);

#endif /* CFULL_CF_TEMPFILE_H */
