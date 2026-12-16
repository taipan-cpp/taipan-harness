# examples/mcp_demo_server — runnable MCP server (Wave 2).
#
# Consumer TU (NOT part of the isolated libs/taipan_mcp layer): owns the TCP
# binding via the public taipan::http1 / taipan::http2 adapters and the epoll
# reactor, plus the P3394-annotated tool structs whose reflection rungs come
# alive here (taipan::codec propagates -freflection through target_link_libraries,
# exactly the AGENTS.md §4 pattern).

cmake_minimum_required(VERSION 3.30)

add_executable(mcp_demo_server main.cpp)

target_link_libraries(mcp_demo_server PRIVATE
    taipan::mcp
    taipan::http1
    taipan::http2
    taipan::io::epoll
)

target_compile_features(mcp_demo_server PRIVATE cxx_std_26)
set_target_properties(mcp_demo_server PROPERTIES
    CXX_EXTENSIONS OFF
)
