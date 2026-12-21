// synsat_drup_check [--forward|--backward] CNF DRUP: checks that DRUP refutes
// CNF. The default is the forward RUP check of every lemma; --backward checks
// only the lemmas the refutation uses (see check_drup_backward).
// Prints one JSON line; exit status 0 only for a checked refutation.
#include "drup_check.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {

std::string json_escape(const std::string& text) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(text.size() + 8);
  for (const unsigned char ch : text) {
    switch (ch) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (ch < 0x20) {
          out += "\\u00";
          out.push_back(kHex[ch >> 4]);
          out.push_back(kHex[ch & 0x0f]);
        } else {
          out.push_back(static_cast<char>(ch));
        }
    }
  }
  return out;
}

// JSON number for an observational phi fraction: NaN (undefined) is null.
std::string json_fraction(double value) {
  if (!std::isfinite(value)) return "null";
  char buffer[32];
  std::snprintf(buffer, sizeof(buffer), "%.17g", value);
  return buffer;
}

}  // namespace

int main(int argc, char** argv) {
  bool backward = false;
  int first = 1;
  if (argc == 4 && std::string(argv[1]) == "--backward") {
    backward = true;
    first = 2;
  } else if (argc == 4 && std::string(argv[1]) == "--forward") {
    first = 2;
  }
  if (argc - first != 2) {
    std::cerr << "usage: synsat_drup_check [--forward|--backward] CNF DRUP\n";
    return 2;
  }
  try {
    const auto begin = std::chrono::steady_clock::now();
    std::ifstream cnf_input(argv[first], std::ios::binary);
    std::ifstream proof_input(argv[first + 1], std::ios::binary);
    if (!cnf_input || !proof_input) throw std::runtime_error("cannot open CNF or proof");
    const auto cnf = synsat::read_dimacs(cnf_input);
    const auto result = backward ? synsat::check_drup_backward(cnf, proof_input)
                                 : synsat::check_drup(cnf, proof_input);
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
    std::cout << "{\"ok\":" << (result.ok ? "true" : "false")
              << ",\"refuted\":" << (result.refuted ? "true" : "false")
              << ",\"clauses\":" << cnf.size() << ",\"lemmas\":" << result.lemmas
              << ",\"deletions\":" << result.deletions
              << ",\"failed_lemma\":" << result.failed_lemma
              << ",\"checked_lemmas\":" << result.checked_lemmas
              << ",\"rat_steps\":" << result.rat_steps
              << ",\"phi_lemmas_total\":" << result.phi_lemmas_total
              << ",\"lemmas_kept\":" << result.lemmas_kept
              << ",\"sum_lits_total\":" << result.sum_lits_total
              << ",\"sum_lits_kept\":" << result.sum_lits_kept
              << ",\"sum_bytes_total\":" << result.sum_bytes_total
              << ",\"sum_bytes_kept\":" << result.sum_bytes_kept
              << ",\"sum_work_total\":" << result.sum_work_total
              << ",\"sum_work_kept\":" << result.sum_work_kept
              << ",\"backward_check_work\":" << result.backward_check_work
              << ",\"phi_undefined\":" << result.phi_undefined
              << ",\"phi_P\":" << json_fraction(result.phi_P)
              << ",\"phi_S\":" << json_fraction(result.phi_S)
              << ",\"phi_c\":" << json_fraction(result.phi_c)
              << ",\"mode\":\"" << (backward ? "backward" : "forward") << "\""
              << ",\"seconds\":" << seconds
              << ",\"message\":\"" << json_escape(result.message) << "\"}\n";
    return result.ok && result.refuted ? 0 : 1;
  } catch (const std::exception& error) {
    std::cerr << "error: " << error.what() << '\n';
    return 2;
  }
}
