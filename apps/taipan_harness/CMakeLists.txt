# apps/taipan_harness — live Wave-4.3 harness executable (CLI / REPL).
#
# Consumer TU (NOT part of any isolated SDK layer): owns the process entry
# point, mounts BuiltinToolsPlugin + WatchdogPlugin + McpClientPlugin on a
# Context and runs WaveQueue waves or the stdin REPL. The -freflection rung
# never wakes here (no parse_into call) — reflection cost stays in the
# library TUs that already pay it.

cmake_minimum_required(VERSION 3.30)

add_executable(taipan_harness main.cpp)

target_link_libraries(taipan_harness PRIVATE
    taipan::harness   # microkernel + AgentLoop/WaveQueue + AppConfig/McpClientPlugin
    taipan::mcp       # public header surface the plugin aggregates (header-only)
    taipan::io::epoll # epoll budget the MCP client dial path shares
)

target_compile_features(taipan_harness PRIVATE cxx_std_26)
set_target_properties(taipan_harness PROPERTIES
    CXX_EXTENSIONS OFF
)

install(TARGETS taipan_harness RUNTIME DESTINATION bin)