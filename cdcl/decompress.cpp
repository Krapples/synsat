#include "decompress.hpp"
#include "temp_file.hpp"

#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#ifdef SYNSAT_HAVE_LIBLZMA
#include <lzma.h>
#endif

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace synsat {
namespace {

// ---------------------------------------------------------------------------
// Small utilities
// ---------------------------------------------------------------------------

constexpr std::size_t kWindowSize = std::size_t{1} << 15;  // DEFLATE window
constexpr int kMaxBits = 15;

struct Crc32Table {
  std::uint32_t value[256];
  constexpr Crc32Table() : value{} {
    for (std::uint32_t n = 0; n < 256; ++n) {
      std::uint32_t c = n;
      for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xedb88320u ^ (c >> 1)) : (c >> 1);
      value[n] = c;
    }
  }
};
constexpr Crc32Table kCrc32;

std::uint32_t crc32_update(std::uint32_t crc, unsigned char byte) {
  return kCrc32.value[(crc ^ byte) & 0xffu] ^ (crc >> 8);
}

std::FILE* fopen_binary(const std::filesystem::path& path, const char* mode) {
#if defined(_WIN32)
  std::wstring wide_mode;
  for (const char* p = mode; *p != '\0'; ++p) wide_mode.push_back(*p);
  std::FILE* file = nullptr;
  if (::_wfopen_s(&file, path.wstring().c_str(), wide_mode.c_str()) != 0)
    return nullptr;
  return file;
#else
  return std::fopen(path.string().c_str(), mode);
#endif
}

// Environment lookup without the MSVC C4996 deprecation (mirrors the
// helper in cdcl/main.cpp). Empty means unset or set-but-empty.
std::string environment_string(const char* name) {
#if defined(_WIN32)
  char* value = nullptr;
  std::size_t size = 0;
  if (_dupenv_s(&value, &size, name) != 0 || !value) return {};
  std::string result(value);
  std::free(value);
  return result;
#else
  const char* value = std::getenv(name);
  return value ? std::string(value) : std::string{};
#endif
}

// Resolve the cumulative decompressed-size cap for one decompression.
// Read fresh on every stream (never cached), so an operator/test change
// takes effect on the next open. Unset/empty selects the default; a set
// value must be a positive decimal integer with no sign, spaces, or
// trailing junk -- anything else fails closed rather than silently
// falling back to (or widening past) the default.
bool resolve_decompressed_limit(std::uint64_t& limit, std::string& error) {
  limit = kDefaultMaxDecompressedBytes;
  const std::string raw = environment_string(kMaxDecompressedBytesEnvVar);
  if (raw.empty()) return true;
  for (const char c : raw) {
    if (c < '0' || c > '9') {
      error = std::string("invalid ") + kMaxDecompressedBytesEnvVar +
              ": expected a positive decimal byte count";
      return false;
    }
  }
  std::uint64_t value = 0;
  const char* const first = raw.data();
  const char* const last = first + raw.size();
  const std::from_chars_result parsed = std::from_chars(first, last, value);
  if (parsed.ec != std::errc() || parsed.ptr != last || value == 0) {
    error = std::string("invalid ") + kMaxDecompressedBytesEnvVar +
            ": expected a positive decimal byte count";
    return false;
  }
  limit = value;
  return true;
}

// Exclusive-create (fopen_binary_exclusive_create) lives in
// cdcl/temp_file.hpp, shared with the competitive/kwrap lane temp files;
// semantics are unchanged from the Wave-66 decompressor hardening that
// originally defined it here.

void remove_temporary_file(const std::filesystem::path& path) noexcept {
  if (!path.empty()) {
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
  }
}

// ---------------------------------------------------------------------------
// gzip / DEFLATE decoding (RFC 1952 + RFC 1951), streamed to a FILE*
// ---------------------------------------------------------------------------

// Buffered byte source with an LSB-first bit reader on top. Bytes are read
// lazily one at a time from the buffer, so at a byte boundary the buffer
// position is exactly the next unread input byte -- which is what the
// stored-block and gzip-trailer handling rely on.
class BitReader {
 public:
  explicit BitReader(std::FILE* input) : input_(input), buffer_(1 << 16) {}

  // Next aligned byte, or -1 at end of input. Callers that require a byte
  // turn -1 into a "truncated" error with their own context.
  int next_byte() {
    if (position_ >= length_ && !refill()) return -1;
    return buffer_[position_++];
  }

  void align_to_byte() {
    bit_count_ = 0;
    current_ = 0;
  }

  bool get_bit(int& bit, std::string& error) {
    if (bit_count_ == 0) {
      const int byte = next_byte();
      if (byte < 0) {
        error = "truncated gzip input: unexpected end of deflate stream";
        return false;
      }
      current_ = byte;
      bit_count_ = 8;
    }
    bit = current_ & 1;
    current_ >>= 1;
    --bit_count_;
    return true;
  }

  // `count` bits, least-significant bit first (DEFLATE bit packing).
  bool get_bits(int count, int& value, std::string& error) {
    value = 0;
    for (int i = 0; i < count; ++i) {
      int bit = 0;
      if (!get_bit(bit, error)) return false;
      value |= bit << i;
    }
    return true;
  }

 private:
  bool refill() {
    length_ = std::fread(buffer_.data(), 1, buffer_.size(), input_);
    position_ = 0;
    return length_ > 0;
  }

  std::FILE* input_;
  std::vector<unsigned char> buffer_;
  std::size_t position_ = 0;
  std::size_t length_ = 0;
  int current_ = 0;
  int bit_count_ = 0;
};

// Inflated output for one gzip member: streams to the output FILE* through
// a buffer, keeps the 32 KiB sliding window for back-references, and tracks
// the member CRC32 / size for the trailer check. It also tracks the
// cumulative output across ALL members of the stream: `total_` is
// per-member (reset for each member's window/CRC/ISIZE) while
// `cumulative_total_` is deliberately not reset, so the decompressed-size
// cap cannot be bypassed by concatenating many under-cap members.
class MemberWriter {
 public:
  MemberWriter(std::FILE* output, std::uint64_t cumulative_limit)
      : output_(output), cumulative_limit_(cumulative_limit) {}

  void reset_member() noexcept {
    crc_ = 0xffffffffu;
    total_ = 0;
    window_position_ = 0;
    buffered_ = 0;
    // cumulative_total_ intentionally survives: it is the stream-wide cap
    // accounting, not per-member state.
  }

  std::uint32_t crc() const noexcept { return crc_ ^ 0xffffffffu; }
  std::uint64_t total() const noexcept { return total_; }

  bool push_byte(unsigned char byte, std::string& error) {
    // Single choke point for every output byte (literals, back-reference
    // copies, and stored blocks all funnel through here), checked BEFORE
    // the byte is counted toward the writer or flushed to disk, so the
    // temp file can never exceed the cap by more than the in-memory
    // buffer already held. Exactly `cumulative_limit_` bytes is allowed.
    if (cumulative_total_ >= cumulative_limit_) {
      error = "gzip decompressed size exceeds limit of " +
              std::to_string(cumulative_limit_) +
              " bytes (cumulative across all gzip members; see " +
              kMaxDecompressedBytesEnvVar + ")";
      return false;
    }
    ++cumulative_total_;
    window_[window_position_] = byte;
    window_position_ = (window_position_ + 1) & (kWindowSize - 1);
    crc_ = crc32_update(crc_, byte);
    ++total_;
    buffer_[buffered_++] = byte;
    if (buffered_ == buffer_.size()) return flush(error);
    return true;
  }

  bool copy_from_distance(std::uint64_t distance, int length,
                          std::string& error) {
    if (distance == 0 || distance > total_ || distance > kWindowSize) {
      error = "corrupt gzip input: distance too far back";
      return false;
    }
    for (int i = 0; i < length; ++i) {
      const std::size_t source =
          (window_position_ + kWindowSize - static_cast<std::size_t>(distance)) &
          (kWindowSize - 1);
      if (!push_byte(window_[source], error)) return false;
    }
    return true;
  }

  bool flush(std::string& error) {
    if (buffered_ == 0) return true;
    const std::size_t requested = buffered_;
    const std::size_t written =
        std::fwrite(buffer_.data(), 1, requested, output_);
    buffered_ = 0;
    if (written != requested) {
      error = "error writing temporary decompressed CNF";
      return false;
    }
    return true;
  }

 private:
  std::FILE* output_;
  std::array<unsigned char, kWindowSize> window_{};
  std::array<unsigned char, 1 << 16> buffer_{};
  std::size_t window_position_ = 0;
  std::size_t buffered_ = 0;
  std::uint32_t crc_ = 0xffffffffu;
  std::uint64_t total_ = 0;
  std::uint64_t cumulative_total_ = 0;
  std::uint64_t cumulative_limit_;
};

// Canonical Huffman code (puff-style): counts per length plus the symbols
// sorted by (length, symbol). Decoding walks the code bit by bit.
struct Huffman {
  std::array<int, 16> counts{};
  std::vector<int> symbols;
};

bool build_huffman(const std::vector<int>& lengths, Huffman& huffman,
                   std::string& error, const char* what) {
  huffman.counts.fill(0);
  for (const int length : lengths) {
    if (length < 0 || length > kMaxBits) {
      error = std::string("corrupt gzip input: bad code length in ") + what;
      return false;
    }
    ++huffman.counts[static_cast<std::size_t>(length)];
  }
  huffman.counts[0] = 0;

  // Reject over-subscribed codes. Incomplete codes are tolerated here: a
  // code that never appears fails in decode_symbol if the stream
  // actually uses it (this covers the legitimate one-distance-code case).
  int left = 1;
  for (int length = 1; length <= kMaxBits; ++length) {
    left <<= 1;
    left -= huffman.counts[length];
    if (left < 0) {
      error = std::string("corrupt gzip input: over-subscribed ") + what +
              " code";
      return false;
    }
  }

  std::size_t total = 0;
  for (int length = 1; length <= kMaxBits; ++length)
    total += static_cast<std::size_t>(huffman.counts[length]);
  huffman.symbols.assign(total, 0);

  std::array<int, 16> offsets{};
  offsets[1] = 0;
  for (int length = 1; length < kMaxBits; ++length)
    offsets[length + 1] =
        offsets[length] + huffman.counts[length];
  for (std::size_t symbol = 0; symbol < lengths.size(); ++symbol) {
    const int length = lengths[symbol];
    if (length != 0)
      huffman.symbols[static_cast<std::size_t>(offsets[length]++)] =
          static_cast<int>(symbol);
  }
  return true;
}

bool decode_symbol(BitReader& reader, const Huffman& huffman, int& symbol,
                   std::string& error) {
  if (huffman.symbols.empty()) {
    error = "corrupt gzip input: empty huffman code";
    return false;
  }
  int code = 0;
  int first = 0;
  int index = 0;
  for (int length = 1; length <= kMaxBits; ++length) {
    int bit = 0;
    if (!reader.get_bit(bit, error)) return false;
    code |= bit;
    const int count = huffman.counts[length];
    if (code - first < count) {
      symbol = huffman.symbols[static_cast<std::size_t>(index + (code - first))];
      return true;
    }
    index += count;
    first = (first + count) << 1;
    code <<= 1;
  }
  error = "corrupt gzip input: invalid huffman code";
  return false;
}

constexpr std::array<int, 29> kLengthBase = {
    3,  4,  5,  6,  7,  8,  9,  10, 11, 13, 15, 17, 19, 23, 27,
    31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr std::array<int, 29> kLengthExtra = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
constexpr std::array<int, 30> kDistanceBase = {
    1,   2,   3,   4,   5,   7,   9,   13,  17,  25,   33,   49,
    65,  97,  129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073,
    4097, 6145, 8193, 12289, 16385, 24577};
constexpr std::array<int, 30> kDistanceExtra = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7,
    8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

bool build_fixed_huffman(Huffman& literal, Huffman& distance,
                         std::string& error) {
  std::vector<int> literal_lengths(288);
  for (int symbol = 0; symbol < 288; ++symbol) {
    if (symbol < 144) literal_lengths[symbol] = 8;
    else if (symbol < 256) literal_lengths[symbol] = 9;
    else if (symbol < 280) literal_lengths[symbol] = 7;
    else literal_lengths[symbol] = 8;
  }
  const std::vector<int> distance_lengths(30, 5);
  return build_huffman(literal_lengths, literal, error, "literal/length") &&
         build_huffman(distance_lengths, distance, error, "distance");
}

bool build_dynamic_huffman(BitReader& reader, Huffman& literal,
                           Huffman& distance, std::string& error) {
  int hlit = 0, hdist = 0, hclen = 0;
  if (!reader.get_bits(5, hlit, error) ||
      !reader.get_bits(5, hdist, error) ||
      !reader.get_bits(4, hclen, error))
    return false;
  hlit += 257;
  hdist += 1;
  hclen += 4;
  const int total = hlit + hdist;
  if (hlit > 288 || hdist > 32 || hclen > 19) {
    error = "corrupt gzip input: bad dynamic block header";
    return false;
  }

  // Code-length code lengths arrive in this fixed permutation.
  static constexpr std::array<int, 19> kOrder = {
      16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
  std::vector<int> code_length_lengths(19, 0);
  for (int i = 0; i < hclen; ++i) {
    int length = 0;
    if (!reader.get_bits(3, length, error)) return false;
    code_length_lengths[kOrder[static_cast<std::size_t>(i)]] = length;
  }
  Huffman code_length_huffman;
  if (!build_huffman(code_length_lengths, code_length_huffman, error,
                     "code-length"))
    return false;

  std::vector<int> lengths(static_cast<std::size_t>(total), 0);
  std::size_t position = 0;
  while (position < static_cast<std::size_t>(total)) {
    int symbol = 0;
    if (!decode_symbol(reader, code_length_huffman, symbol, error))
      return false;
    if (symbol < 16) {
      lengths[position++] = symbol;
      continue;
    }
    int repeat = 0;
    int value = 0;
    if (symbol == 16) {
      if (position == 0) {
        error = "corrupt gzip input: repeat with no previous code length";
        return false;
      }
      if (!reader.get_bits(2, value, error)) return false;
      repeat = 3 + value;
      value = lengths[position - 1];
    } else if (symbol == 17) {
      if (!reader.get_bits(3, value, error)) return false;
      repeat = 3 + value;
      value = 0;
    } else if (symbol == 18) {
      if (!reader.get_bits(7, value, error)) return false;
      repeat = 11 + value;
      value = 0;
    } else {
      error = "corrupt gzip input: bad code-length symbol";
      return false;
    }
    if (position + static_cast<std::size_t>(repeat) >
        static_cast<std::size_t>(total)) {
      error = "corrupt gzip input: code lengths overrun dynamic header";
      return false;
    }
    for (int i = 0; i < repeat; ++i) lengths[position++] = value;
  }

  if (lengths[256] == 0) {
    error = "corrupt gzip input: missing end-of-block code";
    return false;
  }
  const std::vector<int> literal_lengths(lengths.begin(), lengths.begin() + hlit);
  const std::vector<int> distance_lengths(lengths.begin() + hlit, lengths.end());
  return build_huffman(literal_lengths, literal, error, "literal/length") &&
         build_huffman(distance_lengths, distance, error, "distance");
}

bool inflate_compressed_block(BitReader& reader, MemberWriter& writer,
                              const Huffman& literal, const Huffman& distance,
                              std::string& error) {
  for (;;) {
    int symbol = 0;
    if (!decode_symbol(reader, literal, symbol, error)) return false;
    if (symbol < 256) {
      if (!writer.push_byte(static_cast<unsigned char>(symbol), error))
        return false;
      continue;
    }
    if (symbol == 256) return true;  // end of block
    const int index = symbol - 257;
    if (index < 0 || index >= static_cast<int>(kLengthBase.size())) {
      error = "corrupt gzip input: invalid length symbol";
      return false;
    }
    int extra = 0;
    if (kLengthExtra[static_cast<std::size_t>(index)] > 0 &&
        !reader.get_bits(kLengthExtra[static_cast<std::size_t>(index)], extra,
                         error))
      return false;
    const int length = kLengthBase[static_cast<std::size_t>(index)] + extra;

    int distance_symbol = 0;
    if (!decode_symbol(reader, distance, distance_symbol, error))
      return false;
    if (distance_symbol < 0 ||
        distance_symbol >= static_cast<int>(kDistanceBase.size())) {
      error = "corrupt gzip input: invalid distance symbol";
      return false;
    }
    int distance_extra = 0;
    if (kDistanceExtra[static_cast<std::size_t>(distance_symbol)] > 0 &&
        !reader.get_bits(kDistanceExtra[static_cast<std::size_t>(distance_symbol)],
                         distance_extra, error))
      return false;
    const int copy_distance =
        kDistanceBase[static_cast<std::size_t>(distance_symbol)] + distance_extra;
    if (!writer.copy_from_distance(static_cast<std::uint64_t>(copy_distance), length,
                                   error))
      return false;
  }
}

bool read_required_byte(BitReader& reader, int& byte, std::string& error,
                        const char* context) {
  byte = reader.next_byte();
  if (byte < 0) {
    error = std::string("truncated gzip input: ") + context;
    return false;
  }
  return true;
}

bool inflate_member(BitReader& reader, MemberWriter& writer,
                    std::string& error) {
  for (;;) {
    int last_bit = 0;
    if (!reader.get_bit(last_bit, error)) return false;
    int type = 0;
    if (!reader.get_bits(2, type, error)) return false;

    if (type == 0) {
      // Stored block: skip to the byte boundary, then LEN/NLEN + raw bytes.
      reader.align_to_byte();
      int lo = 0, hi = 0, nlo = 0, nhi = 0;
      if (!read_required_byte(reader, lo, error, "stored block length") ||
          !read_required_byte(reader, hi, error, "stored block length") ||
          !read_required_byte(reader, nlo, error, "stored block length") ||
          !read_required_byte(reader, nhi, error, "stored block length"))
        return false;
      const int length = lo | (hi << 8);
      const int nlength = nlo | (nhi << 8);
      if ((length ^ nlength) != 0xffff) {
        error = "corrupt gzip input: stored block length check failed";
        return false;
      }
      for (int i = 0; i < length; ++i) {
        int byte = 0;
        if (!read_required_byte(reader, byte, error, "stored block data"))
          return false;
        if (!writer.push_byte(static_cast<unsigned char>(byte), error))
          return false;
      }
    } else if (type == 1 || type == 2) {
      Huffman literal;
      Huffman distance;
      const bool built = (type == 1)
                             ? build_fixed_huffman(literal, distance, error)
                             : build_dynamic_huffman(reader, literal, distance,
                                                     error);
      if (!built) return false;
      if (!inflate_compressed_block(reader, writer, literal, distance, error))
        return false;
    } else {
      error = "corrupt gzip input: invalid block type";
      return false;
    }
    if (last_bit != 0) break;
  }
  return writer.flush(error);
}

bool read_header_byte(BitReader& reader, std::uint32_t& header_crc, int& byte,
                      std::string& error) {
  if (!read_required_byte(reader, byte, error, "gzip header")) return false;
  header_crc = crc32_update(header_crc, static_cast<unsigned char>(byte));
  return true;
}

bool skip_zero_terminated(BitReader& reader, std::uint32_t& header_crc,
                          std::string& error) {
  for (;;) {
    int byte = 0;
    if (!read_header_byte(reader, header_crc, byte, error)) return false;
    if (byte == 0) return true;
  }
}

// Inflate every gzip member in `input` to `output`. Members are independent
// deflate streams (the window resets); trailing bytes that are not another
// member are an error, matching gzip's own behaviour. The cumulative
// decompressed-size cap (across all members, enforced in
// MemberWriter::push_byte) bounds the output before the per-member
// trailer CRC32/ISIZE checks get a chance to run.
bool decompress_gzip(std::FILE* input, std::FILE* output, std::string& error) {
  std::uint64_t cumulative_limit = 0;
  if (!resolve_decompressed_limit(cumulative_limit, error)) return false;
  BitReader reader(input);
  MemberWriter writer(output, cumulative_limit);
  bool any_member = false;

  for (;;) {
    const int id1 = reader.next_byte();
    if (id1 < 0) {
      if (any_member) return true;
      error = "truncated gzip input: missing gzip member";
      return false;
    }
    int id2 = 0;
    if (!read_required_byte(reader, id2, error, "gzip magic")) return false;
    if (id1 != 0x1f || id2 != 0x8b) {
      error = "corrupt gzip input: bad magic";
      return false;
    }

    std::uint32_t header_crc = 0xffffffffu;
    header_crc = crc32_update(header_crc, static_cast<unsigned char>(id1));
    header_crc = crc32_update(header_crc, static_cast<unsigned char>(id2));
    int method = 0, flags = 0;
    if (!read_header_byte(reader, header_crc, method, error) ||
        !read_header_byte(reader, header_crc, flags, error))
      return false;
    if (method != 8) {
      error = "corrupt gzip input: unsupported compression method";
      return false;
    }
    if ((flags & 0xe0) != 0) {
      error = "corrupt gzip input: reserved gzip flags set";
      return false;
    }
    // MTIME (4 bytes), XFL (1), OS (1): skipped, but part of the header CRC.
    for (int i = 0; i < 6; ++i) {
      int byte = 0;
      if (!read_header_byte(reader, header_crc, byte, error)) return false;
    }
    if ((flags & 0x04) != 0) {  // FEXTRA
      int lo = 0, hi = 0;
      if (!read_header_byte(reader, header_crc, lo, error) ||
          !read_header_byte(reader, header_crc, hi, error))
        return false;
      const int extra_length = lo | (hi << 8);
      for (int i = 0; i < extra_length; ++i) {
        int byte = 0;
        if (!read_header_byte(reader, header_crc, byte, error)) return false;
      }
    }
    if ((flags & 0x08) != 0 &&  // FNAME
        !skip_zero_terminated(reader, header_crc, error))
      return false;
    if ((flags & 0x10) != 0 &&  // FCOMMENT
        !skip_zero_terminated(reader, header_crc, error))
      return false;
    if ((flags & 0x02) != 0) {  // FHCRC: low 16 bits of the header CRC32.
      int lo = 0, hi = 0;
      if (!read_required_byte(reader, lo, error, "gzip header") ||
          !read_required_byte(reader, hi, error, "gzip header"))
        return false;
      const std::uint32_t stored = static_cast<std::uint32_t>(lo) |
                                   (static_cast<std::uint32_t>(hi) << 8);
      const std::uint32_t actual = (header_crc ^ 0xffffffffu) & 0xffffu;
      if (stored != actual) {
        error = "corrupt gzip input: header CRC mismatch";
        return false;
      }
    }

    writer.reset_member();
    if (!inflate_member(reader, writer, error)) return false;

    reader.align_to_byte();
    std::uint32_t expected_crc = 0;
    std::uint32_t expected_size = 0;
    for (int i = 0; i < 4; ++i) {
      int byte = 0;
      if (!read_required_byte(reader, byte, error, "gzip trailer"))
        return false;
      expected_crc |= static_cast<std::uint32_t>(byte) << (8 * i);
    }
    for (int i = 0; i < 4; ++i) {
      int byte = 0;
      if (!read_required_byte(reader, byte, error, "gzip trailer"))
        return false;
      expected_size |= static_cast<std::uint32_t>(byte) << (8 * i);
    }
    if (expected_crc != writer.crc()) {
      error = "corrupt gzip input: CRC32 mismatch";
      return false;
    }
    if (expected_size !=
        static_cast<std::uint32_t>(writer.total() & 0xffffffffu)) {
      error = "corrupt gzip input: ISIZE mismatch";
      return false;
    }
    any_member = true;
  }
}

#ifdef SYNSAT_HAVE_LIBLZMA
// Inflate every .xz stream in `input` to `output` (SYNSAT_WITH_XZ builds
// only). LZMA_CONCATENATED decodes concatenated .xz streams in one
// lzma_code() sequence and returns LZMA_STREAM_END only under
// LZMA_FINISH at EOF, so a garbage tail errors instead of silently
// truncating (mirror of the gzip trailing-bytes rule). The cumulative
// cap is checked BEFORE fwrite, mirroring MemberWriter::push_byte, and
// never resets across streams. LZMA_IGNORE_CHECK is never set, so
// per-stream integrity checks are verified (mirror of gzip trailers).
bool decompress_xz(std::FILE* input, std::FILE* output, std::string& error) {
  std::uint64_t limit = 0;
  if (!resolve_decompressed_limit(limit, error)) return false;
  lzma_stream strm = LZMA_STREAM_INIT;
  if (lzma_stream_decoder(&strm, kXzDecoderMemLimitBytes,
                          LZMA_CONCATENATED) != LZMA_OK) {
    error = "xz decoder initialization failed";
    return false;
  }
  std::array<unsigned char, 1 << 16> in_buffer{};
  std::array<unsigned char, 1 << 16> out_buffer{};
  std::uint64_t cumulative = 0;
  bool input_eof = false;
  lzma_ret ret = LZMA_OK;
  for (;;) {
    if (strm.avail_in == 0 && !input_eof) {
      const std::size_t got =
          std::fread(in_buffer.data(), 1, in_buffer.size(), input);
      if (got > 0) {
        strm.next_in = in_buffer.data();
        strm.avail_in = got;
      } else if (std::ferror(input)) {
        lzma_end(&strm);
        error = "error reading xz input";
        return false;
      } else {
        input_eof = true;
      }
    }
    strm.next_out = out_buffer.data();
    strm.avail_out = out_buffer.size();
    ret = lzma_code(&strm, input_eof ? LZMA_FINISH : LZMA_RUN);
    const std::size_t produced = out_buffer.size() - strm.avail_out;
    if (produced > 0) {
      if (cumulative > limit || produced > limit - cumulative) {
        lzma_end(&strm);
        error = "xz decompressed size exceeds limit of " +
                std::to_string(limit) +
                " bytes (cumulative across all xz streams; see " +
                kMaxDecompressedBytesEnvVar + ")";
        return false;
      }
      if (std::fwrite(out_buffer.data(), 1, produced, output) != produced) {
        lzma_end(&strm);
        error = "error writing temporary decompressed CNF";
        return false;
      }
      cumulative += produced;
    }
    if (ret == LZMA_STREAM_END) break;
    if (ret != LZMA_OK) {
      lzma_end(&strm);
      if (ret == LZMA_MEMLIMIT_ERROR) {
        error = "xz decoder memory limit of " +
                std::to_string(kXzDecoderMemLimitBytes) +
                " bytes exceeded; decompress the .xz input externally "
                "(xz -d or 7z x) and supply the .cnf";
      } else if (ret == LZMA_MEM_ERROR) {
        error = "xz decoder out of memory";
      } else if (ret == LZMA_UNSUPPORTED_CHECK) {
        error = "corrupt xz input: unsupported integrity check";
      } else if (input_eof &&
                 (ret == LZMA_BUF_ERROR || ret == LZMA_DATA_ERROR)) {
        // FINISH with no further progress possible means the stream
        // ended early; liblzma reports this as BUF_ERROR, and some
        // offsets surface as DATA_ERROR only at the final check.
        error = (ret == LZMA_BUF_ERROR)
                    ? "truncated xz input: unexpected end of xz stream"
                    : "corrupt xz input: integrity check failed";
      } else if (ret == LZMA_FORMAT_ERROR || ret == LZMA_OPTIONS_ERROR ||
                 ret == LZMA_DATA_ERROR) {
        error = "corrupt xz input: invalid or corrupt xz stream";
      } else {
        error = "corrupt xz input: decoder error";
      }
      return false;
    }
    if (input_eof && strm.avail_in == 0 && produced == 0) {
      // No progress at EOF without STREAM_END would loop forever.
      lzma_end(&strm);
      error = "truncated xz input: unexpected end of xz stream";
      return false;
    }
  }
  const std::size_t leftover = strm.avail_in;
  lzma_end(&strm);
  if (leftover != 0) {
    error = "corrupt xz input: trailing bytes after final xz stream";
    return false;
  }
  return true;
}
#endif  // SYNSAT_HAVE_LIBLZMA

// ---------------------------------------------------------------------------
// Format dispatch by magic bytes, and the temporary decompressed file
// ---------------------------------------------------------------------------

enum class InputKind { Plain, Gzip, Xz };

bool open_input_file(const char* path, std::FILE*& file, InputKind& kind,
                     std::string& error) {
  file = nullptr;
  const std::string shown = path != nullptr ? path : "";
  if (path == nullptr || *path == '\0') {
    error = "cannot open input: " + shown;
    return false;
  }
  const std::filesystem::path native(path);
  std::error_code ignored;
  if (std::filesystem::is_directory(native, ignored)) {
    error = "cannot open input: " + shown;
    return false;
  }
  file = fopen_binary(native, "rb");
  if (file == nullptr) {
    error = "cannot open input: " + shown;
    return false;
  }
  std::setvbuf(file, nullptr, _IOFBF, 1 << 16);

  unsigned char magic[6] = {};
  const std::size_t peeked = std::fread(magic, 1, sizeof(magic), file);
  static constexpr unsigned char kXzMagic[6] = {0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00};
  if (peeked == sizeof(kXzMagic) &&
      std::memcmp(magic, kXzMagic, sizeof(kXzMagic)) == 0) {
#ifdef SYNSAT_HAVE_LIBLZMA
    kind = InputKind::Xz;
    if (std::fseek(file, 0, SEEK_SET) != 0) {
      std::fclose(file);
      file = nullptr;
      error = "cannot open input: " + shown + " (seekable file required)";
      return false;
    }
    return true;
#else
    std::fclose(file);
    file = nullptr;
    error = "error: .xz input not supported in this build: " + shown +
            "; decompress it to .cnf first (xz -d or 7z x) or supply the "
            ".gz twin (read natively)";
    return false;
#endif
  }
  kind = (peeked >= 2 && magic[0] == 0x1f && magic[1] == 0x8b) ? InputKind::Gzip
                                                               : InputKind::Plain;
  if (std::fseek(file, 0, SEEK_SET) != 0) {
    std::fclose(file);
    file = nullptr;
    error = "cannot open input: " + shown + " (seekable file required)";
    return false;
  }
  return true;
}

bool create_temporary_output(std::filesystem::path& temp_path, std::FILE*& file,
                             std::string& error) {
  std::error_code ec;
  const std::filesystem::path directory = std::filesystem::temp_directory_path(ec);
  if (ec || directory.empty()) {
    error = "cannot create temporary file for gzip decompression";
    return false;
  }
  static std::atomic<std::uint64_t> counter{0};
  const auto stamp = static_cast<std::uint64_t>(
      std::chrono::steady_clock::now().time_since_epoch().count());
  std::random_device random;
  for (int attempt = 0; attempt < 100; ++attempt) {
    const std::uint64_t unique =
        (static_cast<std::uint64_t>(random()) << 32) ^
        static_cast<std::uint64_t>(random()) ^ stamp ^
        counter.fetch_add(1, std::memory_order_relaxed);
    const std::filesystem::path candidate =
        directory / ("synsat-cnf-" + std::to_string(unique) + ".tmp");
    // Exclusive-create is the test-and-create: no exists() pre-check (that
    // gap was the TOCTOU). A name collision -- including a pre-planted
    // file or symlink -- surfaces as AlreadyExists and retries
    // with the next random name; Failed retries are likewise bounded by
    // the attempt count, preserving the previous loop's behaviour.
    if (fopen_binary_exclusive_create(candidate, file) !=
        ExclusiveCreateStatus::Created)
      continue;
    std::setvbuf(file, nullptr, _IOFBF, 1 << 16);
    temp_path = candidate;
    return true;
  }
  error = "cannot create temporary file for gzip decompression in " +
          directory.string();
  return false;
}

bool decompress_to_temporary(std::FILE* input, InputKind kind,
                             std::filesystem::path& temp_path,
                             std::string& error) {
  (void)kind;  // unused in the SYNSAT_WITH_XZ=OFF build (gzip-only branch)
  std::FILE* output = nullptr;
  if (!create_temporary_output(temp_path, output, error)) return false;
#ifdef SYNSAT_HAVE_LIBLZMA
  bool ok = (kind == InputKind::Xz) ? decompress_xz(input, output, error)
                                    : decompress_gzip(input, output, error);
#else
  bool ok = decompress_gzip(input, output, error);
#endif
  if (ok && std::fflush(output) != 0) {
    error = "error writing temporary decompressed CNF";
    ok = false;
  }
  if (std::fclose(output) != 0 && ok) {
    error = "error writing temporary decompressed CNF";
    ok = false;
  }
  if (!ok) {
    remove_temporary_file(temp_path);
    temp_path.clear();
    return false;
  }
  return true;
}

}  // namespace

// ---------------------------------------------------------------------------
// CnfFile
// ---------------------------------------------------------------------------

CnfFile::~CnfFile() { reset(); }

CnfFile::CnfFile(CnfFile&& other) noexcept
    : file_(other.file_),
      temp_path_(std::move(other.temp_path_)),
      temporary_(other.temporary_) {
  other.file_ = nullptr;
  other.temporary_ = false;
  other.temp_path_.clear();
}

CnfFile& CnfFile::operator=(CnfFile&& other) noexcept {
  if (this != &other) {
    reset();
    file_ = other.file_;
    temp_path_ = std::move(other.temp_path_);
    temporary_ = other.temporary_;
    other.file_ = nullptr;
    other.temporary_ = false;
    other.temp_path_.clear();
  }
  return *this;
}

void CnfFile::reset() noexcept {
  if (file_ != nullptr) {
    std::fclose(file_);
    file_ = nullptr;
  }
  if (temporary_) remove_temporary_file(temp_path_);
  temporary_ = false;
  temp_path_.clear();
}

void CnfFile::adopt(std::FILE* file, std::filesystem::path temp_path,
                    bool temporary) noexcept {
  reset();
  file_ = file;
  temp_path_ = std::move(temp_path);
  temporary_ = temporary;
}

bool open_cnf_file(const char* path, CnfFile& out, std::string& error) {
  error.clear();
  out.reset();
  std::FILE* input = nullptr;
  InputKind kind = InputKind::Plain;
  if (!open_input_file(path, input, kind, error)) return false;
  if (kind == InputKind::Plain) {
    out.adopt(input, {}, false);
    return true;
  }
  std::filesystem::path temp_path;
  const bool inflated = decompress_to_temporary(input, kind, temp_path, error);
  std::fclose(input);
  if (!inflated) return false;
  std::FILE* reopened = fopen_binary(temp_path, "rb");
  if (reopened == nullptr) {
    remove_temporary_file(temp_path);
    error = "cannot open temporary decompressed CNF";
    return false;
  }
  std::setvbuf(reopened, nullptr, _IOFBF, 1 << 16);
  out.adopt(reopened, std::move(temp_path), true);
  return true;
}

// ---------------------------------------------------------------------------
// CnfInputStream
// ---------------------------------------------------------------------------

CnfInputStream::~CnfInputStream() { close_and_remove_temporary(); }

CnfInputStream::CnfInputStream(CnfInputStream&& other)
    : std::ifstream(std::move(other)),
      temp_path_(std::move(other.temp_path_)),
      temporary_(other.temporary_) {
  other.temporary_ = false;
  other.temp_path_.clear();
}

CnfInputStream& CnfInputStream::operator=(CnfInputStream&& other) {
  if (this != &other) {
    close_and_remove_temporary();
    std::ifstream::operator=(std::move(other));
    temp_path_ = std::move(other.temp_path_);
    temporary_ = other.temporary_;
    other.temporary_ = false;
    other.temp_path_.clear();
  }
  return *this;
}

void CnfInputStream::close_and_remove_temporary() noexcept {
  close();
  if (temporary_) remove_temporary_file(temp_path_);
  temporary_ = false;
  temp_path_.clear();
}

bool open_cnf(const char* path, CnfInputStream& out, std::string& error) {
  error.clear();
  out.close_and_remove_temporary();
  std::FILE* input = nullptr;
  InputKind kind = InputKind::Plain;
  if (!open_input_file(path, input, kind, error)) return false;
  if (kind == InputKind::Plain) {
    std::fclose(input);
    out.open(std::filesystem::path(path), std::ios::binary);
    if (!out) {
      error = std::string("cannot open input: ") + path;
      return false;
    }
    return true;
  }
  std::filesystem::path temp_path;
  const bool inflated = decompress_to_temporary(input, kind, temp_path, error);
  std::fclose(input);
  if (!inflated) return false;
  out.open(temp_path, std::ios::binary);
  if (!out) {
    remove_temporary_file(temp_path);
    error = "cannot open temporary decompressed CNF";
    return false;
  }
  out.temp_path_ = std::move(temp_path);
  out.temporary_ = true;
  return true;
}

}  // namespace synsat
