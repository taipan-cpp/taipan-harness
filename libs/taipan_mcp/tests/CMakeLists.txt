# libs/taipan_mcp/tests — Wave 1 unit + integration tests for taipan::mcp.
#
# GTest + gtest_discover_tests (AGENTS.md TDD pattern). The reflection rungs
# (auto-generated inputSchema, parse_into arguments, to_json result) activate in
# THIS TU: taipan::codec propagates its INTERFACE -freflection through
# target_link_libraries, so this target pays the reflection cost exactly once.

cmake_minimum_required(VERSION 3.30)

add_executable(test_mcp_sdk test_mcp_sdk.cpp)

target_link_libraries(test_mcp_sdk PRIVATE
    taipan::mcp
    taipan::http1      # Wave 2 integration test: live Http1Server on port 0 (header-only include path)
    GTest::gtest_main
)

target_compile_features(test_mcp_sdk PRIVATE cxx_std_26)
set_target_properties(test_mcp_sdk PROPERTIES
    CXX_EXTENSIONS OFF
)

gtest_discover_tests(test_mcp_sdk)
