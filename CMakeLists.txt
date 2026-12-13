cmake_minimum_required(VERSION 3.30)
project(qumir VERSION 1.1.0)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
# No C++20 modules here: without this, CMake 3.28+ with Ninja and GCC 14+ scans every
# file for them and adds -fmodules-ts, which also makes ccache skip the compile.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

option(QUMIR_BUILD_TESTS "Build Qumir tests" OFF)
option(QUMIR_USE_CCACHE "Compile through ccache when it is installed" ON)
option(QUMIR_LLVM_LINK_SHARED "Link the shared libLLVM instead of static LLVM archives" OFF)
option(QUMIR_ENABLE_TPDE "Build the TPDE codegen backend, qumiri and qumirc --tpde (AArch64 and x86-64 Linux, LLVM 22.1/23.1)" OFF)
set(QUMIR_BUILD_NUMBER "0" CACHE STRING "Build number, becomes the Debian revision after the hyphen")

# The upstream version is bumped by hand above; the build number rides along as the
# Debian revision, so the package version reads 1.1.0-42.
set(QUMIR_DEB_VERSION "${PROJECT_VERSION}-${QUMIR_BUILD_NUMBER}")

# Only major.minor names the install tree, so patch releases replace files in place.
set(QUMIR_RELEASE "${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}")

# The commit of this source tree, or "unknown". A tree without its own .git, such as an
# unpacked tarball inside another work tree, must not take that tree's commit.
set(QUMIR_GIT_COMMIT "unknown")
execute_process(
    COMMAND git rev-parse --show-toplevel HEAD --git-path logs/HEAD
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE git_rev_parse
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)
string(REPLACE "\n" ";" git_rev_parse "${git_rev_parse}")
list(LENGTH git_rev_parse git_rev_parse_lines)
if(git_rev_parse_lines EQUAL 3)
    list(GET git_rev_parse 0 git_toplevel)
    file(REAL_PATH "${git_toplevel}" git_toplevel)
    file(REAL_PATH "${CMAKE_CURRENT_SOURCE_DIR}" git_source_dir)
    if(git_toplevel STREQUAL git_source_dir)
        list(GET git_rev_parse 1 QUMIR_GIT_COMMIT)
        # Configure again when HEAD moves, so qumirc --transformed-ast never names a stale commit.
        list(GET git_rev_parse 2 git_head_log)
        cmake_path(ABSOLUTE_PATH git_head_log BASE_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
        if(EXISTS "${git_head_log}")
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${git_head_log}")
        endif()
    endif()
endif()

# Build number 0 means a working copy; anything else comes from CI and names a package.
string(TIMESTAMP QUMIR_BUILD_DATE "%Y-%m-%d" UTC)
if(QUMIR_BUILD_NUMBER STREQUAL "0")
    set(QUMIR_VERSION_STRING "dev,${QUMIR_BUILD_DATE}")
else()
    if(NOT QUMIR_GIT_COMMIT STREQUAL "unknown")
        string(SUBSTRING "${QUMIR_GIT_COMMIT}" 0 7 QUMIR_GIT_SHA)
        set(QUMIR_VERSION_STRING "${PROJECT_VERSION}-${QUMIR_BUILD_NUMBER},${QUMIR_GIT_SHA},${QUMIR_BUILD_DATE}")
    else()
        set(QUMIR_VERSION_STRING "${PROJECT_VERSION}-${QUMIR_BUILD_NUMBER},${QUMIR_BUILD_DATE}")
    endif()
endif()
message(STATUS "Qumir version string: ${QUMIR_VERSION_STRING}")
set(QUMIR_PRIVATE_DIR "lib/qumir-${QUMIR_RELEASE}")
set(QUMIR_PRIVATE_BINDIR "${QUMIR_PRIVATE_DIR}/bin")
set(QUMIR_PRIVATE_LIBDIR "${QUMIR_PRIVATE_DIR}/lib")

# Set before any target exists.
# A launcher passed on the command line (CI does) or by a parent project takes precedence.
if(QUMIR_USE_CCACHE AND NOT CMAKE_C_COMPILER_LAUNCHER AND NOT CMAKE_CXX_COMPILER_LAUNCHER)
    find_program(CCACHE_PROGRAM ccache)
    if(CCACHE_PROGRAM)
        set(CMAKE_C_COMPILER_LAUNCHER ${CCACHE_PROGRAM})
        set(CMAKE_CXX_COMPILER_LAUNCHER ${CCACHE_PROGRAM})
        message(STATUS "ccache: using ${CCACHE_PROGRAM}")
    else()
        message(STATUS "ccache: not found, compiling directly")
    endif()
elseif(CMAKE_C_COMPILER_LAUNCHER OR CMAKE_CXX_COMPILER_LAUNCHER)
    message(STATUS "ccache: compiler launcher already set (C: '${CMAKE_C_COMPILER_LAUNCHER}', C++: '${CMAKE_CXX_COMPILER_LAUNCHER}')")
else()
    message(STATUS "ccache: disabled")
endif()

if(QUMIR_ENABLE_TPDE)
    include(cmake/QumirTpde.cmake)
endif()

add_subdirectory(qumir)
if(QUMIR_BUILD_TESTS)
    enable_testing()
    add_subdirectory(test)
endif()
add_subdirectory(bin)

# Only the standalone build packages itself; embedded in another project its CPack
# configuration would overwrite the outer one.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND PROJECT_IS_TOP_LEVEL)
    include(cmake/QumirPackaging.cmake)
endif()
