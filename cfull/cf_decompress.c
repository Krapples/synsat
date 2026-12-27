/* cf_decompress.c - transliteration of cdcl/decompress.cpp (the gzip
 * path: BitReader/MemberWriter/Huffman/inflate/member loop; the .xz
 * path under SYNSAT_HAVE_LIBLZMA: decompress_xz; magic dispatch +
 * temp-file decompression), with cdcl/temp_file.cpp exclusive-create
 * via cf_tempfile. Without liblzma the .xz path stays rejected exactly
 * as in the default SYNSAT_WITH_XZ=OFF baseline build. Error strings
 * match decompress.cpp byte-for-byte. */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include "cf_decompress.h"
#include "cf_tempfile.h"

#ifdef SYNSAT_HAVE_LIBLZMA
#include <lzma.h>
#endif

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/stat.h>

const char cf_max_decompressed_bytes_env_var[] = "SYNSAT_MAX_DECOMPRESSED_BYTES";

enum { CF_WINDOW_SIZE = 1 << 15, CF_MAX_BITS = 15, CF_IO_BUFFER = 1 << 16 };

/* ---- error reporting (always NUL-terminated when cap > 0) ---- */
static void cf_set_error(char* error, size_t error_cap, const char* fmt, ...) {
  va_list ap;
  if (error == NULL || error_cap == 0) return;
  va_start(ap, fmt);
  (void)vsnprintf(error, error_cap, fmt, ap);
  va_end(ap);
  error[error_cap - 1] = '\0';
}

/* ---- CRC32 (compile-time table; cf. Crc32Table in decompress.cpp) ---- */
/* Static const IEEE table (poly 0xedb88320), generated programmatically
 * and cross-checked against zlib (crc32("123456789") == 0xCBF43926, plus
 * 200 random buffers identical). Replaces the former runtime build +
 * InitOnce/atomic spin-guard: no mutable state, no one-time init. */
static const uint32_t cf_crc32_table[256] = {
    0x00000000u, 0x77073096u, 0xee0e612cu, 0x990951bau, 0x076dc419u, 0x706af48fu, 0xe963a535u, 0x9e6495a3u,
    0x0edb8832u, 0x79dcb8a4u, 0xe0d5e91eu, 0x97d2d988u, 0x09b64c2bu, 0x7eb17cbdu, 0xe7b82d07u, 0x90bf1d91u,
    0x1db71064u, 0x6ab020f2u, 0xf3b97148u, 0x84be41deu, 0x1adad47du, 0x6ddde4ebu, 0xf4d4b551u, 0x83d385c7u,
    0x136c9856u, 0x646ba8c0u, 0xfd62f97au, 0x8a65c9ecu, 0x14015c4fu, 0x63066cd9u, 0xfa0f3d63u, 0x8d080df5u,
    0x3b6e20c8u, 0x4c69105eu, 0xd56041e4u, 0xa2677172u, 0x3c03e4d1u, 0x4b04d447u, 0xd20d85fdu, 0xa50ab56bu,
    0x35b5a8fau, 0x42b2986cu, 0xdbbbc9d6u, 0xacbcf940u, 0x32d86ce3u, 0x45df5c75u, 0xdcd60dcfu, 0xabd13d59u,
    0x26d930acu, 0x51de003au, 0xc8d75180u, 0xbfd06116u, 0x21b4f4b5u, 0x56b3c423u, 0xcfba9599u, 0xb8bda50fu,
    0x2802b89eu, 0x5f058808u, 0xc60cd9b2u, 0xb10be924u, 0x2f6f7c87u, 0x58684c11u, 0xc1611dabu, 0xb6662d3du,
    0x76dc4190u, 0x01db7106u, 0x98d220bcu, 0xefd5102au, 0x71b18589u, 0x06b6b51fu, 0x9fbfe4a5u, 0xe8b8d433u,
    0x7807c9a2u, 0x0f00f934u, 0x9609a88eu, 0xe10e9818u, 0x7f6a0dbbu, 0x086d3d2du, 0x91646c97u, 0xe6635c01u,
    0x6b6b51f4u, 0x1c6c6162u, 0x856530d8u, 0xf262004eu, 0x6c0695edu, 0x1b01a57bu, 0x8208f4c1u, 0xf50fc457u,
    0x65b0d9c6u, 0x12b7e950u, 0x8bbeb8eau, 0xfcb9887cu, 0x62dd1ddfu, 0x15da2d49u, 0x8cd37cf3u, 0xfbd44c65u,
    0x4db26158u, 0x3ab551ceu, 0xa3bc0074u, 0xd4bb30e2u, 0x4adfa541u, 0x3dd895d7u, 0xa4d1c46du, 0xd3d6f4fbu,
    0x4369e96au, 0x346ed9fcu, 0xad678846u, 0xda60b8d0u, 0x44042d73u, 0x33031de5u, 0xaa0a4c5fu, 0xdd0d7cc9u,
    0x5005713cu, 0x270241aau, 0xbe0b1010u, 0xc90c2086u, 0x5768b525u, 0x206f85b3u, 0xb966d409u, 0xce61e49fu,
    0x5edef90eu, 0x29d9c998u, 0xb0d09822u, 0xc7d7a8b4u, 0x59b33d17u, 0x2eb40d81u, 0xb7bd5c3bu, 0xc0ba6cadu,
    0xedb88320u, 0x9abfb3b6u, 0x03b6e20cu, 0x74b1d29au, 0xead54739u, 0x9dd277afu, 0x04db2615u, 0x73dc1683u,
    0xe3630b12u, 0x94643b84u, 0x0d6d6a3eu, 0x7a6a5aa8u, 0xe40ecf0bu, 0x9309ff9du, 0x0a00ae27u, 0x7d079eb1u,
    0xf00f9344u, 0x8708a3d2u, 0x1e01f268u, 0x6906c2feu, 0xf762575du, 0x806567cbu, 0x196c3671u, 0x6e6b06e7u,
    0xfed41b76u, 0x89d32be0u, 0x10da7a5au, 0x67dd4accu, 0xf9b9df6fu, 0x8ebeeff9u, 0x17b7be43u, 0x60b08ed5u,
    0xd6d6a3e8u, 0xa1d1937eu, 0x38d8c2c4u, 0x4fdff252u, 0xd1bb67f1u, 0xa6bc5767u, 0x3fb506ddu, 0x48b2364bu,
    0xd80d2bdau, 0xaf0a1b4cu, 0x36034af6u, 0x41047a60u, 0xdf60efc3u, 0xa867df55u, 0x316e8eefu, 0x4669be79u,
    0xcb61b38cu, 0xbc66831au, 0x256fd2a0u, 0x5268e236u, 0xcc0c7795u, 0xbb0b4703u, 0x220216b9u, 0x5505262fu,
    0xc5ba3bbeu, 0xb2bd0b28u, 0x2bb45a92u, 0x5cb36a04u, 0xc2d7ffa7u, 0xb5d0cf31u, 0x2cd99e8bu, 0x5bdeae1du,
    0x9b64c2b0u, 0xec63f226u, 0x756aa39cu, 0x026d930au, 0x9c0906a9u, 0xeb0e363fu, 0x72076785u, 0x05005713u,
    0x95bf4a82u, 0xe2b87a14u, 0x7bb12baeu, 0x0cb61b38u, 0x92d28e9bu, 0xe5d5be0du, 0x7cdcefb7u, 0x0bdbdf21u,
    0x86d3d2d4u, 0xf1d4e242u, 0x68ddb3f8u, 0x1fda836eu, 0x81be16cdu, 0xf6b9265bu, 0x6fb077e1u, 0x18b74777u,
    0x88085ae6u, 0xff0f6a70u, 0x66063bcau, 0x11010b5cu, 0x8f659effu, 0xf862ae69u, 0x616bffd3u, 0x166ccf45u,
    0xa00ae278u, 0xd70dd2eeu, 0x4e048354u, 0x3903b3c2u, 0xa7672661u, 0xd06016f7u, 0x4969474du, 0x3e6e77dbu,
    0xaed16a4au, 0xd9d65adcu, 0x40df0b66u, 0x37d83bf0u, 0xa9bcae53u, 0xdebb9ec5u, 0x47b2cf7fu, 0x30b5ffe9u,
    0xbdbdf21cu, 0xcabac28au, 0x53b39330u, 0x24b4a3a6u, 0xbad03605u, 0xcdd70693u, 0x54de5729u, 0x23d967bfu,
    0xb3667a2eu, 0xc4614ab8u, 0x5d681b02u, 0x2a6f2b94u, 0xb40bbe37u, 0xc30c8ea1u, 0x5a05df1bu, 0x2d02ef8du,
};
static uint32_t cf_crc32_update(uint32_t crc, unsigned char byte) {
  return cf_crc32_table[(crc ^ byte) & 0xffu] ^ (crc >> 8);
}

/* Environment lookup without the MSVC C4996 deprecation (mirrors the
 * decompress.cpp helper). Empty means unset or set-but-empty. The
 * returned buffer is caller-owned (heap on Windows, environ on POSIX);
 * release it with cf_free_environment_value. */
static const char* cf_environment_string(const char* name, char** owned) {
  *owned = NULL;
#if defined(_WIN32)
  {
    char* value = NULL;
    size_t size = 0;
    if (_dupenv_s(&value, &size, name) != 0 || value == NULL) return "";
    *owned = value;
    (void)size;
    return value;
  }
#else
  {
    const char* value = getenv(name);
    return value != NULL ? value : "";
  }
#endif
}
static void cf_free_environment_value(char* owned) { free(owned); }

/* Resolve the cumulative decompressed-size cap (decompress.cpp
 * resolve_decompressed_limit): unset/empty selects the default; a set
 * value must be a positive decimal integer, anything else fails closed. */
static bool cf_resolve_decompressed_limit(uint64_t* limit, char* error, size_t error_cap) {
  char* owned = NULL;
  const char* raw = cf_environment_string(cf_max_decompressed_bytes_env_var, &owned);
  uint64_t value = 0;
  const char* p;
  bool ok = true;
  *limit = CF_DEFAULT_MAX_DECOMPRESSED_BYTES;
  if (raw[0] == '\0') {
    cf_free_environment_value(owned);
    return true;
  }
  for (p = raw; *p != '\0'; p++) {
    uint64_t digit;
    if (*p < '0' || *p > '9') {
      cf_set_error(error, error_cap, "invalid %s: expected a positive decimal byte count",
                   cf_max_decompressed_bytes_env_var);
      ok = false;
      break;
    }
    digit = (uint64_t)(*p - '0');
    if (value > (UINT64_MAX - digit) / 10) {
      cf_set_error(error, error_cap, "invalid %s: expected a positive decimal byte count",
                   cf_max_decompressed_bytes_env_var);
      ok = false;
      break;
    }
    value = value * 10 + digit;
  }
  if (ok && value == 0) {
    cf_set_error(error, error_cap, "invalid %s: expected a positive decimal byte count",
                 cf_max_decompressed_bytes_env_var);
    ok = false;
  }
  cf_free_environment_value(owned);
  if (ok) *limit = value;
  return ok;
}

/* ---- BitReader (decompress.cpp BitReader) ---- */
typedef struct {
  FILE* input;
  unsigned char buffer[CF_IO_BUFFER];
  size_t position;
  size_t length;
  int current;
  int bit_count;
} CfBitReader;

static bool cf_bitreader_refill(CfBitReader* r) {
  r->length = fread(r->buffer, 1, sizeof(r->buffer), r->input);
  r->position = 0;
  return r->length > 0;
}
static int cf_bitreader_next_byte(CfBitReader* r) {
  if (r->position >= r->length && !cf_bitreader_refill(r)) return -1;
  return r->buffer[r->position++];
}
static void cf_bitreader_align(CfBitReader* r) {
  r->bit_count = 0;
  r->current = 0;
}
static bool cf_bitreader_get_bit(CfBitReader* r, int* bit, char* error, size_t error_cap) {
  if (r->bit_count == 0) {
    const int byte = cf_bitreader_next_byte(r);
    if (byte < 0) {
      cf_set_error(error, error_cap, "truncated gzip input: unexpected end of deflate stream");
      return false;
    }
    r->current = byte;
    r->bit_count = 8;
  }
  *bit = r->current & 1;
  r->current >>= 1;
  r->bit_count--;
  return true;
}
static bool cf_bitreader_get_bits(CfBitReader* r, int count, int* value, char* error,
                                  size_t error_cap) {
  int i;
  *value = 0;
  for (i = 0; i < count; i++) {
    int bit = 0;
    if (!cf_bitreader_get_bit(r, &bit, error, error_cap)) return false;
    *value |= bit << i;
  }
  return true;
}

/* ---- MemberWriter (decompress.cpp MemberWriter) ---- */
typedef struct {
  FILE* output;
  unsigned char window[CF_WINDOW_SIZE];
  unsigned char buffer[CF_IO_BUFFER];
  size_t window_position;
  size_t buffered;
  uint32_t crc;
  uint64_t total;
  uint64_t cumulative_total;
  uint64_t cumulative_limit;
} CfMemberWriter;

static void cf_writer_reset_member(CfMemberWriter* w) {
  w->crc = 0xffffffffu;
  w->total = 0;
  w->window_position = 0;
  w->buffered = 0;
  /* cumulative_total_ intentionally survives (stream-wide cap). */
}
static uint32_t cf_writer_crc(const CfMemberWriter* w) { return w->crc ^ 0xffffffffu; }

static bool cf_writer_flush(CfMemberWriter* w, char* error, size_t error_cap) {
  size_t requested, written;
  if (w->buffered == 0) return true;
  requested = w->buffered;
  written = fwrite(w->buffer, 1, requested, w->output);
  w->buffered = 0;
  if (written != requested) {
    cf_set_error(error, error_cap, "error writing temporary decompressed CNF");
    return false;
  }
  return true;
}
static bool cf_writer_push_byte(CfMemberWriter* w, unsigned char byte, char* error,
                                size_t error_cap) {
  /* Single choke point, checked BEFORE counting/flushing (push_byte). */
  if (w->cumulative_total >= w->cumulative_limit) {
    cf_set_error(error, error_cap,
                 "gzip decompressed size exceeds limit of %llu bytes (cumulative across all "
                 "gzip members; see %s)",
                 (unsigned long long)w->cumulative_limit, cf_max_decompressed_bytes_env_var);
    return false;
  }
  w->cumulative_total++;
  w->window[w->window_position] = byte;
  w->window_position = (w->window_position + 1) & (CF_WINDOW_SIZE - 1);
  w->crc = cf_crc32_update(w->crc, byte);
  w->total++;
  w->buffer[w->buffered++] = byte;
  if (w->buffered == sizeof(w->buffer)) return cf_writer_flush(w, error, error_cap);
  return true;
}
static bool cf_writer_copy_from_distance(CfMemberWriter* w, uint64_t distance, int length,
                                         char* error, size_t error_cap) {
  int i;
  if (distance == 0 || distance > w->total || distance > CF_WINDOW_SIZE) {
    cf_set_error(error, error_cap, "corrupt gzip input: distance too far back");
    return false;
  }
  for (i = 0; i < length; i++) {
    const size_t source =
        (w->window_position + CF_WINDOW_SIZE - (size_t)distance) & (CF_WINDOW_SIZE - 1);
    if (!cf_writer_push_byte(w, w->window[source], error, error_cap)) return false;
  }
  return true;
}

/* ---- Huffman (decompress.cpp Huffman/build/decode) ---- */
typedef struct {
  int counts[16];
  int symbols[288];
  int symbol_count;
} CfHuffman;

static bool cf_build_huffman(const int* lengths, int n_lengths, CfHuffman* huffman, char* error,
                             size_t error_cap, const char* what) {
  int i, length, left, total;
  int offsets[16];
  memset(huffman->counts, 0, sizeof(huffman->counts));
  for (i = 0; i < n_lengths; i++) {
    length = lengths[i];
    if (length < 0 || length > CF_MAX_BITS) {
      cf_set_error(error, error_cap, "corrupt gzip input: bad code length in %s", what);
      return false;
    }
    huffman->counts[length]++;
  }
  huffman->counts[0] = 0;
  /* Reject over-subscribed codes; incomplete codes tolerated (a code
   * that never appears fails in decode if the stream uses it). */
  left = 1;
  for (length = 1; length <= CF_MAX_BITS; length++) {
    left <<= 1;
    left -= huffman->counts[length];
    if (left < 0) {
      cf_set_error(error, error_cap, "corrupt gzip input: over-subscribed %s code", what);
      return false;
    }
  }
  total = 0;
  for (length = 1; length <= CF_MAX_BITS; length++) total += huffman->counts[length];
  huffman->symbol_count = total;
  offsets[1] = 0;
  for (length = 1; length < CF_MAX_BITS; length++) offsets[length + 1] = offsets[length] + huffman->counts[length];
  for (i = 0; i < n_lengths; i++) {
    length = lengths[i];
    if (length != 0) huffman->symbols[offsets[length]++] = i;
  }
  return true;
}

static bool cf_decode_symbol(CfBitReader* reader, const CfHuffman* huffman, int* symbol,
                             char* error, size_t error_cap) {
  int code = 0, first = 0, index = 0, length;
  if (huffman->symbol_count == 0) {
    cf_set_error(error, error_cap, "corrupt gzip input: empty huffman code");
    return false;
  }
  for (length = 1; length <= CF_MAX_BITS; length++) {
    int bit = 0;
    int count;
    if (!cf_bitreader_get_bit(reader, &bit, error, error_cap)) return false;
    code |= bit;
    count = huffman->counts[length];
    if (code - first < count) {
      *symbol = huffman->symbols[index + (code - first)];
      return true;
    }
    index += count;
    first = (first + count) << 1;
    code <<= 1;
  }
  cf_set_error(error, error_cap, "corrupt gzip input: invalid huffman code");
  return false;
}

static const int cf_length_base[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11, 13, 15, 17, 19, 23,
                                       27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const int cf_length_extra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
                                        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const int cf_distance_base[30] = {1,   2,   3,   4,   5,   7,   9,   13,  17,  25,
                                         33,  49,  65,  97,  129, 193, 257, 385, 513, 769,
                                         1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const int cf_distance_extra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
                                          7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

static bool cf_build_fixed_huffman(CfHuffman* literal, CfHuffman* distance, char* error,
                                   size_t error_cap) {
  int literal_lengths[288];
  int distance_lengths[30];
  int symbol;
  for (symbol = 0; symbol < 288; symbol++) {
    if (symbol < 144) literal_lengths[symbol] = 8;
    else if (symbol < 256) literal_lengths[symbol] = 9;
    else if (symbol < 280) literal_lengths[symbol] = 7;
    else literal_lengths[symbol] = 8;
  }
  for (symbol = 0; symbol < 30; symbol++) distance_lengths[symbol] = 5;
  return cf_build_huffman(literal_lengths, 288, literal, error, error_cap, "literal/length") &&
         cf_build_huffman(distance_lengths, 30, distance, error, error_cap, "distance");
}

static bool cf_build_dynamic_huffman(CfBitReader* reader, CfHuffman* literal,
                                     CfHuffman* distance, char* error, size_t error_cap) {
  static const int kOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
  int hlit = 0, hdist = 0, hclen = 0, total, i;
  int code_length_lengths[19];
  int lengths[320];
  CfHuffman code_length_huffman;
  size_t position = 0;
  if (!cf_bitreader_get_bits(reader, 5, &hlit, error, error_cap) ||
      !cf_bitreader_get_bits(reader, 5, &hdist, error, error_cap) ||
      !cf_bitreader_get_bits(reader, 4, &hclen, error, error_cap))
    return false;
  hlit += 257;
  hdist += 1;
  hclen += 4;
  total = hlit + hdist;
  if (hlit > 288 || hdist > 32 || hclen > 19) {
    cf_set_error(error, error_cap, "corrupt gzip input: bad dynamic block header");
    return false;
  }
  memset(code_length_lengths, 0, sizeof(code_length_lengths));
  for (i = 0; i < hclen; i++) {
    int length = 0;
    if (!cf_bitreader_get_bits(reader, 3, &length, error, error_cap)) return false;
    code_length_lengths[kOrder[i]] = length;
  }
  if (!cf_build_huffman(code_length_lengths, 19, &code_length_huffman, error, error_cap,
                        "code-length"))
    return false;
  memset(lengths, 0, sizeof(lengths));
  while (position < (size_t)total) {
    int symbol = 0;
    if (!cf_decode_symbol(reader, &code_length_huffman, &symbol, error, error_cap)) return false;
    if (symbol < 16) {
      lengths[position++] = symbol;
      continue;
    }
    {
      int repeat = 0;
      int value = 0;
      if (symbol == 16) {
        if (position == 0) {
          cf_set_error(error, error_cap, "corrupt gzip input: repeat with no previous code length");
          return false;
        }
        if (!cf_bitreader_get_bits(reader, 2, &value, error, error_cap)) return false;
        repeat = 3 + value;
        value = lengths[position - 1];
      } else if (symbol == 17) {
        if (!cf_bitreader_get_bits(reader, 3, &value, error, error_cap)) return false;
        repeat = 3 + value;
        value = 0;
      } else if (symbol == 18) {
        if (!cf_bitreader_get_bits(reader, 7, &value, error, error_cap)) return false;
        repeat = 11 + value;
        value = 0;
      } else {
        cf_set_error(error, error_cap, "corrupt gzip input: bad code-length symbol");
        return false;
      }
      if (position + (size_t)repeat > (size_t)total) {
        cf_set_error(error, error_cap, "corrupt gzip input: code lengths overrun dynamic header");
        return false;
      }
      for (i = 0; i < repeat; i++) lengths[position++] = value;
    }
  }
  if (lengths[256] == 0) {
    cf_set_error(error, error_cap, "corrupt gzip input: missing end-of-block code");
    return false;
  }
  return cf_build_huffman(lengths, hlit, literal, error, error_cap, "literal/length") &&
         cf_build_huffman(lengths + hlit, hdist, distance, error, error_cap, "distance");
}

static bool cf_inflate_compressed_block(CfBitReader* reader, CfMemberWriter* writer,
                                        const CfHuffman* literal, const CfHuffman* distance,
                                        char* error, size_t error_cap) {
  for (;;) {
    int symbol = 0;
    if (!cf_decode_symbol(reader, literal, &symbol, error, error_cap)) return false;
    if (symbol < 256) {
      if (!cf_writer_push_byte(writer, (unsigned char)symbol, error, error_cap)) return false;
      continue;
    }
    if (symbol == 256) return true; /* end of block */
    {
      const int index = symbol - 257;
      int extra = 0;
      int length;
      int distance_symbol = 0;
      int distance_extra = 0;
      int copy_distance;
      if (index < 0 || index >= 29) {
        cf_set_error(error, error_cap, "corrupt gzip input: invalid length symbol");
        return false;
      }
      if (cf_length_extra[index] > 0 &&
          !cf_bitreader_get_bits(reader, cf_length_extra[index], &extra, error, error_cap))
        return false;
      length = cf_length_base[index] + extra;
      if (!cf_decode_symbol(reader, distance, &distance_symbol, error, error_cap)) return false;
      if (distance_symbol < 0 || distance_symbol >= 30) {
        cf_set_error(error, error_cap, "corrupt gzip input: invalid distance symbol");
        return false;
      }
      if (cf_distance_extra[distance_symbol] > 0 &&
          !cf_bitreader_get_bits(reader, cf_distance_extra[distance_symbol], &distance_extra,
                                 error, error_cap))
        return false;
      copy_distance = cf_distance_base[distance_symbol] + distance_extra;
      if (!cf_writer_copy_from_distance(writer, (uint64_t)copy_distance, length, error, error_cap))
        return false;
    }
  }
}

static bool cf_read_required_byte(CfBitReader* reader, int* byte, char* error, size_t error_cap,
                                  const char* context) {
  *byte = cf_bitreader_next_byte(reader);
  if (*byte < 0) {
    cf_set_error(error, error_cap, "truncated gzip input: %s", context);
    return false;
  }
  return true;
}

static bool cf_inflate_member(CfBitReader* reader, CfMemberWriter* writer, char* error,
                              size_t error_cap) {
  for (;;) {
    int last_bit = 0;
    int type = 0;
    if (!cf_bitreader_get_bit(reader, &last_bit, error, error_cap)) return false;
    if (!cf_bitreader_get_bits(reader, 2, &type, error, error_cap)) return false;
    if (type == 0) {
      /* Stored block: byte-align, LEN/NLEN + raw bytes. */
      int lo = 0, hi = 0, nlo = 0, nhi = 0;
      int length, nlength, i;
      cf_bitreader_align(reader);
      if (!cf_read_required_byte(reader, &lo, error, error_cap, "stored block length") ||
          !cf_read_required_byte(reader, &hi, error, error_cap, "stored block length") ||
          !cf_read_required_byte(reader, &nlo, error, error_cap, "stored block length") ||
          !cf_read_required_byte(reader, &nhi, error, error_cap, "stored block length"))
        return false;
      length = lo | (hi << 8);
      nlength = nlo | (nhi << 8);
      if ((length ^ nlength) != 0xffff) {
        cf_set_error(error, error_cap, "corrupt gzip input: stored block length check failed");
        return false;
      }
      for (i = 0; i < length; i++) {
        int byte = 0;
        if (!cf_read_required_byte(reader, &byte, error, error_cap, "stored block data"))
          return false;
        if (!cf_writer_push_byte(writer, (unsigned char)byte, error, error_cap)) return false;
      }
    } else if (type == 1 || type == 2) {
      CfHuffman literal;
      CfHuffman distance;
      const bool built = (type == 1)
                             ? cf_build_fixed_huffman(&literal, &distance, error, error_cap)
                             : cf_build_dynamic_huffman(reader, &literal, &distance, error,
                                                        error_cap);
      if (!built) return false;
      if (!cf_inflate_compressed_block(reader, writer, &literal, &distance, error, error_cap))
        return false;
    } else {
      cf_set_error(error, error_cap, "corrupt gzip input: invalid block type");
      return false;
    }
    if (last_bit != 0) break;
  }
  return cf_writer_flush(writer, error, error_cap);
}

static bool cf_read_header_byte(CfBitReader* reader, uint32_t* header_crc, int* byte, char* error,
                                size_t error_cap) {
  if (!cf_read_required_byte(reader, byte, error, error_cap, "gzip header")) return false;
  *header_crc = cf_crc32_update(*header_crc, (unsigned char)*byte);
  return true;
}
static bool cf_skip_zero_terminated(CfBitReader* reader, uint32_t* header_crc, char* error,
                                    size_t error_cap) {
  for (;;) {
    int byte = 0;
    if (!cf_read_header_byte(reader, header_crc, &byte, error, error_cap)) return false;
    if (byte == 0) return true;
  }
}

bool cf_decompress_gzip_stream(FILE* input, FILE* output, char* error, size_t error_cap) {
  uint64_t cumulative_limit = 0;
  CfBitReader* reader;
  CfMemberWriter* writer;
  bool any_member = false;
  bool ok = false;
  if (error != NULL && error_cap > 0) error[0] = '\0';
  if (!cf_resolve_decompressed_limit(&cumulative_limit, error, error_cap)) return false;
  reader = (CfBitReader*)calloc(1, sizeof(CfBitReader));
  writer = (CfMemberWriter*)calloc(1, sizeof(CfMemberWriter));
  if (reader == NULL || writer == NULL) {
    cf_set_error(error, error_cap, "error writing temporary decompressed CNF");
    free(reader);
    free(writer);
    return false;
  }
  reader->input = input;
  writer->output = output;
  writer->cumulative_limit = cumulative_limit;
  cf_writer_reset_member(writer);

  for (;;) {
    const int id1 = cf_bitreader_next_byte(reader);
    int id2 = 0, method = 0, flags = 0, i;
    uint32_t header_crc;
    uint32_t expected_crc = 0, expected_size = 0;
    if (id1 < 0) {
      if (any_member) {
        ok = true;
      } else {
        cf_set_error(error, error_cap, "truncated gzip input: missing gzip member");
      }
      break;
    }
    if (!cf_read_required_byte(reader, &id2, error, error_cap, "gzip magic")) break;
    if (id1 != 0x1f || id2 != 0x8b) {
      cf_set_error(error, error_cap, "corrupt gzip input: bad magic");
      break;
    }
    header_crc = 0xffffffffu;
    header_crc = cf_crc32_update(header_crc, (unsigned char)id1);
    header_crc = cf_crc32_update(header_crc, (unsigned char)id2);
    if (!cf_read_header_byte(reader, &header_crc, &method, error, error_cap) ||
        !cf_read_header_byte(reader, &header_crc, &flags, error, error_cap))
      break;
    if (method != 8) {
      cf_set_error(error, error_cap, "corrupt gzip input: unsupported compression method");
      break;
    }
    if ((flags & 0xe0) != 0) {
      cf_set_error(error, error_cap, "corrupt gzip input: reserved gzip flags set");
      break;
    }
    /* MTIME (4), XFL (1), OS (1): skipped, part of the header CRC. */
    {
      bool iter_ok = true;
      for (i = 0; i < 6; i++) {
        int byte = 0;
        if (!cf_read_header_byte(reader, &header_crc, &byte, error, error_cap)) {
          iter_ok = false;
          break;
        }
      }
      if (!iter_ok) break;
    }
    if ((flags & 0x04) != 0) { /* FEXTRA */
      int lo = 0, hi = 0, extra_length, j;
      bool iter_ok = true;
      if (!cf_read_header_byte(reader, &header_crc, &lo, error, error_cap) ||
          !cf_read_header_byte(reader, &header_crc, &hi, error, error_cap))
        break;
      extra_length = lo | (hi << 8);
      for (j = 0; j < extra_length; j++) {
        int byte = 0;
        if (!cf_read_header_byte(reader, &header_crc, &byte, error, error_cap)) {
          iter_ok = false;
          break;
        }
      }
      if (!iter_ok) break;
    }
    if ((flags & 0x08) != 0 && !cf_skip_zero_terminated(reader, &header_crc, error, error_cap))
      break; /* FNAME */
    if ((flags & 0x10) != 0 && !cf_skip_zero_terminated(reader, &header_crc, error, error_cap))
      break; /* FCOMMENT */
    if ((flags & 0x02) != 0) { /* FHCRC: low 16 bits of the header CRC32 */
      int lo = 0, hi = 0;
      uint32_t stored, actual;
      if (!cf_read_required_byte(reader, &lo, error, error_cap, "gzip header") ||
          !cf_read_required_byte(reader, &hi, error, error_cap, "gzip header"))
        break;
      stored = (uint32_t)lo | ((uint32_t)hi << 8);
      actual = (header_crc ^ 0xffffffffu) & 0xffffu;
      if (stored != actual) {
        cf_set_error(error, error_cap, "corrupt gzip input: header CRC mismatch");
        break;
      }
    }
    cf_writer_reset_member(writer);
    if (!cf_inflate_member(reader, writer, error, error_cap)) break;
    cf_bitreader_align(reader);
    {
      bool trailer_ok = true;
      for (i = 0; i < 4; i++) {
        int byte = 0;
        if (!cf_read_required_byte(reader, &byte, error, error_cap, "gzip trailer")) {
          trailer_ok = false;
          break;
        }
        expected_crc |= (uint32_t)byte << (8 * i);
      }
      if (!trailer_ok) break;
      for (i = 0; i < 4; i++) {
        int byte = 0;
        if (!cf_read_required_byte(reader, &byte, error, error_cap, "gzip trailer")) {
          trailer_ok = false;
          break;
        }
        expected_size |= (uint32_t)byte << (8 * i);
      }
      if (!trailer_ok) break;
    }
    if (expected_crc != cf_writer_crc(writer)) {
      cf_set_error(error, error_cap, "corrupt gzip input: CRC32 mismatch");
      break;
    }
    if (expected_size != (uint32_t)(writer->total & 0xffffffffu)) {
      cf_set_error(error, error_cap, "corrupt gzip input: ISIZE mismatch");
      break;
    }
    any_member = true;
  }
  free(reader);
  free(writer);
  return ok;
}

#ifdef SYNSAT_HAVE_LIBLZMA
/* Inflate every .xz stream in `input` to `output` (decompress_xz).
 * LZMA_CONCATENATED decodes concatenated .xz streams in one lzma_code()
 * sequence and returns LZMA_STREAM_END only under LZMA_FINISH at EOF,
 * so a garbage tail errors instead of silently truncating (mirror of
 * the gzip trailing-bytes rule). The cumulative cap is checked BEFORE
 * fwrite, mirroring MemberWriter::push_byte, and never resets across
 * streams. LZMA_IGNORE_CHECK is never set, so per-stream integrity
 * checks are verified (mirror of gzip trailers). */
bool cf_decompress_xz_stream(FILE* input, FILE* output, char* error, size_t error_cap) {
  uint64_t limit = 0;
  lzma_stream strm = LZMA_STREAM_INIT;
  unsigned char in_buffer[1 << 16];
  unsigned char out_buffer[1 << 16];
  uint64_t cumulative = 0;
  bool input_eof = false;
  bool ok = false;
  lzma_ret ret = LZMA_OK;
  if (error != NULL && error_cap > 0) error[0] = '\0';
  if (!cf_resolve_decompressed_limit(&limit, error, error_cap)) return false;
  if (lzma_stream_decoder(&strm, (uint64_t)CF_XZ_DECODER_MEM_LIMIT_BYTES,
                          LZMA_CONCATENATED) != LZMA_OK) {
    cf_set_error(error, error_cap, "xz decoder initialization failed");
    return false;
  }
  for (;;) {
    size_t got;
    size_t produced;
    uint64_t produced64;
    if (strm.avail_in == 0 && !input_eof) {
      got = fread(in_buffer, 1, sizeof(in_buffer), input);
      if (got > 0) {
        strm.next_in = in_buffer;
        strm.avail_in = got;
      } else if (ferror(input) != 0) {
        cf_set_error(error, error_cap, "error reading xz input");
        break;
      } else {
        input_eof = true;
      }
    }
    strm.next_out = out_buffer;
    strm.avail_out = sizeof(out_buffer);
    ret = lzma_code(&strm, input_eof ? LZMA_FINISH : LZMA_RUN);
    produced = sizeof(out_buffer) - strm.avail_out;
    produced64 = (uint64_t)produced;
    if (produced > 0) {
      if (cumulative > limit || produced64 > limit - cumulative) {
        cf_set_error(error, error_cap,
                     "xz decompressed size exceeds limit of %llu bytes (cumulative across all "
                     "xz streams; see %s)",
                     (unsigned long long)limit, cf_max_decompressed_bytes_env_var);
        break;
      }
      if (fwrite(out_buffer, 1, produced, output) != produced) {
        cf_set_error(error, error_cap, "error writing temporary decompressed CNF");
        break;
      }
      cumulative += produced64;
    }
    if (ret == LZMA_STREAM_END) {
      const size_t leftover = strm.avail_in;
      if (leftover != 0) {
        cf_set_error(error, error_cap, "corrupt xz input: trailing bytes after final xz stream");
        break;
      }
      ok = true;
      break;
    }
    if (ret != LZMA_OK) {
      if (ret == LZMA_MEMLIMIT_ERROR) {
        cf_set_error(error, error_cap,
                     "xz decoder memory limit of %llu bytes exceeded; decompress the .xz input "
                     "externally (xz -d or 7z x) and supply the .cnf",
                     (unsigned long long)CF_XZ_DECODER_MEM_LIMIT_BYTES);
      } else if (ret == LZMA_MEM_ERROR) {
        cf_set_error(error, error_cap, "xz decoder out of memory");
      } else if (ret == LZMA_UNSUPPORTED_CHECK) {
        cf_set_error(error, error_cap, "corrupt xz input: unsupported integrity check");
      } else if (input_eof && (ret == LZMA_BUF_ERROR || ret == LZMA_DATA_ERROR)) {
        /* FINISH with no further progress possible means the stream
         * ended early; liblzma reports this as BUF_ERROR, and some
         * offsets surface as DATA_ERROR only at the final check. */
        if (ret == LZMA_BUF_ERROR) {
          cf_set_error(error, error_cap, "truncated xz input: unexpected end of xz stream");
        } else {
          cf_set_error(error, error_cap, "corrupt xz input: integrity check failed");
        }
      } else if (ret == LZMA_FORMAT_ERROR || ret == LZMA_OPTIONS_ERROR ||
                 ret == LZMA_DATA_ERROR) {
        cf_set_error(error, error_cap, "corrupt xz input: invalid or corrupt xz stream");
      } else {
        cf_set_error(error, error_cap, "corrupt xz input: decoder error");
      }
      break;
    }
    if (input_eof && strm.avail_in == 0 && produced == 0) {
      /* No progress at EOF without STREAM_END would loop forever. */
      cf_set_error(error, error_cap, "truncated xz input: unexpected end of xz stream");
      break;
    }
  }
  lzma_end(&strm);
  return ok;
}
#endif /* SYNSAT_HAVE_LIBLZMA */

/* ---- magic dispatch + temporary decompression (open_input_file /
 * create_temporary_output / decompress_to_temporary / open_cnf_file) ---- */
static FILE* cf_fopen_binary(const char* path, const char* mode) {
#if defined(_WIN32)
  FILE* file = NULL;
  if (fopen_s(&file, path, mode) != 0) return NULL;
  return file;
#else
  return fopen(path, mode);
#endif
}

static bool cf_path_is_directory(const char* path) {
#if defined(_WIN32)
  struct _stat64 st;
  return _stat64(path, &st) == 0 && (st.st_mode & _S_IFDIR) != 0;
#else
  struct stat st;
  return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

static bool cf_create_temporary_output(char* temp_path, size_t temp_cap, FILE** file,
                                       char* error, size_t error_cap) {
  char directory[CF_TEMP_PATH_FALLBACK];
  if (!cf_temp_directory(directory, sizeof(directory)) || directory[0] == '\0') {
    cf_set_error(error, error_cap, "cannot create temporary file for gzip decompression");
    return false;
  }
  if (!cf_create_exclusive_temp_file("synsat-cnf-", ".tmp", temp_path, temp_cap, file)) {
    cf_set_error(error, error_cap, "cannot create temporary file for gzip decompression in %s",
                 directory);
    return false;
  }
  return true;
}

static bool cf_decompress_to_temporary(FILE* input, bool is_xz, char* temp_path, size_t temp_cap,
                                       char* error, size_t error_cap) {
  FILE* output = NULL;
  bool ok;
  if (!cf_create_temporary_output(temp_path, temp_cap, &output, error, error_cap)) return false;
#ifdef SYNSAT_HAVE_LIBLZMA
  ok = is_xz ? cf_decompress_xz_stream(input, output, error, error_cap)
             : cf_decompress_gzip_stream(input, output, error, error_cap);
#else
  (void)is_xz; /* xz never reaches here without liblzma (rejected at peek) */
  ok = cf_decompress_gzip_stream(input, output, error, error_cap);
#endif
  if (ok && fflush(output) != 0) {
    cf_set_error(error, error_cap, "error writing temporary decompressed CNF");
    ok = false;
  }
  if (fclose(output) != 0 && ok) {
    cf_set_error(error, error_cap, "error writing temporary decompressed CNF");
    ok = false;
  }
  if (!ok) {
    cf_remove_file_quietly(temp_path);
    temp_path[0] = '\0';
    return false;
  }
  return true;
}

bool cf_open_cnf_input(const char* path, CfCnfInput* out, char* error, size_t error_cap) {
  static const unsigned char kXzMagic[6] = {0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00};
  const char* shown = path != NULL ? path : "";
  FILE* file = NULL;
  unsigned char magic[6];
  size_t peeked;
  bool is_gzip;
  bool is_xz = false;
  if (error != NULL && error_cap > 0) error[0] = '\0';
  if (out != NULL) {
    out->file = NULL;
    out->is_temporary = false;
    out->temp_path[0] = '\0';
  }
  if (path == NULL || path[0] == '\0' || out == NULL) {
    cf_set_error(error, error_cap, "cannot open input: %s", shown);
    return false;
  }
  if (cf_path_is_directory(path)) {
    cf_set_error(error, error_cap, "cannot open input: %s", shown);
    return false;
  }
  file = cf_fopen_binary(path, "rb");
  if (file == NULL) {
    cf_set_error(error, error_cap, "cannot open input: %s", shown);
    return false;
  }
  setvbuf(file, NULL, _IOFBF, 1 << 16);
  memset(magic, 0, sizeof(magic));
  peeked = fread(magic, 1, sizeof(magic), file);
  if (peeked == sizeof(kXzMagic) && memcmp(magic, kXzMagic, sizeof(kXzMagic)) == 0) {
#ifdef SYNSAT_HAVE_LIBLZMA
    is_xz = true;
#else
    /* Default build (SYNSAT_WITH_XZ=OFF): reject with the remedy. */
    fclose(file);
    cf_set_error(error, error_cap,
                 "error: .xz input not supported in this build: %s; decompress it to .cnf first "
                 "(xz -d or 7z x) or supply the .gz twin (read natively)",
                 shown);
    return false;
#endif
  }
  is_gzip = !is_xz && (peeked >= 2 && magic[0] == 0x1f && magic[1] == 0x8b);
  if (fseek(file, 0, SEEK_SET) != 0) {
    fclose(file);
    cf_set_error(error, error_cap, "cannot open input: %s (seekable file required)", shown);
    return false;
  }
  if (!is_gzip && !is_xz) {
    out->file = file;
    out->is_temporary = false;
    return true;
  }
  {
    char temp_path[sizeof(out->temp_path)];
    FILE* reopened;
    const bool inflated =
        cf_decompress_to_temporary(file, is_xz, temp_path, sizeof(temp_path), error, error_cap);
    fclose(file);
    if (!inflated) return false;
    reopened = cf_fopen_binary(temp_path, "rb");
    if (reopened == NULL) {
      cf_remove_file_quietly(temp_path);
      cf_set_error(error, error_cap, "cannot open temporary decompressed CNF");
      return false;
    }
    setvbuf(reopened, NULL, _IOFBF, 1 << 16);
    out->file = reopened;
    out->is_temporary = true;
    /* temp_path was produced with temp_cap == sizeof(out->temp_path)
     * and cf_create_exclusive_temp_file rejects overlong candidates,
     * so this copy cannot truncate (no silent path shortening). */
    memcpy(out->temp_path, temp_path, sizeof(out->temp_path));
    out->temp_path[sizeof(out->temp_path) - 1] = '\0';
    return true;
  }
}

void cf_close_cnf_input(CfCnfInput* in) {
  if (in == NULL) return;
  if (in->file != NULL) {
    fclose(in->file);
    in->file = NULL;
  }
  if (in->is_temporary) cf_remove_file_quietly(in->temp_path);
  in->is_temporary = false;
  in->temp_path[0] = '\0';
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
