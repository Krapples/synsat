# Standalone consumer proof: this project ONLY uses find_package(synsat)
# against an installed prefix (CMAKE_PREFIX_PATH=<install prefix>). It
# must never reference the synsat source or build trees.
cmake_minimum_required(VERSION 3.20)
project(synsat_consumer LANGUAGES C CXX)

find_package(synsat 0.10 CONFIG REQUIRED)
message(STATUS "synsat_consumer: found synsat version ${synsat_VERSION}")

add_executable(cpp_solver cpp_solver.cpp)
target_compile_features(cpp_solver PRIVATE cxx_std_20)
target_link_libraries(cpp_solver PRIVATE synsat::synsat_core)

add_executable(c_api c_api.c)
set_target_properties(c_api PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_link_libraries(c_api PRIVATE synsat::synsat_core)

enable_testing()
add_test(NAME consumer_cpp_solver COMMAND cpp_solver)
add_test(NAME consumer_c_api COMMAND c_api)

# Header self-containment: one TU per installed header (public and
# component tiers; see docs/LIBRARY_API.md), each TU including exactly
# that header and nothing else. The C API header gets a C11 TU.
set(_consumer_headers
  synsat.hpp
  lrup_proof.hpp
  drup_check.hpp
  lrup_check.hpp
  lrup_binary.hpp
  cube_certificate.hpp
  farkas.hpp
  gf2_dep_check.hpp
  math_certificate.hpp
  version.hpp
  competitive_search.hpp
  binary_factor.hpp
  cube_search.hpp
  xor_gauss.hpp
  lp_guide.hpp
  synthesis.hpp
  aiger_export.hpp
  complexity_bounds.hpp
  constructive.hpp
  multi_synthesis.hpp
  math_certificate_store.hpp)
set(_header_tus "")
foreach(_h IN LISTS _consumer_headers)
  string(REPLACE "." "_" _tu_name "${_h}")
  set(_tu "${CMAKE_CURRENT_BINARY_DIR}/headers/check_${_tu_name}.cpp")
  file(WRITE "${_tu}" "#include <synsat/${_h}>\n")
  list(APPEND _header_tus "${_tu}")
endforeach()
add_library(header_checks OBJECT ${_header_tus})
target_compile_features(header_checks PRIVATE cxx_std_20)
target_link_libraries(header_checks PRIVATE synsat::synsat_core)

file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/headers/check_synsat_c_api_h.c"
  "#include <synsat/synsat_c_api.h>\n")
add_library(header_c_checks OBJECT
  "${CMAKE_CURRENT_BINARY_DIR}/headers/check_synsat_c_api_h.c")
set_target_properties(header_c_checks PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_link_libraries(header_c_checks PRIVATE synsat::synsat_core)
