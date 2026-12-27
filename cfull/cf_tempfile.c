/* cf_tempfile.c - transliteration of cdcl/temp_file.cpp (exclusive
 * create + bounded fresh-name retry). Windows uses CreateFileW-style
 * CREATE_NEW semantics via the narrow CreateFileA (cfull paths are
 * narrow char* throughout, cf. cf_main), POSIX uses
 * open(O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC, 0600).
 *
 * Known-divergent residual (item 4 disposition, resize-only): the
 * baseline uses wide paths end-to-end (GetTempPathW/CreateFileW/
 * _wfopen_s, temp_file.cpp:53 / decompress.cpp:59-70), so temp
 * directories or input paths outside the ANSI codepage work there
 * and fail gracefully (rc2 "cannot create temporary file...") here.
 * A full wide conversion would exceed this batch's scope: argv
 * paths are narrow char* in cf_main, CfCnfInput.temp_path is char[],
 * and test_cf_io drives this API with char buffers. The mitigations
 * below are dynamic GetTempPathA sizing (query length first) and
 * the raised 8192 cap; truncation is a graceful false (rc2 upstream),
 * never a silently truncated path. */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#if defined(_WIN32) && !defined(_CRT_RAND_S)
#define _CRT_RAND_S 1 /* declares rand_s in <stdlib.h> */
#endif
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L /* fdopen/open/unlink declarations under -std=c17 */
#endif
#include "cf_tempfile.h"

#if !defined(_WIN32)
#include <stdatomic.h> /* MSVC cl: __STDC_NO_ATOMICS__, _WIN32 uses InterlockedIncrement64 */
#endif
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#include <Windows.h>
#include <fcntl.h>
#include <io.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

/* Bounded retry count for fresh-name exclusive creation (cdcl/temp_file.cpp). */
enum { CF_MAX_EXCLUSIVE_CREATE_ATTEMPTS = 100 };

static uint64_t cf_temp_unique(void) {
  /* Mixes OS randomness where available, the clock tick, and a
   * process-local counter (cf. exclusive_temp_unique in temp_file.cpp).
   * Uniqueness does not need strength: the exclusive create itself is
   * the test, and the counter guarantees progress across retries.
   * The counter is atomic (baseline std::atomic fetch_add,
   * temp_file.cpp:29-32): relaxed increment, no data race under
   * concurrent library callers. rand_s failure falls back to the
   * time/clock/address mix below exactly as before (documented:
   * weaker uniqueness, exclusive create still prevents overwrite).
   * MSVC cl lacks C11 atomics, so _WIN32 uses InterlockedIncrement64
   * (fetch-add of 1) on a LONG64; POSIX uses _Atomic fetch_add. */
#if defined(_WIN32)
  static LONG64 counter = 0;
#else
  static _Atomic uint64_t counter = 0;
#endif
  uint64_t value = 0;
#if defined(_WIN32)
  unsigned int r0 = 0, r1 = 0;
  if (rand_s(&r0) == 0 && rand_s(&r1) == 0)
    value = ((uint64_t)r0 << 32) ^ (uint64_t)r1;
#else
  /* POSIX: best-effort /dev/urandom, falling back to the clock mix. */
  {
    FILE* ur = fopen("/dev/urandom", "rb");
    if (ur != NULL) {
      if (fread(&value, 1, sizeof(value), ur) != sizeof(value)) value = 0;
      fclose(ur);
    }
  }
#endif
  value ^= (uint64_t)(uintptr_t)&counter;
  value ^= ((uint64_t)(uint32_t)time(NULL)) << 32;
  value ^= (uint64_t)clock();
#if defined(_WIN32)
  value ^= (uint64_t)(InterlockedIncrement64(&counter) - 1); /* old value */
#else
  value ^= atomic_fetch_add_explicit(&counter, 1, memory_order_relaxed);
#endif
  return value;
}

bool cf_temp_directory(char* out, size_t cap) {
  if (out == NULL || cap == 0) return false;
  out[0] = '\0';
#if defined(_WIN32)
  /* std::filesystem::temp_directory_path uses GetTempPathW; the narrow
   * GetTempPathA mirrors it within cfull's narrow-path convention
   * (residual codepage limitation: header comment). Dynamic sizing:
   * query the required length first (GetTempPathA with a NULL buffer
   * returns the required size including the NUL), then copy into a
   * heap buffer of exactly that size; a directory longer than the
   * caller's cap is a graceful false, never a truncation. */
  {
    DWORD needed = GetTempPathA(0, NULL);
    DWORD length;
    char* buffer;
    if (needed == 0 || (size_t)needed > cap) return false;
    buffer = (char*)malloc(needed);
    if (buffer == NULL) return false;
    length = GetTempPathA(needed, buffer);
    if (length == 0 || length >= needed) {
      free(buffer);
      return false;
    }
    memcpy(out, buffer, (size_t)length + 1);
    free(buffer);
    return true;
  }
#else
  {
    const char* dir = getenv("TMPDIR");
    size_t len;
    if (dir == NULL || dir[0] == '\0') dir = "/tmp";
    len = strlen(dir);
    if (len + 2 > cap) return false;
    memcpy(out, dir, len);
    if (len == 0 || out[len - 1] != '/') out[len++] = '/';
    out[len] = '\0';
    return true;
  }
#endif
}

CfTempCreateStatus cf_fopen_binary_exclusive_create(const char* path, FILE** out) {
  if (out != NULL) *out = NULL;
  if (path == NULL || out == NULL) return CF_TEMP_FAILED;
#if defined(_WIN32)
  {
    HANDLE handle = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_NEW,
                                FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD last_error;
    int fd;
    FILE* created;
    if (handle == INVALID_HANDLE_VALUE) {
      last_error = GetLastError();
      return (last_error == ERROR_FILE_EXISTS || last_error == ERROR_ALREADY_EXISTS)
                 ? CF_TEMP_ALREADY_EXISTS
                 : CF_TEMP_FAILED;
    }
    fd = _open_osfhandle((intptr_t)handle, _O_BINARY);
    if (fd < 0) {
      CloseHandle(handle);
      /* Intentional divergence from the baseline bug (temp_file.cpp:
       * _open_osfhandle/_fdopen failure orphans the created temp):
       * delete the just-created file so no empty temp is left behind.
       * No observable stdout/counter change (retry loop continues). */
      (void)DeleteFileA(path);
      return CF_TEMP_FAILED;
    }
    created = _fdopen(fd, "wb");
    if (created == NULL) {
      _close(fd); /* closing the fd closes the underlying handle */
      (void)DeleteFileA(path); /* see above: no orphaned temp */
      return CF_TEMP_FAILED;
    }
    *out = created;
    return CF_TEMP_CREATED;
  }
#else
  {
    int flags = O_WRONLY | O_CREAT | O_EXCL;
#if defined(O_CLOEXEC)
    flags |= O_CLOEXEC;
#endif
    {
      const int fd = open(path, flags, 0600);
      FILE* created;
      if (fd < 0)
        return errno == EEXIST ? CF_TEMP_ALREADY_EXISTS : CF_TEMP_FAILED;
      created = fdopen(fd, "wb");
      if (created == NULL) {
        close(fd);
        (void)unlink(path); /* no orphaned temp (see Windows branch) */
        return CF_TEMP_FAILED;
      }
      *out = created;
      return CF_TEMP_CREATED;
    }
  }
#endif
}

bool cf_create_exclusive_temp_file(const char* prefix, const char* suffix,
                                   char* path_out, size_t path_cap, FILE** out) {
  char directory[CF_TEMP_PATH_FALLBACK];
  size_t dir_len;
  const char* sep;
  int attempt;
  if (out != NULL) *out = NULL;
  if (path_out != NULL && path_cap > 0) path_out[0] = '\0';
  if (prefix == NULL || suffix == NULL || path_out == NULL || path_cap == 0 || out == NULL)
    return false;
  if (!cf_temp_directory(directory, sizeof(directory))) return false;
  dir_len = strlen(directory);
  /* Join separator: none when the directory already ends with one
   * (GetTempPathA always does on Windows), else the platform separator. */
  if (dir_len == 0 || directory[dir_len - 1] == '/' ||
#if defined(_WIN32)
      directory[dir_len - 1] == '\\'
#else
      false
#endif
  ) {
    sep = "";
  } else {
#if defined(_WIN32)
    sep = "\\";
#else
    sep = "/";
#endif
  }
  for (attempt = 0; attempt < CF_MAX_EXCLUSIVE_CREATE_ATTEMPTS; attempt++) {
    const uint64_t unique = cf_temp_unique();
    char candidate[CF_TEMP_PATH_FALLBACK];
    int written;
    /* Candidate must fit both buffers; a too-long candidate is a
     * graceful false (upstream rc2 "cannot create temporary file..."),
     * never a silently truncated path (the baseline retries only
     * collisions/failures of the create itself, bounded by the
     * attempt count; candidate length varies by at most the decimal
     * digit count across attempts, so retrying cannot help). */
    written = snprintf(candidate, sizeof(candidate), "%s%s%s%llu%s", directory, sep, prefix,
                       (unsigned long long)unique, suffix);
    if (written < 0 || (size_t)written >= sizeof(candidate) || (size_t)written + 1 > path_cap)
      return false;
    /* Last tried name survives a failed loop (see temp_file.hpp). */
    memcpy(path_out, candidate, (size_t)written + 1);
    if (cf_fopen_binary_exclusive_create(candidate, out) != CF_TEMP_CREATED) {
      *out = NULL;
      continue;
    }
    setvbuf(*out, NULL, _IOFBF, 1 << 16);
    return true;
  }
  *out = NULL;
  return false;
}

void cf_remove_file_quietly(const char* path) {
  if (path != NULL && path[0] != '\0') (void)remove(path);
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
