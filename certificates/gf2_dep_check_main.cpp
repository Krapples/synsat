#include "gf2_dep_check.hpp"

#include <iostream>
#include <string>

int main(int argc, char** argv) {
  if (argc != 3) {
    std::cerr << "usage: gf2_dep_check <cnf> <gf2dep-cert>\n";
    return 2;
  }
  const synsat::Gf2DepResult r =
      synsat::check_gf2_dep_files(argv[1], argv[2]);
  std::cout << "{\"ok\":" << (r.ok ? "true" : "false")
            << ",\"refuted\":" << (r.refuted ? "true" : "false")
            << ",\"system\":\"" << r.system << "\""
            << ",\"equations\":" << r.equations
            << ",\"dep\":" << r.dep_size
            << ",\"rank\":" << r.rank
            << ",\"D_used\":" << r.d_used
            << ",\"D_clauses\":" << r.d_clauses
            << ",\"W_elim\":" << r.w_elim
            << ",\"W_exh\":" << r.w_exh
            << ",\"exh_assignments\":" << r.exh_assignments
            << ",\"combo_visits\":" << r.combo_visits
            << ",\"W\":" << r.work
            << ",\"reason\":\"" << r.reason << "\"}\n";
  return r.ok ? 0 : 1;
}
