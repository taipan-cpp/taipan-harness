# examples/mcp_demo_server — runnable MCP server (Wave 2).
#
# Consumer TU (NOT part of the isolated libs/taipan_mcp layer): owns the TCP
# binding via the public taipan::http1 / taipan::http2 adapters and the epoll
# reactor, plus the P3394-annotated tool structs whose reflection rungs come
# alive here (taipan::codec propagates -freflection through target_link_libraries,
# exactly the AGENTS.md §4 pattern).

cmake_minimum_required(VERSION 3.30)

add_subdirectory(mcp_demo_server)
