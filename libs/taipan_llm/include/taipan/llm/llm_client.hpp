// SPDX-License-Identifier: MIT
// libs/taipan_llm — streaming LLM client (Wave 4.1).
//
// `LlmClient` posts `POST /v1/chat/completions` with `stream: true` to an
// OpenAI-compatible endpoint described by a `ProviderProfile`, drives
// inbound bytes straight into `SseParser` and calls `on_token` for every
// chunk as it arrives (streaming callback, ROADMAP Wave 4.1 §4).
//
// Transport (INTENTS.md §2 — networking headers ONLY in this TU's .cpp):
//   * plain TCP dial to host:port (`getaddrinfo` + non-blocking connect with
//     an epoll_wait budget = profile.timeout_ms);
//   * HTTP proxy support — transparent mode for plain `http://` base URLs
//     (`POST http://host/path HTTP/1.1` with `Proxy-Connection` semantics)
//     and `CONNECT host:port` tunnel setup for `https://` base URLs;
//   * `HTTPS_PROXY`/`HTTP_PROXY`/`ALL_PROXY` overlay is resolved by
//     `effective_proxy_url` in provider_config.hpp (this TU never reads env).
//
// The request/response discipline is deliberately a plain synchronous
// function over a self-contained epoll loop (no coroutine proxy wrappers —
// AGENTS.md §4), so the streaming callback cannot be reordered by a reactor
// schedule: tokens surface in wire order.

#ifndef TAIPAN_LLM_LLM_CLIENT_HPP
#define TAIPAN_LLM_LLM_CLIENT_HPP

#include "taipan/llm/provider_config.hpp"
#include "taipan/llm/sse_stream_parser.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace taipan::llm {

// One user message in the request body (the Wave 4.1 client sends a single
// user message; Wave 4.2 composes multi-turn history on top of this shape).
struct ChatMessage {
    std::string role;      // "user" | "assistant" | "system" | "tool"
    std::string content;
    std::string tool_call_id;    // "tool_call_id" for role == "tool" (OpenAI Chat Completions)
    std::string tool_calls_json; // assistant: raw "tool_calls" JSON array (OpenAI schema)
    std::string name;            // "name" for role == "tool" (function name; GigaChat / Cloud.ru)
};

// Outcome of one streaming request. `assistant` holds the accumulated SSE
// message; `tool_calls_malformed` is the Fail-Fast gate: any ToolCall flagged
// `malformed_json` makes the whole request a model error (never a silent
// truncation).
struct LlmResult {
    int http_status{0};
    AssistantMessage assistant;
    std::string error_text;                 // transport/HTTP/JSON error, empty on success
    bool tool_calls_malformed{false};       // Fail-Fast tripwire
};

// Token-level streaming callback. `delta` is the raw SSE `data:` payload
// (empty when the stream closes / on error), `finished` flips on [DONE].
using OnToken = std::function<void(std::string_view delta, bool finished)>;

class LlmClient {
  public:
    // `user_agent` is sent verbatim in the `User-Agent` header (harness id).
    explicit LlmClient(std::string user_agent = "taipan-harness/0.1") noexcept
        : user_agent_{std::move(user_agent)} {}

    LlmClient(const LlmClient&) = delete;
    LlmClient& operator=(const LlmClient&) = delete;
    LlmClient(LlmClient&&) = delete;
    LlmClient& operator=(LlmClient&&) = delete;

    // Post a streaming chat completion. Blocking call (runs its own epoll
    // budget of `profile.timeout_ms` ms total; connect + headers + body all
    // share one budget — no blocking call without a timeout, INTENTS.md §2.2).
    // `messages` is sent as the `messages` array verbatim after the
    // provider's model/temperature/max_tokens fields; the caller owns the
    // message JSON (Wave 4.2 builds it from ChatMessage structs).
    // `tools_json` (optional, OpenAI Function Calling) is sent verbatim as
    // the `tools` array plus `"tool_choice":"auto"` in the request body.
    // Compatibility: whenever `tools_json` is non-empty the transport forces
    // `"stream":false` and a fractional-part `"temperature"` literal — the
    // Cloud.ru / GigaChat foundation-models shim 422s stream:true+tools and
    // integral temperature literals — so the wire body passes with 200 and
    // tool_calls come back as one plain JSON Chat Completion body.
    [[nodiscard]] auto post_stream(const ProviderProfile& profile,
                                   std::string_view messages_json,
                                   OnToken on_token = {},
                                   std::string_view tools_json = {}) -> LlmResult;

  private:
    [[nodiscard]] auto post_stream_attempt(const ProviderProfile& profile, std::string_view messages_json,
                                           OnToken on_token,
                                           std::string_view tools_json = {}) -> LlmResult;
    std::string user_agent_;
};

// Build the `messages` JSON array from a vector of ChatMessage (deterministic
// order, escaped via the same helper the config serializer uses).
[[nodiscard]] auto chat_messages_json(const std::vector<ChatMessage>& msgs) -> std::string;

} // namespace taipan::llm

#endif // TAIPAN_LLM_LLM_CLIENT_HPP
