// SPDX-License-Identifier: MIT
// libs/taipan_mcp — JSON-RPC 2.0 models and MCP method dispatcher (Wave 3).
//
// Transport-agnostic: operates on raw NDJSON request/response lines only (see
// taipan/mcp/transport.hpp and taipan/mcp/stdio_transport.hpp for the stdio
// framing). Zero networking headers (INTENTS.md §1).
//
// Standard MCP methods handled:
//   initialize                -> protocolVersion/capabilities/serverInfo result
//                                (tools/resources/prompts declared when the
//                                corresponding registries are attached)
//   notifications/initialized -> no response (notification)
//   ping                      -> {} result
//   tools/list                -> {tools:[...]} (inputSchema from the registry)
//   tools/call                -> {content:[{type:"text",text:"<result>"}]}
//                                (text is ALWAYS a valid JSON string — a
//                                handler returning 42 yields "text":"42")
//                                -32602 invalid params (Fail-Fast parse errors)
//                                -32601 unknown tool
//   resources/list            -> {resources:[...]}
//   resources/read            -> {contents:[{uri,mimeType,text}]} / -32602
//   prompts/list              -> {prompts:[...]} (arguments from P2996 reflection)
//   prompts/get               -> {messages:[{role:"user",content:{type:"text",text:"..."}}]} / -32601
// Every other method name     -> -32601 Method not found
// Malformed request envelope  -> -32700 Parse error (id echoed if present)

#ifndef TAIPAN_MCP_JSON_RPC_HPP
#define TAIPAN_MCP_JSON_RPC_HPP

#include "taipan/mcp/prompt_registry.hpp"
#include "taipan/mcp/resource_registry.hpp"
#include "taipan/mcp/tool_registry.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace taipan::mcp {

// --- mcp_server: aggregates the three Wave-3 registries ------------------------
// An empty registry is "not attached": `initialize` only declares the
// capabilities whose registry is non-empty. A `tool_registry` converts
// implicitly so Wave-1/2 call sites keep compiling unchanged.

class mcp_server {
  public:
    mcp_server() noexcept = default;

    mcp_server(const mcp_server&) = delete;
    mcp_server& operator=(const mcp_server&) = delete;
    // Movable (registries are cheaply-copied vectors) so factory helpers
    // (make_server / examples / tests) can return an mcp_server by value.
    mcp_server(mcp_server&&) noexcept = default;
    mcp_server& operator=(mcp_server&&) noexcept = default;

    /* implicit */ mcp_server(const tool_registry& tools) noexcept : tools_{tools} {}
    /* implicit */ mcp_server(tool_registry&& tools) noexcept : tools_{std::move(tools)} {}

    void attach(const tool_registry& tools) noexcept { tools_ = tools; }
    void attach(tool_registry&& tools) noexcept { tools_ = std::move(tools); }
    void attach(const resource_registry& resources) noexcept { resources_ = resources; }
    void attach(resource_registry&& resources) noexcept { resources_ = std::move(resources); }
    void attach(const prompt_registry& prompts) noexcept { prompts_ = prompts; }
    void attach(prompt_registry&& prompts) noexcept { prompts_ = std::move(prompts); }

    [[nodiscard]] auto has_tools() const noexcept -> bool { return !tools_.empty(); }
    [[nodiscard]] auto has_resources() const noexcept -> bool { return !resources_.empty(); }
    [[nodiscard]] auto has_prompts() const noexcept -> bool { return !prompts_.empty(); }

    [[nodiscard]] auto tools() const noexcept -> const tool_registry& { return tools_; }
    [[nodiscard]] auto resources() const noexcept -> const resource_registry& { return resources_; }
    [[nodiscard]] auto prompts() const noexcept -> const prompt_registry& { return prompts_; }

  private:
    tool_registry tools_;
    resource_registry resources_;
    prompt_registry prompts_;
};

// --- envelope hand parser (kept deliberately tiny: only the keys the MCP ------
// request envelope carries are recognised; values are captured as raw JSON text
// so the response can echo `id` verbatim — number / string / null).

namespace detail {

inline auto skip_ws(std::string_view& s) noexcept -> void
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

// Raw JSON value text that follows the first `"key":` at the OUTERMOST object
// level of obj. Nested objects/arrays and string literals are skipped
// structurally (never substring-searched), so a nested `"name"` inside
// `arguments` in tools/call never shadows the tool name. Objects/arrays are
// returned balanced verbatim; strings with their quotes.
[[nodiscard]] inline auto raw_value_of(std::string_view obj, std::string_view key) noexcept -> std::optional<std::string>
{
    if (obj.empty() || obj.front() != '{') return std::nullopt;
    std::string_view s = obj;
    skip_ws(s);
    if (s.empty() || s.front() != '{') return std::nullopt;
    s.remove_prefix(1);
    while (true) {
        skip_ws(s);
        if (s.empty()) return std::nullopt;
        if (s.front() == '}') return std::nullopt;   // key not found at top level
        if (s.front() != '"') return std::nullopt;   // malformed key — stop scanning level
        // scan string literal (with escapes) -> key text without quotes
        std::size_t i = 1;
        while (i < s.size()) {
            const char c = s[i];
            if (c == '\\') { i += 2; continue; }
            if (c == '"') break;
            ++i;
        }
        if (i >= s.size()) return std::nullopt;      // unterminated key string
        const std::string_view k{s.data() + 1, i - 1};
        s.remove_prefix(i + 1);
        skip_ws(s);
        if (s.empty() || s.front() != ':') return std::nullopt;
        s.remove_prefix(1);
        skip_ws(s);
        if (s.empty()) return std::nullopt;
        std::size_t v_start = 0;
        std::size_t v_end = 0;
        const char c = s.front();
        if (c == '{' || c == '[') {
            auto bal = balanced_text(s, 0);
            if (!bal) return std::nullopt;
            v_end = bal->size();
            if (k == key) return std::string{*bal};
        } else if (c == '"') {
            std::size_t j = 1;
            while (j < s.size()) {
                if (s[j] == '\\') { ++j; if (j >= s.size()) return std::nullopt; ++j; continue; }
                if (s[j] == '"') { v_end = j + 1; break; }
                ++j;
            }
            if (v_end == 0) return std::nullopt;
            if (k == key) return std::string{s.substr(0, v_end)};
        } else {
            std::size_t j = 0;
            while (j < s.size()) {
                const char d = s[j];
                if (d == ',' || d == '}' || d == ']' || d == ' ' || d == '\t' || d == '\n' || d == '\r') break;
                ++j;
            }
            v_end = j;
            if (k == key) return std::string{s.substr(0, v_end)};
        }
        s.remove_prefix(v_end);
        skip_ws(s);
        if (s.empty()) return std::nullopt;
        if (s.front() == ',') { s.remove_prefix(1); continue; }
        if (s.front() == '}') return std::nullopt;   // key not found at top level
        return std::nullopt;                          // malformed tail — stop level
    }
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
           ",\"error\":{\"code\":" + std::to_string(code) + ",\"message\":" + escape_json_text(message) + "}}";
}

[[nodiscard]] inline auto dispatch_request(const mcp_server& srv, std::string_view request_json)
    -> std::optional<std::string>
{
    const std::string method = detail::extract_method(request_json);
    const std::string id_raw = detail::extract_id_raw(request_json);

    if (method.empty()) {
        return format_error(id_raw, -32700, "Parse error");
    }

    // Notifications never receive a response.
    if (method.starts_with("notifications/")) return std::nullopt;

    // --- initialize: capabilities only for attached (non-empty) registries ---
    if (method == "initialize") {
        std::string caps;
        if (srv.has_tools()) caps += R"("tools":{"listChanged":false})";
        if (srv.has_resources()) {
            if (!caps.empty()) caps += ',';
            caps += R"("resources":{"subscribe":false,"listChanged":false})";
        }
        if (srv.has_prompts()) {
            if (!caps.empty()) caps += ',';
            caps += R"("prompts":{"listChanged":false})";
        }
        return format_success(id_raw,
                              std::string{"{\"protocolVersion\":\"2025-03-26\",\"capabilities\":{"} + caps +
                                  "},\"serverInfo\":{\"name\":\"taipan-harness\",\"version\":\"0.3.0\"}}");
    }
    if (method == "ping") {
        return format_success(id_raw, "{}");
    }
    if (method == "tools/list") {
        return format_success(id_raw, std::string{"{\"tools\":"} + srv.tools().list_tools_json() + "}");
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
        auto call = srv.tools().call_tool_json(name, arguments_json);
        if (!call) {
            return format_error(id_raw, call.error().code, call.error().message);
        }
        // CallToolResult `text` is ALWAYS a valid JSON string: the raw to_json
        // payload is already quoted/escaped exactly once by
        // tool_registry::call_tool_json (Wave-3 contract, task 1); it is
        // inserted verbatim here — double escaping would corrupt it.
        return format_success(id_raw, std::string{"{\"content\":[{\"type\":\"text\",\"text\":"} +
                                                *call + "}]}");
    }
    if (method == "resources/list") {
        return format_success(id_raw, std::string{"{\"resources\":"} + srv.resources().list_resources_json() + "}");
    }
    if (method == "resources/read") {
        const std::string params = detail::extract_params(request_json);
        auto uri_v = detail::raw_value_of(params, "uri");
        std::string uri;
        if (uri_v && !uri_v->empty() && uri_v->front() == '"') uri = uri_v->substr(1, uri_v->size() - 2);
        if (uri.empty()) {
            return format_error(id_raw, -32600, "Invalid Request: resources/read without a uri");
        }
        auto read = srv.resources().read_resource_json(uri);
        if (!read) return format_error(id_raw, read.error().code, read.error().message);
        return format_success(id_raw, *read);
    }
    if (method == "prompts/list") {
        return format_success(id_raw, std::string{"{\"prompts\":"} + srv.prompts().list_prompts_json() + "}");
    }
    if (method == "prompts/get") {
        const std::string params = detail::extract_params(request_json);
        auto name_v = detail::raw_value_of(params, "name");
        const std::string name = [&] {
            if (!name_v || name_v->empty() || name_v->front() != '"') return std::string{};
            return name_v->substr(1, name_v->size() - 2);
        }();
        auto arguments = detail::raw_value_of(params, "arguments");
        const std::string arguments_json = arguments ? *arguments : std::string{"{}"};

        if (name.empty()) {
            return format_error(id_raw, -32600, "Invalid Request: prompts/get without a name");
        }
        auto got = srv.prompts().get_prompt_json(name, arguments_json);
        if (!got) return format_error(id_raw, got.error().code, got.error().message);
        return format_success(id_raw, *got);
    }

    return format_error(id_raw, -32601, "Method not found: " + method);
}

// Wave-1/2 compatibility shim: a bare tool_registry implicitly builds an
// mcp_server with tools attached and no resources/prompts.
[[nodiscard]] inline auto dispatch_request(const tool_registry& registry, std::string_view request_json)
    -> std::optional<std::string>
{
    mcp_server srv{registry};
    return dispatch_request(srv, request_json);
}

} // namespace taipan::mcp

#endif // TAIPAN_MCP_JSON_RPC_HPP
