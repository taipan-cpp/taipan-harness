# examples/quickstart_mcp — minimal reproducible MCP tool publication (Wave 4.4).
#
# Consumer TU (NOT part of the isolated libs/taipan_mcp layer): the single
# P3394-annotated argument struct lives here and its reflection rungs come
# alive in THIS TU (taipan::codec propagates -freflection through
# target_link_libraries, exactly the AGENTS.md §4 pattern). No networking —
# stdio-free stdout demo only, so taipan::mcp alone is enough.

cmake_minimum_required(VERSION 3.30)

add_executable(quickstart_mcp main.cpp)

target_link_libraries(quickstart_mcp PRIVATE
    taipan::mcp
)

target_compile_features(quickstart_mcp PRIVATE cxx_std_26)
set_target_properties(quickstart_mcp PROPERTIES
    CXX_EXTENSIONS OFF
)
