#pragma once

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

namespace synsat {

// Default ceiling on the cumulative decompressed size of a gzip input,
// summed across ALL members of the stream (a per-member ceiling is a
// bypass: an attacker can concatenate many under-ceiling members).
// 2 GiB is ~16x the largest known legitimate corpus input (the largest
// frozen30 instance decompresses to ~130 MB) while still bounding a
// crafted/member-concatenated stream's temp-file disk fill and inflater
// CPU. An operator who legitimately needs more may raise it by setting
// the environment variable named below to a positive decimal byte count;
// the variable is read on every open, is trusted operator input (never
// file-controlled), and an invalid value fails closed. The gzip trailer
// ISIZE/CRC checks are unchanged and in addition to this cap.
inline constexpr std::uint64_t kDefaultMaxDecompressedBytes =
    std::uint64_t{1} << 31;  // 2 GiB
inline constexpr char kMaxDecompressedBytesEnvVar[] =
    "SYNSAT_MAX_DECOMPRESSED_BYTES";
// Decoder memory bound for .xz input (SYNSAT_WITH_XZ builds only): caps
// header-driven dictionary allocation, the RAM analogue of the gzip
// path's fixed 32 KiB window. 256 MiB covers every shipped liblzma
// encoder preset (preset 9 dict = 64 MiB); streams needing more fail
// closed with a named error. The cumulative output cap above remains
// the primary bound.
inline constexpr std::uint64_t kXzDecoderMemLimitBytes =
    std::uint64_t{256} << 20;  // 256 MiB

// Native compressed-CNF input (.cnf.gz), dispatched by magic bytes rather
// than by file name. A plain (uncompressed) CNF is handed through untouched.
// A gzip stream (one or more members) is inflated, in-process and with no
// external dependency, into a uniquely named temporary file under
// std::filesystem::temp_directory_path(), created exclusively
// (CreateFileW(CREATE_NEW) / open(O_CREAT|O_EXCL)) so a pre-planted file or
// symlink at a guessed name is never truncated or followed; the temporary
// file is deleted when the returned handle is reset, move-assigned over,
// or destroyed. The cumulative decompressed size is capped at
// kDefaultMaxDecompressedBytes (see above) across all gzip members.
//
// .xz input is detected by its magic bytes. In a build configured with
// SYNSAT_WITH_XZ (liblzma linked, SYNSAT_HAVE_LIBLZMA) it is inflated
// in-process under the same cumulative cap (shared resolver/env var)
// plus kXzDecoderMemLimitBytes, with concatenated streams handled by
// LZMA_CONCATENATED and integrity checks always verified. In the
// default dependency-free build it is rejected with a clean error
// naming the remedy -- decompress to .cnf (`xz -d` or `7z x`), or
// supply the .gz twin, which is read natively.
//
// The input must be a seekable regular file: the format is detected by
// peeking at the first bytes and rewinding. On any failure the handle is
// left empty, no temporary file is left behind, and `error` describes the
// problem (corrupt/truncated gzip or xz, unsupported .xz, open
// failure, ...).

// RAII owner of a FILE* CNF input. get() is the plain FILE* to hand to a
// C-style reader; the temporary file (if any) is tracked alongside it so
// reset()/destruction can close and remove it. A raw FILE*& API would have
// no place to return that temporary path, which is why the handle exists.
class CnfFile final {
 public:
  CnfFile() noexcept = default;
  ~CnfFile();

  CnfFile(const CnfFile&) = delete;
  CnfFile& operator=(const CnfFile&) = delete;
  CnfFile(CnfFile&& other) noexcept;
  CnfFile& operator=(CnfFile&& other) noexcept;

  std::FILE* get() const noexcept { return file_; }
  explicit operator bool() const noexcept { return file_ != nullptr; }

  // True when `get()` reads a decompressed temporary file (gzip input)
  // rather than the user-named file itself (plain input).
  bool is_temporary_file() const noexcept { return temporary_; }
  const std::filesystem::path& temp_path() const noexcept { return temp_path_; }

  // Close the stream and, for gzip input, delete the temporary file.
  void reset() noexcept;

 private:
  void adopt(std::FILE* file, std::filesystem::path temp_path,
             bool temporary) noexcept;

  std::FILE* file_ = nullptr;
  std::filesystem::path temp_path_;
  bool temporary_ = false;

  friend bool open_cnf_file(const char* path, CnfFile& out, std::string& error);
};

// std::istream flavour of the same handle, for parsers that read from an
// std::istream (as the DIMACS reader in main.cpp does). Closing the stream
// -- by reset, destruction, or move-assignment -- deletes the temporary
// file behind gzip input.
class CnfInputStream final : public std::ifstream {
 public:
  CnfInputStream() = default;
  ~CnfInputStream() override;

  CnfInputStream(const CnfInputStream&) = delete;
  CnfInputStream& operator=(const CnfInputStream&) = delete;
  CnfInputStream(CnfInputStream&& other);
  CnfInputStream& operator=(CnfInputStream&& other);

  bool is_temporary_file() const noexcept { return temporary_; }
  const std::filesystem::path& temp_path() const noexcept { return temp_path_; }

 private:
  void close_and_remove_temporary() noexcept;

  std::filesystem::path temp_path_;
  bool temporary_ = false;

  friend bool open_cnf(const char* path, CnfInputStream& out,
                       std::string& error);
};

// Open `path` (plain DIMACS or gzip-compressed DIMACS, detected by magic
// bytes) for reading. On success returns true and `out` owns the stream:
// for plain input it is the named file, for gzip input a decompressed
// temporary file. On failure returns false, `out` is empty, no temporary
// file remains, and `error` holds a one-line diagnostic suitable for
// printing to stderr by the caller (exit code is the caller's choice).
bool open_cnf_file(const char* path, CnfFile& out, std::string& error);
bool open_cnf(const char* path, CnfInputStream& out, std::string& error);

}  // namespace synsat
