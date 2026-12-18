// SPDX-License-Identifier: MIT
// examples/quickstart_mcp — minimal reproducible MCP tool publication (Wave 4.4).
//
// One P3394-annotated argument struct (no macros) is published as an MCP tool
// through taipan::mcp::tool_registry; the registry's Fail-Fast gate rejects
// invalid arguments (JSON-RPC -32602) BEFORE the handler body ever runs — the
// same parse_into rung the SDK uses for LLM tool_calls (AGENTS.md §4 pattern).
//
// Build:  cmake --preset default && cmake --build build -j 4
// Run:    ./build/examples/quickstart_mcp/quickstart_mcp
//         (prints the generated inputSchema, one accepted call, one rejected
//          call — no files are written, AGENTS.md §3.)

#include "taipan/mcp/tool_registry.hpp"

#include <cstdlib>
#include <iostream>
#include <string>

using namespace taipan::mcp;

// The whole public surface of the tool: a single annotated struct. min_length
// and max_length are P3394 structural annotations (the taipan::openapi
// vocabulary taipan::codec already speaks); schema_of<echo_args> turns them
// into "minLength":1 / "maxLength":64 at registration time — zero boilerplate.
struct echo_args {
    [[=taipan::openapi::min_length{1}, =taipan::openapi::max_length{64}]] std::string text;
};

[[nodiscard]] static auto make_registry() -> tool_registry
{
    tool_registry reg;
    reg.add_tool<echo_args>(
        "echo", "Echo one non-empty string (1..64 chars).",
        [](const echo_args& a) -> std::expected<std::string, std::string> {
            return std::string{"echo: "} + a.text;
        });
    return reg;
}

auto main(int /*argc*/, char* /*argv*/[]) -> int
{
    const tool_registry reg = make_registry();

    // 1. What the MCP client receives in tools/list — the reflected inputSchema.
    std::cout << reg.list_tools_json() << '\n';

    // 2. Valid call: arguments pass the Fail-Fast gate, the handler runs.
    const auto ok = reg.call_tool_json("echo", R"({"text":"hello"})");
    std::cout << "accepted -> " << (ok ? *ok : ok.error().message) << '\n';

    // 3. Invalid call: min_length{1} rejects "" in parse_into — the handler is
    //    never invoked, the error is JSON-RPC -32602 "Invalid params".
    const auto bad = reg.call_tool_json("echo", R"({"text":""})");
    std::cout << "rejected -> " << (bad ? *bad : bad.error().message) << '\n';

    return (ok && !bad) ? EXIT_SUCCESS : EXIT_FAILURE;
}
