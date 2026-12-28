/* cf_allocator.c - single definition TU for the cfp_* allocator
 * indirection (see cf_allocator.h). This file is the ONLY place the
 * four pointers are defined; cfull_lib carries it, cfcert_lib links
 * cfull_lib (root) or compiles this file directly (standalone), and
 * synth_c_lib does the same (csynth/CMakeLists.txt).
 *
 * Wrapper functions (not dllimport addresses) keep MSVC /W4 clean,
 * exactly as the former cf_solver.c/cf_cnf.c defaults did. */
#include "cf_allocator.h"

#include <stdlib.h>

static void* cf_def_malloc(size_t n) { return malloc(n); }
static void* cf_def_calloc(size_t a, size_t b) { return calloc(a, b); }
static void* cf_def_realloc(void* p, size_t n) { return realloc(p, n); }
static void cf_def_free(void* p) { free(p); }

void* (*cfp_malloc)(size_t) = cf_def_malloc;
void* (*cfp_calloc)(size_t, size_t) = cf_def_calloc;
void* (*cfp_realloc)(void*, size_t) = cf_def_realloc;
void (*cfp_free)(void*) = cf_def_free;
