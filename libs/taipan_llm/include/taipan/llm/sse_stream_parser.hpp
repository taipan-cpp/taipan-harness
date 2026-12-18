// SPDX-License-Identifier: MIT
// libs/taipan_llm — streaming SSE parser for OpenAI-compatible `/v1/chat/completions`.
//
// Accepts arbitrary inbound byte chunks from the network (`feed()`), extracts
// `data: ...` events (including the terminal `data: [DONE]`), parses each delta
// through `taipan::codec` (json_lex + event_stream — no reflection rung; the
// delta shape is irregular, split across chunk boundaries and sparse, so a
// flat depth-stack walker survives torn JSON edges where a reflected struct
// parse would reject partial objects), and accumulates the assistant message:
// `content`, `reasoning_content` (when present) and the list of
// `ToolCall { id, name, arguments_json }`.
//
// Fail-Fast contract (Wave 4.1 §3): once the chunk stream ends (`end_stream()`
// or a `[DONE]` event), every collected `arguments_json` is validated as a
// *complete* JSON value. A model that emitted e.g. unbalanced parentheses is
// flagged `malformed_json = true` on that ToolCall immediately — the caller
// gets a hard model-error return, never a silently truncated tool call.
//
// Pure header on top of taipan::codec; no networking headers (INTENTS.md §2).

#ifndef TAIPAN_LLM_SSE_STREAM_PARSER_HPP
#define TAIPAN_LLM_SSE_STREAM_PARSER_HPP

#include "taipan/codec/event_stream.hpp"
#include "taipan/codec/json_lexer.hpp"
#include "taipan/codec/parse_into.hpp"

#include <charconv>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace taipan::llm {

// Token-level streaming callback type (deltas in wire order; `finished` flips
// exactly once on [DONE] / end_stream). Owned here so the parser stays
// self-contained (no include cycle with llm_client.hpp).
using SseTokenCallback = std::function<void(std::string_view delta, bool finished)>;

// Typical names for the persistent provider/file paths (out-of-line docs).
// One accumulated tool call extracted from the SSE `tool_calls` deltas.
struct ToolCall {
    std::string id;              // e.g. "call_019xyz" (may be empty until the id delta arrives)
    std::string name;            // function.name deltas concatenated
    std::string arguments_json;  // function.arguments deltas concatenated (raw JSON text)
    bool malformed_json{false};  // Fail-Fast: arguments_json is not a complete JSON value
};

// The assistant message produced by `message()` once the stream is finished
// (or inspected mid-stream for progress reporting).
struct AssistantMessage {
    std::string content;
    std::string reasoning_content;
    std::vector<ToolCall> tool_calls;
    bool stream_finished{false}; // true after [DONE] / end_stream()
    bool saw_error{false};       // true if the server pushed an "error" event
};

// --- streaming SSE parser ----------------------------------------------------
// State machine over an internal line buffer. `feed()` appends bytes; the
// parser only ever scans line-by-line, so a `data:` payload split across 1–3
// byte chunks is glued by the line buffer itself (never by the lexer — the
// lexer only sees complete `data:` payloads handed to it as one chunk).
//
// Delta folding is a single depth-stack walk over the lexed events: it never
// assumes key order, never peeks/pushes back, and accumulates at fixed paths
// (`content`, `reasoning_content`, `tool_calls[N].function.{name,arguments}`,
// `tool_calls[N].id`). Malformed deltas are dropped one-by-one (the accumulated
// message survives); the Fail-Fast sweep decides the final verdict.

class SseParser {
  public:
    SseParser() noexcept = default;

    SseParser(const SseParser&) = delete;
    SseParser& operator=(const SseParser&) = delete;
    SseParser(SseParser&&) = delete;
    SseParser& operator=(SseParser&&) = delete;

    // Append one network chunk (1..N bytes, may split a line or a UTF-8
    // sequence arbitrarily). `on_token`, when non-null, is invoked once per
    // completed `data:` payload (never for `[DONE]`), in wire order — the
    // streaming callback contract of Wave 4.1 §4. Idempotent on empty input.
    void feed(std::string_view chunk, SseTokenCallback* on_token = nullptr) noexcept;

    // Signal end of the chunk stream (peer closed, or [DONE] already seen).
    // Runs the Fail-Fast `arguments_json` validation over every collected
    // tool call. The terminal callback (`{}`, finished=true) fires exactly
    // once per stream (the [DONE] path already produced it). May be called
    // more than once.
    void end_stream(SseTokenCallback* on_token = nullptr) noexcept;

    // Current accumulation (safe to read mid-stream; `stream_finished` flips
    // only on an observed `data: [DONE]` marker).
    [[nodiscard]] auto message() const noexcept -> const AssistantMessage& { return msg_; }

    // True when a `data: [DONE]` event was observed.
    [[nodiscard]] auto saw_done() const noexcept -> bool { return saw_done_; }

    // Fail-Fast validation of one tool-call `arguments` buffer: must lex as
    // exactly one complete JSON value with nothing left over. Public so the
    // non-streaming JSON body path in llm_client.cpp can reuse the same gate
    // the SSE sweep applies (one rule, two transports).
    [[nodiscard]] static auto validate_arguments_json(std::string_view text) noexcept -> bool;

    // Reset to a fresh parser (keeps the allocation).
    void reset() noexcept;

  private:
    enum class LineResult { KeepScanning, PayloadComplete, DoneSeen, ErrorEvent };

    // Drain contiguous `\n`-terminated lines from `buf_` (handles `\r\n`).
    void drain_lines(SseTokenCallback* on_token) noexcept;

    // Classify one SSE line (without the trailing newline).
    auto classify_line(std::string_view line, SseTokenCallback* on_token) noexcept -> LineResult;

    // Parse one complete `data:` payload through the codec lexer and fold its
    // deltas into `msg_`. Never throws on malformed payloads.
    void consume_delta(std::string_view payload) noexcept;

    // Fold one JSON object (already lexed into `in`) into the accumulation via
    // a depth stack that tracks the current `tool_calls` index.
    void fold_delta_object(taipan::codec::event_stream& in) noexcept;

    // Append `fragment` to the tool call at `index` (creating it if missing).
    void ensure_tool_call(std::size_t index) noexcept;

  private:
    std::string buf_;                     // unprocessed SSE bytes (lines glued here)
    AssistantMessage msg_;
    bool saw_done_{false};
    bool ended_{false};
    bool terminal_fired_{false};          // the finished=true callback was emitted
    std::size_t error_count_{0};          // dropped deltas (diagnostics only)
};

// --- chunk generator helpers (single in-memory payload for the lexer) --------
// Plain free functions (not template proxy wrappers, AGENTS.md §4): the chunk
// generator outlives the lexed generator because both live in the same stack
// frame — the lexer holds an lvalue reference to it.

[[nodiscard]] inline auto sse_data_chunks(std::string_view payload) -> taipan::codec::Generator<std::span<const char>>
{
    if (!payload.empty()) co_yield std::span<const char>{payload.data(), payload.size()};
}

[[nodiscard]] inline auto validate_value_chunks(std::string_view text) -> taipan::codec::Generator<std::span<const char>>
{
    if (!text.empty()) co_yield std::span<const char>{text.data(), text.size()};
}

// --- inline implementation ---------------------------------------------------

inline void SseParser::feed(std::string_view chunk, SseTokenCallback* on_token) noexcept
{
    if (chunk.empty()) return;
    buf_.append(chunk);
    drain_lines(on_token);
}

inline void SseParser::end_stream(SseTokenCallback* on_token) noexcept
{
    if (ended_) {
        if (on_token && !terminal_fired_) { terminal_fired_ = true; (*on_token)({}, true); }
        return;
    }
    ended_ = true;
    // Trailing bytes without a newline are still a delta fragment for the
    // last data payload — treat them as a final line.
    if (!buf_.empty()) {
        std::string_view tail{buf_};
        while (!tail.empty() && (tail.back() == '\n' || tail.back() == '\r')) tail.remove_suffix(1);
        if (!tail.empty()) classify_line(tail, nullptr);
        buf_.clear();
    }
    if (!terminal_fired_) { terminal_fired_ = true; if (on_token) (*on_token)({}, true); }
    // stream_finished marks an observed `data: [DONE]` marker (or its
    // equivalent end-of-stream signal the caller already saw); a stream that
    // simply ran out of bytes without the terminal marker is NOT finished.
    if (saw_done_) msg_.stream_finished = true;
    // Fail-Fast sweep: mark every tool call whose arguments_json is not a
    // complete JSON value (unbalanced brackets after the chunks ended).
    for (auto& tc : msg_.tool_calls) {
        if (!tc.arguments_json.empty() && !validate_arguments_json(tc.arguments_json)) {
            tc.malformed_json = true;
            msg_.saw_error = true;
        }
    }
}

inline void SseParser::reset() noexcept
{
    buf_.clear();
    msg_ = AssistantMessage{};
    // Explicit Wave-4.1 reset contract: a reused parser starts with a clean
    // terminal state even if the previous stream ended mid-JSON.
    msg_.stream_finished = false;
    msg_.saw_error = false;
    saw_done_ = false;
    ended_ = false;
    terminal_fired_ = false;
    error_count_ = 0;
}

inline void SseParser::drain_lines(SseTokenCallback* on_token) noexcept
{
    std::size_t start = 0;
    while (true) {
        const auto nl = buf_.find('\n', start);
        if (nl == std::string::npos) {
            if (start > 0) buf_.erase(0, start);   // keep the dangling tail only
            return;
        }
        std::string_view line{buf_.data() + start, nl - start};
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);   // CRLF framing
        classify_line(line, on_token);
        start = nl + 1;
    }
}

inline auto SseParser::classify_line(std::string_view line, SseTokenCallback* on_token) noexcept -> LineResult
{
    if (line.empty()) return LineResult::KeepScanning;    // SSE blank line = event boundary
    if (line.starts_with("data:")) {
        auto payload = line.substr(5);
        if (!payload.empty() && payload.front() == ' ') payload.remove_prefix(1);
        if (payload == "[DONE]") {
            saw_done_ = true;
            msg_.stream_finished = true;
            if (!terminal_fired_) { terminal_fired_ = true; if (on_token) (*on_token)({}, true); }
            // Fail-Fast sweep runs immediately when the terminal marker lands.
            for (auto& tc : msg_.tool_calls) {
                if (!tc.arguments_json.empty() && !validate_arguments_json(tc.arguments_json)) {
                    tc.malformed_json = true;
                    msg_.saw_error = true;
                }
            }
            return LineResult::DoneSeen;
        }
        consume_delta(payload);
        if (on_token) (*on_token)(payload, false);
        return LineResult::PayloadComplete;
    }
    if (line.starts_with("event: error") || line.starts_with("event:error")) {
        msg_.saw_error = true;
        return LineResult::ErrorEvent;
    }
    return LineResult::KeepScanning;   // `id:` / `retry:` / comments — ignored
}

inline void SseParser::consume_delta(std::string_view payload) noexcept
{
    // A `data:` payload may carry several JSON objects concatenated (some
    // gateways batch deltas); feed each through the lexer until exhausted.
    auto chunks = sse_data_chunks(payload);
    auto lexed = taipan::codec::json_lex(chunks);
    taipan::codec::event_stream es{lexed};
    while (true) {
        auto ev = es.peek();
        if (!ev) break;
        if (ev->kind != taipan::codec::EventKind::ObjectStart) {
            es.pull();    // skip stray scalar junk between objects
            continue;
        }
        fold_delta_object(es);
    }
}

inline void SseParser::ensure_tool_call(std::size_t index) noexcept
{
    if (msg_.tool_calls.size() <= index) msg_.tool_calls.resize(index + 1);
}

inline void SseParser::fold_delta_object(taipan::codec::event_stream& in) noexcept
{
    using namespace taipan::codec;

    // Depth-stack walker. `tool_depth` counts how many object/array scopes are
    // currently open INSIDE the current `tool_calls[N]` element (0 == top of
    // the delta object); `tool_idx` is the index of the element whose
    // function.* fields we are currently accumulating. The walker never
    // assumes key order and never needs push_back — every pull is consumed.
    int depth = 0;
    int tool_depth = 0;                // scopes open below the tool_calls array element
    int array_depth = 0;               // nested array depth (stops at top-level array close)
    bool in_tool_array = false;        // currently inside the `tool_calls` array
    std::size_t tool_idx = 0;
    std::string pending_key;           // last seen Key at any depth (owned copy — pull() temporaries die at end of expression)

    auto open = in.pull();
    if (!open || open->kind != EventKind::ObjectStart) return;
    depth = 1;

    while (depth > 0) {
        auto ev = in.pull();
        if (!ev) return;                              // truncated delta — drop silently
        switch (ev->kind) {
        case EventKind::ObjectStart:
            ++depth;
            if (in_tool_array) ++tool_depth;
            break;
        case EventKind::ArrayStart:
            ++depth;
            if (in_tool_array) ++tool_depth;
            // top-level `tool_calls` array opening (depth>=2, key just seen)
            if (!in_tool_array && depth >= 2 && pending_key == "tool_calls") {
                in_tool_array = true;
                tool_depth = 1;
                array_depth = 1;
            } else if (in_tool_array) {
                ++array_depth;
            }
            break;
        case EventKind::ObjectEnd:
            --depth;
            if (in_tool_array) {
                --tool_depth;
                if (tool_depth < 0) { in_tool_array = false; tool_idx = 0; tool_depth = 0; array_depth = 0; }
                // a tool_calls element closed (tool_depth went 1→0 at the element boundary):
                // the element's own `{...}` open raised tool_depth to 1 and its close drops to 0.
            }
            if (depth == 0) break;
            break;
        case EventKind::ArrayEnd:
            --depth;
            if (in_tool_array) {
                --tool_depth;
                --array_depth;
                if (array_depth == 0) { in_tool_array = false; tool_idx = 0; tool_depth = 0; }
            }
            if (depth == 0) break;
            break;
        case EventKind::Key:
            pending_key = std::string{ev->text};   // own the text: the JsonEvent is a pull() temporary
            continue;                                 // value follows on the next pull
        case EventKind::StringValue:
        case EventKind::IntValue:
        case EventKind::BoolValue:
        case EventKind::NullValue:
            break;
        }

        // --- top-level delta fields (any nesting depth, but outside tool_calls) ---
        if (!in_tool_array) {
            if (pending_key == "content") msg_.content.append(ev->text);
            else if (pending_key == "reasoning_content") msg_.reasoning_content.append(ev->text);
        }

        // --- inside the tool_calls array: index / id / function.{name,arguments} ---
        if (in_tool_array && ev->kind != EventKind::Key) {
            if (pending_key == "index" && ev->kind == EventKind::IntValue) {
                std::int64_t n = 0;
                if (std::from_chars(ev->text.data(), ev->text.data() + ev->text.size(), n).ec == std::errc{}) {
                    tool_idx = static_cast<std::size_t>(n);
                    ensure_tool_call(tool_idx);
                }
            } else if (ev->kind == EventKind::StringValue) {
                if (pending_key == "id") { ensure_tool_call(tool_idx);
                    auto& tc = msg_.tool_calls[tool_idx];
                    if (tc.id.empty()) tc.id = std::string{ev->text};   // first id wins (owned copy)
                } else if (pending_key == "name") {
                    ensure_tool_call(tool_idx);
                    msg_.tool_calls[tool_idx].name.append(ev->text);    // append copies the view
                } else if (pending_key == "arguments") {
                    ensure_tool_call(tool_idx);
                    msg_.tool_calls[tool_idx].arguments_json.append(ev->text);  // append copies the view
                }
            }
        }
        pending_key = {};
    }
}

inline auto SseParser::validate_arguments_json(std::string_view text) noexcept -> bool
{
    // Fail-Fast: `text` must lex as ONE complete JSON value with nothing left
    // over. Unbalanced brackets/quotes fail here the moment the stream ends.
    if (text.empty()) return true;   // empty arguments are legal (not yet streamed)
    using namespace taipan::codec;
    auto chunks = validate_value_chunks(text);
    auto lexed = taipan::codec::json_lex(chunks);
    taipan::codec::event_stream es{lexed};
    auto first = es.pull();
    if (!first) return false;
    int depth = 0;
    if (first->kind == EventKind::ObjectStart || first->kind == EventKind::ArrayStart) depth = 1;
    else if (first->kind == EventKind::ObjectEnd || first->kind == EventKind::ArrayEnd) return false;
    while (depth > 0) {
        auto ev = es.pull();
        if (!ev) return false;                      // truncated => malformed
        if (ev->kind == EventKind::ObjectStart || ev->kind == EventKind::ArrayStart) ++depth;
        else if (ev->kind == EventKind::ObjectEnd || ev->kind == EventKind::ArrayEnd) --depth;
    }
    auto tail = es.pull();
    return !tail.has_value();                       // no trailing garbage
}

} // namespace taipan::llm

#endif // TAIPAN_LLM_SSE_STREAM_PARSER_HPP
