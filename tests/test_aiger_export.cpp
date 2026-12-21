#include "aiger_export.hpp"

#include <array>
#include <cstdio>
#include <fstream>
#include <functional>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace synsat;

namespace {

void require(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

// Independent ASCII-AIGER (.aag) reader/evaluator for this test. It works
// only from the emitted text (header, declared input/output literals and
// AND lines, per the AIGER spec: literal 0 is false, 1 is true, even
// literal 2*v is variable v and odd literal 2*v+1 is its negation) and
// shares no logic with the production writer.
struct ParsedAag {
  int max_variable = 0;
  int inputs = 0;
  int latches = 0;
  int outputs = 0;
  int ands = 0;
  std::vector<int> input_literals;
  std::vector<int> output_literals;
  std::vector<std::array<int, 3>> and_lines;  // lhs, rhs0, rhs1
  std::string first_line;
};

std::vector<std::string> non_empty_lines(const std::string& text) {
  std::vector<std::string> lines;
  std::istringstream stream(text);
  std::string line;
  while (std::getline(stream, line)) {
    if (!line.empty()) lines.push_back(line);
  }
  return lines;
}

int parse_single_int(const std::string& line, const char* what) {
  std::istringstream stream(line);
  int value = 0;
  std::string extra;
  require(static_cast<bool>(stream >> value) && !(stream >> extra), what);
  return value;
}

ParsedAag parse_aag(const std::string& text) {
  const std::vector<std::string> lines = non_empty_lines(text);
  require(lines.size() >= 2, "AAG text has no circuit lines");
  ParsedAag parsed;
  parsed.first_line = lines[0];
  {
    std::istringstream header(lines[0]);
    std::string tag;
    std::string extra;
    require(static_cast<bool>(header >> tag >> parsed.max_variable >> parsed.inputs >>
                              parsed.latches >> parsed.outputs >> parsed.ands) &&
                !(header >> extra),
            "malformed AAG header");
    require(tag == "aag", "AAG header tag is not 'aag'");
    require(parsed.max_variable >= 0 && parsed.inputs >= 0 && parsed.outputs == 1 &&
                parsed.ands >= 0,
            "AAG header counts are out of range");
    require(parsed.latches == 0, "AAG export must not emit latches");
  }
  std::size_t cursor = 1;
  auto take_line = [&]() -> const std::string& {
    require(cursor < lines.size(), "AAG text ended inside the circuit");
    return lines[cursor++];
  };
  for (int i = 0; i < parsed.inputs; ++i) {
    parsed.input_literals.push_back(parse_single_int(take_line(), "malformed AAG input"));
  }
  for (int i = 0; i < parsed.outputs; ++i) {
    parsed.output_literals.push_back(parse_single_int(take_line(), "malformed AAG output"));
  }
  for (int i = 0; i < parsed.ands; ++i) {
    std::istringstream stream(take_line());
    std::array<int, 3> line{};
    std::string extra;
    require(static_cast<bool>(stream >> line[0] >> line[1] >> line[2]) && !(stream >> extra),
            "malformed AAG AND line");
    require(line[0] > 1 && line[0] % 2 == 0, "AAG AND lhs must be a positive variable");
    parsed.and_lines.push_back(line);
  }
  // Optional symbol lines (i<index> name / o<index> name), then an optional
  // comment section introduced by a lone 'c'.
  for (; cursor < lines.size(); ++cursor) {
    const std::string& line = lines[cursor];
    if (line == "c") break;
    require(line.size() > 2 && (line[0] == 'i' || line[0] == 'o'),
            "unexpected line after the AND gates");
  }
  return parsed;
}

std::vector<std::uint8_t> evaluate_parsed_aag(const ParsedAag& parsed) {
  const int rows = 1 << parsed.inputs;
  std::vector<std::uint8_t> result(static_cast<std::size_t>(rows), 0);
  std::vector<int> value(static_cast<std::size_t>(parsed.max_variable) + 1, 0);
  std::vector<bool> defined(static_cast<std::size_t>(parsed.max_variable) + 1, false);
  auto literal_value = [&](int literal) {
    require(literal >= 0, "negative AAG literal");
    const int variable = literal / 2;
    require(variable <= parsed.max_variable && defined[static_cast<std::size_t>(variable)],
            "AAG literal reads an undefined variable");
    const int bit = value[static_cast<std::size_t>(variable)];
    return (literal % 2 == 0) ? bit : 1 - bit;
  };
  for (int row = 0; row < rows; ++row) {
    std::fill(value.begin(), value.end(), 0);
    std::fill(defined.begin(), defined.end(), false);
    defined[0] = true;  // variable 0 is the false constant (literal 1 is true)
    for (int i = 0; i < parsed.inputs; ++i) {
      const int literal = parsed.input_literals[static_cast<std::size_t>(i)];
      require(literal > 1 && literal % 2 == 0, "AAG input must be a positive variable");
      const int variable = literal / 2;
      value[static_cast<std::size_t>(variable)] = (row >> i) & 1;
      defined[static_cast<std::size_t>(variable)] = true;
    }
    for (const auto& line : parsed.and_lines) {
      const int variable = line[0] / 2;
      value[static_cast<std::size_t>(variable)] =
          literal_value(line[1]) & literal_value(line[2]);
      defined[static_cast<std::size_t>(variable)] = true;
    }
    result[static_cast<std::size_t>(row)] =
        static_cast<std::uint8_t>(literal_value(parsed.output_literals[0]));
  }
  return result;
}

void expect_rows(const std::string& text, const std::string& expected_bits,
                 const char* label) {
  const ParsedAag parsed = parse_aag(text);
  require(static_cast<int>(expected_bits.size()) ==
              (1 << parsed.inputs),
          label);
  const std::vector<std::uint8_t> rows = evaluate_parsed_aag(parsed);
  for (std::size_t row = 0; row < rows.size(); ++row) {
    if (rows[row] != static_cast<std::uint8_t>(expected_bits[row] - '0')) {
      throw std::runtime_error(std::string(label) + ": row " + std::to_string(row) +
                               " mismatch");
    }
  }
}

template <typename Fn>
void expect_invalid(Fn&& fn, const char* label) {
  bool thrown = false;
  try {
    fn();
  } catch (const std::invalid_argument&) {
    thrown = true;
  }
  require(thrown, label);
}

std::string expected_from_formula(int inputs, const std::function<int(int)>& fn) {
  std::string bits;
  for (int row = 0; row < (1 << inputs); ++row) bits.push_back(fn(row) ? '1' : '0');
  return bits;
}

} // namespace

int main() {
  try {
    // Tiny hand-built AND, plus its exact header.
    {
      const std::string text = format_aiger_aag(2, {{8, 0, 1}}, 2, false);
      require(parse_aag(text).first_line == "aag 3 2 0 1 1", "AND header mismatch");
      expect_rows(text, "0001", "AND gate");
      expect_rows(format_aiger_aag(2, {{8, 0, 1}}, 2, true), "1110",
                  "AND with inverted output");
    }

    // Every two-input truth table as a single internal gate (covers the
    // constants 0/15, the copies/negations 3/5/10/12, all one-AND forms and
    // the three-AND XOR/XNOR expansions), each plain and inverted.
    for (int tt = 0; tt <= 15; ++tt) {
      const std::string expected =
          expected_from_formula(2, [tt](int row) {
            const int a = row & 1;
            const int b = (row >> 1) & 1;
            return (tt >> (a | (b << 1))) & 1;
          });
      std::string flipped = expected;
      for (char& bit : flipped) bit = bit == '0' ? '1' : '0';
      expect_rows(format_aiger_aag(2, {{tt, 0, 1}}, 2, false), expected,
                  "single-gate truth table");
      expect_rows(format_aiger_aag(2, {{tt, 0, 1}}, 2, true), flipped,
                  "single-gate truth table, inverted output");
    }

    // XOR/XNOR specifically: three ANDs, and the familiar row patterns.
    require(parse_aag(format_aiger_aag(2, {{6, 0, 1}}, 2, false)).ands == 3,
            "XOR must expand to three ANDs");
    expect_rows(format_aiger_aag(2, {{6, 0, 1}}, 2, false), "0110", "XOR gate");
    expect_rows(format_aiger_aag(2, {{9, 0, 1}}, 2, false), "1001", "XNOR gate");

    // Bare inputs and inverted bare inputs as outputs (no gates).
    expect_rows(format_aiger_aag(2, {}, 0, false), "0101", "input 0 output");
    expect_rows(format_aiger_aag(2, {}, 0, true), "1010", "inverted input 0 output");
    expect_rows(format_aiger_aag(2, {}, 1, false), "0011", "input 1 output");

    // Constants manufactured by gates, then consumed downstream:
    // AND(true, a) == a and OR(false, b) == b.
    expect_rows(format_aiger_aag(2, {{15, 0, 1}, {8, 2, 0}}, 3, false), "0101",
                "true gate consumed by AND");
    expect_rows(format_aiger_aag(2, {{0, 0, 1}, {14, 2, 1}}, 3, false), "0011",
                "false gate consumed by OR");

    // A three-input hand-built circuit: (x0 & x1) | x2.
    {
      const std::string expected = expected_from_formula(3, [](int row) {
        return ((row & 1) & ((row >> 1) & 1)) | ((row >> 2) & 1);
      });
      const std::string text = format_aiger_aag(3, {{8, 0, 1}, {14, 3, 2}}, 4, false);
      const ParsedAag parsed = parse_aag(text);
      require(parsed.first_line == "aag 5 3 0 1 2", "three-input header mismatch");
      expect_rows(text, expected, "three-input (x0&x1)|x2");
    }

    // A dead gate (outside the output cone) is still emitted, keeping the
    // AND variable numbering contiguous.
    {
      const std::string text = format_aiger_aag(2, {{8, 0, 1}, {2, 0, 1}}, 2, false);
      require(parse_aag(text).ands == 2, "dead gate must still be emitted");
      expect_rows(text, "0001", "circuit with a dead gate");
    }

    // Constant-output form (the output_is_constant witness shape).
    {
      const std::string zero = format_aiger_aag_constant(2, 0);
      require(parse_aag(zero).first_line == "aag 2 2 0 1 0", "false-constant header");
      expect_rows(zero, "0000", "false constant output");
      expect_rows(format_aiger_aag_constant(2, 1), "1111", "true constant output");
      require(parse_aag(format_aiger_aag_constant(0, 1)).first_line == "aag 0 0 0 1 0",
              "zero-input constant header");
      expect_rows(format_aiger_aag_constant(0, 1), "1", "zero-input true constant");
      expect_rows(format_aiger_aag_constant(0, 0), "0", "zero-input false constant");
    }

    // Malformed internal circuits are rejected.
    expect_invalid([] { format_aiger_aag(2, {{16, 0, 1}}, 2, false); },
                   "truth table 16 accepted");
    expect_invalid([] { format_aiger_aag(2, {{-1, 0, 1}}, 2, false); },
                   "negative truth table accepted");
    expect_invalid([] { format_aiger_aag(2, {{8, 2, 1}}, 2, false); },
                   "self-fanin gate accepted");
    expect_invalid([] { format_aiger_aag(2, {{8, 0, 3}}, 3, false); },
                   "forward-fanin gate accepted");
    expect_invalid([] { format_aiger_aag(2, {{8, -1, 1}}, 2, false); },
                   "negative fanin accepted");
    expect_invalid([] { format_aiger_aag(2, {{8, 0, 1}}, 3, false); },
                   "output node past the last gate accepted");
    expect_invalid([] { format_aiger_aag(2, {}, -1, false); },
                   "negative output node accepted by the gated form");
    expect_invalid([] { format_aiger_aag(-1, {}, 0, false); },
                   "negative input count accepted");
    expect_invalid([] { format_aiger_aag_constant(2, 2); },
                   "constant value 2 accepted");

    // File writer: exact text round-trips, and an unwritable path fails.
    {
      const std::string path = "test_aiger_export_roundtrip.aag";
      const std::string text = format_aiger_aag(2, {{8, 0, 1}}, 2, false);
      write_aiger_aag(path, text);
      std::ifstream input(path);
      std::stringstream buffer;
      buffer << input.rdbuf();
      require(buffer.str() == text, "written AAG file differs from the formatted text");
      input.close();  // Windows cannot unlink a still-open file.
      require(std::remove(path.c_str()) == 0, "written AAG file could not be removed");
      bool thrown = false;
      try {
        write_aiger_aag("synsat_no_such_directory/test.aag", text);
      } catch (const std::runtime_error&) {
        thrown = true;
      }
      require(thrown, "AAG write to a missing directory must fail");
    }
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
