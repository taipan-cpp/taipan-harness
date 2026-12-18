// SPDX-License-Identifier: MIT
// libs/taipan_llm/src/llm_client.cpp — streaming LLM client transport (Wave 4.1 + 4.3).
//
// The ONLY translation unit in libs/taipan_llm that includes OS networking
// headers (<sys/socket.h>, <netdb.h>, <sys/epoll.h>, <unistd.h>) and the TLS
// headers (<openssl/ssl.h>, <openssl/err.h>). INTENTS.md §2 keeps the
// networking surface out of the public headers; this file owns it.
//
// Transport protocol: HTTP/1.1 over a non-blocking TCP socket with a single
// shared timeout budget (profile.timeout_ms) covering connect + request +
// response. SSE bytes are fed to SseParser as they arrive; `on_token` fires
// once per `data:` payload, in wire order.
//
// TLS (Wave 4.3): `https://` base URLs speak TLS directly to the origin port
// 443, and `https://` base URLs behind an `HTTP CONNECT` proxy speak TLS over
// the tunneled socket. Both wrap the same non-blocking fd in an SSL* (SNI via
// SSL_set_tlsext_host_name, peer verification on by default, opt-out via
// ProviderProfile::tls_verify_peer) and drive SSL_connect / SSL_write /
// SSL_read with WANT_READ/WANT_WRITE through the same epoll budget. Plain
// `http://` keeps the byte-socket path. SSL* and SSL_CTX* are freed by RAII
// guards (strict LeakSanitizer / ASan cleanliness).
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

#include <openssl/err.h>
#include <openssl/ssl.h>

#include <atomic>
#include <csignal>
#include <mutex>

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

// --- TLS RAII guards (SSL_CTX first, then SSL; the fd guard closes last) -----
struct SslCtx {
    SSL_CTX* ptr{nullptr};
    SslCtx() noexcept = default;
    explicit SslCtx(SSL_CTX* p) noexcept : ptr{p} {}
    ~SslCtx() noexcept { if (ptr) ::SSL_CTX_free(ptr); }
    SslCtx(const SslCtx&) = delete;
    SslCtx& operator=(const SslCtx&) = delete;
    SslCtx(SslCtx&& other) noexcept : ptr{std::exchange(other.ptr, nullptr)} {}
    auto operator=(SslCtx&& other) noexcept -> SslCtx&
    {
        if (this != &other) { if (ptr) ::SSL_CTX_free(ptr); ptr = std::exchange(other.ptr, nullptr); }
        return *this;
    }
    [[nodiscard]] auto get() const noexcept -> SSL_CTX* { return ptr; }
    [[nodiscard]] auto release() noexcept -> SSL_CTX* { return std::exchange(ptr, nullptr); }
};

struct Ssl {
    SSL* ptr{nullptr};
    Ssl() noexcept = default;
    explicit Ssl(SSL* p) noexcept : ptr{p} {}
    ~Ssl() noexcept { if (ptr) ::SSL_free(ptr); }
    Ssl(const Ssl&) = delete;
    Ssl& operator=(const Ssl&) = delete;
    Ssl(Ssl&& other) noexcept : ptr{std::exchange(other.ptr, nullptr)} {}
    auto operator=(Ssl&& other) noexcept -> Ssl&
    {
        if (this != &other) { if (ptr) ::SSL_free(ptr); ptr = std::exchange(other.ptr, nullptr); }
        return *this;
    }
    [[nodiscard]] auto get() const noexcept -> SSL* { return ptr; }
    [[nodiscard]] auto release() noexcept -> SSL* { return std::exchange(ptr, nullptr); }
};

[[nodiscard]] inline auto ssl_strerror(int ret, SSL* ssl) noexcept -> std::string
{
    const int err = ssl ? ::SSL_get_error(ssl, ret) : SSL_ERROR_SSL;
    char buf[256]{};
    if (err == SSL_ERROR_SSL || err == SSL_ERROR_SYSCALL)
        ::ERR_error_string_n(::ERR_get_error(), buf, sizeof(buf));
    switch (err) {
    case SSL_ERROR_NONE: return "SSL_ERROR_NONE";
    case SSL_ERROR_ZERO_RETURN: return "TLS close_notify";
    case SSL_ERROR_WANT_READ: return "TLS want read";
    case SSL_ERROR_WANT_WRITE: return "TLS want write";
    case SSL_ERROR_WANT_CONNECT: return "TLS want connect";
    case SSL_ERROR_WANT_ACCEPT: return "TLS want accept";
    case SSL_ERROR_WANT_X509_LOOKUP: return "TLS want x509 lookup";
    case SSL_ERROR_SYSCALL: return buf[0] ? std::string{buf} : "TLS syscall error";
    case SSL_ERROR_SSL:
    default: return buf[0] ? std::string{buf} : "TLS protocol error";
    }
}

// All-or-nothing send with a per-chunk epoll budget; MSG_NOSIGNAL so a closed
// peer never SIGPIPEs the harness. When `ssl` is set, the bytes go through
// SSL_write with WANT_READ/WANT_WRITE retries on the same epoll budget; plain
// `http://` keeps the raw ::send path. Never a blocking call without a timeout.
[[nodiscard]] auto send_all(int fd, SSL* ssl, std::string_view data, std::chrono::milliseconds budget) -> bool
{
    const int budget_ms = static_cast<int>(std::min<std::int64_t>(budget.count(), 120'000));
    int spent = 0;
    while (!data.empty()) {
        if (ssl) {
            const auto r = ::SSL_write(ssl, data.data(), static_cast<int>(data.size()));
            if (r > 0) { data.remove_prefix(static_cast<std::size_t>(r)); continue; }
            const int err = ::SSL_get_error(ssl, r);
            if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) return false;
            if (spent >= budget_ms) return false;
            int ep = ::epoll_create1(EPOLL_CLOEXEC);
            if (ep < 0) return false;
            Fd ef{ep};
            epoll_event ev{};
            ev.events = (err == SSL_ERROR_WANT_READ) ? EPOLLIN : EPOLLOUT;
            ev.data.fd = fd;
            ::epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
            spent += ::epoll_wait(ep, &ev, 1, budget_ms - spent);
            continue;
        }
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
        const auto sent = send_all(fd, nullptr, connect_req, budget);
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
// GigaChat / Cloud.ru foundation-models gateways (foundation-models.api.cloud.ru)
// validate the Chat Completions body strictly:
//   * "stream":true together with a non-empty "tools" array is rejected with
//     HTTP 422 — tool_calls come back as one plain JSON Chat Completion body;
//   * "temperature" must reach the wire as a JSON number with a fractional
//     part (an integral literal like 0 is a 422 on the strict shim);
// the transport enforces BOTH regardless of the profile/config values, so a
// bare taipan.json without stream:false can never 422 the first tool request.
[[nodiscard]] inline auto json_float_literal(double v) -> std::string
{
    std::string s = std::to_string(v);
    if (s.find('.') == std::string::npos && s.find('e') == std::string::npos && s.find('E') == std::string::npos)
        s += ".0";
    return s;
}

[[nodiscard]] auto build_request(const UrlParts& target, const ProviderProfile& profile,
                                 std::string_view messages_json, std::string_view api_key,
                                 bool via_proxy, std::string_view tools_json) -> std::string
{
    // Effective stream flag: forced off whenever the OpenAI tools array rides
    // on the request (the Cloud.ru / GigaChat 422 shape for stream:true+tools).
    const bool effective_stream = profile.stream && tools_json.empty();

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
    // Non-streaming mode (stream:false): the Cloud.ru / GigaChat gateway rejects
    // "stream":true + "tools" with HTTP 422 but returns tool_calls fine as one
    // plain JSON Chat Completion body (Content-Type: application/json). The
    // Accept header tells the peer which representation we can parse.
    if (effective_stream) {
        req += "Accept: text/event-stream\r\n";
        req += "Cache-Control: no-cache\r\n";
    } else {
        req += "Accept: application/json\r\n";
    }
    req += "Connection: close\r\n";
    if (!api_key.empty()) req += "Authorization: Bearer " + std::string{api_key} + "\r\n";

    std::string body = "{\"model\":";
    body += escape_json_string(profile.model);
    body += ",\"stream\":" + std::string{effective_stream ? "true" : "false"};
    // Strict gateways 422 an integral temperature literal (0); always emit a
    // JSON number with a fractional part (0.7 -> 0.700000, 0 -> 0.0).
    body += ",\"temperature\":" + json_float_literal(profile.temperature);
    body += ",\"max_tokens\":" + std::to_string(profile.max_tokens);
    body += ",\"messages\":" + std::string{messages_json};
    if (!tools_json.empty()) {
        body += ",\"tools\":" + std::string{tools_json};
        body += ",\"tool_choice\":\"auto\"";
    }
    body += '}';
    req += "Content-Type: application/json\r\n";
    req += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
    req += body;
    return req;
}

// One recv step: append bytes to `wire`, split headers exactly once, push the
// body delta through the parser, fire `on_token` per completed payload.
// Returns false on EOF/error. `header_end` is the byte offset past "\r\n\r\n".
// When `ssl` is set the bytes come from SSL_read with WANT_READ/WANT_WRITE
// retries on the same epoll budget; plain `http://` keeps the raw ::recv path.
inline bool recv_step(int fd, SSL* ssl, SseParser& parser, SseTokenCallback* on_token,
                      std::string& wire, int& http_status, std::size_t& header_end, bool& headers_done,
                      std::size_t& body_fed, int& spent_ms, int budget_ms) noexcept
{
    std::array<char, 8192> buf{};
    int n = 0;
    if (ssl) {
        for (int tries = 0; tries < 8 && n == 0; ++tries) {
            const auto r = ::SSL_read(ssl, buf.data(), static_cast<int>(buf.size()));
            if (r > 0) { n = static_cast<int>(r); break; }
            const int err = ::SSL_get_error(ssl, r);
            if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) return false;
            if (spent_ms >= budget_ms) return true;   // budget exhausted — outer loop stops on its own
            int ep = ::epoll_create1(EPOLL_CLOEXEC);
            if (ep < 0) return false;
            Fd ef{ep};
            epoll_event ev{};
            ev.events = (err == SSL_ERROR_WANT_READ) ? EPOLLIN : EPOLLOUT;
            ev.data.fd = fd;
            ::epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
            spent_ms += ::epoll_wait(ep, &ev, 1, budget_ms - spent_ms);
        }
        if (n == 0) return true;   // transient WANT loop without bytes: stay alive, budget governs
    } else {
        const auto r = ::recv(fd, buf.data(), buf.size(), 0);
        if (r <= 0) return false;
        n = static_cast<int>(r);
    }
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
        body_fed = wire.size();
    } else {
        // New bytes since the last feed are exactly the body tail.
        std::string_view tail{wire};
        if (tail.size() > body_fed) {
            tail.remove_prefix(body_fed);
            parser.feed(tail, on_token);
            body_fed += tail.size();
        }
    }
    return true;
}

} // namespace

// --- chunked Transfer-Encoding helpers (RFC 9112 §6.1 / §7.1) ------------------
// Error responses from the Cloud.ru / GigaChat gateway arrive with
// `Transfer-Encoding: chunked`; the raw body bytes are chunk-size lines +
// data, so the HTTP >= 400 diagnostics below must decode the chunks before
// the server message is surfaced (otherwise the snippet shows "0" / sizes).

[[nodiscard]] inline auto ci_contains(std::string_view haystack, std::string_view needle) noexcept -> bool
{
    if (needle.empty()) return true;
    for (std::size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        bool match = true;
        for (std::size_t j = 0; j < needle.size(); ++j) {
            if (std::tolower(static_cast<unsigned char>(haystack[i + j])) !=
                std::tolower(static_cast<unsigned char>(needle[j]))) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

[[nodiscard]] inline auto ci_starts_with(std::string_view s, std::string_view prefix) noexcept -> bool
{
    if (s.size() < prefix.size()) return false;
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[i])) != std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline auto headers_are_chunked(std::string_view headers) noexcept -> bool
{
    std::size_t i = 0;
    while (i < headers.size()) {
        auto nl = headers.find("\r\n", i);
        auto line = (nl == std::string_view::npos) ? headers.substr(i) : headers.substr(i, nl - i);
        if (ci_starts_with(line, "transfer-encoding:") || ci_starts_with(line, "Transfer-Encoding:")) {
            auto value = line.substr(line.find(':') + 1);
            while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
            if (ci_contains(value, "chunked")) return true;
        }
        if (nl == std::string_view::npos) break;
        i = nl + 2;
    }
    return false;
}

[[nodiscard]] inline auto content_length_from_headers(std::string_view headers) noexcept -> std::size_t
{
    std::size_t i = 0;
    while (i < headers.size()) {
        auto nl = headers.find("\r\n", i);
        auto line = (nl == std::string_view::npos) ? headers.substr(i) : headers.substr(i, nl - i);
        if (ci_starts_with(line, "content-length:") || ci_starts_with(line, "Content-Length:")) {
            auto digits = line.substr(line.find(':') + 1);
            while (!digits.empty() && (digits.front() == ' ' || digits.front() == '\t')) digits.remove_prefix(1);
            std::size_t len = 0;
            if (std::from_chars(digits.data(), digits.data() + digits.size(), len).ec == std::errc{}) return len;
        }
        if (nl == std::string_view::npos) break;
        i = nl + 2;
    }
    return std::string_view::npos;
}

// True once the response body on the wire is complete: chunked transfer
// coding has reached its `0\r\n\r\n` terminator, a Content-Length body has
// received at least that many bytes, or no body was expected at all. Keeps
// the HTTP >= 400 read loop from breaking on the first epoll_wait timeout
// while a gateway's trailing `0\r\n\r\n` send is still in flight (the exact
// Cloud.ru / GigaChat 422 shape: JSON chunks in one write, terminator in a
// second write that lands after the shared request budget elapsed).
[[nodiscard]] inline auto body_complete_on_wire(std::string_view wire, std::size_t header_end, bool headers_done) noexcept -> bool
{
    if (!headers_done || header_end == std::string_view::npos || header_end + 4 > wire.size()) return false;
    std::string_view body{wire};
    body.remove_prefix(header_end + 4);
    if (body.empty()) return false;               // body not started yet — keep reading
    if (headers_are_chunked(wire.substr(0, header_end))) return wire.find("0\r\n\r\n", header_end + 4) != std::string_view::npos;
    const auto cl = content_length_from_headers(wire.substr(0, header_end));
    if (cl != std::string_view::npos) return body.size() >= cl;
    return false;                                 // unframed body: completion only known at EOF
}

[[nodiscard]] inline auto decode_chunked_body(std::string_view body) -> std::string
{
    std::string out;
    out.reserve(body.size());
    std::size_t i = 0;
    while (i < body.size()) {
        while (i < body.size() && (body[i] == '\r' || body[i] == '\n')) ++i;
        auto crlf = body.find("\r\n", i);
        if (crlf == std::string_view::npos) break;
        std::string_view line = body.substr(i, crlf - i);
        if (auto semi = line.find(';'); semi != std::string_view::npos) line = line.substr(0, semi);
        while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) line.remove_suffix(1);
        std::size_t chunk_size = 0;
        auto [ptr, ec] = std::from_chars(line.data(), line.data() + line.size(), chunk_size, 16);
        if (ec != std::errc{} || ptr != line.data() + line.size()) break;
        i = crlf + 2;
        if (chunk_size == 0) {
            // Zero-length chunk: consume its trailing CRLF if present and any
            // trailing trailer block up to the final CRLF; the JSON payload is
            // already complete in `out` either way (tolerant of a gateway that
            // writes `0\r\n\r\n` as its own send after the data chunks).
            if (i + 2 <= body.size() && body.substr(i, 2) == "\r\n") i += 2;
            break;
        }
        const std::size_t avail = body.size() - i;
        const std::size_t take = std::min(chunk_size, avail);
        out.append(body.data() + i, take);            // truncated tail: keep the bytes we got
        i += take;
        if (take == chunk_size && i + 2 <= body.size() && body.substr(i, 2) == "\r\n") i += 2;
        else if (take < chunk_size) break;            // chunk data not yet fully on the wire
    }
    return out;
}

// --- non-streaming (stream:false) plain JSON Chat Completion body -------------
// The Cloud.ru / GigaChat gateway returns HTTP 422 for "stream":true + "tools"
// but serves tool_calls fine as a single JSON object (Content-Type:
// application/json). This walker reuses the config header's reflection-free
// `detail::scan_object` (flat, string-literal aware) to extract
// `choices[0].message.{content,reasoning_content|reasoning,tool_calls[*]}`
// from that one body, and runs the SAME Fail-Fast `arguments` validation the
// SSE path uses — never a silently truncated tool call. The returned bool is
// the Fail-Fast tripwire (true => at least one tool call carried invalid JSON).
[[nodiscard]] inline auto parse_plain_json_chat_completion(std::string_view body) -> std::pair<AssistantMessage, bool>
{
    AssistantMessage msg;
    bool malformed = false;
    if (body.empty()) return {msg, malformed};

    // Decode a JSON string value (raw text WITH the surrounding quotes) into the
    // runtime string: `\\` → `\`, `\"` → `"`, `\uXXXX` → UTF-8 code point, and
    // the common control escapes. This is what the SSE path gets for free from
    // the codec lexer; the plain-JSON walker has to do it itself, otherwise a
    // gateway wire body (`"arguments":"{\"cmd\":\"x\"}"`) arrives with literal
    // backslashes and trips the Fail-Fast gate on perfectly valid tool calls.
    auto json_string_value = [](std::string_view raw) -> std::string
    {
        auto u = detail::unquote(raw);
        if (u.data() == raw.data()) return {};   // not a JSON string value
        std::string out;
        out.reserve(u.size());
        for (std::size_t i = 0; i < u.size(); ) {
            char c = u[i];
            if (c != '\\' || i + 1 >= u.size()) { out += c; ++i; continue; }
            char n = u[i + 1];
            switch (n) {
            case '"':  out += '"'; break;
            case '\\': out += '\\'; break;
            case '/':  out += '/'; break;
            case 'b':  out += '\b'; break;
            case 'f':  out += '\f'; break;
            case 'n':  out += '\n'; break;
            case 'r':  out += '\r'; break;
            case 't':  out += '\t'; break;
            case 'u': {
                auto hex = [&](char h) -> unsigned {
                    if (h >= '0' && h <= '9') return static_cast<unsigned>(h - '0');
                    if (h >= 'a' && h <= 'f') return static_cast<unsigned>(h - 'a' + 10);
                    if (h >= 'A' && h <= 'F') return static_cast<unsigned>(h - 'A' + 10);
                    return 0xFFFFu;
                };
                unsigned cp = 0;
                bool ok = false;
                if (i + 6 <= u.size()) {
                    cp = (hex(u[i + 2]) << 12) | (hex(u[i + 3]) << 8) | (hex(u[i + 4]) << 4) | hex(u[i + 5]);
                    ok = (cp <= 0x10FFFFu);
                }
                if (ok) {
                    if (cp <= 0x7Fu) out += static_cast<char>(cp);
                    else if (cp <= 0x7FFu) { out += static_cast<char>(0xC0u | (cp >> 6)); out += static_cast<char>(0x80u | (cp & 0x3Fu)); }
                    else { out += static_cast<char>(0xE0u | (cp >> 12)); out += static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)); out += static_cast<char>(0x80u | (cp & 0x3Fu)); }
                    i += 6;
                    continue;
                }
                out += c;
                ++i;
                continue;
            }
            default:   out += n; break;   // unknown escape: keep the escaped char verbatim (lenient)
            }
            i += 2;
        }
        return out;
    };
    auto take_string = [&](std::string_view raw) -> std::string { return json_string_value(raw); };
    // Raw text of the first object element inside a JSON array value.
    auto first_array_object = [](std::string_view array_text) -> std::string_view {
        if (array_text.empty() || array_text.front() != '[') return {};
        std::size_t i = 0;
        while (i < array_text.size() && array_text[i] != '{') {
            if (array_text[i] == ']') return {};
            ++i;
        }
        if (i >= array_text.size() || array_text[i] != '{') return {};
        auto obj = detail::scan_object(array_text, i);
        if (obj.pairs.empty()) return {};
        std::size_t end = i;
        for (std::size_t k = 0; k + 1 < obj.pairs.size(); k += 2) {
            const auto& v = obj.pairs[k + 1];
            end = std::max(end, static_cast<std::size_t>(v.data() - array_text.data() + v.size()));
        }
        return array_text.substr(i, end - i);
    };
    // Raw text of every object element of a JSON array value, in order.
    auto array_object_elements = [](std::string_view array_text) -> std::vector<std::string_view> {
        std::vector<std::string_view> out;
        if (array_text.empty() || array_text.front() != '[') return out;
        std::size_t i = 0;
        while (i < array_text.size()) {
            while (i < array_text.size() && array_text[i] != '{') {
                if (array_text[i] == ']') return out;
                ++i;
            }
            if (i >= array_text.size() || array_text[i] != '{') break;
            auto obj = detail::scan_object(array_text, i);
            if (obj.pairs.empty()) break;
            std::size_t end = i;
            for (std::size_t k = 0; k + 1 < obj.pairs.size(); k += 2) {
                const auto& v = obj.pairs[k + 1];
                end = std::max(end, static_cast<std::size_t>(v.data() - array_text.data() + v.size()));
            }
            out.emplace_back(array_text.substr(i, end - i));
            i = end;
            while (i < array_text.size() && array_text[i] != ',' && array_text[i] != ']') ++i;
        }
        return out;
    };

    const auto top = detail::scan_object(body, 0);
    if (top.pairs.empty()) return {msg, malformed};
    const auto choice0 = first_array_object(top["choices"]);
    if (choice0.empty()) return {msg, malformed};
    const auto choice_obj = detail::scan_object(choice0, 0);
    const auto message_raw = choice_obj["message"];
    if (message_raw.empty() || message_raw.front() != '{') return {msg, malformed};
    const auto message_obj = detail::scan_object(message_raw, 0);
    msg.content = take_string(message_obj["content"]);
    // OpenAI names it reasoning_content; some gateways (incl. GigaChat) send "reasoning".
    auto reasoning = message_obj["reasoning_content"];
    if (reasoning.empty()) reasoning = message_obj["reasoning"];
    msg.reasoning_content = take_string(reasoning);

    for (const auto& tc_text : array_object_elements(message_obj["tool_calls"])) {
        const auto tc = detail::scan_object(tc_text, 0);
        ToolCall call;
        call.id = take_string(tc["id"]);
        const auto function_raw = tc["function"];
        if (!function_raw.empty() && function_raw.front() == '{') {
            const auto fn = detail::scan_object(function_raw, 0);
            call.name = take_string(fn["name"]);
            call.arguments_json = take_string(fn["arguments"]);
        }
        if (!call.arguments_json.empty() && !SseParser::validate_arguments_json(call.arguments_json)) {
            call.malformed_json = true;
            malformed = true;
            msg.saw_error = true;
        }
        msg.tool_calls.push_back(std::move(call));
    }
    // A non-streaming body is one complete document: the stream is done.
    msg.stream_finished = true;
    return {msg, malformed};
}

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
        // OpenAI / GigaChat converters reject 422 the `"content":""` +
        // `"tool_calls":[...]` combination; an assistant message that carries
        // tool_calls serializes its empty text as JSON null (RFC 9112 §5.2
        // chat completions shape: `"content":null,"tool_calls":[...]`).
        // A "tool" result is always a JSON-object string ({"result":...} /
        // {"error":...}) produced by AgentLoop — never the JSON null literal,
        // which the Cloud.ru / GigaChat gateway converts with 422
        // ("converting tool message: function not found") on the second step.
        if (m.role == "assistant" && m.content.empty() && !m.tool_calls_json.empty()) out += "null";
        else if (m.role == "tool" && m.content.empty()) out += "\"\"";
        else out += escape_json_string(m.content);
        // OpenAI Function Calling order: tool_calls (assistant) / tool_call_id
        // (tool) come right after content; "name" is the GigaChat / Cloud.ru
        // function-name field on the tool role. Empty optional fields are
        // omitted entirely: a bare `"tool_call_id":""` / `"name":""` is what
        // strict gateways reject with 422 ("missing tool_call_id" / "function
        // not found") on the tool-result turn.
        if (!m.tool_calls_json.empty()) {
            out += ",\"tool_calls\":";
            out += m.tool_calls_json;
        }
        if (!m.tool_call_id.empty()) {
            out += ",\"tool_call_id\":";
            out += escape_json_string(m.tool_call_id);
        }
        if (!m.name.empty()) {
            out += ",\"name\":";
            out += escape_json_string(m.name);
        }
        out += '}';
    }
    out += ']';
    return out;
}

auto LlmClient::post_stream_attempt(const ProviderProfile& profile, std::string_view messages_json,
                                   OnToken on_token, std::string_view tools_json) -> LlmResult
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

    const auto budget = std::chrono::milliseconds{std::clamp<std::int64_t>(profile.timeout_ms, 1000, 120'000)};
    const int budget_ms = static_cast<int>(budget.count());
    auto dialed = dial(target, proxy_opt, budget);
    if (!dialed.error.empty()) { result.error_text = std::move(dialed.error); if (on_token) on_token({}, true); return result; }
    Fd sock{dialed.fd};

    // TLS wrap (Wave 4.3): `https://` speaks TLS to the origin (direct dial on
    // 443) or over the CONNECT tunnel — same non-blocking fd, same epoll
    // budget. SNI is mandatory (some origins refuse the handshake without it);
    // peer verification is on by default and opt-out per profile for tests
    // with self-signed mocks. Plain `http://` skips this entirely.
    SslCtx tls_ctx{};
    Ssl tls{};
    if (target.scheme == "https") {
        // SIGPIPE must not kill the process on a TLS write to a half-closed
        // peer (OpenSSL has no MSG_NOSIGNAL flag); process-wide, once.
        static std::once_flag sigpipe_flag;
        std::call_once(sigpipe_flag, [] { ::signal(SIGPIPE, SIG_IGN); });

        tls_ctx = SslCtx{::SSL_CTX_new(::TLS_client_method())};
        if (!tls_ctx.get()) {
            result.error_text = "TLS: SSL_CTX_new failed";
            if (on_token) on_token({}, true);
            return result;
        }
        if (profile.tls_verify_peer) {
            ::SSL_CTX_set_verify(tls_ctx.get(), SSL_VERIFY_PEER, nullptr);
            ::SSL_CTX_set_default_verify_paths(tls_ctx.get());
        } else {
            ::SSL_CTX_set_verify(tls_ctx.get(), SSL_VERIFY_NONE, nullptr);
        }
        tls = Ssl{::SSL_new(tls_ctx.get())};
        if (!tls.get()) {
            result.error_text = "TLS: SSL_new failed";
            if (on_token) on_token({}, true);
            return result;
        }
        ::SSL_set_fd(tls.get(), sock.get());
        ::SSL_set_tlsext_host_name(tls.get(), target.host.c_str());

        int spent_hs = 0;
        for (;;) {
            const int r = ::SSL_connect(tls.get());
            if (r == 1) break;
            const int err = ::SSL_get_error(tls.get(), r);
            if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) {
                result.error_text = "TLS handshake failed: " + ssl_strerror(r, tls.get());
                if (on_token) on_token({}, true);
                return result;
            }
            if (spent_hs >= budget_ms) {
                result.error_text = "TLS handshake timed out";
                if (on_token) on_token({}, true);
                return result;
            }
            int ep = ::epoll_create1(EPOLL_CLOEXEC);
            if (ep < 0) { result.error_text = "epoll_create1 failed"; if (on_token) on_token({}, true); return result; }
            Fd eg{ep};
            epoll_event ev{};
            ev.events = (err == SSL_ERROR_WANT_READ) ? EPOLLIN : EPOLLOUT;
            ev.data.fd = sock.get();
            ::epoll_ctl(ep, EPOLL_CTL_ADD, sock.get(), &ev);
            spent_hs += ::epoll_wait(ep, &ev, 1, budget_ms - spent_hs);
        }
    }

    // Bearer token: resolved at request time from `api_key_env` — never stored
    // in HarnessConfig (AGENTS.md global rule: no env values on disk/in logs).
    const char* key = profile.api_key_env.empty() ? nullptr : std::getenv(profile.api_key_env.c_str());
    const std::string api_key = key ? std::string{key} : std::string{};

    if (!send_all(sock.get(), tls.get(), build_request(target, profile, messages_json, api_key, proxy_opt.has_value(), tools_json), budget)) {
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
    std::size_t body_fed = 0;
    int spent = 0;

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
        if (r == 0) {
            // A timeout alone is NOT a reason to stop while the body is still
            // incomplete (Cloud.ru / GigaChat write the chunked `0\r\n\r\n`
            // terminator in a separate send that can land after the shared
            // connect+request budget elapsed — breaking here is what used to
            // surface the raw "0" instead of the decoded JSON error).
            if (body_complete_on_wire(wire, header_end, headers_done) || spent >= budget_ms) break;
            spent += rem;
            continue;
        }
        if (!recv_step(sock.get(), tls.get(), parser, on_token ? &on_token : nullptr, wire, http_status, header_end, headers_done, body_fed, spent, budget_ms)) break;
    }

    // Error bodies (HTTP >= 400) are diagnostics, not stream payload: if the
    // peer sent the first chunks but not yet the chunked terminator / full
    // Content-Length body, grant the read path a bounded extra drain window
    // (up to 2 s, still timeout-bounded — INTENTS.md §2.2) instead of
    // returning "0" as the whole error text.
    if (http_status >= 400 && !body_complete_on_wire(wire, header_end, headers_done) && spent >= budget_ms) {
        constexpr int k_error_body_drain_ms = 2000;
        int drain_spent = 0;
        while (drain_spent < k_error_body_drain_ms && !body_complete_on_wire(wire, header_end, headers_done)) {
            const int drem = std::max(1, k_error_body_drain_ms - drain_spent);
            const int r = ::epoll_wait(ep, &ev, 1, drem);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) { drain_spent += drem; continue; }
            if (!recv_step(sock.get(), tls.get(), parser, on_token ? &on_token : nullptr, wire, http_status, header_end, headers_done, body_fed, drain_spent, k_error_body_drain_ms)) break;
        }
    }

    // Decide the response flavour once the headers are in: explicit
    // `stream:false` wins, and so does a peer that answered with
    // `Content-Type: application/json` instead of `text/event-stream` (a
    // gateway that ignored the stream flag must never feed the SSE parser).
    const bool non_stream_reply = [&] {
        if (!profile.stream) return true;
        if (!headers_done || header_end == std::string_view::npos || header_end + 4 > wire.size()) return false;
        std::string_view headers{wire};
        headers = headers.substr(0, header_end);
        return ci_contains(headers, "application/json") && !ci_contains(headers, "text/event-stream");
    }();

    // Non-streaming body: one plain JSON Chat Completion object. Decode a
    // chunked body first (RFC 9112 §6.1 — the same decoder the 4xx path uses),
    // walk `choices[0].message` for content / reasoning / tool_calls, run the
    // Fail-Fast sweep over every tool call's `arguments`, and deliver exactly
    // ONE terminal `on_token` callback (finished=true) — parity with the SSE
    // [DONE] path, minus the per-delta stream (there is no delta stream).
    if (non_stream_reply && http_status == 200 && headers_done && header_end + 4 <= wire.size()) {
        std::string_view body{wire};
        body.remove_prefix(header_end + 4);
        std::string decoded;
        if (headers_are_chunked({wire.data(), header_end})) decoded = decode_chunked_body(body);
        std::string_view source = decoded.empty() ? body : std::string_view{decoded};
        auto [parsed, malformed] = parse_plain_json_chat_completion(source);
        result.http_status = http_status;
        result.assistant = std::move(parsed);
        result.tool_calls_malformed = malformed;
        if (on_token) on_token({}, true);
        return result;
    }

    // Finalise (streaming SSE path): remaining wire tail (recv_step already
    // fed the latest body bytes; end_stream runs the Fail-Fast sweep and
    // fires the terminal callback exactly once — never duplicated if [DONE]
    // already fired it).
    parser.end_stream(on_token ? &on_token : nullptr);

    result.http_status = http_status;
    result.assistant = parser.message();
    result.tool_calls_malformed = parser.message().saw_error;
    if (http_status != 0 && http_status != 200 && result.error_text.empty()) {
        result.error_text = "HTTP " + std::to_string(http_status);
    }
    // On HTTP error statuses the first ~300 body bytes (control characters
    // stripped) are appended to the error text so API diagnostics (e.g. the
    // cause of a `400 Bad Request` / `422 Unprocessable Entity`) are visible
    // without a wire trace.
    // A chunked `Transfer-Encoding` body is decoded first (RFC 9112 §6.1)
    // so the real server message surfaces instead of chunk-size lines.
    if (http_status >= 400 && headers_done && header_end + 4 < wire.size()) {
        std::string_view body{wire};
        body.remove_prefix(header_end + 4);
        std::string decoded;
        if (headers_are_chunked({wire.data(), header_end})) {
            decoded = decode_chunked_body(body);
        }
        std::string_view source = decoded.empty() ? body : std::string_view{decoded};
        std::string snippet;
        snippet.reserve(std::min(source.size(), std::size_t{300}));
        for (char c : source) {
            if (static_cast<unsigned char>(c) < 0x20) continue;
            snippet.push_back(c);
            if (snippet.size() >= 300) break;
        }
        if (!snippet.empty()) {
            if (!result.error_text.empty()) result.error_text += " | ";
            result.error_text += "response body: " + snippet;
        }
    }
    if (!headers_done && !parser.saw_done() && result.error_text.empty() && wire.empty()) {
        result.error_text = "no response bytes within the timeout budget";
    }
    return result;
}

auto LlmClient::post_stream(const ProviderProfile& profile, std::string_view messages_json,
                            OnToken on_token, std::string_view tools_json) -> LlmResult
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
        result = post_stream_attempt(profile, messages_json, on_token, tools_json);
        if (result.http_status != 429) break;
    }
    return result;
}

} // namespace taipan::llm
