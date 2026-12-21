/* Consumer C proof: pure C11 against installed <synsat/synsat_c_api.h>,
 * linked only against synsat::synsat_core via find_package. Solves a tiny
 * CNF and prints synsat_version() and synsat_stats_size(). */
#include <synsat/synsat_c_api.h>
#include <synsat/version.hpp>

#include <stddef.h>
#include <stdio.h>
#include <string.h>

int main(void) {
  const char *version = synsat_version();
  unsigned long stats_size = (unsigned long)synsat_stats_size();
  printf("synsat_version: %s\n", version ? version : "(null)");
  printf("synsat_stats_size: %lu (sizeof SynsatStats=%lu, header version %s)\n",
         stats_size, (unsigned long)sizeof(SynsatStats), SYNSAT_VERSION_STRING);
  if (!version || strcmp(version, SYNSAT_VERSION_STRING) != 0) return 1;
  if (synsat_stats_size() != (uint32_t)sizeof(SynsatStats)) return 1;

  SynsatHandle *h = synsat_create(SYNSAT_REDUCE_LBD);
  if (!h) return 1;
  /* (1 v 2) (-1) (-2) is UNSAT. */
  const int c1[] = {1, 2};
  const int c2[] = {-1};
  const int c3[] = {-2};
  int ok = synsat_add_clause(h, c1, 2) && synsat_add_clause(h, c2, 1) &&
           synsat_add_clause(h, c3, 1);
  int result = ok ? synsat_solve(h, NULL, 0) : SYNSAT_UNKNOWN;
  printf("c_api verdict: %d (UNSAT=%d)\n", result, SYNSAT_UNSAT);
  SynsatStats stats;
  int have_stats = synsat_get_stats(h, &stats);
  printf("c_api stats: have=%d conflicts=%llu\n", have_stats,
         (unsigned long long)stats.conflicts);
  /* Sized core schema: size query, header words, canary guard. */
  {
    size_t need = synsat_get_stats_sized(h, SYNSAT_STATS_KIND_CORE, 0, NULL, 0);
    uint64_t words[24];
    size_t i;
    for (i = 0; i < 24; ++i) words[i] = 0xA5A5A5A5A5A5A5A5ULL;
    size_t got = synsat_get_stats_sized(h, SYNSAT_STATS_KIND_CORE, 0, words,
                                        sizeof(SynsatCoreStats));
    printf("c_api sized core: need=%lu got=%lu schema=%llu size=%llu fields=%llu\n",
           (unsigned long)need, (unsigned long)got,
           (unsigned long long)words[0], (unsigned long long)words[1],
           (unsigned long long)words[2]);
    if (need != sizeof(SynsatCoreStats) || got != need || words[0] != 1 ||
        words[1] != (uint64_t)sizeof(SynsatCoreStats) || words[2] != 22 ||
        words[22] != 0xA5A5A5A5A5A5A5A5ULL ||
        synsat_stats_schema_version(SYNSAT_STATS_KIND_CORE) != 1 ||
        synsat_stats_schema_version(SYNSAT_STATS_KIND_DIAG) != 1) {
      synsat_destroy(h);
      return 1;
    }
  }
  synsat_destroy(h);
  if (result != SYNSAT_UNSAT) return 1;
  printf("consumer c_api: PASS\n");
  return 0;
}
