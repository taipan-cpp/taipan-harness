# libs/taipan_llm/tests — Wave 4.1 unit + integration tests (GTest + ctest).
#
# Mirrors the former libs/harness_core/tests (moved verbatim with the library in
# Wave 4.2a). This TU is deliberately reflection-free: sse_stream_parser runs
# on the non-reflection rungs of taipan::codec, provider_config hand-rolls its
# own scanner. g++-16 -freflection fragility (AGENTS.md §4) never enters the
# library TUs; the flag propagates through taipan::codec's INTERFACE flag.

cmake_minimum_required(VERSION 3.30)

add_executable(test_llm_client test_llm_client.cpp)

target_link_libraries(test_llm_client PRIVATE
    taipan::llm
    taipan::http1      # Wave 4.1 integration test: live Http1Server on port 0
    taipan::io::epoll  # non-blocking dial path shares the epoll vocabulary
    GTest::gtest_main
)

target_compile_features(test_llm_client PRIVATE cxx_std_26)
set_target_properties(test_llm_client PROPERTIES
    CXX_EXTENSIONS OFF
)

gtest_discover_tests(test_llm_client)