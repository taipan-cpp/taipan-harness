# libs/taipan_llm — autonomous streaming LLM client (Wave 4.2a extraction).
#
# `taipan::llm` (ALIAS `taipan_llm`): public headers in include/taipan/llm
# (namespace taipan::llm); the single compiled TU src/llm_client.cpp owns the
# OS networking headers (<sys/socket.h>, <netdb.h>, <sys/epoll.h>).
#
# INTENTS.md §2 isolation: depends ONLY on the base taipan SDK
# (taipan::codec, taipan::core, taipan::io::epoll via FetchContent). No
# harness_core/, taipan_mcp/ or taipan_watchdog/ headers ever enter this layer.

cmake_minimum_required(VERSION 3.30)

add_library(taipan_llm STATIC src/llm_client.cpp)
add_library(taipan::llm ALIAS taipan_llm)

target_include_directories(taipan_llm PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_link_libraries(taipan_llm PUBLIC taipan::codec taipan::core taipan::io::epoll)

find_package(OpenSSL REQUIRED)
target_link_libraries(taipan_llm PUBLIC OpenSSL::SSL OpenSSL::Crypto)

target_compile_features(taipan_llm PUBLIC cxx_std_26)
set_target_properties(taipan_llm PROPERTIES CXX_EXTENSIONS OFF)

if(MCP_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt")
    add_subdirectory(tests)
endif()
