#pragma once

#include "synthesis.hpp"

#include <string>
#include <vector>

namespace synsat {

// Format a single-output internal AIG witness as an ASCII AIGER (.aag)
// circuit and return the complete file text.
//
// Internal numbering (see synthesis.hpp / examples/synthesis_bundle):
// inputs are nodes 0..n-1, gate i (0-based) drives node n+i, and a gate's
// truth_table bit (a | (b<<1)) is its output for fanin values a (fanin0)
// and b (fanin1). The output is node `output_node`, complemented when
// `output_inverted` is set.
//
// AAG numbering: literal 0 is false, 1 is true, variable v (v >= 1) is the
// positive literal 2*v and its negation is 2*v+1. Inputs are variables
// 1..n in order; emitted AND gates take the following variables in order.
// A gate that is a copy/negation of a fanin or a constant emits no AND;
// XOR/XNOR gates (truth tables 6 and 9) expand to three ANDs. Every other
// two-input truth table is one AND of literals, optionally complemented
// at its uses. Gates outside the output cone are still emitted, so the
// AND variable numbering stays contiguous.
//
// Throws std::invalid_argument for a malformed gate (truth table outside
// 0..15, a fanin that is not an earlier node) or an output node outside
// the circuit. Use format_aiger_aag_constant() for constant outputs
// (AigMinimumResult::output_is_constant), which carry output_node == -1.
std::string format_aiger_aag(int n, const std::vector<AigGate>& gates,
                             int output_node, bool output_inverted);

// Format a constant-output circuit (no gates): header `aag n n 0 1 0`,
// inputs 2,4,...,2n, and the single output literal 0 (false) or 1 (true).
// `constant_value` must be 0 or 1.
std::string format_aiger_aag_constant(int n, int constant_value);

// Write `text` (as produced by the format_* functions) to `path` in text
// mode. Throws std::runtime_error if the file cannot be opened or fully
// written, matching the CLI's other artifact writers.
void write_aiger_aag(const std::string& path, const std::string& text);

} // namespace synsat
