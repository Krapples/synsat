# Vendored Kissat integration (rel-4.0.4, commit
# 8af8e56f174b778aef3aa45af9f739b2a5f492c2). See README.md in this
# directory for provenance; see ../README.md ("Kissat build recipe")
# for the vendored-build recipe that supersedes the MinGW cross-build
# when SYNSAT_KISSAT_VENDORED=ON.
#
# Upstream has no CMake and no config.h generation: its ./configure
# only substitutes compiler flags into makefile.in, and
# scripts/generate-build-header.sh emits build.h (VERSION/COMPILER/ID/
# BUILD/DIR) consumed solely by src/build.c (via -I<builddir>). This
# file reproduces exactly that: compiler flags via CMake, build.h via
# configure_file (build.h.in). src/config.h is a checked-in stub and
# is used as vendored.
#
# TU lists derive from upstream makefile.in: APPSRC = application.c
# handle.c parse.c witness.c; the library is all src/*.c sorted,
# minus main.c, minus APPSRC (88 TUs). The vendored src/ carries the
# 14-file MSVC patchset (patches/kissat-4.0.4-msvc.patchset.diff;
# zero algorithmic changes) so the same sources build with MSVC cl
# (/std:c17) and with GCC/Clang.
cmake_minimum_required(VERSION 3.20)
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  # Standalone use only (cmake -S third_party/kissat); in the root
  # synsat build this file is reached via add_subdirectory and the
  # root project governs.
  project(kissat_vendored C)
endif()

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(KISSAT_COMMIT_ID "8af8e56f174b778aef3aa45af9f739b2a5f492c2")
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" KISSAT_VERSION_RAW LIMIT_COUNT 1)
string(STRIP "${KISSAT_VERSION_RAW}" KISSAT_VERSION)
# Upstream ID comes from `git show` in a clone; the vendored tree has
# no .git, so the upstream script would emit "unknown". Pin the exact
# upstream commit instead for provenance (banner-only difference).
set(KISSAT_ID "${KISSAT_COMMIT_ID}")
set(KISSAT_COMPILER_STRING "${CMAKE_C_COMPILER_ID} ${CMAKE_C_COMPILER_VERSION}")
string(TIMESTAMP KISSAT_BUILD_DATE "%Y-%m-%d")
set(KISSAT_BUILD_STRING "${KISSAT_BUILD_DATE} ${CMAKE_HOST_SYSTEM_NAME} ${CMAKE_HOST_SYSTEM_PROCESSOR}")
set(KISSAT_SOURCE_DIR_ABS "${CMAKE_CURRENT_SOURCE_DIR}")

set(KISSAT_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
configure_file(build.h.in "${KISSAT_GENERATED_DIR}/build.h" @ONLY)

# Explicit list from the upstream makefile.in rule (no GLOB: pinned
# source set, matching the vendored src/ inventory).
set(KISSAT_LIB_SOURCES
  allocate.c analyze.c ands.c arena.c assign.c averages.c backbone.c
  backtrack.c build.c bump.c check.c classify.c clause.c collect.c colors.c
  compact.c config.c congruence.c decide.c deduce.c definition.c dense.c
  dump.c eliminate.c equivalences.c error.c extend.c factor.c fastel.c
  file.c flags.c format.c forward.c gates.c heap.c ifthenelse.c import.c
  internal.c kimits.c kitten.c krite.c learn.c logging.c lucky.c minimize.c
  mode.c options.c phases.c preprocess.c print.c probe.c profile.c promote.c
  proof.c propbeyond.c propdense.c propinitially.c proprobe.c propsearch.c
  queue.c reduce.c reluctant.c reorder.c rephase.c report.c resize.c
  resolve.c resources.c restart.c search.c shrink.c smooth.c sort.c
  statistics.c strengthen.c substitute.c sweep.c terminate.c tiers.c
  trail.c transitive.c utilities.c vector.c vivify.c walk.c warmup.c
  watch.c weaken.c)
list(TRANSFORM KISSAT_LIB_SOURCES PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/src/")

# kissat_lib: the in-process library linked by the cfull wrapper's
# IPASIR main slice (and by synsat). Not QUIET: the wrapper
# selects the quiet option at runtime (the equivalent of the helper's
# -q), which suppresses progress reports on stdout; the library
# itself stays upstream-default so the exe target below behaves like
# the upstream binary.
add_library(kissat_lib STATIC ${KISSAT_LIB_SOURCES})
target_include_directories(kissat_lib PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/src" "${KISSAT_GENERATED_DIR}")
target_compile_features(kissat_lib PRIVATE c_std_17)
# Upstream default (non-check) optimized builds define NDEBUG; mirror
# per-config (assertions stay live in Debug, as upstream --check
# builds keep them).
target_compile_definitions(kissat_lib PRIVATE
  $<$<CONFIG:Release>:NDEBUG>
  $<$<CONFIG:RelWithDebInfo>:NDEBUG>
  $<$<CONFIG:MinSizeRel>:NDEBUG>)
# Warning-level exemption (vendored TUs only): synsat's own targets
# build /W4 /WX (MSVC) or -Wall -Wextra -Werror (GCC/Clang). Upstream
# Kissat at /W4 emits 1,589 warnings in known benign classes (C4709
# comma-subscript macro idiom, C4244/C4267 conversions, deprecated-CRT
# notices) measured in the vendoring experiment; making vendored
# warnings fatal would break the build on upstream noise. Vendored
# targets therefore build /W4 without /WX on MSVC (-Wall, no -Werror,
# on GCC/Clang). synsat's own TUs are unaffected.
if(MSVC)
  target_compile_options(kissat_lib PRIVATE /W4 /WX-)
else()
  target_compile_options(kissat_lib PRIVATE -Wall)
  target_link_libraries(kissat_lib PUBLIC m)
endif()
set_target_properties(kissat_lib PROPERTIES
  INTERPROCEDURAL_OPTIMIZATION OFF
  INTERPROCEDURAL_OPTIMIZATION_RELEASE OFF
  INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO OFF)

# kissat_lib_objs: OBJECT library over the same source list (13A4).
# The root build merges these objects directly into cfull_lib
# (target_sources(... $<TARGET_OBJECTS:kissat_lib_objs>)) instead of
# PRIVATE-linking kissat_lib, so the exported synsat::cfull_lib does
# not emit a LINK_ONLY requirement on this non-exported target.
# Same compile settings as kissat_lib above; kissat_lib itself (and
# the kissat_vendored exe below) is unchanged.
add_library(kissat_lib_objs OBJECT ${KISSAT_LIB_SOURCES})
target_include_directories(kissat_lib_objs PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/src" "${KISSAT_GENERATED_DIR}")
target_compile_features(kissat_lib_objs PRIVATE c_std_17)
target_compile_definitions(kissat_lib_objs PRIVATE
  $<$<CONFIG:Release>:NDEBUG>
  $<$<CONFIG:RelWithDebInfo>:NDEBUG>
  $<$<CONFIG:MinSizeRel>:NDEBUG>)
if(MSVC)
  target_compile_options(kissat_lib_objs PRIVATE /W4 /WX-)
else()
  target_compile_options(kissat_lib_objs PRIVATE -Wall)
  target_link_libraries(kissat_lib_objs PUBLIC m)
endif()
set_target_properties(kissat_lib_objs PROPERTIES
  INTERPROCEDURAL_OPTIMIZATION OFF
  INTERPROCEDURAL_OPTIMIZATION_RELEASE OFF
  INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO OFF)

# kissat_vendored: the upstream executable (main.c + APPSRC TUs) for
# proof-emitting subprocess use. Output name is deliberately
# "kissat_vendored", NOT "kissat": build-tree auto-discovery packages
# a helper literally named kissat(.exe) beside synsat, and a vendored
# exe with that name would be silently packaged (and could shadow
# the audited helper) in vendored build trees.
add_executable(kissat_vendored
  "${CMAKE_CURRENT_SOURCE_DIR}/src/main.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/application.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/handle.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/parse.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/witness.c")
target_link_libraries(kissat_vendored PRIVATE kissat_lib)
target_compile_definitions(kissat_vendored PRIVATE
  $<$<CONFIG:Release>:NDEBUG>
  $<$<CONFIG:RelWithDebInfo>:NDEBUG>
  $<$<CONFIG:MinSizeRel>:NDEBUG>)
# Same vendored-only warning exemption as kissat_lib (above): the
# APP TUs are vendored upstream sources too.
if(MSVC)
  target_compile_options(kissat_vendored PRIVATE /W4 /WX-)
  # parse.c keeps a 1 MiB read_buffer on the stack; MSVC's default
  # 1 MiB stack reserve overflows (0xC00000FD) on any input. Link-
  # option fix only, no source change (Linux/gcc default is 8 MiB).
  target_link_options(kissat_vendored PRIVATE /STACK:8388608)
else()
  target_compile_options(kissat_vendored PRIVATE -Wall)
endif()
set_target_properties(kissat_vendored PROPERTIES
  OUTPUT_NAME kissat_vendored
  INTERPROCEDURAL_OPTIMIZATION OFF
  INTERPROCEDURAL_OPTIMIZATION_RELEASE OFF
  INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO OFF)
