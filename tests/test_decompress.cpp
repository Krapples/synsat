#include "decompress.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

#ifdef SYNSAT_HAVE_LIBLZMA
#include <lzma.h>
#endif

// First decompress tests (cdcl/decompress.cpp): the hand-rolled gzip
// inflater now has (a) a cumulative decompressed-size cap across all
// members, (b) exclusive-create temp files, and (c) these tests. Fixtures
// come from two independent encoders so a shared format misunderstanding
// with the implementation cannot pass silently: the small members below
// are byte arrays produced by CPython's gzip (compresslevel=6, mtime=0),
// and the size-controlled members are built here as stored (BTYPE=00)
// DEFLATE blocks, which python would also accept.

static void require(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

static void require_contains(const std::string& text, const std::string& needle,
                             const char* message) {
  if (text.find(needle) == std::string::npos) {
    throw std::runtime_error(std::string(message) + " (got: " + text + ")");
  }
}

// ---------------------------------------------------------------------------
// Small platform/filesystem helpers
// ---------------------------------------------------------------------------

static std::optional<std::string> environment_get(const char* name) {
#if defined(_WIN32)
  char* value = nullptr;
  std::size_t size = 0;
  if (_dupenv_s(&value, &size, name) != 0 || !value) return std::nullopt;
  std::string result(value);
  std::free(value);
  return result;
#else
  const char* value = std::getenv(name);
  if (value == nullptr) return std::nullopt;
  return std::string(value);
#endif
}

static void environment_set(const char* name,
                            const std::optional<std::string>& value) {
#if defined(_WIN32)
  // _putenv_s (not SetEnvironmentVariableA) so the CRT environment that
  // _dupenv_s/getenv read in this process sees the change; the Win32
  // call additionally keeps the process environment block in sync.
  require(_putenv_s(name, value ? value->c_str() : "") == 0,
          "_putenv_s failed");
  require(::SetEnvironmentVariableA(name,
                                     value ? value->c_str() : nullptr) != 0,
          "SetEnvironmentVariableA failed");
#else
  if (value) {
    require(::setenv(name, value->c_str(), 1) == 0, "setenv failed");
  } else {
    require(::unsetenv(name) == 0, "unsetenv failed");
  }
#endif
}

// Sets one environment variable for a scope and restores the prior state.
class EnvGuard final {
 public:
  EnvGuard(const char* name, const char* value)
      : name_(name), saved_(environment_get(name)) {
    environment_set(name_, std::string(value));
  }
  ~EnvGuard() { environment_set(name_, saved_); }

  EnvGuard(const EnvGuard&) = delete;
  EnvGuard& operator=(const EnvGuard&) = delete;

 private:
  const char* name_;
  std::optional<std::string> saved_;
};

class TempDir final {
 public:
  TempDir() {
    const std::filesystem::path base = std::filesystem::temp_directory_path();
    std::random_device random;
    for (int attempt = 0; attempt < 100; ++attempt) {
      const std::string name =
          "synsat-decompress-test-" +
          std::to_string((static_cast<std::uint64_t>(random()) << 32) ^
                         static_cast<std::uint64_t>(random()) ^
                         static_cast<std::uint64_t>(
                             std::chrono::steady_clock::now()
                                 .time_since_epoch()
                                 .count()) ^
                         static_cast<std::uint64_t>(attempt));
      std::error_code ec;
      if (std::filesystem::create_directory(base / name, ec)) {
        path_ = base / name;
        return;
      }
    }
    throw std::runtime_error("cannot create test temp directory");
  }
  ~TempDir() {
    std::error_code ignored;
    std::filesystem::remove_all(path_, ignored);
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
};

static void write_binary(const std::filesystem::path& path,
                         const std::vector<unsigned char>& bytes) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  require(static_cast<bool>(out), "cannot write test input");
  if (!bytes.empty()) {
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
  }
  out.close();
  require(static_cast<bool>(out), "cannot finish writing test input");
}

static void write_text(const std::filesystem::path& path,
                       const std::string& text) {
  write_binary(path, std::vector<unsigned char>(text.begin(), text.end()));
}

static std::string read_all(std::FILE* file) {
  require(file != nullptr, "null FILE* in test");
  std::string result;
  std::array<char, 8192> buffer{};
  std::size_t got = 0;
  while ((got = std::fread(buffer.data(), 1, buffer.size(), file)) > 0) {
    result.append(buffer.data(), got);
  }
  require(std::ferror(file) == 0, "error reading decompressed test output");
  return result;
}

static std::string read_all(synsat::CnfInputStream& stream) {
  return std::string(std::istreambuf_iterator<char>(stream),
                     std::istreambuf_iterator<char>());
}

static std::vector<unsigned char> concat(
    std::initializer_list<std::vector<unsigned char>> parts) {
  std::vector<unsigned char> result;
  for (const auto& part : parts) {
    result.insert(result.end(), part.begin(), part.end());
  }
  return result;
}

// ---------------------------------------------------------------------------
// Stored-block gzip member builder (independent encoder for size cases)
// ---------------------------------------------------------------------------

static std::uint32_t crc32_of(const unsigned char* data, std::size_t size) {
  std::uint32_t crc = 0xffffffffu;
  for (std::size_t i = 0; i < size; ++i) {
    crc ^= data[i];
    for (int k = 0; k < 8; ++k)
      crc = (crc & 1u) ? (0xedb88320u ^ (crc >> 1)) : (crc >> 1);
  }
  return crc ^ 0xffffffffu;
}

static void append_le32(std::vector<unsigned char>& out, std::uint32_t value) {
  for (int i = 0; i < 4; ++i)
    out.push_back(static_cast<unsigned char>((value >> (8 * i)) & 0xffu));
}

static std::vector<unsigned char> make_stored_gzip_member(
    const std::vector<unsigned char>& payload) {
  std::vector<unsigned char> out = {0x1f, 0x8b, 0x08, 0x00, 0x00,
                                    0x00, 0x00, 0x00, 0x00, 0x03};
  if (payload.empty()) {
    // One final stored block of length zero.
    out.insert(out.end(), {0x01, 0x00, 0x00, 0xff, 0xff});
  } else {
    std::size_t offset = 0;
    while (offset < payload.size()) {
      const std::size_t remaining = payload.size() - offset;
      const std::size_t block = remaining > 65535 ? 65535 : remaining;
      const bool final_block = (offset + block == payload.size());
      out.push_back(final_block ? 0x01 : 0x00);
      const auto len = static_cast<std::uint16_t>(block);
      const auto nlen = static_cast<std::uint16_t>(~len);
      out.push_back(static_cast<unsigned char>(len & 0xff));
      out.push_back(static_cast<unsigned char>(len >> 8));
      out.push_back(static_cast<unsigned char>(nlen & 0xff));
      out.push_back(static_cast<unsigned char>(nlen >> 8));
      out.insert(out.end(), payload.begin() + static_cast<std::ptrdiff_t>(offset),
                 payload.begin() + static_cast<std::ptrdiff_t>(offset + block));
      offset += block;
    }
  }
  append_le32(out, crc32_of(payload.data(), payload.size()));
  append_le32(out, static_cast<std::uint32_t>(payload.size() & 0xffffffffu));
  return out;
}

static std::vector<unsigned char> make_pattern(std::size_t size,
                                               unsigned char seed) {
  std::vector<unsigned char> payload(size);
  for (std::size_t i = 0; i < size; ++i) {
    payload[i] = static_cast<unsigned char>(seed + (i % 251));
  }
  return payload;
}

static std::string as_string(const std::vector<unsigned char>& bytes) {
  return std::string(bytes.begin(), bytes.end());
}

// CPython: gzip.compress(payload, compresslevel=6, mtime=0)
static constexpr std::array<unsigned char, 46> kPythonGzipA = {
    0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0x2b, 0x50,
    0x48, 0xce, 0x4b, 0x53, 0x30, 0x56, 0x30, 0xe6, 0x32, 0x54, 0x30, 0x52,
    0x30, 0xe0, 0xd2, 0x35, 0x04, 0x72, 0x0c, 0xb8, 0x8c, 0x14, 0x74, 0x41,
    0x14, 0x00, 0x21, 0xaa, 0x78, 0xca, 0x1e, 0x00, 0x00, 0x00};
static constexpr std::array<unsigned char, 27> kPythonGzipB = {
    0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0x33, 0x54,
    0x30, 0xe0, 0xd2, 0x35, 0x04, 0x12, 0x00, 0x21, 0xc9, 0xd5, 0x59, 0x09,
    0x00, 0x00, 0x00};
static constexpr char kPayloadA[] = "p cnf 3 3\n1 2 0\n-1 3 0\n2 -3 0\n";
static constexpr char kPayloadB[] = "1 0\n-1 0\n";

// CPython: lzma.compress(payload, format=FORMAT_XZ, preset=6) -- the
// independent-encoder .xz fixtures (CRC64 check, default), mirroring
// the gzip fixtures above. Compiled in every build; exercised only
// under SYNSAT_HAVE_LIBLZMA (the default build must reject .xz).
static constexpr std::array<unsigned char, 88> kPythonXzA = {
    0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00, 0x00, 0x04, 0xe6, 0xd6, 0xb4, 0x46,
    0x02, 0x00, 0x21, 0x01, 0x16, 0x00, 0x00, 0x00, 0x74, 0x2f, 0xe5, 0xa3,
    0x01, 0x00, 0x1d, 0x70, 0x20, 0x63, 0x6e, 0x66, 0x20, 0x33, 0x20, 0x33,
    0x0a, 0x31, 0x20, 0x32, 0x20, 0x30, 0x0a, 0x2d, 0x31, 0x20, 0x33, 0x20,
    0x30, 0x0a, 0x32, 0x20, 0x2d, 0x33, 0x20, 0x30, 0x0a, 0x00, 0x00, 0x00,
    0xde, 0xfe, 0xd8, 0x76, 0x7f, 0xfb, 0x17, 0xc4, 0x00, 0x01, 0x36, 0x1e,
    0x3d, 0x19, 0x95, 0x53, 0x1f, 0xb6, 0xf3, 0x7d, 0x01, 0x00, 0x00, 0x00,
    0x00, 0x04, 0x59, 0x5a};
static constexpr std::array<unsigned char, 68> kPythonXzB = {
    0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00, 0x00, 0x04, 0xe6, 0xd6, 0xb4, 0x46,
    0x02, 0x00, 0x21, 0x01, 0x16, 0x00, 0x00, 0x00, 0x74, 0x2f, 0xe5, 0xa3,
    0x01, 0x00, 0x08, 0x31, 0x20, 0x30, 0x0a, 0x2d, 0x31, 0x20, 0x30, 0x0a,
    0x00, 0x00, 0x00, 0x00, 0x87, 0x75, 0xcf, 0x49, 0x59, 0x68, 0x8f, 0x6f,
    0x00, 0x01, 0x21, 0x09, 0x6c, 0x18, 0xc5, 0xd5, 0x1f, 0xb6, 0xf3, 0x7d,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x04, 0x59, 0x5a};

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

static void valid_roundtrip(const std::filesystem::path& dir) {
  static_assert(synsat::kDefaultMaxDecompressedBytes ==
                    (std::uint64_t{1} << 31),
                "default decompressed-size cap is 2 GiB");

  // Single member from an independent encoder, via the FILE* API.
  const auto single_path = dir / "single.cnf.gz";
  write_binary(single_path,
               std::vector<unsigned char>(kPythonGzipA.begin(),
                                          kPythonGzipA.end()));
  {
    synsat::CnfFile file;
    std::string error;
    require(synsat::open_cnf_file(single_path.string().c_str(), file, error),
            "single-member gzip must open");
    require(file.is_temporary_file(), "gzip input must use a temp file");
    require(std::filesystem::exists(file.temp_path()),
            "temp file must exist while the handle is open");
    require(read_all(file.get()) == kPayloadA,
            "single-member gzip roundtrip content mismatch");
    const std::filesystem::path temp_path = file.temp_path();
    file.reset();
    require(!std::filesystem::exists(temp_path),
            "temp file must be removed on reset");
  }

  // Two concatenated members from the independent encoder, via the
  // istream API: the output is the concatenation of both payloads.
  const auto multi_path = dir / "multi.cnf.gz";
  write_binary(multi_path,
               concat({std::vector<unsigned char>(kPythonGzipA.begin(),
                                                  kPythonGzipA.end()),
                       std::vector<unsigned char>(kPythonGzipB.begin(),
                                                  kPythonGzipB.end())}));
  {
    synsat::CnfInputStream stream;
    std::string error;
    require(synsat::open_cnf(multi_path.string().c_str(), stream, error),
            "multi-member gzip must open");
    require(stream.is_temporary_file(),
            "multi-member gzip must use a temp file");
    const std::string expected = std::string(kPayloadA) + kPayloadB;
    require(read_all(stream) == expected,
            "multi-member gzip roundtrip content mismatch");
  }

  // Plain input is passed through untouched and is not temporary.
  const auto plain_path = dir / "plain.cnf";
  write_text(plain_path, "p cnf 1 1\n1 0\n");
  {
    synsat::CnfFile file;
    std::string error;
    require(synsat::open_cnf_file(plain_path.string().c_str(), file, error),
            "plain CNF must open");
    require(!file.is_temporary_file(), "plain CNF must not be temporary");
    require(read_all(file.get()) == "p cnf 1 1\n1 0\n",
            "plain CNF content mismatch");
  }

  // Stored-block member larger than one stored block (65535 bytes):
  // exercises non-final + final stored blocks in the test encoder and
  // the corresponding paths in the inflater.
  const std::vector<unsigned char> big = make_pattern(70000, 0x61);
  const auto stored_path = dir / "stored.cnf.gz";
  write_binary(stored_path, make_stored_gzip_member(big));
  {
    synsat::CnfFile file;
    std::string error;
    require(synsat::open_cnf_file(stored_path.string().c_str(), file, error),
            "stored-block gzip must open");
    require(read_all(file.get()) == as_string(big),
            "stored-block gzip roundtrip content mismatch");
  }
}

static void cumulative_cap(const std::filesystem::path& dir) {
  // Each member below is UNDER the 1024-byte test cap; only their
  // cumulative total crosses it. A per-member cap (resetting the counter
  // at each member) would wrongly accept the first case.
  const std::vector<unsigned char> member_a = make_pattern(700, 0x41);
  const std::vector<unsigned char> member_b = make_pattern(700, 0x71);
  const auto over_path = dir / "over-cap.cnf.gz";
  write_binary(over_path,
               concat({make_stored_gzip_member(member_a),
                       make_stored_gzip_member(member_b)}));

  {
    EnvGuard guard(synsat::kMaxDecompressedBytesEnvVar, "1024");
    synsat::CnfFile file;
    std::string error;
    require(!synsat::open_cnf_file(over_path.string().c_str(), file, error),
            "cumulative over-cap gzip must be rejected");
    require(!file, "handle must be empty after cap rejection");
    require(file.temp_path().empty(),
            "no temp path may survive cap rejection");
    require_contains(error, "exceeds limit", "cap rejection diagnostic");
    require_contains(error, "1024", "cap rejection must name the limit");

    // One byte over the cap in a single member also rejects.
    const auto single_over_path = dir / "single-over-cap.cnf.gz";
    write_binary(single_over_path,
                 make_stored_gzip_member(make_pattern(1025, 0x41)));
    error.clear();
    require(!synsat::open_cnf_file(single_over_path.string().c_str(), file,
                                   error),
            "single-member over-cap gzip must be rejected");

    // Exactly at the cap, split across members, is allowed.
    const std::vector<unsigned char> head = make_pattern(700, 0x41);
    const std::vector<unsigned char> tail = make_pattern(324, 0x71);
    const auto exact_path = dir / "at-cap.cnf.gz";
    write_binary(exact_path,
                 concat({make_stored_gzip_member(head),
                         make_stored_gzip_member(tail)}));
    error.clear();
    require(synsat::open_cnf_file(exact_path.string().c_str(), file, error),
            "gzip exactly at the cap must open");
    const std::vector<unsigned char> expected =
        concat({head, tail});
    require(read_all(file.get()) == as_string(expected),
            "at-cap content mismatch");
    file.reset();
  }

  // Invalid override values fail closed instead of silently widening or
  // ignoring the cap.
  const auto valid_path = dir / "valid-for-invalid-env.cnf.gz";
  write_binary(valid_path, make_stored_gzip_member(make_pattern(16, 0x41)));
  for (const char* bad : {"0", "-1", "12x", " 12", "12 ", "+12",
                          "99999999999999999999999999999"}) {
    EnvGuard guard(synsat::kMaxDecompressedBytesEnvVar, bad);
    synsat::CnfFile file;
    std::string error;
    require(!synsat::open_cnf_file(valid_path.string().c_str(), file, error),
            "invalid decompressed-size override must fail closed");
    require_contains(error, synsat::kMaxDecompressedBytesEnvVar,
                     "invalid override diagnostic must name the variable");
  }
}

static void expect_rejected(const std::filesystem::path& path,
                            const std::string& needle, const char* what) {
  synsat::CnfFile file;
  std::string error;
  if (synsat::open_cnf_file(path.string().c_str(), file, error)) {
    throw std::runtime_error(std::string(what) + " must be rejected");
  }
  require(!file, "handle must be empty after rejection");
  require(file.temp_path().empty(), "no temp path may survive rejection");
  require_contains(error, needle, what);
}

static void truncated_and_corrupt(const std::filesystem::path& dir) {
  const std::vector<unsigned char> payload = make_pattern(200, 0x41);
  const std::vector<unsigned char> valid = make_stored_gzip_member(payload);

  // Cut in the middle of the stored data.
  const auto mid_path = dir / "truncated-mid.cnf.gz";
  write_binary(mid_path,
               std::vector<unsigned char>(valid.begin(), valid.begin() + 100));
  expect_rejected(mid_path, "truncated", "mid-data truncated gzip");

  // Cut one byte short of the trailer.
  const auto trailer_path = dir / "truncated-trailer.cnf.gz";
  write_binary(trailer_path,
               std::vector<unsigned char>(valid.begin(), valid.end() - 1));
  expect_rejected(trailer_path, "truncated", "trailer truncated gzip");

  // Corrupt the trailer CRC32 (first of the last 8 trailer bytes).
  {
    std::vector<unsigned char> corrupt = valid;
    corrupt[corrupt.size() - 8] ^= 0xff;
    const auto crc_path = dir / "bad-crc.cnf.gz";
    write_binary(crc_path, corrupt);
    expect_rejected(crc_path, "CRC32 mismatch", "bad-CRC gzip");
  }

  // .xz magic: rejected with the remedy in the default build; in an
  // SYNSAT_WITH_XZ build this header-only stub is a truncated stream.
  const auto xz_path = dir / "input.cnf.xz";
  write_binary(xz_path, {0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00, 0x00, 0x01, 0x69,
                         0x22, 0xde, 0x36});
#ifdef SYNSAT_HAVE_LIBLZMA
  expect_rejected(xz_path, "xz", "header-only .xz input");
#else
  expect_rejected(xz_path, ".xz", ".xz input");
#endif

#ifndef SYNSAT_HAVE_LIBLZMA
  // The .xz rejection must name the remedy and the offending path, not
  // just refuse: decompress to .cnf (`xz -d` or `7z x`), or supply the
  // .gz twin that this build reads natively (the dual-publish interim
  // for corpora shipped as .xz). Keep the historic prefix intact for
  // any consumer matching on it.
  {
    synsat::CnfFile file;
    std::string error;
    require(!synsat::open_cnf_file(xz_path.string().c_str(), file, error),
            ".xz input must be rejected (remedy check)");
    require_contains(error, "error: .xz input not supported in this build",
                     ".xz error must keep its historic prefix");
    require_contains(error, "input.cnf.xz",
                     ".xz error must name the input path");
    require_contains(error, "xz -d", ".xz error must name the xz remedy");
    require_contains(error, "7z x", ".xz error must name the 7z remedy");
    require_contains(error, ".gz",
                     ".xz error must name the .gz twin remedy");
    require(error.find('\n') == std::string::npos,
            ".xz error must stay one line");
  }
#endif
}

#ifdef SYNSAT_HAVE_LIBLZMA
// Build one .xz stream at runtime with liblzma itself. The cap logic is
// size-based (not format-parsing), so runtime-built streams are fine
// for the bomb matrix; the roundtrip fixtures above stay
// independent-encoder bytes.
static std::vector<unsigned char> make_xz_stream(
    const std::vector<unsigned char>& payload) {
  std::vector<unsigned char> out;
  out.resize(lzma_stream_buffer_bound(payload.size()));
  std::size_t out_pos = 0;
  require(lzma_easy_buffer_encode(6, LZMA_CHECK_CRC64, nullptr, payload.data(),
                                  payload.size(), out.data(), &out_pos,
                                  out.size()) == LZMA_OK,
          "lzma_easy_buffer_encode failed");
  out.resize(out_pos);
  return out;
}

static void expect_xz_rejected_either(const std::filesystem::path& path) {
  synsat::CnfFile file;
  std::string error;
  require(!synsat::open_cnf_file(path.string().c_str(), file, error),
          "invalid xz input must be rejected");
  require(!file, "handle must be empty after xz rejection");
  require(file.temp_path().empty(), "no temp path may survive xz rejection");
  require(error.find("xz") != std::string::npos &&
              (error.find("truncated") != std::string::npos ||
               error.find("corrupt") != std::string::npos),
          "xz rejection must name truncated/corrupt");
}

static void xz_roundtrip_and_caps(const std::filesystem::path& dir) {
  // Single stream (independent encoder), FILE* API.
  const auto single_path = dir / "single.cnf.xz";
  write_binary(single_path,
               std::vector<unsigned char>(kPythonXzA.begin(), kPythonXzA.end()));
  {
    synsat::CnfFile file;
    std::string error;
    require(synsat::open_cnf_file(single_path.string().c_str(), file, error),
            "single-stream xz must open");
    require(file.is_temporary_file(), "xz input must use a temp file");
    require(read_all(file.get()) == kPayloadA,
            "single-stream xz roundtrip content mismatch");
    const std::filesystem::path temp_path = file.temp_path();
    file.reset();
    require(!std::filesystem::exists(temp_path),
            "xz temp file must be removed on reset");
  }
  // Two concatenated streams (independent encoder), istream API.
  const auto multi_path = dir / "multi.cnf.xz";
  write_binary(multi_path,
               concat({std::vector<unsigned char>(kPythonXzA.begin(),
                                                  kPythonXzA.end()),
                       std::vector<unsigned char>(kPythonXzB.begin(),
                                                  kPythonXzB.end())}));
  {
    synsat::CnfInputStream stream;
    std::string error;
    require(synsat::open_cnf(multi_path.string().c_str(), stream, error),
            "multi-stream xz must open");
    require(stream.is_temporary_file(), "multi-stream xz must use a temp file");
    require(read_all(stream) == std::string(kPayloadA) + kPayloadB,
            "multi-stream xz roundtrip content mismatch");
  }
  // Cumulative bomb cap, mirroring the gzip matrix: each stream under
  // the 1024 cap, only the cumulative total crosses it.
  const auto over_path = dir / "xz-over-cap.cnf.xz";
  write_binary(over_path,
               concat({make_xz_stream(make_pattern(700, 0x41)),
                       make_xz_stream(make_pattern(700, 0x71))}));
  {
    EnvGuard guard(synsat::kMaxDecompressedBytesEnvVar, "1024");
    synsat::CnfFile file;
    std::string error;
    require(!synsat::open_cnf_file(over_path.string().c_str(), file, error),
            "cumulative over-cap xz must be rejected");
    require(!file, "handle must be empty after xz cap rejection");
    require(file.temp_path().empty(),
            "no temp path may survive xz cap rejection");
    require_contains(error, "exceeds limit", "xz cap rejection diagnostic");
    require_contains(error, "1024", "xz cap rejection must name the limit");
    const auto single_over_path = dir / "xz-single-over-cap.cnf.xz";
    write_binary(single_over_path, make_xz_stream(make_pattern(1025, 0x41)));
    error.clear();
    require(!synsat::open_cnf_file(single_over_path.string().c_str(), file,
                                   error),
            "single-stream over-cap xz must be rejected");
    const std::vector<unsigned char> head = make_pattern(700, 0x41);
    const std::vector<unsigned char> tail = make_pattern(324, 0x71);
    const auto exact_path = dir / "xz-at-cap.cnf.xz";
    write_binary(exact_path,
                 concat({make_xz_stream(head), make_xz_stream(tail)}));
    error.clear();
    require(synsat::open_cnf_file(exact_path.string().c_str(), file, error),
            "xz exactly at the cap must open");
    require(read_all(file.get()) == as_string(concat({head, tail})),
            "xz at-cap content mismatch");
    file.reset();
  }
  // Invalid cap override fails closed on the xz path too (shared resolver).
  {
    EnvGuard guard(synsat::kMaxDecompressedBytesEnvVar, "12x");
    expect_rejected(single_path, synsat::kMaxDecompressedBytesEnvVar,
                    "invalid-env xz input");
  }
  // Truncated (cut final bytes), corrupt (flipped check-area byte),
  // garbage tail, and magic-only inputs all fail closed. liblzma may
  // classify a final-bytes cut as BUF_ERROR (truncated) or DATA_ERROR,
  // so the helper accepts either wording.
  const std::vector<unsigned char> valid(
      kPythonXzA.begin(), kPythonXzA.end());
  const auto cut_path = dir / "xz-cut.cnf.xz";
  write_binary(cut_path, std::vector<unsigned char>(valid.begin(),
                                                    valid.end() - 4));
  expect_xz_rejected_either(cut_path);
  {
    std::vector<unsigned char> flipped = valid;
    flipped[flipped.size() - 8] ^= 0xff;
    const auto flip_path = dir / "xz-flipped.cnf.xz";
    write_binary(flip_path, flipped);
    expect_xz_rejected_either(flip_path);
  }
  {
    std::vector<unsigned char> tailed = valid;
    tailed.insert(tailed.end(), {'X', 'Y', 'Z', '!'});
    const auto tail_path = dir / "xz-tail.cnf.xz";
    write_binary(tail_path, tailed);
    expect_xz_rejected_either(tail_path);
  }
  const auto magic_path = dir / "xz-magic-only.cnf.xz";
  write_binary(magic_path, {0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00});
  expect_xz_rejected_either(magic_path);
}
#endif  // SYNSAT_HAVE_LIBLZMA

static void exclusive_create_smoke(const std::filesystem::path& dir) {
  // The random temp names make a deterministic collision impossible to
  // inject from a black-box test, so atomicity itself (CreateFileW
  // CREATE_NEW / open(O_CREAT|O_EXCL)) is established by the code path
  // plus this portable smoke: two simultaneously open decompressions of
  // the same input must get two distinct temp files, and creating the
  // second must not truncate or clobber the first.
  const std::vector<unsigned char> payload = make_pattern(4096, 0x30);
  const auto gz_path = dir / "exclusive.cnf.gz";
  write_binary(gz_path, make_stored_gzip_member(payload));

  synsat::CnfFile first;
  synsat::CnfFile second;
  std::string error;
  require(synsat::open_cnf_file(gz_path.string().c_str(), first, error),
          "first exclusive-create open must succeed");
  require(synsat::open_cnf_file(gz_path.string().c_str(), second, error),
          "second exclusive-create open must succeed");
  require(first.is_temporary_file() && second.is_temporary_file(),
          "gzip opens must be temporary");
  require(first.temp_path() != second.temp_path(),
          "simultaneous temp files must have distinct names");
  require(std::filesystem::exists(first.temp_path()) &&
              std::filesystem::exists(second.temp_path()),
          "both temp files must exist while open");
  for (const synsat::CnfFile* handle : {&first, &second}) {
    const std::string name = handle->temp_path().filename().string();
    require(name.rfind("synsat-cnf-", 0) == 0,
            "temp file name must carry the synsat-cnf- prefix");
    require(name.size() > 4 && name.substr(name.size() - 4) == ".tmp",
            "temp file name must carry the .tmp suffix");
  }
  require(read_all(first.get()) == as_string(payload),
          "first temp file must not be clobbered by the second create");
  require(read_all(second.get()) == as_string(payload),
          "second temp file content mismatch");

  const std::filesystem::path first_path = first.temp_path();
  const std::filesystem::path second_path = second.temp_path();
  first.reset();
  require(!std::filesystem::exists(first_path),
          "reset must remove the first temp file");
  require(std::filesystem::exists(second_path),
          "resetting the first handle must not remove the second temp");
  second.reset();
  require(!std::filesystem::exists(second_path),
          "reset must remove the second temp file");
}

int main() {
  try {
    TempDir dir;
    valid_roundtrip(dir.path());
    cumulative_cap(dir.path());
    truncated_and_corrupt(dir.path());
#ifdef SYNSAT_HAVE_LIBLZMA
    xz_roundtrip_and_caps(dir.path());
#endif
    exclusive_create_smoke(dir.path());
  } catch (const std::exception& exception) {
    std::cerr << "test_decompress: " << exception.what() << '\n';
    return 1;
  }
  std::cout << "test_decompress: ok\n";
  return 0;
}
