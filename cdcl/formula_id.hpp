#pragma once

// Formula identity for verdict provenance (typed Verdict record in
// cdcl/main.cpp): a SHA-256 over a canonical serialization of a CNF, so a
// verdict can name the exact formula it was derived from and consumers can
// tell whether that formula is the user's original input or a rewritten
// one (satsuma symmetry clauses, feature/binary transforms, ...).
//
// Canonical serialization (all integers little-endian, clauses in the
// order they were parsed / handed to the solving path):
//   "SYNSAT-FORMULA-V1" || 0x00
//   u64(nvars)                       -- the declared DIMACS header count
//   per clause: u64(len) || i32(lit)...
// The length prefixes make clause boundaries unambiguous, the order makes
// clause permutations distinct ids, and using the declared header count
// (not the largest occurring variable) keeps trailing unused variables
// part of the identity. There is deliberately no up-front clause count:
// the byte stream is self-terminating, which lets callers hash a formula
// incrementally while streaming it into a solver (FormulaIdBuilder).
//
// No in-tree SHA-256 existed before this header (the CMake file(SHA256)
// uses are packaging-time exe hashes), so this is a small self-contained
// FIPS 180-4 implementation. Correctness is pinned end-to-end by the
// golden formula ids in tests/solver_cli.cmake (computed independently
// with Python hashlib over the serialization above).

#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace synsat {

class Sha256 {
 public:
  Sha256() { reset(); }

  void reset() {
    state_ = {0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
              0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};
    bit_length_ = 0;
    data_length_ = 0;
  }

  void update(const std::uint8_t* data, std::size_t length) {
    for (std::size_t i = 0; i < length; ++i) {
      data_[data_length_++] = data[i];
      if (data_length_ == 64) {
        transform(data_);
        bit_length_ += 512;
        data_length_ = 0;
      }
    }
  }

  void update(std::string_view text) {
    update(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
  }

  std::array<std::uint8_t, 32> final_bytes() const {
    Sha256 copy = *this;
    std::uint32_t index = copy.data_length_;
    if (copy.data_length_ < 56) {
      copy.data_[index++] = 0x80U;
    } else {
      copy.data_[index++] = 0x80U;
      while (index < 64) copy.data_[index++] = 0x00U;
      copy.transform(copy.data_);
      std::memset(copy.data_, 0, 56);
      index = 0;
    }
    while (index < 56) copy.data_[index++] = 0x00U;
    copy.bit_length_ += static_cast<std::uint64_t>(copy.data_length_) * 8U;
    copy.data_[63] = static_cast<std::uint8_t>(copy.bit_length_);
    copy.data_[62] = static_cast<std::uint8_t>(copy.bit_length_ >> 8U);
    copy.data_[61] = static_cast<std::uint8_t>(copy.bit_length_ >> 16U);
    copy.data_[60] = static_cast<std::uint8_t>(copy.bit_length_ >> 24U);
    copy.data_[59] = static_cast<std::uint8_t>(copy.bit_length_ >> 32U);
    copy.data_[58] = static_cast<std::uint8_t>(copy.bit_length_ >> 40U);
    copy.data_[57] = static_cast<std::uint8_t>(copy.bit_length_ >> 48U);
    copy.data_[56] = static_cast<std::uint8_t>(copy.bit_length_ >> 56U);
    copy.transform(copy.data_);
    std::array<std::uint8_t, 32> digest{};
    for (int i = 0; i < 8; ++i)
      for (int j = 0; j < 4; ++j)
        digest[static_cast<std::size_t>(i * 4 + j)] =
            static_cast<std::uint8_t>(copy.state_[static_cast<std::size_t>(i)] >>
                                      (24U - 8U * static_cast<std::uint32_t>(j)));
    return digest;
  }

  std::string hex_digest() const {
    static constexpr char kHex[] = "0123456789abcdef";
    const auto digest = final_bytes();
    std::string out;
    out.reserve(64);
    for (const std::uint8_t byte : digest) {
      out.push_back(kHex[byte >> 4U]);
      out.push_back(kHex[byte & 0x0fU]);
    }
    return out;
  }

 private:
  static std::uint32_t rotr(std::uint32_t value, std::uint32_t bits) {
    return (value >> bits) | (value << (32U - bits));
  }

  void transform(const std::uint8_t block[64]) {
    static constexpr std::uint32_t k[64] = {
        0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU,
        0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U, 0xd807aa98U, 0x12835b01U,
        0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U,
        0xc19bf174U, 0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
        0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU, 0x983e5152U,
        0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U,
        0x06ca6351U, 0x14292967U, 0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU,
        0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
        0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U,
        0xd6990624U, 0xf40e3585U, 0x106aa070U, 0x19a4c116U, 0x1e376c08U,
        0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU,
        0x682e6ff3U, 0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
        0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U};
    std::uint32_t m[64];
    for (int i = 0; i < 16; ++i)
      m[i] = (static_cast<std::uint32_t>(block[i * 4]) << 24U) |
             (static_cast<std::uint32_t>(block[i * 4 + 1]) << 16U) |
             (static_cast<std::uint32_t>(block[i * 4 + 2]) << 8U) |
             static_cast<std::uint32_t>(block[i * 4 + 3]);
    for (int i = 16; i < 64; ++i) {
      const std::uint32_t s0 = rotr(m[i - 15], 7U) ^ rotr(m[i - 15], 18U) ^
                                (m[i - 15] >> 3U);
      const std::uint32_t s1 = rotr(m[i - 2], 17U) ^ rotr(m[i - 2], 19U) ^
                                (m[i - 2] >> 10U);
      m[i] = m[i - 16] + s0 + m[i - 7] + s1;
    }
    std::uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
    std::uint32_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];
    for (int i = 0; i < 64; ++i) {
      const std::uint32_t s1 = rotr(e, 6U) ^ rotr(e, 11U) ^ rotr(e, 25U);
      const std::uint32_t ch = (e & f) ^ (~e & g);
      const std::uint32_t temp1 =
          h + s1 + ch + k[i] + m[i];
      const std::uint32_t s0 = rotr(a, 2U) ^ rotr(a, 13U) ^ rotr(a, 22U);
      const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      const std::uint32_t temp2 = s0 + maj;
      h = g;
      g = f;
      f = e;
      e = d + temp1;
      d = c;
      c = b;
      b = a;
      a = temp1 + temp2;
    }
    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
    state_[4] += e;
    state_[5] += f;
    state_[6] += g;
    state_[7] += h;
  }

  std::array<std::uint32_t, 8> state_{};
  std::uint64_t bit_length_ = 0;   // completed 64-byte blocks, in bits
  std::uint8_t data_[64] = {};
  std::uint32_t data_length_ = 0;  // bytes buffered in data_
};

// Incremental builder for the canonical formula serialization above:
// reset(declared_variables) once the header count is known, then
// add_clause() per clause in solve order. finish_hex() is const and may
// be called any number of times.
class FormulaIdBuilder {
 public:
  void reset(int declared_variables) {
    sha_.reset();
    seeded_ = true;
    sha_.update(std::string_view("SYNSAT-FORMULA-V1"));
    const std::uint8_t zero = 0;
    sha_.update(&zero, 1);
    put_u64(static_cast<std::uint64_t>(declared_variables));
  }

  void add_clause(const std::vector<int>& clause) {
    if (!seeded_) reset(0);
    put_u64(static_cast<std::uint64_t>(clause.size()));
    for (const int literal : clause) put_u32(static_cast<std::uint32_t>(literal));
  }

  bool seeded() const { return seeded_; }
  std::string finish_hex() const { return sha_.hex_digest(); }

 private:
  void put_u32(std::uint32_t value) {
    std::uint8_t bytes[4];
    for (int i = 0; i < 4; ++i)
      bytes[i] = static_cast<std::uint8_t>(value >> (8U * static_cast<std::uint32_t>(i)));
    sha_.update(bytes, sizeof(bytes));
  }

  void put_u64(std::uint64_t value) {
    std::uint8_t bytes[8];
    for (int i = 0; i < 8; ++i)
      bytes[i] = static_cast<std::uint8_t>(value >> (8U * static_cast<std::uint32_t>(i)));
    sha_.update(bytes, sizeof(bytes));
  }

  Sha256 sha_;
  bool seeded_ = false;
};

// One-shot id for a formula already materialized as clauses. Signature is
// deliberately the concrete vector type (synsat::CnfFormula is an alias
// for it) so this header stays free of solver headers.
inline std::string formula_id_hex(
    int declared_variables, const std::vector<std::vector<int>>& clauses) {
  FormulaIdBuilder builder;
  builder.reset(declared_variables);
  for (const auto& clause : clauses) builder.add_clause(clause);
  return builder.finish_hex();
}

}  // namespace synsat
