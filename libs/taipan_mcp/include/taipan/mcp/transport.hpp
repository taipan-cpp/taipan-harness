// SPDX-License-Identifier: MIT
// libs/taipan_mcp — abstract MCP transport (Wave 1).
//
// Post-line (NDJSON) exchange of JSON-RPC 2.0 messages over arbitrary
// `std::istream`/`std::ostream` pairs (see taipan/mcp/stdio_transport.hpp for
// the concrete in-memory implementation). Abstract interface only: no sockets,
// no networking headers (INTENTS.md §1).

#ifndef TAIPAN_MCP_TRANSPORT_HPP
#define TAIPAN_MCP_TRANSPORT_HPP

#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>

namespace taipan::mcp {

// Abstract post-line (NDJSON) transport. `send` writes one framed message;
// `receive_line` returns the next complete line (without the trailing newline),
// or `std::nullopt` on EOF / stream failure. Implementations are cheap, trivially
// copyable wrappers around stream references where possible.
class transport
{
  public:
    transport() noexcept = default;
    virtual ~transport() noexcept = default;

    transport(const transport&) = delete;
    transport(transport&&) = delete;
    transport& operator=(const transport&) = delete;
    transport& operator=(transport&&) = delete;

    // Write one NDJSON frame (the caller already owns the framed byte string).
    [[nodiscard]] virtual auto send(std::string_view message) -> bool = 0;

    // Read the next NDJSON line (newline stripped); nullopt on EOF/error.
    [[nodiscard]] virtual auto receive_line() -> std::optional<std::string> = 0;
};

} // namespace taipan::mcp

#endif // TAIPAN_MCP_TRANSPORT_HPP
