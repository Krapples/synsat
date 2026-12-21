#include "lrup_binary.hpp"
#include "lrup_check.hpp"

#include <iostream>
#include <sstream>
#include <string>
#include <vector>

int main() {
  const std::string ascii =
      "c comment\n"
      "11 1 -2 0 5 0\n"
      "12 d 5 11 0\n"
      "13 0 11 12 0\n"
      "128 -64 0 255 0\n";
  const std::string expected{
      'a', 22, 2, 5, 0, 10, 0,
      'd', 10, 22, 0,
      'a', 26, 0, 22, 24, 0,
      'a', static_cast<char>(128), 2, static_cast<char>(129), 1, 0,
      static_cast<char>(254), 3, 0};

  std::istringstream input(ascii);
  std::ostringstream output;
  synsat::convert_lrup_to_binary(input, output);
  if (output.str() != expected) {
    std::cerr << "binary LRUP encoding differs from expected bytes\n";
    return 1;
  }

  for (const std::string malformed : {"1 0 2\n", "1 d 2\n", "1 x 0 0\n"}) {
    try {
      std::istringstream bad_input(malformed);
      std::ostringstream bad_output;
      synsat::convert_lrup_to_binary(bad_input, bad_output);
      std::cerr << "malformed LRUP input was accepted: " << malformed;
      return 1;
    } catch (const std::runtime_error&) {
    }
  }

  const std::vector<std::vector<int>> cnf{{1}, {-1}};
  const std::vector<synsat::LrupStep> steps{
      {{1}, {1}, 0},
      {{}, {}, -1},
      {{}, {1, 2}, 0}};
  std::ostringstream direct;
  synsat::write_lrup_binary_steps(direct, cnf.size(), steps);
  std::ostringstream ascii_steps;
  synsat::write_lrup_steps(ascii_steps, cnf.size(), steps);
  std::istringstream converted_input(ascii_steps.str());
  std::ostringstream converted;
  synsat::convert_lrup_to_binary(converted_input, converted);
  if (direct.str() != converted.str()) {
    std::cerr << "direct binary LRUP writer differs from ASCII conversion\n";
    return 1;
  }
  std::istringstream valid_binary(direct.str());
  const auto valid_check = synsat::check_lrup_binary(cnf, valid_binary);
  if (!valid_check.ok || !valid_check.refuted || valid_check.deletions != 1) {
    std::cerr << "valid binary LRUP refutation rejected: " << valid_check.message << '\n';
    return 1;
  }

  std::istringstream bad_ascii("3 1 0 99 0\n");
  std::ostringstream bad_binary_text;
  synsat::convert_lrup_to_binary(bad_ascii, bad_binary_text);
  std::istringstream corrupted_binary(bad_binary_text.str());
  const auto bad_check = synsat::check_lrup_binary(cnf, corrupted_binary);
  if (bad_check.ok || bad_check.message != "hint refers to a missing clause") {
    std::cerr << "binary LRUP checker accepted a corrupted propagation hint\n";
    return 1;
  }

  std::istringstream truncated_binary(std::string("a\x80", 2));
  if (synsat::check_lrup_binary(cnf, truncated_binary).ok) {
    std::cerr << "binary LRUP checker accepted a truncated varint\n";
    return 1;
  }
  return 0;
}
