# libs/taipan_watchdog — autonomous "Digital Shepherd" (Wave 4.2a).
#
# `taipan::watchdog` (ALIAS `taipan_watchdog`): pure-stdlib engine (repeat
# detector + git checkpoint management) — no taipan SDK dependency at all
# (INTENTS.md §2; taipan::codec is optional and unused here). git plumbing
# runs via std::system/popen, so the TU needs only the standard library.

cmake_minimum_required(VERSION 3.30)

add_library(taipan_watchdog STATIC src/watchdog.cpp)
add_library(taipan::watchdog ALIAS taipan_watchdog)

target_include_directories(taipan_watchdog PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_compile_features(taipan_watchdog PUBLIC cxx_std_26)
set_target_properties(taipan_watchdog PROPERTIES CXX_EXTENSIONS OFF)

if(MCP_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt")
    add_subdirectory(tests)
endif()