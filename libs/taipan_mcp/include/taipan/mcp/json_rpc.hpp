// SPDX-License-Identifier: MIT
// libs/taipan_mcp — JSON-RPC 2.0 models and MCP method dispatcher (Wave 1).
//
// Transport-agnostic: operates on raw NDJSON request/response lines only (see
// taipan/mcp/transport.hpp and taipan/mcp/stdio_transport.hpp for the stdio
// framing). Zero networking headers (INTENTS.md §1).
//
// Standard MCP methods handled:
//   initialize                -> protocolVersion/capabilities/serverInfo result
//   notifications/initialized -> no response (notification)
//   ping                      -> {} result
//   tools/list                -> {tools:[...]} (inputSchema from the registry)
//   tools/call                -> {content:[{type:"text",text:<to_json(result)>}]}
//                                -32602 invalid params (Fail-Fast parse errors)
//                                -32601 unknown tool
// Every other method name     -> -32601 Method not found
// Malformed request envelope  -> -32700 Parse error (id echoed if present)

#ifndef TAIPAN_MCP_JSON_RPC_HPP
#define TAIPAN_MCP_JSON_RPC_HPP

#include "taipan/mcp/tool_registry.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace taipan::mcp {

// --- envelope hand parser (kept deliberately tiny: only the keys the MCP ------
// request envelope carries are recognised; values are captured as raw JSON text
// so the response can echo `id` verbatim — number / string / null).

namespace detail {

[[nodiscard]] inline auto skip_ws(std::string_view& s) noexcept -> void
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\n' || s.front() == '\r')) {
        s.remove_prefix(1);
    }
}

// Balanced brace/bracket text starting at s[pos]; nullopt if unterminated.
[[nodiscard]] inline auto balanced_text(std::string_view s, std::size_t pos) noexcept -> std::optional<std::string>
{
    if (pos >= s.size() || (s[pos] != '{' && s[pos] != '[')) return std::nullopt;
    int depth = 0;
    bool in_str = false;
    bool esc = false;
    for (std::size_t i = pos; i < s.size(); ++i) {
        const char c = s[i];
        if (in_str) {
            if (esc) {
                esc = false;
            } else if (c == '\\') {
                esc = true;
            } else if (c == '"') {
                in_str = false;
            }
        } else {
            if (c == '"') {
                in_str = true;
            } else if (c == '{' || c == '[') {
                ++depth;
            } else if (c == '}' || c == ']') {
                if (--depth == 0) return std::string{s.substr(pos, i - pos + 1)};
            }
        }
    }
    return std::nullopt;
}

// Raw JSON value text that follows the first occurrence of `"key":` inside obj.
[[nodiscard]] inline auto raw_value_of(std::string_view obj, std::string_view key) noexcept -> std::optional<std::string>
{
    const std::string needle = std::string{"\""} + std::string{key} + "\":";
    std::size_t p = obj.find(needle);
    if (p == std::string_view::npos) return std::nullopt;
    p += needle.size();
    auto rest = obj.substr(p);
    skip_ws(rest);
    if (rest.empty()) return std::nullopt;
    if (rest.front() == '{' || rest.front() == '[') {
        auto bal = balanced_text(obj, p);
        return bal ? std::optional<std::string>{*bal} : std::nullopt;
    }
    if (rest.front() == '"') {
        for (std::size_t i = 1; i < rest.size(); ++i) {
            if (rest[i] == '\\') {
                ++i;
                continue;
            }
            if (rest[i] == '"') return std::string{rest.substr(0, i + 1)};
        }
        return std::nullopt;
    }
    std::size_t i = 0;
    while (i < rest.size() && rest[i] != ',' && rest[i] != '}') ++i;
    return std::string{rest.substr(0, i)};
}

[[nodiscard]] inline auto extract_method(std::string_view request_json) noexcept -> std::string
{
    auto v = raw_value_of(request_json, "method");
    if (!v || v->empty()) return {};
    if (v->front() == '"') return v->substr(1, v->size() - 2);
    return *v;
}

[[nodiscard]] inline auto extract_id_raw(std::string_view request_json) noexcept -> std::string
{
    auto v = raw_value_of(request_json, "id");
    return v ? *v : std::string{"null"};
}

[[nodiscard]] inline auto extract_params(std::string_view request_json) noexcept -> std::string
{
    auto v = raw_value_of(request_json, "params");
    return v ? *v : std::string{"{}"};
}

} // namespace detail

// --- response formatting -------------------------------------------------------

[[nodiscard]] inline auto format_success(std::string_view id_raw, std::string_view result_json) -> std::string
{
    return std::string{"{\"jsonrpc\":\"2.0\",\"id\":"} + std::string{id_raw} + ",\"result\":" + std::string{result_json} + "}";
}

[[nodiscard]] inline auto format_error(std::string_view id_raw, int code, std::string_view message) -> std::string
{
    return std::string{"{\"jsonrpc\":\"2.0\",\"id\":"} + std::string{id_raw} +
           ",\"error\":{\"code\":" + std::to_string(code) + ",\"message\":\"" + detail::escape_json(message) + "\"}}";
}

[[nodiscard]] inline auto dispatch_request(const tool_registry& registry, std::string_view request_json)
    -> std::optional<std::string>
{
    const std::string method = detail::extract_method(request_json);
    const std::string id_raw = detail::extract_id_raw(request_json);

    if (method.empty()) {
        return format_error(id_raw, -32700, "Parse error");
    }

    // Notifications never receive a response.
    if (method.starts_with("notifications/")) return std::nullopt;

    if (method == "initialize") {
        return format_success(id_raw,
                              "{\"protocolVersion\":\"2025-03-26\",\"capabilities\":{\"tools\":{\"listChanged\":false}},"
                              "\"serverInfo\":{\"name\":\"taipan-harness\",\"version\":\"0.1.0\"}}");
    }
    if (method == "ping") {
        return format_success(id_raw, "{}");
    }
    if (method == "tools/list") {
        return format_success(id_raw, std::string{"{\"tools\":"} + registry.list_tools_json() + "}");
    }
    if (method == "tools/call") {
        const std::string params = detail::extract_params(request_json);
        auto name_v = detail::raw_value_of(params, "name");
        const std::string name = [&] {
            if (!name_v || name_v->empty() || name_v->front() != '"') return std::string{};
            return name_v->substr(1, name_v->size() - 2);
        }();
        auto arguments = detail::raw_value_of(params, "arguments");
        const std::string arguments_json = arguments ? *arguments : std::string{"{}"};

        if (name.empty()) {
            return format_error(id_raw, -32600, "Invalid Request: tools/call without a tool name");
        }
        auto call = registry.call_tool_json(name, arguments_json);
        if (!call) {
            return format_error(id_raw, call.error().code, call.error().message);
        }
        return format_success(id_raw, std::string{"{\"content\":[{\"type\":\"text\",\"text\":"} + *call + "}]}");
    }

    return format_error(id_raw, -32601, "Method not found: " + method);
}

} // namespace taipan::mcp

#endif // TAIPAN_MCP_JSON_RPC_HPP
