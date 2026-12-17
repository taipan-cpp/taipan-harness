// SPDX-License-Identifier: MIT
// libs/taipan_mcp — Zero-Boilerplate MCP tool registry (Wave 1).
//
// `tool_registry::add_tool<ArgsStruct>(name, description, handler)`:
//   * at registration time `inputSchema` is generated from the reflected struct
//     `ArgsStruct` via P2996 (`std::meta::nonstatic_data_members_of`) and the
//     P3394 structural annotations `taipan::openapi::min_length/max_length/
//     min_val/max_val` (reusing the taipan::codec annotation vocabulary);
//   * at `tools/call` time `arguments` are stream-parsed and validated
//     Fail-Fast through `taipan::codec::parse_into<ArgsStruct>` (validation
//     failures become JSON-RPC -32602 "Invalid params");
//   * the handler result is serialized back into the MCP `CallToolResult`
//     `content: [{type:"text", text: ...}]` value through `taipan::codec::to_json`.
//
// The schema generation follows the exact g++-16 `-freflection` pattern that
// `taipan::codec::parse_into` verifies (AGENTS.md §4): the `vector<info>` of
// members is promoted exactly once as a local `constexpr auto` inside the
// function body and iterated with `template for`; per-member annotation
// queries promote their own local `constexpr auto` arrays inside the loop body.
// No `consteval` escape of `std::string` (this libstdc++ cannot materialise
// one) — the schema is built by an inline runtime function whose reflection
// queries are constant-evaluated as local `constexpr auto` initialisers.
//
// Header-only; depends ONLY on `taipan::codec` (INTENTS.md §1). No networking
// headers anywhere.

#ifndef TAIPAN_MCP_TOOL_REGISTRY_HPP
#define TAIPAN_MCP_TOOL_REGISTRY_HPP

#include "taipan/codec/annotations.hpp"
#include "taipan/codec/event_stream.hpp"
#include "taipan/codec/json_lexer.hpp"
#include "taipan/codec/parse_into.hpp"
#include "taipan/codec/reflect_utils.hpp"
#include "taipan/codec/to_json.hpp"

#include <cstddef>
#include <expected>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#if TAIPAN_CODEC_HAS_REFLECTION
#include <meta>
#endif

namespace taipan::mcp {

// --- JSON helpers -------------------------------------------------------------

// JSON-string escaping shared by tool results, resource contents and prompt
// messages: the MCP `text` field is ALWAYS a JSON string, even when the
// handler returned a number or a JSON object (the raw `to_json` payload is
// quoted/escaped here, e.g. `42` becomes `"42"`).
[[nodiscard]] inline auto escape_json_text(std::string_view s) -> std::string
{
    std::string out;
    out.reserve(s.size() + 4);
    out += '"';
    for (unsigned char c : s) {
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                out += "\\u00";
                out += "0123456789ABCDEF"[(c >> 4) & 0xF];
                out += "0123456789ABCDEF"[c & 0xF];
            } else {
                out += static_cast<char>(c);
            }
        }
    }
    out += '"';
    return out;
}

namespace detail {

[[nodiscard]] inline auto escape_json(std::string_view s) -> std::string
{
    std::string out;
    out.reserve(s.size() + 4);
    for (unsigned char c : s) {
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                out += "\\u00";
                out += "0123456789ABCDEF"[(c >> 4) & 0xF];
                out += "0123456789ABCDEF"[c & 0xF];
            } else {
                out += static_cast<char>(c);
            }
        }
    }
    return out;
}

inline void append_int(std::string& out, int v)
{
    if (v < 0) { out += '-'; v = -v; }
    char buf[12];
    int n = 0;
    do { buf[n++] = static_cast<char>('0' + (v % 10)); v /= 10; } while (v > 0);
    for (int i = n - 1; i >= 0; --i) out += buf[i];
}

// Single-chunk NDJSON source for `taipan::codec::json_lex` (the lexer coroutine
// is resumed through its Generator iterator exactly once — no template proxy
// around the coroutine call, AGENTS.md §4).
[[nodiscard]] inline auto json_line_source(std::string text) -> taipan::codec::Generator<std::span<const char>>
{
    if (!text.empty()) co_yield std::span<const char>{text.data(), text.size()};
}

// --- type-only JSON-Schema fragment (no member context, no annotations) -------

template <typename T>
[[nodiscard]] inline auto schema_of() -> std::string;

template <typename T>
[[nodiscard]] inline auto schema_type_only() -> std::string
{
    using U = std::remove_cvref_t<T>;
    if constexpr (std::is_same_v<U, bool>) {
        return R"({"type":"boolean"})";
    } else if constexpr (std::is_integral_v<U> && !std::is_same_v<U, bool>) {
        return R"({"type":"integer"})";
    } else if constexpr (std::is_same_v<U, std::string>) {
        return R"({"type":"string"})";
    } else if constexpr (taipan::codec::reflect::is_optional<U>()) {
        return schema_type_only<typename taipan::codec::reflect::mapped_type_t<U>>();
    } else if constexpr (taipan::codec::reflect::is_vector<U>()) {
        return std::string{"{\"type\":\"array\",\"items\":"} +
               schema_type_only<typename taipan::codec::reflect::mapped_type_t<U>>() + "}";
    } else {
        return schema_of<U>();
    }
}

// --- full object schema from reflected struct ---------------------------------

template <typename T>
[[nodiscard]] inline auto schema_of() -> std::string
{
#if TAIPAN_CODEC_HAS_REFLECTION
    using U = std::remove_cvref_t<T>;
    if constexpr (std::is_same_v<U, bool>) {
        return R"({"type":"boolean"})";
    } else if constexpr (std::is_integral_v<U> && !std::is_same_v<U, bool>) {
        return R"({"type":"integer"})";
    } else if constexpr (std::is_same_v<U, std::string>) {
        return R"({"type":"string"})";
    } else if constexpr (taipan::codec::reflect::is_optional<U>()) {
        return schema_of<typename taipan::codec::reflect::mapped_type_t<U>>();
    } else if constexpr (taipan::codec::reflect::is_vector<U>()) {
        return std::string{"{\"type\":\"array\",\"items\":"} +
               schema_of<typename taipan::codec::reflect::mapped_type_t<U>>() + "}";
    } else {
        constexpr auto members = std::meta::reflect_constant_array(
            std::meta::nonstatic_data_members_of(^^U, std::meta::access_context::current()));
        std::string out = R"({"type":"object","properties":{)";
        std::string required;
        bool first = true;
        bool rfirst = true;
        template for (constexpr auto m : [: members :]) {
            using field_type = typename [: std::meta::type_of(m) :];
            constexpr bool is_optional = taipan::codec::reflect::is_optional<std::remove_cvref_t<field_type>>();
            constexpr bool is_vector = taipan::codec::reflect::is_vector<std::remove_cvref_t<field_type>>();
            std::string_view fname{std::meta::identifier_of(m).data()};
            if (!first) out += ',';
            first = false;
            out += '"';
            out += fname;
            out += '"';
            out += ':';
            if constexpr (is_vector) {
                out += std::string{"{\"type\":\"array\",\"items\":"} +
                       schema_type_only<typename taipan::codec::reflect::mapped_type_t<std::remove_cvref_t<field_type>>>() + "}";
            } else if constexpr (std::is_same_v<std::remove_cvref_t<field_type>, bool>) {
                out += R"({"type":"boolean"})";
            } else if constexpr (std::is_integral_v<std::remove_cvref_t<field_type>> &&
                                 !std::is_same_v<std::remove_cvref_t<field_type>, bool>) {
                out += R"({"type":"integer")";
#if TAIPAN_CODEC_HAS_REFLECTION
                constexpr auto min_arr = std::meta::reflect_constant_array(
                    std::meta::annotations_of_with_type(m, ^^taipan::openapi::min_val));
                template for (constexpr auto a : [: min_arr :]) {
                    constexpr taipan::openapi::min_val lo = std::meta::extract<taipan::openapi::min_val>(a);
                    out += R"(,"minimum":)";
                    append_int(out, lo.value);
                }
                constexpr auto max_arr = std::meta::reflect_constant_array(
                    std::meta::annotations_of_with_type(m, ^^taipan::openapi::max_val));
                template for (constexpr auto a : [: max_arr :]) {
                    constexpr taipan::openapi::max_val hi = std::meta::extract<taipan::openapi::max_val>(a);
                    out += R"(,"maximum":)";
                    append_int(out, hi.value);
                }
#endif
                out += '}';
            } else if constexpr (std::is_same_v<std::remove_cvref_t<field_type>, std::string>) {
                out += R"({"type":"string")";
#if TAIPAN_CODEC_HAS_REFLECTION
                constexpr auto min_arr = std::meta::reflect_constant_array(
                    std::meta::annotations_of_with_type(m, ^^taipan::openapi::min_length));
                template for (constexpr auto a : [: min_arr :]) {
                    constexpr taipan::openapi::min_length lo = std::meta::extract<taipan::openapi::min_length>(a);
                    out += R"(,"minLength":)";
                    append_int(out, lo.value);
                }
                constexpr auto max_arr = std::meta::reflect_constant_array(
                    std::meta::annotations_of_with_type(m, ^^taipan::openapi::max_length));
                template for (constexpr auto a : [: max_arr :]) {
                    constexpr taipan::openapi::max_length hi = std::meta::extract<taipan::openapi::max_length>(a);
                    out += R"(,"maxLength":)";
                    append_int(out, hi.value);
                }
#endif
                out += '}';
            } else if constexpr (is_optional) {
                out += schema_of<typename taipan::codec::reflect::mapped_type_t<std::remove_cvref_t<field_type>>>();
            } else {
                out += schema_of<std::remove_cvref_t<field_type>>();
            }
            if constexpr (!is_optional && !is_vector) {
                if (!rfirst) required += ',';
                rfirst = false;
                required += '"';
                required += fname;
                required += '"';
            }
        }
        out += "},\"required\":[";
        out += required;
        out += "],\"additionalProperties\":false}";
        return out;
    }
#else
    return R"({"type":"object"})";
#endif
}

} // namespace detail

// --- Tool registry ------------------------------------------------------------

struct mcp_error {
    int code{};
    std::string message;
};

struct tool_entry {
    std::string name;
    std::string description;
    std::string input_schema;
    std::function<std::expected<std::string, mcp_error>(std::string_view)> executor;
};

class tool_registry {
  public:
    // Callable may be any `std::expected<Result, std::string>(const Args&)` callable
    // (lambda or std::function). Result is deduced from the callable's invoke_result.
    template <typename Args, typename Callable>
    void add_tool(std::string name, std::string description, Callable&& handler)
    {
        std::string schema = detail::schema_of<Args>();
        using result_t = typename std::invoke_result_t<Callable, const Args&>::value_type;
        auto typed = std::function<std::expected<result_t, std::string>(Args)>(std::forward<Callable>(handler));
        entries_.push_back(tool_entry{
            std::move(name), std::move(description), std::move(schema),
            [handler = std::move(typed)](std::string_view arguments_json)
                -> std::expected<std::string, mcp_error> {
                std::string text{arguments_json.empty() ? "{}" : arguments_json};
                auto chunks = detail::json_line_source(std::move(text));
                auto lexed = taipan::codec::json_lex(chunks);
                taipan::codec::event_stream es{lexed};
                auto parsed = taipan::codec::parse_into<Args>(es);
                if (!parsed) {
                    const auto& e = parsed.error();
                    return std::unexpected(mcp_error{
                        -32602,
                        std::string{"invalid params: "} +
                            taipan::codec::parse_error_kind_name(e.kind) + " (field=" + e.field + ") " + e.detail});
                }
                auto r = handler(*std::move(parsed));
                if (!r) return std::unexpected(mcp_error{-32602, r.error()});
                // CallToolResult `text` is ALWAYS a valid JSON string (Wave-3
                // contract, task 1). The raw `to_json` payload is normalised to
                // exactly one JSON-string level here: a returned string's outer
                // quotes are stripped before re-escaping (to_json already quoted
                // it), a number/object is escaped as a whole — `42` becomes
                // `"42"`, `"hello"` stays `"hello"`, `"a\"b\nc"` stays
                // `"a\"b\nc"`. dispatch_request inserts the result verbatim.
                // CallToolResult `text` is ALWAYS a valid JSON string (Wave-3
                // contract, task 1) — exactly ONE JSON-string level. `to_json`
                // of a std::string already carries outer quotes, so they are
                // stripped before the single escape_json_text wrap; a number or
                // object payload is escaped as a whole — `42` -> `"42"`,
                // `"hello"` stays `"hello"`, `"a\"b\nc"` stays `"a\"b\nc"`.
                // Exactly ONE JSON-string level (Wave-3 contract, task 1):
                // `to_json` of a std::string already emits a complete JSON
                // string (one escaping level) — insert it verbatim; a number
                // /boolean/object payload is raw JSON text and gets wrapped
                // once by escape_json_text (`42` -> `"42"`, `{"x":1}` ->
                // `"{\"x\":1}"`). No second re-escape anywhere.
                std::string raw = taipan::codec::to_json(*r);
                if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"') return raw;
                return escape_json_text(raw);
            }});
    }

    [[nodiscard]] auto find(std::string_view name) const -> const tool_entry*
    {
        for (const auto& e : entries_) {
            if (e.name == name) return std::addressof(e);
        }
        return nullptr;
    }

    [[nodiscard]] auto list_tools_json() const -> std::string
    {
        std::string out = "[";
        bool first = true;
        for (const auto& e : entries_) {
            if (!first) out += ',';
            first = false;
            out += R"({"name":")";
            out += detail::escape_json(e.name);
            out += R"(","description":")";
            out += detail::escape_json(e.description);
            out += R"(","inputSchema":)";
            out += e.input_schema;
            out += '}';
        }
        out += ']';
        return out;
    }

    [[nodiscard]] auto call_tool_json(std::string_view name,
                                      std::string_view arguments_json) const
        -> std::expected<std::string, mcp_error>
    {
        const tool_entry* entry = find(name);
        if (!entry) {
            return std::unexpected(
                mcp_error{-32601, std::string{"unknown tool: "} + std::string{name}});
        }
        return entry->executor(arguments_json);
    }

    [[nodiscard]] auto empty() const noexcept -> bool { return entries_.empty(); }

  private:
    std::vector<tool_entry> entries_;
};

} // namespace taipan::mcp

#endif // TAIPAN_MCP_TOOL_REGISTRY_HPP
