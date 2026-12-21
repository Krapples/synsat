#include "cube_certificate.hpp"
#include "drup_check.hpp"

#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

int main(int argc, char** argv) {
  const bool bind_cnf = argc == 4 && std::string_view(argv[1]) == "--cnf";
  if (argc != 2 && !bind_cnf) {
    std::cerr << "usage: cube_certificate [--cnf DIMACS.cnf] CUBE_LRUP_FILE\n";
    return 2;
  }
  try {
    std::ifstream proof(argv[bind_cnf ? 3 : 1], std::ios::binary);
    if (!proof) throw std::runtime_error("cannot open cube LRUP proof");
    std::size_t count;
    if (bind_cnf) {
      std::ifstream cnf(argv[2], std::ios::binary);
      if (!cnf) throw std::runtime_error("cannot open original CNF");
      int variables = -1;
      const auto original = synsat::read_dimacs(cnf, variables);
      if (variables < 0) throw std::runtime_error("original CNF needs a DIMACS header");
      count = synsat::check_cnf_cube_lrup(proof, original, variables);
    } else {
      count = synsat::check_cube_lrup(proof);
    }
    std::cout << "{\"verified\":true,\"covered_cubes\":" << count << "}\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "error: " << error.what() << '\n';
    return 1;
  }
}
