cmake_minimum_required(VERSION 3.30)

project(taipan-harness
    VERSION 0.1.0
    DESCRIPTION "Isolated C++26 MCP SDK layer (taipan::mcp) on top of taipan (FetchContent); Wave 1: JSON-RPC 2.0 core + P2996/P3394 zero-boilerplate tool schemas"
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(MCP_BUILD_TESTS "Build taipan::mcp unit and integration tests" ON)
option(MCP_BUILD_EXAMPLES "Build taipan::mcp runnable examples" ON)

# --- taipan via FetchContent ---------------------------------------------------
# FETCHCONTENT_SOURCE_DIR_TAIPAN may point at ../taipan for an instant local
# build without internet; falls back to the GitHub repo (INTENTS.md §3).
include(FetchContent)

set(FETCHCONTENT_SOURCE_DIR_TAIPAN "${CMAKE_CURRENT_SOURCE_DIR}/../taipan"
    CACHE PATH "Local taipan source dir (overrides the GitHub fetch when set)"
)

FetchContent_Declare(
    taipan
    GIT_REPOSITORY https://github.com/taipan-cpp/taipan.git
    GIT_TAG main
)

# Force the sub-build off: we only consume taipan::codec/core/http1/http2/io::epoll.
set(TAIPAN_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(TAIPAN_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)

FetchContent_MakeAvailable(taipan)

# --- GoogleTest via FetchContent -----------------------------------------------
set(FETCHCONTENT_SOURCE_DIR_GOOGLETEST "/usr/src/googletest"
    CACHE PATH "Local googletest source dir (overrides the GitHub fetch when set)"
)

FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG v1.17.0
)
FetchContent_MakeAvailable(googletest)
include(GoogleTest)

if(MCP_BUILD_TESTS)
    enable_testing()
endif()

add_subdirectory(libs/taipan_mcp)
add_subdirectory(libs/taipan_llm)
add_subdirectory(libs/taipan_watchdog)
add_subdirectory(libs/harness_core)

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/apps/CMakeLists.txt")
    add_subdirectory(apps)
endif()

if(MCP_BUILD_EXAMPLES AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/examples/CMakeLists.txt")
    add_subdirectory(examples)
endif()
