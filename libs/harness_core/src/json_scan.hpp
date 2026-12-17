// SPDX-License-Identifier: MIT
// libs/harness_core/src/json_scan.hpp — TU-internal tiny JSON object scanner.
//
// Duplicated here (not reused from taipan::llm::detail) so harness_core never
// reaches into another layer's internals (INTENTS.md §2). Flat documents only
// (taipan.json / MCP JSON-RPC envelopes are small); string-literal aware and
// depth-counted so nested objects/arrays round-trip as raw text verbatim.

#ifndef TAIPAN_HARNESS_JSON_SCAN_HPP
#define TAIPAN_HARNESS_JSON_SCAN_HPP

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace taipan::harness::detail {

struct RawObject {
    // key -> raw JSON text of its value (outermost object level only).
    // An empty span means the key was absent.
    [[nodiscard]] auto operator[](std::string_view key) const noexcept -> std::string_view
    {
        for (std::size_t i = 0; i + 1 < pairs.size(); i += 2) {
            if (pairs[i] == key) return pairs[i + 1];
        }
        return {};
    }
    [[nodiscard]] auto has(std::string_view key) const noexcept -> bool { return !(*this)[key].empty(); }

    std::vector<std::string_view> pairs;   // [key, value, key, value, ...]
};

[[nodiscard]] inline auto skip_ws(std::string_view s, std::size_t i) noexcept -> std::size_t
{
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i;
    return i;
}

[[nodiscard]] inline auto scan_string(std::string_view s, std::size_t i) noexcept -> std::size_t
{
    ++i;   // opening quote
    while (i < s.size()) {
        char c = s[i];
        if (c == '\\') { i += 2; continue; }          // escaped anything (incl. \uXXXX counted as 6)
        if (c == '"') return i + 1;
        ++i;
    }
    return s.size();
}

[[nodiscard]] inline auto scan_value(std::string_view s, std::size_t i) noexcept -> std::size_t
{
    i = skip_ws(s, i);
    if (i >= s.size()) return i;
    char c = s[i];
    if (c == '"') return scan_string(s, i);
    if (c == '{') {
        int depth = 1;
        std::size_t j = i + 1;
        while (j < s.size() && depth > 0) {
            char d = s[j];
            if (d == '"') { j = scan_string(s, j); continue; }
            if (d == '{') ++depth;
            else if (d == '}') --depth;
            ++j;
        }
        return j;
    }
    if (c == '[') {
        int depth = 1;
        std::size_t j = i + 1;
        while (j < s.size() && depth > 0) {
            char d = s[j];
            if (d == '"') { j = scan_string(s, j); continue; }
            if (d == '[') ++depth;
            else if (d == ']') --depth;
            ++j;
        }
        return j;
    }
    std::size_t j = i;
    while (j < s.size()) {
        char d = s[j];
        if (d == ',' || d == '}' || d == ']' || d == ' ' || d == '\t' || d == '\n' || d == '\r') break;
        ++j;
    }
    return j;
}

[[nodiscard]] inline auto scan_object(std::string_view s, std::size_t i) noexcept -> RawObject
{
    RawObject out;
    i = skip_ws(s, i);
    if (i >= s.size() || s[i] != '{') return out;
    ++i;
    while (true) {
        i = skip_ws(s, i);
        if (i >= s.size()) return out;
        if (s[i] == '}') { ++i; return out; }
        if (s[i] != '"') return out;                 // malformed key — stop scanning level
        std::size_t key_end = scan_string(s, i);
        std::string_view key{s.data() + i + 1, key_end - i - 2};   // strip quotes
        i = skip_ws(s, key_end);
        if (i >= s.size() || s[i] != ':') return out;
        ++i;
        i = skip_ws(s, i);
        std::size_t v_start = i;
        std::size_t v_end = scan_value(s, i);
        out.pairs.push_back(key);
        out.pairs.push_back(std::string_view{s.data() + v_start, v_end - v_start});
        i = v_end;
        i = skip_ws(s, i);
        if (i < s.size() && s[i] == ',') { ++i; continue; }
        if (i < s.size() && s[i] == '}') { ++i; return out; }
        return out;                                  // malformed tail — stop level
    }
}

[[nodiscard]] inline auto unquote(std::string_view raw) noexcept -> std::string_view
{
    if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"') {
        return {raw.data() + 1, raw.size() - 2};
    }
    return raw;
}

[[nodiscard]] inline auto as_int64(std::string_view raw) noexcept -> std::optional<std::int64_t>
{
    std::int64_t v{};
    if (std::from_chars(raw.data(), raw.data() + raw.size(), v).ec == std::errc{}) return v;
    return std::nullopt;
}

// Raw JSON value text following the first `"key":` inside obj (objects/arrays
// returned balanced verbatim; strings with their quotes).
[[nodiscard]] inline auto raw_value_of(std::string_view obj, std::string_view key) noexcept -> std::optional<std::string>
{
    const std::string needle = std::string{"\""} + std::string{key} + "\":";
    std::size_t p = obj.find(needle);
    if (p == std::string_view::npos) return std::nullopt;
    p += needle.size();
    auto rest = obj.substr(p);
    p = skip_ws(obj, p);
    if (p >= obj.size()) return std::nullopt;
    if (obj[p] == '{' || obj[p] == '[') {
        const auto end = scan_value(obj, p);
        if (end == p) return std::nullopt;
        return std::string{obj.substr(p, end - p)};
    }
    if (obj[p] == '"') {
        const auto end = scan_string(obj, p);
        if (end == p) return std::nullopt;
        return std::string{obj.substr(p, end - p)};
    }
    std::size_t i = p;
    while (i < obj.size()) {
        char d = obj[i];
        if (d == ',' || d == '}' || d == ']' || d == ' ' || d == '\t' || d == '\n' || d == '\r') break;
        ++i;
    }
    return std::string{obj.substr(p, i - p)};
}

// Collect the raw JSON text of every element of a JSON array (given the raw
// array text including the surrounding brackets).
[[nodiscard]] inline auto array_elements(std::string_view array_raw) -> std::vector<std::string>
{
    std::vector<std::string> out;
    auto s = array_raw;
    std::size_t i = 0;
    i = skip_ws(s, i);
    if (i >= s.size() || s[i] != '[') return out;
    ++i;
    while (true) {
        i = skip_ws(s, i);
        if (i >= s.size()) return out;
        if (s[i] == ']') return out;
        const auto v_end = scan_value(s, i);
        if (v_end == i) return out;
        out.emplace_back(s.substr(i, v_end - i));
        i = v_end;
        i = skip_ws(s, i);
        if (i < s.size() && s[i] == ',') { ++i; continue; }
        if (i < s.size() && s[i] == ']') return out;
        return out;                                  // malformed tail — stop
    }
}

[[nodiscard]] inline auto expect_string_value(std::string_view raw, std::string_view field) -> std::string
{
    const auto v = raw_value_of(raw, field);
    if (!v) return {};
    return std::string{unquote(*v)};
}

} // namespace taipan::harness::detail

#endif // TAIPAN_HARNESS_JSON_SCAN_HPP