/* test_cf_memory_info.c - Phase 3 PLT: cf_memory_info sanity checks.
 * Port of cdcl/memory_info.cpp semantics (process memory + available
 * memory, 0 = unknown): on any real Windows/Linux host both queries
 * must return sane nonzero values without crashing. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cf_memory_info.h"

static int g_fails = 0;
static int g_checks = 0;

#define CHECK(cond, ...)                                       \
  do {                                                         \
    g_checks++;                                                \
    if (!(cond)) {                                             \
      g_fails++;                                               \
      printf("FAIL %s:%d: ", __FILE__, __LINE__);              \
      printf(__VA_ARGS__);                                     \
      printf("\n");                                            \
    }                                                          \
  } while (0)

int main(void) {
  const uint64_t process = cf_process_memory_bytes();
  const uint64_t available = cf_available_memory_bytes();

  CHECK(process > 0, "process memory nonzero (got %llu)", (unsigned long long)process);
  CHECK(available > 0, "available memory nonzero (got %llu)", (unsigned long long)available);
  /* Sane magnitudes only (no cross-call monotonicity assumption: the
   * allocator/OS may account lazily). */
  CHECK(process < (UINT64_C(1) << 48), "process memory sane");
  CHECK(available < (UINT64_C(1) << 48), "available memory sane");

  /* Touch a real allocation so the process figure reflects live use,
   * then re-query: still sane, no crash. */
  {
    const size_t block = (size_t)16 << 20;
    unsigned char* buffer = (unsigned char*)calloc(1, block);
    CHECK(buffer != NULL, "16 MiB buffer allocated");
    if (buffer != NULL) {
      const uint64_t after = cf_process_memory_bytes();
      CHECK(after > 0, "process memory after allocation nonzero");
      memset(buffer, 0x5a, block);
      CHECK(cf_available_memory_bytes() > 0, "available memory after allocation nonzero");
      free(buffer);
    }
  }

  printf("test_cf_memory_info: process=%llu available=%llu (%d checks, %d failures)\n",
         (unsigned long long)process, (unsigned long long)available, g_checks, g_fails);
  return g_fails == 0 ? 0 : 1;
}
