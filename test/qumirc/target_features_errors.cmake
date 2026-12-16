# qumirc --target-features: a malformed, empty or unknown feature list fails
# with an error instead of crashing or only warning.

function(expect_error pattern)
    execute_process(
        COMMAND ${QUMIRC} --core -c --wasm32 ${ARGN} ${SOURCE} -o ${OUTPUT_DIR}/features_error.o
        RESULT_VARIABLE rc ERROR_VARIABLE stderr)
    if(NOT rc EQUAL 1 OR NOT stderr MATCHES "${pattern}")
        message(FATAL_ERROR "qumirc ${ARGN} must exit 1 with '${pattern}', got ${rc}: ${stderr}")
    endif()
endfunction()

expect_error("expected a comma separated list" --target-features bogus)
expect_error("expected a comma separated list" --target-features +simd128,bogus)
expect_error("expected a comma separated list" --target-features +simd128,,+bulk-memory)
expect_error("expected a comma separated list" --target-features "")
expect_error("unknown target feature 'bogus'" --target-features +bogus)
