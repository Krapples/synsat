/* cf_gf2dep_main.c - gf2_dep_check_cf driver; mirrors
 * certificates/gf2_dep_check_main.cpp exactly (usage string, JSON
 * field order/shape, exit code keys on `ok` alone rather than
 * ok && refuted). The executable is named gf2_dep_check_cf to avoid
 * colliding with the C++ gf2_dep_check target during transition. */
#include "cf_gf2dep.h"

#include <stdio.h>

int main(int argc, char** argv) {
  CfGf2DepResult r;
  if (argc != 3) {
    fprintf(stderr, "usage: gf2_dep_check <cnf> <gf2dep-cert>\n");
    return 2;
  }
  r = cf_check_gf2_dep_files(argv[1], argv[2]);
  printf("{\"ok\":%s,\"refuted\":%s,\"system\":\"%s\",\"equations\":%llu,"
         "\"dep\":%llu,\"rank\":%llu,\"D_used\":%llu,\"D_clauses\":%llu,"
         "\"W_elim\":%llu,\"W_exh\":%llu,\"exh_assignments\":%llu,"
         "\"combo_visits\":%llu,\"W\":%llu,\"reason\":\"%s\"}\n",
         r.ok ? "true" : "false", r.refuted ? "true" : "false", r.system,
         (unsigned long long)r.equations, (unsigned long long)r.dep_size,
         (unsigned long long)r.rank, (unsigned long long)r.d_used,
         (unsigned long long)r.d_clauses, (unsigned long long)r.w_elim,
         (unsigned long long)r.w_exh, (unsigned long long)r.exh_assignments,
         (unsigned long long)r.combo_visits, (unsigned long long)r.work, r.reason);
  return r.ok ? 0 : 1;
}
