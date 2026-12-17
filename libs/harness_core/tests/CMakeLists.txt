# libs/harness_core/tests — Wave 4.2b microkernel tests + Wave 4.3 McpClientPlugin
# tests (GTest + ctest).
#
# Wave 4.3 additions (test_mcp_client_plugin.cpp):
#   * live mount against `mcp_demo_server --stdio` (real example binary, path
#     injected via TAIPAN_DEMO_SERVER_BIN): auto-import of math_eval /
#     workspace_echo / project_status into the ToolExecutorRegistry, registry
#     call through the live child pipes + one AgentLoop round-trip via the
#     scripted worker mock;
#   * hot-plug: `register_mcp_plugin` mounts a second live server's tools
#     without remounting the Context.
#
# The reflection rung stays in the library TUs (codec propagates -freflection
# through target_link_libraries); this TU is reflection-free.

cmake_minimum_required(VERSION 3.30)

add_executable(test_microkernel test_microkernel.cpp)

add_executable(test_agent_loop test_agent_loop.cpp)

add_executable(test_mcp_client_plugin test_mcp_client_plugin.cpp)

target_link_libraries(test_mcp_client_plugin PRIVATE
    taipan::harness
    taipan::llm
    taipan::mcp
    taipan::http1      # scripted worker mock on port 0 (mirrors test_llm_client.cpp)
    GTest::gtest_main
)

target_compile_definitions(test_mcp_client_plugin PRIVATE
    TAIPAN_DEMO_SERVER_BIN="${CMAKE_BINARY_DIR}/examples/mcp_demo_server/mcp_demo_server"
)

add_dependencies(test_mcp_client_plugin mcp_demo_server)

target_compile_features(test_mcp_client_plugin PRIVATE cxx_std_26)
set_target_properties(test_mcp_client_plugin PROPERTIES
    CXX_EXTENSIONS OFF
)


target_link_libraries(test_agent_loop PRIVATE
    taipan::harness
    taipan::llm      # post_stream against the live mock (worker + architect)
    taipan::http1    # Wave 4.2c integration: Http1Server mock on port 0
    GTest::gtest_main
)

target_compile_features(test_agent_loop PRIVATE cxx_std_26)
set_target_properties(test_agent_loop PROPERTIES
    CXX_EXTENSIONS OFF
)

gtest_discover_tests(test_agent_loop)

target_link_libraries(test_microkernel PRIVATE
    taipan::harness
    GTest::gtest_main
)

target_compile_features(test_microkernel PRIVATE cxx_std_26)
set_target_properties(test_microkernel PROPERTIES
    CXX_EXTENSIONS OFF
)

gtest_discover_tests(test_microkernel)
# Guaranteed ctest entry for Wave 4.3 suite (gtest_discover_tests file naming is
# spelling-folded on this sandbox, so the discover-time _tests.cmake can go
# missing; this entry always runs the whole compiled suite).
add_test(NAME mcp_client_plugin_suite COMMAND $<TARGET_FILE:test_mcp_client_plugin>)

set_tests_properties(mcp_client_plugin_suite PROPERTIES TIMEOUT 600)
