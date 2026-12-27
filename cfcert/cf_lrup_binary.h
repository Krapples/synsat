/* cf_lrup_binary.h - ASCII->binary LRUP converter and step writers
 * (C port of certificates/lrup_binary.{hpp,cpp}). Binary encoding:
 * per step 'a' <lits varint...> 0 <hints varint...> 0, deletion
 * 'd' <refs varint...> 0 in the converter; integers are LEB128 of
 * 2*v (v>=0) or 2*(-v)+1... precisely 2*(-(v+1))+3 for v<0, matching
 * encode_integer in lrup_binary.cpp. Error strings mirror the C++
 * exception messages (with 1-based line numbers where it sets them). */
#ifndef CFCERT_CF_LRUP_BINARY_H
#define CFCERT_CF_LRUP_BINARY_H

#include "cf_lrup.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

/* Streaming converter. On failure returns false and writes the C++
 * exception message into err (when err != NULL). Partial output may
 * already have been written, exactly as with the C++ stream version. */
bool cf_convert_lrup_to_binary(FILE* input, FILE* output, char* err, size_t err_cap);

/* Serialize in-memory steps (relative references) like
 * write_lrup_binary_steps / write_lrup_steps in C++. */
bool cf_write_lrup_binary_steps(FILE* output, uint64_t input_clauses,
                                const CfLrupStep* steps, size_t n_steps, char* err,
                                size_t err_cap);
bool cf_write_lrup_steps(FILE* output, uint64_t input_clauses, const CfLrupStep* steps,
                         size_t n_steps, char* err, size_t err_cap);

#endif /* CFCERT_CF_LRUP_BINARY_H */
