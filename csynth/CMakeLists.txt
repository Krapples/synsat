# csynth build: standalone (cmake -S csynth -B build-csynth) or via the
# root build's add_subdirectory(csynth) next to add_subdirectory(cfull)/
# add_subdirectory(cfcert) under SYNSAT_CFULL. The project() call is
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
# checker and cf_tempfile: cf_tempfile.c is compiled in directly
# (mirroring cfcert's direct compilation of cfull sources); for the
# checker, the root build links cfcert_lib (added before csynth/), and
# a standalone csynth build compiles ../cfcert/cf_math.c directly.
#
# Single-thread synthesis search (cs_synthesis.c, Phase 7 non-proof
# subset) needs the cfull solver. The root build links cfull_lib
# (PUBLIC: cs_synthesis.h exposes CfStats from cf_stats.h and callers
# link the solver transitively). A standalone csynth build has no
# cfull_lib target, so - following cfcert's direct-source pattern for
# ../cfull TUs - it compiles the solver TUs the encoder needs
# (cf_solver.c, cf_propagate.c, cf_mt64.c; cf_tempfile.c is already
# direct above) into synth_c_lib instead. The root build never compiles
# them directly here, so there is exactly one copy of each solver TU.
set(_synth_c_sources
  cs_synth.c
  cs_aiger.c
  cs_bounds.c
  cs_constructive.c
  cs_data.c
  cs_math_store.c
  cs_synthesis.c
  ../cfull/cf_tempfile.c
)
if(NOT TARGET cfcert_lib)
  list(APPEND _synth_c_sources ../cfcert/cf_math.c)
endif()
if(NOT TARGET cfull_lib)
  # cf_solver.c's LRUP writer hooks reference the cfcert chunked log;
  # compile that TU directly too (same direct-source pattern).
  list(APPEND _synth_c_sources
    ../cfull/cf_solver.c
    ../cfull/cf_propagate.c
    ../cfull/cf_mt64.c
    ../cfcert/cf_lrup_log.c
    ../cfcert/cf_util.c
  )
endif()
add_library(synth_c_lib STATIC ${_synth_c_sources})
target_include_directories(synth_c_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
# ../cfull is PUBLIC because cs_synthesis.h includes cf_stats.h.
target_include_directories(synth_c_lib PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/../cfull)
target_include_directories(synth_c_lib PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/../cfcert)
if(TARGET cfcert_lib)
  target_link_libraries(synth_c_lib PUBLIC cfcert_lib)
endif()
if(TARGET cfull_lib)
  target_link_libraries(synth_c_lib PUBLIC cfull_lib)
endif()
target_compile_features(synth_c_lib PUBLIC c_std_17)
set_target_properties(synth_c_lib PROPERTIES
  INTERPROCEDURAL_OPTIMIZATION OFF
  OUTPUT_NAME synth_c_lib
)
if(NOT MSVC)
  target_link_libraries(synth_c_lib PUBLIC m)
endif()

# Transition executable for the solver-free CLI subset.
add_executable(synsat_synth_c cs_main.c)
target_link_libraries(synsat_synth_c PRIVATE synth_c_lib)
set_target_properties(synsat_synth_c PROPERTIES
  OUTPUT_NAME synsat_synth_c
  INTERPROCEDURAL_OPTIMIZATION OFF
)

# C ports of the three self-contained generator tools (tools/
# enumerate_*.cpp). Output names carry the _c suffix during transition
# so the C++ generator targets keep theirs.
foreach(_csynth_gen small four witnesses)
  add_executable(enumerate_${_csynth_gen}_c cs_enumerate_${_csynth_gen}.c)
  set_target_properties(enumerate_${_csynth_gen}_c PROPERTIES
    OUTPUT_NAME enumerate_${_csynth_gen}_c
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
            -DEXE=$<TARGET_FILE:synsat_synth_c>
            -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/..
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cs_cli.cmake)
  set_tests_properties(test_cs_cli PROPERTIES TIMEOUT 300)

  # Generator provenance: stdout must be byte-identical to the C++
  # tools' stdout (SHA-256 constants recorded from the C++ oracle).
  add_test(NAME test_cs_enumerate_small
    COMMAND ${CMAKE_COMMAND}
            -DEXE=$<TARGET_FILE:enumerate_small_c>
            -DEXPECTED_SHA256=2fa3c54b3a5b290390949012ba697ba9a189363602c00087433e7c7cf513fcce
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cs_generator_check.cmake)
  set_tests_properties(test_cs_enumerate_small PROPERTIES TIMEOUT 120)
  add_test(NAME test_cs_enumerate_four
    COMMAND ${CMAKE_COMMAND}
            -DEXE=$<TARGET_FILE:enumerate_four_c>
            -DEXPECTED_SHA256=a3f097200cca63c37e0259ae271e96a556f952025c280c22549b09673d7b6fdc
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cs_generator_check.cmake)
  set_tests_properties(test_cs_enumerate_four PROPERTIES TIMEOUT 300)
  add_test(NAME test_cs_enumerate_witnesses
    COMMAND ${CMAKE_COMMAND}
            -DEXE=$<TARGET_FILE:enumerate_witnesses_c>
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

  # CLI search sections ported from tests/synthesis_cli.cmake (non-proof
  # subset; proof/zoo/parallel sections are refusal checks here).
  add_test(NAME test_cs_synthesis_cli
    COMMAND ${CMAKE_COMMAND}
            -DEXE=$<TARGET_FILE:synsat_synth_c>
            -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/..
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cs_synthesis_cli.cmake)
  set_tests_properties(test_cs_synthesis_cli PROPERTIES TIMEOUT 300)

  # Bundle k9 parity gate (plan 3.7): SAT steps 9, variables 1205 /
  # clauses 29398, witness + .aag evaluate on all 16 rows, --trace-cnf
  # final-round CNF SHA-256 pin (clause-exact encoding identity).
  add_test(NAME test_synthesis_bundle_k9
    COMMAND ${CMAKE_COMMAND}
            -DEXE=$<TARGET_FILE:synsat_synth_c>
            -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/..
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cs_bundle_k9.cmake)
  set_tests_properties(test_synthesis_bundle_k9 PROPERTIES TIMEOUT 600)
endif()
