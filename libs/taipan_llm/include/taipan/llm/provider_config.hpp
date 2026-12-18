// SPDX-License-Identifier: MIT
// libs/taipan_llm — provider configuration model (Wave 4.1).
//
// `ProviderProfile` names one OpenAI-compatible `/v1/chat/completions`
// endpoint (worker default + optional architect escalation profile, ROADMAP
// Wave 4.1 / INTENTS.md §2.2). `HarnessConfig` carries the two independent
// profiles and the process-wide proxy override.
//
// Loading is intentionally **reflection-free**: the JSON codec of
// `taipan::codec` is built for streaming event consumption (SSE deltas), and
// g++-16 `-freflection` rungs inside a wide header are fragile on this
// toolchain (AGENTS.md §4). Config documents are small and flat, so a tiny
// hand-rolled object scanner (string-literal aware, depth-counted) parses
// `taipan.json` deterministically, and a hand-rolled serializer round-trips
// it. No codec dependency at all in this header; networking lives only in
// src/llm_client.cpp (INTENTS.md §2).

#ifndef TAIPAN_LLM_PROVIDER_CONFIG_HPP
#define TAIPAN_LLM_PROVIDER_CONFIG_HPP

#include <charconv>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace taipan::llm {

// One named provider endpoint for `POST /v1/chat/completions` (stream:true).
struct ProviderProfile {
    std::string name;                                   // "worker" | "architect" | custom
    std::string base_url;                               // e.g. "https://api.gigachat.ru" (scheme optional)
    std::string api_key_env;                            // env var NAME that holds the bearer token
    std::string model;                                  // model id sent in the JSON body
    std::string proxy_url;                              // "http://host:port" / "socks5h://host:port" / empty
    std::int64_t timeout_ms{30'000};                    // connect+total request budget
    double temperature{0.7};                            // body field (kept even when 0 — explicit)
    std::int64_t max_tokens{4096};                      // response budget hint
    std::int64_t min_request_interval_ms{0};            // client-side RPM throttle (0 = off; 2500 ≈ 24 RPM)
    bool tls_verify_peer{true};                         // https:// peer verification (opt-out only for self-signed mocks)
    bool stream{true};                                  // send "stream":true (SSE deltas); false => one plain JSON Chat Completion body.
                                                   // The transport (build_request) forces stream:false whenever a non-empty
                                                   // "tools" array rides on the request: the Cloud.ru / GigaChat gateway
                                                   // 422s "stream":true + "tools". A bare taipan.json needs no stream:false.
};

// Two independent profiles: `worker` (default pipeline) and `architect`
// (escalation target when the Watchdog fires — consumed by Wave 4.2; the
// object is optional and may be absent from taipan.json entirely).
struct HarnessConfig {
    ProviderProfile worker;
    std::optional<ProviderProfile> architect;
    std::optional<std::string> proxy_url;               // global override (wins over per-profile)
};

// --- config error vocabulary (independent of taipan::codec::ParseError) ------

enum class ConfigErrorKind : std::uint8_t { MalformedJson, MissingRequiredField, TypeMismatch };

struct ConfigError {
    ConfigErrorKind kind{};
    std::string field;
    std::string detail;

    [[nodiscard]] friend bool operator==(const ConfigError& a, const ConfigError& b) noexcept
    {
        return a.kind == b.kind && a.field == b.field && a.detail == b.detail;
    }
};

[[nodiscard]] inline auto config_error_name(ConfigErrorKind k) noexcept -> const char*
{
    switch (k) {
    case ConfigErrorKind::MalformedJson: return "MalformedJson";
    case ConfigErrorKind::MissingRequiredField: return "MissingRequiredField";
    case ConfigErrorKind::TypeMismatch: return "TypeMismatch";
    }
    return "ConfigError";
}

// --- minimal string-literal-aware JSON object scanner ------------------------
// Flat documents only (taipan.json shape is fixed and small). The scanner
// walks a single object value, records key->raw-value spans (value spans keep
// their original JSON text, so nested objects/arrays round-trip verbatim),
// and never splits a string literal (handles escaped quotes and braces inside
// string values — exactly the torn-boundary robustness the SSE parser needs
// for its deltas).

namespace detail {

struct RawObject {
    // key -> raw JSON text of its value (outermost object level only).
    // An empty span means the key was absent.
    std::string_view operator[](std::string_view key) const noexcept
    {
        for (std::size_t i = 0; i + 1 < pairs.size(); i += 2) {
            if (pairs[i] == key) return pairs[i + 1];
        }
        return {};
    }
    bool has(std::string_view key) const noexcept { return !(*this)[key].empty(); }

    std::vector<std::string_view> pairs;   // [key, value, key, value, ...]
};

// Skip whitespace.
[[nodiscard]] inline auto skip_ws(std::string_view s, std::size_t i) noexcept -> std::size_t
{
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i;
    return i;
}

// Scan a JSON string literal starting at s[i]=='"'; returns the index just
// past the closing quote (or s.size() on malformed input — caller degrades).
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

// Scan a JSON value from s[i]; returns the index just past the value.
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
    // number / true / false / null: scan to the next structural char.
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
        std::string_view key{s.data() + i + 1, key_end - i - 2};   // strip quotes (no unescape needed)
        i = skip_ws(s, key_end);
        if (i >= s.size() || s[i] != ':') return out;
        ++i;
        i = skip_ws(s, i);
        std::size_t v_start = i;
        std::size_t v_end = scan_value(s, i);
        out.pairs.push_back(key);
        out.pairs.push_back(std::string_view{s.data() + v_start, v_end - v_start});   // raw value text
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

[[nodiscard]] inline auto as_double(std::string_view raw) noexcept -> std::optional<double>
{
    // Values arrive as JSON number text; std::from_chars handles doubles.
    double v{};
    if (std::from_chars(raw.data(), raw.data() + raw.size(), v).ec == std::errc{}) return v;
    return std::nullopt;
}

[[nodiscard]] inline auto as_bool(std::string_view raw) noexcept -> std::optional<bool>
{
    if (raw == "true") return true;
    if (raw == "false") return false;
    return std::nullopt;
}

[[nodiscard]] inline auto expect_string(std::string_view raw, std::string_view field) -> std::expected<std::string, ConfigError>
{
    auto u = unquote(raw);
    if (raw.empty()) return std::unexpected(ConfigError{ConfigErrorKind::MissingRequiredField, std::string{field}, "absent key"});
    if (u.data() == raw.data() /* no quotes stripped — not a JSON string */) {
        return std::unexpected(ConfigError{ConfigErrorKind::TypeMismatch, std::string{field}, "expected JSON string"});
    }
    return std::string{u};
}

} // namespace detail

// --- public parse / serialize API -------------------------------------------

[[nodiscard]] inline auto parse_provider_profile(std::string_view json_doc) -> std::expected<ProviderProfile, ConfigError>
{
    auto obj = detail::scan_object(json_doc, 0);
    if (obj.pairs.empty() && json_doc.find('{') == std::string_view::npos) {
        return std::unexpected(ConfigError{ConfigErrorKind::MalformedJson, "", "not a JSON object"});
    }
    auto take_str = [&](std::string_view key) -> std::string {
        auto v = obj[key];
        if (v.empty()) return {};
        auto u = detail::unquote(v);
        if (u.data() == v.data()) return {};   // value was not a JSON string — leave the field empty
        return std::string{u};
    };
    ProviderProfile p;
    p.name = take_str("name");
    p.base_url = take_str("base_url");
    p.api_key_env = take_str("api_key_env");
    p.model = take_str("model");
    p.proxy_url = take_str("proxy_url");
    if (auto v = obj["timeout_ms"]; !v.empty()) { if (auto n = detail::as_int64(v)) p.timeout_ms = *n; }
    if (auto v = obj["temperature"]; !v.empty()) { if (auto d = detail::as_double(v)) p.temperature = *d; }
    if (auto v = obj["max_tokens"]; !v.empty()) { if (auto n = detail::as_int64(v)) p.max_tokens = *n; }
    if (auto v = obj["min_request_interval_ms"]; !v.empty()) { if (auto n = detail::as_int64(v)) p.min_request_interval_ms = *n; }
    if (auto v = obj["tls_verify_peer"]; !v.empty()) { if (auto b = detail::as_bool(v)) p.tls_verify_peer = *b; }
    if (auto v = obj["stream"]; !v.empty()) { if (auto b = detail::as_bool(v)) p.stream = *b; }
    return p;
}

[[nodiscard]] inline auto parse_harness_config(std::string_view json_doc) -> std::expected<HarnessConfig, ConfigError>
{
    auto obj = detail::scan_object(json_doc, 0);
    if (obj.pairs.empty() && json_doc.find('{') == std::string_view::npos) {
        return std::unexpected(ConfigError{ConfigErrorKind::MalformedJson, "", "not a JSON object"});
    }
    HarnessConfig c;
    if (auto w = obj["worker"]; !w.empty()) {
        auto r = parse_provider_profile(w);
        if (!r) return std::unexpected(r.error());
        c.worker = std::move(*r);
    } else {
        return std::unexpected(ConfigError{ConfigErrorKind::MissingRequiredField, "worker", "required profile absent"});
    }
    if (auto a = obj["architect"]; !a.empty()) {
        if (a.front() == 'n' /* null */) c.architect = std::nullopt;
        else {
            auto r = parse_provider_profile(a);
            if (!r) return std::unexpected(r.error());
            c.architect = std::move(*r);
        }
    }
    if (auto p = obj["proxy_url"]; !p.empty()) {
        auto s = detail::unquote(p);
        if (s.data() != p.data() || p.front() == '"') c.proxy_url = std::string{s};
    }
    return c;
}

// Hand-rolled serializer: deterministic key order, no reflection rung.
[[nodiscard]] inline auto escape_json_string(std::string_view s) -> std::string
{
    std::string out;
    out.reserve(s.size() + 8);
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
            if (c < 0x20) { out += "\\u00"; out += "0123456789ABCDEF"[(c >> 4) & 0xF]; out += "0123456789ABCDEF"[c & 0xF]; }
            else out += static_cast<char>(c);
        }
    }
    out += '"';
    return out;
}

[[nodiscard]] inline auto provider_profile_to_json(const ProviderProfile& p) -> std::string
{
    return "{\"name\":" + escape_json_string(p.name) +
           ",\"base_url\":" + escape_json_string(p.base_url) +
           ",\"api_key_env\":" + escape_json_string(p.api_key_env) +
           ",\"model\":" + escape_json_string(p.model) +
           ",\"proxy_url\":" + escape_json_string(p.proxy_url) +
           ",\"timeout_ms\":" + std::to_string(p.timeout_ms) +
           ",\"temperature\":" + std::to_string(p.temperature) +
           ",\"max_tokens\":" + std::to_string(p.max_tokens) +
           ",\"min_request_interval_ms\":" + std::to_string(p.min_request_interval_ms) +
           ",\"tls_verify_peer\":" + (p.tls_verify_peer ? "true" : "false") +
           ",\"stream\":" + (p.stream ? "true" : "false") + "}";
}

[[nodiscard]] inline auto harness_config_to_json(const HarnessConfig& c) -> std::string
{
    std::string out = "{\"worker\":" + provider_profile_to_json(c.worker);
    if (c.architect) out += ",\"architect\":" + provider_profile_to_json(*c.architect);
    if (c.proxy_url) out += ",\"proxy_url\":" + escape_json_string(*c.proxy_url);
    out += "}";
    return out;
}

// --- env overlay -------------------------------------------------------------
// Effective proxy URL for a profile: per-profile value, then the HarnessConfig
// global override, then the process environment (HTTPS_PROXY -> HTTP_PROXY ->
// ALL_PROXY). Empty string means "direct connection". No secret values are
// ever copied into this model — only the variable *names* live here.
[[nodiscard]] inline auto effective_proxy_url(const HarnessConfig& cfg, const ProviderProfile& profile) noexcept
    -> std::string
{
    if (!profile.proxy_url.empty()) return profile.proxy_url;
    if (cfg.proxy_url && !cfg.proxy_url->empty()) return *cfg.proxy_url;
    const char* https = std::getenv("HTTPS_PROXY");
    if (https && *https) return {https};
    const char* http = std::getenv("HTTP_PROXY");
    if (http && *http) return {http};
    const char* all = std::getenv("ALL_PROXY");
    if (all && *all) return {all};
    return {};
}

// The env var NAME that holds the bearer token for a profile ("" => no auth).
[[nodiscard]] inline auto api_key_env(const ProviderProfile& profile) noexcept -> std::string_view
{
    return profile.api_key_env;
}

} // namespace taipan::llm

#endif // TAIPAN_LLM_PROVIDER_CONFIG_HPP
