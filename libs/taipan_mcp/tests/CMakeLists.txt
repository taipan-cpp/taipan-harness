# libs/taipan_mcp/tests — Wave 1-3 unit + integration tests for taipan::mcp.
#
# GTest + gtest_discover_tests (AGENTS.md TDD pattern). The reflection rungs
# (auto-generated inputSchema / prompt arguments, parse_into arguments, to_json
# result) activate in THIS TU: taipan::codec propagates its INTERFACE -freflection
# through target_link_libraries, so this target pays the reflection cost exactly
# once.
#
# Consumer TU side (Wave 3): the realworld_mcp_server scenario test drives the
# realworld::core domain (InMemory adapters + use cases) from the connected
# taipan SDK as-is — hence realworld_core, declared in examples/ as an
# INTERFACE target over the SDK's public headers (no ../taipan source copy,
# INTENTS.md §1 holds for the library layer).

cmake_minimum_required(VERSION 3.30)

add_executable(test_mcp_sdk test_mcp_sdk.cpp)

target_link_libraries(test_mcp_sdk PRIVATE
    taipan::mcp
    taipan::http1      # Wave 2 integration test: live Http1Server on port 0 (header-only include path)
    realworld_core     # Wave 3 scenario test: realworld::core domain from the connected taipan SDK
    GTest::gtest_main
)

target_compile_features(test_mcp_sdk PRIVATE cxx_std_26)
set_target_properties(test_mcp_sdk PROPERTIES
    CXX_EXTENSIONS OFF
)

gtest_discover_tests(test_mcp_sdk)
