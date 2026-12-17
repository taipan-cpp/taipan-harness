# libs/harness_core — Cordis-like microkernel + BuiltinToolsPlugin (Wave 4.2b).
#
# `taipan::harness` (ALIAS `taipan_harness_core`): the hierarchical Context /
# EventBus / ServiceRegistry / IPlugin microkernel (compact, no reflection —
# compiles instantly under g++-16 -freflection) and the first plugin
# BuiltinToolsPlugin with four safe file/process tools. The tool argument
# structs are parsed through taipan::codec::parse_into in src/builtin_tools.cpp,
# the single TU that pays the -freflection cost (taipan::codec propagates it
# INTERFACE, AGENTS.md §4).
#
# INTENTS.md §2 isolation: depends ONLY on the base taipan SDK (taipan::codec,
# header-only) via FetchContent. No taipan_mcp / taipan_llm / taipan_watchdog
# headers ever enter this layer — and nothing in those three autonomous libs
# links harness_core (their CMakeLists stay untouched).

cmake_minimum_required(VERSION 3.30)

add_library(taipan_harness_core STATIC
    src/context.cpp src/builtin_tools.cpp
    src/git_utils.cpp src/watchdog_plugin.cpp src/agent_loop.cpp src/wave_queue.cpp
    src/app_config.cpp src/mcp_client_plugin.cpp)
add_library(taipan::harness ALIAS taipan_harness_core)

target_include_directories(taipan_harness_core PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_link_libraries(taipan_harness_core PUBLIC
    taipan::codec
    taipan::llm      # AgentLoop: taipan::llm::LlmClient / HarnessConfig (Wave 4.2c)
    taipan::mcp      # McpClientPlugin: taipan::mcp::transport base + JSON-RPC types (Wave 4.3)
    taipan::watchdog # WatchdogPlugin wraps taipan::watchdog::WatchdogEngine
)

# The microkernel header carries zero reflected types and compiles instantly,
# but src/builtin_tools.cpp pays the -freflection cost for parse_into<Args>
# (AGENTS.md §4: the flag belongs to the single consumer TU, not globally).
target_compile_options(taipan_harness_core PRIVATE -freflection)

target_compile_features(taipan_harness_core PUBLIC cxx_std_26)
set_target_properties(taipan_harness_core PROPERTIES CXX_EXTENSIONS OFF)

if(MCP_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt")
    add_subdirectory(tests)
endif()
