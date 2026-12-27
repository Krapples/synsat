/* cf_sha256.h - FIPS 180-4 SHA256 + formula-id builder, transliterated
 * from cdcl/formula_id.hpp (canonical serialization documented there). */
#ifndef CFULL_CF_SHA256_H
#define CFULL_CF_SHA256_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
  uint32_t state[8];
  uint64_t bit_length;
  uint8_t data[64];
  uint32_t data_length;
} CfSha256;

void cf_sha256_reset(CfSha256* s);
void cf_sha256_update(CfSha256* s, const uint8_t* data, size_t length);
void cf_sha256_final_hex(const CfSha256* s, char out_hex[65]);

typedef struct {
  CfSha256 sha;
  bool seeded;
} CfFormulaIdBuilder;

void cf_formula_id_reset(CfFormulaIdBuilder* b, int32_t declared_variables);
void cf_formula_id_add_clause(CfFormulaIdBuilder* b, const int32_t* clause, size_t n);
void cf_formula_id_finish_hex(const CfFormulaIdBuilder* b, char out_hex[65]);

#endif /* CFULL_CF_SHA256_H */
