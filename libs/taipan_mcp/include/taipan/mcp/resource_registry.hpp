// SPDX-License-Identifier: MIT
// libs/taipan_mcp — MCP Resources registry (Wave 3).
//
// `resource_registry` owns the `resources/list` + `resources/read` surface:
//   * static URIs (`taipan://articles/feed`) match exactly;
//   * URI templates match `{param}` segments against any non-empty path
//     segment (e.g. `taipan://articles/{slug}` → `taipan://articles/my-post`);
//   * `read` returns `contents: [{"uri": ..., "mimeType": ..., "text": ...}]`
//     where `text` is always a valid JSON string (escaped through
//     `escape_json_text`, same contract as CallToolResult).
//
// Header-only; depends ONLY on `taipan::codec` (INTENTS.md §1). No networking
// headers anywhere.

#ifndef TAIPAN_MCP_RESOURCE_REGISTRY_HPP
#define TAIPAN_MCP_RESOURCE_REGISTRY_HPP

#include "taipan/codec/json_lexer.hpp"
#include "taipan/codec/parse_into.hpp"
#include "taipan/codec/to_json.hpp"
#include "taipan/mcp/tool_registry.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace taipan::mcp {

struct resource_entry {
    std::string uri;         // static URI or URI template with {param} segments
    std::string name;
    std::string description;
    std::string mime_type;
    std::function<std::expected<std::string, mcp_error>(std::string_view)> reader;
};

class resource_registry {
  public:
    template <typename Handler>
    void add_resource(std::string uri, std::string name, std::string description, std::string mime_type,
                      Handler&& reader)
    {
        static_assert(std::is_invocable_r_v<std::expected<std::string, mcp_error>, Handler, std::string_view>,
                      "resource reader must be std::expected<std::string, mcp_error>(std::string_view uri)");
        entries_.push_back(resource_entry{std::move(uri), std::move(name), std::move(description),
                                          std::move(mime_type), std::forward<Handler>(reader)});
    }

    [[nodiscard]] auto empty() const noexcept -> bool { return entries_.empty(); }

    [[nodiscard]] auto find(std::string_view uri) const -> const resource_entry*
    {
        for (const auto& e : entries_) {
            if (uri_matches(e.uri, uri)) return std::addressof(e);
        }
        return nullptr;
    }

    [[nodiscard]] auto list_resources_json() const -> std::string
    {
        std::string out = "[";
        bool first = true;
        for (const auto& e : entries_) {
            if (!first) out += ',';
            first = false;
            out += R"({"uri":)";
            out += escape_json_text(e.uri);
            out += R"(,"name":)";
            out += escape_json_text(e.name);
            out += R"(,"description":)";
            out += escape_json_text(e.description);
            if (!e.mime_type.empty()) {
                out += R"(,"mimeType":)";
                out += escape_json_text(e.mime_type);
            }
            out += '}';
        }
        out += ']';
        return out;
    }

    // `resources/read` result: `{"contents":[{"uri":...,"mimeType":...,"text":...}]}`
    // on success, or the JSON-RPC error payload (nullopt from the caller's side
    // is mapped to -32602 "Invalid params" by dispatch_request).
    [[nodiscard]] auto read_resource_json(std::string_view uri) const -> std::expected<std::string, mcp_error>
    {
        const resource_entry* entry = find(uri);
        if (!entry) {
            return std::unexpected(mcp_error{-32602, std::string{"resource not found: "} + std::string{uri}});
        }
        auto text = entry->reader(uri);
        if (!text) return std::unexpected(text.error());
        std::string out = R"({"contents":[{"uri":)";
        out += escape_json_text(uri);
        if (!entry->mime_type.empty()) {
            out += R"(,"mimeType":)";
            out += escape_json_text(entry->mime_type);
        }
        out += R"(,"text":)";
        out += escape_json_text(*text);
        out += "}]}";
        return out;
    }

  private:
    [[nodiscard]] static auto uri_matches(std::string_view pattern, std::string_view uri) noexcept -> bool
    {
        std::size_t pp = 0, up = 0;
        while (pp < pattern.size() && up < uri.size()) {
            const auto ps = pattern.find('/', pp);
            const auto us = uri.find('/', up);
            const std::size_t pseg_end = (ps == std::string_view::npos) ? pattern.size() : ps;
            const std::size_t useg_end = (us == std::string_view::npos) ? uri.size() : us;
            const std::string_view pseg = pattern.substr(pp, pseg_end - pp);
            const std::string_view useg = uri.substr(up, useg_end - up);
            if (pseg.size() >= 2 && pseg.front() == '{' && pseg.back() == '}') {
                if (useg.empty()) return false;   // {param} never matches an empty segment
            } else if (pseg != useg) {
                return false;
            }
            if (pseg_end == pattern.size() && useg_end == uri.size()) return true;
            if (pseg_end == pattern.size() || useg_end == uri.size()) return false;
            pp = pseg_end + 1;
            up = useg_end + 1;
        }
        return pp == pattern.size() && up == uri.size();
    }

    std::vector<resource_entry> entries_;
};

} // namespace taipan::mcp

#endif // TAIPAN_MCP_RESOURCE_REGISTRY_HPP
