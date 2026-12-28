/* cf_lrat_glue.h - C17 command-line glue for the Isabelle/HOL-verified
 * lrat_isa checker (C port of certificates/lrat_isa/main.cpp, Phase 12).
 * The executable target is still named lrat_isa (output lrat_isa.exe);
 * see cfcert/lrat_isa/README.md for the retained-export layout and the
 * 64-bit/MSVC-ABI build constraints.
 *
 * The only symbol this header exports is the callback the checked-in
 * LLVM export calls back into: the .ll declares
 * `declare i64 @fread_from_proof(i8*, i64)` and reads the binary LRUP
 * proof through it, one megabyte at a time. The glue keeps the active
 * proof FILE* in a file-local global (exactly as the C++ wrapper did)
 * and this function serves fread() from it, returning 0 when no proof
 * stream is installed. On the supported 64-bit targets size_t and the
 * export's i64 agree bit-for-bit. */
#ifndef CFCERT_CF_LRAT_GLUE_H
#define CFCERT_CF_LRAT_GLUE_H

#include <stddef.h>

/* Reads up to `size` bytes from the currently installed proof stream
 * into `buffer`; returns the byte count (0 at EOF or when no stream is
 * installed). Called only from the lrat_isa LLVM export while
 * lrat_checker() runs. */
size_t fread_from_proof(void* buffer, size_t size);

#endif /* CFCERT_CF_LRAT_GLUE_H */
