# qumirc --export: the object, native or wasm, keeps only the named functions
# global, `used` ones and generic instances included; an unknown name and a
# linked output are errors. Runs qumirc on SOURCE and llvm-nm on the objects.

function(global_symbols object out)
    execute_process(COMMAND ${NM} -g ${object} OUTPUT_VARIABLE listing RESULT_VARIABLE rc)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "nm failed on ${object}")
    endif()
    string(REGEX MATCHALL "[^\n]+" lines "${listing}")
    set(names)
    foreach(line IN LISTS lines)
        # Defined symbols only; Mach-O prefixes C names with an underscore.
        if(line MATCHES "^[0-9a-fA-F]+ [A-TV-Z] (.+)$")
            string(REGEX REPLACE "^_" "" name "${CMAKE_MATCH_1}")
            list(APPEND names "${name}")
        endif()
    endforeach()
    list(SORT names)
    set(${out} "${names}" PARENT_SCOPE)
endfunction()

function(compile object)
    execute_process(
        COMMAND ${QUMIRC} --core -c -O3 ${ARGN} ${SOURCE} -o ${object}
        RESULT_VARIABLE rc)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "qumirc ${ARGN} failed")
    endif()
endfunction()

function(expect_error)
    execute_process(
        COMMAND ${QUMIRC} --core -O3 ${ARGN} ${SOURCE} -o ${OUTPUT_DIR}/error.o
        RESULT_VARIABLE rc ERROR_VARIABLE stderr)
    if(rc EQUAL 0 OR NOT stderr MATCHES "--export: ")
        message(FATAL_ERROR "qumirc ${ARGN} must fail with an --export error, got ${rc}: ${stderr}")
    endif()
endfunction()

expect_error(-c --export entry --export missing)
expect_error(--export entry --wasm32)

compile(${OUTPUT_DIR}/all.o)
global_symbols(${OUTPUT_DIR}/all.o all)
if(NOT "kept" IN_LIST all)
    message(FATAL_ERROR "without --export the `used` function must be global, nm -g shows: ${all}")
endif()

compile(${OUTPUT_DIR}/export.o --export entry)
global_symbols(${OUTPUT_DIR}/export.o exported)
if(NOT exported STREQUAL "entry")
    message(FATAL_ERROR "with --export entry only entry may be global, nm -g shows: ${exported}")
endif()

foreach(bits 32 64)
    compile(${OUTPUT_DIR}/export${bits}.o --export entry --wasm${bits})
    global_symbols(${OUTPUT_DIR}/export${bits}.o exported)
    if(NOT exported STREQUAL "entry")
        message(FATAL_ERROR "with --export entry --wasm${bits} only entry may be global, nm -g shows: ${exported}")
    endif()
endforeach()
