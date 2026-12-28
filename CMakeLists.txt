cmake_minimum_required(VERSION 3.20)

# GPU targets were archived out of this repo (../synsat-archive/attic/gpu,
# sibling directory); no CUDA options remain in the default build.

project(synsat VERSION 0.10.0 LANGUAGES C CXX)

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
if(MSVC AND CMAKE_CXX_COMPILER_ID STREQUAL "MSVC" AND SYNSAT_MSVC_STATIC_RUNTIME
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

# Generated <synsat/version.hpp> (SYNSAT_VERSION_* from PROJECT_VERSION).
set(SYNSAT_GENERATED_INCLUDE_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/cmake/synsat_version.hpp.in"
  "${SYNSAT_GENERATED_INCLUDE_DIR}/synsat/version.hpp"
  @ONLY)

# Installed headers, flat under include/synsat/. See docs/LIBRARY_API.md
# for the classification of every header; internal headers not listed
# here are deliberately not installed.
set(SYNSAT_PUBLIC_HEADER_FILES
  "${CMAKE_CURRENT_SOURCE_DIR}/cdcl/synsat.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/certificates/lrup_proof.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/certificates/drup_check.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/certificates/lrup_check.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/certificates/lrup_binary.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/certificates/cube_certificate.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/certificates/farkas.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/certificates/gf2_dep_check.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/certificates/math_certificate.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/bindings/synsat_c_api.h")
set(SYNSAT_COMPONENT_HEADER_FILES
  "${CMAKE_CURRENT_SOURCE_DIR}/cdcl/competitive_search.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/cdcl/binary_factor.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/cdcl/cube_search.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/cdcl/xor_gauss.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/cdcl/lp_guide.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/synthesis/synthesis.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/synthesis/aiger_export.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/synthesis/complexity_bounds.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/synthesis/constructive.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/synthesis/multi_synthesis.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/certificates/math_certificate_store.hpp")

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
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# The propagate hot core (cport/propagate.c, linked into synsat_core) is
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
    $<$<COMPILE_LANGUAGE:CXX>:/permissive->
    $<$<COMPILE_LANGUAGE:CXX>:/W3>
    $<$<COMPILE_LANGUAGE:CXX>:/EHsc>
    $<$<COMPILE_LANGUAGE:C>:/W4>)
else()
  add_compile_options(
    $<$<COMPILE_LANGUAGE:CXX>:-Wall>
    $<$<COMPILE_LANGUAGE:CXX>:-Wextra>
    $<$<COMPILE_LANGUAGE:C>:-Wall>
    $<$<COMPILE_LANGUAGE:C>:-Wextra>)
endif()

# Link-time optimization (MSVC /GL + /LTCG, -flto elsewhere) for optimized
# builds, where the toolchain supports it. It changes code generation only,
# never search behavior.
option(SYNSAT_IPO "Enable link-time optimization in Release builds" ON)
if(SYNSAT_IPO)
  include(CheckIPOSupported)
  check_ipo_supported(RESULT _synsat_ipo_supported OUTPUT _synsat_ipo_output LANGUAGES C CXX)
  if(_synsat_ipo_supported)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO ON)
  else()
    message(STATUS "synsat: link-time optimization unavailable: ${_synsat_ipo_output}")
  endif()
endif()

set(SYNSAT_INCLUDE_DIRS
  ${CMAKE_CURRENT_SOURCE_DIR}/cdcl
  ${CMAKE_CURRENT_SOURCE_DIR}/certificates
  ${CMAKE_CURRENT_SOURCE_DIR}/synthesis
  ${CMAKE_CURRENT_SOURCE_DIR}/bindings
  ${CMAKE_CURRENT_SOURCE_DIR}/cport)

# Proof-checker APIs (certificates/drup_check.hpp + lrup_check.hpp and their
# support TUs), split out of synsat_core so `synsat --check-proof` and the
# standalone checker executables link the checker library directly. The
# *_main.cpp checker drivers stay separate executables below; no API TU mixes
# a main() with the API. certificates/math_certificate_store.cpp deliberately
# remains in synsat_core: it calls synthesis/complexity_bounds
# (write_math_certificate), so moving it here would make the two libraries
# circular. synsat_core links this library PUBLIC, preserving the previous
# transitive link for every existing consumer.
add_library(synsat_certificates STATIC
  certificates/cube_certificate.cpp
  certificates/drup_check.cpp
  certificates/farkas.cpp
  certificates/gf2_dep_check.cpp
  certificates/lrup_binary.cpp
  certificates/lrup_check.cpp
  certificates/lrup_log.cpp
  certificates/math_certificate.cpp)
target_include_directories(synsat_certificates PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/cdcl>
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/certificates>
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/synthesis>
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/bindings>
  $<BUILD_INTERFACE:${SYNSAT_GENERATED_INCLUDE_DIR}>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/synsat>)
target_compile_features(synsat_certificates PUBLIC cxx_std_20)
add_library(synsat::synsat_certificates ALIAS synsat_certificates)
set_target_properties(synsat_certificates PROPERTIES
  VERSION ${PROJECT_VERSION}
  SOVERSION ${PROJECT_VERSION_MAJOR}
  INTERPROCEDURAL_OPTIMIZATION OFF
  INTERPROCEDURAL_OPTIMIZATION_RELEASE OFF
  INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO OFF)
if(DEFINED CMAKE_POSITION_INDEPENDENT_CODE)
  set_target_properties(synsat_certificates PROPERTIES
    POSITION_INDEPENDENT_CODE ${CMAKE_POSITION_INDEPENDENT_CODE})
endif()

add_library(synsat_core STATIC
  cdcl/binary_factor.cpp
  cdcl/competitive_search.cpp
  cdcl/cube_search.cpp
  cdcl/decompress.cpp
  cdcl/external_process.cpp
  cdcl/memory_info.cpp
  cdcl/synsat.cpp
  cport/propagate.c
  cdcl/temp_file.cpp
  cdcl/xor_gauss.cpp
  cdcl/inprocess.cpp
  cdcl/lp_guide.cpp
  certificates/math_certificate_store.cpp
  synthesis/aiger_export.cpp
  synthesis/complexity_bounds.cpp
  synthesis/constructive.cpp
  synthesis/multi_synthesis.cpp
  synthesis/synthesis.cpp
  bindings/synsat_c_api.cpp)
target_include_directories(synsat_core PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/cdcl>
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/certificates>
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/synthesis>
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/bindings>
  $<BUILD_INTERFACE:${SYNSAT_GENERATED_INCLUDE_DIR}>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/synsat>)
target_link_libraries(synsat_core PUBLIC synsat_certificates)
target_compile_definitions(synsat_core PUBLIC SYNSAT_STATIC)
target_compile_features(synsat_core PUBLIC cxx_std_20)
target_include_directories(synsat_core PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/cport)
target_compile_features(synsat_core PRIVATE c_std_17)
# Watched-literal selection ablation for the C17 core: ON = both-loads
# branchless form (default; the regression-gating study exonerated both
# forms, within noise on the gated instances), OFF = HEAD's conditional
# select-other form. Observably identical; counters/order unchanged.
option(SYNSAT_CP_BRANCHLESS_WATCHED
  "C17 propagate watched selection: both-loads branchless (ON) vs HEAD conditional (OFF)" ON)
if(SYNSAT_CP_BRANCHLESS_WATCHED)
  set(_synsat_cp_branchless 1)
else()
  set(_synsat_cp_branchless 0)
endif()
target_compile_definitions(synsat_core PRIVATE CP_BRANCHLESS_WATCHED=${_synsat_cp_branchless})
# Scalar blocker-x4 ablation (Astra R2 item 1): ON = enabled.
# cintablate T2 (Temp/opencode/cintablate/report.md): OFF default wins
# gated (mrpp@5000 -2.82% pooled CI excl. 0, SDP erosion <=1%, Medium
# sentinel pass); flipping the default back ON restores x4.
option(SYNSAT_CP_BLOCKER_X4
  "C17 propagate scalar blocker-x4 prefix inspection (ON/OFF)" OFF)
if(SYNSAT_CP_BLOCKER_X4)
  set(_synsat_cp_blocker_x4 1)
else()
  set(_synsat_cp_blocker_x4 0)
endif()
target_compile_definitions(synsat_core PRIVATE CP_BLOCKER_X4=${_synsat_cp_blocker_x4})
add_library(synsat::synsat_core ALIAS synsat_core)
# cintablate T1: IPO ON for synsat_core gated in Temp ablation
# (mrpp@5000 -1.90% pooled CI excl. 0, SDP -1.58%, Medium pass).
set_target_properties(synsat_core PROPERTIES
  VERSION ${PROJECT_VERSION}
  SOVERSION ${PROJECT_VERSION_MAJOR}
  INTERPROCEDURAL_OPTIMIZATION ON
  INTERPROCEDURAL_OPTIMIZATION_RELEASE ON
  INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO ON)
if(DEFINED CMAKE_POSITION_INDEPENDENT_CODE)
  set_target_properties(synsat_core PROPERTIES
    POSITION_INDEPENDENT_CODE ${CMAKE_POSITION_INDEPENDENT_CODE})
endif()
find_package(Threads REQUIRED)
target_link_libraries(synsat_core PUBLIC Threads::Threads)

# Optional native .xz input via liblzma (cdcl/decompress.cpp and, since
# Phase 3 PLT / plan R5, cfull/cf_decompress.c in cfull_lib). Default
# OFF: the default build stays dependency-free and behaviour-identical
# (.xz detected and rejected with the remedy message). When ON,
# liblzma is required at configure time (never a silent reject-only
# build); supply e.g. vcpkg liblzma:x64-windows-static or the distro
# liblzma-dev package. Both synsat_core (legacy C++ solver, kept until
# the deletion phase) and cfull_lib (the default C synsat.exe) link
# LibLZMA::LibLZMA and get the SYNSAT_HAVE_LIBLZMA define when ON; the
# cfull_lib define/link lines live in cfull/CMakeLists.txt because the
# cfull_lib target is only created by the add_subdirectory(cfull) below
# (after this block), while find_package + the Windows DLL-bundling
# probe + install rule stay here and serve both executables.
option(SYNSAT_WITH_XZ "Read .xz-compressed CNF natively via liblzma (default OFF; plain/gzip unaffected)" OFF)
# cfull C solver (cfull/, synsat_cfull target + cfull_lib). Default ON.
# The C solver IS synsat: by default it provides synsat.exe (see the
# OUTPUT_NAME logic in cfull/CMakeLists.txt), and the legacy C++ solver
# executable is opt-in only (SYNSAT_CPP_SOLVER below, built as
# synsat_cpp). -DSYNSAT_CFULL=OFF removes the cfull targets; combined
# with SYNSAT_CPP_SOLVER=OFF (the default) the build then produces no
# synsat solver executable at all.
option(SYNSAT_CFULL "Build the cfull C solver (provides synsat.exe by default; synsat_cfull when SYNSAT_CPP_SOLVER=ON)" ON)
# Legacy C++ solver executable (cdcl/main.cpp -> target synsat, output
# synsat_cpp). Default OFF: synsat.exe is the C implementation. When ON,
# both solver executables are built (synsat_cpp.exe + synsat_cfull.exe)
# and the C++-only CLI tests are registered against synsat_cpp.
option(SYNSAT_CPP_SOLVER "Build legacy C++ synsat solver as synsat_cpp" OFF)
if(SYNSAT_WITH_XZ)
  find_package(LibLZMA 5.2 REQUIRED)
  target_compile_definitions(synsat_core PRIVATE SYNSAT_HAVE_LIBLZMA=1)
  target_link_libraries(synsat_core PUBLIC LibLZMA::LibLZMA)
  # MSVC + static liblzma: lzma.h defaults to dllimport unless
  # LZMA_API_STATIC is defined, and FindLibLZMA's imported target never
  # defines it (upstream config mode does, module mode does not) --
  # without this the static link fails on __imp_lzma_* symbols. Skip
  # only for a genuinely shared imported library.
  if(WIN32)
    get_target_property(_synsat_liblzma_type LibLZMA::LibLZMA TYPE)
    if(NOT _synsat_liblzma_type STREQUAL "SHARED_LIBRARY")
      target_compile_definitions(synsat_core PRIVATE LZMA_API_STATIC=1)
    endif()
  endif()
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
# bindings/synsat_c_api.c over cfull_lib (the C++ synsat_c_api.cpp
# copy inside synsat_core remains only for non-shared consumers until
# the Phase 13 deletion), compiled with SYNSAT_BUILD_DLL (which
# synsat_c_api.h ranks above SYNSAT_STATIC) so exactly the 30 C API
# symbols are exported on Windows. cfull_lib is created later by
# add_subdirectory(cfull) below; the forward target reference
# resolves at generate time (same pattern as the cfcert_lib forward
# reference for synsat_synth_c). Default OFF: the default build is
# unchanged.
option(SYNSAT_BUILD_SHARED_C_API "Build synsat_c_api_shared, the shared-library build of bindings/synsat_c_api.c over cfull_lib (for bindings/python/)" OFF)
if(SYNSAT_BUILD_SHARED_C_API)
  if(NOT SYNSAT_CFULL)
    message(FATAL_ERROR
      "SYNSAT_BUILD_SHARED_C_API requires SYNSAT_CFULL=ON: synsat_c_api_shared "
      "(bindings/synsat_c_api.c) links cfull_lib.")
  endif()
  # cfull_lib is created by add_subdirectory(cfull) further below;
  # PIC must be decided before that target exists so its objects can
  # link into this shared library on Linux.
  set(CMAKE_POSITION_INDEPENDENT_CODE ON)
  add_library(synsat_c_api_shared SHARED bindings/synsat_c_api.c)
  add_library(synsat::synsat_c_api_shared ALIAS synsat_c_api_shared)
  target_include_directories(synsat_c_api_shared PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/cdcl>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/certificates>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/synthesis>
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

# Opt-in stricter warnings for synsat_core only; the default directory-wide
# /W3 (MSVC) or -Wall -Wextra flags above are unchanged.
option(SYNSAT_WERROR "Treat warnings as errors when building synsat_core" OFF)
if(SYNSAT_WERROR)
  target_compile_options(synsat_core PRIVATE
    $<$<COMPILE_LANG_AND_ID:CXX,MSVC>:/W4>
    $<$<COMPILE_LANG_AND_ID:CXX,MSVC>:/WX>
    $<$<COMPILE_LANG_AND_ID:CXX,GNU,Clang,AppleClang>:-Werror>
    $<$<COMPILE_LANG_AND_ID:CXX,GNU,Clang,AppleClang>:-Wpedantic>
    $<$<COMPILE_LANG_AND_ID:C,MSVC>:/WX>
    $<$<COMPILE_LANG_AND_ID:C,GNU,Clang,AppleClang>:-Werror>)
endif()

function(synsat_program name source)
  add_executable(${name} ${source})
  target_link_libraries(${name} PRIVATE synsat_core)
endfunction()

if(SYNSAT_BUILD_CLI)
# Legacy C++ solver executable, opt-in only (SYNSAT_CPP_SOLVER, default
# OFF): target synsat with output name synsat_cpp, so the default
# synsat.exe is the C solver from cfull/. The satsuma/kissat packaging
# below attaches POST_BUILD copy commands to this target (the synsat
# must exist), so it is gated together with the program creation; all
# other CLI programs (synsat_synth, checkers, tools) stay unconditional.
if(SYNSAT_CPP_SOLVER)
synsat_program(synsat cdcl/main.cpp)
set_target_properties(synsat PROPERTIES OUTPUT_NAME synsat_cpp)
target_compile_definitions(synsat PRIVATE
  SYNSAT_PROJECT_VERSION=\"${PROJECT_VERSION}\"
  SYNSAT_GIT_HASH=\"${SYNSAT_GIT_HASH}\"
  SYNSAT_BUILD_TYPE=\"${CMAKE_BUILD_TYPE}\")
# Explicit checker-library link for `synsat --check-proof`: already transitive
# via synsat_core PUBLIC synsat_certificates, spelled out so the synsat
# target's link graph does not depend on that transitivity.
target_link_libraries(synsat PRIVATE synsat_certificates)

# --- satsuma packaging: copy the external satsuma helper beside synsat ---
# The competitive auto-satsuma lane (and --symmetry) run an external
# `satsuma fix` binary resolved at runtime beside the synsat executable
# first (see resolve_satsuma in cdcl/main.cpp), then $SYNSAT_SATSUMA, then
# PATH. A fresh build therefore needs the helper placed next to synsat;
# copy it post-build so a fresh tree reproduces the measured numbers.
#
# Set SYNSAT_SATSUMA_EXE to the helper to package, e.g.
#   -DSYNSAT_SATSUMA_EXE=<path-to-satsuma.exe>
# When unset, try (in order):
#   ${CMAKE_CURRENT_SOURCE_DIR}/../synsat-bench/bin/satsuma.exe
#   ${CMAKE_CURRENT_SOURCE_DIR}/build/satsuma.exe
#   ${CMAKE_BINARY_DIR}/satsuma.exe (single-config tree already seeded)
# An explicit but missing/non-file value is authoritative: warn and do not
# silently fall back to a different binary. If nothing is found, warn (not
# fatal): the build succeeds but this tree has no beside-exe satsuma copy,
# so the auto-satsuma lane is unavailable unless $SYNSAT_SATSUMA/PATH
# resolves at runtime. The beside-exe copy shadows $SYNSAT_SATSUMA at
# runtime (beside-exe is resolved first); pass --satsuma PATH to override,
# or delete the copy. Clear with -DSYNSAT_SATSUMA_EXE= (empty) and
# reconfigure to return to auto-discovery.
set(SYNSAT_SATSUMA_EXE "" CACHE FILEPATH
    "External satsuma helper copied beside synsat after build (empty = auto-discover ../synsat-bench/bin, then build/satsuma.exe)")
if(WIN32)
  set(_synsat_satsuma_name "satsuma.exe")
else()
  set(_synsat_satsuma_name "satsuma")
endif()
set(_synsat_satsuma_resolved "")
if(SYNSAT_SATSUMA_EXE)
  get_filename_component(_synsat_satsuma_candidate "${SYNSAT_SATSUMA_EXE}"
    ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
  if(EXISTS "${_synsat_satsuma_candidate}" AND NOT IS_DIRECTORY "${_synsat_satsuma_candidate}")
    set(_synsat_satsuma_resolved "${_synsat_satsuma_candidate}")
  else()
    message(WARNING
      "SYNSAT_SATSUMA_EXE is set to '${SYNSAT_SATSUMA_EXE}' but it does not exist "
      "(or is a directory); no satsuma will be copied beside synsat and the "
      "competitive auto-satsuma lane will be unavailable in this build tree "
      "unless $SYNSAT_SATSUMA or PATH resolves satsuma at runtime. "
      "Build continues without the satsuma lane.")
  endif()
else()
  foreach(_synsat_satsuma_try
      "${CMAKE_CURRENT_SOURCE_DIR}/../synsat-bench/bin/${_synsat_satsuma_name}"
      "${CMAKE_CURRENT_SOURCE_DIR}/build/${_synsat_satsuma_name}"
      "${CMAKE_BINARY_DIR}/${_synsat_satsuma_name}")
    if(NOT _synsat_satsuma_resolved AND EXISTS "${_synsat_satsuma_try}"
       AND NOT IS_DIRECTORY "${_synsat_satsuma_try}")
      get_filename_component(_synsat_satsuma_resolved "${_synsat_satsuma_try}" ABSOLUTE)
    endif()
  endforeach()
  if(NOT _synsat_satsuma_resolved)
    message(WARNING
      "No satsuma helper found to copy beside synsat (tried "
      "../synsat-bench/bin/${_synsat_satsuma_name}, build/${_synsat_satsuma_name}, "
      "and the build tree); the competitive auto-satsuma lane will be "
      "unavailable in this build tree unless $SYNSAT_SATSUMA or PATH "
      "resolves satsuma at runtime. Set SYNSAT_SATSUMA_EXE to a satsuma "
      "executable to package it. Build continues without the satsuma lane.")
  endif()
endif()
if(_synsat_satsuma_resolved)
  file(SHA256 "${_synsat_satsuma_resolved}" _synsat_satsuma_sha256)
  if(NOT CMAKE_CONFIGURATION_TYPES
     AND _synsat_satsuma_resolved STREQUAL "${CMAKE_BINARY_DIR}/${_synsat_satsuma_name}")
    message(STATUS
      "SYNSAT_SATSUMA_EXE: '${_synsat_satsuma_resolved}' (sha256 "
      "${_synsat_satsuma_sha256}, satsuma 1.4 MIT, see THIRD_PARTY_NOTICES.md) "
      "is already beside synsat; not copying onto itself.")
    # The helper is already packaged (pre-seeded build tree): still copy
    # the MIT notices beside synsat so the bundle is not silently
    # un-noticed. Guarded on the notices file existing at configure time.
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/THIRD_PARTY_NOTICES.md")
      add_custom_command(TARGET synsat POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/THIRD_PARTY_NOTICES.md"
                "$<TARGET_FILE_DIR:synsat>/THIRD_PARTY_NOTICES.md"
        COMMENT "Packaging third-party notices beside synsat (MIT helpers: satsuma)"
        VERBATIM)
    endif()
  else()
    message(STATUS
      "SYNSAT_SATSUMA_EXE: packaging '${_synsat_satsuma_resolved}' "
      "(sha256 ${_synsat_satsuma_sha256}, satsuma 1.4 MIT, see THIRD_PARTY_NOTICES.md) "
      "beside synsat as ${_synsat_satsuma_name}; "
      "set SYNSAT_SATSUMA_EXE explicitly or clear it to change this.")
    # Destination name is forced to the resolver's name, not the source
    # basename, so a renamed source still lands where resolve_satsuma looks.
    # THIRD_PARTY_NOTICES.md (MIT texts for satsuma/dejavu/tsl/kissat) is
    # copied beside synsat alongside the helper, when it exists.
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/THIRD_PARTY_NOTICES.md")
      add_custom_command(TARGET synsat POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${_synsat_satsuma_resolved}"
                "$<TARGET_FILE_DIR:synsat>/${_synsat_satsuma_name}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/THIRD_PARTY_NOTICES.md"
                "$<TARGET_FILE_DIR:synsat>/THIRD_PARTY_NOTICES.md"
        COMMENT "Packaging satsuma beside synsat: ${_synsat_satsuma_resolved} (sha256 ${_synsat_satsuma_sha256}), MIT notices in THIRD_PARTY_NOTICES.md"
        VERBATIM)
    else()
      add_custom_command(TARGET synsat POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${_synsat_satsuma_resolved}"
                "$<TARGET_FILE_DIR:synsat>/${_synsat_satsuma_name}"
        COMMENT "Packaging satsuma beside synsat: ${_synsat_satsuma_resolved} (sha256 ${_synsat_satsuma_sha256})"
        VERBATIM)
    endif()
  endif()
endif()

# --- kissat packaging: copy the external kissat helper beside synsat ---
# The competitive kissat lane (see resolve_kissat in cdcl/main.cpp) runs an
# external `kissat -q` binary resolved at runtime from an explicit
# --kissat PATH first, then beside the synsat executable, then
# $SYNSAT_KISSAT, then PATH. Mirror of the satsuma packaging above: copy
# the helper post-build so a fresh tree reproduces the lane, sha256 in
# the STATUS line, and a missing helper is a WARNING only (the build
# succeeds; the lane is then unavailable in this tree unless resolution
# succeeds at runtime). The kissat binary itself is NOT in this repo --
# it is built externally (MinGW cross-build of kissat 4.0.4 with a small
# #ifdef __MINGW32__ patch set; see third_party/README.md and the vendored
# recipe third_party/kissat-4.0.4-mingw.patchset/cross6.sh) and passed in, e.g.
#   -DSYNSAT_KISSAT_EXE=<path-to-kissat.exe>
# When unset, try (in order):
#   ${CMAKE_CURRENT_SOURCE_DIR}/../synsat-bench/bin/kissat.exe
#   ${CMAKE_CURRENT_SOURCE_DIR}/build/kissat.exe
#   ${CMAKE_BINARY_DIR}/kissat.exe (single-config tree already seeded)
# An explicit but missing/non-file value is authoritative: warn and do
# not silently fall back to a different binary. The beside-exe copy
# shadows $SYNSAT_KISSAT at runtime (explicit --kissat wins over both);
# pass --kissat PATH to override, or delete the copy. Clear with
# -DSYNSAT_KISSAT_EXE= (empty) and reconfigure to return to
# auto-discovery. SYNSAT_NO_KISSAT_LANE=1 disables the lane at runtime.
set(SYNSAT_KISSAT_EXE "" CACHE FILEPATH
    "External kissat helper copied beside synsat after build (empty = auto-discover ../synsat-bench/bin, then build/kissat.exe)")
if(WIN32)
  set(_synsat_kissat_name "kissat.exe")
else()
  set(_synsat_kissat_name "kissat")
endif()
set(_synsat_kissat_resolved "")
if(SYNSAT_KISSAT_EXE)
  get_filename_component(_synsat_kissat_candidate "${SYNSAT_KISSAT_EXE}"
    ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
  if(EXISTS "${_synsat_kissat_candidate}" AND NOT IS_DIRECTORY "${_synsat_kissat_candidate}")
    set(_synsat_kissat_resolved "${_synsat_kissat_candidate}")
  else()
    message(WARNING
      "SYNSAT_KISSAT_EXE is set to '${SYNSAT_KISSAT_EXE}' but it does not exist "
      "(or is a directory); no kissat will be copied beside synsat and the "
      "competitive kissat lane will be unavailable in this build tree "
      "unless $SYNSAT_KISSAT or PATH resolves kissat at runtime. "
      "Build continues without the kissat lane.")
  endif()
else()
  foreach(_synsat_kissat_try
      "${CMAKE_CURRENT_SOURCE_DIR}/../synsat-bench/bin/${_synsat_kissat_name}"
      "${CMAKE_CURRENT_SOURCE_DIR}/build/${_synsat_kissat_name}"
      "${CMAKE_BINARY_DIR}/${_synsat_kissat_name}")
    if(NOT _synsat_kissat_resolved AND EXISTS "${_synsat_kissat_try}"
       AND NOT IS_DIRECTORY "${_synsat_kissat_try}")
      get_filename_component(_synsat_kissat_resolved "${_synsat_kissat_try}" ABSOLUTE)
    endif()
  endforeach()
  if(NOT _synsat_kissat_resolved)
    message(WARNING
      "No kissat helper found to copy beside synsat (tried "
      "../synsat-bench/bin/${_synsat_kissat_name}, build/${_synsat_kissat_name}, "
      "and the build tree); the competitive kissat lane will be "
      "unavailable in this build tree unless $SYNSAT_KISSAT or PATH "
      "resolves kissat at runtime. Set SYNSAT_KISSAT_EXE to a kissat "
      "executable to package it. Build continues without the kissat lane.")
  endif()
endif()
if(_synsat_kissat_resolved)
  file(SHA256 "${_synsat_kissat_resolved}" _synsat_kissat_sha256)
  if(NOT CMAKE_CONFIGURATION_TYPES
     AND _synsat_kissat_resolved STREQUAL "${CMAKE_BINARY_DIR}/${_synsat_kissat_name}")
    message(STATUS
      "SYNSAT_KISSAT_EXE: '${_synsat_kissat_resolved}' (sha256 "
      "${_synsat_kissat_sha256}, kissat 4.0.4 MIT, see THIRD_PARTY_NOTICES.md) "
      "is already beside synsat; not copying onto itself.")
    # The helper is already packaged (pre-seeded build tree): still copy
    # the MIT notices beside synsat so the bundle is not silently
    # un-noticed. Guarded on the notices file existing at configure time.
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/THIRD_PARTY_NOTICES.md")
      add_custom_command(TARGET synsat POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/THIRD_PARTY_NOTICES.md"
                "$<TARGET_FILE_DIR:synsat>/THIRD_PARTY_NOTICES.md"
        COMMENT "Packaging third-party notices beside synsat (MIT helpers: kissat)"
        VERBATIM)
    endif()
  else()
    message(STATUS
      "SYNSAT_KISSAT_EXE: packaging '${_synsat_kissat_resolved}' "
      "(sha256 ${_synsat_kissat_sha256}, kissat 4.0.4 MIT, see THIRD_PARTY_NOTICES.md) "
      "beside synsat as ${_synsat_kissat_name}; "
      "set SYNSAT_KISSAT_EXE explicitly or clear it to change this.")
    # Destination name is forced to the resolver's name, not the source
    # basename, so a renamed source still lands where resolve_kissat looks.
    # THIRD_PARTY_NOTICES.md (MIT texts for satsuma/dejavu/tsl/kissat) is
    # copied beside synsat alongside the helper, when it exists.
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/THIRD_PARTY_NOTICES.md")
      add_custom_command(TARGET synsat POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${_synsat_kissat_resolved}"
                "$<TARGET_FILE_DIR:synsat>/${_synsat_kissat_name}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/THIRD_PARTY_NOTICES.md"
                "$<TARGET_FILE_DIR:synsat>/THIRD_PARTY_NOTICES.md"
        COMMENT "Packaging kissat beside synsat: ${_synsat_kissat_resolved} (sha256 ${_synsat_kissat_sha256}), MIT notices in THIRD_PARTY_NOTICES.md"
        VERBATIM)
    else()
      add_custom_command(TARGET synsat POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${_synsat_kissat_resolved}"
                "$<TARGET_FILE_DIR:synsat>/${_synsat_kissat_name}"
        COMMENT "Packaging kissat beside synsat: ${_synsat_kissat_resolved} (sha256 ${_synsat_kissat_sha256})"
        VERBATIM)
    endif()
  endif()
endif()
endif()  # SYNSAT_CPP_SOLVER: synsat program + satsuma/kissat packaging above

synsat_program(synsat_synth synthesis/synthesis_cli.cpp)
synsat_program(drup_check certificates/drup_check_main.cpp)
target_link_libraries(drup_check PRIVATE synsat_certificates)
synsat_program(farkas_check certificates/farkas_main.cpp)
target_link_libraries(farkas_check PRIVATE synsat_certificates)
synsat_program(lrup_check certificates/lrup_check_main.cpp)
target_link_libraries(lrup_check PRIVATE synsat_certificates)
synsat_program(gf2_dep_check certificates/gf2_dep_check_main.cpp)
target_link_libraries(gf2_dep_check PRIVATE synsat_certificates)
synsat_program(lrup_binary certificates/lrup_binary_main.cpp)
synsat_program(cube_certificate certificates/cube_certificate_main.cpp)
synsat_program(math_certificate certificates/math_certificate_main.cpp)
synsat_program(enumerate_four tools/enumerate_four.cpp)
synsat_program(enumerate_small tools/enumerate_small.cpp)
synsat_program(enumerate_witnesses tools/enumerate_witnesses.cpp)

# The Isabelle/HOL-verified LRUP checker (lammich/lrat_isa). Its exported
# lrat_isa_export.ll is kept byte-for-byte unchanged and compiled by clang, so
# the target is opt-in:
#   -DSYNSAT_BUILD_LRAT_ISA=ON -DSYNSAT_LRAT_ISA_CLANG=<path to clang.exe>
# Phase 12: the wrapper is now the C17 glue in cfcert/cf_lrat_glue.c
# (mmap CNF, fread_from_proof callback, --cube-lrup via the cfcert cube
# flattener), linked against cfcert_lib instead of the C++ synsat_core.
# The retained export copy used here lives in cfcert/lrat_isa/; the
# certificates/lrat_isa/ copy stays untouched until the Phase 13
# deletion. This block is the only lrat_isa executable target in the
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
  if(NOT SYNSAT_CFULL)
    message(FATAL_ERROR
      "lrat_isa C glue requires SYNSAT_CFULL=ON (it links cfcert_lib, "
      "added under SYNSAT_CFULL below; the C++ wrapper it replaces took "
      "synsat_core instead)")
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
  # below creates cfcert_lib under SYNSAT_CFULL.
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

if(SYNSAT_CFULL)
  add_subdirectory(cfull)
  add_subdirectory(cfcert)
  add_subdirectory(csynth)
endif()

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
# Solver target for the CLI-script subtests the C solver passes
# (conflicts, phases; verified empirically against the C synsat.exe):
# the cfull target when built, else the C++ synsat target. The other
# solver_cli subtests exercise C++-only features (competitive lanes,
# proof emission, --diagnose, kissat wrapper, specialists/Farkas/GF2
# retain) and are gated on SYNSAT_CPP_SOLVER below, each with its
# first observed C-solver failure reason in the swap report.
if(SYNSAT_CFULL)
  set(_synsat_cli_solver_target synsat_cfull)
elseif(SYNSAT_CPP_SOLVER)
  set(_synsat_cli_solver_target synsat)
endif()
if(SYNSAT_CPP_SOLVER)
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
endif()  # SYNSAT_CPP_SOLVER: basic/fence/verdict/lanes above are C++-only
if(_synsat_cli_solver_target)
add_test(NAME test_solver_cli_conflicts
  COMMAND ${CMAKE_COMMAND} -DSOLVER=$<TARGET_FILE:${_synsat_cli_solver_target}>
          -DLRUP_CHECK=$<TARGET_FILE:lrup_check>
          -DSYNSAT_WITH_XZ=${SYNSAT_WITH_XZ}
          -DSUBTEST=conflicts
          -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/solver_cli.cmake)
set_tests_properties(test_solver_cli_conflicts PROPERTIES TIMEOUT 180 LABELS synsat)
add_test(NAME test_solver_cli_phases
  COMMAND ${CMAKE_COMMAND} -DSOLVER=$<TARGET_FILE:${_synsat_cli_solver_target}>
          -DLRUP_CHECK=$<TARGET_FILE:lrup_check>
          -DSYNSAT_WITH_XZ=${SYNSAT_WITH_XZ}
          -DSUBTEST=phases
          -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/solver_cli.cmake)
set_tests_properties(test_solver_cli_phases PROPERTIES TIMEOUT 180 LABELS synsat)
endif()  # _synsat_cli_solver_target: conflicts/phases run against the C solver
if(SYNSAT_CPP_SOLVER)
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
endif()  # SYNSAT_CPP_SOLVER: kwrapper/diagnose/retain/gf2/dense above are C++-only
add_test(NAME test_synthesis_cli
  COMMAND ${CMAKE_COMMAND} -DSYNTH=$<TARGET_FILE:synsat_synth>
          -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/synthesis_cli.cmake)
set_tests_properties(test_synthesis_cli PROPERTIES TIMEOUT 120 LABELS synsat)
# Replayable PARITY4 bundle: bound 8 (math-cert checked), SAT witness at the
# optimum 9, LRUP-checked UNSAT at 8, tamper controls. See
# examples/synthesis_bundle/README.md.
#
# Split into per-section subtests (rec4) so an ASan Debug timeout is
# attributable to one workload instead of the whole bundle. Same assertions
# as the former single test_synthesis_bundle, partitioned only
# (SUBTEST selection in tests/synthesis_bundle.cmake; unset runs all):
#   _bound = sections 1+1b (bound-only + math certificate)
#   _k9    = sections 2+2b (optimum SAT witness + AAG, incl. tamper controls)
#   _k8    = section 3     (optimum-1 UNSAT + LRUP checks, incl. corrupt control)
# Each subtest uses its own work directory, so they are parallel-safe.
# TIMEOUTs sized from local VS2026 Release timings (bound 0.1 s, k9 6.2 s,
# k8 3.7 s; the k9 search dominates its subtest) with >30x headroom for ASan Debug,
# where the unoptimized k9 SAT search is the slowest subtest and may
# legitimately exceed the former 120 s whole-bundle timeout.
add_test(NAME test_synthesis_bundle_bound
  COMMAND ${CMAKE_COMMAND} -DSYNTH=$<TARGET_FILE:synsat_synth>
          -DLRUP_CHECK=$<TARGET_FILE:lrup_check>
          -DMATH_CHECK=$<TARGET_FILE:math_certificate>
          -DINSTANCE=${CMAKE_CURRENT_SOURCE_DIR}/examples/synthesis_bundle/parity4.table
          -DSUBTEST=bound
          -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/synthesis_bundle.cmake)
set_tests_properties(test_synthesis_bundle_bound PROPERTIES TIMEOUT 60 LABELS synsat)
add_test(NAME test_synthesis_bundle_k9
  COMMAND ${CMAKE_COMMAND} -DSYNTH=$<TARGET_FILE:synsat_synth>
          -DLRUP_CHECK=$<TARGET_FILE:lrup_check>
          -DMATH_CHECK=$<TARGET_FILE:math_certificate>
          -DINSTANCE=${CMAKE_CURRENT_SOURCE_DIR}/examples/synthesis_bundle/parity4.table
          -DSUBTEST=k9
          -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/synthesis_bundle.cmake)
set_tests_properties(test_synthesis_bundle_k9 PROPERTIES TIMEOUT 300 LABELS synsat)
add_test(NAME test_synthesis_bundle_k8
  COMMAND ${CMAKE_COMMAND} -DSYNTH=$<TARGET_FILE:synsat_synth>
          -DLRUP_CHECK=$<TARGET_FILE:lrup_check>
          -DMATH_CHECK=$<TARGET_FILE:math_certificate>
          -DINSTANCE=${CMAKE_CURRENT_SOURCE_DIR}/examples/synthesis_bundle/parity4.table
          -DSUBTEST=k8
          -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/synthesis_bundle.cmake)
set_tests_properties(test_synthesis_bundle_k8 PROPERTIES TIMEOUT 180 LABELS synsat)
# Detector prologue drives --competitive/--specialists lanes (C++-only).
if(SYNSAT_CPP_SOLVER)
add_test(NAME test_detector_prologue
  COMMAND ${CMAKE_COMMAND} -DSOLVER=$<TARGET_FILE:synsat>
          -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/detector_prologue.cmake)
set_tests_properties(test_detector_prologue PROPERTIES TIMEOUT 120 LABELS synsat)
endif()  # SYNSAT_CPP_SOLVER: detector prologue is C++-only
endif()  # SYNSAT_BUILD_CLI: CLI-script tests above need the executables
find_package(Python3 COMPONENTS Interpreter QUIET)
# test_differential_audit and test_proof_trust_corpus drive the solver
# through C++-only features (--inprocess/--competitive/--cubes, proof
# emission --proof/--lrup/--lrup-binary, Farkas retain, --check-proof),
# so they are gated on SYNSAT_CPP_SOLVER. Both scripts locate the solver
# by the hardcoded file name "synsat" (+ checker exes) inside the given
# directory; with SYNSAT_CPP_SOLVER=ON the C++ solver's output name is
# synsat_cpp, so a staging directory presents it under the expected name
# (copies of synsat + checker executables) for these two tests only.
if(Python3_Interpreter_FOUND AND SYNSAT_BUILD_CLI AND SYNSAT_CPP_SOLVER)
  if(WIN32)
    set(_synsat_cpp_exe_suffix ".exe")
  else()
    set(_synsat_cpp_exe_suffix "")
  endif()
  set(_synsat_cpp_test_dir "${CMAKE_CURRENT_BINARY_DIR}/cpp_solver_bin")
  set(_synsat_cpp_staged_outputs "")
  set(_synsat_cpp_staged_copies "")
  foreach(_synsat_cpp_staged synsat->synsat lrup_check cube_certificate
          drup_check farkas_check gf2_dep_check)
    if(_synsat_cpp_staged MATCHES "^([^>]+)->(.+)$")
      set(_synsat_cpp_src_tgt "${CMAKE_MATCH_1}")
      set(_synsat_cpp_dst_name "${CMAKE_MATCH_2}")
    else()
      set(_synsat_cpp_src_tgt "${_synsat_cpp_staged}")
      set(_synsat_cpp_dst_name "${_synsat_cpp_staged}")
    endif()
    list(APPEND _synsat_cpp_staged_outputs
      "${_synsat_cpp_test_dir}/${_synsat_cpp_dst_name}${_synsat_cpp_exe_suffix}")
    list(APPEND _synsat_cpp_staged_copies
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
              $<TARGET_FILE:${_synsat_cpp_src_tgt}>
              "${_synsat_cpp_test_dir}/${_synsat_cpp_dst_name}${_synsat_cpp_exe_suffix}")
  endforeach()
  if(SYNSAT_BUILD_LRAT_ISA)
    list(APPEND _synsat_cpp_staged_outputs
      "${_synsat_cpp_test_dir}/lrat_isa${_synsat_cpp_exe_suffix}")
    list(APPEND _synsat_cpp_staged_copies
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
              $<TARGET_FILE:lrat_isa>
              "${_synsat_cpp_test_dir}/lrat_isa${_synsat_cpp_exe_suffix}")
  endif()
  add_custom_command(
    OUTPUT ${_synsat_cpp_staged_outputs}
    COMMAND ${CMAKE_COMMAND} -E make_directory "${_synsat_cpp_test_dir}"
    ${_synsat_cpp_staged_copies}
    DEPENDS synsat lrup_check cube_certificate drup_check farkas_check
            gf2_dep_check
    COMMENT "Staging C++ solver as synsat for dir-based python tests"
    VERBATIM)
  add_custom_target(synsat_cpp_test_bin ALL DEPENDS ${_synsat_cpp_staged_outputs})
  add_test(NAME test_differential_audit
    COMMAND "${Python3_EXECUTABLE}" ${CMAKE_CURRENT_SOURCE_DIR}/tests/differential_audit.py
            ${_synsat_cpp_test_dir})
  set_tests_properties(test_differential_audit PROPERTIES TIMEOUT 300 LABELS synsat)
  add_test(NAME test_proof_trust_corpus
    COMMAND "${Python3_EXECUTABLE}" ${CMAKE_CURRENT_SOURCE_DIR}/tests/proof_trust_corpus.py
            ${_synsat_cpp_test_dir})
  set_tests_properties(test_proof_trust_corpus PROPERTIES TIMEOUT 120 LABELS synsat)
  # Parity bindings (bindings/python/): ctypes vs. the CLI binary. Only
  # when the shared library is built; otherwise run test_parity.py manually.
  # Path-based (--cli $<TARGET_FILE:...>), so it uses the C++ solver
  # target directly; gated with the block above on SYNSAT_CPP_SOLVER.
  if(SYNSAT_BUILD_SHARED_C_API)
    add_test(NAME test_python_parity
      COMMAND "${Python3_EXECUTABLE}" ${CMAKE_CURRENT_SOURCE_DIR}/bindings/python/test_parity.py
              --lib $<TARGET_FILE:synsat_c_api_shared>
              --cli $<TARGET_FILE:synsat>)
    set_tests_properties(test_python_parity PROPERTIES TIMEOUT 120 LABELS synsat)
  endif()
endif()
if(Python3_Interpreter_FOUND)
  add_test(NAME test_flag_parity
    COMMAND "${Python3_EXECUTABLE}" ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_flag_parity.py
            ${CMAKE_CURRENT_SOURCE_DIR})
  set_tests_properties(test_flag_parity PROPERTIES TIMEOUT 60 LABELS synsat)
  add_test(NAME test_stats_mirrors
    COMMAND "${Python3_EXECUTABLE}" ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_stats_mirrors.py)
  set_tests_properties(test_stats_mirrors PROPERTIES TIMEOUT 60 LABELS synsat)
endif()
foreach(test
    test_aiger_export
    test_cube_lrup_flatten test_drup_backward test_lrup_binary test_math_certificate
    test_multi_synthesis test_solver_options test_witness_library
    test_incremental_solver test_proof_inputs test_c_api test_xor_gauss_proof
    test_drup_deadline test_drup_rat
    test_binary_factor test_feature_transform test_stats_add test_decompress
    test_farkas test_gf2_dep_check
    test_synsat_options test_synthesis_options)
  synsat_program(${test} tests/${test}.cpp)
  add_test(NAME ${test} COMMAND ${test})
  set_tests_properties(${test} PROPERTIES TIMEOUT 120 LABELS synsat)
endforeach()
if(SYNSAT_WITH_XZ)
  target_compile_definitions(test_decompress PRIVATE SYNSAT_HAVE_LIBLZMA=1)
  # test_decompress.cpp includes <lzma.h> itself: same MSVC static-liblzma
  # dllimport-default fix as synsat_core above.
  if(WIN32 AND NOT _synsat_liblzma_type STREQUAL "SHARED_LIBRARY")
    target_compile_definitions(test_decompress PRIVATE LZMA_API_STATIC=1)
  endif()
endif()

# This test forces every clause into one hash bucket, so the DRUP checker is
# compiled separately with the test-only define.
add_executable(test_drup_hash_collision
  tests/test_drup_hash_collision.cpp
  certificates/drup_check.cpp
  certificates/lrup_check.cpp
  certificates/lrup_log.cpp
  certificates/lrup_binary.cpp
  cdcl/synsat.cpp
  cport/propagate.c
  cdcl/inprocess.cpp)
target_include_directories(test_drup_hash_collision PRIVATE ${SYNSAT_INCLUDE_DIRS})
target_compile_definitions(test_drup_hash_collision PRIVATE SYNSAT_TEST_CONSTANT_DRUP_HASH)
target_compile_definitions(test_drup_hash_collision PRIVATE CP_BRANCHLESS_WATCHED=${_synsat_cp_branchless})
target_compile_definitions(test_drup_hash_collision PRIVATE CP_BLOCKER_X4=${_synsat_cp_blocker_x4})
target_compile_features(test_drup_hash_collision PRIVATE c_std_17)
add_test(NAME test_drup_hash_collision COMMAND test_drup_hash_collision)
set_tests_properties(test_drup_hash_collision PROPERTIES TIMEOUT 120 LABELS synsat)

# C17 propagate-core scenario tests (standalone malloc setup, no
# synsat_core link): the oracle scenarios (437 checks) and the extra
# paths (160 checks) for cport/propagate.c.
foreach(cport_test test_propagate test_extra test_integration)
  add_executable(${cport_test} cport/propagate.c cport/${cport_test}.c)
  target_include_directories(${cport_test} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/cport)
  target_compile_definitions(${cport_test} PRIVATE CP_BRANCHLESS_WATCHED=${_synsat_cp_branchless})
  target_compile_definitions(${cport_test} PRIVATE CP_BLOCKER_X4=${_synsat_cp_blocker_x4})
  target_compile_features(${cport_test} PRIVATE c_std_17)
  add_test(NAME ${cport_test} COMMAND ${cport_test})
  set_tests_properties(${cport_test} PROPERTIES TIMEOUT 120 LABELS synsat)
endforeach()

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
  # Solver-proof roundtrips need C++ proof emission (LRUP / --shrink):
  # gated on SYNSAT_CPP_SOLVER (the synth cube-package test below is not).
  if(SYNSAT_CPP_SOLVER)
  add_test(NAME lrat_isa_checks_solver_proof
    COMMAND ${CMAKE_COMMAND} -DSOLVER=$<TARGET_FILE:synsat> -DCHECKER=$<TARGET_FILE:lrat_isa>
            -DCNF=${_lrat_isa_data}/php65.cnf
            -DPROOF=${CMAKE_CURRENT_BINARY_DIR}/php65.lratb
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/lrat_isa_roundtrip.cmake)
  set_tests_properties(lrat_isa_checks_solver_proof PROPERTIES TIMEOUT 120 LABELS synsat)
  endif()
  # A cube split's binary package (adaptive splitting may certify a gate deeper).
  add_test(NAME lrat_isa_checks_binary_cube_package
    COMMAND ${CMAKE_COMMAND} -DSYNTH=$<TARGET_FILE:synsat_synth> -DCHECKER=$<TARGET_FILE:lrat_isa>
            -DPREFIX=${CMAKE_CURRENT_BINARY_DIR}/xor3cubes
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/lrat_isa_cube_roundtrip.cmake)
  set_tests_properties(lrat_isa_checks_binary_cube_package PROPERTIES TIMEOUT 120 LABELS synsat)
  # All-UIP shrinking (opt-in) rewrites learned clauses; its proof must still check.
  if(SYNSAT_CPP_SOLVER)
  add_test(NAME lrat_isa_checks_shrunk_proof
    COMMAND ${CMAKE_COMMAND} -DSOLVER=$<TARGET_FILE:synsat> -DCHECKER=$<TARGET_FILE:lrat_isa>
            -DSOLVER_ARGS=--shrink
            -DCNF=${_lrat_isa_data}/php65.cnf
            -DPROOF=${CMAKE_CURRENT_BINARY_DIR}/php65.shrink.lratb
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/lrat_isa_roundtrip.cmake)
  set_tests_properties(lrat_isa_checks_shrunk_proof PROPERTIES TIMEOUT 120 LABELS synsat)
  endif()  # SYNSAT_CPP_SOLVER
endif()  # SYNSAT_BUILD_LRAT_ISA AND SYNSAT_BUILD_CLI
endif()  # BUILD_TESTING

# --- Wave-40 Q4: opt-in C API examples (default OFF) ---
option(SYNSAT_BUILD_EXAMPLES "Build the synsat_c_api examples in examples/" OFF)
if(SYNSAT_BUILD_EXAMPLES)
  # Stage the installed header layout (include/synsat/*.hpp) in the build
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
  synsat_program(synsat_example_basic examples/basic_solve.cpp)
  synsat_program(synsat_example_incremental examples/incremental.cpp)
  synsat_program(synsat_example_cpp_solver examples/cpp_solver.cpp)
  foreach(synsat_example synsat_example_basic synsat_example_incremental synsat_example_cpp_solver)
    target_include_directories(${synsat_example} BEFORE PRIVATE "${_synsat_example_include_dir}")
    add_dependencies(${synsat_example} synsat_example_headers)
  endforeach()
  if(BUILD_TESTING)
    foreach(synsat_example synsat_example_basic synsat_example_incremental synsat_example_cpp_solver)
      add_test(NAME ${synsat_example}_run COMMAND ${synsat_example})
      set_tests_properties(${synsat_example}_run PROPERTIES TIMEOUT 60 LABELS synsat)
    endforeach()
  endif()
endif()
# --- End wave-40 Q4 examples block ---

# --- Parser fuzz harness (default OFF) ---
# Standalone mutational fuzzer for the hostile-input parsers (DIMACS,
# gzip/inflate, DRUP, LRUP text, binary LRUP). libFuzzer is unavailable
# under MSVC, so tools/fuzz/synsat_fuzz.cpp implements a deterministic
# seeded harness with no external dependencies; the same source builds
# under ASan/UBSan on Linux. The ctest smoke tests below run a fixed-seed
# short pass per target and must complete without crashing.
option(SYNSAT_BUILD_FUZZ "Build the standalone parser fuzz harness (tools/fuzz/)" OFF)
if(SYNSAT_BUILD_FUZZ)
  synsat_program(synsat_fuzz tools/fuzz/synsat_fuzz.cpp)
  if(BUILD_TESTING)
  foreach(fuzz_target dimacs gzip drup lrup lrup-binary)
    add_test(NAME fuzz_${fuzz_target}_smoke
      COMMAND synsat_fuzz ${fuzz_target} 305419896 2000)
    set_tests_properties(fuzz_${fuzz_target}_smoke PROPERTIES
      TIMEOUT 60 LABELS "synsat;fuzz")
  endforeach()
  endif()
endif()
# --- End parser fuzz harness block ---

# ---------------------------------------------------------------------------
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
set(_synsat_export_targets synsat_core synsat_certificates)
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
install(FILES "${SYNSAT_GENERATED_INCLUDE_DIR}/synsat/version.hpp"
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
# Solver executable(s) installed are exactly the ones built: synsat_cpp
# only when SYNSAT_CPP_SOLVER=ON, synsat (the C solver's output name, or
# synsat_cfull when the C++ solver is also built) only when
# SYNSAT_CFULL=ON; with both OFF no solver executable is installed.
set(_synsat_install_exes synsat_synth drup_check farkas_check gf2_dep_check lrup_check lrup_binary
        cube_certificate math_certificate)
if(SYNSAT_CPP_SOLVER)
  list(APPEND _synsat_install_exes synsat)
endif()
if(SYNSAT_CFULL)
  list(APPEND _synsat_install_exes synsat_cfull)
endif()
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
