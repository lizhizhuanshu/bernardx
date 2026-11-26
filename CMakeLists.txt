cmake_minimum_required(VERSION 3.26)

project(bernardx LANGUAGES CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# ── Third-party dependency paths ──────────────────────────────────────────────
# Defaults point to git submodules under 3rd/.
# Parent projects can override any path via cache variable.

set(BERNARDX_3RD_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rd" CACHE PATH "Third-party deps root")

set(ASIO_DIR        "${BERNARDX_3RD_DIR}/asio"           CACHE PATH "asio source dir")
set(ASYNC_SIMPLE_DIR "${BERNARDX_3RD_DIR}/async_simple"  CACHE PATH "async_simple source dir")
set(LUA_DIR         "${BERNARDX_3RD_DIR}/lua"            CACHE PATH "lua source dir")
set(SOL2_DIR        "${BERNARDX_3RD_DIR}/sol2"           CACHE PATH "sol2 source dir")
set(SPDLOG_DIR      "${BERNARDX_3RD_DIR}/spdlog"         CACHE PATH "spdlog source dir")
set(OPENSSL_DIR     "${BERNARDX_3RD_DIR}/openssl"        CACHE PATH "openssl source dir")
set(CINATRA_DIR     "${BERNARDX_3RD_DIR}/cinatra"        CACHE PATH "cinatra source dir")
set(JSON_DIR        "${BERNARDX_3RD_DIR}/json"            CACHE PATH "nlohmann json source dir")
set(GFLAGS_DIR      "${BERNARDX_3RD_DIR}/gflags"         CACHE PATH "gflags source dir")
set(GOOGLETEST_DIR  "${BERNARDX_3RD_DIR}/googletest"     CACHE PATH "googletest source dir")

add_definitions(-DASIO_STANDALONE)

# ── asio (header-only) ────────────────────────────────────────────────────────
# Provide asio_SOURCE_DIR so cinatra's CMake can reuse it.
set(asio_SOURCE_DIR ${ASIO_DIR} CACHE PATH "asio source" FORCE)

# ── async_simple ──────────────────────────────────────────────────────────────
set(ASYNC_SIMPLE_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
set(ASYNC_SIMPLE_EXAMPLES OFF CACHE BOOL "" FORCE)
set(ASYNC_SIMPLE_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(ASYNC_SIMPLE_ENABLE_BENCHMARKS OFF CACHE BOOL "" FORCE)
set(ASYNC_SIMPLE_BUILD_MODULES OFF CACHE BOOL "" FORCE)
set(ASYNC_SIMPLE_BUILD_DEMO_EXAMPLE OFF CACHE BOOL "" FORCE)
# Set async_simple_SOURCE_DIR so cinatra reuses this instead of fetching again
set(async_simple_SOURCE_DIR ${ASYNC_SIMPLE_DIR} CACHE PATH "async_simple source" FORCE)
add_subdirectory(${ASYNC_SIMPLE_DIR})

# ── Lua ───────────────────────────────────────────────────────────────────────
file(GLOB LUA_SOURCES ${LUA_DIR}/*.c)
list(FILTER LUA_SOURCES EXCLUDE REGEX ".*ltests\\.c|.*onelua\\.c")
add_library(lua STATIC ${LUA_SOURCES})
target_include_directories(lua PUBLIC ${LUA_DIR})
option(BERNARDX_LUA_AS_CXX
    "Compile Lua as C++: a yield or a Lua error then unwinds the C++ frames in
    between and runs their destructors (see cmake/lua_as_cxx.h). OFF builds
    Lua as C99, where lua_yield / lua_error leave by longjmp and abandon
    every C++ frame up to lua_resume without running a single destructor."
    ON)
if(BERNARDX_LUA_AS_CXX)
    # ldo.c: "By default, Lua handles errors with exceptions when compiling as
    # C++ code" — and lua_yieldk raises LUA_YIELD through that same throw. The
    # unwind destroys whatever the crossed frames own, so a binding can no
    # longer strand its locals at a yield or at a luaL_error.
    #
    # luaconf.h gates its internal macros on LUA_CORE / LUA_LIB, and each Lua
    # file defines one of them on its own first lines — after the forced
    # header below has already run. Repeat the file's own define up front, read
    # from the file rather than from a hand-kept list, so a Lua upgrade cannot
    # drift. A file that defines neither gets neither, exactly as before.
    foreach(src IN LISTS LUA_SOURCES)
        file(STRINGS "${src}" lua_head LIMIT_COUNT 20)
        set(lua_def "")
        foreach(line IN LISTS lua_head)
            if(line MATCHES "^#[ \t]*define[ \t]+LUA_CORE([ \t]|$)")
                set(lua_def LUA_CORE)
            elseif(line MATCHES "^#[ \t]*define[ \t]+LUA_LIB([ \t]|$)")
                set(lua_def LUA_LIB)
            endif()
        endforeach()
        set(lua_props LANGUAGE CXX)
        if(lua_def)
            # Defined as empty, exactly like the file defines it: a plain -D
            # would make it `1`, and GCC warns when the file's own #define
            # then redefines it.
            list(APPEND lua_props COMPILE_DEFINITIONS "${lua_def}=")
        endif()
        set_source_files_properties("${src}" PROPERTIES ${lua_props})
    endforeach()
    target_compile_options(lua PRIVATE -fexceptions
        -include "${CMAKE_CURRENT_SOURCE_DIR}/cmake/lua_as_cxx.h")
else()
    set_property(TARGET lua PROPERTY C_STANDARD 99)
endif()
if(UNIX)
    target_link_libraries(lua PRIVATE dl m)
endif()

# ── sol2 ──────────────────────────────────────────────────────────────────────
set(SOL2_INSTALL OFF CACHE BOOL "" FORCE)
add_subdirectory(${SOL2_DIR})

# ── spdlog ────────────────────────────────────────────────────────────────────
set(SPDLOG_HEADER_ONLY ON CACHE BOOL "" FORCE)
add_subdirectory(${SPDLOG_DIR})

# ── OpenSSL ───────────────────────────────────────────────────────────────────
if(ENABLE_SSL)
    find_package(OpenSSL QUIET)
    if(NOT OpenSSL_FOUND)
        include(${CINATRA_DIR}/cmake/find_openssl.cmake)
    endif()
endif()

# ── cinatra ───────────────────────────────────────────────────────────────────
if(NOT ENABLE_SSL)
    set(ENABLE_SSL OFF CACHE BOOL "" FORCE)
endif()
set(BUILD_UNIT_TESTS OFF CACHE BOOL "" FORCE)
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(BUILD_PRESS_TOOL OFF CACHE BOOL "" FORCE)
# Allow CINATRA_DIR to point outside this source tree (e.g. parent project override)
string(FIND "${CINATRA_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/" _cinatra_pos)
if(_cinatra_pos EQUAL 0)
    add_subdirectory(${CINATRA_DIR})
else()
    add_subdirectory(${CINATRA_DIR} ${CMAKE_BINARY_DIR}/cinatra)
endif()

# ── nlohmann/json ────────────────────────────────────────────────────────────
set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
add_subdirectory(${JSON_DIR})

# Export source dirs to parent scope
set(asio_SOURCE_DIR ${ASIO_DIR} PARENT_SCOPE)
set(cinatra_SOURCE_DIR ${CINATRA_DIR} PARENT_SCOPE)

# ── BernardX library ─────────────────────────────────────────────────────────

add_library(bernardx_lib STATIC
    src/lua/lua_runtime.cc
    src/lua/timer_manager.cc
    src/lua/coroutine_pool.cc
    src/lua/http_library.cc
    src/lua/json_library.cc
    src/lua/fs_library.cc
    src/lua/resource_library.cc
    src/lua/async_io_library.cc
    src/lua/file_system_resource_provider.cc
)
target_include_directories(bernardx_lib PUBLIC src/lua)
cinatra_use_third_party_headers(bernardx_lib)
target_include_directories(bernardx_lib SYSTEM PRIVATE ${CINATRA_DIR}/include)
if(OpenSSL_FOUND)
    target_compile_definitions(bernardx_lib PUBLIC CINATRA_ENABLE_SSL)
endif()
find_package(Threads REQUIRED)
target_link_libraries(bernardx_lib PUBLIC
    sol2::sol2
    spdlog::spdlog_header_only
    lua
    async_simple_static
    nlohmann_json::nlohmann_json
)
target_link_libraries(bernardx_lib PRIVATE
    Threads::Threads
)
# libdl is POSIX-only. On Windows asio additionally needs winsock.
if(WIN32)
    target_link_libraries(bernardx_lib PRIVATE ws2_32 mswsock)
else()
    target_link_libraries(bernardx_lib PRIVATE dl)
endif()
if(OpenSSL_FOUND)
    target_link_libraries(bernardx_lib PRIVATE OpenSSL::SSL OpenSSL::Crypto)
endif()

# ── bernardx executable ──────────────────────────────────────────────────────

if(NOT BERNARDX_BUILD_EXECUTABLE)
    return()
endif()

set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
# Suppress gflags' own bundled tests (gflags_unittest etc.) — they are unrelated
# to bernardx and fail for environment reasons, cluttering ctest output.
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(CMAKE_POLICY_VERSION_MINIMUM 3.5 CACHE INTERNAL "")
add_subdirectory(${GFLAGS_DIR})

add_executable(bernardx src/main.cc)
target_link_libraries(bernardx PRIVATE bernardx_lib gflags)
target_include_directories(bernardx PRIVATE ${CMAKE_SOURCE_DIR}/src/lua)
target_include_directories(bernardx SYSTEM PRIVATE ${CINATRA_DIR}/include)
cinatra_use_third_party_headers(bernardx)

# ── Tests ────────────────────────────────────────────────────────────────────

if(BERNARDX_BUILD_TESTS)
    enable_testing()
    add_subdirectory(${GOOGLETEST_DIR})

    file(GLOB TEST_SOURCES tests/*.cc)
    add_executable(bernardx_test ${TEST_SOURCES})
    target_compile_definitions(bernardx_test PRIVATE
        BERNARDX_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data"
        BERNARDX_LUA_AS_CXX=$<BOOL:${BERNARDX_LUA_AS_CXX}>)
    target_link_libraries(bernardx_test PRIVATE bernardx_lib GTest::gtest_main)
    target_include_directories(bernardx_test PRIVATE ${CMAKE_SOURCE_DIR}/src/lua)
    target_include_directories(bernardx_test SYSTEM PRIVATE ${CINATRA_DIR}/include)
    cinatra_use_third_party_headers(bernardx_test)

    include(GoogleTest)
    gtest_discover_tests(bernardx_test)
endif()

# ── Install ──────────────────────────────────────────────────────────────────

include(GNUInstallDirs)

install(TARGETS bernardx
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
