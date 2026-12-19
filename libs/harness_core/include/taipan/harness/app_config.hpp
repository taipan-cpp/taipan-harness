// SPDX-License-Identifier: MIT
// libs/harness_core — Wave 4.3 application config (taipan.json shape).
//
// `taipan::llm::HarnessConfig` stays in the llm layer (the LLM profiles);
// the Wave-4.3 extensions live here so the llm/mcp/watchdog layers remain
// autonomous (INTENTS.md §2). `mcp_servers` is the list the McpClientPlugin
// mounts and the built-in `register_mcp_plugin` tool appends to.

#ifndef TAIPAN_HARNESS_APP_CONFIG_HPP
#define TAIPAN_HARNESS_APP_CONFIG_HPP

#include "taipan/llm/provider_config.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace taipan::harness {

// One MCP server connection — matches the `mcp_servers` array in taipan.json.
struct McpServerConfig {
    std::string name;                                   // logical server id (tool prefix source)
    std::string transport;                              // "stdio" (default) | "http"
    std::string command;                                // executable path for stdio
    std::vector<std::string> args;                      // argv for the stdio child
    std::string url;                                    // base URL for streamable HTTP (e.g. http://127.0.0.1:8080/mcp)
    std::int64_t timeout_ms{30'000};                    // dial+request budget per exchange
};

// Top-level taipan.json document: the llm layer's HarnessConfig (worker /
// architect / proxy_url) plus the Wave-4.3 mcp_servers list.
struct AppConfig {
    taipan::llm::HarnessConfig profiles;
    std::vector<McpServerConfig> mcp_servers;
    // Wave-loop budget forwarded to AgentLoop::Config / WaveQueue::run.
    // Default 32 (external review finding #3); the CLI `--max-turns <N>`
    // flag overrides it at run time.
    std::int64_t max_turns{32};
};

[[nodiscard]] auto parse_app_config(std::string_view json_doc) -> std::expected<AppConfig, taipan::llm::ConfigError>;

// Deterministic key order; `mcp_servers` rides after the proxy_url entry so
// round-tripping an unknown file never drops the MCP list.
[[nodiscard]] auto app_config_to_json(const AppConfig& c) -> std::string;

[[nodiscard]] inline auto mcp_server_to_json(const McpServerConfig& s) -> std::string
{
    std::string out = "{\"name\":";
    out += taipan::llm::escape_json_string(s.name);
    out += ",\"transport\":";
    out += taipan::llm::escape_json_string(s.transport);
    out += ",\"command\":";
    out += taipan::llm::escape_json_string(s.command);
    out += ",\"args\":[";
    bool first = true;
    for (const auto& a : s.args) {
        if (!first) out += ',';
        first = false;
        out += taipan::llm::escape_json_string(a);
    }
    out += "]";
    out += ",\"url\":";
    out += taipan::llm::escape_json_string(s.url);
    out += ",\"timeout_ms\":" + std::to_string(s.timeout_ms);
    out += '}';
    return out;
}

} // namespace taipan::harness

#endif // TAIPAN_HARNESS_APP_CONFIG_HPP
