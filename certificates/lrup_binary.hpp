#pragma once

#include "lrup_proof.hpp"

#include <iosfwd>
#include <vector>

namespace synsat {

// Convert SynSat's ASCII LRUP trace to the binary LRUP encoding consumed by
// lrat_isa. The conversion is streaming and preserves every proof ID, literal,
// propagation hint, deletion, and terminator.
void convert_lrup_to_binary(std::istream& input, std::ostream& output);

// Serialize solver proof steps directly to binary LRUP, without creating an
// intermediate ASCII trace.
void write_lrup_binary_steps(std::ostream& output, std::size_t input_clauses,
                             const std::vector<LrupStep>& steps);
void write_lrup_binary_steps(std::ostream& output, std::size_t input_clauses,
                             const LrupLog& steps);

}  // namespace synsat
