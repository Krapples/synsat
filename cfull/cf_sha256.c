/* cf_sha256.c - transliteration of cdcl/formula_id.hpp Sha256. */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include "cf_sha256.h"

#include <string.h>

static uint32_t cf_rotr(uint32_t v, uint32_t bits) { return (v >> bits) | (v << (32U - bits)); }

void cf_sha256_reset(CfSha256* s) {
  static const uint32_t init[8] = {0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
                                   0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};
  memcpy(s->state, init, sizeof(init));
  s->bit_length = 0;
  s->data_length = 0;
}

static void cf_sha256_transform(CfSha256* s, const uint8_t block[64]) {
  static const uint32_t kk[64] = {
      0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
      0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
      0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
      0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
      0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
      0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
      0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
      0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U};
  uint32_t m[64];
  for (int i = 0; i < 16; i++)
    m[i] = ((uint32_t)block[i * 4] << 24U) | ((uint32_t)block[i * 4 + 1] << 16U) |
           ((uint32_t)block[i * 4 + 2] << 8U) | (uint32_t)block[i * 4 + 3];
  for (int i = 16; i < 64; i++) {
    uint32_t s0 = cf_rotr(m[i - 15], 7U) ^ cf_rotr(m[i - 15], 18U) ^ (m[i - 15] >> 3U);
    uint32_t s1 = cf_rotr(m[i - 2], 17U) ^ cf_rotr(m[i - 2], 19U) ^ (m[i - 2] >> 10U);
    m[i] = m[i - 16] + s0 + m[i - 7] + s1;
  }
  uint32_t a = s->state[0], b = s->state[1], c = s->state[2], d = s->state[3];
  uint32_t e = s->state[4], f = s->state[5], g = s->state[6], h = s->state[7];
  for (int i = 0; i < 64; i++) {
    uint32_t s1 = cf_rotr(e, 6U) ^ cf_rotr(e, 11U) ^ cf_rotr(e, 25U);
    uint32_t ch = (e & f) ^ (~e & g);
    uint32_t temp1 = h + s1 + ch + kk[i] + m[i];
    uint32_t s0 = cf_rotr(a, 2U) ^ cf_rotr(a, 13U) ^ cf_rotr(a, 22U);
    uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    uint32_t temp2 = s0 + maj;
    h = g; g = f; f = e; e = d + temp1; d = c; c = b; b = a; a = temp1 + temp2;
  }
  s->state[0] += a; s->state[1] += b; s->state[2] += c; s->state[3] += d;
  s->state[4] += e; s->state[5] += f; s->state[6] += g; s->state[7] += h;
}

void cf_sha256_update(CfSha256* s, const uint8_t* data, size_t length) {
  while (length > 0) {
    if (s->data_length == 0 && length >= 64) {
      cf_sha256_transform(s, data);
      s->bit_length += 512;
      data += 64;
      length -= 64;
      continue;
    }
    size_t take = 64 - s->data_length;
    if (take > length) take = length;
    memcpy(s->data + s->data_length, data, take);
    s->data_length += (uint32_t)take;
    data += take;
    length -= take;
    if (s->data_length == 64) {
      cf_sha256_transform(s, s->data);
      s->bit_length += 512;
      s->data_length = 0;
    }
  }
}

void cf_sha256_final_hex(const CfSha256* s_in, char out_hex[65]) {
  CfSha256 copy = *s_in;
  uint32_t index = copy.data_length;
  if (copy.data_length < 56) {
    copy.data[index++] = 0x80U;
  } else {
    copy.data[index++] = 0x80U;
    while (index < 64) copy.data[index++] = 0x00U;
    cf_sha256_transform(&copy, copy.data);
    memset(copy.data, 0, 56);
    index = 0;
  }
  while (index < 56) copy.data[index++] = 0x00U;
  copy.bit_length += (uint64_t)copy.data_length * 8U;
  copy.data[63] = (uint8_t)copy.bit_length;
  copy.data[62] = (uint8_t)(copy.bit_length >> 8U);
  copy.data[61] = (uint8_t)(copy.bit_length >> 16U);
  copy.data[60] = (uint8_t)(copy.bit_length >> 24U);
  copy.data[59] = (uint8_t)(copy.bit_length >> 32U);
  copy.data[58] = (uint8_t)(copy.bit_length >> 40U);
  copy.data[57] = (uint8_t)(copy.bit_length >> 48U);
  copy.data[56] = (uint8_t)(copy.bit_length >> 56U);
  cf_sha256_transform(&copy, copy.data);
  static const char hexd[] = "0123456789abcdef";
  for (int i = 0; i < 8; i++)
    for (int j = 0; j < 4; j++) {
      uint8_t byte = (uint8_t)(copy.state[i] >> (24U - 8U * (uint32_t)j));
      out_hex[2 * (i * 4 + j)] = hexd[byte >> 4U];
      out_hex[2 * (i * 4 + j) + 1] = hexd[byte & 0x0fU];
    }
  out_hex[64] = '\0';
}

static void cf_put_u32(CfSha256* s, uint32_t v) {
  uint8_t bytes[4];
  for (int i = 0; i < 4; i++) bytes[i] = (uint8_t)(v >> (8U * (uint32_t)i));
  cf_sha256_update(s, bytes, sizeof(bytes));
}
static void cf_put_u64(CfSha256* s, uint64_t v) {
  uint8_t bytes[8];
  for (int i = 0; i < 8; i++) bytes[i] = (uint8_t)(v >> (8U * (uint32_t)i));
  cf_sha256_update(s, bytes, sizeof(bytes));
}

void cf_formula_id_reset(CfFormulaIdBuilder* b, int32_t declared_variables) {
  static const char magic[] = "SYNSAT-FORMULA-V1";
  cf_sha256_reset(&b->sha);
  b->seeded = true;
  cf_sha256_update(&b->sha, (const uint8_t*)magic, sizeof(magic) - 1);
  uint8_t zero = 0;
  cf_sha256_update(&b->sha, &zero, 1);
  cf_put_u64(&b->sha, (uint64_t)(int64_t)declared_variables);
}

void cf_formula_id_add_clause(CfFormulaIdBuilder* b, const int32_t* clause, size_t n) {
  if (!b->seeded) cf_formula_id_reset(b, 0);
  cf_put_u64(&b->sha, (uint64_t)n);
  for (size_t i = 0; i < n; i++) cf_put_u32(&b->sha, (uint32_t)clause[i]);
}

void cf_formula_id_finish_hex(const CfFormulaIdBuilder* b, char out_hex[65]) {
  cf_sha256_final_hex(&b->sha, out_hex);
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

