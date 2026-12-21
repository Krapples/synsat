#pragma once

#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace synsat {

// ---------------------------------------------------------------------------
// Exclusive-create temporary files (generalized from the Wave-66
// decompressor hardening in cdcl/decompress.cpp).
//
// Every temp file synsat creates for itself -- lane DIMACS copies, external
// tools' output files, the gzip decompression scratch file -- must be
// created atomically as a brand-new file, never via exists()-then-open or
// a truncating std::ofstream/fopen at a predictable name. Between a check
// and a truncating open, a pre-planted symlink/file at the guessed name
// could be followed/truncated (symlink/confidentiality exposure and
// clobbering of unrelated files). Exclusive-create makes the creation
// itself the test: a collision (including a planted symlink) surfaces as
// AlreadyExists and the caller retries with a fresh random name.
//
// User-specified output paths are NOT temp files and must not use this
// helper: --proof/--lrup/--cube-lrup/--dump-transformed-cnf and the
// synthesis CLI's proof-prefix outputs are explicit user intent and are
// expected to truncate an existing file at the path the user named.
// ---------------------------------------------------------------------------

enum class ExclusiveCreateStatus { Created, AlreadyExists, Failed };

// Atomically create `path` as a brand-new file (never truncating or
// following whatever is already there) and return it open for binary
// writing in *file (nullptr on any failure). Windows cannot express
// exclusive-create through _wfopen_s modes, so it uses
// CreateFileW(CREATE_NEW) and hands the handle to the CRT via
// _open_osfhandle + _fdopen; POSIX uses
// open(O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC, 0600) + fdopen. AlreadyExists
// lets the caller retry with a fresh random name; Failed covers every
// other creation failure (callers bound their retries either way).
ExclusiveCreateStatus fopen_binary_exclusive_create(
    const std::filesystem::path& path, std::FILE*& file);

// Create `path` as a brand-new empty file exclusively and close it again.
// For paths an external process will (re)write itself (satsuma
// `--out-file`, a kissat proof output): pre-creating it here defeats a
// pre-planted file/symlink at the guessed name, and the external tool then
// truncates a regular empty file we created moments earlier. On a
// close failure the just-created file is removed and Failed returned.
ExclusiveCreateStatus create_exclusive_empty_file(
    const std::filesystem::path& path);

// Retry-with-fresh-name exclusive creation under
// std::filesystem::temp_directory_path(): each attempt (100 bounded, the
// Wave-66 decompressor bound) tries
//   temp_directory_path() / (prefix + <unique> + suffix)
// where <unique> mixes std::random_device, the steady-clock tick, and a
// process-local atomic counter. The FILE* overload leaves the file open
// for binary writing (buffered, 64 KiB) in *file; the path-only overload
// leaves a created empty file for an external process to overwrite.
// On success `path` is the created candidate and true is returned. On
// failure `path` is the last candidate tried (for error messages and to
// preserve callers' historical fallbacks of handing that path to the
// external tool anyway), *file is nullptr, and false is returned. The
// prefix/suffix are file-name parts only (no directory separators).
bool create_exclusive_temp_file(const std::string& prefix,
                                const std::string& suffix,
                                std::filesystem::path& path,
                                std::FILE*& file);
bool create_exclusive_temp_file(const std::string& prefix,
                                const std::string& suffix,
                                std::filesystem::path& path);

// Write a DIMACS CNF ("p cnf <variables> <clauses>" header, one
// space-separated literal list terminated by 0 per clause -- byte-for-byte
// the format the lane temp writers produced with std::ostream) to an
// already-open FILE*, flushing at the end. Returns false on any write or
// flush error. The caller still owns closing the file and should check
// std::fclose separately (mirroring the old stream close()-then-check).
bool write_dimacs_to_file(std::FILE* file, int variables,
                          const std::vector<std::vector<int>>& clauses);

// RAII temp-file guard: removes the file on destruction (when `path` is
// non-empty). Guards are only pointed at paths this process created
// exclusively; an empty path is an inactive guard (e.g. the kissat-lane
// original-input passthrough, whose file belongs to the caller and is
// never deleted). Move-only so a path cannot be double-removed through
// two guards.
struct TempFileGuard {
  std::filesystem::path path;

  TempFileGuard() = default;
  explicit TempFileGuard(std::filesystem::path p) : path(std::move(p)) {}
  TempFileGuard(const TempFileGuard&) = delete;
  TempFileGuard& operator=(const TempFileGuard&) = delete;
  TempFileGuard(TempFileGuard&& other) noexcept : path(std::move(other.path)) {
    other.path.clear();
  }
  TempFileGuard& operator=(TempFileGuard&& other) noexcept {
    if (this != &other) {
      reset();
      path = std::move(other.path);
      other.path.clear();
    }
    return *this;
  }
  ~TempFileGuard() { reset(); }

  void reset() noexcept {
    if (!path.empty()) {
      std::error_code ignored;
      std::filesystem::remove(path, ignored);
      path.clear();
    }
  }
};

}  // namespace synsat
