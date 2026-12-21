#include "aiger_export.hpp"

#include <fstream>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>

namespace synsat {
namespace {

// Per-internal-node AAG literal for one emitted AND, or a flag when the
// gate needs the three-AND XOR/XNOR expansion instead.
struct AndLine {
  int lhs = 0;
  int rhs0 = 0;
  int rhs1 = 0;
};

int negate_literal(int literal) { return literal ^ 1; }

std::string render_aag(int n, const std::vector<AndLine>& ands, int output_literal) {
  std::ostringstream out;
  const int variables = n + static_cast<int>(ands.size());
  out << "aag " << variables << ' ' << n << " 0 1 " << ands.size() << '\n';
  for (int input = 0; input < n; ++input) out << 2 * (input + 1) << '\n';
  out << output_literal << '\n';
  for (const AndLine& line : ands) {
    out << line.lhs << ' ' << line.rhs0 << ' ' << line.rhs1 << '\n';
  }
  for (int input = 0; input < n; ++input) {
    out << 'i' << input << " in" << input << '\n';
  }
  out << "o0 out\n";
  out << "c\n";
  out << "synsat_aiger_export\n";
  return out.str();
}

} // namespace

std::string format_aiger_aag(int n, const std::vector<AigGate>& gates,
                             int output_node, bool output_inverted) {
  if (n < 0) throw std::invalid_argument("AAG export: input count must be nonnegative");
  // Literal (not variable) representing each internal node so far: inputs
  // are positive literals 2,4,...; gate nodes are filled in below. A gate
  // whose value is the complement of an emitted AND is stored negated, so
  // consumers only ever flip the low bit.
  std::vector<int> node_literal;
  node_literal.reserve(static_cast<std::size_t>(n) + gates.size());
  for (int input = 0; input < n; ++input) node_literal.push_back(2 * (input + 1));

  std::vector<AndLine> ands;
  auto emit_and = [&](int rhs0, int rhs1) {
    const int variable = n + static_cast<int>(ands.size()) + 1;
    const int lhs = 2 * variable;
    ands.push_back({lhs, rhs0, rhs1});
    return lhs;
  };

  for (std::size_t index = 0; index < gates.size(); ++index) {
    const AigGate& gate = gates[index];
    const int node = n + static_cast<int>(index);
    if (gate.truth_table < 0 || gate.truth_table > 15 ||
        gate.fanin0 < 0 || gate.fanin1 < 0 || gate.fanin0 >= node || gate.fanin1 >= node) {
      throw std::invalid_argument("AAG export: malformed AIG gate");
    }
    const int a = node_literal[static_cast<std::size_t>(gate.fanin0)];
    const int b = node_literal[static_cast<std::size_t>(gate.fanin1)];
    const int not_a = negate_literal(a);
    const int not_b = negate_literal(b);
    int literal = 0;
    switch (gate.truth_table) {
      case 0: literal = 0; break;                        // false
      case 15: literal = 1; break;                       // true
      case 10: literal = a; break;                       // a
      case 5: literal = not_a; break;                    // ~a
      case 12: literal = b; break;                       // b
      case 3: literal = not_b; break;                    // ~b
      case 8: literal = emit_and(a, b); break;           // a & b
      case 2: literal = emit_and(a, not_b); break;       // a & ~b
      case 4: literal = emit_and(not_a, b); break;       // ~a & b
      case 1: literal = emit_and(not_a, not_b); break;   // ~(a | b)
      case 7: literal = negate_literal(emit_and(a, b)); break;          // ~(a & b)
      case 13: literal = negate_literal(emit_and(a, not_b)); break;     // ~a | b
      case 11: literal = negate_literal(emit_and(not_a, b)); break;     // a | ~b
      case 14: literal = negate_literal(emit_and(not_a, not_b)); break; // a | b
      case 6:
      case 9: {
        // (a & ~b) XOR (~a & b) is ~(~(a&~b) & ~(~a&b)): three ANDs.
        // Truth table 9 (XNOR) is the complement of that result.
        const int left = emit_and(a, not_b);
        const int right = emit_and(not_a, b);
        const int either = emit_and(negate_literal(left), negate_literal(right));
        literal = gate.truth_table == 6 ? negate_literal(either) : either;
        break;
      }
      default: throw std::invalid_argument("AAG export: malformed AIG gate");
    }
    node_literal.push_back(literal);
  }

  const int nodes = n + static_cast<int>(gates.size());
  if (output_node < 0 || output_node >= nodes) {
    throw std::invalid_argument("AAG export: output node is outside the circuit");
  }
  int output_literal = node_literal[static_cast<std::size_t>(output_node)];
  if (output_inverted) output_literal = negate_literal(output_literal);
  return render_aag(n, ands, output_literal);
}

std::string format_aiger_aag_constant(int n, int constant_value) {
  if (n < 0) throw std::invalid_argument("AAG export: input count must be nonnegative");
  if (constant_value != 0 && constant_value != 1) {
    throw std::invalid_argument("AAG export: constant value must be 0 or 1");
  }
  return render_aag(n, {}, constant_value);
}

void write_aiger_aag(const std::string& path, const std::string& text) {
  std::ofstream output(path);
  if (!output) throw std::runtime_error("cannot open AAG output: " + path);
  output << text;
  output.close();
  if (!output) throw std::runtime_error("cannot finish AAG output: " + path);
}

} // namespace synsat
