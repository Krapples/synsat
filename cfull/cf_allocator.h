/* cf_allocator.h - the single cfp_* allocator indirection for the C
 * tree (cfull + cfcert + csynth direct-source copies).
 *
 * The four function pointers below are DEFINED exactly once, in
 * cf_allocator.c, and declared here. Before allocator unification
 * they were defined twice (cfull/cf_solver.c and cfcert/cf_cnf.c),
 * which made co-linking cfull_lib and cfcert_lib impossible and
 * forced a web of direct-source copies. Linkage today:
 *   - cfull_lib contains cf_allocator.c (cfull/CMakeLists.txt);
 *   - cfcert_lib links cfull_lib in the root build and compiles
 *     ../cfull/cf_allocator.c directly in a standalone cfcert build
 *     (cfcert/CMakeLists.txt) - exactly one definition per binary;
 *   - synth_c_lib links cfull_lib in the root build and compiles
 *     ../cfull/cf_allocator.c directly in a standalone csynth build
 *     (csynth/CMakeLists.txt).
 *
 * Semantics are unchanged from the pre-unification defaults: the
 * pointers start at thin stdlib wrappers, and the OOM-injection
 * tests repoint cfp_malloc/cfp_calloc/cfp_realloc (and, in
 * test_cf_oom, cfp_free as a passthrough) at countdown wrappers.
 * Freeze-after-init contract (cf_solver.h): install replacements
 * before first concurrent use; never repoint while a solve/check
 * is in flight on any thread.
 *
 * Free pairing (mimalloc-ready shape, libs-perf mimalloc section): memory obtained
 * through cfp_malloc/cfp_calloc/cfp_realloc - including every
 * cf_grow_bytes/cfcert_grow buffer and every CF_VEC_TYPE vec - must
 * be released through cfp_free. Memory from plain malloc/strdup/
 * third-party/OS APIs stays paired with plain free(); cfp_free is a
 * distinct pointer precisely so a future allocator swap touches
 * only cf_allocator.c's defaults. */
#ifndef CFULL_CF_ALLOCATOR_H
#define CFULL_CF_ALLOCATOR_H

#include <stddef.h>

extern void* (*cfp_malloc)(size_t);
extern void* (*cfp_calloc)(size_t, size_t);
extern void* (*cfp_realloc)(void*, size_t);
extern void (*cfp_free)(void*);

#endif /* CFULL_CF_ALLOCATOR_H */
