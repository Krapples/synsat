// synsat_fuzz: standalone mutational fuzzer for synsat's hostile-input
// parsers (DIMACS, gzip/inflate, DRUP, LRUP text, binary LRUP).
//
// libFuzzer is unavailable under MSVC, so this harness re-implements the
// small core of a libFuzzer-style loop with no external dependencies:
// an in-memory deterministic seed corpus (built in code below), a seeded
// xorshift64* PRNG mutator, and per-target drivers that call the library
// parse/check entry points. It also builds and runs under
// ASan/UBSan on Linux (see tools/fuzz/README.md) where a sanitizer abort
// on malformed input is the finding.
//
// Determinism contract: the mutation stream depends only on
// (target, seed). Re-running `synsat_fuzz <target> <seed> <iterations>`
// replays the identical byte sequence, so a crashing iteration is
// reproduced by the same arguments (the last flushed progress line bounds
// the crashing iteration, and --case-dir saves the exact bytes). Signals
// and aborts are deliberately NOT caught: a crash must kill the process
// with a nonzero status. Only ordinary C++ exceptions escaping a parser
// (the library's normal rejection path) are counted per iteration.
//
// Usage:
//   synsat_fuzz <target> <seed> <iterations> [--seconds N]
//               [--case-dir DIR] [--max-decompressed-bytes N]
//   synsat_fuzz replay <target> <file> [--cnf N] [--max-decompressed-bytes N]
//   synsat_fuzz all <seed> <iterations> [...same options...]
//   synsat_fuzz --list
// Targets: dimacs, gzip, drup, lrup, lrup-binary
//   (aliases: cnf, decompress, lrup-text, lrup_binary)

#include "decompress.hpp"
#include "drup_check.hpp"
#include "lrup_binary.hpp"
#include "lrup_check.hpp"
#include "lrup_proof.hpp"
#include "synsat_c_api.h"

#include <algorithm>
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
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace {

using Cnf = std::vector<std::vector<int>>;
using Bytes = std::vector<unsigned char>;

std::uint64_t process_tag() {
#if defined(_WIN32)
  return static_cast<std::uint64_t>(::GetCurrentProcessId());
#else
  return static_cast<std::uint64_t>(::getpid());
#endif
}

void set_env_max_decompressed(std::uint64_t bytes) {
  const std::string value = std::to_string(bytes);
#if defined(_WIN32)
  if (_putenv_s(synsat::kMaxDecompressedBytesEnvVar, value.c_str()) != 0) {
    throw std::runtime_error("cannot set decompressed-size cap environment");
  }
#else
  if (::setenv(synsat::kMaxDecompressedBytesEnvVar, value.c_str(), 1) != 0) {
    throw std::runtime_error("cannot set decompressed-size cap environment");
  }
#endif
}

// ---------------------------------------------------------------------------
// Deterministic PRNG: splitmix64 seeding + xorshift64* stream. Only
// fixed-width unsigned arithmetic, so the stream is identical on every
// platform/compiler (MSVC, GCC, Clang) for a given (target, seed).
// ---------------------------------------------------------------------------
class Rng {
 public:
  Rng(std::uint64_t seed, std::uint64_t salt) {
    std::uint64_t z = seed + 0x9e3779b97f4a7c15ULL * (salt + 1);
    state_ = splitmix(z);
    if (state_ == 0) state_ = 0x2545f4914f6cdd1dULL;
  }
  std::uint64_t next() {
    std::uint64_t x = state_;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    state_ = x;
    return x * 0x2545f4914f6cdd1dULL;
  }
  // Value in [0, bound); bound must be positive. Modulo bias is irrelevant
  // for mutation choices.
  std::uint64_t below(std::uint64_t bound) { return next() % bound; }
  unsigned char byte() {
    return static_cast<unsigned char>(below(256));
  }

 private:
  static std::uint64_t splitmix(std::uint64_t z) {
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
  }
  std::uint64_t state_ = 0;
};

// ---------------------------------------------------------------------------
// Targets and seed corpus (all seeds are constructed here in code; no
// binary fixture files are needed).
// ---------------------------------------------------------------------------
enum class Target { kDimacs, kGzip, kDrup, kLrup, kLrupBinary };

const char* target_name(Target target) {
  switch (target) {
    case Target::kDimacs: return "dimacs";
    case Target::kGzip: return "gzip";
    case Target::kDrup: return "drup";
    case Target::kLrup: return "lrup";
    case Target::kLrupBinary: return "lrup-binary";
  }
  return "unknown";
}

bool parse_target(const std::string& text, Target& target) {
  if (text == "dimacs" || text == "cnf") {
    target = Target::kDimacs;
  } else if (text == "gzip" || text == "decompress") {
    target = Target::kGzip;
  } else if (text == "drup") {
    target = Target::kDrup;
  } else if (text == "lrup" || text == "lrup-text") {
    target = Target::kLrup;
  } else if (text == "lrup-binary" || text == "lrup_binary") {
    target = Target::kLrupBinary;
  } else {
    return false;
  }
  return true;
}

struct CorpusEntry {
  Bytes bytes;
  std::size_t cnf = 0;  // index into Corpus::cnfs (proof targets)
};

struct Corpus {
  std::vector<CorpusEntry> entries;
  std::vector<Cnf> cnfs;  // small fixed CNFs paired with proof seeds
};

Bytes to_bytes(const std::string& text) {
  return Bytes{text.begin(), text.end()};
}

std::string to_string(const Bytes& bytes) {
  return std::string{reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

// -- gzip seed helpers (mirrors the independent encoders in
// -- tests/test_decompress.cpp: CPython gzip bytes + a stored-block
// -- builder written here, so no fixture files are required).
std::uint32_t crc32_of(const unsigned char* data, std::size_t size) {
  std::uint32_t crc = 0xffffffffu;
  for (std::size_t i = 0; i < size; ++i) {
    crc ^= data[i];
    for (int k = 0; k < 8; ++k) {
      crc = (crc & 1u) ? (0xedb88320u ^ (crc >> 1)) : (crc >> 1);
    }
  }
  return crc ^ 0xffffffffu;
}

void append_le32(Bytes& out, std::uint32_t value) {
  for (int i = 0; i < 4; ++i) {
    out.push_back(static_cast<unsigned char>((value >> (8 * i)) & 0xffu));
  }
}

Bytes make_stored_gzip_member(const std::string& payload) {
  Bytes out = {0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03};
  if (payload.empty()) {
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
      out.push_back(static_cast<unsigned char>(len & 0xffu));
      out.push_back(static_cast<unsigned char>(len >> 8));
      out.push_back(static_cast<unsigned char>(nlen & 0xffu));
      out.push_back(static_cast<unsigned char>(nlen >> 8));
      const auto* begin = reinterpret_cast<const unsigned char*>(payload.data());
      out.insert(out.end(), begin + offset, begin + offset + block);
      offset += block;
    }
  }
  append_le32(out, crc32_of(reinterpret_cast<const unsigned char*>(payload.data()),
                            payload.size()));
  append_le32(out, static_cast<std::uint32_t>(payload.size() & 0xffffffffu));
  return out;
}

// CPython: gzip.compress(payload, compresslevel=6, mtime=0).
constexpr std::array<unsigned char, 46> kPythonGzipA = {
    0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0x2b, 0x50,
    0x48, 0xce, 0x4b, 0x53, 0x30, 0x56, 0x30, 0xe6, 0x32, 0x54, 0x30, 0x52,
    0x30, 0xe0, 0xd2, 0x35, 0x04, 0x72, 0x0c, 0xb8, 0x8c, 0x14, 0x74, 0x41,
    0x14, 0x00, 0x21, 0xaa, 0x78, 0xca, 0x1e, 0x00, 0x00, 0x00};
constexpr std::array<unsigned char, 27> kPythonGzipB = {
    0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0x33, 0x54,
    0x30, 0xe0, 0xd2, 0x35, 0x04, 0x12, 0x00, 0x21, 0xc9, 0xd5, 0x59, 0x09,
    0x00, 0x00, 0x00};

// CPython: gzip.compress(payload, compresslevel=9, mtime=0) for the
// 442-byte payload of lines "i -i i+1 0" (i = 1..39). BTYPE=2 (dynamic
// Huffman) so the inflater's dynamic-table path is exercised; verified
// with gzip.decompress at authoring time.
constexpr std::array<unsigned char, 183> kPythonGzipDynamic = {
    0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0xff, 0x1d, 0x90,
    0xb9, 0x0d, 0x03, 0x01, 0x0c, 0xc3, 0xfa, 0x4c, 0xa1, 0x05, 0x04, 0x44,
    0xf6, 0xbd, 0xfb, 0x2f, 0x16, 0x2a, 0x05, 0x09, 0x75, 0x84, 0x1d, 0x39,
    0x1a, 0x7d, 0x3f, 0x23, 0x8f, 0x96, 0xb1, 0xf2, 0xea, 0x60, 0x1c, 0xf2,
    0xa1, 0x93, 0x71, 0xca, 0xa7, 0x2e, 0xc6, 0x25, 0x5f, 0xba, 0x19, 0xd2,
    0x1e, 0x32, 0xa4, 0x49, 0x64, 0x48, 0xab, 0xc8, 0x30, 0xed, 0x22, 0xc3,
    0xb4, 0x8b, 0x0c, 0x69, 0x0c, 0x19, 0xa6, 0x5d, 0x64, 0x98, 0x76, 0x91,
    0x61, 0xda, 0x45, 0x86, 0x69, 0x17, 0x19, 0xa6, 0x5d, 0x64, 0x98, 0x76,
    0x91, 0x61, 0xda, 0x45, 0x86, 0x6d, 0x17, 0x19, 0xb6, 0x5d, 0x64, 0xd8,
    0x76, 0x91, 0x61, 0xff, 0x3f, 0xed, 0x53, 0x57, 0xdb, 0x2e, 0x32, 0x6c,
    0xbb, 0xc8, 0xb0, 0xed, 0x22, 0xc3, 0xb6, 0x8b, 0x0c, 0xdb, 0x2e, 0x32,
    0x6c, 0xbb, 0xc8, 0x70, 0xb4, 0xfb, 0x03, 0x32, 0x1c, 0x55, 0xc0, 0xba,
    0x01, 0x00, 0x00};

Corpus build_corpus(Target target) {
  Corpus corpus;
  switch (target) {
    case Target::kDimacs:
      corpus.entries = {
          {to_bytes("p cnf 3 3\n1 2 0\n-1 3 0\n2 -3 0\n"), 0},
          {to_bytes("1 2 0\n-1 0\n"), 0},
          {to_bytes("c fuzz seed\r\np cnf 2 2\r\n1 -2 0\r\n2 0\r\n"), 0},
          {to_bytes("p cnf 4 4\n1 0\n0\n-4 3 2 0\n4 0\n"), 0},
          {to_bytes("p cnf 5 6\n1 -2 3 0\n-1 2 0\n3 4 5 0\n-3 -4 0\n5 0\n-5 1 0\n"), 0},
          {to_bytes(""), 0},
      };
      break;
    case Target::kGzip: {
      Bytes multi_a{kPythonGzipA.begin(), kPythonGzipA.end()};
      multi_a.insert(multi_a.end(), kPythonGzipB.begin(), kPythonGzipB.end());
      Bytes multi_stored = make_stored_gzip_member("p cnf 3 3\n1 2 0\n-1 3 0\n2 -3 0\n");
      multi_stored.insert(multi_stored.end(), kPythonGzipB.begin(), kPythonGzipB.end());
      corpus.entries = {
          {Bytes{kPythonGzipA.begin(), kPythonGzipA.end()}, 0},
          {Bytes{kPythonGzipB.begin(), kPythonGzipB.end()}, 0},
          {Bytes{kPythonGzipDynamic.begin(), kPythonGzipDynamic.end()}, 0},
          {make_stored_gzip_member("p cnf 3 3\n1 2 0\n-1 3 0\n2 -3 0\n"), 0},
          {make_stored_gzip_member(""), 0},
          {std::move(multi_a), 0},
          {std::move(multi_stored), 0},
      };
      break;
    }
    case Target::kDrup:
      corpus.cnfs = {
          {{1, 2}, {1, -2}, {-1, 2}, {-1, -2}, {1, 2, 3}},
          {{1, 2}, {1, -2}, {-1, 2}, {-1, -2}},
          {{1, 2}, {1, 2}, {1, -2}, {-1, 3}, {-1, -3}},
          {{1}, {-1}},
      };
      corpus.entries = {
          {to_bytes("1 0\n0\n"), 0},
          {to_bytes("d 1 2 0\n1 0\n0\n"), 0},
          {to_bytes("3 0\n1 0\n0\n"), 1},
          {to_bytes("1 0\n0\n"), 1},
          {to_bytes("d 2 1 0\n1 0\n0\n"), 2},
          {to_bytes("0\n"), 3},
          {to_bytes("c seed\n1 0\n0\n"), 0},
      };
      break;
    case Target::kLrup: {
      corpus.cnfs = {
          {{1}, {-1, 2}, {-2}},
          {{2000000000}, {-2000000000}},
          {{1}, {-1}},
      };
      // Steps mirroring tests/test_lrup_binary.cpp, rendered through the
      // library's own ASCII writer (a valid seed by construction).
      const std::vector<synsat::LrupStep> steps{
          {{1}, {1}, 0}, {{}, {}, -1}, {{}, {1, 2}, 0}};
      std::ostringstream ascii;
      synsat::write_lrup_steps(ascii, corpus.cnfs[2].size(), steps);
      corpus.entries = {
          {to_bytes("4 0 1 2 3 0\n"), 0},
          {to_bytes("900000000 0 1 2 0\n"), 1},
          {to_bytes(ascii.str()), 2},
          {to_bytes("c seed\ndefine 9 xor 1 2\n4 0 1 2 3 0\n"), 0},
          {to_bytes("3 d 2 0\n4 0 1 2 3 0\n"), 0},
      };
      break;
    }
    case Target::kLrupBinary: {
      corpus.cnfs = {
          {{1}, {-1}},
          {{1}, {-1, 2}, {-2}},
      };
      const std::vector<synsat::LrupStep> steps{
          {{1}, {1}, 0}, {{}, {}, -1}, {{}, {1, 2}, 0}};
      std::ostringstream direct;
      synsat::write_lrup_binary_steps(direct, corpus.cnfs[0].size(), steps);
      std::istringstream ascii_in(
          "11 1 -2 0 5 0\n12 d 5 11 0\n13 0 11 12 0\n128 -64 0 255 0\n");
      std::ostringstream converted;
      synsat::convert_lrup_to_binary(ascii_in, converted);
      corpus.entries = {
          {to_bytes(direct.str()), 0},
          {to_bytes(converted.str()), 0},
          {Bytes{'a', static_cast<unsigned char>(128), 2,
                 static_cast<unsigned char>(129), 1, 0},
           1},
      };
      break;
    }
  }
  return corpus;
}

// ---------------------------------------------------------------------------
// Mutator. Generic byte-level mutations over the corpus; proof/DIMACS
// text and gzip/binary formats are all exercised by the same operators.
// ---------------------------------------------------------------------------
struct Mutated {
  Bytes bytes;
  std::size_t cnf = 0;
};

constexpr std::size_t kMaxMutatedSize = 8192;

const std::array<std::uint32_t, 22> kInterestingValues = {
    0, 1, 2, 3, 9, 10, 31, 32, 45, 48, 57, 100, 127, 128, 255, 256,
    0x7fff, 0x8000, 0xffff, 0x10000, 0x7fffffffu, 0xffffffffu};

Mutated mutate(Rng& rng, const Corpus& corpus) {
  Mutated out;
  const CorpusEntry& seed =
      corpus.entries[static_cast<std::size_t>(rng.below(corpus.entries.size()))];
  out.bytes = seed.bytes;
  out.cnf = seed.cnf;
  Bytes& data = out.bytes;

  // Occasionally (2%) drop the seed entirely: pure garbage coverage.
  if (rng.below(100) < 2) {
    const std::size_t size = static_cast<std::size_t>(rng.below(65));
    data.clear();
    for (std::size_t i = 0; i < size; ++i) data.push_back(rng.byte());
    return out;
  }

  std::size_t mutations = 1;
  if (rng.below(100) < 40) ++mutations;
  if (rng.below(100) < 15) ++mutations;

  for (std::size_t m = 0; m < mutations; ++m) {
    const std::uint64_t kind = rng.below(100);
    if (data.empty()) {
      data.push_back(rng.byte());
      continue;
    }
    if (kind < 30) {
      // Byte flip / set.
      const std::size_t pos =
          static_cast<std::size_t>(rng.below(data.size()));
      if (rng.below(4) == 0) {
        data[pos] = static_cast<unsigned char>(
            kInterestingValues[static_cast<std::size_t>(
                rng.below(kInterestingValues.size()))] & 0xffu);
      } else {
        const auto mask = static_cast<unsigned char>(1u << rng.below(8));
        data[pos] = static_cast<unsigned char>(data[pos] ^ mask);
      }
    } else if (kind < 45) {
      // Truncation (possibly to empty).
      data.resize(static_cast<std::size_t>(rng.below(data.size() + 1)));
    } else if (kind < 60) {
      // Chunk splice from another (or the same) corpus entry.
      const CorpusEntry& donor =
          corpus.entries[static_cast<std::size_t>(rng.below(corpus.entries.size()))];
      if (!donor.bytes.empty()) {
        const std::size_t chunk_len = 1 + static_cast<std::size_t>(rng.below(
                                              std::min<std::size_t>(donor.bytes.size(), 64)));
        const std::size_t src = static_cast<std::size_t>(
            rng.below(donor.bytes.size() - chunk_len + 1));
        const std::size_t dst =
            static_cast<std::size_t>(rng.below(data.size() + 1));
        data.insert(data.begin() + static_cast<std::ptrdiff_t>(dst),
                    donor.bytes.begin() + static_cast<std::ptrdiff_t>(src),
                    donor.bytes.begin() + static_cast<std::ptrdiff_t>(src + chunk_len));
      }
    } else if (kind < 75) {
      // Length-field poke: write an interesting value (LE, width 1/2/4)
      // over a random position. Hits gzip ISIZE/CRC/stored-LEN, DIMACS
      // header counts, and LEB128 varints alike.
      const std::size_t pos =
          static_cast<std::size_t>(rng.below(data.size()));
      const std::uint32_t value = kInterestingValues[static_cast<std::size_t>(
          rng.below(kInterestingValues.size()))];
      const std::size_t widths[3] = {1, 2, 4};
      const std::size_t width = widths[rng.below(3)];
      for (std::size_t i = 0; i < width && pos + i < data.size(); ++i) {
        data[pos + i] =
            static_cast<unsigned char>((value >> (8 * i)) & 0xffu);
      }
    } else if (kind < 85) {
      // Arithmetic tweak.
      const std::size_t pos =
          static_cast<std::size_t>(rng.below(data.size()));
      const auto delta = static_cast<int>(rng.below(17)) - 8;
      data[pos] = static_cast<unsigned char>(static_cast<int>(data[pos]) + delta);
    } else if (kind < 93) {
      // Insert a few random bytes.
      const std::size_t pos =
          static_cast<std::size_t>(rng.below(data.size() + 1));
      const std::size_t count = 1 + static_cast<std::size_t>(rng.below(8));
      for (std::size_t i = 0; i < count; ++i) {
        data.insert(data.begin() + static_cast<std::ptrdiff_t>(pos + i),
                    rng.byte());
      }
    } else {
      // Duplicate an in-place chunk (repeated proof lines, extra members).
      const std::size_t chunk_len = 1 + static_cast<std::size_t>(
          rng.below(std::min<std::size_t>(data.size(), 32)));
      const std::size_t src =
          static_cast<std::size_t>(rng.below(data.size() - chunk_len + 1));
      const std::size_t dst =
          static_cast<std::size_t>(rng.below(data.size() + 1));
      const Bytes chunk(data.begin() + static_cast<std::ptrdiff_t>(src),
                        data.begin() + static_cast<std::ptrdiff_t>(src + chunk_len));
      data.insert(data.begin() + static_cast<std::ptrdiff_t>(dst),
                  chunk.begin(), chunk.end());
    }
    if (data.size() > kMaxMutatedSize) data.resize(kMaxMutatedSize);
  }
  return out;
}

// ---------------------------------------------------------------------------
// Per-target drivers. Return true when the input was accepted (parsed /
// opened / checked ok); false for a graceful rejection. Ordinary
// exceptions propagate to the loop, which counts them as rejections-by-
// exception; signals/aborts are never caught anywhere.
// ---------------------------------------------------------------------------
struct GzipContext {
  std::filesystem::path input_path;
};

bool run_dimacs(const Bytes& bytes, std::uint64_t iteration) {
  const std::string text = to_string(bytes);
  if (iteration % 8 == 7) {
    // Public C API entry (bindings/synsat_c_api.cpp): its parse
    // adapters (header required, '%' truncation, variable cap) differ
    // from the bare library parser, so cover them on a slice of inputs.
    // The API takes a NUL-terminated string; embedded NULs truncate by
    // design of that API.
    std::unique_ptr<SynsatHandle, decltype(&synsat_destroy)> handle(
        synsat_create(SYNSAT_REDUCE_LBD), &synsat_destroy);
    if (!handle) throw std::runtime_error("synsat_create returned null");
    return synsat_load_dimacs_string(handle.get(), text.c_str()) != 0;
  }
  if (iteration % 2 == 0) {
    (void)synsat::read_dimacs(text);
  } else {
    std::istringstream input(text);
    int declared_variables = -1;
    (void)synsat::read_dimacs(input, declared_variables);
  }
  return true;
}

bool run_gzip(const Bytes& bytes, std::uint64_t iteration,
              const GzipContext& context) {
  {
    std::ofstream out(context.input_path, std::ios::binary | std::ios::trunc);
    if (!out) throw std::runtime_error("cannot write fuzz gzip input file");
    if (!bytes.empty()) {
      out.write(reinterpret_cast<const char*>(bytes.data()),
                static_cast<std::streamsize>(bytes.size()));
    }
    out.close();
    if (!out) throw std::runtime_error("cannot write fuzz gzip input file");
  }
  std::string error;
  std::string decompressed;
  bool opened = false;
  if (iteration % 8 == 7) {
    synsat::CnfInputStream stream;
    opened = synsat::open_cnf(context.input_path.string().c_str(), stream, error);
    if (opened) {
      std::array<char, 8192> buffer{};
      while (stream) {
        stream.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize got = stream.gcount();
        if (got <= 0) break;
        decompressed.append(buffer.data(), static_cast<std::size_t>(got));
        if (decompressed.size() > (std::size_t{2} << 20)) break;
      }
    }
  } else {
    synsat::CnfFile file;
    opened = synsat::open_cnf_file(context.input_path.string().c_str(), file, error);
    if (opened) {
      std::array<char, 8192> buffer{};
      std::size_t got = 0;
      while ((got = std::fread(buffer.data(), 1, buffer.size(), file.get())) > 0) {
        decompressed.append(buffer.data(), got);
        if (decompressed.size() > (std::size_t{2} << 20)) break;
      }
    }
  }
  if (!opened) return false;
  // Chain into the DIMACS parser, as the real open_cnf consumers do.
  try {
    (void)synsat::read_dimacs(decompressed);
  } catch (const std::exception&) {
    // Inflated garbage is an expected outcome; the inflate succeeded.
  }
  return true;
}

bool run_drup(const Bytes& bytes, const Cnf& cnf, std::uint64_t iteration) {
  const std::string proof = to_string(bytes);
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
  if (iteration % 4 == 3) {
    return synsat::check_drup_backward(cnf, proof).ok;
  }
  return synsat::check_drup(cnf, proof, deadline).ok;
}

bool run_lrup(const Bytes& bytes, const Cnf& cnf) {
  std::istringstream proof(to_string(bytes));
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
  return synsat::check_lrup(cnf, proof, {}, deadline).ok;
}

bool run_lrup_binary(const Bytes& bytes, const Cnf& cnf) {
  std::istringstream proof(to_string(bytes));
  return synsat::check_lrup_binary(cnf, proof).ok;
}

bool run_one(Target target, const Bytes& bytes, std::size_t cnf_index,
             std::uint64_t iteration, const Corpus& corpus,
             const GzipContext& gzip) {
  switch (target) {
    case Target::kDimacs: return run_dimacs(bytes, iteration);
    case Target::kGzip: return run_gzip(bytes, iteration, gzip);
    case Target::kDrup:
      return run_drup(bytes, corpus.cnfs.at(cnf_index), iteration);
    case Target::kLrup:
      return run_lrup(bytes, corpus.cnfs.at(cnf_index));
    case Target::kLrupBinary:
      return run_lrup_binary(bytes, corpus.cnfs.at(cnf_index));
  }
  return false;
}

// ---------------------------------------------------------------------------
struct Options {
  Target target = Target::kDimacs;
  std::uint64_t seed = 0;
  std::uint64_t iterations = 0;
  std::uint64_t seconds = 0;  // 0 = no wall-clock cap
  std::filesystem::path case_dir;
  std::uint64_t max_decompressed = std::uint64_t{1} << 20;  // 1 MiB
  // replay mode
  bool replay = false;
  std::filesystem::path replay_file;
  std::size_t replay_cnf = 0;
};

void print_usage(std::ostream& out) {
  out << "synsat_fuzz -- standalone mutational fuzzer for synsat parsers\n"
      << "usage:\n"
      << "  synsat_fuzz <target> <seed> <iterations> [--seconds N]\n"
      << "              [--case-dir DIR] [--max-decompressed-bytes N]\n"
      << "  synsat_fuzz replay <target> <file> [--cnf N]\n"
      << "              [--max-decompressed-bytes N]\n"
      << "  synsat_fuzz all <seed> <iterations> [options as above]\n"
      << "  synsat_fuzz --list\n"
      << "targets: dimacs gzip drup lrup lrup-binary\n"
      << "  (aliases: cnf, decompress, lrup-text, lrup_binary)\n"
      << "seed is decimal or 0x-prefixed hex. Repro: re-run with the same\n"
      << "(target, seed, iterations); the mutation stream is deterministic.\n";
}

std::uint64_t parse_u64(const char* text, const char* what) {
  try {
    std::size_t consumed = 0;
    const std::string value(text);
    const std::uint64_t parsed = std::stoull(value, &consumed, 0);
    if (consumed != value.size()) throw std::invalid_argument("trailing");
    return parsed;
  } catch (const std::exception&) {
    throw std::runtime_error(std::string("invalid ") + what + ": " + text);
  }
}

void write_case_files(const Options& options, std::uint64_t iteration,
                      const Mutated& mutated) {
  std::ofstream body(options.case_dir / "current.bin",
                     std::ios::binary | std::ios::trunc);
  if (!mutated.bytes.empty()) {
    body.write(reinterpret_cast<const char*>(mutated.bytes.data()),
               static_cast<std::streamsize>(mutated.bytes.size()));
  }
  std::ofstream meta(options.case_dir / "meta.txt", std::ios::trunc);
  meta << "target=" << target_name(options.target) << " seed=" << options.seed
       << " iteration=" << iteration << " cnf=" << mutated.cnf << '\n';
}

// Returns process exit code. A target crash (signal/abort) propagates out
// of this function by terminating the process, which is the point.
int run_fuzz(const Options& options) {
  const Corpus corpus = build_corpus(options.target);
  if (corpus.entries.empty()) throw std::runtime_error("empty seed corpus");

  GzipContext gzip;
  if (options.target == Target::kGzip) {
    // Bound per-iteration inflate work/disk: the library reads this
    // operator env var on every open (see cdcl/decompress.hpp).
    set_env_max_decompressed(options.max_decompressed);
    gzip.input_path = std::filesystem::temp_directory_path() /
                      ("synsat_fuzz_" + std::to_string(process_tag()) +
                       "_" + target_name(options.target) + ".bin");
  }
  if (!options.case_dir.empty()) {
    std::filesystem::create_directories(options.case_dir);
  }

  const std::uint64_t salt = static_cast<std::uint64_t>(options.target) + 1;
  Rng rng(options.seed, salt);
  const auto started = std::chrono::steady_clock::now();

  std::cout << "synsat_fuzz start target=" << target_name(options.target)
            << " seed=" << options.seed
            << " iterations=" << options.iterations
            << " repro: synsat_fuzz " << target_name(options.target) << ' '
            << options.seed << ' ' << options.iterations << std::flush << '\n';

  std::uint64_t accepted = 0;
  std::uint64_t rejected = 0;
  std::uint64_t exceptions = 0;
  std::uint64_t done = 0;
  bool complete = true;

  for (std::uint64_t iteration = 0; iteration < options.iterations; ++iteration) {
    if (options.seconds > 0 && (iteration & 0xffu) == 0 && iteration > 0) {
      const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
          std::chrono::steady_clock::now() - started);
      if (elapsed.count() >= static_cast<std::int64_t>(options.seconds)) {
        complete = false;
        break;
      }
    }
    Mutated mutated = mutate(rng, corpus);
    if (!options.case_dir.empty()) write_case_files(options, iteration, mutated);
    bool ok = false;
    try {
      ok = run_one(options.target, mutated.bytes, mutated.cnf, iteration, corpus,
                   gzip);
    } catch (const std::exception&) {
      ++exceptions;  // parser's ordinary rejection path (e.g. invalid_argument)
      ok = false;
      ++done;
      if (done % 4096 == 0) {
        const auto elapsed = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - started).count();
        std::cout << "synsat_fuzz progress target=" << target_name(options.target)
                  << " seed=" << options.seed << " iter=" << done
                  << " accepted=" << accepted << " rejected=" << rejected
                  << " exceptions=" << exceptions << " elapsed_s=" << elapsed
                  << std::flush << '\n';
      }
      continue;
    }
    if (ok) {
      ++accepted;
    } else {
      ++rejected;
    }
    ++done;
    if (done % 4096 == 0) {
      const auto elapsed = std::chrono::duration<double>(
          std::chrono::steady_clock::now() - started).count();
      std::cout << "synsat_fuzz progress target=" << target_name(options.target)
                << " seed=" << options.seed << " iter=" << done
                << " accepted=" << accepted << " rejected=" << rejected
                << " exceptions=" << exceptions << " elapsed_s=" << elapsed
                << std::flush << '\n';
    }
  }

  const auto elapsed = std::chrono::duration<double>(
      std::chrono::steady_clock::now() - started).count();
  std::cout << "synsat_fuzz done target=" << target_name(options.target)
            << " seed=" << options.seed
            << " iterations_requested=" << options.iterations
            << " iterations_done=" << done << " accepted=" << accepted
            << " rejected=" << rejected << " exceptions=" << exceptions
            << " elapsed_s=" << elapsed
            << " complete=" << (complete ? "true" : "false") << '\n';
  return 0;
}

int run_replay(const Options& options) {
  const Corpus corpus = build_corpus(options.target);
  std::ifstream in(options.replay_file, std::ios::binary);
  if (!in) throw std::runtime_error("cannot open replay file");
  Bytes bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};

  GzipContext gzip;
  if (options.target == Target::kGzip) {
    set_env_max_decompressed(options.max_decompressed);
    gzip.input_path = std::filesystem::temp_directory_path() /
                      ("synsat_fuzz_replay_" + std::to_string(process_tag()) +
                       ".bin");
  }
  std::size_t cnf_index = options.replay_cnf;
  if (options.target == Target::kDrup || options.target == Target::kLrup ||
      options.target == Target::kLrupBinary) {
    if (cnf_index >= corpus.cnfs.size()) cnf_index = 0;
  }
  bool ok = false;
  try {
    ok = run_one(options.target, bytes, cnf_index, 0, corpus, gzip);
  } catch (const std::exception& error) {
    std::cout << "synsat_fuzz replay target=" << target_name(options.target)
              << " file=" << options.replay_file.string()
              << " cnf=" << cnf_index << " outcome=exception " << error.what()
              << '\n';
    return 0;  // survived: ordinary parser rejection
  }
  std::cout << "synsat_fuzz replay target=" << target_name(options.target)
            << " file=" << options.replay_file.string() << " cnf=" << cnf_index
            << " outcome=" << (ok ? "accepted" : "rejected") << '\n';
  return 0;  // survived. A crash inside run_one never reaches here.
}

bool parse_trailing_options(int argc, char** argv, int begin, Options& options) {
  for (int i = begin; i < argc; ++i) {
    const std::string arg(argv[i]);
    auto need_value = [&](const char* name) -> const char* {
      if (i + 1 >= argc) {
        throw std::runtime_error(std::string("missing value for ") + name);
      }
      return argv[++i];
    };
    if (arg == "--seconds") {
      options.seconds = parse_u64(need_value("--seconds"), "seconds");
    } else if (arg == "--case-dir") {
      options.case_dir = need_value("--case-dir");
    } else if (arg == "--max-decompressed-bytes") {
      options.max_decompressed =
          parse_u64(need_value("--max-decompressed-bytes"), "byte count");
    } else if (arg == "--cnf") {
      const std::uint64_t parsed = parse_u64(need_value("--cnf"), "cnf index");
      options.replay_cnf = static_cast<std::size_t>(parsed);
    } else {
      std::cerr << "synsat_fuzz: unknown option " << arg << '\n';
      return false;
    }
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    if (argc < 2) {
      print_usage(std::cerr);
      return 2;
    }
    const std::string first(argv[1]);
    if (first == "--list" || first == "-h" || first == "--help") {
      print_usage(std::cout);
      std::cout << "targets: dimacs gzip drup lrup lrup-binary\n";
      return 0;
    }
    Options options;
    if (first == "replay") {
      if (argc < 4 || !parse_target(argv[2], options.target)) {
        print_usage(std::cerr);
        return 2;
      }
      options.replay = true;
      options.replay_file = argv[3];
      if (!parse_trailing_options(argc, argv, 4, options)) return 2;
      return run_replay(options);
    }
    if (first == "all") {
      if (argc < 4) {
        print_usage(std::cerr);
        return 2;
      }
      options.seed = parse_u64(argv[2], "seed");
      options.iterations = parse_u64(argv[3], "iterations");
      if (!parse_trailing_options(argc, argv, 4, options)) return 2;
      const Target targets[] = {Target::kDimacs, Target::kGzip, Target::kDrup,
                                Target::kLrup, Target::kLrupBinary};
      for (Target target : targets) {
        Options per_target = options;
        per_target.target = target;
        // --case-dir is shared: case files are overwritten per target,
        // with the target recorded in meta.txt.
        const int rc = run_fuzz(per_target);
        if (rc != 0) return rc;
      }
      return 0;
    }
    if (!parse_target(first, options.target) || argc < 4) {
      print_usage(std::cerr);
      return 2;
    }
    options.seed = parse_u64(argv[2], "seed");
    options.iterations = parse_u64(argv[3], "iterations");
    if (!parse_trailing_options(argc, argv, 4, options)) return 2;
    return run_fuzz(options);
  } catch (const std::exception& error) {
    std::cerr << "synsat_fuzz: " << error.what() << '\n';
    return 2;
  }
}
