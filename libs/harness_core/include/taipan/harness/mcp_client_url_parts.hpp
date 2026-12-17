// SPDX-License-Identifier: MIT
// libs/harness_core — Wave 4.3 mcp connection url parts (shared header/cpp type).

#ifndef TAIPAN_HARNESS_MCP_CLIENT_URL_PARTS_HPP
#define TAIPAN_HARNESS_MCP_CLIENT_URL_PARTS_HPP

#include <cstdint>
#include <string>
#include <string_view>

namespace taipan::harness {

// Parsed client URL for the streamable-HTTP MCP transport (Wave 4.3).
struct McpClientUrlParts {
    std::string scheme;   // "http" (https flagged, not faked — Wave 4.4 hardening)
    std::string host;
    std::uint16_t port{0};
    std::string path;     // defaults to "/mcp"
};

} // namespace taipan::harness

#endif // TAIPAN_HARNESS_MCP_CLIENT_URL_PARTS_HPP