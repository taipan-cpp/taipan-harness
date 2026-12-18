# examples — runnable MCP servers (Wave 2 + Wave 3).
#
# Consumer TUs (NOT part of the isolated libs/taipan_mcp layer): own the TCP
# binding via the public taipan::http1 / taipan::http2 adapters and the epoll
# reactor, plus the P3394-annotated tool/prompt structs whose reflection rungs
# come alive HERE (taipan::codec propagates -freflection through
# target_link_libraries, exactly the AGENTS.md §4 pattern).

cmake_minimum_required(VERSION 3.30)

add_subdirectory(mcp_demo_server)
add_subdirectory(realworld_mcp_server)
add_subdirectory(quickstart_mcp)
