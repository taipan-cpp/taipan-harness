# libs/taipan_watchdog/tests — Wave 4.2a watchdog tests (GTest + ctest).
#
# Pure-stdlib engine: repeat-detector thresholds (3 identical steps fire
# StuckInLoop, state change resets the counter) and git checkpoint create /
# rollback inside a throwaway temp git repository.

cmake_minimum_required(VERSION 3.30)

add_executable(test_watchdog test_watchdog.cpp)

target_link_libraries(test_watchdog PRIVATE
    taipan::watchdog
    GTest::gtest_main
)

target_compile_features(test_watchdog PRIVATE cxx_std_26)
set_target_properties(test_watchdog PROPERTIES
    CXX_EXTENSIONS OFF
)

gtest_discover_tests(test_watchdog)