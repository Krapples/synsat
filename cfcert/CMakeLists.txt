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
# directly (no edits under cfull/); cf_cnf.c provides the cfp_* allocator
# definitions cf_dimacs.c references via cf_vec.h. IPO stays OFF, as for
# synsat_certificates, so these objects are never thinLTO bitcode.
add_library(cfcert_lib STATIC
  cf_cnf.c
  cf_util.c
  cf_lrup.c
  cf_lrup_binary.c
  cf_drup.c
  ../cfull/cf_dimacs.c
  ../cfull/cf_sha256.c
)
target_include_directories(cfcert_lib PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_CURRENT_SOURCE_DIR}/../cfull)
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
endif()
