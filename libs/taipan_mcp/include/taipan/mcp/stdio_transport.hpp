// SPDX-License-Identifier: MIT
// libs/taipan_mcp — StdioTransport (Wave 1).
//
// Concrete NDJSON transport over arbitrary `std::istream`/`std::ostream` pairs.
// Defaults to `std::cin`/`std::cout` so a real stdio MCP server is a one-liner,
// while tests drive the full session in memory through `std::stringstream`.
// No sockets, no networking headers (INTENTS.md §1).

#ifndef TAIPAN_MCP_STDIO_TRANSPORT_HPP
#define TAIPAN_MCP_STDIO_TRANSPORT_HPP

#include "taipan/mcp/json_rpc.hpp"
#include "taipan/mcp/transport.hpp"
#include "taipan/mcp/resource_registry.hpp"
#include "taipan/mcp/prompt_registry.hpp"

#include <iostream>
#include <istream>
#include <ostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>

namespace taipan::mcp {

// NDJSON framing over `in` (receive) and `out` (send). Copyable stream-reference
// wrapper; the streams themselves are owned by the caller (a stringstream in
// tests, std::cin/std::cout in production).
class stdio_transport final : public transport
{
  public:
    explicit stdio_transport(std::istream& in = std::cin, std::ostream& out = std::cout) noexcept
        : in_{std::addressof(in)}, out_{std::addressof(out)}
    {}

    [[nodiscard]] auto send(std::string_view message) -> bool override
    {
        *out_ << message << '\n' << std::flush;
        return out_->good();
    }

    [[nodiscard]] auto receive_line() -> std::optional<std::string> override
    {
        if (!in_->good()) return std::nullopt;
        std::string line;
        if (!std::getline(*in_, line)) return std::nullopt;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        return line;
    }

  private:
    std::istream* in_;
    std::ostream* out_;
};

// One-shot in-memory session step: read one NDJSON request from `tr`, dispatch
// it against `server` (Wave-3 aggregated registries), write the response line
// back (notifications produce no output). Returns whether a request line was
// read at all.
inline auto serve_one_line(const mcp_server& server, transport& tr) -> bool
{
    auto line = tr.receive_line();
    if (!line) return false;
    auto response = dispatch_request(server, *line);
    if (response) tr.send(*response);
    return true;
}

// Wave-1/2 compatibility shim: a bare tool_registry implicitly builds an
// mcp_server with tools attached and no resources/prompts.
[[nodiscard]] inline auto serve_one_line(const tool_registry& registry, transport& tr) -> bool
{
    mcp_server srv{registry};
    return serve_one_line(srv, tr);
}

} // namespace taipan::mcp

#endif // TAIPAN_MCP_STDIO_TRANSPORT_HPP
