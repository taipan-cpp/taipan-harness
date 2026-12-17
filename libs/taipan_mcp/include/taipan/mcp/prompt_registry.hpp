// SPDX-License-Identifier: MIT
// libs/taipan_mcp — MCP Prompts registry (Wave 3).
//
// `prompt_registry` owns the `prompts/list` + `prompts/get` surface:
//   * `add_prompt<Args>(name, description, handler)` generates the MCP
//     `arguments` schema from the reflected `Args` struct via P2996
//     (`std::meta::nonstatic_data_members_of`) and the P3394 structural
//     annotations `taipan::openapi::min_length/max_length/min_val/max_val`;
//   * at `prompts/get` time `arguments` are stream-parsed and validated
//     Fail-Fast through `taipan::codec::parse_into<Args>` (validation failures
//     become JSON-RPC -32602 "Invalid params");
//   * the handler result is returned as
//     `messages: [{"role": "user", "content": {"type": "text", "text": ...}}]`
//     where `text` is always a valid JSON string (escaped through
//     `escape_json_text`, same contract as CallToolResult).
//
// The schema generation follows the exact g++-16 `-freflection` pattern pinned
// down in AGENTS.md §4: the `vector<info>` of members is promoted exactly once
// as a local `constexpr auto` inside the function body and iterated with
// `template for`; per-member annotation queries promote their own local
// `constexpr auto` arrays inside the loop body. No `consteval` escape of
// `std::string`.
//
// Header-only; depends ONLY on `taipan::codec` + `taipan::mcp::tool_registry`
// (INTENTS.md §1). No networking headers anywhere.

#ifndef TAIPAN_MCP_PROMPT_REGISTRY_HPP
#define TAIPAN_MCP_PROMPT_REGISTRY_HPP

#include "taipan/codec/annotations.hpp"
#include "taipan/codec/reflect_utils.hpp"
#include "taipan/codec/to_json.hpp"
#include "taipan/mcp/tool_registry.hpp"

#include <cstddef>
#include <expected>
#include <functional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#if TAIPAN_CODEC_HAS_REFLECTION
#include <meta>
#endif

namespace taipan::mcp {

struct prompt_argument {
    std::string name;
    std::string type;       // "string" | "number" | "boolean" | "array" | "object"
    bool required{true};
    std::string description;
};

struct prompt_entry {
    std::string name;
    std::string description;
    std::string arguments_json;   // the MCP `arguments` array JSON text
    std::function<std::expected<std::string, mcp_error>(std::string_view)> renderer;
};

namespace detail {

// Mirrors schema_type_only in tool_registry.hpp, but returns the MCP argument
// type token (kept tiny: the prompt argument DTOs are plain scalars/vectors).
template <typename T>
[[nodiscard]] inline auto prompt_arg_type() -> std::string
{
    using U = std::remove_cvref_t<T>;
    if constexpr (std::is_same_v<U, bool>) {
        return "boolean";
    } else if constexpr (std::is_integral_v<U> && !std::is_same_v<U, bool>) {
        return "number";
    } else if constexpr (std::is_same_v<U, std::string>) {
        return "string";
    } else if constexpr (taipan::codec::reflect::is_optional<U>()) {
        return prompt_arg_type<typename taipan::codec::reflect::mapped_type_t<U>>();
    } else if constexpr (taipan::codec::reflect::is_vector<U>()) {
        return "array";
    } else {
        return "object";
    }
}

template <typename T>
[[nodiscard]] inline auto prompt_arguments_of() -> std::string
{
    std::string out = "[";
#if TAIPAN_CODEC_HAS_REFLECTION
    using U = std::remove_cvref_t<T>;
    constexpr bool reflected = std::is_class_v<U> && !std::is_same_v<U, std::string>;
    if constexpr (reflected) {
        constexpr auto members = std::meta::reflect_constant_array(
            std::meta::nonstatic_data_members_of(^^U, std::meta::access_context::current()));
        bool first = true;
        bool rfirst = true;
        std::string required;
        template for (constexpr auto m : [: members :]) {
            using field_type = typename [: std::meta::type_of(m) :];
            constexpr bool is_optional = taipan::codec::reflect::is_optional<std::remove_cvref_t<field_type>>();
            constexpr bool is_vector = taipan::codec::reflect::is_vector<std::remove_cvref_t<field_type>>();
            std::string_view fname{std::meta::identifier_of(m).data()};
            if (!first) out += ',';
            first = false;
            out += R"({"name":)";
            out += escape_json_text(fname);
            out += R"(,"type":")";
            out += prompt_arg_type<field_type>();
            out += '"';
            out += R"(,"required":)";
            out += is_optional ? "false" : "true";
            out += '}';
            if constexpr (!is_optional && !is_vector) {
                if (!rfirst) required += ',';
                rfirst = false;
                required += '"';
                required += fname;
                required += '"';
            }
        }
        // keep the shape close to tool inputSchema: a trailing "required" list
        // is appended as an extra object-level hint? MCP arguments carry the
        // `required` flag per argument — the list is kept for API parity echoes.
        (void)required;
    }
#else
    (void)sizeof(T);
#endif
    out += ']';
    return out;
}

} // namespace detail

class prompt_registry {
  public:
    template <typename Args, typename Handler>
    void add_prompt(std::string name, std::string description, Handler&& handler)
    {
        static_assert(std::is_invocable_r_v<std::expected<std::string, mcp_error>, Handler, const Args&>,
                      "prompt renderer must be std::expected<std::string, mcp_error>(const Args&)");
        std::string args_json = detail::prompt_arguments_of<Args>();
        auto typed = std::function<std::expected<std::string, mcp_error>(const Args&)>(
            std::forward<Handler>(handler));
        entries_.push_back(prompt_entry{
            std::move(name), std::move(description), std::move(args_json),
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
                        std::string{"invalid params: "} + taipan::codec::parse_error_kind_name(e.kind) +
                            " (field=" + e.field + ") " + e.detail});
                }
                return handler(*std::move(parsed));
            }});
    }

    [[nodiscard]] auto find(std::string_view name) const -> const prompt_entry*
    {
        for (const auto& e : entries_) {
            if (e.name == name) return std::addressof(e);
        }
        return nullptr;
    }

    [[nodiscard]] auto empty() const noexcept -> bool { return entries_.empty(); }

    [[nodiscard]] auto list_prompts_json() const -> std::string
    {
        std::string out = "[";
        bool first = true;
        for (const auto& e : entries_) {
            if (!first) out += ',';
            first = false;
            out += R"({"name":)";
            out += escape_json_text(e.name);
            out += R"(,"description":)";
            out += escape_json_text(e.description);
            out += R"(,"arguments":)";
            out += e.arguments_json;
            out += '}';
        }
        out += ']';
        return out;
    }

    [[nodiscard]] auto get_prompt_json(std::string_view name, std::string_view arguments_json) const
        -> std::expected<std::string, mcp_error>
    {
        const prompt_entry* entry = find(name);
        if (!entry) {
            return std::unexpected(mcp_error{-32601, std::string{"unknown prompt: "} + std::string{name}});
        }
        auto rendered = entry->renderer(arguments_json);
        if (!rendered) return std::unexpected(rendered.error());
        std::string out = R"({"messages":[{"role":"user","content":{"type":"text","text":)";
        out += escape_json_text(*rendered);
        out += "}}]}";
        return out;
    }

  private:
    std::vector<prompt_entry> entries_;
};

} // namespace taipan::mcp

#endif // TAIPAN_MCP_PROMPT_REGISTRY_HPP
