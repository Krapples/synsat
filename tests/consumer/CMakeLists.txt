# Standalone consumer proof: this project ONLY uses find_package(synsat)
# against an installed prefix (CMAKE_PREFIX_PATH=<install prefix>). It
# must never reference the synsat source or build trees.
cmake_minimum_required(VERSION 3.20)
project(synsat_consumer LANGUAGES C)

find_package(synsat 0.10 CONFIG REQUIRED)
message(STATUS "synsat_consumer: found synsat version ${synsat_VERSION}")

add_executable(cf_solver cf_solver.c)
set_target_properties(cf_solver PROPERTIES C_STANDARD 17 C_STANDARD_REQUIRED ON)
target_link_libraries(cf_solver PRIVATE synsat::cfull_lib)

add_executable(c_api c_api.c)
set_target_properties(c_api PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_link_libraries(c_api PRIVATE synsat::synsat_c_api)

enable_testing()
add_test(NAME consumer_cf_solver COMMAND cf_solver)
add_test(NAME consumer_c_api COMMAND c_api)

# Header self-containment: one TU per installed header (public and
# component tiers; see docs/LIBRARY_API.md), each TU including exactly
# that header and nothing else. The OBJECT library links the three
# component libraries only for their include directories; no symbols
# are pulled (and the cfcert_lib/synth_c_lib co-link restriction for
# executables does not apply to include-only use).
set(_consumer_headers
  synsat_c_api.h
  version.h
  cf_allocator.h
  cf_binary_factor.h
  cf_check_proof.h
  cf_cnf.h
  cf_competitive.h
  cf_cube.h
  cf_cube_search.h
  cf_decompress.h
  cf_dimacs.h
  cf_drup.h
  cf_external.h
  cf_farkas.h
  cf_feature_transform.h
  cf_gf2dep.h
  cf_inprocess.h
  cf_kissat_wrapper.h
  cf_lp_guide.h
  cf_lrat_glue.h
  cf_lrup.h
  cf_lrup_binary.h
  cf_lrup_log.h
  cf_math.h
  cf_memory_info.h
  cf_mt64.h
  cf_options.h
  cf_propagate.h
  cf_registry.h
  cf_sha256.h
  cf_solver.h
  cf_stats.h
  cf_symmetry.h
  cf_tempfile.h
  cf_thread.h
  cf_util.h
  cf_vec.h
  cf_xor_gauss.h
  cs_aiger.h
  cs_bounds.h
  cs_constructive.h
  cs_math_store.h
  cs_multi.h
  cs_synth.h
  cs_synthesis.h)
set(_header_tus "")
foreach(_h IN LISTS _consumer_headers)
  string(REPLACE "." "_" _tu_name "${_h}")
  set(_tu "${CMAKE_CURRENT_BINARY_DIR}/headers/check_${_tu_name}.c")
  file(WRITE "${_tu}" "#include <synsat/${_h}>\n")
  list(APPEND _header_tus "${_tu}")
endforeach()
add_library(header_checks OBJECT ${_header_tus})
set_target_properties(header_checks PROPERTIES C_STANDARD 17 C_STANDARD_REQUIRED ON)
target_link_libraries(header_checks PRIVATE
  synsat::synsat_c_api synsat::cfcert_lib synsat::synth_c_lib)
