/* cf_dimacs.h - streaming DIMACS reader, read_dimacs semantics
 * (cdcl/main.cpp:418-501) over FILE*. Callbacks: on_header(declared)
 * once at the p cnf header; on_clause(raw clause literals as parsed)
 * per completed clause. Returns true iff parse succeeds. */
#ifndef CFULL_CF_DIMACS_H
#define CFULL_CF_DIMACS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef struct CfDimacsCallbacks {
  void* ctx;
  bool (*on_header)(void* ctx, int32_t declared_variables);
  bool (*on_clause)(void* ctx, const int32_t* clause, size_t n);
} CfDimacsCallbacks;

bool cf_read_dimacs(FILE* input, int32_t* declared_out,
                    const CfDimacsCallbacks* cb);

#endif /* CFULL_CF_DIMACS_H */
