/* test_cf_io.c - P2 input parity unit tests: gzip inflate roundtrips
 * (stored/fixed/dynamic/multi-member), corrupt-stream errors (baseline
 * strings), the SYNSAT_MAX_DECOMPRESSED_BYTES cap/invalid env handling,
 * exclusive-create temp files, cf_open_cnf_input plain/gzip/xz
 * integration, and SHA256 formula-id golden vectors (Python hashlib
 * over the formula_id.hpp canonical serialization; gate-CNF goldens are
 * checked end-to-end by the evidence runner, these pin small edges).
 *
 * Gzip vectors in cf_io_vectors.h were generated offline with Python
 * gzip/zlib (levels 0/9, Z_FIXED, concatenated members); the expected
 * raw bytes are embedded alongside. Xz vectors (SYNSAT_HAVE_LIBLZMA
 * builds only) were generated offline with Python lzma (FORMAT_XZ,
 * CHECK_CRC64, presets 0/6/9) -- the independent-encoder intent of
 * tests/test_decompress.cpp kPythonXzA/B; kXZ_A6 is byte-identical to
 * tests/data/xz_tiny.cnf.xz. The no-liblzma build keeps the baseline
 * .xz reject-with-remedy expectation. Phase 3 also adds cf_memory_info
 * sanity checks in test_cf_memory_info.c. */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L /* setenv/unsetenv declarations under -std=c17 */
#endif
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cf_decompress.h"
#include "cf_sha256.h"
#include "cf_tempfile.h"

#include "cf_io_vectors.h"

static int g_fails = 0;
static int g_checks = 0;

/* tmpfile_s on Windows (tmpfile is deprecated there, incl. clang-cl). */
static FILE* cf_make_tmpfile(void) {
#if defined(_WIN32)
  FILE* f = NULL;
  return tmpfile_s(&f) == 0 ? f : NULL;
#else
  return tmpfile();
#endif
}

#define CHECK(cond, ...)                                       \
  do {                                                         \
    g_checks++;                                                \
    if (!(cond)) {                                             \
      g_fails++;                                               \
      printf("FAIL %s:%d: ", __FILE__, __LINE__);              \
      printf(__VA_ARGS__);                                     \
      printf("\n");                                            \
    }                                                          \
  } while (0)

static bool cf_roundtrip(const unsigned char* comp, size_t comp_len,
                         const unsigned char* raw, size_t raw_len, const char* tag) {
  FILE* in = cf_make_tmpfile();
  FILE* out = cf_make_tmpfile();
  char error[1024];
  unsigned char got[8192];
  size_t n;
  bool ok;
  if (in == NULL || out == NULL) {
    printf("FAIL %s: cf_make_tmpfile()\n", tag);
    g_fails++;
    if (in) fclose(in);
    if (out) fclose(out);
    return false;
  }
  if (fwrite(comp, 1, comp_len, in) != comp_len) {
    printf("FAIL %s: fwrite input\n", tag);
    g_fails++;
    fclose(in);
    fclose(out);
    return false;
  }
  rewind(in);
  ok = cf_decompress_gzip_stream(in, out, error, sizeof(error));
  if (!ok) {
    printf("FAIL %s: decompress failed: %s\n", tag, error);
    g_fails++;
    fclose(in);
    fclose(out);
    return false;
  }
  fflush(out);
  rewind(out);
  n = fread(got, 1, sizeof(got), out);
  fclose(in);
  fclose(out);
  if (n != raw_len || memcmp(got, raw, raw_len) != 0) {
    printf("FAIL %s: roundtrip mismatch n=%zu want=%zu\n", tag, n, raw_len);
    g_fails++;
    return false;
  }
  return true;
}

static bool cf_expect_error(const unsigned char* comp, size_t comp_len, const char* needle,
                            const char* tag) {
  FILE* in = cf_make_tmpfile();
  FILE* out = cf_make_tmpfile();
  char error[1024];
  bool ok;
  if (in == NULL || out == NULL) {
    printf("FAIL %s: cf_make_tmpfile()\n", tag);
    g_fails++;
    if (in) fclose(in);
    if (out) fclose(out);
    return false;
  }
  (void)fwrite(comp, 1, comp_len, in);
  rewind(in);
  error[0] = '\0';
  ok = cf_decompress_gzip_stream(in, out, error, sizeof(error));
  fclose(in);
  fclose(out);
  if (ok || strstr(error, needle) == NULL) {
    printf("FAIL %s: want error containing '%s', got ok=%d error='%s'\n", tag, needle, (int)ok,
           error);
    g_fails++;
    return false;
  }
  return true;
}

#ifdef SYNSAT_HAVE_LIBLZMA
static bool cf_xz_roundtrip(const unsigned char* comp, size_t comp_len, const unsigned char* raw,
                            size_t raw_len, const char* tag) {
  FILE* in = cf_make_tmpfile();
  FILE* out = cf_make_tmpfile();
  char error[1024];
  unsigned char got[8192];
  size_t n;
  bool ok;
  if (in == NULL || out == NULL) {
    printf("FAIL %s: cf_make_tmpfile()\n", tag);
    g_fails++;
    if (in) fclose(in);
    if (out) fclose(out);
    return false;
  }
  if (fwrite(comp, 1, comp_len, in) != comp_len) {
    printf("FAIL %s: fwrite input\n", tag);
    g_fails++;
    fclose(in);
    fclose(out);
    return false;
  }
  rewind(in);
  ok = cf_decompress_xz_stream(in, out, error, sizeof(error));
  if (!ok) {
    printf("FAIL %s: xz decompress failed: %s\n", tag, error);
    g_fails++;
    fclose(in);
    fclose(out);
    return false;
  }
  fflush(out);
  rewind(out);
  n = fread(got, 1, sizeof(got), out);
  fclose(in);
  fclose(out);
  if (n != raw_len || memcmp(got, raw, raw_len) != 0) {
    printf("FAIL %s: xz roundtrip mismatch n=%zu want=%zu\n", tag, n, raw_len);
    g_fails++;
    return false;
  }
  return true;
}

static bool cf_xz_expect_error(const unsigned char* comp, size_t comp_len, const char* needle,
                               const char* tag) {
  FILE* in = cf_make_tmpfile();
  FILE* out = cf_make_tmpfile();
  char error[1024];
  bool ok;
  if (in == NULL || out == NULL) {
    printf("FAIL %s: cf_make_tmpfile()\n", tag);
    g_fails++;
    if (in) fclose(in);
    if (out) fclose(out);
    return false;
  }
  (void)fwrite(comp, 1, comp_len, in);
  rewind(in);
  error[0] = '\0';
  ok = cf_decompress_xz_stream(in, out, error, sizeof(error));
  fclose(in);
  fclose(out);
  if (ok || strstr(error, needle) == NULL) {
    printf("FAIL %s: want xz error containing '%s', got ok=%d error='%s'\n", tag, needle,
           (int)ok, error);
    g_fails++;
    return false;
  }
  return true;
}

/* liblzma may classify an early end as BUF_ERROR (truncated) or a final
 * check failure as DATA_ERROR (corrupt); accept either wording, but
 * require the xz naming (mirrors expect_xz_rejected_either in
 * tests/test_decompress.cpp). */
static bool cf_xz_expect_rejected_either(const unsigned char* comp, size_t comp_len,
                                         const char* tag) {
  FILE* in = cf_make_tmpfile();
  FILE* out = cf_make_tmpfile();
  char error[1024];
  bool ok;
  if (in == NULL || out == NULL) {
    printf("FAIL %s: cf_make_tmpfile()\n", tag);
    g_fails++;
    if (in) fclose(in);
    if (out) fclose(out);
    return false;
  }
  (void)fwrite(comp, 1, comp_len, in);
  rewind(in);
  error[0] = '\0';
  ok = cf_decompress_xz_stream(in, out, error, sizeof(error));
  fclose(in);
  fclose(out);
  if (ok || strstr(error, "xz") == NULL ||
      (strstr(error, "truncated") == NULL && strstr(error, "corrupt") == NULL)) {
    printf("FAIL %s: want xz truncated/corrupt rejection, got ok=%d error='%s'\n", tag,
           (int)ok, error);
    g_fails++;
    return false;
  }
  return true;
}
#endif /* SYNSAT_HAVE_LIBLZMA */

#if defined(_WIN32)
static void cf_set_env(const char* value) { (void)_putenv_s("SYNSAT_MAX_DECOMPRESSED_BYTES", value); }
static void cf_unset_env(void) { (void)_putenv_s("SYNSAT_MAX_DECOMPRESSED_BYTES", ""); }
#else
static void cf_set_env(const char* value) { setenv("SYNSAT_MAX_DECOMPRESSED_BYTES", value, 1); }
static void cf_unset_env(void) { unsetenv("SYNSAT_MAX_DECOMPRESSED_BYTES"); }
#endif

static void cf_check_formula_id(int32_t nvars, const int32_t* flat, const size_t* lens,
                                size_t nclauses, const char* want_hex, const char* tag) {
  CfFormulaIdBuilder builder;
  char hex[65];
  size_t i, offset = 0;
  cf_sha256_reset(&builder.sha);
  builder.seeded = false;
  cf_formula_id_reset(&builder, nvars);
  for (i = 0; i < nclauses; i++) {
    cf_formula_id_add_clause(&builder, flat + offset, lens[i]);
    offset += lens[i];
  }
  cf_formula_id_finish_hex(&builder, hex);
  CHECK(strcmp(hex, want_hex) == 0, "%s: formula id %s want %s", tag, hex, want_hex);
}

static bool cf_file_missing(const char* path) {
  FILE* f;
#if defined(_WIN32)
  if (fopen_s(&f, path, "rb") != 0) return true;
#else
  f = fopen(path, "rb");
  if (f == NULL) return true;
#endif
  fclose(f);
  return false;
}

int main(void) {
  /* gzip roundtrips */
  cf_roundtrip(kTINY_STORED, sizeof(kTINY_STORED), kTINY_STORED_RAW, sizeof(kTINY_STORED_RAW),
               "stored");
  cf_roundtrip(kTINY_FIXED, sizeof(kTINY_FIXED), kTINY_FIXED_RAW, sizeof(kTINY_FIXED_RAW),
               "fixed");
  cf_roundtrip(kBIG_DYNAMIC, sizeof(kBIG_DYNAMIC), kBIG_DYNAMIC_RAW, sizeof(kBIG_DYNAMIC_RAW),
               "dynamic");
  cf_roundtrip(kMULTI, sizeof(kMULTI), kMULTI_RAW, sizeof(kMULTI_RAW), "multi-member");

  /* corrupt streams: baseline-identical diagnostics */
  cf_expect_error(kBIG_BADCRC, sizeof(kBIG_BADCRC), "corrupt gzip input: CRC32 mismatch",
                  "bad-crc");
  cf_expect_error(kBIG_TRUNC, sizeof(kBIG_TRUNC), "truncated gzip input", "truncated");
  cf_expect_error(kTINY_BADSTORED, sizeof(kTINY_BADSTORED),
                  "corrupt gzip input: stored block length check failed", "bad-stored-len");

  /* env cap: invalid fails closed, small cap limits, unset restores */
  cf_set_env("abc");
  cf_expect_error(kTINY_FIXED, sizeof(kTINY_FIXED),
                  "invalid SYNSAT_MAX_DECOMPRESSED_BYTES: expected a positive decimal byte "
                  "count",
                  "env-invalid");
  cf_set_env("5");
  cf_expect_error(kTINY_FIXED, sizeof(kTINY_FIXED), "exceeds limit of 5 bytes", "env-cap5");
  cf_unset_env();
  cf_roundtrip(kTINY_FIXED, sizeof(kTINY_FIXED), kTINY_FIXED_RAW, sizeof(kTINY_FIXED_RAW),
               "env-restored");

#ifdef SYNSAT_HAVE_LIBLZMA
  /* xz roundtrips: independent-encoder fixtures (preset dict variants),
   * concatenated streams, and the cumulative cap/invalid-env handling
   * through the shared resolver. */
  CHECK(CF_XZ_DECODER_MEM_LIMIT_BYTES == (UINT64_C(256) << 20), "xz decoder memlimit constant");
  cf_xz_roundtrip(kXZ_A6, sizeof(kXZ_A6), kXZ_A_RAW, sizeof(kXZ_A_RAW), "xz preset6");
  cf_xz_roundtrip(kXZ_A_PRESET0, sizeof(kXZ_A_PRESET0), kXZ_A_RAW, sizeof(kXZ_A_RAW),
                  "xz preset0 dict256k");
  cf_xz_roundtrip(kXZ_A_PRESET9, sizeof(kXZ_A_PRESET9), kXZ_A_RAW, sizeof(kXZ_A_RAW),
                  "xz preset9 dict64m");
  {
    unsigned char concat_comp[sizeof(kXZ_A6) + sizeof(kXZ_B6)];
    unsigned char concat_raw[sizeof(kXZ_A_RAW) + sizeof(kXZ_B_RAW)];
    memcpy(concat_comp, kXZ_A6, sizeof(kXZ_A6));
    memcpy(concat_comp + sizeof(kXZ_A6), kXZ_B6, sizeof(kXZ_B6));
    memcpy(concat_raw, kXZ_A_RAW, sizeof(kXZ_A_RAW));
    memcpy(concat_raw + sizeof(kXZ_A_RAW), kXZ_B_RAW, sizeof(kXZ_B_RAW));
    cf_xz_roundtrip(concat_comp, sizeof(concat_comp), concat_raw, sizeof(concat_raw),
                    "xz concatenated");
    /* cumulative cap across streams: A+B = sizeof(concat_raw) bytes. */
    cf_set_env("38");
    cf_xz_expect_error(concat_comp, sizeof(concat_comp),
                       "xz decompressed size exceeds limit of 38 bytes (cumulative across all "
                       "xz streams; see SYNSAT_MAX_DECOMPRESSED_BYTES)",
                       "xz cumulative cap38");
    cf_set_env("39");
    cf_xz_roundtrip(concat_comp, sizeof(concat_comp), concat_raw, sizeof(concat_raw),
                    "xz at-cap39");
    cf_unset_env();
  }
  cf_set_env("29");
  cf_xz_expect_error(kXZ_A6, sizeof(kXZ_A6),
                     "xz decompressed size exceeds limit of 29 bytes", "xz cap29");
  cf_set_env("30");
  cf_xz_roundtrip(kXZ_A6, sizeof(kXZ_A6), kXZ_A_RAW, sizeof(kXZ_A_RAW), "xz at-cap30");
  cf_set_env("abc");
  cf_xz_expect_error(kXZ_A6, sizeof(kXZ_A6),
                     "invalid SYNSAT_MAX_DECOMPRESSED_BYTES: expected a positive decimal byte "
                     "count",
                     "xz env-invalid");
  cf_unset_env();
  cf_xz_roundtrip(kXZ_A6, sizeof(kXZ_A6), kXZ_A_RAW, sizeof(kXZ_A_RAW), "xz env-restored");

  /* xz corrupt/truncated/dict-too-large/wrong-magic rejections. */
  cf_xz_expect_rejected_either(kXZ_A6, sizeof(kXZ_A6) - 4, "xz truncated tail");
  {
    unsigned char flipped[sizeof(kXZ_A6)];
    memcpy(flipped, kXZ_A6, sizeof(flipped));
    flipped[sizeof(flipped) - 8] ^= 0xff;
    cf_xz_expect_rejected_either(flipped, sizeof(flipped), "xz flipped check byte");
  }
  {
    unsigned char tailed[sizeof(kXZ_A6) + 4];
    memcpy(tailed, kXZ_A6, sizeof(kXZ_A6));
    memcpy(tailed + sizeof(kXZ_A6), "XYZ!", 4);
    cf_xz_expect_rejected_either(tailed, sizeof(tailed), "xz garbage tail");
  }
  {
    static const unsigned char magic_only[6] = {0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00};
    cf_xz_expect_rejected_either(magic_only, sizeof(magic_only), "xz magic only");
  }
  {
    static const unsigned char not_xz[] = "this is not an xz stream at all, plain bytes here";
    cf_xz_expect_error(not_xz, sizeof(not_xz) - 1, "corrupt xz input", "xz wrong magic");
  }
  cf_xz_expect_error(kXZ_DICT_TOO_LARGE, sizeof(kXZ_DICT_TOO_LARGE),
                     "xz decoder memory limit of 268435456 bytes exceeded; decompress the .xz "
                     "input externally (xz -d or 7z x) and supply the .cnf",
                     "xz dict-too-large");
#endif /* SYNSAT_HAVE_LIBLZMA */

  /* formula-id goldens (Python hashlib, formula_id.hpp serialization) */
  {
    static const int32_t unit_clauses[] = {1, 2};
    static const size_t unit_lens[] = {1, 1};
    static const int32_t tiny_clauses[] = {1, 2, -2, 3, -1, -3};
    static const size_t tiny_lens[] = {2, 2, 2};
    static const size_t empty_len[] = {0};
    static const int32_t dummy[] = {0};
    cf_check_formula_id(0, dummy, empty_len, 0,
                        "0e2324f3b2bb7e83359563b06665eafe70b768ac427179300ec0045e39fba206",
                        "empty");
    cf_check_formula_id(2, unit_clauses, unit_lens, 2,
                        "ca71fe0cb0bac35c6090b96da25f5e4c4dde9099ec98271cc0d31c1b259ee2be",
                        "units");
    cf_check_formula_id(3, tiny_clauses, tiny_lens, 3,
                        "6778ed404ae8fa901e6d4dade835cfe4e26af7f253bd5b0e5a663e9f5542212f",
                        "tiny");
    cf_check_formula_id(1, dummy, empty_len, 1,
                        "2454a194eb28d4015f5d8e9f32dd05a1d98c36013245e927d34d82d2246aaa43",
                        "empty-clause");
  }

  /* exclusive-create temp files: distinct names, removal works */
  {
    char path_a[1024], path_b[1024];
    FILE* fa = NULL;
    FILE* fb = NULL;
    bool oka = cf_create_exclusive_temp_file("synsat-cnf-", ".tmp", path_a, sizeof(path_a), &fa);
    bool okb = cf_create_exclusive_temp_file("synsat-cnf-", ".tmp", path_b, sizeof(path_b), &fb);
    CHECK(oka && fa != NULL, "tempfile A created");
    CHECK(okb && fb != NULL, "tempfile B created");
    CHECK(oka && okb && strcmp(path_a, path_b) != 0, "tempfile names distinct");
    if (fa != NULL) {
      CHECK(fwrite("x", 1, 1, fa) == 1, "tempfile write");
      fclose(fa);
    }
    if (fb != NULL) fclose(fb);
    if (oka) {
      CHECK(!cf_file_missing(path_a), "tempfile A exists before remove");
      cf_remove_file_quietly(path_a);
      CHECK(cf_file_missing(path_a), "tempfile A removed");
    }
    if (okb) {
      cf_remove_file_quietly(path_b);
      CHECK(cf_file_missing(path_b), "tempfile B removed");
    }
  }

  /* cf_open_cnf_input: plain passthrough, gzip temp, xz rejection */
  {
    char plain_path[1024], gz_path[1024], xz_path[1024];
    FILE* maker = NULL;
    CfCnfInput opened;
    char error[4096];
    unsigned char got[8192];
    size_t n;
    bool ok;

    CHECK(cf_create_exclusive_temp_file("synsat-test-", ".cnf", plain_path, sizeof(plain_path),
                                        &maker),
          "plain maker");
    if (maker != NULL) {
      (void)fwrite(kTINY_FIXED_RAW, 1, sizeof(kTINY_FIXED_RAW), maker);
      fclose(maker);
      maker = NULL;
    }
    ok = cf_open_cnf_input(plain_path, &opened, error, sizeof(error));
    CHECK(ok && !opened.is_temporary, "plain open (error=%s)", ok ? "" : error);
    if (ok) {
      n = fread(got, 1, sizeof(got), opened.file);
      CHECK(n == sizeof(kTINY_FIXED_RAW) && memcmp(got, kTINY_FIXED_RAW, n) == 0,
            "plain content");
      cf_close_cnf_input(&opened);
      CHECK(!cf_file_missing(plain_path), "plain file survives close");
    }
    cf_remove_file_quietly(plain_path);

    CHECK(cf_create_exclusive_temp_file("synsat-test-", ".cnf.gz", gz_path, sizeof(gz_path),
                                        &maker),
          "gz maker");
    if (maker != NULL) {
      (void)fwrite(kTINY_FIXED, 1, sizeof(kTINY_FIXED), maker);
      fclose(maker);
      maker = NULL;
    }
    ok = cf_open_cnf_input(gz_path, &opened, error, sizeof(error));
    CHECK(ok && opened.is_temporary, "gzip open temp (error=%s)", ok ? "" : error);
    if (ok) {
      char temp_copy[8192];
      snprintf(temp_copy, sizeof(temp_copy), "%s", opened.temp_path);
      n = fread(got, 1, sizeof(got), opened.file);
      CHECK(n == sizeof(kTINY_FIXED_RAW) && memcmp(got, kTINY_FIXED_RAW, n) == 0, "gzip content");
      cf_close_cnf_input(&opened);
      CHECK(cf_file_missing(temp_copy), "gzip temp removed on close");
    }
    cf_remove_file_quietly(gz_path);

    CHECK(cf_create_exclusive_temp_file("synsat-test-", ".cnf.xz", xz_path, sizeof(xz_path),
                                        &maker),
          "xz maker");
    if (maker != NULL) {
      static const unsigned char xz_magic[6] = {0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00};
      (void)fwrite(xz_magic, 1, sizeof(xz_magic), maker);
      (void)fwrite("junk", 1, 4, maker);
      fclose(maker);
      maker = NULL;
    }
    error[0] = '\0';
    ok = cf_open_cnf_input(xz_path, &opened, error, sizeof(error));
#ifndef SYNSAT_HAVE_LIBLZMA
    CHECK(!ok && strstr(error, ".xz input not supported in this build") != NULL,
          "xz rejected: %s", error);
#else
    /* Magic + junk: the xz decoder must reject it as truncated/corrupt
     * (never the no-liblzma remedy), leaving no temp file behind. */
    CHECK(!ok && opened.file == NULL && !opened.is_temporary && strstr(error, "xz") != NULL &&
              (strstr(error, "truncated") != NULL || strstr(error, "corrupt") != NULL),
          "xz junk rejected: %s", error);
#endif
    cf_remove_file_quietly(xz_path);

#ifdef SYNSAT_HAVE_LIBLZMA
    /* Valid .xz integration: temporary decompressed file, plain twin
     * content, temp removed on close (mirrors the gzip block above). */
    CHECK(cf_create_exclusive_temp_file("synsat-test-", ".cnf.xz", xz_path, sizeof(xz_path),
                                        &maker),
          "xz valid maker");
    if (maker != NULL) {
      (void)fwrite(kXZ_A6, 1, sizeof(kXZ_A6), maker);
      fclose(maker);
      maker = NULL;
    }
    ok = cf_open_cnf_input(xz_path, &opened, error, sizeof(error));
    CHECK(ok && opened.is_temporary, "xz open temp (error=%s)", ok ? "" : error);
    if (ok) {
      char temp_copy[8192];
      snprintf(temp_copy, sizeof(temp_copy), "%s", opened.temp_path);
      n = fread(got, 1, sizeof(got), opened.file);
      CHECK(n == sizeof(kXZ_A_RAW) && memcmp(got, kXZ_A_RAW, n) == 0, "xz content");
      cf_close_cnf_input(&opened);
      CHECK(cf_file_missing(temp_copy), "xz temp removed on close");
    }
    cf_remove_file_quietly(xz_path);

    /* Truncated .xz integration: rejected, no temp file remains. */
    CHECK(cf_create_exclusive_temp_file("synsat-test-", ".cnf.xz", xz_path, sizeof(xz_path),
                                        &maker),
          "xz truncated maker");
    if (maker != NULL) {
      (void)fwrite(kXZ_A6, 1, sizeof(kXZ_A6) - 4, maker);
      fclose(maker);
      maker = NULL;
    }
    error[0] = '\0';
    ok = cf_open_cnf_input(xz_path, &opened, error, sizeof(error));
    CHECK(!ok && opened.file == NULL && !opened.is_temporary && opened.temp_path[0] == '\0' &&
              strstr(error, "xz") != NULL &&
              (strstr(error, "truncated") != NULL || strstr(error, "corrupt") != NULL),
          "xz truncated rejected: %s", error);
    cf_remove_file_quietly(xz_path);
#endif /* SYNSAT_HAVE_LIBLZMA */

    error[0] = '\0';
    ok = cf_open_cnf_input("synsat-no-such-dir-xyz/nope.cnf", &opened, error, sizeof(error));
    CHECK(!ok && strstr(error, "cannot open input:") != NULL, "missing rejected: %s", error);
  }

  printf("test_cf_io: %d checks, %d failures\n", g_checks, g_fails);
  return g_fails == 0 ? 0 : 1;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
