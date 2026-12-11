# qumirc --export: the object keeps only the named functions global, `used` ones
# and generic instances included. Runs qumirc on SOURCE and nm on the objects.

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
