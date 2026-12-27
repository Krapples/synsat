/* cs_aiger.h - ASCII AIGER (.aag) export, C port of synthesis/aiger_export.*.
 *
 * Internal numbering: inputs are nodes 0..n-1, gate i drives node n+i, and
 * a gate's truth_table bit (a | (b<<1)) is its output for fanin values a
 * (fanin0) and b (fanin1). The output is node output_node, complemented
 * when output_inverted is set.
 *
 * Return codes: 0 = success (*out_text is a malloc'd NUL-terminated string
 * the caller frees), 1 = malformed circuit (the C++ std::invalid_argument
 * cases), 2 = allocation failure.
 */
#ifndef CS_AIGER_H
#define CS_AIGER_H

#include "cs_synth.h"

int cs_format_aiger_aag(int n, const CsGate *gates, size_t gate_count,
                        int output_node, int output_inverted, char **out_text);
int cs_format_aiger_aag_constant(int n, int constant_value, char **out_text);

/* Write text to path in binary mode ("wb"). The C++ writer uses text mode,
 * so on Windows its bytes CRLF-translate; parsed-line equality is the
 * parity gate and this port intentionally writes LF bytes.
 * Returns 0 on success, 1 on an invalid/empty path, 2 on IO failure. */
int cs_write_aiger_aag(const char *path, const char *text);

#endif
