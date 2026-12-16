// SPDX-License-Identifier: MIT
// examples/mcp_demo_server — runnable MCP server (Wave 2).
//
// Two modes:
//   (no args) / --stdio        NDJSON over std::cin / std::cout (StdioTransport)
//   --http <port>              live TCP server: taipan::http1::Http1Server binds
//                              127.0.0.1:<port>, feeds every connection into the
//                              taipan::core::Router, where StreamableHttpTransport
//                              serves POST /mcp + DELETE /mcp.
//
// Consumer TU: the P3394 tool structs, the Router wiring and the TCP adapters
// live here — libs/taipan_mcp itself stays header-only and socket-free
// (INTENTS.md §1). The reflection rungs (auto-generated inputSchema from the
// annotated structs) come alive in THIS TU exactly as AGENTS.md §4 pins down.

#include "taipan/mcp/json_rpc.hpp"
#include "taipan/mcp/stdio_transport.hpp"
#include "taipan/mcp/streamable_http_transport.hpp"
#include "taipan/mcp/tool_registry.hpp"

#include "taipan/http1/server.hpp"
#include "taipan/http2/server.hpp"
#include "taipan/web/router.hpp"

#include <cstdlib>
#include <iostream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace taipan::mcp;

// --- MCP tool argument DTOs (namespace scope: g++-16 cannot splice members of
//     local classes; identical constraint as parse_into in taipan::codec). ----

struct workspace_echo_args {
    [[=taipan::openapi::min_length{1}, =taipan::openapi::max_length{256}]] std::string message;
};

struct math_eval_args {
    int a;
    int b;
    // op is validated Fail-Fast in the handler: "add" | "sub" | "mul" | "div".
    std::string op;
};

struct project_status_args {
    // takes no arguments; the empty reflected struct yields an object schema
    // with "required":[] — exactly what a parameter-less tool needs.
};

// --- registry ------------------------------------------------------------------

[[nodiscard]] static auto make_demo_registry() -> tool_registry
{
    tool_registry reg;

    reg.add_tool<workspace_echo_args>(
        "workspace_echo", "Echo a workspace message (1..256 chars).",
        [](const workspace_echo_args& a) -> std::expected<std::string, std::string> {
            return std::string{"echo: "} + a.message;
        });

    reg.add_tool<math_eval_args>(
        "math_eval", "Evaluate a binary operation on two integers.",
        [](const math_eval_args& a) -> std::expected<int, std::string> {
            if (a.op != "add" && a.op != "sub" && a.op != "mul" && a.op != "div") {
                return std::unexpected(std::string{"invalid params: op must be one of "
                                                   "\"add\" | \"sub\" | \"mul\" | \"div\""});
            }
            if (a.op == "div" && a.b == 0) {
                return std::unexpected(std::string{"invalid params: division by zero"});
            }
            switch (a.op.front()) {
            case 'a': return a.a + a.b;
            case 's': return a.a - a.b;
            case 'm': return a.a * a.b;
            case 'd': return a.a / a.b;
            default:  return std::unexpected(std::string{"invalid params: bad op"});
            }
        });

    reg.add_tool<project_status_args>(
        "project_status", "Report the taipan::mcp version and the registered tools.",
        [&reg](const project_status_args& /*a*/) -> std::expected<std::string, std::string> {
            return std::string{"taipan::mcp 0.2.0 (Wave 2: StreamableHttpTransport)\n"}
                 + reg.list_tools_json();
        });

    return reg;
}

// --- stdio mode ----------------------------------------------------------------

static auto run_stdio_mode(const tool_registry& reg) -> int
{
    stdio_transport tr;                       // std::cin / std::cout by default
    while (serve_one_line(reg, tr)) {
    }
    return EXIT_SUCCESS;
}

// --- streamable HTTP mode -------------------------------------------------------

static auto run_http_mode(const tool_registry& reg, std::uint16_t port, bool use_http2) -> int
{
    taipan::core::Router router;
    streamable_http_transport transport{reg};
    transport.attach(router);

    if (use_http2) {
        taipan::http2::Http2Server server{router};
        server.start(port);
        std::cout << "mcp_demo_server: h2c streamable HTTP on 127.0.0.1:" << server.bound_port()
                  << " (POST /mcp, DELETE /mcp)\n" << std::flush;
        server.join();
    } else {
        taipan::http1::Http1Server server{router};
        server.start(port);
        std::cout << "mcp_demo_server: streamable HTTP on 127.0.0.1:" << server.bound_port()
                  << " (POST /mcp, DELETE /mcp)\n" << std::flush;
        server.join();
    }
    return EXIT_SUCCESS;
}

// --- main ----------------------------------------------------------------------

[[nodiscard]] static auto parse_port(std::string_view text) -> std::optional<std::uint16_t>
{
    if (text.empty()) return std::nullopt;
    std::size_t pos = 0;
    const unsigned long long v = std::stoull(std::string{text}, &pos, 10);
    if (pos != text.size() || v > 65535) return std::nullopt;
    return static_cast<std::uint16_t>(v);
}

auto main(int argc, char* argv[]) -> int
{
    const std::span<char*> args{argv, static_cast<std::size_t>(argc)};
    bool use_http2 = false;
    std::optional<std::uint16_t> http_port;

    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        if (arg == "--stdio") {
            http_port.reset();                 // explicit stdio mode
        } else if (arg == "--http2") {
            use_http2 = true;
        } else if (arg == "--http" && i + 1 < args.size()) {
            http_port = parse_port(args[++i]);
        } else {
            std::cerr << "usage: mcp_demo_server [--stdio] | [--http <port> [--http2]]\n";
            return EXIT_FAILURE;
        }
    }

    const tool_registry reg = make_demo_registry();

    if (http_port) {
        return run_http_mode(reg, *http_port, use_http2);
    }
    return run_stdio_mode(reg);
}
