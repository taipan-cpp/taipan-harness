# libs/harness_core/tests — Wave 4.2b microkernel tests (GTest + ctest).
#
# Exercises Context::fork() / dispose() RAII (subscriptions + plugin on_dispose
# cleaned under LeakSanitizer), BuiltinToolsPlugin (write_file / read_file by
# line range / multi_edit success + ambiguous-match error / ../ path-traversal
# guard) and run_command (fast command, kill of a hung `sleep 30` within
# ~100-200 ms with timed_out=true, >32 KiB output truncated in memory).
#
# The reflection rung (parse_into of the tool argument structs) wakes up in
# THIS TU via the taipan::codec INTERFACE -freflection propagation.

cmake_minimum_required(VERSION 3.30)

add_executable(test_microkernel test_microkernel.cpp)

add_executable(test_agent_loop test_agent_loop.cpp)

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
