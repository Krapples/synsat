# cfcert build: standalone (cmake -S cfcert -B build-cfcert) or via the
# root build's add_subdirectory(cfcert) next to add_subdirectory(cfull)
# under SYNSAT_CFULL (default ON). The project() call is standalone-only
# so inclusion from the root synsat project does not shadow
# PROJECT_NAME/PROJECT_VERSION in this directory scope, mirroring
# cfull/CMakeLists.txt.
cmake_minimum_required(VERSION 3.20)
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  project(cfcert C)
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

# cfcert_lib compiles ../cfull/cf_dimacs.c and ../cfull/cf_sha256.c
# directly (no edits under cfull/). The cfp_* allocator pointers are
# defined once in ../cfull/cf_allocator.c: in the root build (cfull is
# added before cfcert, and cfull_lib does not depend on cfcert_lib, so
# cfcert_lib -> cfull_lib is acyclic) cfcert_lib links cfull_lib
# PUBLIC below; a standalone cfcert build compiles cf_allocator.c
# directly instead (the cf_dimacs direct-source precedent), so it
# never requires a full cfull_lib build. Either way exactly one
# cfp_* definition reaches each final binary. IPO stays OFF, as for
# synsat_certificates, so these objects are never thinLTO bitcode.
add_library(cfcert_lib STATIC
  cf_cnf.c
  cf_util.c
  cf_check_proof.c
  cf_lrup.c
  cf_lrup_binary.c
  cf_lrup_log.c
  cf_cube.c
  cf_drup.c
  cf_math.c
  cf_farkas.c
  cf_gf2dep.c
  ../cfull/cf_dimacs.c
  ../cfull/cf_sha256.c
)
target_include_directories(cfcert_lib PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_CURRENT_SOURCE_DIR}/../cfull)
# Allocator unification (see the note at the top): single cfp_*
# definition from cfull_lib in the root build, direct-source compile
# of ../cfull/cf_allocator.c standalone (no cfull_lib target).
if(TARGET cfull_lib)
  target_link_libraries(cfcert_lib PUBLIC cfull_lib)
else()
  target_sources(cfcert_lib PRIVATE ../cfull/cf_allocator.c)
endif()
target_compile_features(cfcert_lib PUBLIC c_std_17)
set_target_properties(cfcert_lib PROPERTIES
  INTERPROCEDURAL_OPTIMIZATION OFF
  OUTPUT_NAME cfcert_lib
)
if(MSVC)
  target_compile_options(cfcert_lib PRIVATE /std:c17 /W4 /WX)
else()
  target_compile_options(cfcert_lib PRIVATE -std=c17 -Wall -Wextra -Werror)
endif()

# lrat_isa C glue (Phase 12, cf_lrat_glue.c): in the root build the
# lrat_isa executable is created by the root CMakeLists.txt LRAT block
# (opt-in SYNSAT_BUILD_LRAT_ISA, clang .ll object rule there). This
# branch mirrors that registration for STANDALONE cfcert builds only
# (cmake -S cfcert -DSYNSAT_BUILD_LRAT_ISA=ON -DSYNSAT_LRAT_ISA_CLANG=
# <clang>), so exactly one lrat_isa target exists in either mode and a
# standalone build without the option is unaffected. The retained
# Isabelle export lives in lrat_isa/ (see lrat_isa/README.md there);
# cfull/cf_tempfile.c is compiled in directly for the cube-mode
# exclusive temp proof, as in the test_cfcert_math_store target below.
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR AND SYNSAT_BUILD_LRAT_ISA)
  set(SYNSAT_LRAT_ISA_CLANG "" CACHE FILEPATH "clang used to compile the lrat_isa LLVM export")
  if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "lrat_isa requires a 64-bit target")
  endif()
  if(WIN32 AND NOT MSVC)
    message(FATAL_ERROR "the Windows lrat_isa target requires the MSVC ABI")
  endif()
  if(NOT SYNSAT_LRAT_ISA_CLANG)
    find_program(SYNSAT_LRAT_ISA_CLANG_AUTO NAMES clang clang.exe)
    if(SYNSAT_LRAT_ISA_CLANG_AUTO)
      set(SYNSAT_LRAT_ISA_CLANG "${SYNSAT_LRAT_ISA_CLANG_AUTO}")
    endif()
  endif()
  if(NOT SYNSAT_LRAT_ISA_CLANG OR NOT EXISTS "${SYNSAT_LRAT_ISA_CLANG}")
    message(FATAL_ERROR "SYNSAT_BUILD_LRAT_ISA needs clang: set SYNSAT_LRAT_ISA_CLANG")
  endif()
  set(_cfcert_lrat_llvm "${CMAKE_CURRENT_SOURCE_DIR}/lrat_isa/lrat_isa_export.ll")
  if(WIN32)
    set(_cfcert_lrat_object "${CMAKE_CURRENT_BINARY_DIR}/lrat_isa_export.obj")
    set(_cfcert_lrat_target --target=x86_64-pc-windows-msvc)
  else()
    set(_cfcert_lrat_object "${CMAKE_CURRENT_BINARY_DIR}/lrat_isa_export.o")
    set(_cfcert_lrat_target)
  endif()
  add_custom_command(
    OUTPUT "${_cfcert_lrat_object}"
    COMMAND "${SYNSAT_LRAT_ISA_CLANG}" ${_cfcert_lrat_target}
            -Wno-override-module -c -O3 "${_cfcert_lrat_llvm}" -o "${_cfcert_lrat_object}"
    DEPENDS "${_cfcert_lrat_llvm}"
    COMMENT "Compiling the checked-in lrat_isa LLVM export"
    VERBATIM)
  set_source_files_properties("${_cfcert_lrat_object}"
    PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
  add_executable(lrat_isa
    cf_lrat_glue.c
    lrat_isa/lib_isabelle_llvm.c
    ../cfull/cf_tempfile.c
    "${_cfcert_lrat_object}")
  target_include_directories(lrat_isa PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/lrat_isa
    ${CMAKE_CURRENT_SOURCE_DIR}/../cfull)
  target_link_libraries(lrat_isa PRIVATE cfcert_lib)
  set_target_properties(lrat_isa PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
endif()

# transition output names: lrup_check_cf / lrup_binary_cf, so the C++
# lrup_check / lrup_binary targets keep theirs until the C++ checkers go.
add_executable(lrup_check_cf cf_lrup_check_main.c)
target_link_libraries(lrup_check_cf PRIVATE cfcert_lib)
set_target_properties(lrup_check_cf PROPERTIES
  OUTPUT_NAME lrup_check_cf
  INTERPROCEDURAL_OPTIMIZATION OFF
)

# transition output name: drup_check_cf, so the C++ drup_check target
# keeps its name until the C++ checkers go.
add_executable(drup_check_cf cf_drup_check_main.c)
target_link_libraries(drup_check_cf PRIVATE cfcert_lib)
set_target_properties(drup_check_cf PROPERTIES
  OUTPUT_NAME drup_check_cf
  INTERPROCEDURAL_OPTIMIZATION OFF
)

add_executable(lrup_binary_cf cf_lrup_binary_main.c)
target_link_libraries(lrup_binary_cf PRIVATE cfcert_lib)
set_target_properties(lrup_binary_cf PROPERTIES
  OUTPUT_NAME lrup_binary_cf
  INTERPROCEDURAL_OPTIMIZATION OFF
)

# Transition output name: cube_certificate_cf, so the C++ cube_certificate
# target keeps its name until the C++ checkers go.
add_executable(cube_certificate_cf cf_cube_check_main.c)
target_link_libraries(cube_certificate_cf PRIVATE cfcert_lib)
set_target_properties(cube_certificate_cf PROPERTIES
  OUTPUT_NAME cube_certificate_cf
  INTERPROCEDURAL_OPTIMIZATION OFF
)

# Transition output name: math_certificate_cf, so the C++ math_certificate
# target keeps its name until the C++ checkers go. The checker is
# generator-free (standalone cf_math.c); the math store lives in csynth/
# (synth_c_lib) next to the cs_bounds generator and links cfcert_lib -
# see csynth/cs_math_store.h.
add_executable(math_certificate_cf cf_math_check_main.c)
target_link_libraries(math_certificate_cf PRIVATE cfcert_lib)
set_target_properties(math_certificate_cf PROPERTIES
  OUTPUT_NAME math_certificate_cf
  INTERPROCEDURAL_OPTIMIZATION OFF
)

# Transition output name: farkas_check_cf, so the C++ farkas_check
# target keeps its name until the C++ checkers go.
add_executable(farkas_check_cf cf_farkas_main.c)
target_link_libraries(farkas_check_cf PRIVATE cfcert_lib)
set_target_properties(farkas_check_cf PROPERTIES
  OUTPUT_NAME farkas_check_cf
  INTERPROCEDURAL_OPTIMIZATION OFF
)

# Transition output name: gf2_dep_check_cf, so the C++ gf2_dep_check
# target keeps its name until the C++ checkers go.
add_executable(gf2_dep_check_cf cf_gf2dep_main.c)
target_link_libraries(gf2_dep_check_cf PRIVATE cfcert_lib)
set_target_properties(gf2_dep_check_cf PROPERTIES
  OUTPUT_NAME gf2_dep_check_cf
  INTERPROCEDURAL_OPTIMIZATION OFF
)

include(CTest)
if(BUILD_TESTING)
  add_executable(test_cfcert_lrup tests/test_cfcert_lrup.c)
  target_link_libraries(test_cfcert_lrup PRIVATE cfcert_lib)
  set_target_properties(test_cfcert_lrup PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  set(_cfcert_golden_dir "${CMAKE_CURRENT_SOURCE_DIR}/../tests/data/lrat_isa")
  add_test(NAME test_cfcert_lrup COMMAND test_cfcert_lrup ${_cfcert_golden_dir})
  add_test(NAME test_cfcert_lrup_check_valid
    COMMAND lrup_check_cf ${_cfcert_golden_dir}/contradictory.cnf ${_cfcert_golden_dir}/valid.lrup)
  add_test(NAME test_cfcert_lrup_check_valid_binary
    COMMAND lrup_check_cf --binary ${_cfcert_golden_dir}/contradictory.cnf ${_cfcert_golden_dir}/valid.lratb)
  add_test(NAME test_cfcert_lrup_check_invalid_hint
    COMMAND lrup_check_cf ${_cfcert_golden_dir}/contradictory.cnf ${_cfcert_golden_dir}/invalid-hint.lrup)
  set_tests_properties(test_cfcert_lrup_check_invalid_hint PROPERTIES WILL_FAIL TRUE)
  add_test(NAME test_cfcert_lrup_check_invalid_hint_binary
    COMMAND lrup_check_cf --binary ${_cfcert_golden_dir}/contradictory.cnf ${_cfcert_golden_dir}/invalid-hint.lratb)
  set_tests_properties(test_cfcert_lrup_check_invalid_hint_binary PROPERTIES WILL_FAIL TRUE)

  add_executable(test_cfcert_drup tests/test_cfcert_drup.c)
  target_link_libraries(test_cfcert_drup PRIVATE cfcert_lib)
  set_target_properties(test_cfcert_drup PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cfcert_drup COMMAND test_cfcert_drup)
  set(_cfcert_drup_data_dir "${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
  add_test(NAME test_cfcert_drup_check_valid
    COMMAND drup_check_cf ${_cfcert_drup_data_dir}/drup_xor.cnf ${_cfcert_drup_data_dir}/drup_valid.drup)
  add_test(NAME test_cfcert_drup_check_valid_backward
    COMMAND drup_check_cf --backward ${_cfcert_drup_data_dir}/drup_xor.cnf ${_cfcert_drup_data_dir}/drup_valid.drup)
  add_test(NAME test_cfcert_drup_check_valid_forward
    COMMAND drup_check_cf --forward ${_cfcert_drup_data_dir}/drup_xor.cnf ${_cfcert_drup_data_dir}/drup_valid.drup)
  add_test(NAME test_cfcert_drup_check_invalid
    COMMAND drup_check_cf ${_cfcert_drup_data_dir}/drup_xor.cnf ${_cfcert_drup_data_dir}/drup_invalid.drup)
  set_tests_properties(test_cfcert_drup_check_invalid PROPERTIES WILL_FAIL TRUE)
  # Constant-hash variant of the DRUP suite (mirrors the C++ special
  # target test_drup_hash_collision): cf_drup.c is compiled into the
  # test executable with CF_TEST_CONSTANT_DRUP_HASH so every clause
  # hash collides and only exact literal equality can resolve
  # deletions. The cfcert_lib copy is not pulled for cf_drup symbols
  # already defined by this object.
  add_executable(test_cfcert_drup_hash tests/test_cfcert_drup.c cf_drup.c)
  target_compile_definitions(test_cfcert_drup_hash PRIVATE CF_TEST_CONSTANT_DRUP_HASH)
  target_link_libraries(test_cfcert_drup_hash PRIVATE cfcert_lib)
  set_target_properties(test_cfcert_drup_hash PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cfcert_drup_hash COMMAND test_cfcert_drup_hash)

  # Math checker (cf_math.c) unit tests: hand-written certificates from
  # tests/test_math_certificate.cpp (small4/read/max/eliminate/fanout/
  # npn/root tamper cases, first-gate floor) plus the frozen generator
  # fixtures under tests/data/math_*.math.
  add_executable(test_cfcert_math tests/test_cfcert_math.c)
  target_link_libraries(test_cfcert_math PRIVATE cfcert_lib)
  set_target_properties(test_cfcert_math PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cfcert_math COMMAND test_cfcert_math)

  # Math store + generator roundtrip tests. The store lives in csynth/
  # (placement decision in csynth/cs_math_store.h); this test compiles
  # the csynth generator/store sources and cfull/cf_tempfile.c directly
  # (the same trick cfcert_lib uses for ../cfull sources, so standalone
  # `cmake -S cfcert` keeps working) and links cfcert_lib for the
  # checker. It is deliberately not linked against synth_c_lib: in the
  # root build csynth/ is added after cfcert/, so that target does not
  # exist yet when this directory is processed.
  add_executable(test_cfcert_math_store
    tests/test_cfcert_math_store.c
    ../csynth/cs_math_store.c
    ../csynth/cs_bounds.c
    ../csynth/cs_data.c
    ../cfull/cf_tempfile.c
  )
  target_include_directories(test_cfcert_math_store PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../csynth)
  target_link_libraries(test_cfcert_math_store PRIVATE cfcert_lib)
  if(NOT MSVC)
    target_link_libraries(test_cfcert_math_store PRIVATE m)
  endif()
  set_target_properties(test_cfcert_math_store PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cfcert_math_store COMMAND test_cfcert_math_store)
  set_tests_properties(test_cfcert_math_store PROPERTIES TIMEOUT 600)

  # Cube package checker/flattener (cf_cube.c): ASCII 1/2/3 + binary
  # B1/B2/B3 roundtrips, coverage/import tamper cases, chunked log.
  add_executable(test_cfcert_cube tests/test_cfcert_cube.c)
  target_link_libraries(test_cfcert_cube PRIVATE cfcert_lib)
  set_target_properties(test_cfcert_cube PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cfcert_cube COMMAND test_cfcert_cube ${_cfcert_golden_dir})
  add_test(NAME test_cfcert_cube_certificate_valid
    COMMAND cube_certificate_cf ${_cfcert_golden_dir}/cubes-valid.cube-lrup)
  add_test(NAME test_cfcert_cube_certificate_invalid_hint
    COMMAND cube_certificate_cf ${_cfcert_golden_dir}/cubes-invalid-hint.cube-lrup)
  set_tests_properties(test_cfcert_cube_certificate_invalid_hint PROPERTIES WILL_FAIL TRUE)

  # Farkas v1 + staged v2 checker/detectors (cf_farkas.c): port of
  # tests/test_farkas.cpp intent plus malformed/cap cases, CLI parity
  # against the C++ farkas_check oracle with frozen producer goldens.
  add_executable(test_cfcert_farkas tests/test_cfcert_farkas.c)
  target_link_libraries(test_cfcert_farkas PRIVATE cfcert_lib)
  set_target_properties(test_cfcert_farkas PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cfcert_farkas COMMAND test_cfcert_farkas)
  add_test(NAME test_cfcert_farkas_cli
    COMMAND ${CMAKE_COMMAND}
            -DEXE=$<TARGET_FILE:farkas_check_cf>
            -DDATA_DIR=${CMAKE_CURRENT_SOURCE_DIR}/tests/data
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/farkas_cli.cmake)
  set_tests_properties(test_cfcert_farkas_cli PROPERTIES TIMEOUT 120)

  # Concurrent Farkas detector/checker calls vs sequential oracles
  # (F4 TLS sort contexts + cf_util CAS clocks; cfcert_grow now via
  # cfp_realloc). Threading comes from the cf_thread shim: in the
  # root build cfcert_lib's PUBLIC link to cfull_lib provides it;
  # standalone cfcert compiles ../cfull/cf_thread.c directly.
  add_executable(test_cfcert_thread tests/test_cfcert_thread.c)
  if(NOT TARGET cfull_lib)
    target_sources(test_cfcert_thread PRIVATE ../cfull/cf_thread.c)
    if(NOT MSVC)
      find_package(Threads REQUIRED)
      target_link_libraries(test_cfcert_thread PRIVATE Threads::Threads)
    endif()
  endif()
  target_link_libraries(test_cfcert_thread PRIVATE cfcert_lib)
  set_target_properties(test_cfcert_thread PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cfcert_thread COMMAND test_cfcert_thread)
  set_tests_properties(test_cfcert_thread PROPERTIES TIMEOUT 300)

  # GF(2) dependency checker (cf_gf2dep.c): port of
  # tests/test_gf2_dep_check.cpp intent plus caps, CLI parity against
  # the C++ gf2_dep_check oracle.
  add_executable(test_cfcert_gf2dep tests/test_cfcert_gf2dep.c)
  target_link_libraries(test_cfcert_gf2dep PRIVATE cfcert_lib)
  set_target_properties(test_cfcert_gf2dep PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cfcert_gf2dep COMMAND test_cfcert_gf2dep)
  add_test(NAME test_cfcert_gf2_cli
    COMMAND ${CMAKE_COMMAND}
            -DEXE=$<TARGET_FILE:gf2_dep_check_cf>
            -DDATA_DIR=${CMAKE_CURRENT_SOURCE_DIR}/tests/data
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/gf2_cli.cmake)
  set_tests_properties(test_cfcert_gf2_cli PROPERTIES TIMEOUT 120)

  # CLI parity for math_certificate_cf (exact JSON + exit codes).
  add_test(NAME test_cfcert_math_cli
    COMMAND ${CMAKE_COMMAND}
            -DEXE=$<TARGET_FILE:math_certificate_cf>
            -DDATA_DIR=${CMAKE_CURRENT_SOURCE_DIR}/tests/data
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/math_cli.cmake)
  set_tests_properties(test_cfcert_math_cli PROPERTIES TIMEOUT 120)

  # lrat_isa C glue CLI parity (cf_lrat_glue.c vs the C++ wrapper
  # oracle): goldens, corrupt/truncated rejects, cube packages,
  # stdin, usage/errors. Registered only when the lrat_isa target
  # exists (root LRAT block, or the standalone branch above), so
  # default-OFF builds carry no lrat test and stay unaffected.
  if(TARGET lrat_isa)
    add_test(NAME test_cfcert_lrat_cli
      COMMAND ${CMAKE_COMMAND}
              -DEXE=$<TARGET_FILE:lrat_isa>
              -DDATA_DIR=${_cfcert_golden_dir}
              -DFIXTURE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/tests/data
              -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/cfcert-lrat-cli-work
              -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/lrat_cli.cmake)
    set_tests_properties(test_cfcert_lrat_cli PROPERTIES TIMEOUT 120)
  endif()
endif()
