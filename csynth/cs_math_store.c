/* cs_math_store.c - C port of certificates/math_certificate_store.cpp.
 * See cs_math_store.h for the placement decision and cache semantics.
 * The staged file is created with cf_fopen_binary_exclusive_create
 * (cfull/cf_tempfile.c, compiled into synth_c_lib directly, mirroring
 * cfcert's direct compilation of cfull sources) inside an exclusively
 * created staging directory, so a pre-planted symlink at the staging
 * path is never followed. */
#if defined(_WIN32) && !defined(_CRT_RAND_S)
#define _CRT_RAND_S 1 /* declares rand_s in <stdlib.h> */
#endif
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif
#include "cs_math_store.h"

#include "cf_math.h"
#include "cf_tempfile.h"
#include "cs_bounds.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#if defined(_WIN32)
#include <direct.h>
#else
#include <stdint.h>
#include <unistd.h>
#endif

static FILE *cs_store_fopen(const char *path, const char *mode) {
#if defined(_WIN32)
  FILE *stream = NULL;
  if (fopen_s(&stream, path, mode) != 0) return NULL;
  return stream;
#else
  return fopen(path, mode);
#endif
}

static int store_fail(char *err, size_t err_cap, const char *fmt, ...) {
  if (err != NULL && err_cap > 0) {
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(err, err_cap, fmt, ap);
    va_end(ap);
  }
  return -1;
}

static int path_is_directory(const char *path) {
  struct stat st;
  if (stat(path, &st) != 0) return 0;
#if defined(_WIN32)
  return (st.st_mode & _S_IFDIR) != 0;
#else
  return S_ISDIR(st.st_mode);
#endif
}

static int make_one_directory(const char *path) {
  int rc;
#if defined(_WIN32)
  rc = _mkdir(path);
#else
  rc = mkdir(path, 0777);
#endif
  if (rc == 0) return 0;
  return path_is_directory(path) ? 0 : -1;
}

/* std::filesystem::create_directories equivalent for narrow paths. */
static int create_directories(const char *directory) {
  char *copy;
  size_t len, i;
  if (!directory || directory[0] == '\0') return -1;
  len = strlen(directory);
  copy = (char *)malloc(len + 1);
  if (!copy) return -1;
  memcpy(copy, directory, len + 1);
  /* Strip trailing separators (but keep a lone root "/"). */
  while (len > 1 && (copy[len - 1] == '/' || copy[len - 1] == '\\')) {
    copy[--len] = '\0';
  }
  for (i = 0; i < len; ++i) {
    if (copy[i] == '/' || copy[i] == '\\') {
      if (i == 0) continue; /* root component */
      if (i == 2 && len > 1 && copy[1] == ':') continue; /* drive root */
      copy[i] = '\0';
      if (make_one_directory(copy) != 0) {
        free(copy);
        return -1;
      }
      copy[i] = '/';
    }
  }
  if (make_one_directory(copy) != 0) {
    free(copy);
    return -1;
  }
  free(copy);
  return 0;
}

static char *join_path(const char *directory, const char *name) {
  size_t dlen, nlen;
  int need_sep;
  char *out;
  if (!directory || directory[0] == '\0') {
    out = (char *)malloc(strlen(name) + 1);
    if (out) memcpy(out, name, strlen(name) + 1);
    return out;
  }
  dlen = strlen(directory);
  nlen = strlen(name);
  need_sep = !(directory[dlen - 1] == '/' || directory[dlen - 1] == '\\');
  out = (char *)malloc(dlen + (size_t)need_sep + nlen + 1);
  if (!out) return NULL;
  memcpy(out, directory, dlen);
  if (need_sep) out[dlen++] = '/';
  memcpy(out + dlen, name, nlen + 1);
  return out;
}

static uint64_t store_unique(void) {
  static uint64_t counter = 0;
  uint64_t value = 0;
#if defined(_WIN32)
  /* Not atomic: staging names only need uniqueness within one process,
   * and the exclusive mkdir is the actual test (cf. cf_tempfile.c,
   * which uses an atomic counter for concurrent library callers). */
  unsigned int r0 = 0, r1 = 0;
  if (rand_s(&r0) == 0 && rand_s(&r1) == 0)
    value = ((uint64_t)r0 << 32) ^ (uint64_t)r1;
#else
  {
    FILE *ur = cs_store_fopen("/dev/urandom", "rb");
    if (ur != NULL) {
      if (fread(&value, 1, sizeof(value), ur) != sizeof(value)) value = 0;
      fclose(ur);
    }
  }
  value ^= (uint64_t)(unsigned long)getpid();
#endif
  value ^= (uint64_t)(uintptr_t)&counter;
  value ^= ((uint64_t)(uint32_t)time(NULL)) << 32;
  value ^= (uint64_t)clock();
  value ^= counter++;
  return value;
}

/* Reserve an exclusively created staging directory under `directory`:
 * 16 bounded attempts with fresh random names (C++ reserve_stage,
 * whose create_directory returns false for a pre-existing name and
 * retries; a directory this call did not create is never reused). On
 * success returns a malloc'd path owned by the caller. */
static char *reserve_stage_exclusive(const char *directory) {
  int attempt;
  for (attempt = 0; attempt < 16; ++attempt) {
    char name[96];
    char *path;
    int rc;
    (void)snprintf(name, sizeof(name), ".math-write-%llx-%llx",
                   (unsigned long long)store_unique(),
                   (unsigned long long)store_unique());
    path = join_path(directory, name);
    if (!path) return NULL;
#if defined(_WIN32)
    rc = _mkdir(path);
#else
    rc = mkdir(path, 0777);
#endif
    if (rc == 0) return path;
    free(path);
  }
  return NULL;
}

static void remove_stage(const char *pending, const char *stage) {
  if (pending) (void)remove(pending);
  if (stage) {
#if defined(_WIN32)
    (void)_rmdir(stage);
#else
    (void)rmdir(stage);
#endif
  }
}

static char *read_entire_file(const char *path, size_t *len_out) {
  FILE *input = cs_store_fopen(path, "rb");
  char *buffer = NULL;
  size_t len = 0, cap = 0;
  if (!input) return NULL;
  for (;;) {
    size_t got;
    if (len + 8192 + 1 > cap) {
      const size_t need = len + 8192 + 1;
      const size_t next_cap = cap ? cap * 2 : 8192;
      char *next =
          (char *)realloc(buffer, next_cap > need ? next_cap : need);
      if (!next) {
        free(buffer);
        fclose(input);
        return NULL;
      }
      buffer = next;
      cap = next_cap > need ? next_cap : need;
    }
    got = fread(buffer + len, 1, 8192, input);
    len += got;
    if (got < 8192) {
      if (ferror(input)) {
        free(buffer);
        fclose(input);
        return NULL;
      }
      break;
    }
  }
  fclose(input);
  buffer[len] = '\0';
  *len_out = len;
  return buffer;
}

/* Check-on-hit load: returns 1 and fills *out (malloc-owned strings,
 * reused = 1) only when the file at `path` is a valid certificate for
 * exactly `target`; every other outcome is a miss (0), mirroring the
 * C++ load_certificate returning nullopt. */
static int load_certificate(const char *path, CfMathTarget target,
                            CsStoredMathCertificate *out) {
  size_t len = 0;
  char *text;
  CfMathBound bound;
  char err[256];
  char *path_copy;
  err[0] = '\0';
  text = read_entire_file(path, &len);
  if (!text) return 0;
  if (cf_check_math_certificate_text(text, len, &target, &bound, err,
                                     sizeof(err)) != 0) {
    free(text);
    return 0;
  }
  path_copy = (char *)malloc(strlen(path) + 1);
  if (!path_copy) {
    free(text);
    return 0;
  }
  memcpy(path_copy, path, strlen(path) + 1);
  out->path = path_copy;
  out->text = text;
  out->lower = bound.lower;
  out->reused = 1;
  return 1;
}

void cs_stored_math_certificate_release(CsStoredMathCertificate *stored) {
  if (!stored) return;
  free(stored->path);
  free(stored->text);
  stored->path = NULL;
  stored->text = NULL;
  stored->lower = 0;
  stored->reused = 0;
}

int cs_get_math_certificate(const char *directory, int n,
                            const uint8_t *truth, const uint8_t *care,
                            size_t rows, int enumerate_four,
                            CsStoredMathCertificate *out, char *err,
                            size_t err_cap) {
  CsMathTarget cs_target;
  CfMathTarget target;
  char name[96];
  char *path = NULL;
  char *text = NULL;
  char *stage = NULL;
  char *pending = NULL;
  int lower = 0;
  int result = -1;

  if (out) {
    out->path = NULL;
    out->text = NULL;
    out->lower = 0;
    out->reused = 0;
  }
  if (!directory || !out || !truth || !care)
    return store_fail(err, err_cap, "invalid mathematical certificate arguments");
  if (cs_pack_math_target(n, truth, care, rows, &cs_target) != 0)
    return store_fail(err, err_cap, "invalid mathematical certificate target");
  target.inputs = cs_target.inputs;
  target.truth = cs_target.truth;
  target.care = cs_target.care;

  /* Build the exact C++ key (see header). */
  (void)snprintf(name, sizeof(name), "aig-bound-1-%sn%d-%llx-%llx.math",
                 (enumerate_four && n >= 4) ? "four-" : "", n,
                 (unsigned long long)target.truth,
                 (unsigned long long)target.care);
  path = join_path(directory, name);
  if (!path)
    return store_fail(err, err_cap, "out of memory");

  if (load_certificate(path, target, out)) {
    free(path);
    return 0;
  }

  text = cs_format_math_certificate(n, truth, care, rows, enumerate_four);
  if (!text) {
    (void)store_fail(err, err_cap, "cannot generate mathematical certificate");
    goto done;
  }
  {
    CfMathBound bound;
    char check_err[256];
    check_err[0] = '\0';
    if (cf_check_math_certificate_text(text, strlen(text), &target, &bound,
                                       check_err, sizeof(check_err)) != 0) {
      (void)store_fail(err, err_cap, "%s",
                       check_err[0] ? check_err : "generated certificate failed its check");
      goto done;
    }
    lower = bound.lower;
  }

  if (create_directories(directory) != 0) {
    (void)store_fail(err, err_cap, "cannot create mathematical certificate directory");
    goto done;
  }
  stage = reserve_stage_exclusive(directory);
  if (!stage) {
    (void)store_fail(err, err_cap,
                     "cannot reserve a mathematical certificate staging directory");
    goto done;
  }
  pending = join_path(stage, "certificate.math");
  if (!pending) {
    (void)store_fail(err, err_cap, "out of memory");
    goto done;
  }
  {
    FILE *output = NULL;
    const CfTempCreateStatus created =
        cf_fopen_binary_exclusive_create(pending, &output);
    const size_t text_len = strlen(text);
    if (created != CF_TEMP_CREATED || !output) {
      (void)store_fail(err, err_cap, "cannot open staged mathematical certificate");
      goto done;
    }
    if ((text_len > 0 && fwrite(text, 1, text_len, output) != text_len) ||
        fclose(output) != 0) {
      (void)store_fail(err, err_cap,
                       "cannot finish staged mathematical certificate");
      goto done;
    }
  }

  /* Publish the complete proof in one rename. If a competing
   * publication prevents this rename, use its result only after
   * checking it. */
  if (rename(pending, path) != 0) {
    if (load_certificate(path, target, out)) {
      result = 0;
      goto done;
    }
    /* Windows rename() will not replace an existing file, so a corrupt
     * incumbent that failed check-on-hit blocks publication here (the
     * C++ std::filesystem::rename replaces it). Remove it and retry
     * once; a valid competing publication would have been used above,
     * and anything raced in meanwhile is still checked by callers via
     * the returned copy only after the second load below. */
    (void)remove(path);
    if (rename(pending, path) != 0) {
      if (load_certificate(path, target, out)) {
        result = 0;
        goto done;
      }
      (void)store_fail(err, err_cap, "cannot publish mathematical certificate");
      goto done;
    }
  }

  out->path = path;
  path = NULL; /* ownership moved to *out */
  out->text = text;
  text = NULL;
  out->lower = lower;
  out->reused = 0;
  result = 0;

done:
  remove_stage(pending, stage);
  free(pending);
  free(stage);
  free(path);
  free(text);
  if (result != 0 && out) cs_stored_math_certificate_release(out);
  return result;
}

int cs_certified_first_gate_floors(int n, const uint8_t *truth,
                                   const uint8_t *care, size_t rows,
                                   int *out_floors,
                                   size_t out_capacity_ints,
                                   size_t *out_pair_count) {
  CsMathTarget cs_target;
  CfMathTarget target;
  CfMathBound restrictions[6][2];
  size_t pair_count = 0;
  size_t pair_index = 0;
  int axis, value, second, first, op_index;
  static const int operations[4] = {8, 2, 4, 14};

  if (out_pair_count) *out_pair_count = 0;
  if (!truth || !care) return -1;
  if (cs_pack_math_target(n, truth, care, rows, &cs_target) != 0) return -1;
  if (n >= 2) pair_count = (size_t)(n * (n - 1) / 2);
  if (pair_count > 0 && (!out_floors || out_capacity_ints < pair_count * 4))
    return -1;
  if (n < 2) return 0;

  target.inputs = cs_target.inputs;
  target.truth = cs_target.truth;
  target.care = cs_target.care;

  for (axis = 0; axis < n; ++axis) {
    for (value = 0; value < 2; ++value) {
      uint8_t sub_truth[32], sub_care[32];
      size_t sub_rows = 0;
      size_t row;
      CsMathTarget projected;
      CfMathTarget projected_cf;
      char *proof;
      CfMathBound bound;
      char err[256];
      for (row = 0; row < rows; ++row) {
        if ((int)((row >> axis) & 1u) != value) continue;
        sub_truth[sub_rows] = truth[row];
        sub_care[sub_rows] = care[row];
        ++sub_rows;
      }
      if (cs_pack_math_target(n - 1, sub_truth, sub_care, sub_rows,
                              &projected) != 0)
        return -1;
      proof = cs_format_math_certificate(n - 1, sub_truth, sub_care, sub_rows, 0);
      if (!proof) return -1;
      projected_cf.inputs = projected.inputs;
      projected_cf.truth = projected.truth;
      projected_cf.care = projected.care;
      err[0] = '\0';
      if (cf_check_math_certificate_text(proof, strlen(proof), &projected_cf,
                                         &bound, err, sizeof(err)) != 0) {
        free(proof);
        return -1;
      }
      free(proof);
      restrictions[axis][value] = bound;
    }
  }

  for (second = 1; second < n; ++second) {
    for (first = 0; first < second; ++first) {
      for (op_index = 0; op_index < 4; ++op_index) {
        const int floor = cf_checked_first_gate_floor(
            target, first, second, operations[op_index],
            restrictions[first], restrictions[second]);
        if (floor < 0) return -1;
        out_floors[pair_index * 4 + (size_t)op_index] = floor;
      }
      ++pair_index;
    }
  }
  if (out_pair_count) *out_pair_count = pair_index;
  return 0;
}
