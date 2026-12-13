# Writes OUTPUT with the commit of SOURCE_DIR. It runs at every build and rewrites OUTPUT only
# when the commit changed, so qumirc --transformed-ast names the commit it is built from.
execute_process(
    COMMAND git rev-parse HEAD
    WORKING_DIRECTORY ${SOURCE_DIR}
    OUTPUT_VARIABLE commit
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)
if(NOT commit)
    set(commit unknown)
endif()
file(CONFIGURE OUTPUT ${OUTPUT} CONTENT "#pragma once\n#define QUMIR_COMMIT \"${commit}\"\n" @ONLY)
