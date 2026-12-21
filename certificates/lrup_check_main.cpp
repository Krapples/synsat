#include "drup_check.hpp"
#include "lrup_check.hpp"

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

// JSON number for an observational phi/lambda value: NaN (undefined) is null.
std::string json_fraction(double value) {
  if (!std::isfinite(value)) return "null";
  char buffer[32];
  std::snprintf(buffer, sizeof(buffer), "%.17g", value);
  return buffer;
}

}  // namespace

int main(int argc, char** argv) {
  const bool binary = argc == 4 && std::string(argv[1]) == "--binary";
  const int offset = binary ? 1 : 0;
  if ((!binary && argc != 3) || (binary && argc != 4)) {
    std::cerr << "usage: synsat_lrup_check [--binary] CNF LRAT\n";
    return 2;
  }
  try {
    const auto begin = std::chrono::steady_clock::now();
    std::ifstream cnf_input(argv[1 + offset], std::ios::binary);
    std::ifstream proof_input(argv[2 + offset], std::ios::binary);
    if (!cnf_input || !proof_input) throw std::runtime_error("cannot open CNF or proof");
    const auto cnf = synsat::read_dimacs(cnf_input);
    const auto check = binary ? synsat::check_lrup_binary(cnf, proof_input)
                              : synsat::check_lrup(cnf, proof_input);
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
    std::cout << "{\"ok\":" << (check.ok ? "true" : "false")
              << ",\"refuted\":" << (check.refuted ? "true" : "false")
              << ",\"clauses\":" << cnf.size()
              << ",\"lemmas\":" << check.lemmas << ",\"deletions\":" << check.deletions
              << ",\"failed_line\":" << check.failed_line
              << ",\"phi_lemmas_total\":" << check.phi_lemmas_total
              << ",\"lemmas_kept\":" << check.lemmas_kept
              << ",\"sum_lits_total\":" << check.sum_lits_total
              << ",\"sum_lits_kept\":" << check.sum_lits_kept
              << ",\"sum_bytes_total\":" << check.sum_bytes_total
              << ",\"sum_bytes_kept\":" << check.sum_bytes_kept
              << ",\"sum_work_total\":" << check.sum_work_total
              << ",\"sum_work_kept\":" << check.sum_work_kept
              << ",\"encoded_proof_words\":" << check.encoded_proof_words
              << ",\"phi_undefined\":" << check.phi_undefined
              << ",\"phi_P\":" << json_fraction(check.phi_P)
              << ",\"phi_S\":" << json_fraction(check.phi_S)
              << ",\"phi_c\":" << json_fraction(check.phi_c)
              << ",\"lambda_expansion\":" << json_fraction(check.lambda_expansion)
              << ",\"cap_exceeded\":" << (check.cap_exceeded ? "true" : "false")
              << ",\"cap_name\":\"" << json_escape(check.cap_name) << "\""
              << ",\"seconds\":" << seconds
              << ",\"message\":\"" << json_escape(check.message) << "\"}\n";
    return check.ok && check.refuted ? 0 : 1;
  } catch (const std::exception& error) {
    std::cerr << "error: " << error.what() << '\n';
    return 2;
  }
}
