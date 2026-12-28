cmake_minimum_required(VERSION 3.20)

# GPU targets were archived out of this repo (../synsat-archive/attic/gpu,
# sibling directory); no CUDA options remain in the default build.

project(synsat VERSION 0.10.0 LANGUAGES C)

# HM6 static MSVC runtime (/MT): PROTOTYPE-ONLY opt-in, default OFF.
# Promotion to the MSVC-cl default was REJECTED by the owner-arranged
# independent review c6m6-g3-panel-review
# (Temp/opencode/c6m6g3review/report.md): HM6 failed the docs/EVIDENCE.md
# moratorium >=20% bar on every variant (common-solved wall median -8.71%,
# warm -7.72%, propagate_ns -1.27%) despite passing the no-regression
# items. Do not present -DSYNSAT_MSVC_STATIC_RUNTIME=ON (arm M6, see
# Temp/opencode/c6m6hybrid/report.md) as a promoted default. A
# user-supplied -DCMAKE_MSVC_RUNTIME_LIBRARY wins; clang-cl builds are
# unaffected (compiler-id guard below).
option(SYNSAT_MSVC_STATIC_RUNTIME
  "Static MSVC runtime (/MT) for MSVC-cl builds (HM6 prototype-only opt-in; promotion rejected - see top of CMakeLists.txt)" OFF)
if(MSVC AND CMAKE_C_COMPILER_ID STREQUAL "MSVC" AND SYNSAT_MSVC_STATIC_RUNTIME
   AND NOT DEFINED CMAKE_MSVC_RUNTIME_LIBRARY)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded" CACHE STRING
    "MSVC runtime library (HM6 prototype-only opt-in via SYNSAT_MSVC_STATIC_RUNTIME; see top of CMakeLists.txt)")
endif()

# Library consumers (find_package / FetchContent) get the libraries only:
# the CLI executables default ON only for a top-level build. CMake 3.20
# has no PROJECT_IS_TOP_LEVEL, hence the source-dir comparison.
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  set(_synsat_default_cli ON)
else()
  set(_synsat_default_cli OFF)
endif()
option(SYNSAT_BUILD_CLI "Build the synsat command-line executables" ${_synsat_default_cli})

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

# Generated <synsat/version.h> (SYNSAT_VERSION_* from PROJECT_VERSION).
set(SYNSAT_GENERATED_INCLUDE_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/cmake/synsat_version.h.in"
  "${SYNSAT_GENERATED_INCLUDE_DIR}/synsat/version.h"
  @ONLY)

# Installed headers, flat under include/synsat/. See docs/LIBRARY_API.md
# for the classification of every header; internal headers not listed
# here are deliberately not installed.
# 13A4 header lists: the C API header (plus the generated version.h,
# installed separately below) is public; every cfull/cf_*.h,
# cfcert/cf_*.h and csynth/cs_*.h header is a component header.
# csynth/cs_data.h stays internal (not installed).
set(SYNSAT_PUBLIC_HEADER_FILES
  "${CMAKE_CURRENT_SOURCE_DIR}/bindings/synsat_c_api.h")
set(SYNSAT_COMPONENT_HEADER_FILES
  "${CMAKE_CURRENT_SOURCE_DIR}/cfull/cf_allocator.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfull/cf_binary_factor.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfull/cf_competitive.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfull/cf_cube_search.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfull/cf_decompress.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfull/cf_dimacs.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfull/cf_external.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfull/cf_feature_transform.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfull/cf_inprocess.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfull/cf_kissat_wrapper.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfull/cf_lp_guide.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfull/cf_memory_info.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfull/cf_mt64.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfull/cf_options.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfull/cf_propagate.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfull/cf_registry.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfull/cf_sha256.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfull/cf_solver.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfull/cf_stats.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfull/cf_symmetry.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfull/cf_tempfile.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfull/cf_thread.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfull/cf_vec.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfull/cf_xor_gauss.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfcert/cf_check_proof.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfcert/cf_cnf.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfcert/cf_cube.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfcert/cf_drup.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfcert/cf_farkas.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfcert/cf_gf2dep.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfcert/cf_lrat_glue.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfcert/cf_lrup.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfcert/cf_lrup_binary.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfcert/cf_lrup_log.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfcert/cf_math.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/cfcert/cf_util.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/csynth/cs_aiger.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/csynth/cs_bounds.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/csynth/cs_constructive.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/csynth/cs_math_store.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/csynth/cs_multi.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/csynth/cs_synth.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/csynth/cs_synthesis.h")

# Git provenance for `synsat --version` (injected into the synsat target
# below): the HEAD hash at configure time, or "unknown" when git is
# absent or fails.
set(SYNSAT_GIT_HASH "unknown")
find_program(_synsat_git NAMES git)
if(_synsat_git)
  execute_process(
    COMMAND ${_synsat_git} rev-parse HEAD
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE _synsat_git_hash
    OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE _synsat_git_result
    ERROR_QUIET)
  if(_synsat_git_result EQUAL 0 AND _synsat_git_hash)
    set(SYNSAT_GIT_HASH "${_synsat_git_hash}")
  endif()
endif()

# Build:  cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
#         cmake --build build
# Test:   ctest --test-dir build --output-on-failure
# The propagate hot core (cfull/cf_propagate.c) is
# C17 on both supported toolchains: MSVC cl /std:c17 and clang-cl
# /std:c17 (see build.ps1 -ClangCl).
set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

if(MSVC)
  add_compile_options(
    $<$<COMPILE_LANGUAGE:C>:/W4>)
else()
  add_compile_options(
    $<$<COMPILE_LANGUAGE:C>:-Wall>
    $<$<COMPILE_LANGUAGE:C>:-Wextra>)
endif()

# Link-time optimization (MSVC /GL + /LTCG, -flto elsewhere) for optimized
# builds, where the toolchain supports it. It changes code generation only,
# never search behavior.
option(SYNSAT_IPO "Enable link-time optimization in Release builds" ON)
if(SYNSAT_IPO)
  include(CheckIPOSupported)
  check_ipo_supported(RESULT _synsat_ipo_supported OUTPUT _synsat_ipo_output LANGUAGES C)
  if(_synsat_ipo_supported)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO ON)
  else()
    message(STATUS "synsat: link-time optimization unavailable: ${_synsat_ipo_output}")
  endif()
endif()

# 13A3: the C++ core/certificates libraries are deleted; the C
# libraries (cfull_lib/cfcert_lib/synth_c_lib) are defined by the
# unconditional add_subdirectory(cfull/cfcert/csynth) below.

# Optional native .xz input via liblzma (cfull/cf_decompress.c in
# cfull_lib). Default OFF: the default build stays dependency-free and
# behaviour-identical (.xz detected and rejected with the remedy
# message). When ON, liblzma is required at configure time (never a
# silent reject-only build); supply e.g. vcpkg liblzma:x64-windows-static
# or the distro liblzma-dev package. cfull_lib links
# LibLZMA::LibLZMA and gets the SYNSAT_HAVE_LIBLZMA define when ON; the
# cfull_lib define/link lines live in cfull/CMakeLists.txt because the
# cfull_lib target is only created by the add_subdirectory(cfull) below
# (after this block), while find_package + the Windows DLL-bundling
# probe + install rule stay here.
option(SYNSAT_WITH_XZ "Read .xz-compressed CNF natively via liblzma (default OFF; plain/gzip unaffected)" OFF)
# 13A3: the former CFULL/CPP_SOLVER options are deleted. The C solver
# IS synsat (target synsat in cfull/, synsat.exe by default) and the
# C++ solver is gone; add_subdirectory(cfull/cfcert/csynth) below is
# unconditional. Passing either former option now has no effect
# (unused cache variable).
# Vendored Kissat 4.0.4 (third_party/kissat/, rel-4.0.4 @ 8af8e56 with
# the 14-file MSVC patchset applied in-tree; see
# third_party/kissat/README.md). Default OFF: the build is then
# unchanged and the kissat-wrapper main slice resolves the external
# helper by discovery exactly as today. ON builds kissat_lib +
# kissat_vendored and enables the in-process IPASIR main slice in
# cf_kissat_wrapper.c (SYNSAT_HAVE_KISSAT_LIB); proof-emitting lanes
# stay on the helper binary.
option(SYNSAT_KISSAT_VENDORED "Build vendored Kissat 4.0.4 lib+exe and enable the in-process IPASIR kissat-wrapper main slice (default OFF)" OFF)
if(SYNSAT_WITH_XZ)
  find_package(LibLZMA 5.2 REQUIRED)
  message(STATUS "synsat: native .xz input enabled (LibLZMA ${LIBLZMA_VERSION})")
  # Windows shipping: a shared liblzma must be installed beside synsat.exe
  # or the loader fails on a machine without liblzma. The imported
  # target's file is a .lib in both provisioned layouts -- FindLibLZMA
  # module (IMPORTED_LOCATION=<prefix>/lib/lzma.lib, dynamic SDK) and
  # vcpkg (IMPORTED_LOCATION_RELEASE=.../lib/lzma.lib, UNKNOWN_LIBRARY,
  # static): verified by probe that $<TARGET_FILE:LibLZMA::LibLZMA> is
  # the .lib in both, so it cannot locate the runtime DLL by itself.
  # Probe IMPORTED_LOCATION*/IMPORTED_IMPLIB* (following an INTERFACE
  # wrapper such as vcpkg's LibLZMA::LibLZMA -> liblzma::liblzma) plus
  # LIBLZMA_LIBRARY*: a .dll location is taken directly; a .lib location
  # contributes a same-stem or liblzma*.dll sibling from its own
  # directory or ../bin only when such a file exists. Release locations
  # are probed before Debug and DLLs are de-duplicated by basename. A
  # static .lib has no sibling DLL, contributes nothing, never errors.
  set(_synsat_liblzma_runtime_dlls "")
  if(WIN32)
    set(_synsat_liblzma_probe_targets LibLZMA::LibLZMA liblzma::liblzma)
    set(_synsat_liblzma_probe_seen "")
    set(_synsat_liblzma_import_files "")
    foreach(_synsat_liblzma_var LIBLZMA_LIBRARY_RELEASE LIBLZMA_LIBRARY
        LIBLZMA_LIBRARY_DEBUG LIBLZMA_LIBRARIES)
      foreach(_synsat_liblzma_file IN LISTS ${_synsat_liblzma_var})
        if(_synsat_liblzma_file
           AND NOT _synsat_liblzma_file MATCHES "^(optimized|debug|general)$"
           AND NOT _synsat_liblzma_file MATCHES "-NOTFOUND$")
          list(APPEND _synsat_liblzma_import_files "${_synsat_liblzma_file}")
        endif()
      endforeach()
    endforeach()
    while(_synsat_liblzma_probe_targets)
      list(GET _synsat_liblzma_probe_targets 0 _synsat_liblzma_target)
      list(REMOVE_AT _synsat_liblzma_probe_targets 0)
      if(NOT TARGET ${_synsat_liblzma_target}
         OR _synsat_liblzma_target IN_LIST _synsat_liblzma_probe_seen)
        continue()
      endif()
      list(APPEND _synsat_liblzma_probe_seen "${_synsat_liblzma_target}")
      foreach(_synsat_liblzma_prop
          IMPORTED_LOCATION_RELEASE IMPORTED_LOCATION_RELWITHDEBINFO
          IMPORTED_LOCATION_MINSIZEREL IMPORTED_LOCATION
          IMPORTED_LOCATION_DEBUG
          IMPORTED_IMPLIB_RELEASE IMPORTED_IMPLIB_RELWITHDEBINFO
          IMPORTED_IMPLIB_MINSIZEREL IMPORTED_IMPLIB IMPORTED_IMPLIB_DEBUG)
        get_target_property(_synsat_liblzma_value
          ${_synsat_liblzma_target} ${_synsat_liblzma_prop})
        if(_synsat_liblzma_value
           AND NOT _synsat_liblzma_value MATCHES "-NOTFOUND$")
          foreach(_synsat_liblzma_file IN LISTS _synsat_liblzma_value)
            list(APPEND _synsat_liblzma_import_files "${_synsat_liblzma_file}")
          endforeach()
        endif()
      endforeach()
      get_target_property(_synsat_liblzma_iface
        ${_synsat_liblzma_target} INTERFACE_LINK_LIBRARIES)
      if(_synsat_liblzma_iface
         AND NOT _synsat_liblzma_iface MATCHES "-NOTFOUND$")
        foreach(_synsat_liblzma_link IN LISTS _synsat_liblzma_iface)
          if(_synsat_liblzma_link MATCHES "::"
             AND TARGET ${_synsat_liblzma_link}
             AND NOT _synsat_liblzma_link IN_LIST _synsat_liblzma_probe_seen)
            list(APPEND _synsat_liblzma_probe_targets "${_synsat_liblzma_link}")
          endif()
        endforeach()
      endif()
    endwhile()
    set(_synsat_liblzma_dll_basenames "")
    foreach(_synsat_liblzma_file IN LISTS _synsat_liblzma_import_files)
      if(NOT EXISTS "${_synsat_liblzma_file}")
        continue()
      endif()
      string(TOLOWER "${_synsat_liblzma_file}" _synsat_liblzma_lower)
      set(_synsat_liblzma_candidates "")
      if(_synsat_liblzma_lower MATCHES "\\.dll$")
        set(_synsat_liblzma_candidates "${_synsat_liblzma_file}")
      elseif(_synsat_liblzma_lower MATCHES "\\.lib$")
        get_filename_component(_synsat_liblzma_dir
          "${_synsat_liblzma_file}" DIRECTORY)
        get_filename_component(_synsat_liblzma_stem
          "${_synsat_liblzma_file}" NAME_WE)
        if(EXISTS "${_synsat_liblzma_dir}/${_synsat_liblzma_stem}.dll")
          list(APPEND _synsat_liblzma_candidates
            "${_synsat_liblzma_dir}/${_synsat_liblzma_stem}.dll")
        endif()
        foreach(_synsat_liblzma_search_dir
            "${_synsat_liblzma_dir}" "${_synsat_liblzma_dir}/../bin")
          file(GLOB _synsat_liblzma_found
            "${_synsat_liblzma_search_dir}/liblzma*.dll")
          list(APPEND _synsat_liblzma_candidates ${_synsat_liblzma_found})
        endforeach()
      endif()
      foreach(_synsat_liblzma_dll IN LISTS _synsat_liblzma_candidates)
        get_filename_component(_synsat_liblzma_dll_name
          "${_synsat_liblzma_dll}" NAME)
        if(NOT _synsat_liblzma_dll_name IN_LIST _synsat_liblzma_dll_basenames
           AND NOT _synsat_liblzma_dll IN_LIST _synsat_liblzma_runtime_dlls)
          list(APPEND _synsat_liblzma_dll_basenames "${_synsat_liblzma_dll_name}")
          list(APPEND _synsat_liblzma_runtime_dlls "${_synsat_liblzma_dll}")
        endif()
      endforeach()
    endforeach()
    if(_synsat_liblzma_runtime_dlls)
      message(STATUS
        "synsat: shared liblzma runtime DLL(s) to bundle beside synsat.exe: ${_synsat_liblzma_runtime_dlls}")
    else()
      message(STATUS
        "synsat: no shared liblzma runtime DLL beside the imported library (static liblzma); nothing to bundle")
    endif()
  endif()
endif()

# Opt-in shared C API library for ctypes/Python consumers
# (bindings/python/). Phase 10a: the C implementation
# bindings/synsat_c_api.c over cfull_lib, compiled with
# SYNSAT_BUILD_DLL (which synsat_c_api.h ranks above SYNSAT_STATIC)
# so exactly the 30 C API symbols are exported on Windows. cfull_lib
# is created later by add_subdirectory(cfull) below; the forward
# target reference resolves at generate time. Default OFF: the
# default build is unchanged.
option(SYNSAT_BUILD_SHARED_C_API "Build synsat_c_api_shared, the shared-library build of bindings/synsat_c_api.c over cfull_lib (for bindings/python/)" OFF)
if(SYNSAT_BUILD_SHARED_C_API)
  # cfull_lib is created by add_subdirectory(cfull) further below;
  # PIC must be decided before that target exists so its objects can
  # link into this shared library on Linux.
  set(CMAKE_POSITION_INDEPENDENT_CODE ON)
  add_library(synsat_c_api_shared SHARED bindings/synsat_c_api.c)
  add_library(synsat::synsat_c_api_shared ALIAS synsat_c_api_shared)
  target_include_directories(synsat_c_api_shared PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/cfull>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/bindings>
    $<BUILD_INTERFACE:${SYNSAT_GENERATED_INCLUDE_DIR}>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/synsat>)
  target_link_libraries(synsat_c_api_shared PRIVATE cfull_lib)
  target_compile_definitions(synsat_c_api_shared PRIVATE SYNSAT_BUILD_DLL)
  target_compile_features(synsat_c_api_shared PRIVATE c_std_17)
  set_target_properties(synsat_c_api_shared PROPERTIES
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR})
endif()

# 13A4: static C API library (the C API symbols formerly in the
# deleted C++ core). PUBLIC SYNSAT_STATIC makes SYNSAT_API empty for
# static consumers (synsat_c_api.h ranks SYNSAT_BUILD_DLL above it,
# so the shared target above still exports its symbols). cfull_lib
# is created by add_subdirectory(cfull) further below; the forward
# target reference resolves at generate time.
add_library(synsat_c_api STATIC bindings/synsat_c_api.c)
add_library(synsat::synsat_c_api ALIAS synsat_c_api)
target_include_directories(synsat_c_api PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/cfull>
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/bindings>
  $<BUILD_INTERFACE:${SYNSAT_GENERATED_INCLUDE_DIR}>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/synsat>)
target_link_libraries(synsat_c_api PUBLIC cfull_lib)
target_compile_definitions(synsat_c_api PUBLIC SYNSAT_STATIC)
target_compile_features(synsat_c_api PRIVATE c_std_17)

# 13A3: the former WERROR option is deleted (the C libraries already
# build /W4 /WX or -Werror directory-wide in their own CMakeLists;
# passing it now is a harmless unused cache variable until 13D
# removes it from ci.yml), as is the synsat_program helper that
# linked the deleted C++ core.

if(SYNSAT_BUILD_CLI)
# 13A3: the C++ solver/synthesizer/generator executables are deleted;
# the C synsat/synsat_synth/enumerate_* targets come from
# cfull/csynth below.

# The Isabelle/HOL-verified LRUP checker (lammich/lrat_isa). Its exported
# lrat_isa_export.ll is kept byte-for-byte unchanged and compiled by clang, so
# the target is opt-in:
#   -DSYNSAT_BUILD_LRAT_ISA=ON -DSYNSAT_LRAT_ISA_CLANG=<path to clang.exe>
# Phase 12: the wrapper is now the C17 glue in cfcert/cf_lrat_glue.c
# (mmap CNF, fread_from_proof callback, --cube-lrup via the cfcert cube
# flattener), linked against cfcert_lib.
# The retained export copy used here lives in cfcert/lrat_isa/.
# This block is the only lrat_isa executable target in the
# root build (cfcert/CMakeLists.txt mirrors it for standalone cfcert
# builds only).
option(SYNSAT_BUILD_LRAT_ISA
  "Build the verified lrat_isa LRUP checker from its checked-in LLVM export" OFF)
set(SYNSAT_LRAT_ISA_CLANG "" CACHE FILEPATH "clang used to compile the lrat_isa LLVM export")
if(SYNSAT_BUILD_LRAT_ISA)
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
  set(_lrat_isa_llvm "${CMAKE_CURRENT_SOURCE_DIR}/cfcert/lrat_isa/lrat_isa_export.ll")
  if(WIN32)
    set(_lrat_isa_object "${CMAKE_CURRENT_BINARY_DIR}/lrat_isa_export.obj")
    set(_lrat_isa_target --target=x86_64-pc-windows-msvc)
  else()
    set(_lrat_isa_object "${CMAKE_CURRENT_BINARY_DIR}/lrat_isa_export.o")
    set(_lrat_isa_target)
  endif()
  add_custom_command(
    OUTPUT "${_lrat_isa_object}"
    COMMAND "${SYNSAT_LRAT_ISA_CLANG}" ${_lrat_isa_target}
            -Wno-override-module -c -O3 "${_lrat_isa_llvm}" -o "${_lrat_isa_object}"
    DEPENDS "${_lrat_isa_llvm}"
    COMMENT "Compiling the checked-in lrat_isa LLVM export"
    VERBATIM)
  set_source_files_properties("${_lrat_isa_object}"
    PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
  # C glue (Phase 12): cf_lrat_glue.c carries main() +
  # fread_from_proof; lib_isabelle_llvm.c is the upstream pure-C
  # runtime (its old .cpp wrapper existed only to compile it as C++);
  # cfull/cf_tempfile.c is compiled in directly (the cube-mode
  # exclusive temp proof), as cfcert's math-store test does. The
  # cfcert_lib link is a forward reference: add_subdirectory(cfcert)
  # below creates cfcert_lib.
  add_executable(lrat_isa
    cfcert/cf_lrat_glue.c
    cfcert/lrat_isa/lib_isabelle_llvm.c
    cfull/cf_tempfile.c
    "${_lrat_isa_object}")
  target_include_directories(lrat_isa PRIVATE
    cfcert
    cfcert/lrat_isa
    cfull)
  target_link_libraries(lrat_isa PRIVATE cfcert_lib)
  target_compile_features(lrat_isa PRIVATE c_std_17)
  target_compile_options(lrat_isa PRIVATE
    $<$<COMPILE_LANG_AND_ID:C,MSVC>:/WX>
    $<$<COMPILE_LANG_AND_ID:C,GNU,Clang,AppleClang>:-Werror>)
  # Links the clang-compiled .obj, which is not an LTO object.
  set_target_properties(lrat_isa PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION FALSE)
endif()
endif()  # SYNSAT_BUILD_CLI

# 13A3: the C directories are added unconditionally (the former
# CFULL option is deleted).
if(SYNSAT_KISSAT_VENDORED)
  add_subdirectory(third_party/kissat)
endif()
add_subdirectory(cfull)
if(SYNSAT_KISSAT_VENDORED)
  # After add_subdirectory(cfull): synsat exists. The IPASIR
  # slice itself lives in cf_kissat_wrapper.c inside cfull_lib, so
  # the definition must reach cfull_lib; synsat carries the
  # definition too so a cf_main.c call site can use it.
  # 13A4 export: the kissat objects are merged directly into
  # cfull_lib instead of PRIVATE-linking the non-exported
  # kissat_lib (an exported LINK_ONLY:kissat_lib requirement would
  # break find_package consumers). synsat and the cfull tests get
  # the IPASIR symbols from the cfull_lib archive members; the
  # kissat_vendored exe still links the kissat_lib archive for
  # subprocess use.
  target_compile_definitions(synsat PRIVATE SYNSAT_HAVE_KISSAT_LIB=1)
  target_compile_definitions(cfull_lib PRIVATE SYNSAT_HAVE_KISSAT_LIB=1)
  target_include_directories(cfull_lib PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/kissat/src"
    "${CMAKE_CURRENT_BINARY_DIR}/third_party/kissat/generated")
  target_sources(cfull_lib PRIVATE $<TARGET_OBJECTS:kissat_lib_objs>)
endif()
add_subdirectory(cfcert)
add_subdirectory(csynth)

# Phase 10b: the satsuma/kissat helper-packaging blocks that used to
# attach POST_BUILD copies to the former C++ synsat target now live in
# cfull/CMakeLists.txt beside the synsat target they copy to
# (add_custom_command(TARGET ...) must run in the target's own
# directory; synsat is created by add_subdirectory(cfull), so a
# root-scope attach is a configure error). The cache variables
# (SYNSAT_SATSUMA_EXE/SYNSAT_KISSAT_EXE), auto-discovery, warnings and
# copy destinations are unchanged.

include(CTest)

# GPU SLS/hybrid/CSR targets archived out of tree with attic/ (see
# EVIDENCE.md attic relocation entry); no CUDA dependency in this build.

if(BUILD_TESTING)
if(SYNSAT_BUILD_CLI)
# Solver CLI script (tiny CNF probes against synsat + lrup_check).
#
# Split into per-section subtests so an ASan Debug timeout is attributable
# to one workload instead of the whole 2100-line script. Same assertions
# as the former single test_solver_cli, partitioned only (SUBTEST selection
# in tests/solver_cli.cmake; unset runs all sections in order):
#   _basic     usage errors, competitive proof, A2 trust_tier / proof
#              timing / enc_* summary, R4a --require-proof alias
#   _fence     R1 fence-don't-refuse transform/proof combinations
#   _verdict   typed-verdict provenance matrix + golden formula ids
#   _lanes     elimsub + kissat lane / proof-lane / seed-lane gates
#              (incl. the beside-solver guarded real-kissat smoke)
#   _conflicts DIMACS '%' trailer + --conflicts cap / seed determinism
#   _phases    --initial-phases seeding + fenced-mode refusals
#   _kwrapper  kissat-wrapper gate + GF(2) slice proof-by-default
#   _diagnose  --diagnose scout report
#   _retain    Step-1 Farkas cert retain (v1/staged/weighted) + dispatch
#   _gf2       GF(2) builder retain races on the frozen30 instances
#              (incl. the two deliberate --time-limit 5 UNKNOWN runs)
#              and GF(2) under --proof
#   _dense     R12 dense-cap diagnostic + R6 .xz input
# Each subtest uses its own work directory (solver_cli_<name> under the
# binary dir), so the split entries are parallel-safe. TIMEOUTs are sized
# from local VS2026 Release per-subtest timings (basic 0.80 s, fence
# 0.56 s, verdict 0.39 s, lanes 0.64 s, conflicts 0.24 s, phases 0.30 s,
# kwrapper 0.46 s, diagnose 0.12 s, retain 0.47 s, dense 0.52 s, gf2
# 12.09 s serial): the small subtests are dominated by per-launch
# solver/lrup_check process startup (182 execute_process sites across
# the script, more with loop iterations), which is what ASan Debug
# makes expensive, while _gf2 is dominated by the two fixed
# --time-limit 5 runs (10 s of wall time that does not scale with ASan)
# plus the frozen prim/super races. The whole script took ~120 s
# borderline under GitHub ASan+UBSan Debug (vs ~21 s local Release for
# the monolith), so each cap is set above even that former whole-script
# time -- 180 s generally, 300 s for _gf2 -- giving every subtest
# comfortably more than its expected ASan section time.
# 13A3 ungating: every solver_cli section now runs against the C
# solver target synsat (scripts unchanged; they take SOLVER/LRUP_CHECK).
add_test(NAME test_solver_cli_basic
  COMMAND ${CMAKE_COMMAND} -DSOLVER=$<TARGET_FILE:synsat>
          -DLRUP_CHECK=$<TARGET_FILE:lrup_check>
          -DSYNSAT_WITH_XZ=${SYNSAT_WITH_XZ}
          -DSUBTEST=basic
          -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/solver_cli.cmake)
set_tests_properties(test_solver_cli_basic PROPERTIES TIMEOUT 180 LABELS synsat)
add_test(NAME test_solver_cli_fence
  COMMAND ${CMAKE_COMMAND} -DSOLVER=$<TARGET_FILE:synsat>
          -DLRUP_CHECK=$<TARGET_FILE:lrup_check>
          -DSYNSAT_WITH_XZ=${SYNSAT_WITH_XZ}
          -DSUBTEST=fence
          -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/solver_cli.cmake)
set_tests_properties(test_solver_cli_fence PROPERTIES TIMEOUT 180 LABELS synsat)
add_test(NAME test_solver_cli_verdict
  COMMAND ${CMAKE_COMMAND} -DSOLVER=$<TARGET_FILE:synsat>
          -DLRUP_CHECK=$<TARGET_FILE:lrup_check>
          -DSYNSAT_WITH_XZ=${SYNSAT_WITH_XZ}
          -DSUBTEST=verdict
          -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/solver_cli.cmake)
set_tests_properties(test_solver_cli_verdict PROPERTIES TIMEOUT 180 LABELS synsat)
add_test(NAME test_solver_cli_lanes
  COMMAND ${CMAKE_COMMAND} -DSOLVER=$<TARGET_FILE:synsat>
          -DLRUP_CHECK=$<TARGET_FILE:lrup_check>
          -DSYNSAT_WITH_XZ=${SYNSAT_WITH_XZ}
          -DSUBTEST=lanes
          -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/solver_cli.cmake)
set_tests_properties(test_solver_cli_lanes PROPERTIES TIMEOUT 180 LABELS synsat)
add_test(NAME test_solver_cli_conflicts
  COMMAND ${CMAKE_COMMAND} -DSOLVER=$<TARGET_FILE:synsat>
          -DLRUP_CHECK=$<TARGET_FILE:lrup_check>
          -DSYNSAT_WITH_XZ=${SYNSAT_WITH_XZ}
          -DSUBTEST=conflicts
          -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/solver_cli.cmake)
set_tests_properties(test_solver_cli_conflicts PROPERTIES TIMEOUT 180 LABELS synsat)
add_test(NAME test_solver_cli_phases
  COMMAND ${CMAKE_COMMAND} -DSOLVER=$<TARGET_FILE:synsat>
          -DLRUP_CHECK=$<TARGET_FILE:lrup_check>
          -DSYNSAT_WITH_XZ=${SYNSAT_WITH_XZ}
          -DSUBTEST=phases
          -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/solver_cli.cmake)
set_tests_properties(test_solver_cli_phases PROPERTIES TIMEOUT 180 LABELS synsat)
add_test(NAME test_solver_cli_kwrapper
  COMMAND ${CMAKE_COMMAND} -DSOLVER=$<TARGET_FILE:synsat>
          -DLRUP_CHECK=$<TARGET_FILE:lrup_check>
          -DSYNSAT_WITH_XZ=${SYNSAT_WITH_XZ}
          -DSUBTEST=kwrapper
          -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/solver_cli.cmake)
set_tests_properties(test_solver_cli_kwrapper PROPERTIES TIMEOUT 180 LABELS synsat)
add_test(NAME test_solver_cli_diagnose
  COMMAND ${CMAKE_COMMAND} -DSOLVER=$<TARGET_FILE:synsat>
          -DLRUP_CHECK=$<TARGET_FILE:lrup_check>
          -DSYNSAT_WITH_XZ=${SYNSAT_WITH_XZ}
          -DSUBTEST=diagnose
          -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/solver_cli.cmake)
set_tests_properties(test_solver_cli_diagnose PROPERTIES TIMEOUT 180 LABELS synsat)
add_test(NAME test_solver_cli_retain
  COMMAND ${CMAKE_COMMAND} -DSOLVER=$<TARGET_FILE:synsat>
          -DLRUP_CHECK=$<TARGET_FILE:lrup_check>
          -DSYNSAT_WITH_XZ=${SYNSAT_WITH_XZ}
          -DSUBTEST=retain
          -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/solver_cli.cmake)
set_tests_properties(test_solver_cli_retain PROPERTIES TIMEOUT 180 LABELS synsat)
add_test(NAME test_solver_cli_gf2
  COMMAND ${CMAKE_COMMAND} -DSOLVER=$<TARGET_FILE:synsat>
          -DLRUP_CHECK=$<TARGET_FILE:lrup_check>
          -DSYNSAT_WITH_XZ=${SYNSAT_WITH_XZ}
          -DSUBTEST=gf2
          -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/solver_cli.cmake)
set_tests_properties(test_solver_cli_gf2 PROPERTIES TIMEOUT 300 LABELS synsat)
add_test(NAME test_solver_cli_dense
  COMMAND ${CMAKE_COMMAND} -DSOLVER=$<TARGET_FILE:synsat>
          -DLRUP_CHECK=$<TARGET_FILE:lrup_check>
          -DSYNSAT_WITH_XZ=${SYNSAT_WITH_XZ}
          -DSUBTEST=dense
          -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/solver_cli.cmake)
set_tests_properties(test_solver_cli_dense PROPERTIES TIMEOUT 180 LABELS synsat)
# 13A3: the root test_synthesis_cli / test_synthesis_bundle_*
# registrations are retired; the csynth cs_* equivalents
# (cs_cli/cs_synthesis_cli/test_synthesis_bundle_k9/k8 against
# the C synsat_synth) are the surviving suites.
add_test(NAME test_detector_prologue
  COMMAND ${CMAKE_COMMAND} -DSOLVER=$<TARGET_FILE:synsat>
          -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/detector_prologue.cmake)
set_tests_properties(test_detector_prologue PROPERTIES TIMEOUT 120 LABELS synsat)
endif()  # SYNSAT_BUILD_CLI: CLI-script tests above need the executables
find_package(Python3 COMPONENTS Interpreter QUIET)
# test_differential_audit and test_proof_trust_corpus locate the solver
# by the hardcoded file name "synsat" (+ checker exes) inside the given
# directory; a staging directory presents the C solver/checkers under
# those names for these two tests (13A3: unconditional synsat_test_bin,
# Python3-gated only).
if(Python3_Interpreter_FOUND)
  if(WIN32)
    set(_synsat_test_exe_suffix ".exe")
  else()
    set(_synsat_test_exe_suffix "")
  endif()
  set(_synsat_test_dir "${CMAKE_CURRENT_BINARY_DIR}/solver_test_bin")
  set(_synsat_test_staged_outputs "")
  set(_synsat_test_staged_copies "")
  foreach(_synsat_test_staged synsat lrup_check cube_certificate
          drup_check farkas_check gf2_dep_check)
    list(APPEND _synsat_test_staged_outputs
      "${_synsat_test_dir}/${_synsat_test_staged}${_synsat_test_exe_suffix}")
    list(APPEND _synsat_test_staged_copies
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
              $<TARGET_FILE:${_synsat_test_staged}>
              "${_synsat_test_dir}/${_synsat_test_staged}${_synsat_test_exe_suffix}")
  endforeach()
  if(SYNSAT_BUILD_LRAT_ISA)
    list(APPEND _synsat_test_staged_outputs
      "${_synsat_test_dir}/lrat_isa${_synsat_test_exe_suffix}")
    list(APPEND _synsat_test_staged_copies
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
              $<TARGET_FILE:lrat_isa>
              "${_synsat_test_dir}/lrat_isa${_synsat_test_exe_suffix}")
  endif()
  add_custom_command(
    OUTPUT ${_synsat_test_staged_outputs}
    COMMAND ${CMAKE_COMMAND} -E make_directory "${_synsat_test_dir}"
    ${_synsat_test_staged_copies}
    DEPENDS synsat lrup_check cube_certificate drup_check farkas_check
            gf2_dep_check
    COMMENT "Staging C solver/checkers as synsat for dir-based python tests"
    VERBATIM)
  add_custom_target(synsat_test_bin ALL DEPENDS ${_synsat_test_staged_outputs})
  add_test(NAME test_differential_audit
    COMMAND "${Python3_EXECUTABLE}" ${CMAKE_CURRENT_SOURCE_DIR}/tests/differential_audit.py
            ${_synsat_test_dir})
  set_tests_properties(test_differential_audit PROPERTIES TIMEOUT 300 LABELS synsat)
  add_test(NAME test_proof_trust_corpus
    COMMAND "${Python3_EXECUTABLE}" ${CMAKE_CURRENT_SOURCE_DIR}/tests/proof_trust_corpus.py
            ${_synsat_test_dir})
  set_tests_properties(test_proof_trust_corpus PROPERTIES TIMEOUT 120 LABELS synsat)
endif()
# Parity bindings (bindings/python/): ctypes vs. the CLI binary. Only
# when the shared library is built; otherwise run test_parity.py manually.
if(Python3_Interpreter_FOUND AND SYNSAT_BUILD_SHARED_C_API)
  add_test(NAME test_python_parity
    COMMAND "${Python3_EXECUTABLE}" ${CMAKE_CURRENT_SOURCE_DIR}/bindings/python/test_parity.py
            --lib $<TARGET_FILE:synsat_c_api_shared>
            --cli $<TARGET_FILE:synsat>)
  set_tests_properties(test_python_parity PROPERTIES TIMEOUT 120 LABELS synsat)
endif()
if(Python3_Interpreter_FOUND)
  add_test(NAME test_flag_parity
    COMMAND "${Python3_EXECUTABLE}" ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_flag_parity.py
            ${CMAKE_CURRENT_SOURCE_DIR})
  set_tests_properties(test_flag_parity PROPERTIES TIMEOUT 60 LABELS synsat)
  add_test(NAME test_stats_mirrors
    COMMAND "${Python3_EXECUTABLE}" ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_stats_mirrors.py)
  set_tests_properties(test_stats_mirrors PROPERTIES TIMEOUT 60 LABELS synsat)
  add_test(NAME test_gen_surfaces
    COMMAND "${Python3_EXECUTABLE}" ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_surfaces.py
            --root ${CMAKE_CURRENT_SOURCE_DIR} --check)
  set_tests_properties(test_gen_surfaces PROPERTIES TIMEOUT 60 LABELS synsat)
  if(TARGET synsat)
    add_test(NAME test_counter_budgets
      COMMAND "${Python3_EXECUTABLE}" ${CMAKE_CURRENT_SOURCE_DIR}/tools/counter_budgets.py
              --exe $<TARGET_FILE:synsat>
              --budgets ${CMAKE_CURRENT_SOURCE_DIR}/tools/counter_budgets.json
              --repeat 2 --timeout 30)
    set_tests_properties(test_counter_budgets PROPERTIES TIMEOUT 60 LABELS synsat)
  endif()
endif()
# 13A3: the C++ test registrations are deleted (the 22-test foreach,
# the bespoke hash-collision test, and the cport scenario tests;
# C replacements live in cfull/cfcert/csynth test suites).
# 13B follow-up: C replacement for the deleted test_c_api.cpp
# (transliterated from cea7a27). Links synsat_c_api only: the in-memory
# LRUP checker is the cf_xgchk_* renamed copy inside cfull_lib
# (reached via synsat_c_api's PUBLIC cfull_lib link), so cfcert_lib is
# NOT co-linked (cfull_lib+cfcert_lib co-link is unsupported; see
# cfull/CMakeLists.txt). The cfcert include dir supplies cf_lrup.h /
# cf_cnf.h declarations for that renamed copy.
add_executable(test_c_api tests/test_c_api.c)
target_include_directories(test_c_api PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/cfcert)
target_link_libraries(test_c_api PRIVATE synsat_c_api)
target_compile_features(test_c_api PRIVATE c_std_17)
add_test(NAME test_c_api COMMAND test_c_api)
set_tests_properties(test_c_api PROPERTIES TIMEOUT 120 LABELS synsat)
if(SYNSAT_BUILD_LRAT_ISA AND SYNSAT_BUILD_CLI)
  set(_lrat_isa_data "${CMAKE_CURRENT_SOURCE_DIR}/tests/data/lrat_isa")
  add_test(NAME lrat_isa_valid
    COMMAND lrat_isa "${_lrat_isa_data}/contradictory.cnf" "${_lrat_isa_data}/valid.lratb")
  set_tests_properties(lrat_isa_valid PROPERTIES PASS_REGULAR_EXPRESSION "s VERIFIED UNSAT" TIMEOUT 120 LABELS synsat)
  add_test(NAME lrat_isa_rejects_bad_hint
    COMMAND lrat_isa "${_lrat_isa_data}/contradictory.cnf" "${_lrat_isa_data}/invalid-hint.lratb")
  set_tests_properties(lrat_isa_rejects_bad_hint PROPERTIES WILL_FAIL TRUE TIMEOUT 120 LABELS synsat)
  add_test(NAME lrat_isa_cube_package
    COMMAND lrat_isa --cube-lrup "${_lrat_isa_data}/cubes-valid.cube-lrup")
  set_tests_properties(lrat_isa_cube_package PROPERTIES PASS_REGULAR_EXPRESSION "s VERIFIED UNSAT" TIMEOUT 120 LABELS synsat)
  add_test(NAME lrat_isa_rejects_corrupt_cube_package
    COMMAND lrat_isa --cube-lrup "${_lrat_isa_data}/cubes-invalid-hint.cube-lrup")
  set_tests_properties(lrat_isa_rejects_corrupt_cube_package PROPERTIES WILL_FAIL TRUE TIMEOUT 120 LABELS synsat)
  # Solver-proof roundtrips vs the C synsat (13A3 ungated).
  add_test(NAME lrat_isa_checks_solver_proof
    COMMAND ${CMAKE_COMMAND} -DSOLVER=$<TARGET_FILE:synsat> -DCHECKER=$<TARGET_FILE:lrat_isa>
            -DCNF=${_lrat_isa_data}/php65.cnf
            -DPROOF=${CMAKE_CURRENT_BINARY_DIR}/php65.lratb
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/lrat_isa_roundtrip.cmake)
  set_tests_properties(lrat_isa_checks_solver_proof PROPERTIES TIMEOUT 120 LABELS synsat)
  # 13A3: checker-only vs the 13.0 frozen binary cube package (the
  # live-emission assertion is removed; accepted gap in the plan).
  add_test(NAME lrat_isa_checks_binary_cube_package
    COMMAND lrat_isa --cube-lrup "${_lrat_isa_data}/xor3.k5.cube-lrupb")
  set_tests_properties(lrat_isa_checks_binary_cube_package PROPERTIES PASS_REGULAR_EXPRESSION "s VERIFIED UNSAT" TIMEOUT 120 LABELS synsat)
  # All-UIP shrinking (opt-in) rewrites learned clauses; its proof must still check.
  add_test(NAME lrat_isa_checks_shrunk_proof
    COMMAND ${CMAKE_COMMAND} -DSOLVER=$<TARGET_FILE:synsat> -DCHECKER=$<TARGET_FILE:lrat_isa>
            -DSOLVER_ARGS=--shrink
            -DCNF=${_lrat_isa_data}/php65.cnf
            -DPROOF=${CMAKE_CURRENT_BINARY_DIR}/php65.shrink.lratb
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/lrat_isa_roundtrip.cmake)
  set_tests_properties(lrat_isa_checks_shrunk_proof PROPERTIES TIMEOUT 120 LABELS synsat)
endif()  # SYNSAT_BUILD_LRAT_ISA AND SYNSAT_BUILD_CLI
endif()  # BUILD_TESTING

# --- Wave-40 Q4: opt-in C API examples (default OFF) ---
# 13B follow-up: the C++ example sources were deleted in 13A3; the two
# pure C-API consumers return as C17 programs transliterated from
# cea7a27 (examples/basic_solve.c, examples/incremental.c), relinked
# against synsat_c_api. The native C++ example (cpp_solver.cpp) stays
# deleted; its replacement shape is basic_solve.c plus the consumer
# cf_solver.c (tests/consumer/). Block shape mirrors the pre-13A3
# original (header staging + *_run registrations), with add_executable
# + synsat_c_api in place of the deleted synsat_program helper.
option(SYNSAT_BUILD_EXAMPLES "Build the synsat_c_api examples in examples/" OFF)
if(SYNSAT_BUILD_EXAMPLES)
  # Stage the installed header layout (include/synsat/*.h) in the build
  # tree so example sources use <synsat/...> exactly as installed-package
  # consumers do. Copies are custom-command outputs (always fresh).
  set(_synsat_example_include_dir "${CMAKE_CURRENT_BINARY_DIR}/synsat_example_include")
  set(_synsat_example_staged_headers "")
  foreach(_synsat_hdr IN LISTS SYNSAT_PUBLIC_HEADER_FILES SYNSAT_COMPONENT_HEADER_FILES)
    get_filename_component(_synsat_hdr_name "${_synsat_hdr}" NAME)
    set(_synsat_staged "${_synsat_example_include_dir}/synsat/${_synsat_hdr_name}")
    list(APPEND _synsat_example_staged_headers "${_synsat_staged}")
    add_custom_command(
      OUTPUT "${_synsat_staged}"
      COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${_synsat_hdr}" "${_synsat_staged}"
      DEPENDS "${_synsat_hdr}"
      COMMENT "Staging <synsat/${_synsat_hdr_name}> for examples"
      VERBATIM)
  endforeach()
  add_custom_target(synsat_example_headers DEPENDS ${_synsat_example_staged_headers})
  add_executable(synsat_example_basic examples/basic_solve.c)
  add_executable(synsat_example_incremental examples/incremental.c)
  target_link_libraries(synsat_example_basic PRIVATE synsat_c_api)
  target_link_libraries(synsat_example_incremental PRIVATE synsat_c_api)
  foreach(synsat_example synsat_example_basic synsat_example_incremental)
    target_include_directories(${synsat_example} BEFORE PRIVATE "${_synsat_example_include_dir}")
    target_compile_features(${synsat_example} PRIVATE c_std_17)
    add_dependencies(${synsat_example} synsat_example_headers)
  endforeach()
  if(BUILD_TESTING)
    foreach(synsat_example synsat_example_basic synsat_example_incremental)
      add_test(NAME ${synsat_example}_run COMMAND ${synsat_example})
      set_tests_properties(${synsat_example}_run PROPERTIES TIMEOUT 60 LABELS synsat)
    endforeach()
  endif()
endif()
# --- End wave-40 Q4 examples block ---
# (The parser-fuzz block stays deleted per the SS8b fallback.)

# Installation and packaging (wave-40 QoL)
#
# `cmake --install <build> --prefix <prefix>` installs the libraries
# (with the synsat CMake package) plus, when SYNSAT_BUILD_CLI is on, the
# solver, the synthesis CLI and the standalone certificate/checker
# executables to CMAKE_INSTALL_BINDIR, plus README.md, the shell
# completions and (on non-Windows) this man page. The enumerate_*
# developer tools are deliberately not installed. PowerShell has no
# auto-discovered completion-file directory, so its completion
# (synsat.ps1, a Register-ArgumentCompleter script) is installed as a
# data file for users to dot-source; bash/zsh completions are installed
# unconditionally as data files under share/synsat/completions, and
# additionally to the conventional bash-completion/zsh site-functions
# directories on non-Windows.
# (GNUInstallDirs is included near the top, before the library targets.)
# 13A4 export set: the C libraries created by the subdirectories
# (aliases synsat::cfull_lib / synsat::cfcert_lib /
# synsat::synth_c_lib) plus the static C API library and, when
# built, the opt-in shared C API library.
set(_synsat_export_targets cfull_lib cfcert_lib synth_c_lib synsat_c_api)
if(SYNSAT_BUILD_SHARED_C_API)
  list(APPEND _synsat_export_targets synsat_c_api_shared)
endif()
install(TARGETS ${_synsat_export_targets}
  EXPORT synsatTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
  INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

install(FILES ${SYNSAT_PUBLIC_HEADER_FILES} ${SYNSAT_COMPONENT_HEADER_FILES}
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/synsat)
install(FILES "${SYNSAT_GENERATED_INCLUDE_DIR}/synsat/version.h"
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/synsat)

install(EXPORT synsatTargets
  FILE synsatTargets.cmake
  NAMESPACE synsat::
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/synsat)

configure_package_config_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/cmake/synsatConfig.cmake.in"
  "${CMAKE_CURRENT_BINARY_DIR}/synsatConfig.cmake"
  INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/synsat)
write_basic_package_version_file(
  "${CMAKE_CURRENT_BINARY_DIR}/synsatConfigVersion.cmake"
  VERSION ${PROJECT_VERSION}
  COMPATIBILITY SameMajorVersion)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/synsatConfig.cmake"
              "${CMAKE_CURRENT_BINARY_DIR}/synsatConfigVersion.cmake"
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/synsat)

install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE"
              "${CMAKE_CURRENT_SOURCE_DIR}/THIRD_PARTY_NOTICES.md"
  DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/synsat)

if(SYNSAT_BUILD_CLI)
# 13A3: canonical C executable install list (the C targets are now
# unconditional, fixing the former CFULL=OFF CLI install residual).
set(_synsat_install_exes synsat synsat_synth drup_check farkas_check gf2_dep_check lrup_check lrup_binary
        cube_certificate math_certificate)
install(TARGETS ${_synsat_install_exes}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
# Bundle a shared liblzma runtime beside synsat.exe (same destination);
# empty for a static liblzma or SYNSAT_WITH_XZ=OFF (see XZ block above).
if(WIN32 AND SYNSAT_WITH_XZ AND _synsat_liblzma_runtime_dlls)
  install(FILES ${_synsat_liblzma_runtime_dlls}
    DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
if(SYNSAT_BUILD_LRAT_ISA)
install(TARGETS lrat_isa RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()

install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/README.md
  DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/synsat)

install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/completions/synsat.bash
              ${CMAKE_CURRENT_SOURCE_DIR}/completions/synsat.zsh
              ${CMAKE_CURRENT_SOURCE_DIR}/completions/synsat.ps1
  DESTINATION ${CMAKE_INSTALL_DATADIR}/synsat/completions)

if(NOT WIN32)
  install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/completions/synsat.bash
    DESTINATION ${CMAKE_INSTALL_DATADIR}/bash-completion/completions
    RENAME synsat)
  install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/completions/synsat.zsh
    DESTINATION ${CMAKE_INSTALL_DATADIR}/zsh/site-functions
    RENAME _synsat)
  install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/docs/man/synsat.1
                ${CMAKE_CURRENT_SOURCE_DIR}/docs/man/synsat_synth.1
    DESTINATION ${CMAKE_INSTALL_MANDIR}/man1)
endif()
endif()  # SYNSAT_BUILD_CLI

# ZIP archive packaging: the installed tree above (executables, README.md,
# completions) becomes synsat-<version>-<system>.zip under the build tree.
#   cmake -S . -B build && cmake --build build
# then run `cpack -G ZIP` in the build directory. A generator passed on the
# cpack command line (-G ZIP) overrides CPACK_GENERATOR on any platform.
if(WIN32)
  set(CPACK_GENERATOR "ZIP")
endif()
set(CPACK_PACKAGE_NAME "synsat")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "SynSAT: CDCL SAT solver with DRUP/LRUP proof certificates")
set(CPACK_PACKAGE_DESCRIPTION_FILE "${CMAKE_CURRENT_SOURCE_DIR}/README.md")
set(CPACK_RESOURCE_FILE_README "${CMAKE_CURRENT_SOURCE_DIR}/README.md")
include(CPack)
