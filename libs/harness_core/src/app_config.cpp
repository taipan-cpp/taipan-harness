// SPDX-License-Identifier: MIT
// libs/harness_core/src/app_config.cpp — Wave 4.3 taipan.json parsing/serialization.
//
// The llm profiles ride through taipan::llm::parse_harness_config (that layer's
// hand-rolled scanner stays its own business); the `mcp_servers` array is
// scanned with the TU-internal json_scan helpers. Reflection-free TU.

#include "taipan/harness/app_config.hpp"

#include "json_scan.hpp"

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace taipan::harness {
namespace {

[[nodiscard]] inline auto parse_mcp_server(std::string_view server_json) -> McpServerConfig
{
    const auto obj = detail::scan_object(server_json, 0);
    McpServerConfig s;
    s.name = detail::expect_string_value(server_json, "name");
    s.transport = detail::expect_string_value(server_json, "transport");
    s.command = detail::expect_string_value(server_json, "command");
    s.url = detail::expect_string_value(server_json, "url");
    if (const auto v = obj["timeout_ms"]; !v.empty()) {
        if (const auto n = detail::as_int64(v)) s.timeout_ms = *n;
    }
    if (const auto args_raw = detail::raw_value_of(server_json, "args")) {
        if (!args_raw->empty() && args_raw->front() == '[') {
            for (const auto& el : detail::array_elements(*args_raw)) {
                s.args.push_back(std::string{detail::unquote(el)});
            }
        }
    }
    if (s.transport.empty()) s.transport = "stdio";
    return s;
}

} // namespace

auto parse_app_config(std::string_view json_doc) -> std::expected<AppConfig, taipan::llm::ConfigError>
{
    auto profiles = taipan::llm::parse_harness_config(json_doc);
    if (!profiles) return std::unexpected(profiles.error());

    AppConfig cfg;
    cfg.profiles = std::move(*profiles);

    const auto obj = detail::scan_object(json_doc, 0);
    if (const auto servers_raw = detail::raw_value_of(json_doc, "mcp_servers")) {
        if (!servers_raw->empty() && servers_raw->front() == '[') {
            for (const auto& el : detail::array_elements(*servers_raw)) {
                cfg.mcp_servers.push_back(parse_mcp_server(el));
            }
        }
    }
    return cfg;
}

auto app_config_to_json(const AppConfig& c) -> std::string
{
    std::string out = taipan::llm::harness_config_to_json(c.profiles);
    // harness_config_to_json closes with '}'; insert the mcp_servers array
    // before the final brace (no trailing comma when the object was empty).
    out.pop_back();
    if (out.back() != '{') out += ',';
    out += "\"mcp_servers\":[";
    bool first = true;
    for (const auto& s : c.mcp_servers) {
        if (!first) out += ',';
        first = false;
        out += mcp_server_to_json(s);
    }
    out += "]}";
    return out;
}

} // namespace taipan::harness