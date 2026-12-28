# cfull build: standalone (cmake -S cfull -B build-cfull) or via the root
# build's add_subdirectory(cfull) (SYNSAT_CFULL, default ON). The project()
# call is standalone-only so inclusion from the root synsat project does
# not shadow PROJECT_NAME/PROJECT_VERSION in this directory scope. The
# source-dir comparison is the CMake 3.20-compatible guard (no
# PROJECT_IS_TOP_LEVEL before 3.21), mirroring the root CLI-default check.
cmake_minimum_required(VERSION 3.20)
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  # Standalone build carries the release version as its fallback (the
  # root build's synsat project version governs there instead); keep in
  # sync with the root project() version when bumping the release.
  project(cfull VERSION 0.10.0 LANGUAGES C)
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
  # Single cfp_* allocator definition TU (allocator unification):
  # cfcert_lib links cfull_lib here in the root build, or compiles
  # ../cfull/cf_allocator.c directly standalone; synth_c_lib mirrors
  # that. Exactly one definition per final binary.
  cf_allocator.c
  cf_propagate.c
  cf_solver.c
  cf_inprocess.c
  cf_binary_factor.c
  cf_feature_transform.c
  cf_xor_gauss.c
  cf_lp_guide.c
  cf_dimacs.c
  cf_sha256.c
  cf_decompress.c
  cf_tempfile.c
  cf_thread.c
  cf_mt64.c
  cf_memory_info.c
  cf_external.c
  cf_symmetry.c
  cf_kissat_wrapper.c
  cf_competitive.c
  cf_cube_search.c
  # Phase 11b cube-LRUP certificate build (declared in cf_cube_search.h):
  # cf_cube.c compiled here so the exe/test targets can emit and check
  # packages without linking cfcert_lib (co-link still unsupported);
  # its two cf_lrup checker entry points bind to the renamed
  # cf_xgchk_* copy above via the source-file definitions below.
  ../cfcert/cf_cube.c
  # LRUP chunked log (Phase 5 producer): cf_lrup_log.c + cf_util.c are
  # compiled directly here in BOTH modes. Root order is cfull ->
  # cfcert -> csynth, so cfcert_lib does not exist yet when this
  # directory is processed (no forward link); a standalone
  # `cmake -S cfull` needs the same TUs anyway. This mirrors
  # cfcert_lib compiling ../cfull/cf_dimacs.c + cf_sha256.c directly:
  # each library stays self-contained, and cf_solver.c provides the
  # one cf_lrup_clause_id definition cf_lrup_log.c references (the
  # checker copy lives in cfcert/cf_lrup.c). Combining cfull_lib and
  # cfcert_lib objects in one binary remains unsupported, now for the
  # remaining direct-source duplications (cf_util/cf_dimacs/
  # cf_lrup_log objects compiled into both archives, the cf_xgchk_*
  # renamed cf_lrup.c copy, cf_lrup_clause_id mirrors): the cfp_*
  # allocator collision is gone (single definition in
  # cf_allocator.c, linked by cfcert_lib in the root build), but
  # those TU duplications still bar a general co-link; see the
  # Phase 5 report and cfcert/CMakeLists.txt.
  ../cfcert/cf_lrup_log.c
  ../cfcert/cf_util.c
  # Phase 9 xor-gauss producer self-checks (same direct-source
  # precedent): cf_gf2dep.c under its own names (cf_xor_gauss.c
  # provides the cf_cnf_* link symbols it needs) and cf_lrup.c
  # with every exported symbol renamed (cf_xgchk_*) so this copy
  # can never collide with csynth's directly-compiled cf_lrup.c in
  # the root synsat_synth_c binary, which links cfull_lib.
  ../cfcert/cf_lrup.c
  ../cfcert/cf_gf2dep.c
  # Phase 11B kissat-proof lane verification: DRUP checker copy bound
  # to the cf_xgchk_* LRUP copy above (deadline poll) under
  # cf_compdrup_* names, so the exe's own cf_drup.c (original names)
  # never collides. cf_competitive.c declares the renamed entry point.
  ../cfcert/cf_drup.c
  # Phase 9 diagnose Farkas scout (same direct-source precedent):
  # cf_detect_partition_farkas under its own names; cf_xor_gauss.c
  # provides the cf_cnf_* link symbols it needs. No binary
  # co-links cfull_lib + cfcert_lib (see the csynth SYN-3 note).
  ../cfcert/cf_farkas.c
)
set_source_files_properties(../cfcert/cf_lrup.c PROPERTIES
  COMPILE_DEFINITIONS "cf_cancel_flag_init=cf_xgchk_cancel_flag_init;cf_cancel_set=cf_xgchk_cancel_set;cf_cancel_is_set=cf_xgchk_cancel_is_set;cf_now_ms=cf_xgchk_now_ms;cf_deadline_from_now_ms=cf_xgchk_deadline_from_now_ms;cf_deadline_poll=cf_xgchk_deadline_poll;cf_lrup_clause_id=cf_xgchk_lrup_clause_id;cf_lrup_result_init=cf_xgchk_lrup_result_init;cf_check_lrup=cf_xgchk_check_lrup;cf_check_lrup_binary=cf_xgchk_check_lrup_binary;cf_check_lrup_steps=cf_xgchk_check_lrup_steps;cf_check_lrup_steps_source=cf_xgchk_check_lrup_steps_source")
set_source_files_properties(../cfcert/cf_drup.c PROPERTIES
  COMPILE_DEFINITIONS "cf_drup_result_init=cf_compdrup_result_init;cf_check_drup=cf_compdrup_check_drup;cf_check_drup_backward=cf_compdrup_check_drup_backward;cf_check_drup_steps=cf_compdrup_check_drup_steps;cf_deadline_poll=cf_xgchk_deadline_poll")
set_source_files_properties(../cfcert/cf_cube.c PROPERTIES
  COMPILE_DEFINITIONS "cf_lrup_result_init=cf_xgchk_lrup_result_init;cf_check_lrup_steps_source=cf_xgchk_check_lrup_steps_source")
target_include_directories(cfull_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_include_directories(cfull_lib PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../cfcert)
# Native .xz input (Phase 3 PLT, plan R5): SYNSAT_WITH_XZ retargeted from
# synsat_core to cfull_lib (the C++ core also keeps its link until the
# deletion phase; both link liblzma when ON). In the root build the root
# CMakeLists XZ block already ran find_package(LibLZMA) before this
# add_subdirectory, so only the define/link land here; in a standalone
# cfull build the find happens here. The option is declared in the root
# build first (re-declaring is a no-op for an existing cache entry).
option(SYNSAT_WITH_XZ "Read .xz-compressed CNF natively via liblzma (default OFF)" OFF)
if(SYNSAT_WITH_XZ)
  if(NOT TARGET LibLZMA::LibLZMA)
    find_package(LibLZMA 5.2 REQUIRED)
  endif()
  target_compile_definitions(cfull_lib PRIVATE SYNSAT_HAVE_LIBLZMA=1)
  target_link_libraries(cfull_lib PUBLIC LibLZMA::LibLZMA)
  # MSVC + static liblzma needs LZMA_API_STATIC (see the root CMakeLists
  # XZ block); skipped only for a genuinely shared imported library.
  if(WIN32)
    get_target_property(_cfull_liblzma_type LibLZMA::LibLZMA TYPE)
    if(NOT _cfull_liblzma_type STREQUAL "SHARED_LIBRARY")
      target_compile_definitions(cfull_lib PRIVATE LZMA_API_STATIC=1)
    endif()
  endif()
  message(STATUS "cfull: native .xz input enabled (LibLZMA ${LIBLZMA_VERSION})")
endif()
if(NOT MSVC)
  target_link_libraries(cfull_lib PUBLIC m)
endif()
# Phase 11 threading shim (cf_thread.c): Threads::Threads PUBLIC so
# every cfull_lib consumer (synsat_cfull, the tests, standalone
# embedders) links pthread where needed. The root build already ran
# find_package(Threads REQUIRED) for synsat_core before this
# add_subdirectory, so the find is guarded on target existence; a
# standalone `cmake -S cfull` performs it here. On Windows the
# imported target is a no-op link-wise (the CRT provides the thread
# primitives _beginthreadex uses), matching the root synsat_core
# linkage.
if(NOT TARGET Threads::Threads)
  find_package(Threads REQUIRED)
endif()
target_link_libraries(cfull_lib PUBLIC Threads::Threads)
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

# Phase 12 --check-proof dispatch: the exe compiles the cfcert
# dispatch helper + DRUP checker TUs directly, instead of linking
# cfcert_lib. Co-linking cfull_lib + cfcert_lib in one binary is
# unsupported (Phase 5 divergence 2, narrowed by allocator
# unification: cf_util/cf_dimacs objects still exist in both
# archives), and cfcert_lib does not exist
# yet when this directory is processed (root order cfull ->
# cfcert), so a forward reference cannot work either. The LRUP
# checker calls resolve to the cfull_lib copy of cf_lrup.c (the
# cf_xgchk_* renamed copy above) through the same macro-renaming
# test_cf_xor_gauss uses: the exe target defines the twelve
# cf_lrup.h entry-point names to their cf_xgchk_* spellings, so
# cf_check_proof.c/cf_drup.c bind to that copy (a second cf_lrup.c
# compilation here would inherit the directory source-file property
# above and collide anyway, and cf_solver.c already provides the
# one cf_lrup_clause_id definition). The cf_cnf_* link symbols
# come from cf_xor_gauss.c inside cfull_lib, the cfcert_* helpers
# from the cf_util.c copy in cfull_lib, and the Farkas checkers
# from the cf_farkas.c copy in cfull_lib. Standalone
# `cmake -S cfull` keeps working: the sources are the sibling
# ../cfcert/ files, exactly like the cfull_lib entries above, in
# both build modes.
add_executable(synsat_cfull cf_main.c
  ../cfcert/cf_check_proof.c
  # cf_drup.c is no longer compiled here: Phase 11B moved the DRUP
  # checker into cfull_lib as the cf_compdrup_* renamed copy (above),
  # and this target binds to it via the definitions below, exactly
  # like the cf_xgchk_* LRUP copy.
)
target_include_directories(synsat_cfull PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../cfcert)
target_compile_definitions(synsat_cfull PRIVATE
  cf_cancel_flag_init=cf_xgchk_cancel_flag_init
  cf_cancel_set=cf_xgchk_cancel_set
  cf_cancel_is_set=cf_xgchk_cancel_is_set
  cf_now_ms=cf_xgchk_now_ms
  cf_deadline_from_now_ms=cf_xgchk_deadline_from_now_ms
  cf_deadline_poll=cf_xgchk_deadline_poll
  cf_lrup_clause_id=cf_xgchk_lrup_clause_id
  cf_lrup_result_init=cf_xgchk_lrup_result_init
  cf_check_lrup=cf_xgchk_check_lrup
  cf_check_lrup_binary=cf_xgchk_check_lrup_binary
  cf_check_lrup_steps=cf_xgchk_check_lrup_steps
  cf_check_lrup_steps_source=cf_xgchk_check_lrup_steps_source
  cf_check_drup=cf_compdrup_check_drup
  cf_drup_result_init=cf_compdrup_result_init)
target_link_libraries(synsat_cfull PRIVATE cfull_lib)
# Real --version (Phase 2b): mirror the root C++ synsat target's defines
# (root CMakeLists.txt SYNSAT_PROJECT_VERSION/SYNSAT_GIT_HASH/
# SYNSAT_BUILD_TYPE). In the root build PROJECT_VERSION is the root
# synsat project's version and SYNSAT_GIT_HASH was already computed by
# the root block above this add_subdirectory; standalone, the cfull
# project version (above) and a git rev-parse here supply them, with
# "unknown" fallbacks when git is absent or fails.
if(DEFINED SYNSAT_GIT_HASH AND NOT SYNSAT_GIT_HASH STREQUAL "")
  set(_cfull_git_hash "${SYNSAT_GIT_HASH}")
else()
  set(_cfull_git_hash "unknown")
  find_program(_cfull_git NAMES git)
  if(_cfull_git)
    execute_process(
      COMMAND ${_cfull_git} rev-parse HEAD
      WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
      OUTPUT_VARIABLE _cfull_git_hash_out
      OUTPUT_STRIP_TRAILING_WHITESPACE
      RESULT_VARIABLE _cfull_git_result
      ERROR_QUIET)
    if(_cfull_git_result EQUAL 0 AND _cfull_git_hash_out)
      set(_cfull_git_hash "${_cfull_git_hash_out}")
    endif()
  endif()
endif()
if(DEFINED PROJECT_VERSION AND NOT PROJECT_VERSION STREQUAL "")
  set(_cfull_project_version "${PROJECT_VERSION}")
else()
  set(_cfull_project_version "unknown")
endif()
if(CMAKE_BUILD_TYPE)
  set(_cfull_build_type "${CMAKE_BUILD_TYPE}")
else()
  set(_cfull_build_type "$<CONFIG>")
endif()
target_compile_definitions(synsat_cfull PRIVATE
  SYNSAT_PROJECT_VERSION=\"${_cfull_project_version}\"
  SYNSAT_GIT_HASH=\"${_cfull_git_hash}\"
  SYNSAT_BUILD_TYPE=\"${_cfull_build_type}\")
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

# --- satsuma/kissat helper packaging (Phase 10b move) ---
# These blocks lived in the root CMakeLists.txt attached to the legacy
# C++ synsat target (inside SYNSAT_CPP_SOLVER). They now attach to this
# directory's synsat_cfull target: add_custom_command(TARGET ...) must
# run in the directory that created the target, and synsat_cfull is
# created here (a root-scope attach is a configure error). Resolution,
# warnings and copy destinations are otherwise unchanged from the
# original blocks: SYNSAT_SATSUMA_EXE/SYNSAT_KISSAT_EXE cache vars
# (empty = auto-discover ../synsat-bench/bin, then <repo>/build, then
# the build tree/binaries dir), an explicit-but-missing value warns
# without falling back, a missing helper warns only (build succeeds),
# and THIRD_PARTY_NOTICES.md is copied beside the exe whenever a
# helper is packaged (or already beside it). Gated on the CLI build
# in the root build (SYNSAT_BUILD_CLI, undefined standalone).
if(NOT DEFINED SYNSAT_BUILD_CLI OR SYNSAT_BUILD_CLI)
set(SYNSAT_SATSUMA_EXE "" CACHE FILEPATH
    "External satsuma helper copied beside synsat after build (empty = auto-discover ../synsat-bench/bin, then build/satsuma.exe)")
if(WIN32)
  set(_cfull_satsuma_name "satsuma.exe")
else()
  set(_cfull_satsuma_name "satsuma")
endif()
set(_cfull_satsuma_resolved "")
if(SYNSAT_SATSUMA_EXE)
  get_filename_component(_cfull_satsuma_candidate "${SYNSAT_SATSUMA_EXE}"
    ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/..")
  if(EXISTS "${_cfull_satsuma_candidate}" AND NOT IS_DIRECTORY "${_cfull_satsuma_candidate}")
    set(_cfull_satsuma_resolved "${_cfull_satsuma_candidate}")
  else()
    message(WARNING
      "SYNSAT_SATSUMA_EXE is set to '${SYNSAT_SATSUMA_EXE}' but it does not exist "
      "(or is a directory); no satsuma will be copied beside synsat and the "
      "competitive auto-satsuma lane will be unavailable in this build tree "
      "unless $SYNSAT_SATSUMA or PATH resolves satsuma at runtime. "
      "Build continues without the satsuma lane.")
  endif()
else()
  foreach(_cfull_satsuma_try
      "${CMAKE_CURRENT_SOURCE_DIR}/../../synsat-bench/bin/${_cfull_satsuma_name}"
      "${CMAKE_CURRENT_SOURCE_DIR}/../build/${_cfull_satsuma_name}"
      "${CMAKE_BINARY_DIR}/${_cfull_satsuma_name}"
      "${CMAKE_CURRENT_BINARY_DIR}/${_cfull_satsuma_name}")
    if(NOT _cfull_satsuma_resolved AND EXISTS "${_cfull_satsuma_try}"
       AND NOT IS_DIRECTORY "${_cfull_satsuma_try}")
      get_filename_component(_cfull_satsuma_resolved "${_cfull_satsuma_try}" ABSOLUTE)
    endif()
  endforeach()
  if(NOT _cfull_satsuma_resolved)
    message(WARNING
      "No satsuma helper found to copy beside synsat (tried "
      "../synsat-bench/bin/${_cfull_satsuma_name}, build/${_cfull_satsuma_name}, "
      "and the build tree); the competitive auto-satsuma lane will be "
      "unavailable in this build tree unless $SYNSAT_SATSUMA or PATH "
      "resolves satsuma at runtime. Set SYNSAT_SATSUMA_EXE to a satsuma "
      "executable to package it. Build continues without the satsuma lane.")
  endif()
endif()
if(_cfull_satsuma_resolved)
  file(SHA256 "${_cfull_satsuma_resolved}" _cfull_satsuma_sha256)
  if(_cfull_satsuma_resolved STREQUAL "${CMAKE_CURRENT_BINARY_DIR}/${_cfull_satsuma_name}")
    message(STATUS
      "SYNSAT_SATSUMA_EXE: '${_cfull_satsuma_resolved}' (sha256 "
      "${_cfull_satsuma_sha256}, satsuma 1.4 MIT, see THIRD_PARTY_NOTICES.md) "
      "is already beside synsat; not copying onto itself.")
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../THIRD_PARTY_NOTICES.md")
      add_custom_command(TARGET synsat_cfull POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/../THIRD_PARTY_NOTICES.md"
                "$<TARGET_FILE_DIR:synsat_cfull>/THIRD_PARTY_NOTICES.md"
        COMMENT "Packaging third-party notices beside synsat (MIT helpers: satsuma)"
        VERBATIM)
    endif()
  else()
    message(STATUS
      "SYNSAT_SATSUMA_EXE: packaging '${_cfull_satsuma_resolved}' "
      "(sha256 ${_cfull_satsuma_sha256}, satsuma 1.4 MIT, see THIRD_PARTY_NOTICES.md) "
      "beside synsat as ${_cfull_satsuma_name}; "
      "set SYNSAT_SATSUMA_EXE explicitly or clear it to change this.")
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../THIRD_PARTY_NOTICES.md")
      add_custom_command(TARGET synsat_cfull POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${_cfull_satsuma_resolved}"
                "$<TARGET_FILE_DIR:synsat_cfull>/${_cfull_satsuma_name}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/../THIRD_PARTY_NOTICES.md"
                "$<TARGET_FILE_DIR:synsat_cfull>/THIRD_PARTY_NOTICES.md"
        COMMENT "Packaging satsuma beside synsat: ${_cfull_satsuma_resolved} (sha256 ${_cfull_satsuma_sha256}), MIT notices in THIRD_PARTY_NOTICES.md"
        VERBATIM)
    else()
      add_custom_command(TARGET synsat_cfull POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${_cfull_satsuma_resolved}"
                "$<TARGET_FILE_DIR:synsat_cfull>/${_cfull_satsuma_name}"
        COMMENT "Packaging satsuma beside synsat: ${_cfull_satsuma_resolved} (sha256 ${_cfull_satsuma_sha256})"
        VERBATIM)
    endif()
  endif()
endif()

set(SYNSAT_KISSAT_EXE "" CACHE FILEPATH
    "External kissat helper copied beside synsat after build (empty = auto-discover ../synsat-bench/bin, then build/kissat.exe)")
if(WIN32)
  set(_cfull_kissat_name "kissat.exe")
else()
  set(_cfull_kissat_name "kissat")
endif()
set(_cfull_kissat_resolved "")
if(SYNSAT_KISSAT_EXE)
  get_filename_component(_cfull_kissat_candidate "${SYNSAT_KISSAT_EXE}"
    ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/..")
  if(EXISTS "${_cfull_kissat_candidate}" AND NOT IS_DIRECTORY "${_cfull_kissat_candidate}")
    set(_cfull_kissat_resolved "${_cfull_kissat_candidate}")
  else()
    message(WARNING
      "SYNSAT_KISSAT_EXE is set to '${SYNSAT_KISSAT_EXE}' but it does not exist "
      "(or is a directory); no kissat will be copied beside synsat and the "
      "competitive kissat lane will be unavailable in this build tree "
      "unless $SYNSAT_KISSAT or PATH resolves kissat at runtime. "
      "Build continues without the kissat lane.")
  endif()
else()
  foreach(_cfull_kissat_try
      "${CMAKE_CURRENT_SOURCE_DIR}/../../synsat-bench/bin/${_cfull_kissat_name}"
      "${CMAKE_CURRENT_SOURCE_DIR}/../build/${_cfull_kissat_name}"
      "${CMAKE_BINARY_DIR}/${_cfull_kissat_name}"
      "${CMAKE_CURRENT_BINARY_DIR}/${_cfull_kissat_name}")
    if(NOT _cfull_kissat_resolved AND EXISTS "${_cfull_kissat_try}"
       AND NOT IS_DIRECTORY "${_cfull_kissat_try}")
      get_filename_component(_cfull_kissat_resolved "${_cfull_kissat_try}" ABSOLUTE)
    endif()
  endforeach()
  if(NOT _cfull_kissat_resolved)
    message(WARNING
      "No kissat helper found to copy beside synsat (tried "
      "../synsat-bench/bin/${_cfull_kissat_name}, build/${_cfull_kissat_name}, "
      "and the build tree); the competitive kissat lane will be "
      "unavailable in this build tree unless $SYNSAT_KISSAT or PATH "
      "resolves kissat at runtime. Set SYNSAT_KISSAT_EXE to a kissat "
      "executable to package it. Build continues without the kissat lane.")
  endif()
endif()
if(_cfull_kissat_resolved)
  file(SHA256 "${_cfull_kissat_resolved}" _cfull_kissat_sha256)
  if(_cfull_kissat_resolved STREQUAL "${CMAKE_CURRENT_BINARY_DIR}/${_cfull_kissat_name}")
    message(STATUS
      "SYNSAT_KISSAT_EXE: '${_cfull_kissat_resolved}' (sha256 "
      "${_cfull_kissat_sha256}, kissat 4.0.4 MIT, see THIRD_PARTY_NOTICES.md) "
      "is already beside synsat; not copying onto itself.")
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../THIRD_PARTY_NOTICES.md")
      add_custom_command(TARGET synsat_cfull POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/../THIRD_PARTY_NOTICES.md"
                "$<TARGET_FILE_DIR:synsat_cfull>/THIRD_PARTY_NOTICES.md"
        COMMENT "Packaging third-party notices beside synsat (MIT helpers: kissat)"
        VERBATIM)
    endif()
  else()
    message(STATUS
      "SYNSAT_KISSAT_EXE: packaging '${_cfull_kissat_resolved}' "
      "(sha256 ${_cfull_kissat_sha256}, kissat 4.0.4 MIT, see THIRD_PARTY_NOTICES.md) "
      "beside synsat as ${_cfull_kissat_name}; "
      "set SYNSAT_KISSAT_EXE explicitly or clear it to change this.")
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../THIRD_PARTY_NOTICES.md")
      add_custom_command(TARGET synsat_cfull POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${_cfull_kissat_resolved}"
                "$<TARGET_FILE_DIR:synsat_cfull>/${_cfull_kissat_name}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/../THIRD_PARTY_NOTICES.md"
                "$<TARGET_FILE_DIR:synsat_cfull>/THIRD_PARTY_NOTICES.md"
        COMMENT "Packaging kissat beside synsat: ${_cfull_kissat_resolved} (sha256 ${_cfull_kissat_sha256}), MIT notices in THIRD_PARTY_NOTICES.md"
        VERBATIM)
    else()
      add_custom_command(TARGET synsat_cfull POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${_cfull_kissat_resolved}"
                "$<TARGET_FILE_DIR:synsat_cfull>/${_cfull_kissat_name}"
        COMMENT "Packaging kissat beside synsat: ${_cfull_kissat_resolved} (sha256 ${_cfull_kissat_sha256})"
        VERBATIM)
    endif()
  endif()
endif()
endif()  # SYNSAT_BUILD_CLI-gated helper packaging above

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
  # Phase 12 census slice: decision census (SD0) + SOB arms + stats
  # snapshot latches (cdcl synsat.cpp census/SOB/semantics).
  add_executable(test_cf_census tests/test_cf_census.c)
  target_link_libraries(test_cf_census PRIVATE cfull_lib)
  set_target_properties(test_cf_census PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cf_census COMMAND test_cf_census)
  # Phase 13A1: distinct-value pin for cf_stats_add (live M2 pin for
  # tools/check_stats_mirrors.py).
  add_executable(test_cf_stats tests/test_cf_stats.c)
  target_link_libraries(test_cf_stats PRIVATE cfull_lib)
  set_target_properties(test_cf_stats PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cf_stats COMMAND test_cf_stats)
  add_executable(test_cf_oom tests/test_cf_oom.c)
  target_link_libraries(test_cf_oom PRIVATE cfull_lib)
  set_target_properties(test_cf_oom PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cf_oom COMMAND test_cf_oom)
  add_executable(test_cf_io tests/test_cf_io.c)
  target_link_libraries(test_cf_io PRIVATE cfull_lib)
  if(SYNSAT_WITH_XZ)
    target_compile_definitions(test_cf_io PRIVATE SYNSAT_HAVE_LIBLZMA=1)
  endif()
  set_target_properties(test_cf_io PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cf_io COMMAND test_cf_io)
  add_executable(test_cf_memory_info tests/test_cf_memory_info.c)
  target_link_libraries(test_cf_memory_info PRIVATE cfull_lib)
  set_target_properties(test_cf_memory_info PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cf_memory_info COMMAND test_cf_memory_info)
  # Phase 3 external process primitives (transliterated from
  # cdcl/external_process.{cpp,hpp}) plus the cf_resolve_helper_path
  # library move. cf_external_child is a tiny portable helper program
  # (echo/exit/sleep/big/grandchild modes) spawned by the test; the
  # test locates it through this compile definition.
  add_executable(cf_external_child tests/cf_external_child.c)
  set_target_properties(cf_external_child PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_executable(test_cf_external tests/test_cf_external.c)
  add_dependencies(test_cf_external cf_external_child)
  target_link_libraries(test_cf_external PRIVATE cfull_lib)
  target_compile_definitions(test_cf_external PRIVATE
    CF_EXTERNAL_CHILD_EXE="$<TARGET_FILE:cf_external_child>")
  if(NOT MSVC)
    find_package(Threads REQUIRED)
    target_link_libraries(test_cf_external PRIVATE Threads::Threads)
  endif()
  set_target_properties(test_cf_external PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cf_external COMMAND test_cf_external)
  set_tests_properties(test_cf_external PROPERTIES TIMEOUT 120)
  # Phase 10b sequential external modes: cf_symmetry (satsuma fix +
  # dump helpers) and cf_kissat_wrapper (env budgets, strict kissat
  # output parser). The fake helper child (mode via CF_FAKE_*_MODE
  # env) makes every case deterministic without a real satsuma/kissat
  # binary; the CLI spec (external_modes_cli.cmake) drives the same
  # fake through synsat_cfull.
  add_executable(cf_fake_helper_child tests/cf_fake_helper_child.c)
  set_target_properties(cf_fake_helper_child PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_executable(test_cf_symmetry tests/test_cf_symmetry.c)
  add_dependencies(test_cf_symmetry cf_fake_helper_child)
  target_link_libraries(test_cf_symmetry PRIVATE cfull_lib)
  target_compile_definitions(test_cf_symmetry PRIVATE
    CF_FAKE_HELPER_EXE="$<TARGET_FILE:cf_fake_helper_child>")
  set_target_properties(test_cf_symmetry PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cf_symmetry COMMAND test_cf_symmetry)
  set_tests_properties(test_cf_symmetry PROPERTIES TIMEOUT 120)
  add_executable(test_cf_kissat_wrapper tests/test_cf_kissat_wrapper.c)
  add_dependencies(test_cf_kissat_wrapper cf_fake_helper_child)
  target_link_libraries(test_cf_kissat_wrapper PRIVATE cfull_lib)
  target_compile_definitions(test_cf_kissat_wrapper PRIVATE
    CF_FAKE_HELPER_EXE="$<TARGET_FILE:cf_fake_helper_child>")
  if(NOT MSVC)
    find_package(Threads REQUIRED)
    target_link_libraries(test_cf_kissat_wrapper PRIVATE Threads::Threads)
  endif()
  set_target_properties(test_cf_kissat_wrapper PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cf_kissat_wrapper COMMAND test_cf_kissat_wrapper)
  set_tests_properties(test_cf_kissat_wrapper PROPERTIES TIMEOUT 120)
  # CLI spec for --symmetry/--dump-transformed-cnf/--kissat-wrapper
  # against synsat_cfull + the fake helper. The LRUP checker sub-case
  # runs only in the root build (lrup_check_cf lives in cfcert/).
  if(NOT CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    add_test(NAME test_cf_external_modes_cli
      COMMAND ${CMAKE_COMMAND}
              -DEXE=$<TARGET_FILE:synsat_cfull>
              -DFAKE_HELPER=$<TARGET_FILE:cf_fake_helper_child>
              -DLRUP_CHECK=$<TARGET_FILE:lrup_check_cf>
              -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}
              -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/external_modes_cli.cmake)
  else()
    add_test(NAME test_cf_external_modes_cli
      COMMAND ${CMAKE_COMMAND}
              -DEXE=$<TARGET_FILE:synsat_cfull>
              -DFAKE_HELPER=$<TARGET_FILE:cf_fake_helper_child>
              -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}
              -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/external_modes_cli.cmake)
  endif()
  set_tests_properties(test_cf_external_modes_cli PROPERTIES TIMEOUT 180)
  add_executable(test_cf_incremental tests/test_cf_incremental.c)
  target_link_libraries(test_cf_incremental PRIVATE cfull_lib)
  set_target_properties(test_cf_incremental PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cf_incremental COMMAND test_cf_incremental)
  # Phase 11 threading foundation: cf_thread shim basics + concurrent
  # independent solves vs sequential oracles (g_sort_ctx TLS).
  add_executable(test_cf_thread tests/test_cf_thread.c)
  target_link_libraries(test_cf_thread PRIVATE cfull_lib)
  set_target_properties(test_cf_thread PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cf_thread COMMAND test_cf_thread)
  set_tests_properties(test_cf_thread PROPERTIES TIMEOUT 300)
  add_executable(test_cf_registry tests/test_cf_registry.c)
  target_link_libraries(test_cf_registry PRIVATE cfull_lib)
  set_target_properties(test_cf_registry PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cf_registry COMMAND test_cf_registry)
  # Phase 5 proof recording: links cfull_lib only (cf_lrup_log.o comes
  # from cfull_lib itself; see the source-list note above).
  add_executable(test_cf_proof tests/test_cf_proof.c)
  target_include_directories(test_cf_proof PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../cfcert)
  target_link_libraries(test_cf_proof PRIVATE cfull_lib)
  set_target_properties(test_cf_proof PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cf_proof COMMAND test_cf_proof)
  # Phase 9 binary-factor detector/transform (brute-force harness
  # transliterated from tests/test_binary_factor.cpp).
  add_executable(test_cf_binary_factor tests/test_cf_binary_factor.c)
  target_link_libraries(test_cf_binary_factor PRIVATE cfull_lib)
  set_target_properties(test_cf_binary_factor PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cf_binary_factor COMMAND test_cf_binary_factor)
  # Phase 9 feature-transform detector/transform (brute-force harness
  # transliterated from tests/test_feature_transform.cpp).
  add_executable(test_cf_feature_transform tests/test_cf_feature_transform.c)
  target_link_libraries(test_cf_feature_transform PRIVATE cfull_lib)
  set_target_properties(test_cf_feature_transform PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cf_feature_transform COMMAND test_cf_feature_transform)
  # Phase 9 xor-gauss detector + GF(2) + Tier-C producer (brute-force
  # harness transliterated from tests/test_xor_gauss_proof.cpp). The
  # checker headers come from ../cfcert (cf_lrup_log/cf_gf2dep are in
  # cfull_lib itself; the renamed cf_xgchk_* LRUP checker declarations
  # are pulled in by the test via macro-renamed cf_lrup.h).
  add_executable(test_cf_xor_gauss tests/test_cf_xor_gauss.c)
  target_include_directories(test_cf_xor_gauss PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../cfcert)
  target_link_libraries(test_cf_xor_gauss PRIVATE cfull_lib)
  set_target_properties(test_cf_xor_gauss PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cf_xor_gauss COMMAND test_cf_xor_gauss)
  # Phase 9 LP-guide simplex + template extraction (intent ported
  # from cdcl/lp_guide.{cpp,hpp}; upstream has no dedicated C++
  # test_lp_guide target -- hand optima, brute-force verdict
  # agreement under LP phases, env parse, caps).
  add_executable(test_cf_lp_guide tests/test_cf_lp_guide.c)
  target_link_libraries(test_cf_lp_guide PRIVATE cfull_lib)
  set_target_properties(test_cf_lp_guide PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cf_lp_guide COMMAND test_cf_lp_guide)
  # Phase 9 --diagnose scout computations (router fingerprint,
  # tier rules, AMO greedy cover, Farkas scout) as unit oracles;
  # the byte-exact CLI stdout battery vs synsat_cpp is external
  # gate evidence (see the Phase 9 diaglp report).
  add_executable(test_cf_diagnose tests/test_cf_diagnose.c)
  target_link_libraries(test_cf_diagnose PRIVATE cfull_lib)
  set_target_properties(test_cf_diagnose PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cf_diagnose COMMAND test_cf_diagnose)
  # Phase 9 inprocessing lanes (intent transliterated from
  # tests/test_incremental_solver.cpp elimination_guards /
  # eliminate_per_round_cap / compare_with_enumeration; see the
  # test file header for the not-ported list).
  add_executable(test_cf_inprocess tests/test_cf_inprocess.c)
  target_include_directories(test_cf_inprocess PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../cfcert)
  target_link_libraries(test_cf_inprocess PRIVATE cfull_lib)
  set_target_properties(test_cf_inprocess PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cf_inprocess COMMAND test_cf_inprocess)
  # CLI proof gate against the CF checker executables. Root build only:
  # drup_check_cf/lrup_check_cf are defined by cfcert/, added after
  # cfull/ in the root build (generator expressions resolve then);
  # a standalone cfull build has no checker targets to run against.
  if(NOT CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    add_test(NAME test_cf_proof_cli
      COMMAND ${CMAKE_COMMAND}
              -DEXE=$<TARGET_FILE:synsat_cfull>
              -DDRUP_CHECK=$<TARGET_FILE:drup_check_cf>
              -DLRUP_CHECK=$<TARGET_FILE:lrup_check_cf>
              -DPHP_CNF=${CMAKE_CURRENT_SOURCE_DIR}/../tests/data/lrat_isa/php65.cnf
              -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}
              -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/proof_cli.cmake)
    set_tests_properties(test_cf_proof_cli PROPERTIES TIMEOUT 120)
  endif()
  # Phase 12 --check-proof dispatch unit test: same direct-TU +
  # cf_xgchk_* renaming linkage as the synsat_cfull exe (above), so
  # the dispatch binds to cfull_lib's renamed cf_lrup.c copy and
  # its cf_farkas.c copy. Works in both build modes.
  add_executable(test_cf_check_proof
    tests/test_cf_check_proof.c
    ../cfcert/cf_check_proof.c
    # cf_drup.c binds to cfull_lib's cf_compdrup_* copy (Phase 11B).
  )
  target_include_directories(test_cf_check_proof PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../cfcert)
  target_compile_definitions(test_cf_check_proof PRIVATE
    cf_cancel_flag_init=cf_xgchk_cancel_flag_init
    cf_cancel_set=cf_xgchk_cancel_set
    cf_cancel_is_set=cf_xgchk_cancel_is_set
    cf_now_ms=cf_xgchk_now_ms
    cf_deadline_from_now_ms=cf_xgchk_deadline_from_now_ms
    cf_deadline_poll=cf_xgchk_deadline_poll
    cf_lrup_clause_id=cf_xgchk_lrup_clause_id
    cf_lrup_result_init=cf_xgchk_lrup_result_init
    cf_check_lrup=cf_xgchk_check_lrup
    cf_check_lrup_binary=cf_xgchk_check_lrup_binary
    cf_check_lrup_steps=cf_xgchk_check_lrup_steps
    cf_check_lrup_steps_source=cf_xgchk_check_lrup_steps_source
    cf_check_drup=cf_compdrup_check_drup
    cf_drup_result_init=cf_compdrup_result_init)
  target_link_libraries(test_cf_check_proof PRIVATE cfull_lib)
  set_target_properties(test_cf_check_proof PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cf_check_proof COMMAND test_cf_check_proof)
  # Phase 12 CLI spec: --check-proof standalone JSON verdicts +
  # --certified/--require-proof recording/fence/demote-free cases
  # against synsat_cfull. Works in both build modes (the dispatch
  # TUs are compiled into the exe either way).
  add_test(NAME test_cf_check_proof_cli
    COMMAND ${CMAKE_COMMAND}
            -DEXE=$<TARGET_FILE:synsat_cfull>
            -DPHP_CNF=${CMAKE_CURRENT_SOURCE_DIR}/../tests/data/lrat_isa/php65.cnf
            -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_proof_cli.cmake)
  set_tests_properties(test_cf_check_proof_cli PROPERTIES TIMEOUT 180)
  # Rescoped differential fuzz gate (tools/differential_fuzz.py, team
  # quality N1 downgraded in cross-examination to a parity guard, plus its
  # solver flag-matrix extension). Root-build only: Mode A compares the C
  # (*_cf) checkers against the C++ checkers on identical mutated bytes,
  # so both checker sets must exist. The C++ checker targets are created
  # by the root build before this directory (guarded on below); the *_cf
  # targets are created by cfcert/ after this directory and resolve via
  # the same $<TARGET_FILE:...> generator expressions proof_cli uses.
  # Mode B (solver flag-matrix vs the synsat_cpp oracle) is registered
  # only when the C++ solver target exists: in this tree that target is
  # named `synsat` with OUTPUT_NAME synsat_cpp (there is no target
  # literally named synsat_cpp), so the guard accepts either name. When
  # the oracle is absent (the default build) the solver test is still
  # registered but its wrapper prints a single SKIP line and CTest
  # reports it Skipped via SKIP_REGULAR_EXPRESSION -- never Failed.
  # The Python gate's own --mode solver likewise refuses to run without
  # an explicit --cpp-exe.
  if(NOT CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR
     AND TARGET lrup_check AND TARGET drup_check
     AND TARGET cube_certificate)
    if(NOT Python3_Interpreter_FOUND)
      find_package(Python3 COMPONENTS Interpreter QUIET)
    endif()
    if(Python3_Interpreter_FOUND)
      add_test(NAME test_cf_differential_fuzz
        COMMAND ${CMAKE_COMMAND}
                -DEXE=$<TARGET_FILE:synsat_cfull>
                -DCF_LRUP_CHECK=$<TARGET_FILE:lrup_check_cf>
                -DCPP_LRUP_CHECK=$<TARGET_FILE:lrup_check>
                -DCF_DRUP_CHECK=$<TARGET_FILE:drup_check_cf>
                -DCPP_DRUP_CHECK=$<TARGET_FILE:drup_check>
                -DCF_CUBE_CHECK=$<TARGET_FILE:cube_certificate_cf>
                -DCPP_CUBE_CHECK=$<TARGET_FILE:cube_certificate>
                -DPYTHON_EXECUTABLE=${Python3_EXECUTABLE}
                -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/..
                -DMODE=checker
                -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}
                -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/differential_fuzz_cli.cmake)
      # Sized for <120 s by design (measured in the fuzzgate report);
      # 300 s is CI headroom, not the expected runtime.
      set_tests_properties(test_cf_differential_fuzz PROPERTIES TIMEOUT 300)
      if(TARGET synsat_cpp OR TARGET synsat)
        add_test(NAME test_cf_differential_fuzz_solver
          COMMAND ${CMAKE_COMMAND}
                  -DEXE=$<TARGET_FILE:synsat_cfull>
                  -DCPP_EXE=$<TARGET_FILE:synsat>
                  -DPYTHON_EXECUTABLE=${Python3_EXECUTABLE}
                  -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/..
                  -DMODE=solver
                  -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}
                  -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/differential_fuzz_cli.cmake)
        set_tests_properties(test_cf_differential_fuzz_solver
          PROPERTIES TIMEOUT 300)
      else()
        add_test(NAME test_cf_differential_fuzz_solver
          COMMAND ${CMAKE_COMMAND}
                  -DMODE=solver
                  -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}
                  -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/differential_fuzz_cli.cmake)
        set_tests_properties(test_cf_differential_fuzz_solver PROPERTIES
          TIMEOUT 60
          SKIP_REGULAR_EXPRESSION
            "SKIP: synsat_cpp oracle exe absent")
      endif()
    endif()
  endif()
  # Phase 11A competitive portfolio: lane framework, specialists,
  # cascade race, router shadow (test_cf_competitive) and the
  # detector-prologue log-order port of tests/detector_prologue.cmake.
  add_executable(test_cf_competitive tests/test_cf_competitive.c)
  add_dependencies(test_cf_competitive cf_fake_helper_child)
  target_compile_definitions(test_cf_competitive PRIVATE
    CF_FAKE_HELPER_EXE="$<TARGET_FILE:cf_fake_helper_child>")
  target_link_libraries(test_cf_competitive PRIVATE cfull_lib)
  set_target_properties(test_cf_competitive PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cf_competitive COMMAND test_cf_competitive)
  set_tests_properties(test_cf_competitive PROPERTIES TIMEOUT 300)
  add_executable(test_cf_detector_prologue tests/test_cf_detector_prologue.c)
  target_link_libraries(test_cf_detector_prologue PRIVATE cfull_lib)
  set_target_properties(test_cf_detector_prologue PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cf_detector_prologue COMMAND test_cf_detector_prologue)
  set_tests_properties(test_cf_detector_prologue PROPERTIES TIMEOUT 300)
  # Phase 11b solver cube-and-conquer (cf_cube_search): verdict
  # equivalence vs sequential solves, selector/split bookkeeping in
  # the deterministic no-split regimes, sharing on/off, inprocess
  # wiring, memory-budget retirement, and cube-LRUP packages verified
  # in-process by the cfcert cube checker compiled into cfull_lib.
  add_executable(test_cf_cube_search tests/test_cf_cube_search.c)
  target_include_directories(test_cf_cube_search PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../cfcert)
  target_link_libraries(test_cf_cube_search PRIVATE cfull_lib)
  set_target_properties(test_cf_cube_search PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
  )
  add_test(NAME test_cf_cube_search COMMAND test_cf_cube_search)
  set_tests_properties(test_cf_cube_search PROPERTIES TIMEOUT 300)
  # Phase 11b sharing-audit port (tests/sharing_audit.py): PHP cube
  # runs +/- --no-cube-root verified by the C cube_certificate_cf
  # (root build only: that checker lives in cfcert/). lrat_isa joins
  # only in SYNSAT_BUILD_LRAT_ISA=ON builds (target exists then; the
  # generator expression resolves at generate time).
  if(NOT CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    set(_cf_cube_sharing_lrat_arg "")
    if(SYNSAT_BUILD_LRAT_ISA)
      set(_cf_cube_sharing_lrat_arg -DLRAT_ISA=$<TARGET_FILE:lrat_isa>)
    endif()
    add_test(NAME test_cf_cube_sharing_cli
      COMMAND ${CMAKE_COMMAND}
              -DEXE=$<TARGET_FILE:synsat_cfull>
              -DCUBE_CHECK=$<TARGET_FILE:cube_certificate_cf>
              ${_cf_cube_sharing_lrat_arg}
              -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}
              -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cube_sharing_cli.cmake)
    set_tests_properties(test_cf_cube_sharing_cli PROPERTIES TIMEOUT 300)
  endif()
endif()
