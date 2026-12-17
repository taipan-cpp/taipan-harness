// SPDX-License-Identifier: MIT
// libs/taipan_mcp — Streamable HTTP transport for MCP (Wave 2).
//
// `streamable_http_transport` adapts the transport-agnostic MCP core
// (`taipan::mcp::tool_registry` + `dispatch_request`) to the
// `taipan::core::Router` surface: `attach(router)` registers a middleware that
// intercepts `POST /mcp` (JSON-RPC 2.0 envelope -> `application/json` reply +
// `Mcp-Session-Id` session minting on `initialize` + validation on every other
// call) and `DELETE /mcp` (session teardown by `Mcp-Session-Id`).
//
// Session state (the live session-id set) is owned by the transport; the
// Router stays stateless. Fail-Fast stays exactly where Wave 1 put it:
// invalid `arguments` become JSON-RPC -32602 from `tool_registry::call_tool_json`
// / `dispatch_request`; the transport only maps transport-level failures
// (missing body, malformed session id, unknown session, wrong method/path) to
// HTTP 400/404/405.
//
// No networking headers live here (INTENTS.md §1): the transport only consumes
// the public FetchContent-provided taipan SDK (`taipan::core::{Router,
// RequestHead, ByteStream, RawResponse, json_response, get_header, HttpMethod}`,
// `taipan::codec::Generator`). The actual TCP binding (Http1Server /
// Http2Server on port 0) belongs to the consumer TU — examples/mcp_demo_server
// and the integration test.

#ifndef TAIPAN_MCP_STREAMABLE_HTTP_TRANSPORT_HPP
#define TAIPAN_MCP_STREAMABLE_HTTP_TRANSPORT_HPP

#include "taipan/mcp/json_rpc.hpp"
#include "taipan/mcp/tool_registry.hpp"

#include "taipan/web/ports.hpp"
#include "taipan/web/router.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <map>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace taipan::mcp {

namespace detail {

// Pulls every chunk the lazy ByteStream coroutine yields into one owned
// string. The router never touches the body — this transport parses the
// JSON-RPC envelope itself — so no AbortSignal is fired and no byte is left
// unread (the HTTP/1.1 adapter would otherwise wait on the body forever).
[[nodiscard]] inline auto drain_body(taipan::core::ByteStream& stream) -> std::string
{
    std::string body;
    for (const auto& chunk : stream) {
        body.append(chunk.data(), chunk.size());
    }
    return body;
}

// 32 lowercase hex chars. Per-process uniqueness comes from the atomic
// counter mixed into the rng seed; header-only (no <uuid> needed).
[[nodiscard]] inline auto mint_session_id() -> std::string
{
    static std::atomic<std::uint64_t> counter{0};
    std::mt19937_64 rng{std::random_device{}() + counter.fetch_add(1, std::memory_order_relaxed)};
    std::uniform_int_distribution<std::uint64_t> dist{};
    std::string id;
    id.reserve(32);
    for (int i = 0; i < 4; ++i) {
        const auto w = dist(rng);
        for (int j = 24; j >= 0; j -= 8) {
            static constexpr char hex[] = "0123456789abcdef";
            const auto b = static_cast<std::uint8_t>((w >> j) & 0xFF);
            id.push_back(hex[b >> 4]);
            id.push_back(hex[b & 0xF]);
        }
    }
    return id;
}

// An MCP session id is exactly 32 lowercase hex characters.
[[nodiscard]] inline auto is_valid_session_id(std::string_view value) noexcept -> bool
{
    if (value.size() != 32) return false;
    return std::all_of(value.begin(), value.end(), [](char c) noexcept {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

// Owned lookup key: `std::map::find` in this libstdc++ does not accept a
// string_view argument, so the lookup is always done on an owned string.
[[nodiscard]] inline auto session_key(std::string_view value) -> std::string
{
    return std::string{value};
}

} // namespace detail

// --- Streamable HTTP transport ------------------------------------------------
// Owns the live-session set and a reference to the registry (the example and
// the tests build the registry first, then hand it to the transport).
// `attach(router)` is idempotent; the transport must outlive the router it is
// attached to (the router stores the middleware closure by value).

class streamable_http_transport
{
  public:
    // The transport serves the POST /mcp + DELETE /mcp surfaces of one
    // mcp_server (the Wave-3 aggregation of tools / resources / prompts). It
    // OWNS its server (by value, moved in): a Wave-1/2 call site that hands a
    // bare tool_registry gets an implicit mcp_server(tool_registry) temporary,
    // which is moved into the member instead of being left dangling — that
    // lifetime bug is exactly what ASan flagged as stack-use-after-return in
    // tool_registry::empty() on the live Http1Server tests.
    explicit streamable_http_transport(mcp_server server) noexcept : server_{std::move(server)} {}

    // Registers the POST /mcp + DELETE /mcp middleware on `router`. The router
    // stores the closure; this transport must outlive the router. Idempotent.
    void attach(taipan::core::Router& router)
    {
        if (attached_) return;
        router.use([this](taipan::core::RequestHead& head, taipan::core::ByteStream& stream,
                          taipan::core::AbortSignal& /*signal*/, taipan::core::Router::NextFn& next)
                       -> taipan::core::RawResponse {
            if (head.path != "/mcp") return next();
            if (head.method == taipan::core::HttpMethod::Post) return handle_post(head, stream);
            if (head.method == taipan::core::HttpMethod::Delete) return handle_delete(head);
            return taipan::core::json_response(
                405, R"({"error":"Method Not Allowed: use POST or DELETE /mcp"})");
        });
        attached_ = true;
    }

    // One-shot dispatch without a real server: returns exactly the RawResponse
    // the HTTP adapter would send (status + headers + JSON body). Used by the
    // unit-level MCP session tests; the TCP round-trip is covered by the
    // integration test that drives a live Http1Server on port 0.
    [[nodiscard]] auto serve(taipan::core::RequestHead head, taipan::core::ByteStream stream)
        -> taipan::core::RawResponse
    {
        if (head.path != "/mcp") {
            return taipan::core::json_response(404, R"({"error":"Not Found: only /mcp is served"})");
        }
        if (head.method == taipan::core::HttpMethod::Post) return handle_post(head, stream);
        if (head.method == taipan::core::HttpMethod::Delete) return handle_delete(head);
        return taipan::core::json_response(
            405, R"({"error":"Method Not Allowed: use POST or DELETE /mcp"})");
    }

    [[nodiscard]] auto has_session(std::string_view id) const noexcept -> bool
    {
        return sessions_.find(detail::session_key(id)) != sessions_.end();
    }

    [[nodiscard]] auto session_count() const noexcept -> std::size_t { return sessions_.size(); }

  private:
    [[nodiscard]] auto handle_post(taipan::core::RequestHead& head, taipan::core::ByteStream& stream)
        -> taipan::core::RawResponse
    {
        const std::string body = detail::drain_body(stream);
        if (body.empty()) {
            return taipan::core::json_response(400, R"({"error":"Bad Request: empty /mcp body"})");
        }

        std::optional<std::string> session_id;
        if (auto h = taipan::core::get_header(head, "Mcp-Session-Id"); h) {
            if (!detail::is_valid_session_id(*h)) {
                return taipan::core::json_response(
                    400, R"({"error":"Bad Request: malformed Mcp-Session-Id"})");
            }
            session_id = std::string{*h};
        }

        // `initialize` mints a fresh session id (and replaces any stale id the
        // client echoed). Every other request must carry a *known* session id.
        const std::string method = detail::extract_method(body);
        if (method == "initialize") {
            session_id = detail::mint_session_id();
            sessions_[*session_id] = true;
        } else if (!session_id.has_value()) {
            return taipan::core::json_response(
                400, R"({"error":"Bad Request: Mcp-Session-Id required after initialize"})");
        } else if (sessions_.find(detail::session_key(*session_id)) == sessions_.end()) {
            return taipan::core::json_response(
                404, R"({"error":"Not Found: unknown Mcp-Session-Id"})");
        }

        const std::optional<std::string> response = dispatch_request(server_, body);
        taipan::core::RawResponse out =
            response ? taipan::core::json_response(200, *response)
                     : taipan::core::RawResponse{200, {{"Content-Type", "application/json"}}, ""};
        if (session_id.has_value()) out.headers["Mcp-Session-Id"] = *session_id;
        return out;
    }

    [[nodiscard]] auto handle_delete(taipan::core::RequestHead& head) -> taipan::core::RawResponse
    {
        auto h = taipan::core::get_header(head, "Mcp-Session-Id");
        if (!h || h->empty()) {
            return taipan::core::json_response(
                400, R"({"error":"Bad Request: DELETE /mcp requires Mcp-Session-Id"})");
        }
        if (!detail::is_valid_session_id(*h)) {
            return taipan::core::json_response(
                400, R"({"error":"Bad Request: malformed Mcp-Session-Id"})");
        }
        const std::string key = detail::session_key(*h);
        const auto it = sessions_.find(key);
        if (it == sessions_.end()) {
            return taipan::core::json_response(
                404, R"({"error":"Not Found: unknown Mcp-Session-Id"})");
        }
        sessions_.erase(it);
        taipan::core::RawResponse out{200, {{"Content-Type", "application/json"}}, R"({"result":{}})"};  // owned header map
        out.headers["Mcp-Session-Id"] = key;
        return out;
    }

    mcp_server server_;
    std::map<std::string, bool> sessions_;
    bool attached_{false};
};

} // namespace taipan::mcp

#endif // TAIPAN_MCP_STREAMABLE_HTTP_TRANSPORT_HPP
