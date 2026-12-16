# qumirc --target-features: the features reach the wasm target machine, which
# lists them in the target_features section. Runs qumirc -S on SOURCE.

function(assembly out)
    execute_process(
        COMMAND ${QUMIRC} --core -S -O3 --wasm32 ${ARGN} ${SOURCE} -o ${OUTPUT_DIR}/features.s
        RESULT_VARIABLE rc)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "qumirc ${ARGN} failed")
    endif()
    file(READ ${OUTPUT_DIR}/features.s text)
    set(${out} "${text}" PARENT_SCOPE)
endfunction()

assembly(plain)
if(plain MATCHES "\"simd128\"")
    message(FATAL_ERROR "without --target-features the target_features section must not list simd128")
endif()

assembly(simd --target-features +simd128)
if(NOT simd MATCHES "\"simd128\"")
    message(FATAL_ERROR "with --target-features +simd128 the target_features section must list simd128")
endif()
