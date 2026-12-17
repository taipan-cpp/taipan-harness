# examples/realworld_mcp_server — reference MCP server over the RealWorld domain
# (Wave 3).
#
# Consumer TU (NOT part of the isolated libs/taipan_mcp layer): owns the TCP
# binding via the public taipan::http1 / taipan::http2 adapters and the epoll
# reactor, the P3394-annotated tool/prompt argument structs (reflection rungs
# come alive HERE exactly as AGENTS.md §4 pins down), and wires the
# realworld::core domain (InMemory repository adapters + use cases) from the
# FetchContent-provided taipan into an mcp_server (tools + resources + prompts).
#
# realworld_core is declared in THIS consumer CMakeLists (NOT inside
# libs/taipan_mcp): it is an INTERFACE target over the public headers of the
# connected taipan SDK (${taipan_SOURCE_DIR}/examples/realworld/core/include),
# so no ../taipan sources are copied (INTENTS.md §1 isolation holds for the
# library layer; this file lives in the consumer layer).

cmake_minimum_required(VERSION 3.30)

add_library(realworld_core INTERFACE)

target_include_directories(realworld_core INTERFACE
    ${taipan_SOURCE_DIR}/examples/realworld/core/include
)

target_link_libraries(realworld_core INTERFACE taipan::codec)

target_compile_features(realworld_core INTERFACE cxx_std_26)
set_target_properties(realworld_core PROPERTIES INTERFACE_CXX_EXTENSIONS OFF)

add_executable(realworld_mcp_server main.cpp)

target_link_libraries(realworld_mcp_server PRIVATE
    taipan::mcp
    taipan::http1
    taipan::http2
    taipan::io::epoll
    realworld_core
)

target_compile_features(realworld_mcp_server PRIVATE cxx_std_26)
set_target_properties(realworld_mcp_server PROPERTIES
    CXX_EXTENSIONS OFF
)
