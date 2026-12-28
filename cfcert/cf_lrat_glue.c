/* cf_lrat_glue.c - C17 port of certificates/lrat_isa/main.cpp: the
 * native command-line wrapper for the Isabelle-verified lrat_isa
 * checker. The LLVM export (lrat_isa/lrat_isa_export.ll, kept
 * byte-for-byte from upstream lammich/lrat_isa) is compiled to an
 * object by clang (see the SYNSAT_BUILD_LRAT_ISA CMake blocks) and
 * linked with this glue plus lrat_isa/lib_isabelle_llvm.c.
 *
 * Observable contract mirrors the C++ wrapper exactly: plain mode
 * `lrat_isa <cnf> [<binary-proof>]` (proof from stdin when omitted)
 * and `--cube-lrup <package>` mode (only when argc == 3; a lone
 * --cube-lrup falls through to plain mode, as before). Verified
 * prints "s VERIFIED UNSAT" (cube mode first prints the covering
 * line) and exits 0; checker rejection prints "c ERROR" and exits 1;
 * usage errors print the three-line usage to stderr and exit 2;
 * open/parse failures print "synsat_lrat_isa: <message>" to stderr
 * and exit 1. Error message texts mirror the C++ std::system_error /
 * std::runtime_error what() strings (including the ": <strerror>"
 * suffixes; on Windows the CNF-open suffix is the FormatMessage
 * system text, matching the C++ system_category message). */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L /* open/fstat/mmap under -std=c17 */
#endif
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include "cf_lrat_glue.h"

#include "cf_cube.h"
#include "cf_lrup_log.h"
#include "cf_tempfile.h"
#include "cf_util.h"
#include "lrat_isa/lrat_isa_export.h"

#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

/* The proof stream the LLVM export reads through fread_from_proof(). */
static FILE* cf_proof_file = NULL;

size_t fread_from_proof(void* buffer, size_t size) {
  if (cf_proof_file == NULL) return 0;
  return fread(buffer, 1, size, cf_proof_file);
}

static void cf_lrat_set_err(char* err, size_t err_cap, const char* fmt, ...) {
  if (err == NULL || err_cap == 0) return;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(err, err_cap, fmt, ap);
  va_end(ap);
}

/* strerror text matching the C++ std::system_error generic_category
 * suffixes on each platform. On Windows the STL category messages
 * start lowercase ("no such file or directory", oracle-verified)
 * while both CRT strerror variants capitalize ("No such..."), so
 * the first letter is lowered on Windows only; POSIX uses glibc
 * strerror as-is (capitalized, as libstdc++ does). */
static void cf_strerror_text(int error_number, char* buf, size_t cap) {
  if (cap == 0) return;
  buf[0] = '\0';
#if defined(_WIN32)
#pragma warning(push)
#pragma warning(disable : 4996)
  snprintf(buf, cap, "%s", strerror(error_number));
#pragma warning(pop)
  if (buf[0] >= 'A' && buf[0] <= 'Z') buf[0] = (char)(buf[0] - 'A' + 'a');
#else
  snprintf(buf, cap, "%s", strerror(error_number));
#endif
}

/* ---------------- memory-mapped CNF (MappedFile port) ---------------- */

typedef struct {
#if defined(_WIN32)
  HANDLE file;
  HANDLE mapping;
  void* view;
#else
  int fd;
  void* view;
#endif
  const unsigned char* data;
  size_t size;
} CfMappedFile;

static void cf_mapped_close(CfMappedFile* mapped) {
#if defined(_WIN32)
  if (mapped->view != NULL) {
    UnmapViewOfFile(mapped->view);
    mapped->view = NULL;
  }
  mapped->data = NULL;
  if (mapped->mapping != NULL) {
    CloseHandle(mapped->mapping);
    mapped->mapping = NULL;
  }
  if (mapped->file != INVALID_HANDLE_VALUE) {
    CloseHandle(mapped->file);
    mapped->file = INVALID_HANDLE_VALUE;
  }
#else
  if (mapped->view != MAP_FAILED) {
    (void)munmap(mapped->view, mapped->size);
    mapped->view = MAP_FAILED;
  }
  mapped->data = NULL;
  if (mapped->fd >= 0) {
    (void)close(mapped->fd);
    mapped->fd = -1;
  }
#endif
  mapped->size = 0;
}

#if defined(_WIN32)
/* The C++ wrapper threw std::system_error(GetLastError(),
 * system_category(), ...), whose what() suffix is the FormatMessage
 * system text ("The system cannot find the file specified.").
 * Reproduce that text (trailing CRLF stripped) for the message. */
static void cf_win_error_text(DWORD code, char* buf, size_t cap) {
  DWORD written;
  if (cap == 0) return;
  buf[0] = '\0';
  written = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                           NULL, code, 0, buf, (DWORD)cap, NULL);
  if (written == 0) {
    /* Unknown code: fall back to the CRT text for the errno-range
     * codes, else a fixed placeholder (never reached in practice). */
    cf_strerror_text(code <= (DWORD)INT_MAX ? (int)code : EINVAL, buf, cap);
    return;
  }
  while (written > 0 && (buf[written - 1] == '\r' || buf[written - 1] == '\n')) {
    buf[--written] = '\0';
  }
}
#endif

/* Opens and maps `path` read-only. On failure returns false with the
 * C++ exception message in err and *out reset (safe to close). */
static bool cf_mapped_open(const char* path, CfMappedFile* out, char* err,
                           size_t err_cap) {
  memset(out, 0, sizeof(*out));
#if defined(_WIN32)
  char winmsg[512];
  out->file = INVALID_HANDLE_VALUE;
  /* Narrow CreateFileA (cfcert's narrow-path convention; the C++
   * wrapper used CreateFileW on wide argv - paths outside the ANSI
   * codepage are the documented divergence, cf. cfull/cf_tempfile.c). */
  out->file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                          FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
  if (out->file == INVALID_HANDLE_VALUE) {
    cf_win_error_text(GetLastError(), winmsg, sizeof(winmsg));
    cf_lrat_set_err(err, err_cap, "cannot open CNF file: %s", winmsg);
    return false;
  }
  {
    LARGE_INTEGER length;
    unsigned long long unsigned_length;
    if (!GetFileSizeEx(out->file, &length)) {
      cf_win_error_text(GetLastError(), winmsg, sizeof(winmsg));
      cf_lrat_set_err(err, err_cap, "cannot read CNF file size: %s", winmsg);
      cf_mapped_close(out);
      return false;
    }
    if (length.QuadPart <= 0) {
      cf_lrat_set_err(err, err_cap, "CNF file is empty");
      cf_mapped_close(out);
      return false;
    }
    unsigned_length = (unsigned long long)length.QuadPart;
    if (unsigned_length > (unsigned long long)SIZE_MAX ||
        unsigned_length > (unsigned long long)INT64_MAX) {
      cf_lrat_set_err(err, err_cap, "CNF file is too large for the checker interface");
      cf_mapped_close(out);
      return false;
    }
    out->size = (size_t)unsigned_length;
    out->mapping = CreateFileMappingW(out->file, NULL, PAGE_READONLY, 0, 0, NULL);
    if (out->mapping == NULL) {
      cf_win_error_text(GetLastError(), winmsg, sizeof(winmsg));
      cf_lrat_set_err(err, err_cap, "cannot create CNF file mapping: %s", winmsg);
      cf_mapped_close(out);
      return false;
    }
    out->view = MapViewOfFile(out->mapping, FILE_MAP_READ, 0, 0, 0);
    if (out->view == NULL) {
      cf_win_error_text(GetLastError(), winmsg, sizeof(winmsg));
      cf_lrat_set_err(err, err_cap, "cannot map CNF file: %s", winmsg);
      cf_mapped_close(out);
      return false;
    }
  }
#else
  struct stat info;
  unsigned long long unsigned_length;
  out->fd = -1;
  out->view = MAP_FAILED;
  out->fd = open(path, O_RDONLY);
  if (out->fd < 0) {
    cf_lrat_set_err(err, err_cap, "cannot open CNF file: %s", strerror(errno));
    return false;
  }
  if (fstat(out->fd, &info) != 0) {
    cf_lrat_set_err(err, err_cap, "cannot read CNF file size: %s", strerror(errno));
    cf_mapped_close(out);
    return false;
  }
  if (info.st_size <= 0) {
    cf_lrat_set_err(err, err_cap, "CNF file is empty");
    cf_mapped_close(out);
    return false;
  }
  unsigned_length = (unsigned long long)info.st_size;
  if (unsigned_length > (unsigned long long)SIZE_MAX ||
      unsigned_length > (unsigned long long)INT64_MAX) {
    cf_lrat_set_err(err, err_cap, "CNF file is too large for the checker interface");
    cf_mapped_close(out);
    return false;
  }
  out->size = (size_t)unsigned_length;
  out->view = mmap(NULL, out->size, PROT_READ, MAP_PRIVATE, out->fd, 0);
  if (out->view == MAP_FAILED) {
    cf_lrat_set_err(err, err_cap, "cannot map CNF file: %s", strerror(errno));
    cf_mapped_close(out);
    return false;
  }
#endif
  out->data = (const unsigned char*)out->view;
  if (out->data == NULL) {
    cf_lrat_set_err(err, err_cap, "CNF file mapping returned a null address");
    cf_mapped_close(out);
    return false;
  }
  return true;
}

/* ---------------- flattened-CNF text builder (cube mode) ---------------- */

typedef struct {
  char* data;
  size_t len;
  size_t cap;
} CfStrBuf;

static bool cf_strbuf_append(CfStrBuf* buf, const char* text, size_t len) {
  if (len > SIZE_MAX - buf->len - 1) return false;
  if (len > 0 && !cfcert_reserve_bytes((void**)&buf->data, &buf->cap, buf->len + len + 1))
    return false;
  if (len > 0) memcpy(buf->data + buf->len, text, len);
  buf->len += len;
  if (buf->data != NULL) buf->data[buf->len] = '\0';
  return true;
}

static bool cf_strbuf_appendf_int(CfStrBuf* buf, const char* fmt, long long value) {
  char tmp[32];
  int written = snprintf(tmp, sizeof(tmp), fmt, value);
  if (written < 0 || (size_t)written >= sizeof(tmp)) return false;
  return cf_strbuf_append(buf, tmp, (size_t)written);
}

/* Serializes the flattened CNF exactly as the C++ ostringstream loop:
 * "p cnf <variables> <clauses>\n", then "<lit> ... 0\n" per clause
 * (a space after every literal, so an empty clause is just "0\n"). */
static bool cf_build_flattened_cnf(const CfFlattenedCube* flattened, CfStrBuf* out) {
  char header[64];
  int written = snprintf(header, sizeof(header), "p cnf %lld %llu\n",
                         (long long)flattened->variables,
                         (unsigned long long)flattened->cnf.nclauses);
  if (written < 0 || (size_t)written >= sizeof(header)) return false;
  if (!cf_strbuf_append(out, header, (size_t)written)) return false;
  for (size_t i = 0; i < flattened->cnf.nclauses; i++) {
    size_t len = 0;
    const int32_t* clause = cf_cnf_clause(&flattened->cnf, i, &len);
    for (size_t j = 0; j < len; j++) {
      if (!cf_strbuf_appendf_int(out, "%lld ", (long long)clause[j])) return false;
    }
    if (!cf_strbuf_append(out, "0\n", 2)) return false;
  }
  return true;
}

/* ---------------- flattened-proof binary writer ----------------
 * Streams the flattened CfLrupLog through its iterator and writes the
 * converter-format binary LRUP the lrat_isa export consumes -
 * absolute clause IDs, a leading ID per addition, and a terminator
 * after deletions (write_lrup_binary_steps in lrup_binary.cpp). This
 * is deliberately NOT a dump of the log's chunk bytes: the chunk
 * encoding stores relative references, additions without their
 * leading ID, and unterminated deletions, which the export rejects.
 * Encoding mirrors encode_integer/append_varint in lrup_binary.cpp
 * (sign-varint: 2v for v >= 0, 2*(-v)+1 for v < 0, LEB128). On an
 * encode failure err holds the C++ exception message and the caller
 * reports it; io failures leave err empty (generic write message). */
typedef struct {
  FILE* output;
  unsigned char buffer[65536];
  size_t len;
  bool io_error;
} CfProofWriter;

static bool cf_proof_put_byte(CfProofWriter* writer, unsigned char byte) {
  if (writer->len == sizeof(writer->buffer)) {
    if (fwrite(writer->buffer, 1, writer->len, writer->output) != writer->len) {
      writer->io_error = true;
      return false;
    }
    writer->len = 0;
  }
  writer->buffer[writer->len++] = byte;
  return true;
}

static bool cf_proof_put_varint(CfProofWriter* writer, int64_t value) {
  uint64_t encoded = value >= 0 ? (uint64_t)value * 2u
                                : (uint64_t)(-(value + 1)) * 2u + 3u;
  while (encoded >= 128u) {
    if (!cf_proof_put_byte(writer, (unsigned char)(128u | (encoded & 127u))))
      return false;
    encoded >>= 7;
  }
  return cf_proof_put_byte(writer, (unsigned char)encoded);
}

static bool cf_proof_flush(CfProofWriter* writer) {
  if (writer->len == 0) return true;
  if (fwrite(writer->buffer, 1, writer->len, writer->output) != writer->len) {
    writer->io_error = true;
    return false;
  }
  writer->len = 0;
  return true;
}

static bool cf_write_flattened_proof(FILE* output, uint64_t input_clauses,
                                     const CfLrupLog* log, char* err,
                                     size_t err_cap) {
  CfProofWriter writer;
  CfLrupLogIter iter;
  CfLrupStep step;
  uint64_t last_id;
  bool ok = true;
  memset(&writer, 0, sizeof(writer));
  writer.output = output;
  if (err != NULL && err_cap != 0) err[0] = '\0';
  if (input_clauses > (uint64_t)INT64_MAX) {
    cf_lrat_set_err(err, err_cap, "too many input clauses for binary LRUP IDs");
    return false;
  }
  last_id = input_clauses;
  cf_lrup_log_iter_init(&iter, log);
  while (ok && cf_lrup_log_iter_next(&iter, &step)) {
    if (step.deletion != 0) {
      uint64_t deleted = cf_lrup_clause_id(input_clauses, step.deletion);
      if (deleted > (uint64_t)INT64_MAX) {
        cf_lrat_set_err(err, err_cap,
                        "LRUP deletion ID is too large for binary encoding");
        ok = false;
        break;
      }
      ok = cf_proof_put_byte(&writer, (unsigned char)'d') &&
           cf_proof_put_varint(&writer, (int64_t)deleted) &&
           cf_proof_put_varint(&writer, 0);
    } else {
      if (last_id == (uint64_t)INT64_MAX) {
        cf_lrat_set_err(err, err_cap,
                        "LRUP addition ID is too large for binary encoding");
        ok = false;
        break;
      }
      last_id++;
      ok = cf_proof_put_byte(&writer, (unsigned char)'a') &&
           cf_proof_put_varint(&writer, (int64_t)last_id);
      for (size_t j = 0; ok && j < step.n_literals; j++) {
        if (step.literals[j] == 0) {
          cf_lrat_set_err(err, err_cap, "zero literal in LRUP step");
          ok = false;
          break;
        }
        ok = cf_proof_put_varint(&writer, (int64_t)step.literals[j]);
      }
      if (ok) ok = cf_proof_put_varint(&writer, 0);
      for (size_t j = 0; ok && j < step.n_hints; j++) {
        uint64_t hint_id;
        if (step.hints[j] == 0) {
          cf_lrat_set_err(err, err_cap, "zero hint in LRUP step");
          ok = false;
          break;
        }
        hint_id = cf_lrup_clause_id(input_clauses, step.hints[j]);
        if (hint_id > (uint64_t)INT64_MAX) {
          cf_lrat_set_err(err, err_cap,
                          "LRUP hint ID is too large for binary encoding");
          ok = false;
          break;
        }
        ok = cf_proof_put_varint(&writer, (int64_t)hint_id);
      }
      if (ok) ok = cf_proof_put_varint(&writer, 0);
    }
  }
  if (ok && iter.error) {
    cf_lrat_set_err(err, err_cap, "failed reading LRUP log");
    ok = false;
  }
  if (ok) ok = cf_proof_flush(&writer);
  cf_lrup_log_iter_free(&iter);
  return ok;
}

/* ---------------- cube mode ---------------- */

static int cf_run_cube_checker(const char* package_path) {
  char err[1024];
  char stage_err[512];
  CfCubeCertificate certificate;
  CfFlattenedCube flattened;
  CfStrBuf cnf = {NULL, 0, 0};
  char temp_path[CF_TEMP_PATH_FALLBACK];
  FILE* package;
  FILE* temp_proof = NULL;
  bool ok;
  size_t covered = 0;
  uint8_t verified;

  err[0] = '\0';
  package = cfcert_fopen(package_path, "rb");
  if (package == NULL) {
    char msg[512];
    cf_strerror_text(errno, msg, sizeof(msg));
    fprintf(stderr, "synsat_lrat_isa: cannot open SynSat cube-LRUP package: %s\n", msg);
    return 1;
  }
  /* lrat_isa checks every flattened worker step, so the adapter skips
   * the per-worker pre-check (check_worker_logs=false), exactly as the
   * C++ wrapper did. */
  ok = cf_cube_parse(package, &certificate, err, sizeof(err));
  fclose(package);
  if (!ok) {
    fprintf(stderr, "synsat_lrat_isa: %s\n", err[0] != '\0' ? err : "out of memory");
    return 1;
  }

  cf_flattened_cube_init(&flattened);
  ok = cf_cube_flatten(&certificate, false, &flattened, err, sizeof(err));
  cf_cube_certificate_free(&certificate);
  if (!ok) {
    fprintf(stderr, "synsat_lrat_isa: %s\n", err[0] != '\0' ? err : "out of memory");
    cf_flattened_cube_free(&flattened);
    return 1;
  }
  covered = flattened.covered_cubes;

  if (!cf_build_flattened_cnf(&flattened, &cnf) ||
      cnf.len > (size_t)INT64_MAX) {
    fprintf(stderr, "synsat_lrat_isa: flattened cube CNF is too large for lrat_isa\n");
    free(cnf.data);
    cf_flattened_cube_free(&flattened);
    return 1;
  }

  /* Flattened binary proof in an exclusive-create temp file (the
   * cfull/cf_tempfile pattern), removed on every exit path below;
   * the C++ wrapper used an anonymous tmpfile() instead. */
  temp_path[0] = '\0';
  if (!cf_create_exclusive_temp_file("synsat-lrat-", ".lratb", temp_path,
                                     sizeof(temp_path), &temp_proof) ||
      temp_proof == NULL) {
    fprintf(stderr, "synsat_lrat_isa: cannot create temporary binary LRUP proof\n");
    free(cnf.data);
    cf_flattened_cube_free(&flattened);
    return 1;
  }
  /* Absolute-ID converter format (see cf_write_flattened_proof), the
   * same bytes the C++ write_lrup_binary_steps produced. Encode
   * failures carry the C++ message; io failures use the generic one. */
  stage_err[0] = '\0';
  ok = cf_write_flattened_proof(temp_proof, flattened.cnf.nclauses,
                                &flattened.proof, stage_err, sizeof(stage_err));
  if (ok && fflush(temp_proof) != 0) ok = false;
  if (!ok && stage_err[0] != '\0') {
    fprintf(stderr, "synsat_lrat_isa: %s\n", stage_err);
    fclose(temp_proof);
    cf_remove_file_quietly(temp_path);
    free(cnf.data);
    cf_flattened_cube_free(&flattened);
    return 1;
  }
  if (!ok) {
    fprintf(stderr, "synsat_lrat_isa: failed writing flattened binary LRUP proof\n");
    fclose(temp_proof);
    cf_remove_file_quietly(temp_path);
    free(cnf.data);
    cf_flattened_cube_free(&flattened);
    return 1;
  }
  cf_flattened_cube_free(&flattened);
  /* cf_tempfile creates the file write-only, unlike the C++ wrapper's
   * anonymous tmpfile() ("wb+", readable after a rewind), so close
   * and reopen for reading. The reopen-failure message has no C++
   * counterpart (its rewind failure was "cannot rewind..."). */
  fclose(temp_proof);
  temp_proof = cfcert_fopen(temp_path, "rb");
  if (temp_proof == NULL) {
    char msg[512];
    cf_strerror_text(errno, msg, sizeof(msg));
    fprintf(stderr, "synsat_lrat_isa: cannot reopen temporary binary LRUP proof: %s\n",
            msg);
    cf_remove_file_quietly(temp_path);
    free(cnf.data);
    return 1;
  }

  cf_proof_file = temp_proof;
  verified = lrat_checker((uint8_t*)cnf.data, (int64_t)cnf.len);
  cf_proof_file = NULL;
  fclose(temp_proof);
  cf_remove_file_quietly(temp_path);
  free(cnf.data);

  if (verified == 0) {
    printf("c ERROR\n");
    return 1;
  }
  printf("c verified SynSat cube-LRUP package covering %zu cubes\n", covered);
  printf("s VERIFIED UNSAT\n");
  return 0;
}

/* ---------------- plain mode ---------------- */

static int cf_run_plain_checker(int argc, char** argv) {
  char err[1024];
  CfMappedFile cnf;
  FILE* owned_proof = NULL;
  uint8_t verified;

  err[0] = '\0';
  if (!cf_mapped_open(argv[1], &cnf, err, sizeof(err))) {
    fprintf(stderr, "synsat_lrat_isa: %s\n", err);
    return 1;
  }
  if (argc == 3) {
    owned_proof = cfcert_fopen(argv[2], "rb");
    if (owned_proof == NULL) {
      char msg[512];
      cf_strerror_text(errno, msg, sizeof(msg));
      fprintf(stderr, "synsat_lrat_isa: cannot open binary LRUP proof: %s\n", msg);
      cf_mapped_close(&cnf);
      return 1;
    }
    cf_proof_file = owned_proof;
  } else {
#if defined(_WIN32)
    (void)_setmode(_fileno(stdin), _O_BINARY);
#endif
    cf_proof_file = stdin;
  }

  verified = lrat_checker((uint8_t*)cnf.data, (int64_t)cnf.size);
  cf_proof_file = NULL;
  if (owned_proof != NULL) fclose(owned_proof);
  cf_mapped_close(&cnf);

  if (verified != 0) {
    printf("s VERIFIED UNSAT\n");
    return 0;
  }
  printf("c ERROR\n");
  return 1;
}

int main(int argc, char** argv) {
  if (argc == 3 && strcmp(argv[1], "--cube-lrup") == 0) {
    return cf_run_cube_checker(argv[2]);
  }
  if (argc != 2 && argc != 3) {
    fprintf(stderr, "usage: synsat_lrat_isa <cnf-file> [<binary-lrup-proof>]\n"
                    "       synsat_lrat_isa --cube-lrup <cube-package>\n"
                    "  if no proof file is specified, binary LRUP is read from stdin\n");
    return 2;
  }
  return cf_run_plain_checker(argc, argv);
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
