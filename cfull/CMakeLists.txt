# cfull build: standalone (cmake -S cfull -B build-cfull) or via the root
# build's add_subdirectory(cfull) (SYNSAT_CFULL, default ON). The project()
# call is standalone-only so inclusion from the root synsat project does
# not shadow PROJECT_NAME/PROJECT_VERSION in this directory scope. The
# source-dir comparison is the CMake 3.20-compatible guard (no
# PROJECT_IS_TOP_LEVEL before 3.21), mirroring the root CLI-default check.
cmake_minimum_required(VERSION 3.20)
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  project(cfull C)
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

# P10 decision (cfull-portability-check report.md ss6): Clang thinLTO
# produces a bitcode archive GNU ld cannot link. Keep IPO (proven
# -2.4..-3.1% below) by linking with lld when available; otherwise
# gate IPO OFF with a warning so the build still succeeds. A user
# supplied -fuse-ld=lld in the linker flags also keeps IPO ON.
# MSVC/clang-cl are untouched (NOT MSVC guard): their IPO/LTO link
# path already works in this project.
set(CFULL_INTERPROCEDURAL_OPTIMIZATION ON)
if(NOT MSVC AND CMAKE_C_COMPILER_ID MATCHES "Clang")
  if(NOT CMAKE_EXE_LINKER_FLAGS MATCHES "fuse-ld=lld"
     AND NOT CMAKE_SHARED_LINKER_FLAGS MATCHES "fuse-ld=lld"
     AND NOT CMAKE_MODULE_LINKER_FLAGS MATCHES "fuse-ld=lld")
    find_program(CFULL_LLDLD NAMES ld.lld lld)
    if(CFULL_LLDLD)
      add_link_options(-fuse-ld=lld)
    else()
      message(WARNING "cfull: Clang thinLTO archive cannot be linked by GNU ld; disabling IPO (install ld.lld or pass -fuse-ld=lld to enable)")
      set(CFULL_INTERPROCEDURAL_OPTIMIZATION OFF)
    endif()
  endif()
endif()

add_library(cfull_lib STATIC
  cf_propagate.c
  cf_solver.c
  cf_dimacs.c
  cf_sha256.c
  cf_decompress.c
  cf_tempfile.c
  cf_mt64.c
)
target_include_directories(cfull_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
if(NOT MSVC)
  target_link_libraries(cfull_lib PUBLIC m)
endif()
# IPO ON (cfull-diag gated fix, Temp/opencode/cfulldiag/report.md): with
# IPO OFF the cross-TU helpers cf_literal_index_of/cf_solver_is_interrupted
# stay real CALLs in cf_propagate's hot loop (asm-verified); IPO-on vs
# IPO-off paired bench: SDP106 -2.44%, Medium -3.08%, mrpp -2.72%.
set_target_properties(cfull_lib PROPERTIES
  INTERPROCEDURAL_OPTIMIZATION ${CFULL_INTERPROCEDURAL_OPTIMIZATION}
  OUTPUT_NAME cfull_lib
)
if(MSVC)
  target_compile_options(cfull_lib PRIVATE /std:c17 /W4 /WX)
else()
  target_compile_options(cfull_lib PRIVATE -std=c17 -Wall -Wextra -Werror)
endif()

add_executable(synsat_cfull cf_main.c)
target_link_libraries(synsat_cfull PRIVATE cfull_lib)
# POSIX --time-limit watchdog (cf_main.c pthread_create/nanosleep):
# Threads::Threads supplies -pthread for pre-glibc-2.34 toolchains where
# pthread_create lives outside libc; on newer glibc it is a harmless
# no-op link-wise. MSVC/clang-cl keep the _beginthreadex path, untouched.
if(NOT MSVC)
  find_package(Threads REQUIRED)
  target_link_libraries(synsat_cfull PRIVATE Threads::Threads)
endif()
# Output name: the C solver IS synsat by default (root build with
# SYNSAT_CPP_SOLVER OFF, or a standalone cfull build where the option is
# undefined). Only when the legacy C++ solver is built as synsat_cpp
# (SYNSAT_CPP_SOLVER=ON) does this executable keep its internal name
# synsat_cfull.exe. The target name itself stays synsat_cfull.
if(SYNSAT_CPP_SOLVER)
  set(_cfull_output_name synsat_cfull)
else()
  set(_cfull_output_name synsat)
endif()
set_target_properties(synsat_cfull PROPERTIES
  OUTPUT_NAME ${_cfull_output_name}
  INTERPROCEDURAL_OPTIMIZATION ${CFULL_INTERPROCEDURAL_OPTIMIZATION}
)

include(CTest)
if(BUILD_TESTING)
  add_executable(test_cf_unit tests/test_cf_unit.c
                              tests/test_propagate_oracle.c
                              tests/test_extra_oracle.c)
  target_link_libraries(test_cf_unit PRIVATE cfull_lib)
  set_target_properties(test_cf_unit PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cf_unit COMMAND test_cf_unit)
  add_executable(test_cf_oom tests/test_cf_oom.c)
  target_link_libraries(test_cf_oom PRIVATE cfull_lib)
  set_target_properties(test_cf_oom PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cf_oom COMMAND test_cf_oom)
  add_executable(test_cf_io tests/test_cf_io.c)
  target_link_libraries(test_cf_io PRIVATE cfull_lib)
  set_target_properties(test_cf_io PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cf_io COMMAND test_cf_io)
  add_executable(test_cf_incremental tests/test_cf_incremental.c)
  target_link_libraries(test_cf_incremental PRIVATE cfull_lib)
  set_target_properties(test_cf_incremental PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cf_incremental COMMAND test_cf_incremental)
endif()
