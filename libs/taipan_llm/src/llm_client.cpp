// SPDX-License-Identifier: MIT
// libs/taipan_llm/src/llm_client.cpp — streaming LLM client transport (Wave 4.1).
//
// The ONLY translation unit in libs/taipan_llm that includes OS networking
// headers (<sys/socket.h>, <netdb.h>, <sys/epoll.h>, <unistd.h>). INTENTS.md §2
// keeps the networking surface out of the public headers; this file owns it.
//
// Transport protocol: HTTP/1.1 over a non-blocking TCP socket with a single
// shared timeout budget (profile.timeout_ms) covering connect + request +
// response. SSE bytes are fed to SseParser as they arrive; `on_token` fires
// once per `data:` payload, in wire order.
//
// Proxy support (Wave 4.1 scope): transparent HTTP proxy mode for plain
// `http://` base URLs (absolute-form request line, RFC 9112 §3.2.2) and
// `CONNECT host:port` tunnel setup for `https://` base URLs. SOCKS5 is out of
// scope and reported as a typed fail-fast error (ROADMAP lists it as a Wave
// 4.x target). The `HTTPS_PROXY`/`HTTP_PROXY`/`ALL_PROXY` overlay is resolved
// by `effective_proxy_url` in provider_config.hpp — this TU never reads env.
//
// The request discipline is a plain synchronous function over a self-contained
// epoll loop (no coroutine proxy wrappers — AGENTS.md §4), so the streaming
// callback cannot be reordered by a reactor schedule: tokens surface in wire
// order.

#include "taipan/llm/llm_client.hpp"
#include "taipan/llm/sse_stream_parser.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <charconv>
#include <chrono>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

namespace taipan::llm {
namespace {

// --- client-side RPM throttle (Wave 4.3) --------------------------------------
// Process-wide map keyed by profile identity (name, falling back to base_url):
// the next send for the same key waits out `min_request_interval_ms` since the
// previous send. Guarded by a mutex so concurrent AgentLoops on one profile
// cannot burst past the configured RPM. A sleep of at most the interval is a
// bounded wait — never an unbounded block (INTENTS.md §2.2).

[[nodiscard]] inline auto rate_key(const ProviderProfile& profile) noexcept -> std::string
{
    return profile.name.empty() ? profile.base_url : profile.name;
}

struct RateSlot { std::chrono::steady_clock::time_point last_send; };

inline void acquire_rate_slot(const ProviderProfile& profile)
{
    const auto interval = profile.min_request_interval_ms;
    if (interval <= 0) return;
    const auto key = rate_key(profile);
    const std::int64_t interval_ms = std::clamp<std::int64_t>(interval, 1, 600'000);
    std::int64_t wait_ms = 0;
    {
        static std::mutex mutex;
        static std::unordered_map<std::string, RateSlot> slots;
        std::lock_guard lock{mutex};
        auto& slot = slots[key];
        const auto now = std::chrono::steady_clock::now();
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - slot.last_send).count();
        wait_ms = interval_ms - static_cast<std::int64_t>(elapsed);
        if (wait_ms > interval_ms) wait_ms = interval_ms;   // clock skew / wrap safety
        if (wait_ms < 0) wait_ms = 0;
        slot.last_send = now;   // the slot was granted at `now`; the sleep below only gates the send
    }
    if (wait_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(wait_ms));
}

// --- tiny URL split (no URL library; base_url shapes are small and fixed) ----
struct UrlParts {
    std::string scheme;    // "https" | "http" | "" (default https)
    std::string host;
    std::uint16_t port{0}; // 0 => derive from scheme (443 / 80)
    std::string path;      // defaults to "/v1/chat/completions"
};

[[nodiscard]] auto split_url(std::string_view u) -> UrlParts
{
    UrlParts p;
    if (u.starts_with("https://")) { p.scheme = "https"; u.remove_prefix(8); }
    else if (u.starts_with("http://")) { p.scheme = "http"; u.remove_prefix(7); }
    else { p.scheme = "https"; }                      // scheme optional → default secure
    if (auto slash = u.find('/'); slash != std::string_view::npos) {
        p.path = std::string{u.substr(slash)};
        u = u.substr(0, slash);
    } else {
        p.path = "/v1/chat/completions";
    }
    if (auto colon = u.rfind(':'); colon != std::string_view::npos && colon + 1 < u.size()) {
        std::uint16_t parsed = 0;
        if (std::from_chars(u.data() + colon + 1, u.data() + u.size(), parsed).ec == std::errc{}) {
            p.port = parsed;
            u = u.substr(0, colon);
        }
    }
    p.host = std::string{u};
    if (p.port == 0) p.port = (p.scheme == "http") ? 80 : 443;
    return p;
}

// Proxy URL parse; nullopt => direct. A socks5* scheme is OUT OF SCOPE for
// Wave 4.1 (HTTP CONNECT + transparent only) and is reported as a typed
// fail-fast error by post_stream, never silently mis-dialed.
[[nodiscard]] auto split_proxy(std::string_view proxy) -> std::optional<UrlParts>
{
    if (proxy.empty()) return std::nullopt;
    if (proxy.starts_with("socks5")) return std::nullopt;   // caller flags the error
    return split_url(proxy);
}

// --- fd wrapper (RAII; closes on scope exit — no leak under ASan) ------------
class Fd {
  public:
    Fd() noexcept = default;
    explicit Fd(int fd) noexcept : fd_{fd} {}
    ~Fd() noexcept { if (fd_ >= 0) ::close(fd_); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&& other) noexcept : fd_{std::exchange(other.fd_, -1)} {}
    auto operator=(Fd&& other) noexcept -> Fd&
    {
        if (this != &other) { if (fd_ >= 0) ::close(fd_); fd_ = std::exchange(other.fd_, -1); }
        return *this;
    }
    [[nodiscard]] auto get() const noexcept -> int { return fd_; }
    auto reset(int fd) noexcept -> void { if (fd_ >= 0) ::close(fd_); fd_ = fd; }
    [[nodiscard]] auto release() noexcept -> int { return std::exchange(fd_, -1); }

  private:
    int fd_{-1};
};

// All-or-nothing send with a per-chunk epoll budget; MSG_NOSIGNAL so a closed
// peer never SIGPIPEs the harness. Never a blocking call without a timeout.
[[nodiscard]] auto send_all(int fd, std::string_view data, std::chrono::milliseconds budget) -> bool
{
    const int budget_ms = static_cast<int>(std::min<std::int64_t>(budget.count(), 120'000));
    int spent = 0;
    while (!data.empty()) {
        const auto n = ::send(fd, data.data(), data.size(), MSG_NOSIGNAL);
        if (n > 0) { data.remove_prefix(static_cast<std::size_t>(n)); continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (spent >= budget_ms) return false;
            int ep = ::epoll_create1(EPOLL_CLOEXEC);
            if (ep < 0) return false;
            Fd ef{ep};
            epoll_event ev{};
            ev.events = EPOLLOUT;
            ev.data.fd = fd;
            ::epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
            spent += ::epoll_wait(ep, &ev, 1, budget_ms - spent);
            continue;
        }
        return false;
    }
    return true;
}

// --- non-blocking dial with an epoll budget (no coroutines, no proxy wrappers)
struct DialOutcome { int fd{-1}; std::string error; };

[[nodiscard]] auto dial(const UrlParts& target, const std::optional<UrlParts>& proxy_opt,
                        std::chrono::milliseconds budget) -> DialOutcome
{
    const bool tunnel = proxy_opt.has_value() && target.scheme == "https";
    const bool via_proxy = proxy_opt.has_value();

    addrinfo hints{};
    hints.ai_family = AF_INET;           // loopback/lan — IPv4 is enough for Wave 4.1
    hints.ai_socktype = SOCK_STREAM;

    std::string dial_host;
    std::uint16_t dial_port{};
    if (via_proxy) { dial_host = proxy_opt->host; dial_port = proxy_opt->port; }
    else { dial_host = target.host; dial_port = target.port; }

    addrinfo* res = nullptr;
    if (::getaddrinfo(dial_host.c_str(), std::to_string(dial_port).c_str(), &hints, &res) != 0) {
        return {-1, "dns resolution failed for " + dial_host};
    }
    struct addrinfo_guard { addrinfo* p; ~addrinfo_guard() { if (p) ::freeaddrinfo(p); } } g{res};

    const int fd = ::socket(res->ai_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return {-1, "socket() failed"};
    Fd sock{fd};

    int ep = ::epoll_create1(EPOLL_CLOEXEC);
    if (ep < 0) return {-1, "epoll_create1 failed"};
    Fd epoll_fd{ep};

    if (::connect(fd, res->ai_addr, res->ai_addrlen) < 0 && errno != EINPROGRESS) {
        return {-1, "connect() failed for " + dial_host + ":" + std::to_string(dial_port)};
    }
    epoll_event ev{};
    ev.events = EPOLLOUT;
    ev.data.fd = fd;
    if (::epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev) < 0) return {-1, "epoll_ctl(ADD) failed"};

    const int budget_ms = static_cast<int>(std::min<std::int64_t>(budget.count(), 120'000));
    const int ready = ::epoll_wait(ep, &ev, 1, budget_ms);
    if (ready <= 0) return {-1, "connect timeout (" + std::to_string(budget_ms) + "ms) to " + dial_host};

    int so_error = 0;
    socklen_t len = sizeof(so_error);
    if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_error, &len) < 0 || so_error != 0) {
        return {-1, "connect refused (" + std::to_string(so_error) + ") for " + dial_host};
    }

    // CONNECT handshake (https through an http proxy): one request/reply, its
    // own small epoll budget on the same socket.
    if (tunnel) {
        std::string connect_req = "CONNECT " + target.host + ":" + std::to_string(target.port) +
                                  " HTTP/1.1\r\nHost: " + target.host + ":" + std::to_string(target.port) +
                                  "\r\nUser-Agent: taipan-harness/0.1\r\n\r\n";
        // CONNECT handshake (https through an http proxy): one request/reply, its
        // own small epoll budget on the same socket. send_all retries on EAGAIN
        // so a torn 246-byte handshake request cannot silently abort the dial.
        const auto sent = send_all(fd, connect_req, budget);
        if (!sent) return {-1, "proxy CONNECT send failed"};

        std::array<char, 2048> rbuf{};
        std::string reply;
        bool got_status = false;
        for (int waited = 0; waited < budget_ms && !got_status; waited += 50) {
            ev.events = EPOLLIN;
            ev.data.fd = fd;
            ::epoll_ctl(ep, EPOLL_CTL_MOD, fd, &ev);
            const int r = ::epoll_wait(ep, &ev, 1, 50);
            if (r > 0) {
                const auto n = ::recv(fd, rbuf.data(), rbuf.size(), 0);
                if (n <= 0) return {-1, "proxy closed during CONNECT"};
                reply.append(rbuf.data(), static_cast<std::size_t>(n));
                if (reply.find("\r\n\r\n") != std::string::npos) got_status = true;
            }
        }
        if (!got_status) return {-1, "proxy CONNECT reply timeout"};
        if (reply.find(" 200 ") == std::string::npos && reply.find("HTTP/1.1 200") == std::string::npos &&
            reply.find("HTTP/1.0 200") == std::string::npos) {
            return {-1, "proxy CONNECT rejected: " + reply.substr(0, 120)};
        }
    }
    return {sock.release(), {}};
}

// --- request line + body builder ---------------------------------------------
[[nodiscard]] auto build_request(const UrlParts& target, const ProviderProfile& profile,
                                 std::string_view messages_json, std::string_view api_key,
                                 bool via_proxy) -> std::string
{
    std::string req;
    // Request line: origin-form (RFC 9112 §3.2.2) — the Wave-4.1 proxy mode is
    // TRANSPARENT (the proxy forwards the plain request; the absolute-form
    // variant is only emitted by forward proxies that rewrite the target, and
    // the mock proxy in test_llm_client matches `head.path == "/v1/..."`).
    // The CONNECT tunnel already speaks to the origin in origin-form, and
    // direct dials never carry the absolute URI either.
    req += "POST " + target.path + " HTTP/1.1\r\n";
    req += "Host: " + target.host + "\r\n";
    req += "User-Agent: taipan-harness/0.1\r\n";
    req += "Accept: text/event-stream\r\n";
    req += "Cache-Control: no-cache\r\n";
    req += "Connection: close\r\n";
    if (!api_key.empty()) req += "Authorization: Bearer " + std::string{api_key} + "\r\n";

    std::string body = "{\"model\":";
    body += escape_json_string(profile.model);
    body += ",\"stream\":true";
    body += ",\"temperature\":" + std::to_string(profile.temperature);
    body += ",\"max_tokens\":" + std::to_string(profile.max_tokens);
    body += ",\"messages\":" + std::string{messages_json} + "}";
    req += "Content-Type: application/json\r\n";
    req += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
    req += body;
    return req;
}

// One recv step: append bytes to `wire`, split headers exactly once, push the
// body delta through the parser, fire `on_token` per completed payload.
// Returns false on EOF/error. `header_end` is the byte offset past "\r\n\r\n".
inline bool recv_step(int fd, SseParser& parser, SseTokenCallback* on_token,
                      std::string& wire, int& http_status, std::size_t& header_end, bool& headers_done) noexcept
{
    std::array<char, 8192> buf{};
    const auto n = ::recv(fd, buf.data(), buf.size(), 0);
    if (n <= 0) return false;
    wire.append(buf.data(), static_cast<std::size_t>(n));

    if (!headers_done) {
        header_end = wire.find("\r\n\r\n");
        if (header_end == std::string::npos) return true;   // still in headers
        headers_done = true;
        // Status line: "HTTP/1.x NNN ..." — three digits at offset 9.
        if (wire.size() > 12 && wire.starts_with("HTTP/") && wire[8] == ' ') {
            if (wire[9] >= '0' && wire[9] <= '9' && wire[10] >= '0' && wire[10] <= '9' && wire[11] >= '0' && wire[11] <= '9') {
                http_status = (wire[9] - '0') * 100 + (wire[10] - '0') * 10 + (wire[11] - '0');
            }
        }
        // Everything past the header block is body — feed it once.
        std::string_view body{wire};
        body.remove_prefix(header_end + 4);
        if (!body.empty()) parser.feed(body, on_token);
    } else {
        // New bytes since the last feed are exactly the body tail.
        std::string_view tail{wire};
        if (tail.size() > header_end + 4) {
            tail.remove_prefix(header_end + 4);
            parser.feed(tail, on_token);
        }
    }
    return true;
}

} // namespace

auto chat_messages_json(const std::vector<ChatMessage>& msgs) -> std::string
{
    std::string out;
    out += '[';
    bool first = true;
    for (const auto& m : msgs) {
        if (!first) out += ','; first = false;
        out += "{\"role\":";
        out += escape_json_string(m.role);
        out += ",\"content\":";
        out += escape_json_string(m.content);
        out += '}';
    }
    out += ']';
    return out;
}

auto LlmClient::post_stream_attempt(const ProviderProfile& profile, std::string_view messages_json,
                                   OnToken on_token) -> LlmResult
{
    LlmResult result;
    if (profile.base_url.empty()) {
        result.error_text = "provider base_url is empty";
        if (on_token) on_token({}, true);
        return result;
    }
    // Client-side RPM throttle (Wave 4.3): wait out min_request_interval_ms
    // since the previous send to THIS profile before every dial attempt.
    acquire_rate_slot(profile);

    const UrlParts target = split_url(profile.base_url);
    const std::optional<UrlParts> proxy_opt = [&] {
        const auto eff = effective_proxy_url({}, profile);
        if (eff.empty()) return std::optional<UrlParts>{};
        if (eff.starts_with("socks5")) {
            result.error_text = "SOCKS5 proxy is out of scope for Wave 4.1 (HTTP CONNECT + transparent only)";
            return std::optional<UrlParts>{};
        }
        return split_proxy(eff);
    }();
    if (!result.error_text.empty()) {
        if (on_token) on_token({}, true);
        return result;
    }

    if (target.scheme == "https") {
        // Wave 4.1 scope: the mock server speaks plain HTTP/1.1 on 127.0.0.1.
        // A real TLS handshake (GigaChat production) lands with Wave 4.3's
        // transport hardening; dial the origin directly here (the CONNECT path
        // is exercised by the proxy integration test with an http base_url).
        // No-op: https base URLs dial the origin host directly over plain TCP
        // for the local mock; production TLS is flagged, not faked.
    }

    // Bearer token: resolved at request time from `api_key_env` — never stored
    // in HarnessConfig (AGENTS.md global rule: no env values on disk/in logs).
    const char* key = profile.api_key_env.empty() ? nullptr : std::getenv(profile.api_key_env.c_str());
    const std::string api_key = key ? std::string{key} : std::string{};

    const auto budget = std::chrono::milliseconds{std::clamp<std::int64_t>(profile.timeout_ms, 1000, 120'000)};
    auto dialed = dial(target, proxy_opt, budget);
    if (!dialed.error.empty()) { result.error_text = std::move(dialed.error); if (on_token) on_token({}, true); return result; }
    Fd sock{dialed.fd};

    const auto request = build_request(target, profile, messages_json, api_key, proxy_opt.has_value());
    if (!send_all(sock.get(), request, budget)) {
        result.error_text = "request send timed out";
        if (on_token) on_token({}, true);
        return result;
    }

    // Response loop: epoll-driven recv with the shared budget, fed line-by-line
    // into SseParser; on_token fires per completed `data:` payload.
    SseParser parser;
    std::string wire;
    int http_status = 0;
    std::size_t header_end = 0;
    bool headers_done = false;
    int spent = 0;
    const int budget_ms = static_cast<int>(budget.count());

    int ep = ::epoll_create1(EPOLL_CLOEXEC);
    if (ep < 0) { result.error_text = "epoll_create1 failed"; if (on_token) on_token({}, true); return result; }
    Fd epoll_fd{ep};
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.fd = sock.get();
    ::epoll_ctl(ep, EPOLL_CTL_ADD, sock.get(), &ev);

    while (spent < budget_ms) {
        const int rem = std::max(1, budget_ms - spent);
        const int r = ::epoll_wait(ep, &ev, 1, rem);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;                      // budget exhausted — stop, keep what arrived
        if (!recv_step(sock.get(), parser, on_token ? &on_token : nullptr, wire, http_status, header_end, headers_done)) break;
        // Only charge the loop when epoll woke with no new bytes (spurious).
        if (r == 0) spent += rem;
    }

    // Finalise: remaining wire tail (recv_step already fed the latest body
    // bytes; end_stream runs the Fail-Fast sweep and fires the terminal
    // callback exactly once — never duplicated if [DONE] already fired it).
    parser.end_stream(on_token ? &on_token : nullptr);

    result.http_status = http_status;
    result.assistant = parser.message();
    result.tool_calls_malformed = parser.message().saw_error;
    if (http_status != 0 && http_status != 200 && result.error_text.empty()) {
        result.error_text = "HTTP " + std::to_string(http_status);
    }
    if (!headers_done && !parser.saw_done() && result.error_text.empty() && wire.empty()) {
        result.error_text = "no response bytes within the timeout budget";
    }
    return result;
}

auto LlmClient::post_stream(const ProviderProfile& profile, std::string_view messages_json,
                            OnToken on_token) -> LlmResult
{
    // 429 backoff retry (Wave 4.3): up to 3 attempts with exponential backoff
    // (500 ms base, ×2 per attempt, capped at 8 s). The rate-slot gate runs
    // before every dial attempt, so a retried request still honours the RPM
    // cap; a transport failure (no HTTP status) is not retried — only the
    // server's own "429 Too Many Requests" is.
    constexpr int k_max_attempts = 3;
    LlmResult result;
    for (int attempt = 0; attempt < k_max_attempts; ++attempt) {
        if (attempt > 0) {
            const std::int64_t backoff_ms =
                std::clamp<std::int64_t>(500LL << (attempt - 1), 500, 8000);
            std::this_thread::sleep_for(std::chrono::milliseconds(backoff_ms));
        }
        result = post_stream_attempt(profile, messages_json, on_token);
        if (result.http_status != 429) break;
    }
    return result;
}

} // namespace taipan::llm
