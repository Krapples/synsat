#include "lrup_binary.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

int main(int argc, char** argv) {
  if (argc != 3) {
    std::cerr << "usage: synsat_lrup_binary INPUT_ASCII_LRUP OUTPUT_BINARY_LRUP\n";
    return 2;
  }
  if (std::string(argv[1]) == argv[2]) {
    std::cerr << "input and output paths must differ\n";
    return 2;
  }
  try {
    std::ifstream input(argv[1], std::ios::binary);
    if (!input) throw std::runtime_error("cannot open ASCII LRUP input");
    // Compare file identities, not strings: a symlink, hardlink or case
    // variant of the input must not be truncated before it is read.
    std::error_code ignored;
    if (std::filesystem::exists(argv[2], ignored) &&
        std::filesystem::equivalent(argv[1], argv[2], ignored)) {
      std::cerr << "input and output paths must differ\n";
      return 2;
    }
    std::ofstream output(argv[2], std::ios::binary | std::ios::trunc);
    if (!output) throw std::runtime_error("cannot open binary LRUP output");
    synsat::convert_lrup_to_binary(input, output);
    output.close();
    if (!output) throw std::runtime_error("failed closing binary LRUP output");
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "error: " << error.what() << '\n';
    return 1;
  }
}
