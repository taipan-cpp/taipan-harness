# libs/harness_core — multi-provider streaming LLM client (Wave 4.1).
#
# `taipan::harness` (ALIAS `taipan_harness_core` per the task target name):
#   * public headers in include/taipan/harness (taipan::harness namespace);
#   * the only compiled TU is src/llm_client.cpp — it alone includes the OS
#     networking headers (<sys/socket.h>, <netdb.h>, <sys/epoll.h>);
#   * depends on taipan::codec, taipan::core, taipan::io::epoll (FetchContent).
#
# INTENTS.md §1 isolation: libs/taipan_mcp NEVER links this library — the
# dependency edge is one-way (taipan_mcp stays 100% autonomous).

cmake_minimum_required(VERSION 3.30)

add_library(taipan_harness_core INTERFACE)
add_library(taipan::harness ALIAS taipan_harness_core)

target_include_directories(taipan_harness_core INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_link_libraries(taipan_harness_core INTERFACE taipan::codec taipan::core taipan::io::epoll)

target_compile_features(taipan_harness_core INTERFACE cxx_std_26)
set_target_properties(taipan_harness_core PROPERTIES INTERFACE_CXX_EXTENSIONS OFF)

# Compiled transport TU: the static library carries the non-blocking epoll
# client. It is built WITHOUT -freflection (the headers are reflection-free:
# provider_config uses a hand-rolled scanner, sse_stream_parser uses the
# non-reflection rungs of taipan::codec). g++-16 reflection fragility stays
# confined to the consumer TUs (tests), exactly the AGENTS.md §4 pattern.
add_library(taipan_harness_core_transport STATIC
    src/llm_client.cpp
)
add_library(taipan::harness::transport ALIAS taipan_harness_core_transport)

target_include_directories(taipan_harness_core_transport PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(taipan_harness_core_transport PUBLIC taipan_harness_core)
target_compile_features(taipan_harness_core_transport PUBLIC cxx_std_26)
set_target_properties(taipan_harness_core_transport PROPERTIES CXX_EXTENSIONS OFF)

if(MCP_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt")
    add_subdirectory(tests)
endif()
