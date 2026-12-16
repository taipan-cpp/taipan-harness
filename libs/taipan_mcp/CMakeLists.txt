# libs/taipan_mcp — isolated C++26 MCP SDK (Wave 1).
#
# Header-only INTERFACE library. Depends ONLY on taipan::codec from the
# FetchContent-provided taipan (INTENTS.md §1: no harness/ headers, no other
# internal layer). The P2996/P3394 reflection rungs are inert here — they come
# alive in the consumer TU that links taipan::codec (its INTERFACE -freflection
# flag propagates here), exactly the pattern AGENTS.md pins down.

cmake_minimum_required(VERSION 3.30)

add_library(taipan_mcp INTERFACE)
add_library(taipan::mcp ALIAS taipan_mcp)

target_include_directories(taipan_mcp INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

# Wave 2: streamable_http_transport.hpp consumes taipan::core (Router /
# RequestHead / ByteStream / RawResponse from the public web_core SDK). Still
# zero harness/ headers — INTENTS.md §1 holds; the TCP adapter (taipan::http1 /
# taipan::http2) stays in the consumer TU (examples / tests).
target_link_libraries(taipan_mcp INTERFACE taipan::codec taipan::core)

target_compile_features(taipan_mcp INTERFACE cxx_std_26)
set_target_properties(taipan_mcp PROPERTIES INTERFACE_CXX_EXTENSIONS OFF)

if(MCP_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt")
    add_subdirectory(tests)
endif()
