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

# Short alias `tpn` -> `taipan_harness`, created only at `cmake --install`
# time (kept out of the build tree and out of git; DESTDIR-safe).
install(CODE "execute_process(COMMAND \${CMAKE_COMMAND} -E create_symlink taipan_harness \$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/bin/tpn RESULT_VARIABLE _tpn_symlink_rc)")
install(CODE "if(NOT _tpn_symlink_rc STREQUAL \"0\")\n  message(WARNING \"install: symlink tpn -> taipan_harness not created (\${_tpn_symlink_rc})\")\nendif()")
