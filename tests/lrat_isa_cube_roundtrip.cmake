# Synthesize with a cube split and binary cube-LRUP packages, then check the
# refuted budget's package with lrat_isa --cube-lrup.
# cmake -DSYNTH=... -DCHECKER=... -DPREFIX=... -P lrat_isa_cube_roundtrip.cmake
file(REMOVE "${PREFIX}.k5.cube-lrupb")
execute_process(COMMAND "${SYNTH}" --n 3 --tt 96 --start 5 --max 5 --cubes 4
                        --lrup-binary-prefix "${PREFIX}"
                RESULT_VARIABLE synth_result OUTPUT_VARIABLE synth_output ERROR_VARIABLE synth_error)
if(NOT synth_result EQUAL 0 OR NOT synth_output MATCHES "UNSAT_WITHIN_RANGE")
  message(FATAL_ERROR "synthesis exit ${synth_result}, expected XOR3 UNSAT at 5 gates:\n${synth_output}${synth_error}")
endif()
execute_process(COMMAND "${CHECKER}" --cube-lrup "${PREFIX}.k5.cube-lrupb"
                RESULT_VARIABLE check_result OUTPUT_VARIABLE check_output ERROR_VARIABLE check_error)
if(NOT check_result EQUAL 0 OR NOT check_output MATCHES "s VERIFIED UNSAT")
  message(FATAL_ERROR "lrat_isa rejected the binary cube package (exit ${check_result}):\n${check_output}${check_error}")
endif()
