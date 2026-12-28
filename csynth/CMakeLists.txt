# csynth build: standalone (cmake -S csynth -B build-csynth) or via the
# root build's add_subdirectory(csynth) next to add_subdirectory(cfull)/
# add_subdirectory(cfcert). The project() call is
# standalone-only so inclusion from the root synsat project does not
# shadow PROJECT_NAME/PROJECT_VERSION, mirroring cfcert/cfull.
cmake_minimum_required(VERSION 3.20)
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  project(csynth C)
endif()

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

if(MSVC)
  add_compile_options(/std:c17 /W4 /WX /permissive-)
  add_compile_options($<$<CONFIG:Release>:/O2>)
else()
  add_compile_options(-std=c17 -Wall -Wextra -Werror)
  if(CMAKE_C_COMPILER_ID MATCHES "Clang")
    add_compile_options(-Wno-unknown-warning-option)
  endif()
endif()

# Solver-free core: AIGER export, complexity bounds (+ math-certificate
# generator), constructive search, converted data tables, and the math
# store (cs_math_store.c, Phase 4 remainder). The store needs the cf_math
# checker and cf_tempfile: both are compiled in directly (mirroring
# cfcert's direct compilation of cfull sources; cf_math.c is
# self-contained). SYN-3 removed the old root-mode link to cfcert_lib:
# co-linking cfull_lib + cfcert_lib objects is unsupported (duplicate
# cf_lrup_clause_id definitions and direct-source TU duplications -
# see the SYN-3 note below; the cfp_* allocator collision is gone
# since allocator unification, cf_allocator.c), and MSVC's multi-pass
# archive scan pulls cfcert_lib members even when synth_c_lib
# already defines the symbols, so the checker TUs this library
# needs are compiled in directly in both modes instead.
#
# Single-thread synthesis search (cs_synthesis.c, Phase 7; SYN-3 adds
# the single-solver proof wiring) needs the cfull solver. The root
# build links cfull_lib (PUBLIC: cs_synthesis.h exposes CfStats from
# cf_stats.h and callers link the solver transitively). A standalone
# csynth build has no cfull_lib target, so - following cfcert's
# direct-source pattern for ../cfull TUs - it compiles the solver TUs
# the encoder needs (cf_solver.c, cf_propagate.c, cf_mt64.c;
# cf_tempfile.c is already direct above) into synth_c_lib instead. The
# root build never compiles them directly here, so there is exactly
# one copy of each solver TU.
#
# SYN-3 proof checking (--check-proofs) uses the cfcert DRUP/LRUP
# checkers in-process. Combining cfull_lib + cfcert_lib objects in one
# binary is unsupported in general (direct-source TU duplications;
# the cfp_* allocator globals are unified in cf_allocator.c), so -
# like cfcert's and cfull's
# direct-source precedent - this build compiles the checker TUs it
# needs (cf_lrup.c, cf_drup.c, cf_lrup_binary.c) directly into
# synth_c_lib in BOTH modes and never pulls cf_cnf.o (the CLI builds
# its CfCnf in memory): cf_lrup.c's cf_lrup_clause_id definition is
# renamed for that TU only, because cf_solver.c already provides the
# one definition cf_lrup_log.c / cf_lrup_binary.c reference (the Phase 5
# linkage note). synth_c_lib therefore does not link cfcert_lib at all
# (in the root build either - see the note at the top of this file).
# cs_main.c includes the checker headers, so ../cfcert is a PUBLIC
# include of synth_c_lib.
set(_synth_c_sources
  cs_synth.c
  cs_aiger.c
  cs_bounds.c
  cs_constructive.c
  cs_data.c
  cs_math_store.c
  cs_synthesis.c
  cs_multi.c
  ../cfull/cf_tempfile.c
  ../cfcert/cf_lrup.c
  ../cfcert/cf_drup.c
  ../cfcert/cf_lrup_binary.c
  ../cfcert/cf_math.c
)
set_source_files_properties(../cfcert/cf_lrup.c PROPERTIES
  COMPILE_DEFINITIONS "cf_lrup_clause_id=csynth_cf_lrup_clause_id")
if(NOT TARGET cfull_lib)
  # cf_solver.c's LRUP writer hooks reference the cfcert chunked log;
  # compile that TU directly too (same direct-source pattern).
  # ../cfull/cf_allocator.c carries the single cfp_* definition the
  # direct-compiled solver/checker TUs reference (root mode: the
  # cfull_lib link below provides it).
  list(APPEND _synth_c_sources
    ../cfull/cf_allocator.c
    ../cfull/cf_thread.c
    ../cfull/cf_solver.c
    ../cfull/cf_inprocess.c
    ../cfull/cf_propagate.c
    ../cfull/cf_mt64.c
    ../cfcert/cf_lrup_log.c
    ../cfcert/cf_util.c
  )
endif()
add_library(synth_c_lib STATIC ${_synth_c_sources})
if(NOT DEFINED CMAKE_INSTALL_INCLUDEDIR)
  include(GNUInstallDirs)
endif()
target_include_directories(synth_c_lib PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/synsat>)
# ../cfull is PUBLIC because cs_synthesis.h includes cf_stats.h.
target_include_directories(synth_c_lib PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../cfull>)
# PUBLIC (not PRIVATE): cs_main.c and the tests include the cfcert
# checker headers for --check-proofs; standalone builds have no
# cfcert_lib target to supply them.
target_include_directories(synth_c_lib PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../cfcert>)
add_library(synsat::synth_c_lib ALIAS synth_c_lib)
# No cfcert_lib link (SYN-3 note above): the cfcert TUs synth_c_lib
# needs (cf_math, cf_lrup, cf_drup, cf_lrup_binary, plus cf_lrup_log /
# cf_util in standalone mode) are compiled directly into this library.
if(TARGET cfull_lib)
  target_link_libraries(synth_c_lib PUBLIC cfull_lib)
endif()
# Phase 11 cube split: cs_synthesis.c spawns cf_thread workers. Root
# mode gets Threads::Threads transitively from cfull_lib (PUBLIC);
# link it here too so standalone builds (and any embedder that does
# not inherit it) resolve pthread where needed, mirroring
# cfull/CMakeLists.txt's guard.
if(NOT TARGET Threads::Threads)
  find_package(Threads REQUIRED)
endif()
target_link_libraries(synth_c_lib PUBLIC Threads::Threads)
target_compile_features(synth_c_lib PUBLIC c_std_17)
set_target_properties(synth_c_lib PROPERTIES
  INTERPROCEDURAL_OPTIMIZATION OFF
  OUTPUT_NAME synth_c_lib
)
if(NOT MSVC)
  target_link_libraries(synth_c_lib PUBLIC m)
endif()

# Synthesis executable (13A3: the C port is now synsat_synth).
add_executable(synsat_synth cs_main.c)
target_link_libraries(synsat_synth PRIVATE synth_c_lib)
set_target_properties(synsat_synth PROPERTIES
  INTERPROCEDURAL_OPTIMIZATION OFF
)

# C ports of the three self-contained generator tools (13A3: canonical
# enumerate_* names).
foreach(_csynth_gen small four witnesses)
  add_executable(enumerate_${_csynth_gen} cs_enumerate_${_csynth_gen}.c)
  set_target_properties(enumerate_${_csynth_gen} PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
endforeach()

include(CTest)
if(BUILD_TESTING)
  add_executable(test_cs_aiger tests/test_cs_aiger.c)
  target_link_libraries(test_cs_aiger PRIVATE synth_c_lib)
  set_target_properties(test_cs_aiger PROPERTIES INTERPROCEDURAL_OPTIMIZATION OFF)
  add_test(NAME test_cs_aiger COMMAND test_cs_aiger)

  add_executable(test_cs_witness tests/test_cs_witness.c)
  target_link_libraries(test_cs_witness PRIVATE synth_c_lib)
  set_target_properties(test_cs_witness PROPERTIES INTERPROCEDURAL_OPTIMIZATION OFF)
  add_test(NAME test_cs_witness COMMAND test_cs_witness)

  add_executable(test_cs_bounds tests/test_cs_bounds.c)
  target_link_libraries(test_cs_bounds PRIVATE synth_c_lib)
  set_target_properties(test_cs_bounds PROPERTIES INTERPROCEDURAL_OPTIMIZATION OFF)
  add_test(NAME test_cs_bounds COMMAND test_cs_bounds)

  add_test(NAME test_cs_cli
    COMMAND ${CMAKE_COMMAND}
            -DEXE=$<TARGET_FILE:synsat_synth>
            -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/..
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cs_cli.cmake)
  set_tests_properties(test_cs_cli PROPERTIES TIMEOUT 300)

  # Generator provenance: stdout must be byte-identical to the C++
  # tools' stdout (SHA-256 constants recorded from the C++ oracle).
  add_test(NAME test_cs_enumerate_small
    COMMAND ${CMAKE_COMMAND}
            -DEXE=$<TARGET_FILE:enumerate_small>
            -DEXPECTED_SHA256=2fa3c54b3a5b290390949012ba697ba9a189363602c00087433e7c7cf513fcce
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cs_generator_check.cmake)
  set_tests_properties(test_cs_enumerate_small PROPERTIES TIMEOUT 120)
  add_test(NAME test_cs_enumerate_four
    COMMAND ${CMAKE_COMMAND}
            -DEXE=$<TARGET_FILE:enumerate_four>
            -DEXPECTED_SHA256=a3f097200cca63c37e0259ae271e96a556f952025c280c22549b09673d7b6fdc
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cs_generator_check.cmake)
  set_tests_properties(test_cs_enumerate_four PROPERTIES TIMEOUT 300)
  add_test(NAME test_cs_enumerate_witnesses
    COMMAND ${CMAKE_COMMAND}
            -DEXE=$<TARGET_FILE:enumerate_witnesses>
            -DEXPECTED_SHA256=f97a3b5514ca34a5c6b1a19d554c519e1a23eb0e32027616be5bfc469fe296af
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cs_generator_check.cmake)
  set_tests_properties(test_cs_enumerate_witnesses PROPERTIES TIMEOUT 300)

  # Phase 7 single-thread search: library unit test (minimum_aig verdicts,
  # zero-gate, CEGAR policies, cardinality modes, monotone, first-gate
  # bounds, conflict-budget UNKNOWN, native refusal).
  add_executable(test_cs_synthesis tests/test_cs_synthesis.c)
  target_link_libraries(test_cs_synthesis PRIVATE synth_c_lib)
  set_target_properties(test_cs_synthesis PROPERTIES INTERPROCEDURAL_OPTIMIZATION OFF)
  add_test(NAME test_cs_synthesis COMMAND test_cs_synthesis)
  set_tests_properties(test_cs_synthesis PROPERTIES TIMEOUT 300)

  # Phase 8 multi-output: exhaustive <=3-gate attainable-set oracle
  # (both bases), support/clique/component/quadratic bound pins,
  # verify_multi tamper rejection, conflict-limit UNKNOWN.
  add_executable(test_cs_multi tests/test_cs_multi.c)
  target_link_libraries(test_cs_multi PRIVATE synth_c_lib)
  set_target_properties(test_cs_multi PROPERTIES INTERPROCEDURAL_OPTIMIZATION OFF)
  add_test(NAME test_cs_multi COMMAND test_cs_multi)
  set_tests_properties(test_cs_multi PROPERTIES TIMEOUT 600)

  # CLI multi-output sub-parser: JSON shapes/order, exit-0 contract
  # for all three statuses, stoull/stoi refusal messages.
  add_test(NAME test_cs_multi_cli
    COMMAND ${CMAKE_COMMAND}
            -DEXE=$<TARGET_FILE:synsat_synth>
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cs_multi_cli.cmake)
  set_tests_properties(test_cs_multi_cli PROPERTIES TIMEOUT 300)

  # CLI search sections ported from tests/synthesis_cli.cmake (non-proof
  # subset; proof/zoo/parallel sections are refusal checks here).
  add_test(NAME test_cs_synthesis_cli
    COMMAND ${CMAKE_COMMAND}
            -DEXE=$<TARGET_FILE:synsat_synth>
            -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/..
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cs_synthesis_cli.cmake)
  set_tests_properties(test_cs_synthesis_cli PROPERTIES TIMEOUT 300)

  # SYN-12B --help byte-parity: synsat_synth --help/-h stderr compared
  # byte-for-byte against tests/help_golden.txt (former C++ oracle
  # text; 13A3 unified the progname token), modulo CRLF->LF; also
  # pins --multi-output --help rejection and --version.
  add_test(NAME test_cs_synthesis_help
    COMMAND ${CMAKE_COMMAND}
            -DEXE=$<TARGET_FILE:synsat_synth>
            -DHELP_GOLDEN=${CMAKE_CURRENT_SOURCE_DIR}/tests/help_golden.txt
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cs_help_cli.cmake)
  set_tests_properties(test_cs_synthesis_help PROPERTIES TIMEOUT 120)

  # Bundle k9 parity gate (plan 3.7): SAT steps 9, variables 1205 /
  # clauses 29398, witness + .aag evaluate on all 16 rows, --trace-cnf
  # final-round CNF SHA-256 pin (clause-exact encoding identity).
  add_test(NAME test_synthesis_bundle_k9
    COMMAND ${CMAKE_COMMAND}
            -DEXE=$<TARGET_FILE:synsat_synth>
            -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/..
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cs_bundle_k9.cmake)
  set_tests_properties(test_synthesis_bundle_k9 PROPERTIES TIMEOUT 600)

  # Bundle k8 proof gate (plan 3.12, SYN-3): UNSAT at k=8 with LRUP
  # checked in-CLI and by the standalone CF checker, CNF SHA-256 pin,
  # corrupt-proof control, DRUP variant. Root build only (the CF
  # checker executables are cfcert targets, added before csynth/).
  if(TARGET lrup_check)
    set(_cs_bundle_k8_drup_check "")
    if(TARGET drup_check)
      set(_cs_bundle_k8_drup_check -DDRUP_CHECK=$<TARGET_FILE:drup_check>)
    endif()
    add_test(NAME test_synthesis_bundle_k8
      COMMAND ${CMAKE_COMMAND}
              -DEXE=$<TARGET_FILE:synsat_synth>
              -DLRUP_CHECK=$<TARGET_FILE:lrup_check>
              ${_cs_bundle_k8_drup_check}
              -DBUILD_TYPE=${CMAKE_BUILD_TYPE}
              -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/..
              -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cs_bundle_k8.cmake)
    set_tests_properties(test_synthesis_bundle_k8 PROPERTIES TIMEOUT 600)
  endif()
endif()
